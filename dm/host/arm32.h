// Shared ABI and runtime context for AOT-translated 32-bit ARM (AArch32) Switch modules.
// Guest 32-bit addresses [0, 4 GiB) live inside a reserved 4 GiB host window (g_guest32_base, held in x28).
// Translated AArch64 code runs on the host stack while guest sp is w13 (offset in g_guest32_base).
#pragma once
#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>
#endif

// Synthetic 32-bit guest address ranges (unmapped PROT_NONE inside g_guest32_base)
// HLE32 trampolines: slot k -> ARM32_HLE_BASE + k * 4 (up to 65536 slots in 256 KiB; 1 MiB reserved).
// arm32_entry.S hardcodes this range and the sentinel, so the whole 16 MiB window stays reserved.
#define ARM32_HLE_BASE         0x08000000u
#define ARM32_HLE_END          0x08100000u
#define ARM32_HLE_RESERVE_END  0x09000000u
#define ARM32_HLE_MAX_SLOTS    65536u
// Sentinel LR placed by arm32_call(): jumping here exits back to the C host caller
#define ARM32_RETURN_SENTINEL  0x08FFFFFCu

// Guest 32-bit address space bounds inside [g_guest32_base, g_guest32_base + 4 GiB)
#define ARM32_GUEST_MIN        0x00400000u   // low guard below the first guest mapping
#define ARM32_GUEST_TOP        0xFE000000u   // 32 MiB top guard below 4 GiB (avoids 32-bit wrap)
#define ARM32_MOD_ALIGN        0x00010000u   // module bases and image sizes are 64 KiB aligned
#define ARM32_SMALL_MOD_START  0x00400000u
#define ARM32_SMALL_MOD_END    0x08000000u   // HLE window starts here: 124 MiB capacity in the legacy layout
#define ARM32_LARGE_MOD_START  ARM32_HLE_RESERVE_END
#define ARM32_TLS_SIZE         0x01000000u   // guest TLS / ThreadLocalRegion pool (16 MiB)
#define ARM32_AUX_SIZE         0x05000000u   // guest scratch/argv/env/movie input allocations (80 MiB)
#define ARM32_STACK_SIZE       0x10000000u   // host synthetic stack region (256 MiB)
#define ARM32_MAIN_STACK_COMMIT 0x00400000u  // first 4 MiB of the main thread stack are committed
#define ARM32_MIRROR_SIZE      0x03000000u   // dedicated host-blob mirror pool (shared fonts), 48 MiB
#define ARM32_MIRROR_START     (ARM32_GUEST_TOP - ARM32_MIRROR_SIZE)

// Horizon AArch32 address-space constants (Atmosphere KAddressSpaceInfo / svc_memory_map.hpp):
// AddressSpace32Bit has a 1 GiB heap region and a 1 GiB alias region and a 1 GiB process memory limit;
// AddressSpace32BitNoReserved gives the alias region's 1 GiB to the heap (2 GiB heap region, no alias)
// and raises the process memory limit to 2 GiB. Both have a 1 GiB map-small code region [2 MiB, 1 GiB).
#define ARM32_ADDRSPACE_32BIT          0u
#define ARM32_ADDRSPACE_32BIT_NOALIAS  2u
#define ARM32_HORIZON_HEAP32_SIZE      0x40000000u
#define ARM32_HORIZON_ALIAS32_SIZE     0x40000000u
#ifndef __ASSEMBLER__
static inline uint64_t arm32_process_memory_cap(uint32_t addr_space) {
    return addr_space == ARM32_ADDRSPACE_32BIT_NOALIAS
        ? (uint64_t)ARM32_HORIZON_HEAP32_SIZE + ARM32_HORIZON_ALIAS32_SIZE
        : (uint64_t)ARM32_HORIZON_HEAP32_SIZE;
}
static inline uint32_t arm32_alias_region_size(uint32_t addr_space) {
    return addr_space == ARM32_ADDRSPACE_32BIT_NOALIAS ? 0u : ARM32_HORIZON_ALIAS32_SIZE;
}
static inline uint32_t arm32_heap_region_size(uint32_t addr_space) {
    return addr_space == ARM32_ADDRSPACE_32BIT_NOALIAS
        ? ARM32_HORIZON_HEAP32_SIZE + ARM32_HORIZON_ALIAS32_SIZE
        : ARM32_HORIZON_HEAP32_SIZE;
}
#endif

// Lay out the regions for a given total AArch32 module image span (sum of each image rounded to 64 KiB)
// and NPDM address-space type (0 = 32-bit, 2 = 32-bit without alias). Small module sets keep the legacy
// fixed module base 0x00400000. Larger sets start after the reserved HLE window, reuse the low hole for
// TLS/AUX, and place stack, alias (if the address space has one) and heap after the modules. The heap
// region has Horizon's size for the address-space type: 1 GiB for 32-bit, 2 GiB for 32-bit without alias
// (the alias region's 1 GiB moves to the heap, and the alias region is empty). The host-blob mirror pool
// sits just below the top guard, outside every other region; the heap region must end at or below it.
// 0 = fitted, -1 = module images or the derived regions do not fit inside the 4 GiB window.
#ifndef __ASSEMBLER__
typedef struct arm32_layout {
    uint32_t mod_start, mod_end;      // reserved module image range [mod_start, mod_end)
    uint32_t tls_start, tls_size;
    uint32_t aux_start, aux_size;
    uint32_t stack_start, stack_size;
    uint32_t alias_start, alias_size;
    uint32_t heap_start, heap_size;
    uint32_t mirror_start, mirror_size; // host-to-guest blob mirror pool (shared fonts)
} arm32_layout_t;

#define ARM32_LAYOUT_SMALL_INIT { \
    0x00400000u, 0x08000000u, \
    0x0A000000u, 0x01000000u, \
    0x0B000000u, 0x05000000u, \
    0x10000000u, 0x10000000u, \
    0x20000000u, 0x10000000u, \
    0x30000000u, 0xCB000000u, \
    0xFB000000u, 0x03000000u }

static inline int arm32_layout_validate(const arm32_layout_t *l) {
    if (!l || l->mod_end <= l->mod_start) return -1;
    struct { uint32_t s, n; } r[8] = {
        { l->mod_start, l->mod_end - l->mod_start },
        { l->tls_start, l->tls_size },
        { l->aux_start, l->aux_size },
        { ARM32_HLE_BASE, ARM32_HLE_RESERVE_END - ARM32_HLE_BASE },
        { l->stack_start, l->stack_size },
        { l->alias_start, l->alias_size },   // empty for a 32-bit no-alias address space
        { l->heap_start, l->heap_size },
        { l->mirror_start, l->mirror_size },
    };
    for (int i = 0; i < 8; i++) {
        if (!r[i].n) {
            if (i == 5) continue;   // alias may be absent (NPDM address space type 2)
            return -1;
        }
        if (r[i].s < ARM32_GUEST_MIN) return -1;
        uint64_t e = (uint64_t)r[i].s + r[i].n;
        if (e > ARM32_GUEST_TOP) return -1;
    }
    if (l->alias_start < ARM32_GUEST_MIN || l->alias_start > ARM32_GUEST_TOP) return -1;
    for (int i = 0; i < 8; i++) {
        if (!r[i].n) continue;
        uint64_t a0 = r[i].s, a1 = a0 + r[i].n;
        for (int j = i + 1; j < 8; j++) {
            if (!r[j].n) continue;
            uint64_t b0 = r[j].s, b1 = b0 + r[j].n;
            if (a0 < b1 && b0 < a1) return -1;
        }
    }
    return 0;
}

static inline int arm32_layout_compute(uint32_t module_bytes, uint32_t addr_space, arm32_layout_t *l) {
    if (!l) return -1;
    uint32_t alias_size = arm32_alias_region_size(addr_space);
    uint32_t heap_size = arm32_heap_region_size(addr_space);
    if (module_bytes <= ARM32_SMALL_MOD_END - ARM32_SMALL_MOD_START) {
        arm32_layout_t t = ARM32_LAYOUT_SMALL_INIT;
        t.alias_size = alias_size;
        t.heap_start = t.alias_start + alias_size;
        t.heap_size = heap_size;
        if ((uint64_t)t.heap_start + t.heap_size > ARM32_MIRROR_START) return -1;
        *l = t;
        return arm32_layout_validate(l);
    }
    uint64_t mod_end = (uint64_t)ARM32_LARGE_MOD_START + module_bytes;
    mod_end = (mod_end + ARM32_MOD_ALIGN - 1u) & ~(uint64_t)(ARM32_MOD_ALIGN - 1u);
    if (mod_end > ARM32_GUEST_TOP) return -1;
    uint64_t stack = mod_end;
    uint64_t alias = stack + ARM32_STACK_SIZE;
    uint64_t heap = alias + alias_size;
    if (heap + heap_size > ARM32_MIRROR_START) return -1;
    l->mod_start = ARM32_LARGE_MOD_START;
    l->mod_end = (uint32_t)mod_end;
    l->tls_start = ARM32_GUEST_MIN;
    l->tls_size = ARM32_TLS_SIZE;
    l->aux_start = l->tls_start + l->tls_size;
    l->aux_size = ARM32_AUX_SIZE;
    l->stack_start = (uint32_t)stack;
    l->stack_size = ARM32_STACK_SIZE;
    l->alias_start = (uint32_t)alias;
    l->alias_size = alias_size;
    l->heap_start = (uint32_t)heap;
    l->heap_size = heap_size;
    l->mirror_start = ARM32_MIRROR_START;
    l->mirror_size = ARM32_MIRROR_SIZE;
    return arm32_layout_validate(l);
}
#endif

// Header at offset 0 of a .tr.idx file
#define ARM32_TR_MAGIC         0x32335241u   // "AR32"
#define ARM32_TR_VERSION       1u

// Per-module descriptor for fast indirect branch lookup: g_arm32_mod_dir[pc >> 16]
#ifndef __ASSEMBLER__
typedef struct arm32_mod_desc {
    uint32_t guest_base;     // +0x00: 32-bit guest load base (64 KiB aligned)
    uint32_t text_size;      // +0x04: byte size of original .text
    uint8_t *tr_base;        // +0x08: host RX pointer to translated AArch64 code
    const uint32_t *tr_off;  // +0x10: byte offsets into tr_base, indexed by (guest_text_off >> 2)
    const char *name;        // +0x18: module name
    uint32_t image_size;     // +0x20: total mapped ELF32 image size (including bss)
    uint32_t thumb_count;    // +0x24: sorted (odd guest offset, translated offset) pairs after tr_off
} arm32_mod_desc_t;

// Thumb PCs include the state bit. Keep the dense ARM lookup unchanged.
static inline uint8_t *arm32_thumb_target(const arm32_mod_desc_t *d, uint32_t pc) {
    if (!d || !(pc & 1) || pc - d->guest_base >= d->text_size) return NULL;
    const uint32_t *pairs = d->tr_off + d->text_size / 4;
    uint32_t lo = 0, hi = d->thumb_count, key = pc - d->guest_base;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (pairs[2 * mid] == key) return d->tr_base + pairs[2 * mid + 1];
        if (pairs[2 * mid] < key) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}
#endif

// Per-thread CPU state (pointer held in x19 during translated execution).
// Offsets are relied on by arm32_xlate.c and arm32_entry.S; verified by _Static_assert.
#define ARM32_CTX_R_OFF          0x00
#define ARM32_CTX_NZCV_OFF       0x40
#define ARM32_CTX_QGE_OFF        0x44
#define ARM32_CTX_FPSCR_NZCV_OFF 0x48
#define ARM32_CTX_FPSCR_OFF      0x4C
#define ARM32_CTX_TLS32_OFF      0x50
#define ARM32_CTX_TPIDRURW_OFF   0x54
#define ARM32_CTX_V_OFF          0x60
#define ARM32_CTX_SVC_TRAMP_OFF  0x160
#define ARM32_CTX_FB_TRAMP_OFF   0x168
#define ARM32_CTX_CNT_TRAMP_OFF  0x170
#define ARM32_CTX_HLE_TRAMP_OFF  0x178
#define ARM32_CTX_MOD_DIR_OFF    0x180
#define ARM32_CTX_GBASE_OFF      0x188
#define ARM32_CTX_HOST_SP_OFF    0x190
#define ARM32_CTX_CALL_LR_OFF    0x198

#ifndef __ASSEMBLER__
typedef struct arm32_ctx {
    uint32_t r[16];            // +0x00: r0..r14, r15 (pc on trap/svc/hle)
    uint32_t nzcv;             // +0x40: AArch64 NZCV bits [31:28]
    uint32_t q_ge;             // +0x44: CPSR Q (bit 27) and GE[3:0] (bits 19:16)
    uint32_t fpscr_nzcv;       // +0x48: VFP FPSCR NZCV bits [31:28]
    uint32_t fpscr;            // +0x4C: full FPSCR
    uint32_t tls32;            // +0x50: guest 32-bit TPIDRURO (Horizon TLR)
    uint32_t tpidrurw;         // +0x54: guest 32-bit TPIDRURW
    uint32_t pad0[2];          // +0x58
#define ARM32_CTX_PROBE_LR_OFF  0x58   // pad0[0]: the execution probe saves the guest lr here (arm32_xlate --probe)
    uint8_t  v[16 * 16];       // +0x60: q0..q15 (16-byte aligned)
    void    *svc_tramp;        // +0x160
    void    *fallback_tramp;   // +0x168
    void    *cntpct_tramp;     // +0x170
    void    *hle_tramp;        // +0x178
    void    *mod_dir;          // +0x180
    uint8_t *guest_base;       // +0x188
    uint64_t host_sp_save;     // +0x190
    uint64_t call_lr;          // +0x198
} arm32_ctx_t;

_Static_assert(offsetof(arm32_ctx_t, r) == ARM32_CTX_R_OFF, "r");
_Static_assert(offsetof(arm32_ctx_t, nzcv) == ARM32_CTX_NZCV_OFF, "nzcv");
_Static_assert(offsetof(arm32_ctx_t, q_ge) == ARM32_CTX_QGE_OFF, "q_ge");
_Static_assert(offsetof(arm32_ctx_t, fpscr_nzcv) == ARM32_CTX_FPSCR_NZCV_OFF, "fpscr_nzcv");
_Static_assert(offsetof(arm32_ctx_t, fpscr) == ARM32_CTX_FPSCR_OFF, "fpscr");
_Static_assert(offsetof(arm32_ctx_t, tls32) == ARM32_CTX_TLS32_OFF, "tls32");
_Static_assert(offsetof(arm32_ctx_t, tpidrurw) == ARM32_CTX_TPIDRURW_OFF, "tpidrurw");
_Static_assert(offsetof(arm32_ctx_t, v) == ARM32_CTX_V_OFF, "v");
_Static_assert(offsetof(arm32_ctx_t, svc_tramp) == ARM32_CTX_SVC_TRAMP_OFF, "svc_tramp");
_Static_assert(offsetof(arm32_ctx_t, fallback_tramp) == ARM32_CTX_FB_TRAMP_OFF, "fallback_tramp");
_Static_assert(offsetof(arm32_ctx_t, cntpct_tramp) == ARM32_CTX_CNT_TRAMP_OFF, "cntpct_tramp");
_Static_assert(offsetof(arm32_ctx_t, hle_tramp) == ARM32_CTX_HLE_TRAMP_OFF, "hle_tramp");
_Static_assert(offsetof(arm32_ctx_t, mod_dir) == ARM32_CTX_MOD_DIR_OFF, "mod_dir");
_Static_assert(offsetof(arm32_ctx_t, guest_base) == ARM32_CTX_GBASE_OFF, "guest_base");
_Static_assert(offsetof(arm32_ctx_t, host_sp_save) == ARM32_CTX_HOST_SP_OFF, "host_sp_save");
_Static_assert(offsetof(arm32_ctx_t, pad0) == ARM32_CTX_PROBE_LR_OFF, "probe lr scratch");   // translated code embeds 0x58

// Global 32-bit mode state (strong definitions in hle_arm32.c; weak no-op defaults for standalone host unit tests)
#ifdef DM_ARM32_IMPL
extern int g_is_arm32;
extern uint8_t *g_guest32_base;
extern arm32_mod_desc_t *g_arm32_mod_dir[65536];
int arm32_layout_init(uint32_t module_bytes);
const arm32_layout_t *arm32_layout_get(void);
void arm32_runtime_init(void);
void arm32_register_module(arm32_mod_desc_t *desc);
arm32_ctx_t *arm32_thread_ctx(void);
void arm32_thread_init(uint32_t stack_top32);
uint32_t arm32_alloc_aux(size_t size, size_t align);
uint32_t arm32_dup_str(const char *s);
uint32_t arm32_call(uint32_t fn_addr32, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3);
uint32_t arm32_call6(uint32_t fn_addr32, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1);
uint32_t arm32_call_ctx(arm32_ctx_t *ctx, uint32_t fn_addr32);
uint32_t arm32_hle_register(const char *name);
int arm32_hle_is_forced(const char *name);
int arm32_hle_implements(const char *name);
#else
__attribute__((weak)) int g_is_arm32;
__attribute__((weak)) uint8_t *g_guest32_base;
__attribute__((weak)) int arm32_layout_init(uint32_t module_bytes) { (void)module_bytes; return 0; }
__attribute__((weak)) const arm32_layout_t *arm32_layout_get(void) {
    static const arm32_layout_t legacy = ARM32_LAYOUT_SMALL_INIT;
    return &legacy;
}
__attribute__((weak)) void arm32_runtime_init(void) {}
__attribute__((weak)) void arm32_register_module(arm32_mod_desc_t *desc) { (void)desc; }
__attribute__((weak)) arm32_ctx_t *arm32_thread_ctx(void) { return NULL; }
__attribute__((weak)) void arm32_thread_init(uint32_t stack_top32) { (void)stack_top32; }
__attribute__((weak)) uint32_t arm32_alloc_aux(size_t size, size_t align) { (void)size; (void)align; return 0; }
__attribute__((weak)) uint32_t arm32_dup_str(const char *s) { (void)s; return 0; }
__attribute__((weak)) uint32_t arm32_call(uint32_t fn_addr32, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) { (void)fn_addr32; (void)r0; (void)r1; (void)r2; (void)r3; return 0; }
__attribute__((weak)) uint32_t arm32_call6(uint32_t fn_addr32, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1) { (void)fn_addr32; (void)r0; (void)r1; (void)r2; (void)r3; (void)s0; (void)s1; return 0; }
__attribute__((weak)) uint32_t arm32_call_ctx(arm32_ctx_t *ctx, uint32_t fn_addr32) { (void)ctx; (void)fn_addr32; return 0; }
__attribute__((weak)) uint32_t arm32_hle_register(const char *name) { (void)name; return 0; }
__attribute__((weak)) int arm32_hle_is_forced(const char *name) { (void)name; return 0; }
__attribute__((weak)) int arm32_hle_implements(const char *name) { (void)name; return 0; }
#endif

static inline void *arm32_ptr(uint32_t addr32) {
    return (addr32 && g_guest32_base) ? (void *)(g_guest32_base + (uint64_t)addr32) : NULL;
}

// arm32_ptr (above) converts any non-zero guest offset, which is what the translator and the
// bridges want: the guest's own faults belong to the guest and its in-range addresses are mapped
// before they are used. Host code that takes a guest POINTER from a calling convention cannot
// assume that. Galaxy passes an offset in the guard gap between the committed stack and the heap
// (guest +0x2d6b5000, inside the window and below ARM32_GUEST_TOP, so a bounds test alone misses
// it), and the host dereferenced it: SEGV_ACCERR, reported to the player as "Peanuts Native itself
// crashed". arm32_ptr_checked fails closed instead and names the caller, so a bad argument is a
// [RED] line with a guest-result error rather than a host crash.
//
// The test is against the host's own mappings, not the address bounds: the guard gaps inside the
// window are between bounds, and only mprotect knows them.
int arm32_range_is_mapped(uint32_t addr32, uint64_t len);

/** The host address of a guest buffer a calling convention handed the host, or NULL when any byte
 *  of [addr32, addr32+len) is not mapped; what went wrong is logged once per site. */
static inline void *arm32_ptr_checked(uint32_t addr32, uint64_t len, const char *what) {
    if (!addr32 || !g_guest32_base) return NULL;
    if (!arm32_range_is_mapped(addr32, len)) {
        extern void arm32_log_unmapped(uint32_t addr32, uint64_t len, const char *what);
        arm32_log_unmapped(addr32, len, what);
        return NULL;
    }
    return (void *)(g_guest32_base + (uint64_t)addr32);
}
static inline uint32_t arm32_addr(const void *host_ptr) {
    if (!host_ptr) return 0;
    uintptr_t off = (uintptr_t)host_ptr - (uintptr_t)g_guest32_base;
    return (uint32_t)off;
}

void arm32_enter(arm32_ctx_t *ctx, uint32_t entry_pc);
void arm32_dispatch_indirect(void);
void arm32_svc_trampoline(void);
void arm32_fallback_trampoline(void);
void arm32_cntpct_trampoline(void);
void arm32_hle_trampoline(void);
#endif
