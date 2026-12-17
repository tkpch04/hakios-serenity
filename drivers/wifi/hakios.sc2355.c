/*
 * Native Unisoc SC2355 (umw2631_qogirL6 integrated WCN) Wi-Fi driver for HakiOS / XNU
 * on Redmi A5 (serenity / UMS9230E).
 *
 * Bootloader (sprdloader/sprdwcn.h) powers on SC2730 VDDWCN + VDDWIFIPA, loads
 * wcnmodem.bin into 0x87000000, enables the AP mailbox clock, releases the Cortex-M4
 * WCN core to 0xf0f0f0ff READY!, and passes boot-arg `sc2355=1`.
 *
 * This driver maps the hardware mailbox (0x641c0000 / 0x641d0000), SIPC SMEM
 * (0x87240000), and shared Wi-Fi DMA pool (0x87380000) via ml_io_map() (non-cacheable
 * Device memory), brings up SBLOCK ch=7 (WIFI_CMD) and ch=8 (WIFI_DATA0), and wires
 * directly into HakiOS's hakios_net_attach() + hakios_sta_attach() (en0 + Apple80211).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/hakios.net.h>
#include <sys/hakios.sta.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void read_random(void *buffer, u_int numbytes);
extern void thread_set_thread_name(thread_t thread, const char *name);

/* From drivers/wifi/hakios.sc2355_wpa.c (wifi/lx/src/lx_wpa.c) */
#define LX_WPA_REPLY_MOST 256
enum {
	LX_WPA_BAD     = -1,
	LX_WPA_NOTHING = 0,
	LX_WPA_ANSWER  = 1,
	LX_WPA_KEYS    = 2,
	LX_WPA_GROUP   = 3,
};
struct lx_wpa {
	unsigned char pmk[32];
	unsigned char own[6], peer[6];
	unsigned char own_nonce[32];
	const unsigned char *rsn;
	unsigned rsn_length;
	unsigned char peer_nonce[32];
	unsigned char kck[16], kek[16];
	unsigned char replay[8];
	int have_keys, replay_known;
	unsigned char pairwise[16];
	unsigned char group[32];
	unsigned group_length, group_index;
	unsigned char group_counter[8];
};
extern void lx_wpa_pmk(const unsigned char *passphrase, unsigned passphrase_length,
    const unsigned char *name, unsigned name_length, unsigned char pmk[32]);
extern int lx_wpa_message(struct lx_wpa *wpa, const unsigned char *message, unsigned length,
    unsigned char *reply, unsigned *reply_length, const char **why);

/* ---- Hardware addresses (verified on Redmi A5 serenity / UMS9230E) ---- */
#define SC_MBOX_IN_PA       0x641c0000ULL
#define SC_MBOX_OUT_PA      0x641d0000ULL
#define SC_SMEM_PA          0x87240000ULL
#define SC_SMEM_CP          0x00240000u
#define SC_SMEM_SIZE        0x00140000u
#define SC_WIFIBUF_PA       0x87380000ULL
#define SC_WIFIBUF_SIZE     0x00280000u
#define SC_TX_SLOT_SIZE     0x0700u
#define SC_TX_SLOT_COUNT    64u
#define SC_RX_POOL_OFF      0x001b5800u
#define SC_RX_SLOT_SIZE     0x0700u
#define SC_RX_SLOT_COUNT    128u
/* Unisoc T7250 / UMS9230E M4 WCN-to-DDR remap: clear bits 24..27 (0x87xxxxxx <-> 0x80xxxxxx),
 * verified from sprd_wlan_combo.ko sc2355_mm_buffer_alloc (0x307f8) & sipc_skb_to_tx_buf (0x54264). */
#define SC_AP_TO_M4_PA(pa)  ((uint64_t)(pa) & 0xf0ffffffULL)
#define SC_M4_TO_AP_PA(m4)  (((uint64_t)(m4) & 0xffffffffULL) | (SC_WIFIBUF_PA & 0x0f000000ULL))

#define SC_MBOX_DST_WCN     8u
#define SC_SIPC_CH_CMD      7u
#define SC_SIPC_CH_DATA0    8u
#define SC_SIPC_CH_DATA1    9u

/* SIPC SMSG types & SBLOCK flags */
#define SMSG_TYPE_OPEN      1u
#define SMSG_TYPE_EVENT     4u
#define SMSG_TYPE_CMD       5u
#define SMSG_TYPE_DONE      6u
#define SMSG_OPEN_FLAG      0xbeeeu

#define SBLK_CMD_INIT       1u
#define SBLK_DONE_INIT      2u
#define SBLK_NOTIFY_RECV    1u /* verified from sipc-core.ko sblock_send_ex (0x92e8) */
#define SBLK_NOTIFY_RELEASE 2u /* verified from sipc-core.ko sblock_release (0x9b7c) */

/* SC2355 command & event IDs (from sprd_wlan_combo.ko) */
#define SPRD_TYPE_CMD       0u
#define SPRD_TYPE_EVT       1u
#define SPRD_TYPE_DATA      2u
#define SPRD_TYPE_ADDR      4u
#define SPRD_COMMON_RSP     (1u << 4)
#define SPRD_CTX_STA        (1u << 5)

#define CMD_GET_INFO        0x01u
#define CMD_OPEN            0x03u
#define CMD_CLOSE           0x04u
#define CMD_CONNECT         0x0au
#define CMD_SCAN            0x0bu
#define CMD_DISCONNECT      0x0du
#define CMD_KEY             0x0eu
#define CMD_SET_IE          0x19u
#define CMD_TX_DATA         0x48u
#define CMD_DOWNLOAD_INI    0x4cu

#define EVT_CONNECT         0x80u
#define EVT_DISCONNECT      0x81u
#define EVT_SCAN_DONE       0x82u
#define EVT_MGMT_FRAME      0x83u
#define EVT_STA_LUT_INDEX   0xf5u

#define SPRD_CIPHER_NONE    0u
#define SPRD_CIPHER_TKIP    3u
#define SPRD_CIPHER_CCMP    4u

#define SC_BSS_MAX          64u

/* ---- Aligned IO accessors (required for ml_io_map Device memory on ARM64) ---- */
static inline uint32_t
io_rd32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + (vm_offset_t)off);
}

static inline void
io_wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + (vm_offset_t)off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
io_zero32(vm_offset_t dst, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes; i += 4u)
		*(volatile uint32_t *)(dst + (vm_offset_t)i) = 0u;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
io_copy_to(vm_offset_t dst, const uint8_t *src, uint32_t len)
{
	volatile uint8_t *d = (volatile uint8_t *)dst;
	for (uint32_t i = 0; i < len; i++)
		d[i] = src[i];
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
io_copy_from(uint8_t *dst, vm_offset_t src, uint32_t len)
{
	const volatile uint8_t *s = (const volatile uint8_t *)src;
	__asm__ volatile("dsb sy" ::: "memory");
	for (uint32_t i = 0; i < len; i++)
		dst[i] = s[i];
}

static void
sc_msleep(uint32_t ms)
{
	uint32_t dummy = 0;
	assert_wait_timeout((event_t)&dummy, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

/* ---- SBLOCK channel state ---- */
struct sc_sblk {
	uint8_t     ch;
	bool        prepared;
	bool        ready;
	bool        open_replied;
	uint32_t    sm_off;
	uint32_t    cp_base;
	uint32_t    txn, txsz;
	uint32_t    rxn, rxsz;
	uint32_t    r_txblks, r_rxblks;
	uint32_t    p_txblks, p_rxblks;
};

/* ---- Driver global state ---- */
static LCK_GRP_DECLARE(sc_lck_grp, "hakios-sc2355");
static LCK_MTX_DECLARE(sc_lock, &sc_lck_grp);
static LCK_MTX_DECLARE(sc_cmd_lock, &sc_lck_grp);

static vm_offset_t sc_mbox_in;
static vm_offset_t sc_mbox_out;
static vm_offset_t sc_smem;
static vm_offset_t sc_wifibuf;
static vm_offset_t sc_ap_apb;

static struct sc_sblk sc_sb7; /* WIFI_CMD */
static struct sc_sblk sc_sb8; /* WIFI_DATA0 */
static struct sc_sblk sc_sb9; /* WIFI_DATA1 */
static bool     sc_sb8_refilled;
static bool     sc_log_ready;
static uint32_t sc_log_sm_off;
static uint32_t sc_log_rx_off;
static uint32_t sc_log_rx_sz;
static uint32_t sc_log_rx_rd;

static uint8_t  sc_mac[6] = { 0x02, 0x23, 0x55, 0x11, 0x22, 0x33 };
static uint8_t  sc_ctx_id = 1u; /* assigned by CMD_OPEN response */
static bool     sc_powered;
static bool     sc_vif_opened;
static bool     sc_sta_attached;
static enum hakios_sta_phase sc_phase = HAKIOS_STA_OFF;
static int      sc_last_error;
static struct hakios_sta_bss sc_cur_bss;

static struct hakios_sta_bss sc_bss[SC_BSS_MAX];
static uint32_t sc_bss_cnt;

/* Command/event synchronization */
static bool     sc_rsp_waiting;
static uint8_t  sc_rsp_expect_cid;
static bool     sc_rsp_got;
static int8_t   sc_rsp_status;
static uint32_t sc_rsp_len;
static uint8_t  sc_rsp_buf[2048];

static volatile bool sc_scan_done;
static volatile bool sc_conn_got;
static volatile int  sc_conn_status;
static uint8_t       sc_sta_lut_idx = 6u;
static bool          sc_sta_lut_valid;

/* WPA2-PSK 4-way handshake state */
static struct lx_wpa sc_wpa;
static bool          sc_wpa_active;
static bool          sc_wpa_done;
static bool          sc_wpa_failed;
static uint8_t       sc_rsn_ie[24];
static uint32_t      sc_rsn_ie_len;
static uint8_t       sc_group_cipher = SPRD_CIPHER_CCMP;

/* Scratch buffers & static RX/TX queues (zero large kernel-stack frames!) */
#define SC_RXQ_SLOTS        32u
static uint8_t  sc_rx7_tmp[2048];
static uint8_t  sc_rx8_tmp[2048];
static uint8_t  sc_cmd_tx_tmp[2048];
static uint8_t  sc_tx_frame_tmp[1600];
static uint8_t  sc_net_tx_tmp[HAKIOS_NET_FRAME_MAX];
static uint8_t  sc_rx_eth_tmp[1700];
static uint8_t  sc_rx_deliver_tmp[HAKIOS_NET_FRAME_MAX];
static uint8_t  sc_rxq_buf[SC_RXQ_SLOTS][HAKIOS_NET_FRAME_MAX];
static uint32_t sc_rxq_len[SC_RXQ_SLOTS];
static uint32_t sc_rxq_head, sc_rxq_tail;
static bool     sc_tx_busy[SC_TX_SLOT_COUNT];
static uint32_t sc_tx_cursor;
static uint32_t sc_tx_pkts, sc_rx_pkts, sc_rx_eapol, sc_tx_free_cnt;
static bool     sc_pending_lost;

/* ---- WCN BTWF wake (safe AP_APB 0x64000000 only — matches unisoc_wcn_bsp.ko btwf_sys_is_deepsleep_status) ---- */
static void
sc_wcn_ensure_awake(bool log_always)
{
	if (!sc_ap_apb)
		return;
	uint32_t pre364 = io_rd32(sc_ap_apb, 0x364u);
	if ((pre364 & 0x780u) == 0u) {
		/* BTWF is in deep sleep ((a364 & 0x780) == 0): force exit deep sleep */
		io_wr32(sc_ap_apb, 0x2350u, 0x20u);
		io_wr32(sc_ap_apb, 0x134cu, 0x10000u);
		sc_msleep(1);
		io_wr32(sc_ap_apb, 0x234cu, 0x10000u);
		uint32_t a364 = pre364;
		for (int i = 0; i < 30; i++) {
			a364 = io_rd32(sc_ap_apb, 0x364u);
			if ((a364 & 0x780u) == 0x300u)
				break;
			sc_msleep(1);
		}
		printf("sc2355: btwf wake 364=0x%08x->0x%08x\n", pre364, a364);
	} else if (log_always) {
		printf("sc2355: btwf awake 364=0x%08x 350=0x%08x 34c=0x%08x\n",
		    pre364, io_rd32(sc_ap_apb, 0x350u), io_rd32(sc_ap_apb, 0x34cu));
	}
}

/* ---- Mailbox helpers (matches unisoc-mailbox.ko sprd_mbox_phy_send + inbox_isr) ---- */
static void
sc_mbox_send(uint8_t ch, uint8_t type, uint16_t flag, uint32_t val)
{
	sc_wcn_ensure_awake(false);
	const uint32_t blk_bit  = 1u << SC_MBOX_DST_WCN;
	const uint32_t busy_bit = 1u << (SC_MBOX_DST_WCN + 16u);
	for (int i = 0; i < 2000; i++) {
		uint32_t sts = io_rd32(sc_mbox_in, 0x14u);
		uint32_t blk = io_rd32(sc_mbox_in, 0x24u);
		if ((sts & busy_bit) == 0u && (blk & blk_bit) == 0u)
			break;
		if (i > 200 && (i % 10) == 0)
			sc_msleep(1);
	}
	/* Clear prior deliver/IRQ status bits just like sprd_mbox_phy_inbox_isr */
	io_wr32(sc_mbox_in, 0x10u, 0xffffffffu);
	io_wr32(sc_mbox_in, 0x18u, 1u);
	uint32_t lo = (uint32_t)ch | ((uint32_t)type << 8) | ((uint32_t)flag << 16);
	io_wr32(sc_mbox_in, 0x04u, lo);
	io_wr32(sc_mbox_in, 0x08u, val);
	io_wr32(sc_mbox_in, 0x00u, SC_MBOX_DST_WCN);
	io_wr32(sc_mbox_in, 0x0cu, 1u);
}

static bool
sc_mbox_pop(uint32_t *out_src, uint32_t *out_lo, uint32_t *out_hi)
{
	uint32_t sts = io_rd32(sc_mbox_out, 0x14u);
	if ((((sts >> 16) & 0xffu) == ((sts >> 24) & 0xffu)) && !(sts & 4u))
		return false;
	uint32_t lo  = io_rd32(sc_mbox_out, 0x04u);
	uint32_t hi  = io_rd32(sc_mbox_out, 0x08u);
	uint32_t src = io_rd32(sc_mbox_out, 0x00u);
	io_wr32(sc_mbox_out, 0x0cu, 1u);
	if (out_src) *out_src = src;
	if (out_lo)  *out_lo  = lo;
	if (out_hi)  *out_hi  = hi;
	return true;
}

static void
sc_sblk_handle_mbox(struct sc_sblk *sb, uint8_t rty, uint16_t rfl, uint32_t hi)
{
	if (!sb->prepared)
		return;
	if (rty == SMSG_TYPE_OPEN) {
		if (!sb->open_replied) {
			sc_mbox_send(sb->ch, SMSG_TYPE_OPEN, SMSG_OPEN_FLAG, 0u);
			sb->open_replied = true;
			printf("sc2355: mbox ch=%u OPEN -> replied\n", sb->ch);
		}
		return;
	}
	if (rty == SMSG_TYPE_CMD && rfl == SBLK_CMD_INIT) {
		sc_mbox_send(sb->ch, SMSG_TYPE_DONE, SBLK_DONE_INIT, sb->cp_base);
		if (!sb->ready) {
			sb->ready = true;
			printf("sc2355: sblock ch=%u ready (cp=0x%06x hi=0x%08x)\n",
			    sb->ch, sb->cp_base, hi);
		}
		return;
	}
	if (rty == SMSG_TYPE_DONE && rfl == SBLK_DONE_INIT) {
		if (!sb->ready) {
			sb->ready = true;
			printf("sc2355: sblock ch=%u ready-done (cp=0x%06x hi=0x%08x)\n",
			    sb->ch, sb->cp_base, hi);
		}
		return;
	}
}

static void
sc_mbox_process(void)
{
	for (int i = 0; i < 64; i++) {
		uint32_t src = 0, lo = 0, hi = 0;
		if (!sc_mbox_pop(&src, &lo, &hi))
			break;
		uint8_t rch  = (uint8_t)(lo & 0xffu);
		uint8_t rty  = (uint8_t)((lo >> 8) & 0xffu);
		uint16_t rfl = (uint16_t)((lo >> 16) & 0xffffu);
		if (rch == SC_SIPC_CH_DATA0) {
			if (rty != SMSG_TYPE_EVENT)
				printf("sc2355: mbox rx ch=8 ty=%u fl=0x%04x hi=0x%08x\n", rty, rfl, hi);
			sc_sblk_handle_mbox(&sc_sb8, rty, rfl, hi);
		} else if (rch == SC_SIPC_CH_DATA1) {
			if (rty != SMSG_TYPE_EVENT)
				printf("sc2355: mbox rx ch=9 ty=%u fl=0x%04x hi=0x%08x\n", rty, rfl, hi);
			sc_sblk_handle_mbox(&sc_sb9, rty, rfl, hi);
		} else if (rch == SC_SIPC_CH_CMD && rty != SMSG_TYPE_EVENT) {
			sc_sblk_handle_mbox(&sc_sb7, rty, rfl, hi);
		} else if (rty != SMSG_TYPE_EVENT && rch != 5u) {
			printf("sc2355: mbox rx ch=%u ty=%u fl=0x%04x hi=0x%08x\n", rch, rty, rfl, hi);
		}
	}
}

static void
sc_mbox_drain(void)
{
	sc_mbox_process();
}

/* ---- SBLOCK helpers ---- */
static uint32_t
sc_sblk_prepare(struct sc_sblk *sb, uint8_t ch, uint32_t sm_off,
    uint32_t txn, uint32_t txsz, uint32_t rxn, uint32_t rxsz)
{
	vm_offset_t base = sc_smem + (vm_offset_t)sm_off;
	uint32_t cp_base = SC_SMEM_CP + sm_off;
	uint32_t tx_addr = cp_base + 0x60u;
	uint32_t rx_addr = tx_addr + txn * txsz;
	uint32_t data_end = rx_addr + rxn * rxsz;
	uint32_t r_txblks = data_end;
	uint32_t r_rxblks = r_txblks + txn * 8u;
	uint32_t p_txblks = r_rxblks + rxn * 8u;
	uint32_t p_rxblks = p_txblks + txn * 8u;
	uint32_t total = (p_rxblks + rxn * 8u) - cp_base;

	if (sb->prepared)
		return total;

	sb->ch = ch;
	sb->prepared = false;
	sb->ready = false;
	sb->open_replied = false;
	sb->sm_off = sm_off;
	sb->cp_base = cp_base;
	sb->txn = txn;
	sb->txsz = txsz;
	sb->rxn = rxn;
	sb->rxsz = rxsz;
	sb->r_txblks = r_txblks;
	sb->r_rxblks = r_rxblks;
	sb->p_txblks = p_txblks;
	sb->p_rxblks = p_rxblks;

	/* Zero only 96B header + descriptor tables (never stall 700ms zeroing 650KB payload!) */
	io_zero32(base, 0x60u);
	uint32_t desc_off = r_txblks - cp_base;
	io_zero32(base + (vm_offset_t)desc_off, ((total - desc_off) + 3u) & ~3u);

	/* Ring header (+0x00..+0x2c) */
	io_wr32(base, 0x00u, tx_addr);  io_wr32(base, 0x04u, txn);
	io_wr32(base, 0x08u, txsz);     io_wr32(base, 0x0cu, r_txblks);
	io_wr32(base, 0x10u, 0u);       io_wr32(base, 0x14u, 0u);
	io_wr32(base, 0x18u, rx_addr);  io_wr32(base, 0x1cu, rxn);
	io_wr32(base, 0x20u, rxsz);     io_wr32(base, 0x24u, r_rxblks);
	io_wr32(base, 0x28u, 0u);       io_wr32(base, 0x2cu, 0u);

	/* Pool header (+0x30..+0x5c) */
	io_wr32(base, 0x30u, tx_addr);  io_wr32(base, 0x34u, txn);
	io_wr32(base, 0x38u, txsz);     io_wr32(base, 0x3cu, p_txblks);
	io_wr32(base, 0x40u, 0u);       io_wr32(base, 0x44u, txn);
	io_wr32(base, 0x48u, rx_addr);  io_wr32(base, 0x4cu, rxn);
	io_wr32(base, 0x50u, rxsz);     io_wr32(base, 0x54u, p_rxblks);
	io_wr32(base, 0x58u, 0u);       io_wr32(base, 0x5cu, rxn);

	/* Populate free pool descriptors */
	for (uint32_t k = 0; k < txn; k++) {
		uint32_t off = (p_txblks - cp_base) + k * 8u;
		io_wr32(base, off,      tx_addr + k * txsz);
		io_wr32(base, off + 4u, txsz);
	}
	for (uint32_t k = 0; k < rxn; k++) {
		uint32_t off = (p_rxblks - cp_base) + k * 8u;
		io_wr32(base, off,      rx_addr + k * rxsz);
		io_wr32(base, off + 4u, rxsz);
	}
	sb->prepared = true;
	return total;
}

static bool
sc_sblk_open(struct sc_sblk *sb, uint8_t ch, uint32_t sm_off,
    uint32_t txn, uint32_t txsz, uint32_t rxn, uint32_t rxsz)
{
	uint32_t total = sc_sblk_prepare(sb, ch, sm_off, txn, txsz, rxn, rxsz);
	uint32_t cp_base = sb->cp_base;

	sc_mbox_process();
	sc_mbox_send(ch, SMSG_TYPE_OPEN, SMSG_OPEN_FLAG, 0u);
	bool sent_init = false;
	uint32_t last_lo = 0, last_hi = 0, rx_cnt = 0;

	for (int t = 0; t < 500; t++) {
		uint32_t src = 0, lo = 0, hi = 0;
		while (sc_mbox_pop(&src, &lo, &hi)) {
			uint8_t rch  = (uint8_t)(lo & 0xffu);
			uint8_t rty  = (uint8_t)((lo >> 8) & 0xffu);
			uint16_t rfl = (uint16_t)((lo >> 16) & 0xffffu);
			rx_cnt++;
			last_lo = lo;
			last_hi = hi;
			if (rch == ch && rty == SMSG_TYPE_CMD && rfl == SBLK_CMD_INIT) {
				sc_mbox_send(ch, SMSG_TYPE_DONE, SBLK_DONE_INIT, cp_base);
				sb->ready = true;
				printf("sc2355: sblock ch=%u ready (cp=0x%06x size=%u)\n", ch, cp_base, total);
				return true;
			}
			if (rch == ch && rty == SMSG_TYPE_OPEN && !sent_init) {
				sc_mbox_send(ch, SMSG_TYPE_CMD, SBLK_CMD_INIT, cp_base);
				sent_init = true;
			}
			if (rch == ch && rty == SMSG_TYPE_DONE && rfl == SBLK_DONE_INIT) {
				sb->ready = true;
				printf("sc2355: sblock ch=%u ready-ap (cp=0x%06x size=%u)\n", ch, cp_base, total);
				return true;
			}
		}
		sc_msleep(2);
	}
	printf("sc2355: sblock ch=%u init TIMEOUT (rx=%u last=0x%08x/0x%08x)\n", ch, rx_cnt, last_lo, last_hi);
	return false;
}

/* ---- SBUF ch=5 (WCN_LOG) to capture Cortex-M4 printf stream ---- */
static void
sc_sbuf_open_log(void)
{
	const uint8_t ch = 5u;
	const uint32_t sm_off = 0xc0000u;
	const uint32_t tx_sz = 4096u;
	const uint32_t rx_sz = 65536u;
	vm_offset_t base = sc_smem + (vm_offset_t)sm_off;
	uint32_t cp_base = SC_SMEM_CP + sm_off;
	uint32_t tx_addr = cp_base + 0x24u;
	uint32_t rx_addr = tx_addr + tx_sz;

	io_zero32(base, 0x24u);
	io_wr32(base, 0x00u, 1u);       /* ringnr */
	io_wr32(base, 0x04u, tx_addr);  /* txbuf_addr */
	io_wr32(base, 0x08u, tx_sz);    /* txbuf_size */
	io_wr32(base, 0x0cu, 0u);       /* txbuf_rdptr */
	io_wr32(base, 0x10u, 0u);       /* txbuf_wrptr */
	io_wr32(base, 0x14u, rx_addr);  /* rxbuf_addr */
	io_wr32(base, 0x18u, rx_sz);    /* rxbuf_size */
	io_wr32(base, 0x1cu, 0u);       /* rxbuf_rdptr */
	io_wr32(base, 0x20u, 0u);       /* rxbuf_wrptr */

	sc_mbox_drain();
	sc_mbox_send(ch, SMSG_TYPE_OPEN, SMSG_OPEN_FLAG, 0u);
	bool sent_init = false;
	for (int t = 0; t < 250; t++) {
		uint32_t src = 0, lo = 0, hi = 0;
		while (sc_mbox_pop(&src, &lo, &hi)) {
			uint8_t rch  = (uint8_t)(lo & 0xffu);
			uint8_t rty  = (uint8_t)((lo >> 8) & 0xffu);
			uint16_t rfl = (uint16_t)((lo >> 16) & 0xffffu);
			if (rch == ch && rty == SMSG_TYPE_CMD && rfl == SBLK_CMD_INIT) {
				sc_mbox_send(ch, SMSG_TYPE_DONE, SBLK_DONE_INIT, cp_base);
				sc_log_ready = true;
				sc_log_sm_off = sm_off;
				sc_log_rx_off = sm_off + 0x24u + tx_sz;
				sc_log_rx_sz = rx_sz;
				sc_log_rx_rd = 0u;
				printf("sc2355: sbuf ch=5 WCN_LOG ready (cp=0x%06x)\n", cp_base);
				return;
			}
			if (rch == ch && rty == SMSG_TYPE_OPEN && !sent_init) {
				sc_mbox_send(ch, SMSG_TYPE_CMD, SBLK_CMD_INIT, cp_base);
				sent_init = true;
			}
			if (rch == ch && rty == SMSG_TYPE_DONE && rfl == SBLK_DONE_INIT) {
				sc_log_ready = true;
				sc_log_sm_off = sm_off;
				sc_log_rx_off = sm_off + 0x24u + tx_sz;
				sc_log_rx_sz = rx_sz;
				sc_log_rx_rd = 0u;
				printf("sc2355: sbuf ch=5 WCN_LOG ready-ap (cp=0x%06x)\n", cp_base);
				return;
			}
		}
		sc_msleep(2);
	}
	printf("sc2355: sbuf ch=5 WCN_LOG timeout\n");
}

static void
sc_dump_m4_log(const char *tag, bool quiet)
{
	if (!sc_log_ready)
		return;
	vm_offset_t hdr = sc_smem + (vm_offset_t)sc_log_sm_off;
	uint32_t wr = io_rd32(hdr, 0x20u);
	if (quiet) {
		sc_log_rx_rd = wr;
		io_wr32(hdr, 0x1cu, wr);
		return;
	}
	uint32_t rd = sc_log_rx_rd;
	uint32_t avail = wr - rd;
	printf("sc2355: M4LOG[%s] rd=%u wr=%u avail=%u\n", tag, rd, wr, avail);
	if (avail == 0u || avail > sc_log_rx_sz) {
		if (avail > sc_log_rx_sz)
			rd = wr - sc_log_rx_sz;
		else
			return;
	}
	/* Dump up to last 640 bytes of flushed ring so M4S> unflushed tail always fits! */
	uint32_t n = wr - rd;
	if (n > 640u) {
		rd = wr - 640u;
		n = 640u;
	}
	char line[128];
	uint32_t lp = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t pos = (rd + i) % sc_log_rx_sz;
		uint8_t c = *(volatile uint8_t *)(sc_smem + (vm_offset_t)(sc_log_rx_off + pos));
		if (c == '\n' || c == '\r' || c == '\0') {
			if (lp >= 8u && !(line[0] == '~' && line[1] == '~')) {
				line[lp] = '\0';
				printf("sc2355: M4> %s\n", line);
			}
			lp = 0;
		} else if (c >= 0x20u && c < 0x7fu && lp < sizeof(line) - 1u) {
			line[lp++] = (char)c;
		}
	}
	if (lp >= 6u) {
		line[lp] = '\0';
		printf("sc2355: M4> %s\n", line);
	}
	sc_log_rx_rd = wr;
	io_wr32(hdr, 0x1cu, wr);

	/* Also dump ALL non-empty slots in M4's 32-slot WCN_LOG staging ring (r10=0x001a3f94, idx=0x001a3f8c) */
	vm_offset_t stg = ml_io_map(0x871a3000ULL, 0x2000u);
	if (stg) {
		uint8_t sidx = *(volatile uint8_t *)(stg + 0xf8cu);
		printf("sc2355: M4STG cur_idx=%u\n", sidx);
		for (uint32_t k = 0; k < 32u; k++) {
			uint32_t slot = (sidx + k) & 0x1fu;
			uint32_t soff = 0xf94u + slot * 12u;
			uint32_t sptr = io_rd32(stg, soff);
			uint32_t slen = io_rd32(stg, soff + 8u) & 0xffffu;
			uint32_t sp_off = sptr & 0x00ffffffu;
			if (slen == 0u || slen > 1024u || sp_off < 0x00100000u || sp_off >= 0x00240000u)
				continue;
			printf("sc2355: M4STG[%u] ptr=0x%08x len=%u\n", slot, sptr, slen);
			vm_offset_t sb = ml_io_map(0x87000000ULL + (uint64_t)(sp_off & ~0xfffu), 0x2000u);
			if (!sb)
				continue;
			uint32_t boff = sp_off & 0xfffu;
			lp = 0;
			for (uint32_t i = 0; i < slen; i++) {
				uint8_t c = *(volatile uint8_t *)(sb + (vm_offset_t)(boff + i));
				if (c == '\n' || c == '\r' || c == '\0') {
					if (lp >= 6u && !(line[0] == '~' && line[1] == '~')) {
						line[lp] = '\0';
						printf("sc2355: M4S> %s\n", line);
					}
					lp = 0;
				} else if (c >= 0x20u && c < 0x7fu && lp < sizeof(line) - 1u) {
					line[lp++] = (char)c;
				}
			}
			if (lp >= 6u) {
				line[lp] = '\0';
				printf("sc2355: M4S> %s\n", line);
			}
		}
	}
}

static bool
sc_sblk_tx(struct sc_sblk *sb, const uint8_t *data, uint32_t len)
{
	if (!sb->ready || len == 0 || len > sb->txsz)
		return false;

	vm_offset_t base = sc_smem + (vm_offset_t)sb->sm_off;

	/* Wait briefly if TX pool is temporarily empty */
	uint32_t p_rd = 0, p_wr = 0;
	for (int tries = 0; tries < 50; tries++) {
		p_rd = io_rd32(base, 0x40u);
		p_wr = io_rd32(base, 0x44u);
		if (p_rd != p_wr)
			break;
		sc_mbox_drain();
		sc_msleep(2);
	}
	if (p_rd == p_wr)
		return false;

	uint32_t pidx = p_rd % sb->txn;
	uint32_t p_off = (sb->p_txblks - sb->cp_base) + pidx * 8u;
	uint32_t baddr = io_rd32(base, p_off);
	if (baddr < sb->cp_base + 0x60u || baddr >= sb->cp_base + 0x60u + sb->txn * sb->txsz)
		baddr = sb->cp_base + 0x60u + pidx * sb->txsz;

	io_copy_to(base + (vm_offset_t)(baddr - sb->cp_base), data, len);

	uint32_t tx_wr = io_rd32(base, 0x14u);
	uint32_t ridx = tx_wr % sb->txn;
	uint32_t r_off = (sb->r_txblks - sb->cp_base) + ridx * 8u;
	io_wr32(base, r_off,      baddr);
	io_wr32(base, r_off + 4u, len);

	io_wr32(base, 0x40u, p_rd + 1u);
	io_wr32(base, 0x14u, tx_wr + 1u);
	sc_mbox_send(sb->ch, SMSG_TYPE_EVENT, SBLK_NOTIFY_RECV, 0u);
	return true;
}

static bool
sc_sblk_rx_pop(struct sc_sblk *sb, uint8_t *out, uint32_t max_len, uint32_t *out_len)
{
	if (!sb->ready)
		return false;

	vm_offset_t base = sc_smem + (vm_offset_t)sb->sm_off;
	uint32_t rx_rd = io_rd32(base, 0x28u);
	uint32_t rx_wr = io_rd32(base, 0x2cu);
	if (rx_rd == rx_wr)
		return false;

	uint32_t ridx = rx_rd % sb->rxn;
	uint32_t r_off = (sb->r_rxblks - sb->cp_base) + ridx * 8u;
	uint32_t ra = io_rd32(base, r_off);
	uint32_t rl = io_rd32(base, r_off + 4u);

	uint32_t cp_min = sb->cp_base + 0x60u;
	uint32_t cp_max = sb->r_txblks;
	uint32_t copy_len = 0;
	if (ra >= cp_min && ra < cp_max && rl > 0) {
		copy_len = rl < max_len ? rl : max_len;
		io_copy_from(out, base + (vm_offset_t)(ra - sb->cp_base), copy_len);
	}

	/* Return RX block to pool */
	uint32_t p_rd = io_rd32(base, 0x58u);
	uint32_t p_wr = io_rd32(base, 0x5cu);
	uint32_t pidx = p_wr % sb->rxn;
	uint32_t p_off = (sb->p_rxblks - sb->cp_base) + pidx * 8u;
	io_wr32(base, p_off,      ra);
	io_wr32(base, p_off + 4u, sb->rxsz);
	io_wr32(base, 0x5cu, p_wr + 1u);
	io_wr32(base, 0x28u, rx_rd + 1u);
	/* Match sipc-core.ko sblock_release (0x9b04): only notify peer when pool transitions 0 -> 1 */
	if (((p_wr + 1u) - p_rd) == 1u)
		sc_mbox_send(sb->ch, SMSG_TYPE_EVENT, SBLK_NOTIFY_RELEASE, 0u);

	*out_len = copy_len;
	return true;
}

/* ---- Frequency helper ---- */
static uint16_t
sc_chan_to_freq(uint8_t ch)
{
	if (ch >= 1u && ch <= 13u)
		return (uint16_t)(2407u + (uint16_t)ch * 5u);
	if (ch == 14u)
		return 2484u;
	if (ch >= 36u && ch <= 177u)
		return (uint16_t)(5000u + (uint16_t)ch * 5u);
	return 2412u;
}

static uint8_t
sc_freq_to_chan(uint16_t freq)
{
	if (freq >= 2412u && freq <= 2472u)
		return (uint8_t)((freq - 2407u) / 5u);
	if (freq == 2484u)
		return 14u;
	if (freq >= 5180u && freq <= 5885u)
		return (uint8_t)((freq - 5000u) / 5u);
	return 1u;
}

/* ---- RX pool refill on SBLOCK ch=8 (WIFI_DATA0) ---- */
static void
sc_refill_rx_list(const uint32_t *slots, uint32_t count)
{
	if (!sc_sb8.ready || count == 0)
		return;
	/* Exact format from mm_do_addr_buf (0x2fd98) + sc2355_mm_buffer_alloc (0x307f8):
	 *   +0: 0x0c, +1: 0x00, +2: count (<=52), +3..: count * 5-byte LE M4 PA (ap_pa & 0xf0ffffff) */
	uint32_t idx = 0;
	while (idx < count) {
		uint32_t batch = (count - idx) > 52u ? 52u : (count - idx);
		uint8_t pkt[3 + 52 * 5];
		pkt[0] = 0x0cu;
		pkt[1] = 0x00u;
		pkt[2] = (uint8_t)batch;
		for (uint32_t i = 0; i < batch; i++) {
			uint32_t slot = slots[idx + i] % SC_RX_SLOT_COUNT;
			uint32_t buf_off = SC_RX_POOL_OFF + slot * SC_RX_SLOT_SIZE;
			io_zero32(sc_wifibuf + (vm_offset_t)buf_off, 64u);
			uint64_t m4_pa = SC_AP_TO_M4_PA(SC_WIFIBUF_PA + (uint64_t)buf_off);
			uint32_t off = 3u + i * 5u;
			pkt[off + 0u] = (uint8_t)(m4_pa & 0xffu);
			pkt[off + 1u] = (uint8_t)((m4_pa >> 8) & 0xffu);
			pkt[off + 2u] = (uint8_t)((m4_pa >> 16) & 0xffu);
			pkt[off + 3u] = (uint8_t)((m4_pa >> 24) & 0xffu);
			pkt[off + 4u] = (uint8_t)((m4_pa >> 32) & 0xffu);
		}
		sc_sblk_tx(&sc_sb8, pkt, 3u + batch * 5u);
		idx += batch;
	}
}

static void
sc_refill_rx_slots(uint32_t first_slot, uint32_t count)
{
	while (count > 0) {
		uint32_t batch = count > 52u ? 52u : count;
		uint32_t slots[52];
		for (uint32_t i = 0; i < batch; i++)
			slots[i] = (first_slot + i) % SC_RX_SLOT_COUNT;
		sc_refill_rx_list(slots, batch);
		first_slot += batch;
		count -= batch;
	}
}

/* ---- Forward declarations ---- */
static bool sc_tx_eth_locked(const uint8_t *eth, uint32_t eth_len, bool is_special);
static int  sc_cmd_sync(uint8_t ctx, uint8_t cid, const uint8_t *pay, uint32_t pay_len,
    uint8_t *rsp_out, uint32_t *rsp_len_io, uint32_t timeout_ms);
static int  sc_install_key(uint8_t idx, bool pairwise, const uint8_t *mac,
    const uint8_t *seq, uint8_t cipher, const uint8_t *key, uint8_t key_len);

/* ---- Beacon / ProbeResp parser (EVT_MGMT_FRAME = 0x83) ---- */
static void
sc_handle_mgmt_frame(const uint8_t *buf, uint32_t len)
{
	/* 12B sprd_cmd_hdr + 12B evt_mgmt_frame + 24B 802.11 hdr + 12B fixed params = 60B */
	if (len < 60u)
		return;
	uint8_t ch = buf[13];
	int8_t rssi = (int8_t)buf[14];
	uint16_t flen = (uint16_t)buf[22] | ((uint16_t)buf[23] << 8);
	if (24u + (uint32_t)flen > len)
		flen = (uint16_t)(len - 24u);
	if (flen < 36u)
		return;

	const uint8_t *f = buf + 24;
	uint8_t fc0 = f[0];
	/* Only Beacon (0x80) or Probe Response (0x50) */
	if (fc0 != 0x80u && fc0 != 0x50u)
		return;

	const uint8_t *bssid = f + 16;
	uint16_t bi  = (uint16_t)f[32] | ((uint16_t)f[33] << 8);
	uint16_t cap = (uint16_t)f[34] | ((uint16_t)f[35] << 8);
	const uint8_t *ies = f + 36;
	uint32_t ie_len = (uint32_t)flen - 36u;
	if (ie_len > HAKIOS_STA_ELEMENTS_MOST)
		ie_len = HAKIOS_STA_ELEMENTS_MOST;

	/* Parse SSID and DS Channel from IEs */
	uint8_t ssid[32];
	uint8_t ssid_len = 0;
	uint32_t pos = 0;
	while (pos + 2u <= ie_len) {
		uint8_t id = ies[pos];
		uint8_t el = ies[pos + 1u];
		if (pos + 2u + el > ie_len)
			break;
		if (id == 0u && el <= 32u) {
			ssid_len = el;
			if (el > 0)
				memcpy(ssid, ies + pos + 2u, el);
		} else if (id == 3u && el == 1u && ies[pos + 2u] >= 1u && ies[pos + 2u] <= 14u) {
			ch = ies[pos + 2u];
		}
		pos += 2u + el;
	}

	/* Find existing BSSID slot or allocate new */
	uint32_t slot = sc_bss_cnt;
	for (uint32_t i = 0; i < sc_bss_cnt; i++) {
		if (memcmp(sc_bss[i].bssid, bssid, 6) == 0) {
			slot = i;
			break;
		}
	}
	if (slot == sc_bss_cnt) {
		if (sc_bss_cnt >= SC_BSS_MAX)
			return;
		sc_bss_cnt++;
		bzero(&sc_bss[slot], sizeof(sc_bss[slot]));
		memcpy(sc_bss[slot].bssid, bssid, 6);
	}
	struct hakios_sta_bss *b = &sc_bss[slot];
	if (ssid_len > 0 || b->ssid_length == 0) {
		b->ssid_length = ssid_len;
		if (ssid_len > 0)
			memcpy(b->ssid, ssid, ssid_len);
	}
	b->frequency = sc_chan_to_freq(ch);
	b->rssi = (int16_t)rssi;
	b->beacon_interval = bi;
	b->capability = cap;
	b->age_ms = 0;
	b->elements_length = (uint16_t)ie_len;
	memcpy(b->elements, ies, ie_len);
}

/* ---- Process a single SBLOCK ch=7 (CMD/EVT) message (called under sc_lock) ---- */
static void
sc_handle_ch7_pkt(const uint8_t *buf, uint32_t len)
{
	if (len < 12u)
		return;
	uint8_t htype = buf[0] & 7u;
	uint8_t cid   = buf[1];

	if (htype == SPRD_TYPE_CMD) {
		if (sc_rsp_waiting && cid == sc_rsp_expect_cid) {
			sc_rsp_status = (int8_t)buf[8];
			sc_rsp_len = len < sizeof(sc_rsp_buf) ? len : (uint32_t)sizeof(sc_rsp_buf);
			memcpy(sc_rsp_buf, buf, sc_rsp_len);
			sc_rsp_got = true;
		} else if (cid != CMD_TX_DATA) {
			printf("sc2355: ch7 unsolicited cmd rsp cid=0x%02x st=%d len=%u\n", cid, (int)(int8_t)buf[8], len);
		}
		return;
	}

	if (htype == SPRD_TYPE_EVT) {
		switch (cid) {
		case EVT_MGMT_FRAME:
			sc_handle_mgmt_frame(buf, len);
			break;
		case EVT_SCAN_DONE:
			sc_scan_done = true;
			break;
		case EVT_CONNECT:
			/* cmdevt_report_connect_evt: +12 status(0=ok, 2=roam_ok, else fail with code at +14) */
			printf("sc2355: EVT_CONNECT len=%u bytes=%02x %02x %02x %02x %02x %02x %02x %02x\n",
			    len,
			    len > 12u ? buf[12] : 0u, len > 13u ? buf[13] : 0u,
			    len > 14u ? buf[14] : 0u, len > 15u ? buf[15] : 0u,
			    len > 16u ? buf[16] : 0u, len > 17u ? buf[17] : 0u,
			    len > 18u ? buf[18] : 0u, len > 19u ? buf[19] : 0u);
			if (len > 12u && (buf[12] == 0u || buf[12] == 2u))
				sc_conn_status = 0;
			else
				sc_conn_status = (len > 14u) ? (int)buf[14] : -1;
			sc_conn_got = true;
			break;
		case EVT_DISCONNECT:
			printf("sc2355: EVT_DISCONNECT len=%u reason=%u\n", len, len > 12u ? buf[12] : 0u);
			if (sc_phase == HAKIOS_STA_JOINED) {
				sc_phase = HAKIOS_STA_IDLE;
				sc_wpa_active = false;
				sc_wpa_done = false;
				sc_last_error = ECONNRESET;
				sc_pending_lost = true;
			}
			break;
		case EVT_STA_LUT_INDEX:
			if (len >= 21u) {
				sc_sta_lut_idx = buf[14];
				sc_sta_lut_valid = true;
				printf("sc2355: EVT_STA_LUT action=%u idx=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
				    buf[13], buf[14], buf[15], buf[16], buf[17], buf[18], buf[19], buf[20]);
			}
			break;
		default:
			break;
		}
	}
}

/* ---- Handle one received Ethernet frame (EAPOL or data) ---- */
static void
sc_deliver_eth(const uint8_t *eth, uint32_t eth_len)
{
	if (eth_len < 14u || eth_len > HAKIOS_NET_FRAME_MAX)
		return;

	uint16_t etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
	if (etype == 0x888eu && sc_wpa_active) {
		sc_rx_eapol++;
		uint8_t reply[LX_WPA_REPLY_MOST];
		unsigned reply_len = 0;
		const char *why = NULL;
		int rc = lx_wpa_message(&sc_wpa, eth + 14, eth_len - 14u, reply, &reply_len, &why);
		printf("sc2355: EAPOL rx len=%u -> rc=%d reply=%u (%s)\n",
		    eth_len - 14u, rc, reply_len, why ? why : "ok");
		if (rc == LX_WPA_BAD) {
			sc_wpa_failed = true;
			return;
		}
		if ((rc == LX_WPA_ANSWER || rc == LX_WPA_KEYS || rc == LX_WPA_GROUP) && reply_len > 0 && reply_len <= 256u) {
			uint8_t eapol_eth[14 + LX_WPA_REPLY_MOST];
			memcpy(eapol_eth + 0, sc_wpa.peer, 6);
			memcpy(eapol_eth + 6, sc_wpa.own, 6);
			eapol_eth[12] = 0x88u;
			eapol_eth[13] = 0x8eu;
			memcpy(eapol_eth + 14, reply, reply_len);
			sc_tx_eth_locked(eapol_eth, 14u + reply_len, true);
		}
		if (rc == LX_WPA_KEYS) {
			/* Install PTK (pairwise=1, idx=0, CCMP) and GTK (pairwise=0, idx=group_index) */
			uint8_t zero_seq[16];
			bzero(zero_seq, sizeof(zero_seq));
			uint8_t gseq[16];
			bzero(gseq, sizeof(gseq));
			memcpy(gseq, sc_wpa.group_counter, 8);
			sc_install_key(0u, true, sc_wpa.peer, zero_seq, SPRD_CIPHER_CCMP, sc_wpa.pairwise, 16u);
			uint8_t gc = (sc_wpa.group_length == 32u) ? SPRD_CIPHER_TKIP : sc_group_cipher;
			sc_install_key((uint8_t)sc_wpa.group_index, false, sc_wpa.peer, gseq, gc,
			    sc_wpa.group, (uint8_t)sc_wpa.group_length);
			sc_wpa_done = true;
			printf("sc2355: WPA2 PTK+GTK installed (gidx=%u glen=%u gc=%u)!\n",
			    sc_wpa.group_index, sc_wpa.group_length, gc);
		} else if (rc == LX_WPA_GROUP) {
			uint8_t gseq[16];
			bzero(gseq, sizeof(gseq));
			memcpy(gseq, sc_wpa.group_counter, 8);
			uint8_t gc = (sc_wpa.group_length == 32u) ? SPRD_CIPHER_TKIP : sc_group_cipher;
			sc_install_key((uint8_t)sc_wpa.group_index, false, sc_wpa.peer, gseq, gc,
			    sc_wpa.group, (uint8_t)sc_wpa.group_length);
		}
		return;
	}

	if (sc_phase == HAKIOS_STA_JOINED) {
		sc_rx_pkts++;
		if (sc_rx_pkts <= 16u)
			printf("sc2355: RX eth#%u etype=0x%04x len=%u\n", sc_rx_pkts, etype, eth_len);
		/* Queue into static ring; drained to hakios_net_input() OUTSIDE sc_lock in sc2355_net_poll() */
		uint32_t next_tail = (sc_rxq_tail + 1u) % SC_RXQ_SLOTS;
		if (next_tail != sc_rxq_head) {
			memcpy(sc_rxq_buf[sc_rxq_tail], eth, eth_len);
			sc_rxq_len[sc_rxq_tail] = eth_len;
			sc_rxq_tail = next_tail;
		}
	}
}

/* ---- Process one RX MSDU buffer (single or multi-MSDU packed, 28B rx_msdu_desc + Ethernet frame) ---- */
static void
sc_parse_rx_msdu(const uint8_t *buf, uint32_t total_len)
{
	if (total_len < 28u)
		return;
	uint8_t msdu_off  = buf[1];
	uint16_t msdu_len = (uint16_t)buf[2] | ((uint16_t)buf[3] << 8);
	if (msdu_off >= 28u && (uint32_t)msdu_off + (uint32_t)msdu_len <= total_len && msdu_len >= 14u) {
		sc_deliver_eth(buf + msdu_off, msdu_len);
	}
}

static unsigned
sc_parse_rx_buf(const uint8_t *buf, uint32_t total_len, bool allow_multi)
{
	if (total_len < 28u)
		return 0;
	unsigned cnt = 0;
	uint8_t mcnt = (allow_multi && buf[8] >= 2u && buf[8] <= 32u) ? buf[8] : 1u;
	uint32_t moff = 0u;
	for (uint8_t mi = 0; mi < mcnt && moff + 28u <= total_len; mi++) {
		const uint8_t *m = buf + moff;
		uint32_t mlen = (uint32_t)m[1] + ((uint32_t)m[2] | ((uint32_t)m[3] << 8));
		sc_parse_rx_msdu(m, total_len - moff);
		cnt++;
		if (mcnt == 1u)
			break;
		uint32_t step = (mlen + 0x23u) & ~7u;
		if (step < 28u)
			break;
		moff += step;
	}
	return cnt;
}

/* ---- Drain SBLOCK ch=7, ch=8, ch=9 (returns number of data frames processed) ---- */
static unsigned
sc_poll_rings(void)
{
	unsigned handled = 0;
	sc_mbox_process();

	/* Drain ch=7 CMD/EVT */
	for (int i = 0; i < 32; i++) {
		uint32_t rl = 0;
		if (!sc_sblk_rx_pop(&sc_sb7, sc_rx7_tmp, sizeof(sc_rx7_tmp), &rl))
			break;
		if (rl >= 12u)
			sc_handle_ch7_pkt(sc_rx7_tmp, rl);
	}

	/* Drain ch=8 DATA0 and ch=9 DATA1 (handles SPRD_TYPE_DATA=2, DATA_SPECIAL=3, ADDR=4) */
	struct sc_sblk *data_sbs[2] = { &sc_sb8, &sc_sb9 };
	static uint32_t rx_dbg_cnt = 0;
	const uint64_t tx_base = SC_WIFIBUF_PA;
	const uint64_t tx_end  = tx_base + (uint64_t)SC_TX_SLOT_COUNT * SC_TX_SLOT_SIZE;
	const uint64_t rx_base = SC_WIFIBUF_PA + SC_RX_POOL_OFF;
	const uint64_t rx_end  = rx_base + (uint64_t)SC_RX_SLOT_COUNT * SC_RX_SLOT_SIZE;
	for (int s = 0; s < 2; s++) {
		struct sc_sblk *dsb = data_sbs[s];
		for (int i = 0; i < 32 && dsb->ready; i++) {
			uint32_t rl = 0;
			if (!sc_sblk_rx_pop(dsb, sc_rx8_tmp, sizeof(sc_rx8_tmp), &rl))
				break;
			if (rl < 4u)
				continue;
			uint8_t htype = sc_rx8_tmp[0] & 7u;
			if (rx_dbg_cnt < 12u) {
				rx_dbg_cnt++;
				printf("sc2355: rx ch=%u len=%u ht=%u b=%02x %02x %02x %02x %02x %02x %02x %02x\n",
				    dsb->ch, rl, htype,
				    sc_rx8_tmp[0], sc_rx8_tmp[1], sc_rx8_tmp[2], sc_rx8_tmp[3],
				    rl > 4u ? sc_rx8_tmp[4] : 0u, rl > 5u ? sc_rx8_tmp[5] : 0u,
				    rl > 6u ? sc_rx8_tmp[6] : 0u, rl > 7u ? sc_rx8_tmp[7] : 0u);
			}
			if (htype == SPRD_TYPE_ADDR) {
				if ((sc_rx8_tmp[0] & 0x08u) != 0u && rl >= 8u) {
					/* sc2355_mm_mh_data_event_process (0x30b80):
					 *   +7 = tlv_cnt, TLVs start at +8:
					 *   tlv_type==0 (mm_buffer_unlink): +0=0, +1=cnt, +2..=cnt*5B LE M4 PA
					 *   tlv_type==1/2/3: 2B event */
					static uint32_t rx0c_dbg = 0;
					if (rx0c_dbg < 8u) {
						rx0c_dbg++;
						printf("sc2355: rx0c len=%u tlv=%u b8=%02x %02x %02x %02x %02x %02x %02x\n",
						    rl, sc_rx8_tmp[7],
						    rl > 8u ? sc_rx8_tmp[8] : 0u, rl > 9u ? sc_rx8_tmp[9] : 0u,
						    rl > 10u ? sc_rx8_tmp[10] : 0u, rl > 11u ? sc_rx8_tmp[11] : 0u,
						    rl > 12u ? sc_rx8_tmp[12] : 0u, rl > 13u ? sc_rx8_tmp[13] : 0u,
						    rl > 14u ? sc_rx8_tmp[14] : 0u);
					}
					uint8_t tlv_cnt = sc_rx8_tmp[7];
					uint32_t pos = 8u;
					uint32_t refill_slots[64];
					uint32_t refill_n = 0;
					for (uint8_t t = 0; t < tlv_cnt && pos + 2u <= rl; t++) {
						uint8_t ttype = sc_rx8_tmp[pos];
						if (ttype == 0u) {
							uint8_t cnt = sc_rx8_tmp[pos + 1u];
							for (uint8_t k = 0; k < cnt && (pos + 2u + (uint32_t)(k + 1u) * 5u) <= rl; k++) {
								const uint8_t *p = sc_rx8_tmp + pos + 2u + (uint32_t)k * 5u;
								uint64_t m4 = (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
								    ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32);
								uint64_t ap_pa = SC_M4_TO_AP_PA(m4);
								if (ap_pa >= rx_base && ap_pa < rx_end) {
									uint32_t slot = (uint32_t)((ap_pa - rx_base) / SC_RX_SLOT_SIZE);
									io_copy_from(sc_rx_eth_tmp,
									    sc_wifibuf + (vm_offset_t)(ap_pa - SC_WIFIBUF_PA), 1676u);
									/* mm_buffer_unlink (0x30f4c..0x30f6c): 0x1c (28B) prefix before rx_msdu_desc;
									 * byte[0x1d] = offset from buffer start, byte[0x1e..0x1f] = eth_len. */
									uint8_t  dm_off = sc_rx_eth_tmp[0x1du];
									uint16_t dm_len = (uint16_t)sc_rx_eth_tmp[0x1eu] | ((uint16_t)sc_rx_eth_tmp[0x1fu] << 8);
									if (dm_off >= 0x1cu && (uint32_t)dm_off + (uint32_t)dm_len <= 1676u && dm_len >= 14u) {
										sc_deliver_eth(sc_rx_eth_tmp + dm_off, dm_len);
										handled++;
									} else {
										handled += sc_parse_rx_buf(sc_rx_eth_tmp, 1676u, true);
									}
									if (refill_n < 64u)
										refill_slots[refill_n++] = slot;
								}
							}
							pos += 2u + (uint32_t)cnt * 5u;
						} else {
							pos += 2u;
						}
					}
					if (refill_n > 0u)
						sc_refill_rx_list(refill_slots, refill_n);
				} else if ((sc_rx8_tmp[0] & 0x08u) == 0u && rl >= 7u) {
					/* sc2355_tx_free_sipc_data (0x50b1c): +3..4=cnt, +7..=cnt*5B LE M4 PA */
					uint16_t cnt = (uint16_t)sc_rx8_tmp[3] | ((uint16_t)sc_rx8_tmp[4] << 8);
					for (uint16_t k = 0; k < cnt && (7u + (uint32_t)(k + 1u) * 5u) <= rl; k++) {
						const uint8_t *p = sc_rx8_tmp + 7u + (uint32_t)k * 5u;
						uint64_t m4 = (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
						    ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32);
						uint64_t ap_pa = SC_M4_TO_AP_PA(m4);
						if (ap_pa >= tx_base && ap_pa < tx_end) {
							uint32_t slot = (uint32_t)((ap_pa - tx_base) / SC_TX_SLOT_SIZE);
							sc_tx_busy[slot] = false;
							sc_tx_free_cnt++;
						}
					}
				}
			} else if ((htype == SPRD_TYPE_DATA || htype == 3u) && rl >= 28u) {
				handled += sc_parse_rx_buf(sc_rx8_tmp, rl, htype == SPRD_TYPE_DATA);
			}
		}
	}
	/* Keep last 32KB in WCN_LOG ring so we can inspect M4 tail on any timeout */
	if (sc_log_ready) {
		vm_offset_t lhdr = sc_smem + (vm_offset_t)sc_log_sm_off;
		uint32_t wr = io_rd32(lhdr, 0x20u);
		if (wr - sc_log_rx_rd > 32768u) {
			sc_log_rx_rd = wr - 32768u;
			io_wr32(lhdr, 0x1cu, sc_log_rx_rd);
		}
	}
	return handled;
}

/* ---- Synchronous SC2355 command over SBLOCK ch=7 ---- */
static int
sc_cmd_sync(uint8_t ctx, uint8_t cid, const uint8_t *pay, uint32_t pay_len,
    uint8_t *rsp_out, uint32_t *rsp_len_io, uint32_t timeout_ms)
{
	if (!sc_sb7.ready || 12u + pay_len > sc_sb7.txsz)
		return ENXIO;

	lck_mtx_lock(&sc_cmd_lock);
	uint8_t *pkt = sc_cmd_tx_tmp;
	uint32_t total = 12u + pay_len;
	bzero(pkt, 12);
	pkt[0] = (uint8_t)(SPRD_TYPE_CMD | SPRD_COMMON_RSP | ctx);
	pkt[1] = cid;
	pkt[2] = (uint8_t)(total & 0xffu);
	pkt[3] = (uint8_t)((total >> 8) & 0xffu);
	if (pay_len > 0 && pay != NULL)
		memcpy(pkt + 12, pay, pay_len);

	lck_mtx_lock(&sc_lock);
	sc_rsp_waiting = true;
	sc_rsp_expect_cid = cid;
	sc_rsp_got = false;
	sc_rsp_status = -1;
	sc_rsp_len = 0;
	bool sent = sc_sblk_tx(&sc_sb7, pkt, total);
	lck_mtx_unlock(&sc_lock);

	if (!sent) {
		lck_mtx_lock(&sc_lock);
		sc_rsp_waiting = false;
		lck_mtx_unlock(&sc_lock);
		lck_mtx_unlock(&sc_cmd_lock);
		return EIO;
	}

	uint32_t elapsed = 0;
	bool nudged = false;
	while (elapsed < timeout_ms) {
		lck_mtx_lock(&sc_lock);
		sc_poll_rings();
		bool done = sc_rsp_got;
		if (!done && !nudged && elapsed >= 500u) {
			vm_offset_t b7 = sc_smem + (vm_offset_t)sc_sb7.sm_off;
			if (io_rd32(b7, 0x10u) != io_rd32(b7, 0x14u)) {
				sc_mbox_send(SC_SIPC_CH_CMD, SMSG_TYPE_EVENT, SBLK_NOTIFY_RECV, 0u);
				nudged = true;
			}
		}
		lck_mtx_unlock(&sc_lock);
		if (done)
			break;
		sc_msleep(2);
		elapsed += 2u;
	}

	lck_mtx_lock(&sc_lock);
	sc_rsp_waiting = false;
	bool got = sc_rsp_got;
	int8_t st = sc_rsp_status;
	uint32_t rlen = sc_rsp_len;
	if (got && rsp_out != NULL && rsp_len_io != NULL) {
		uint32_t cp = rlen < *rsp_len_io ? rlen : *rsp_len_io;
		memcpy(rsp_out, sc_rsp_buf, cp);
		*rsp_len_io = cp;
	}
	lck_mtx_unlock(&sc_lock);
	lck_mtx_unlock(&sc_cmd_lock);

	if (!got) {
		vm_offset_t b7 = sc_smem + (vm_offset_t)sc_sb7.sm_off;
		vm_offset_t b8 = sc_smem + (vm_offset_t)sc_sb8.sm_off;
		uint32_t a364 = sc_ap_apb ? io_rd32(sc_ap_apb, 0x364u) : 0u;
		uint32_t a34c = sc_ap_apb ? io_rd32(sc_ap_apb, 0x34cu) : 0u;
		printf("sc2355: cmd 0x%02x TIMEOUT tx=%u/%u rx=%u/%u ptx=%u/%u sb8rx=%u/%u mbox14=0x%08x out14=0x%08x a364=0x%08x a34c=0x%08x\n",
		    cid, io_rd32(b7, 0x10u), io_rd32(b7, 0x14u), io_rd32(b7, 0x28u), io_rd32(b7, 0x2cu),
		    io_rd32(b7, 0x40u), io_rd32(b7, 0x44u),
		    sc_sb8.ready ? io_rd32(b8, 0x28u) : 0u, sc_sb8.ready ? io_rd32(b8, 0x2cu) : 0u,
		    io_rd32(sc_mbox_in, 0x14u), io_rd32(sc_mbox_out, 0x14u), a364, a34c);
		static bool dumped_to = false;
		if (!dumped_to) {
			dumped_to = true;
			sc_dump_m4_log("timeout", false);
		}
		return ETIMEDOUT;
	}
	if (st != 0)
		printf("sc2355: cmd 0x%02x rsp status=%d rlen=%u\n", cid, (int)st, rlen);
	return (st == 0 || (cid == CMD_DOWNLOAD_INI && st == 1)) ? 0 : EIO;
}

/* ---- Install PTK/GTK via CMD_KEY (0x0e) ---- */
static int
sc_install_key(uint8_t idx, bool pairwise, const uint8_t *mac,
    const uint8_t *seq, uint8_t cipher, const uint8_t *key, uint8_t key_len)
{
	/* sc2355_add_key_data: +0 subcmd=3, +1 key_index, +2 pairwise, +3..8 mac, +9..24 seq, +25 cipher, +26 key_len, +27 key */
	uint8_t pay[64];
	bzero(pay, sizeof(pay));
	pay[0] = 3u; /* SUBCMD_ADD */
	pay[1] = idx;
	pay[2] = pairwise ? 1u : 0u;
	if (mac != NULL)
		memcpy(pay + 3, mac, 6);
	if (seq != NULL)
		memcpy(pay + 9, seq, 16);
	pay[25] = cipher;
	pay[26] = key_len;
	if (key != NULL && key_len <= 32u)
		memcpy(pay + 27, key, key_len);

	/* Send directly without re-entering sc_cmd_lock if called from EAPOL handler */
	uint8_t pkt[12 + 64];
	uint32_t total = 12u + 27u + (uint32_t)key_len;
	bzero(pkt, 12);
	pkt[0] = (uint8_t)(SPRD_TYPE_CMD | SPRD_COMMON_RSP | (uint8_t)(sc_ctx_id << 5));
	pkt[1] = CMD_KEY;
	pkt[2] = (uint8_t)(total & 0xffu);
	pkt[3] = (uint8_t)((total >> 8) & 0xffu);
	memcpy(pkt + 12, pay, 27u + (uint32_t)key_len);
	return sc_sblk_tx(&sc_sb7, pkt, total) ? 0 : EIO;
}

/* Match sprd_tx_filter_packet (sprd_wlan_combo.ko 0x3eea4):
 * EAPOL (0x888e), ARP (0x0806), DHCP (UDP 67/68), and DNS (UDP 53) go via CMD_TX_DATA (ch=7). */
static bool
sc_is_cmd_data_frame(const uint8_t *eth, uint32_t eth_len)
{
	if (eth_len < 14u)
		return false;
	uint16_t etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
	if (etype == 0x888eu || etype == 0x0806u)
		return true;
	if (etype == 0x0800u && eth_len >= 14u + 20u + 8u) {
		uint8_t ihl = (uint8_t)((eth[14] & 0x0fu) * 4u);
		if (eth[23] == 17u && ihl >= 20u && eth_len >= 14u + (uint32_t)ihl + 8u) {
			uint32_t u = 14u + (uint32_t)ihl;
			uint16_t sp = (uint16_t)(((uint16_t)eth[u] << 8) | eth[u + 1u]);
			uint16_t dp = (uint16_t)(((uint16_t)eth[u + 2u] << 8) | eth[u + 3u]);
			if (sp == 53u || dp == 53u || sp == 67u || sp == 68u || dp == 67u || dp == 68u)
				return true;
		}
	} else if (etype == 0x86ddu && eth_len >= 14u + 40u + 8u && eth[20] == 17u) {
		uint16_t sp = (uint16_t)(((uint16_t)eth[54] << 8) | eth[55]);
		uint16_t dp = (uint16_t)(((uint16_t)eth[56] << 8) | eth[57]);
		if (sp == 53u || dp == 53u)
			return true;
	}
	return false;
}

/* ---- TX Ethernet frame: EAPOL/ARP/DHCP/DNS via CMD_TX_DATA (ch=7), normal TCP/UDP via DMA on ch=8 ---- */
static bool
sc_tx_eth_locked(const uint8_t *eth, uint32_t eth_len, bool is_special)
{
	if (eth_len < 14u || eth_len > HAKIOS_NET_FRAME_MAX)
		return false;

	uint16_t etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
	bool use_cmd = is_special || sc_is_cmd_data_frame(eth, eth_len) || !sc_sb8.ready;
	uint8_t *p = sc_tx_frame_tmp;
	bool ok = false;

	if (use_cmd) {
		/* EAPOL/ARP/DHCP/DNS: CMD_TX_DATA (0x48) on SBLOCK ch=7
		 * Exact format from sc2355_xmit_data2cmd_wq + sc2355_hif_fill_msdu_dscr */
		if (!sc_sb7.ready)
			return false;
		uint32_t total = 12u + 5u + 11u + eth_len;
		if (total > sc_sb7.txsz)
			return false;
		bzero(p, 12);
		p[0] = (uint8_t)(SPRD_TYPE_CMD | SPRD_COMMON_RSP | (uint8_t)(sc_ctx_id << 5));
		p[1] = CMD_TX_DATA;
		p[2] = (uint8_t)(total & 0xffu);
		p[3] = (uint8_t)((total >> 8) & 0xffu);
		p[12] = 0x00u; p[13] = 0x00u; p[14] = 0x00u; p[15] = 0x00u; p[16] = 0x80u;
		uint8_t *d = p + 17;
		bzero(d, 11);
		d[0] = (uint8_t)(sc_ctx_id << 5);
		d[1] = 11u;
		d[2] = (etype == 0x0806u) ? 4u : 0u;
		d[3] = (uint8_t)(eth_len & 0xffu);
		d[4] = (uint8_t)((eth_len >> 8) & 0xffu);
		d[6] = sc_sta_lut_valid ? sc_sta_lut_idx : 6u;
		memcpy(d + 11, eth, eth_len);
		ok = sc_sblk_tx(&sc_sb7, p, total);
	} else {
		/* Normal data (TCP/UDP/ICMP/IPv6): DMA TX on SBLOCK ch=8
		 * Exact format from sc2355_sipc_hif_tx_list (0x4f96c) + sipc_skb_to_tx_buf (0x540c0) */
		uint32_t slot = sc_tx_cursor;
		for (uint32_t i = 0; i < SC_TX_SLOT_COUNT; i++) {
			uint32_t cand = (sc_tx_cursor + i) % SC_TX_SLOT_COUNT;
			if (!sc_tx_busy[cand]) {
				slot = cand;
				break;
			}
		}
		sc_tx_cursor = (slot + 1u) % SC_TX_SLOT_COUNT;
		uint32_t buf_off = slot * SC_TX_SLOT_SIZE;
		uint64_t ap_pa = SC_WIFIBUF_PA + (uint64_t)buf_off;
		uint64_t m4_pa = SC_AP_TO_M4_PA(ap_pa);

		/* Write [5B LE m4_pa][11B tx_msdu_dscr][eth] into TX DMA slot */
		p[0] = (uint8_t)(m4_pa & 0xffu);
		p[1] = (uint8_t)((m4_pa >> 8) & 0xffu);
		p[2] = (uint8_t)((m4_pa >> 16) & 0xffu);
		p[3] = (uint8_t)((m4_pa >> 24) & 0xffu);
		p[4] = (uint8_t)((m4_pa >> 32) & 0xffu);
		uint8_t *d = p + 5;
		bzero(d, 11);
		d[0] = (uint8_t)((sc_ctx_id << 5) | SPRD_TYPE_DATA); /* matches sc2355_hif_fill_msdu_dscr 29558 */
		d[1] = 11u;
		d[2] = 0u;
		d[3] = (uint8_t)(eth_len & 0xffu);
		d[4] = (uint8_t)((eth_len >> 8) & 0xffu);
		d[6] = sc_sta_lut_valid ? sc_sta_lut_idx : 6u;
		memcpy(d + 11, eth, eth_len);
		io_copy_to(sc_wifibuf + (vm_offset_t)buf_off, p, 16u + eth_len);

		/* 12-byte TX addr descriptor on SBLOCK ch=8 (4faf4..4fe1c) */
		uint8_t hdr[12];
		hdr[0] = (uint8_t)((sc_ctx_id << 5) | 0x14u); /* SPRD_TYPE_ADDR(4) | SPRD_COMMON_RSP(0x10) | ctx */
		hdr[1] = 0x07u;
		hdr[2] = 0x80u;
		hdr[3] = 1u;
		hdr[4] = 0u;
		hdr[5] = 0u;
		hdr[6] = 0u;
		hdr[7]  = p[0];
		hdr[8]  = p[1];
		hdr[9]  = p[2];
		hdr[10] = p[3];
		hdr[11] = p[4];
		ok = sc_sblk_tx(&sc_sb8, hdr, sizeof(hdr));
		if (ok)
			sc_tx_busy[slot] = true;
	}

	if (ok) {
		sc_tx_pkts++;
		if (sc_tx_pkts <= 24u)
			printf("sc2355: TX eth#%u etype=0x%04x len=%u cmd=%d\n",
			    sc_tx_pkts, etype, eth_len, use_cmd ? 1 : 0);
	}
	return ok;
}

/* ---- Network link callbacks (hakios.net.h) ---- */
static bool
sc2355_net_tx(mbuf_t packet, size_t length)
{
	if (length < 14u || length > HAKIOS_NET_FRAME_MAX)
		return false;
	lck_mtx_lock(&sc_lock);
	bool ok = false;
	if (sc_phase == HAKIOS_STA_JOINED && mbuf_copydata(packet, 0, length, sc_net_tx_tmp) == 0)
		ok = sc_tx_eth_locked(sc_net_tx_tmp, (uint32_t)length, false);
	lck_mtx_unlock(&sc_lock);
	return ok;
}

static unsigned
sc2355_net_poll(void)
{
	lck_mtx_lock(&sc_lock);
	unsigned n = sc_poll_rings();
	bool lost = sc_pending_lost;
	sc_pending_lost = false;
	static uint32_t poll_ticks = 0, last_tx = 0, last_rx = 0;
	if ((++poll_ticks % 1000u) == 0u && (sc_tx_pkts != last_tx || sc_rx_pkts != last_rx)) {
		last_tx = sc_tx_pkts;
		last_rx = sc_rx_pkts;
		printf("sc2355: stats tx=%u rx=%u free=%u lut=%u(%d)\n",
		    sc_tx_pkts, sc_rx_pkts, sc_tx_free_cnt, sc_sta_lut_idx, sc_sta_lut_valid ? 1 : 0);
	}
	while (sc_rxq_head != sc_rxq_tail) {
		uint32_t flen = sc_rxq_len[sc_rxq_head];
		memcpy(sc_rx_deliver_tmp, sc_rxq_buf[sc_rxq_head], flen);
		sc_rxq_head = (sc_rxq_head + 1u) % SC_RXQ_SLOTS;
		lck_mtx_unlock(&sc_lock);
		hakios_net_input(sc_rx_deliver_tmp, flen);
		lck_mtx_lock(&sc_lock);
	}
	lck_mtx_unlock(&sc_lock);
	if (lost) {
		hakios_net_link_state(false);
		hakios_sta_lost(ECONNRESET);
	}
	return n;
}

static struct hakios_net_link sc2355_net_link = {
	.name     = "sc2355",
	.unit     = 0,
	.wireless = true,
	.up       = false,
	.transmit = sc2355_net_tx,
	.poll     = sc2355_net_poll,
};

/* ---- Modbus CRC16 (exact nibble table from sprd_wlan_combo.ko .rodata+0x12b40) ---- */
static uint16_t
sc_ini_crc16(const uint8_t *buf, uint32_t len)
{
	static const uint16_t tbl[16] = {
		0x0000, 0xcc01, 0xd801, 0x1400, 0xf001, 0x3c00, 0x2800, 0xe401,
		0xa001, 0x6c00, 0x7800, 0xb401, 0x5000, 0x9c01, 0x8801, 0x4400
	};
	uint16_t crc = 0xffffu;
	for (uint32_t i = 0; i < len; i++) {
		uint8_t b = buf[i];
		uint16_t t = tbl[(b ^ crc) & 0xfu] ^ (crc >> 4);
		crc = (uint16_t)(tbl[(t ^ (b >> 4)) & 0xfu] ^ (t >> 4));
	}
	return crc;
}

static int
sc_download_ini_sec(uint32_t sec_num, const uint8_t *data, uint32_t len)
{
	if (len == 0 || len > 1600u)
		return EINVAL;
	/* cmdevt_download_ini: +0..3 u32 sec_num (byte 0 = sec_num, bytes 1..3 = 0), +4.. data[len], +4+len u16 crc16 */
	static uint8_t ini_pay[1620];
	bzero(ini_pay, 4);
	ini_pay[0] = (uint8_t)sec_num;
	memcpy(ini_pay + 4, data, len);
	uint16_t crc = sc_ini_crc16(data, len);
	ini_pay[4u + len]     = (uint8_t)(crc & 0xffu);
	ini_pay[4u + len + 1] = (uint8_t)((crc >> 8) & 0xffu);
	int err = sc_cmd_sync(0u, CMD_DOWNLOAD_INI, ini_pay, 6u + len, NULL, NULL, 2000u);
	printf("sc2355: CMD_DOWNLOAD_INI sec=%u len=%u crc=0x%04x err=%d\n", sec_num, len, crc, err);
	return err;
}

static void
sc_download_ini_all(void)
{
	/* Check merl_wifi_conf_t staged at 0x87378000 (SC_SMEM_PA + 0x138000): Major=3, Minor=0 */
	static uint8_t conf[5044];
	io_copy_from(conf, sc_smem + 0x138000u, sizeof(conf));
	uint16_t maj = (uint16_t)conf[0] | ((uint16_t)conf[1] << 8);
	uint16_t min = (uint16_t)conf[2] | ((uint16_t)conf[3] << 8);
	uint32_t rf_len = (uint32_t)conf[0x724] | ((uint32_t)conf[0x725] << 8) |
	    ((uint32_t)conf[0x726] << 16) | ((uint32_t)conf[0x727] << 24);
	printf("sc2355: ini blob ver=%u.%u rf_len=%u\n", maj, min, rf_len);
	if (maj == 0u || maj > 10u || rf_len > 1500u)
		return;
	(void)sc_download_ini_sec(1u, conf + 0,      356u);
	(void)sc_download_ini_sec(2u, conf + 356u,   1472u);
	if (rf_len > 0u)
		(void)sc_download_ini_sec(3u, conf + 0x728u, rf_len);
	(void)sc_download_ini_sec(4u, conf + 3332u,  3u);
}

/* ---- Station ops (hakios.sta.h) ---- */
static int
sc_sta_power(bool on)
{
	if (on == sc_powered)
		return 0;

	if (on) {
		sc_wcn_ensure_awake(true);
		if (sc_vif_opened) {
			/* VIF + SBLOCK ch=8/9 + 64 RX DMA slots stay open across soft power toggles;
			 * calling CMD_CLOSE/CMD_OPEN tears down M4's RX pool & SBLOCK state. */
			lck_mtx_lock(&sc_lock);
			sc_powered = true;
			sc_phase = HAKIOS_STA_IDLE;
			lck_mtx_unlock(&sc_lock);
			printf("sc2355: power ON (reusing open STA ctx_id=%u)\n", sc_ctx_id);
			return 0;
		}
		/* Pre-init SBLOCK ch=8 (WIFI_DATA0) & ch=9 (WIFI_DATA1) SMEM BEFORE CMD_OPEN!
		 * Cortex-M4 opens ch=8 (and ch=9) concurrently INSIDE CMD_OPEN and waits in
		 * smsg_ch.c:sbuf_wait for AP to complete the SBLOCK handshake via mailbox. */
		if (!sc_sb8.prepared) {
			(void)sc_sblk_prepare(&sc_sb8, SC_SIPC_CH_DATA0, 0x10000u, 64u, 1664u, 256u, 1664u);
			sc_mbox_send(SC_SIPC_CH_DATA0, SMSG_TYPE_OPEN, SMSG_OPEN_FLAG, 0u);
		}
		if (!sc_sb9.prepared) {
			(void)sc_sblk_prepare(&sc_sb9, SC_SIPC_CH_DATA1, 0x98000u, 64u, 1664u, 8u, 1664u);
			sc_mbox_send(SC_SIPC_CH_DATA1, SMSG_TYPE_OPEN, SMSG_OPEN_FLAG, 0u);
		}

		/* Quietly mark current WCN_LOG position right before CMD_OPEN (0 delay!) */
		sc_dump_m4_log("pre-OPEN", true);

		/* CMD_OPEN is sent with ctx=0 (common=0x10) and returns the assigned ctx_id in rsp[12]! */
		uint8_t open_pay[8];
		open_pay[0] = 1u; /* SPRD_MODE_STATION */
		open_pay[1] = 0u;
		memcpy(open_pay + 2, sc_mac, 6);
		uint8_t open_rsp[32];
		uint32_t open_rlen = sizeof(open_rsp);
		/* Open STA on ctx_id=0 (matches M4 [0][RSP_CMD][3: WIFI_CMD_OPEN_DEV]) */
		sc_ctx_id = 0u;
		int err = sc_cmd_sync(0u, CMD_OPEN, open_pay, 8u, open_rsp, &open_rlen, 4000u);
		if (err == 0 && open_rlen >= 12u) {
			uint16_t plen = (uint16_t)open_rsp[2] | ((uint16_t)open_rsp[3] << 8);
			uint8_t c_hdr = (uint8_t)(open_rsp[0] >> 5);
			uint8_t c_pay = (plen >= 13u && open_rlen >= 13u) ? open_rsp[12] : 0u;
			if (c_pay >= 1u && c_pay <= 7u)
				sc_ctx_id = c_pay;
			else
				sc_ctx_id = c_hdr;
		}
		printf("sc2355: CMD_OPEN err=%d rlen=%u ctx_id=%u sb8=%d sb9=%d\n",
		    err, open_rlen, sc_ctx_id, sc_sb8.ready ? 1 : 0, sc_sb9.ready ? 1 : 0);
		if (err != 0) {
			sc_dump_m4_log("after-OPEN-fail", false);
			return err;
		}

		/* Finish any trailing ch=8/ch=9 handshake if M4 opened them right after CMD_OPEN rsp */
		for (int w = 0; w < 50 && (!sc_sb8.ready || !sc_sb9.ready); w++) {
			lck_mtx_lock(&sc_lock);
			sc_poll_rings();
			lck_mtx_unlock(&sc_lock);
			sc_msleep(2);
		}
		/* Forbid BTWF deep sleep AFTER CMD_OPEN */
		sc_wcn_ensure_awake(true);
		/* Refill 64 RX DMA buffers on SBLOCK ch=8 (verified M4 PA = ap_pa & 0xf0ffffff) */
		if (sc_sb8.ready && !sc_sb8_refilled) {
			lck_mtx_lock(&sc_lock);
			sc_sb8_refilled = true;
			sc_refill_rx_slots(0u, 64u);
			lck_mtx_unlock(&sc_lock);
			printf("sc2355: refilled 64 RX DMA slots on ch=8 (ap=0x%08x m4=0x%08x)\n",
			    (uint32_t)(SC_WIFIBUF_PA + SC_RX_POOL_OFF),
			    (uint32_t)SC_AP_TO_M4_PA(SC_WIFIBUF_PA + SC_RX_POOL_OFF));
		}

		lck_mtx_lock(&sc_lock);
		sc_vif_opened = true;
		sc_powered = true;
		sc_phase = HAKIOS_STA_IDLE;
		lck_mtx_unlock(&sc_lock);
		return 0;
	} else {
		lck_mtx_lock(&sc_lock);
		bool was_joined = (sc_phase == HAKIOS_STA_JOINED);
		sc_phase = HAKIOS_STA_OFF;
		sc_wpa_active = false;
		sc_wpa_done = false;
		sc_powered = false;
		sc_bss_cnt = 0u;
		lck_mtx_unlock(&sc_lock);
		if (was_joined)
			hakios_net_link_state(false);

		/* Soft power OFF: disconnect cleanly without CMD_CLOSE so M4 SBLOCK ch=8/9
		 * and the 64 posted RX DMA buffers remain valid when Wi-Fi is toggled back ON. */
		if (sc_vif_opened) {
			uint8_t disc_pay[2] = { 3u, 0u }; /* WLAN_REASON_DEAUTH_LEAVING */
			(void)sc_cmd_sync((uint8_t)(sc_ctx_id << 5), CMD_DISCONNECT, disc_pay, 2u, NULL, NULL, 1500u);
		}
		printf("sc2355: power OFF (soft disconnect, ctx_id=%u kept open)\n", sc_ctx_id);
		return 0;
	}
}

static int
sc_sta_scan(const struct hakios_sta_scan *what)
{
	if (!sc_powered) {
		int e = sc_sta_power(true);
		if (e != 0)
			return e;
	}

	lck_mtx_lock(&sc_lock);
	sc_scan_done = false;
	enum hakios_sta_phase prev = sc_phase;
	if (sc_phase == HAKIOS_STA_IDLE)
		sc_phase = HAKIOS_STA_SCANNING;
	lck_mtx_unlock(&sc_lock);

	/* CMD_SCAN: +0 u32 channels, +4 u32 flags, +8 u16 ssid_len, +10 ssid[], +10+ssid_len u16 n_5g, u16 ch_5g[] */
	static const uint16_t def_5g[] = { 36u, 40u, 44u, 48u, 149u, 153u, 157u, 161u, 165u };
	uint8_t pay[128];
	bzero(pay, sizeof(pay));
	uint32_t chmask = 0x1fffu; /* ch 1..13 */
	uint16_t ch5g[16];
	uint16_t n5g = 0;
	if (what != NULL && what->frequency_count > 0) {
		uint32_t m = 0;
		for (uint32_t i = 0; i < what->frequency_count && i < 64u; i++) {
			uint8_t ch = sc_freq_to_chan(what->frequencies[i]);
			if (ch >= 1u && ch <= 14u)
				m |= (1u << (ch - 1u));
			else if (ch >= 36u && ch <= 165u && n5g < 16u)
				ch5g[n5g++] = ch;
		}
		if (m != 0 || n5g > 0)
			chmask = m;
	} else {
		n5g = (uint16_t)(sizeof(def_5g) / sizeof(def_5g[0]));
		memcpy(ch5g, def_5g, sizeof(def_5g));
	}
	pay[0] = (uint8_t)(chmask & 0xffu);
	pay[1] = (uint8_t)((chmask >> 8) & 0xffu);
	pay[2] = (uint8_t)((chmask >> 16) & 0xffu);
	pay[3] = (uint8_t)((chmask >> 24) & 0xffu);

	uint16_t slen = 0;
	if (what != NULL && what->ssid_length > 0 && what->ssid_length <= 32u) {
		/* SC2355 SSID list format: [len_byte, ssid_bytes...] */
		slen = (uint16_t)(what->ssid_length + 1u);
		pay[8]  = (uint8_t)(slen & 0xffu);
		pay[9]  = (uint8_t)((slen >> 8) & 0xffu);
		pay[10] = what->ssid_length;
		memcpy(pay + 11, what->ssid, what->ssid_length);
	}
	uint32_t off5 = 10u + (uint32_t)slen;
	pay[off5]     = (uint8_t)(n5g & 0xffu);
	pay[off5 + 1] = (uint8_t)((n5g >> 8) & 0xffu);
	for (uint16_t i = 0; i < n5g; i++) {
		pay[off5 + 2u + i * 2u]     = (uint8_t)(ch5g[i] & 0xffu);
		pay[off5 + 2u + i * 2u + 1] = (uint8_t)((ch5g[i] >> 8) & 0xffu);
	}
	uint32_t pay_len = off5 + 2u + (uint32_t)n5g * 2u;

	int err = sc_cmd_sync((uint8_t)(sc_ctx_id << 5), CMD_SCAN, pay, pay_len, NULL, NULL, 2000u);
	printf("sc2355: CMD_SCAN chmask=0x%x n5g=%u err=%d\n", chmask, n5g, err);
	if (err == 0) {
		lck_mtx_lock(&sc_lock);
		if (what == NULL || what->frequency_count == 0 || sc_bss_cnt >= SC_BSS_MAX - 8u)
			sc_bss_cnt = 0;
		lck_mtx_unlock(&sc_lock);
		for (uint32_t ms = 0; ms < 4000u; ms += 10u) {
			lck_mtx_lock(&sc_lock);
			sc_poll_rings();
			bool done = sc_scan_done;
			lck_mtx_unlock(&sc_lock);
			if (done)
				break;
			sc_msleep(10);
		}
	}

	lck_mtx_lock(&sc_lock);
	if (sc_phase == HAKIOS_STA_SCANNING)
		sc_phase = prev;
	uint32_t found = sc_bss_cnt;
	static uint32_t scan_log_cnt = 0;
	scan_log_cnt++;
	printf("sc2355: scan#%u done=%d found=%u APs\n", scan_log_cnt, sc_scan_done ? 1 : 0, found);
	if (scan_log_cnt == 1u) {
		for (uint32_t i = 0; i < found && i < 12u; i++) {
			char s[33];
			uint32_t l = sc_bss[i].ssid_length < 32u ? sc_bss[i].ssid_length : 32u;
			memcpy(s, sc_bss[i].ssid, l);
			s[l] = '\0';
			printf("sc2355:   AP[%u] ch=%u rssi=%d ssid=\"%s\"\n",
			    i, sc_freq_to_chan(sc_bss[i].frequency), sc_bss[i].rssi, s);
		}
	}
	lck_mtx_unlock(&sc_lock);
	return err;
}

static void
sc_sta_heard(void (*each)(const struct hakios_sta_bss *bss, void *context), void *context)
{
	lck_mtx_lock(&sc_lock);
	uint32_t n = sc_bss_cnt;
	for (uint32_t i = 0; i < n; i++) {
		struct hakios_sta_bss copy = sc_bss[i];
		lck_mtx_unlock(&sc_lock);
		each(&copy, context);
		lck_mtx_lock(&sc_lock);
	}
	lck_mtx_unlock(&sc_lock);
}

/* Detect group cipher from AP RSN IE (element ID 48) */
static uint8_t
sc_detect_group_cipher(const struct hakios_sta_bss *b)
{
	uint32_t pos = 0;
	while (pos + 2u <= b->elements_length) {
		uint8_t id = b->elements[pos];
		uint8_t el = b->elements[pos + 1u];
		if (pos + 2u + el > b->elements_length)
			break;
		if (id == 48u && el >= 6u) {
			/* RSN: +2..3 version(1), +4..6 OUI(00:0f:ac), +7 group cipher suite type */
			uint8_t gc = b->elements[pos + 7u];
			if (gc == 2u)
				return SPRD_CIPHER_TKIP;
			if (gc == 4u)
				return SPRD_CIPHER_CCMP;
		}
		pos += 2u + el;
	}
	return SPRD_CIPHER_CCMP;
}

static int
sc_sta_leave(void)
{
	lck_mtx_lock(&sc_lock);
	bool was_joined = (sc_phase == HAKIOS_STA_JOINED);
	sc_phase = sc_powered ? HAKIOS_STA_IDLE : HAKIOS_STA_OFF;
	sc_wpa_active = false;
	sc_wpa_done = false;
	lck_mtx_unlock(&sc_lock);

	if (was_joined)
		hakios_net_link_state(false);

	uint8_t pay[2] = { 3u, 0u }; /* WLAN_REASON_DEAUTH_LEAVING */
	(void)sc_cmd_sync((uint8_t)(sc_ctx_id << 5), CMD_DISCONNECT, pay, 2u, NULL, NULL, 1500u);
	return 0;
}

static int
sc_sta_join(const struct hakios_sta_join *what)
{
	if (what == NULL || what->ssid_length == 0 || what->ssid_length > 32u)
		return EINVAL;
	if (!sc_powered) {
		int e = sc_sta_power(true);
		if (e != 0)
			return e;
	}

	/* Locate target BSS in scan cache; scan once if not found */
	struct hakios_sta_bss target;
	bool found = false;
	for (int attempt = 0; attempt < 2 && !found; attempt++) {
		lck_mtx_lock(&sc_lock);
		int16_t best_rssi = -128;
		bool want_bssid = (what->bssid[0] | what->bssid[1] | what->bssid[2] |
		    what->bssid[3] | what->bssid[4] | what->bssid[5]) != 0;
		for (uint32_t i = 0; i < sc_bss_cnt; i++) {
			const struct hakios_sta_bss *b = &sc_bss[i];
			if (want_bssid && memcmp(b->bssid, what->bssid, 6) != 0)
				continue;
			if (b->ssid_length == what->ssid_length &&
			    memcmp(b->ssid, what->ssid, what->ssid_length) == 0) {
				if (!found || b->rssi > best_rssi) {
					target = *b;
					best_rssi = b->rssi;
					found = true;
				}
			}
		}
		lck_mtx_unlock(&sc_lock);
		if (!found && attempt == 0) {
			struct hakios_sta_scan s;
			bzero(&s, sizeof(s));
			memcpy(s.ssid, what->ssid, what->ssid_length);
			s.ssid_length = what->ssid_length;
			(void)sc_sta_scan(&s);
		}
	}
	if (!found) {
		lck_mtx_lock(&sc_lock);
		sc_last_error = ENOENT;
		lck_mtx_unlock(&sc_lock);
		return ENOENT;
	}

	uint8_t ch = sc_freq_to_chan(target.frequency);
	bool is_wpa2 = (what->security == HAKIOS_STA_WPA2_PSK);
	uint8_t gc = is_wpa2 ? sc_detect_group_cipher(&target) : SPRD_CIPHER_NONE;

	/* Prepare WPA2 4-way handshake state if needed */
	lck_mtx_lock(&sc_lock);
	sc_phase = HAKIOS_STA_JOINING;
	sc_cur_bss = target;
	sc_last_error = 0;
	sc_conn_got = false;
	sc_conn_status = -1;
	sc_wpa_active = false;
	sc_wpa_done = false;
	sc_wpa_failed = false;
	sc_group_cipher = gc;
	lck_mtx_unlock(&sc_lock);

	if (is_wpa2) {
		bzero(&sc_wpa, sizeof(sc_wpa));
		if (what->passphrase_length > 0) {
			lx_wpa_pmk(what->passphrase, what->passphrase_length,
			    what->ssid, what->ssid_length, sc_wpa.pmk);
		} else {
			memcpy(sc_wpa.pmk, what->pmk, 32);
		}
		memcpy(sc_wpa.own, sc_mac, 6);
		memcpy(sc_wpa.peer, target.bssid, 6);
		read_random(sc_wpa.own_nonce, 32);

		/* Standard 22-byte WPA2-PSK CCMP RSN IE */
		static const uint8_t rsn_tmpl[22] = {
			0x30, 0x14, 0x01, 0x00,
			0x00, 0x0f, 0xac, 0x04, /* group cipher: CCMP (0x04) or TKIP (0x02) */
			0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, /* pairwise: CCMP */
			0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, /* AKM: PSK */
			0x00, 0x00
		};
		memcpy(sc_rsn_ie, rsn_tmpl, sizeof(rsn_tmpl));
		sc_rsn_ie[7] = (gc == SPRD_CIPHER_TKIP) ? 0x02u : 0x04u;
		sc_rsn_ie_len = sizeof(rsn_tmpl);
		sc_wpa.rsn = sc_rsn_ie;
		sc_wpa.rsn_length = sc_rsn_ie_len;
		sc_wpa_active = true;

		/* Send RSN IE via CMD_SET_IE (0x19, type=3 SPRD_IE_ASSOCREQ) BEFORE CMD_CONNECT! */
		uint8_t ie_pay[3 + 24];
		ie_pay[0] = 3u;
		ie_pay[1] = (uint8_t)(sc_rsn_ie_len & 0xffu);
		ie_pay[2] = (uint8_t)((sc_rsn_ie_len >> 8) & 0xffu);
		memcpy(ie_pay + 3, sc_rsn_ie, sc_rsn_ie_len);
		int ie_err = sc_cmd_sync((uint8_t)(sc_ctx_id << 5), CMD_SET_IE, ie_pay, 3u + sc_rsn_ie_len, NULL, NULL, 2000u);
		printf("sc2355: CMD_SET_IE(RSN len=%u) err=%d\n", sc_rsn_ie_len, ie_err);
	}

	/* Build 82-byte struct cmd_connect (verified from sprd_cfg80211_connect: bit7 0x80 = valid flag!) */
	uint8_t cpay[82];
	bzero(cpay, sizeof(cpay));
	if (is_wpa2) {
		cpay[0]  = 2u;                                  /* NL80211_WPA_VERSION_2 */
		cpay[12] = (uint8_t)(SPRD_CIPHER_CCMP | 0x80u); /* 0x84 pairwise CCMP */
		cpay[13] = (uint8_t)(gc | 0x80u);               /* 0x84 CCMP or 0x83 TKIP */
		cpay[14] = (uint8_t)(2u | 0x80u);               /* 0x82 WPA2-PSK */
	} else {
		cpay[12] = 0x80u;
		cpay[13] = 0x80u;
		cpay[14] = 0x80u;
	}
	memcpy(cpay + 4, target.bssid, 6);
	cpay[10] = ch;
	cpay[11] = 0u; /* NL80211_AUTHTYPE_OPEN_SYSTEM */
	cpay[17] = what->ssid_length;
	memcpy(cpay + 50, what->ssid, what->ssid_length);

	int err = sc_cmd_sync((uint8_t)(sc_ctx_id << 5), CMD_CONNECT, cpay, sizeof(cpay), NULL, NULL, 3000u);
	printf("sc2355: CMD_CONNECT ch=%u sec=%u wpa2=%d gc=%u pwlen=%u pmk=%02x%02x%02x%02x err=%d\n",
	    ch, (unsigned)what->security, is_wpa2 ? 1 : 0, gc, (unsigned)what->passphrase_length,
	    sc_wpa.pmk[0], sc_wpa.pmk[1], sc_wpa.pmk[2], sc_wpa.pmk[3], err);
	if (err != 0)
		goto fail;

	/* Wait up to 8s for EVT_CONNECT */
	for (uint32_t ms = 0; ms < 8000u; ms += 10u) {
		lck_mtx_lock(&sc_lock);
		sc_poll_rings();
		bool got = sc_conn_got;
		int st = sc_conn_status;
		lck_mtx_unlock(&sc_lock);
		if (got) {
			if (st != 0) {
				err = ECONNREFUSED;
				goto fail;
			}
			break;
		}
		sc_msleep(10);
	}
	if (!sc_conn_got) {
		err = ETIMEDOUT;
		goto fail;
	}

	/* If WPA2-PSK, wait up to 6s for 4-way handshake */
	if (is_wpa2) {
		for (uint32_t ms = 0; ms < 6000u; ms += 5u) {
			lck_mtx_lock(&sc_lock);
			sc_poll_rings();
			bool ok = sc_wpa_done;
			bool bad = sc_wpa_failed;
			lck_mtx_unlock(&sc_lock);
			if (ok)
				break;
			if (bad) {
				err = EAUTH;
				goto fail;
			}
			sc_msleep(5);
		}
		if (!sc_wpa_done) {
			printf("sc2355: WPA2 handshake timeout (eapol_rx=%u)\n", sc_rx_eapol);
			err = EAUTH;
			goto fail;
		}
	}

	lck_mtx_lock(&sc_lock);
	sc_phase = HAKIOS_STA_JOINED;
	sc_last_error = 0;
	bzero(sc_tx_busy, sizeof(sc_tx_busy));
	sc_tx_cursor = 0;
	sc_rxq_head = sc_rxq_tail = 0;
	lck_mtx_unlock(&sc_lock);
	hakios_net_link_state(true);
	printf("sc2355: JOINED ch=%u rssi=%d!\n", ch, target.rssi);
	return 0;

fail:
	lck_mtx_lock(&sc_lock);
	sc_phase = HAKIOS_STA_IDLE;
	sc_wpa_active = false;
	sc_last_error = err;
	lck_mtx_unlock(&sc_lock);
	return err;
}

static void
sc_sta_state(struct hakios_sta_state *out)
{
	bzero(out, sizeof(*out));
	lck_mtx_lock(&sc_lock);
	out->phase = sc_phase;
	out->bss = sc_cur_bss;
	out->last_error = sc_last_error;
	lck_mtx_unlock(&sc_lock);
}

static unsigned
sc_sta_channels(struct hakios_sta_channel *out, unsigned most)
{
	static const uint8_t ch5[] = { 36u, 40u, 44u, 48u, 149u, 153u, 157u, 161u, 165u };
	unsigned n = 0;
	for (uint8_t ch = 1u; ch <= 13u && n < most; ch++) {
		out[n].frequency = sc_chan_to_freq(ch);
		out[n].flags = 0;
		n++;
	}
	for (unsigned i = 0; i < sizeof(ch5) && n < most; i++) {
		out[n].frequency = sc_chan_to_freq(ch5[i]);
		out[n].flags = 0;
		n++;
	}
	return n;
}

static struct hakios_sta_ops sc2355_sta_ops = {
	.power    = sc_sta_power,
	.scan     = sc_sta_scan,
	.heard    = sc_sta_heard,
	.join     = sc_sta_join,
	.leave    = sc_sta_leave,
	.state    = sc_sta_state,
	.channels = sc_sta_channels,
};

/* ---- Deferred bring-up thread ---- */
static void
sc2355_bringup_thread(__unused void *param, __unused wait_result_t wr)
{
	/* Map Unisoc hardware mailbox, SIPC SMEM, and shared Wi-Fi DMA pool (Device/NC) */
	sc_mbox_in  = ml_io_map(SC_MBOX_IN_PA,  0x1000u);
	sc_mbox_out = ml_io_map(SC_MBOX_OUT_PA, 0x1000u);
	sc_smem     = ml_io_map(SC_SMEM_PA,     SC_SMEM_SIZE);
	sc_wifibuf  = ml_io_map(SC_WIFIBUF_PA,  SC_WIFIBUF_SIZE);
	sc_ap_apb   = ml_io_map(0x64000000ULL,  0x3000u);
	sc_wcn_ensure_awake(true);
	if (!sc_mbox_in || !sc_mbox_out || !sc_smem || !sc_wifibuf) {
		printf("sc2355: ml_io_map failed\n");
		return;
	}

	/* Ensure mailbox IRQs stay masked (we poll cleanly) */
	io_wr32(sc_mbox_out, 0x10u, 0u);
	io_wr32(sc_mbox_in,  0x1cu, io_rd32(sc_mbox_in,  0x1cu) | 7u);
	io_wr32(sc_mbox_out, 0x1cu, io_rd32(sc_mbox_out, 0x1cu) | 7u);

	/* 0. Open SBUF ch=5 (WCN_LOG) so Cortex-M4 printf stream is captured */
	sc_sbuf_open_log();

	/* 1. Open SBLOCK ch=7 (WIFI_CMD: tx=4x2048, rx=8x2048) */
	if (!sc_sblk_open(&sc_sb7, SC_SIPC_CH_CMD, 0x00000u, 4u, 2048u, 8u, 2048u))
		return;

	/* 2. Query firmware capabilities & factory MAC via CMD_GET_INFO (5B payload: drv_ver=2) */
	uint8_t info_req[5] = { 2u, 0u, 0u, 0u, 0u };
	uint8_t info[256];
	uint32_t info_len = sizeof(info);
	int err = sc_cmd_sync(0u, CMD_GET_INFO, info_req, sizeof(info_req), info, &info_len, 1500u);
	printf("sc2355: CMD_GET_INFO err=%d len=%u\n", err, info_len);
	if (err == 0 && info_len >= 28u) {
		uint32_t chip = (uint32_t)info[12] | ((uint32_t)info[13] << 8) |
		    ((uint32_t)info[14] << 16) | ((uint32_t)info[15] << 24);
		uint32_t fwv  = (uint32_t)info[20] | ((uint32_t)info[21] << 8) |
		    ((uint32_t)info[22] << 16) | ((uint32_t)info[23] << 24);
		uint32_t std  = (uint32_t)info[24] | ((uint32_t)info[25] << 8) |
		    ((uint32_t)info[26] << 16) | ((uint32_t)info[27] << 24);
		if (info_len >= 94u && (info[88] | info[89] | info[90] | info[91] | info[92] | info[93]) != 0u) {
			memcpy(sc_mac, info + 88, 6);
		}
		printf("sc2355: chip=0x%x fw=0x%x std=0x%x mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
		    chip, fwv, std, sc_mac[0], sc_mac[1], sc_mac[2], sc_mac[3], sc_mac[4], sc_mac[5]);
	}

	/* 2b. Download RF/board calibration sections from wifi_board_config.ini (CMD_DOWNLOAD_INI) */
	sc_download_ini_all();

	/* 3. Power on STA mode (CMD_OPEN + SBLOCK ch=8/9) and warm scan cache */
	if (sc_sta_power(true) == 0) {
		(void)sc_sta_scan(NULL);
	}

	/* 4. Attach en0 (wireless=true -> auto-starts HakiosWLANStart) + station ops */
	memcpy(sc2355_net_link.address, sc_mac, 6);
	memcpy(sc2355_sta_ops.address, sc_mac, 6);
	if (hakios_net_attach(&sc2355_net_link)) {
		hakios_sta_attach(&sc2355_sta_ops);
		sc_sta_attached = true;
		printf("sc2355: attached en0 + Apple80211 station ops!\n");
	} else {
		printf("sc2355: hakios_net_attach(en0) failed (already taken?)\n");
	}
}

void
hakios_sc2355_init(void)
{
	uint32_t en = 0;
	if (!PE_parse_boot_argn("sc2355", &en, sizeof(en)) || en == 0)
		return;

	printf("sc2355: starting native Unisoc SC2355 Wi-Fi bring-up thread\n");
	thread_t th = NULL;
	if (kernel_thread_start(sc2355_bringup_thread, NULL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "hakios-sc2355");
		thread_deallocate(th);
	}
}
