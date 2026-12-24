/*
 * bsp.c — Chrox 1.0 BSP for x86_64 PCs (booted by Limine through Multiboot2, on UEFI or a legacy BIOS)
 * SPDX-License-Identifier: Apache-2.0
 *
 * Derived from bsp/qemu-x86_64-bios/bsp.c (the Fascon virtual BIOS). The abstract platform API (fascon_plat_*) keeps the
 * same names and meaning, so the C the Fascon compiler emits is the same for both BSPs. What changed for real PCs:
 *
 *   boot          Limine enters boot.S in 32-bit protected mode; bsp_main copies the Multiboot2 information (memory map,
 *                 framebuffer, ACPI RSDP, modules, command line) before anything else touches memory
 *   memory        the identity map of 0-4 GiB is rebuilt from the firmware memory map: RAM is write-back (1 GiB pages where
 *                 a whole gigabyte is RAM and the CPU has PDPE1GB, 2 MiB pages elsewhere), everything else is uncached;
 *                 PAT entry 1 is write-combining for the framebuffer; device windows, the framebuffer and RAM above 4 GiB
 *                 get high mappings (chrox_bsp.h)
 *   cores         ACPI MADT instead of fw_cfg: up to FASCON2_MAX_CPUS (64) cores, xAPIC or x2APIC (APIC IDs above 254 or
 *                 firmware that handed over in x2APIC mode), INIT-SIPI-SIPI with a trampoline on any free page below 1 MiB
 *   CPU state     XSAVE / XRSTOR of the x87 / SSE / AVX / AVX-512 state on every interrupt and task switch (XCR0 from CPUID
 *                 leaf 0xD), so AVX2 / AVX-512 code paths are safe in kernel and ring 3 alike
 *   interrupts    I/O APIC base and ISA overrides from the MADT; irq 64 + k are MSI / MSI-X vectors for PCI devices
 *   clock         HPET from the ACPI HPET table (else the TSC, measured against the PIT or taken from CPUID 0x15)
 *   power         ACPI S5 (FADT PM1 control + the \_S5 object of the DSDT) and the FADT reset register; QEMU exit
 *                 (isa-debug-exit) only when the command line says chrox.qemu_exit=1
 *   screen        the GOP / VBE framebuffer from Limine; the Fascon `#[framebuffer] mmio` region is a RAM shadow and
 *                 chrox_present() copies dirty rectangles to the real framebuffer (chrox_services.c)
 */
#include "chrox_bsp.h"

#define COM1 0x3F8u
#define DEBUG_EXIT 0xF4u

/* GDT selectors (0x08-0x18 as in the boot GDT of boot.S) */
#define SEL_KCODE 0x18u
#define SEL_KDATA 0x10u
#define SEL_UDATA 0x23u /* GDT[4] | RPL 3 */
#define SEL_UCODE 0x2Bu /* GDT[5] | RPL 3 */
#define SEL_TSS(c) (0x30u + 16u * (c))

/* interrupt vectors
 *   0-31 exceptions, 0x20-0x2F the 8259 (masked), 0x40 the LAPIC timer (= irq 27 / 30), 0x50-0x67 I/O APIC inputs (= irq
 *   32 + ISA IRQ n through the MADT overrides, irq 32 + GSI for GSI 16-23), 0x80 system calls (DPL 3), 0x81 voluntary
 *   kernel switches, 0x90-0xCF MSI / MSI-X (= irq 64-127), 0xF0 TLB shootdown, 0xF1 wake core 0, 0xFF spurious */
#define VEC_NMI 2u
#define VEC_DF 8u
#define VEC_PF 14u
#define VEC_MC 18u
#define VEC_TIMER 0x40u
#define VEC_GSI0 0x50u
#define GSI_COUNT 24u
#define VEC_SYSCALL 0x80u
#define VEC_SVC 0x81u
#define VEC_MSI0 0x90u
#define MSI_COUNT 64u
#define VEC_TLB 0xF0u
#define VEC_WAKE 0xF1u
#define VEC_SPURIOUS 0xFFu

void fascon2_main(void);
extern char __kernel_start[], __kernel_end[], __heap_start[], __heap_end[], __frame_start[], __frame_end[], __arena_start[], __arena_end[];
extern const uint64_t bsp_isr_table[256];

/* the extended-state area used by boot.S: XSAVE with the XCR0 mask (or FXSAVE before XSAVE is set up / without XSAVE) */
uint64_t bsp_xsave_bytes = 512u;
uint8_t bsp_use_xsave = 0u;
uint32_t bsp_xcr0_lo = 3u, bsp_xcr0_hi = 0u;

/* the saved frame (laid out as isr_full in boot.S, 184 bytes); the extended state is in a 64-byte aligned area below it */
typedef struct {
    uint64_t xsave;
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error;
    uint64_t rip, cs, rflags, rsp, ss;
} BspFrame;
_Static_assert(sizeof(BspFrame) == 184, "BspFrame must match isr_full in boot.S (184 bytes)");
_Static_assert(offsetof(BspFrame, rax) == 120 && offsetof(BspFrame, cs) == 152 && offsetof(BspFrame, ss) == 176, "BspFrame layout (boot.S)");

/* the initial extended state of a new context: FCW = 0x037F, MXCSR = 0x1F80, XSTATE_BV = 0 (every component in its
 * initial state) */
static void bsp_xs_init(uint8_t *xs) {
    for (uint64_t i = 0; i < bsp_xsave_bytes; i++) xs[i] = 0u;
    xs[0] = 0x7Fu;
    xs[1] = 0x03u;
    xs[24] = 0x80u;
    xs[25] = 0x1Fu;
}

/* ───────────── the core number ───────────── */

#if defined(FASCON2_SMP)
#define BSP_NCORE FASCON2_MAX_CPUS
static __thread uint32_t bsp_core_tls; /* one FS-relative load */
static inline uint32_t bsp_core(void) { return bsp_core_tls; }
#else
#define BSP_NCORE 1u
static inline uint32_t bsp_core(void) { return 0u; }
#endif
uint32_t chrox_bsp_core(void) { return bsp_core(); }

/* ───────────── COM1 (16550) and the kernel log ─────────────
 * Desktop boards usually have COM1; laptops usually do not (then the line-status register reads 0xFF and output is
 * simply dropped). Every line also goes into the kernel log ring, which the desktop shows in its log window */
static int bsp_uart_ok;
static void uart_init(void) {
    fascon_outb(COM1 + 7u, 0x5Au); /* scratch register: a missing UART does not keep the value */
    bsp_uart_ok = fascon_inb(COM1 + 7u) == 0x5Au;
    if (!bsp_uart_ok) return;
    fascon_outb(COM1 + 1u, 0x00u); /* no interrupts */
    fascon_outb(COM1 + 3u, 0x80u); /* DLAB */
    fascon_outb(COM1 + 0u, 0x01u); /* 115200 baud */
    fascon_outb(COM1 + 1u, 0x00u);
    fascon_outb(COM1 + 3u, 0x03u); /* 8N1 */
    fascon_outb(COM1 + 2u, 0xC7u); /* FIFO */
    fascon_outb(COM1 + 4u, 0x03u); /* DTR | RTS */
}

static void uart_putc(char c) {
    if (!bsp_uart_ok) return;
    for (int spin = 0; spin < 100000 && (fascon_inb(COM1 + 5u) & 0x20u) == 0u; spin++) FASCON_CPU_RELAX();
    fascon_outb(COM1, (uint8_t)c);
}

void fascon_plat_print(const char *s, size_t len) {
    chrox_klog_write(s, len);
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\n') uart_putc('\r');
        uart_putc(s[i]);
    }
}

void chrox_puts(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    fascon_plat_print(s, n);
}
#define puts_raw chrox_puts

void chrox_put_hex(uint64_t v) {
    char b[19] = "0x";
    for (int i = 0; i < 16; i++) {
        unsigned d = (unsigned)((v >> (60 - 4 * i)) & 0xf);
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    b[18] = 0;
    puts_raw(b);
}
#define put_hex chrox_put_hex

void chrox_put_dec(uint64_t v) {
    char b[24];
    int i = 23;
    b[i] = 0;
    if (v == 0) b[--i] = '0';
    while (v) {
        b[--i] = (char)('0' + v % 10);
        v /= 10;
    }
    puts_raw(&b[i]);
}
#define put_dec chrox_put_dec

/* ───────────── CPU registers ───────────── */

static inline uint64_t bsp_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void bsp_wrmsr(uint32_t msr, uint64_t v) { __asm__ __volatile__("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)) : "memory"); }
static inline uint64_t bsp_cr2(void) {
    uint64_t v;
    __asm__ __volatile__("movq %%cr2, %0" : "=r"(v));
    return v;
}
static inline uint64_t bsp_cr4(void) {
    uint64_t v;
    __asm__ __volatile__("movq %%cr4, %0" : "=r"(v));
    return v;
}
static inline void bsp_set_cr4(uint64_t v) { __asm__ __volatile__("movq %0, %%cr4" : : "r"(v) : "memory"); }
static inline void bsp_set_cr3(uint64_t v) { __asm__ __volatile__("movq %0, %%cr3" : : "r"(v) : "memory"); }
static inline uint64_t bsp_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
uint64_t chrox_rdtsc(void) { return bsp_rdtsc(); }
static void bsp_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) { __asm__ __volatile__("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub)); }

/* CPU features (probed by core 0, used the same way on every core) */
static uint32_t bsp_has_pge, bsp_has_pcid, bsp_has_invpcid, bsp_has_smep, bsp_has_smap, bsp_has_nx;
static uint32_t bsp_pcid_on, bsp_smap_on;
ChroxCpuInfo chrox_cpu;
uint8_t chrox_core_kind[FASCON2_MAX_CPUS];

static void bsp_detect(void) {
    uint32_t r[4];
    bsp_cpuid(0u, 0u, r);
    const uint32_t max = r[0];
    __builtin_memcpy(chrox_cpu.vendor + 0, &r[1], 4);
    __builtin_memcpy(chrox_cpu.vendor + 4, &r[3], 4);
    __builtin_memcpy(chrox_cpu.vendor + 8, &r[2], 4);
    chrox_cpu.vendor[12] = 0;
    bsp_cpuid(1u, 0u, r);
    chrox_cpu.stepping = r[0] & 0xFu;
    chrox_cpu.model = ((r[0] >> 4) & 0xFu) | (((r[0] >> 16) & 0xFu) << 4);
    chrox_cpu.family = ((r[0] >> 8) & 0xFu) + (((r[0] >> 8) & 0xFu) == 0xFu ? ((r[0] >> 20) & 0xFFu) : 0u);
    chrox_cpu.pclmul = (r[2] >> 1) & 1u;
    chrox_cpu.fma = (r[2] >> 12) & 1u;
    chrox_cpu.sse42 = (r[2] >> 20) & 1u;
    chrox_cpu.x2apic = (r[2] >> 21) & 1u;
    chrox_cpu.popcnt = (r[2] >> 23) & 1u;
    chrox_cpu.aesni = (r[2] >> 25) & 1u;
    chrox_cpu.xsave = (r[2] >> 26) & 1u;
    chrox_cpu.avx = (r[2] >> 28) & 1u;
    chrox_cpu.rdrand = (r[2] >> 30) & 1u;
    chrox_cpu.pat = (r[3] >> 16) & 1u;
    bsp_has_pcid = (r[2] >> 17) & 1u;
    bsp_has_pge = (r[3] >> 13) & 1u;
    if (max >= 7u) {
        bsp_cpuid(7u, 0u, r);
        chrox_cpu.avx2 = (r[1] >> 5) & 1u;
        bsp_has_smep = (r[1] >> 7) & 1u;
        chrox_cpu.bmi2 = (r[1] >> 8) & 1u;
        bsp_has_invpcid = (r[1] >> 10) & 1u;
        chrox_cpu.avx512f = (r[1] >> 16) & 1u;
        chrox_cpu.rdseed = (r[1] >> 18) & 1u;
        bsp_has_smap = (r[1] >> 20) & 1u;
        chrox_cpu.sha = (r[1] >> 29) & 1u;
        chrox_cpu.avx512bw = (r[1] >> 30) & 1u;
        chrox_cpu.avx512vl = (r[1] >> 31) & 1u;
        chrox_cpu.vaes = (r[2] >> 9) & 1u;
        chrox_cpu.avx512vnni = (r[2] >> 11) & 1u;
        chrox_cpu.hybrid = (r[3] >> 15) & 1u;
        const uint32_t sub = r[0];
        if (sub >= 1u) {
            bsp_cpuid(7u, 1u, r);
            chrox_cpu.avx_vnni = (r[0] >> 4) & 1u;
        }
    }
    bsp_cpuid(0x80000000u, 0u, r);
    const uint32_t emax = r[0];
    if (emax >= 0x80000001u) {
        bsp_cpuid(0x80000001u, 0u, r);
        bsp_has_nx = (r[3] >> 20) & 1u;
        chrox_cpu.pdpe1gb = (r[3] >> 26) & 1u;
    }
    if (emax >= 0x80000004u) {
        for (uint32_t k = 0; k < 3u; k++) {
            bsp_cpuid(0x80000002u + k, 0u, r);
            __builtin_memcpy(chrox_cpu.brand + 16u * k, r, 16);
        }
        chrox_cpu.brand[48] = 0;
    }
    if (emax >= 0x80000007u) {
        bsp_cpuid(0x80000007u, 0u, r);
        chrox_cpu.invtsc = (r[3] >> 8) & 1u;
    }
}

/* the kind of the calling core on hybrid CPUs (CPUID 0x1A: 0x40 = performance core, 0x20 = efficiency core) */
static void bsp_core_kind(uint32_t core) {
    uint32_t r[4];
    if (!chrox_cpu.hybrid) {
        chrox_core_kind[core] = 0u;
        return;
    }
    bsp_cpuid(0x1Au, 0u, r);
    const uint32_t t = r[0] >> 24;
    chrox_core_kind[core] = t == 0x40u ? 1u : t == 0x20u ? 2u : 0u;
}

/* XSAVE: x87 | SSE always, AVX and the three AVX-512 components when the CPU reports them in CPUID 0xD (never MPX, PKRU
 * or AMX); every core calls this before its interrupts are opened, core 0 also records the area size for boot.S */
static void bsp_xsave_setup(int first) {
    if (!chrox_cpu.xsave) return;
    uint32_t r[4];
    bsp_set_cr4(bsp_cr4() | (1ull << 18)); /* OSXSAVE */
    bsp_cpuid(0xDu, 0u, r);
    const uint64_t sup = ((uint64_t)r[3] << 32) | r[0];
    uint64_t x = 3u;
    if (chrox_cpu.avx && (sup & 4u)) x |= 4u;
    if (chrox_cpu.avx512f && (x & 4u) && (sup & 0xE0u) == 0xE0u) x |= 0xE0u;
    __asm__ __volatile__("xsetbv" : : "c"(0u), "a"((uint32_t)x), "d"((uint32_t)(x >> 32)) : "memory");
    if (first) {
        bsp_cpuid(0xDu, 0u, r);
        chrox_cpu.xcr0 = x;
        chrox_cpu.xsave_bytes = (r[1] + 63u) & ~63u;
        bsp_xcr0_lo = (uint32_t)x;
        bsp_xcr0_hi = (uint32_t)(x >> 32);
        bsp_xsave_bytes = chrox_cpu.xsave_bytes;
        __atomic_store_n(&bsp_use_xsave, 1u, __ATOMIC_RELEASE);
    }
}

/* PAT: entry 1 = write-combining (PWT = 1, PCD = 0), the others as after reset (0 WB, 2 UC-, 3 UC ...) */
static void bsp_pat_setup(void) {
    if (!chrox_cpu.pat) return;
    __asm__ __volatile__("wbinvd" ::: "memory");
    bsp_wrmsr(0x277u, 0x0007040600070106ull);
}

/* ───────────── exit and halt ───────────── */

#if defined(FASCON2_SMP)
static volatile uint32_t bsp_panic_sent;
static uint32_t bsp_cpu_count = 1u;
#endif
uint32_t bsp_cpu_count_public = 1u;
static volatile uint32_t bsp_panic_acks;
static int bsp_qemu_exit;

static FASCON_NORETURN void power_off(int code) {
    if (bsp_qemu_exit) fascon_outb(DEBUG_EXIT, (uint8_t)code); /* QEMU isa-debug-exit: (value << 1) | 1 */
    chrox_acpi_poweroff();
    puts_raw("[bsp] power off failed: it is safe to switch the machine off now\n");
    for (;;) __asm__ __volatile__("cli; hlt" ::: "memory");
}

static void bsp_vm_report(void);
FASCON_NORETURN void fascon_plat_exit(int code) {
    bsp_vm_report();
    puts_raw("[bsp] exit code ");
    put_dec((uint64_t)(code < 0 ? -code : code));
    puts_raw("\n");
    power_off(code);
}

void chrox_present_all(void);
void chrox_console_take(void);
FASCON_NORETURN void fascon_plat_halt(void) {
    chrox_present_all();
    puts_raw("[bsp] halted (screen kept)\n");
    for (;;) __asm__ __volatile__("cli; hlt" ::: "memory");
}

/* the return addresses on the stack (the kernel is built with frame pointers): `llvm-symbolizer --obj chrox.elf ADDR` or
   `nm -n chrox.elf` turns them into function names. Only frames inside the kernel image are followed */
extern char __kernel_start[], __image_end[], __kernel_end[];
static void bsp_print_call_chain(const uintptr_t *fp) {
    puts_raw("[bsp] call chain:");
    const uintptr_t lo = (uintptr_t)__kernel_start, text_end = (uintptr_t)__image_end, hi = (uintptr_t)__kernel_end;
    for (int i = 0; i < 12; i++) {
        if ((uintptr_t)fp < lo || (uintptr_t)fp + 16u > hi || ((uintptr_t)fp & 7u)) break;
        const uintptr_t ra = fp[1];
        if (ra < lo || ra >= text_end) break;
        puts_raw(" ");
        put_hex(ra);
        const uintptr_t *next = (const uintptr_t *)fp[0];
        if (next <= fp || (uintptr_t)next - (uintptr_t)fp > 0x100000u) break;
        fp = next;
    }
    puts_raw("\n");
}

FASCON_NORETURN void fascon_plat_kernel_panic(uint32_t code, const char *msg) {
    chrox_console_take();
    puts_raw("\nCHROX PANIC ");
    char b[8] = "0x0000 ";
    for (int i = 0; i < 4; i++) {
        unsigned d = (code >> (12 - 4 * i)) & 0xf;
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    fascon_plat_print(b, 7);
    puts_raw(msg ? msg : "");
    puts_raw("\n");
    bsp_print_call_chain((const uintptr_t *)__builtin_frame_address(0));
#if defined(FASCON2_SMP)
    if (bsp_panic_sent) {
        puts_raw("[bsp] panic broadcast (NMI IPI): ");
        put_dec(__atomic_load_n(&bsp_panic_acks, __ATOMIC_ACQUIRE));
        puts_raw(" other core(s) stopped\n");
    }
#endif
    if (bsp_qemu_exit) power_off(70);
    puts_raw("[bsp] the machine is stopped; hold the power button to switch it off\n");
    for (;;) __asm__ __volatile__("cli; hlt" ::: "memory");
}

/* the all-core stop on panic (a core that took the NMI): mask interrupts and sleep */
static uint8_t bsp_stopped[FASCON2_MAX_CPUS];
static FASCON_NORETURN void bsp_panic_stop(void) {
    __asm__ __volatile__("cli" ::: "memory");
    const uint32_t me = bsp_core();
    if (!bsp_stopped[me]) {
        bsp_stopped[me] = 1u;
        __atomic_fetch_add(&bsp_panic_acks, 1u, __ATOMIC_RELEASE);
    }
    for (;;) __asm__ __volatile__("cli; hlt" ::: "memory");
}
FASCON_NORETURN void fascon_plat_core_parked(void) { bsp_panic_stop(); }

/* ───────────── the kernel tables ─────────────
 * Identity map of 0-4 GiB rebuilt from the firmware memory map (RAM write-back, the rest uncached), plus high regions
 * (chrox_bsp.h). User address spaces copy every PML4 entry but 0 and the PDPT entries of 0-4 GiB, so all kernel
 * mappings are global and shared */
#define PG_P 0x001ull
#define PG_RW 0x002ull
#define PG_US 0x004ull
#define PG_PWT 0x008ull
#define PG_PCD 0x010ull
#define PG_PS 0x080ull
#define PG_G 0x100ull
#define PG_NX (1ull << 63)
#define PG_ADDR 0x000FFFFFFFFFF000ull
#define CR3_NOFLUSH (1ull << 63)
static uint64_t bsp_kpml4[512] __attribute__((aligned(4096)));
static uint64_t bsp_kpdpt[512] __attribute__((aligned(4096)));
static uint64_t bsp_kpd[4][512] __attribute__((aligned(4096)));
static uint64_t bsp_hpdpt[4][512] __attribute__((aligned(4096))); /* PML4 256 (WB), 257 (UC), 258 (WC), 384 (RAM windows) */
#define BSP_MAP_POOL 96u
static uint64_t bsp_map_pool[BSP_MAP_POOL][512] __attribute__((aligned(4096)));
static uint32_t bsp_map_used;
static uint32_t bsp_1g_pages, bsp_2m_wb, bsp_2m_uc, bsp_4k_split;
static volatile uint32_t bsp_map_lock;

static uint64_t bsp_mt_bits(uint32_t mt) { return mt == CHROX_MT_WC ? PG_PWT : mt == CHROX_MT_UC ? (PG_PCD | PG_PWT) : 0u; }

static uint64_t *bsp_map_table(void) {
    if (bsp_map_used >= BSP_MAP_POOL) fascon_plat_kernel_panic(FASCON_PANIC_OOM, "mapping pool exhausted (BSP_MAP_POOL)");
    uint64_t *p = bsp_map_pool[bsp_map_used++];
    for (uint32_t k = 0; k < 512u; k++) p[k] = 0u;
    return p;
}

/* how much of [a, a + n) is RAM (memory-map types 1, 3, 4): 2 = all, 1 = part, 0 = none */
static int bsp_ram_cover(uint64_t a, uint64_t n) {
    uint64_t covered = 0;
    for (uint32_t i = 0; i < chrox_mem_count; i++) {
        const ChroxMem *m = &chrox_mem[i];
        if (m->type != 1u && m->type != 3u && m->type != 4u) continue;
        const uint64_t s = m->base > a ? m->base : a, e = m->base + m->len < a + n ? m->base + m->len : a + n;
        if (e > s) covered += e - s;
    }
    if (covered >= n) return 2;
    return covered ? 1 : 0;
}

static void bsp_kernel_tables(void) {
    const uint64_t g = bsp_has_pge ? PG_G : 0u;
    for (uint32_t k = 0; k < 4u; k++) {
        int all_wb = 1;
        for (uint32_t i = 0; i < 512u; i++) {
            const uint64_t a = ((uint64_t)k << 30) | ((uint64_t)i << 21);
            /* the first 2 MiB (real-mode memory, VGA hole, option ROMs) stays write-back: the fixed MTRRs of the
               firmware give the legacy holes their own types */
            const int cov = a == 0u ? 2 : bsp_ram_cover(a, 0x200000u);
            if (cov == 2) {
                bsp_kpd[k][i] = a | PG_P | PG_RW | PG_PS | g;
                bsp_2m_wb++;
            } else if (cov == 1) {
                /* RAM and something else share these 2 MiB: 4 KiB pages, each by its own type */
                uint64_t *pt = bsp_map_table();
                for (uint32_t j = 0; j < 512u; j++) {
                    const uint64_t b = a + ((uint64_t)j << 12);
                    pt[j] = b | PG_P | PG_RW | g | (bsp_ram_cover(b, 4096u) == 2 ? 0u : (PG_PCD | PG_PWT));
                }
                bsp_kpd[k][i] = (uint64_t)(uintptr_t)pt | PG_P | PG_RW;
                bsp_4k_split++;
                all_wb = 0;
            } else {
                bsp_kpd[k][i] = a | PG_P | PG_RW | PG_PS | g | PG_PCD | PG_PWT;
                bsp_2m_uc++;
                all_wb = 0;
            }
        }
        if (all_wb && chrox_cpu.pdpe1gb) {
            bsp_kpdpt[k] = ((uint64_t)k << 30) | PG_P | PG_RW | PG_PS | g; /* a whole gigabyte of RAM: one 1 GiB page */
            bsp_1g_pages++;
        } else {
            bsp_kpdpt[k] = (uint64_t)(uintptr_t)bsp_kpd[k] | PG_P | PG_RW;
        }
    }
    bsp_kpml4[0] = (uint64_t)(uintptr_t)bsp_kpdpt | PG_P | PG_RW;
    bsp_kpml4[256] = (uint64_t)(uintptr_t)bsp_hpdpt[0] | PG_P | PG_RW;
    bsp_kpml4[257] = (uint64_t)(uintptr_t)bsp_hpdpt[1] | PG_P | PG_RW;
    bsp_kpml4[258] = (uint64_t)(uintptr_t)bsp_hpdpt[2] | PG_P | PG_RW;
    bsp_kpml4[384] = (uint64_t)(uintptr_t)bsp_hpdpt[3] | PG_P | PG_RW;
}

/* map [va, va + size) to [pa, pa + size) (kernel, global, no execute) with memory type mt: 2 MiB pages where both
 * addresses are aligned, 4 KiB pages elsewhere. Only the high regions are mapped here (the identity map is fixed) */
int chrox_map_range(uint64_t va, uint64_t pa, uint64_t size, uint32_t mt) {
    const uint64_t rw = (mt & CHROX_MAP_RO) ? 0u : PG_RW;
    mt &= 0xFFu;
    const uint64_t g = bsp_has_pge ? PG_G : 0u;
    const uint64_t nx = bsp_has_nx ? PG_NX : 0u;
    const uint64_t im = fascon_plat_irq_save();
    f20_bitlock(&bsp_map_lock);
    uint64_t v = va & ~0xFFFull, p = pa & ~0xFFFull;
    const uint64_t end = (va + size + 0xFFFu) & ~0xFFFull;
    int ok = 1;
    while (v < end) {
        const uint32_t i4 = (uint32_t)((v >> 39) & 511u);
        if (i4 < 256u) {
            ok = 0;
            break;
        }
        /* a new kernel PML4 entry: user address spaces made after this see it (they copy the kernel entries when they
           are created); every high mapping of Chrox is made at boot, before the first user task */
        if (!(bsp_kpml4[i4] & PG_P)) bsp_kpml4[i4] = (uint64_t)(uintptr_t)bsp_map_table() | PG_P | PG_RW;
        uint64_t *pdpt = (uint64_t *)(uintptr_t)(bsp_kpml4[i4] & PG_ADDR);
        uint64_t *e3 = &pdpt[(v >> 30) & 511u];
        if (!(*e3 & PG_P)) *e3 = (uint64_t)(uintptr_t)bsp_map_table() | PG_P | PG_RW;
        uint64_t *pd = (uint64_t *)(uintptr_t)(*e3 & PG_ADDR);
        uint64_t *e2 = &pd[(v >> 21) & 511u];
        if (((v | p) & 0x1FFFFFu) == 0u && end - v >= 0x200000u && !(*e2 & PG_P)) {
            const uint64_t bits = bsp_mt_bits(mt);
            /* 2 MiB page: the PAT bit would be bit 12 here; PWT / PCD keep their positions */
            *e2 = p | PG_P | rw | PG_PS | g | nx | bits;
            v += 0x200000u;
            p += 0x200000u;
            continue;
        }
        if (*e2 & PG_PS) { /* already mapped by a 2 MiB page */
            v += 0x1000u;
            p += 0x1000u;
            continue;
        }
        if (!(*e2 & PG_P)) *e2 = (uint64_t)(uintptr_t)bsp_map_table() | PG_P | PG_RW;
        uint64_t *pt = (uint64_t *)(uintptr_t)(*e2 & PG_ADDR);
        pt[(v >> 12) & 511u] = p | PG_P | rw | g | nx | bsp_mt_bits(mt);
        v += 0x1000u;
        p += 0x1000u;
    }
    f20_bitunlock(&bsp_map_lock);
    fascon_plat_irq_restore(im);
    return ok;
}

/* a kernel virtual address for physical memory: RAM below 4 GiB and uncached devices below 4 GiB through the identity
 * map (it already has the right type), everything else through the high region of that type */
#define CHROX_DEVWIN 0xFFFF900000000000ull /* PML4 288..: device windows at or above 512 GiB (64-bit BARs) */
static uint64_t bsp_devwin_next;
uintptr_t chrox_map_phys(uint64_t phys, uint64_t size, uint32_t mt) {
    if (size == 0u) return 0u;
    if (phys >= (512ull << 30)) {
        /* firmware may put 64-bit BARs very high (OVMF: 0xC0_0000_0000 and up): these get a window of their own */
        if (mt == CHROX_MT_WB || size > (64ull << 30)) return 0u;
        const uint64_t lead = phys & 0x1FFFFFu;
        const uint64_t span = (lead + size + 0x1FFFFFu) & ~0x1FFFFFull;
        if (bsp_devwin_next + span > (256ull << 30)) return 0u;
        const uint64_t va = CHROX_DEVWIN + bsp_devwin_next;
        if (!chrox_map_range(va, phys - lead, lead + size, mt)) return 0u;
        bsp_devwin_next += span;
        return (uintptr_t)(va + lead);
    }
    /* below 4 GiB the identity map already carries the right type (RAM write-back, everything else uncached), so it is
       used for WB and UC requests alike: no second mapping with a different memory type */
    if (phys + size <= (4ull << 30) && mt != CHROX_MT_WC) return (uintptr_t)phys;
    const uint64_t base = mt == CHROX_MT_WC ? CHROX_HHDM_WC : mt == CHROX_MT_UC ? CHROX_HHDM_UC : CHROX_HHDM_WB;
    if (!chrox_map_range(base + phys, phys, size + (phys & 0xFFFu), mt)) return 0u;
    return (uintptr_t)(base + phys);
}

/* the identity-map pages that cover [pa, pa + n) take memory type mt (used for the framebuffer: write-combining, so the
 * identity alias and the WC window never disagree). Before the other cores start */
static void bsp_identity_type(uint64_t pa, uint64_t n, uint32_t mt) {
    if (pa >= (4ull << 30)) return;
    for (uint64_t a = pa & ~0x1FFFFFull; a < pa + n && a < (4ull << 30); a += 0x200000u) {
        const uint32_t k = (uint32_t)(a >> 30), i = (uint32_t)((a >> 21) & 511u);
        if (bsp_kpdpt[k] & PG_PS) continue; /* a 1 GiB RAM page: a framebuffer is never inside RAM */
        uint64_t e = bsp_kpd[k][i];
        if (!(e & PG_PS)) continue;
        e &= ~(PG_PCD | PG_PWT);
        bsp_kpd[k][i] = e | bsp_mt_bits(mt);
    }
}

/* ───────────── physical memory for RAM-backed regions (shadow framebuffer, buffers) ─────────────
 * a bump allocator over the usable memory-map entries above the kernel image, avoiding the boot modules and the Multiboot2
 * information (whose contents were copied before this runs anyway) */
static uint64_t bsp_mbi_lo, bsp_mbi_hi;
static uint64_t bsp_phys_next;
uint64_t chrox_phys_alloc(uint64_t size, uint64_t align) {
    const uint64_t kend = ((uint64_t)(uintptr_t)__kernel_end + 0x1FFFFFu) & ~0x1FFFFFull;
    if (bsp_phys_next < kend) bsp_phys_next = kend;
    size = (size + 0xFFFu) & ~0xFFFull;
    for (int round = 0; round < 2; round++) {
        for (uint32_t i = 0; i < chrox_mem_count; i++) {
            const ChroxMem *m = &chrox_mem[i];
            if (m->type != 1u) continue;
            uint64_t a = m->base > bsp_phys_next ? m->base : bsp_phys_next;
            a = (a + align - 1u) & ~(align - 1u);
            for (;;) {
                if (a + size > m->base + m->len) break;
                int clash = 0;
                for (uint32_t k = 0; k < chrox_mod_count; k++) {
                    if (a < chrox_mods[k].end && a + size > chrox_mods[k].start) {
                        a = (chrox_mods[k].end + align - 1u) & ~(align - 1u);
                        clash = 1;
                    }
                }
                if (a < bsp_mbi_hi && a + size > bsp_mbi_lo) {
                    a = (bsp_mbi_hi + align - 1u) & ~(align - 1u);
                    clash = 1;
                }
                if (clash) continue;
                bsp_phys_next = a + size;
                return a;
            }
        }
        bsp_phys_next = kend; /* second round: from the start again (regions skipped for alignment) */
    }
    return 0u;
}

/* ───────────── GDT, TSS, IDT ───────────── */

typedef struct __attribute__((packed)) {
    uint32_t rsv0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t rsv1;
    uint64_t ist[7];
    uint64_t rsv2;
    uint16_t rsv3, iomap;
} BspTss;
_Static_assert(sizeof(BspTss) == 104, "a 64-bit TSS is 104 bytes");

static uint64_t bsp_gdt[6u + 2u * FASCON2_MAX_CPUS] __attribute__((aligned(16))) = {
    0x0000000000000000ull, /* 0x00 */
    0x00CF9A000000FFFFull, /* 0x08: 32-bit code */
    0x00CF92000000FFFFull, /* 0x10: kernel data */
    0x00AF9A000000FFFFull, /* 0x18: kernel 64-bit code */
    0x00CFF2000000FFFFull, /* 0x20: user data (DPL 3) */
    0x00AFFA000000FFFFull, /* 0x28: user 64-bit code (DPL 3) */
};
static BspTss bsp_tss[FASCON2_MAX_CPUS] __attribute__((aligned(128)));
/* IST stacks (two per core: 1 = NMI, 2 = #DF / #MC); 16 KiB each, room for an AVX-512 save area */
static uint8_t bsp_ist[FASCON2_MAX_CPUS][2][16384] __attribute__((aligned(64)));

typedef struct {
    uint16_t off_lo, sel;
    uint8_t ist, type;
    uint16_t off_mid;
    uint32_t off_hi, zero;
} __attribute__((packed)) IdtGate;
static IdtGate bsp_idt[256] __attribute__((aligned(16)));

static void bsp_tables_init(void) {
    for (uint32_t c = 0; c < FASCON2_MAX_CPUS; c++) {
        const uint64_t base = (uint64_t)(uintptr_t)&bsp_tss[c];
        const uint64_t limit = sizeof(BspTss) - 1u;
        bsp_gdt[6u + 2u * c] = (limit & 0xFFFFu) | ((base & 0xFFFFFFu) << 16) | (0x89ull << 40) | (((limit >> 16) & 0xFu) << 48) | (((base >> 24) & 0xFFu) << 56);
        bsp_gdt[7u + 2u * c] = base >> 32;
        bsp_tss[c].iomap = (uint16_t)sizeof(BspTss); /* no I/O bitmap: in / out from ring 3 raise #GP */
    }
    for (uint32_t i = 0; i < 256u; i++) {
        const uint64_t h = bsp_isr_table[i];
        bsp_idt[i].off_lo = (uint16_t)h;
        bsp_idt[i].sel = SEL_KCODE;
        bsp_idt[i].ist = 0u;
        bsp_idt[i].type = 0x8Eu; /* interrupt gate (P, DPL 0) */
        bsp_idt[i].off_mid = (uint16_t)(h >> 16);
        bsp_idt[i].off_hi = (uint32_t)(h >> 32);
        bsp_idt[i].zero = 0u;
    }
    bsp_idt[VEC_SYSCALL].type = 0xEEu; /* DPL 3: lets ring 3 use int $0x80 */
    bsp_idt[VEC_NMI].ist = 1u;
    bsp_idt[VEC_DF].ist = 2u;
    bsp_idt[VEC_MC].ist = 2u;
}

static void bsp_load_tables(uint32_t core) {
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) g = {(uint16_t)(sizeof bsp_gdt - 1u), (uint64_t)(uintptr_t)bsp_gdt}, i = {(uint16_t)(sizeof bsp_idt - 1u), (uint64_t)(uintptr_t)bsp_idt};
    __asm__ __volatile__("lgdt %0" : : "m"(g) : "memory");
    __asm__ __volatile__("pushq $0x18\n\t"
                         "leaq 1f(%%rip), %%rax\n\t"
                         "pushq %%rax\n\t"
                         "lretq\n"
                         "1:\n\t"
                         "movw $0x10, %%ax\n\t"
                         "movw %%ax, %%ds\n\t"
                         "movw %%ax, %%es\n\t"
                         "movw %%ax, %%ss"
                         :
                         :
                         : "rax", "memory");
    const uint16_t tss = (uint16_t)SEL_TSS(core);
    __asm__ __volatile__("ltr %0" : : "r"(tss) : "memory");
    __asm__ __volatile__("lidt %0" : : "m"(i) : "memory");
}

/* ───────────── Local APIC (xAPIC or x2APIC), I/O APIC, 8259 ───────────── */

#define LAPIC_ID 0x020u
#define LAPIC_TPR 0x080u
#define LAPIC_EOI 0x0B0u
#define LAPIC_SVR 0x0F0u
#define LAPIC_ESR 0x280u
#define LAPIC_ICR_LO 0x300u
#define LAPIC_ICR_HI 0x310u
#define LAPIC_LVT_TIMER 0x320u
#define LAPIC_LVT_ERR 0x370u
#define LAPIC_TIMER_INIT 0x380u
#define LAPIC_TIMER_CUR 0x390u
#define LAPIC_TIMER_DIV 0x3E0u
static uintptr_t bsp_lapic_va = 0xFEE00000u;
static int bsp_x2apic;
static inline uint32_t lapic_rd(uint32_t r) {
    if (bsp_x2apic) return (uint32_t)bsp_rdmsr(0x800u + (r >> 4));
    return *(volatile uint32_t *)(bsp_lapic_va + r);
}
static inline void lapic_wr(uint32_t r, uint32_t v) {
    if (bsp_x2apic) {
        bsp_wrmsr(0x800u + (r >> 4), v);
        return;
    }
    *(volatile uint32_t *)(bsp_lapic_va + r) = v;
}
static inline void lapic_eoi(void) { lapic_wr(LAPIC_EOI, 0u); }
static uint32_t bsp_apic_id[FASCON2_MAX_CPUS];
uint32_t chrox_apic_id_of(uint32_t core) { return bsp_apic_id[core % FASCON2_MAX_CPUS]; }

static uint32_t lapic_my_id(void) { return bsp_x2apic ? (uint32_t)bsp_rdmsr(0x802u) : lapic_rd(LAPIC_ID) >> 24; }

/* send an IPI. xAPIC: wait until the previous one is out, write, wait; x2APIC: one MSR write (no delivery status) */
static void lapic_send(uint32_t apic, uint32_t lo) {
    if (bsp_x2apic) {
        __asm__ __volatile__("mfence" ::: "memory");
        bsp_wrmsr(0x830u, ((uint64_t)apic << 32) | lo);
        return;
    }
    for (uint32_t spin = 0; spin < 10000000u && (lapic_rd(LAPIC_ICR_LO) & (1u << 12)); spin++) FASCON_CPU_RELAX();
    lapic_wr(LAPIC_ICR_HI, apic << 24);
    lapic_wr(LAPIC_ICR_LO, lo);
    for (uint32_t spin = 0; spin < 10000000u && (lapic_rd(LAPIC_ICR_LO) & (1u << 12)); spin++) FASCON_CPU_RELAX();
}

/* x2APIC on this core when the boot core chose it (IA32_APIC_BASE: EN | EXTD) */
static void bsp_apic_mode(void) {
    if (!bsp_x2apic) return;
    const uint64_t b = bsp_rdmsr(0x1Bu);
    if ((b & (3ull << 10)) != (3ull << 10)) bsp_wrmsr(0x1Bu, b | (3ull << 10));
}

static void lapic_on(uint32_t core) {
    bsp_apic_mode();
    lapic_wr(LAPIC_TPR, 0u);
    lapic_wr(LAPIC_SVR, 0x100u | VEC_SPURIOUS);
    lapic_wr(LAPIC_LVT_ERR, 0x10000u);
    lapic_wr(LAPIC_TIMER_DIV, 0xBu);
    lapic_wr(LAPIC_LVT_TIMER, VEC_TIMER);
    lapic_wr(LAPIC_ESR, 0u);
    lapic_wr(LAPIC_ESR, 0u);
    bsp_apic_id[core] = lapic_my_id();
}

static uintptr_t bsp_ioapic_va;
static void ioapic_wr(uint32_t reg, uint32_t v) {
    if (!bsp_ioapic_va) return;
    *(volatile uint32_t *)bsp_ioapic_va = reg;
    *(volatile uint32_t *)(bsp_ioapic_va + 0x10u) = v;
}
static uint32_t ioapic_rd(uint32_t reg) {
    if (!bsp_ioapic_va) return 0u;
    *(volatile uint32_t *)bsp_ioapic_va = reg;
    return *(volatile uint32_t *)(bsp_ioapic_va + 0x10u);
}

static void pic_off(void) {
    fascon_outb(0x20u, 0x11u);
    fascon_outb(0xA0u, 0x11u);
    fascon_outb(0x21u, 0x20u);
    fascon_outb(0xA1u, 0x28u);
    fascon_outb(0x21u, 0x04u);
    fascon_outb(0xA1u, 0x02u);
    fascon_outb(0x21u, 0x01u);
    fascon_outb(0xA1u, 0x01u);
    fascon_outb(0x21u, 0xFFu);
    fascon_outb(0xA1u, 0xFFu);
}

/* ───────────── the clock: HPET (from ACPI) or the TSC, and the LAPIC timer ───────────── */
static uint64_t bsp_hpet_hz, bsp_tsc_hz;
static uint64_t bsp_lapic_q32; /* LAPIC ticks per clock tick (32.32 fixed point) */
static uint32_t bsp_timer_intid = 27u;
static uintptr_t bsp_hpet_va;

static inline uint32_t hpet_rd(uint32_t r) { return *(volatile uint32_t *)(bsp_hpet_va + r); }
static uint64_t hpet_now(void) {
    uint32_t hi, lo, hi2;
    do {
        hi = hpet_rd(0xF4u);
        lo = hpet_rd(0xF0u);
        hi2 = hpet_rd(0xF4u);
    } while (hi != hi2);
    return ((uint64_t)hi << 32) | lo;
}

uint64_t fascon_plat_timer_freq(void) { return bsp_hpet_hz ? bsp_hpet_hz : bsp_tsc_hz; }
uint64_t fascon_plat_timer_now(void) { return bsp_hpet_hz ? hpet_now() : bsp_rdtsc(); }

static void bsp_delay_us(uint64_t us) {
    const uint64_t f = fascon_plat_timer_freq();
    if (f == 0u) {
        for (uint64_t i = 0; i < us * 1000u; i++) FASCON_CPU_RELAX();
        return;
    }
    const uint64_t t0 = fascon_plat_timer_now(), dt = f / 1000000u * us + 1u;
    while (fascon_plat_timer_now() - t0 < dt) FASCON_CPU_RELAX();
}

static void bsp_clock_init(void) {
    if (chrox_hpet_phys) {
        bsp_hpet_va = chrox_map_phys(chrox_hpet_phys, 0x400u, CHROX_MT_UC);
        const uint32_t period_fs = bsp_hpet_va ? hpet_rd(0x04u) : 0u;
        if (period_fs != 0u && period_fs <= 100000000u) {
            bsp_hpet_hz = 1000000000000000ull / period_fs;
            *(volatile uint32_t *)(bsp_hpet_va + 0x10u) |= 1u; /* ENABLE_CNF */
        }
    }
    if (!bsp_hpet_hz) {
        uint32_t r[4];
        bsp_cpuid(0u, 0u, r);
        if (r[0] >= 0x15u) {
            bsp_cpuid(0x15u, 0u, r); /* TSC / crystal ratio and the crystal frequency */
            if (r[0] && r[1] && r[2]) bsp_tsc_hz = (uint64_t)r[2] * r[1] / r[0];
        }
        if (!bsp_tsc_hz) {
            /* PIT channel 2, a 10 ms one-shot */
            const uint8_t p61 = fascon_inb(0x61u);
            fascon_outb(0x61u, (uint8_t)((p61 & ~0x02u) | 0x01u));
            fascon_outb(0x43u, 0xB0u);
            fascon_outb(0x42u, (uint8_t)(11932u & 0xFFu));
            fascon_outb(0x42u, (uint8_t)(11932u >> 8));
            const uint64_t t0 = bsp_rdtsc();
            for (uint32_t spin = 0; spin < 100000000u && (fascon_inb(0x61u) & 0x20u) == 0u; spin++) FASCON_CPU_RELAX();
            bsp_tsc_hz = (bsp_rdtsc() - t0) * 100u;
            fascon_outb(0x61u, p61);
        }
        if (bsp_tsc_hz == 0u) bsp_tsc_hz = 1000000000u;
    }
    /* the LAPIC timer against the clock for 10 ms (masked: it only counts) */
    lapic_wr(LAPIC_LVT_TIMER, 0x10000u | VEC_TIMER);
    lapic_wr(LAPIC_TIMER_DIV, 0xBu);
    const uint64_t f = fascon_plat_timer_freq();
    const uint64_t t0 = fascon_plat_timer_now();
    lapic_wr(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
    while (fascon_plat_timer_now() - t0 < f / 100u) FASCON_CPU_RELAX();
    const uint32_t cur = lapic_rd(LAPIC_TIMER_CUR);
    const uint64_t dt = fascon_plat_timer_now() - t0;
    lapic_wr(LAPIC_TIMER_INIT, 0u);
    const uint64_t counted = 0xFFFFFFFFull - cur;
    bsp_lapic_q32 = dt ? (counted << 32) / dt : (1ull << 32);
    if (bsp_lapic_q32 == 0u) bsp_lapic_q32 = 1u;
    lapic_wr(LAPIC_LVT_TIMER, VEC_TIMER);
}

void fascon_plat_timer_arm(uint64_t ticks) {
    uint64_t c = (uint64_t)(((unsigned __int128)ticks * bsp_lapic_q32) >> 32);
    if (c == 0u) c = 1u;
    if (c > 0xFFFFFFFFull) c = 0xFFFFFFFFull;
    lapic_wr(LAPIC_LVT_TIMER, VEC_TIMER);
    lapic_wr(LAPIC_TIMER_INIT, (uint32_t)c);
}

/* ───────────── the interrupt table and tasks ─────────────
 * irq numbers (the same abstract numbers as on AArch64 and the virtual BIOS): 27 / 30 = this core timer (the LAPIC timer);
 * 32 + n = ISA IRQ n (n < 16, through the MADT overrides) or GSI n (16-23), to core 0; 64 + k = MSI / MSI-X vector k
 * (chrox_pci_msi chooses the target core). The LAPIC EOI follows the handler */

typedef struct {
    BspFrame *sp;
    f20_id_t id;
    int alive;
    void (*entry)(uint64_t);
    uint64_t arg;
    void (*on_exit)(void);
    uint8_t *stack;
    uint8_t *ktop;
    uint8_t *f_top, *f_end, *f_base;
    int user;
    uint32_t asid;
#if defined(FASCON2_GC)
    void *gc_top;
#endif
} BspTask;

static BspTask bsp_tasks[BSP_NCORE][FASCON2_TASK_MAX];
static const FasconIrqEntry *bsp_irqs = 0;
static uint32_t bsp_irq_count = 0;
static uint64_t bsp_tp[FASCON2_MAX_CPUS];
static uint32_t bsp_gsi_irq[GSI_COUNT]; /* GSI -> Fascon irq number (0 = none) */
static uint64_t bsp_irq_counts[128];

static inline f20_sched_t *bsp_sched(void) { return fascon_cpu_sched(bsp_core()); }
static inline BspTask *bsp_cur_task(void) {
    const f20_sched_t *S = bsp_sched();
    return S->cur >= 0 ? &bsp_tasks[bsp_core()][S->cur] : (BspTask *)0;
}

/* program one I/O APIC input for ISA IRQ n or GSI n (n = irq - 32) */
static void bsp_route_gsi(uint32_t n) {
    uint32_t gsi = n, pol_low = 0u, level = 0u;
    if (n < 16u) {
        gsi = chrox_iso_gsi[n];
        const uint16_t f = chrox_iso_flags[n];
        pol_low = (f & 3u) == 3u;
        level = ((f >> 2) & 3u) == 3u;
    } else {
        pol_low = 1u;
        level = 1u;
    }
    if (gsi < chrox_ioapic_gsi_base || gsi - chrox_ioapic_gsi_base >= GSI_COUNT) {
        puts_raw("[bsp] irq ");
        put_dec(32u + n);
        puts_raw(": GSI outside the I/O APIC, never fires\n");
        return;
    }
    const uint32_t pin = gsi - chrox_ioapic_gsi_base;
    bsp_gsi_irq[pin] = 32u + n;
    const uint32_t lo = (VEC_GSI0 + pin) | (pol_low ? (1u << 13) : 0u) | (level ? (1u << 15) : 0u);
    ioapic_wr(0x10u + 2u * pin + 1u, (uint32_t)bsp_apic_id[0] << 24);
    ioapic_wr(0x10u + 2u * pin, lo);
}

void fascon_plat_irq_register(const FasconIrqEntry *table, uint32_t count) {
    bsp_irqs = table;
    bsp_irq_count = count;
    int has27 = 0, has30 = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t n = table[i].intid;
        if (n == 27u) has27 = 1;
        if (n == 30u) has30 = 1;
        if (n >= 32u && n < 32u + GSI_COUNT) {
            bsp_route_gsi(n - 32u);
        } else if (n >= 64u && n < 64u + MSI_COUNT) {
            /* MSI / MSI-X: programmed into the device by chrox_pci_msi */
        } else if (n != 27u && n != 30u) {
            puts_raw("[bsp] irq ");
            put_dec(n);
            puts_raw(" (");
            puts_raw(table[i].name ? table[i].name : "?");
            puts_raw("): not a PC interrupt (27 / 30 = core timer, 32 + n = ISA / GSI, 64 + k = MSI); it never fires\n");
        }
    }
    if (has30 && !has27) bsp_timer_intid = 30u;
}

uint32_t chrox_msi_vector_of(uint32_t irq) { return irq >= 64u && irq < 64u + MSI_COUNT ? VEC_MSI0 + (irq - 64u) : 0u; }

uint64_t fascon_plat_irq_save(void) {
    uint64_t f;
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(f) : : "memory");
    return f;
}

void fascon_plat_irq_restore(uint64_t state) {
    if (state & 0x200u) {
        __asm__ __volatile__("sti" ::: "memory");
    } else {
        __asm__ __volatile__("cli" ::: "memory");
    }
}

void fascon_plat_irq_open(void) { __asm__ __volatile__("sti" ::: "memory"); }

void fascon_plat_wait_irq(void) {
    const uint64_t d = fascon_plat_irq_save();
    __asm__ __volatile__("sti\n\thlt" ::: "memory");
    fascon_plat_irq_restore(d);
}

static void bsp_check_canary(int t) {
    if (t >= 0 && bsp_tasks[bsp_core()][t].stack != 0) {
        uint64_t c;
        __builtin_memcpy(&c, bsp_tasks[bsp_core()][t].stack, sizeof c);
        if (c != FASCON_STACK_CANARY) fascon_plat_kernel_panic(FASCON_PANIC_STACK, "task stack overflow (the canary at the bottom of the stack was overwritten)");
    }
}

/* ───── 4 KiB pages and per-task address spaces (fascon_plat_vm_*) ─────
 * as in the virtual BIOS: a PML4 and a PDPT per task (copying the kernel entries), the PD and PTs of the user range from
 * the page-table pool. With up to 64 cores every address space still needs its own 12-bit PCID, so a core has
 * BSP_ASID_SLOTS user-task slots (63 with 64 cores) */
#ifndef BSP_PT_PAGES
#define BSP_PT_PAGES 1024u
#endif
#define BSP_ASID_SLOTS_RAW (4095u / BSP_NCORE)
#define BSP_ASID_SLOTS (BSP_ASID_SLOTS_RAW < FASCON2_TASK_MAX ? BSP_ASID_SLOTS_RAW : FASCON2_TASK_MAX)
#define BSP_SPACES (BSP_NCORE * BSP_ASID_SLOTS + 1u)
_Static_assert(BSP_SPACES <= 4096u, "every address space needs its own 12-bit PCID");
static uint64_t bsp_pt_pool[BSP_PT_PAGES][512] __attribute__((aligned(4096)));
static uint32_t bsp_pt_used[(BSP_PT_PAGES + 31u) / 32u];
static volatile uint32_t bsp_pt_lock;
static uint32_t bsp_pt_peak, bsp_pt_now;
typedef struct {
    uint64_t *pml4, *pdpt;
    uint64_t cpus;
    uint32_t pages;
} BspSpace;
static BspSpace bsp_spaces[BSP_SPACES];
static uint32_t bsp_cur_asid[FASCON2_MAX_CPUS];
static uint8_t bsp_stale[FASCON2_MAX_CPUS][BSP_SPACES];
static uint64_t bsp_vm_maps, bsp_vm_flush_local, bsp_vm_flush_ipi, bsp_vm_flush_served, bsp_vm_drops;

static uint64_t *bsp_pt_alloc(void) {
    const uint64_t im = fascon_plat_irq_save();
    f20_bitlock(&bsp_pt_lock);
    uint64_t *p = 0;
    for (uint32_t w = 0; w < (BSP_PT_PAGES + 31u) / 32u && !p; w++) {
        const uint32_t free = ~bsp_pt_used[w];
        if (free == 0u) continue;
        const uint32_t b = (uint32_t)__builtin_ctz(free);
        const uint32_t i = w * 32u + b;
        if (i >= BSP_PT_PAGES) break;
        bsp_pt_used[w] |= 1u << b;
        p = bsp_pt_pool[i];
        if (++bsp_pt_now > bsp_pt_peak) bsp_pt_peak = bsp_pt_now;
    }
    f20_bitunlock(&bsp_pt_lock);
    fascon_plat_irq_restore(im);
    if (!p) fascon_plat_kernel_panic(FASCON_PANIC_OOM, "vm: the page-table pool is exhausted (BSP_PT_PAGES)");
    for (uint32_t k = 0; k < 512u; k++) p[k] = 0;
    return p;
}
static void bsp_pt_free(uint64_t *p) {
    const uint32_t i = (uint32_t)((p - &bsp_pt_pool[0][0]) / 512);
    const uint64_t im = fascon_plat_irq_save();
    f20_bitlock(&bsp_pt_lock);
    bsp_pt_used[i / 32u] &= ~(1u << (i % 32u));
    bsp_pt_now--;
    f20_bitunlock(&bsp_pt_lock);
    fascon_plat_irq_restore(im);
}
static int bsp_pt_owned(uint64_t e) {
    const uint64_t a = e & PG_ADDR;
    return (e & PG_P) && !(e & PG_PS) && a >= (uint64_t)(uintptr_t)bsp_pt_pool && a < (uint64_t)(uintptr_t)bsp_pt_pool + sizeof bsp_pt_pool;
}
static inline uint64_t *bsp_pt_of(uint64_t e) { return (uint64_t *)(uintptr_t)(e & PG_ADDR); }

static void bsp_tlb_local(uint32_t asid, uint64_t va) {
    const uint32_t me = bsp_core();
    if (asid == bsp_cur_asid[me]) {
        if (va == UINT64_MAX) {
            const uint64_t pml4 = asid ? (uint64_t)(uintptr_t)bsp_spaces[asid].pml4 : (uint64_t)(uintptr_t)bsp_kpml4;
            bsp_set_cr3(pml4 | (bsp_pcid_on ? asid : 0u));
        } else {
            __asm__ __volatile__("invlpg (%0)" : : "r"(va) : "memory");
        }
    } else if (bsp_pcid_on) {
        if (bsp_has_invpcid) {
            struct {
                uint64_t pcid, addr;
            } d = {asid, va == UINT64_MAX ? 0u : va};
            const uint64_t type = va == UINT64_MAX ? 1u : 0u;
            __asm__ __volatile__("invpcid %0, %1" : : "m"(d), "r"(type) : "memory");
        } else if (asid < BSP_SPACES) {
            bsp_stale[me][asid] = 1u;
        }
    }
}

bool fascon_plat_vm_space(uint32_t asid) {
    if (asid == 0u || asid >= BSP_SPACES) return false;
    if (bsp_spaces[asid].pml4) fascon_plat_vm_drop(asid);
    uint64_t *pml4 = bsp_pt_alloc(), *pdpt = bsp_pt_alloc();
    for (uint32_t k = 0; k < 512u; k++) pdpt[k] = bsp_kpdpt[k];
    for (uint32_t k = 1; k < 512u; k++) pml4[k] = bsp_kpml4[k];
    pml4[0] = (uint64_t)(uintptr_t)pdpt | PG_P | PG_RW | PG_US;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    bsp_spaces[asid].pdpt = pdpt;
    bsp_spaces[asid].pml4 = pml4;
    bsp_spaces[asid].cpus = 0u;
    bsp_spaces[asid].pages = 0u;
    return true;
}

bool fascon_plat_vm_map(uint32_t asid, uint64_t va, uint64_t pa, uint32_t flags) {
    if (asid == 0u || asid >= BSP_SPACES || !bsp_spaces[asid].pml4 || ((va | pa) & 0xFFFu) != 0u || (va >> 39) != 0u) return false;
    uint64_t *e1 = &bsp_spaces[asid].pdpt[(va >> 30) & 511u];
    if (*e1 != 0u && !bsp_pt_owned(*e1)) return false;
    if (*e1 == 0u) *e1 = (uint64_t)(uintptr_t)bsp_pt_alloc() | PG_P | PG_RW | PG_US;
    uint64_t *e2 = &bsp_pt_of(*e1)[(va >> 21) & 511u];
    if (*e2 == 0u) *e2 = (uint64_t)(uintptr_t)bsp_pt_alloc() | PG_P | PG_RW | PG_US;
    uint64_t *pte = &bsp_pt_of(*e2)[(va >> 12) & 511u];
    uint64_t e = pa | PG_P;
    if (flags & F20_VM_WRITE) e |= PG_RW;
    if (flags & F20_VM_USER) e |= PG_US;
    if (!(flags & F20_VM_EXEC) && bsp_has_nx) e |= PG_NX;
    const uint64_t old = *pte;
    *pte = e;
    if (!(old & PG_P)) {
        bsp_spaces[asid].pages++;
    } else if (old != e) {
        fascon_plat_vm_flush(asid, va, bsp_spaces[asid].cpus);
    }
    __atomic_fetch_add(&bsp_vm_maps, 1u, __ATOMIC_RELAXED);
    return true;
}

/* ───── TLB shootdown (IPI vector 0xF0): a mailbox per core, one sender at a time ───── */
static struct {
    volatile uint64_t va;
    volatile uint32_t asid, req, ack;
    uint8_t pad_[128 - 20];
} bsp_vm_mbox[BSP_NCORE] __attribute__((aligned(128)));
static FASCON_MAYBE_UNUSED volatile uint32_t bsp_vm_lock;
static void bsp_vm_serve(uint32_t me) {
    const uint32_t r = __atomic_load_n(&bsp_vm_mbox[me].req, __ATOMIC_ACQUIRE);
    if (r != bsp_vm_mbox[me].ack) {
        bsp_tlb_local(bsp_vm_mbox[me].asid, bsp_vm_mbox[me].va);
        __atomic_fetch_add(&bsp_vm_flush_served, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&bsp_vm_mbox[me].ack, r, __ATOMIC_RELEASE);
    }
}

void fascon_plat_vm_flush(uint32_t asid, uint64_t va, uint64_t cpu_mask) {
    const uint64_t im = fascon_plat_irq_save();
    const uint32_t me = bsp_core();
    if (va != UINT64_MAX) va &= ~0xFFFull;
    if (cpu_mask & (1ull << me)) {
        bsp_tlb_local(asid, va);
        __atomic_fetch_add(&bsp_vm_flush_local, 1u, __ATOMIC_RELAXED);
    }
#if defined(FASCON2_SMP)
    const uint64_t live = bsp_cpu_count >= 64u ? ~0ull : ((1ull << bsp_cpu_count) - 1u);
    const uint64_t others = cpu_mask & ~(1ull << me) & live;
    if (others != 0u) {
        while (__atomic_exchange_n(&bsp_vm_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
            bsp_vm_serve(me);
            FASCON_CPU_RELAX();
        }
        uint32_t want[BSP_NCORE];
        for (uint32_t c = 0; c < BSP_NCORE; c++) {
            want[c] = 0u;
            if (!(others & (1ull << c))) continue;
            bsp_vm_mbox[c].asid = asid;
            bsp_vm_mbox[c].va = va;
            want[c] = __atomic_add_fetch(&bsp_vm_mbox[c].req, 1u, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&bsp_vm_flush_ipi, 1u, __ATOMIC_RELAXED);
            lapic_send(bsp_apic_id[c], VEC_TLB | (1u << 14));
        }
        for (uint32_t c = 0; c < BSP_NCORE; c++) {
            if (!(others & (1ull << c))) continue;
            uint64_t spins = 0;
            while ((int32_t)(__atomic_load_n(&bsp_vm_mbox[c].ack, __ATOMIC_ACQUIRE) - want[c]) < 0) {
                bsp_vm_serve(me);
                FASCON_CPU_RELAX();
                if (++spins == 400000000ull) fascon_plat_kernel_panic(FASCON_PANIC_SMP, "vm: TLB shootdown: a core did not answer IPI 0xf0");
            }
        }
        __atomic_store_n(&bsp_vm_lock, 0u, __ATOMIC_RELEASE);
    }
#else
    (void)cpu_mask;
#endif
    fascon_plat_irq_restore(im);
}

void fascon_plat_vm_switch(uint32_t asid) {
    const uint64_t im = fascon_plat_irq_save();
    const uint32_t me = bsp_core();
    uint64_t cr3 = (uint64_t)(uintptr_t)bsp_kpml4;
    if (asid != 0u && asid < BSP_SPACES && bsp_spaces[asid].pml4) {
        cr3 = (uint64_t)(uintptr_t)bsp_spaces[asid].pml4;
        __atomic_fetch_or(&bsp_spaces[asid].cpus, 1ull << me, __ATOMIC_RELAXED);
    } else {
        asid = 0u;
    }
    if (asid != bsp_cur_asid[me] || (bsp_pcid_on && bsp_stale[me][asid])) {
        if (bsp_pcid_on) {
            cr3 |= asid;
            if (bsp_stale[me][asid]) {
                bsp_stale[me][asid] = 0u;
            } else {
                cr3 |= CR3_NOFLUSH;
            }
        }
        bsp_cur_asid[me] = asid;
        bsp_set_cr3(cr3);
    }
    fascon_plat_irq_restore(im);
}

uint64_t fascon_plat_vm_unmap(uint32_t asid, uint64_t va) {
    if (asid == 0u || asid >= BSP_SPACES || !bsp_spaces[asid].pml4) return 0u;
    const uint64_t e1 = bsp_spaces[asid].pdpt[(va >> 30) & 511u];
    if (!bsp_pt_owned(e1)) return 0u;
    const uint64_t e2 = bsp_pt_of(e1)[(va >> 21) & 511u];
    if (!bsp_pt_owned(e2)) return 0u;
    uint64_t *e = &bsp_pt_of(e2)[(va >> 12) & 511u];
    if (!(*e & PG_P)) return 0u;
    const uint64_t pa = *e & PG_ADDR;
    *e = 0u;
    bsp_spaces[asid].pages--;
    fascon_plat_vm_flush(asid, va & ~0xFFFull, bsp_spaces[asid].cpus);
    return pa;
}

void fascon_plat_vm_drop(uint32_t asid) {
    if (asid == 0u || asid >= BSP_SPACES || !bsp_spaces[asid].pml4) return;
    const uint64_t im = fascon_plat_irq_save();
    if (bsp_cur_asid[bsp_core()] == asid) fascon_plat_vm_switch(0u);
    uint64_t *pml4 = bsp_spaces[asid].pml4, *pdpt = bsp_spaces[asid].pdpt;
    bsp_spaces[asid].pml4 = 0;
    bsp_spaces[asid].pdpt = 0;
    fascon_plat_vm_flush(asid, UINT64_MAX, bsp_spaces[asid].cpus);
    for (uint32_t i = 0; i < 512u; i++) {
        if (!bsp_pt_owned(pdpt[i])) continue;
        uint64_t *pd = bsp_pt_of(pdpt[i]);
        for (uint32_t j = 0; j < 512u; j++)
            if (bsp_pt_owned(pd[j])) bsp_pt_free(bsp_pt_of(pd[j]));
        bsp_pt_free(pd);
    }
    bsp_pt_free(pdpt);
    bsp_pt_free(pml4);
    bsp_spaces[asid].cpus = 0u;
    bsp_spaces[asid].pages = 0u;
    bsp_vm_drops++;
    fascon_plat_irq_restore(im);
}

/* ───── user space (ring 3) ───── */
static uint8_t *bsp_umem = 0;
static uint64_t bsp_usize = 0, bsp_uva = 0;
static uint32_t bsp_uslots = 0;
static const FasconSyscallFn *bsp_syscalls = 0;
static uint32_t bsp_syscall_count = 0;
static void (*bsp_trap)(uint64_t, uint64_t, uint64_t) = 0;

void fascon_plat_syscall_register(const FasconSyscallFn *table, uint32_t count) {
    bsp_syscalls = table;
    bsp_syscall_count = count;
}

void fascon_plat_trap_register(void (*handler)(uint64_t, uint64_t, uint64_t)) { bsp_trap = handler; }

static inline uint32_t bsp_asid_of(uint32_t core, uint32_t slot) { return 1u + core * BSP_ASID_SLOTS + slot; }
static inline uint8_t *bsp_umem_of(uint32_t core, uint32_t slot) { return bsp_umem + ((uint64_t)core * bsp_uslots + slot) * bsp_usize; }

void fascon_plat_user_register(uint8_t *mem, uint64_t size, uint64_t va, uint32_t slots) {
    if (((uint64_t)(uintptr_t)mem & 0xFFFull) != 0 || size == 0 || (size & 0xFFFull) != 0 || (va & 0xFFFull) != 0 || (va >> 30) < 4u || (va >> 39) != 0u || (va >> 30) != ((va + size - 1u) >> 30))
        fascon_plat_kernel_panic(FASCON_PANIC_TASK, "user_mem: bad placement (x86_64: 4 KiB aligned, from 4 GiB up to 512 GiB, inside one 1 GiB slot)");
    bsp_umem = mem;
    bsp_usize = size;
    bsp_uva = va;
    bsp_uslots = slots;
    puts_raw("[bsp] user_mem: ");
    put_dec(slots);
    puts_raw(" slot(s) x ");
    put_dec(size >> 10);
    puts_raw(" KiB");
#if defined(FASCON2_SMP)
    puts_raw(" per core");
#endif
    puts_raw(" at ");
    put_hex(va);
    puts_raw(", ring 3, 4 KiB pages on demand, one address space per task (");
    puts_raw(bsp_pcid_on ? "CR3 with a 12-bit PCID" : "CR3 without PCID");
    puts_raw(")\n");
}

static int bsp_user_range(uint64_t addr, uint64_t len) {
    const BspTask *t = bsp_cur_task();
    if (!t || !t->user || bsp_umem == 0) return 0;
    return addr >= bsp_uva && len <= bsp_usize && addr - bsp_uva <= bsp_usize - len;
}

bool fascon_plat_user_window(uint64_t addr, uint64_t len, f20_slice_t *out) {
    if (!bsp_user_range(addr, len)) return false;
    out->p = bsp_umem_of(bsp_core(), (uint32_t)bsp_sched()->cur) + (addr - bsp_uva);
    out->n = len;
    return true;
}

static int bsp_demand_map(uint64_t cr2, uint64_t err) {
    if (err & 1u) return 0;
    BspTask *t = bsp_cur_task();
    if (!t || !t->user || bsp_umem == 0 || cr2 < bsp_uva || cr2 - bsp_uva >= bsp_usize) return 0;
    const uint64_t va = cr2 & ~0xFFFull;
    const uint64_t pa = (uint64_t)(uintptr_t)bsp_umem_of(bsp_core(), (uint32_t)bsp_sched()->cur) + (va - bsp_uva);
    if (!fascon_plat_vm_map(t->asid, va, pa, F20_VM_READ | F20_VM_WRITE | F20_VM_EXEC | F20_VM_USER)) return 0;
    bsp_sched()->faults++;
    return 1;
}

static inline uint32_t bsp_get_user8(uint64_t ua, uint8_t *out) {
    uint8_t v = 0;
    uint32_t err = 0;
    __asm__ __volatile__("1: movb (%2), %0\n"
                         "2:\n"
                         ".pushsection __ex_table, \"a\"\n.balign 8\n.quad 1b, 3f\n.popsection\n"
                         ".pushsection .text.fixup, \"ax\"\n3: movl $1, %1\n jmp 2b\n.popsection\n"
                         : "+q"(v), "+r"(err)
                         : "r"(ua)
                         : "memory");
    *out = v;
    return err;
}
static inline uint32_t bsp_put_user8(uint64_t ua, uint8_t v) {
    uint32_t err = 0;
    __asm__ __volatile__("1: movb %1, (%2)\n"
                         "2:\n"
                         ".pushsection __ex_table, \"a\"\n.balign 8\n.quad 1b, 3f\n.popsection\n"
                         ".pushsection .text.fixup, \"ax\"\n3: movl $1, %0\n jmp 2b\n.popsection\n"
                         : "+r"(err)
                         : "q"(v), "r"(ua)
                         : "memory");
    return err;
}
static inline void bsp_stac(void) {
    if (bsp_smap_on) __asm__ __volatile__("stac" ::: "memory");
}
static inline void bsp_clac(void) {
    if (bsp_smap_on) __asm__ __volatile__("clac" ::: "memory");
}
uint64_t fascon_plat_copy_from_user(void *dst, uint64_t uaddr, uint64_t n) {
    if (!bsp_user_range(uaddr, n)) return n;
    bsp_stac();
    for (uint64_t i = 0; i < n; i++) {
        if (bsp_get_user8(uaddr + i, (uint8_t *)dst + i)) {
            bsp_clac();
            return n - i;
        }
    }
    bsp_clac();
    return 0u;
}
uint64_t fascon_plat_copy_to_user(uint64_t uaddr, const void *src, uint64_t n) {
    if (!bsp_user_range(uaddr, n)) return n;
    bsp_stac();
    for (uint64_t i = 0; i < n; i++) {
        if (bsp_put_user8(uaddr + i, ((const uint8_t *)src)[i])) {
            bsp_clac();
            return n - i;
        }
    }
    bsp_clac();
    return 0u;
}

typedef struct {
    uint64_t insn, fixup;
} bsp_ex_t;
extern const bsp_ex_t __start___ex_table[] __attribute__((weak));
extern const bsp_ex_t __stop___ex_table[] __attribute__((weak));
static uint64_t bsp_find_fixup(uint64_t pc) {
    for (const bsp_ex_t *e = __start___ex_table; e && e < __stop___ex_table; e++)
        if (e->insn == pc) return e->fixup;
    return 0;
}

#if defined(FASCON2_GC)
void *fascon_gc_top_get(void);
void fascon_gc_top_set(void *p);
uint32_t fascon_plat_gc_task_tops(void **out, uint32_t max) {
    uint32_t n = 0;
    for (uint32_t c = 0; c < BSP_NCORE; c++) {
        const int cur = fascon_cpu_sched(c)->cur;
        for (int i = 0; i < (int)FASCON2_TASK_MAX && n < max; i++)
            if (bsp_tasks[c][i].alive && !(c == bsp_core() && i == cur) && bsp_tasks[c][i].gc_top != 0) out[n++] = bsp_tasks[c][i].gc_top;
    }
    return n;
}
#endif

static BspFrame *bsp_switch(int to, BspFrame *frame, int save) {
    const uint32_t c = bsp_core();
    f20_sched_t *S = fascon_cpu_sched(c);
    const int from = S->cur;
    bsp_check_canary(from);
    if (from >= 0 && save) {
        BspTask *f = &bsp_tasks[c][from];
        f->sp = frame;
        f->f_top = fascon__frame.top;
        f->f_end = fascon__frame.end;
        f->f_base = fascon__frame.base;
#if defined(FASCON2_GC)
        f->gc_top = fascon_gc_top_get();
#endif
    }
    BspTask *t = &bsp_tasks[c][to];
    S->cur = to;
    S->switches++;
    if (t->user) {
        fascon_plat_vm_switch(t->asid);
        bsp_tss[c].rsp0 = (uint64_t)(uintptr_t)(t->ktop - 16);
    }
    fascon__frame.top = t->f_top;
    fascon__frame.end = t->f_end;
    fascon__frame.base = t->f_base;
#if defined(FASCON2_GC)
    fascon_gc_top_set(t->gc_top);
#if defined(FASCON2_SMP)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&fascon__gc_req, __ATOMIC_ACQUIRE) & 1u) f20_gc_park();
#endif
#endif
    return t->sp;
}

static FASCON_MAYBE_UNUSED void bsp_wake_core0(void) {
#if defined(FASCON2_SMP)
    if (bsp_core() != 0u) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        lapic_send(bsp_apic_id[0], VEC_WAKE | (1u << 14));
    }
#endif
}

/* interrupts (LAPIC timer, I/O APIC, MSI, IPIs); returns the frame to restore */
static BspFrame *bsp_irq(BspFrame *frame, uint32_t v) {
    const uint32_t me = bsp_core();
    if (v == VEC_TLB) {
        bsp_vm_serve(me);
        lapic_eoi();
        return frame;
    }
    if (v == VEC_WAKE) {
        lapic_eoi();
        return frame;
    }
    if (v >= 0x20u && v < 0x30u) return frame; /* 8259 spurious (masked; no EOI) */
    f20_sched_t *S = bsp_sched();
    uint32_t intid;
    if (v == VEC_TIMER) {
        intid = bsp_timer_intid;
        S->ticks++;
    } else if (v >= VEC_GSI0 && v < VEC_GSI0 + GSI_COUNT) {
        intid = bsp_gsi_irq[v - VEC_GSI0];
        if (intid == 0u) intid = 32u + (v - VEC_GSI0);
    } else if (v >= VEC_MSI0 && v < VEC_MSI0 + MSI_COUNT) {
        intid = 64u + (v - VEC_MSI0);
    } else {
        lapic_eoi();
        return frame; /* a stray vector: acknowledged and dropped */
    }
    if (intid < 128u) __atomic_fetch_add(&bsp_irq_counts[intid], 1u, __ATOMIC_RELAXED);
    void (*h)(void) = 0;
    for (uint32_t i = 0; i < bsp_irq_count; i++) {
        if (bsp_irqs[i].intid == intid) h = bsp_irqs[i].handler;
    }
    if (h == 0) {
        lapic_eoi();
        return frame; /* a device interrupt the program does not handle */
    }
    S->in_irq = 1;
    h();
    S->in_irq = 0;
    lapic_eoi();
    if (S->pending >= 0) {
        const int to = S->pending;
        S->pending = -1;
        if (S->cur >= 0 && to != S->cur && bsp_tasks[me][to].alive) frame = bsp_switch(to, frame, 1);
    }
    return frame;
}
uint64_t chrox_irq_count(uint32_t irq) { return irq < 128u ? __atomic_load_n(&bsp_irq_counts[irq], __ATOMIC_RELAXED) : 0u; }

#define BSP_IDLE (-2)
static uint8_t bsp_idle_stack[BSP_NCORE][16384] __attribute__((aligned(64)));
static void bsp_idle_loop(void);
static BspFrame *bsp_kframe(uint8_t *top, uint64_t rip) {
    BspFrame *f = (BspFrame *)(void *)(top - 16 - sizeof(BspFrame));
    __builtin_memset(f, 0, sizeof *f);
    uint8_t *xs = (uint8_t *)(((uintptr_t)f - bsp_xsave_bytes) & ~(uintptr_t)63u);
    bsp_xs_init(xs);
    f->xsave = (uint64_t)(uintptr_t)xs;
    f->rip = rip;
    f->cs = SEL_KCODE;
    f->ss = SEL_KDATA;
    f->rflags = 0x202u;
    f->rsp = (uint64_t)(uintptr_t)(top - 24);
    return f;
}
static BspFrame *bsp_idle_frame(uint32_t c) { return bsp_kframe(bsp_idle_stack[c] + sizeof bsp_idle_stack[c], (uint64_t)(uintptr_t)bsp_idle_loop); }

static BspFrame *bsp_svc(BspFrame *frame) {
    f20_sched_t *S = bsp_sched();
    const int to = S->svc_to;
    S->svc_to = -1;
    if (to == BSP_IDLE) {
        S->cur = -1;
        fascon_plat_vm_switch(0u);
        return bsp_idle_frame(bsp_core());
    }
    if (to < 0 || !bsp_tasks[bsp_core()][to].alive) return frame;
    return bsp_switch(to, frame, S->svc_save);
}

static void bsp_task_trampoline(void) {
    BspTask *t = bsp_cur_task();
    t->entry(t->arg);
    t->on_exit();
    for (;;) {
    }
}

bool fascon_plat_task_create(uint32_t slot, f20_id_t id, void (*entry)(uint64_t), uint64_t arg, void *stack, size_t stack_size, void (*on_exit)(void)) {
    if (slot >= FASCON2_TASK_MAX || stack_size < 8192u) return false;
    const uint32_t c = bsp_core();
    BspTask *t = &bsp_tasks[c][slot];
    const size_t fr = (stack_size / 4u) & ~(size_t)15u;
    uint8_t *base = (uint8_t *)stack;
    const uint64_t canary = FASCON_STACK_CANARY;
    __builtin_memcpy(base, &canary, sizeof canary);
    uint8_t *top = (uint8_t *)(((uintptr_t)base + stack_size) & ~(uintptr_t)63u);
    const uint64_t tp = bsp_tp[c];
    __builtin_memcpy(top - 16, &tp, sizeof tp);
    t->sp = bsp_kframe(top, (uint64_t)(uintptr_t)bsp_task_trampoline);
    t->ktop = top;
    t->id = id;
    if (!t->alive) bsp_sched()->live++;
    t->alive = 1;
    t->entry = entry;
    t->arg = arg;
    t->on_exit = on_exit;
    t->stack = base;
    t->f_base = base + 16;
    t->f_top = t->f_base;
#if defined(FASCON2_GC)
    t->gc_top = 0;
#endif
    t->f_end = base + fr;
    t->user = 0;
    t->asid = 0;
    return true;
}

bool fascon_plat_task_create_user(uint32_t slot, f20_id_t id, uint64_t entry, uint64_t sp, void *stack, size_t stack_size, void (*on_exit)(void)) {
    if (bsp_umem == 0 || slot >= bsp_uslots || slot >= BSP_ASID_SLOTS) return false;
    if (!fascon_plat_task_create(slot, id, 0, 0, stack, stack_size, on_exit)) return false;
    const uint32_t c = bsp_core();
    BspTask *t = &bsp_tasks[c][slot];
    __builtin_memset(bsp_umem_of(c, slot), 0, (size_t)bsp_usize);
    t->asid = bsp_asid_of(c, slot);
    if (!fascon_plat_vm_space(t->asid)) return false;
    t->sp->rip = entry;
    t->sp->cs = SEL_UCODE;
    t->sp->ss = SEL_UDATA;
    t->sp->rsp = sp & ~15ull;
    t->sp->rflags = 0x202u;
    t->user = 1;
    return true;
}

static uint64_t bsp_syndrome(uint64_t vec, uint64_t err) {
    const uint64_t il = 1ull << 25;
    switch (vec) {
    case 6u:
        return il;
    case 14u: {
        const uint64_t ec = (err & 0x10u) ? 0x20u : 0x24u;
        const uint64_t wnr = (ec == 0x24u && (err & 2u)) ? (1u << 6) : 0u;
        return (ec << 26) | il | wnr | ((err & 1u) ? 0x0Fu : 0x07u);
    }
    case 17u:
        return (0x24ull << 26) | il | 0x21u;
    case 3u:
        return (0x3Cull << 26) | il;
    case 1u:
        return (0x32ull << 26) | il;
    case 0u:
    case 16u:
    case 19u:
        return (0x2Cull << 26) | il;
    default:
        return il | (vec & 0xFFu);
    }
}

static BspFrame *bsp_user_syscall(BspFrame *f) {
    const uint64_t nr = f->rax;
    int64_t r = -38; /* ENOSYS */
    if (nr < bsp_syscall_count && bsp_syscalls[nr] != 0) {
        const uint64_t a[8] = {f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9, f->r12, f->r13};
        __asm__ __volatile__("sti" ::: "memory");
        r = bsp_syscalls[nr](a);
        __asm__ __volatile__("cli" ::: "memory");
    }
    f->rax = (uint64_t)r;
    return f;
}

static const char *const exc_names[32] = {
    "#DE divide error", "#DB debug", "NMI", "#BP breakpoint", "#OF overflow", "#BR bound", "#UD invalid opcode", "#NM no FPU",
    "#DF double fault", "coprocessor", "#TS invalid TSS", "#NP segment not present", "#SS stack fault", "#GP general protection",
    "#PF page fault", "reserved", "#MF x87 error", "#AC alignment check", "#MC machine check", "#XM SIMD error", "#VE virtualization",
    "#CP control protection", "reserved", "reserved", "reserved", "reserved", "reserved", "reserved", "#HV", "#VC", "#SX", "reserved",
};

static FASCON_NORETURN void bsp_fatal(const BspFrame *f, uint64_t cr2) {
    puts_raw("\nCPU EXCEPTION ");
    put_dec(f->vector);
    puts_raw(" (");
    puts_raw(exc_names[f->vector & 31u]);
    puts_raw(") err=");
    put_hex(f->error);
    puts_raw(" rip=");
    put_hex(f->rip);
    puts_raw(" cr2=");
    put_hex(cr2);
    puts_raw(" rsp=");
    put_hex(f->rsp);
#if defined(FASCON2_SMP)
    puts_raw(" core=");
    put_dec(bsp_core());
#endif
    puts_raw("\n");
    fascon_plat_kernel_panic(0x0071u, "CPU exception in the kernel");
}

static BspFrame *bsp_user_fault(BspFrame *f) {
    uint64_t far = 0;
    if (f->vector == VEC_PF) {
        far = bsp_cr2();
        if (bsp_demand_map(far, f->error)) return f;
    }
    const uint64_t esr = bsp_syndrome(f->vector, f->error), pc = f->rip;
    if (bsp_trap != 0) {
        __asm__ __volatile__("sti" ::: "memory");
        bsp_trap(esr, far, pc);
        __asm__ __volatile__("cli" ::: "memory");
    } else {
        puts_raw("\n[bsp] user fault vector=");
        put_dec(f->vector);
        puts_raw(" err=");
        put_hex(f->error);
        puts_raw(" rip=");
        put_hex(pc);
        puts_raw(" cr2=");
        put_hex(far);
        puts_raw("\n");
    }
    bsp_cur_task()->on_exit();
    fascon_plat_task_exit();
}

static BspFrame *bsp_kernel_fault(BspFrame *f) {
    const uint64_t cr2 = f->vector == VEC_PF ? bsp_cr2() : 0u;
    if (f->vector == VEC_PF) {
        const uint64_t fx = bsp_find_fixup(f->rip);
        if (fx && bsp_demand_map(cr2, f->error)) return f;
        if (fx) {
            f->rip = fx;
            return f;
        }
    }
    bsp_fatal(f, cr2);
}

BspFrame *bsp_x86_trap(BspFrame *f);
BspFrame *bsp_x86_trap(BspFrame *f) {
    if (bsp_smap_on) __asm__ __volatile__("clac" ::: "memory");
    const uint32_t v = (uint32_t)f->vector;
    const int from_user = (f->cs & 3u) != 0u;
    if (v == VEC_NMI) {
#if defined(FASCON2_SMP)
        if (bsp_panic_sent) bsp_panic_stop();
#endif
        return f;
    }
    if (v < 32u) return from_user ? bsp_user_fault(f) : bsp_kernel_fault(f);
    if (v == VEC_SYSCALL) {
        if (from_user) return bsp_user_syscall(f);
        bsp_fatal(f, 0u);
    }
    if (v == VEC_SVC) return bsp_svc(f);
    if (v == VEC_SPURIOUS) return f;
    return bsp_irq(f, v);
}

f20_id_t fascon_plat_task_current(void) {
    const BspTask *t = bsp_cur_task();
    return t ? t->id : 0u;
}

static inline void bsp_int81(void) { __asm__ __volatile__("int $0x81" ::: "memory"); }

void fascon_plat_task_yield(uint32_t slot, f20_id_t id) {
    f20_sched_t *S = bsp_sched();
    if (S->in_irq) fascon_plat_kernel_panic(FASCON_PANIC_TASK, "yield_to inside an interrupt handler");
    BspTask *t = &bsp_tasks[bsp_core()][slot % FASCON2_TASK_MAX];
    if (S->cur < 0 || slot >= FASCON2_TASK_MAX || (int)slot == S->cur || !t->alive || t->id != id) return;
    const uint64_t d = fascon_plat_irq_save();
    S->svc_to = (int)slot;
    S->svc_save = 1;
    bsp_int81();
    fascon_plat_irq_restore(d);
}

void fascon_plat_task_resume(uint32_t slot, f20_id_t id) {
    const BspTask *t = &bsp_tasks[bsp_core()][slot % FASCON2_TASK_MAX];
    if (slot < FASCON2_TASK_MAX && t->alive && t->id == id) bsp_sched()->pending = (int)slot;
}

FASCON_NORETURN void fascon_plat_task_enter(uint32_t slot, f20_id_t id) {
    const BspTask *t = &bsp_tasks[bsp_core()][slot % FASCON2_TASK_MAX];
    if (slot >= FASCON2_TASK_MAX || !t->alive || t->id != id) fascon_plat_kernel_panic(FASCON_PANIC_TASK, "enter: the task does not exist");
    (void)fascon_plat_irq_save();
    f20_sched_t *S = bsp_sched();
    S->svc_to = (int)slot;
    S->svc_save = 0;
    bsp_int81();
    fascon_plat_kernel_panic(FASCON_PANIC_TASK, "enter returned");
}

FASCON_NORETURN void fascon_plat_task_exit(void) {
    (void)fascon_plat_irq_save();
    f20_sched_t *S = bsp_sched();
    const uint32_t c = bsp_core();
    if (S->cur >= 0) {
        bsp_check_canary(S->cur);
        BspTask *t = &bsp_tasks[c][S->cur];
        t->alive = 0;
        if (S->live) S->live--;
        if (t->user) fascon_plat_vm_drop(t->asid);
        for (uint32_t k = 1; k <= FASCON2_TASK_MAX; k++) {
            const uint32_t i = ((uint32_t)S->cur + k) % FASCON2_TASK_MAX;
            if (bsp_tasks[c][i].alive) {
                S->svc_to = (int)i;
                S->svc_save = 0;
                bsp_int81();
            }
        }
    }
#if defined(FASCON2_SMP)
    bsp_wake_core0();
    S->svc_to = BSP_IDLE;
    S->svc_save = 0;
    bsp_int81();
    fascon_plat_kernel_panic(FASCON_PANIC_TASK, "idle returned");
#else
    fascon_plat_exit(0);
#endif
}

/* ───────────── Multiboot2 boot information ───────────── */
ChroxMem chrox_mem[CHROX_MMAP_MAX];
uint32_t chrox_mem_count;
ChroxModule chrox_mods[CHROX_MOD_MAX];
uint32_t chrox_mod_count;
ChroxFb chrox_gop;
int chrox_have_fb;
char chrox_cmdline[512];
int chrox_boot_uefi;
uint64_t chrox_efi_st;
uint64_t chrox_rsdp_phys;
uint8_t chrox_rsdp_copy[40];
static char bsp_loader[64];

int chrox_cmdline_has(const char *key) {
    for (uint32_t i = 0; chrox_cmdline[i]; i++) {
        if (i > 0 && chrox_cmdline[i - 1] != ' ') continue;
        uint32_t k = 0;
        while (key[k] && chrox_cmdline[i + k] == key[k]) k++;
        if (key[k] == 0 && (chrox_cmdline[i + k] == 0 || chrox_cmdline[i + k] == ' ')) return 1;
    }
    return 0;
}

/* the number after key (e.g. "chrox.cores=" → 4), 0 when the key is missing */
uint32_t chrox_cmdline_num(const char *key) {
    for (uint32_t i = 0; chrox_cmdline[i]; i++) {
        if (i > 0 && chrox_cmdline[i - 1] != ' ') continue;
        uint32_t k = 0;
        while (key[k] && chrox_cmdline[i + k] == key[k]) k++;
        if (key[k]) continue;
        uint32_t v = 0;
        while (chrox_cmdline[i + k] >= '0' && chrox_cmdline[i + k] <= '9' && v < 100000u) v = v * 10u + (uint32_t)(chrox_cmdline[i + k++] - '0');
        return v;
    }
    return 0u;
}

static void bsp_strcpy(char *d, const char *s, uint32_t cap) {
    uint32_t i = 0;
    for (; i + 1u < cap && s[i]; i++) d[i] = s[i];
    d[i] = 0;
}

static void bsp_parse_mbi(uint32_t mbi) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)mbi;
    uint32_t total;
    __builtin_memcpy(&total, p, 4);
    bsp_mbi_lo = mbi;
    bsp_mbi_hi = (uint64_t)mbi + total;
    uint32_t off = 8u;
    while (off + 8u <= total) {
        uint32_t type, size;
        __builtin_memcpy(&type, p + off, 4);
        __builtin_memcpy(&size, p + off + 4u, 4);
        if (type == 0u || size < 8u) break;
        const uint8_t *t = p + off;
        switch (type) {
        case 1u:
            bsp_strcpy(chrox_cmdline, (const char *)(t + 8), sizeof chrox_cmdline);
            break;
        case 2u:
            bsp_strcpy(bsp_loader, (const char *)(t + 8), sizeof bsp_loader);
            break;
        case 3u:
            if (chrox_mod_count < CHROX_MOD_MAX) {
                uint32_t s, e;
                __builtin_memcpy(&s, t + 8, 4);
                __builtin_memcpy(&e, t + 12, 4);
                chrox_mods[chrox_mod_count].start = s;
                chrox_mods[chrox_mod_count].end = e;
                bsp_strcpy(chrox_mods[chrox_mod_count].name, (const char *)(t + 16), sizeof chrox_mods[0].name);
                chrox_mod_count++;
            }
            break;
        case 6u: {
            uint32_t esz;
            __builtin_memcpy(&esz, t + 8, 4);
            if (esz < 24u) break;
            for (uint32_t o = 16u; o + esz <= size && chrox_mem_count < CHROX_MMAP_MAX; o += esz) {
                ChroxMem *m = &chrox_mem[chrox_mem_count++];
                __builtin_memcpy(&m->base, t + o, 8);
                __builtin_memcpy(&m->len, t + o + 8u, 8);
                __builtin_memcpy(&m->type, t + o + 16u, 4);
            }
            break;
        }
        case 8u:
            __builtin_memcpy(&chrox_gop.addr, t + 8, 8);
            __builtin_memcpy(&chrox_gop.pitch, t + 16, 4);
            __builtin_memcpy(&chrox_gop.width, t + 20, 4);
            __builtin_memcpy(&chrox_gop.height, t + 24, 4);
            chrox_gop.bpp = t[28];
            chrox_gop.type = t[29];
            if (chrox_gop.type == 1u && size >= 38u) {
                chrox_gop.rpos = t[32];
                chrox_gop.rsize = t[33];
                chrox_gop.gpos = t[34];
                chrox_gop.gsize = t[35];
                chrox_gop.bpos = t[36];
                chrox_gop.bsize = t[37];
            }
            chrox_have_fb = chrox_gop.type == 1u && chrox_gop.bpp == 32u && chrox_gop.width >= 640u && chrox_gop.height >= 400u;
            break;
        case 12u:
            chrox_boot_uefi = 1;
            __builtin_memcpy(&chrox_efi_st, t + 8, 8); /* the EFI system table (boot services are gone; runtime services stay) */
            break;
        case 14u:
            if (chrox_rsdp_copy[0] == 0) __builtin_memcpy(chrox_rsdp_copy, t + 8, 20);
            break;
        case 15u:
            __builtin_memcpy(chrox_rsdp_copy, t + 8, size - 8u < 36u ? size - 8u : 36u);
            break;
        default:
            break;
        }
        off += (size + 7u) & ~7u;
    }
}

/* ───────────── per-core setup ─────────────
 * GDT, TSS, IDT → the kernel tables (CR3 = PCID 0) → PGE, PCIDE, SMEP, SMAP, OSXSAVE + XCR0, NXE, PAT → the LAPIC → TLS
 * (multi-core) → IST stacks */
#if defined(FASCON2_SMP)
extern char __percpu_start[], __percpu_end[], __tls_memsz[], __tls_align[], __smp_frame_start[], __smp_stack_top[];

static void bsp_tls_setup(uint32_t core) {
    const uint64_t memsz = (uint64_t)(uintptr_t)__tls_memsz;
    const uint64_t align = (uint64_t)(uintptr_t)__tls_align > 16u ? (uint64_t)(uintptr_t)__tls_align : 16u;
    const uint64_t stride = (uint64_t)(__percpu_end - __percpu_start) / FASCON2_MAX_CPUS;
    uint8_t *block = (uint8_t *)__percpu_start + core * stride;
    const uint64_t tls = (memsz + align - 1u) & ~(align - 1u);
    for (uint64_t i = 0; i < tls + 64u; i++) block[i] = 0;
    const uint64_t tp = (uint64_t)(uintptr_t)block + tls;
    __builtin_memcpy((void *)(uintptr_t)tp, &tp, sizeof tp);
    bsp_wrmsr(0xC0000100u, tp); /* IA32_FS_BASE */
    bsp_tp[core] = tp;
    bsp_core_tls = core;
}
#endif

static void bsp_cpu_setup(uint32_t core) {
    bsp_load_tables(core);
    bsp_pat_setup();
    bsp_set_cr3((uint64_t)(uintptr_t)bsp_kpml4);
    uint64_t cr4 = bsp_cr4();
    if (bsp_has_pge) cr4 |= 1ull << 7;
    if (bsp_pcid_on) cr4 |= 1ull << 17;
    if (bsp_has_smep) cr4 |= 1ull << 20;
    if (bsp_smap_on) cr4 |= 1ull << 21;
    bsp_set_cr4(cr4);
    bsp_xsave_setup(core == 0u);
    if (bsp_has_nx) bsp_wrmsr(0xC0000080u, bsp_rdmsr(0xC0000080u) | (1ull << 11)); /* EFER.NXE */
    bsp_cur_asid[core] = 0u;
    lapic_on(core);
    bsp_core_kind(core);
#if defined(FASCON2_SMP)
    bsp_tls_setup(core);
#endif
    for (uint32_t k = 0; k < 2u; k++) {
        uint8_t *top = bsp_ist[core][k] + sizeof bsp_ist[core][k];
        __builtin_memcpy(top - 16, &bsp_tp[core], sizeof bsp_tp[core]);
        bsp_tss[core].ist[k] = (uint64_t)(uintptr_t)(top - 16);
    }
    bsp_tss[core].rsp0 = (uint64_t)(uintptr_t)(bsp_ist[core][1] + sizeof bsp_ist[core][1] - 16);
}

/* ───────────── multi-core ─────────────
 * Core 0 copies the trampoline to a free page below 1 MiB, patches its absolute addresses, and starts every enabled
 * processor of the MADT with INIT -> 10 ms -> SIPI -> 200 us -> SIPI. Core numbers are given in start-up order, so they
 * stay contiguous even if a processor does not answer */
#if defined(FASCON2_SMP)
extern char ap_tramp_start[], ap_tramp_end[], ap_tramp_stack[], ap_tramp_entry[], ap_tramp_core[], ap_tramp_cr3[];
extern char ap_patch_pm32[], ap_patch_lm64[], ap_gdt_ptr[], ap_gdt[];
extern char boot_pml4[];
static struct {
    void (*fn)(uint64_t);
    uint64_t arg;
    uint32_t busy;
    uint32_t online;
    uint8_t pad_[128 - 24];
} bsp_cores[FASCON2_MAX_CPUS] __attribute__((aligned(128)));

static void bsp_core_memory(uint32_t core) {
    /* own heap: core 0 (the desktop) takes the first half, the other cores share the second half */
    const size_t total = (size_t)(__heap_end - __heap_start);
    if (core == 0) {
        fascon_heap_init(__heap_start, total / 2u);
        fascon_frame_init(__frame_start, (size_t)(__frame_end - __frame_start));
    } else {
        const size_t each = ((total / 2u) / (FASCON2_MAX_CPUS - 1u)) & ~(size_t)4095u;
        fascon_heap_init(__heap_start + total / 2u + (core - 1u) * each, each);
        fascon_frame_init(__smp_frame_start + (core - 1u) * 0x40000u, 0x40000u);
    }
}

void bsp_x86_ap_main(uint32_t core);
void bsp_x86_ap_main(uint32_t core) {
    bsp_cpu_setup(core);
    fascon_smp_core_init(core);
    bsp_core_memory(core);
    __asm__ __volatile__("sti" ::: "memory");
    __atomic_store_n(&bsp_cores[core].online, 1u, __ATOMIC_RELEASE);
    for (;;) {
        void (*fn)(uint64_t) = __atomic_load_n(&bsp_cores[core].fn, __ATOMIC_ACQUIRE);
        if (fn == 0) {
            fascon_smp_relax();
            continue;
        }
        fn(bsp_cores[core].arg);
        __atomic_store_n(&bsp_cores[core].fn, (void (*)(uint64_t))0, __ATOMIC_RELEASE);
        __atomic_store_n(&bsp_cores[core].busy, 0u, __ATOMIC_RELEASE);
        bsp_wake_core0();
    }
}

/* a usable 4 KiB page below 1 MiB that nothing else uses (0x8000 first, as in the virtual BIOS) */
static uint64_t bsp_tramp_page(void) {
    for (uint64_t cand = 0x8000u; cand < 0x9F000u; cand += 0x1000u) {
        int ok = 0;
        for (uint32_t i = 0; i < chrox_mem_count; i++)
            if (chrox_mem[i].type == 1u && chrox_mem[i].base <= cand && chrox_mem[i].base + chrox_mem[i].len >= cand + 0x1000u) ok = 1;
        for (uint32_t k = 0; k < chrox_mod_count; k++)
            if (cand < chrox_mods[k].end && cand + 0x1000u > chrox_mods[k].start) ok = 0;
        if (cand < bsp_mbi_hi && cand + 0x1000u > bsp_mbi_lo) ok = 0;
        if (ok) return cand;
    }
    return 0u;
}

static void bsp_smp_start(void) {
    uint32_t want = chrox_cpu_found ? chrox_cpu_found : 1u;
    /* chrox.cores=N (and chrox.safe=1, which means one core) limit the cores that are started */
    const uint32_t lim = chrox_cmdline_has("chrox.safe=1") ? 1u : chrox_cmdline_num("chrox.cores=");
    if (lim && lim < want) {
        want = lim;
        puts_raw("[bsp] SMP: limited by the command line to ");
        put_dec(want);
        puts_raw(" core(s)\n");
    }
    if (want <= 1u) {
        puts_raw("[bsp] SMP: 1 core (the MADT lists no other processor)\n");
        return;
    }
    const uint64_t P = bsp_tramp_page();
    if (P == 0u) {
        puts_raw("[bsp] SMP: no free page below 1 MiB for the trampoline; running on 1 core\n");
        return;
    }
    const uint64_t len = (uint64_t)(ap_tramp_end - ap_tramp_start);
    volatile uint8_t *tramp = (volatile uint8_t *)(uintptr_t)P;
    for (uint64_t i = 0; i < len; i++) tramp[i] = (uint8_t)ap_tramp_start[i];
#define TOFF(sym) ((uint64_t)((sym) - ap_tramp_start))
    *(volatile uint32_t *)(uintptr_t)(P + TOFF(ap_patch_pm32)) = (uint32_t)(P + TOFF(ap_patch_pm32) + 6u);
    *(volatile uint32_t *)(uintptr_t)(P + TOFF(ap_patch_lm64)) = (uint32_t)(P + TOFF(ap_patch_lm64) + 6u);
    *(volatile uint32_t *)(uintptr_t)(P + TOFF(ap_gdt_ptr) + 2u) = (uint32_t)(P + TOFF(ap_gdt));
    *(volatile uint32_t *)(uintptr_t)(P + TOFF(ap_tramp_cr3)) = (uint32_t)(uintptr_t)boot_pml4;
    volatile uint64_t *m_stack = (volatile uint64_t *)(uintptr_t)(P + TOFF(ap_tramp_stack));
    volatile uint64_t *m_entry = (volatile uint64_t *)(uintptr_t)(P + TOFF(ap_tramp_entry));
    volatile uint32_t *m_core = (volatile uint32_t *)(uintptr_t)(P + TOFF(ap_tramp_core));
#undef TOFF
    uint32_t next = 1u;
    for (uint32_t i = 1; i < want && next < FASCON2_MAX_CPUS; i++) {
        const uint32_t apic = chrox_cpus[i].apic_id;
        *m_stack = (uint64_t)(uintptr_t)(__smp_stack_top - (uint64_t)(next - 1u) * 0x10000u);
        *m_entry = (uint64_t)(uintptr_t)bsp_x86_ap_main;
        *m_core = next;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        lapic_send(apic, 0x4500u); /* INIT */
        bsp_delay_us(10000u);
        lapic_send(apic, 0x4600u | (uint32_t)(P >> 12)); /* SIPI */
        bsp_delay_us(200u);
        if (!__atomic_load_n(&bsp_cores[next].online, __ATOMIC_ACQUIRE)) lapic_send(apic, 0x4600u | (uint32_t)(P >> 12));
        const uint64_t f = fascon_plat_timer_freq(), t0 = fascon_plat_timer_now();
        while (!__atomic_load_n(&bsp_cores[next].online, __ATOMIC_ACQUIRE) && fascon_plat_timer_now() - t0 < f) FASCON_CPU_RELAX();
        if (!bsp_cores[next].online) {
            puts_raw("[bsp] SMP: APIC ");
            put_dec(apic);
            puts_raw(" did not start; skipped\n");
            continue;
        }
        next++;
        bsp_cpu_count = next;
        bsp_cpu_count_public = next;
    }
    puts_raw("[bsp] SMP: ");
    put_dec(bsp_cpu_count);
    puts_raw(" of ");
    put_dec(chrox_cpu_listed);
    puts_raw(" processor(s) online (ACPI MADT, ");
    puts_raw(bsp_x2apic ? "x2APIC" : "xAPIC");
    puts_raw(", INIT-SIPI-SIPI, trampoline at ");
    put_hex(P);
    puts_raw(")\n");
}

static void bsp_tlb_selftest(void) {
    if (bsp_cpu_count <= 1u) return;
    const uint64_t before = __atomic_load_n(&bsp_vm_flush_served, __ATOMIC_ACQUIRE);
    fascon_plat_vm_flush(0u, UINT64_MAX, bsp_cpu_count >= 64u ? ~0ull : ((1ull << bsp_cpu_count) - 1u));
    puts_raw("[bsp] TLB shootdown: IPI 0xf0 answered by ");
    put_dec(__atomic_load_n(&bsp_vm_flush_served, __ATOMIC_ACQUIRE) - before);
    puts_raw(" of ");
    put_dec(bsp_cpu_count - 1u);
    puts_raw(" other core(s) (self-test)\n");
}

uint32_t fascon_plat_cpu_count(void) { return bsp_cpu_count; }
uint32_t fascon_plat_cpu_id(void) { return bsp_core(); }

void fascon_plat_panic_broadcast(void) {
    if (bsp_cpu_count <= 1u || bsp_panic_sent) return;
    bsp_panic_sent = 1u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    lapic_send(0u, (3u << 18) | (1u << 14) | (4u << 8));
    for (uint64_t spin = 0; spin < 50000000ull && __atomic_load_n(&bsp_panic_acks, __ATOMIC_ACQUIRE) < bsp_cpu_count - 1u; spin++) FASCON_CPU_RELAX();
}

static int bsp_all_idle(void) {
    for (uint32_t c = 0; c < bsp_cpu_count; c++) {
        const f20_sched_t *q = fascon_cpu_sched(c);
        if (q->live != 0u) return 0;
        if (c != 0u && __atomic_load_n(&bsp_cores[c].busy, __ATOMIC_ACQUIRE) && q->switches == 0u) return 0;
    }
    return 1;
}

void fascon_plat_spawn_on(uint32_t core, void (*fn)(uint64_t), uint64_t arg) {
    uint32_t idle = 0u;
    if (core == 0u || core >= bsp_cpu_count) fascon_plat_kernel_panic(FASCON_PANIC_SMP, "spawn_on: no such core (cores 1 to cpu_count() - 1 can be started)");
    if (!__atomic_compare_exchange_n(&bsp_cores[core].busy, &idle, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) fascon_plat_kernel_panic(FASCON_PANIC_SMP, "spawn_on: the core is still running an earlier function");
    bsp_cores[core].arg = arg;
    __atomic_store_n(&bsp_cores[core].fn, fn, __ATOMIC_RELEASE);
}
static void bsp_idle_loop(void) {
    for (;;) {
        if (bsp_core() == 0u && bsp_all_idle()) fascon_plat_exit(0);
        __asm__ __volatile__("sti\n\thlt" ::: "memory");
    }
}
#else
static void bsp_idle_loop(void) {
    for (;;) __asm__ __volatile__("sti\n\thlt" ::: "memory");
}
uint32_t fascon_plat_cpu_count(void) { return 1u; }
uint32_t fascon_plat_cpu_id(void) { return 0u; }
void fascon_plat_spawn_on(uint32_t core, void (*fn)(uint64_t), uint64_t arg) {
    (void)core;
    (void)fn;
    (void)arg;
    fascon_plat_kernel_panic(FASCON_PANIC_SMP, "spawn_on: this program was built for one core");
}
#endif

/* ───────────── entry ───────────── */

static void report_arenas(void) {
    const uint64_t s = (uint64_t)(uintptr_t)__arena_start, e = (uint64_t)(uintptr_t)__arena_end;
    if (fascon2_arena_region_count == 0 || e <= s) return;
    puts_raw("[bsp] arenas: ");
    put_dec(fascon2_arena_region_count);
    puts_raw(fascon2_arena_region_count == 1 ? " table, " : " tables, ");
    put_hex(s);
    puts_raw("..");
    put_hex(e);
    puts_raw(" (");
    put_dec((e - s) >> 10);
    puts_raw(" KiB)\n");
}

static void report_cpu(void) {
    puts_raw("[bsp] CPU: ");
    puts_raw(chrox_cpu.brand[0] ? chrox_cpu.brand : chrox_cpu.vendor);
    puts_raw(" (family ");
    put_dec(chrox_cpu.family);
    puts_raw(" model ");
    put_dec(chrox_cpu.model);
    puts_raw(")\n[bsp] ISA: SSE4.2 ");
    puts_raw(chrox_cpu.sse42 ? "yes" : "no");
    puts_raw(", AVX2 ");
    puts_raw(chrox_cpu.avx2 && (chrox_cpu.xcr0 & 4u) ? "yes" : "no");
    puts_raw(", FMA3 ");
    puts_raw(chrox_cpu.fma ? "yes" : "no");
    puts_raw(", AVX-VNNI ");
    puts_raw(chrox_cpu.avx_vnni ? "yes" : "no");
    puts_raw(", AVX-512 ");
    puts_raw((chrox_cpu.xcr0 & 0xE0u) == 0xE0u ? "yes (512-bit paths dispatched)" : "no");
    puts_raw(", AES-NI ");
    puts_raw(chrox_cpu.aesni ? "yes" : "no");
    puts_raw(", SHA ");
    puts_raw(chrox_cpu.sha ? "yes" : "no");
    puts_raw(", RDRAND ");
    puts_raw(chrox_cpu.rdrand ? "yes" : "no");
    puts_raw(", RDSEED ");
    puts_raw(chrox_cpu.rdseed ? "yes" : "no");
    puts_raw("\n[bsp] XSAVE ");
    if (bsp_use_xsave) {
        puts_raw("on, XCR0 ");
        put_hex(chrox_cpu.xcr0);
        puts_raw(", ");
        put_dec(chrox_cpu.xsave_bytes);
        puts_raw(" bytes per context");
    } else {
        puts_raw("off (FXSAVE, 512 bytes per context)");
    }
    puts_raw(", PCID ");
    puts_raw(bsp_pcid_on ? "on" : "off");
    puts_raw(bsp_has_invpcid ? " (INVPCID)" : "");
    puts_raw(", SMEP ");
    puts_raw(bsp_has_smep ? "on" : "off");
    puts_raw(", SMAP ");
    puts_raw(bsp_smap_on ? "on" : "off");
    puts_raw(", NX ");
    puts_raw(bsp_has_nx ? "on" : "off");
    puts_raw(", PAT ");
    puts_raw(chrox_cpu.pat ? "WB/WC/UC" : "absent");
    puts_raw(", 1 GiB pages ");
    put_dec(bsp_1g_pages);
    puts_raw(" (2 MiB WB ");
    put_dec(bsp_2m_wb);
    puts_raw(", UC ");
    put_dec(bsp_2m_uc);
    puts_raw(", split ");
    put_dec(bsp_4k_split);
    puts_raw(")\n");
}

void bsp_main(uint32_t magic, uint32_t mbi);
void bsp_main(uint32_t magic, uint32_t mbi) {
    uart_init();
    if (magic != 0x36D76289u) {
        puts_raw("[bsp] Chrox must be started by a Multiboot2 loader (Limine); halting\n");
        for (;;) __asm__ __volatile__("cli; hlt" ::: "memory");
    }
    bsp_parse_mbi(mbi);
    bsp_qemu_exit = chrox_cmdline_has("chrox.qemu_exit=1");
    puts_raw("[bsp] Chrox " CHROX_VERSION " (Fascon 1.0 BSP pc-x86_64-limine): booted by ");
    puts_raw(bsp_loader[0] ? bsp_loader : "a Multiboot2 loader");
    puts_raw(chrox_boot_uefi ? " on UEFI" : " on a legacy BIOS");
    puts_raw(", command line \"");
    puts_raw(chrox_cmdline);
    puts_raw("\"\n");
    uint64_t usable = 0;
    for (uint32_t i = 0; i < chrox_mem_count; i++)
        if (chrox_mem[i].type == 1u) usable += chrox_mem[i].len;
    puts_raw("[bsp] memory map: ");
    put_dec(chrox_mem_count);
    puts_raw(" entries, ");
    put_dec(usable >> 20);
    puts_raw(" MiB usable, ");
    put_dec(chrox_mod_count);
    puts_raw(" boot module(s)\n");
    bsp_detect();
    bsp_pcid_on = bsp_has_pcid;
    bsp_smap_on = bsp_has_smap;
    bsp_kernel_tables();
    bsp_set_cr3((uint64_t)(uintptr_t)bsp_kpml4); /* the kernel tables now: the high regions are reachable */
    bsp_tables_init();
    chrox_acpi_init();
    /* x2APIC: kept if the firmware handed over in x2APIC mode, chosen when an APIC ID does not fit in 8 bits */
    if (bsp_rdmsr(0x1Bu) & (1ull << 10)) bsp_x2apic = 1;
    for (uint32_t i = 0; i < chrox_cpu_found; i++)
        if (chrox_cpus[i].apic_id >= 255u && chrox_cpu.x2apic) bsp_x2apic = 1;
    if (chrox_cmdline_has("chrox.x2apic=1") && chrox_cpu.x2apic) bsp_x2apic = 1;
    if (!bsp_x2apic) bsp_lapic_va = chrox_map_phys(chrox_lapic_phys ? chrox_lapic_phys : 0xFEE00000u, 0x1000u, CHROX_MT_UC);
    bsp_ioapic_va = chrox_ioapic_phys ? chrox_map_phys(chrox_ioapic_phys, 0x1000u, CHROX_MT_UC) : 0u;
    if (chrox_have_fb) bsp_identity_type(chrox_gop.addr, (uint64_t)chrox_gop.pitch * chrox_gop.height, CHROX_MT_WC);
    bsp_cpu_setup(0u);
#if defined(FASCON2_SMP)
    fascon_smp_core_init(0);
#endif
    pic_off();
    for (uint32_t pin = 0; pin < GSI_COUNT; pin++) ioapic_wr(0x10u + 2u * pin, 0x10000u); /* all masked until registered */
    bsp_clock_init();
    report_cpu();
    puts_raw("[bsp] clock: ");
    if (bsp_hpet_hz) {
        puts_raw("HPET ");
        put_dec(bsp_hpet_hz / 1000000u);
    } else {
        puts_raw("TSC ");
        put_dec(bsp_tsc_hz / 1000000u);
    }
    puts_raw(" MHz, LAPIC timer = irq 27, I/O APIC ");
    put_hex(chrox_ioapic_phys);
    puts_raw(" (GSI base ");
    put_dec(chrox_ioapic_gsi_base);
    puts_raw(")\n");
    report_arenas();
    const uint64_t ks = (uint64_t)(uintptr_t)__kernel_start, ke = (uint64_t)(uintptr_t)__kernel_end;
    for (uint32_t i = 0; i < fascon2_mmio_region_count; i++) {
        const FasconMmioRegion *r = &fascon2_mmio_regions[i];
        if (r->base < ke && r->base + r->size > ks) fascon_plat_kernel_panic(0x2203u, "MMIO region overlaps the kernel image");
    }
    chrox_services_init();
#if defined(FASCON2_SMP)
    bsp_core_memory(0);
    __asm__ __volatile__("sti" ::: "memory");
    bsp_smp_start();
    bsp_tlb_selftest();
    __asm__ __volatile__("cli" ::: "memory");
#else
    fascon_heap_init(__heap_start, (size_t)(__heap_end - __heap_start));
    fascon_frame_init(__frame_start, (size_t)(__frame_end - __frame_start));
    puts_raw("[bsp] SMP: this program was built for one core\n");
#endif
    puts_raw("[bsp] kernel image ");
    put_hex(ks);
    puts_raw("..");
    put_hex(ke);
    puts_raw(" (");
    put_dec((ke - ks) >> 20);
    puts_raw(" MiB), own heap ");
    put_dec((uint64_t)(__heap_end - __heap_start) >> 20);
    puts_raw(" MiB\n");
    fascon2_main();
    fascon_plat_exit(0);
}

static void bsp_vm_report(void) {
    if (bsp_umem == 0) return;
    uint64_t faults = 0, sw = 0, ticks = 0;
    for (uint32_t c = 0; c < BSP_NCORE; c++) {
        faults += fascon_cpu_sched(c)->faults;
        sw += fascon_cpu_sched(c)->switches;
        ticks += fascon_cpu_sched(c)->ticks;
    }
    puts_raw("[bsp] vm: ");
    put_dec(faults);
    puts_raw(" demand-paged 4 KiB pages, ");
    put_dec(bsp_vm_maps);
    puts_raw(" mappings, ");
    put_dec(bsp_vm_drops);
    puts_raw(" address spaces dropped, task switches ");
    put_dec(sw);
    puts_raw(", timer ticks ");
    put_dec(ticks);
    puts_raw(", page tables peak ");
    put_dec(bsp_pt_peak);
    puts_raw("\n");
}

/* ───── for chrox_services.c ───── */
void chrox_lapic_eoi_public(void) { lapic_eoi(); }
uint32_t chrox_x2apic_on(void) { return (uint32_t)bsp_x2apic; }
uint64_t chrox_tsc_hz_public(void) { return bsp_tsc_hz; }
uint32_t chrox_ioapic_pins(void) { return bsp_ioapic_va ? ((ioapic_rd(1u) >> 16) & 0xFFu) + 1u : 0u; }
