// Crash state: prints the faulting address, pc, lr (converted to module-relative offsets) and the registers; dispatches page fault hooks.
// Only signal handling itself lives here: diagnostic features (probes / UI messages / sampling) are in diag.c, and this file does not depend on them (the graphics unit tests link only this file).
#include "dm.h"
#include <signal.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include <time.h>

static _Atomic uint64_t g_watch_last_ns;
static _Atomic uint64_t g_watch_count;
static _Atomic uint32_t g_watch_tick;
static _Atomic int g_watch_pregame = 1;
static _Atomic int g_watch_stage_idx;
static char g_watch_stage[2][256] = {"startup", "startup"};
static unsigned g_watch_stall;
// PEANUTS: DM_STALL_DUMP
static unsigned g_watch_dump_s;   // DM_STALL_DUMP=<s>: dump the threads (no exit) when no frame was presented for this long
static void (*g_dump_hook)(void);
static int (*g_thread_line)(char *b, size_t n);   // PEANUTS: the crash thread line (hle_thread.c svc_thread_crashed, set by main.c as the thread dump is)
static void (*g_wait_dump)(void);

static uint64_t watch_now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
uint64_t crash_watch_progress_count(void) { return atomic_load(&g_watch_count); }
void crash_watch_progress(uint32_t tick, const char *stage) {
    int next = 1 - atomic_load(&g_watch_stage_idx);
    if (stage && *stage) snprintf(g_watch_stage[next], sizeof g_watch_stage[next], "%s", stage);
    atomic_store(&g_watch_tick, tick);
    atomic_store(&g_watch_stage_idx, next);
    atomic_fetch_add(&g_watch_count, 1);
    atomic_store(&g_watch_last_ns, watch_now_ns());
}
// While the app is suspended (paused, in the background: nxhost_lifecycle) nothing progresses on purpose: the watchdog counts no stall then, and counts from the resume
static _Atomic int g_watch_hold;
void crash_watch_hold(int on) { atomic_store(&g_watch_hold, on != 0); atomic_store(&g_watch_last_ns, watch_now_ns()); }
void crash_watch_frame(void) { if (atomic_load(&g_watch_pregame)) crash_watch_progress(0, "present frame"); }
void crash_watch_pregame_done(void) { atomic_store(&g_watch_pregame, 0); }
void crash_watch_pregame_again(void) { atomic_store(&g_watch_pregame, 1); }   // Back from a run to the front end: count progress by presented frames again (diag.c)
void crash_dump_now(const char *why);
static void *watchdog_main(void *arg) {
    (void)arg;
    for (;;) {
        usleep(250000);
        // Read the last progress time first, then read now: reading in the opposite order, if the game thread happens to record progress between the two reads, last is newer than now and now − last underflows as unsigned into "no progress since second 18446744073",
        // which is misjudged on the spot as a hang and exits (accept inv_drag_out, local load 11, the watchdog thread was switched out between the two reads). Reading this way gives last ≤ now; and if the clock ever wraps around it is not judged either
        uint64_t last = atomic_load(&g_watch_last_ns), now = watch_now_ns();
        if (last > now) continue;
        if (atomic_load(&g_watch_hold)) { atomic_store(&g_watch_last_ns, now); continue; }   // suspended: no stall (crash_watch_hold)
        // Second-scale stall (progress has stopped for more than 1 second but has not yet reached the kill threshold): do not exit, dump what each thread is waiting on. When hitting a case of "only one frame every 2 seconds", the 15-second threshold cannot catch it and the log has nothing on what it is waiting for.
        // Dump only after entering a run; at most 3 dumps per process, at least 10 seconds between two dumps (the loading screen and the pause menu also stop ticks, do not let them flood the log)
        { static int dumps; static uint64_t last_dump, dumped_for;
          if (g_watch_stall && !atomic_load(&g_watch_pregame) && atomic_load(&g_watch_tick) > 0 && now - last >= 1000000000ull && now - last < (uint64_t)g_watch_stall * 1000000000ull
              && dumps < 3 && dumped_for != last && (!last_dump || now - last_dump >= 10000000000ull)) { dumps++; last_dump = now; dumped_for = last; crash_dump_now("progress stalled for over 1 second"); } }
        // PEANUTS: DM_STALL_DUMP
        // DM_STALL_DUMP=<s>: the game's presents stopped for s seconds while the app is in the foreground (sound and the overlay usually go on). Dump what every guest thread waits on and the host's
        // graphics wait points, without ending the game; again 10 s and 40 s into the same stall, so two dumps can be compared (a thread that spins shows its SVC count and CPU rising, a thread
        // that waits for a signal nobody sends stays the same). A new stall (a frame in between) starts over. Needs a first frame (the loading before it is not a stall).
        if (g_watch_dump_s && atomic_load(&g_watch_count) > 0) {
            static uint64_t armed_for; static int stage;
            if (armed_for != last) { armed_for = last; stage = 0; }   // progress since: a new stall
            uint64_t idle = (now - last) / 1000000000ull;
            static const unsigned after[3] = {0, 10, 40};
            if (stage < 3 && idle >= (uint64_t)g_watch_dump_s + after[stage]) {
                char why[96]; snprintf(why, sizeof why, "no frame presented for %llu s (dump %d of 3)", (unsigned long long)idle, stage + 1);
                LOG("[RED] stall: %s", why);
                crash_dump_now(why); stage++;
            }
        }
        if (g_watch_stall && now - last >= (uint64_t)g_watch_stall * 1000000000ull) {
            uint64_t sec = (now - last) / 1000000000ull;
            int idx = atomic_load(&g_watch_stage_idx);
            LOG("[RED] watchdog: no progress since second %llu, stuck at tick %u / stage %s", (unsigned long long)sec,
                atomic_load(&g_watch_tick), g_watch_stage[idx]);
            if (g_dump_hook) g_dump_hook();
            if (g_wait_dump) g_wait_dump();   // State of all blocking wait points on the graphics side (registered when nvn_mtl.m initializes)
#if PLAT_MAC
            { const char *d = getenv("DM_WATCH_SAMPLE");   // Mac diagnostics: when stuck, sample itself for 1 second and write the thread stacks to this path
              if (d) { char c[1200]; snprintf(c, sizeof c, "/usr/bin/sample %d 1 -f '%s' >/dev/null 2>&1", (int)getpid(), d); if (system(c)) LOG("watchdog: sampling failed"); else LOG("watchdog: thread stacks written to %s", d); } }
#endif
            _exit(128 + SIGALRM);
        }
    }
    return NULL;
}
// AArch32 guest state lives in a 4 GiB window (g_guest32_base): guest registers and
// stack words are 32-bit offsets, and translated code runs from each module's tr_map.
// Map a 32-bit guest value to its host address before module lookups; host pointers
// (already in the window) and A64 addresses pass through unchanged.
static uint64_t crash_guest_ptr(uint64_t a) {
    if (!g_is_arm32 || !g_guest32_base || !a) return a;
    uint64_t b = (uint64_t)(uintptr_t)g_guest32_base;
    if (a >= b && a < b + 0x100000000ull) return a;
    if (a < 0x100000000ull) return b + a;
    return a;
}
static module_t *crash_tr_module(uint64_t pc, uint64_t *off) {
    if (!g_is_arm32) return NULL;
    for (int i = 0; i < g_nmod; i++) {
        uint8_t *t = g_mod[i].tr_map;
        if (!t) continue;
        uint64_t lo = (uint64_t)(uintptr_t)t, hi = lo + g_mod[i].tr_map_size;
        if (pc >= lo && pc < hi) {
            uint64_t base = lo + 0x4000;
            if (off) *off = pc >= base ? pc - base : 0;
            return &g_mod[i];
        }
    }
    return NULL;
}
void crash_off(const char *tag, uint64_t a) {   // Also used by diag.c
#define off crash_off
    uint64_t ga = crash_guest_ptr(a);
    module_t *m = module_of((void *)ga);
    uint64_t toff = 0; module_t *tm = m ? NULL : crash_tr_module(ga, &toff);
    Dl_info di;
    if (m) fprintf(stderr, " %s%s%s+%#llx", tag, *tag ? "=" : "", m->name, ga - (uint64_t)(uintptr_t)m->base);
    else if (tm) fprintf(stderr, " %s%s%s.tr+%#llx", tag, *tag ? "=" : "", tm->name, (unsigned long long)toff);
    else if (dladdr((void *)ga, &di) && di.dli_sname) fprintf(stderr, " %s%s%s+%#lx", tag, *tag ? "=" : "", di.dli_sname, (unsigned long)(ga - (uint64_t)di.dli_saddr));
    // PEANUTS(upstream-candidate): general host fix, not Peanuts-specific — prints lib+offset for a stripped (hidden-visibility) build, where dladdr finds no symbol name.
    else if (dladdr((void *)ga, &di) && di.dli_fname && di.dli_fbase) {   // a stripped library (the host builds hidden): its file and the offset in it, for a symbolizer on the unstripped build
        const char *s = strrchr(di.dli_fname, '/');
        fprintf(stderr, " %s%s%#llx (%s+%#lx)", tag, *tag ? "=" : "", a, s ? s + 1 : di.dli_fname, (unsigned long)(ga - (uint64_t)di.dli_fbase));
    }
    else fprintf(stderr, " %s%s%#llx", tag, *tag ? "=" : "", a);
}
// Frame pointer backtrace: x29 chain [fp]=previous frame's fp, [fp+8]=return address; only 8-byte aligned, monotonically increasing frames are walked.
// Each frame is read with vm_read_overwrite, which fails instead of faulting: code built without frame pointers keeps data in x29 (STEINS;GATE RE:BOOT's main+0x38921c: x29 = 0x430),
// and a probe's backtrace there used to crash the host
void dm_backtrace(uint64_t fp) {
    fprintf(stderr, "[dm] bt:");
    for (int i = 0; i < 32 && fp && !(fp & 7); i++) {
        uint64_t w[2];
        if (plat_mem_read((uint64_t)fp, w, sizeof w)) break;
        uint64_t nfp = w[0], ra = w[1];
        off("", ra);
        if (nfp <= fp) break;
        fp = nfp;
    }
    fputc('\n', stderr);
}
// AArch32 frame chain: [fp]=previous fp, [fp+4]=return address, 32-bit guest values.
static void backtrace32(uint32_t fp, uint32_t lr) {
    fprintf(stderr, "[dm] bt(arm32):");
    off("lr", lr);
    for (int i = 0; i < 32 && fp && !(fp & 3); i++) {
        uint32_t w[2];
        void *p = arm32_ptr(fp);
        if (!p || plat_mem_read((uint64_t)(uintptr_t)p, w, sizeof w)) break;
        off("", w[1]);
        if (w[0] <= fp) break;
        fp = w[0];
    }
    fputc('\n', stderr);
}
// ---------- Page fault hooks (write-protect dirty page tracking) ----------
// Called in registration order before on_crash prints the crash state; returning 1 = handled (return directly and re-execute the faulting instruction); the crash path is taken only when all return 0.
// Hooks run in signal handler context: only table lookups / atomic operations / mprotect are allowed, no memory allocation and no locking.
#define MAX_FAULT_HOOK 4
static int (*g_fault_hook[MAX_FAULT_HOOK])(void *addr, int is_write, void *uc);
static void (*g_write_prep[MAX_FAULT_HOOK])(void *addr, size_t len);
static int g_nfault_hook, g_nwrite_prep;
// What the owners of guest memory know about a fault address no hook claimed (the dirty tracker's ranges, the Vulkan replay's placed segments and swaps): printed in the crash report
static void (*g_fault_explain[MAX_FAULT_HOOK])(void *addr);
static int g_nfault_explain;
void dm_fault_explain_register(void (*fn)(void *addr)) { if (g_nfault_explain < MAX_FAULT_HOOK) g_fault_explain[g_nfault_explain++] = fn; }
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc)) {
    if (g_nfault_hook >= MAX_FAULT_HOOK) die("too many page fault hooks");
    g_fault_hook[g_nfault_hook++] = fn;
}
static void (*g_res_report)(uint32_t tick, const char *why);   // Resource count callback (registered by the graphics layer, called by diag.c per tick / event)
void dm_res_report_register(void (*fn)(uint32_t tick, const char *why)) { g_res_report = fn; }
void (*dm_res_report_cb(void))(uint32_t, const char *) { return g_res_report; }
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len)) {
    if (g_nwrite_prep >= MAX_FAULT_HOOK) die("too many host pre-write hooks");
    g_write_prep[g_nwrite_prep++] = fn;
}
// Called before the host itself writes guest memory (read() straight into a guest buffer, etc.): for a system call a write-protected page does not trigger a page fault but returns EFAULT
void dm_guest_write_prepare(void *addr, size_t len) { for (int i = 0; i < g_nwrite_prep; i++) g_write_prep[i](addr, len); }

// The diagnostics module (the probes in diag.c) and the thread state dump (hle_thread.c) each register themselves here: a unit test that links only this file does not depend on them
static int (*g_trap_hook)(ucontext_t *uc);
void crash_set_trap_hook(int (*fn)(ucontext_t *uc)) { g_trap_hook = fn; }
void crash_set_dump_hook(void (*fn)(void)) { g_dump_hook = fn; }
void crash_set_thread_line(int (*fn)(char *b, size_t n)) { g_thread_line = fn; }   // PEANUTS
void crash_set_wait_dump(void (*fn)(void)) { g_wait_dump = fn; }
// Dump the current state on demand (without exiting): the iOS app has no no-progress watchdog, so when the smoke test fails it sends dump through DM_LOG_PORT to trigger this -- what each guest thread is waiting on + the graphics-side wait points, the same thing the watchdog prints
void crash_dump_now(const char *why) { fprintf(stderr, "[dm] state dump (%s): tick %u / stage %s\n", why, atomic_load(&g_watch_tick), g_watch_stage[atomic_load(&g_watch_stage_idx)]); if (g_dump_hook) g_dump_hook(); if (g_wait_dump) g_wait_dump(); }
// Only the first crashing thread prints its state: when several threads crash at once (Unity's job threads often do), the dumps used to interleave and the process hung in the dump without exiting.
// Later threads stop in pause() until the process exits; the first thread re-entering (crashing again while printing, or the SIGALRM of the 15 s safety below) exits at once.
static _Atomic uintptr_t g_crash_owner;
static void crash_gate(int sig) {
    uintptr_t me = (uintptr_t)pthread_self(), none = 0;
    if (atomic_compare_exchange_strong(&g_crash_owner, &none, me)) { alarm(15); return; }
    if (none == me) _exit(128 + sig);
    for (;;) pause();
}
#if PLAT_ANDROID
static struct sigaction crash_prev[NSIG];   // the handlers before ours (crash_install), for the tombstone
#endif
// Whether this CPU has pointer authentication (FEAT_PAuth). The emulation below and loader.c's return rewrite are only for CPUs without it: where it exists,
// PACIBSP really signs the return address, so a plain RET would jump to a signed address, and a SIGILL at RETAB is a real authentication failure (FPAC)
#if PLAT_ANDROID
#include <sys/auxv.h>
int dm_host_has_pac(void) { static int v = -1; if (v < 0) v = (getauxval(AT_HWCAP) & (1ul << 30)) != 0; return v; }   // HWCAP_PACA
#else
int dm_host_has_pac(void) { return 1; }   // the Apple builds keep what they did before
#endif

// What the faulting address was, for SIGSEGV / SIGBUS: the kernel's code (unmapped or no permission), whether the access was a write, and the mappings of
// /proc/self/maps around it. A write into a page that a fault hook should have released (the dirty tracker's write protection, a pool swap's read-only window) and
// one into a range something unmapped look the same in pc and the registers; this tells them apart (a crash in Kirby's LZ4 decoder into a memory pool, 2026-11-13)
static void crash_fault_where(int sig, const siginfo_t *si, int is_write) {
    if (sig != SIGSEGV && sig != SIGBUS) return;
    const char *code = "?";
    if (sig == SIGSEGV) code = si->si_code == SEGV_MAPERR ? "SEGV_MAPERR: nothing mapped there" : si->si_code == SEGV_ACCERR ? "SEGV_ACCERR: mapped, no permission" : "other";
    else code = si->si_code == BUS_ADRALN ? "BUS_ADRALN" : si->si_code == BUS_ADRERR ? "BUS_ADRERR" : si->si_code == BUS_OBJERR ? "BUS_OBJERR" : "other";
    fprintf(stderr, "[dm] fault: code %d (%s), %s, %d fault hooks did not claim it\n", si->si_code, code, is_write ? "write" : "read", g_nfault_hook);
#if defined(__linux__)
    uint64_t a = (uint64_t)(uintptr_t)si->si_addr;
    FILE *f = fopen("/proc/self/maps", "re"); if (!f) return;
    char prev[384] = "", ln[384]; int after = -1;   // the line before the address, the one holding it (or the gap), the one after
    while (fgets(ln, sizeof ln, f)) {
        if (!strchr(ln, '\n')) { int c; while ((c = getc(f)) != EOF && c != '\n') {} }
        else *strchr(ln, '\n') = 0;
        unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) != 2) continue;
        if (after >= 0) { fprintf(stderr, "[dm] fault maps:   %s\n", ln); break; }
        if (hi <= a) { snprintf(prev, sizeof prev, "%s", ln); continue; }
        if (prev[0]) fprintf(stderr, "[dm] fault maps:   %s\n", prev);
        if (lo > a) { fprintf(stderr, "[dm] fault maps: > %#llx is in no mapping\n[dm] fault maps:   %s\n", (unsigned long long)a, ln); break; }
        fprintf(stderr, "[dm] fault maps: > %s\n", ln); after = 1;
    }
    fclose(f);
#endif
    for (int i = 0; i < g_nfault_explain; i++) g_fault_explain[i](si->si_addr);
}
// PEANUTS: #976, the default when hle_sdk16.c is not linked (host tests); hle_sdk16.c's definition prints the game log's pending repeat count
__attribute__((weak)) void diag_flush_repeats(int try_only) { (void)try_only; }
static void on_crash(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    if (sig == SIGTRAP && g_trap_hook && g_trap_hook(uc)) return;
    // Armv9 pointer authentication on a host that has none. Switch 2 modules
    // ("Ounce") are built with the B key: PACIBSP in every prologue, RETAB in
    // every epilogue (main: 117,937 PACIBSP / 92,182 RETAB). On a core without
    // FEAT_PAuth (Armv8.2 — Cortex-A78/X1 and older, so Snapdragon 888) the
    // HINT forms decode as NOP, so the return address is never signed; but
    // RETAA/RETAB are not hints — they are UNDEFINED there and raise SIGILL —
    // and the register D/I forms fault the same way. Emulate what a core
    // without PAC does: a return branches to the (unsigned) x30, and a
    // sign/strip is a NOP. Hosts that implement PAC never reach this.
    if (sig == SIGILL && !dm_host_has_pac()) {
        uint32_t insn = 0;
        if (!plat_mem_read(PLAT_UC_PC(uc), &insn, sizeof insn)) {
            if (insn == 0xD65F0FFFu || insn == 0xD65F0BFFu) {          // RETAB / RETAA (fallback: loader.c rewrites these to RET)
                PLAT_UC_PC(uc) = PLAT_UC_LR(uc);
                return;
            }
            if ((insn & 0xFFC0FC00u) == 0x9AC03000u) {                 // PACGA Xd, Xn, Xm
                // Generic-key PAC. NintendoSDK hashes the register file with it
                // (sdk: 58 sites; the digest is stored and later recomputed).
                // The G key is random per boot and the guest never sees it, so no
                // code can compare a result against a constant -- a deterministic
                // stand-in keeps every in-run use identical. The real layout has
                // the code in the upper 32 bits and zero below, which is what the
                // callers' "lsr #32" expects.
                const uint32_t rd = insn & 0x1Fu, rn = (insn >> 5) & 0x1Fu, rm = (insn >> 16) & 0x1Fu;
                const uint64_t a = rn == 31 ? 0 : PLAT_UC_X(uc, rn);
                const uint64_t b = rm == 31 ? 0 : PLAT_UC_X(uc, rm);
                uint64_t h = a ^ (b * 0x9E3779B97F4A7C15ull);
                h ^= h >> 33; h *= 0xC2B2AE3D27D4EB4Full; h ^= h >> 29;
                if (rd != 31) PLAT_UC_X(uc, rd) = (h & 0xFFFFFFFFull) << 32;
                PLAT_UC_PC(uc) += 4;
                return;
            }
            switch (insn & 0xFFFFFC00u) {                              // PACIA/IB/DA/DB, AUTIA/IB/DA/DB
            case 0xDAC10000u: case 0xDAC10400u: case 0xDAC10800u: case 0xDAC10C00u:
            case 0xDAC11000u: case 0xDAC11400u: case 0xDAC11800u: case 0xDAC11C00u:
                PLAT_UC_PC(uc) += 4;
                return;
            }
        }
    }
    if (sig == SIGSEGV || sig == SIGBUS) {
        int is_write = (int)((PLAT_UC_ESR(uc) >> 6) & 1);   // The WnR bit of ESR
        for (int i = 0; i < g_nfault_hook; i++) if (g_fault_hook[i](si->si_addr, is_write, uc)) return;
    }
    crash_gate(sig);
    // The stderr lock may be held by another thread (stuck or suspended): the fprintf below would hang with it, the time limit's SIGALRM could not end the run, and the log would get nothing.
    // If it still cannot be taken after 1 s, write a single line with write() (pc / lr as module offsets) and exit. When this thread itself holds the lock, ftrylockfile still succeeds (file locks are recursive), unaffected
    for (int i = 0; ftrylockfile(stderr); i++) {
        if (i < 100) { usleep(10000); continue; }
        char b[256]; int n = snprintf(b, sizeof b, "[dm] CRASH sig=%d (stderr held for 1 s, no dump)", sig);
        uint64_t at[2] = {PLAT_UC_PC(uc), PLAT_UC_LR(uc)};
        for (int k = 0; k < 2; k++) { module_t *m = module_of((void *)at[k]);
            n += m ? snprintf(b + n, sizeof b - n, " %s=%s+%#llx", k ? "lr" : "pc", m->name, at[k] - (uint64_t)m->base) : snprintf(b + n, sizeof b - n, " %s=%#llx", k ? "lr" : "pc", at[k]); }
        n += snprintf(b + n, sizeof b - n, "\n");
        if (write(2, b, (size_t)n) < 0) {}
        _exit(128 + sig);
    }
    funlockfile(stderr);
    diag_flush_repeats(1);   // PEANUTS: #976, the game log's pending repeat count; trylock, never blocks here
    int a32_guest = crash_tr_module(PLAT_UC_PC(uc), NULL) != NULL;
    fprintf(stderr, "[dm] CRASH%s sig=%d", a32_guest ? " (arm32)" : "", sig);
    off("addr", (uint64_t)si->si_addr); off("pc", PLAT_UC_PC(uc));
    off("lr", a32_guest ? PLAT_UC_X(uc, 14) : PLAT_UC_LR(uc));
    fprintf(stderr, " sp=%#llx\n", (unsigned long long)(a32_guest ? (uint64_t)PLAT_UC_X(uc, 13) : PLAT_UC_SP(uc)));
    if (a32_guest) for (int i = 0; i < 13; i++) fprintf(stderr, "r%d=%#llx%s", i, (unsigned long long)(uint32_t)PLAT_UC_X(uc, i), i % 6 == 5 ? "\n" : " ");
    else for (int i = 0; i < 29; i++) fprintf(stderr, "x%d=%#llx%s", i, (unsigned long long)PLAT_UC_X(uc, i), i % 6 == 5 ? "\n" : " ");
    fprintf(stderr, "\n");
    crash_fault_where(sig, si, (sig == SIGSEGV || sig == SIGBUS) ? (int)((PLAT_UC_ESR(uc) >> 6) & 1) : 0);
    // PEANUTS: which guest thread crashed and the game code it came from (a pc in the host or a driver names none), and the main module's build ID, which the game's
    // offsets belong to. One line, read by the log digest (dm/tools/log_digest.py, LogDigest) for the error's technical line
    {   char tb[200]; const char *mb = dm_main_build();
        fprintf(stderr, "[dm] crash thread: %s; main build %s\n", g_thread_line && g_thread_line(tb, sizeof tb) ? tb : "not a guest thread", *mb ? mb : "-"); }
    if (a32_guest) {
        // AArch32 translated code keeps guest r0..r12, sp and lr in w0..w14 (w13 = guest sp, w14 = guest lr)
        for (int i = 0; i < 13; i++) {
            uint32_t a = (uint32_t)PLAT_UC_X(uc, i), w[6];
            if (a < 0x1000 || (a & 3)) continue;
            void *p = arm32_ptr(a);
            if (!p || plat_mem_read((uint64_t)(uintptr_t)p, w, sizeof w)) continue;
            fprintf(stderr, "[dm] *r%d:", i);
            for (int k = 0; k < 6; k++) off("", w[k]);
            fputc('\n', stderr);
        }
        uint32_t sp32 = (uint32_t)PLAT_UC_X(uc, 13), fp32 = (uint32_t)PLAT_UC_X(uc, 11);
        if (!fp32 || !module_of((void *)(uintptr_t)crash_guest_ptr(fp32)))
            fp32 = (uint32_t)PLAT_UC_X(uc, 7);   // Thumb frame pointer (r7)
        backtrace32(fp32, (uint32_t)PLAT_UC_X(uc, 14));
        fprintf(stderr, "[dm] stack scan (arm32) sp=%#x:", sp32);
        int n = 0;
        for (int i = 0; i < 512 && n < 24; i++) {
            uint32_t a = sp32 + (uint32_t)i * 4, v = 0;
            void *p = arm32_ptr(a);
            if (!p || plat_mem_read((uint64_t)(uintptr_t)p, &v, sizeof v)) break;
            if (v < 0x1000 || (v & 3)) continue;
            module_t *m = module_of((void *)(uintptr_t)crash_guest_ptr(v));
            if (m) { fprintf(stderr, " [%+d]%s+%#llx", i * 4, m->name, (unsigned long long)(crash_guest_ptr(v) - (uint64_t)(uintptr_t)m->base)); n++; }
        }
        fputc('\n', stderr);
    } else {
    // What the registers point at: the first six words of each readable target (read with vm_read_overwrite, which fails instead of faulting); a word inside a module prints as a module offset, so an object's vtable names its class
    for (int i = 0; i < 29; i++) {
        uint64_t a = PLAT_UC_X(uc, i), w[6];
        if (a < 0x100000000ull || (a & 7) || plat_mem_read(a, w, sizeof w)) continue;
        fprintf(stderr, "[dm] *x%d:", i);
        for (int k = 0; k < 6; k++) off("", w[k]);
        fputc('\n', stderr);
    }
    dm_backtrace(PLAT_UC_FP(uc));
    // Stack scan: when the frame chain is broken (a return address was overwritten, pc = lr lands on garbage) the backtrace prints nothing; scan 512 words up from sp and list everything that resolves to a module / host symbol (nearest callers first)
    {   uint64_t sp = PLAT_UC_SP(uc);   // The frame just popped (when a return address was overwritten, the bad value and the leftovers of whatever overwrote it sit below sp)
        fprintf(stderr, "[dm] fp=%#llx  0x100 bytes below sp:", (unsigned long long)PLAT_UC_FP(uc));
        for (int i = -32; i < 0 && sp && !(sp & 7); i++) fprintf(stderr, "%s%llx", (i + 32) % 4 ? " " : "\n[dm]   ", (unsigned long long)((uint64_t *)sp)[i]);
        fputc('\n', stderr); }
    {   uint64_t sp = PLAT_UC_SP(uc); int n = 0;
        fprintf(stderr, "[dm] stack scan sp=%#llx:", (unsigned long long)sp);
        for (int i = -32; i < 512 && n < 24 && sp && !(sp & 7); i++) {
            uint64_t v = ((uint64_t *)sp)[i]; Dl_info di;
            if (v < 0x100000000ull || (v & 3)) continue;
            int mod = -1; for (int k = 0; k < g_nmod; k++) { uint64_t b = (uint64_t)(uintptr_t)g_mod[k].base; if (v >= b && v < b + g_mod[k].size) mod = k; }
            if (mod >= 0) { fprintf(stderr, " [%+d]%s+%#llx", i * 8, g_mod[mod].name, (unsigned long long)(v - (uint64_t)(uintptr_t)g_mod[mod].base)); n++; }
            else if (dladdr((void *)v, &di) && di.dli_sname && di.dli_fname && strstr(di.dli_fname, "dmhost")) { fprintf(stderr, " [%+d]%s+%#llx", i * 8, di.dli_sname, (unsigned long long)(v - (uint64_t)di.dli_saddr)); n++; }
        }
        fputc('\n', stderr); }
    }
    if (g_dump_hook) g_dump_hook();
#if PLAT_ANDROID
    // Hand the signal on to the handler that was there before ours (debuggerd's, behind ART's libsigchain), so the phone also writes a tombstone and logs a native backtrace with
    // libnxhost's symbols. A fault returns and runs the instruction again into that handler; abort and the others are raised again. SIGALRM (the watchdogs) ends here
    if (sig != SIGALRM && crash_prev[sig].sa_handler != SIG_IGN) {
        fflush(stderr); sigaction(sig, &crash_prev[sig], 0);
        if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGTRAP) return;
        sigset_t un; sigemptyset(&un); sigaddset(&un, sig); pthread_sigmask(SIG_UNBLOCK, &un, 0);   // the handler runs with sig blocked
        raise(sig);
    }
#endif
    _exit(128 + sig);
}
// The signal alternate stack is per thread: every guest thread must call this when it starts running (only then can the crash state be printed on the alternate stack on a stack overflow)
// The alternate stack is released when the thread exits: the pthread key destructor is called at thread exit (disable the alternate stack first, then free). The game frequently starts short-lived threads, and without releasing each one leaks 64 KiB.
static pthread_key_t g_altstack_key;
static pthread_once_t g_altstack_once = PTHREAD_ONCE_INIT;
static void altstack_free(void *p) { stack_t off = {.ss_flags = SS_DISABLE}; sigaltstack(&off, 0); free(p); }
static void altstack_key_init(void) { if (pthread_key_create(&g_altstack_key, altstack_free)) die("altstack key"); }
void crash_thread_init(void) {
    pthread_once(&g_altstack_once, altstack_key_init);
    if (pthread_getspecific(g_altstack_key)) return;                 // Repeated calls on the same thread do not allocate again
    stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536}; sigaltstack(&ss, 0);
    pthread_setspecific(g_altstack_key, ss.ss_sp);
}
void crash_install(void) {
    crash_thread_init();
    struct sigaction sa = {.sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigaction(SIGALRM, &sa, 0);
    // Both watchdogs are turned on only when a test explicitly sets DM_WATCH / DM_WATCH_STALL: the product (the player launches from the desktop, no environment variables) turns on neither.
    // Found by reading the code: iOS main.m did setenv DM_WATCH=30 by default → the player's launch was killed by SIGALRM at 30 s; the no-progress watchdog defaulted to 15 s → the pause menu (ticks stopped) was killed at 15 s
    const char *watch = getenv("DM_WATCH"), *stall = getenv("DM_WATCH_STALL");
    if (watch) alarm(atoi(watch));
    // PEANUTS: DM_STALL_DUMP
    const char *sdump = getenv("DM_STALL_DUMP");
    if (sdump && atoi(sdump) > 0) g_watch_dump_s = (unsigned)atoi(sdump);
    if (watch || stall || g_watch_dump_s) {
        g_watch_stall = watch || stall ? (stall && atoi(stall) > 0 ? (unsigned)atoi(stall) : 15) : 0;
        atomic_store(&g_watch_last_ns, watch_now_ns());
        pthread_t th; if (pthread_create(&th, NULL, watchdog_main, NULL)) die("watchdog thread");
        pthread_detach(th);
    }
#if PLAT_ANDROID
    // In an app these calls reach ART's libsigchain, which keeps its own handler in front: a SIGSEGV or SIGBUS goes to ART's fault manager first (implicit null checks, stack
    // overflow and the userfaultfd GC, all for ART's own threads and code) and comes here when ART declines it, with SA_ONSTACK kept. Guest threads are plain pthreads that ART
    // never attaches, so it declines every guest fault. What was installed before (debuggerd's handler) is kept for on_crash to hand on to
    sigaction(SIGSEGV, &sa, &crash_prev[SIGSEGV]); sigaction(SIGBUS, &sa, &crash_prev[SIGBUS]); sigaction(SIGILL, &sa, &crash_prev[SIGILL]); sigaction(SIGTRAP, &sa, &crash_prev[SIGTRAP]);
    sigaction(SIGABRT, &sa, &crash_prev[SIGABRT]);
#else
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0);
    // abort() too (an assertion or an uncaught exception in the host or a framework): Big Brain Academy: Brain vs. Brain died once with SIGABRT 11 minutes into a run with nothing
    // in the log and no crash report, so where it came from was lost
    sigaction(SIGABRT, &sa, 0);
#endif
}
