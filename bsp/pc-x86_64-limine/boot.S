/*
 * boot.S — Chrox 1.0 BSP for x86_64 PCs (Limine, Multiboot2): derived from bsp/qemu-x86_64-bios/bios.S
 * SPDX-License-Identifier: Apache-2.0
 *
 * The Fascon virtual BIOS (bios.S) starts at the reset vector in real mode. A real PC is started by its firmware
 * (UEFI or a legacy BIOS) and Limine instead, so this file keeps the parts of bios.S that still apply and replaces the rest:
 *
 *   kept from bios.S     protected mode -> PAE + EFER.LME + paging -> long mode (identity map of 0-4 GiB, 2 MiB pages,
 *                        3-4 GiB uncached), the 256 interrupt entry points, the AP trampoline (INIT-SIPI-SIPI)
 *   new                  the Multiboot2 header (Limine loads this ELF at its physical address and enters _start in 32-bit
 *                        protected mode with EAX = 0x36D76289 and EBX = the boot information), boot page tables inside
 *                        the image (nothing below 1 MiB is assumed free), XSAVE / XRSTOR of the AVX / AVX-512 state on
 *                        every interrupt (bios.S saved the 512-byte FXSAVE area only), and a trampoline that can be placed
 *                        on any free 4 KiB page below 1 MiB (the boot core patches its absolute addresses)
 *
 *   interrupt frame (bsp.c BspFrame, 184 bytes, the extended state lives in a 64-byte aligned area below it):
 *     [xsave pointer][r15 .. rax: 15 x 8][vector][error][rip cs rflags rsp ss]
 */

#define MB2_MAGIC 0xE85250D6
#define MB2_ARCH 0

/* ───────────── Multiboot2 header (must be in the first 32 KiB, 8-byte aligned) ───────────── */
    .section .multiboot2, "a"
    .balign 8
mb2_header:
    .long   MB2_MAGIC
    .long   MB2_ARCH
    .long   mb2_header_end - mb2_header
    .long   0x100000000 - (MB2_MAGIC + MB2_ARCH + (mb2_header_end - mb2_header))
    /* information request (optional): cmdline 1, modules 3, memory map 6, framebuffer 8, EFI64 12, ACPI old 14, ACPI new 15 */
    .balign 8
mb2_info_req:
    .short  1, 1
    .long   mb2_info_req_end - mb2_info_req
    .long   1, 3, 6, 8, 12, 14, 15
mb2_info_req_end:
    /* framebuffer (optional): no preferred size here, limine.conf sets the resolution */
    .balign 8
    .short  5, 1
    .long   20
    .long   0, 0, 32
    /* modules aligned to 4 KiB pages */
    .balign 8
    .short  6, 1
    .long   8
    /* end */
    .balign 8
    .short  0, 0
    .long   8
mb2_header_end:

/* ───────────── 32-bit entry (Limine: protected mode, paging off, EAX = magic, EBX = boot information) ───────────── */
    .section .text.boot32, "ax"
    .code32
    .global _start
_start:
    cli
    cld
    movl    %eax, mb2_magic
    movl    %ebx, mb2_info
    movl    $boot_stack_top, %esp
    lgdtl   boot_gdt_ptr
    ljmpl   $0x08, $1f
1:  movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    %ax, %gs
    /* boot page tables (inside the image, 4 KiB aligned): PML4 -> PDPT -> 4 PDs, 2048 pages of 2 MiB, 3-4 GiB PCD | PWT */
    movl    $boot_pml4, %edi
    xorl    %eax, %eax
    movl    $(6 * 4096 / 4), %ecx
    rep stosl
    movl    $boot_pdpt, %eax
    orl     $3, %eax
    movl    %eax, boot_pml4
    movl    $boot_pd, %eax
    orl     $3, %eax
    movl    %eax, boot_pdpt + 0
    addl    $0x1000, %eax
    movl    %eax, boot_pdpt + 8
    addl    $0x1000, %eax
    movl    %eax, boot_pdpt + 16
    addl    $0x1000, %eax
    movl    %eax, boot_pdpt + 24
    movl    $boot_pd, %edi
    xorl    %ecx, %ecx
2:  movl    %ecx, %eax
    shll    $21, %eax
    orl     $0x83, %eax
    cmpl    $1536, %ecx
    jb      3f
    orl     $0x18, %eax
3:  movl    %eax, (%edi)
    movl    $0, 4(%edi)
    addl    $8, %edi
    incl    %ecx
    cmpl    $2048, %ecx
    jb      2b
    /* CR4 = PAE | OSFXSR | OSXMMEXCPT */
    movl    $0x620, %eax
    movl    %eax, %cr4
    movl    $boot_pml4, %eax
    movl    %eax, %cr3
    movl    $0xC0000080, %ecx           /* IA32_EFER */
    rdmsr
    orl     $0x100, %eax                /* LME */
    wrmsr
    movl    %cr0, %eax
    andl    $0x9FFFFFFB, %eax           /* clear CD, NW, EM */
    orl     $0x80000023, %eax           /* PG | NE | MP | PE */
    movl    %eax, %cr0
    ljmpl   $0x18, $lm64_entry

    .code64
lm64_entry:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    xorw    %ax, %ax
    movw    %ax, %fs
    movw    %ax, %gs
    fninit
    /* Limine zeroed .bss (memsz beyond filesz of every PT_LOAD); the boot tables and stack live there already, so
       nothing is zeroed again here */
    movl    $__stack_top, %esp          /* the upper 32 bits become 0 */
    xorl    %ebp, %ebp
    movl    mb2_magic(%rip), %edi
    movl    mb2_info(%rip), %esi
    callq   bsp_main
4:  cli
    hlt
    jmp     4b

    .section .rodata.boot, "a"
    .balign 16
boot_gdt:
    .quad   0x0000000000000000          /* 0x00: null */
    .quad   0x00CF9A000000FFFF          /* 0x08: 32-bit code */
    .quad   0x00CF92000000FFFF          /* 0x10: data */
    .quad   0x00AF9A000000FFFF          /* 0x18: 64-bit code (L = 1) */
boot_gdt_end:
boot_gdt_ptr:
    .word   boot_gdt_end - boot_gdt - 1
    .long   boot_gdt

    .section .data.boot, "aw"
    .balign 8
    .global mb2_magic, mb2_info
mb2_magic:
    .long   0
mb2_info:
    .long   0

    .section .bss.boot, "aw", @nobits
    .balign 4096
    .global boot_pml4
boot_pml4:
    .skip   4096
boot_pdpt:
    .skip   4096
boot_pd:
    .skip   4 * 4096
    .balign 16
    .skip   16384
boot_stack_top:

/* ───────────── interrupt and exception entry points ─────────────
 * Vectors without an error code push 0 so every frame looks alike. isr_full pushes the 15 general registers and a slot for
 * the address of the extended-state area, then saves the FPU / SSE / AVX / AVX-512 state (XSAVE with the XCR0 mask, or
 * FXSAVE on CPUs without XSAVE) into a 64-byte aligned area right below the frame, and calls bsp_x86_trap(frame). The frame
 * it returns is restored (switching tasks = returning the frame of another task, which carries its own area pointer).
 *
 * On entry from ring 3 the qword right above the hardware frame (the top of the RSP0 / IST stack) holds the TLS base (FS
 * base) of this core; it is put back into FS before C runs, as in bios.S */
    .text
    .code64
.macro ISR_NOERR n
isr\n:
    pushq   $0
    pushq   $\n
    jmp     isr_full
.endm
.macro ISR_ERR n
isr\n:
    pushq   $\n
    jmp     isr_full
.endm

.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 9, 15, 16, 18, 19, 20, 22, 23, 24, 25, 26, 27, 28, 31, 32, 33, \
    34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, \
    58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, \
    82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99, 100, 101, 102, 103, 104, 105, \
    106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, \
    130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149, 150, 151, 152, 153, \
    154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172, 173, 174, 175, 176, 177, \
    178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197, 198, 199, 200, 201, \
    202, 203, 204, 205, 206, 207, 208, 209, 210, 211, 212, 213, 214, 215, 216, 217, 218, 219, 220, 221, 222, 223, 224, 225, \
    226, 227, 228, 229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 239, 240, 241, 242, 243, 244, 245, 246, 247, 248, 249, \
    250, 251, 252, 253, 254, 255
    ISR_NOERR \n
.endr
.irp n, 8, 10, 11, 12, 13, 14, 17, 21, 29, 30
    ISR_ERR \n
.endr

isr_full:
    pushq   %rax
    pushq   %rbx
    pushq   %rcx
    pushq   %rdx
    pushq   %rsi
    pushq   %rdi
    pushq   %rbp
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    subq    $8, %rsp                    /* the extended-state pointer slot: %rsp = the frame */
    testb   $3, 152(%rsp)               /* RPL of the interrupted CS: ring 3? */
    jz      1f
    movl    $0xC0000100, %ecx           /* IA32_FS_BASE */
    movl    184(%rsp), %eax
    movl    188(%rsp), %edx
    wrmsr
1:  cld
    movq    %rsp, %rbx
    movq    %rsp, %rax
    subq    bsp_xsave_bytes(%rip), %rax
    andq    $-64, %rax
    movq    %rax, (%rbx)
    movq    %rax, %rsp
    cmpb    $0, bsp_use_xsave(%rip)
    je      2f
    xorl    %eax, %eax                  /* the XSAVE header must be zero apart from what XSAVE writes */
    movq    %rax, 512(%rsp)
    movq    %rax, 520(%rsp)
    movq    %rax, 528(%rsp)
    movq    %rax, 536(%rsp)
    movq    %rax, 544(%rsp)
    movq    %rax, 552(%rsp)
    movq    %rax, 560(%rsp)
    movq    %rax, 568(%rsp)
    movl    bsp_xcr0_lo(%rip), %eax
    movl    bsp_xcr0_hi(%rip), %edx
    xsave64 (%rsp)
    jmp     3f
2:  fxsave64 (%rsp)
3:  movq    %rbx, %rdi
    callq   bsp_x86_trap                /* returns the frame to restore */
    movq    %rax, %rbx
    movq    (%rbx), %rcx
    cmpb    $0, bsp_use_xsave(%rip)
    je      4f
    movl    bsp_xcr0_lo(%rip), %eax
    movl    bsp_xcr0_hi(%rip), %edx
    xrstor64 (%rcx)
    jmp     5f
4:  fxrstor64 (%rcx)
5:  movq    %rbx, %rsp
    addq    $8, %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rbp
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rbx
    popq    %rax
    addq    $16, %rsp                   /* vector and error code */
    iretq

    .section .rodata
    .balign 8
    .global bsp_isr_table
bsp_isr_table:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, \
    24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, \
    48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, \
    72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, \
    96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 116, 117, 118, 119, \
    120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, \
    144, 145, 146, 147, 148, 149, 150, 151, 152, 153, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 164, 165, 166, 167, \
    168, 169, 170, 171, 172, 173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, \
    192, 193, 194, 195, 196, 197, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207, 208, 209, 210, 211, 212, 213, 214, 215, \
    216, 217, 218, 219, 220, 221, 222, 223, 224, 225, 226, 227, 228, 229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 239, \
    240, 241, 242, 243, 244, 245, 246, 247, 248, 249, 250, 251, 252, 253, 254, 255
    .quad   isr\n
.endr

/* ───────────── the trampoline of the other cores (copied to a free page P below 1 MiB, SIPI vector P >> 12) ─────────────
 * real mode (CS = P >> 4) -> protected mode -> paging (the boot tables) + long mode -> bsp_x86_ap_main(core) on the stack
 * left in the mailbox. The two far jumps, the GDT pointer and the mailbox are patched by bsp.c after the copy (P is known
 * only then); everything else is addressed relative to %ebx = P */
    .section .rodata.ap_tramp, "a"
    .balign 16
    .global ap_tramp_start, ap_tramp_end, ap_tramp_stack, ap_tramp_entry, ap_tramp_core, ap_tramp_cr3
    .global ap_patch_pm32, ap_patch_lm64, ap_gdt_ptr, ap_gdt
    .code16
ap_tramp_start:
    cli
    cld
    movw    %cs, %bx
    movw    %bx, %ds
    movzwl  %bx, %ebx
    shll    $4, %ebx                    /* %ebx = P */
    lgdtl   (ap_gdt_ptr - ap_tramp_start)
    movl    %cr0, %eax
    orl     $1, %eax                    /* PE */
    movl    %eax, %cr0
    .byte   0x66, 0xEA                  /* ljmpl $0x08, $(P + ap_pm32) */
ap_patch_pm32:
    .long   0
    .word   0x08
    .code32
ap_pm32:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movl    $0x620, %eax                /* PAE | OSFXSR | OSXMMEXCPT */
    movl    %eax, %cr4
    movl    (ap_tramp_cr3 - ap_tramp_start)(%ebx), %eax
    movl    %eax, %cr3
    movl    $0xC0000080, %ecx           /* IA32_EFER */
    rdmsr
    orl     $0x100, %eax                /* LME */
    wrmsr
    movl    %cr0, %eax
    andl    $0x9FFFFFFB, %eax           /* clear CD, NW, EM */
    orl     $0x80000023, %eax           /* PG | NE | MP | PE */
    movl    %eax, %cr0
    .byte   0xEA                        /* ljmp $0x18, $(P + ap_lm64) */
ap_patch_lm64:
    .long   0
    .word   0x18
    .code64
ap_lm64:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    xorw    %ax, %ax
    movw    %ax, %fs
    movw    %ax, %gs
    movl    %ebx, %ebx                  /* the upper halves are undefined after the switch to 64-bit mode */
    fninit
    movq    (ap_tramp_stack - ap_tramp_start)(%rbx), %rsp
    xorl    %ebp, %ebp
    movl    (ap_tramp_core - ap_tramp_start)(%rbx), %edi
    movq    (ap_tramp_entry - ap_tramp_start)(%rbx), %rax
    callq   *%rax
6:  cli
    hlt
    jmp     6b
    .balign 8
ap_gdt:
    .quad   0x0000000000000000
    .quad   0x00CF9A000000FFFF          /* 0x08: 32-bit code */
    .quad   0x00CF92000000FFFF          /* 0x10: data */
    .quad   0x00AF9A000000FFFF          /* 0x18: 64-bit code */
ap_gdt_ptr:
    .word   31
    .long   0                           /* patched: P + (ap_gdt - ap_tramp_start) */
    .balign 8
ap_tramp_stack:
    .quad   0
ap_tramp_entry:
    .quad   0
ap_tramp_cr3:
    .long   0
ap_tramp_core:
    .long   0
ap_tramp_end:
