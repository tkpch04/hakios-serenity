/*
 * Unisoc T7250 (UMS9230E / QogirL6) Mentor MUSB HDRC (0x64900000) + HS PHY (0x64570000)
 * USB RNDIS Ethernet gadget link behind en0 (boot-arg usb_net=1).
 *
 * Binds natively to inbox Windows usb80236.sys + rndismp6.sys (Remote NDIS Compatible Device)
 * and Linux rndis_host with zero custom host drivers or proprietary firmware.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <net/ethernet.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.net.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
void hakios_musb_net_init(void);

/* ---- Unisoc UMS9230E physical addresses (verified in serenity.dts & phy-sprd-qogirl6.ko) ---- */
#define SPRD_AON_APB_PA         0x64000000UL
#define SPRD_ANAG2_PHY_PA       0x64570000UL
#define SPRD_MUSB_PA            0x64900000UL

/* ---- Mentor Graphics MUSB HDRC registers (1x flat byte offsets) ---- */
#define MUSB_FADDR              0x00
#define MUSB_POWER              0x01
#define MUSB_INTRTX             0x02
#define MUSB_INTRRX             0x04
#define MUSB_INTRTXE            0x06
#define MUSB_INTRRXE            0x08
#define MUSB_INTRUSB            0x0a
#define MUSB_INTRUSBE           0x0b
#define MUSB_INDEX              0x0e
#define MUSB_FIFO(ep)           (0x20 + 4 * (ep))
#define MUSB_DEVCTL             0x60
#define MUSB_TXFIFOSZ           0x62
#define MUSB_RXFIFOSZ           0x63
#define MUSB_TXFIFOADD          0x64
#define MUSB_RXFIFOADD          0x66
#define MUSB_EPINFO             0x78
#define MUSB_RAMINFO            0x79

#define MUSB_EP_BASE(ep)        (0x100 + 0x10 * (ep))
#define MUSB_CSR0               0x102
#define MUSB_COUNT0             0x108

#define MUSB_TXMAXP(ep)         (MUSB_EP_BASE(ep) + 0x00)
#define MUSB_TXCSR(ep)          (MUSB_EP_BASE(ep) + 0x02)
#define MUSB_RXMAXP(ep)         (MUSB_EP_BASE(ep) + 0x04)
#define MUSB_RXCSR(ep)          (MUSB_EP_BASE(ep) + 0x06)
#define MUSB_RXCOUNT(ep)        (MUSB_EP_BASE(ep) + 0x08)

/* MUSB_POWER bits */
#define MUSB_POWER_SOFTCONN     0x40
#define MUSB_POWER_HSENAB       0x20
#define MUSB_POWER_HSMODE       0x10
#define MUSB_POWER_RESET        0x08

/* MUSB_INTRUSB bits */
#define MUSB_INTR_RESET         0x04

/* MUSB_CSR0 bits (peripheral) */
#define MUSB_CSR0_RXPKTRDY      0x0001
#define MUSB_CSR0_TXPKTRDY      0x0002
#define MUSB_CSR0_SENTSTALL     0x0004
#define MUSB_CSR0_DATAEND       0x0008
#define MUSB_CSR0_SETUPEND      0x0010
#define MUSB_CSR0_SENDSTALL     0x0020
#define MUSB_CSR0_SVDRXPKTRDY   0x0040
#define MUSB_CSR0_SVDSETUPEND   0x0080

/* MUSB_TXCSR / RXCSR bits (peripheral) */
#define MUSB_TXCSR_TXPKTRDY     0x0001
#define MUSB_TXCSR_FLUSHFIFO    0x0008
#define MUSB_TXCSR_SENTSTALL    0x0020
#define MUSB_TXCSR_CLRDATATOG   0x0040

#define MUSB_RXCSR_RXPKTRDY     0x0001
#define MUSB_RXCSR_FLUSHFIFO    0x0010
#define MUSB_RXCSR_SENTSTALL    0x0040
#define MUSB_RXCSR_CLRDATATOG   0x0080

/* Endpoints: EP1 IN = Bulk TX, EP2 OUT = Bulk RX, EP3 IN = Interrupt Notify */
#define EP_BULK_IN              1
#define EP_BULK_OUT             2
#define EP_INT_IN               3

/* ---- RNDIS 1.0 protocol constants ---- */
#define RNDIS_PACKET_MSG        0x00000001u
#define RNDIS_INITIALIZE_MSG    0x00000002u
#define RNDIS_HALT_MSG          0x00000003u
#define RNDIS_QUERY_MSG         0x00000004u
#define RNDIS_SET_MSG           0x00000005u
#define RNDIS_RESET_MSG         0x00000006u
#define RNDIS_KEEPALIVE_MSG     0x00000008u
#define RNDIS_CMPLT_FLAG        0x80000000u

#define RNDIS_STATUS_SUCCESS    0x00000000u
#define RNDIS_STATUS_NOT_SUPP   0xC00000BBu

#define OID_GEN_SUPPORTED_LIST          0x00010101u
#define OID_GEN_HARDWARE_STATUS         0x00010102u
#define OID_GEN_MEDIA_SUPPORTED         0x00010103u
#define OID_GEN_MEDIA_IN_USE            0x00010104u
#define OID_GEN_MAXIMUM_LOOKAHEAD       0x00010105u
#define OID_GEN_MAXIMUM_FRAME_SIZE      0x00010106u
#define OID_GEN_LINK_SPEED              0x00010107u
#define OID_GEN_TRANSMIT_BUFFER_SPACE   0x00010108u
#define OID_GEN_RECEIVE_BUFFER_SPACE    0x00010109u
#define OID_GEN_TRANSMIT_BLOCK_SIZE     0x0001010Au
#define OID_GEN_RECEIVE_BLOCK_SIZE      0x0001010Bu
#define OID_GEN_VENDOR_ID               0x0001010Cu
#define OID_GEN_VENDOR_DESCRIPTION      0x0001010Du
#define OID_GEN_CURRENT_PACKET_FILTER   0x0001010Eu
#define OID_GEN_MAXIMUM_TOTAL_SIZE      0x00010111u
#define OID_GEN_MEDIA_CONNECT_STATUS    0x00010114u
#define OID_GEN_VENDOR_DRIVER_VERSION   0x00010116u
#define OID_GEN_PHYSICAL_MEDIUM         0x00010202u
#define OID_GEN_XMIT_OK                 0x00020101u
#define OID_GEN_RCV_OK                  0x00020102u
#define OID_GEN_XMIT_ERROR              0x00020103u
#define OID_GEN_RCV_ERROR               0x00020104u
#define OID_GEN_RCV_NO_BUFFER           0x00020105u
#define OID_802_3_PERMANENT_ADDRESS     0x01010101u
#define OID_802_3_CURRENT_ADDRESS       0x01010102u
#define OID_802_3_MULTICAST_LIST        0x01010103u
#define OID_802_3_MAXIMUM_LIST_SIZE     0x01010104u
#define OID_802_3_RCV_ERROR_ALIGNMENT   0x01020101u
#define OID_802_3_XMIT_ONE_COLLISION    0x01020102u
#define OID_802_3_XMIT_MORE_COLLISIONS  0x01020103u

#define MS_VENDOR_CODE          0x20u

static const uint8_t host_mac[6] = { 0x02, 0x53, 0x52, 0x4e, 0x00, 0x02 };

static const uint32_t rndis_oid_list[] = {
	OID_GEN_SUPPORTED_LIST,
	OID_GEN_HARDWARE_STATUS,
	OID_GEN_MEDIA_SUPPORTED,
	OID_GEN_MEDIA_IN_USE,
	OID_GEN_MAXIMUM_LOOKAHEAD,
	OID_GEN_MAXIMUM_FRAME_SIZE,
	OID_GEN_LINK_SPEED,
	OID_GEN_TRANSMIT_BUFFER_SPACE,
	OID_GEN_RECEIVE_BUFFER_SPACE,
	OID_GEN_TRANSMIT_BLOCK_SIZE,
	OID_GEN_RECEIVE_BLOCK_SIZE,
	OID_GEN_VENDOR_ID,
	OID_GEN_VENDOR_DESCRIPTION,
	OID_GEN_CURRENT_PACKET_FILTER,
	OID_GEN_MAXIMUM_TOTAL_SIZE,
	OID_GEN_MEDIA_CONNECT_STATUS,
	OID_GEN_VENDOR_DRIVER_VERSION,
	OID_GEN_PHYSICAL_MEDIUM,
	OID_GEN_XMIT_OK,
	OID_GEN_RCV_OK,
	OID_GEN_XMIT_ERROR,
	OID_GEN_RCV_ERROR,
	OID_GEN_RCV_NO_BUFFER,
	OID_802_3_PERMANENT_ADDRESS,
	OID_802_3_CURRENT_ADDRESS,
	OID_802_3_MULTICAST_LIST,
	OID_802_3_MAXIMUM_LIST_SIZE,
	OID_802_3_RCV_ERROR_ALIGNMENT,
	OID_802_3_XMIT_ONE_COLLISION,
	OID_802_3_XMIT_MORE_COLLISIONS,
};

/* ---- USB 2.0 Descriptors (RNDIS Wireless Controller + CDC Data, native Windows inbox) ---- */
static const uint8_t dev_desc[18] = {
	18, 0x01,               /* bLength, DEVICE */
	0x00, 0x02,             /* bcdUSB 2.00 */
	0xEF, 0x02, 0x01,       /* Misc / Common / IAD */
	64,                     /* bMaxPacketSize0 */
	0x25, 0x05,             /* idVendor  0x0525 (Netchip / Linux RNDIS Gadget) */
	0xA2, 0xA4,             /* idProduct 0xA4A2 */
	0x00, 0x01,             /* bcdDevice 1.00 */
	1, 2, 3,                /* iManufacturer, iProduct, iSerialNumber */
	1                       /* bNumConfigurations */
};

static const uint8_t dev_qual_desc[10] = {
	10, 0x06,               /* DEVICE_QUALIFIER */
	0x00, 0x02,
	0xEF, 0x02, 0x01,
	64,
	1,
	0
};

#define CFG_DESC_LEN 75
static uint8_t cfg_desc[CFG_DESC_LEN] = {
	/* Configuration Descriptor (9) */
	9, 0x02, CFG_DESC_LEN, 0x00,
	2,                      /* bNumInterfaces */
	1,                      /* bConfigurationValue */
	0,                      /* iConfiguration */
	0xC0,                   /* Self-powered */
	250,                    /* 500 mA */

	/* Interface Association Descriptor (8) - RNDIS */
	8, 0x0B,
	0, 2,                   /* bFirstInterface=0, bInterfaceCount=2 */
	0xE0, 0x01, 0x03,       /* Wireless Controller / RF / RNDIS */
	0,

	/* Interface 0: RNDIS Communications Control (9) */
	9, 0x04,
	0, 0, 1,                /* if=0, alt=0, 1 endpoint (EP3 IN) */
	0xE0, 0x01, 0x03,       /* Wireless / RNDIS */
	0,

	/* CDC Header Functional Descriptor (5) */
	5, 0x24, 0x00, 0x10, 0x01,
	/* CDC Call Management Functional Descriptor (5) */
	5, 0x24, 0x01, 0x00, 1,
	/* CDC ACM Functional Descriptor (4) */
	4, 0x24, 0x02, 0x00,
	/* CDC Union Functional Descriptor (5) */
	5, 0x24, 0x06, 0, 1,

	/* Endpoint 3 IN Interrupt (7) */
	7, 0x05,
	0x80 | EP_INT_IN,
	0x03,                   /* Interrupt */
	8, 0x00,                /* MaxPacketSize = 8 */
	9,                      /* bInterval */

	/* Interface 1: CDC Data (9) */
	9, 0x04,
	1, 0, 2,                /* if=1, alt=0, 2 endpoints */
	0x0A, 0x00, 0x00,       /* CDC Data */
	0,

	/* Endpoint 1 IN Bulk (7) - offsets 61..67, wMaxPacketSize at 65..66 */
	7, 0x05,
	0x80 | EP_BULK_IN,
	0x02,                   /* Bulk */
	0x00, 0x02,             /* 512B (patched to 64B if FS) */
	0,

	/* Endpoint 2 OUT Bulk (7) - offsets 68..74, wMaxPacketSize at 72..73 */
	7, 0x05,
	EP_BULK_OUT,
	0x02,                   /* Bulk */
	0x00, 0x02,             /* 512B (patched to 64B if FS) */
	0,
};

static const uint8_t str0_desc[] = { 4, 0x03, 0x09, 0x04 }; /* en-US */
static const uint8_t str_msos_desc[] = {
	18, 0x03,
	'M',0,'S',0,'F',0,'T',0,'1',0,'0',0,'0',0,
	MS_VENDOR_CODE, 0x00
};
static const uint8_t msos_compat_id[40] = {
	40, 0, 0, 0,            /* dwLength = 40 */
	0x00, 0x01,             /* bcdVersion 1.00 */
	0x04, 0x00,             /* wIndex = Extended Compat ID */
	1,                      /* bCount = 1 */
	0,0,0,0,0,0,0,          /* Reserved */
	0,                      /* bFirstInterfaceNumber = 0 */
	1,                      /* Reserved */
	'R','N','D','I','S',0,0,0,
	'5','1','6','2','0','0','1',0,
	0,0,0,0,0,0
};

/* ---- Driver state ---- */
static vm_offset_t musb_va;
static LCK_GRP_DECLARE(musb_lck_grp, "hakios-musb");
static LCK_MTX_DECLARE(musb_tx_mtx, &musb_lck_grp);

static bool usb_attached;
static bool usb_configured;
static bool rndis_link_up;
static uint8_t usb_pending_addr;
static uint8_t usb_config_val;
static uint16_t bulk_maxpkt = 512;

/* EP0 transfer state */
static uint8_t ep0_in_buf[256];
static uint16_t ep0_in_len, ep0_in_pos;
static bool ep0_in_zlp;

static uint8_t ep0_out_buf[256];
static uint16_t ep0_out_expect, ep0_out_pos;
static bool ep0_out_is_rndis;

/* RNDIS control response buffer */
static uint8_t rndis_resp_buf[256];
static uint16_t rndis_resp_len;
static bool rndis_notify_pending;
static uint32_t rndis_pkt_filter;
static uint32_t rndis_tx_ok, rndis_rx_ok, rndis_tx_err, rndis_rx_err;

/* Ethernet TX ring (XNU net_output -> MUSB EP1 IN) */
#define TX_RING_SLOTS 16
#define TX_SLOT_MAX   1600
struct tx_slot {
	uint16_t len;
	uint8_t data[TX_SLOT_MAX]; /* 44-byte RNDIS header + Ethernet frame */
};
static struct tx_slot tx_ring[TX_RING_SLOTS];
static uint32_t tx_head, tx_tail;
static uint16_t tx_cur_pos;
static bool tx_cur_active, tx_cur_need_zlp;

/* Ethernet RX reassembly buffer (MUSB EP2 OUT -> hakios_net_input) */
static uint8_t rx_buf[2048];
static uint32_t rx_pos;

/* ---- MMIO helpers ---- */
static inline uint8_t  m_rd8(uint32_t off)  { return *(volatile uint8_t  *)(musb_va + off); }
static inline uint16_t m_rd16(uint32_t off) { return *(volatile uint16_t *)(musb_va + off); }
static inline uint32_t m_rd32(uint32_t off) { return *(volatile uint32_t *)(musb_va + off); }
static inline void m_wr8(uint32_t off, uint8_t v)   { *(volatile uint8_t  *)(musb_va + off) = v; }
static inline void m_wr16(uint32_t off, uint16_t v) { *(volatile uint16_t *)(musb_va + off) = v; }
static inline void m_wr32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(musb_va + off) = v; }

static inline void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
fifo_write(int ep, const uint8_t *src, uint32_t len)
{
	uint32_t reg = MUSB_FIFO(ep);
	uint32_t i = 0;
	while (i + 4 <= len) {
		uint32_t w;
		memcpy(&w, src + i, 4);
		m_wr32(reg, w);
		i += 4;
	}
	while (i < len) {
		m_wr8(reg, src[i++]);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
fifo_read(int ep, uint8_t *dst, uint32_t len)
{
	uint32_t reg = MUSB_FIFO(ep);
	uint32_t i = 0;
	while (i + 4 <= len) {
		uint32_t w = m_rd32(reg);
		memcpy(dst + i, &w, 4);
		i += 4;
	}
	while (i < len) {
		dst[i++] = m_rd8(reg);
	}
}

/* ---- Unisoc T7250 (UMS9230E) USB HS PHY + AON_APB init (from phy-sprd-qogirl6.ko) ---- */
static bool
sprd_usb_hw_init(void)
{
	vm_offset_t aon = ml_io_map(SPRD_AON_APB_PA, 0x1000);
	vm_offset_t phy = ml_io_map(SPRD_ANAG2_PHY_PA, 0x1000);
	musb_va = ml_io_map(SPRD_MUSB_PA, 0x2000);
	if (aon == 0 || phy == 0 || musb_va == 0) {
		printf("musb-net: ml_io_map failed\n");
		return false;
	}

	volatile uint32_t *a = (volatile uint32_t *)aon;
	volatile uint32_t *p = (volatile uint32_t *)phy;

	/* Exact sprd_hsphy_init() sequence from Redmi A5 phy-sprd-qogirl6.ko */
	a[0x004 / 4] |= 0x00000100u; /* AON_APB_EB1: otg_utmi_eb */
	a[0x138 / 4] |= 0x00001400u; /* otg_ref_eb | analog_eb */
	a[0x374 / 4] &= ~0x0000000fu; /* usbpinmux -> AP USB */
	__asm__ volatile("dsb sy" ::: "memory");

	p[0x01c / 4] &= ~0x00000001u; /* clear USB20_ISO_SW_EN */
	p[0x008 / 4] &= ~0x00000018u; /* clear force suspend/sleep */
	a[0x204 / 4] |= 0x01000000u;  /* VBUS_VALID_EXT */
	p[0x004 / 4] |= 0x10010000u;  /* UTMI_VBUSVLDEXT | UTMI_OTG_VBUS_VALID */
	a[0x208 / 4] |= 0x40000000u;
	__asm__ volatile("dsb sy" ::: "memory");

	/* Assert and release OTG + UTMI soft reset (20 ms) */
	a[0x010 / 4] |= 0x00000300u;
	__asm__ volatile("dsb sy" ::: "memory");
	delay_for_interval(20, NSEC_PER_MSEC);
	a[0x010 / 4] &= ~0x00000300u;
	__asm__ volatile("dsb sy" ::: "memory");
	delay_for_interval(10, NSEC_PER_MSEC);

	uint8_t devctl = m_rd8(MUSB_DEVCTL);
	uint8_t epinfo = m_rd8(MUSB_EPINFO);
	uint8_t raminfo = m_rd8(MUSB_RAMINFO);
	printf("musb-net: MUSB @ 0x64900000 up: DEVCTL=%#04x EPINFO=%#04x RAMINFO=%#04x\n",
	    devctl, epinfo, raminfo);

	/* Mask GIC interrupts (we poll in our kernel thread) and disconnect briefly for clean Windows enum */
	m_wr16(MUSB_INTRTXE, 0);
	m_wr16(MUSB_INTRRXE, 0);
	m_wr8(MUSB_INTRUSBE, 0);
	(void)m_rd8(MUSB_INTRUSB);
	(void)m_rd16(MUSB_INTRTX);
	(void)m_rd16(MUSB_INTRRX);

	m_wr8(MUSB_POWER, MUSB_POWER_HSENAB); /* SoftConn = 0 (disconnect) */
	__asm__ volatile("dsb sy" ::: "memory");
	delay_for_interval(60, NSEC_PER_MSEC);

	/* Connect with High-Speed enabled! */
	m_wr8(MUSB_POWER, MUSB_POWER_SOFTCONN | MUSB_POWER_HSENAB);
	__asm__ volatile("dsb sy" ::: "memory");
	printf("musb-net: SoftConn asserted (RNDIS VID=0x0525 PID=0xA4A2)\n");
	return true;
}

/* ---- Configure EP1 IN (Bulk), EP2 OUT (Bulk), EP3 IN (Interrupt) ---- */
static void
musb_configure_eps(void)
{
	bool hs = (m_rd8(MUSB_POWER) & MUSB_POWER_HSMODE) != 0;
	bulk_maxpkt = hs ? 512 : 64;

	/* Patch Bulk endpoint max packet sizes in Config Descriptor */
	cfg_desc[65] = (uint8_t)(bulk_maxpkt & 0xff);
	cfg_desc[66] = (uint8_t)(bulk_maxpkt >> 8);
	cfg_desc[72] = (uint8_t)(bulk_maxpkt & 0xff);
	cfg_desc[73] = (uint8_t)(bulk_maxpkt >> 8);

	/* EP1 IN: 512B FIFO at offset 64 (8 * 8) */
	m_wr8(MUSB_INDEX, EP_BULK_IN);
	m_wr8(MUSB_TXFIFOSZ, 6);        /* 8 << 6 = 512 bytes */
	m_wr16(MUSB_TXFIFOADD, 8);
	m_wr16(MUSB_TXMAXP(EP_BULK_IN), bulk_maxpkt);
	m_wr16(MUSB_TXCSR(EP_BULK_IN), MUSB_TXCSR_FLUSHFIFO | MUSB_TXCSR_CLRDATATOG);

	/* EP2 OUT: 512B FIFO at offset 576 (72 * 8) */
	m_wr8(MUSB_INDEX, EP_BULK_OUT);
	m_wr8(MUSB_RXFIFOSZ, 6);        /* 512 bytes */
	m_wr16(MUSB_RXFIFOADD, 72);
	m_wr16(MUSB_RXMAXP(EP_BULK_OUT), bulk_maxpkt);
	m_wr16(MUSB_RXCSR(EP_BULK_OUT), MUSB_RXCSR_FLUSHFIFO | MUSB_RXCSR_CLRDATATOG);

	/* EP3 IN: 64B FIFO at offset 1088 (136 * 8) */
	m_wr8(MUSB_INDEX, EP_INT_IN);
	m_wr8(MUSB_TXFIFOSZ, 3);        /* 64 bytes */
	m_wr16(MUSB_TXFIFOADD, 136);
	m_wr16(MUSB_TXMAXP(EP_INT_IN), 8);
	m_wr16(MUSB_TXCSR(EP_INT_IN), MUSB_TXCSR_FLUSHFIFO | MUSB_TXCSR_CLRDATATOG);

	m_wr8(MUSB_INDEX, 0);
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
musb_on_bus_reset(void)
{
	usb_pending_addr = 0;
	usb_config_val = 0;
	usb_configured = false;
	ep0_in_len = ep0_in_pos = 0;
	ep0_out_expect = ep0_out_pos = 0;
	ep0_out_is_rndis = false;
	rndis_resp_len = 0;
	rndis_notify_pending = false;
	tx_cur_active = false;
	rx_pos = 0;
	if (rndis_link_up) {
		rndis_link_up = false;
		hakios_net_link_state(false);
	}
	m_wr8(MUSB_FADDR, 0);
	musb_configure_eps();
	printf("musb-net: USB bus reset (%s, maxpkt=%u)\n",
	    bulk_maxpkt == 512 ? "High-Speed 480M" : "Full-Speed 12M", bulk_maxpkt);
}

/* ---- RNDIS Control Message Processor ---- */
static void
rndis_queue_notify(void)
{
	rndis_notify_pending = true;
}

static void
rndis_handle_query(const uint8_t *msg, uint32_t len)
{
	if (len < 28) return;
	uint32_t req_id = get_le32(msg + 8);
	uint32_t oid    = get_le32(msg + 12);
	uint8_t val[160];
	uint32_t vlen = 0;
	uint32_t status = RNDIS_STATUS_SUCCESS;

	switch (oid) {
	case OID_GEN_SUPPORTED_LIST:
		vlen = sizeof(rndis_oid_list);
		for (unsigned i = 0; i < sizeof(rndis_oid_list) / 4; i++)
			put_le32(val + i * 4, rndis_oid_list[i]);
		break;
	case OID_GEN_HARDWARE_STATUS:
	case OID_GEN_MEDIA_SUPPORTED:
	case OID_GEN_MEDIA_IN_USE:
	case OID_GEN_MEDIA_CONNECT_STATUS:
	case OID_GEN_PHYSICAL_MEDIUM:
	case OID_GEN_RCV_NO_BUFFER:
	case OID_802_3_RCV_ERROR_ALIGNMENT:
	case OID_802_3_XMIT_ONE_COLLISION:
	case OID_802_3_XMIT_MORE_COLLISIONS:
		put_le32(val, 0); vlen = 4; break;
	case OID_GEN_MAXIMUM_LOOKAHEAD:
	case OID_GEN_MAXIMUM_FRAME_SIZE:
		put_le32(val, 1500); vlen = 4; break;
	case OID_GEN_LINK_SPEED:
		put_le32(val, bulk_maxpkt == 512 ? 4800000u : 120000u); vlen = 4; break;
	case OID_GEN_TRANSMIT_BUFFER_SPACE:
	case OID_GEN_RECEIVE_BUFFER_SPACE:
		put_le32(val, 16 * 1536); vlen = 4; break;
	case OID_GEN_TRANSMIT_BLOCK_SIZE:
	case OID_GEN_RECEIVE_BLOCK_SIZE:
		put_le32(val, 1518); vlen = 4; break;
	case OID_GEN_MAXIMUM_TOTAL_SIZE:
		put_le32(val, 1558); vlen = 4; break;
	case OID_GEN_VENDOR_ID:
		put_le32(val, 0x00524544u); vlen = 4; break;
	case OID_GEN_VENDOR_DRIVER_VERSION:
		put_le32(val, 0x00010000u); vlen = 4; break;
	case OID_GEN_VENDOR_DESCRIPTION: {
		static const char desc[] = "HakiOS Redmi A5 USB Ethernet";
		vlen = sizeof(desc);
		memcpy(val, desc, vlen);
		break;
	}
	case OID_GEN_CURRENT_PACKET_FILTER:
		put_le32(val, rndis_pkt_filter); vlen = 4; break;
	case OID_GEN_XMIT_OK:
		put_le32(val, rndis_tx_ok); vlen = 4; break;
	case OID_GEN_RCV_OK:
		put_le32(val, rndis_rx_ok); vlen = 4; break;
	case OID_GEN_XMIT_ERROR:
		put_le32(val, rndis_tx_err); vlen = 4; break;
	case OID_GEN_RCV_ERROR:
		put_le32(val, rndis_rx_err); vlen = 4; break;
	case OID_802_3_PERMANENT_ADDRESS:
	case OID_802_3_CURRENT_ADDRESS:
		memcpy(val, host_mac, 6); vlen = 6; break;
	case OID_802_3_MULTICAST_LIST:
		vlen = 0; break;
	case OID_802_3_MAXIMUM_LIST_SIZE:
		put_le32(val, 32); vlen = 4; break;
	default:
		status = RNDIS_STATUS_NOT_SUPP;
		vlen = 0;
		break;
	}

	uint32_t total = 24 + vlen;
	if (total > sizeof(rndis_resp_buf)) {
		status = RNDIS_STATUS_NOT_SUPP;
		vlen = 0;
		total = 24;
	}
	put_le32(rndis_resp_buf + 0, RNDIS_QUERY_MSG | RNDIS_CMPLT_FLAG);
	put_le32(rndis_resp_buf + 4, total);
	put_le32(rndis_resp_buf + 8, req_id);
	put_le32(rndis_resp_buf + 12, status);
	put_le32(rndis_resp_buf + 16, vlen);
	put_le32(rndis_resp_buf + 20, vlen ? 16 : 0);
	if (vlen) memcpy(rndis_resp_buf + 24, val, vlen);
	rndis_resp_len = (uint16_t)total;
	rndis_queue_notify();
}

static void
rndis_handle_cmd(const uint8_t *msg, uint32_t len)
{
	if (len < 12) return;
	uint32_t mtype  = get_le32(msg + 0);
	uint32_t req_id = get_le32(msg + 8);

	switch (mtype) {
	case RNDIS_INITIALIZE_MSG:
		printf("musb-net: RNDIS_INITIALIZE_MSG (req=%u)\n", req_id);
		put_le32(rndis_resp_buf + 0, RNDIS_INITIALIZE_MSG | RNDIS_CMPLT_FLAG);
		put_le32(rndis_resp_buf + 4, 52);
		put_le32(rndis_resp_buf + 8, req_id);
		put_le32(rndis_resp_buf + 12, RNDIS_STATUS_SUCCESS);
		put_le32(rndis_resp_buf + 16, 1);    /* MajorVersion */
		put_le32(rndis_resp_buf + 20, 0);    /* MinorVersion */
		put_le32(rndis_resp_buf + 24, 1);    /* DeviceFlags = Connectionless */
		put_le32(rndis_resp_buf + 28, 0);    /* Medium = 802.3 */
		put_le32(rndis_resp_buf + 32, 1);    /* MaxPacketsPerTransfer */
		put_le32(rndis_resp_buf + 36, 2048); /* MaxTransferSize */
		put_le32(rndis_resp_buf + 40, 0);    /* PacketAlignmentFactor */
		put_le32(rndis_resp_buf + 44, 0);
		put_le32(rndis_resp_buf + 48, 0);
		rndis_resp_len = 52;
		rndis_queue_notify();
		break;

	case RNDIS_HALT_MSG:
		printf("musb-net: RNDIS_HALT_MSG\n");
		rndis_pkt_filter = 0;
		if (rndis_link_up) {
			rndis_link_up = false;
			hakios_net_link_state(false);
		}
		break;

	case RNDIS_QUERY_MSG:
		rndis_handle_query(msg, len);
		break;

	case RNDIS_SET_MSG: {
		uint32_t oid = len >= 16 ? get_le32(msg + 12) : 0;
		uint32_t ilen = len >= 20 ? get_le32(msg + 16) : 0;
		uint32_t ioff = len >= 24 ? get_le32(msg + 20) : 0;
		if (oid == OID_GEN_CURRENT_PACKET_FILTER && ilen >= 4 && 8 + ioff + 4 <= len) {
			rndis_pkt_filter = get_le32(msg + 8 + ioff);
			bool up = (rndis_pkt_filter != 0);
			if (up != rndis_link_up) {
				rndis_link_up = up;
				printf("musb-net: RNDIS packet filter=%#x -> en0 link %s!\n",
				    rndis_pkt_filter, up ? "UP" : "DOWN");
				hakios_net_link_state(up);
			}
		}
		put_le32(rndis_resp_buf + 0, RNDIS_SET_MSG | RNDIS_CMPLT_FLAG);
		put_le32(rndis_resp_buf + 4, 16);
		put_le32(rndis_resp_buf + 8, req_id);
		put_le32(rndis_resp_buf + 12, RNDIS_STATUS_SUCCESS);
		rndis_resp_len = 16;
		rndis_queue_notify();
		break;
	}

	case RNDIS_RESET_MSG:
		put_le32(rndis_resp_buf + 0, RNDIS_RESET_MSG | RNDIS_CMPLT_FLAG);
		put_le32(rndis_resp_buf + 4, 16);
		put_le32(rndis_resp_buf + 8, RNDIS_STATUS_SUCCESS);
		put_le32(rndis_resp_buf + 12, 0); /* AddressingReset = 0 */
		rndis_resp_len = 16;
		rndis_queue_notify();
		break;

	case RNDIS_KEEPALIVE_MSG:
		put_le32(rndis_resp_buf + 0, RNDIS_KEEPALIVE_MSG | RNDIS_CMPLT_FLAG);
		put_le32(rndis_resp_buf + 4, 16);
		put_le32(rndis_resp_buf + 8, req_id);
		put_le32(rndis_resp_buf + 12, RNDIS_STATUS_SUCCESS);
		rndis_resp_len = 16;
		rndis_queue_notify();
		break;

	default:
		break;
	}
}

/* ---- EP0 Control Handling ---- */
static uint16_t
build_utf16_str(uint8_t *dst, const char *s)
{
	uint16_t n = 0;
	while (s[n] && n < 40) {
		dst[2 + n * 2] = (uint8_t)s[n];
		dst[2 + n * 2 + 1] = 0;
		n++;
	}
	dst[0] = (uint8_t)(2 + n * 2);
	dst[1] = 0x03;
	return (uint16_t)(2 + n * 2);
}

static void
ep0_send_chunk(void)
{
	uint16_t rem = ep0_in_len - ep0_in_pos;
	uint16_t chunk = rem > 64 ? 64 : rem;
	if (chunk > 0) {
		fifo_write(0, ep0_in_buf + ep0_in_pos, chunk);
		ep0_in_pos += chunk;
	}
	bool last = (ep0_in_pos >= ep0_in_len) && (!ep0_in_zlp || chunk < 64);
	if (chunk < 64) ep0_in_zlp = false;
	if (last) {
		ep0_in_len = ep0_in_pos = 0;
		m_wr16(MUSB_CSR0, MUSB_CSR0_TXPKTRDY | MUSB_CSR0_DATAEND);
	} else {
		m_wr16(MUSB_CSR0, MUSB_CSR0_TXPKTRDY);
	}
}

static void
ep0_start_in(const uint8_t *data, uint16_t len, uint16_t wLength)
{
	if (len > wLength) len = wLength;
	if (len > sizeof(ep0_in_buf)) len = sizeof(ep0_in_buf);
	memcpy(ep0_in_buf, data, len);
	ep0_in_len = len;
	ep0_in_pos = 0;
	ep0_in_zlp = (len < wLength) && ((len % 64) == 0);
	/* Acknowledge SETUP packet before sending first IN data packet */
	m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY);
	ep0_send_chunk();
}

static void
ep0_handle_setup(const uint8_t setup[8])
{
	uint8_t bmReq = setup[0];
	uint8_t bReq  = setup[1];
	uint16_t wVal = (uint16_t)setup[2] | ((uint16_t)setup[3] << 8);
	uint16_t wIdx = (uint16_t)setup[4] | ((uint16_t)setup[5] << 8);
	uint16_t wLen = (uint16_t)setup[6] | ((uint16_t)setup[7] << 8);

	/* Standard requests */
	if ((bmReq & 0x60u) == 0x00u) {
		switch (bReq) {
		case 0x05: /* SET_ADDRESS */
			usb_pending_addr = (uint8_t)(wVal & 0x7fu);
			m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY | MUSB_CSR0_DATAEND);
			return;
		case 0x06: { /* GET_DESCRIPTOR */
			uint8_t dtype = (uint8_t)(wVal >> 8);
			uint8_t didx  = (uint8_t)(wVal & 0xff);
			if (dtype == 0x01) {
				ep0_start_in(dev_desc, sizeof(dev_desc), wLen);
				return;
			} else if (dtype == 0x02 || dtype == 0x07) {
				uint8_t tmp[CFG_DESC_LEN];
				memcpy(tmp, cfg_desc, CFG_DESC_LEN);
				tmp[1] = dtype;
				if (dtype == 0x07) {
					uint16_t alt = (bulk_maxpkt == 512) ? 64 : 512;
					tmp[65] = (uint8_t)(alt & 0xff); tmp[66] = (uint8_t)(alt >> 8);
					tmp[72] = (uint8_t)(alt & 0xff); tmp[73] = (uint8_t)(alt >> 8);
				}
				ep0_start_in(tmp, CFG_DESC_LEN, wLen);
				return;
			} else if (dtype == 0x06) {
				ep0_start_in(dev_qual_desc, sizeof(dev_qual_desc), wLen);
				return;
			} else if (dtype == 0x03) {
				uint8_t sbuf[128];
				if (didx == 0) {
					ep0_start_in(str0_desc, sizeof(str0_desc), wLen);
				} else if (didx == 1) {
					ep0_start_in(sbuf, build_utf16_str(sbuf, "HakiOS"), wLen);
				} else if (didx == 2) {
					ep0_start_in(sbuf, build_utf16_str(sbuf, "Redmi A5 USB Ethernet"), wLen);
				} else if (didx == 3) {
					ep0_start_in(sbuf, build_utf16_str(sbuf, "SERENITY001"), wLen);
				} else if (didx == 0xEE) {
					ep0_start_in(str_msos_desc, sizeof(str_msos_desc), wLen);
				} else {
					m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY | MUSB_CSR0_SENDSTALL);
				}
				return;
			}
			break;
		}
		case 0x09: /* SET_CONFIGURATION */
			usb_config_val = (uint8_t)(wVal & 0xff);
			usb_configured = (usb_config_val != 0);
			musb_configure_eps();
			printf("musb-net: SET_CONFIGURATION(%u) ready!\n", usb_config_val);
			m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY | MUSB_CSR0_DATAEND);
			return;
		case 0x08: /* GET_CONFIGURATION */
			ep0_start_in(&usb_config_val, 1, wLen);
			return;
		case 0x00: { /* GET_STATUS */
			uint8_t st[2] = { (bmReq == 0x80) ? 0x01 : 0x00, 0x00 };
			ep0_start_in(st, 2, wLen);
			return;
		}
		case 0x01: /* CLEAR_FEATURE */
		case 0x03: /* SET_FEATURE */
		case 0x0B: /* SET_INTERFACE */
			m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY | MUSB_CSR0_DATAEND);
			return;
		case 0x0A: { /* GET_INTERFACE */
			uint8_t z = 0;
			ep0_start_in(&z, 1, wLen);
			return;
		}
		}
	}

	/* Microsoft OS Descriptor Vendor Request (Extended Compat ID -> RNDIS) */
	if ((bmReq & 0x60u) == 0x40u && bReq == MS_VENDOR_CODE && wIdx == 0x0004u) {
		ep0_start_in(msos_compat_id, sizeof(msos_compat_id), wLen);
		return;
	}

	/* RNDIS Class Requests */
	if (bmReq == 0x21u && bReq == 0x00u) { /* SEND_ENCAPSULATED_COMMAND (OUT) */
		ep0_out_expect = wLen > sizeof(ep0_out_buf) ? sizeof(ep0_out_buf) : wLen;
		ep0_out_pos = 0;
		ep0_out_is_rndis = true;
		if (ep0_out_expect == 0) {
			ep0_out_is_rndis = false;
			m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY | MUSB_CSR0_DATAEND);
		} else {
			m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY);
		}
		return;
	}
	if (bmReq == 0xA1u && bReq == 0x01u) { /* GET_ENCAPSULATED_RESPONSE (IN) */
		if (rndis_resp_len > 0) {
			uint16_t rlen = rndis_resp_len;
			rndis_resp_len = 0;
			ep0_start_in(rndis_resp_buf, rlen, wLen);
		} else {
			uint8_t z = 0;
			ep0_start_in(&z, 1, wLen);
		}
		return;
	}

	/* Unsupported request -> STALL */
	m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY | MUSB_CSR0_SENDSTALL);
}

static void
musb_poll_ep0(void)
{
	uint16_t csr0 = m_rd16(MUSB_CSR0);
	if (csr0 & MUSB_CSR0_SENTSTALL) {
		m_wr16(MUSB_CSR0, csr0 & ~MUSB_CSR0_SENTSTALL);
		ep0_in_len = ep0_in_pos = 0;
		ep0_out_expect = ep0_out_pos = 0;
		ep0_out_is_rndis = false;
	}
	if (csr0 & MUSB_CSR0_SETUPEND) {
		m_wr16(MUSB_CSR0, MUSB_CSR0_SVDSETUPEND);
		ep0_in_len = ep0_in_pos = 0;
		ep0_out_expect = ep0_out_pos = 0;
		ep0_out_is_rndis = false;
	}

	/* Apply pending USB address once status phase finishes */
	if (usb_pending_addr != 0 && !(csr0 & (MUSB_CSR0_TXPKTRDY | MUSB_CSR0_RXPKTRDY))) {
		m_wr8(MUSB_FADDR, usb_pending_addr);
		printf("musb-net: SET_ADDRESS(%u)\n", usb_pending_addr);
		usb_pending_addr = 0;
	}

	/* Continue multi-packet IN transfer */
	if (ep0_in_len > 0 && !(csr0 & MUSB_CSR0_TXPKTRDY)) {
		ep0_send_chunk();
		return;
	}

	if (csr0 & MUSB_CSR0_RXPKTRDY) {
		uint16_t cnt = m_rd16(MUSB_COUNT0) & 0x7fu;
		if (ep0_out_is_rndis) {
			uint16_t take = cnt;
			if (ep0_out_pos + take > sizeof(ep0_out_buf))
				take = (uint16_t)(sizeof(ep0_out_buf) - ep0_out_pos);
			fifo_read(0, ep0_out_buf + ep0_out_pos, take);
			ep0_out_pos += take;
			if (ep0_out_pos >= ep0_out_expect || cnt < 64) {
				ep0_out_is_rndis = false;
				m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY | MUSB_CSR0_DATAEND);
				rndis_handle_cmd(ep0_out_buf, ep0_out_pos);
				ep0_out_pos = ep0_out_expect = 0;
			} else {
				m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY);
			}
		} else if (cnt == 8) {
			uint8_t setup[8];
			fifo_read(0, setup, 8);
			ep0_handle_setup(setup);
		} else {
			/* Discard unexpected ZLP / stray OUT */
			uint8_t dummy[64];
			if (cnt > 0 && cnt <= 64) fifo_read(0, dummy, cnt);
			m_wr16(MUSB_CSR0, MUSB_CSR0_SVDRXPKTRDY);
		}
	}
}

/* ---- Bulk RX (EP2 OUT -> RNDIS unwrap -> hakios_net_input) ---- */
static void
musb_poll_rx(void)
{
	for (int iter = 0; iter < 8; iter++) {
		uint16_t rxcsr = m_rd16(MUSB_RXCSR(EP_BULK_OUT));
		if (!(rxcsr & MUSB_RXCSR_RXPKTRDY))
			break;
		uint16_t cnt = m_rd16(MUSB_RXCOUNT(EP_BULK_OUT)) & 0x1fffu;
		if (rx_pos + cnt > sizeof(rx_buf)) {
			uint8_t trash[512];
			while (cnt > 0) {
				uint16_t c = cnt > sizeof(trash) ? sizeof(trash) : cnt;
				fifo_read(EP_BULK_OUT, trash, c);
				cnt -= c;
			}
			m_wr16(MUSB_RXCSR(EP_BULK_OUT), rxcsr & ~MUSB_RXCSR_RXPKTRDY);
			rx_pos = 0;
			rndis_rx_err++;
			continue;
		}
		if (cnt > 0) {
			fifo_read(EP_BULK_OUT, rx_buf + rx_pos, cnt);
			rx_pos += cnt;
		}
		m_wr16(MUSB_RXCSR(EP_BULK_OUT), rxcsr & ~MUSB_RXCSR_RXPKTRDY);

		while (rx_pos >= 44) {
			uint32_t mtype = get_le32(rx_buf + 0);
			uint32_t mlen  = get_le32(rx_buf + 4);
			uint32_t doff  = get_le32(rx_buf + 8);
			uint32_t dlen  = get_le32(rx_buf + 12);
			if (mtype != RNDIS_PACKET_MSG || mlen < 44 || mlen > sizeof(rx_buf)) {
				rx_pos = 0;
				rndis_rx_err++;
				break;
			}
			if (rx_pos < mlen)
				break;
			uint32_t eth_off = 8 + doff;
			if (dlen >= ETHER_HDR_LEN && dlen <= HAKIOS_NET_FRAME_MAX && eth_off + dlen <= mlen) {
				rndis_rx_ok++;
				hakios_net_input(rx_buf + eth_off, dlen);
			} else {
				rndis_rx_err++;
			}
			if (rx_pos > mlen) {
				memmove(rx_buf, rx_buf + mlen, rx_pos - mlen);
				rx_pos -= mlen;
			} else {
				rx_pos = 0;
			}
		}
		if (cnt < bulk_maxpkt && rx_pos > 0) {
			rx_pos = 0;
		}
	}
}

/* ---- Bulk TX (TX ring -> MUSB EP1 IN) & Interrupt Notify (EP3 IN) ---- */
static void
musb_poll_tx(void)
{
	if (rndis_notify_pending && usb_configured) {
		uint16_t csr3 = m_rd16(MUSB_TXCSR(EP_INT_IN));
		if (!(csr3 & MUSB_TXCSR_TXPKTRDY)) {
			static const uint8_t resp_avail[8] = { 0x01, 0, 0, 0, 0, 0, 0, 0 };
			fifo_write(EP_INT_IN, resp_avail, 8);
			m_wr16(MUSB_TXCSR(EP_INT_IN), MUSB_TXCSR_TXPKTRDY);
			rndis_notify_pending = false;
		}
	}

	if (!usb_configured)
		return;

	for (int iter = 0; iter < 8; iter++) {
		uint16_t txcsr = m_rd16(MUSB_TXCSR(EP_BULK_IN));
		if (txcsr & MUSB_TXCSR_TXPKTRDY)
			break;

		if (!tx_cur_active) {
			lck_mtx_lock(&musb_tx_mtx);
			if (tx_head == tx_tail) {
				lck_mtx_unlock(&musb_tx_mtx);
				break;
			}
			tx_cur_active = true;
			tx_cur_pos = 0;
			tx_cur_need_zlp = ((tx_ring[tx_head & (TX_RING_SLOTS - 1)].len % bulk_maxpkt) == 0);
			lck_mtx_unlock(&musb_tx_mtx);
		}

		struct tx_slot *s = &tx_ring[tx_head & (TX_RING_SLOTS - 1)];
		uint16_t rem = s->len - tx_cur_pos;
		if (rem > 0) {
			uint16_t chunk = rem > bulk_maxpkt ? bulk_maxpkt : rem;
			fifo_write(EP_BULK_IN, s->data + tx_cur_pos, chunk);
			m_wr16(MUSB_TXCSR(EP_BULK_IN), MUSB_TXCSR_TXPKTRDY);
			tx_cur_pos += chunk;
			if (tx_cur_pos >= s->len && !tx_cur_need_zlp) {
				lck_mtx_lock(&musb_tx_mtx);
				tx_head++;
				tx_cur_active = false;
				lck_mtx_unlock(&musb_tx_mtx);
				rndis_tx_ok++;
			}
		} else if (tx_cur_need_zlp) {
			m_wr16(MUSB_TXCSR(EP_BULK_IN), MUSB_TXCSR_TXPKTRDY);
			tx_cur_need_zlp = false;
			lck_mtx_lock(&musb_tx_mtx);
			tx_head++;
			tx_cur_active = false;
			lck_mtx_unlock(&musb_tx_mtx);
			rndis_tx_ok++;
		}
	}
}

/* ---- XNU hakios.net.c link callbacks ---- */
static bool
musb_transmit(mbuf_t packet, size_t length)
{
	if (!rndis_link_up || length < ETHER_HDR_LEN || length > HAKIOS_NET_FRAME_MAX) {
		return false;
	}
	lck_mtx_lock(&musb_tx_mtx);
	if (tx_tail - tx_head >= TX_RING_SLOTS) {
		lck_mtx_unlock(&musb_tx_mtx);
		rndis_tx_err++;
		return false;
	}
	struct tx_slot *s = &tx_ring[tx_tail & (TX_RING_SLOTS - 1)];
	memset(s->data, 0, 44);
	put_le32(s->data + 0, RNDIS_PACKET_MSG);
	put_le32(s->data + 4, (uint32_t)(44 + length));
	put_le32(s->data + 8, 36); /* DataOffset from byte 8 -> byte 44 */
	put_le32(s->data + 12, (uint32_t)length);
	mbuf_copydata(packet, 0, length, s->data + 44);
	s->len = (uint16_t)(44 + length);
	tx_tail++;
	lck_mtx_unlock(&musb_tx_mtx);
	return true;
}

static unsigned int
musb_link_poll(void)
{
	/* USB polling runs in musb_usb_thread at 1-2 kHz */
	return 0;
}

static struct hakios_net_link musb_link = {
	.name = "Unisoc MUSB USB Ethernet (RNDIS)",
	.unit = 0,
	.address = { 0x02, 0x53, 0x52, 0x4e, 0x00, 0x01 },
	.wireless = false,
	.up = false,
	.transmit = musb_transmit,
	.poll = musb_link_poll,
};

static void
musb_usb_thread(__unused void *parameter, __unused wait_result_t result)
{
	if (!sprd_usb_hw_init()) {
		thread_terminate(current_thread());
		return;
	}
	if (!hakios_net_attach(&musb_link)) {
		printf("musb-net: hakios_net_attach(en0) failed\n");
		thread_terminate(current_thread());
		return;
	}
	usb_attached = true;

	for (;;) {
		uint8_t intrusb = m_rd8(MUSB_INTRUSB);
		(void)m_rd16(MUSB_INTRTX);
		(void)m_rd16(MUSB_INTRRX);
		if (intrusb & MUSB_INTR_RESET) {
			musb_on_bus_reset();
		}
		musb_poll_ep0();
		if (usb_configured) {
			musb_poll_rx();
			musb_poll_tx();
		}
		delay_for_interval(rndis_link_up ? 500 : 1000, NSEC_PER_USEC);
	}
}

void
hakios_musb_net_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("usb_net", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	if (kernel_thread_start(musb_usb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
