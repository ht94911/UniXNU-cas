/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * nezha N5: unattended runs (no photographs, no key presses). Port of data-a-live
 * xnu/patches/0129-pandora-log-file-and-psci-restart.patch (console log ring in a pinned file,
 * PSCI SYSTEM_RESET as PE_halt_restart, pandora_reboot_after) and 0159 (frame dumps into the
 * same file), rewritten for nezha's storage: every write goes through ShengUfs
 * native_ufs_log_write (package/ShengUfs/pinned-file-log.patch), which accepts only blocks of
 * /data/unixnu/log.img (ADT /chosen/unixnu-log-extents) clear of the root and Data files.
 *
 * Differences from pandora: the console text is copied from XNU's message buffer (msgbufp)
 * instead of a console tap (no XNU patch); the boot-progress text (package/boot-progress,
 * nezha_diag_rows: diagnostic page, TOUCH/THID/GPU/DATA status lines, live banner with CPU/GPU
 * rows) is appended whenever it changes; frames are taken from the panel mapping that
 * boot-progress binds (boot_progress_panic_vinfo); the panic hook flushes without the UFS mutex.
 *
 * Boot-args:
 *   nezha-log=N             flush the log every N seconds (0/absent: no log; restart hook only)
 *   nezha-log-diag=S        boot-progress text every S seconds when changed (default 5; full copy every 60 s)
 *   nezha-log-fb=S          a frame every S seconds (default 0 = only at reset/panic, if a slot fits)
 *   nezha-log-fbscale=K     timer frames keep every K-th pixel and row (default 2); reset/panic frames are full resolution
 *   nezha-reboot-after=N    PSCI SYSTEM_RESET N seconds after boot (0/absent: never)
 *   nezha-panic-reset=S     after a panic: final log flush, then reset S seconds later (0/absent: stay)
 *   nezha-usb-probe=1       read-only USB state lines at 5 s and 60 s (USB=...; see nz_usb_probe)
 *   (an iOS restart or halt always resets through PSCI.)
 *
 * File layout, 4 KiB blocks (tools/nezha_log.py decodes it):
 *   block 0      header struct nz_head ("NEZHALOG" v1)
 *   1..1024      text ring (4 MiB): byte n of the stream is at ring offset n % 4 MiB
 *   1025..       frame slots: block 0 struct nz_fbhead ("NEZHAFB1"), then width*height BGRA pixels
 * The header's boot_id ties frames to this boot; a slot is invalidated before it is rewritten.
 */
#include <stdarg.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/msgbuf.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

extern int native_ufs_log_open(uint64_t *firstLba, uint64_t *blocks, const char **why) __attribute__((weak_import));
extern int native_ufs_log_write(uint64_t rel, uint32_t blocks, const void *src) __attribute__((weak_import));
extern int native_ufs_log_sync(void) __attribute__((weak_import));
extern void native_ufs_log_panic(void) __attribute__((weak_import));
extern const char *volatile native_ufs_log_why __attribute__((weak_import));
extern char nezha_diag_rows[96][120] __attribute__((weak_import));
extern unsigned native_legacy_clients_dump(char *,unsigned);
extern unsigned native_legacy_state_words(char *,unsigned);
static char nz_iomfb_dump[16384];static uint32_t nz_iomfb_sum;

extern char boot_progress_panic_text[256] __attribute__((weak_import));
struct nz_vinfo { unsigned height, width, depth, stride; uintptr_t frame; };  /* BootProgressPulse.h bp_panic_info */
extern struct nz_vinfo boot_progress_panic_vinfo __attribute__((weak_import));
extern int (*PE_halt_restart)(unsigned int type);
extern char *debug_buf_base, *debug_buf_ptr;
extern unsigned int debug_buf_size;
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);

#define NZ_BLOCK        4096u
#define NZ_RING         (4u << 20)
#define NZ_RING_BLOCKS  (NZ_RING / NZ_BLOCK)
#define NZ_FB_FIRST     (1u + NZ_RING_BLOCKS)
#define NZ_FB_SLOTS_MAX 16u
#define NZ_CHUNK_BLOCKS 64u

/* PE_halt_restart types (IOKit/IOPlatformExpert.h). */
enum { kHalt = 0, kRestart = 1, kPanicRestart = 4, kPanicBegin = 7, kPanicRestartNoCallouts = 9, kPanicDiagDone = 10 };
enum { R_RUNNING = 0, R_REBOOT_AFTER = 1, R_PANIC = 2, R_RESTART = 3, R_HALT = 4 };

struct nz_head {
	char magic[8];                  /* "NEZHALOG" */
	uint32_t version, ring_size;
	uint64_t total, seq, boot_id, uptime_ms;
	uint32_t reason, fb_first, fb_slot_blocks, fb_slots, fb_count, flags;
	char tag[32];
	char why[64];                   /* last log problem, or empty */
};
struct nz_fbhead {
	char magic[8];                  /* "NEZHAFB1" */
	uint64_t boot_id, uptime_ms;
	uint32_t seq, width, height, scale, src_width, src_height, format, why;
};

static char nz_ring[NZ_RING] __attribute__((aligned(4096)));
static uint8_t nz_chunk[NZ_CHUNK_BLOCKS * NZ_BLOCK] __attribute__((aligned(4096)));
static volatile uint64_t nz_total;
static uint64_t nz_flushed, nz_seq, nz_boot_id, nz_file_blocks;
static uint32_t nz_reason, nz_fb_slot_blocks, nz_fb_slots, nz_fb_count, nz_fb_scale = 2;
static char nz_why[64];
static volatile int nz_ready;           /* log file open */
static volatile int nz_panicked;
static uint32_t nz_panic_reset;
volatile uint32_t nezha_log_state;      /* 0 off, 1 waiting for UFS, 2 writing, 3 write error */
static volatile int nz_io;              /* nz_chunk and the file: one writer at a time (not in a panic) */

static int
nz_io_take(uint32_t tries)
{
	for (uint32_t i = 0; i < tries; i++) {
		if (!__atomic_exchange_n(&nz_io, 1, __ATOMIC_ACQUIRE)) {
			return 1;
		}
		delay(1000);
	}
	return 0;
}

static void
nz_io_give(void)
{
	__atomic_store_n(&nz_io, 0, __ATOMIC_RELEASE);
}

static uint64_t
nz_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
nz_put(const char *s, size_t n)
{
	uint64_t t = nz_total;
	for (size_t i = 0; i < n; i++) {
		nz_ring[(t + i) % NZ_RING] = s[i];
	}
	__atomic_store_n(&nz_total, t + n, __ATOMIC_RELEASE);
}

static void
nz_puts(const char *s)
{
	nz_put(s, strlen(s));
}

static void
nz_printf(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (n > 0) {
		nz_put(b, MIN((size_t)n, sizeof(b) - 1));
	}
}

/* Printable text only: NULs and binary bytes of the source buffers are dropped. */
static void
nz_put_text(const char *s, size_t n)
{
	char b[256];
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];
		if ((c >= 32 && c < 127) || c == '\n' || c == '\t') {
			b[k++] = c;
		}
		if (k == sizeof(b)) {
			nz_put(b, k);
			k = 0;
		}
	}
	if (k) {
		nz_put(b, k);
	}
}

/* ---- console: XNU's message buffer ------------------------------------------------------- */
static char *nz_mb_buf;
static int nz_mb_size, nz_mb_x;

static void
nz_pump_msgbuf(void)
{
	struct msgbuf *m = msgbufp;
	if (!m || m->msg_magic != MSG_MAGIC || !m->msg_bufc || m->msg_size <= 0) {
		return;
	}
	char *buf = m->msg_bufc;
	int size = m->msg_size, x = __atomic_load_n(&m->msg_bufx, __ATOMIC_RELAXED);
	if (x < 0 || x >= size) {
		return;
	}
	if (buf != nz_mb_buf || size != nz_mb_size) {
		if (nz_mb_buf) {
			nz_puts("\n[nezha-log: message buffer resized]\n");
		}
		/* Everything still in the buffer, oldest first. */
		nz_put_text(buf + x, (size_t)(size - x));
		nz_put_text(buf, (size_t)x);
		nz_mb_buf = buf;
		nz_mb_size = size;
		nz_mb_x = x;
		return;
	}
	if (x == nz_mb_x) {
		return;
	}
	if (x > nz_mb_x) {
		nz_put_text(buf + nz_mb_x, (size_t)(x - nz_mb_x));
	} else {
		nz_put_text(buf + nz_mb_x, (size_t)(size - nz_mb_x));
		nz_put_text(buf, (size_t)x);
	}
	nz_mb_x = x;
}

/* ---- boot-progress text ------------------------------------------------------------------- */
static uint32_t nz_row_sum[96];

static uint32_t
nz_sum(const char *s)
{
	uint32_t h = 2166136261u;
	for (unsigned i = 0; i < 120 && s[i]; i++) {
		h = (h ^ (uint8_t)s[i]) * 16777619u;
	}
	return h;
}

static void
nz_diag(int full)
{
	if (!&nezha_diag_rows) {
		return;
	}
	uint64_t ms = nz_ms();
	unsigned bytes=native_legacy_clients_dump(nz_iomfb_dump,sizeof(nz_iomfb_dump));
	if(bytes>=sizeof(nz_iomfb_dump))bytes=sizeof(nz_iomfb_dump)-1;
	nz_iomfb_dump[bytes]=0;
	uint32_t client_sum=2166136261u;
	for(unsigned i=0;i<bytes;++i)client_sum=(client_sum^(uint8_t)nz_iomfb_dump[i])*16777619u;
	if(full || client_sum!=nz_iomfb_sum) {
		nz_iomfb_sum=client_sum;
		char *line=nz_iomfb_dump;
		while(*line) {
			char *end=strchr(line,'\n');if(end)*end=0;
			nz_printf("[%5llu.%03llu] IOMFB %s\n",ms/1000,ms%1000,line);
			if(!end)break;line=end+1;
		}
		native_legacy_state_words(nz_iomfb_dump,sizeof(nz_iomfb_dump));
		nz_printf("[%5llu.%03llu] IOMFB STATE %s\n",ms/1000,ms%1000,nz_iomfb_dump);
	}
	int any = 0;
	for (unsigned r = 0; r < 96; r++) {
		char row[121];
		memcpy(row, nezha_diag_rows[r], 120);
		row[120] = 0;
		uint32_t h = nz_sum(row);
		if (!full && h == nz_row_sum[r]) {
			continue;
		}
		nz_row_sum[r] = h;
		if (!row[0]) {
			continue;
		}
		if (!any) {
			nz_printf("\n[%5llu.%03llu] ==== DIAG%s ====\n", ms / 1000, ms % 1000, full ? " (full)" : "");
			any = 1;
		}
		nz_printf("[%5llu.%03llu] D%02u %s\n", ms / 1000, ms % 1000, r, row);
	}
}

/* ---- storage ------------------------------------------------------------------------------ */
static int
nz_write_head(void)
{
	struct nz_head *h = (struct nz_head *)nz_chunk;
	bzero(nz_chunk, NZ_BLOCK);
	memcpy(h->magic, "NEZHALOG", 8);
	h->version = 1;
	h->ring_size = NZ_RING;
	h->total = nz_total;
	h->seq = ++nz_seq;
	h->boot_id = nz_boot_id;
	h->uptime_ms = nz_ms();
	h->reason = nz_reason;
	h->fb_first = NZ_FB_FIRST;
	h->fb_slot_blocks = nz_fb_slot_blocks;
	h->fb_slots = nz_fb_slots;
	h->fb_count = nz_fb_count;
	h->flags = nz_panicked ? 1 : 0;
	(void)PE_parse_boot_argn("nezha-build-tag", h->tag, sizeof(h->tag));
	strlcpy(h->why, nz_why, sizeof(h->why));
	return native_ufs_log_write(0, 1, nz_chunk) ? 0 : EIO;
}

/* Ring bytes not yet on disk, then the header, then SYNCHRONIZE CACHE. */
static int
nz_flush(void)
{
	if (!nz_ready) {
		return ENXIO;
	}
	uint64_t total = __atomic_load_n(&nz_total, __ATOMIC_ACQUIRE);
	uint64_t pos = total - nz_flushed >= NZ_RING ? total - NZ_RING : nz_flushed;
	while (pos < total) {
		uint32_t off = (uint32_t)(pos % NZ_RING), blk = off / NZ_BLOCK;
		uint64_t need = ((uint64_t)off % NZ_BLOCK + (total - pos) + NZ_BLOCK - 1) / NZ_BLOCK;
		uint32_t n = (uint32_t)MIN(MIN(need, (uint64_t)(NZ_RING_BLOCKS - blk)), (uint64_t)NZ_CHUNK_BLOCKS);
		if (!native_ufs_log_write(1 + blk, n, nz_ring + (uint64_t)blk * NZ_BLOCK)) {
			return EIO;
		}
		pos += (uint64_t)(blk + n) * NZ_BLOCK - off;
	}
	if (nz_write_head() || !native_ufs_log_sync()) {
		return EIO;
	}
	nz_flushed = total;
	return 0;
}

/* One frame of the panel (what is on screen) into the next slot. why: 0 timer, 1 reset, 2 panic. */
static int
nz_frame(uint32_t why)
{
	if (!nz_ready || !&boot_progress_panic_vinfo) {
		return ENXIO;
	}
	struct nz_vinfo v = boot_progress_panic_vinfo;
	uintptr_t base = __atomic_load_n(&boot_progress_panic_vinfo.frame, __ATOMIC_ACQUIRE);
	if (!base || v.depth != 32 || !v.width || !v.height || v.width > 8192 || v.height > 8192 || v.stride < v.width * 4) {
		return ENXIO;
	}
	/* Slots are sized for a full-resolution frame, so the status text of a reset/panic frame is readable. */
	uint32_t k = why ? 1 : nz_fb_scale, w = v.width / k, h = v.height / k;
	uint64_t bytes = (uint64_t)w * h * 4;
	uint32_t slot_blocks = 1 + (uint32_t)(((uint64_t)v.width * v.height * 4 + NZ_BLOCK - 1) / NZ_BLOCK);
	if (!nz_fb_slot_blocks) {
		nz_fb_slot_blocks = slot_blocks;
		nz_fb_slots = nz_file_blocks > NZ_FB_FIRST ? (uint32_t)MIN((nz_file_blocks - NZ_FB_FIRST) / slot_blocks, (uint64_t)NZ_FB_SLOTS_MAX) : 0;
	}
	if (slot_blocks != nz_fb_slot_blocks || !nz_fb_slots) {
		return ENOSPC;
	}
	uint64_t first = NZ_FB_FIRST + (uint64_t)(nz_fb_count % nz_fb_slots) * nz_fb_slot_blocks;
	bzero(nz_chunk, NZ_BLOCK);
	if (!native_ufs_log_write(first, 1, nz_chunk)) {           /* invalidate the slot first */
		return EIO;
	}
	uint64_t done = 0;
	while (done < bytes) {
		uint32_t n = (uint32_t)MIN((bytes - done + NZ_BLOCK - 1) / NZ_BLOCK, (uint64_t)NZ_CHUNK_BLOCKS);
		uint64_t pix0 = done / 4, pixn = MIN((uint64_t)n * NZ_BLOCK, bytes - done) / 4;
		uint32_t *o = (uint32_t *)nz_chunk;
		for (uint64_t i = 0; i < pixn; i++) {
			uint64_t p = pix0 + i;
			uint32_t x = (uint32_t)(p % w), y = (uint32_t)(p / w);
			o[i] = *(volatile const uint32_t *)(base + (uintptr_t)y * k * v.stride + (uintptr_t)x * k * 4);
		}
		if (pixn * 4 < (uint64_t)n * NZ_BLOCK) {
			bzero(nz_chunk + pixn * 4, (size_t)((uint64_t)n * NZ_BLOCK - pixn * 4));
		}
		if (!native_ufs_log_write(first + 1 + done / NZ_BLOCK, n, nz_chunk)) {
			return EIO;
		}
		done += (uint64_t)n * NZ_BLOCK;
	}
	struct nz_fbhead *fh = (struct nz_fbhead *)nz_chunk;
	bzero(nz_chunk, NZ_BLOCK);
	memcpy(fh->magic, "NEZHAFB1", 8);
	fh->boot_id = nz_boot_id;
	fh->uptime_ms = nz_ms();
	fh->seq = nz_fb_count;
	fh->width = w;
	fh->height = h;
	fh->scale = k;
	fh->src_width = v.width;
	fh->src_height = v.height;
	fh->format = 0;                 /* little-endian BGRA8888, as the panel */
	fh->why = why;
	if (!native_ufs_log_write(first, 1, nz_chunk)) {
		return EIO;
	}
	nz_fb_count++;
	uint64_t ms = nz_ms();
	nz_printf("[%5llu.%03llu] nezha-log: frame %u (%ux%u, 1/%u, why %u) in slot %llu\n", ms / 1000, ms % 1000,
	    nz_fb_count - 1, w, h, k, why, (first - NZ_FB_FIRST) / nz_fb_slot_blocks);
	return 0;
}

/* ---- USB, read only (N5 USB CDC step 1) ----------------------------------------------------------------
 * What ABL/UEFI left in the USB controller after fastboot. Nothing is written. Registers:
 *   GCC (always on, 0x00100000; offsets from Linux drivers/clk/qcom/gcc-kaanapali.c): USB30_PRIM GDSCR 0x39004
 *     (bit 31 PWR_ON), CBCRs master 0x39018, sleep 0x39028, mock_utmi 0x3902c, cfg_noc_usb3_prim_axi 0x39090,
 *     aggre_usb3_prim_axi 0x39094 (bit 31 CLK_OFF);
 *   TCSR usb dyn enable 0x01fc6000 (DT ssusb tcsr_dyn_en_dis);
 *   DWC3 core 0x0a600000 (DT dwc3@a600000), only when the GDSC is on and master + cfg_noc clocks run (reading a
 *     collapsed or unclocked block can stall the bus, the rule of data-a-live pandora_gpu.c level 1): GSNPSID 0xc120,
 *     GCTL 0xc110, GSTS 0xc118, GUSB2PHYCFG 0xc200, GUSB3PIPECTL 0xc2c0, GEVNTADR 0xc400/4, GEVNTSIZ 0xc408,
 *     GEVNTCOUNT 0xc40c, DCFG 0xc700, DCTL 0xc704, DEVTEN 0xc708, DSTS 0xc70c, DALEPENA 0xc720.
 * Register meaning from Linux drivers/usb/dwc3/core.h; the gating and layout follow data-a-live 0072 (sweet). */
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
static void
nz_usb_probe(unsigned when)
{
	static volatile uint32_t *gcc, *tcsr, *dwc;
	if (!gcc) {
		gcc = (volatile uint32_t *)ml_io_map(0x00100000, 0x40000);
		tcsr = (volatile uint32_t *)ml_io_map(0x01fc6000, 0x1000);
	}
	if (!gcc) {
		nz_printf("USB t=%u: GCC map failed\n", when);
		return;
	}
#define G(o) gcc[(o) / 4]
	uint32_t gdsc = G(0x39004), mst = G(0x39018), slp = G(0x39028), utmi = G(0x3902c), noc = G(0x39090), agg = G(0x39094);
	uint32_t dyn = tcsr ? tcsr[0] : 0xdeadbeef;
#undef G
	int on = (gdsc >> 31) & 1, clocked = !(mst >> 31) && !(noc >> 31);
	uint64_t ms = nz_ms();
	nz_printf("[%5llu.%03llu] USB t=%u gcc gdsc=%08x(on=%d) master=%08x sleep=%08x utmi=%08x cfgnoc=%08x aggre=%08x tcsr_dyn=%08x\n",
	    ms / 1000, ms % 1000, when, gdsc, on, mst, slp, utmi, noc, agg, dyn);
	if (!on || !clocked) {
		nz_printf("[%5llu.%03llu] USB t=%u dwc3 not read (power %d, clocks %d)\n", ms / 1000, ms % 1000, when, on, clocked);
		return;
	}
	if (!dwc) {
		dwc = (volatile uint32_t *)ml_io_map(0x0a600000, 0x10000);
	}
	if (!dwc) {
		return;
	}
#define D(o) dwc[(o) / 4]
	uint32_t id = D(0xc120), gctl = D(0xc110), gsts = D(0xc118), u2 = D(0xc200), u3 = D(0xc2c0);
	uint32_t elo = D(0xc400), ehi = D(0xc404), esz = D(0xc408), ecnt = D(0xc40c);
	uint32_t dcfg = D(0xc700), dctl = D(0xc704), devten = D(0xc708), dsts = D(0xc70c), alep = D(0xc720);
#undef D
	static const char *const spd[8] = { "HS", "FS30", "LS", "FS", "SS", "SSP", "?6", "?7" };
	nz_printf("[%5llu.%03llu] USB t=%u dwc3 id=%08x gctl=%08x(prtcap=%u) gsts=%08x u2phy=%08x u3pipe=%08x\n",
	    ms / 1000, ms % 1000, when, id, gctl, (gctl >> 12) & 3, gsts, u2, u3);
	nz_printf("[%5llu.%03llu] USB t=%u dev dcfg=%08x dctl=%08x(run=%u) devten=%08x dsts=%08x(speed=%s link=%u devctrlhlt=%u) "
	    "alep=%08x evt=%08x%08x/%u cnt=%u\n", ms / 1000, ms % 1000, when, dcfg, dctl, dctl >> 31, devten, dsts, spd[dsts & 7],
	    (dsts >> 18) & 15, (dsts >> 22) & 1, alep, ehi, elo, esz & 0xffff, ecnt & 0xffff);
}

/* ---- reset ------------------------------------------------------------------------------- */
static void __attribute__((noreturn))
nz_psci_reset(void)
{
	register uint64_t x0 __asm__("x0") = 0x84000009ULL;     /* PSCI SYSTEM_RESET */
	register uint64_t x1 __asm__("x1") = 0, x2 __asm__("x2") = 0, x3 __asm__("x3") = 0;
	__asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
	for (;;) {
		__asm__ volatile("wfe");
	}
}

static void
nz_spin_seconds(uint32_t secs)
{
	uint64_t f, t0, t;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	if (!f) {
		f = 19200000;
	}
	__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t0));
	do {
		__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t));
	} while (t - t0 < f * secs);
}

/* The panic log XNU formatted into its debug buffer (paniclog text after a binary header). */
static void
nz_panic_text(void)
{
	if (debug_buf_base && debug_buf_ptr > debug_buf_base && debug_buf_size &&
	    (size_t)(debug_buf_ptr - debug_buf_base) <= debug_buf_size) {
		nz_puts("\n==== PANIC LOG (XNU debug buffer) ====\n");
		nz_put_text(debug_buf_base, (size_t)(debug_buf_ptr - debug_buf_base));
		nz_puts("\n==== END PANIC LOG ====\n");
	} else if (&boot_progress_panic_text && boot_progress_panic_text[0]) {
		nz_puts("\n==== PANIC (boot-progress copy) ====\n");
		nz_put_text(boot_progress_panic_text, strnlen(boot_progress_panic_text, sizeof(boot_progress_panic_text)));
		nz_puts("\n");
	}
}

static int
nz_halt_restart(unsigned int type)
{
	uint64_t ms = nz_ms();
	switch (type) {
	case kPanicDiagDone:
	case kPanicRestart:
	case kPanicRestartNoCallouts:
		if (!__atomic_exchange_n(&nz_panicked, 1, __ATOMIC_ACQ_REL)) {
			nz_reason = R_PANIC;
			if (&native_ufs_log_panic) {
				native_ufs_log_panic();
			}
			nz_printf("\n[%5llu.%03llu] nezha-log: panic (halt-restart type %u), final flush\n", ms / 1000, ms % 1000, type);
			nz_panic_text();
			if (nz_ready) {
				(void)nz_frame(2);
				(void)nz_flush();
			}
		}
		/* XNU itself asks for a panic restart (no debugger): reset now. */
		if (type != kPanicDiagDone) {
			nz_psci_reset();
		}
		if (nz_panic_reset) {
			nz_spin_seconds(nz_panic_reset);
			nz_psci_reset();
		}
		return 0;
	case kRestart:
	case kHalt:
		nz_reason = type == kRestart ? R_RESTART : R_HALT;
		nz_printf("\n[%5llu.%03llu] nezha-log: iOS %s, PSCI SYSTEM_RESET\n", ms / 1000, ms % 1000,
		    type == kRestart ? "restart" : "halt");
		if (nz_ready && !nz_panicked && nz_io_take(3000)) {
			(void)nz_frame(1);
			(void)nz_flush();
			nz_io_give();
		}
		nz_psci_reset();
	default:
		return 0;
	}
}

static void
nz_sleep_ms(uint32_t ms)
{
	assert_wait_timeout((event_t)&nz_flushed, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
nz_thread(void *arg, wait_result_t wr)
{
	(void)arg;
	(void)wr;
	uint32_t secs = 0, diag = 5, fb = 0, reboot_after = 0;
	(void)PE_parse_boot_argn("nezha-log", &secs, sizeof(secs));
	(void)PE_parse_boot_argn("nezha-log-diag", &diag, sizeof(diag));
	(void)PE_parse_boot_argn("nezha-log-fb", &fb, sizeof(fb));
	(void)PE_parse_boot_argn("nezha-reboot-after", &reboot_after, sizeof(reboot_after));
	uint64_t ms = nz_ms();
	nz_printf("[%5llu.%03llu] nezha-log v1 boot_id=%016llx flush=%us diag=%us fb=%us/1:%u reboot_after=%us panic_reset=%us\n",
	    ms / 1000, ms % 1000, nz_boot_id, secs, diag, fb, nz_fb_scale, reboot_after, nz_panic_reset);
	nz_printf("[%5llu.%03llu] boot-args: %s\n", ms / 1000, ms % 1000, PE_boot_args());
	uint32_t usb = 0;
	(void)PE_parse_boot_argn("nezha-usb-probe", &usb, sizeof(usb));
	uint64_t next_open = 0, next_flush = 0, next_diag = 0, next_full = 0, next_fb = 0;
	unsigned usb_done = 0;
	const char *last_why = NULL;
	for (;;) {
		nz_pump_msgbuf();
		ms = nz_ms();
		if (secs && !nz_ready && ms >= next_open && &native_ufs_log_open) {
			uint64_t lba = 0, blocks = 0;
			const char *why = "";
			if (native_ufs_log_open(&lba, &blocks, &why)) {
				nz_file_blocks = blocks;
				nz_ready = 1;
				nezha_log_state = 2;
				nz_why[0] = 0;
				nz_printf("[%5llu.%03llu] nezha-log: log file open, %llu blocks at LBA %#llx\n", ms / 1000, ms % 1000, blocks, lba);
			} else {
				if (why != last_why) {
					nz_printf("[%5llu.%03llu] nezha-log: log file not open yet: %s\n", ms / 1000, ms % 1000, why);
					strlcpy(nz_why, why, sizeof(nz_why));
					last_why = why;
				}
				next_open = ms + 1000;
			}
		}
		if (usb && usb_done < 2 && ms >= (usb_done ? 60000ULL : 5000ULL)) {
			nz_usb_probe(usb_done ? 60 : 5);
			usb_done++;
		}
		if (diag && ms >= next_diag) {
			int full = ms >= next_full;
			nz_diag(full);
			next_diag = ms + diag * 1000ULL;
			if (full) {
				next_full = ms + 60000;
			}
		}
		if (nz_ready && fb && ms >= next_fb && ms > 3000 && nz_io_take(1)) {
			(void)nz_frame(0);
			nz_io_give();
			next_fb = ms + fb * 1000ULL;
		}
		int reset = reboot_after && ms >= reboot_after * 1000ULL;
		if (reset) {
			nz_reason = R_REBOOT_AFTER;
			nz_printf("\n[%5llu.%03llu] nezha-log: nezha-reboot-after=%u reached, PSCI SYSTEM_RESET\n", ms / 1000, ms % 1000, reboot_after);
			nz_diag(1);
			if (nz_ready && nz_io_take(1000)) {
				(void)nz_frame(1);
				nz_io_give();
			}
		}
		if (nz_ready && (ms >= next_flush || reset) && nz_io_take(reset ? 1000 : 1)) {
			int error = nz_flush();
			nz_io_give();
			next_flush = ms + secs * 1000ULL;
			if (error) {
				printf("nezha-log: write failed (%d), log stopped\n", error);
				nz_ready = 0;
				nezha_log_state = 3;
				secs = 0;
			}
		}
		if (reset) {
			nz_psci_reset();
		}
		nz_sleep_ms(100);
	}
}

/* Called from nezha_input_start (bsd_autoconf, after IOKitBSDInit). */
void nezha_log_start(void);
void
nezha_log_start(void)
{
	uint32_t secs = 0, reboot_after = 0;
	(void)PE_parse_boot_argn("nezha-log", &secs, sizeof(secs));
	(void)PE_parse_boot_argn("nezha-reboot-after", &reboot_after, sizeof(reboot_after));
	(void)PE_parse_boot_argn("nezha-panic-reset", &nz_panic_reset, sizeof(nz_panic_reset));
	(void)PE_parse_boot_argn("nezha-log-fbscale", &nz_fb_scale, sizeof(nz_fb_scale));
	if (nz_fb_scale < 1 || nz_fb_scale > 8) {
		nz_fb_scale = 2;
	}
	uint64_t c;
	__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(c));
	nz_boot_id = c ^ 0x6e657a68614c4f47ULL;
	PE_halt_restart = nz_halt_restart;
	printf("nezha-log: PSCI restart hook installed; log every %u s, reboot after %u s, panic reset %u s\n",
	    secs, reboot_after, nz_panic_reset);
	if (!secs && !reboot_after) {
		return;
	}
	nezha_log_state = secs ? 1 : 0;
	thread_t thread;
	if (kernel_thread_start(nz_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
