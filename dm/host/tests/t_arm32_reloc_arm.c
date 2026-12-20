// Strong ARM32 runtime/bridge symbols for t_arm32_reloc.c (the production loader has these in hle_arm32.c).
#define DM_ARM32_IMPL 1
#include "../arm32.h"
#include <string.h>

int g_is_arm32 = 1;
uint8_t *g_guest32_base;
arm32_mod_desc_t *g_arm32_mod_dir[65536];

uint32_t arm32_hle_register(const char *name) {
    if (!strcmp(name, "hle_sym")) return 0x08000008u;
    if (!strcmp(name, "forced_sym")) return 0x08000004u;
    if (!strcmp(name, "vkToken")) return 0x0800000cu;
    return 0x08000ffcu;
}
int arm32_hle_is_forced(const char *name) { return !strcmp(name, "forced_sym"); }
int arm32_hle_implements(const char *name) { return !strcmp(name, "hle_sym") || !strcmp(name, "forced_sym") || !strcmp(name, "vkToken"); }

// Definitions for symbols the rest of loader.c refers to even when the test only calls relocate32 (the linker may keep them).
void arm32_runtime_init(void) {}
void arm32_register_module(arm32_mod_desc_t *desc) {
    if (!desc) return;
    uint32_t first = desc->guest_base >> 16, last = (desc->guest_base + desc->text_size - 1u) >> 16;
    for (uint32_t p = first; p <= last; p++) g_arm32_mod_dir[p] = desc;
}
arm32_ctx_t *arm32_thread_ctx(void) { return NULL; }
void arm32_thread_init(uint32_t stack_top32) { (void)stack_top32; }
uint32_t arm32_alloc_aux(size_t size, size_t align) { (void)size; (void)align; return 0; }
uint32_t arm32_dup_str(const char *s) { (void)s; return 0; }
uint32_t arm32_call(uint32_t fn_addr32, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) { (void)fn_addr32; (void)r0; (void)r1; (void)r2; (void)r3; return 0; }
uint32_t arm32_call6(uint32_t fn_addr32, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1) { (void)fn_addr32; (void)r0; (void)r1; (void)r2; (void)r3; (void)s0; (void)s1; return 0; }
uint32_t arm32_call_ctx(arm32_ctx_t *ctx, uint32_t fn_addr32) { (void)ctx; (void)fn_addr32; return 0; }

#if defined(__ANDROID__)
// The loader's Android path asks the A32 Vulkan host glue before cross-module/HLE fallback; this test has no Vulkan adapter.
int vka_a32_host_ensure(void) { return 0; }
uint32_t vka_a32_host_import_token(const char *name) { (void)name; return 0; }
#endif
