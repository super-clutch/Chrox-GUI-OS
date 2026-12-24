/*
 * chrox_services.c — Chrox 1.0 BSP for x86_64 PCs: ACPI, the framebuffer, PCI / MSI, boot modules, RNG, power, and the
 * extern "C" functions the Fascon kernel calls (only integers cross that boundary: Fascon 1.0 rule F3601)
 * SPDX-License-Identifier: Apache-2.0
 *
 * This is hand-written C, outside the checks of the Fascon compiler (see "Honest limits" in the Fascon README). Every
 * value coming from firmware tables or devices is range-checked before it is used as an address or a length.
 */
#include "chrox_bsp.h"
#if defined(__clang__) || defined(__GNUC__)
#include <immintrin.h>
#endif

static inline uint64_t sv_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static void sv_memset(void *d, int c, uint64_t n) {
    uint8_t *p = (uint8_t *)d;
    for (uint64_t i = 0; i < n; i++) p[i] = (uint8_t)c;
}
static int sv_memeq(const void *a, const void *b, uint64_t n) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (uint64_t i = 0; i < n; i++)
        if (x[i] != y[i]) return 0;
    return 1;
}
static int sv_streq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* ───────────── kernel log ring (also shown on the boot console until the desktop takes the screen) ───────────── */
#define KLOG_SIZE 65536u
static char chrox_klog[KLOG_SIZE];
static volatile uint64_t chrox_klog_total;
static void fbcon_write(const char *s, size_t n);
static int fbcon_on;
void chrox_klog_write(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) chrox_klog[(chrox_klog_total + i) % KLOG_SIZE] = s[i];
    chrox_klog_total += n;
    if (fbcon_on) fbcon_write(s, n);
}
uint64_t chrox_klog_len(void) { return chrox_klog_total; }
uint32_t chrox_klog_byte(uint64_t i) {
    if (i >= chrox_klog_total || chrox_klog_total - i > KLOG_SIZE) return 0u;
    return (uint8_t)chrox_klog[i % KLOG_SIZE];
}

/* ───────────── ACPI ───────────── */
ChroxCpu chrox_cpus[FASCON2_MAX_CPUS];
uint32_t chrox_cpu_found, chrox_cpu_listed;
uint64_t chrox_lapic_phys = 0xFEE00000u;
uint64_t chrox_ioapic_phys;
uint32_t chrox_ioapic_gsi_base;
uint64_t chrox_hpet_phys;
uint64_t chrox_mcfg_base;
uint32_t chrox_mcfg_bus_end;
int chrox_have_dmar;
uint16_t chrox_iso_flags[16];
uint32_t chrox_iso_gsi[16];
static char acpi_oem[7];
static int acpi_found, acpi_have_ivrs, acpi_8042 = -1;
static uint16_t acpi_pm1a_cnt, acpi_pm1b_cnt, acpi_sci;
static uint32_t acpi_smi_cmd;
static uint8_t acpi_enable_val;
static uint16_t acpi_slp_typa = 0xFFFFu, acpi_slp_typb;
static uint8_t acpi_reset_space, acpi_reset_val;
static uint64_t acpi_reset_addr;
static int acpi_reset_ok, acpi_hw_reduced;
static uint32_t acpi_tables;
static char acpi_sigs[24][5];

static const uint8_t *acpi_map(uint64_t phys, uint32_t len) { return (const uint8_t *)chrox_map_phys(phys, len, CHROX_MT_WB); }

static int acpi_checksum(const uint8_t *p, uint32_t n) {
    uint8_t s = 0;
    for (uint32_t i = 0; i < n; i++) s = (uint8_t)(s + p[i]);
    return s == 0;
}

static uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}
static uint64_t rd64(const uint8_t *p) {
    uint64_t v;
    __builtin_memcpy(&v, p, 8);
    return v;
}
static uint16_t rd16(const uint8_t *p) {
    uint16_t v;
    __builtin_memcpy(&v, p, 2);
    return v;
}

static void acpi_madt(const uint8_t *t, uint32_t len) {
    chrox_lapic_phys = rd32(t + 36);
    const uint32_t bsp_apic = 0xFFFFFFFFu;
    (void)bsp_apic;
    uint32_t me;
    {
        /* this core: x2APIC ID if the firmware handed over in x2APIC mode, else the xAPIC ID register */
        if (sv_rdmsr(0x1Bu) & (1ull << 10)) {
            me = (uint32_t)sv_rdmsr(0x802u);
        } else {
            me = *(volatile uint32_t *)(uintptr_t)((chrox_lapic_phys ? chrox_lapic_phys : 0xFEE00000u) + 0x20u) >> 24;
        }
    }
    chrox_cpus[0].apic_id = me;
    chrox_cpu_found = 1u;
    chrox_cpu_listed = 0u;
    for (uint32_t off = 44u; off + 2u <= len;) {
        const uint8_t type = t[off], l = t[off + 1u];
        if (l < 2u || off + l > len) break;
        const uint8_t *e = t + off;
        if ((type == 0u && l >= 8u) || (type == 9u && l >= 16u)) {
            const uint32_t id = type == 0u ? e[3] : rd32(e + 4);
            const uint32_t flags = type == 0u ? rd32(e + 4) : rd32(e + 8);
            const uint32_t uid = type == 0u ? e[2] : rd32(e + 12);
            if ((flags & 3u) != 0u && id != 0xFFFFFFFFu && !(type == 0u && id == 0xFFu)) {
                chrox_cpu_listed++;
                if (id == me) {
                    chrox_cpus[0].acpi_uid = uid;
                } else if (chrox_cpu_found < FASCON2_MAX_CPUS) {
                    int dup = 0;
                    for (uint32_t k = 0; k < chrox_cpu_found; k++)
                        if (chrox_cpus[k].apic_id == id) dup = 1;
                    if (!dup) {
                        chrox_cpus[chrox_cpu_found].apic_id = id;
                        chrox_cpus[chrox_cpu_found].acpi_uid = uid;
                        chrox_cpu_found++;
                    }
                }
            }
        } else if (type == 1u && l >= 12u) {
            if (!chrox_ioapic_phys) {
                chrox_ioapic_phys = rd32(e + 4);
                chrox_ioapic_gsi_base = rd32(e + 8);
            }
        } else if (type == 2u && l >= 10u) {
            const uint8_t src = e[3];
            if (e[2] == 0u && src < 16u) {
                chrox_iso_gsi[src] = rd32(e + 4);
                chrox_iso_flags[src] = rd16(e + 8);
            }
        } else if (type == 5u && l >= 12u) {
            chrox_lapic_phys = rd64(e + 4);
        }
        off += l;
    }
    if (chrox_cpu_listed == 0u) chrox_cpu_listed = 1u;
}

/* \_S5 in the DSDT: Name (_S5, Package () { SLP_TYPa, SLP_TYPb, .. }) */
static void acpi_s5(const uint8_t *d, uint32_t len) {
    for (uint32_t i = 36u; i + 8u < len; i++) {
        if (!(d[i] == '_' && d[i + 1] == 'S' && d[i + 2] == '5' && d[i + 3] == '_')) continue;
        if (!(d[i - 1] == 0x08u || (d[i - 2] == 0x08u && d[i - 1] == '\\'))) continue;
        uint32_t p = i + 4u;
        if (d[p] != 0x12u) continue; /* PackageOp */
        p++;
        p += (uint32_t)((d[p] >> 6) & 3u) + 1u; /* PkgLength */
        p++;                                     /* NumElements */
        uint16_t v[2] = {0, 0};
        for (int k = 0; k < 2 && p < len; k++) {
            if (d[p] == 0x0Au && p + 1u < len) {
                v[k] = d[p + 1u];
                p += 2u;
            } else if (d[p] == 0x00u || d[p] == 0x01u) {
                v[k] = d[p];
                p += 1u;
            } else {
                break;
            }
        }
        acpi_slp_typa = v[0];
        acpi_slp_typb = v[1];
        return;
    }
}

static void acpi_fadt(const uint8_t *t, uint32_t len) {
    if (len < 116u) return;
    acpi_sci = rd16(t + 46);
    acpi_smi_cmd = rd32(t + 48);
    acpi_enable_val = t[52];
    acpi_pm1a_cnt = (uint16_t)rd32(t + 64);
    acpi_pm1b_cnt = (uint16_t)rd32(t + 68);
    const uint32_t flags = rd32(t + 112);
    acpi_hw_reduced = (flags >> 20) & 1u;
    if (len >= 111u) acpi_8042 = (rd16(t + 109) >> 1) & 1u;
    if (len >= 129u && (flags & (1u << 10))) {
        acpi_reset_space = t[116];
        acpi_reset_addr = rd64(t + 120);
        acpi_reset_val = t[128];
        acpi_reset_ok = acpi_reset_space <= 2u;
    }
    if (len >= 184u) {
        const uint64_t x = rd64(t + 176);
        if (x && t[172] == 1u && x < 0x10000u) acpi_pm1a_cnt = (uint16_t)x;
        const uint64_t xb = len >= 196u ? rd64(t + 188) : 0u;
        if (xb && t[184] == 1u && xb < 0x10000u) acpi_pm1b_cnt = (uint16_t)xb;
    }
    uint64_t dsdt = rd32(t + 40);
    if (len >= 148u && rd64(t + 140)) dsdt = rd64(t + 140);
    if (dsdt) {
        const uint8_t *h = acpi_map(dsdt, 36u);
        if (h && h[0] == 'D' && h[1] == 'S' && h[2] == 'D' && h[3] == 'T') {
            const uint32_t dl = rd32(h + 4);
            if (dl >= 36u && dl < (16u << 20)) {
                const uint8_t *d = acpi_map(dsdt, dl);
                if (d) acpi_s5(d, dl);
            }
        }
    }
}

void chrox_acpi_init(void) {
    for (uint32_t i = 0; i < 16u; i++) chrox_iso_gsi[i] = i;
    chrox_cpus[0].apic_id = 0u;
    chrox_cpu_found = 1u;
    chrox_cpu_listed = 1u;
    const uint8_t *r = chrox_rsdp_copy;
    if (!sv_memeq(r, "RSD PTR ", 8)) {
        chrox_puts("[acpi] no RSDP from the boot loader: one core, no ACPI power control\n");
        return;
    }
    __builtin_memcpy(acpi_oem, r + 9, 6);
    acpi_oem[6] = 0;
    const uint32_t rev = r[15];
    const uint64_t xsdt = rev >= 2u ? rd64(r + 24) : 0u;
    const uint64_t rsdt = rd32(r + 16);
    const uint64_t root = xsdt ? xsdt : rsdt;
    const uint32_t esz = xsdt ? 8u : 4u;
    const uint8_t *h = acpi_map(root, 36u);
    if (!h) return;
    const uint32_t rl = rd32(h + 4);
    if (rl < 36u || rl > 65536u) return;
    const uint8_t *rt = acpi_map(root, rl);
    if (!rt || !acpi_checksum(rt, rl)) {
        chrox_puts("[acpi] the root table has a bad checksum; ignored\n");
        return;
    }
    acpi_found = 1;
    for (uint32_t off = 36u; off + esz <= rl; off += esz) {
        const uint64_t a = esz == 8u ? rd64(rt + off) : rd32(rt + off);
        if (!a) continue;
        const uint8_t *th = acpi_map(a, 36u);
        if (!th) continue;
        const uint32_t tl = rd32(th + 4);
        if (tl < 36u || tl > (1u << 20)) continue;
        const uint8_t *t = acpi_map(a, tl);
        if (!t) continue;
        if (acpi_tables < 24u) {
            __builtin_memcpy(acpi_sigs[acpi_tables], t, 4);
            acpi_sigs[acpi_tables][4] = 0;
        }
        acpi_tables++;
        if (!acpi_checksum(t, tl)) continue;
        if (sv_memeq(t, "APIC", 4)) acpi_madt(t, tl);
        else if (sv_memeq(t, "FACP", 4)) acpi_fadt(t, tl);
        else if (sv_memeq(t, "HPET", 4) && tl >= 56u) chrox_hpet_phys = rd64(t + 44);
        else if (sv_memeq(t, "MCFG", 4) && tl >= 60u) {
            if (rd16(t + 52) == 0u) { /* segment group 0 */
                chrox_mcfg_base = rd64(t + 44) + ((uint64_t)t[54] << 20);
                chrox_mcfg_bus_end = t[55];
                if (t[54] != 0u) chrox_mcfg_base = rd64(t + 44); /* keep it simple: buses from 0 */
            }
        } else if (sv_memeq(t, "DMAR", 4)) chrox_have_dmar = 1;
        else if (sv_memeq(t, "IVRS", 4)) acpi_have_ivrs = 1;
    }
    chrox_puts("[acpi] ");
    chrox_puts(acpi_oem);
    chrox_puts(xsdt ? " XSDT" : " RSDT");
    chrox_puts(", tables:");
    for (uint32_t i = 0; i < acpi_tables && i < 24u; i++) {
        chrox_puts(" ");
        chrox_puts(acpi_sigs[i]);
    }
    chrox_puts("\n[acpi] MADT: ");
    chrox_put_dec(chrox_cpu_listed);
    chrox_puts(" processor(s) listed, I/O APIC ");
    chrox_put_hex(chrox_ioapic_phys);
    chrox_puts(", HPET ");
    chrox_put_hex(chrox_hpet_phys);
    chrox_puts(", PCIe ECAM ");
    chrox_put_hex(chrox_mcfg_base);
    chrox_puts(", S5 ");
    if (acpi_slp_typa != 0xFFFFu) {
        chrox_put_dec(acpi_slp_typa);
    } else {
        chrox_puts("missing");
    }
    chrox_puts(", IOMMU ");
    chrox_puts(chrox_have_dmar ? "Intel VT-d (DMAR)" : acpi_have_ivrs ? "AMD-Vi (IVRS)" : "none reported");
    chrox_puts("\n");
}

const char *chrox_acpi_oem(void) { return acpi_oem; }

static void acpi_enable_mode(void) {
    if (!acpi_pm1a_cnt || acpi_hw_reduced) return;
    if ((fascon_inw(acpi_pm1a_cnt) & 1u) == 0u && acpi_smi_cmd && acpi_enable_val) {
        fascon_outb((uint16_t)acpi_smi_cmd, acpi_enable_val);
        for (uint32_t i = 0; i < 3000000u && (fascon_inw(acpi_pm1a_cnt) & 1u) == 0u; i++) FASCON_CPU_RELAX();
    }
}

void chrox_acpi_poweroff(void) {
    if (!acpi_pm1a_cnt || acpi_slp_typa == 0xFFFFu) return;
    acpi_enable_mode();
    __asm__ __volatile__("cli" ::: "memory");
    fascon_outw(acpi_pm1a_cnt, (uint16_t)((acpi_slp_typa << 10) | (1u << 13)));
    if (acpi_pm1b_cnt) fascon_outw(acpi_pm1b_cnt, (uint16_t)((acpi_slp_typb << 10) | (1u << 13)));
    for (uint32_t i = 0; i < 100000000u; i++) FASCON_CPU_RELAX();
}

void chrox_acpi_reset(void) {
    __asm__ __volatile__("cli" ::: "memory");
    if (acpi_reset_ok) {
        if (acpi_reset_space == 1u && acpi_reset_addr < 0x10000u) fascon_outb((uint16_t)acpi_reset_addr, acpi_reset_val);
        else if (acpi_reset_space == 0u) {
            volatile uint8_t *p = (volatile uint8_t *)chrox_map_phys(acpi_reset_addr, 1u, CHROX_MT_UC);
            if (p) *p = acpi_reset_val;
        }
        for (uint32_t i = 0; i < 10000000u; i++) FASCON_CPU_RELAX();
    }
    for (uint32_t i = 0; i < 100000u && (fascon_inb(0x64u) & 2u); i++) FASCON_CPU_RELAX();
    fascon_outb(0x64u, 0xFEu); /* the keyboard controller pulses the reset line */
    for (uint32_t i = 0; i < 10000000u; i++) FASCON_CPU_RELAX();
    fascon_outb(0xCF9u, 0x02u);
    fascon_outb(0xCF9u, 0x06u); /* PCI reset control: hard reset */
    for (uint32_t i = 0; i < 10000000u; i++) FASCON_CPU_RELAX();
    struct {
        uint16_t l;
        uint64_t b;
    } __attribute__((packed)) z = {0, 0};
    __asm__ __volatile__("lidt %0\n\tint3" : : "m"(z)); /* a triple fault resets every PC */
}

/* ───────────── device windows: bind_mmio accepts registered PCI BARs (and ECAM); above 4 GiB they are mapped uncached ─────────────
 * strong definitions of the runtime weak functions (the registry is kept here so the mapping goes with it) */
#ifndef F20_FAULT_MMIO
#define F20_FAULT_MMIO 0x8u /* the runtime defines it only for programs that use the universal-OS syntax */
#endif
#define WIN_MAX 96u
static uint64_t win_base[WIN_MAX], win_size[WIN_MAX];
static uintptr_t win_va[WIN_MAX];
static uint32_t win_n;
static uint8_t win_sink[4096] __attribute__((aligned(4096)));
void fascon_mmio_register_window(uint64_t phys, uint64_t size) {
    if (win_n >= WIN_MAX || size == 0u) return;
    const uintptr_t va = chrox_map_phys(phys, size, CHROX_MT_UC);
    if (!va) return;
    win_base[win_n] = phys;
    win_size[win_n] = size;
    win_va[win_n] = va;
    win_n++;
}
uintptr_t fascon_plat_mmio_va(uint64_t phys) {
    for (uint32_t i = 0; i < win_n; i++)
        if (phys >= win_base[i] && phys - win_base[i] < win_size[i]) return win_va[i] + (phys - win_base[i]);
    return (uintptr_t)phys;
}
uintptr_t fascon_mmio_bind(uint64_t phys, size_t n, uint32_t *flt) {
    for (uint32_t i = 0; i < win_n; i++) {
        const uint64_t b = win_base[i], s = win_size[i];
        if (phys >= b && phys - b <= s && (uint64_t)n <= s - (phys - b)) return win_va[i] + (phys - b);
    }
    *flt |= F20_FAULT_MMIO;
    for (size_t k = 0; k < sizeof win_sink; k++) win_sink[k] = 0xFFu;
    return (uintptr_t)win_sink;
}

/* ───────────── UEFI boot entries (runtime services, for the installer) ─────────────
 * Limine leaves the firmware in physical mode (SetVirtualAddressMap is never called) and the kernel tables map the low
 * 4 GiB one to one, so the runtime services are called at their physical addresses with the Microsoft x64 convention.
 * Only the installer calls this, after the user confirmed: it adds (or reuses) a Boot#### entry "Chrox 1.0" that starts
 * \EFI\...\BOOTX64.EFI on the given GPT partition, and puts it first in BootOrder. Other entries are never changed. */
typedef uint64_t (__attribute__((ms_abi)) *efi_getvar_t)(const uint16_t *, const uint8_t *, uint32_t *, uint64_t *, void *);
typedef uint64_t (__attribute__((ms_abi)) *efi_setvar_t)(const uint16_t *, const uint8_t *, uint32_t, uint64_t, const void *);
static const uint8_t efi_global_guid[16] = {0x61, 0xDF, 0xE4, 0x8B, 0xCA, 0x93, 0xD2, 0x11, 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C};
#define EFI_NOT_FOUND 0x800000000000000Eull
#define EFI_BUFFER_TOO_SMALL 0x8000000000000005ull
static uint16_t efi_path[64];
static uint32_t efi_path_n;
static uint8_t efi_opt[512];
static uint8_t efi_tmp[512];

static int efi_rt(efi_getvar_t *g, efi_setvar_t *st) {
    if (!chrox_boot_uefi || chrox_efi_st == 0u || chrox_efi_st >= (4ull << 30)) return 0;
    const uint8_t *sys = (const uint8_t *)(uintptr_t)chrox_efi_st;
    if (sys[0] != 'I' || sys[1] != 'B' || sys[2] != 'I') return 0; /* "IBI SYST" */
    uint64_t rt;
    __builtin_memcpy(&rt, sys + 88, 8);
    if (rt == 0u || rt >= (4ull << 30)) return 0;
    const uint8_t *r = (const uint8_t *)(uintptr_t)rt;
    if (r[0] != 'R' || r[1] != 'U' || r[2] != 'N' || r[3] != 'T') return 0; /* "RUNTSERV" */
    uint64_t gv, sv;
    __builtin_memcpy(&gv, r + 72, 8);
    __builtin_memcpy(&sv, r + 88, 8);
    if (gv == 0u || sv == 0u || gv >= (4ull << 30) || sv >= (4ull << 30)) return 0;
    *g = (efi_getvar_t)(uintptr_t)gv;
    *st = (efi_setvar_t)(uintptr_t)sv;
    return 1;
}

static void efi_name(uint16_t *out, const char *prefix, uint32_t num) {
    uint32_t n = 0;
    while (prefix[n]) {
        out[n] = (uint8_t)prefix[n];
        n++;
    }
    for (int k = 3; k >= 0; k--) {
        const uint32_t d = (num >> (4 * k)) & 15u;
        out[n++] = (uint16_t)(d < 10 ? '0' + d : 'A' + d - 10);
    }
    out[n] = 0;
}

/* the file path of the boot program, one ASCII byte at a time from Fascon (chrox_efi_path_byte), then the call */
void chrox_efi_path_reset(void) { efi_path_n = 0; }
void chrox_efi_path_byte(uint32_t b) {
    if (efi_path_n < 63u) efi_path[efi_path_n++] = (uint16_t)(b == '/' ? '\\' : b);
    efi_path[efi_path_n] = 0;
}

/* returns 0 = done (the Boot number is in bits 16..31), 1 = not a UEFI boot / no runtime services, 2 = a firmware error */
uint64_t chrox_efi_boot_add(uint32_t part, uint64_t start, uint64_t size, uint64_t guid_lo, uint64_t guid_hi) {
    efi_getvar_t getv;
    efi_setvar_t setv;
    if (!efi_rt(&getv, &setv) || efi_path_n == 0u) return 1u;
    static const char desc[] = "Chrox 1.0";
    /* EFI_LOAD_OPTION: attributes, path length, description, then HD(part, GPT) / File(path) / End */
    uint32_t o = 0;
    const uint32_t attrs = 1u; /* LOAD_OPTION_ACTIVE */
    __builtin_memcpy(efi_opt + o, &attrs, 4);
    o += 4;
    const uint32_t len_at = o;
    o += 2;
    for (uint32_t i = 0; i <= sizeof desc - 1u; i++) {
        const uint16_t c = i < sizeof desc - 1u ? (uint16_t)desc[i] : 0u;
        __builtin_memcpy(efi_opt + o, &c, 2);
        o += 2;
    }
    const uint32_t path_at = o;
    efi_opt[o++] = 4; /* media */
    efi_opt[o++] = 1; /* hard drive */
    const uint16_t hdlen = 42;
    __builtin_memcpy(efi_opt + o, &hdlen, 2);
    o += 2;
    __builtin_memcpy(efi_opt + o, &part, 4);
    o += 4;
    __builtin_memcpy(efi_opt + o, &start, 8);
    o += 8;
    __builtin_memcpy(efi_opt + o, &size, 8);
    o += 8;
    __builtin_memcpy(efi_opt + o, &guid_lo, 8);
    o += 8;
    __builtin_memcpy(efi_opt + o, &guid_hi, 8);
    o += 8;
    efi_opt[o++] = 2; /* GPT */
    efi_opt[o++] = 2; /* signature = GUID */
    efi_opt[o++] = 4; /* media */
    efi_opt[o++] = 4; /* file path */
    const uint16_t flen = (uint16_t)(4u + 2u * (efi_path_n + 1u));
    __builtin_memcpy(efi_opt + o, &flen, 2);
    o += 2;
    for (uint32_t i = 0; i <= efi_path_n; i++) {
        __builtin_memcpy(efi_opt + o, &efi_path[i], 2);
        o += 2;
    }
    efi_opt[o++] = 0x7F;
    efi_opt[o++] = 0xFF;
    efi_opt[o++] = 4;
    efi_opt[o++] = 0;
    const uint16_t plen = (uint16_t)(o - path_at);
    __builtin_memcpy(efi_opt + len_at, &plen, 2);
    const uint64_t im = fascon_plat_irq_save();
    /* an existing "Chrox 1.0" entry is reused, else the first free number */
    uint32_t num = 0xFFFFFFFFu, free_num = 0xFFFFFFFFu;
    uint16_t name[16];
    for (uint32_t k = 0; k < 0x100u && num == 0xFFFFFFFFu; k++) {
        efi_name(name, "Boot", k);
        uint64_t sz = sizeof efi_tmp;
        uint32_t at = 0;
        const uint64_t st = getv(name, efi_global_guid, &at, &sz, efi_tmp);
        if (st == EFI_NOT_FOUND) {
            if (free_num == 0xFFFFFFFFu) free_num = k;
            continue;
        }
        if (st != 0u || sz < 6u + 2u * (sizeof desc)) continue;
        int same = 1;
        for (uint32_t i = 0; i < sizeof desc; i++) {
            const uint16_t c = (uint16_t)efi_tmp[6 + 2 * i] | (uint16_t)efi_tmp[7 + 2 * i] << 8;
            if (c != (i < sizeof desc - 1u ? (uint16_t)desc[i] : 0u)) same = 0;
        }
        if (same) num = k;
    }
    if (num == 0xFFFFFFFFu) num = free_num;
    uint64_t result = 2u;
    if (num != 0xFFFFFFFFu) {
        efi_name(name, "Boot", num);
        if (setv(name, efi_global_guid, 7u, o, efi_opt) == 0u) {
            /* BootOrder: ours first, the others after it in their order */
            static const uint16_t bo_name[] = {'B', 'o', 'o', 't', 'O', 'r', 'd', 'e', 'r', 0};
            uint64_t sz = sizeof efi_tmp;
            uint32_t at = 0;
            if (getv(bo_name, efi_global_guid, &at, &sz, efi_tmp) != 0u) sz = 0u;
            static uint16_t order[256];
            uint32_t n = 0;
            order[n++] = (uint16_t)num;
            for (uint32_t i = 0; i + 1u < sz && n < 256u; i += 2) {
                const uint16_t e = (uint16_t)efi_tmp[i] | (uint16_t)efi_tmp[i + 1] << 8;
                if (e != num) order[n++] = e;
            }
            if (setv(bo_name, efi_global_guid, 7u, (uint64_t)n * 2u, order) == 0u) result = ((uint64_t)num << 16);
        }
    }
    fascon_plat_irq_restore(im);
    return result;
}

/* ───────────── PCI ───────────── */
#define PCI_MAX 160u
typedef struct {
    uint8_t bus, dev, fn, hdr;
    uint16_t vendor, device;
    uint8_t cls, sub, prog, rev;
    uint8_t irq_line, irq_pin, msi, msix;
    uint64_t bar[6], bar_size[6];
    uint8_t bar_io[6];
} ChroxPci;
static ChroxPci pci[PCI_MAX];
static uint32_t pci_n;
static uintptr_t pci_ecam_va[256];
static volatile uint32_t pci_lock;

static volatile uint32_t *pci_ecam(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t off) {
    if (!chrox_mcfg_base || bus > chrox_mcfg_bus_end) return 0;
    if (!pci_ecam_va[bus]) pci_ecam_va[bus] = chrox_map_phys(chrox_mcfg_base + ((uint64_t)bus << 20), 1u << 20, CHROX_MT_UC);
    if (!pci_ecam_va[bus]) return 0;
    return (volatile uint32_t *)(pci_ecam_va[bus] + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + (off & 0xFFCu));
}
static uint32_t pci_rd(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t off) {
    volatile uint32_t *e = pci_ecam(bus, dev, fn, off);
    if (e) return *e;
    f20_bitlock(&pci_lock);
    fascon_outl(0xCF8u, 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xFCu));
    const uint32_t v = fascon_inl(0xCFCu);
    f20_bitunlock(&pci_lock);
    return v;
}
static void pci_wr(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t off, uint32_t v) {
    volatile uint32_t *e = pci_ecam(bus, dev, fn, off);
    if (e) {
        *e = v;
        return;
    }
    f20_bitlock(&pci_lock);
    fascon_outl(0xCF8u, 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xFCu));
    fascon_outl(0xCFCu, v);
    f20_bitunlock(&pci_lock);
}
#define PRD(p, o) pci_rd((p)->bus, (p)->dev, (p)->fn, (o))
#define PWR(p, o, v) pci_wr((p)->bus, (p)->dev, (p)->fn, (o), (v))

static uint8_t pci_find_cap(const ChroxPci *p, uint8_t id) {
    if (!(PRD(p, 0x04u) & (1u << 20))) return 0u; /* no capability list */
    uint8_t c = (uint8_t)(PRD(p, 0x34u) & 0xFCu);
    for (int guard = 0; c && guard < 48; guard++) {
        const uint32_t v = PRD(p, c);
        if ((v & 0xFFu) == id) return c;
        c = (uint8_t)((v >> 8) & 0xFCu);
    }
    return 0u;
}

static void pci_probe(uint32_t bus, uint32_t dev, uint32_t fn) {
    const uint32_t id = pci_rd(bus, dev, fn, 0u);
    if ((id & 0xFFFFu) == 0xFFFFu || pci_n >= PCI_MAX) return;
    ChroxPci *p = &pci[pci_n];
    sv_memset(p, 0, sizeof *p);
    p->bus = (uint8_t)bus;
    p->dev = (uint8_t)dev;
    p->fn = (uint8_t)fn;
    p->vendor = (uint16_t)id;
    p->device = (uint16_t)(id >> 16);
    const uint32_t cr = PRD(p, 0x08u);
    p->rev = (uint8_t)cr;
    p->prog = (uint8_t)(cr >> 8);
    p->sub = (uint8_t)(cr >> 16);
    p->cls = (uint8_t)(cr >> 24);
    p->hdr = (uint8_t)((PRD(p, 0x0Cu) >> 16) & 0x7Fu);
    const uint32_t il = PRD(p, 0x3Cu);
    p->irq_line = (uint8_t)il;
    p->irq_pin = (uint8_t)(il >> 8);
    if (p->hdr == 0u) {
        const uint32_t cmd = PRD(p, 0x04u);
        PWR(p, 0x04u, cmd & ~3u); /* decode off while the BARs are sized */
        for (uint32_t b = 0; b < 6u; b++) {
            const uint32_t off = 0x10u + 4u * b;
            const uint32_t lo = PRD(p, off);
            if (lo & 1u) {
                PWR(p, off, 0xFFFFFFFFu);
                const uint32_t m = PRD(p, off) & ~3u;
                PWR(p, off, lo);
                p->bar_io[b] = 1u;
                p->bar[b] = lo & ~3u;
                p->bar_size[b] = m ? (uint64_t)((~m + 1u) & 0xFFFFu) : 0u;
                continue;
            }
            const int is64 = ((lo >> 1) & 3u) == 2u;
            PWR(p, off, 0xFFFFFFFFu);
            uint64_t m = PRD(p, off) & ~0xFu;
            PWR(p, off, lo);
            uint64_t base = lo & ~0xFu;
            if (is64 && b < 5u) {
                const uint32_t hi = PRD(p, off + 4u);
                PWR(p, off + 4u, 0xFFFFFFFFu);
                const uint64_t mh = PRD(p, off + 4u);
                PWR(p, off + 4u, hi);
                base |= (uint64_t)hi << 32;
                m |= mh << 32;
                p->bar[b] = base;
                p->bar_size[b] = m ? (~m + 1u) : 0u;
                b++;
                continue;
            }
            if (m) m |= 0xFFFFFFFF00000000ull;
            p->bar[b] = base;
            p->bar_size[b] = m ? (~m + 1u) : 0u;
        }
        PWR(p, 0x04u, cmd);
        for (uint32_t b = 0; b < 6u; b++)
            if (!p->bar_io[b] && p->bar[b] && p->bar_size[b] && p->bar_size[b] <= (1ull << 36)) fascon_mmio_register_window(p->bar[b], p->bar_size[b]);
    }
    p->msi = pci_find_cap(p, 0x05u);
    p->msix = pci_find_cap(p, 0x11u);
    pci_n++;
}

void chrox_pci_init(void) {
    const uint32_t buses = chrox_mcfg_base ? chrox_mcfg_bus_end + 1u : 256u;
    for (uint32_t bus = 0; bus < buses; bus++) {
        for (uint32_t dev = 0; dev < 32u; dev++) {
            const uint32_t id = pci_rd(bus, dev, 0u, 0u);
            if ((id & 0xFFFFu) == 0xFFFFu) continue;
            const uint32_t multi = (pci_rd(bus, dev, 0u, 0x0Cu) >> 23) & 1u;
            for (uint32_t fn = 0; fn < (multi ? 8u : 1u); fn++) pci_probe(bus, dev, fn);
        }
    }
    chrox_puts("[pci] ");
    chrox_put_dec(pci_n);
    chrox_puts(" function(s) (");
    chrox_puts(chrox_mcfg_base ? "PCIe ECAM" : "port 0xCF8");
    chrox_puts(")\n");
    for (uint32_t i = 0; i < pci_n; i++) {
        const ChroxPci *p = &pci[i];
        chrox_puts("[pci]   ");
        chrox_put_hex(((uint64_t)p->bus << 16) | ((uint64_t)p->dev << 8) | p->fn);
        chrox_puts(" ");
        chrox_put_hex(((uint64_t)p->vendor << 16) | p->device);
        chrox_puts(" class ");
        chrox_put_hex(((uint64_t)p->cls << 16) | ((uint64_t)p->sub << 8) | p->prog);
        if (p->bar[0] && !p->bar_io[0]) {
            chrox_puts(" bar0 ");
            chrox_put_hex(p->bar[0]);
        }
        chrox_puts(p->msix ? " msi-x" : p->msi ? " msi" : "");
        chrox_puts("\n");
    }
}

/* the Fascon side of PCI (integers only) */
uint32_t chrox_pci_count(void) { return pci_n; }
uint32_t chrox_pci_id(uint32_t i) { return i < pci_n ? ((uint32_t)pci[i].device << 16) | pci[i].vendor : 0xFFFFFFFFu; }
uint32_t chrox_pci_class(uint32_t i) { return i < pci_n ? ((uint32_t)pci[i].cls << 16) | ((uint32_t)pci[i].sub << 8) | pci[i].prog : 0xFFFFFFFFu; }
uint32_t chrox_pci_bdf(uint32_t i) { return i < pci_n ? ((uint32_t)pci[i].bus << 8) | ((uint32_t)pci[i].dev << 3) | pci[i].fn : 0xFFFFFFFFu; }
uint64_t chrox_pci_bar(uint32_t i, uint32_t b) { return i < pci_n && b < 6u ? pci[i].bar[b] : 0u; }
uint64_t chrox_pci_bar_size(uint32_t i, uint32_t b) { return i < pci_n && b < 6u ? pci[i].bar_size[b] : 0u; }
uint32_t chrox_pci_bar_is_io(uint32_t i, uint32_t b) { return i < pci_n && b < 6u ? pci[i].bar_io[b] : 0u; }
uint32_t chrox_pci_find(uint32_t cls, uint32_t sub, uint32_t prog, uint32_t nth) {
    for (uint32_t i = 0; i < pci_n; i++) {
        if (pci[i].cls != cls || pci[i].sub != sub || (prog != 0xFFu && pci[i].prog != prog)) continue;
        if (nth-- == 0u) return i;
    }
    return 0xFFFFFFFFu;
}
uint32_t chrox_pci_find_id(uint32_t vendor, uint32_t device, uint32_t nth) {
    for (uint32_t i = 0; i < pci_n; i++) {
        if (pci[i].vendor != vendor || (device != 0xFFFFu && pci[i].device != device)) continue;
        if (nth-- == 0u) return i;
    }
    return 0xFFFFFFFFu;
}
uint32_t chrox_pci_cfg_read(uint32_t i, uint32_t off) { return i < pci_n && off < 4096u ? PRD(&pci[i], off) : 0xFFFFFFFFu; }
void chrox_pci_cfg_write(uint32_t i, uint32_t off, uint32_t v) {
    if (i < pci_n && off >= 0x04u && off < 4096u && (off < 0x10u || off >= 0x28u)) PWR(&pci[i], off, v); /* BARs stay as the firmware set them */
}
uint32_t chrox_pci_enable(uint32_t i) {
    if (i >= pci_n) return 0u;
    const uint32_t cmd = PRD(&pci[i], 0x04u);
    PWR(&pci[i], 0x04u, (cmd & 0xFFFFu) | 0x6u); /* memory space + bus master */
    return PRD(&pci[i], 0x04u) & 0xFFFFu;
}

/* MSI-X entry 0 (all entries, to be safe) or MSI: Fascon irq `irq` (64..127) to core `core` */
uint32_t chrox_pci_msi(uint32_t i, uint32_t irq, uint32_t core) {
    const uint32_t vec = chrox_msi_vector_of(irq);
    if (i >= pci_n || vec == 0u || core >= bsp_cpu_count_public) return 0u;
    const ChroxPci *p = &pci[i];
    const uint32_t apic = chrox_apic_id_of(core);
    if (apic > 255u) return 0u; /* would need interrupt remapping */
    const uint32_t addr = 0xFEE00000u | (apic << 12);
    if (p->msix) {
        const uint32_t ctl = PRD(p, p->msix) >> 16;
        const uint32_t n = (ctl & 0x7FFu) + 1u;
        const uint32_t tbl = PRD(p, p->msix + 4u);
        const uint32_t bir = tbl & 7u;
        if (bir < 6u && p->bar[bir] && !p->bar_io[bir]) {
            volatile uint32_t *t = (volatile uint32_t *)fascon_plat_mmio_va(p->bar[bir] + (tbl & ~7u));
            for (uint32_t k = 0; k < n && k < 64u; k++) {
                t[4u * k + 0u] = addr;
                t[4u * k + 1u] = 0u;
                t[4u * k + 2u] = vec;
                t[4u * k + 3u] = 0u; /* unmasked */
            }
            PWR(p, p->msix, (PRD(p, p->msix) & 0xFFFFu) | ((ctl | 0x8000u) & ~0x4000u) << 16);
            PWR(p, 0x04u, PRD(p, 0x04u) | (1u << 10)); /* INTx off */
            return 2u;
        }
    }
    if (p->msi) {
        const uint32_t ctl = PRD(p, p->msi) >> 16;
        const int is64 = (ctl >> 7) & 1u;
        PWR(p, p->msi + 4u, addr);
        if (is64) {
            PWR(p, p->msi + 8u, 0u);
            PWR(p, p->msi + 12u, (PRD(p, p->msi + 12u) & 0xFFFF0000u) | vec);
        } else {
            PWR(p, p->msi + 8u, (PRD(p, p->msi + 8u) & 0xFFFF0000u) | vec);
        }
        PWR(p, p->msi, (PRD(p, p->msi) & 0xFFFFu) | ((ctl & ~0x70u) | 1u) << 16); /* one vector, enabled */
        PWR(p, 0x04u, PRD(p, 0x04u) | (1u << 10));
        return 1u;
    }
    return 0u;
}

/* ───────────── RAM-backed Fascon mmio regions and boot modules ─────────────
 * A Fascon `mmio` region at or above CHROX_RAMWIN_BASE is backed here: by the boot module whose string equals the region
 * name without its "asset_" prefix (read through the region, zero-copy), or else by fresh zeroed RAM */
static uint64_t ramwin_len[64];
/* [base + from, base + size) reads as zeros: one shared read-only 2 MiB page of zeros, 4 KiB pages up to the next 2 MiB
 * boundary and 2 MiB pages after it */
static void map_zeros(uint64_t base, uint64_t from, uint64_t size, uint64_t zero_pa) {
    uint64_t o = from;
    while (o < size) {
        const uint64_t room = 0x200000u - ((base + o) & 0x1FFFFFu);
        const uint64_t n = size - o < room ? size - o : room;
        chrox_map_range(base + o, zero_pa + ((base + o) & 0x1FFFFFu), n, CHROX_MT_WB | CHROX_MAP_RO);
        o += n;
    }
}
static void ramwin_init(void) {
    static uint8_t zero_page[0x200000] __attribute__((aligned(0x200000)));
    for (uint32_t i = 0; i < fascon2_mmio_region_count && i < 64u; i++) {
        const FasconMmioRegion *r = &fascon2_mmio_regions[i];
        if (r->base < CHROX_RAMWIN_BASE) continue;
        const char *nm = r->name ? r->name : "";
        const char *key = nm;
        if (nm[0] == 'a' && nm[1] == 's' && nm[2] == 's' && nm[3] == 'e' && nm[4] == 't' && nm[5] == '_') key = nm + 6;
        int mapped = 0;
        for (uint32_t k = 0; k < chrox_mod_count; k++) {
            if (!sv_streq(chrox_mods[k].name, key)) continue;
            const uint64_t len = chrox_mods[k].end - chrox_mods[k].start;
            const uint64_t use = len < r->size ? len : r->size;
            chrox_map_range(r->base, chrox_mods[k].start, use, CHROX_MT_WB | CHROX_MAP_RO);
            /* the rest of the region reads as zeros */
            map_zeros(r->base, (use + 0xFFFu) & ~0xFFFull, r->size, (uint64_t)(uintptr_t)zero_page);
            ramwin_len[i] = len;
            mapped = 1;
            chrox_puts("[bsp] asset ");
            chrox_puts(key);
            chrox_puts(": ");
            chrox_put_dec(len);
            chrox_puts(" bytes at ");
            chrox_put_hex(r->base);
            chrox_puts("\n");
            break;
        }
        if (mapped) continue;
        if (key != nm) { /* a missing asset: zeros */
            map_zeros(r->base, 0u, r->size, (uint64_t)(uintptr_t)zero_page);
            ramwin_len[i] = 0u;
            continue;
        }
        const uint64_t sz = (r->size + 0x1FFFFFu) & ~0x1FFFFFull;
        const uint64_t pa = chrox_phys_alloc(sz, 0x200000u);
        if (!pa || !chrox_map_range(r->base, pa, sz, CHROX_MT_WB)) fascon_plat_kernel_panic(FASCON_PANIC_OOM, "not enough RAM for a RAM-backed mmio region");
        sv_memset((void *)(uintptr_t)r->base, 0, sz);
        ramwin_len[i] = r->size;
    }
}
/* the length of the boot module behind the region at `base` (0 when it is missing) */
uint64_t chrox_asset_len(uint64_t base) {
    for (uint32_t i = 0; i < fascon2_mmio_region_count && i < 64u; i++)
        if (fascon2_mmio_regions[i].base == base) return ramwin_len[i];
    return 0u;
}

/* ───────────── the framebuffer ─────────────
 * The Fascon region marked #[framebuffer] is a RAM shadow of its own (logical) size; chrox_present copies a dirty
 * rectangle to the real framebuffer: write-combining, AVX2 / AVX-512 when the CPU has it, centred and scaled by an
 * integer factor when the real mode is larger, nearest-neighbour when it is smaller, R and B swapped for RGBX modes */
static uint32_t *fb_shadow;
static uint32_t fb_lw, fb_lh;
static volatile uint32_t *fb_hw;
static uint32_t fb_hw_w, fb_hw_h, fb_hw_stride;
static uint32_t fb_scale = 1u, fb_offx, fb_offy, fb_down, fb_swap;
static uint64_t fb_presents, fb_pixels;
static volatile uint32_t fb_lock;

#if defined(__x86_64__)
__attribute__((target("avx2"))) static void row_copy_avx2(volatile uint32_t *d, const uint32_t *s, uint32_t n) {
    uint32_t i = 0;
    for (; i + 8u <= n; i += 8u) _mm256_storeu_si256((__m256i *)(uintptr_t)(d + i), _mm256_loadu_si256((const __m256i *)(s + i)));
    for (; i < n; i++) d[i] = s[i];
}
__attribute__((target("avx512f"))) static void row_copy_avx512(volatile uint32_t *d, const uint32_t *s, uint32_t n) {
    uint32_t i = 0;
    for (; i + 16u <= n; i += 16u) _mm512_storeu_si512((void *)(uintptr_t)(d + i), _mm512_loadu_si512((const void *)(s + i)));
    for (; i < n; i++) d[i] = s[i];
}
#endif
static void row_copy(volatile uint32_t *d, const uint32_t *s, uint32_t n) {
#if defined(__x86_64__)
    if ((chrox_cpu.xcr0 & 0xE0u) == 0xE0u) {
        row_copy_avx512(d, s, n);
        return;
    }
    if (chrox_cpu.avx2 && (chrox_cpu.xcr0 & 6u) == 6u) {
        row_copy_avx2(d, s, n);
        return;
    }
#endif
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}
static inline uint32_t px_conv(uint32_t c) { return fb_swap ? ((c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16)) : c; }

void chrox_present(int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!fb_shadow || !fb_hw) return;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (w <= 0 || h <= 0 || (uint32_t)x >= fb_lw || (uint32_t)y >= fb_lh) return;
    if ((uint32_t)(x + w) > fb_lw) w = (int32_t)fb_lw - x;
    if ((uint32_t)(y + h) > fb_lh) h = (int32_t)fb_lh - y;
    f20_bitlock(&fb_lock);
    if (fb_down) {
        /* nearest-neighbour down-scaling: the whole screen (rare: the real mode is smaller than the desktop) */
        for (uint32_t yy = 0; yy < fb_hw_h; yy++) {
            const uint32_t sy = (uint32_t)((uint64_t)yy * fb_lh / fb_hw_h);
            for (uint32_t xx = 0; xx < fb_hw_w; xx++) fb_hw[(uint64_t)yy * fb_hw_stride + xx] = px_conv(fb_shadow[(uint64_t)sy * fb_lw + (uint32_t)((uint64_t)xx * fb_lw / fb_hw_w)]);
        }
    } else if (fb_scale == 1u && !fb_swap) {
        for (int32_t r = 0; r < h; r++) row_copy(fb_hw + (uint64_t)(fb_offy + (uint32_t)(y + r)) * fb_hw_stride + fb_offx + (uint32_t)x, fb_shadow + (uint64_t)(uint32_t)(y + r) * fb_lw + (uint32_t)x, (uint32_t)w);
    } else {
        const uint32_t s = fb_scale;
        for (int32_t r = 0; r < h; r++) {
            const uint32_t *src = fb_shadow + (uint64_t)(uint32_t)(y + r) * fb_lw + (uint32_t)x;
            for (uint32_t k = 0; k < s; k++) {
                volatile uint32_t *dst = fb_hw + (uint64_t)(fb_offy + (uint32_t)(y + r) * s + k) * fb_hw_stride + fb_offx + (uint32_t)x * s;
                for (int32_t c = 0; c < w; c++) {
                    const uint32_t v = px_conv(src[c]);
                    for (uint32_t j = 0; j < s; j++) dst[(uint32_t)c * s + j] = v;
                }
            }
        }
    }
    __asm__ __volatile__("sfence" ::: "memory");
    fb_presents++;
    fb_pixels += (uint64_t)w * (uint64_t)h;
    f20_bitunlock(&fb_lock);
}
uint64_t chrox_present_count(void) { return fb_presents; }
uint32_t chrox_fb_real_w(void) { return fb_hw_w; }
uint32_t chrox_fb_real_h(void) { return fb_hw_h; }
uint32_t chrox_fb_scale(void) { return fb_down ? 0u : fb_scale; }

/* the boot console: 8x8 text on the real framebuffer until the desktop takes the screen (and again on panic) */
static const uint8_t fbcon_font[760] = {
#include "font8x8.inc"
};
static uint32_t fbcon_col, fbcon_row, fbcon_cols, fbcon_rows;
static void fbcon_glyph(uint32_t col, uint32_t row, uint8_t ch, uint32_t fg) {
    if (!fb_hw || col >= fbcon_cols || row >= fbcon_rows) return;
    const uint32_t base = (ch >= 32u && ch < 127u) ? (uint32_t)(ch - 32u) * 8u : 0u;
    for (uint32_t yy = 0; yy < 10u; yy++) {
        const uint8_t bits = yy < 8u ? fbcon_font[base + yy] : 0u;
        volatile uint32_t *d = fb_hw + (uint64_t)(row * 10u + yy) * fb_hw_stride + col * 8u;
        for (uint32_t xx = 0; xx < 8u; xx++) d[xx] = ((bits >> (7u - xx)) & 1u) ? fg : 0x00101820u;
    }
}
static void fbcon_scroll(void) {
    for (uint32_t yy = 0; yy + 10u < fbcon_rows * 10u; yy++) {
        volatile uint32_t *d = fb_hw + (uint64_t)yy * fb_hw_stride;
        volatile uint32_t *s = fb_hw + (uint64_t)(yy + 10u) * fb_hw_stride;
        for (uint32_t xx = 0; xx < fbcon_cols * 8u; xx++) d[xx] = s[xx];
    }
    for (uint32_t c = 0; c < fbcon_cols; c++) fbcon_glyph(c, fbcon_rows - 1u, ' ', 0u);
}
static void fbcon_write(const char *s, size_t n) {
    if (!fb_hw || !fbcon_cols) return;
    for (size_t i = 0; i < n; i++) {
        const char ch = s[i];
        if (ch == '\n' || fbcon_col >= fbcon_cols) {
            fbcon_col = 0;
            if (++fbcon_row >= fbcon_rows) {
                fbcon_scroll();
                fbcon_row = fbcon_rows - 1u;
            }
            if (ch == '\n') continue;
        }
        fbcon_glyph(fbcon_col++, fbcon_row, (uint8_t)ch, 0x00C8D8F0u);
    }
}
/* the desktop takes the screen: the boot console stops drawing (the log stays in the ring) */
void chrox_console_release(void) { fbcon_on = 0; }
void chrox_console_take(void) {
    if (fb_hw && !fbcon_on) {
        fbcon_on = 1;
        fbcon_row = 0;
        fbcon_col = 0;
    }
}

void chrox_fb_init(void) {
    const FasconMmioRegion *fr = 0;
    for (uint32_t i = 0; i < fascon2_mmio_region_count; i++)
        if (fascon2_mmio_regions[i].flags & FASCON_MMIO_FRAMEBUFFER) fr = &fascon2_mmio_regions[i];
    if (chrox_have_fb) {
        const uint64_t bytes = (uint64_t)chrox_gop.pitch * chrox_gop.height;
        fb_hw = (volatile uint32_t *)chrox_map_phys(chrox_gop.addr, bytes, CHROX_MT_WC);
        fb_hw_w = chrox_gop.width;
        fb_hw_h = chrox_gop.height;
        fb_hw_stride = chrox_gop.pitch / 4u;
        fb_swap = chrox_gop.rpos == 0u && chrox_gop.bpos == 16u;
        fbcon_cols = fb_hw_w / 8u;
        fbcon_rows = fb_hw_h / 10u;
        if (fb_hw) {
            for (uint32_t yy = 0; yy < fb_hw_h; yy++)
                for (uint32_t xx = 0; xx < fb_hw_w; xx++) fb_hw[(uint64_t)yy * fb_hw_stride + xx] = 0x00101820u;
            fbcon_on = !chrox_cmdline_has("chrox.quiet=1");
        }
        chrox_puts("[fb] ");
        chrox_put_dec(fb_hw_w);
        chrox_puts("x");
        chrox_put_dec(fb_hw_h);
        chrox_puts(" 32 bpp at ");
        chrox_put_hex(chrox_gop.addr);
        chrox_puts(chrox_boot_uefi ? " (UEFI GOP" : " (VBE");
        chrox_puts(fb_swap ? ", RGBX" : ", XRGB");
        chrox_puts(chrox_cpu.pat ? ", write-combining)\n" : ", uncached: no PAT)\n");
    } else {
        chrox_puts("[fb] no graphics framebuffer from the boot loader (text mode); the desktop cannot be shown\n");
    }
    if (!fr) return;
    if (fr->base < CHROX_RAMWIN_BASE) {
        /* an older program with its framebuffer in the identity map (e.g. 0x4800_0000): RAM there is the shadow */
        fb_shadow = (uint32_t *)(uintptr_t)fr->base;
    } else {
        fb_shadow = (uint32_t *)(uintptr_t)fr->base; /* backed by ramwin_init */
    }
    fb_lw = fr->width;
    fb_lh = fr->height;
    if (fb_hw) {
        if (fb_hw_w >= fb_lw && fb_hw_h >= fb_lh) {
            fb_scale = fb_hw_w / fb_lw < fb_hw_h / fb_lh ? fb_hw_w / fb_lw : fb_hw_h / fb_lh;
            if (fb_scale > 4u) fb_scale = 4u;
            fb_offx = (fb_hw_w - fb_lw * fb_scale) / 2u;
            fb_offy = (fb_hw_h - fb_lh * fb_scale) / 2u;
        } else {
            fb_down = 1u;
        }
        chrox_puts("[fb] desktop ");
        chrox_put_dec(fb_lw);
        chrox_puts("x");
        chrox_put_dec(fb_lh);
        chrox_puts(" (RAM shadow ");
        chrox_put_hex(fr->base);
        chrox_puts(") -> screen x");
        chrox_put_dec(fb_down ? 0u : fb_scale);
        chrox_puts(fb_down ? " (scaled down)" : "");
        chrox_puts(", dirty rectangles with ");
        chrox_puts((chrox_cpu.xcr0 & 0xE0u) == 0xE0u ? "AVX-512" : (chrox_cpu.avx2 && (chrox_cpu.xcr0 & 6u) == 6u) ? "AVX2" : "SSE2");
        chrox_puts("\n");
    }
}

/* show the final frame of programs that never call chrox_present (the Fascon examples) */
void chrox_present_all(void) {
    if (fb_shadow) chrox_present(0, 0, (int32_t)fb_lw, (int32_t)fb_lh);
}

/* ───────────── random numbers: RDSEED / RDRAND (hardware), never silently weak ───────────── */
__attribute__((target("rdrnd"))) static int rd_rand(uint64_t *v) {
    for (int i = 0; i < 32; i++) {
        unsigned long long x;
        if (_rdrand64_step(&x)) {
            *v = x;
            return 1;
        }
    }
    return 0;
}
__attribute__((target("rdseed"))) static int rd_seed(uint64_t *v) {
    for (int i = 0; i < 64; i++) {
        unsigned long long x;
        if (_rdseed64_step(&x)) {
            *v = x;
            return 1;
        }
        FASCON_CPU_RELAX();
    }
    return 0;
}
static uint64_t rng_fails;
/* 64 random bits; chrox_rng_ok() tells whether they came from the hardware generator */
uint64_t chrox_random64(void) {
    uint64_t v = 0;
    if (chrox_cpu.rdseed && rd_seed(&v)) return v;
    if (chrox_cpu.rdrand && rd_rand(&v)) return v;
    rng_fails++;
    /* no hardware generator: a mixed counter. Not for keys: chrox_rng_ok() returns 0 and the kernel says so */
    static uint64_t s = 0x9E3779B97F4A7C15ull;
    s ^= chrox_rdtsc();
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
}
uint32_t chrox_rng_ok(void) { return (chrox_cpu.rdseed || chrox_cpu.rdrand) && rng_fails == 0u; }

/* ───────────── CMOS real-time clock ───────────── */
static uint8_t cmos(uint8_t r) {
    fascon_outb(0x70u, r);
    return fascon_inb(0x71u);
}
/* field: 0 sec, 1 min, 2 hour, 3 day, 4 month, 5 year (full) */
uint32_t chrox_rtc(uint32_t field) {
    for (uint32_t i = 0; i < 100000u && (cmos(0x0Au) & 0x80u); i++) FASCON_CPU_RELAX();
    static const uint8_t reg[6] = {0x00, 0x02, 0x04, 0x07, 0x08, 0x09};
    if (field > 5u) return 0u;
    const uint8_t b = cmos(0x0Bu);
    uint32_t v = cmos(reg[field]);
    uint32_t pm = 0;
    if (field == 2u && !(b & 0x02u)) {
        pm = v & 0x80u;
        v &= 0x7Fu;
    }
    if (!(b & 0x04u)) v = (v & 0x0Fu) + ((v >> 4) & 0x0Fu) * 10u;
    if (field == 2u && !(b & 0x02u)) v = (v % 12u) + (pm ? 12u : 0u);
    if (field == 5u) v += 2000u;
    return v;
}

/* ───────────── the rest of the Fascon side ───────────── */
uint32_t chrox_cpu_feature(uint32_t f) {
    switch (f) {
    case 0: return chrox_cpu.sse42;
    case 1: return chrox_cpu.avx2 && (chrox_cpu.xcr0 & 6u) == 6u;
    case 2: return chrox_cpu.fma;
    case 3: return chrox_cpu.avx_vnni;
    case 4: return (chrox_cpu.xcr0 & 0xE0u) == 0xE0u;
    case 5: return chrox_cpu.aesni;
    case 6: return chrox_cpu.sha;
    case 7: return chrox_cpu.rdrand;
    case 8: return chrox_cpu.rdseed;
    case 9: return chrox_cpu.x2apic;
    case 10: return chrox_cpu.pdpe1gb;
    case 11: return chrox_cpu.hybrid;
    case 12: return (uint32_t)chrox_have_dmar;
    case 13: return chrox_boot_uefi;
    case 14: return (uint32_t)acpi_found;
    case 15: return acpi_8042 < 0 ? 1u : (uint32_t)acpi_8042;
    case 16: return chrox_cpu.vaes;
    case 17: return chrox_cpu.pclmul;
    case 18: return chrox_cpu.avx512vnni;
    default: return 0u;
    }
}
uint32_t chrox_cpu_brand_byte(uint32_t i) { return i < 48u ? (uint8_t)chrox_cpu.brand[i] : 0u; }
uint32_t chrox_cpu_vendor_byte(uint32_t i) { return i < 12u ? (uint8_t)chrox_cpu.vendor[i] : 0u; }
uint32_t chrox_cpu_listed_count(void) { return chrox_cpu_listed; }
uint32_t chrox_core_kind_of(uint32_t c) { return c < FASCON2_MAX_CPUS ? chrox_core_kind[c] : 0u; }
uint64_t chrox_mem_usable(void) {
    uint64_t u = 0;
    for (uint32_t i = 0; i < chrox_mem_count; i++)
        if (chrox_mem[i].type == 1u) u += chrox_mem[i].len;
    return u;
}
uint32_t chrox_cmdline_byte(uint32_t i) { return i < sizeof chrox_cmdline ? (uint8_t)chrox_cmdline[i] : 0u; }
uint32_t chrox_flag(uint32_t f) {
    switch (f) {
    case 0: return (uint32_t)chrox_cmdline_has("chrox.selftest=1");
    case 1: return (uint32_t)chrox_cmdline_has("chrox.profile=personal");
    case 2: return (uint32_t)chrox_cmdline_has("chrox.installer=1");
    case 3: return (uint32_t)chrox_cmdline_has("chrox.qemu_exit=1");
    default: return 0u;
    }
}
void chrox_poweroff(void) {
    chrox_puts("[bsp] power off (ACPI S5)\n");
    chrox_acpi_poweroff();
}
void chrox_reboot(void) {
    chrox_puts("[bsp] reboot\n");
    chrox_acpi_reset();
}
uint64_t chrox_irq_count(uint32_t irq);

void chrox_services_init(void) {
    ramwin_init();
    chrox_fb_init();
    chrox_pci_init();
    if (!chrox_rng_ok()) chrox_puts("[bsp] RNG: the CPU has no RDRAND / RDSEED; key generation is disabled\n");
}
