// Common header of the native Switch host (multi-module).
#pragma once
#include <pthread.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "game_profile.h"   // constants of the current game profile (generated from dm/games/<id>/game.tsv, chosen by the Makefile's GAME)
#include "arm32.h"

// Explicit host work does not occupy a guest core (Metal submission, or a blocked native codec lock). A contended host mutex must count as blocked: a signal's same-core handoff
// can otherwise wait forever for a peer that needs the signaller's native lock. Uncontended locks retain guest ordering; the counter nests inside existing host work.
extern __thread _Atomic int dm_host_work;
static inline int dm_host_mutex_lock(pthread_mutex_t *mutex) {
    int r = pthread_mutex_trylock(mutex);
    if (r != EBUSY) return r;
    dm_host_work++;
    r = pthread_mutex_lock(mutex);
    dm_host_work--;
    return r;
}
// Joining a native helper releases the guest core while that helper finishes; preserve any enclosing host-work scope.
static inline int dm_host_thread_join(pthread_t thread, void **result) {
    dm_host_work++;
    int r = pthread_join(thread, result);
    dm_host_work--;
    return r;
}

// The message and its newline in one fprintf call: fprintf holds the stream's lock for the whole call, so another thread's line cannot land between them.
// C evaluates the arguments before the call, so none runs with stderr's lock held. An argument may run guest code that asks the host for a lock (svcGetInfo
// takes g_map_lock); while a thread held stderr's lock across it, a thread that held that lock and logged waited for stderr, and each waited for the other (#2314)
#define LOG(fmt, ...) ((void)fprintf(stderr, "[dm] " fmt "\n", ##__VA_ARGS__))
#define die(...) do { LOG("FATAL " __VA_ARGS__); abort(); } while (0)
#include "plat/plat.h"   // the services whose system interface differs between Apple and Android (time, thread slots, thread suspension, memory copies, ...)

typedef struct { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; } Elf64_Sym;
typedef struct { int64_t d_tag; union { uint64_t d_val, d_ptr; } d_un; } Elf64_Dyn;
typedef struct { uint64_t r_offset, r_info; int64_t r_addend; } Elf64_Rela;
typedef struct { uint32_t st_name, st_value, st_size; uint8_t st_info, st_other; uint16_t st_shndx; } Elf32_Sym;
typedef struct { int32_t d_tag; union { uint32_t d_val, d_ptr; } d_un; } Elf32_Dyn;
typedef struct { uint32_t r_offset, r_info; } Elf32_Rel;
#define ELF64_R_SYM(i) ((i) >> 32)
#define ELF64_R_TYPE(i) ((i) & 0xffffffff)
#define ELF32_R_SYM(i) ((i) >> 8)
#define ELF32_R_TYPE(i) ((i) & 0xff)
enum { DT_HASH = 4, DT_INIT = 12, DT_FINI = 13, DT_RELA = 7, DT_RELASZ = 8, DT_REL = 17, DT_RELSZ = 18, DT_JMPREL = 23, DT_PLTRELSZ = 2, DT_SYMTAB = 6, DT_STRTAB = 5,
       DT_INIT_ARRAY = 25, DT_INIT_ARRAYSZ = 27, DT_RELRSZ = 35, DT_RELR = 36 };
enum { R_AARCH64_ABS64 = 257, R_AARCH64_GLOB_DAT = 1025, R_AARCH64_JUMP_SLOT = 1026, R_AARCH64_RELATIVE = 1027 };
enum { R_ARM_ABS32 = 2, R_ARM_GLOB_DAT = 21, R_ARM_JUMP_SLOT = 22, R_ARM_RELATIVE = 23 };
#define ELF64_ST_BIND(i) ((i) >> 4)            // symbol binding: 0 = STB_LOCAL, 2 = STB_WEAK
#define ELF64_ST_VISIBILITY(o) ((o) & 3)       // visibility: 0 = STV_DEFAULT
enum { STB_LOCAL = 0, STB_WEAK = 2, STV_DEFAULT = 0 };

// Run-time state of one NSO module
typedef struct {
    char name[16];
    uint8_t *base;             // Start address of the image (including the patch area) in the host address space
    size_t size;
    size_t guest_size;         // Horizon module span through MOD0's page-aligned bss end, excluding rewriter pages
    uint64_t text_end, ro_off, data_off, key_page_off, key_page_size;   // From the rewriter fixups header
    uint64_t ue_malloc_vt;     // Unreal's FMallocBinned3 vtable, found by the rewriter (patch_nso.py, ue_malloc.py; hle_uemalloc.c); 0 = none
    unsigned ue_malloc_slot;   // the slot of its name getter, which names the slot layout
    uint64_t ue_malloc_self, ue_malloc_self_ptr;   // GMalloc, and the GOT slot of the variable that holds its address, which the cut constructor would have set (ue_malloc.py self_stores); 0 = none
    uint64_t ue_tls_alloc, ue_tls_free;   // the thread-local allocator pair over the cut FMallocBinned3 object (ue_malloc.py tls_pair; hle_uemalloc.c); 0 = none
    uint64_t ue3_gmalloc_obj, ue3_gmalloc_vt, ue3_gmalloc_cut;   // PEANUTS: Unreal Engine 3's GMalloc setup cut by the rewriter (patch_nso.py ue3_gmalloc_sites): its object, vtable and cut; 0 = none
    uint64_t fps_target_ptr;   // a target frame rate the game steps by, an int32 at [main + fps_target_ptr] + fps_target_field (patch_nso.py, fps_target.py; hle_fpslock.c); 0 = none
    uint32_t fps_target_field;
    struct { char name[32]; uint64_t off; } ue_cvar[8];   // Unreal console variables found by their registered names (patch_nso.py, ue_cvar.py; UE_CVAR:<name>): each one's TAutoConsoleVariable
    int n_ue_cvar;
    uint64_t fps_state_off;    // frame step state page (patch_nso.py FRAME_STEP: Tears of the Kingdom 1.4.3 and Breath of the Wild 1.9.0 main); 0 = none
    uint64_t fps_limit_state_off;   // selected host limit without an engine frame step
    uint64_t fpslocker_code_off, fpslocker_data_off;   // reviewed loader code/data pages; no on-disk ABI
    unsigned fpslocker_active, fpslocker_clock;
    void *fpslocker_plan;
    int64_t patch_off;         // patch area relative to the base; negative = before the base (image too large, see patch_nso.py FAR), and size does not include it
    uint64_t image_size, file_image_len, patch_len;   // only with the patch area before the base: whole image (with bss and key page), length of the image part of the file, patch area length
    uint64_t back_off, back_len;   // a second patch area after the image (patch_nso.py TWO: a text longer than a B reaches), inside size; 0 = none
    char build_id[33];         // First 16 bytes of the NSO build ID (hex); empty for older build outputs
    unsigned key_idx[4];       // key page index of each thread slot (K18, KTLS, KTLR, KGATE)
    const Elf64_Dyn *dyn;
    const Elf64_Sym *symtab;
    const char *strtab;
    unsigned nsym;
    uint32_t *symh; unsigned symh_mask;   // Name hash table of defined symbols (open addressing, stores symbol indices; for a duplicated name only the smallest index is kept = the first hit of a linear scan)
    uint64_t init, init_array, init_arraysz;   // init = DT_INIT (the module's _init: registers the DSO and runs this module's init_array)
    uint64_t fini;             // DT_FINI (nn::ro::UnloadModule calls it)
    // NRO modules (nn::ro, loader.c "NRO modules"): mapped at start like the others, but they take part in symbol lookups only between LoadModule and UnloadModule
    int nro;
    _Atomic int loaded;        // the profile's modules always; NRO activation also synchronizes with borrowed stack backing
    uint8_t sha256[32];        // an NRO's SHA-256 (what the game's NRR registers; LoadModule finds the module by the image it passes)
    uint32_t nro_size;         // an NRO's file size (header +0x18), the bytes the hash covers
    uint8_t *pristine; size_t pristine_len;   // an NRO's initialized data as rewritten; reload restores this and zeroes its bss
    unsigned loads;            // how many times the game loaded it
    int hook;                  // PEANUTS: the exlaunch-style hook module of a hook run (loader.c hook_pack): the only module svcSetProcessMemoryPermission may change
    // 32-bit ARM (AArch32) module state (when is_arm32 != 0)
    int is_arm32;
    uint32_t guest_base32;     // 32-bit guest load base inside g_guest32_base
    uint32_t tr_code_size;     // size of translated AArch64 code (.tr.bin)
    const Elf32_Dyn *dyn32;
    const Elf32_Sym *symtab32;
    uint8_t *tr_map; size_t tr_map_size;
    uint32_t *tr_off;
    arm32_mod_desc_t arm32_desc;
} module_t;

extern module_t *g_mod;         // allocated once from the NSO list and NRO manifest; module addresses stay stable
extern int g_nmod;
// main's build ID (empty if none): code with fixed addresses in a game's module runs only on the build they were found in
static inline const char *dm_main_build(void) { for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "main")) return g_mod[i].build_id; return ""; }
// Four thread-local slots: K18 = the Switch's x18, KTLS = tpidr_el0, KTLR = tpidrro_el0 (ThreadLocalRegion), KGATE = host gate entry (dm_slot_get / dm_slot_set, plat.h);
// where each lies is written into the key page by the loader

void load_modules(const char *dir, const char **names, int n);
const char *dm_module_dir(void);   // the folder load_modules read the modules and the rewriter's tables from (the cheat engine reads main.changed.tsv there)
const char *dm_main_dir(void);   // the folder main and its tables were loaded from: dm_module_dir, or its variant folder <dir>/<DM_PATCH_VARIANT> (loader.c)
void run_module_inits(void);
module_t *nro_find(const uint8_t sha256[32]);   // the mapped NRO with this hash (loader.c)
int nro_refused(const uint8_t sha256[32]);      // an NRO the pack refused (an online SDK, nro.tsv "refused")
void *nro_import_stub(const char *name);       // what an import of name binds to when no module defines it, taken under the module lock (loader.c)
int eos_standin_on(void);                      // the offline Epic Online Services stand-in answers (hle_eos.c, eos_standin.h): the game's modules include the SDK, DM_EOS_STANDIN overrides
int eos_sdk_in_modules(void);                  // the game's modules include the EOS SDK: a refused online-SDK row in nro.tsv, or an NRO exporting EOS_Platform_Create (loader.c)
void nro_load(module_t *m);     // relocate an NRO against the loaded modules and bind the earlier modules' imports it defines (the caller runs its init)
void nro_unload(module_t *m);   // take an NRO out of the lookups and bind the imports that pointed into it again
int svc_nro_deactivate(module_t *m);   // mark inactive under the memory map lock, refusing while a stack borrows its data
void *module_sym(module_t *m, const char *name);
int dm_sdk_major(void);   // SDK major version from the sdk module's version string (loader.c); 0 = unknown
int dm_sdk_ounce(void);   // 1 when the sdk module was built for the Switch 2 (its spec string "spec: Ounce", loader.c)
int dm_sdk_nvn2_item(unsigned item, int *out);   // a constant NVN2's own nvnDeviceGetInteger answers for item, read from the sdk module (loader.c); 0 when it has none
#define DM_SDK_OLD(major) ((major) > 0 && (major) <= 10)   // SDK 10 and older: NVN API 53, the shared-font address points at the TTF itself
int dm_game_imports(const char *prefix);   // main or an NRO imports a symbol whose name starts with prefix (loader.c)
void *guest_sym(const char *name);
void *guest_sym_next(const void *caller, const char *name);   // PEANUTS(upstream-candidate): RTLD_NEXT lookup after caller's module (nn::ro::LookupNextSymbol)
module_t *module_of(const void *p);
// AArch32 translated code runs in a module's tr_map after its 16 KiB meta page, not at the guest module base. Map a host PC in that code back to the owning module and its
// 32-bit guest .text address (Thumb PCs keep bit 0) and byte offset; NULL when host_pc is not in any module's translated code. Read without a lock: the map is fixed once loaded.
static inline module_t *dm_arm32_tr_lookup(uint64_t host_pc, uint32_t *guest_pc, uint32_t *guest_off) {
    for (int i = 0; i < g_nmod; i++) {
        module_t *m = &g_mod[i];
        if (!m->is_arm32 || !m->tr_map || !m->tr_off) continue;
        uint64_t base = (uint64_t)(uintptr_t)m->tr_map + 0x4000;
        uint64_t end = (uint64_t)(uintptr_t)m->tr_map + m->tr_map_size;
        if (host_pc < base || host_pc >= end) continue;
        const arm32_mod_desc_t *d = &m->arm32_desc;
        uint32_t text = d->text_size;
        if (!text || (text & 3u)) continue;
        uint32_t off = (uint32_t)(host_pc - base), nwords = text / 4;
        const uint32_t *tr_off = d->tr_off, *pairs = tr_off + nwords;
        if (d->thumb_count) {
            uint32_t first_thumb = pairs[1];
            if (off >= first_thumb) {
                uint32_t lo = 0, hi = d->thumb_count;
                while (lo < hi) {
                    uint32_t mid = lo + (hi - lo) / 2;
                    if (pairs[2 * mid + 1] <= off) lo = mid + 1; else hi = mid;
                }
                if (!lo) return NULL;
                uint32_t k = lo - 1, pc = pairs[2 * k];
                if (guest_pc) *guest_pc = d->guest_base + (pc & ~1u) | 1u;
                if (guest_off) *guest_off = pc & ~1u;
                return m;
            }
        }
        uint32_t lo = 0, hi = nwords;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (tr_off[mid] <= off) lo = mid + 1; else hi = mid;
        }
        if (!lo) continue;
        uint32_t idx = lo - 1;
        if (guest_pc) *guest_pc = d->guest_base + idx * 4;
        if (guest_off) *guest_off = idx * 4;
        return m;
    }
    return NULL;
}
// PEANUTS: a run with an exlaunch-style hook module (loader.c hook_pack): the module arena is shared memory, so svcMapProcessMemory can make a writable view of code; a stand-in rtld
// stands before main; svcQueryMemory answers whole free spans (hle_svc.c). 0 in every other run, which maps and answers as before
extern int g_hook_pack;
extern uint8_t *g_rtld;   // the stand-in rtld's three pages before main (code, read-only, data; RTLD_PAGE bytes each), or NULL
#define RTLD_PAGE 0x4000
// The hook guard: what a writable view changed in main's text [off, off + n), against the rewriter's tables; writes back the hooks it refuses and returns their words (hle_hooks.c)
int dm_hook_guard(const module_t *m, uint64_t off, uint8_t *view, const uint8_t *before, size_t n);
void svc_hook_views_check(void);   // the guard over the views of main still mapped (hle_svc.c), after each module's init
// Gate dispatch: rewritten svc / timer reads come in through the common entry, ret_addr = the return point of that gate block, regs points to the saved x0..x30
uint64_t gate_dispatch(uint64_t ret_addr, uint64_t *regs);
// Observation gates (rewriter OBS tables in the profiles' patches.py, applied by patch_nso.py; numbering matches): read-only callbacks, called on a gate hit once attached
// IDs 19 / 20 belonged to the removed movie request-ring workaround. Old rewritten modules may still contain them; without callbacks those gates are harmless passes through.
enum { OBS_UE_MALLOC = 21,                                       // Unreal's FMallocBinned3 constructor call, cut: the object in the register its upper bits name (patch_nso.py, hle_uemalloc.c)
       OBS_REGION_ASK = 22, OBS_REGION_GOT = 23, OBS_REGION_FREE = 24,   // the SDK's address regions, gates the rewriter places by symbol in every sdk (patch_nso.py "Address regions", hle_svc.c)
       OBS_STDALLOC_INIT = 25,                                         // StandardAllocator::Initialize's entry, the same way: its callback writes the size (hle_svc.c)
       OBS_UE_REGION = 26,                                             // the store of Unreal's engine region size before nninitStartup reserves it: the register its upper bits name (dm/tools/ue_region.py, hle_svc.c)
       OBS_SEAD_RATE = 27,                                             // sead's frame-rate controller's sdiv of 60 by its interval: dividend, divisor and controller registers in its upper bits (dm/tools/nso_code.py sead_find, hle_fpslock.c)
       // PEANUTS: 28-34 were Switch 2 games' gates (Pokopia, Ocarina of Time, Donkey Kong Bananza, Mario Kart World, Mario Tennis Fever), removed with
       // their profiles and host files (Switch 1 only; peanuts/scripts/dropped.py). The numbers stay taken: a rewritten module may still name them
       // 35, 36 and 37 are mod libraries' (dm/mods/ctgp, dm/mods/dbfz; peanuts/obs-gates.tsv): each registers its callbacks by name and number when the host opens it (hle_mod.c, dm_mod.h)
       OBS_GUEST_LOCK = 38,                                            // PEANUTS: a lock the game's own code lacks, around a function two of its threads run at once (hle_thread.c guest_lock): bit 8 = leave (0 = enter), bits 9-12 the lock
       OBS_MAX = 39 };   // PEANUTS: 28-34 have no callback here (the Switch 2 games' gates, above)
// A gate number's bits from 8 up are a parameter for its callback (OBS_REGION_GOT: the register that holds the address). Callbacks read the registers; a write to x0–x29 takes
// effect when the gate returns (entry.S restores them from the frame), which OBS_STDALLOC_INIT and OBS_UE_REGION do
void gate_obs_set(int id, void (*fn)(uint64_t *regs, int param));
int gate_obs_present(int id);
// Mod libraries (hle_mod.c, dm_mod.h): opened after the modules are loaded only for a gate they name that nothing serves; their hooks, each the host's own answer
// when no library is open (NULL: the path as asked; nothing added; 0: not hidden)
void dm_mod_load(void);
const char *dm_mod_rom_redirect(const char *rest);
void dm_mod_save_commit_extra(const char *name, const char *work_dir);
int dm_mod_save_hidden(const char *file);
uint64_t now_ns(void);
void dm_fs_time(uint64_t *open_ns, uint64_t *read_ns, uint64_t *read_bytes);   // cumulative host time in open / pread for the game, all threads (hle_fs.c)
int dm_guest_wait_take(uint64_t *total_ns, uint64_t *max_ns, uint64_t *sleep_ns, uint64_t *native_ns, char *what, size_t n);   // this thread's guest waits since its last call: in all, the longest (and what ended it), SleepThread's sleeps, native HLE waits; 0 = not a guest thread (hle_thread.c)
uint64_t guest_ns(void);              // Guest clock (hle_os.c; does not advance while frozen, guest_clock_freeze)
uint64_t guest_ticks(void);           // The guest's system counter on that clock: 19.2 MHz, or 31.25 MHz for the Switch 2 (hle_os.c)
int dm_detclock_enabled(void);
void dm_guest_clock_advanced(void);
void guest_clock_freeze(int on);
void guest_clock_freeze_for(int reason, int on);   // Freeze by reason (1 background, 2 system keyboard); see hle_os.c
void guest_clock_read_wait(void);     // A guest read of the system counter: waits while the app is in the background (hle_os.c)
void dm_guest_suspend(int on);         // The application suspended as Horizon suspends it (hle_os.c): guest threads stop at their next SVC, spin gate or sleep (dm_guest_suspend_wait)
void dm_guest_suspend_wait(void);      // where a guest thread stops while suspended (not inside host work)
int dm_guest_suspended(void);
int dm_is_guest_thread(void);          // hle_thread.c: the calling thread has a guest thread record (host threads running guest code do not stop at the suspend gate)
void crash_watch_hold(int on);         // crash.c: the watchdog counts no stall while the app is suspended (paused, background)
void dm_guest_frame_tick(void);        // Called on every present (hle_nvn.c): when DM_DETCLOCK is on, advances the guest clock by one fixed step
uint64_t dm_nvn_frame_count(void);
uint64_t dm_nvn_sub_cpu_ns(void);     // Cumulative CPU nanoseconds of submit (excluding present)
void dm_backtrace(uint64_t fp);
void crash_watch_progress(uint32_t tick, const char *stage);
void crash_watch_frame(void);
void crash_watch_pregame_done(void);
uint64_t crash_watch_progress_count(void);
void crash_dump_now(const char *why);   // Dump state on demand (threads + graphics wait points), without exiting
// Diagnostic switches: read once from environment variables when main starts (getenv takes the libc global environment lock, and on a hot path it would make all guest threads queue up)
extern uint64_t g_t0_ns;   // Host start time (now_ns), used for relative times in the log
extern struct dm_flags { int thr, svc, fs, dbg, imports, bootprof; } g_flag;
void *objmap_get(const void *guest); void objmap_put(const void *guest, void *host); void *objmap_del(const void *guest);
void hle_signal_system_event(void *g);   // hle_thread.c: signal a service-layer SystemEvent (any thread)
void hle_bind_system_event(void *g, int autoclear);   // On a guest thread, bind a guest SystemEvent to a kernel event
void hle_clear_system_event(void *g);    // hle_thread.c: clear a bound service-layer SystemEvent (any thread)
int hle_signal_bound_system_event(void *g);   // hle_thread.c: signal a service-layer SystemEvent only if it is bound (any thread); 0 when it is not
uint64_t hle_system_event_binding(void *g);   // Opaque lifetime ID of a binding, 0 if unbound; a rebind gets a new ID even if its address and handle are reused
int hle_signal_system_event_binding(uint64_t binding);   // Signal only this binding lifetime (any thread); 0 after its write handle closes
uint32_t hle_dup_readable_handle(uint32_t h);   // hle_thread.c: a second read end of a kernel event (the copy a service hands its client), 0 if h is no read end
uint32_t hle_new_event(uint32_t *write_end);   // hle_thread.c: a new kernel event's read end (a service's handle copied to its client); its write end in *write_end, none when NULL (never signaled)
// Page fault hook / hook before the host writes guest memory (crash.c; used for write-protect dirty page tracking)
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc));
void dm_fault_explain_register(void (*fn)(void *addr));   // crash.c: what an owner of guest memory knows about a fault address no hook claimed (printed in the crash report)
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len));
void dm_res_report_register(void (*fn)(uint32_t tick, const char *why));   // Resource count callback (registered by the graphics layer): called every 250 ticks, when the loading screen has been dismissed, and on exit when the record is full
void (*dm_res_report_cb(void))(uint32_t tick, const char *why);   // Get the registered resource count callback (null if not registered)
void dm_guest_write_prepare(void *addr, size_t len);
void dm_guest_heap_range(uint64_t *base, size_t *open_len);   // hle_svc.c: the guest heap's base and opened length (guest addresses), 0 / 0 when none
void dm_guest_alias_range(uint64_t *base, size_t *cap);   // hle_svc.c: the alias region as this run has it (guest address and size: the run's, not the profile's mem_alias), 0 / 0 before the block is reserved
int dm_guest_heap_read(uint64_t addr, void *out, size_t len);    // hle_svc.c: hole-free guest heap read for the cheat VM (under the memory lock); 0 = ok, 1 = a byte outside the opened span
int dm_guest_heap_write(uint64_t addr, const void *src, size_t len);   // hle_svc.c: hole-free guest heap write (the dirty tracking sees it first)
uint64_t dm_guest_unmapped(uintptr_t a, size_t n);   // hle_svc.c: 4 KiB pages of [a, a+n) the guest has not mapped (alias region pages not mapped, heap past its opened size); 0 outside those regions
uint64_t dm_guest_read_mapped(void *dst, uintptr_t a, size_t n);   // hle_svc.c: [a, a+n) into dst, pages the guest has not mapped as zeros (they are inaccessible: never read); → those pages
// Cheats (hle_cheats.c): Atmosphère-format cheat code files applied to the running game (peanuts-docs/development/development.md "Cheats")
void dm_cheats_init(void);            // Called once in host_preload after loading the modules (main.c): reads DM_CHEATS and friends, loads the build's file
void dm_cheats_present(void);         // Per presented frame (hle_nvn.c presents): applies the enabled cheats once
// The Cheats submenu's rows (front_mac.m, Mac window only). Readers of the list of cheats; the front end copies the strings out immediately
int dm_cheats_found(void);            // A cheat file is loaded (this build's, or another build's on DM_CHEATS_ANY_BUILD)
int dm_cheats_ncheats(void);          // The loaded file's cheats, in file order
const char *dm_cheats_build(void);    // This game's build ID, first 16 hex digits ("" when the main NSO has none)
const char *dm_cheats_dir_path(void); // The cheats folder ("", when neither DM_CHEATS nor DM_ROOT is set: the menu's folder action is off)
int dm_cheats_nothers(void);          // The .txt files of other builds in the folder (the menu's disabled "another version" rows)
const char *dm_cheats_other(int i);
const char *dm_cheat_name_at(int i);
const char *dm_cheat_why_at(int i);   // The disabled state's reason (" (unsupported opcode N)", " (off: ...)"); "" when plain
int dm_cheat_kind_at(int i);          // 0 a plain row (click toggles), 1 master (always on, no toggle), 2 disabled (broken or killed at run time), 3 a label (credits, a section marker)
int dm_cheat_on_at(int i);
void dm_cheat_toggle(int i);          // The click on a plain row: flips the cheat (an on / off pair as one switch) and rewrites <build ID>.enabled
int dm_cheat_set(const char *key, int on);   // The same switch by key ("Name", "Name #2"; any case), taken only when the state differs: 1 now in that state, 0 no plain cheat, -1 no such key
int nxhost_cheat_set(const char *key, int on);   // dm_cheat_set for the Android launcher's in-game panel (libnxlaunch's Native.cheatSet)
void dm_cheats_reload(void);          // "Reload cheats": re-reads the file (the same path), so edits during play need no re-launch
// What the panel shows beyond the menu (hle_cheats.c header: labels and sections, the meta file of scripts/cheat_anchor.py)
enum { DM_CHEAT_LABEL = 1, DM_CHEAT_SECTION_START = 2, DM_CHEAT_SECTION_END = 4, DM_CHEAT_PAIR_ON = 8, DM_CHEAT_PAIR_OFF = 16,
       DM_CHEAT_ONCE = 32, DM_CHEAT_ASK = 64, DM_CHEAT_HOST = 128, DM_CHEAT_WEAK = 256 };   // ONCE: a "set" cheat; HOST: a never-decrease run by this host only
int dm_cheat_flags_at(int i);         // DM_CHEAT_* of entry i
const char *dm_cheat_section_at(int i);   // the section entry i lies in ("" none)
const char *dm_cheat_note_at(int i);  // the meta file's note: how the cheat was compiled, and its own note
const char *dm_cheat_type_at(int i);  // the meta type (u16, s32, f32, …), "" unknown
int dm_cheat_pair_at(int i);          // the other half of an on / off pair, -1 none
int dm_cheat_preview(int i, char *out, size_t cap);   // a dry run: one line per write it would make now ("main+0x… (2 bytes): 37 -> 999"), nothing written; returns the writes
int dm_cheat_value_get(int i, char *out, size_t cap); // an "ask" cheat's value as text: 1, or 0 when it takes none
int dm_cheat_value_set(int i, const char *text);      // set it (its type, its bounds) and keep it in <build ID>.values: 0 done, -1 refused
const char *dm_cheat_value_bounds(int i);             // "min..max" (a side empty when open), "" when it takes none
int dm_cheats_master(void);           // the master switch (off: no cheat runs; kept in the folder's .cheats-off)
void dm_cheats_master_set(int on);
int dm_cheats_safe(void);             // safe mode: the last run ended without a clean exit while cheats were on, so all start off
void dm_cheats_safe_restore(void);    // leave safe mode: the masters and the saved toggles come back
const char *dm_cheats_report(void);   // the load report: counts, duplicate names, ignored lines, carried-over toggles, Atmosphère's limits
const char *dm_cheats_version(void);  // this build's display version ("" unknown)
const char *dm_cheats_other_version(int i);   // the display version of another build's file (its meta file), "" unknown
int dm_cheats_nskipped(void);         // cheats the compiler left out of this build's file (its meta file), with their reasons
const char *dm_cheats_skipped_name(int i);
const char *dm_cheats_skipped_why(int i);
int dm_cheats_nsources(void);         // anchored sources (*.cheats.toml) in the cheats folder
const char *dm_cheats_source(int i);
void dm_cheats_exit(void);            // a clean exit (hle_lifecycle.c, atexit): removes the safe-mode flag
// Graphics lifecycle (hle_nvn.c): on=1 suspends (afterwards submit / present block, and in-flight GPU work is drained before returning), on=0 resumes; called by the iOS front end when entering and leaving the background
void dm_gfx_suspend(int on);
void dm_gfx_enter(void); void dm_gfx_leave(void);   // hle_nvn.c: the gate dm_gfx_suspend closes, for graphics layers other than NVN (dm/gfx/vk)
void dm_gfx_shot_at(long k, const char *path);
void dm_shot_written(const char *path, int ok);   // The graphics side finished writing a screenshot to disk (diag.c: DM_TICK_HOLD=E:SHOT unfreezes on this)
void diag_flush_repeats(int try_only);   // PEANUTS: #976, prints the game log's pending "(last message repeated N times)" (hle_sdk16.c; crash.c holds a weak no-op for builds without it); try_only: skip if its lock is held
void dm_host_shutdown(const char *why);   // Graceful exit (crash.c): stop background threads and audio, drain graphics, then _exit(0); used by SIGTERM and the iOS App termination callback   // graphics side: screenshot of the k-th frame after the current presented frame (nvn_mtl.m)
