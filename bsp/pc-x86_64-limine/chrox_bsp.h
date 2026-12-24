/*
 * chrox_bsp.h — Chrox 1.0 BSP for x86_64 PCs: declarations shared by bsp.c and chrox_services.c
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef CHROX_BSP_H
#define CHROX_BSP_H
#include "fascon2_rt.h"

#define CHROX_VERSION "1.0"

/* ───── memory types and the high mapping regions ─────
 *   0 .. 4 GiB          identity map (kernel, dma, arenas, devices below 4 GiB); 3-4 GiB uncached
 *   PML4[256]  WB       direct map of RAM above 4 GiB and of ACPI tables there   0xFFFF800000000000 + phys
 *   PML4[257]  UC       device windows (PCI BARs) above 4 GiB                    0xFFFF808000000000 + phys
 *   PML4[258]  WC       write-combining framebuffer windows                     0xFFFF810000000000 + phys
 *   PML4[384..] RAM     fixed-address Fascon `mmio` regions that the BSP backs with RAM or maps onto boot modules
 *                       (the desktop shadow framebuffer, assets, the kernel log) 0xFFFFC00000000000 ..  */
#define CHROX_HHDM_WB 0xFFFF800000000000ull
#define CHROX_HHDM_UC 0xFFFF808000000000ull
#define CHROX_HHDM_WC 0xFFFF810000000000ull
#define CHROX_RAMWIN_BASE 0xFFFFC00000000000ull
#define CHROX_MT_WB 0u
#define CHROX_MT_WC 1u
#define CHROX_MT_UC 3u
#define CHROX_MAP_RO 0x100u /* or-ed into mt: read-only mapping */

uintptr_t chrox_map_phys(uint64_t phys, uint64_t size, uint32_t mt);
int chrox_map_range(uint64_t va, uint64_t pa, uint64_t size, uint32_t mt);
uint64_t chrox_phys_alloc(uint64_t size, uint64_t align);

/* ───── boot information (copied out of the Multiboot2 structure at the very start) ───── */
#define CHROX_MMAP_MAX 160u
#define CHROX_MOD_MAX 16u
typedef struct {
    uint64_t base, len;
    uint32_t type; /* 1 usable, 3 ACPI reclaimable, 4 ACPI NVS, 5 bad, other reserved */
} ChroxMem;
typedef struct {
    uint64_t start, end;
    char name[48];
} ChroxModule;
typedef struct {
    uint64_t addr;
    uint32_t pitch, width, height;
    uint8_t bpp, type;
    uint8_t rpos, rsize, gpos, gsize, bpos, bsize;
} ChroxFb;
extern ChroxMem chrox_mem[CHROX_MMAP_MAX];
extern uint32_t chrox_mem_count;
extern ChroxModule chrox_mods[CHROX_MOD_MAX];
extern uint32_t chrox_mod_count;
extern ChroxFb chrox_gop;
extern int chrox_have_fb;
extern char chrox_cmdline[512];
extern int chrox_boot_uefi;
extern uint64_t chrox_efi_st;
extern uint64_t chrox_rsdp_phys;
extern uint8_t chrox_rsdp_copy[40];
int chrox_cmdline_has(const char *key);
uint32_t chrox_cmdline_num(const char *key);

/* ───── ACPI ───── */
typedef struct {
    uint32_t apic_id;
    uint32_t acpi_uid;
} ChroxCpu;
extern ChroxCpu chrox_cpus[FASCON2_MAX_CPUS];
extern uint32_t chrox_cpu_found;     /* enabled processors listed by the MADT (capped at FASCON2_MAX_CPUS) */
extern uint32_t chrox_cpu_listed;    /* enabled processors listed by the MADT (not capped) */
extern uint64_t chrox_lapic_phys;
extern uint64_t chrox_ioapic_phys;
extern uint32_t chrox_ioapic_gsi_base;
extern uint64_t chrox_hpet_phys;
extern uint64_t chrox_mcfg_base;
extern uint32_t chrox_mcfg_bus_end;
extern int chrox_have_dmar;
extern uint16_t chrox_iso_flags[16]; /* ISA IRQ n: MPS INTI flags of its override (0 = bus default) */
extern uint32_t chrox_iso_gsi[16];   /* ISA IRQ n -> GSI */
void chrox_acpi_init(void);
void chrox_acpi_poweroff(void);
void chrox_acpi_reset(void);
const char *chrox_acpi_oem(void);

/* ───── console / log ───── */
void chrox_puts(const char *s);
void chrox_put_dec(uint64_t v);
void chrox_put_hex(uint64_t v);
void chrox_klog_write(const char *s, size_t n);

/* ───── CPU ───── */
typedef struct {
    char vendor[13];
    char brand[49];
    uint32_t family, model, stepping;
    uint32_t sse42, popcnt, avx, avx2, fma, bmi2, avx_vnni, avx512f, avx512bw, avx512vl, avx512vnni;
    uint32_t aesni, sha, rdrand, rdseed, xsave, x2apic, pdpe1gb, pat, invtsc, hybrid, pclmul, vaes;
    uint64_t xcr0;
    uint32_t xsave_bytes;
} ChroxCpuInfo;
extern ChroxCpuInfo chrox_cpu;
extern uint8_t chrox_core_kind[FASCON2_MAX_CPUS]; /* 0 unknown, 1 performance core, 2 efficiency core */
uint32_t chrox_bsp_core(void);
uint64_t chrox_rdtsc(void);
void chrox_services_init(void);
void chrox_fb_init(void);
void chrox_pci_init(void);
void chrox_bsp_msi_route(uint32_t irq, uint32_t vector);
uint32_t chrox_msi_vector_of(uint32_t irq);
uint32_t chrox_apic_id_of(uint32_t core);
extern uint32_t bsp_cpu_count_public;
#endif
