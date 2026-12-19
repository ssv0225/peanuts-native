// Multi-module loading (playing the role of Horizon's rtld): mapping, claiming thread slots, gate registration, cross-module relocation, take-over by name, segment permissions.
// The code area (original text and patch area) is set to read-only+execute as soon as it is copied in, and from then on the loader only writes data: on iOS these two blocks must be embedded as is as signed code segments.
#include <pthread.h>
#include "dm.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include "hle.h"
#ifdef __ANDROID__
#include "../gfx/vk_android/vk_android.h"   // PEANUTS: AArch32 guest-Vulkan adapter imports
#endif

module_t *g_mod;
int g_nmod;
// Stable module addresses live in g_mod; lookup order follows activation, including unload/reload.
static module_t **g_loaded; static int g_nloaded, g_mod_capacity;
static pthread_rwlock_t g_modules_mu = PTHREAD_RWLOCK_INITIALIZER;
#if PLAT_APPLE
pthread_key_t g_key18, g_keytls, g_keytlr, g_keygate;   // the thread slots (plat_apple.h)
#endif
enum { KEY_K18 = PLAT_SLOT_K18, KEY_KTLS = PLAT_SLOT_KTLS, KEY_KTLR = PLAT_SLOT_KTLR, KEY_KGATE = PLAT_SLOT_KGATE, KEY_N = PLAT_SLOT_N };

uint64_t resolve_import(module_t *m, const char *name);
int hle_implements(const char *name);
void gate_register(uint64_t ret_addr, const char *kind, int arg, uint64_t orig);

// K slot check: the main thread reaches the K18 slot through the key page entry the rewritten code reads (plat.h "Guest thread slots")
static void tsd_check(void) { plat_slot_check(*(uint64_t *)(g_mod[0].base + g_mod[0].key_page_off + g_mod[0].key_idx[KEY_K18] * 8)); }

static void build_symhash(module_t *m);
static void parse_dynamic(module_t *m) {
    uint32_t mod0 = *(uint32_t *)(m->base + 4);
    if (memcmp(m->base + mod0, "MOD0", 4)) die("%s: no MOD0", m->name);
    if (m->is_arm32) {
        int64_t bss_end = mod0 + (int64_t)*(const int32_t *)(m->base + mod0 + 12);
        if (bss_end > 0 && (uint64_t)bss_end <= m->size)
            m->guest_size = ((uint64_t)bss_end + 0xfff) & ~0xfffull;
        m->dyn32 = (const Elf32_Dyn *)(m->base + mod0 + *(int32_t *)(m->base + mod0 + 4));
        uint32_t hash_off = 0;
        for (const Elf32_Dyn *d = m->dyn32; d->d_tag; d++) switch (d->d_tag) {
            case DT_HASH: hash_off = d->d_un.d_ptr; break;
            case DT_SYMTAB: m->symtab32 = (const Elf32_Sym *)(m->base + d->d_un.d_ptr); break;
            case DT_STRTAB: m->strtab = (const char *)(m->base + d->d_un.d_ptr); break;
            case DT_INIT: m->init = d->d_un.d_ptr; break;
            case DT_FINI: m->fini = d->d_un.d_ptr; break;
            case DT_INIT_ARRAY: m->init_array = d->d_un.d_ptr; break;
            case DT_INIT_ARRAYSZ: m->init_arraysz = d->d_un.d_val; break;
        }
        if (hash_off) m->nsym = ((const uint32_t *)(m->base + hash_off))[1];
        else m->nsym = (unsigned)(((const uint8_t *)m->strtab - (const uint8_t *)m->symtab32) / sizeof(Elf32_Sym));
        build_symhash(m);
        return;
    }
    m->dyn = (const Elf64_Dyn *)(m->base + mod0 + *(int32_t *)(m->base + mod0 + 4));
    for (const Elf64_Dyn *d = m->dyn; d->d_tag; d++) switch (d->d_tag) {
        case DT_SYMTAB: m->symtab = (const Elf64_Sym *)(m->base + d->d_un.d_ptr); break;
        case DT_STRTAB: m->strtab = (const char *)(m->base + d->d_un.d_ptr); break;
        case DT_INIT: m->init = d->d_un.d_ptr; break;
        case DT_FINI: m->fini = d->d_un.d_ptr; break;
        case DT_INIT_ARRAY: m->init_array = d->d_un.d_ptr; break;
        case DT_INIT_ARRAYSZ: m->init_arraysz = d->d_un.d_val; break;
    }
    m->nsym = (unsigned)(((const uint8_t *)m->strtab - (const uint8_t *)m->symtab) / sizeof(Elf64_Sym));
    build_symhash(m);
}

static void *module_sym_linear(module_t *m, const char *name) {
    for (unsigned i = 1; i < m->nsym; i++) {
        const Elf64_Sym *s = &m->symtab[i];
        if (s->st_shndx && !strcmp(m->strtab + s->st_name, name)) return m->base + s->st_value;
    }
    return NULL;
}
// Symbol name hash table: inserted in ascending index order, not overwritten if the same name is already there ⇒ lookup results are identical, entry by entry, to a linear scan (the first defined symbol with that name).
// Of the 91–99 ms of ① host loading, relocation + forced take-over took 77–86 ms, mainly because every by-name relocation scanned the symbol tables of two modules linearly
static uint32_t sym_hash(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)*s++) * 16777619u; return h; }
static void build_symhash(module_t *m) {
    unsigned cap = 16; while (cap < m->nsym * 2) cap <<= 1;
    m->symh = calloc(cap, sizeof *m->symh); m->symh_mask = cap - 1;
    if (m->is_arm32) {
        for (unsigned i = 1; i < m->nsym; i++) {
            const Elf32_Sym *s = &m->symtab32[i]; if (!s->st_shndx) continue;
            const char *nm = m->strtab + s->st_name;
            for (unsigned j = sym_hash(nm) & m->symh_mask;; j = (j + 1) & m->symh_mask) {
                if (!m->symh[j]) { m->symh[j] = i; break; }
                if (!strcmp(m->strtab + m->symtab32[m->symh[j]].st_name, nm)) break;
            }
        }
        return;
    }
    for (unsigned i = 1; i < m->nsym; i++) {
        const Elf64_Sym *s = &m->symtab[i]; if (!s->st_shndx) continue;
        const char *nm = m->strtab + s->st_name;
        for (unsigned j = sym_hash(nm) & m->symh_mask;; j = (j + 1) & m->symh_mask) {
            if (!m->symh[j]) { m->symh[j] = i; break; }
            if (!strcmp(m->strtab + m->symtab[m->symh[j]].st_name, nm)) break;   // The same name already exists with a smaller index: keep that one
        }
    }
}
static unsigned long g_symchk_n, g_symchk_bad;
void *module_sym(module_t *m, const char *name) {
    if (m->is_arm32) {
        if (!m->symh) {
            for (unsigned i = 1; i < m->nsym; i++) {
                const Elf32_Sym *s = &m->symtab32[i];
                if (s->st_shndx && !strcmp(m->strtab + s->st_name, name)) return m->base + s->st_value;
            }
            return NULL;
        }
        for (unsigned j = sym_hash(name) & m->symh_mask; m->symh[j]; j = (j + 1) & m->symh_mask) {
            const Elf32_Sym *s = &m->symtab32[m->symh[j]];
            if (!strcmp(m->strtab + s->st_name, name)) return m->base + s->st_value;
        }
        return NULL;
    }
    unsigned long nq; (void)nq;
    if (!m->symh) return module_sym_linear(m, name);
    void *r = NULL;
    for (unsigned j = sym_hash(name) & m->symh_mask; m->symh[j]; j = (j + 1) & m->symh_mask) {
        const Elf64_Sym *s = &m->symtab[m->symh[j]];
        if (!strcmp(m->strtab + s->st_name, name)) { r = m->base + s->st_value; break; }
    }
    static int chk = -1; if (chk < 0) chk = getenv("DM_SYMCHECK") != NULL;
    if (chk) { void *l = module_sym_linear(m, name); g_symchk_n++; nq = g_symchk_n;
               if (l != r) { g_symchk_bad++; LOG("[RED] DM_SYMCHECK: %s in %s hash %p ≠ linear %p", name, m->name, r, l); } }
    return r;
}
static void *loaded_sym(const char *name) {   // caller holds g_modules_mu, or is doing startup relocation before guest threads run
    for (int i = 0; i < g_nloaded; i++) { void *p = module_sym(g_loaded[i], name); if (p) return p; }
    return NULL;
}
void *guest_sym(const char *name) {
    pthread_rwlock_rdlock(&g_modules_mu); void *p = loaded_sym(name); pthread_rwlock_unlock(&g_modules_mu);
    return p;
}
// For modules with the patch area before the base (patch_off < 0) addresses in the patch area count too, as for modules whose patch area follows the image (crash reports, the GC pause's "in guest code" test)
module_t *module_of(const void *p) {
    for (int i = 0; i < g_nmod; i++) {
        const uint8_t *b = g_mod[i].base;
        if ((const uint8_t *)p >= b && (const uint8_t *)p < b + g_mod[i].size) return &g_mod[i];
        if (g_mod[i].patch_off < 0 && (const uint8_t *)p >= b + g_mod[i].patch_off && (const uint8_t *)p < b + g_mod[i].patch_off + g_mod[i].patch_len) return &g_mod[i];
    }
    return NULL;
}

// Whether main or an NRO imports a symbol whose name starts with prefix (an undefined dynamic symbol: one the module calls but another module defines), for behaviour that
// follows what the game uses. The NROs count too, loaded or not: main may be only a boot stub that loads the game's code as an NRO (Mario Tennis Fever)
int dm_game_imports(const char *prefix) {
    size_t n = strlen(prefix);
    for (int i = 0; i < g_nmod; i++) if (g_mod[i].nro || !strcmp(g_mod[i].name, "main")) {
        module_t *m = &g_mod[i];
        if (m->is_arm32) {
            for (unsigned k = 1; k < m->nsym; k++) if (!m->symtab32[k].st_shndx && !strncmp(m->strtab + m->symtab32[k].st_name, prefix, n)) return 1;
        } else {
            for (unsigned k = 1; k < m->nsym; k++) if (!m->symtab[k].st_shndx && !strncmp(m->strtab + m->symtab[k].st_name, prefix, n)) return 1;
        }
    }
    return 0;
}

// SDK major version, from the version string the SDK's libraries keep in the sdk module's read-only data ("NintendoSDK_nnSdk-10_4_0"; SDK 12 spells it NintendoSdk_;
// Switch 2 SDKs name a variant first: "NintendoSdk_nnSdk-Generic_20_5_19", Donkey Kong Bananza).
// Behaviour that follows the SDK version is decided by it (the NVN API version, the shared-font layout), not by the game profile. 0 = no sdk module or no version string
int dm_sdk_major(void) {
    static int major = -1;
    if (major >= 0) return major;
    major = 0;
    for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "sdk")) {
        size_t lim = g_mod[i].is_arm32 ? g_mod[i].size : g_mod[i].key_page_off;
        const char *b = (const char *)g_mod[i].base + g_mod[i].ro_off, *e = (const char *)g_mod[i].base + lim;   // read-only data, data and bss
        for (const char *p = b; (p = memmem(p, (size_t)(e - p), "_nnSdk-", 7)); p += 7) {
            if (p - b < 11 || strncasecmp(p - 11, "NintendoSDK", 11)) continue;
            const char *v = p + 7;
            while (v < e && ((*v >= 'A' && *v <= 'Z') || (*v >= 'a' && *v <= 'z'))) v++;   // a variant name ("Generic") and its '_'
            if (v > p + 7 && v < e && *v == '_') v++;
            if (v < e && *v >= '0' && *v <= '9') { major = atoi(v); LOG("sdk: NintendoSDK nnSdk-%.20s (major %d)", p + 7, major); break; }
        }
    }
    if (!major) LOG("[RED] sdk: no SDK version string in the sdk module; SDK-dependent behaviour takes the newer SDKs' side");
    return major;
}

// Whether the sdk module was built for the Switch 2 ("Ounce"): its file system access log line names the build spec ("FS_ACCESS: { sdk_version: 20.5.19, spec: Ounce }";
// Switch 1 SDKs say "spec: NX"). The Switch 2's NVN (NVN2) reports another API version (hle_nvn.c nvn_api)
int dm_sdk_ounce(void) {
    static int ounce = -1;
    if (ounce >= 0) return ounce;
    ounce = 0;
    for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "sdk")) {
        size_t lim = g_mod[i].is_arm32 ? g_mod[i].size : g_mod[i].key_page_off;
        const char *b = (const char *)g_mod[i].base + g_mod[i].ro_off, *e = (const char *)g_mod[i].base + lim;
        if (memmem(b, (size_t)(e - b), "spec: Ounce", 11)) ounce = 1;
    }
    if (ounce) LOG("sdk: built for the Switch 2 (spec: Ounce)");
    return ounce;
}

// The constants NVN2's own nvnDeviceGetInteger answers: the driver is compiled into the game's sdk, and its API and GPU code versions move with the SDK (20.5.19: API 231.30, GPU code minor 17;
// 21.4.4: 231.39 and 20). Games check them: Splatoon Raiders requires minor >= 39 and otherwise creates no graphics system (main+0x31b86b0). The driver's switch over the items loads w0 with the
// major first, then jumps through a byte table: mov w0, #231 / adr / adrp + add (the table) / ldrb / add, lsl #2 / br, with cmp wN, #<last item> before it. A case that is a constant is mov w0, #v; b.
// Returns 1 with *out set when item has such a case; 0 for a case that reads something else (most items go through the driver's table lookup or read the GPU's description), or no such switch
// The switch is found once (pthread_once: several guest threads ask for device items at once, and a reader seeing found set before table and cases would read through null)
static const uint8_t *g_nvn2_table; static const uint32_t *g_nvn2_cases; static unsigned g_nvn2_last; static int g_nvn2_found;
static pthread_once_t g_nvn2_once = PTHREAD_ONCE_INIT;
static void nvn2_find_switch(void) {
    const uint8_t *table = NULL; const uint32_t *cases = NULL; unsigned last = 0; int found = 0;
    {
        for (int i = 0; i < g_nmod && !found; i++) if (!strcmp(g_mod[i].name, "sdk")) {
            const uint32_t *t = (const uint32_t *)g_mod[i].base; size_t n = g_mod[i].ro_off / 4;
            for (size_t p = 8; p + 9 < n && !found; p++) if (t[p] == 0x52801CE0) {   // mov w0, #231
                const uint8_t *tb = NULL; const uint32_t *adr = NULL; int lim = -1, ldrb = 0, br = 0;
                for (size_t q = p - 8; q <= p + 8; q++) {
                    uint32_t w = t[q];
                    if ((w & 0xFFC0001F) == 0x7100001F) lim = (w >> 10) & 0xFFF;   // cmp wN, #imm
                    else if ((w & 0x9F000000) == 0x90000000 && (t[q + 1] & 0xFFC00000) == 0x91000000) {   // adrp + add
                        int64_t pg = (int64_t)(((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)); if (pg & 0x100000) pg -= 0x200000;
                        tb = (const uint8_t *)(((uintptr_t)&t[q] & ~(uintptr_t)0xFFF) + (uintptr_t)(pg * 4096) + ((t[q + 1] >> 10) & 0xFFF));
                    } else if ((w & 0x9F000000) == 0x10000000) {   // adr
                        int64_t off = (int64_t)(((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)); if (off & 0x100000) off -= 0x200000;
                        adr = (const uint32_t *)((const char *)&t[q] + off);
                    } else if ((w & 0xFFE0FC00) == 0x38606800) ldrb = 1;   // ldrb wK, [xT, xI]
                    else if ((w & 0xFFFFFC1F) == 0xD61F0000) br = 1;       // br
                }
                if (!tb || !adr || lim <= 1 || !ldrb || !br) continue;
                const char *ro = (const char *)g_mod[i].base + g_mod[i].ro_off, *ro_end = (const char *)g_mod[i].base + g_mod[i].key_page_off;
                if ((const char *)tb < ro || (const char *)tb + lim >= ro_end) continue;
                table = tb; cases = adr; last = (unsigned)lim; found = 1;
            }
        }
        if (dm_sdk_ounce() && !found) LOG("[RED] sdk: NVN2's nvnDeviceGetInteger switch not found; the device answers the newest versions known");
    }
    g_nvn2_table = table; g_nvn2_cases = cases; g_nvn2_last = last; g_nvn2_found = found;
}
int dm_sdk_nvn2_item(unsigned item, int *out) {
    pthread_once(&g_nvn2_once, nvn2_find_switch);
    if (!g_nvn2_found || item > g_nvn2_last) return 0;
    const uint32_t *c = g_nvn2_cases + g_nvn2_table[item];
    if ((c[0] & 0xFFE0001F) != 0x52800000 || (c[1] & 0xFC000000) != 0x14000000) return 0;   // mov w0, #imm16; b
    *out = (int)((c[0] >> 5) & 0xFFFF);
    return 1;
}

// Cross-module symbol resolution: first look for a definition in the loaded modules, and only if not found hand over to HLE / stubs
static uint64_t resolve_sym(module_t *m, const char *name) {
    void *p = loaded_sym(name); if (p) return (uint64_t)p;
    return resolve_import(m, name);
}

// Forced take-over table (hle.h HLE_FORCE, the __DATA,swforce section): a hit overrides the definition inside the module
static const hle_force_ent *g_force; static unsigned g_nforce; static unsigned *g_force_hits;
static unsigned *g_fidx, g_fmask;   // name hash over the table: force_lookup runs for every named relocation, and each lookup used to strcmp its way through all 722 entries (the swhle table's scan is hashed the same way, hle.c)
static void force_init(void) {
    unsigned long sz; g_force = (const hle_force_ent *)plat_table("swforce", &sz);
    g_nforce = g_force ? (unsigned)(sz / sizeof *g_force) : 0;
    g_force_hits = calloc(g_nforce + 1, sizeof *g_force_hits);
    unsigned cap = 16; while (cap < g_nforce * 2) cap <<= 1;
    g_fidx = calloc(cap, sizeof *g_fidx); g_fmask = cap - 1;
    for (unsigned i = 0; i < g_nforce; i++)   // insertion doubles as the duplicate check (a wrong list must still fail loudly, at once)
        for (unsigned j = sym_hash(g_force[i].name) & g_fmask;; j = (j + 1) & g_fmask) {
            if (!g_fidx[j]) { g_fidx[j] = i + 1; break; }
            if (!strcmp(g_force[g_fidx[j] - 1].name, g_force[i].name)) die("duplicate entry in the forced takeover list: %s", g_force[i].name);
        }
}
static void *force_lookup(const char *name) {
#ifdef PN_AMIIBO   // PEANUTS: a game the player turned amiibo on for (PN_AMIIBO=1) gets dm/peanuts/peanuts_amiibo.c's nfc and nfp in place of hle_sdk16.c's; NULL for any other
    { void *peanuts_amiibo_force(const char *), *hlecount_wrap(const char *, const char *, void *); void *p = peanuts_amiibo_force(name); if (p) return hlecount_wrap("FORCE", name, p); }
#endif
    if (!g_fmask) return NULL;
    for (unsigned j = sym_hash(name) & g_fmask; g_fidx[j]; j = (j + 1) & g_fmask) {
        unsigned i = g_fidx[j] - 1;
        if (!strcmp(g_force[i].name, name)) {
            if (!g_force_hits[i]++ && g_flag.imports) LOG("force %s  (%s)", name, g_force[i].why);
            void *hlecount_wrap(const char *, const char *, void *); return hlecount_wrap("FORCE", name, g_force[i].fn);   // A counting stub when DM_HLECOUNT is set
        }
    }
    return NULL;
}
// Generic host: the list serves several games, so entries a game does not reference are only noted; with DM_FORCE_STRICT=1 it still fails loudly (for checking a mistyped list)
static void force_check(void) {
    unsigned unused = 0; int strict = getenv("DM_FORCE_STRICT") != NULL;
    for (unsigned i = 0; i < g_nforce; i++)
        if (!g_force_hits[i]) { if (strict || g_flag.imports) LOG("forced takeover entry with no reference at all: %s", g_force[i].name); unused++; }
    if (unused && strict) die("forced takeover list is wrong");
    LOG("force: %u entries hit, %u not referenced by this game", g_nforce - unused, unused);
}

// Read the rewriter table header (segment boundaries, slot numbers); any row beyond the header means an old-format build output (code modified at load time), which is rejected
static void read_layout(module_t *m, const char *dir) {
    char path[1024]; snprintf(path, sizeof path, "%s/%s.fixups.tsv", dir, m->name);
    FILE *f = fopen(path, "r");
    if (!f) die("open %s", path);
    static const char *kn[KEY_N] = {"K18", "KTLS", "KTLR", "KGATE"};
    char line[256], key[48]; unsigned long v; unsigned seen = 0, android = 0;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "# %47s %lx", key, &v) != 2) die("%s: the output comes from an old rewriter; rewrite the modules again with dm/tools/patch_nso.py", path);
        if (!strcmp(key, "ARCH")) m->is_arm32 = (v == 0x32 || v == 32);
        else if (!strcmp(key, "TR_CODE_SIZE")) m->tr_code_size = (uint32_t)v;
        else if (!strcmp(key, "FALLBACK_COUNT")) (void)v;
        else if (!strcmp(key, "PATCH_OFF")) m->patch_off = strtoll(line + 2 + strlen(key), NULL, 16);   // may be negative (patch area before the base)
        else if (!strcmp(key, "IMAGE_SIZE")) m->image_size = v;
        else if (!strcmp(key, "FILE_IMAGE_LEN")) m->file_image_len = v;
        else if (!strcmp(key, "BACK_OFF")) m->back_off = v;
        else if (!strcmp(key, "BACK_LEN")) m->back_len = v;
        else if (!strcmp(key, "KEY_PAGE_OFF")) m->key_page_off = v;
        else if (!strcmp(key, "KEY_PAGE_SIZE")) m->key_page_size = v;
        else if (!strcmp(key, "TEXT_END")) m->text_end = v;
        else if (!strcmp(key, "RO_OFF")) m->ro_off = v;
        else if (!strcmp(key, "DATA_OFF")) m->data_off = v;
        else if (!strcmp(key, "FPS_STATE_OFF")) m->fps_state_off = v;
        else if (!strcmp(key, "OOT_PATCHES")) m->oot_patches = v == 1;
        else if (!strcmp(key, "UE_MALLOC_VT")) m->ue_malloc_vt = v;
        else if (!strcmp(key, "UE_MALLOC_SLOT")) m->ue_malloc_slot = (unsigned)v;
        else if (!strcmp(key, "FPS_TARGET_PTR")) m->fps_target_ptr = v;
        else if (!strcmp(key, "FPS_TARGET_FIELD")) m->fps_target_field = (uint32_t)v;
        else if (!strncmp(key, "UE_CVAR:", 8)) {
            if (m->n_ue_cvar == (int)(sizeof m->ue_cvar / sizeof *m->ue_cvar) || strlen(key + 8) >= sizeof m->ue_cvar[0].name) die("%s: too many Unreal console variables, or too long a name: %s", path, key);
            strcpy(m->ue_cvar[m->n_ue_cvar].name, key + 8); m->ue_cvar[m->n_ue_cvar++].off = v;
        }
        else if (!strcmp(key, "BUILD_ID")) sscanf(line, "# %*s %32s", m->build_id);
        else if (!strcmp(key, "TARGET_ANDROID")) android = v != 0;   // patch_nso.py --target android: the slot base the rewritten code reads (plat.h "Guest thread slots")
        else for (int k = 0; k < KEY_N; k++) {
            size_t n = strlen(kn[k]);
            if (!strncmp(key, "KEY_", 4) && !strncmp(key + 4, kn[k], n) && !strcmp(key + 4 + n, "_IDX")) {
                m->key_idx[k] = (unsigned)strtoul(strrchr(line, '\t') + 1, 0, 10); seen |= 1u << k;
            }
        }
    }
    fclose(f);
    if (m->is_arm32) {
        if (!m->text_end || !m->image_size || !m->file_image_len || !m->tr_code_size)
            die("%s: incomplete 32-bit translator layout header", path);
        return;
    }
    if ((int)android != PLAT_ANDROID) die("%s: rewritten for %s, this host runs on %s: rewrite the modules with dm/tools/patch_nso.py%s", path, android ? "Android" : "Apple", PLAT_ANDROID ? "Android" : "Apple", PLAT_ANDROID ? " --target android" : "");
    if (!m->patch_off || m->key_page_off % 0x4000 || m->key_page_size != 0x4000 || seen != (1u << KEY_N) - 1)
        die("%s: the output comes from an old rewriter; rewrite the modules again with dm/tools/patch_nso.py", path);
    if (m->patch_off < 0 && (!m->image_size || !m->file_image_len || m->file_image_len % 0x4000 || m->patch_off % 0x4000 || m->key_page_off + m->key_page_size > m->image_size))
        die("%s: patch area before the base, but IMAGE_SIZE / FILE_IMAGE_LEN missing or wrong", path);
    if ((m->back_off || m->back_len) && (m->patch_off >= 0 || !m->back_len || m->back_off % 0x4000 || m->back_len % 0x4000 || m->back_off < m->key_page_off + m->key_page_size
                                         || m->back_off + m->back_len != m->image_size))
        die("%s: back patch area, but BACK_OFF / BACK_LEN missing or wrong", path);
}

// Frame step state (the page after the key page, read-write; layout in patch_nso.py FRAME_STEP): the rewriter's stubs step the game by the host's whole vsyncs capped at this
// target, 0 = the game's own interval logic. The profile's fps_target, overridden by DM_FPS_TARGET (0, 30 or 60); the graphics layer decides the steps and paces presents
// (hle_nvn.c fstep_tick)
uint8_t *dm_fps_state;
static const char *g_fps_mod;   // the module holding the state page (for the log)
static unsigned g_oot_patches;
static void install_fps_state(module_t *m) {
    size_t used = m->oot_patches ? 0x48 : 0x40;
    if (m->fps_state_off + used > m->size || m->fps_state_off < m->key_page_off + m->key_page_size) die("%s: frame step state page out of range", m->name);
    dm_fps_state = m->base + m->fps_state_off; g_fps_mod = m->name;
    g_oot_patches = m->oot_patches;
}

static void oot_patches_apply(void) {
    const char *res = getenv("DM_OOT_MAX_RESOLUTION");
    const char *pool = getenv("DM_OOT_TEXTURE_POOL_X2");
    const char *unlock = getenv("DM_OOT_FPS_UNLOCK");
    int max_res = res && !strcmp(res, "1");
    int pool_x2 = max_res || (pool && !strcmp(pool, "1"));
    int fps_unlock = unlock && !strcmp(unlock, "1");
    uint32_t flags = (uint32_t)(max_res | pool_x2 << 1 | fps_unlock << 2);
    if (!g_oot_patches) {
        if (flags) LOG("[RED] Ocarina add-ons require a rewritten main with OOT_PATCHES support");
        return;
    }
    memcpy(dm_fps_state + 0x38, &flags, sizeof flags);
    LOG("%s: Ocarina add-ons: Max Resolution %s, Texture Pool x2 %s, FPS Unlock %s", g_fps_mod,
        max_res ? "on" : "off", pool_x2 ? "on" : "off", fps_unlock ? "on" : "off");
}
// The settings in the state page, written when the game starts (main.c, after host loading): on iOS the loading runs at app launch, before the launcher has set DM_FPS_TARGET and
// DM_RENDER_SCALE (Launcher.swift), and nothing reads the page before the game runs
__attribute__((weak)) void dm_fps_step_fold(void) {}   // hle_fpslock.c; tests that link the loader alone have no limiter
static int fpslocker_clock_selected(void);   // PEANUTS: defined below for every platform (the Mac host had a second definition here)
void dm_fps_state_apply(void) {
    oot_patches_apply();
    if (!dm_fps_state) return;
    const char *e = getenv("DM_FPS_TARGET"); int t = e ? atoi(e) : DM_GAME_FPS_TARGET;
    if (t != 0 && t != 30 && t != 60) { LOG("[RED] DM_FPS_TARGET=%s: must be 0, 30 or 60; using the game's own frame step", e); t = 0; }
    float f = (float)t; memcpy(dm_fps_state, &f, sizeof f);
    // PEANUTS: These exact builds have reviewed elapsed-time clocks on Android.
    if (PLAT_ANDROID && t && (!strcmp(dm_main_build(), "4b159f0f7a360669738390ee8657b4f0") ||
                             !strcmp(dm_main_build(), "277178b7dba1b6d4949a84778d4abc58"))) {
        __atomic_store_n((uint32_t *)(dm_fps_state + 0x3c), 1, __ATOMIC_RELAXED);
    }
    // Render scale of the 3D views (the stubs at Tears of the Kingdom's main+0xd5cc0, Breath of the Wild's main+0x1266880): 1.0 keeps the game's own size and dynamic resolution;
    // another factor fixes the size at that fraction (DM_RENDER_SCALE, 0.5 to 1.0). Independent of the frame step: written at target 0 too
    const char *rs = getenv("DM_RENDER_SCALE"); float sc = 1.0f;
    if (rs) { char *end; sc = strtof(rs, &end); if (end == rs || *end || !(sc >= 0.5f && sc <= 1.0f)) { LOG("[RED] DM_RENDER_SCALE=%s: must be 0.5 to 1.0; keeping the game's size", rs); sc = 1.0f; } else LOG("%s: 3D views rendered at %.2f of the game's size (DM_RENDER_SCALE)", g_fps_mod, sc); }
    memcpy(dm_fps_state + 0x10, &sc, sizeof sc);
    char cap[32]; snprintf(cap, sizeof cap, ", capped at %d fps", t);
    // PEANUTS: Report the active clock mode in the launch log.
    const char *mode = t == 0 ? "as the game sets it" : dm_fps_elapsed_step() ? "from elapsed time" : "in whole vsyncs decided by the host";
    LOG("%s: frame step %s%s (%s)", g_fps_mod, mode, t && !dm_fps_elapsed_step() ? cap : "", e ? "DM_FPS_TARGET" : "game profile fps_target");
    // The frame limit (DM_FPS_LIMIT, on Android the profile's fps_limit) caps the step too (hle_fpslock.c dm_fps_step_fold)
    if (fpslocker_clock_selected()) { memset(dm_fps_state,0,4); dm_fps_state=NULL; LOG("FPSLocker fractional clock selected; legacy whole-vsync frame step disabled"); return; }
    dm_fps_step_fold();
}
static void install_key_page(module_t *m) {
    if (m->key_page_off + m->key_page_size > m->size) die("%s: key page out of range", m->name);
    uint64_t *page = (uint64_t *)(m->base + m->key_page_off);
    memset(page, 0, m->key_page_size);
    for (unsigned i = 0; i < KEY_N; i++) page[m->key_idx[i]] = plat_slot_key_entry(i);
    // Apple: an entry is pthread key × 8, and 0 means the key was never created (the game would read TSD slot 0, the pthread self pointer). Android: the entries are the slots'
    // offsets in the thread's slot block, and K18's is 0 by design. On both, two slots must not share an entry
#if PLAT_APPLE
    for (int k = 0; k < KEY_N; k++) if (!page[m->key_idx[k]]) die("%s: key page entry %d is 0 (host key not created) -- the game would read TSD slot 0", m->name, k);
#endif
    for (int k = 0; k < KEY_N; k++) for (int j = 0; j < k; j++) if (page[m->key_idx[k]] == page[m->key_idx[j]]) die("%s: key page entries %d and %d are both %#llx", m->name, j, k, (unsigned long long)page[m->key_idx[k]]);
    if (mprotect(m->base + m->key_page_off, m->key_page_size, PROT_READ)) die("%s key page mprotect", m->name);
    if (m->fps_state_off) install_fps_state(m);
}

static void register_gates(module_t *m, const char *dir) {
    char path[1024], line[256]; snprintf(path, sizeof path, "%s/%s.gates.tsv", dir, m->name);
    FILE *f = fopen(path, "r");
    int ng = 0;
    if (f) {
        unsigned long ret, orig; char kind[16]; int arg;
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "%lx %15s %d %lx", &ret, kind, &arg, &orig) == 4) { gate_register((uint64_t)m->base + ret, kind, arg, orig); ng++; }
        fclose(f);
    }
    LOG("%s: gates %d patch_off %#llx keys %lu/%lu/%lu/%lu", m->name, ng, m->patch_off, (unsigned long)(plat_slot_key_entry(KEY_K18) / 8),
        (unsigned long)(plat_slot_key_entry(KEY_KTLS) / 8), (unsigned long)(plat_slot_key_entry(KEY_KTLR) / 8), (unsigned long)(plat_slot_key_entry(KEY_KGATE) / 8));
}

// DT_RELR (from SDK 20; all three modules of The Legend of Zelda: Breath of the Wild 1.9.0 have it): a compact table of relative relocations with the addend in the slot (*slot += base).
// Each 8-byte entry: even = a new start offset (relocate it, the pointer moves to the next slot); odd = a bitmap whose bits 1-63 stand for the 63 slots after the pointer, which then moves on by 63 slots.
// Without it main's GOT and vtables hold module offsets (main's RELA keeps only symbol relocations)
static unsigned relr_apply(module_t *m, uint64_t relr, uint64_t relrsz, uint64_t delta) {
    const uint64_t *e = (const uint64_t *)(m->base + relr); uint64_t *where = NULL; unsigned n = 0;
    for (uint64_t i = 0; i < relrsz / 8; i++) {
        uint64_t v = e[i];
        if (!(v & 1)) { where = (uint64_t *)(m->base + v); *where++ += delta; n++; continue; }
        if (!where) die("%s: DT_RELR bitmap entry with no start before it", m->name);
        for (unsigned b = 0; (v >>= 1); b++) if (v & 1) { where[b] += delta; n++; }
        where += 63;
    }
    return n;
}

// The address a symbol relocation of module m binds to, as Horizon's rtld would with the modules loaded now (forced take-over, then the loaded modules in load order, then HLE / stub).
// *other: the module's own definition was taken over by an earlier module's; *weak0: an undefined weak symbol nothing defines, bound to 0
static uint64_t bind_sym(module_t *m, const Elf64_Sym *s, int *other, int *weak0) {
    uint64_t v = (uint64_t)force_lookup(m->strtab + s->st_name);
    *other = *weak0 = 0;
    // Symbols the module defines itself are also looked up globally in load order (the ELF default; Horizon's rtld does the same): the definition of an earlier-loaded module overrides a later one; only local / non-default visibility binds to itself.
    // Engage's main defines its own operator new / delete (Unity's memory manager) and sdk has a copy too (forwarding to malloc / free): previously sdk bound its own delete,
    // so blocks from main's new were freed by sdk's libc++ string code into the SDK heap, and CentralHeap::Free reported NotNMallocPtr
    if (!v && s->st_shndx) {
        uint64_t self = (uint64_t)m->base + s->st_value;
        v = ELF64_ST_BIND(s->st_info) == STB_LOCAL || ELF64_ST_VISIBILITY(s->st_other) != STV_DEFAULT ? self : resolve_sym(m, m->strtab + s->st_name);
        if (!v) v = self;
        *other = v != self;
    }
    // An undefined weak symbol that no module defines and the host does not implement is 0, as Horizon's rtld binds it: the code tests its address before calling it.
    // Octopath Traveler 0's main imports the thread_local init function _ZTHN13LowLevelTasks5FTask10ActiveTaskE weakly; a named stub made it look defined and the game called it
    const char *nm = m->strtab + s->st_name;
    *weak0 = !v && !s->st_shndx && ELF64_ST_BIND(s->st_info) == STB_WEAK && !loaded_sym(nm) && !hle_implements(nm);
    if (!v && !*weak0) v = resolve_sym(m, nm);
    return v;
}

static uint32_t loaded_sym32(const char *name) {
    for (int i = 0; i < g_nloaded; i++) {
        void *p = module_sym(g_loaded[i], name);
        if (p) return (uint32_t)((uintptr_t)p - (uintptr_t)g_guest32_base);
    }
    return 0;
}
int arm32_hle_is_forced(const char *name);
int arm32_hle_implements(const char *name);

static void relocate32(module_t *m) {
    uint32_t rel = 0, relsz = 0, jmprel = 0, pltsz = 0;
    for (const Elf32_Dyn *d = m->dyn32; d->d_tag; d++) switch (d->d_tag) {
        case DT_REL: rel = d->d_un.d_ptr; break;
        case DT_RELSZ: relsz = d->d_un.d_val; break;
        case DT_JMPREL: jmprel = d->d_un.d_ptr; break;
        case DT_PLTRELSZ: pltsz = d->d_un.d_val; break;
    }
    const Elf32_Rel *tabs[2] = { (const Elf32_Rel *)(m->base + rel), (const Elf32_Rel *)(m->base + jmprel) };
    uint32_t ns[2] = { relsz / (uint32_t)sizeof(Elf32_Rel), pltsz / (uint32_t)sizeof(Elf32_Rel) };
    int cnt[3] = {0}, nweak0 = 0;
    for (int t = 0; t < 2; t++) {
        for (uint32_t i = 0; i < ns[t]; i++) {
            const Elf32_Rel *r = &tabs[t][i];
            uint32_t *where = (uint32_t *)(m->base + r->r_offset);
            unsigned type = ELF32_R_TYPE(r->r_info), si = ELF32_R_SYM(r->r_info);
            if (type == R_ARM_RELATIVE) { *where += m->guest_base32; cnt[0]++; continue; }
            const Elf32_Sym *s = &m->symtab32[si];
            const char *nm = m->strtab + s->st_name;
            uint32_t v = 0;
            if (arm32_hle_is_forced(nm)) {
                v = arm32_hle_register(nm);
            } else if (s->st_shndx) {
                uint32_t self = m->guest_base32 + s->st_value;
                v = (ELF64_ST_BIND(s->st_info) == STB_LOCAL || ELF64_ST_VISIBILITY(s->st_other) != STV_DEFAULT) ? self : loaded_sym32(nm);
                if (!v) v = self;
            } else {
                v = 0;
#ifdef __ANDROID__   // PEANUTS: guest Vulkan imports go to the A32 adapter before cross-module/HLE fallback
                if (nm[0] == 'v' && nm[1] == 'k') {
                    int ready = vka_a32_host_ensure();
                    if (ready == 1) {
                        v = vka_a32_host_import_token(nm);
                        if (!v)
                            LOG("[RED] %s (arm32): Vulkan import %s: A32 adapter returned no token; trying cross-module/HLE fallback", m->name, nm);
                    } else if (ready < 0) {
                        LOG("[RED] %s (arm32): Vulkan import %s: A32 adapter unavailable; trying cross-module/HLE fallback", m->name, nm);
                    }
                }
#endif
                if (!v) v = loaded_sym32(nm);
                if (!v) {
                    if (ELF64_ST_BIND(s->st_info) == STB_WEAK && !arm32_hle_implements(nm)) {
                        v = 0;
                        if (nweak0++ < 8) LOG("%s (arm32): undefined weak %s bound to 0", m->name, nm);
                    } else {
                        v = arm32_hle_register(nm);
                    }
                }
            }
            if (type == R_ARM_ABS32) { *where += v; cnt[1]++; }
            else if (type == R_ARM_GLOB_DAT) { *where = v; cnt[1]++; }
            else if (type == R_ARM_JUMP_SLOT) { *where = v; cnt[2]++; }
            else die("%s (arm32): unsupported relocation type %u for %s", m->name, type, nm);
        }
    }
    LOG("%s (arm32): reloc relative=%d abs/glob=%d jump=%d weak0=%d", m->name, cnt[0], cnt[1], cnt[2], nweak0);
}

typedef struct { const Elf64_Rela *tab[2]; uint64_t n[2]; uint64_t relr, relrsz; } relocs_t;
static relocs_t relocs_of(const module_t *m) {
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0; relocs_t r = {0};
    for (const Elf64_Dyn *d = m->dyn; d->d_tag; d++) switch (d->d_tag) {
        case DT_RELA: rela = d->d_un.d_ptr; break;
        case DT_RELASZ: relasz = d->d_un.d_val; break;
        case DT_JMPREL: jmprel = d->d_un.d_ptr; break;
        case DT_PLTRELSZ: pltsz = d->d_un.d_val; break;
        case DT_RELR: r.relr = d->d_un.d_ptr; break;
        case DT_RELRSZ: r.relrsz = d->d_un.d_val; break;
    }
    r.tab[0] = (const Elf64_Rela *)(m->base + rela); r.tab[1] = (const Elf64_Rela *)(m->base + jmprel);
    r.n[0] = relasz / sizeof(Elf64_Rela); r.n[1] = pltsz / sizeof(Elf64_Rela);
    return r;
}

static void relocate(module_t *m) {
    if (m->is_arm32) { relocate32(m); return; }
    relocs_t rl = relocs_of(m);
    int cnt[3] = {0}, nint = 0, nweak0 = 0;
    unsigned nrelr = rl.relr ? relr_apply(m, rl.relr, rl.relrsz, (uint64_t)m->base) : 0;
    for (int t = 0; t < 2; t++)
        for (uint64_t i = 0; i < rl.n[t]; i++) {
            const Elf64_Rela *r = &rl.tab[t][i];
            uint64_t *where = (uint64_t *)(m->base + r->r_offset);
            unsigned type = ELF64_R_TYPE(r->r_info), si = ELF64_R_SYM(r->r_info);
            if (type == R_AARCH64_RELATIVE) { *where = (uint64_t)m->base + r->r_addend; cnt[0]++; continue; }
            const Elf64_Sym *s = &m->symtab[si]; int other, weak0;
            uint64_t v = bind_sym(m, s, &other, &weak0);
            if (other && nint++ < 8) LOG("%s: %s bound to an earlier module's definition (%s)", m->name, m->strtab + s->st_name, module_of((void *)v) ? module_of((void *)v)->name : "?");
            if (weak0 && nweak0++ < 8) LOG("%s: undefined weak %s bound to 0", m->name, m->strtab + s->st_name);
            if (type == R_AARCH64_JUMP_SLOT) { *where = v; cnt[2]++; }
            else { *where = v + r->r_addend; cnt[1]++; }       // ABS64 / GLOB_DAT
        }
    if (!m->nro || m->loads <= 1)
        LOG("%s: reloc relative=%d relr=%u abs/glob=%d jump=%d%s", m->name, cnt[0], nrelr, cnt[1], cnt[2], nint ? " (some bound to an earlier module's definition)" : "");
    if (nint > 8) LOG("%s: %d bound to an earlier module's definition in all", m->name, nint);
}

// ---- NRO modules (nn::ro, hle_ro.c) ----
// A game may load modules at run time: nn::ro::LoadModule hands over an NRO image it read from its files (Super Smash Bros. Ultimate: the fighters' code, 98 NROs in data.arc, whose
// exports main imports: 1,045 lua2cpp::create_agent_* functions). iOS runs no code loaded at run time, so the NROs are rewritten offline like the other modules (dm/tools/nro_collect.py,
// patch_nso.py) and listed in <patched dir>/nro.tsv with their SHA-256. All are mapped at start (code read-only + execute from then on); none takes part in symbol lookups until the game
// loads it. A load restores the NRO's data and bss as rewritten (after the first), relocates it against the modules loaded then, in load order (Horizon's rtld does the same), and binds the
// symbol relocations of the modules loaded before it that it defines and nothing loaded defined (Horizon: BindVariables, and functions bound lazily at their first call): main's lua2cpp
// imports are stubs until then. Only data is written, so the same works with code embedded in the iOS executable. An unload binds every relocation that pointed into the NRO again
static void map_image(module_t *m, const char *dir);
static uint8_t g_refused[16][32]; static int g_nrefused;   // NROs the pack refused (online SDKs, nro.tsv rows named "refused")
int nro_refused(const uint8_t sha256[32]) {
    for (int i = 0; i < g_nrefused && i < 16; i++) if (!memcmp(g_refused[i], sha256, 32)) return 1;
    return 0;
}
static FILE *open_nros(const char *dir) {
    char path[1024]; snprintf(path, sizeof path, "%s/nro.tsv", dir);
    const char *off = getenv("DM_NRO");
    if (off && !atoi(off)) { LOG("NRO: loading off (DM_NRO=0): every LoadModule fails"); return NULL; }
    return fopen(path, "r");
}
// Final Fantasy X/X-2 registers 1,432 NROs, exceeding the old 128-slot array before nnMain. Size both tables from the actual manifest before any module pointer escapes;
// never realloc them, since nn::ro handles and the activation list retain module_t pointers. Refused SDK rows need no slot.
static void allocate_modules(int n, FILE *nros) {
    char line[512], name[16];
    if (n <= 0) die("no modules to load");
    if (nros) {
        while (fgets(line, sizeof line, nros)) {
            if (line[0] == '#' || sscanf(line, "%15s", name) != 1 || !strcmp(name, "refused")) continue;
            if (n == INT_MAX) die("too many modules");
            n++;
        }
        if (ferror(nros) || fseek(nros, 0, SEEK_SET)) die("cannot read NRO manifest");
    }
    g_mod_capacity = n;
    g_mod = calloc((size_t)n, sizeof *g_mod); g_loaded = calloc((size_t)n, sizeof *g_loaded);
    if (!g_mod || !g_loaded) die("cannot allocate %d module slots", n);
}
static void preload_nros(const char *dir, FILE *f) {
    char path[1024], line[512]; snprintf(path, sizeof path, "%s/nro.tsv", dir);
    if (!f) return;
    int n0 = g_nmod; size_t data = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char name[16], hex[65]; unsigned size;
        if (sscanf(line, "%15s %64s %u", name, hex, &size) != 3 || strlen(hex) != 64) die("%s: bad row %s", path, line);
        if (!strcmp(name, "refused")) {   // an online SDK the pack left out (dm/tools/nro_collect.py ONLINE_SDKS): LoadModule refuses its hash
            if (g_nrefused < (int)(sizeof g_refused / sizeof *g_refused)) for (int k = 0; k < 32; k++) sscanf(hex + 2 * k, "%2hhx", &g_refused[g_nrefused][k]);
            g_nrefused++; continue;
        }
        if (g_nmod >= g_mod_capacity) die("%s: NRO manifest grew while loading", path);
        module_t *m = &g_mod[g_nmod];
        strlcpy(m->name, name, sizeof m->name); m->nro = 1; m->nro_size = size;
        for (int k = 0; k < 32; k++) sscanf(hex + 2 * k, "%2hhx", &m->sha256[k]);
        read_layout(m, dir); map_image(m, dir); parse_dynamic(m); register_gates(m, dir);
        // The NRO header gives initialized data separately from bss. Keep only those bytes: bss is known zero before the first load, even for FFX's 925 MB static heap.
        m->pristine_len = *(const uint32_t *)(m->base + 0x34);
        if (*(const uint32_t *)(m->base + 0x30) != m->data_off || m->pristine_len > m->key_page_off - m->data_off) die("%s: NRO data layout mismatch", m->name);
        data += m->pristine_len;
        g_nmod++;
    }
    fclose(f);
    LOG("NRO: %d modules mapped (%s), loaded when the game asks; initialized data %.1f MB, snapshotted on first load", g_nmod - n0, path, data / 1048576.0);
}

module_t *nro_find(const uint8_t sha256[32]) {
    for (int i = 0; i < g_nmod; i++) if (g_mod[i].nro && !memcmp(g_mod[i].sha256, sha256, 32)) return &g_mod[i];
    return NULL;
}

// Bind the symbol relocations of module k again: those whose symbol nm defines (load) or whose slot points into nm (unload). Returns how many changed
static unsigned rebind(module_t *k, module_t *nm, int load) {
    relocs_t rl = relocs_of(k); unsigned n = 0;
    uint64_t lo = (uint64_t)nm->base, hi = lo + nm->size;
    for (int t = 0; t < 2; t++)
        for (uint64_t i = 0; i < rl.n[t]; i++) {
            const Elf64_Rela *r = &rl.tab[t][i];
            unsigned type = ELF64_R_TYPE(r->r_info);
            if (type == R_AARCH64_RELATIVE) continue;
            const Elf64_Sym *s = &k->symtab[ELF64_R_SYM(r->r_info)];
            uint64_t *where = (uint64_t *)(k->base + r->r_offset), add = type == R_AARCH64_JUMP_SLOT ? 0 : (uint64_t)r->r_addend, cur = *where - add;
            if (load ? s->st_shndx || !module_sym(nm, k->strtab + s->st_name) : !(cur >= lo && cur < hi)) continue;
            int other, weak0; uint64_t v = bind_sym(k, s, &other, &weak0);
            if (v != cur) { *where = v + add; n++; }
        }
    return n;
}

void nro_load(module_t *m) {
    pthread_rwlock_wrlock(&g_modules_mu);
    // No guest code can modify an inactive NRO before its first load. Copy here, before relocation/init: eagerly copying FFX/X-2's 1,432 modules committed 5.8 GB of mostly unused bss.
    if (!m->pristine) {
        if (!(m->pristine = malloc(m->pristine_len ? m->pristine_len : 1))) die("%s: pristine data copy", m->name);
        memcpy(m->pristine, m->base + m->data_off, m->pristine_len);
    }
    if (m->loads) {
        memcpy(m->base + m->data_off, m->pristine, m->pristine_len);
        memset(m->base + m->data_off + m->pristine_len, 0, m->key_page_off - m->data_off - m->pristine_len);
    }
    m->loads++; m->loaded = 1; g_loaded[g_nloaded++] = m;
    relocate(m);
    unsigned n = 0;
    for (int i = 0; i < g_nmod; i++) if (g_mod[i].loaded && &g_mod[i] != m) n += rebind(&g_mod[i], m, 1);
    pthread_rwlock_unlock(&g_modules_mu);
    LOG("NRO %s loaded (load %u, base %p): %u imports of the modules loaded before bound to it", m->name, m->loads, m->base, n);
}

void nro_unload(module_t *m) {
    pthread_rwlock_wrlock(&g_modules_mu);
    if (!svc_nro_deactivate(m)) die("NRO %s: cannot unload while a mapped stack borrows its data", m->name);
    for (int i = 0; i < g_nloaded; i++) if (g_loaded[i] == m) { memmove(g_loaded + i, g_loaded + i + 1, (size_t)(--g_nloaded - i) * sizeof *g_loaded); break; }
    unsigned n = 0;
    for (int i = 0; i < g_nmod; i++) if (g_mod[i].loaded) n += rebind(&g_mod[i], m, 0);
    pthread_rwlock_unlock(&g_modules_mu);
    LOG("NRO %s unloaded: %u imports that pointed into it bound again", m->name, n);
}

// DM_LOADHASH=1 (diagnostics): after loading, output an address-independent sha256 per module, to prove that the load results of "early start / no early start" are byte-identical.
// Module base addresses and host ASLR differ every run, and only the values of the relocation slots change with them: copy the image and, using the same relocation table, replace every slot with an address-independent token --
// RELATIVE → (0, addend); symbol target falls in some module → (1 + module number, offset within the module); otherwise (host forced take-over / host symbol) → (name FNV, addend); all other bytes as is.
void loader_hash_log(void) {
    if (!getenv("DM_LOADHASH")) return;
    for (int k = 0; k < g_nmod; k++) {
        module_t *m = &g_mod[k];
        uint8_t *cp = malloc(m->size); memcpy(cp, m->base, m->size);
        uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0, relr = 0, relrsz = 0;
        for (const Elf64_Dyn *d = m->dyn; d->d_tag; d++) switch (d->d_tag) {
            case DT_RELA: rela = d->d_un.d_ptr; break; case DT_RELASZ: relasz = d->d_un.d_val; break;
            case DT_JMPREL: jmprel = d->d_un.d_ptr; break; case DT_PLTRELSZ: pltsz = d->d_un.d_val; break;
            case DT_RELR: relr = d->d_un.d_ptr; break; case DT_RELRSZ: relrsz = d->d_un.d_val; break;
        }
        // DT_RELR slots: subtracting the base makes them address-independent (done on the copy, reusing relr_apply's walk)
        if (relr) { uint8_t *b = m->base; m->base = cp; relr_apply(m, relr, relrsz, -(uint64_t)b); m->base = b; }
        const Elf64_Rela *tabs[2] = {(const Elf64_Rela *)(m->base + rela), (const Elf64_Rela *)(m->base + jmprel)};
        uint64_t sizes[2] = {relasz, pltsz}; unsigned nslot = 0;
        for (int t = 0; t < 2; t++)
            for (uint64_t i = 0; i < sizes[t] / sizeof(Elf64_Rela); i++) {
                const Elf64_Rela *r = &tabs[t][i]; uint64_t tok[1] = {0};
                if (ELF64_R_TYPE(r->r_info) != R_AARCH64_RELATIVE) {
                    uint64_t v = *(const uint64_t *)(m->base + r->r_offset); int hit = 0;
                    for (int j = 0; j < g_nmod; j++) if (v >= (uint64_t)g_mod[j].base && v < (uint64_t)g_mod[j].base + g_mod[j].size) { tok[0] = 1 + j; hit = 1; break; }
                    if (!hit) { const char *nm = m->strtab + m->symtab[ELF64_R_SYM(r->r_info)].st_name; uint64_t h = 0xcbf29ce484222325ull;
                                for (; *nm; nm++) h = (h ^ (uint8_t)*nm) * 0x100000001b3ull; tok[0] = h | 1ull << 63; }
                }
                memcpy(cp + r->r_offset, &tok[0], 8);                // The 8 slot bytes are replaced by the token head; the token tail is appended below in slot order
                nslot++;
            }
        plat_sha256_t c; plat_sha256_init(&c); plat_sha256_update(&c, cp, m->size);
        for (int t = 0; t < 2; t++)                                // Token tails (addend / offset) are appended in slot order, and together with the slot head uniquely determine the slot value
            for (uint64_t i = 0; i < sizes[t] / sizeof(Elf64_Rela); i++) {
                const Elf64_Rela *r = &tabs[t][i]; uint64_t tail = (uint64_t)r->r_addend;
                if (ELF64_R_TYPE(r->r_info) != R_AARCH64_RELATIVE) {
                    uint64_t v = *(const uint64_t *)(m->base + r->r_offset);
                    for (int j = 0; j < g_nmod; j++) if (v >= (uint64_t)g_mod[j].base && v < (uint64_t)g_mod[j].base + g_mod[j].size) { tail = v - (uint64_t)g_mod[j].base; break; }
                }
                plat_sha256_update(&c, &tail, 8);
            }
        uint8_t d[32]; plat_sha256_final(d, &c); free(cp);
        char hx[65]; for (int i = 0; i < 32; i++) sprintf(hx + 2 * i, "%02x", d[i]);
        LOG("DM_LOADHASH %s size %#zx relocation slots %u sha256 %s", m->name, m->size, nslot, hx);
    }
}

// The render target pool's size (profile key rt_pool, rt_pool.h; rt_pool_apply below): render_cfg's max_render while a larger pool is written (hle_render.c), and the largest
// size's, which the next start can pick (hle_render.c: a change while the game runs that needs more)
static int g_rtp_raised, g_rtp_top; static unsigned g_rtp_w, g_rtp_h, g_rtp_tw, g_rtp_th;
int dm_rt_pool_max_render(unsigned *w, unsigned *h) { if (!g_rtp_raised) return 0; *w = g_rtp_w; *h = g_rtp_h; return 1; }
int dm_rt_pool_top(unsigned *w, unsigned *h) { if (!g_rtp_top) return 0; *w = g_rtp_tw; *h = g_rtp_th; return 1; }

#if PLAT_IOS
// iOS does not allow code loaded at run time to execute, and Apple allows an executable only one segment with execute permission (ITMS-90999): the image is compiled into this executable by dm/ios/tools/gen_embed.py --
// the two code blocks (original text, patch area) are sections in __TEXT, and W (the rest of ro + data + bss) is a separate RW segment. The three blocks are not adjacent in the file; here one contiguous address range is reserved,
// and they are vm_remap'ed back at their original relative positions: code pages with copy=FALSE (sharing the same signed pages with __TEXT, r-x), W with copy=TRUE (copy-on-write, paged only when used).
// The run-time layout is byte-identical to the original image. Remapping signed pages to a new address and then executing them on iOS is exactly what libffi's trampoline table (FFI_EXEC_TRAMPOLINE_TABLE) does
#include <mach/mach.h>
static void remap_at(module_t *m, vm_address_t to, const void *from, unsigned long size, boolean_t copy, vm_prot_t need) {
    vm_address_t a = to; vm_prot_t cur = 0, max = 0;
    kern_return_t kr = vm_remap(mach_task_self(), &a, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), (vm_address_t)from, copy, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS || a != to) die("%s vm_remap %p → %#lx (%#lx bytes) failed: %d", m->name, from, (unsigned long)to, size, kr);
    if ((cur & need) != need) die("%s permissions after vm_remap %#x, missing %#x", m->name, cur, need);
}
#define IMAGE_MH (&_mh_execute_header)
// The NRO modules (loader.c "NRO modules") are packed instead of getting sections of their own: a Mach-O file has at most 255 sections, and Super Smash Bros. Ultimate's 98 NROs would
// take 294. gen_embed.py puts their pieces one after another, each 16K aligned, in __TEXT,__dm_nro_x0 / __DM_NRO_W,__img / __TEXT,__dm_nro_x1, and __DATA,__dm_nro_tab lists them:
// 32 bytes of name, then the offset and length of its x0, W and x1 pieces in their sections (u64 each). A module name never holds an underscore, so these names meet no module's
typedef struct { char name[32]; uint64_t off[3][2]; } nro_ent;
static int nro_pieces(const char *name, const uint8_t **x0, unsigned long *z0, const uint8_t **w, unsigned long *zw, const uint8_t **x1, unsigned long *z1) {
    unsigned long zt, s0, sw, s1;
    const nro_ent *t = (const nro_ent *)getsectiondata(IMAGE_MH, "__DATA", "__dm_nro_tab", &zt);
    const uint8_t *b0 = getsectiondata(IMAGE_MH, "__TEXT", "__dm_nro_x0", &s0), *bw = getsectiondata(IMAGE_MH, "__DM_NRO_W", "__img", &sw), *b1 = getsectiondata(IMAGE_MH, "__TEXT", "__dm_nro_x1", &s1);
    if (!t || !b0 || !bw || !b1) return 0;
    for (unsigned long i = 0; i < zt / sizeof *t; i++) if (!strncmp(t[i].name, name, sizeof t[i].name)) {
        *x0 = b0 + t[i].off[0][0]; *z0 = t[i].off[0][1]; *w = bw + t[i].off[1][0]; *zw = t[i].off[1][1]; *x1 = b1 + t[i].off[2][0]; *z1 = t[i].off[2][1];
        return 1;
    }
    return 0;
}
static void map_image(module_t *m, const char *dir) {
    (void)dir;
    char sx0[17], sx1[17], dm[17]; snprintf(sx0, sizeof sx0, "__dm%sx0", m->name); snprintf(sx1, sizeof sx1, "__dm%sx1", m->name); snprintf(dm, sizeof dm, "__DM%sW", m->name);
    unsigned long z0 = 0, zw = 0, z1 = 0;
    const uint8_t *x0 = NULL, *w = NULL, *x1 = NULL;
    if (m->nro) { if (!nro_pieces(m->name, &x0, &z0, &w, &zw, &x1, &z1)) die("NRO %s: not in the embedded NRO table (__DATA,__dm_nro_tab)", m->name); }
    else { x0 = getsectiondata(IMAGE_MH, "__TEXT", sx0, &z0); w = getsectiondata(IMAGE_MH, dm, "__img", &zw); x1 = getsectiondata(IMAGE_MH, "__TEXT", sx1, &z1); }
    if (!x0 || !w || !x1) die("embedded sections %s / %s / %s missing", sx0, dm, sx1);
    // The back patch area (patch_nso.py TWO) is a fourth section, __dm<name>x2; NROs never have one (nro_pieces holds three pieces)
    unsigned long z2 = 0; const uint8_t *x2 = NULL;
    if (m->back_len) {
        char sx2[17]; snprintf(sx2, sizeof sx2, "__dm%sx2", m->name);
        if (m->nro || !(x2 = getsectiondata(IMAGE_MH, "__TEXT", sx2, &z2)) || z2 != m->back_len || ((uintptr_t)x2 & 0x3FFF)) die("embedded back patch area %s missing or wrong", sx2);
    }
    // Patch area before the base (patch_off < 0): W ends at the end of data (FILE_IMAGE_LEN); bss and the key page are zero pages from vm_allocate and are not in the executable
    int front = m->patch_off < 0;
    if (z0 + zw != (front ? m->file_image_len : (uint64_t)m->patch_off) || (z0 & 0x3FFF) || (zw & 0x3FFF) || (z1 & 0x3FFF) || ((uintptr_t)x0 & 0x3FFF) || ((uintptr_t)w & 0x3FFF) || ((uintptr_t)x1 & 0x3FFF))
        die("%s embedded section layout mismatch (x0 %#lx w %#lx x1 %#lx, PATCH_OFF %#llx)", m->name, z0, zw, z1, (unsigned long long)m->patch_off);
    m->size = front ? m->image_size : m->patch_off + z1;
    uint64_t pre = front ? (uint64_t)-m->patch_off : 0;
    if (front) m->patch_len = z1;
    vm_address_t base = 0;
    if (vm_allocate(mach_task_self(), &base, pre + m->size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) die("%s failed to reserve %#llx bytes of address space", m->name, (unsigned long long)(pre + m->size));
    base += pre;
    remap_at(m, base, x0, z0, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
    remap_at(m, base + z0, w, zw, TRUE, VM_PROT_READ | VM_PROT_WRITE);
    // A module with nothing to rewrite has an empty patch area (87 of Super Smash Bros. Ultimate's 98 NROs: no x18, SVC or TLS register use); vm_remap refuses 0 bytes
    // (KERN_INVALID_ARGUMENT), which stopped the app at launch on an iPhone at the first such NRO (found in PR #94)
    if (z1) remap_at(m, base + m->patch_off, x1, z1, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
    if (z2) remap_at(m, base + m->back_off, x2, z2, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
    m->base = (uint8_t *)base; install_key_page(m);
}
#else
// The game's window size (profile key window_fn): two leaf functions of main return the width and the height (movz w0,#imm; ret: Donkey Kong Bananza's main+0x5bf770 / +0x5bf780).
// DM_WINDOW_SIZE=<w>x<h> writes that size into them (the Android launcher's Game resolution); unset, empty or "original" writes the game's own size from the profile, so a pack
// rewritten with the older cut of the constants gives the game's size too. Only for the main build the row names, while the text is still writable (map_image, before the
// seal), and after checking each function's shape: fixed addresses never run on another build. Not on iOS: the text is embedded there as signed code (map_image above)
// A game with dynamic resolution and no window getter (Pokemon Pokopia) takes the size as a cap on its render size instead (profile key res_levels): the game keeps a table of
// sizes (u32 widths, then u32 heights, <levels> each) and picks its level from short byte lists of levels, one list per operation mode and graphics scale, stepping down the
// list when the GPU runs late. Each list whose first level is larger than the cap is rewritten to start at the largest level that fits and step down from there. The table and
// so the game's maximum stay as they are: render targets keep their size and the game draws into part of them, as its own dynamic resolution does (lowering the table's
// maximum instead broke the terrain: something else assumes the game's own maximum). Rows are checked: the table must grow, every list byte must be a level; read-only data
// is still writable here (map_image seals the text and the patch area only)
static int levels_apply(module_t *m, unsigned cw, unsigned ch) {
#ifdef DM_RUNTIME_PROFILE   // PEANUTS: the generic host reads the profile's own table instead of a static const initialized from the macro
    dm_pf_res_levels_t *rows = g_profile.res_levels;
#else
    static const struct { const char *build; uint64_t table; unsigned n, nl; struct { uint64_t off; unsigned len; } l[12]; } rows[] = DM_GAME_RES_LEVELS;
#endif
    int r = -1;
    for (int i = 0; i < (int)DM_GAME_NRES_LEVELS; i++) if (!strcmp(rows[i].build, m->build_id)) r = i;
    if (r < 0) return 0;
    unsigned n = rows[r].n;
    if (rows[r].table + 8ull * n > m->size) { LOG("[RED] res_levels: main+%#llx is outside main; the resolution stays the game's", (unsigned long long)rows[r].table); return 1; }
    const uint32_t *tw = (const uint32_t *)(m->base + rows[r].table), *th = tw + n;
    for (unsigned i = 0; i < n; i++) if (!tw[i] || !th[i] || (i && (tw[i] < tw[i - 1] || th[i] < th[i - 1]))) {
        LOG("[RED] res_levels: the size table at main+%#llx does not grow at level %u (%ux%u); the resolution stays the game's", (unsigned long long)rows[r].table, i, tw[i], th[i]); return 1;
    }
    for (unsigned k = 0; k < rows[r].nl; k++) {
        const uint8_t *p = m->base + rows[r].l[k].off;
        if (rows[r].l[k].off + rows[r].l[k].len > m->size) { LOG("[RED] res_levels: list main+%#llx is outside main; the resolution stays the game's", (unsigned long long)rows[r].l[k].off); return 1; }
        for (unsigned i = 0; i < rows[r].l[k].len; i++) if (p[i] >= n) { LOG("[RED] res_levels: list main+%#llx holds %u, not a level; the resolution stays the game's", (unsigned long long)rows[r].l[k].off, p[i]); return 1; }
    }
    int top = -1;
    for (unsigned i = 0; i < n; i++) if (tw[i] <= cw && th[i] <= ch) top = (int)i;
    if (top < 0) top = 0;
    int changed = 0;
    for (unsigned k = 0; k < rows[r].nl; k++) {
        uint8_t *p = m->base + rows[r].l[k].off;
        if (p[0] <= top) continue;
        for (unsigned i = 0; i < rows[r].l[k].len; i++) p[i] = (uint8_t)(top > (int)i ? top - (int)i : 0);
        changed++;
    }
    LOG("resolution: at most %ux%u (level %d of the game's %u, DM_WINDOW_SIZE=%ux%u): %d of %u level lists lowered", tw[top], th[top], top, n, cw, ch, changed, rows[r].nl);
    return 1;
}

// A main build with a render_cfg row takes DM_WINDOW_SIZE as the output of its render configurations instead (hle_render.c), at run time
#include "render_cfg.h"
#ifdef DM_RUNTIME_PROFILE   // PEANUTS: the generic host builds the host row types over the profile's own rows once, at first use
static rcfg_row_t g_pf_rcfg[DM_PROFILE_RENDER_CFG_CAP]; static pthread_once_t g_pf_rcfg_once = PTHREAD_ONCE_INIT;
static void pf_rcfg_build(void) {
    rcfg_row_t *rows = g_pf_rcfg;
    {
        for (unsigned i = 0; i < DM_PROFILE_RENDER_CFG_CAP; i++) {
            const dm_pf_render_cfg_t *s = &g_profile.render_cfg[i]; rcfg_row_t *d = &rows[i];
            memset(d, 0, sizeof *d);
            d->build = s->build; d->table = s->table; d->n = s->n; d->stride = s->stride; d->out_off = s->out_off; d->ren_off = s->ren_off;
            for (unsigned k = 0; k < RCFG_MAX && k < DM_PROFILE_RENDER_CFG_SLOTS; k++) for (int j = 0; j < 4; j++) d->sz[k][j] = s->sz[k][j];
            d->orig_w = s->orig_w; d->orig_h = s->orig_h; d->max_w = s->max_w; d->max_h = s->max_h; d->min_h = s->min_h;
        }
    }
}
const rcfg_row_t *dm_pf_rcfg_rows(void) { pthread_once(&g_pf_rcfg_once, pf_rcfg_build); return g_pf_rcfg; }
#endif
static int render_cfg_row(const char *build) {
#ifdef DM_RUNTIME_PROFILE   // PEANUTS: see dm_pf_rcfg_rows
    const rcfg_row_t *rows = dm_pf_rcfg_rows();
#else
    static const rcfg_row_t rows[] = DM_GAME_RENDER_CFG;
#endif
    for (int i = 0; i < DM_GAME_NRENDER_CFG; i++) if (rows[i].build[0] && !strcmp(rows[i].build, build)) return 1;
    return 0;
}
static void window_apply(module_t *m) {
    if (strcmp(m->name, "main") || m->nro || render_cfg_row(m->build_id)) return;
    const char *e = getenv("DM_WINDOW_SIZE");
#ifdef DM_RUNTIME_PROFILE   // PEANUTS: the generic host reads the profile's own table instead of a static const initialized from the macro
    dm_pf_window_fn_t *rows = g_profile.window_fn;
#else
    static const struct { const char *build; uint64_t wfn, hfn; unsigned w, h; } rows[] = DM_GAME_WINDOW_FN;
#endif
    int r = -1, own = !e || !*e || !strcmp(e, "original");
    for (int i = 0; i < (int)DM_GAME_NWINDOW_FN; i++) if (!strcmp(rows[i].build, m->build_id)) r = i;
    if (r < 0) {
        unsigned a, b; char x;
        if (own) return;
        if (sscanf(e, "%ux%u%c", &a, &b, &x) != 2 || !a || !b) { LOG("[RED] DM_WINDOW_SIZE=%s: must be <width>x<height> or original; the size stays the game's", e); return; }
        if (!levels_apply(m, a, b)) LOG("[RED] DM_WINDOW_SIZE=%s: the profile has no window_fn or res_levels row for main build %s; the window stays the game's", e, m->build_id);
        return;
    }
    unsigned w = rows[r].w, h = rows[r].h;
    if (!own) {
        unsigned a, b; char x;
        if (sscanf(e, "%ux%u%c", &a, &b, &x) != 2 || !a || !b || a > 0xFFFF || b > 0xFFFF) LOG("[RED] DM_WINDOW_SIZE=%s: must be <width>x<height> or original; the window stays %ux%u", e, w, h);
        else w = a, h = b;
    }
    uint64_t fn[2] = {rows[r].wfn, rows[r].hfn}; unsigned v[2] = {w, h}, was[2];
    for (int i = 0; i < 2; i++) {
        if (fn[i] + 8 > m->text_end) { LOG("[RED] window_fn: main+%#llx is outside main's text; the window stays the pack's", (unsigned long long)fn[i]); return; }
        const uint32_t *p = (const uint32_t *)(m->base + fn[i]);
        if ((p[0] & 0xFFE0001Fu) != 0x52800000u || p[1] != 0xD65F03C0u) {
            LOG("[RED] window_fn: main+%#llx is %08x %08x, not movz w0,#imm; ret: the window stays the pack's", (unsigned long long)fn[i], p[0], p[1]); return;
        }
        was[i] = (p[0] >> 5) & 0xFFFF;
    }
    for (int i = 0; i < 2; i++) *(uint32_t *)(m->base + fn[i]) = 0x52800000u | (v[i] << 5);   // movz w0,#v (the old cut's bytes: 1920 = 00f08052, 1080 = 00878052)
    LOG("window: %ux%u (%s; main+%#llx / +%#llx; the game's own %ux%u, the pack's %ux%u)", w, h, own ? "the game's own" : "DM_WINDOW_SIZE",
        (unsigned long long)fn[0], (unsigned long long)fn[1], rows[r].w, rows[r].h, was[0], was[1]);
}

// The render target pool (profile key rt_pool, rt_pool.h): a game that makes its render target pool from one movz in its text gets the size the setting the run starts with
// needs (DM_WINDOW_SIZE and DM_RENDER_PCT, read as hle_render.c reads them: render_cfg.h rcfg_setting): the game's own while the render size fits render_cfg's max_render and
// the output is below the row's out_h, else the smallest larger size whose max_render holds the render size (rtp_need). A device of more than 12 GB of RAM (vka_low_ram() 0:
// the same predicate as the low-RAM keys, inverted) gets at least the first larger size; DM_RT_POOL_MB=<MiB> sets it on any device (0: the game's own). Written here, while the
// text is still writable (map_image, before the seal), and only when the module's build is the row's and the word is the row's; otherwise one [RED] line and the game's own
// size. render_cfg's max_render takes the written size's only when it was written (dm_rt_pool_max_render). Not on iOS (the text is signed code there)
#include "rt_pool.h"
__attribute__((weak)) int vka_low_ram(void);
#ifdef DM_RUNTIME_PROFILE   // PEANUTS: the generic host builds rtpool_row_t rows over the profile's rt_pool rows once, at first use
static rtpool_row_t g_pf_rtp[DM_PROFILE_RT_POOL_CAP]; static pthread_once_t g_pf_rtp_once = PTHREAD_ONCE_INIT;
static void pf_rtp_build(void) {
    rtpool_row_t *rows = g_pf_rtp;
    {
        for (unsigned i = 0; i < DM_PROFILE_RT_POOL_CAP; i++) {
            const dm_pf_rt_pool_t *s = &g_profile.rt_pool[i]; rtpool_row_t *d = &rows[i];
            memset(d, 0, sizeof *d);
            d->build = s->build; d->module = s->module; d->off = s->off; d->word = s->word; d->base_mb = s->base_mb; d->nt = s->nt; d->out_h = s->out_h;
            for (unsigned k = 0; k < RTP_TIERS && k < DM_PROFILE_RT_POOL_TIERS; k++) { d->mb[k] = s->mb[k]; d->max_w[k] = s->max_w[k]; d->max_h[k] = s->max_h[k]; }
        }
    }
}
static const rtpool_row_t *dm_pf_rtpool_rows(void) { pthread_once(&g_pf_rtp_once, pf_rtp_build); return g_pf_rtp; }
#endif
static void rt_pool_apply(module_t *m) {
#ifdef DM_RUNTIME_PROFILE   // PEANUTS: see dm_pf_rtpool_rows
    const rtpool_row_t *rows = dm_pf_rtpool_rows();
#else
    static const rtpool_row_t rows[] = DM_GAME_RT_POOL;
#endif
    if (m->nro) return;
    int r = -1, other = -1;
    for (int i = 0; i < DM_GAME_NRT_POOL; i++) if (rows[i].build[0] && !strcmp(rows[i].module, m->name)) { if (!strcmp(rows[i].build, m->build_id)) r = i; else other = i; }
    if (r < 0) {
        if (other >= 0) LOG("[RED] [res] render-target pool: the profile's rt_pool row is for %s build %s, not %s: the game's own size", m->name, rows[other].build, m->build_id);
        return;
    }
    const rtpool_row_t *row = &rows[r];
#ifdef DM_RUNTIME_PROFILE   // PEANUTS: see dm_pf_rcfg_rows
    const rcfg_row_t *rc = dm_pf_rcfg_rows();
#else
    static const rcfg_row_t rc[] = DM_GAME_RENDER_CFG;
#endif
    const rcfg_row_t *cfg = NULL;
    for (int i = 0; i < DM_GAME_NRENDER_CFG; i++) if (rc[i].build[0] && !strcmp(rc[i].build, m->build_id)) cfg = &rc[i];
    unsigned cw = cfg ? cfg->max_w : 0, ch = cfg ? cfg->max_h : 0, ow = 0, oh = 0, rw = 0, rh = 0; int pct = 50, need = -1;
    if (cfg) {   // game.py makes an rt_pool row need a render_cfg row of the same build
        rcfg_setting(cfg, getenv("DM_WINDOW_SIZE"), DM_GAME_RENDER_DEFAULT_OUT, getenv("DM_RENDER_PCT"), &ow, &oh, &pct);
        rcfg_render(ow, oh, pct, 0, 0, &rw, &rh);
        need = rtp_need(row, cw, ch, oh, rw, rh);
    }
    const char *e = getenv("DM_RT_POOL_MB");
    long env = rtp_env_mb(e);
    if (env == -2) LOG("[RED] [res] DM_RT_POOL_MB=%s: must be 0 (the game's own) or %u to %u MiB; the setting and the device decide", e, RTP_MIN_MB, RTP_MAX_MB);
    int why, low = &vka_low_ram ? vka_low_ram() : -1;
    unsigned mb = rtp_choose(row, low, env, need, &why);
    char whyb[160];
    if (why == 0) snprintf(whyb, sizeof whyb, "DM_RT_POOL_MB");
    else if (why == 2) snprintf(whyb, sizeof whyb, "more than 12 GB of RAM");
    else snprintf(whyb, sizeof whyb, "%s output %ux%u, render %ux%u (%d %%)%s", why == 1 ? "the setting needs it:" : "the setting:", ow, oh, rw, rh, pct,
                  why == 3 ? low > 0 ? ", a device of 12 GB or less" : low < 0 ? ", no low-RAM predicate on this host" : "" : "");
    if (row->off + 4 > m->text_end || (row->off & 3)) {
        LOG("[RED] [res] render-target pool: %s+%#llx is outside %s's text: the game's own %u MiB, max_render %ux%u", m->name, (unsigned long long)row->off, m->name, row->base_mb, cw, ch);
        return;
    }
    uint32_t was; int st = rtp_apply((uint32_t *)(m->base + row->off), row, mb, &was);
    if (st < 0) {
        LOG("[RED] [res] render-target pool: %s+%#llx is %08x, not the profile's %08x (%u MiB): nothing written, the game's own size, max_render %ux%u", m->name,
            (unsigned long long)row->off, was, row->word, row->base_mb, cw, ch);
        return;
    }
    g_rtp_raised = rtp_cap(row, st, mb, &g_rtp_w, &g_rtp_h);
    if (row->nt && env < 0) { g_rtp_top = 1; g_rtp_tw = row->max_w[row->nt - 1]; g_rtp_th = row->max_h[row->nt - 1]; }   // the next start picks by the setting too
    char wr[48];
    if (st) snprintf(wr, sizeof wr, "%08x -> %08x", was, rtp_encode(row->word, mb)); else snprintf(wr, sizeof wr, "%08x kept", was);
    LOG("[res] render-target pool %u MiB (%s%s; %s+%#llx %s): max_render %ux%u%s", mb, whyb, st ? "" : ", the game's own size", m->name, (unsigned long long)row->off, wr,
        g_rtp_raised ? g_rtp_w : cw, g_rtp_raised ? g_rtp_h : ch, g_rtp_raised ? " (rt_pool's)" : st ? " (render_cfg's: below rt_pool's sizes)" : " (render_cfg's)");
}

// Switch 2 SDKs (Ounce) compile with APIBKey (pacibsp / autibsp / retab) and APGAKey (pacga), both process-wide on Linux arm64, except in
// nn::os::detail::FiberImplByHorizon::Initialize (pacia x16, x9; pacia x17, x9) and nn::os::detail::DispatchFiberContext (autiasp), which sign and authenticate
// a newly initialized fiber's entry with APIAKey. On Android, Bionic's pthread_create resets APIAKey to a fresh random key per thread (PR_PAC_RESET_KEYS), so a
// fiber initialized on one thread and entered on another faults at autiasp with SIGILL (FPAC, ESR EC 0x1c: The Legend of Zelda: Ocarina of Time's nn.npln.
// thread, sdk+0x16d40c). Switching those three instructions to APIBKey (pacib / autibsp) keeps the pointer authentication and pacga frame checksum intact across
// threads
static void fiber_pac_apply(module_t *m) {
#if PLAT_ANDROID
    if (strcmp(m->name, "sdk") || m->nro) return;
    uint32_t *w = (uint32_t *)m->base; size_t n = m->text_end / 4;
    for (size_t i = 0; i + 0x90 < n; i++) {
        if (w[i] != 0xDAC10130u || w[i + 4] != 0xDAC10131u) continue;   // pacia x16, x9; ...; pacia x17, x9
        for (size_t j = i + 0x40; j < i + 0x100 && j < n; j++) {
            if (w[j - 3] == 0x9AC233C2u && w[j] == 0xD50323BFu) {        // pacga x2, x30, x2; cmp x2, x1; b.ne; autiasp
                w[i] = 0xDAC10530u; w[i + 4] = 0xDAC10531u; w[j] = 0xD50323FFu;   // pacib x16, x9; pacib x17, x9; autibsp
                LOG("sdk: FiberImplByHorizon / DispatchFiberContext switched from APIAKey to APIBKey (sdk+%#zx / +%#zx)", i * 4, j * 4);
                return;
            }
        }
    }
#else
    (void)m;
#endif
}

static uint8_t *slurp(const char *path, size_t *n) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) die("open %s", path);
    struct stat st; fstat(fd, &st);
    uint8_t *p = malloc(st.st_size);
    if (read(fd, p, st.st_size) != st.st_size) die("read %s", path);
    close(fd); *n = st.st_size; return p;
}

// Pointer authentication, host side. Switch 2 modules return through RETAA/RETAB
// in every function that has a PAC prologue. On a CPU without FEAT_PAuth
// (Armv8.2: Cortex-A78/X1 and older, so Snapdragon 888) the HINT forms
// (PACIBSP/AUTIBSP) run as NOP, so the return address is never signed, but
// RETAA/RETAB are UNDEFINED and trap. Trapping them would cost a signal round
// trip per call, so rewrite them here, once, while the text is still writable:
// RETAB/RETAA become RET, which is exactly what the failed (NOP) signing leaves
// valid. The cold PAC instructions stay in crash.c's SIGILL path -- the register
// forms as NOPs, PACGA computed, since it produces a value and has no
// single-instruction stand-in. Android only: the Apple hosts always have PAuth (crash.c's dm_host_has_pac returns 1 there), and the
// host unit tests (dm/host/tests, t_nro) compile loader.c without crash.c
static void pac_patch_text(module_t *m) {
#if PLAT_ANDROID
    int dm_host_has_pac(void);   // crash.c
    if (dm_host_has_pac()) return;   // the CPU signs return addresses for real: RETAB must stay RETAB
    uint32_t *w = (uint32_t *)m->base;
    const size_t n = (size_t)(m->text_end / 4);
    size_t cnt = 0;
    for (size_t i = 0; i < n; i++) {
        const uint32_t v = w[i];
        if (v == 0xD65F0FFFu || v == 0xD65F0BFFu) { w[i] = 0xD65F03C0u; cnt++; }   // RETAB / RETAA -> RET
    }
    if (cnt) LOG("%s: %zu RETAB/RETAA returns rewritten to RET (host CPU has no PAC)", m->name, cnt);
#else
    (void)m;
#endif
}

// PEANUTS(upstream-candidate): general host fix, not Peanuts-specific — reserves a module arena so Android's mmap layout matches the console's (Link's Awakening OOB read).
// Modules back to back in load order, as Horizon's rtld places them (main, subsdk*, sdk adjacent, each after the last): a game may read a little past its own module and get
// the next one's bytes without a fault. The Legend of Zelda: Link's Awakening builds its main camera actor with actor profile 0xFFFF and indexes the profile table with it
// unchecked (main+0x1c180): the byte read, main+0x214c889, lies in subsdk0 on the console, and on the Mac too, where vm_allocate hands out ascending addresses and the
// modules happen to be adjacent; Linux's mmap goes top-down, left the address unmapped, and the read faulted (Thor, 2026-11-11). One PROT_NONE arena is reserved for
// the modules' spans (the sizes map_image computes) and each image is placed at the next cursor, so the layout is the console's up to the patch area each module carries.
// DM_MODULE_ARENA=0: separate mappings, as before
static uint8_t *g_arena, *g_arena_cur, *g_arena_end;
static int g_arena_shared;   // the arena is a memfd mapped PROT_NONE (a run with a hook module, hook_pack below): a module's pages are opened, not mapped again
#define ARENA_TAIL ((size_t)1 << 20)   // PEANUTS
static uint8_t *g_tail, *g_tail_end;   // PEANUTS: the arena's pages after the last module
// PEANUTS: the next size bytes (whole 16 KiB pages) after the last module, readable, writable and zero, or NULL (no arena, or its tail is used up)
void *dm_module_arena_tail(size_t size) {
    if (!g_tail || !size || (size & 0x3FFF) || size > (size_t)(g_tail_end - g_tail)) return NULL;
    uint8_t *p = mmap(g_tail, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) return NULL;
    g_tail += size; return p;
}
// PEANUTS begin: a run with an exlaunch-style hook module (dm.h g_hook_pack). The test is ModdedBuild.exlaunchWarning's: a module a mod supplied (pack.tsv's mod_build
// rows; main never counts) whose bytes hold "exlaunch" or "exl::" in any case, or a subsdk9 from a mod (exlaunch's own default). Only such a run changes; every other
// pack maps and answers exactly as before
int g_hook_pack; uint8_t *g_rtld; static char g_hook_name[32];
// The profile's own module list (game.tsv modules row, copied into the pack), for the subsdk9 test below; 1 when it names subsdk9, 0 when it does not, -1 when there is no list to read
static int profile_has(const char *dir, const char *name) {
    char path[1100], line[512]; snprintf(path, sizeof path, "%s/game.tsv", dir);
    FILE *f = fopen(path, "r"); if (!f) return -1;
    int r = -1; size_t nl = strlen(name);
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "modules\t", 8)) continue;
        r = 0;
        for (char *t = strtok(line + 8, " \t\r\n"); t; t = strtok(NULL, " \t\r\n")) if (strlen(t) == nl && !strcmp(t, name)) r = 1;
        break;
    }
    fclose(f); return r;
}
static int hook_pack(const char *dir, const char **mdir, const char **names, int n) {
    char path[1100], line[256], name[32]; snprintf(path, sizeof path, "%s/pack.tsv", dir);
    FILE *f = fopen(path, "r"); if (!f) return 0;
    int hit = 0;
    while (!hit && fgets(line, sizeof line, f)) {
        if (sscanf(line, "mod_build\t%31[^=]=", name) != 1 || !strcmp(name, "main")) continue;
        for (int i = 0; i < n && !hit; i++) {
            if (strcmp(names[i], name)) continue;
            // ModdedBuild.exlaunchWarning counts subsdk9 without a marker only when the profile had none (the mod added it); a mod that replaces the game's own subsdk9 needs the marker
            if (!(hit = !strcmp(name, "subsdk9") && !profile_has(dir, name))) {
                snprintf(path, sizeof path, "%s/%s.patched.bin", mdir[i], name);
                size_t sz; uint8_t *b = slurp(path, &sz);
                for (size_t k = 0; k + 5 <= sz && !hit; k++)
                    hit = (b[k] | 0x20) == 'e' && (!strncasecmp((char *)b + k, "exl::", 5) || (k + 8 <= sz && !strncasecmp((char *)b + k, "exlaunch", 8)));
                free(b);
            }
            if (hit) {
                snprintf(g_hook_name, sizeof g_hook_name, "%s", name);
                LOG("%s comes from a mod and is an exlaunch-style hook module: shared module memory for its hooks, a stand-in rtld before main", name);
                if (getpagesize() != 4096) LOG("[RED] host pages are %d bytes: exlaunch writes its hooks through 4 KiB views, which cannot be mapped here, so the hooks will not take effect (hook modules need a 4 KiB-page device)", getpagesize());
            }
        }
    }
    fclose(f); return hit;
}
// The stand-in rtld (dm.h g_rtld). exlaunch's FindModules walks svcQueryMemory up from address 0, takes the first code / read-only / data triple for rtld and the next for
// main, and asserts both. The host has no rtld, so three pages before main play it: code (the entry word and a MOD0 header with no tables: exlaunch only records where it
// is), read-only (the module path "rtld", which exlaunch's log prints) and data. svcQueryMemory reports them as a module (hle_svc.c)
static void rtld_standin(uint8_t *p) {
    static const uint32_t code[] = {0, 8, 0x30444f4d /* "MOD0" */}, path[] = {0, 4};
    if (mprotect(p, 3 * RTLD_PAGE, PROT_READ | PROT_WRITE)) die("stand-in rtld mprotect");
    memcpy(p, code, sizeof code); memcpy(p + RTLD_PAGE, path, sizeof path); memcpy(p + RTLD_PAGE + sizeof path, "rtld", 4);
    if (mprotect(p, RTLD_PAGE, PROT_READ | PROT_EXEC) || mprotect(p + RTLD_PAGE, RTLD_PAGE, PROT_READ)) die("stand-in rtld mprotect");
    g_rtld = p;
}
// PEANUTS end
static uint64_t fpslocker_reserve(module_t *m, uint64_t size);
static size_t module_span(module_t *m, const char *dir) {   // what map_image maps for m, before it runs
    if (m->is_arm32) return 0;   // guest32 modules live in their own 4 GiB window
    char path[1024]; snprintf(path, sizeof path, "%s/%s.patched.bin", dir, m->name);
    struct stat st; if (stat(path, &st)) die("stat %s", path);
    size_t image = m->patch_off < 0 ? m->image_size : ((size_t)st.st_size + 0x3FFF) & ~(size_t)0x3FFF;
    return fpslocker_reserve(m, image) + (m->patch_off < 0 ? (size_t)-m->patch_off : 0);
}
static void arena_reserve(module_t *mods, int n, const char *dir) {
    const char *e = getenv("DM_MODULE_ARENA"); if (e && !strcmp(e, "0")) { if (g_hook_pack) { g_hook_pack = 0; LOG("[RED] DM_MODULE_ARENA=0: no shared module memory, the hook module's hooks do not take effect"); } return; }   // PEANUTS: the hook-pack part
    size_t total = 0; for (int i = 0; i < n; i++) total += module_span(&mods[i], dir);
    // PEANUTS: 1 MiB more after the last module, for a companion's helper code (dm_module_arena_tail): with the modules back to back and other mappings
    // on both sides of the arena, no other page within a branch's reach of main is free (Pokemon Sword: main first, three modules after it)
    // PEANUTS: a run with a hook module: the arena is a memfd, so code can get a second, writable view (svcMapProcessMemory), and the stand-in rtld comes first
    uint8_t *a = g_hook_pack ? plat_mem_reserve_shared(3 * RTLD_PAGE + total + ARENA_TAIL) : NULL;
    if (a) { g_arena_shared = 1; rtld_standin(a); a += 3 * RTLD_PAGE; }
    else {   // PEANUTS: no shared memory: the old private arena
        if (g_hook_pack) { g_hook_pack = 0; LOG("[RED] no shared memory for the hook module (memfd or its executable mapping refused): the run goes on as a run without one, and its hooks do not take effect"); }
        a = mmap(NULL, total + ARENA_TAIL, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    }
    if (a == MAP_FAILED) { LOG("[RED] module arena of %#zx bytes not reserved: modules mapped apart", total); return; }
    g_arena = g_arena_cur = a; g_arena_end = a + total; g_tail = g_arena_end; g_tail_end = g_tail + ARENA_TAIL;
    LOG("module arena %p +%#zx: %d modules back to back in load order", a, total, n);
}
// An NRO (nro.tsv, preload_nros) has a mapping of its own, as upstream maps it: the arena is sized for the modules of the game's start (arena_reserve), which are
// the ones the console lays back to back, and an NRO mapped into it found no room ("do not fit in the module arena (0 left)": every pack with NROs, which the
// packer writes since Banana Native v0.3.22). What asks whether an address is the game's code asks the module list (module_of), which holds the NROs too
static uint8_t *module_mmap(const char *name, size_t len, int nro) {   // the next len bytes of the arena, or a mapping of their own without one
    if (!g_arena || nro) return mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (g_arena_cur + len > g_arena_end) die("%s: %#zx bytes do not fit in the module arena (%#zx left)", name, len, (size_t)(g_arena_end - g_arena_cur));
    uint8_t *p = g_arena_shared ? (mprotect(g_arena_cur, len, PROT_READ | PROT_WRITE) ? MAP_FAILED : g_arena_cur)
                                : mmap(g_arena_cur, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);   // PEANUTS: a hook pack's arena is opened, not mapped again
    if (p != MAP_FAILED) g_arena_cur += len;
    return p;
}

// PEANUTS: apply a reviewed Warehouse plan before executable permissions, without changing any pack file.
#include "fpslocker_plan.h"
#include "option_patch.h"
static void option_apply_patches(module_t *m) {
    if (strcmp(m->name, "main") || m->nro) return;
    const char *spec = getenv("DM_OPTION_PATCHES");
    if (!spec || !*spec) return;
    int n = dm_option_patch(spec, m->build_id, m->base, m->text_end);
    if (n < 0) die("Option code patches failed expected-byte/text check (%d); no option writes applied", n);
    if (!n) { LOG("Option code patches: no rows for main build %s; skipped", m->build_id); return; }
    plat_icache_invalidate(m->base, m->text_end);
    LOG("%s: selected option code patches: %d words", m->name, n);
}
static uint64_t fpslocker_reserve(module_t *m,uint64_t size) {
    if (strcmp(m->name,"main")) return size;
    // arena_reserve sizes the same allocation before map_image consumes it.
    if (m->fpslocker_plan) return size + (m->fpslocker_code_off ? 2 * FPW_AUX_PAGE : 0);
    const char *spec=getenv("DM_FPSLOCKER_PLAN");if (!spec || !*spec) return size;
    struct fpw_plan *p=calloc(1,sizeof *p);if (!p) die("FPSLocker plan allocation");
    int n=fpw_plan_parse(spec,m->build_id,p);if (n<0) die("FPSLocker plan is malformed");
    if (!n) { free(p);die("FPSLocker code plan does not match main build %s",m->build_id); }
    int owned=getenv("DM_FPSLOCKER_OWNED") && !strcmp(getenv("DM_FPSLOCKER_OWNED"),"1");
    m->fpslocker_plan=p;m->fpslocker_active=!owned;m->fpslocker_clock=p->clock;
    if (!owned && p->aux) { m->fpslocker_code_off=size;m->fpslocker_data_off=size+FPW_AUX_PAGE;size+=2*FPW_AUX_PAGE; }
    return size;
}
// PEANUTS: aspect rows (game.tsv aspect_plan, aspect_plan.h): the game's own 16:9 number becomes the picture's shape, before code is sealed.
#include "aspect_plan.h"
static void aspect_apply_plan(module_t *m) {
    if (strcmp(m->name,"main") || m->nro) return;
    const char *spec=getenv("DM_ASPECT_PLAN");if (!spec || !*spec) return;
    double shape=asp_shape(getenv("DM_VK_PICTURE_ASPECT"));if (!shape) return;   // 16:9 or no shape: the game as shipped
    struct asp_plan p;int n=asp_plan_parse(spec,m->build_id,&p);
    if (n<0) die("Aspect plan is malformed");
    if (!n) { LOG("[RED] aspect plan: no rows for main build %s; the %.4f picture keeps the game's 16:9 view",m->build_id,shape);return; }
    uint64_t original=m->fpslocker_code_off?m->fpslocker_code_off:m->size;
    n=asp_plan_apply(&p,m->base,original,shape);
    if (n<0) die("Aspect plan for %s failed its expected-word/bounds/width check (%d); nothing written",m->build_id,n);
    for (unsigned i=0;i<p.n;i++) if (p.row[i].off<m->text_end) plat_icache_invalidate(m->base+p.row[i].off,4);
    LOG("%s: aspect plan: %d words for the %.4f picture (restart to change)",m->name,n,shape);
}
static void fpslocker_apply_plan(module_t *m) {
    aspect_apply_plan(m);   // PEANUTS: aspect rows, at the same pre-seal point
    struct fpw_plan *p=m->fpslocker_plan;if (!p) return;
    uint64_t original=m->fpslocker_code_off?m->fpslocker_code_off:m->size;
    int n=fpw_plan_apply(p,m->base,original,m->fpslocker_code_off,m->fpslocker_data_off,!m->fpslocker_active);
    if (n<0) die("FPSLocker plan for %s failed expected-byte/bounds/branch check (%d); no code writes applied",m->build_id,n);
    for (unsigned i=0;i<p->n;i++) {
        struct fpw_insn *row=&p->row[i];
        if (strchr("mro",row->where) && row->off<m->text_end) plat_icache_invalidate(m->base+row->off,4);
    }
    LOG("%s: reviewed FPS code plan: %d words; %s",m->name,n,m->fpslocker_active?"selected":"Game owned (legacy FPS cuts restored)");
    free(p);m->fpslocker_plan=NULL;
}
static void fpslocker_seal(module_t *m) {
    if (!m->fpslocker_code_off) return;
    if (mprotect(m->base+m->fpslocker_code_off,FPW_AUX_PAGE,PROT_READ|PROT_EXEC) ||
        mprotect(m->base+m->fpslocker_data_off,FPW_AUX_PAGE,PROT_READ|PROT_WRITE)) die("FPSLocker auxiliary page permissions");
    plat_icache_invalidate(m->base+m->fpslocker_code_off,FPW_AUX_PAGE);
}
int dm_fpslocker_plan_active(void) { for (int i=0;i<g_nmod;i++) if (g_mod[i].fpslocker_active) return 1;return 0; }
static int fpslocker_clock_selected(void) { for (int i=0;i<g_nmod;i++) if (g_mod[i].fpslocker_clock) return 1;return 0; }

// The dense ARM index may be followed by sparse Thumb entries. Both platforms
// consume the same file, including older images with no Thumb entries.
static void arm32_index(module_t *m, uint32_t gbase, size_t imgsz, uint8_t *code, size_t code_size,
                        const uint8_t *data, size_t size) {
    uint32_t hdr[4];
    if (size < sizeof hdr) die("%s: short tr.idx", m->name);
    memcpy(hdr, data, sizeof hdr);
    if (hdr[0] != ARM32_TR_MAGIC || hdr[1] != ARM32_TR_VERSION) die("%s: bad tr.idx magic/version", m->name);
    size -= sizeof hdr;
    uint32_t text = hdr[2];
    if ((text & 3) || text > imgsz || text > size || hdr[3] > code_size) die("%s: invalid ARM index", m->name);
    size_t extra = size - text;
    if (extra % 8 || extra / 8 > text / 2) die("%s: invalid Thumb index size", m->name);
    m->tr_off = malloc(size);
    if (!m->tr_off) die("%s: cannot allocate tr.idx", m->name);
    memcpy(m->tr_off, data + sizeof hdr, size);
    const uint32_t *pairs = m->tr_off + text / 4;
    for (size_t i = 0; i < extra / 4; i += 2) {
        uint32_t pc = pairs[i], offset = pairs[i+1];
        if (!(pc & 1) || pc >= text || (i && pc <= pairs[i-2]) || (offset & 3) || offset >= hdr[3])
            die("%s: bad Thumb index entry at %#x", m->name, pc);
    }
    m->arm32_desc = (arm32_mod_desc_t){ gbase, text, code, m->tr_off, m->name, (uint32_t)imgsz, (uint32_t)(extra / 8) };
    arm32_register_module(&m->arm32_desc);
}

static uint32_t g_arm32_next_base;

static void map_image32(module_t *m, const char *dir) {
    if (!g_is_arm32) { g_is_arm32 = 1; arm32_runtime_init(); }
    const arm32_layout_t *l = arm32_layout_get();
    if (!g_arm32_next_base) g_arm32_next_base = l->mod_start;
    if (m->image_size > 0xFFFFFFFFull) die("%s: ARM32 image size %#llx out of range", m->name, (unsigned long long)m->image_size);
    uint64_t gbase64 = ((uint64_t)g_arm32_next_base + ARM32_MOD_ALIGN - 1u) & ~(uint64_t)(ARM32_MOD_ALIGN - 1u);
    uint64_t imgsz64 = (m->image_size + ARM32_MOD_ALIGN - 1u) & ~(uint64_t)(ARM32_MOD_ALIGN - 1u);
    if (gbase64 < l->mod_start || gbase64 > l->mod_end || imgsz64 > l->mod_end - gbase64 || imgsz64 > ARM32_GUEST_TOP)
        die("arm32: modules exceed %#x (%s at %#llx +%#llx)", l->mod_end, m->name, (unsigned long long)gbase64, (unsigned long long)imgsz64);
    uint32_t gbase = (uint32_t)gbase64;
    size_t imgsz = (size_t)imgsz64;
    g_arm32_next_base = (uint32_t)(gbase64 + imgsz64);
    m->guest_base32 = gbase;
    m->base = g_guest32_base + gbase;
    m->size = imgsz;
    if (mprotect(m->base, imgsz, PROT_READ | PROT_WRITE)) die("%s arm32 mprotect image (errno %d)", m->name, errno);

    char path[1024];
    snprintf(path, sizeof path, "%s/%s.bin", dir, m->name);
    size_t sz; uint8_t *raw = slurp(path, &sz);
    if (sz > imgsz) die("%s: .bin %#zx > image_size %#zx", path, sz, imgsz);
    memcpy(m->base, raw, sz);
    free(raw);

    // Map translated AArch64 code (.tr.bin) preceded by 16 KiB meta_page holding guest_base32
    snprintf(path, sizeof path, "%s/%s.tr.bin", dir, m->name);
    size_t tr_sz; uint8_t *tr_raw = slurp(path, &tr_sz);
    size_t tr_pad = (tr_sz + 0x3FFFu) & ~0x3FFFull;
    uint8_t *tr_map = mmap(NULL, tr_pad + 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (tr_map == MAP_FAILED) die("%s arm32 mmap tr (%#zx)", m->name, tr_pad);
    *(uint32_t *)tr_map = gbase; // meta_page[0] at tr_base - 0x4000
    uint8_t *tr_base = tr_map + 0x4000;
    memcpy(tr_base, tr_raw, tr_sz);
    free(tr_raw);
    if (mprotect(tr_map, 0x4000, PROT_READ)) die("%s arm32 mprotect meta_page", m->name);
    if (mprotect(tr_base, tr_pad, PROT_READ | PROT_EXEC)) die("%s arm32 mprotect tr_code", m->name);
    plat_icache_invalidate(tr_base, tr_pad);
    m->tr_map = tr_map; m->tr_map_size = tr_pad + 0x4000;

    snprintf(path, sizeof path, "%s/%s.tr.idx", dir, m->name);
    size_t idx_sz; uint8_t *idx_raw = slurp(path, &idx_sz);
    arm32_index(m, gbase, imgsz, tr_base, tr_sz, idx_raw, idx_sz);
    free(idx_raw);
    LOG("%s (arm32): guest %#x +%#zx  tr %p +%#zx", m->name, gbase, imgsz, tr_base, tr_pad);
}

// Seal the code area immediately after copying into anonymous pages (16 KB pages): [0, text_end) and the patch area are read-only+execute, and from then on any write to the code area crashes on the spot;
// what lies between (ro and data on the same page can only go together) is writable
static void map_image(module_t *m, const char *dir) {
    if (m->is_arm32) { map_image32(m, dir); return; }
    char path[1024]; snprintf(path, sizeof path, "%s/%s.patched.bin", dir, m->name);
    size_t sz; uint8_t *raw = slurp(path, &sz);
    if (m->patch_off < 0) {
        // Patch area before the base: file = the first part of the image (text + ro + data) + patch area; bss and the key page are anonymous zero pages. The gap from the patch area's end to the base is left inaccessible (PROT_NONE)
        // With a back patch area (patch_nso.py TWO) the file ends with it, BACK_LEN bytes, copied to BACK_OFF in the image
        uint64_t pre = (uint64_t)-m->patch_off, fl = m->file_image_len, bl = m->back_len;
        if (sz < fl + bl) die("%s is shorter than FILE_IMAGE_LEN %#llx + BACK_LEN %#llx", path, (unsigned long long)fl, (unsigned long long)bl);
        m->size = fpslocker_reserve(m,m->image_size); m->patch_len = (sz - bl - fl + 0x3FFF) & ~0x3FFFull;
        if (m->patch_len > pre) die("%s patch area of %#llx bytes does not fit in the %#llx before the base", path, (unsigned long long)m->patch_len, (unsigned long long)pre);
        uint8_t *a = module_mmap(m->name, pre + m->size, m->nro);   // PEANUTS: module arena (see above)
        if (a == MAP_FAILED) die("%s mmap %#llx", m->name, (unsigned long long)(pre + m->size));
        m->base = a + pre;
        memcpy(m->base, raw, fl); memcpy(a, raw + fl, sz - bl - fl); if (bl) memcpy(m->base + m->back_off, raw + sz - bl, bl);
        free(raw); install_key_page(m); window_apply(m); fiber_pac_apply(m); pac_patch_text(m); rt_pool_apply(m); option_apply_patches(m); fpslocker_apply_plan(m);
        if (bl && mprotect(m->base + m->back_off, bl, PROT_READ | PROT_EXEC)) die("%s mprotect back patch", m->name);
        uint64_t rx = (m->text_end + 0x3FFF) & ~0x3FFFull;
        if (mprotect(m->base, rx, PROT_READ | PROT_EXEC)) die("%s mprotect text", m->name);
        if (mprotect(a, m->patch_len, PROT_READ | PROT_EXEC)) die("%s mprotect patch", m->name);
        if (pre > m->patch_len && mprotect(a + m->patch_len, pre - m->patch_len, PROT_NONE)) die("%s mprotect gap", m->name);
        fpslocker_seal(m);
        return;
    }
    m->size = fpslocker_reserve(m,(sz + 0x3FFF) & ~0x3FFFull);
    m->base = module_mmap(m->name, m->size, m->nro);   // PEANUTS: module arena (see above)
    if (m->base == MAP_FAILED) die("%s mmap", m->name);
    memcpy(m->base, raw, sz); free(raw); install_key_page(m); window_apply(m); fiber_pac_apply(m); pac_patch_text(m); rt_pool_apply(m); option_apply_patches(m); fpslocker_apply_plan(m);
    uint64_t rx = (m->text_end + 0x3FFF) & ~0x3FFFull;
    if (mprotect(m->base, rx, PROT_READ | PROT_EXEC)) die("%s mprotect text", m->name);
    uint64_t po = m->patch_off & ~0x3FFFull;
    if (mprotect(m->base + po, m->size - po, PROT_READ | PROT_EXEC)) die("%s mprotect patch", m->name);
    fpslocker_seal(m);
}
#endif

// PEANUTS begin: cross-module branches of a build with code mods (dm/tools/xmod.py, patch_nso.py --xmod). A mod made for the console may branch straight from one
// module into another at the distance the two have there, each right after the one before it: Luminescent Platinum for Pokemon Brilliant Diamond 1.3.0 patches 106
// b / bl into main that go to the subsdk1 it adds (at main+0x5708000 on the console), and that module calls main 1,228 times the same way. Here every module carries
// its key page and patch area, so the distances differ, and each such branch ran into whatever stood there. <module>.xmod.tsv lists them: the instruction's offset in
// the image, b or bl, the module it goes to and the offset there; once every module has its base, each instruction's imm26 is set to reach that place. A row that
// cannot be kept stops the start with its reason (a module that is not loaded, a table of another build, a distance beyond the 128 MB a branch reaches: the modules
// must stand in the arena). The text is sealed by then (map_image): its pages are opened for the writes and sealed again. Not on iOS, whose code is signed in the
// executable and which loads no pack
// The same for an address such a module keeps as data, a ptr row: a relative relocation whose addend lies outside the module (that mod's subsdk1 has 116 in its GOT, for
// globals of main: slot +0x5b050, addend -0xada100, main+0x4c2df00 on the console) gave the console's distance from this module's base, 0x170000 off here; the game
// read 0 through it and stopped at subsdk1+0x172b8. The slot gets the target's real address once the module is relocated (relocate() writes base + addend there first)
#if !PLAT_IOS
static module_t *xmod_named(const char *name) { for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, name)) return &g_mod[i]; return NULL; }
// ptrs 0: the table's b / bl rows, before relocation; 1: its ptr rows, after it. into: rows applied, by target module
static unsigned xmod_apply(module_t *m, const char *dir, unsigned *into, int ptrs) {
    char path[1024]; snprintf(path, sizeof path, "%s/%s.xmod.tsv", dir, m->name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    typedef struct { uint64_t off, toff; module_t *to; int bl; } row_t;
    row_t *rows = NULL; size_t n = 0, cap = 0;
    char line[256], kind[8], to[32]; unsigned long off, toff;
    uint64_t lo = ~0ull, hi = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') {
            char id[40] = "";
            if (sscanf(line, "# BUILD_ID %39s", id) == 1 && *m->build_id && strcmp(id, m->build_id)) die("%s is of build %s, %s is %s: build the game with its mods again", path, id, m->name, m->build_id);
            continue;
        }
        int isptr = 0;
        if (sscanf(line, "%lx %7s %31s %lx", &off, kind, to, &toff) != 4 || (strcmp(kind, "b") && strcmp(kind, "bl") && !(isptr = !strcmp(kind, "ptr"))))
            die("%s: not a row of offset, b / bl / ptr, module, offset: %s", path, line);
        module_t *t = xmod_named(to);
        if (!t || t == m) die("%s: %s+%#lx goes into %s, which is not loaded (the modules come from pack.tsv's modules row): build the game with its mods again", path, m->name, off, to);
        if (isptr) {   // a word of the module's own data (after its code, before bss and the key page), holding an address anywhere in the target's image
            uint64_t end = m->key_page_off < m->size ? m->key_page_off : m->size;
            if ((off & 7) || off < m->text_end || off + 8 > end || toff >= t->key_page_off) die("%s: the pointer at %s+%#lx to %s+%#lx is outside the modules' data", path, m->name, off, to, toff);
        } else if ((off & 3) || off + 4 > m->text_end || (toff & 3) || toff >= t->text_end) die("%s: %s+%#lx to %s+%#lx is outside the code", path, m->name, off, to, toff);
        if (isptr != ptrs) continue;
        if (n == cap && !(rows = realloc(rows, (cap = cap ? cap * 2 : 256) * sizeof *rows))) die("%s: out of memory", path);
        rows[n++] = (row_t){off, toff, t, !strcmp(kind, "bl")};
        if (off < lo) lo = off;
        if (off + 4 > hi) hi = off + 4;
    }
    fclose(f);
    if (!n) { free(rows); return 0; }
    if (ptrs) {   // data pages: writable as map_image left them (only the code and the key page are sealed)
        for (size_t i = 0; i < n; i++) { *(uint64_t *)(m->base + rows[i].off) = (uint64_t)(uintptr_t)(rows[i].to->base + rows[i].toff); into[rows[i].to - g_mod]++; }
        free(rows);
        return (unsigned)n;
    }
    lo &= ~0x3FFFull; hi = (hi + 0x3FFF) & ~0x3FFFull;
    if (mprotect(m->base + lo, hi - lo, PROT_READ | PROT_WRITE)) die("%s mprotect text for its cross-module branches", m->name);
    for (size_t i = 0; i < n; i++) {
        uint32_t *w = (uint32_t *)(m->base + rows[i].off);
        if ((*w & 0x7C000000) != 0x14000000 || (int)(*w >> 31) != rows[i].bl) die("%s: %s+%#llx holds %08x, not the %s the table names: the table is not this image's", path, m->name, (unsigned long long)rows[i].off, *w, rows[i].bl ? "bl" : "b");
        int64_t d = (int64_t)(uintptr_t)(rows[i].to->base + rows[i].toff) - (int64_t)(uintptr_t)w;
        if (d < -((int64_t)1 << 27) || d >= ((int64_t)1 << 27))
            die("%s+%#llx %s to %s+%#llx: %lld MB apart here, more than the 128 MB a branch reaches (the mod's modules must stand back to back: the module arena, DM_MODULE_ARENA)",
                m->name, (unsigned long long)rows[i].off, rows[i].bl ? "bl" : "b", rows[i].to->name, (unsigned long long)rows[i].toff, (long long)(d / (1 << 20)));
        *w = (*w & 0xFC000000) | ((uint32_t)(d >> 2) & 0x3FFFFFF);
        into[rows[i].to - g_mod]++;
    }
    if (mprotect(m->base + lo, hi - lo, PROT_READ | PROT_EXEC)) die("%s mprotect text", m->name);
    plat_icache_invalidate(m->base + lo, hi - lo);
    free(rows);
    return (unsigned)n;
}
static unsigned g_xmod_b[64][64];   // branches aimed before relocation, by module and target: logged with the pointers
#endif
// Every module's table: its branches (ptrs 0) after all modules are mapped and before anything is relocated or run, its pointers (ptrs 1) right after relocation.
// One log line then: xmod: main 106 branches into subsdk1; subsdk1 1228 branches and 116 pointers into main
static void xmod_apply_all(const char **mdir, int ptrs) {
#if !PLAT_IOS
    char log[1024] = ""; size_t at = 0;
    for (int i = 0; i < g_nmod && i < 64; i++) {
        unsigned into[64] = {0};
        xmod_apply(&g_mod[i], mdir[i], ptrs ? into : g_xmod_b[i], ptrs);
        for (int k = 0; ptrs && k < g_nmod && k < 64; k++) if ((g_xmod_b[i][k] || into[k]) && at < sizeof log - 1) {
            at += (size_t)snprintf(log + at, sizeof log - at, "%s%s", at ? "; " : "", g_mod[i].name);
            if (g_xmod_b[i][k] && at < sizeof log - 1) at += (size_t)snprintf(log + at, sizeof log - at, " %u branches", g_xmod_b[i][k]);
            if (into[k] && at < sizeof log - 1) at += (size_t)snprintf(log + at, sizeof log - at, "%s %u pointers", g_xmod_b[i][k] ? " and" : "", into[k]);
            if (at < sizeof log - 1) at += (size_t)snprintf(log + at, sizeof log - at, " into %s", g_mod[k].name);
        }
    }
    if (at) LOG("xmod: %s", log);
#else
    (void)mdir; (void)ptrs;
#endif
}
// PEANUTS end

static char g_module_dir[1024];   // the folder the modules were loaded from (dm_module_dir)
const char *dm_module_dir(void) { return g_module_dir; }
static char g_main_dir[1024];   // the folder main was loaded from: the pack's, or its variant's (DM_PATCH_VARIANT)
const char *dm_main_dir(void) { return *g_main_dir ? g_main_dir : g_module_dir; }

// DM_PATCH_VARIANT=<name> (the launcher's Game settings › Aspect ratio: 43 for a native 4:3 mod): a module the pack has under <dir>/<name>/ (pack_android.py
// rewrite_variants, patch_nso.py VARIANT_CUTS) is loaded from there with its tables; the others, and every module without the switch, from dir
static const char *variant_dir(const char *dir, const char *name, char *buf, size_t n) {
    const char *v = getenv("DM_PATCH_VARIANT");
    if (!v || !*v || strchr(v, '/') || strchr(v, '.')) return dir;
    char p[1100]; snprintf(p, sizeof p, "%s/%s", dir, v);
    if (access(p, R_OK)) { static int told; if (!told++) LOG("[RED] DM_PATCH_VARIANT=%s: the pack has no %s/ folder (Prepare again makes it): the game runs without the variant", v, v); return dir; }
    snprintf(p, sizeof p, "%s/%s/%s.patched.bin", dir, v, name);
    if (access(p, R_OK)) return dir;   // a module the variant leaves as it is
    snprintf(buf, n, "%s/%s", dir, v);
    LOG("%s: variant %s (%s)", name, v, buf);
    return buf;
}

void load_modules(const char *dir, const char **names, int n) {
    static char vdirs[64][1024]; const char *mdir[64];
    if (n > 64) die("%d modules: the loader takes 64", n);
    strlcpy(g_module_dir, dir, sizeof g_module_dir);
    for (int i = 0; i < n; i++) {
        mdir[i] = variant_dir(dir, names[i], vdirs[i], sizeof vdirs[i]);
        if (!strcmp(names[i], "main")) strlcpy(g_main_dir, mdir[i], sizeof g_main_dir);   // main's own folder (a variant's): the cheat engine reads main.changed.tsv there
    }
    // Map everything and parse the symbol tables first, then relocate all at once (cross-module symbols must all be in place first)
    // DM_BOOTPROF: breakdown of ① host loading (milliseconds), to set the upper bound for ③ pre-relocation / mmap
    uint64_t t0 = now_ns(), tm = 0, tp = 0, tg = 0, tr = 0, t;
    FILE *nros = open_nros(dir);
    allocate_modules(n, nros);
    for (int i = 0; i < n; i++) {
        module_t *m = &g_mod[i];
        strlcpy(m->name, names[i], sizeof m->name);
        read_layout(m, mdir[i]);
    }
    uint64_t arm32_total = 0; int any_arm32 = 0;
    for (int i = 0; i < n; i++) if (g_mod[i].is_arm32) {
        any_arm32 = 1;
        if (g_mod[i].image_size > 0xFFFFFFFFull) die("%s: ARM32 image size %#llx out of range", g_mod[i].name, (unsigned long long)g_mod[i].image_size);
        uint64_t imgsz = (g_mod[i].image_size + ARM32_MOD_ALIGN - 1u) & ~(uint64_t)(ARM32_MOD_ALIGN - 1u);
        if (imgsz > 0xFFFFFFFFull || arm32_total > 0xFFFFFFFFull - imgsz) die("%s: ARM32 modules exceed the 4 GiB guest window", g_mod[i].name);
        arm32_total += imgsz;
    }
    if (any_arm32 && arm32_layout_init((uint32_t)arm32_total))
        die("arm32: modules (%#llx bytes) do not fit in the 4 GiB guest window", (unsigned long long)arm32_total);
    plat_slots_init();
#if PLAT_ANDROID
    int has_a64 = 0; for (int i = 0; i < n; i++) if (!g_mod[i].is_arm32) has_a64 = 1;
    g_hook_pack = hook_pack(dir, mdir, names, n);   // PEANUTS: a hook module changes the arena (see hook_pack)
    if (g_hook_pack) for (int i = 0; i < n; i++) g_mod[i].hook = !strcmp(g_mod[i].name, g_hook_name);   // PEANUTS
    if (has_a64) arena_reserve(g_mod, n, dir);   // PEANUTS: module arena (see above)
#endif
    for (int i = 0; i < n; i++) {
        module_t *m = &g_mod[i];
        t = now_ns(); map_image(m, mdir[i]); tm += now_ns() - t;   // On return the code area is already read-only+execute; from here on the loader only writes data
        if (!i && !m->is_arm32) tsd_check();
        t = now_ns(); parse_dynamic(m); tp += now_ns() - t;
        if (!m->is_arm32) { t = now_ns(); register_gates(m, mdir[i]); tg += now_ns() - t; }
        LOG("%s: base %p size %#zx", names[i], m->base, m->size);
        m->loaded = 1; g_loaded[g_nloaded++] = m; g_nmod++;
    }
    xmod_apply_all(mdir, 0);   // PEANUTS: a code mod's branches between modules (see xmod_apply)
    force_init();
    t = now_ns(); for (int i = 0; i < g_nmod; i++) relocate(&g_mod[i]); tr = now_ns() - t;
    xmod_apply_all(mdir, 1);   // PEANUTS: and the addresses of another module it keeps as data, over what relocate() wrote there
    force_check();
    preload_nros(dir, nros);   // mapped now, relocated when the game loads them (hle_ro.c)
    { void hlecount_seal(void); hlecount_seal(); }   // DM_HLECOUNT: relocation done, seal the counting stub pages as read-only executable
    if (getenv("DM_SYMCHECK")) LOG("DM_SYMCHECK: %lu symbol lookups at load time, hash and linear disagree %lu", g_symchk_n, g_symchk_bad);
    if (g_flag.bootprof) LOG("① breakdown: mapping (read + copy + seal pages) %.1f ms, dynamic section parsing %.1f ms, gate registration %.1f ms, relocation + forced takeover %.1f ms, total %.1f ms",
                             tm / 1e6, tp / 1e6, tg / 1e6, tr / 1e6, (now_ns() - t0) / 1e6);
}

// PEANUTS: hle_svc.c's; units linked without it (host unit tests) take this one, which has no views to check
__attribute__((weak)) void svc_hook_views_check(void) {}
// Plays the role of rtld's InitModules (rtld+0x830): call each module's DT_INIT in forward order of the load list.
// The timing is decided by nn::init::Start: after nninitStartup and _init_libc2, before nnMain (the 4th argument callback of Start).
void run_module_inits(void) {
    for (int i = 0; i < g_nmod; i++) {
        module_t *m = &g_mod[i];
        // PEANUTS begin: DM_MOD_INIT_ARRAY=1 (a test switch, off by default): a module without DT_INIT that has an init_array (a mod's own module built with
        // devkitA64, such as Luminescent Platinum's subsdk1: 5 entries, static constructors) gets its entries called here in order. rtld calls DT_INIT only,
        // so by default they do not run, as far as is known on the console either; the switch is for a mod whose globals read as zero without them
        if (!m->init && !m->nro && m->init_arraysz >= 8 && getenv("DM_MOD_INIT_ARRAY") && *getenv("DM_MOD_INIT_ARRAY") == '1') {
            LOG("%s: no DT_INIT: its %llu init_array entries are called (DM_MOD_INIT_ARRAY=1)", m->name, (unsigned long long)(m->init_arraysz / 8));
            for (uint64_t k = 0; k < m->init_arraysz / 8; k++) {
                uint64_t f; memcpy(&f, m->base + m->init_array + 8 * k, 8);
                if (f && f != (uint64_t)-1) ((void (*)(void))(uintptr_t)f)();
            }
            continue;
        }
        // PEANUTS end
        if (!m->init || m->nro) continue;   // an NRO's init runs when the game loads it (hle_ro.c)
        if (m->is_arm32) {
            LOG("%s (arm32): DT_INIT +%#llx (init_array %llu entries)", m->name, (unsigned long long)m->init, (unsigned long long)(m->init_arraysz / 4));
            arm32_call(m->guest_base32 + (uint32_t)m->init, 0, 0, 0, 0);
            continue;
        }
        LOG("%s: DT_INIT +%#llx (init_array %llu entries)", m->name, m->init, m->init_arraysz / 8);
        ((void (*)(void))(m->base + m->init))();
        if (g_hook_pack) svc_hook_views_check();   // PEANUTS: a hook module writes its hooks in its init, through views it may keep (hle_svc.c)
    }
}
