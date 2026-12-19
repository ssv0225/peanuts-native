// Synthetic ELF32 fixtures for the production loader's AArch32 relocation path.
// Covers RELATIVE (addend in the destination word), ABS32, GLOB_DAT, JUMP_SLOT,
// local/global definitions, cross-module symbols, weak-zero binding, forced
// takeover and HLE/Vulkan token relocation, plus the Thumb index lookup.
#include "../loader.c"
#include <assert.h>
#include <stddef.h>
#include <sys/mman.h>

struct dm_flags g_flag;
uint64_t now_ns(void) { return 0; }
void gate_register(uint64_t ret_addr, const char *kind, int arg, uint64_t orig) { (void)ret_addr; (void)kind; (void)arg; (void)orig; }
void hlecount_seal(void) {}
void *hlecount_wrap(const char *kind, const char *name, void *fn) { (void)kind; (void)name; return fn; }
static uint64_t dummy_import;
uint64_t resolve_import(module_t *m, const char *name) { (void)m; (void)name; return (uint64_t)&dummy_import; }
int hle_implements(const char *name) { (void)name; return 0; }
int svc_nro_deactivate(module_t *m) { m->loaded = 0; return 1; }

typedef struct {
    Elf32_Sym sym[8];
    char names[64];
    uint32_t name_next;
    Elf32_Dyn dyn[8];
    Elf32_Rel rel[8];
    Elf32_Rel jmp[8];
    uint32_t data[16];
} fx_t;

static module_t mods[2];
static module_t *loaded[2];

static void setup_module(module_t *m, fx_t *f, const char *name, uint32_t gbase) {
    memset(f, 0, sizeof *f);
    memset(m, 0, sizeof *m);
    m->is_arm32 = 1;
    m->guest_base32 = gbase;
    m->base = (uint8_t *)f;
    m->size = sizeof *f;
    strcpy(m->name, name);
    m->symtab32 = f->sym;
    m->strtab = f->names;
    m->dyn32 = f->dyn;
    m->loaded = 1;
}

static void finish_module(module_t *m, fx_t *f, unsigned nsym, unsigned nrel, unsigned njmp) {
    m->nsym = nsym;
    f->dyn[0] = (Elf32_Dyn){ .d_tag = DT_REL, .d_un.d_ptr = (uint32_t)offsetof(fx_t, rel) };
    f->dyn[1] = (Elf32_Dyn){ .d_tag = DT_RELSZ, .d_un.d_val = nrel * (uint32_t)sizeof(Elf32_Rel) };
    f->dyn[2] = (Elf32_Dyn){ .d_tag = DT_JMPREL, .d_un.d_ptr = (uint32_t)offsetof(fx_t, jmp) };
    f->dyn[3] = (Elf32_Dyn){ .d_tag = DT_PLTRELSZ, .d_un.d_val = njmp * (uint32_t)sizeof(Elf32_Rel) };
    build_symhash(m);
}

static void set_sym(fx_t *f, unsigned i, const char *name, uint32_t value, uint8_t bind, uint16_t shndx) {
    f->sym[i].st_name = f->name_next;
    strcpy(f->names + f->name_next, name);
    f->name_next += (uint32_t)strlen(name) + 1;
    f->sym[i].st_value = value;
    f->sym[i].st_size = 4;
    f->sym[i].st_info = (uint8_t)(bind << 4 | 1);
    f->sym[i].st_shndx = shndx;
}

static Elf32_Rel reloc(uint32_t off, unsigned sym, unsigned type) {
    return (Elf32_Rel){ .r_offset = off, .r_info = (uint32_t)(sym << 8 | type) };
}

int main(void) {
    // A small host window is enough: the fixture only needs guest virtual bases
    // (0x00400000 and 0x00800000) to fit and addresses to subtract the window base.
    g_guest32_base = mmap(NULL, 0x01000000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(g_guest32_base != MAP_FAILED);
    fx_t *a = (fx_t *)(g_guest32_base + 0x00400000);
    fx_t *b = (fx_t *)(g_guest32_base + 0x00800000);
    setup_module(&mods[0], a, "main", 0x00400000);
    setup_module(&mods[1], b, "sdk", 0x00800000);
    // names: NUL then symbols; set_sym finds the next empty byte.
    a->names[0] = 0; b->names[0] = 0;
    set_sym(a, 1, "shared", 0x100, 1, 1);
    set_sym(a, 2, "local", 0x104, STB_LOCAL, 1);
    set_sym(a, 3, "ext", 0, 1, 0);
    set_sym(a, 4, "forced_sym", 0, 1, 0);
    set_sym(a, 5, "hle_sym", 0, 1, 0);
    set_sym(a, 6, "weak_missing", 0, STB_WEAK, 0);
    set_sym(a, 7, "vkToken", 0, 1, 0);
    set_sym(b, 1, "ext", 0x200, 1, 1);
    set_sym(b, 2, "shared", 0, 1, 0);
    set_sym(b, 3, "hle_sym", 0, 1, 0);
    set_sym(b, 4, "forced_sym", 0x300, 1, 1);
    // Module A: RELATIVE, ABS32 (self + addend), weak zero, GLOB_DAT cross-module,
    // JUMP_SLOT HLE, forced takeover over sdk's definition, HLE/Vulkan token.
    uint32_t a_data = (uint32_t)offsetof(fx_t, data);
    a->data[0] = 0x20;
    a->data[1] = 4;
    a->data[2] = 0x40;
    a->data[3] = 0;
    a->data[4] = 0;
    a->data[5] = 0;
    a->data[6] = 0;
    a->rel[0] = reloc(a_data + 0 * 4, 0, R_ARM_RELATIVE);
    a->rel[1] = reloc(a_data + 1 * 4, 1, R_ARM_ABS32);
    a->rel[2] = reloc(a_data + 2 * 4, 6, R_ARM_ABS32);
    a->rel[3] = reloc(a_data + 3 * 4, 3, R_ARM_GLOB_DAT);
    a->rel[4] = reloc(a_data + 6 * 4, 7, R_ARM_GLOB_DAT);
    a->jmp[0] = reloc(a_data + 4 * 4, 5, R_ARM_JUMP_SLOT);
    a->jmp[1] = reloc(a_data + 5 * 4, 4, R_ARM_JUMP_SLOT);
    finish_module(&mods[0], a, 8, 5, 2);
    // Module B: cross-module GLOB_DAT back to main, RELATIVE with destination addend,
    // ABS32 to its own definition, JUMP_SLOT to HLE, local symbol.
    b->data[0] = 0x30;
    b->data[1] = 0;
    b->data[2] = 0;
    b->data[3] = 0;
    b->data[4] = 0x8;
    b->rel[0] = reloc(a_data + 0, 0, R_ARM_RELATIVE);
    b->rel[1] = reloc(a_data + 4, 2, R_ARM_GLOB_DAT);
    b->rel[2] = reloc(a_data + 8, 1, R_ARM_ABS32);
    b->rel[3] = reloc(a_data + 16, 1, R_ARM_ABS32);
    b->jmp[0] = reloc(a_data + 12, 3, R_ARM_JUMP_SLOT);
    finish_module(&mods[1], b, 5, 4, 1);
    loaded[0] = &mods[0]; loaded[1] = &mods[1];
    g_loaded = loaded; g_nloaded = 2;
    g_mod = mods; g_nmod = 2;

    assert(module_sym(&mods[1], "ext") == (uint8_t *)b + 0x200);
    assert(module_sym(&mods[0], "local") == (uint8_t *)a + 0x104);
    assert(module_sym(&mods[0], "ext") == NULL);

    relocate32(&mods[0]);
    relocate32(&mods[1]);
    uint32_t gA = 0x00400000, gB = 0x00800000;
    assert(a->data[0] == gA + 0x20);
    assert(a->data[1] == 4 + gA + 0x100);
    assert(a->data[2] == 0x40);
    assert(a->data[3] == gB + 0x200);
    assert(a->data[4] == 0x08000008u);
    assert(a->data[5] == 0x08000004u);
    assert(a->data[6] == 0x0800000cu);
    assert(b->data[0] == gB + 0x30);
    assert(b->data[1] == gA + 0x100);
    assert(b->data[2] == gB + 0x200);
    assert(b->data[3] == 0x08000008u);
    assert(b->data[4] == 0x8 + gB + 0x200);

    // Thumb index: dense table then sorted odd PC -> translated offset pairs.
    fx_t *idxmod = (fx_t *)(g_guest32_base + 0x00c00000);
    memset(idxmod, 0, sizeof *idxmod);
    module_t im = {0};
    strcpy(im.name, "thumb");
    uint8_t *code = (uint8_t *)idxmod + 0x100;
    uint32_t hdr[4] = { ARM32_TR_MAGIC, ARM32_TR_VERSION, 8, 0x20 };
    uint32_t body[4] = { 0, 0, 5, 0x10 };
    uint8_t file[16 + sizeof body]; memcpy(file, hdr, 16); memcpy(file + 16, body, sizeof body);
    arm32_index(&im, 0x00c00000, 0x10000, code, 0x100, file, sizeof file);
    assert(im.arm32_desc.guest_base == 0x00c00000 && im.arm32_desc.text_size == 8 && im.arm32_desc.thumb_count == 1);
    assert(arm32_thumb_target(&im.arm32_desc, 0x00c00005) == code + 0x10);
    assert(arm32_thumb_target(&im.arm32_desc, 0x00c00001) == NULL);
    assert(arm32_thumb_target(&im.arm32_desc, 0x00c00004) == NULL);

    munmap(g_guest32_base, 0x01000000);
    puts("ARM32 ELF32 relocation fixtures and Thumb index: OK");
    return 0;
}
