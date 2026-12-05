/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Elden (SM8750) polled USB CDC console and return-to-fastboot for the native
 * 24B156 kernel. No IOKit, no interrupts, no allocation.
 *
 * Boot-args (all default off):
 *   elden-usb-early=1       capture console output from arm_init (after
 *                           arm_vm_init) and start the inherited DWC3 as CDC
 *                           1209:7004 serial TB322FC-MACOS (host: elden-usb-control.py)
 *   autoreset=<s>           PSCI SYSTEM_RESET2(0x80010001, 2) to bootloader
 *                           fastboot <s> seconds after arm_init (15..86400)
 *   elden-panic-fastboot=1  on panic: wait up to elden-usb-panic-wait (12 s) for
 *                           the host, send the log and a framed panic, then reset
 *                           to fastboot (8 s on screen when USB is unavailable)
 *   elden-wdog-keepalive=1  pet the Gunyah watchdog the firmware armed at
 *                           ExitBootServices (30 s bite) until the autoreset
 *                           deadline; without it the handoff watchdog ends the run
 *
 * Polling: from the console hook on every newline on the boot CPU (trylock) and
 * from a kernel thread bound to the boot CPU every 1 ms once
 * kernel_bootstrap_thread starts it. The DWC3 core is single-owner.
 * Hardware is used only if firmware left USB powered, in device role, and the
 * SMMU stream 0x40 is bypass or an identity-capable stage-2-disabled bank.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <kern/clock.h>
#include <mach/mach_types.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <kern/cpu_number.h>
#include <kern/processor.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include "Dwc3.h"

/* soc/sm8750/include/EldenUsbResources.h (elden-upstream-board). */
#define ELDEN_USB_GCC_PHYS       0x139000ULL
#define ELDEN_USB_GDSCR          0x04U
#define ELDEN_USB_MASTER_CLK     0x18U
#define ELDEN_USB_CFG_CLK        0x8cU
#define ELDEN_USB_AGGRE_CLK      0x90U
#define ELDEN_USB_DWC_PHYS       0x0a600000ULL
#define ELDEN_USB_DWC_BYTES      0xe000U
#define ELDEN_USB_SMMU_PHYS      0x15000000ULL
#define ELDEN_USB_SMMU_BYTES     0x100000U
#define ELDEN_USB_SID            0x40U
#define ELDEN_USB_QSCRATCH_PHYS  0x0a6f8800ULL

#define ELDEN_RING_BYTES (256u * 1024u)
#define ELDEN_PSCI_RESET2 0xc4000012ULL
#define ELDEN_PSCI_RESET 0x84000009ULL
#define ELDEN_RESET_BOOTLOADER 0x80010001ULL
#define ELDEN_VDOG_STATUS 0x86000006ULL
#define ELDEN_VDOG_PET 0x86000007ULL

void tb322fc_usb_putc(char c);
void tb322fc_usb_early_init(void);
void tb322fc_usb_thread_start(void);
void tb322fc_usb_panic(void);
void tb322fc_early_fb_release(void);

extern unsigned char iso_font[];

static uint8_t ring[ELDEN_RING_BYTES];
static uint64_t ring_end, tx_cursor, ring_lost;
static volatile uint32_t ring_lock, dev_lock, panic_once, reset_once;
static volatile uint32_t capture, active, thread_running, in_reset;
static uint32_t panic_armed, keepalive, panic_wait = 12;
static uint64_t freq, deadline, next_pet;
static uintptr_t gcc, regs, smmu, qs;
static uint64_t dma_phys;
static uint64_t ctx[DWC3_CONTEXT_BYTES / 8];
static uint8_t dma_buf[DWC3_DMA_BYTES] __attribute__((aligned(4096)));
static char cmd[64];
static unsigned cmd_len;
static uint32_t trace_ev, trace_a, trace_b;
static const char *hw_err;

/* Zero-allocation early GOP framebuffer console (works even before vm_initialized). */
static uintptr_t fb_base;
static uint32_t fb_w, fb_h, fb_stride, fb_cols, fb_rows, fb_col, fb_row;
static uint32_t fb_fg = 0x00F0F4F8U, fb_bg = 0x00101418U;
static volatile uint32_t fb_lock, fb_active;

static void pet_due(void);
static struct dwc3 *dev(void) { return (struct dwc3 *)(void *)ctx; }
static uint64_t ticks(void) { uint64_t v; __asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(v)); return v; }
static uint32_t rd(uintptr_t b, uint32_t o) { uint32_t v = *(volatile uint32_t *)(b + o); __asm__ volatile ("dmb oshld" ::: "memory"); return v; }
static void wr(uintptr_t b, uint32_t o, uint32_t v) { __asm__ volatile ("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(b + o) : "memory"); }
static int trylock(volatile uint32_t *l) { uint32_t z = 0; return __atomic_compare_exchange_n(l, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED); }
static void unlock(volatile uint32_t *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static void
fb_fill_rows(uint32_t y0, uint32_t y1, uint32_t color)
{
	if (!fb_base || y0 >= fb_h) {
		return;
	}
	if (y1 > fb_h) {
		y1 = fb_h;
	}
	for (uint32_t y = y0; y < y1; y++) {
		volatile uint32_t *row = (volatile uint32_t *)(fb_base + (uintptr_t)y * fb_stride);
		for (uint32_t x = 0; x < fb_w; x++) {
			row[x] = color;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
fb_init(void)
{
	uint32_t on_gop = 0, on_vc = 0;
	(void)PE_parse_boot_argn("tb322fc-gop-console", &on_gop, sizeof(on_gop));
	(void)PE_parse_boot_argn("vc-text", &on_vc, sizeof(on_vc));
	if (!on_gop && !on_vc) {
		return;
	}
	uint64_t phys = ((uint64_t)PE_state.video.v_baseAddr) & ~3ULL;
	uint32_t w = (uint32_t)PE_state.video.v_width;
	uint32_t h = (uint32_t)PE_state.video.v_height;
	uint32_t stride = (uint32_t)PE_state.video.v_rowBytes;
	if (!phys || w < 320 || h < 200 || stride < w * 4u) {
		return;
	}
	if (h > 1536u) {
		h = 1536u;
	}
	uintptr_t mapped = ml_io_map(phys, (vm_size_t)h * (vm_size_t)stride);
	if (!mapped) {
		return;
	}
	fb_base = mapped;
	fb_w = w;
	fb_h = h;
	fb_stride = stride;
	fb_cols = (w - 32u) / 16u;
	fb_rows = (h - 32u) / 32u;
	fb_col = 0;
	fb_row = 0;
	fb_fill_rows(0, fb_h, fb_bg);
	fb_active = 1;
}

static void
fb_draw_glyph(uint32_t col, uint32_t row, uint8_t ch)
{
	uint32_t x0 = 16u + col * 16u;
	uint32_t y0 = 16u + row * 32u;
	const uint8_t *glyph = &iso_font[(uint32_t)ch * 16u];
	for (uint32_t gy = 0; gy < 16u; gy++) {
		uint8_t bits = glyph[gy];
		volatile uint32_t *r0 = (volatile uint32_t *)(fb_base + (uintptr_t)(y0 + gy * 2u) * fb_stride);
		volatile uint32_t *r1 = (volatile uint32_t *)(fb_base + (uintptr_t)(y0 + gy * 2u + 1u) * fb_stride);
		for (uint32_t gx = 0; gx < 8u; gx++) {
			uint32_t px = (bits & (1u << gx)) ? fb_fg : fb_bg;
			uint32_t xx = x0 + gx * 2u;
			r0[xx] = px;
			r0[xx + 1u] = px;
			r1[xx] = px;
			r1[xx + 1u] = px;
		}
	}
}

static void
fb_putc_locked(char c)
{
	if (!fb_active || !fb_base) {
		return;
	}
	if (c == '\r') {
		fb_col = 0;
		return;
	}
	if (c == '\n') {
		fb_col = 0;
		fb_row++;
		if (fb_row >= fb_rows) {
			fb_row = 0;
		}
		fb_fill_rows(16u + fb_row * 32u, 16u + (fb_row + 1u) * 32u, fb_bg);
		return;
	}
	if (c == '\t') {
		fb_col = (fb_col + 4u) & ~3u;
		if (fb_col >= fb_cols) {
			fb_putc_locked('\n');
		}
		return;
	}
	uint8_t u = (uint8_t)c;
	if (u < 32u || u > 126u) {
		u = (uint8_t)'.';
	}
	fb_draw_glyph(fb_col, fb_row, u);
	fb_col++;
	if (fb_col >= fb_cols) {
		fb_putc_locked('\n');
	}
}

static void
fb_putc(char c)
{
	if (!fb_active || !fb_base || !trylock(&fb_lock)) {
		return;
	}
	fb_putc_locked(c);
	unlock(&fb_lock);
}

static void
fb_puts_panic(const char *s)
{
	if (!fb_base || !s) {
		return;
	}
	fb_active = 1;
	while (*s) {
		fb_putc_locked(*s++);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

void
tb322fc_early_fb_release(void)
{
	__atomic_store_n(&fb_active, 0, __ATOMIC_RELEASE);
}

static void
spin_us(uint64_t us)
{
	uint64_t start = ticks(), want = us * freq / 1000000u;
	while (ticks() - start < want) {
		__asm__ volatile ("yield");
	}
}

static uint64_t
smc4(uint64_t x0v, uint64_t x1v, uint64_t x2v, uint64_t *out1)
{
	register uint64_t x0 __asm__("x0") = x0v;
	register uint64_t x1 __asm__("x1") = x1v;
	register uint64_t x2 __asm__("x2") = x2v;
	register uint64_t x3 __asm__("x3") = 0;
	__asm__ volatile ("dsb sy\n\tsmc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) ::
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
	    "x14", "x15", "x16", "x17", "cc", "memory");
	if (out1) {
		*out1 = x1;
	}
	return x0;
}

/* Ring: every console byte since tb322fc_usb_early_init; never spins. */
static void
ring_put(uint8_t b)
{
	if (!trylock(&ring_lock)) {
		__atomic_fetch_add(&ring_lost, 1, __ATOMIC_RELAXED);
		return;
	}
	ring[ring_end % ELDEN_RING_BYTES] = b;
	ring_end++;
	unlock(&ring_lock);
}

static void
ring_puts(const char *s)
{
	while (*s) {
		ring_put((uint8_t)*s++);
	}
}

static size_t
ring_take(uint8_t *out, size_t cap)
{
	size_t n = 0;
	if (!trylock(&ring_lock)) {
		return 0;
	}
	if (ring_end - tx_cursor > ELDEN_RING_BYTES) {
		ring_lost += ring_end - tx_cursor - ELDEN_RING_BYTES;
		tx_cursor = ring_end - ELDEN_RING_BYTES;
	}
	while (tx_cursor < ring_end && n < cap) {
		out[n++] = ring[tx_cursor++ % ELDEN_RING_BYTES];
	}
	unlock(&ring_lock);
	return n;
}

/* DWC3 platform. */
static uint32_t
io_rd(void *c, uint32_t o)
{
	(void)c;
	return o < ELDEN_USB_DWC_BYTES && !(o & 3) ? rd(regs, o) : 0;
}
static void
io_wr(void *c, uint32_t o, uint32_t v)
{
	(void)c;
	if (o < ELDEN_USB_DWC_BYTES && !(o & 3)) {
		wr(regs, o, v);
	}
}
static void io_delay(void *c, uint32_t us) { (void)c; spin_us(us); }
static void io_barrier(void *c) { (void)c; __asm__ volatile ("dsb sy" ::: "memory"); }
static void
io_sync(void *c, void *cpu, size_t bytes, enum dwc3_sync_direction d)
{
	uintptr_t p = (uintptr_t)cpu, base = (uintptr_t)dma_buf, end;
	(void)c;
	if (p < base || p > base + DWC3_DMA_BYTES || bytes > base + DWC3_DMA_BYTES - p) {
		return;
	}
	end = (p + bytes + 63) & ~(uintptr_t)63;
	for (p &= ~(uintptr_t)63; p < end; p += 64) {
		if (d == DWC3_TO_DEVICE) {
			__asm__ volatile ("dc cvac, %0" :: "r"(p) : "memory");
		} else {
			__asm__ volatile ("dc civac, %0" :: "r"(p) : "memory");
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}
static void
io_trace(void *c, enum dwc3_trace e, uint32_t a, uint32_t b)
{
	(void)c;
	trace_ev = (uint32_t)e; trace_a = a; trace_b = b;
}

/* Read-only SMMUv2 check (port of EldenUfsIdentity.h); no SMMU writes. */
static const char *
smmu_identity(uint64_t dma, uint64_t bytes)
{
	static const uint32_t widths[] = { 32, 36, 40, 42, 44, 48 };
	uint32_t cr0 = rd(smmu, 0), id0 = rd(smmu, 0x20), id1 = rd(smmu, 0x24), id2 = rd(smmu, 0x28);
	uint32_t streams = id0 & 255, banks = id1 & 255, stage2 = (id1 >> 16) & 255;
	uint32_t pages = 1u << (((id1 >> 28) & 7) + 1), ias = id2 & 15, oas = (id2 >> 4) & 15;
	uint32_t smr = 0, slot = 0, matches = 0, s2cr, type, bank;
	if ((cr0 & 9) || (id0 & 0x48000000u) != 0x48000000u || !(id2 & 0x1000) || (id1 & 0x80000000u) ||
	    !streams || !banks || banks > pages || stage2 > banks || pages * 8192u > ELDEN_USB_SMMU_BYTES) {
		return "smmu-id";
	}
	if (ias > 5 || oas > 5 || dma + bytes > (1ULL << widths[ias]) || dma + bytes > (1ULL << widths[oas])) {
		return "smmu-width";
	}
	for (uint32_t i = 0; i < streams; i++) {
		uint32_t v = rd(smmu, 0x800 + 4 * i), mask = (v >> 16) & 0x7fff;
		if ((v & 0x80000000u) && !(((v ^ ELDEN_USB_SID) & 0xffff) & ~mask)) {
			matches++; slot = i; smr = v;
		}
	}
	if (matches != 1 || (smr & 0xffff) != ELDEN_USB_SID || ((smr >> 16) & 0x7fff)) {
		return "smmu-stream";
	}
	s2cr = rd(smmu, 0xc00 + 4 * slot);
	type = (s2cr >> 16) & 3;
	if (type == 1) {
		return NULL;    /* bypass */
	}
	bank = s2cr & 255;
	if (type != 0 || bank >= banks || bank < stage2 ||
	    ((rd(smmu, 0x1000 + 4 * bank) >> 16) & 3) != 1 || !(rd(smmu, 0x1800 + 4 * bank) & 1) ||
	    (rd(smmu, (pages + bank) * 4096) & 1)) {
		return "smmu-bank";
	}
	return NULL;
}

static const char *
hw_init(void)
{
	uint64_t ctr;
	uint32_t power, id, ctl, width;
	__asm__ volatile ("mrs %0, ctr_el0" : "=r"(ctr));
	if ((4u << ((ctr >> 16) & 15)) != 64) {
		return "cache-line";
	}
	gcc = ml_io_map(ELDEN_USB_GCC_PHYS, 0x1000);
	power = rd(gcc, ELDEN_USB_GDSCR);
	if (!(power & 0x80000000u) || (power & 1) ||
	    ((rd(gcc, ELDEN_USB_MASTER_CLK) | rd(gcc, ELDEN_USB_CFG_CLK) | rd(gcc, ELDEN_USB_AGGRE_CLK)) & 0x80000000u)) {
		return "inherited-power";
	}
	regs = ml_io_map(ELDEN_USB_DWC_PHYS, ELDEN_USB_DWC_BYTES);
	smmu = ml_io_map(ELDEN_USB_SMMU_PHYS, ELDEN_USB_SMMU_BYTES);
	qs = ml_io_map(ELDEN_USB_QSCRATCH_PHYS & ~0xfffULL, 0x1000) + (ELDEN_USB_QSCRATCH_PHYS & 0xfff);
	id = rd(regs, 0xc120); ctl = rd(regs, 0xc110); width = rd(regs, 0xc140) >> 24;
	if (((id >> 16) != 0x5533 && (id >> 16) != 0x3331) || ((ctl >> 12) & 3) != 2 || width < 32 || width > 64) {
		return "device-role";
	}
	dma_phys = ml_static_vtop((vm_offset_t)dma_buf);
	if ((dma_phys & 4095) || ml_static_vtop((vm_offset_t)dma_buf + DWC3_DMA_BYTES - 1) != dma_phys + DWC3_DMA_BYTES - 1 ||
	    (width < 64 && dma_phys + DWC3_DMA_BYTES > (1ULL << width))) {
		return "dma-contiguity";
	}
	if (smmu_identity(dma_phys, DWC3_DMA_BYTES)) {
		return smmu_identity(dma_phys, DWC3_DMA_BYTES);
	}
	if (dwc3_context_bytes() > sizeof(ctx)) {
		return "context";
	}
	static const struct dwc3_platform io = { NULL, io_rd, io_wr, io_delay, io_sync, io_barrier, io_trace };
	static const struct dwc3_identity ident = { 0x1209, 0x7004, "Elden Lab", "Y700 XNU Debug", "TB322FC-MACOS" };
	if (dwc3_init(ctx, sizeof(ctx), &io, &ident, dma_buf, dma_phys, DWC3_DMA_BYTES)) {
		return "dwc3-init";
	}
	/* Qualcomm VBUS/session-valid override, other fields preserved. */
	wr(qs, 0x10, rd(qs, 0x10) | (1u << 20) | (1u << 28));
	wr(qs, 0x30, rd(qs, 0x30) | (1u << 24));
	if (dwc3_start(dev())) {
		return "dwc3-start";
	}
	return NULL;
}

/* Caller holds dev_lock. */
static void
pump(unsigned budget)
{
	uint8_t buf[512];
	if (!active || dwc3_poll(dev(), budget) < 0) {
		return;
	}
	if (dwc3_ready(dev())) {
		size_t room = DWC3_TX_BYTES - dwc3_queued(dev()), n;
		n = ring_take(buf, room < sizeof(buf) ? room : sizeof(buf));
		if (n) {
			(void)dwc3_queue(dev(), buf, n);
		}
	}
}

static int
drained(void)
{
	struct dwc3_snapshot s;
	dwc3_snapshot(dev(), &s);
	return !s.queued && !(s.active_endpoints & (1u << 5)) && ring_end == tx_cursor;
}

/* Caller holds dev_lock or owns the system (panic). Bounded. */
static void
drain(uint64_t us)
{
	uint64_t end = ticks() + us * freq / 1000000u;
	while (active && dwc3_ready(dev()) && ticks() < end) {
		pump(16);
		if (drained()) {
			return;
		}
		pet_due();
		spin_us(200);
	}
}

static void __attribute__((noreturn))
reset_to_fastboot(const char *why, int owned)
{
	(void)ml_set_interrupts_enabled(FALSE);
	ring_puts("\r\nELDEN RESET fastboot: ");
	ring_puts(why);
	ring_puts("\r\n");
	if (owned) {
		drain(2000000);
	}
	(void)smc4(ELDEN_PSCI_RESET2, ELDEN_RESET_BOOTLOADER, 2, NULL);
	(void)smc4(ELDEN_PSCI_RESET, 0, 0, NULL);
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

/* Pet only an enabled, unexpired watchdog the firmware armed. */
static void
pet_due(void)
{
	uint64_t now = ticks(), ctl = 0;
	if (keepalive && now >= next_pet) {
		next_pet = now + 5 * freq;
		if (smc4(ELDEN_VDOG_STATUS, 0, 0, &ctl) == 0 && (ctl & 1) && !((ctl >> 31) & 1)) {
			(void)smc4(ELDEN_VDOG_PET, 0, 0, NULL);
		}
	}
}

/* Deadline and keepalive; safe from any context. */
static void
tick(void)
{
	uint64_t now = ticks();
	if (in_reset) {
		return;
	}
	if (deadline && now >= deadline) {
		if (__atomic_exchange_n(&reset_once, 1, __ATOMIC_ACQ_REL) == 0) {
			int owned = 0;
			in_reset = 1;
			for (unsigned i = 0; i < 1000 && !(owned = trylock(&dev_lock)); i++) {
				spin_us(100);
			}
			reset_to_fastboot("autoreset deadline", owned);
		}
		return;
	}
	pet_due();
}

void
tb322fc_usb_putc(char c)
{
	fb_putc(c);
	if (!capture) {
		return;
	}
	ring_put((uint8_t)c);
	if (c != '\n' || panic_once || pmap_in_ppl()) {
		return;
	}
	if (cpu_number() == ml_get_boot_cpu_number() && trylock(&dev_lock)) {
		pump(16);
		unlock(&dev_lock);
	}
	tick();
}

void
tb322fc_usb_early_init(void)
{
	uint32_t on = 0, seconds = 0, v = 0;
	uint64_t ctl = 0;
	const char *err;
	char msg[192];
	fb_init();
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(freq));
	if (!PE_parse_boot_argn("tb322fc-usb-early", &on, sizeof(on)) || on != 1 || !freq) {
		return;
	}
	if (PE_parse_boot_argn("autoreset", &seconds, sizeof(seconds)) && seconds >= 15 && seconds <= 86400) {
		deadline = ticks() + (uint64_t)seconds * freq;
	}
	panic_armed = PE_parse_boot_argn("tb322fc-panic-fastboot", &v, sizeof(v)) && v == 1;
	v = 0;
	/* Keepalive pets the firmware handoff watchdog when tb322fc-wdog-keepalive=1 is set;
	 * when autoreset=<s> is also present, deadline still bounds the run. */
	keepalive = PE_parse_boot_argn("tb322fc-wdog-keepalive", &v, sizeof(v)) && v == 1 &&
	    smc4(ELDEN_VDOG_STATUS, 0, 0, &ctl) == 0 && (ctl & 1);
	(void)PE_parse_boot_argn("tb322fc-usb-panic-wait", &panic_wait, sizeof(panic_wait));
	if (panic_wait > 120) {
		panic_wait = 120;
	}
	capture = 1;
	ring_puts("ELDEN_USB: early console from arm_init\r\n");
	fb_puts_panic("TB322FC XNU 12377.121.6 EARLY CONSOLE (arm_init)\n");
	err = hw_init();
	hw_err = err;
	if (err) {
		ring_puts("ELDEN_USB: unavailable: ");
		ring_puts(err);
		ring_puts("\r\n");
		snprintf(msg, sizeof(msg), "USB hw_init FAILED: %s (dma_phys=0x%llx)\n", err, (unsigned long long)dma_phys);
		fb_puts_panic(msg);
	} else {
		active = 1;
		ring_puts("ELDEN_USB: CDC 1209:7004 TB322FC-MACOS started (polled)\r\n");
		snprintf(msg, sizeof(msg), "USB CDC 1209:7004 started (dma_phys=0x%llx, panic_fb=%u, wait=%us)\n",
		    (unsigned long long)dma_phys, panic_armed, panic_wait);
		fb_puts_panic(msg);
	}
	ring_puts(deadline ? "ELDEN_USB: autoreset armed\r\n" : "ELDEN_USB: no autoreset\r\n");
	ring_puts(keepalive ? "ELDEN_USB: Gunyah watchdog keepalive on\r\n" : "ELDEN_USB: watchdog keepalive off\r\n");
	tick();
}

static void
command(void)
{
	char line[160];
	cmd[cmd_len] = 0;
	if (!strcmp(cmd, "ping")) {
		(void)dwc3_queue(dev(), "\r\nELDEN PONG v1\r\n", 17);
	} else if (!strcmp(cmd, "status")) {
		snprintf(line, sizeof(line), "\r\nELDEN STATUS v1 early=1 ring=%llu lost=%llu deadline=%u keepalive=%u fastboot=enabled\r\n",
		    ring_end, ring_lost, deadline != 0, keepalive);
		(void)dwc3_queue(dev(), line, strlen(line));
	} else if (!strcmp(cmd, "reboot-fastboot") || !strcmp(cmd, "reboot")) {
		int fb = !strcmp(cmd, "reboot-fastboot");
		(void)dwc3_queue(dev(), fb ? "\r\nELDEN ACK reboot-fastboot\r\n" : "\r\nELDEN ACK reboot\r\n", fb ? 29 : 20);
		drain(500000);
		in_reset = 1;
		(void)ml_set_interrupts_enabled(FALSE);
		if (fb) {
			(void)smc4(ELDEN_PSCI_RESET2, ELDEN_RESET_BOOTLOADER, 2, NULL);
		}
		(void)smc4(ELDEN_PSCI_RESET, 0, 0, NULL);
	} else if (cmd_len) {
		(void)dwc3_queue(dev(), "\r\nELDEN COMMANDS ping status reboot reboot-fastboot\r\n", 53);
	}
	cmd_len = 0;
}

static void __attribute__((noreturn))
worker(void *arg, wait_result_t wr_)
{
	uint8_t rx[64];
	(void)arg; (void)wr_;
	thread_bind(master_processor);
	thread_block(THREAD_CONTINUE_NULL);    /* migrate to the boot CPU */
	thread_running = 1;
	printf("ELDEN_USB: poll thread running\n");
	for (;;) {
		if (trylock(&dev_lock)) {
			pump(64);
			size_t n = active ? dwc3_read(dev(), rx, sizeof(rx)) : 0;
			for (size_t i = 0; i < n; i++) {
				if (rx[i] == '\r' || rx[i] == '\n') {
					command();
				} else if (rx[i] >= 32 && rx[i] < 127 && cmd_len < sizeof(cmd) - 1) {
					cmd[cmd_len++] = (char)rx[i];
				}
			}
			unlock(&dev_lock);
		}
		tick();
		assert_wait_timeout((event_t)(uintptr_t)&thread_running, THREAD_UNINT, 1, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}


extern int (*PE_halt_restart)(unsigned int type);
#define TB322FC_PE_HALT_CPU    0
#define TB322FC_PE_RESTART_CPU 1

static int
tb322fc_halt_restart(unsigned int type)
{
	if (type != TB322FC_PE_HALT_CPU && type != TB322FC_PE_RESTART_CPU) {
		return -1;
	}
	int owned = 0;
	in_reset = 1;
	if (capture) {
		for (unsigned i = 0; i < 1000 && !(owned = trylock(&dev_lock)); i++) {
			spin_us(100);
		}
	}
	reset_to_fastboot(type == TB322FC_PE_HALT_CPU ? "halt" : "restart", owned);
}

void
tb322fc_usb_thread_start(void)
{
	thread_t t = THREAD_NULL;
	if (PE_halt_restart == NULL) {
		PE_halt_restart = tb322fc_halt_restart;
	}
	if (!capture) {
		return;
	}
	printf("ELDEN_USB: %s%s; autoreset %s; panic-fastboot %u; keepalive %u\n",
	    hw_err ? "unavailable: " : "CDC TB322FC-MACOS active", hw_err ? hw_err : "",
	    deadline ? "armed" : "off", panic_armed, keepalive);
	if (kernel_thread_start(worker, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	} else {
		ring_puts("ELDEN_USB: poll thread not started\r\n");
	}
}

/* Called from panic_spin_forever() and kdp_machine_reboot_type(); other CPUs halted. */
void
tb322fc_usb_panic(void)
{
	static const char begin[] = "\r\nELDEN PANIC BEGIN\r\n", end[] = "\r\nELDEN PANIC END\r\n";
	if (__atomic_exchange_n(&panic_once, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	(void)ml_set_interrupts_enabled(FALSE);
	if (fb_base) {
		char hdr[256];
		struct dwc3_snapshot s;
		memset(&s, 0, sizeof(s));
		if (active) {
			dwc3_snapshot(dev(), &s);
		}
		fb_fg = 0x00FF5555U;
		fb_puts_panic("\n================ TB322FC KERNEL PANIC ================\n");
		fb_fg = 0x00FFE066U;
		snprintf(hdr, sizeof(hdr),
		    "usb: active=%u err=%s failed=%d ev=%u last=0x%x dcfg=0x%x dctl=0x%x dsts=0x%x tr=(%u,0x%x,0x%x)\n",
		    (unsigned)active, hw_err ? hw_err : "none", (int)s.failed, (unsigned)s.events, (unsigned)s.last_event,
		    (unsigned)s.dcfg, (unsigned)s.dctl, (unsigned)s.dsts, (unsigned)trace_ev, (unsigned)trace_a, (unsigned)trace_b);
		fb_puts_panic(hdr);
		fb_fg = 0x00FFFFFFU;
		if (debug_buf_base && debug_buf_ptr > debug_buf_base) {
			const char *p = debug_buf_base, *e = debug_buf_ptr;
			if (e - p > 4096) {
				p = e - 4096;
			}
			while (p < e) {
				fb_putc_locked(*p++);
			}
			fb_puts_panic("\n");
		} else {
			fb_puts_panic("(debug_buf empty)\n");
		}
	}
	if (!capture || !(panic_armed || deadline)) {
		return;
	}
	in_reset = 1;
	for (unsigned i = 0; i < 1000 && !trylock(&dev_lock); i++) {
		spin_us(100);    /* a halted CPU may hold it; take over after 100 ms */
	}
	uint64_t until = ticks() + (uint64_t)panic_wait * freq;
	int recovered = 0;
	while (active && !dwc3_ready(dev()) && ticks() < until) {
		int pr = dwc3_poll(dev(), 16);
		if (pr < 0) {
			if (!recovered) {
				recovered = 1;
				if (dwc3_recover(dev()) == 0) {
					continue;
				}
			}
			break;
		}
		pet_due();
		spin_us(1000);
	}
	if (active && dwc3_ready(dev())) {
		drain(5000000);
		(void)dwc3_queue(dev(), begin, sizeof(begin) - 1);
		if (debug_buf_base && debug_buf_ptr > debug_buf_base) {
			const char *p = debug_buf_base, *e = debug_buf_ptr;
			if (e - p > 32768) {
				p = e - 32768;
			}
			uint64_t stop = ticks() + 10 * freq;
			while (p < e && dwc3_ready(dev()) && ticks() < stop) {
				size_t room = DWC3_TX_BYTES - dwc3_queued(dev()), n = (size_t)(e - p);
				n = dwc3_queue(dev(), p, n < room ? n : room);
				p += n;
				(void)dwc3_poll(dev(), 16);
				pet_due();
				spin_us(200);
			}
		}
		(void)dwc3_queue(dev(), end, sizeof(end) - 1);
		drain(3000000);
	} else {
		uint32_t hold = panic_wait > 8 ? panic_wait : 8;
		for (unsigned i = 0; i < hold; i++) {
			pet_due();
			spin_us(1000000);    /* keep the panic on the GOP console */
		}
	}
	(void)smc4(ELDEN_PSCI_RESET2, ELDEN_RESET_BOOTLOADER, 2, NULL);
	(void)smc4(ELDEN_PSCI_RESET, 0, 0, NULL);
}
