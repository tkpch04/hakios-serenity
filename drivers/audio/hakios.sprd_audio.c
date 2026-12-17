/*
 * Native Unisoc T7250 (UMS9230E) /dev/hakios-audio sink driver for Redmi A5 (serenity).
 *
 * Bridges Darwin mediaserverd's 48 kHz stereo S16_LE stream (and volume/mute control
 * via hakios_audio_volume()) into the cacheline-isolated lock-free shared ring buffer
 * at AUDIO_SHARED_PA (0x170240000), drained in hard real-time by sprdloader's CPU 7
 * into VBC v4 (0x56480000) -> SC2730 Codec -> FourSemi FS1588 Smart PA.
 */
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.audio.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define AUDIO_SHARED_PA         0x170240000ULL
#define AUDIO_SHARED_SIZE       0x20000u
#define LOADER_AUDIO_MAGIC      0x2144554144525053ULL /* "SPRDAUD!" */
#define AUDIO_RING_FRAMES       16384u
#define AUDIO_RING_MASK         (AUDIO_RING_FRAMES - 1u)

struct loader_audio {
	/* Cacheline 0 (0..63): header */
	uint64_t magic;
	uint32_t version;
	uint32_t ring_frames;
	uint32_t pad_hdr[12];
	/* Cacheline 1 (64..127): XNU producer */
	volatile uint32_t write_idx;
	volatile uint32_t muted;
	volatile uint32_t vol_q15;
	uint32_t pad_prod[13];
	/* Cacheline 2 (128..191): CPU 7 consumer */
	volatile uint32_t read_idx;
	volatile uint32_t hw_ready;
	volatile uint32_t pa_on;
	volatile uint32_t frames_played;
	volatile uint32_t underruns;
	volatile uint32_t fifo_sts_l;
	volatile uint32_t vbc_probe;
	volatile uint32_t fs15_id;
	volatile uint32_t aud_dbg;
	uint32_t pad_cons[7];
	/* Offset 192: packed stereo frames (low16 = L, high16 = R) */
	volatile uint32_t pcm[AUDIO_RING_FRAMES];
};

static volatile struct loader_audio *sprd_aud;
static uint32_t sprd_aud_widx;
static uint32_t sprd_aud_vol_gen;
static volatile uint32_t sprd_aud_gain_q15 = 24576u; /* default ~75% (-2.5 dB) until Darwin sets volume */
static volatile uint32_t sprd_aud_muted = 0u;
static thread_call_t sprd_aud_vol_call;

/*
 * Convert Darwin's attenuation in eighths of a dB (0 = 0 dB full scale, 48 = -6 dB,
 * 480 = -60 dB) into Q15 linear amplitude (0..32768).
 * Exact 2^(-x/48) approximation: split into integer halvings (>> shift) and a 48-entry
 * fractional table for 2^(-r/48) * 32768.
 */
static const uint16_t eighth_db_frac_q15[48] = {
	32768, 32300, 31838, 31383, 30934, 30492, 30056, 29627,
	29203, 28786, 28375, 27969, 27569, 27175, 26787, 26404,
	26027, 25655, 25288, 24927, 24571, 24220, 23874, 23532,
	23196, 22865, 22538, 22216, 21898, 21585, 21277, 20973,
	20673, 20378, 20086, 19799, 19516, 19238, 18963, 18692,
	18424, 18161, 17902, 17646, 17394, 17145, 16900, 16658
};

static uint32_t
below_to_q15(uint32_t below_eighth_db, bool muted)
{
	if (muted || below_eighth_db >= 576u) /* <= -72 dB */
		return 0u;
	uint32_t octaves = below_eighth_db / 48u;
	uint32_t rem = below_eighth_db % 48u;
	return (uint32_t)eighth_db_frac_q15[rem] >> octaves;
}

/*
 * Poll Darwin's volume/mute state OUTSIDE audio_lock (hakios_audio.c holds audio_lock
 * while calling sprd_audio_sink, so calling hakios_audio_volume() inside the sink
 * would recursively re-lock audio_lock!).
 */
static void
sprd_audio_vol_poll(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	volatile struct loader_audio *la = sprd_aud;
	if (la != NULL) {
		uint32_t below = 0, gen = 0;
		bool muted = false;
		if (hakios_audio_volume(&below, &muted, &gen) && gen != sprd_aud_vol_gen) {
			sprd_aud_vol_gen = gen;
			uint32_t q15 = below_to_q15(below, muted);
			sprd_aud_muted = muted ? 1u : 0u;
			sprd_aud_gain_q15 = q15;
			la->muted = muted ? 1u : 0u;
			la->vol_q15 = q15;
		}
	}
	uint64_t deadline = 0;
	clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(sprd_aud_vol_call, deadline);
}

static uint32_t
sprd_audio_sink(const int16_t *frames, uint32_t count)
{
	volatile struct loader_audio *la = sprd_aud;
	if (la == NULL || count == 0u)
		return 0u;

	uint32_t ridx = la->read_idx;
	uint32_t used = sprd_aud_widx - ridx;
	if (used > AUDIO_RING_FRAMES) {
		/* Resync if consumer jumped */
		sprd_aud_widx = ridx;
		used = 0u;
	}
	/* Keep max latency ~120 ms (5760 frames) so video/audio stays in tight A/V sync! */
	uint32_t max_buf = 5760u;
	if (used >= max_buf)
		return 0u;
	uint32_t space = max_buf - used;
	uint32_t take = (count < space) ? count : space;

	uint32_t gain = sprd_aud_muted ? 0u : sprd_aud_gain_q15;
	uint32_t w = sprd_aud_widx;
	for (uint32_t i = 0; i < take; i++) {
		int32_t l = ((int32_t)frames[i * 2u] * (int32_t)gain) >> 15;
		int32_t r = ((int32_t)frames[i * 2u + 1u] * (int32_t)gain) >> 15;
		if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
		if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
		/* Aligned 32-bit Device-memory store */
		la->pcm[(w + i) & AUDIO_RING_MASK] =
		    ((uint32_t)(uint16_t)(int16_t)r << 16) | (uint32_t)(uint16_t)(int16_t)l;
	}
	__asm__ volatile("dmb ishst" ::: "memory");
	sprd_aud_widx = w + take;
	la->write_idx = sprd_aud_widx;
	return take;
}

void
hakios_sprd_audio_init(void)
{
	uint32_t en = 0;
	if (!PE_parse_boot_argn("sprd_audio", &en, sizeof(en)) || en == 0)
		return;

	vm_offset_t va = ml_io_map((vm_offset_t)AUDIO_SHARED_PA, AUDIO_SHARED_SIZE);
	if (va == 0) {
		printf("sprd-audio: ml_io_map failed\n");
		return;
	}
	volatile struct loader_audio *la = (volatile struct loader_audio *)va;
	if (la->magic != LOADER_AUDIO_MAGIC || la->ring_frames != AUDIO_RING_FRAMES) {
		printf("sprd-audio: bad mailbox magic=%#llx ring=%u\n",
		    (unsigned long long)la->magic, la->ring_frames);
		return;
	}

	sprd_aud = la;
	sprd_aud_widx = la->read_idx;
	la->write_idx = sprd_aud_widx;
	la->muted = 0u;
	la->vol_q15 = sprd_aud_gain_q15;

	printf("sprd-audio: online hw=%u vbc=%#x sts=%#x fs15=%#x dbg=%#x\n",
	    la->hw_ready, la->vbc_probe, la->fifo_sts_l, la->fs15_id, la->aud_dbg);
	sprd_aud_vol_call = thread_call_allocate(sprd_audio_vol_poll, NULL);
	if (sprd_aud_vol_call != NULL) {
		uint64_t deadline = 0;
		clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(sprd_aud_vol_call, deadline);
	}
	hakios_audio_set_sink("Unisoc VBC/SC2730/FS1588", sprd_audio_sink);
}
