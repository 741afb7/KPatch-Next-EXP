/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * x86-64 payload bootstrap.
 *
 * Two phases, for one reason: the place a bzImage can host extra code is a hole
 * of the image's executable segment, and mark_rodata_ro() later marks exactly
 * that range non-executable.  Code that has to run after that point must not
 * live there.
 *
 * Phase 1 runs from start_kernel's first instruction and does only what cannot
 * wait: validate the preset, resolve kallsyms/printk/vsnprintf, print the banner
 * and redirect rest_init.  All of it executes before the image is locked down.
 *
 * Phase 2 runs from rest_init — after mm_init, cgroup_init and sched_init, i.e.
 * as soon as the allocator and vmalloc exist — copies the whole payload into
 * module_alloc() memory (executable, outside the image, untouched by
 * mark_rodata_ro), and re-enters there.  Everything long-lived (hook chains,
 * relocated prologues, the supercall handler, the boot log) lives in that copy.
 */

#include <baselib.h>
#include <common.h>
#include <hook.h>
#include <hotpatch.h>
#include <kallsyms.h>
#include <stdarg.h>
#include <stdint.h>
#include <symbol.h>
#include <uapi/asm-generic/errno.h>
#include <uapi/scdefs.h>

#include "../banner"
#include "../base/hmem.h"
#include "../version"
#include "x86.h"

/* Pool backing every hook record; it lives in the payload's .bss and is
 * registered with the hook allocator once the payload is running. */
#define KP_X86_HOOK_POOL_SIZE 0x2000

uint8_t kp_x86_hook_pool[KP_X86_HOOK_POOL_SIZE] __attribute__((aligned(16)));

/* Address execution returns to after rest_init's prologue has been consumed. */
uint64_t kp_phase2_resume;

/* True once the payload is running from its relocated copy. */
static int kp_relocated;

/* ---- helpers ------------------------------------------------------------ */

/* Defined in entry.S: runtime address of that function. */
extern uint64_t kp_x86_here(void);

/* Runtime address of a blob symbol.  The blob is linked at 0, so the link-time
 * value of a symbol is its offset within the payload: `sym_off` is folded at
 * compile time, and the load base is added here. */
static uint64_t blob_addr(uint64_t sym_off)
{
    return kp_blob_va + sym_off;
}

static uint64_t ksym(const char *name)
{
    return kp_kallsyms_lookup_name ? kp_kallsyms_lookup_name(name) : 0;
}

static uint64_t ksym_addr(int id)
{
    return x86_syms[id];
}

/* Runtime address of a function that lives in the payload.  A C function pointer
 * cannot be used directly: the compiler folds `&fn` to a link-time constant, so
 * the offset has to come from assembly. */
static uint64_t kp_x86_supercall_va(void)
{
    return blob_addr(kp_x86_off_supercall());
}

/* ---- magic syscall ------------------------------------------------------ */

/* The dispatch number is chosen at runtime: the first sys_call_table slot that
 * still points at the shared "__x64_sys_ni_syscall" stub.  Those numbers are
 * reserved but unassigned on every x86-64 kernel, so taking one over cannot
 * shadow a working syscall. */
#define KP_SUPERCALL_SCAN_LO 174
#define KP_SUPERCALL_SCAN_HI 400

static int kp_supercall_nr = -1;
static void *kp_supercall_orig;

/* struct pt_regs on x86-64, in declaration order:
 *   r15 r14 r13 r12 rbp rbx r11 r10 r9 r8 rax rcx rdx rsi rdi orig_ax ...
 * so the syscall arguments (di, si, dx, r10, r8, r9) live at these indices. */
static uint64_t ptreg(const void *regs, int index)
{
    static const int slots[6] = { 14, 13, 12, 7, 9, 8 };
    const uint64_t *r = (const uint64_t *)regs;
    return r[slots[index]];
}

/* The x86 bootstrap has no resolved task/cred offsets. Use the kernel's
 * current_uid() helper when available; fail closed when the symbol is absent. */
static int kp_supercall_root_allowed(void)
{
    typedef uint32_t (*current_uid_fn)(void);
    current_uid_fn get_uid = (current_uid_fn)ksym_addr(X86_SYM_CURRENT_UID);
    return get_uid && get_uid() == 0;
}

long kp_x86_supercall(const void *regs)
{
    long cmd = (long)ptreg(regs, 1);

    if (!kp_supercall_root_allowed()) return -EPERM;

    switch (cmd) {
    case SUPERCALL_HELLO:
        return SUPERCALL_HELLO_MAGIC;
    case SUPERCALL_KERNEL_VER:
        return kver;
    case SUPERCALL_KERNELPATCH_VER:
        return kpver;
    case SUPERCALL_BOOTLOG:
        kp_printk("KP boot log:\n%s", kp_get_boot_log());
        return 0;
    default:
        return -ENOSYS;
    }
}

static void kp_install_supercall(void)
{
    uint64_t table = ksym_addr(X86_SYM_SYS_CALL_TABLE);
    uint64_t ni_stub = ksym_addr(X86_SYM_SYS_NI_SYSCALL_X64);
    uint64_t *entries = (uint64_t *)table;

    if (!table || !ni_stub) {
        kp_log("no sys_call_table/ni_syscall\n");
        return;
    }

    for (int nr = KP_SUPERCALL_SCAN_LO; nr < KP_SUPERCALL_SCAN_HI; nr++) {
        if (entries[nr] != ni_stub) continue;
        if (x86_hook_syscall_table(nr, (void *)kp_x86_supercall_va(), &kp_supercall_orig)) break;
        kp_supercall_nr = nr;
        kp_log("supercall on %d\n", nr);
        return;
    }
    kp_log("no free syscall slot\n");
}

/* ---- relocation --------------------------------------------------------- */

/* Moves the payload into module memory and re-enters it there.
 *
 * module_alloc() returns executable kernel memory outside the image, which
 * mark_rodata_ro() never touches, so the copy keeps both write and execute
 * permission for the whole life of the kernel.  The copy is byte-identical and
 * every reference inside the payload is relative, so it runs unchanged at the
 * new address; the re-entered kpimg_x86_start() recomputes kp_blob_va from its
 * own address and then sets up the hooks from there.
 *
 * Returns the entry point to call, or 0 when relocation is not possible (in
 * which case the runtime stays where the injector put it). */
static uint64_t kp_relocate_payload(void)
{
    typedef void *(*module_alloc_fn)(unsigned long size);
    typedef int (*set_memory_x_fn)(unsigned long addr, int numpages);
    module_alloc_fn alloc = (module_alloc_fn)ksym_addr(X86_SYM_MODULE_ALLOC);
    set_memory_x_fn set_x = (set_memory_x_fn)ksym_addr(X86_SYM_SET_MEMORY_X);
    uint64_t blob_start = kp_blob_va;
    uint64_t blob_size;
    uint64_t alloc_size;
    void *copy;

    if (!alloc) return 0;

    /* .bss is not part of the injected file, so the copy is sized to cover it
     * too; module_alloc() memory is zeroed, which is what .bss needs. */
    blob_size = (uint64_t)kp_x86_off_bss_end();
    if (!blob_size || blob_size > (1u << 20)) return 0;
    alloc_size = ((blob_size + 0xfff) & ~0xfffull) + 0x1000;

    copy = alloc(alloc_size);
    if (!copy) return 0;

    lib_memcpy(copy, (const void *)blob_start, blob_size);

    /* module_alloc() hands back pages that are mapped executable only after the
     * module loader marks them so; with STRICT_MODULE_RWX the fresh vmalloc area
     * is NX, and executing the copy would fault.  set_memory_x() is what the
     * loader itself uses. */
    if (set_x && set_x((unsigned long)copy, (int)(alloc_size >> 12))) {
        kp_log("cannot set_memory_x\n");
        return 0;
    }

    kp_log("relocated %llx -> %llx (%llx)\n", blob_start, (uint64_t)copy, blob_size);
    return (uint64_t)copy + (uint64_t)kp_x86_off_reinit();
}

static void kp_x86_activate(void)
{
    hook_mem_add(blob_addr(kp_x86_off_hook_pool()), KP_X86_HOOK_POOL_SIZE);
    kp_install_supercall();
}

/* ---- phase 1 ------------------------------------------------------------ */

void __attribute__((section(".text.start"))) kpimg_x86_start(void)
{
    setup_header_t *header;
    setup_preset_t *preset;
    /* KP_MAGIC is a 6-character literal while MAGIC_LEN is 8, so the comparison
     * has to run against a zero-padded copy. */
    char magic[MAGIC_LEN] = KP_MAGIC;
    uint64_t rest_init;

    x86_serial_init();
    x86_serial_puts("bootstrap\n");

    kp_blob_va = kp_x86_here() - (uint64_t)kp_x86_off_here();
    header = (setup_header_t *)blob_addr(0);
    preset = (setup_preset_t *)blob_addr(sizeof(setup_header_t));

    if (lib_memcmp(header->magic, magic, MAGIC_LEN) || !(header->config_flags & CONFIG_FLAG_X86_64)) goto bad;
    if (preset->kallsyms_lookup_name_offset <= 0) goto bad;

    kp_flat_base_va = kp_blob_va - (uint64_t)preset->setup_offset;
    kp_kallsyms_lookup_name = (void *)(kp_flat_base_va + (uint64_t)preset->kallsyms_lookup_name_offset);

    if (x86_symbol_init()) goto bad;
    if (ksym_addr(X86_SYM_VSNPRINTF)) kp_vsnprintf = (void *)ksym_addr(X86_SYM_VSNPRINTF);
    if (ksym_addr(X86_SYM_PRINTK)) kp_printk = (void *)ksym_addr(X86_SYM_PRINTK);
    printk = kp_printk;

    link_base_addr = kp_blob_va;
    runtime_base_addr = kp_blob_va;
    kpver = VERSION(header->kp_version.major, header->kp_version.minor, header->kp_version.patch);
    kver = VERSION(preset->kernel_version.major, preset->kernel_version.minor, preset->kernel_version.patch);

    kp_log("blob=%llx flat=%llx ksym=%llx\n", kp_blob_va, kp_flat_base_va,
           (uint64_t)kp_kallsyms_lookup_name);
    kp_log("kver %x.%x.%x kp %x.%x.%x\n", preset->kernel_version.major, preset->kernel_version.minor,
           preset->kernel_version.patch, header->kp_version.major, header->kp_version.minor,
           header->kp_version.patch);

    /* Phase 2: redirect rest_init.  Its first five bytes are the ftrace NOP, so
     * the entry can be overwritten with a jmp without relocating anything, and
     * execution resumes at rest_init+5 afterwards. */
    rest_init = ksym("rest_init");
    if (!rest_init) {
        kp_log("no rest_init\n");
        goto live_now;
    }
    {
        uint64_t entry = blob_addr(kp_x86_off_phase2());
        int64_t disp = (int64_t)entry - (int64_t)(rest_init + 5);
        uint8_t patch[5];

        if (disp < -2147483647 - 1 || disp > 2147483647) {
            kp_log("rest_init out of reach\n");
            goto live_now;
        }
        patch[0] = 0xe9;
        for (int i = 0; i < 4; i++) patch[1 + i] = (uint8_t)((uint64_t)disp >> (8 * i));
        if (kp_text_write((void *)rest_init, patch, sizeof(patch))) {
            kp_log("cannot patch rest_init\n");
            goto live_now;
        }
        kp_phase2_resume = rest_init + 5;
        kp_log("rest_init %llx -> %llx\n", rest_init, entry);
    }
    return;

live_now:
    /* No rest_init: run the runtime from where the payload already is.  Hooks
     * still work until mark_rodata_ro(), which is enough for the boot log. */
    kp_log("phase 1 only\n");
    kp_x86_activate();
    return;

bad:
    x86_serial_puts("bad preset\n");
}

/* ---- phase 2 ------------------------------------------------------------ */

/* Entry used when the payload has just been copied to its permanent home.  It
 * re-establishes kp_blob_va for the copy and then runs the normal init, which
 * installs every hook from there. */
void kpimg_x86_reinit(void)
{
    uint64_t saved_kallsyms = (uint64_t)kp_kallsyms_lookup_name;
    uint64_t saved_vsnprintf = (uint64_t)kp_vsnprintf;
    uint64_t saved_printk = (uint64_t)kp_printk;

    kp_blob_va = kp_x86_here() - (uint64_t)kp_x86_off_here();
    kp_relocated = 1;

    /* The resolved pointers are absolute kernel addresses and stay valid; only
     * the payload's own globals moved. */
    kp_kallsyms_lookup_name = (void *)saved_kallsyms;
    kp_vsnprintf = (void *)saved_vsnprintf;
    kp_printk = (void *)saved_printk;
    printk = kp_printk;

    link_base_addr = kp_blob_va;
    runtime_base_addr = kp_blob_va;

    kp_log("runtime at %llx\n", kp_blob_va);

    kp_x86_activate();

    kp_log("ready\n");
}

void kpimg_x86_phase2(void)
{
    uint64_t entry;

    if (kp_relocated) return;

    kp_log("phase2 %llx\n", kp_phase2_resume - 5);
    kp_log(KERNEL_PATCH_BANNER);

    /* From here on everything is installed from the relocated copy, because the
     * original location stops being executable at mark_rodata_ro(). */
    entry = kp_relocate_payload();
    if (entry) {
        ((void (*)(void))entry)();
        return;
    }

    kp_log("no relocation\n");
    kp_x86_activate();
}