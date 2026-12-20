/*
 * UFS DMA buffer for the xuanyuan port.
 *
 * The driver wants one physically contiguous region for the command list,
 * UCD, response, PRDT and data. Asking the VM for it does not work
 * on this port: IOBufferMemoryDescriptor with kIOMemoryPhysicallyContiguous
 * never returns from the IOKit work loop, and IOMallocContiguous does not
 * return even from the bootstrap thread before matching - the machine freezes
 * at "ufsdma: allocating". Neither call is used here.
 *
 * The kernel's own static image is loaded as one contiguous blob, so a static,
 * page-aligned array inside it is physically contiguous as well, and
 * ml_static_vtop() gives its physical address without touching the allocator.
 */
#include "QcomUfsDmaWindow.h"

extern int kprintf(const char *, ...);
extern unsigned long ml_static_vtop(unsigned long virt);

static unsigned char ufs_dma_area[QCOM_UFS_DMA_BYTES] __attribute__((aligned(4096)));
static unsigned long ufs_dma_phys;

void qcom_ufs_dma_prepare(unsigned long bytes)
{
	if (bytes > QCOM_UFS_DMA_BYTES) {
		kprintf("ufsdma: requested %lu > static area %lu\n", bytes, (unsigned long) sizeof(ufs_dma_area));
		return;
	}
	ufs_dma_phys = ml_static_vtop((unsigned long)ufs_dma_area);
	kprintf("ufsdma: static area virt=%p phys=0x%lx bytes=%lu\n",
	        (void *)ufs_dma_area, ufs_dma_phys, (unsigned long) sizeof(ufs_dma_area));
}

void *qcom_ufs_dma_take(unsigned long *phys)
{
	if (ufs_dma_phys == 0) {
		ufs_dma_phys = ml_static_vtop((unsigned long)ufs_dma_area);
	}
	if (phys != 0) {
		*phys = ufs_dma_phys;
	}
	return ufs_dma_area;
}

unsigned long qcom_ufs_dma_size(void)
{
	return QCOM_UFS_DMA_BYTES;
}

/* UFS PHY probe. The live device tree puts the memory PHY at 0x1d80000
 * (ufsphy_mem@1d80000); the host controller sits at 0x1d84000. The driver takes
 * over a controller the firmware already initialised and never touches the PHY,
 * so if the link is dead this is where to look. */
extern unsigned long ml_io_map(unsigned long pa, unsigned long size);

static unsigned char *ufs_phy_base;
static int ufs_phy_mapped;

void qcom_ufs_phy_regs(unsigned *out)
{
	int i;
	if (!ufs_phy_mapped) {
		ufs_phy_mapped = 1;
		ufs_phy_base = (unsigned char *)ml_io_map(0x1d80000ul, 0x1000ul);
	}
	if (ufs_phy_base == 0) {
		for (i = 0; i < 6; i++) {
			out[i] = 0xdead0000u | (unsigned)i;
		}
		return;
	}
	for (i = 0; i < 6; i++) {
		out[i] = *(volatile unsigned *)(ufs_phy_base + i * 4u);
	}
}

/* Start the UFS PHY.
 *
 * Measured on hardware: the PHY window reads back 0x00000000 0x00000000
 * 0x00000000 0x00000028 0x00000006 0x00000018, i.e. the bus answers (clocks are
 * on) but POWER_DOWN_CONTROL (0x00) and START (0x04) are both clear, so the link
 * never comes up and the controller's NOP OUT is never answered. DadaUfs takes
 * over a controller the firmware already brought up and never touches the PHY.
 */
void qcom_ufs_phy_start(void)
{
	volatile unsigned *phy;
	unsigned i;
	if (!ufs_phy_mapped) {
		ufs_phy_mapped = 1;
		ufs_phy_base = (unsigned char *)ml_io_map(0x1d80000ul, 0x1000ul);
	}
	if (ufs_phy_base == 0) {
		kprintf("ufsphy: map failed\n");
		return;
	}
	phy = (volatile unsigned *)ufs_phy_base;
	kprintf("ufsphy: raw %08x %08x %08x %08x %08x %08x\n",
	        phy[0], phy[1], phy[2], phy[3], phy[4], phy[5]);

	/* Power cycle the block: assert power-down, release it, then start. The
	 * firmware left the PLL/lane tuning registers populated (0x28/0x06/0x18),
	 * so re-running only the power/start handshake is the first thing to try. */
	phy[0] = 1;
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < 10000u; i++) { __asm__ volatile("isb" ::: "memory"); }
	phy[0] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < 100000u; i++) { __asm__ volatile("isb" ::: "memory"); }
	phy[1] = 1;
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < 200000u; i++) { __asm__ volatile("isb" ::: "memory"); }

	kprintf("ufsphy: cycled %08x %08x %08x %08x | st %08x %08x\n",
	        phy[0], phy[1], phy[2], phy[3], phy[8], phy[9]);
}

/* GCC state for the UFS PHY, using the offsets the device driver already
 * documents in GccUfs.h: GDSCR power domains and the branch enables. If the
 * PHY window answers but the link never comes up, power-domain or branch state
 * is the next thing to rule out. */
extern unsigned long ml_io_map(unsigned long pa, unsigned long size);

static unsigned char *gcc_base;
static int gcc_mapped;

unsigned ufs_gcc_dbg[11] = { 0 };

void qcom_ufs_gcc_dump(unsigned *out)
{
	int i;
	for (i = 0; i < 11; i++) {
		out[i] = ufs_gcc_dbg[i];
	}
}

void qcom_ufs_gcc_report(void)
{
	volatile unsigned *g;
	unsigned int i, sw;
	static const unsigned offsets[] = {
		0x77004,  /* GCC_UFS_PHY_GDSCR */
		0x77018,  /* GCC_UFS_PHY_AXI_ENABLE */
		0x77028,  /* GCC_UFS_PHY_AHB_ENABLE */
		0x7702c,  /* TX_SYMBOL0 */
		0x77030,  /* RX_SYMBOL0 */
		0x7706c,  /* UNIPRO_CORE */
		0x7707c,  /* ICE_CORE */
		0x770bc,  /* PHY_AUX */
		0x770d8,  /* RX_SYMBOL1 */
		0x770f0,  /* AGGRE_UFS_PHY_AXI */
		0x9e000,  /* GCC_UFS_MEM_PHY_GDSCR */
	};
	if (!gcc_mapped) {
		gcc_mapped = 1;
		gcc_base = (unsigned char *)ml_io_map(0x100000ul, 0x100000ul);
	}
	if (gcc_base == 0) {
		kprintf("gccufs: map failed\n");
		return;
	}
	g = (volatile unsigned *)gcc_base;
	for (i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
		ufs_gcc_dbg[i] = *(volatile unsigned *)(gcc_base + offsets[i]);
		kprintf("gccufs: %06x = %08x\n", offsets[i], ufs_gcc_dbg[i]);
	}
	/* Read-only: writing GCC branch enables from here wedged the SoC. */
}

/* Turn the two UFS PHY power domains on.
 *
 * Measured: GCC_UFS_PHY_GDSCR (0x77004) = 0xfa22f800 and
 * GCC_UFS_MEM_PHY_GDSCR (0x9e000) = 0xfa222800. Both have PWR_ON (bit 16) clear,
 * i.e. the domains are powered down; the branch clocks are enabled but the
 * domain they belong to is off, which is why the PHY answers register reads
 * (the window stays mapped) yet never brings the link up.
 *
 * GDSCR bit 0 = SW_PWR_UP, bit 1 = SW_PWR_DOWN, bit 16 = PWR_ON (status).
 */
void qcom_ufs_power_up(void)
{
	volatile unsigned *gdscr;
	volatile unsigned *mem;
	unsigned i, val;

	if (!gcc_mapped) {
		gcc_mapped = 1;
		gcc_base = (unsigned char *)ml_io_map(0x100000ul, 0x100000ul);
	}
	if (gcc_base == 0) {
		kprintf("gccufs: map failed\n");
		return;
	}
	gdscr = (volatile unsigned *)(gcc_base + 0x77004);
	mem = (volatile unsigned *)(gcc_base + 0x9e000);

	*gdscr = (*gdscr & ~2u) | 1u;      /* SW_PWR_UP, clear SW_PWR_DOWN */
	*mem   = (*mem & ~2u) | 1u;
	__asm__ volatile("dsb sy" ::: "memory");

	for (i = 0; i < 200000u; i++) {
		if (((*gdscr) & (1u << 16)) && ((*mem) & (1u << 16))) {
			break;
		}
		__asm__ volatile("isb" ::: "memory");
	}
	val = *gdscr;
	kprintf("gccufs: after power up gdscr=%08x mem=%08x (waited %u)\n",
	        val, *mem, i);
}

/* ---- SM8750 UFS PHY initialisation tables (QSERDES_UFS_V7 + QPHY_V6_PCS) ----
 * Values are the upstream Linux tables from
 *   [PATCH v2 2/6] phy: qcom-qmp-ufs: Add PHY Configuration support for sm8750
 * Block bases from qmp_ufs_offsets_v6: serdes 0x0000, pcs 0x0400, tx 0x1000,
 * rx 0x1200, tx2 0x1800, rx2 0x1a00. Layout: PHY_START 0x000,
 * POWER_DOWN_CONTROL 0x004, READY_STATUS 0x1a8 (all inside the PCS block).
 */
struct ufs_phy_cfg { unsigned int off; unsigned int val; };

static const struct ufs_phy_cfg sm8750_phy_serdes[] = {
	{ 0x0110, 0xd9 },
	{ 0x0174, 0x16 },
	{ 0x003c, 0x11 },
	{ 0x009c, 0x00 },
	{ 0x0120, 0x01 },
	{ 0x0124, 0x60 },
	{ 0x00f4, 0x1f },
	{ 0x00f8, 0x1f },
	{ 0x00fc, 0x07 },
	{ 0x0100, 0x20 },
	{ 0x0140, 0x04 },
	{ 0x013c, 0x40 },
	{ 0x0268, 0x06 },
	{ 0x0088, 0x41 },
	{ 0x0070, 0x06 },
	{ 0x0074, 0x18 },
	{ 0x0078, 0x14 },
	{ 0x026c, 0x06 },
	{ 0x0270, 0x18 },
	{ 0x0274, 0x14 },
	{ 0x0080, 0x7f },
	{ 0x0084, 0x06 },
	{ 0x0058, 0x92 },
	{ 0x005c, 0x1e },
	{ 0x0028, 0x4c },
	{ 0x0010, 0x06 },
	{ 0x0014, 0x18 },
	{ 0x0018, 0x14 },
	{ 0x0278, 0x06 },
	{ 0x027c, 0x18 },
	{ 0x0280, 0x14 },
	{ 0x0020, 0x99 },
	{ 0x0024, 0x07 },
	{ 0x0050, 0xbe },
	{ 0x0054, 0x23 },
};
static const struct ufs_phy_cfg sm8750_phy_tx[] = {
	{ 0x007c, 0x00 },
	{ 0x0030, 0x07 },
	{ 0x0034, 0x17 },
};
static const struct ufs_phy_cfg sm8750_phy_rx[] = {
	{ 0x00d4, 0x0c },
	{ 0x00dc, 0x0c },
	{ 0x00f0, 0x04 },
	{ 0x01cc, 0x14 },
	{ 0x00f4, 0x07 },
	{ 0x01d4, 0x0e },
	{ 0x0054, 0x02 },
	{ 0x0010, 0x1c },
	{ 0x0024, 0x06 },
	{ 0x0178, 0x8e },
	{ 0x01b4, 0x0f },
	{ 0x0218, 0xce },
	{ 0x021c, 0xce },
	{ 0x0220, 0x18 },
	{ 0x0224, 0x1a },
	{ 0x0228, 0x0f },
	{ 0x0230, 0x60 },
	{ 0x0234, 0x62 },
	{ 0x0248, 0x9a },
	{ 0x0254, 0xe2 },
	{ 0x0258, 0x06 },
	{ 0x0260, 0x1b },
	{ 0x0264, 0x1b },
	{ 0x0268, 0x98 },
	{ 0x026c, 0x9b },
	{ 0x0270, 0x2a },
	{ 0x0274, 0x12 },
	{ 0x027c, 0x06 },
	{ 0x0280, 0x01 },
	{ 0x0284, 0x93 },
	{ 0x0288, 0x93 },
	{ 0x028c, 0x60 },
	{ 0x0290, 0x99 },
	{ 0x0294, 0x5f },
	{ 0x0298, 0x92 },
	{ 0x029c, 0xe3 },
	{ 0x02a0, 0x06 },
	{ 0x02a8, 0x9b },
	{ 0x02ac, 0x9b },
	{ 0x02b0, 0x60 },
	{ 0x02b4, 0x99 },
	{ 0x02b8, 0x5f },
	{ 0x02bc, 0x92 },
	{ 0x02c0, 0xfb },
	{ 0x02c4, 0x06 },
	{ 0x0028, 0x1f },
	{ 0x0058, 0x94 },
	{ 0x00c4, 0xfa },
	{ 0x0348, 0x30 },
	{ 0x0380, 0x77 },
};
static const struct ufs_phy_cfg sm8750_phy_pcs[] = {
	{ 0x01fc, 0x02 },
	{ 0x01f4, 0x43 },
	{ 0x0020, 0x40 },
	{ 0x0030, 0x0f },
	{ 0x018c, 0x68 },
	{ 0x0240, 0x0e },
	{ 0x0244, 0x12 },
	{ 0x0248, 0x15 },
	{ 0x024c, 0x19 },
};
static const struct ufs_phy_cfg sm8750_phy_g4[] = {
	{ 0x0074, 0x04 },
	{ 0x00bc, 0x04 },
};


#define UFS_PHY_SERDES_BASE 0x0000u
#define UFS_PHY_PCS_BASE    0x0400u
#define UFS_PHY_TX_BASE     0x1000u
#define UFS_PHY_RX_BASE     0x1200u
#define UFS_PHY_TX2_BASE    0x1800u
#define UFS_PHY_RX2_BASE    0x1a00u

static void ufs_phy_wr(volatile unsigned char *base, struct ufs_phy_cfg const *t, unsigned n)
{
	unsigned i;
	for (i = 0; i < n; i++) {
		*(volatile unsigned *)(base + t[i].off) = t[i].val;
	}
}

static int ufs_phy_wait_bit(volatile unsigned char *base, unsigned off, unsigned bit, unsigned loops)
{
	unsigned i;
	for (i = 0; i < loops; i++) {
		if (*(volatile unsigned *)(base + off) & (1u << bit)) {
			return 1;
		}
		__asm__ volatile("isb" ::: "memory");
	}
	return 0;
}

/* Returns 1 when the PCS reports ready. */
int qcom_ufs_phy_init_tables(void)
{
	volatile unsigned char *phy;
	unsigned ready;

	if (!ufs_phy_mapped) {
		ufs_phy_mapped = 1;
		ufs_phy_base = (unsigned char *)ml_io_map(0x1d80000ul, 0x1000ul);
	}
	if (ufs_phy_base == 0) {
		kprintf("ufsphy: map failed\n");
		return 0;
	}
	phy = (volatile unsigned char *)ufs_phy_base;

	/* PCS power-down asserted while the tables are written. */
	*(volatile unsigned *)(phy + UFS_PHY_PCS_BASE + 0x004) = 1;
	__asm__ volatile("dsb sy" ::: "memory");

	ufs_phy_wr(phy + UFS_PHY_SERDES_BASE, sm8750_phy_serdes,
	           sizeof(sm8750_phy_serdes) / sizeof(sm8750_phy_serdes[0]));
	ufs_phy_wr(phy + UFS_PHY_TX_BASE, sm8750_phy_tx,
	           sizeof(sm8750_phy_tx) / sizeof(sm8750_phy_tx[0]));
	ufs_phy_wr(phy + UFS_PHY_RX_BASE, sm8750_phy_rx,
	           sizeof(sm8750_phy_rx) / sizeof(sm8750_phy_rx[0]));
	ufs_phy_wr(phy + UFS_PHY_TX2_BASE, sm8750_phy_tx,
	           sizeof(sm8750_phy_tx) / sizeof(sm8750_phy_tx[0]));
	ufs_phy_wr(phy + UFS_PHY_RX2_BASE, sm8750_phy_rx,
	           sizeof(sm8750_phy_rx) / sizeof(sm8750_phy_rx[0]));
	ufs_phy_wr(phy + UFS_PHY_PCS_BASE, sm8750_phy_pcs,
	           sizeof(sm8750_phy_pcs) / sizeof(sm8750_phy_pcs[0]));
	ufs_phy_wr(phy + UFS_PHY_PCS_BASE, sm8750_phy_g4,
	           sizeof(sm8750_phy_g4) / sizeof(sm8750_phy_g4[0]));
	__asm__ volatile("dsb sy" ::: "memory");

	/* Power up and start the PHY, then wait for PCS ready. */
	*(volatile unsigned *)(phy + UFS_PHY_PCS_BASE + 0x004) = 0;
	*(volatile unsigned *)(phy + UFS_PHY_PCS_BASE + 0x000) = 1;
	__asm__ volatile("dsb sy" ::: "memory");
	ready = ufs_phy_wait_bit(phy + UFS_PHY_PCS_BASE, 0x1a8, 0, 200000u);

	kprintf("ufsphy: init done ready=%u start=%08x pdown=%08x status=%08x\n",
	        ready,
	        *(volatile unsigned *)(phy + UFS_PHY_PCS_BASE + 0x000),
	        *(volatile unsigned *)(phy + UFS_PHY_PCS_BASE + 0x004),
	        *(volatile unsigned *)(phy + UFS_PHY_PCS_BASE + 0x1a8));
	return (int)ready;
}

/* Read-only snapshot of the UFS link state at the earliest possible moment.
 *
 * Nothing here writes to the controller or the PHY: measured on hardware, writes
 * to either window while the block is gated wedge the AXI bus. Reads are safe.
 * HCS bits[10:8] are UPMCRS: 0 = link active, 1 = hibernate.
 */
void qcom_ufs_early_state(void)
{
	unsigned char *base;
	unsigned cap = 0, hcs = 0, is = 0, utrl = 0;
	unsigned p0 = 0, p1 = 0, p2 = 0, p3 = 0;

	/* One mapping covers PHY (0x1d80000) and the host controller (0x1d84000).
	 * Two separate ml_io_map() calls at this point panicked with an invalid
	 * ticket lock, so keep it to a single allocation. */
	base = (unsigned char *)ml_io_map(0x1d80000ul, 0x8000ul);
	if (base == 0) {
		kprintf("QUDUFS map failed\n");
		return;
	}
	p0 = *(volatile unsigned *)(base + 0x00);
	p1 = *(volatile unsigned *)(base + 0x04);
	p2 = *(volatile unsigned *)(base + 0x08);
	p3 = *(volatile unsigned *)(base + 0x0c);
	cap = *(volatile unsigned *)(base + 0x4000);
	is = *(volatile unsigned *)(base + 0x4020);
	hcs = *(volatile unsigned *)(base + 0x4030);
	utrl = *(volatile unsigned *)(base + 0x4050);

	kprintf("QUDUFS cap=%08x hcs=%08x upmcrs=%u is=%08x utrl=%08x phy=%08x/%08x/%08x/%08x\n",
	        cap, hcs, (hcs >> 8) & 7u, is, utrl, p0, p1, p2, p3);
}
