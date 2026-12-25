// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * nezha N5: battery percentage from the bq27z561 fuel gauge (read only).
 *
 * nezha's DT (evidence/n0-20261026/live-props.txt) is pandora's: /soc/qcom,qupv3_1_geni_se@ac0000/i2c@a94000
 * (QUP wrapper 1 SE5, qcom,shared, GPI DMA only) with bq27z561_standlone@55 (charge-full-design 0x1a90 = 6800 mAh),
 * sc8585@6e, hl7606@53; its DMA engine qcom,gpi-dma@a00000 (12 GPIIs, gpii-mask 0x1f, ee-offset 0x10000,
 * iommus <apps-smmu 0xb6 0>). Port of data-a-live 91f1f246 patch 0240 (wsl/pandora_gpi.c, pandora_amp.c
 * pa_gauge/pa_gauge_read; built there as k0240, not yet run on a phone): polled GPI DMA I2C as Linux gpi.c and
 * i2c-qcom-geni GSI mode. nezha addition: the GPI's stream 0xb6 gets a stream match pointing where UFS's 0x60
 * points (as NezhaInput.c does for touch's 0x536/0x523), since the GPI reads its rings by bus address.
 *
 * Safety: nothing is ever written to the gauge (only standard-command reads: write 1 command byte, read 2). Before
 * each round the SE is watched for 50 ms; if anything else drives it (status busy or interrupt status moving),
 * the round is skipped. Our GCC votes are taken back after each round.
 *
 * Boot-args: nezha-battery=0 off (default)
 *                          1 one reading ~20 s after start, logged and shown on the row; no iOS service
 *                          2 a reading every 30 s and the IOPMPowerSource NezhaBattery (NezhaBatteryService.cpp):
 *                            the status-bar percentage, charging state
 * Row: native_battery_row (boot-progress "BATT", shown in the log ring).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <arm/caches_internal.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "NezhaBattery.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
extern void thread_deallocate(thread_t);
extern void IOSleep(unsigned int milliseconds);

char native_battery_row[120];
volatile int32_t nezha_battery_stage;   /* 1 thread, 2 smmu, 3 clocks, 4 gpi open, 5 read ok; negative: failed step */
static struct nezha_battery nb_last;
static volatile uint32_t nb_seq;
static unsigned nb_reads, nb_errors, nb_skipped;
static int nb_last_err;

bool
nezha_battery_get(struct nezha_battery *b, uint32_t *seq)
{
	if (!nb_last.valid) {
		return false;
	}
	*b = nb_last;
	*seq = __atomic_load_n(&nb_seq, __ATOMIC_ACQUIRE);
	return true;
}

/* ---- the GPI engine (pandora_gpi.c / pandora_gpi.h, unchanged logic) ---- */
#define PGPI_EL_SIZE       16u
#define PGPI_TRE_CHAIN     (1u << 0)
#define PGPI_TRE_IEOT      (1u << 9)
#define PGPI_TRE_LINK      (1u << 11)
#define PGPI_TRE_DMA       0x10u
#define PGPI_TRE_GO        0x20u
#define PGPI_TRE_CONFIG0   0x22u
#define PGPI_I2C_WRITE     1u
#define PGPI_I2C_READ      2u
#define PGPI_EV_XFER_DONE  0x22u
#define PGPI_CODE_ERROR    16u

typedef struct { uint32_t w[4]; } PgpiTre;
typedef struct { uint8_t clk_div, t_high, t_low, t_cycle; } PgpiI2cClock;

static PgpiTre
pgpi_i2c_config0(const PgpiI2cClock *c)
{
	PgpiTre t;
	t.w[0] = (uint32_t)c->t_low | (uint32_t)c->t_high << 8 | (uint32_t)c->t_cycle << 16 | 3u << 24;
	t.w[1] = 0;
	t.w[2] = c->clk_div & 0xfffu;
	t.w[3] = PGPI_TRE_CONFIG0 << 16 | PGPI_TRE_CHAIN;
	return t;
}

static PgpiTre
pgpi_i2c_go(uint32_t op, uint8_t addr, int stretch, uint32_t rx_len, int link)
{
	PgpiTre t;
	t.w[0] = (op & 0x1fu) | (uint32_t)(addr & 0x7fu) << 8 | (stretch ? 1u << 26 : 0u);
	t.w[1] = 0;
	t.w[2] = rx_len & 0xffffffu;
	t.w[3] = PGPI_TRE_GO << 16 | (link ? PGPI_TRE_LINK : PGPI_TRE_CHAIN);
	return t;
}

static PgpiTre
pgpi_dma(uint64_t pa, uint32_t len)
{
	PgpiTre t;
	t.w[0] = (uint32_t)pa;
	t.w[1] = (uint32_t)(pa >> 32);
	t.w[2] = len & 0xffffffu;
	t.w[3] = PGPI_TRE_DMA << 16 | PGPI_TRE_IEOT;
	return t;
}

typedef struct {
	vm_offset_t regs;
	uint32_t ee_offset, gpii, seid, proto;
	vm_offset_t mem;
	uint64_t mem_pa;
	uint32_t tx_wp, rx_wp, ev_rp, ev_wp;
	uint32_t block_len;
	bool open;
} NzGpi;

#define CH_CNTXT(n, k)     (0x20000u + 0x4000u * (n) + 0x80u * (k))
#define CH_QOS(n, k)       (0x2005cu + 0x4000u * (n) + 0x80u * (k))
#define CH_SCRATCH(n, k, i) (0x20060u + 0x4000u * (n) + 0x80u * (k) + 4u * (i))
#define EV_CNTXT(n)        (0x21000u + 0x4000u * (n))
#define CH_DB(n, k)        (0x22000u + 0x4000u * (n) + 0x8u * (k))
#define EV_DB(n)           (0x22100u + 0x4000u * (n))
#define CH_CMD(n)          (0x23008u + 0x4000u * (n))
#define EV_CMD(n)          (0x23010u + 0x4000u * (n))
#define TYPE_IRQ(n)        (0x23080u + 0x4000u * (n))
#define TYPE_IRQ_MSK(n)    (0x23088u + 0x4000u * (n))
#define SRC_CH_IRQ_MSK(n)  (0x23098u + 0x4000u * (n))
#define SRC_EV_IRQ_MSK(n)  (0x2309cu + 0x4000u * (n))
#define SRC_CH_IRQ_CLR(n)  (0x230a0u + 0x4000u * (n))
#define SRC_EV_IRQ_CLR(n)  (0x230a4u + 0x4000u * (n))
#define IEOB_IRQ_MSK(n)    (0x230b8u + 0x4000u * (n))
#define IEOB_IRQ_CLR(n)    (0x230c0u + 0x4000u * (n))
#define GLOB_IRQ_STTS(n)   (0x23100u + 0x4000u * (n))
#define GLOB_IRQ_EN(n)     (0x23108u + 0x4000u * (n))
#define GPII_IRQ_STTS(n)   (0x23118u + 0x4000u * (n))
#define GPII_IRQ_EN(n)     (0x23120u + 0x4000u * (n))
#define INTSET(n)          (0x23180u + 0x4000u * (n))
#define MSI_LSB(n)         (0x23188u + 0x4000u * (n))
#define MSI_MSB(n)         (0x2318cu + 0x4000u * (n))
#define ERROR_LOG(n)       (0x23200u + 0x4000u * (n))
#define CNTXT_SCRATCH(n, i) (0x23400u + 0x4000u * (n) + 4u * (i))
#define CX_CONFIG     0x00u
#define CX_LENGTH     0x04u
#define CX_BASE_LSB   0x08u
#define CX_BASE_MSB   0x0cu
#define CX_RP_LSB     0x10u
#define CX_INT_MOD    0x20u
#define CX_MSI_LSB    0x28u
#define CX_MSI_MSB    0x2cu
#define CX_RPU_LSB    0x30u
#define CX_RPU_MSB    0x34u
#define OP_ALLOCATE   0u
#define OP_START      1u
#define OP_STOP       2u
#define OP_RESET      9u
#define OP_DEALLOC    10u
#define ST_ALLOCATED  1u
#define ST_STARTED    2u
#define ST_STOPPED    3u
#define RING_LEN      (64u * PGPI_EL_SIZE)
#define EV_LEN        (128u * PGPI_EL_SIZE)
#define TX_RING       0x0000u
#define RX_RING       0x0400u
#define EV_RING       0x0800u
#define TX_BUF        0x1000u
#define RX_BUF        0x1800u
#define BUF_MAX       0x800u
#define MEM_LEN       0x2000u
#define PROTO_GPI     2u
#define CMD_TIMEOUT_MS 250u
#define XFER_TIMEOUT_MS 100u

static uint32_t
rd(const NzGpi *g, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(g->regs + off - g->ee_offset);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
wr(const NzGpi *g, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(g->regs + off - g->ee_offset) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static int
command(NzGpi *g, bool ev, uint32_t op, uint32_t chid, uint32_t state)
{
	const uint32_t n = g->gpii, cx = ev ? EV_CNTXT(n) : CH_CNTXT(n, chid);
	wr(g, ev ? EV_CMD(n) : CH_CMD(n), op << 24 | (ev ? 0u : chid));
	uint32_t now = 0;
	for (unsigned t = 0; t < CMD_TIMEOUT_MS * 10u; t++) {
		now = (rd(g, cx + CX_CONFIG) >> 20) & 0xfu;
		if (now == state) {
			break;
		}
		delay(100);
	}
	wr(g, ev ? SRC_EV_IRQ_CLR(n) : SRC_CH_IRQ_CLR(n), ev ? 1u : 1u << chid);
	if (now != state) {
		printf("NEZHA GPI: gpii %u %s %u opcode %u: state %u, wanted %u (type irq %#x glob %#x gpii %#x log %#x)\n", n,
		    ev ? "event ring" : "channel", chid, op, now, state, rd(g, TYPE_IRQ(n)), rd(g, GLOB_IRQ_STTS(n)),
		    rd(g, GPII_IRQ_STTS(n)), rd(g, ERROR_LOG(n)));
		return ETIMEDOUT;
	}
	return 0;
}

static void
put_tre(NzGpi *g, bool rx, const PgpiTre *t)
{
	uint32_t *wp = rx ? &g->rx_wp : &g->tx_wp;
	memcpy((void *)(g->mem + (rx ? RX_RING : TX_RING) + *wp), t, sizeof(*t));
	*wp = (*wp + PGPI_EL_SIZE) % RING_LEN;
}

static void
doorbell(NzGpi *g, bool rx)
{
	const uint32_t base = rx ? RX_RING : TX_RING, wp = rx ? g->rx_wp : g->tx_wp;
	clean_dcache64((addr64_t)(g->mem_pa + base), RING_LEN, TRUE);
	wr(g, CH_DB(g->gpii, rx ? 1u : 0u), (uint32_t)(g->mem_pa + base + wp));
}

static int
wait_done(NzGpi *g, uint32_t chid, uint32_t *len)
{
	const uint32_t n = g->gpii;
	for (unsigned t = 0; t < XFER_TIMEOUT_MS * 10u; t++) {
		const uint32_t hw = (uint32_t)(rd(g, EV_CNTXT(n) + CX_RP_LSB) - (uint32_t)(g->mem_pa + EV_RING));
		if (hw == g->ev_rp) {
			delay(100);
			continue;
		}
		flush_dcache64((addr64_t)(g->mem_pa + EV_RING), EV_LEN, TRUE);
		int result = -1;
		while (g->ev_rp != hw) {
			const uint32_t *w = (const uint32_t *)(g->mem + EV_RING + g->ev_rp);
			const uint32_t type = (w[3] >> 16) & 0xffu, ch = w[3] >> 24, code = w[2] >> 24;
			if (type == PGPI_EV_XFER_DONE && ch == chid && result < 0) {
				result = code == PGPI_CODE_ERROR ? EIO : 0;
				*len = w[2] & 0xffffffu;
			}
			g->ev_rp = (g->ev_rp + PGPI_EL_SIZE) % EV_LEN;
			g->ev_wp = (g->ev_wp + PGPI_EL_SIZE) % EV_LEN;
		}
		wr(g, EV_DB(n), (uint32_t)(g->mem_pa + EV_RING + g->ev_wp));
		wr(g, IEOB_IRQ_CLR(n), 1);
		if (result >= 0) {
			return result;
		}
	}
	printf("NEZHA GPI: gpii %u channel %u: no completion in %u ms (type irq %#x glob %#x gpii %#x log %#x)\n", n, chid,
	    XFER_TIMEOUT_MS, rd(g, TYPE_IRQ(n)), rd(g, GLOB_IRQ_STTS(n)), rd(g, GPII_IRQ_STTS(n)), rd(g, ERROR_LOG(n)));
	return ETIMEDOUT;
}

static int
gpi_open(NzGpi *g, uint64_t block_pa, uint32_t block_len, uint32_t ee_offset, uint32_t gpii, uint32_t seid,
    uint32_t proto)
{
	vm_offset_t mem = g->mem;
	uint64_t mem_pa = g->mem_pa;
	bzero(g, sizeof(*g));
	g->mem = mem;
	g->mem_pa = mem_pa;
	g->ee_offset = ee_offset;
	g->gpii = gpii;
	g->seid = seid;
	g->proto = proto;
	g->block_len = block_len;
	g->regs = ml_io_map_unmappable((vm_offset_t)block_pa, block_len, VM_WIMG_IO);
	if (!g->regs) {
		return ENOMEM;
	}
	const uint32_t n = gpii;
	if (((rd(g, CH_CNTXT(n, 0)) | rd(g, CH_CNTXT(n, 1)) | rd(g, EV_CNTXT(n))) >> 20) & 0xfu) {
		ml_io_unmap(g->regs, block_len);
		g->regs = 0;
		return EBUSY;   /* in use: left alone */
	}
	if (!g->mem) {   /* allocated once, kept (rings are reused across rounds) */
		if (kmem_alloc_contig(kernel_map, &g->mem, MEM_LEN, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO | KMA_PERMANENT,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			g->mem = 0;
			return ENOMEM;
		}
		g->mem_pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)g->mem));
	}
	bzero((void *)g->mem, MEM_LEN);
	clean_dcache64((addr64_t)g->mem_pa, MEM_LEN, TRUE);
	wr(g, TYPE_IRQ_MSK(n), 0x4fu);
	wr(g, IEOB_IRQ_MSK(n), 1);
	wr(g, SRC_CH_IRQ_MSK(n), 3);
	wr(g, SRC_EV_IRQ_MSK(n), 1);
	wr(g, GLOB_IRQ_EN(n), 0xf);
	wr(g, GPII_IRQ_EN(n), 0xf);
	wr(g, MSI_LSB(n), 0);
	wr(g, MSI_MSB(n), 0);
	wr(g, CNTXT_SCRATCH(n, 0), 0);
	wr(g, CNTXT_SCRATCH(n, 1), 0);
	wr(g, INTSET(n), 1);
	wr(g, ERROR_LOG(n), 0);
	int e = command(g, true, OP_ALLOCATE, 0, ST_ALLOCATED);
	if (e) {
		return e;
	}
	const uint64_t ev = g->mem_pa + EV_RING;
	wr(g, EV_CNTXT(n) + CX_CONFIG, PGPI_EL_SIZE << 24 | 1u << 16 | 2u);
	wr(g, EV_CNTXT(n) + CX_LENGTH, EV_LEN);
	wr(g, EV_CNTXT(n) + CX_BASE_LSB, (uint32_t)ev);
	wr(g, EV_CNTXT(n) + CX_BASE_MSB, (uint32_t)(ev >> 32));
	wr(g, EV_DB(n) + 4, (uint32_t)(ev >> 32));
	wr(g, EV_CNTXT(n) + CX_INT_MOD, 0);
	wr(g, EV_CNTXT(n) + CX_MSI_LSB, 0);
	wr(g, EV_CNTXT(n) + CX_MSI_MSB, 0);
	wr(g, EV_CNTXT(n) + CX_RPU_LSB, 0);
	wr(g, EV_CNTXT(n) + CX_RPU_MSB, 0);
	g->ev_wp = EV_LEN - PGPI_EL_SIZE;
	wr(g, EV_DB(n), (uint32_t)(ev + g->ev_wp));
	for (uint32_t k = 0; k < 2 && !e; k++) {
		const uint64_t ring = g->mem_pa + (k ? RX_RING : TX_RING);
		e = command(g, false, OP_ALLOCATE, k, ST_ALLOCATED);
		if (e) {
			break;
		}
		wr(g, CH_CNTXT(n, k) + CX_CONFIG, PGPI_EL_SIZE << 24 | 0u << 14 | (k ? 0u : 1u) << 3 | PROTO_GPI);
		wr(g, CH_CNTXT(n, k) + CX_LENGTH, RING_LEN);
		wr(g, CH_CNTXT(n, k) + CX_BASE_LSB, (uint32_t)ring);
		wr(g, CH_CNTXT(n, k) + CX_BASE_MSB, (uint32_t)(ring >> 32));
		wr(g, CH_DB(n, k) + 4, (uint32_t)(ring >> 32));
		wr(g, CH_SCRATCH(n, k, 0), (1u - k) << 16 | (proto & 0xfu) << 4 | (seid & 7u));
		wr(g, CH_SCRATCH(n, k, 1), 0);
		wr(g, CH_SCRATCH(n, k, 2), 0);
		wr(g, CH_SCRATCH(n, k, 3), 0);
		wr(g, CH_QOS(n, k), 1);
	}
	for (uint32_t k = 0; k < 2 && !e; k++) {
		e = command(g, false, OP_START, k, ST_STARTED);
	}
	g->open = e == 0;
	return e;
}

static int
gpi_i2c(NzGpi *g, const PgpiI2cClock *clk, uint8_t addr, const uint8_t *w, unsigned nw, uint8_t *r, unsigned nr)
{
	if (!g->open || nw > BUF_MAX || nr > BUF_MAX || (!nw && !nr)) {
		return EINVAL;
	}
	uint32_t len = 0;
	int e = 0;
	bool config = true;
	if (nw) {
		memcpy((void *)(g->mem + TX_BUF), w, nw);
		clean_dcache64((addr64_t)(g->mem_pa + TX_BUF), BUF_MAX, TRUE);
		PgpiTre t = pgpi_i2c_config0(clk);
		put_tre(g, false, &t);
		t = pgpi_i2c_go(PGPI_I2C_WRITE, addr, nr != 0, nw, 0);
		put_tre(g, false, &t);
		t = pgpi_dma(g->mem_pa + TX_BUF, nw);
		put_tre(g, false, &t);
		doorbell(g, false);
		e = wait_done(g, 0, &len);
		config = false;
	}
	if (!e && nr) {
		flush_dcache64((addr64_t)(g->mem_pa + RX_BUF), BUF_MAX, TRUE);
		PgpiTre t = pgpi_dma(g->mem_pa + RX_BUF, nr);
		put_tre(g, true, &t);
		if (config) {
			t = pgpi_i2c_config0(clk);
			put_tre(g, false, &t);
		}
		t = pgpi_i2c_go(PGPI_I2C_READ, addr, 0, nr, 1);
		put_tre(g, false, &t);
		doorbell(g, true);
		doorbell(g, false);
		e = wait_done(g, 1, &len);
		flush_dcache64((addr64_t)(g->mem_pa + RX_BUF), BUF_MAX, TRUE);
		memcpy(r, (const void *)(g->mem + RX_BUF), nr);
	}
	return e;
}

static void
gpi_close(NzGpi *g)
{
	if (!g->regs) {
		return;
	}
	const uint32_t n = g->gpii;
	if (g->open) {
		for (uint32_t k = 0; k < 2; k++) {
			(void)command(g, false, OP_STOP, k, ST_STOPPED);
			(void)command(g, false, OP_RESET, k, ST_ALLOCATED);
		}
	}
	for (uint32_t k = 0; k < 2; k++) {
		wr(g, CH_CMD(n), OP_DEALLOC << 24 | k);
		delay(1000);
		wr(g, SRC_CH_IRQ_CLR(n), 1u << k);
	}
	(void)command(g, true, OP_RESET, 0, ST_ALLOCATED);
	wr(g, EV_CMD(n), OP_DEALLOC << 24);
	delay(1000);
	wr(g, SRC_EV_IRQ_CLR(n), 1);
	wr(g, TYPE_IRQ_MSK(n), 0);
	wr(g, IEOB_IRQ_MSK(n), 0);
	wr(g, SRC_CH_IRQ_MSK(n), 0);
	wr(g, SRC_EV_IRQ_MSK(n), 0);
	wr(g, GLOB_IRQ_EN(n), 0);
	wr(g, GPII_IRQ_EN(n), 0);
	wr(g, INTSET(n), 0);
	ml_io_unmap(g->regs, g->block_len);
	g->regs = 0;
	g->open = false;
}

/* ---- the bus: GCC votes, SE5, SMMU (pandora_amp.c pa_gauge) ---- */
#define NB_GCC_PA    0x00100000u
#define NB_VOTE      0x52008u
#define NB_VOTE_BITS ((0xfu << 18) | (1u << 27))   /* wrapper 1 core (18, 19), m_axi (20), s_ahb (21); SE5 (27) */
#define NB_SE_PA     0x00a94000u
#define NB_GPI_PA    0x00a00000u
#define NB_GPI_LEN   0x60000u
#define NB_GPI_EE    0x10000u
#define NB_GPII_MASK 0x1fu
#define NB_SMMU_PA   0x15000000u
#define NB_GPI_SID   0xb6u                          /* qcom,gpi-dma@a00000 iommus <apps-smmu 0xb6 0> */
#define SE_STATUS    0x040u
#define SE_MCLK      0x048u
#define SE_IRQ       0x610u
#define SE_SCL       0x278u
#define BQ_ADDR      0x55u

static vm_offset_t nb_gcc, nb_smmu;
static NzGpi nb_gpi;
static int nb_chan;

static uint32_t
mr(vm_offset_t b, uint32_t o)
{
	uint32_t v = *(volatile uint32_t *)(b + o);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
mw(vm_offset_t b, uint32_t o, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
nb_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&nb_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* Stream 0xb6 to where UFS's stream 0x60 goes (the firmware's pass-through), as NezhaInput.c pt_smmu_setup. */
static int
nb_smmu_setup(void)
{
	uint32_t nsmr = mr(nb_smmu, 0x20) & 0xff, s2cr = 0;
	bool found = false;
	for (unsigned i = 0; i < nsmr; i++) {
		uint32_t smr = mr(nb_smmu, 0x800 + 4 * i);
		if ((smr & 0x80000000u) && ((0x60u ^ smr) & ~(smr >> 16) & 0x7fff) == 0) {
			s2cr = mr(nb_smmu, 0xc00 + 4 * i);
			found = true;
			break;
		}
	}
	if (!found || ((s2cr >> 16) & 3) != 0) {
		printf("NEZHA BATTERY: no UFS stream match to copy (s2cr %#x)\n", s2cr);
		return ENODEV;
	}
	unsigned i, freei = ~0u;
	for (i = 0; i < nsmr; i++) {
		uint32_t smr = mr(nb_smmu, 0x800 + 4 * i);
		if (!(smr & 0x80000000u)) {
			if (freei == ~0u) {
				freei = i;
			}
			continue;
		}
		if (((NB_GPI_SID ^ smr) & ~(smr >> 16) & 0x7fff) == 0) {
			printf("NEZHA BATTERY: sid %#x already matched by SMR %u (S2CR %#x)\n", NB_GPI_SID, i, mr(nb_smmu, 0xc00 + 4 * i));
			return 0;
		}
	}
	if (freei == ~0u) {
		return ENOSPC;
	}
	mw(nb_smmu, 0xc00 + 4 * freei, s2cr);
	mw(nb_smmu, 0x800 + 4 * freei, 0x80000000u | NB_GPI_SID);
	printf("NEZHA BATTERY: SMR %u = sid %#x -> S2CR %#x (as UFS)\n", freei, NB_GPI_SID, mr(nb_smmu, 0xc00 + 4 * freei));
	return 0;
}

static bool
nb_on(uint32_t cbcr)
{
	return !(mr(nb_gcc, cbcr) & 0x80000000u);
}

static int
le16s(const uint8_t v[2])
{
	return (int16_t)(v[0] | v[1] << 8);
}

/* One round: votes, SE quiet check, GPI open, ten standard-command reads, close, votes back. */
static int
nb_round(bool verbose)
{
	static const uint32_t br[5] = {0x2315c, 0x23148, 0x23140, 0x23144, 0x18508};
	static const uint8_t cmd[] = {0x08, 0x0c, 0x06, 0x2c, 0x10, 0x12, 0x3c, 0x2a, 0x2e, 0x0a};
	uint8_t v[sizeof(cmd)][2];
	const uint32_t vote = mr(nb_gcc, NB_VOTE);
	int e = 0;
	mw(nb_gcc, NB_VOTE, vote | NB_VOTE_BITS);
	for (unsigned i = 0; i < 5 && !e; i++) {
		for (unsigned t = 0; t < 10000 && !nb_on(br[i]); t++) {
			delay(1);
		}
		if (!nb_on(br[i])) {
			printf("NEZHA BATTERY: clock %#x stays off (%#x)\n", br[i], mr(nb_gcc, br[i]));
			e = -3;
		}
	}
	vm_offset_t se = e ? 0 : ml_io_map_unmappable(NB_SE_PA, 0x4000, VM_WIMG_IO);
	if (!e && !se) {
		e = ENOMEM;
	}
	if (!e) {
		unsigned busy = 0, changed = 0;
		uint32_t irq = mr(se, SE_IRQ);
		for (unsigned i = 0; i < 50; i++) {
			busy += mr(se, SE_STATUS) & 1u;
			const uint32_t now = mr(se, SE_IRQ);
			changed += now != irq;
			irq = now;
			nb_sleep(1);
		}
		if (busy || changed) {
			nb_skipped++;
			e = EBUSY;
		}
	}
	if (!e) {
		const uint32_t mclk = mr(se, SE_MCLK), scl = mr(se, SE_SCL);
		PgpiI2cClock clk = {(uint8_t)((mclk >> 4) & 0xfffu), (uint8_t)((scl >> 20) & 0x3ffu),
		                    (uint8_t)((scl >> 10) & 0x3ffu), (uint8_t)(scl & 0x3ffu)};
		if (!clk.clk_div || !clk.t_cycle) {
			clk = (PgpiI2cClock){2, 5, 12, 24};   /* i2c-qcom-geni 400 kHz */
		}
		e = EBUSY;
		for (uint32_t n = 0; n < 12 && e == EBUSY; n++) {
			if (NB_GPII_MASK & (1u << n)) {
				e = gpi_open(&nb_gpi, NB_GPI_PA, NB_GPI_LEN, NB_GPI_EE, n, 5, 3);
			}
		}
		if (verbose) {
			printf("NEZHA BATTERY: GPI open %d (gpii %u, rings %#llx); clock div %u high %u low %u cycle %u\n", e,
			    nb_gpi.gpii, nb_gpi.mem_pa, clk.clk_div, clk.t_high, clk.t_low, clk.t_cycle);
		}
		if (!e) {
			nezha_battery_stage = nezha_battery_stage < 4 ? 4 : nezha_battery_stage;
		}
		for (unsigned i = 0; i < sizeof(cmd) && !e; i++) {
			v[i][0] = v[i][1] = 0;
			e = gpi_i2c(&nb_gpi, &clk, BQ_ADDR, &cmd[i], 1, v[i], 2);
			if (verbose) {
				printf("NEZHA BATTERY: gauge %#04x = %u (%#06x) err %d\n", cmd[i], (unsigned)(v[i][0] | v[i][1] << 8),
				    (unsigned)(v[i][0] | v[i][1] << 8), e);
			}
		}
		gpi_close(&nb_gpi);
	}
	if (se) {
		ml_io_unmap(se, 0x4000);
	}
	mw(nb_gcc, NB_VOTE, mr(nb_gcc, NB_VOTE) & ~(NB_VOTE_BITS & ~vote));
	if (e) {
		return e;
	}
	struct nezha_battery b = {0};
	b.voltage_mv = le16s(v[0]) & 0xffff;
	b.current_ma = le16s(v[1]);                  /* bq27z561: positive while charging */
	const int dk = (int)(v[2][0] | v[2][1] << 8);
	b.temperature_c10 = dk - 2732;               /* 0.1 K -> 0.1 C */
	b.percent = (int)(v[3][0] | v[3][1] << 8);
	b.remaining_mah = (int)(v[4][0] | v[4][1] << 8);
	b.full_mah = (int)(v[5][0] | v[5][1] << 8);
	b.design_mah = (int)(v[6][0] | v[6][1] << 8);
	b.cycles = (int)(v[7][0] | v[7][1] << 8);
	b.health = (int)(v[8][0] | v[8][1] << 8);
	b.flags = (int)(v[9][0] | v[9][1] << 8);
	/* plausibility: a gauge that answers with garbage is not used */
	if (b.percent > 100 || b.voltage_mv < 2500 || b.voltage_mv > 5000) {
		printf("NEZHA BATTERY: implausible reading %d%% %d mV; not used\n", b.percent, b.voltage_mv);
		return EINVAL;
	}
	b.charging = b.current_ma > 20;
	b.external = b.current_ma > 20 || b.percent >= 100;   /* no charger reading here: charging current implies it */
	b.full = b.percent >= 100 && b.current_ma > -20;
	b.valid = 1;
	nb_last = b;
	__atomic_fetch_add(&nb_seq, 1, __ATOMIC_RELEASE);
	nezha_battery_stage = 5;
	return 0;
}

extern volatile int32_t nezha_battery_service_stats[4];   /* NezhaBatteryService.cpp */

static void
nb_row(int mode)
{
	const struct nezha_battery *b = &nb_last;
	snprintf(native_battery_row, sizeof(native_battery_row),
	    "N5 BATT m=%d st=%d svc=%d %d%% %dmV %dmA %d.%dC %d/%d/%dmAh cyc=%d f=%#x | rd=%u err=%u(%d) skip=%u seq=%u",
	    mode, nezha_battery_stage, nezha_battery_service_stats[0], b->percent, b->voltage_mv, b->current_ma, b->temperature_c10 / 10,
	    (b->temperature_c10 < 0 ? -b->temperature_c10 : b->temperature_c10) % 10, b->remaining_mah, b->full_mah,
	    b->design_mah, b->cycles, b->flags, nb_reads, nb_errors, nb_last_err, nb_skipped, nb_seq);
}

extern void nezha_battery_service_start(void);   /* NezhaBatteryService.cpp */

static void
nb_thread(void *arg, __unused wait_result_t wr)
{
	const int mode = (int)(uintptr_t)arg;
	thread_set_thread_name(current_thread(), "nezha-battery");
	nezha_battery_stage = 1;
	nb_row(mode);
	IOSleep(20000);   /* after touch/GPU start-up; this is not urgent */
	nb_gcc = ml_io_map_unmappable(NB_GCC_PA, 0x1f0000, VM_WIMG_IO);
	nb_smmu = ml_io_map(NB_SMMU_PA, 0x1000);
	if (!nb_gcc || !nb_smmu) {
		nezha_battery_stage = -1;
		nb_row(mode);
		return;
	}
	if (nb_smmu_setup()) {
		nezha_battery_stage = -2;
		nb_row(mode);
		return;
	}
	nezha_battery_stage = 3;
	bool service = false;
	for (unsigned round = 0;; round++) {
		const int e = nb_round(round < 2);
		if (e) {
			nb_errors++;
			nb_last_err = e;
		} else {
			nb_reads++;
		}
		if (round < 2 || e) {
			printf("NEZHA BATTERY: round %u: %d; %d%% %d mV %d mA\n", round, e, nb_last.percent, nb_last.voltage_mv,
			    nb_last.current_ma);
		}
		nb_row(mode);
		if (mode < 2) {
			break;
		}
		if (!service && nb_last.valid) {
			service = true;
			nezha_battery_service_start();
		}
		if (nb_errors >= 20 && !nb_reads) {
			printf("NEZHA BATTERY: no reading in 20 rounds; stopped\n");
			break;
		}
		IOSleep(30000);
	}
	nb_row(mode);
}

/* From nezha_input_start. */
void nezha_battery_start(void);
void
nezha_battery_start(void)
{
	static bool started;
	int mode = 0;
	thread_t thread;
	if (started) {
		return;
	}
	started = true;
	(void)PE_parse_boot_argn("nezha-battery", &mode, sizeof(mode));
	if (mode <= 0) {
		return;
	}
	if (kernel_thread_start(nb_thread, (void *)(uintptr_t)mode, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
