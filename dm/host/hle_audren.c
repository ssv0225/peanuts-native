// nn::audio AudioRenderer (audren) -- in-process rendering: use the complete renderer the game's SDK ships with, no mixer of our own.
// Newer SDKs link the renderer server side (nn::audio::server: InfoUpdater / CommandGenerator ...) and the CPU version of the DSP command processing (nn::audio::dsp::CommandListProcessor:
// ADPCM / PCM decoding, resampling, mixing, reverb / delay / biquad / limiter / compressor ...) into the application, for the "CPU rendering + manual execution" mode (AudioRendererParameter
// +0x2c renderingDevice = 1 CPU, +0x30 executionMode = 1 manual). In this mode OpenAudioRenderer goes through the in-process DFC manager (CreateAudioRendererManagerByDfc),
// RequestUpdate is parsed in-process, and rendering happens on the CPU of whichever thread calls nn::audio::ExecuteAudioRendererRendering, which then signals the renderer event (the renderer's own: ar_open).
// PEANUTS(upstream-candidate): nxnative 18b435ac38 / a334797d12, more than one audio renderer
// A game can open more than one renderer, as on Horizon (Mario & Luigi: Brothership: one at 48 kHz and Unreal's mixer at 32 kHz): each gets its own
// state (ar_t), PCM blocks, render thread and output, and the sound card mixes them.
// The host does three things:
//   1. Takes over GetAudioRendererWorkBufferSize / OpenAudioRenderer: preserves the DSP service's work-buffer requirement, then runs the SDK's CPU + manual renderer.
//      The local SDK uses a different command format whose storage can exceed the service's budget; that backend storage is supplied by the host. Explicit CPU renderers keep the SDK contract;
//   2. A render thread (a guest thread started by the host): renders one frame whenever the output hands back a 5 ms buffer, so pacing follows the sound card clock;
//   3. Takes over AudioRendererImpl::ExecuteAudioRendererRendering (reached through the PLT): generates commands and runs CommandListProcessor like the original,
//      then finds the DeviceSink command in the command list (a no-op for the CPU processor) and clamps its input mix buffers (int32 holding 16-bit range) to int16 stereo for AudioOut (hle_audio.c).
// Command list format (SDK 16): header +0x04 command count, +0x08 mix buffer address, +0x10 buffer count, +0x14 samples per frame, +0x18 sample rate, commands from +0x20;
//   each command +0x00 magic 0xcafebabe, +0x04 enabled, +0x05 command ID (DeviceSink = 0x13), +0x06 size; DeviceSink +0x128 upsampler buffer, +0x130 input count, +0x134 input indices (s16).
#include "hle.h"
#include <math.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>   // PEANUTS: setpriority for the render thread (render_main)

void *dm_guest_thread_spawn(void (*fn)(void *), void *arg, int prio, size_t stack_size);
void dm_guest_thread_join(void *tt);
void *dm_pcmout_open(int ch);
void dm_pcmout_close(void *k);
void dm_pcmout_start(void *k);
int dm_pcmout_append(void *k, void *b);
void *dm_pcmout_released(void *k);
void dm_pcmout_wait(void *k, int ms);
__attribute__((weak)) int pn_audio_follow(int index, int16_t *buf, int n, int cap);   // PEANUTS: absent in a build without dm/peanuts

// P_SIZE: bytes of the game's AudioRendererParameter copied before the two fields are changed. SDK 16's struct is 0x38 bytes; SDK 8's (Link's Awakening) has one more word,
// its revision at +0x38: copying only 0x38 left the revision uninitialized and the SDK rejected it (CheckValidRevision, Result 0x499). The SDK reads only its own size of the copy
// PEANUTS(upstream-candidate): clock-paced render thread, general fix for AAudio's bursty release cadence, not Peanuts-specific.
// NBUF: blocks in flight. Android's AAudio stream without a fast track releases a 20 ms burst (four blocks at once), so more than one burst must be queued for the clock-paced
// renders below to run ahead of the output
enum { P_DEVICE = 0x2c, P_MODE = 0x30, P_SIZE = 0x40, WORK_PAGE = 0x1000, FRAME_MAX = 1024, NBUF = 8, FRAME_NS = 5000000 };
static void *gsym(const char *n) { void *p = guest_sym(n); if (!p) die("audren: missing SDK symbol %s", n); return p; }
// Some public SDK symbols take size_t: on AArch32 size_t is uint32_t and its mangled name ends in 'j' (EPvj, EPvjS3_jPKvj)
// instead of AArch64's 'm' (EPvm, EPvmS3_mPKvm). Same function, call wrappers below already pass 32-bit sizes.
static void *gsym_a32(const char *n, const char *a32) {
    void *p = guest_sym(n);
    if (!p && g_is_arm32 && a32) p = guest_sym(a32);
    if (!p) die("audren: missing SDK symbol %s", n);
    return p;
}
typedef struct { uint8_t *p; size_t n; } span_t;
// Guest call wrappers: direct on 64-bit; re-entrant arm32_call with 32-bit guest pointers on 32-bit ARM.
// All guest-visible storage passed to the SDK must live in g_guest32_base on 32-bit ARM (see also hle_movie.c).
static uint32_t gfn32(const void *fn) { return arm32_addr(fn); }
static uint32_t gptr32(const void *p) { return arm32_addr(p); }
static void *need_guest32(size_t size, size_t align) { return arm32_ptr(arm32_alloc_aux(size, align)); }
static uint32_t arm32_call7(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6) {
    arm32_ctx_t *ctx = arm32_thread_ctx();
    uint32_t sp = (ctx->r[13] - 16u) & ~7u;
    *(uint32_t *)(g_guest32_base + sp + 8) = a6;   // arm32_call6 places a4 / a5 at sp + 0 / + 4 and leaves + 8 untouched
    return arm32_call6(fn, a0, a1, a2, a3, a4, a5);
}
static void *hslot(void *handle, int i) {
    if (!handle) return NULL;
    if (!g_is_arm32) return ((void **)handle)[i];
    uint32_t v = ((uint32_t *)handle)[i];
    return v ? arm32_ptr(v) : NULL;
}
static size_t g_work_size(const uint8_t *param) {
    static void *fn; if (!fn) fn = gsym("_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE");
    if (!g_is_arm32) return ((size_t (*)(const uint8_t *))fn)(param);
    return (size_t)arm32_call(gfn32(fn), gptr32(param), 0, 0, 0);
}
static Result call_open_ev(void *fn, void **handle, void *ev, const uint8_t *param, void *work, size_t sz) {
    if (!g_is_arm32) return ((Result (*)(void **, void *, const uint8_t *, void *, size_t))fn)(handle, ev, param, work, sz);
    return (Result)arm32_call6(gfn32(fn), gptr32(handle), gptr32(ev), gptr32(param), gptr32(work), (uint32_t)sz, 0);
}
static Result call_open(void *fn, void **handle, const uint8_t *param, void *work, size_t sz) {
    if (!g_is_arm32) return ((Result (*)(void **, const uint8_t *, void *, size_t))fn)(handle, param, work, sz);
    return (Result)arm32_call(gfn32(fn), gptr32(handle), gptr32(param), gptr32(work), (uint32_t)sz);
}
static void call_destroy_event(void *fn, void *ev) {
    if (!g_is_arm32) { ((void (*)(void *))fn)(ev); return; }
    arm32_call(gfn32(fn), gptr32(ev), 0, 0, 0);
}
static void call_attach_event(void *fn, void *ev, uint32_t h, int managed, int mode) {
    if (!g_is_arm32) { ((void (*)(void *, uint32_t, int, int))fn)(ev, h, managed, mode); return; }
    arm32_call(gfn32(fn), gptr32(ev), h, (uint32_t)managed, (uint32_t)mode);
}
static uint32_t call_get_readable(void *fn, const void *ev) {
    if (!g_is_arm32) return ((uint32_t (*)(const void *))fn)(ev);
    return arm32_call(gfn32(fn), gptr32(ev), 0, 0, 0);
}
static void call_exec(void *fn, void *h0, void *h1) {
    if (!g_is_arm32) { ((void (*)(void *, void *))fn)(h0, h1); return; }
    arm32_call(gfn32(fn), gptr32(h0), gptr32(h1), 0, 0);
}
static int call_i1(void *fn, void *p) {
    if (!g_is_arm32) return ((int (*)(void *))fn)(p);
    return (int)arm32_call(gfn32(fn), gptr32(p), 0, 0, 0);
}
static void *call_p1(void *fn, void *p) {
    if (!g_is_arm32) return ((void *(*)(void *))fn)(p);
    return arm32_ptr(arm32_call(gfn32(fn), gptr32(p), 0, 0, 0));
}
static size_t call_z1(void *fn, void *p) {
    if (!g_is_arm32) return ((size_t (*)(void *))fn)(p);
    return (size_t)arm32_call(gfn32(fn), gptr32(p), 0, 0, 0);
}
static size_t call_gen(void *fn, void *sys, void *buf, size_t size) {
    if (!g_is_arm32) return ((size_t (*)(void *, void *, size_t))fn)(sys, buf, size);
    return (size_t)arm32_call(gfn32(fn), gptr32(sys), gptr32(buf), (uint32_t)size, 0);
}
static span_t call_gen20(void *fn, void *sys, uint8_t *buf, size_t size) {
    if (!g_is_arm32) return ((span_t (*)(void *, void *, size_t))fn)(sys, buf, size);
    static uint32_t slot; if (!slot) slot = arm32_alloc_aux(8, 8);   // render_once is serialized by render_lock
    uint8_t *s = (uint8_t *)arm32_ptr(slot);
    arm32_call(gfn32(fn), slot, gptr32(sys), gptr32(buf), (uint32_t)size);   // AAPCS32: 8-byte span returned through hidden r0
    span_t r = { arm32_ptr(*(uint32_t *)s), (size_t)*(uint32_t *)(s + 4) };
    return r;
}
static void call_v1p(void *fn, void *p) {
    if (!g_is_arm32) { ((void (*)(void *))fn)(p); return; }
    arm32_call(gfn32(fn), gptr32(p), 0, 0, 0);
}
static void call_v1pu(void *fn, void *p, uint32_t u) {
    if (!g_is_arm32) { ((void (*)(void *, uint32_t))fn)(p, u); return; }
    arm32_call(gfn32(fn), gptr32(p), u, 0, 0);
}
static void call_v2pz(void *fn, void *proc, const void *cl, size_t n) {
    if (!g_is_arm32) { ((void (*)(void *, const void *, size_t))fn)(proc, cl, n); return; }
    arm32_call(gfn32(fn), gptr32(proc), gptr32(cl), (uint32_t)n, 0);
}
static Result call_update(void *fn, void *sys, void *o, size_t on, void *p, size_t pn, const void *in, size_t inn) {
    if (!g_is_arm32) return ((Result (*)(void *, void *, size_t, void *, size_t, const void *, size_t))fn)(sys, o, on, p, pn, in, inn);
    return (Result)arm32_call7(gfn32(fn), gptr32(sys), gptr32(o), (uint32_t)on, gptr32(p), (uint32_t)pn, gptr32(in), (uint32_t)inn);
}
static void cpu_manual(uint8_t *dst, const uint8_t *src) { memcpy(dst, src, P_SIZE); *(int32_t *)(dst + P_DEVICE) = 1; *(int32_t *)(dst + P_MODE) = 1; }

static size_t ar_align(size_t n, size_t alignment) { return (n + alignment - 1) & ~(alignment - 1); }
// Horizon's renderer service budget, through renderer revision 15. Its command/state representation is independent of the application's SDK: an older client still uses the
// service's compact commands. The SDK's local server instead sizes its own CPU command structures, so forwarding its size inflates the guest's service requirement.
// Derived from the service's sizing and revision gates; checked against its isolated machine-code execution. No firmware code is needed at runtime. Unknown revisions retain
// the SDK requirement. SDK 8 keeps the public parameter revision at +0x38, while SDK 9+ uses +0x34 (the copied parameter holds both).
static size_t ar_service_work_size(const uint8_t *p) {
    uint32_t revision = *(const uint32_t *)(p + 0x34);
    if ((revision & 0xffffff) != 0x564552) revision = *(const uint32_t *)(p + 0x38);
    if ((revision & 0xffffff) != 0x564552 || revision < 0x31564552 || revision > 0x3f564552) return 0;
    unsigned r = (revision >> 24) - 0x30;
    size_t n[11];
    for (int i = 0; i < 11; i++) {
        if (i == 8) { n[i] = p[0x20]; continue; }   // voice-drop is a byte; the following public-struct padding is not initialized
        int32_t v = ((const int32_t *)p)[i];
        if (v < 0 || v > 0x100000) return 0;   // bound arithmetic even if the caller supplied an invalid parameter
        n[i] = (size_t)v;
    }
    size_t mix = n[2], sub = n[3], voices = n[4], sinks = n[5], effects = n[6], perf = n[7], splitters = n[9], dest = n[10], mixes = sub + 1;
    size_t size = ar_align(((sinks + sub) * 0x3c0 + n[1] * 4) * (mix + 6), 64);
    size += ar_align(mix * 4, 64) + sub * 0x400 + mixes * 0x940 + ar_align(mixes * 8, 16);
    size += voices * 0x1d0 + ar_align(voices * (r >= 15 ? 0x238 : 0x220), 16) + ar_align(voices * 8, 16);
    if (r >= 2) {
        size_t graph = mixes * mixes * 4 + mixes * 12 + 2 * ar_align(mixes, 64) / 8 + ar_align(mixes * mixes, 64) / 8;
        size += ar_align(graph, 16);
        size += splitters * 0x20 + ar_align(dest * (r >= 12 ? (r >= 15 ? 0x130 : 8) : 0xe0), 16);
        if (r < 5) size += ar_align(dest * 4, 16);
    }
    size += (effects + voices * 4) * 0x20 + 0x50;
    if (r >= 12 && splitters && dest) size += ar_align(dest * (r >= 14 ? 0xe0 : 0x80), 64);
    size = ar_align(size + (r >= 9 ? effects * 0x80 : 0), 64);
    size += (sinks + sub) * 0x280 + effects * (r >= 9 ? 0x530 : 0x4b0) + sinks * 0x170 + voices * 0x100 + 0x40;
    if (perf) {
        size_t frame = (sub + voices + sinks + effects + 1) * (r >= 5 ? 0x18 : 0x10) + (r >= 5 ? 0x990 : 0x658);
        size += ar_align(frame * (perf + 1), 64) + 0xc0;
    }
    size_t commands = 0x18000;
    if (r >= 5) commands = effects * 0x540 + sub * 0x3f24 + sinks * 0x130 + dest * 0x360
        + voices * (splitters * 0x50 + (r >= 8 ? 0x284 : 0x250)) + (voices + sub + effects + sinks + 0x65) * 0x28 + 0x2c4;
    return ar_align(size + commands + 0x7e, WORK_PAGE);
}

// PEANUTS: an SDK with no renderer of its own (SDK 1.3.1: no ExecuteAudioRendererRendering, only the IPC client) keeps its own client: its calls go to the SDK, whose requests
// reach the audio renderer service the host answers (hle_audren_svc.c), not the CPU renderer below
int dm_audren_served(void);

HLE_FORCE("_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE", "renderer work buffer: DSP service budget, with extra local CPU backend storage supplied by the host",
          size_t, h_ar_WorkSize, const uint8_t *param) {
    if (dm_audren_served()) return g_work_size(param);   // PEANUTS: the SDK asks the host's service (hle_audren_svc.c)
    uint8_t p[P_SIZE]; cpu_manual(p, param); size_t n = g_work_size(p);
    size_t service = *(int32_t *)(param + P_DEVICE) == 0 ? ar_service_work_size(p) : 0;
    size_t guest_n = service ? service : n;
    { static int once; if (!once++) LOG("audren: work buffer guest %#zx, local CPU/manual renderer %#zx", guest_n, n); }
    return guest_n;
}
// ---------- rendering and output ----------
// PEANUTS: one renderer's state (nxnative 18b435ac38 / a334797d12). Only the render thread and the updates of this renderer touch it, apart from the one lock over all renderers' rendering
// (g_render_mu). This was one set of globals: a second renderer got no render thread, its updates rendered catch-up frames into the first one's output queue, about 10% of its frames
// (Mario & Luigi: Brothership), and its own frames were never rendered otherwise
enum { CQ = 4, AR_MAX = 4 };   // AR_MAX as g_rev below
typedef struct { void *ptr; uint64_t cap, size; } gbuf;       // same as the front of hle_audio.c's AudioOutBuffer
typedef struct {
    void *handle[2];                         // AudioRendererHandle (renderer object, client state); handle[0] NULL: a free slot
    uint8_t *sys;                            // its AudioRenderSystem, from its first render or update (ar_of_sys)
    _Atomic int open;
    void *render_tt;                         // the render thread (ThreadType from dm_guest_thread_spawn): Close joins it before the SDK tears the renderer down
    int16_t frame[FRAME_MAX * 2]; int frame_n;   // the latest frame (stereo int16)
    _Atomic uint64_t frames, nonsilent, updates, renders, catchups;
    uint64_t last_r; int updated;            // the render count at the last update, once there was one
    int effects;                             // the effect count it was opened with, -1 when the parameter's layout is not known (ar_effects); whether its updates are held (ar_holds)
    int16_t cq[CQ][FRAME_MAX * 2]; int cq_n[CQ]; _Atomic uint32_t cq_head, cq_tail;   // output queue of catch-up frames
    pthread_mutex_t cq_mu; pthread_cond_t cq_cv;   // the render thread signals each frame it takes off the queue, and each render (catch-up pacing)
    int sink_logged;
    int32_t up_buf[2 * (15 + FRAME_MAX)]; uint32_t up_pos;   // up_3_2's last samples and position
    int16_t pcm[NBUF][FRAME_MAX * 2]; gbuf bufs[NBUF];   // the blocks its output plays from: AudioOut queues only the pointer and copies the samples when the sound card asks (nxnative issue #1336)
} ar_t;
static ar_t g_ar[AR_MAX];
static pthread_mutex_t g_ar_mu = PTHREAD_MUTEX_INITIALIZER;   // the slots' handle and sys fields
static __thread ar_t *t_ar;                  // the renderer this render thread drives
static int ar_index(const ar_t *a) { return (int)(a - g_ar); }
// The effect count of a renderer's AudioRendererParameter: +0x18, after the sample rate, samples per frame, mix buffers, submixes, voices and sinks (the counts ar_service_work_size
// reads, in the order the service sizes them; SDK 8's extra word comes after the execution mode, since cpu_manual's +0x2c and +0x30 are its fields too). Read only from a parameter that carries a revision
// ("REV" and a digit at +0x34, SDK 8: +0x38): anything else, or a count out of range, is -1, a layout not known, and such a renderer is held like one with effects
static int ar_effects(const uint8_t *p) {
    uint32_t revision = *(const uint32_t *)(p + 0x34);
    if ((revision & 0xffffff) != 0x564552) revision = *(const uint32_t *)(p + 0x38);
    if ((revision & 0xffffff) != 0x564552 || revision < 0x31564552) return -1;
    int32_t n = *(const int32_t *)(p + 0x18);
    return n < 0 || n > 0x100000 ? -1 : n;
}
// Whether a renderer's updates are held for a rendered frame (h_ars_Update): an effect flagged as new must be rendered once before the next update overwrites the flag, which only a
// renderer with effects has. Not held, Tomodachi Life: Living the Dream (17 effects) crashed on the render thread at its first frames, a null read in the SDK's command processing.
// DM_AUDREN_WAIT set (1 or 0, the way a held update gets its frame) holds every renderer, as before this rule. Read once, at the first open or update
static int ar_holds(const ar_t *a) {
    static int every = -1;
    if (every < 0) every = getenv("DM_AUDREN_WAIT") != NULL;
    return every || a->effects != 0;
}
static void cq_popped(ar_t *a) { pthread_mutex_lock(&a->cq_mu); pthread_cond_broadcast(&a->cq_cv); pthread_mutex_unlock(&a->cq_mu); }
// The renderer an AudioRenderSystem belongs to, for the SDK's calls that name only that. A system not seen yet belongs to the one open renderer whose system is not known: the render thread
// names its system at its first render, right after the open, and a game's first updates can come before that (two updates 0.04 ms apart at start-up, below)
static ar_t *ar_of_sys_locked(uint8_t *sys, int *nunknown) {   // g_ar_mu held; *nunknown: the open renderers whose system is not known
    ar_t *found = NULL, *unknown = NULL; *nunknown = 0;
    for (int i = 0; i < AR_MAX && !found; i++) {
        if (g_ar[i].sys == sys) found = &g_ar[i];
        else if (g_ar[i].handle[0] && !g_ar[i].sys) { unknown = &g_ar[i]; (*nunknown)++; }
    }
    if (!found && *nunknown == 1) { found = unknown; found->sys = sys; }
    return found;
}
static ar_t *ar_of_sys(uint8_t *sys) { pthread_mutex_lock(&g_ar_mu); int n; ar_t *a = ar_of_sys_locked(sys, &n); pthread_mutex_unlock(&g_ar_mu); return a; }
// An update's renderer while two or more open renderers have no system known yet, one of them held: it waits (at most 15 ms) for their render threads' first renders to name
// theirs (ar_exec broadcasts g_ar_cv). It used to go to the SDK unheld, so a renderer with effects that took two updates before its first render lost an effect's initialization, the crash the
// hold is there for (h_ars_Update). Still unknown after the wait: unheld, as before
static pthread_cond_t g_ar_cv = PTHREAD_COND_INITIALIZER;   // broadcast when a renderer's system becomes known or a renderer closes
static ar_t *ar_of_sys_wait(uint8_t *sys) {
    pthread_mutex_lock(&g_ar_mu);
    int n, held = 0; ar_t *a = ar_of_sys_locked(sys, &n);
    for (int i = 0; i < AR_MAX && !a; i++) held |= g_ar[i].handle[0] && !g_ar[i].sys && ar_holds(&g_ar[i]);   // renderers without effects only: nothing to wait for
    if (!a && n > 1 && held) {
        struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_nsec += 15000000; if (dl.tv_nsec >= 1000000000) { dl.tv_sec++; dl.tv_nsec -= 1000000000; }
        dm_host_work++;   // a wait for the render thread is not a thread running on its core (see render_lock)
        while (!a && n > 1 && !pthread_cond_timedwait(&g_ar_cv, &g_ar_mu, &dl)) a = ar_of_sys_locked(sys, &n);
        dm_host_work--;
        if (!a) a = ar_of_sys_locked(sys, &n);
        if (!a) { static int once; if (!once++) LOG("audren: an update of a renderer whose system is not known after 15 ms (%d renderers without one): not held", n); }
    }
    pthread_mutex_unlock(&g_ar_mu);
    return a;
}
// PEANUTS(upstream-candidate): render lock widened to a recursive one guarding the whole catch-up/clock-pacing path above; general fix, not Peanuts-specific.
// The render lock (recursive): the render thread holds it from its choice (a queued catch-up frame, or a render of its own) through the render, an update from its catch-up render
// through queuing it, so the two never cross. The thread used to decide on an empty queue, wait for the catch-up render in progress, and append its own, later, frame first: two 5 ms
// blocks swapped, a click
// PEANUTS: one lock over all renderers (nxnative 18b435ac38): the header layout is worked out once from whichever list comes first, by trying each layout in turn (capture), and
// capture's downmix buffer is shared; a frame takes hundredths of a millisecond
static pthread_mutex_t g_render_mu; static pthread_once_t g_render_mu_once = PTHREAD_ONCE_INIT;
static void render_mu_init(void) { pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&g_render_mu, &a); pthread_mutexattr_destroy(&a); }
// PEANUTS: a guest thread that waits for this lock counts as blocked (dm_host_mutex_lock, hle_thread.c's same-core wake handoff): the render thread holds it through the SDK's signal of
// the game's renderer event, the signal wakes the game's sound thread (a higher priority on the same core), and the handoff waits until that thread blocks. The sound thread's update
// then waited for this lock for its catch-up render (a timer-driven update just before the event's own, nothing rendered since the one before), a wait the host counted as running:
// neither side ever went on, the renderer stopped for good and the game's cutscene clock with it (Metroid Dread, issue #8: the game's 45,692nd render)
static void render_lock(void) { pthread_once(&g_render_mu_once, render_mu_init); dm_host_mutex_lock(&g_render_mu); }
static void render_unlock(void) { pthread_mutex_unlock(&g_render_mu); }

static void render_main(void *arg) {
    ar_t *a = arg; t_ar = a;   // PEANUTS: the thread's renderer (gbuf moved up to ar_t)
    void *exec = gsym("_ZN2nn5audio29ExecuteAudioRendererRenderingENS0_19AudioRendererHandleE");
    void *out = dm_pcmout_open(2);
    gbuf *free_list[NBUF]; int nfree = NBUF;   // PEANUTS: the renderer's own blocks (a334797d12): in statics, every render thread filled the same ones, and a block queued for one output was rewritten by the other renderer's thread before it played
    for (int i = 0; i < NBUF; i++) { a->bufs[i] = (gbuf){a->pcm[i], sizeof a->pcm[i], 0}; free_list[i] = &a->bufs[i]; }
    dm_pcmout_start(out);
    // PEANUTS: every guest thread (this one included) is started at the same OS priority, Android's THREAD_PRIORITY_DISPLAY (nice -4; hle_thread.c prio_qos, DM_QOS_MAP off
    // by default): fine for game logic, but this thread has a hard 5 ms deadline the OS does not otherwise know about. Without a fast/MMAP track (the AAudio stream above opens
    // "not low latency": a 20 ms burst, not the fast path's own real-time-scheduled mixer thread), nothing gives this thread's audio deadline any weight over the game's other
    // threads when the CPU is busy. On a Snapdragon 8 Gen 2 Thor, under load (Fire Emblem: Three Houses' battle map, Animal Crossing: New Horizons) this thread's measured render
    // time per 5 ms frame grew well past its budget as a session went on (mean 0.3 → 1.3 ms, max to 15 ms) and catch-up renders kept accumulating as a result. Raise it to
    // Android's own audio thread priority (THREAD_PRIORITY_AUDIO, nice -16: the same class Android's native audio mixer threads run at) so the scheduler favors it the way a
    // real low-latency audio thread would be, instead of leaving it level with every other guest thread
    setpriority(PRIO_PROCESS, (id_t)gettid(), -16);
    LOG("audren: render thread %d started (%d buffers in flight, paced by the clock, held back by the output)", ar_index(a), NBUF);   // PEANUTS: clock-paced (see enum NBUF above); the renderer's number
    // One block per 5 ms by the clock, as the DSP timer on Horizon; the output's releases only say how far ahead the thread may run (queue full: it waits, so the sound card stays
    // the master; the clock is 0.5 % fast so it does). The Mac's output releases a block every 5 ms and the renders followed it; Android's AAudio without a fast track releases four
    // at once, and the thread rendered four frames in 1.6 ms then nothing for 18 ms: the renderer event fired in bursts (one or two wakes for four frames), the game's updates between
    // bursts rendered catch-up frames (Fire Emblem: Three Houses: 550 per 2000) and the sound dragged
    uint64_t next = now_ns();
    while (atomic_load(&a->open)) {   // PEANUTS: a->
        int held = 0;   // PEANUTS: the output held the thread back (see the pacing below)
        while (!nfree) {   // wait for the output to hand a block back (silent sink / sound card); it signals each release, so the thread sleeps until then (it used to poll every 1 ms)
            gbuf *b = dm_pcmout_released(out);
            if (b) { free_list[nfree++] = b; break; }
            held = 1; dm_pcmout_wait(out, 10);
            if (!atomic_load(&a->open)) break;   // PEANUTS: a->
        }
        if (!nfree) break;
        uint64_t t = now_ns();   // PEANUTS: clock pacing (see above)
        if (t > next + FRAME_NS * NBUF) next = t;   // far behind (the output stopped, the thread held off): render now, the cadence starts afresh
        // PEANUTS: held back by a full output, the cadence starts afresh too. The clock is 0.5 % fast, so the output's queue fills in the end; Android's output then hands
        // back four blocks at once every 20 ms, and the thread, behind its clock by the wait, rendered them back to back and stalled again: frames and renderer events in
        // bursts, the game's updates in the gaps (300 catch-up frames per 2000 in Fire Emblem: Three Houses). From the release on it renders one frame per 5 ms again
        else if (held && t > next) next = t;
        else if (next > t) { struct timespec ts = {0, (long)(next - t)}; nanosleep(&ts, NULL); }
        next += FRAME_NS - FRAME_NS / 200;
        const int16_t *src; int got;
        render_lock();   // PEANUTS: render lock (see above)
        uint32_t h = atomic_load(&a->cq_head);   // PEANUTS: the renderer's own queue and frame (a->), here and in the two lines below
        if (h != atomic_load(&a->cq_tail)) { src = a->cq[h % CQ]; got = a->cq_n[h % CQ]; atomic_store(&a->cq_head, h + 1); cq_popped(a); }   // play queued catch-up output first
        else { a->frame_n = 0; call_exec(exec, a->handle[0], a->handle[1]); src = a->frame; got = a->frame_n; cq_popped(a); }   // SDK: generate commands → CPU processing (output taken in the host takeover) → signal the game's renderer event. PEANUTS: cq_popped wakes an update that waits for this render (h_ars_Update)
        // PEANUTS: the frame is copied out before the lock is released. Taking a frame off a full queue wakes the update that waits for room (cq_popped), and its catch-up
        // render goes into the slot just taken: copied after the unlock, the block played was that newer frame, the frame taken was never played, and the newer one played
        // again in its turn four blocks later. Fire Emblem: Three Houses keeps the queue full (one update in four renders a catch-up frame): 16.6 % of its sounding 5 ms
        // blocks were exact copies of the block four before, heard as crackle; Animal Crossing: New Horizons the same
        int n = got ? got : 240;
        gbuf *b = free_list[--nfree];
        if (got) memcpy(b->ptr, src, (size_t)n * 4); else memset(b->ptr, 0, (size_t)n * 4);
        if (pn_audio_follow) { int f = pn_audio_follow(ar_index(a), b->ptr, n, FRAME_MAX); next += (int64_t)(f - n) * (FRAME_NS - FRAME_NS / 200) / 240; n = f; }   // PEANUTS: stretched to the game's pace (dm/peanuts/peanuts_audiosync.h); the clock paces the frames played
        b->size = (uint64_t)n * 4;
        render_unlock();   // PEANUTS: render lock (see above)
        if (!n) { free_list[nfree++] = b; continue; }   // PEANUTS: nothing to play yet (the stretch fills its look-ahead, peanuts_audiosync.c)
        if (!dm_pcmout_append(out, b)) free_list[nfree++] = b;
    }
    dm_pcmout_close(out);   // the output would otherwise keep its sound card callback or silent sink running and hold one of the AudioOut slots after the renderer closes
    cq_popped(a);   // an update waiting for queue space (catch-up pacing) sees open cleared   // PEANUTS: a
}

// Both OpenAudioRenderer forms: CPU rendering + manual execution, then the host's render thread. With the event the game waits on it, which each render signals; without it the
// game paces its updates itself (Balatro: LÖVE's OpenAL Soft) and still needs the renderer to run every 5 ms: the form without an event used to start no render thread, so only the
// game's updates rendered (catch-up frames, which nothing played) and the game was silent.
// SDK 17.5.3's event form opens the renderer by calling the form without one through the PLT (sdk+0x1e489c, ROMANCE OF THE THREE KINGDOMS 8 REMAKE), which the loader binds to the
// hook below since that form has one (Balatro): the inner call started the render thread before the event form had created its event, and the outer call then logged a second
// renderer. The inner call (t_in_open) goes straight to the SDK with the host's copy of the parameter, as it did before the form without an event was hooked
static __thread int t_in_open;
// The renderer's own event (the write end the service keeps on Horizon). Every SDK's DSP open keeps no pointer to the game's SystemEventType: it stores NULL in the handle's event
// slot (SDK 3 sdk+0x17e004, SDK 12 sdk+0x4d2b4: handle[1]; SDK 18: *handle[1]) and attaches the service's readable handle to the game's object. The CPU + manual open the host
// substitutes stores the object in that slot instead (SDK 3 sdk+0x17dffc, SDK 12 sdk+0x4d274), and ExecuteAudioRendererRendering signals it after every render, so the game's
// object had to outlive the renderer, which Horizon never asks of it. LEGO Star Wars: The Skywalker Saga (SDK 12) passes one on its stack, Little Nightmares (SDK 3) reuses its
// memory, and the render thread's first SignalSystemEvent aborted on a state byte (+0x28) that was no longer the event's. The SDK now gets one of these, alive until Close
static struct { void *obj; uint8_t *ev; } g_rev[4];   // obj: the renderer (handle[0]) it belongs to, NULL when free
static uint8_t g_rev_mem[4][0x80] __attribute__((aligned(16)));   // 64-bit: directly addressable by the guest
static pthread_mutex_t g_rev_mu = PTHREAD_MUTEX_INITIALIZER;
static void *rev_take(void) {
    pthread_mutex_lock(&g_rev_mu); void *ev = NULL;
    for (int i = 0; i < 4 && !ev; i++) if (!g_rev[i].obj) {
        if (!g_rev[i].ev) g_rev[i].ev = g_is_arm32 ? (uint8_t *)need_guest32(0x80, 16) : g_rev_mem[i];
        g_rev[i].obj = (void *)1; memset(g_rev[i].ev, 0, 0x80); ev = g_rev[i].ev;
    }
    pthread_mutex_unlock(&g_rev_mu); return ev;
}
static void rev_set(void *ev, void *obj) {   // obj NULL frees the slot
    pthread_mutex_lock(&g_rev_mu);
    for (int i = 0; i < 4; i++) if (g_rev[i].ev == ev) g_rev[i].obj = obj;
    pthread_mutex_unlock(&g_rev_mu);
}
static void *rev_find(void *obj) {
    pthread_mutex_lock(&g_rev_mu); void *ev = NULL;
    for (int i = 0; i < 4 && !ev; i++) if (g_rev[i].obj == obj) ev = g_rev[i].ev;
    pthread_mutex_unlock(&g_rev_mu); return ev;
}
static void *ar_alloc_work(size_t need) {
    if (g_is_arm32) { void *p = need_guest32(need, WORK_PAGE); memset(p, 0, need); return p; }
    void *p = NULL;
    if (posix_memalign(&p, WORK_PAGE, need)) return NULL;
    memset(p, 0, need);
    return p;
}
static void ar_free_work(void *p) { if (p && !g_is_arm32) free(p); }   // guest32 aux pool has no free
static Result ar_open(void **handle, void *ev, const uint8_t *param, void *work, size_t sz, void *ra) {   // PEANUTS: ra, the game's call site
    static void *orig_ev, *orig;
    if (!orig_ev) orig_ev = gsym_a32("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm",
                                     "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvj");
    if (!orig) orig = gsym_a32("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvm",
                               "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvj");
    if (t_in_open) return call_open(orig, handle, param, work, sz);
    if (dm_audren_served()) return ev ? call_open_ev(orig_ev, handle, ev, param, work, sz) : call_open(orig, handle, param, work, sz);   // PEANUTS: the SDK's own open, through the host's service (hle_audren_svc.c)
    uint8_t p[P_SIZE]; cpu_manual(p, param);
    LOG("audren: OpenAudioRenderer%s rate %d samples per frame %d mix buffers %d submixes %d voices %d sinks %d effects %d splitters %d (original device %d mode %d → CPU / manual) work buffer %p+%#zx",
        ev ? "" : " (no event)", *(int32_t *)param, *(int32_t *)(param + 4), *(int32_t *)(param + 8), *(int32_t *)(param + 0xc), *(int32_t *)(param + 0x10), *(int32_t *)(param + 0x14),
        *(int32_t *)(param + 0x18), *(int32_t *)(param + 0x24), *(int32_t *)(param + P_DEVICE), *(int32_t *)(param + P_MODE), work, sz);
    // The application's buffer follows the DSP service contract; the local server's larger CPU command representation is a backend cost. Keep a full-size caller buffer
    // when it fits the backend, otherwise supply the backend storage here. The nested no-event open receives this same buffer and starts no second thread.
    void *owned = NULL;
    if (*(int32_t *)(param + P_DEVICE) == 0 && work && !((uintptr_t)work & (WORK_PAGE - 1)) && sz >= WORK_PAGE && !(sz & (WORK_PAGE - 1))) {
        size_t need = g_work_size(p);
        size_t service = ar_service_work_size(p), guest_need = service ? service : need;
        if (sz < guest_need) { LOG("[RED] audren: work buffer %#zx is smaller than the service requirement %#zx", sz, guest_need); return RES_FAIL; }
        if (need > sz) {
            if (!(owned = ar_alloc_work(need))) { LOG("[RED] audren: cannot allocate local renderer work buffer %#zx", need); return RES_FAIL; }
            work = owned; sz = need;
            LOG("audren: host backs local renderer work buffer %p+%#zx", work, sz);
        }
    }
    // A game that opens a CPU renderer itself gets the SDK's contract: the SDK keeps its event, as on Horizon. The nested open (t_in_open) gets the outer open's event
    void *sev = ev && *(int32_t *)(param + P_DEVICE) == 0 ? rev_take() : NULL;
    if (ev && *(int32_t *)(param + P_DEVICE) == 0 && !sev) LOG("[RED] audren: all renderer events in use: the SDK keeps the game's event, which must then outlive the renderer");
    t_in_open = 1; Result r = ev ? call_open_ev(orig_ev, handle, sev ? sev : ev, p, work, sz) : call_open(orig, handle, p, work, sz); t_in_open = 0;
    void *h0 = hslot(handle, 0), *h1 = hslot(handle, 1);
    if (r) { ar_free_work(owned); rev_set(sev, NULL); LOG("[RED] audren: SDK OpenAudioRenderer failed %#x", r); return r; }
    if (owned) objmap_put(h0, owned);   // Close releases it only after the render thread and the SDK have finished with it
    // The renderer event as the service gives it. With the DSP service (device 0, what the game asked for) OpenAudioRenderer attaches the service's kernel event (auto-clear,
    // AttachReadableHandleToSystemEvent); with CPU + manual it creates a local one instead (CreateSystemEvent(ev, AutoClear, false), SDK 4: sdk+0x190b6c). A signal of a local
    // auto-clear event wakes only its highest-priority waiter, a kernel event wakes every waiter (each tries ResetSignal). Donkey Kong Country: Tropical Freeze waits on it from
    // two threads: its audio thread (priority 29) every frame, and the main thread while CAudioMemoryPool::Shutdown detaches a pool as a level loads (main+0x6fa8c); the audio
    // thread took every wake and the main thread waited forever. So the renderer's own event becomes a kernel event (auto-clear), and the game's object gets a copy of its
    // readable handle, managed by the game as the service's copied handle is: the game may destroy or reuse its object at any time, and the renderer never touches it again
    if (ev && *(int32_t *)(param + P_DEVICE) == 0) {
        static void *destroy; if (!destroy) destroy = gsym("_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE");
        if (sev) {
            static void *attach, *getr;
            if (!attach) { attach = gsym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE");
                           getr = gsym("_ZN2nn2os30GetReadableHandleOfSystemEventEPKNS0_15SystemEventTypeE"); }
            call_destroy_event(destroy, sev); hle_bind_system_event(sev, 1);
            call_attach_event(attach, ev, hle_dup_readable_handle(call_get_readable(getr, sev)), 1, 1);   // managed (the game's DestroySystemEvent closes its copy), EventClearMode_AutoClear
            rev_set(sev, h0);
        } else { call_destroy_event(destroy, ev); hle_bind_system_event(ev, 1); }   // no free renderer event: the earlier behaviour, which needs the game's object to live
    }
    // PEANUTS: a free slot for this renderer, and a render thread of its own (it used to log "[RED] audren: a second renderer (the host drives only one)" and render the first only)
    module_t *m = module_of(ra);
    pthread_mutex_lock(&g_ar_mu);
    ar_t *a = NULL;
    for (int i = 0; i < AR_MAX && !a; i++) if (!g_ar[i].handle[0]) a = &g_ar[i];
    if (a) {   // the slot's old contents are of a closed renderer, whose thread has ended; memset leaves no lock held
        memset(a, 0, sizeof *a);
        pthread_mutex_init(&a->cq_mu, NULL); pthread_cond_init(&a->cq_cv, NULL);
        a->handle[0] = h0; a->handle[1] = h1; atomic_store(&a->open, 1);
        a->effects = ar_effects(p);
    }
    pthread_mutex_unlock(&g_ar_mu);
    LOG("audren: renderer %d opened from %s+%#llx", a ? ar_index(a) : -1, m ? m->name : "host", m ? (unsigned long long)((uint8_t *)ra - m->base) : 0ULL);
    if (!a) { LOG("[RED] audren: more than %d renderers: this one is not rendered", AR_MAX); return r; }
    LOG("audren: renderer %d: %d effects, its updates are %s", ar_index(a), a->effects, ar_holds(a) ? "held for a rendered frame" : "not held");
    a->render_tt = dm_guest_thread_spawn(render_main, a, 9, 0x10000);
    return r;
}
HLE_FORCE("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm", "open the renderer (with event): CPU rendering + manual execution, the host starts a render thread",
          Result, h_ar_Open, void **handle, void *ev, const uint8_t *param, void *work, size_t sz) { return ar_open(handle, ev, param, work, sz, __builtin_return_address(0)); }   // PEANUTS: the call site
HLE_FORCE("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvm", "open the renderer (no event): CPU rendering + manual execution, the host starts a render thread",
          Result, h_ar_Open0, void **handle, const uint8_t *param, void *work, size_t sz) { return ar_open(handle, NULL, param, work, sz, __builtin_return_address(0)); }   // PEANUTS: the call site
HLE_FORCE("_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", "close the renderer: stop the host render thread first, then hand over to the SDK", void, h_ar_Close, void *obj, void *state) {
    static void *orig; if (!orig) orig = gsym("_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE");
    // Join the render thread first (it checks open every round and at most every 10 ms while waiting for the output): it may be inside exec(), which uses the renderer the SDK is about to free.
    // A fixed 20 ms sleep used to stand in for this, and a renderer reopened inside that window ran a second thread over the first one's blocks
    // PEANUTS: the renderer's own slot and thread; the slot is free again once the SDK has closed the renderer
    ar_t *a = NULL;
    for (int i = 0; i < AR_MAX && !a; i++) if (g_ar[i].handle[0] == obj) a = &g_ar[i];
    if (a && a->render_tt) { atomic_store(&a->open, 0); dm_guest_thread_join(a->render_tt); a->render_tt = NULL; }
    void *owned = objmap_del(obj), *sev = rev_find(obj);
    if (!g_is_arm32) ((void (*)(void *, void *))orig)(obj, state);
    else arm32_call(gfn32(orig), gptr32(obj), gptr32(state), 0, 0);
    ar_free_work(owned);
    if (a) { pthread_mutex_lock(&g_ar_mu); a->handle[0] = NULL; a->sys = NULL; pthread_mutex_unlock(&g_ar_mu); }   // PEANUTS
    if (sev) {   // the SDK's Close does not touch the event (SDK 3 to 18); destroying it closes the renderer's ends, and the game's copied read end stays the game's
        static void *destroy; if (!destroy) destroy = gsym("_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE");
        call_destroy_event(destroy, sev); rev_set(sev, NULL);
    }
}

// DeviceSink input mix buffers → int16 stereo. The command ID is 0x13 in SDK 16; SDK 20 inserted a command before it, making it 0x14 (written at sdk+0x233f44); SDK 8 (Link's Awakening)
//   has four fewer commands before it, making it 0x10. The layout is the same in all three: 0x148 bytes, +0x20 device name ("MainAudioOut"), +0x128 upsample buffer, +0x130 input count,
//   +0x134 input indices. render_once sets the ID by layout; when the first full command list has no command with that ID, its one 0x148-byte command with 1 to 6 inputs is the sink
//   (without this, Link's Awakening rendered every frame and played silence: the music and sound effects never reached the output, only the movies' own AudioOut did)
// SDK 6 (Fire Emblem: Three Houses, CommandListProcessor::Process at sdk+0xaaa00) lays out the command header differently: +0x04 size (s16), +0x06 command ID (s16), +0x10 enabled (u8),
//   where SDK 8–20 have +0x04 enabled (u8), +0x05 ID (u8), +0x06 size (s16); DeviceSink is ID 16 there (its case in Process is a no-op). Walked with the newer header, the first command's ID
//   was taken as its size, the second "command" had no magic and the game was silent. The first list that walks in a supported layout decides the header; an incomplete startup list decides nothing
// SDK 21 (Rhythm Heaven Groove, CommandListProcessor::Process at sdk+0x24fd50) has no magic: +0x00 enabled (bit 0), +0x01 command ID (u8), +0x02 size (s16), +0x04 estimated time, +0x08 node ID,
//   and every command body sits 8 bytes earlier. DeviceSink is still ID 0x14 but 0x140 bytes (written at sdk+0x23a7b0): +0x18 device name, +0x120 upsample buffer, +0x128 input count, +0x12c input
//   indices. Walked as SDK 20, the first command's enabled / ID / size bytes read as a magic of 0x181901 and the game was silent. With no magic, that walk must stay inside the generated list
// SDK 4.4.0 (Mario Kart 8 Deluxe, GenerateDeviceSinkCommand at sdk+0x19e690) has the SDK 6 header, and its DeviceSink is ID 0xf and 0x130 bytes: +0x14 device name, +0x118 upsample buffer,
//   +0x120 input count, +0x124 input indices as bytes (s8). No 0x148-byte command, so the first full command list's one 0x130-byte command with 1 to 6 inputs is the sink (g_sink4)
// SDK 5.4.0 (Bastion, GenerateDeviceSinkCommand at sdk+0x233890) has the SDK 6 header and SDK 4's DeviceSink (ID 0xf, the same offsets), but 0x138 bytes with the input indices as s16
//   (g_sink5). Its first list holds two commands, the first of ID 0x14 and 0x14 bytes, so it walks in the SDK 8–20 layout too (ID read as size): a list that walks in more than one
//   layout decides nothing either
static int g_sink_id = 0x13, g_hdr6, g_hdr21, g_sink4, g_sink5;
// Probing the wrong layout can advance by an unaligned size: decode wire fields without typed loads.
static int cmd_size(const uint8_t *q) { int16_t n; memcpy(&n, q + (g_hdr21 ? 2 : g_hdr6 ? 4 : 6), sizeof n); return n; }
static int cmd_id(const uint8_t *q) { int16_t id; if (g_hdr21) return q[1]; if (g_hdr6) { memcpy(&id, q + 6, sizeof id); return id; } return q[5]; }
static int cmd_on(const uint8_t *q) { return g_hdr21 ? q[0] & 1 : g_hdr6 ? q[0x10] : q[4]; }
static int cmd_ok(const uint8_t *q, const uint8_t *end) {
    size_t header = g_hdr21 ? 0x10 : g_hdr6 ? 0x11 : 8;
    if (q > end || (size_t)(end - q) < header) return 0;
    if (!g_hdr21) { uint32_t magic; memcpy(&magic, q, sizeof magic); if (magic != 0xcafebabeu) return 0; }
    int n = cmd_size(q);
    return n >= (int)header && (size_t)n <= (size_t)(end - q);
}
static int sink_body(void) { return g_hdr21 ? -8 : 0; }   // where DeviceSink's fields sit relative to SDK 8–20
static int cmd_walks(const uint8_t *cl, uint32_t ncmd, const uint8_t *end) {
    const uint8_t *q = cl + 0x20;
    for (uint32_t i = 0; i < ncmd; i++) { if (!cmd_ok(q, end)) return 0; q += cmd_size(q); }
    return 1;
}
// A renderer at 32 kHz (DRAGON QUEST VII Reimagined: 160 samples per 5 ms frame) has its DeviceSink upsampled to the output's 48 kHz by the SDK's upsampler, which AudioRenderSystem::
//   SetUpRenderResourceSet allocates only for the DSP (SDK 19: sdk+0x21eb6c, sample rate 0x7d00 and rendering device +0x48 == 0). With the host's CPU rendering there is no
//   UpsamplerManager, and the sink's command generation (GenerateSinkCommands, sdk+0x225a80) called Allocate on null and crashed in its mutex. The takeover below answers "no upsampler"
//   for a null manager (the generator then skips the upsample command, sdk+0x225b40), and the host upsamples the stereo downmix 3:2 itself: a windowed sinc (Blackman, 16 taps, cutoff 0.9 of
//   the input's Nyquist) in three phases, evaluated 8 input samples late so every tap is known, with the last 15 samples kept across frames
HLE_FORCE("_ZN2nn5audio6server16UpsamplerManager8AllocateEv", "upsampler for a DeviceSink below 48 kHz: none with CPU rendering (no manager), the host resamples its output",
          void *, h_up_Allocate, void *mgr) {
    static void *orig; if (!orig) orig = gsym("_ZN2nn5audio6server16UpsamplerManager8AllocateEv");
    return mgr ? call_p1(orig, mgr) : NULL;
}
enum { RS_T = 16 };
static uint32_t up_3_2(ar_t *a, const int32_t *in, uint32_t n, int32_t *out) {   // PEANUTS: the history and position are the renderer's (a->up_buf, a->up_pos)
    static float h[3][RS_T]; int32_t *buf = a->up_buf; uint32_t pos = a->up_pos;   // pos: the next output's position in thirds of an input sample, from the frame start
    if (!h[0][RS_T / 2 - 1]) {
        for (int p = 0; p < 3; p++) {
            double sum = 0, w[RS_T];
            for (int k = 0; k < RS_T; k++) {
                double x = p / 3.0 + RS_T / 2 - 1 - k, fc = 0.9, s = x == 0 ? fc : sin(M_PI * fc * x) / (M_PI * x);
                double t = (x + RS_T / 2) / RS_T, win = 0.42 - 0.5 * cos(2 * M_PI * t) + 0.08 * cos(4 * M_PI * t);
                w[k] = s * win; sum += w[k];
            }
            for (int k = 0; k < RS_T; k++) h[p][k] = (float)(w[k] / sum);
        }
    }
    memcpy(buf + 2 * (RS_T - 1), in, (size_t)n * 8);   // the frame after the last RS_T - 1 samples of the one before (copied first: out may be in)
    uint32_t m = 0;
    for (; pos < 3 * n; pos += 2, m++) {
        const int32_t *x = buf + 2 * (pos / 3); const float *c = h[pos % 3]; float l = 0, r = 0;
        for (int k = 0; k < RS_T; k++) { l += c[k] * (float)x[2 * k]; r += c[k] * (float)x[2 * k + 1]; }
        out[2 * m] = (int32_t)lrintf(l); out[2 * m + 1] = (int32_t)lrintf(r);
    }
    a->up_pos = pos - 3 * n;   // PEANUTS
    memmove(buf, buf + 2 * n, (RS_T - 1) * 8);
    return m;
}
static int capture(ar_t *a, const uint8_t *cl, size_t len, int16_t *dst) {   // PEANUTS: a
    if (len < 0x20) return 0;
    uint32_t ncmd = *(const uint32_t *)(cl + 4), samples = *(const uint32_t *)(cl + 0x14), rate = *(const uint32_t *)(cl + 0x18);
    const int32_t *mix = *(const int32_t *const *)(cl + 8); const uint8_t *cend = cl + len;
    static int logged, hist_logged, layout_done;
    if (!layout_done && ncmd) {   // the header layout, from the first list that walks in exactly one (SDK 21's first lists have 4 commands or fewer, which the old layout would report as malformed)
        // A list generated before the game's first update need not walk in any layout: Mario Kart 8 Deluxe's (SDK 4.4.0) first list, made by the render thread before the first
        // RequestUpdate, ends in a zeroed command (first word 0). Taken as the layout, it left the SDK 6 headers read in the newer layout and the game silent; such a list is skipped
        int w16 = cmd_walks(cl, ncmd, cend), w6, w21;
        g_hdr6 = 1; w6 = cmd_walks(cl, ncmd, cend); g_hdr6 = 0;
        g_hdr21 = 1; w21 = cmd_walks(cl, ncmd, cend); g_hdr21 = 0;
        if (w16 + w6 + w21 == 1) {
            layout_done = 1;
            if (w6) { g_hdr6 = 1; g_sink_id = 0x10; LOG("audren: command headers in the SDK 6 layout (+4 size, +6 command ID, +0x10 enabled), DeviceSink is ID 0x10"); }
            if (w21) { g_hdr21 = 1; LOG("audren: command headers in the SDK 21 layout (no magic: +0 enabled, +1 command ID, +2 size), DeviceSink 0x140 bytes"); }
        } else {
            static int skipped; if (!skipped++) LOG("audren: command list %u commands long walks in %s header layout (generated before the first update?): silent frame, the layout is taken from a later list", ncmd, w16 + w6 + w21 ? "more than one" : "no");
            return 0;
        }
    }
    if (!layout_done) return 0;
    // A later list can be incomplete too. Validate every command before consuming the
    // one-time sink scan or returning PCM from a sink that precedes a malformed tail.
    const uint8_t *c = cl + 0x20;
    for (uint32_t i = 0; i < ncmd; i++) {
        if (!cmd_ok(c, cend)) { if (!logged++) LOG("[RED] audren: command %u in the command list is malformed (offset %#zx, list %#zx bytes)", i, (size_t)(c - cl), len); return 0; }
        c += cmd_size(c);
    }
    if (!hist_logged && ncmd > 4) {   // first full command list: command ID histogram and the sink ID check
        hist_logged = 1;
        int hist[64] = {0}, cand = -1, ncand = 0, cand4 = -1, ncand4 = 0, sink_sz = 0x148 + sink_body(); const uint8_t *q = cl + 0x20; char line[512] = {0}; size_t o = 0;
        for (uint32_t i = 0; i < ncmd; i++) {
            int sz = cmd_size(q); hist[cmd_id(q) & 63]++;
            if (sz == sink_sz && *(const uint32_t *)(q + 0x130 + sink_body()) - 1 < 6) { cand = cmd_id(q); ncand++; }
            if (g_hdr6 && (sz == 0x130 || sz == 0x138) && *(const uint32_t *)(q + 0x120) - 1 < 6) { cand4 = cmd_id(q); ncand4++; g_sink5 = sz == 0x138; }
            q += sz;
        }
        for (int k = 0; k < 64; k++) if (hist[k]) {
            int n = snprintf(line + o, sizeof line - o, " %d×%d", k, hist[k]);
            // snprintf returns the untruncated length: keep only complete entries and
            // never advance the next write past the available buffer.
            if (n < 0 || (size_t)n >= sizeof line - o) { line[o] = 0; break; }
            o += (size_t)n;
        }
        LOG("audren: first-frame commands %u, by command ID: %s", ncmd, line);
        if (!hist[g_sink_id & 63] && ncand == 1) { LOG("audren: no command with ID %#x in the command list; the only 0x148-byte command is ID %#x, taking it as DeviceSink", g_sink_id, cand); g_sink_id = cand; }
        else if (!hist[g_sink_id & 63] && !ncand && ncand4 == 1) { LOG("audren: no command with ID %#x in the command list; the only %#x-byte command is ID %#x, taking it as the SDK %d DeviceSink", g_sink_id, g_sink5 ? 0x138 : 0x130, cand4, g_sink5 ? 5 : 4); g_sink_id = cand4; g_sink4 = 1; }
        else if (!hist[g_sink_id & 63]) LOG("[RED] audren: no DeviceSink (ID %#x) in the command list, %d commands of %#x bytes: the game will have no sound", g_sink_id, ncand, sink_sz);
    }
    c = cl + 0x20;
    for (uint32_t i = 0; i < ncmd; i++) {
        int size = cmd_size(c);
        if (cmd_id(c) == g_sink_id && cmd_on(c)) {
            const uint8_t *b = c + sink_body();
            uint32_t nin = *(const uint32_t *)(b + (g_sink4 ? 0x120 : 0x130)); int16_t in[6];
            for (uint32_t j = 0; j < 6; j++) in[j] = g_sink4 && !g_sink5 ? ((const int8_t *)(b + 0x124))[j] : ((const int16_t *)(b + (g_sink4 ? 0x124 : 0x134)))[j];
            const int32_t *up = *(const int32_t *const *)(b + (g_sink4 ? 0x118 : 0x128));
            if (!a->sink_logged++) LOG("audren: DeviceSink inputs %u (%d %d …) rate %u samples per frame %u mix buffer %p upsample buffer %p%s", nin, nin ? in[0] : -1, nin > 1 ? in[1] : -1, rate, samples, (void *)mix, (void *)up,
                               rate == 32000 ? " (32 kHz: resampled to 48 kHz on the host)" : "");   // PEANUTS: logged once per renderer (a->sink_logged)
            if (!nin || samples > (rate == 48000 ? FRAME_MAX : FRAME_MAX * 2 / 3 - 1)) return 0;
            if (rate != 48000 && rate != 32000) { static int once; if (!once++) LOG("[RED] audren: renderer sample rate %u (the SDK takes 32000 or 48000): no sound", rate); return 0; }
            // Input buffers: the mix buffers the DeviceSink inputs name, at the renderer's rate (with CPU rendering the SDK makes no upsampler, below)
            const int32_t *ch[6]; uint32_t k = nin > 6 ? 6 : nin;
            for (uint32_t j = 0; j < k; j++) ch[j] = mix + (size_t)in[j] * samples;
            // Channel order front-left front-right center LFE back-left back-right; 6 → 2 with the system default downmix coefficients (front 1.0, center 0.707, LFE 0.251, back 0.707, Q15)
            enum { CF = 32768, CC = 23167, CL = 8224, CB = 23167 };
            static int32_t st[FRAME_MAX * 2];   // the stereo downmix before clamping (capture runs under g_render_mu)
            for (uint32_t s = 0; s < samples; s++) {
                int32_t l, r;
                if (k >= 6) { int64_t c = (int64_t)ch[2][s] * CC + (int64_t)ch[3][s] * CL;
                              l = (int32_t)(((int64_t)ch[0][s] * CF + c + (int64_t)ch[4][s] * CB) >> 15); r = (int32_t)(((int64_t)ch[1][s] * CF + c + (int64_t)ch[5][s] * CB) >> 15); }
                else { l = ch[0][s]; r = k > 1 ? ch[1][s] : l; }
                st[2 * s] = l; st[2 * s + 1] = r;
            }
            uint32_t nout = rate == 48000 ? samples : up_3_2(a, st, samples, st);   // PEANUTS: a
            uint64_t loud = 0;
            for (uint32_t s = 0; s < 2 * nout; s++) {
                int32_t v = st[s]; v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
                dst[s] = (int16_t)v; loud |= (uint64_t)v;
            }
            atomic_fetch_add(&a->frames, 1); if (loud) atomic_fetch_add(&a->nonsilent, 1);   // PEANUTS: the renderer's own counts, here and below
            uint64_t f = atomic_load(&a->frames); if (f == 200 || f % 12000 == 0) LOG("audren: renderer %d rendered %llu frames, %llu of them not silent", ar_index(a), (unsigned long long)f, (unsigned long long)atomic_load(&a->nonsilent));
            return (int)nout;
        }
        c += size;
    }
    return 0;
}
// PEANUTS: render lock (see render_lock/render_unlock above), not a plain mutex, so the catch-up render can nest inside the render thread's lock without deadlocking.
// Render one frame (generate commands + CPU processing); dst = output (stereo int16, *nout samples). The two callers (render thread, catch-up) are serialized by the render lock (above
// cq_popped): they share one command buffer   (PEANUTS: the update, render and catch-up counts are each renderer's, in ar_t)
// SDK 20's AudioRenderSystem (The Legend of Zelda: Breath of the Wild 1.9.0) has another layout: the member functions for mode / device / command buffer are inlined (sdk+0x22a70c ExecuteAudioRendererRendering:
//   +0x48 rendering device and +0x4c execution mode, both must be 1; +0xf8 / +0x100 command buffer start / length), GenerateCommand takes a Span<std::byte> and returns a Span (x0 start, x1 length: the generated command list),
//   and the mutex UpdateImpl holds is at +0x2d0 (+0x1f0 in SDK 16). The layout is recognized by the presence of the Span version of GenerateCommand
// The update lock before SDK 19 is the one AudioRenderSystem::Update takes at its start, read off the SDK's own code: nn::os::LockMutex(MutexType*) at +0x1f8 in SDK 3.5.1 (OCTOPATH TRAVELER), +0x1d0 in SDK 4.4.0 (Mario Kart 8 Deluxe)
//   and at +0x1d8 in SDK 6.4–8.2, SdkMutexType::Lock at +0x1d8 in SDK 10.4–11.4, +0x1f0 in 13.3–16.2, +0x1f8 in 17.5 (the sdk builds of 24 games on hand; 19 and 20 inline it).
//   The SDK 16 layout (SdkMutexType at +0x1f0) taken for all of them wrote a lock word into another field and excluded nothing. The prologue copies `this`, adds the offset into a register
//   and moves it to x0 before the first bl, a PLT stub whose GOT slot the loader bound to one of the two functions; anything else keeps the SDK 16 layout
static void *plt_target(const uint32_t *pc) {   // adrp x16, page; ldr x17, [x16, #off]; …; br x17 → the function the GOT slot holds; else the address itself
    uint32_t a = pc[0], l = pc[1];
    if ((a & 0x9f00001fu) != 0x90000010u || (l & 0xffc003ffu) != 0xf9400211u) return (void *)pc;
    int64_t imm = (int64_t)((uint64_t)((((a >> 5) & 0x7ffff) << 2) | ((a >> 29) & 3)) << 43) >> 31;   // immhi:immlo, sign-extended, × 4 KB
    uint64_t page = ((uint64_t)pc & ~0xfffull) + (uint64_t)imm;
    return *(void **)(page + ((l >> 10) & 0xfff) * 8);
}
static uint32_t arm32_imm12(uint32_t w) {
    uint32_t rot = ((w >> 8) & 15u) * 2u, imm = w & 0xffu;
    return rot ? (imm >> rot) | (imm << (32u - rot)) : imm;
}
// AArch32 PLT slot: add ip, pc, #imm; add ip, ip, #imm; ldr pc, [ip, #off]! ; the GOT word holds a 32-bit guest address.
static void *plt_target32(uint32_t addr) {
    const uint32_t *pc = arm32_ptr(addr);
    if (!pc) return NULL;
    uint32_t w0 = pc[0], w1 = pc[1], w2 = pc[2];
    if ((w0 & 0xfffff000u) != 0xe28fc000u || (w1 & 0xfffff000u) != 0xe28cc000u || (w2 & 0xfffff000u) != 0xe5bcf000u) return NULL;
    uint32_t ip = addr + 8u + arm32_imm12(w0) + arm32_imm12(w1), target = 0;
    const uint8_t *got = arm32_ptr(ip + (w2 & 0xfffu));
    if (!got) return NULL;
    memcpy(&target, got, 4);
    return target ? arm32_ptr(target) : NULL;
}
// AArch32 AudioRenderSystem::Update (sdk+0x166ee0 in program 3): add sl, r0, #0x124; ...; mov r0, sl; bl LockMutex@plt.
// The lock is nn::os::MutexType at +0x124 there (the A64 SDK 16 offset +0x1f0 is a different, earlier layout).
static int update_lock32(const char *fn, size_t *off, int *os_mutex) {
    const char *sym = fn;
    if (!strcmp(fn, "_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm"))
        sym = "_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvjS3_jPKvj";
    else if (!strcmp(fn, "_ZN2nn5audio6server17AudioRenderSystem10UpdateImplEPvmS3_mPKvm"))
        sym = "_ZN2nn5audio6server17AudioRenderSystem10UpdateImplEPvjS3_jPKvj";
    const uint32_t *f = guest_sym(sym);
    void *lock_mutex = guest_sym("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE"), *sdk_lock = guest_sym("_ZN2nn2os12SdkMutexType4LockEv");
    if (!f) return 0;
    uint32_t self = 1u << 0, base = arm32_addr(f); int32_t add[16]; for (int r = 0; r < 16; r++) add[r] = -1;
    int32_t r0 = -1;
    for (int i = 0; i < 24; i++) {
        uint32_t w = f[i];
        if ((w >> 28) != 0xe) continue;   // only unconditional instructions; the prologue is straight-line
        uint32_t rd = (w >> 12) & 15u, rn = (w >> 16) & 15u, rm = w & 15u;
        if ((w & 0x0fe00ff0u) == 0x01a00000u) {   // mov r<d>, r<m>
            if ((self >> rm) & 1u) self |= 1u << rd;
            if (rd == 0) r0 = add[rm]; else add[rd] = add[rm];
        } else if ((w & 0x0fe00000u) == 0x02800000u && rn != 15 && ((self >> rn) & 1u)) {   // add r<d>, r<this>, #imm12
            add[rd] = (int32_t)arm32_imm12(w); self |= 1u << rd;
            if (rd == 0) r0 = add[rd];
        } else if ((w & 0xff000000u) == 0xeb000000u) {   // the first bl
            int32_t rel = (int32_t)((w & 0x00ffffffu) << 8) >> 8;
            void *t = plt_target32(base + (uint32_t)i * 4u + 8u + (uint32_t)rel * 4u);
            if (r0 < 0 || !t || (t != lock_mutex && t != sdk_lock)) return 0;
            *off = (size_t)r0; *os_mutex = t == lock_mutex; return 1;
        } else if ((w & 0xff000000u) == 0xea000000u) return 0;   // b: no call before
    }
    return 0;
}
static int update_lock(const char *fn, size_t *off, int *os_mutex) {   // fn: the function that takes the lock (Update before SDK 20; UpdateImpl from SDK 20, whose Update reads the tick and calls it)
    if (g_is_arm32) return update_lock32(fn, off, os_mutex);
    const uint32_t *f = guest_sym(fn);
    void *lock_mutex = guest_sym("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE"), *sdk_lock = guest_sym("_ZN2nn2os12SdkMutexType4LockEv");
    if (!f) return 0;
    uint32_t self = 1u << 0; int64_t add[32]; for (int r = 0; r < 32; r++) add[r] = -1;
    int64_t x0 = -1;
    for (int i = 0; i < 24; i++) {
        uint32_t w = f[i]; int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
        if ((w & 0xffe0ffe0u) == 0xaa0003e0u) {   // mov xd, xm
            if (self >> rm & 1) self |= 1u << rd;
            if (rd == 0) x0 = add[rm];
            else add[rd] = add[rm];
        } else if ((w & 0xffc00000u) == 0x91000000u && rn != 31 && (self >> rn & 1)) {   // add xd, x<this>, #imm12
            add[rd] = (w >> 10) & 0xfff; if (rd == 0) x0 = add[rd];
        } else if ((w & 0xfc000000u) == 0x94000000u) {   // the first bl
            void *t = plt_target(f + i + (int32_t)(w << 6) / 64);
            if (x0 < 0 || !t || (t != lock_mutex && t != sdk_lock)) return 0;
            *off = (size_t)x0; *os_mutex = t == lock_mutex; return 1;
        }
    }
    return 0;
}
static Result render_once(ar_t *a, uint8_t *sys, int16_t *dst, int *nout) {   // PEANUTS: a
    static void *mode, *device, *cbuf, *cbsz, *gen, *gen20; static size_t mu_off;
    static void *tmax, *setup, *process, *lock, *unlock; static int init_bad;
    if (!process) {
        if (init_bad) return RES_FAIL;
        gen20 = guest_sym("_ZN2nn5audio6server17AudioRenderSystem15GenerateCommandENS_4SpanISt4byteEE");
        if (g_is_arm32 && gen20) {   // no verified A32 Span layout: never read A64's +0x48/+0x4c/+0xf8/+0x100 through an A32 object
            init_bad = 1;
            LOG("[RED] audren: A32 AudioRenderSystem Span layout is not verified; not rendering");
            return RES_FAIL;
        }
        if (!gen20) {
            mode = gsym("_ZNK2nn5audio6server17AudioRenderSystem16GetExecutionModeEv"); device = gsym("_ZNK2nn5audio6server17AudioRenderSystem18GetRenderingDeviceEv");
            cbuf = gsym("_ZNK2nn5audio6server17AudioRenderSystem26GetCommandBufferWorkBufferEv"); cbsz = gsym("_ZNK2nn5audio6server17AudioRenderSystem30GetCommandBufferWorkBufferSizeEv");
            gen = gsym_a32("_ZN2nn5audio6server17AudioRenderSystem15GenerateCommandEPvm", "_ZN2nn5audio6server17AudioRenderSystem15GenerateCommandEPvj");
        }
        mu_off = gen20 ? 0x2d0 : 0x1f0; g_sink_id = gen20 ? 0x14 : 0x13;
        int os_mutex = 0;
        // The Span layout's lock is read off UpdateImpl too: SDK 22.2.8 locks the SdkMutexType at +0x2d8, not +0x2d0 (a lock word written into the field before the mutex excluded nothing, and
        // the render thread crashed in AddressInfo::GetReference while RequestUpdate rewrote a voice). +0x2d0 stays when the prologue shows no SdkMutexType::Lock
        if (gen20) { size_t o; int om; if (update_lock("_ZN2nn5audio6server17AudioRenderSystem10UpdateImplEPvmS3_mPKvm", &o, &om) && !om) mu_off = o; }
        // SdkMutexType is looked up only when the SDK uses it: SDK 3.5.1 has none (OCTOPATH TRAVELER: LockMutex at +0x1f8)
        int have_lock = !gen20 && update_lock("_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm", &mu_off, &os_mutex);
        if (g_is_arm32 && !gen20 && !have_lock) {   // fail closed: never lock or read at the A64 offset +0x1f0 in an A32 AudioRenderSystem
            init_bad = 1;
            LOG("[RED] audren: cannot determine the A32 AudioRenderSystem update lock offset from Update; not rendering");
            return RES_FAIL;
        }
        if (have_lock && os_mutex) { lock = gsym("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE"); unlock = gsym("_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE"); }
        else { lock = gsym("_ZN2nn2os12SdkMutexType4LockEv"); unlock = gsym("_ZN2nn2os12SdkMutexType6UnlockEv"); }
        LOG("audren: AudioRenderSystem in the SDK %s layout (update lock %s at +%#zx)", gen20 ? "20" : "16", os_mutex ? "nn::os::MutexType" : "SdkMutexType", mu_off);
        tmax = gsym("_ZN2nn5audio3dsp20CommandListProcessor17SetProcessTimeMaxEj"); setup = gsym_a32("_ZN2nn5audio3dsp20CommandListProcessor5SetupEPKvm", "_ZN2nn5audio3dsp20CommandListProcessor5SetupEPKvj");
        process = gsym("_ZN2nn5audio3dsp20CommandListProcessor7ProcessEv");
    }
    int md = gen20 ? *(int32_t *)(sys + 0x4c) : call_i1(mode, sys), dv = gen20 ? *(int32_t *)(sys + 0x48) : call_i1(device, sys);
    if (md != 1 || dv != 1) return 0x40299;   // same as the original: manual rendering needs CPU + manual mode
    render_lock();   // PEANUTS: render lock (see above)
    uint64_t t0 = now_ns();
    // Command generation must exclude the game thread's RequestUpdate (AudioRenderSystem::Update, which holds the mutex at mu_off): the original system thread (SendCommandToDsp) generates under the same lock. Processing (the CPU DSP) stays outside the lock, as in the original.
    uint8_t *cl; size_t n;
    call_v1p(lock, sys + mu_off);
    if (gen20) { span_t sp = call_gen20(gen20, sys, *(uint8_t **)(sys + 0xf8), *(size_t *)(sys + 0x100)); cl = sp.p; n = sp.n; }
    else { cl = call_p1(cbuf, sys); n = call_gen(gen, sys, cl, call_z1(cbsz, sys)); }
    call_v1p(unlock, sys + mu_off);
    atomic_fetch_add(&a->renders, 1);   // PEANUTS: a->
    uint64_t proc_stack[16] __attribute__((aligned(16))) = {0};   // CommandListProcessor (0x58 bytes; 0x60 in SDK 21, whose Process reads +0x58)
    void *proc = proc_stack;
    if (g_is_arm32) {
        static uint32_t proc32; if (!proc32) proc32 = arm32_alloc_aux(0x80, 16);   // render_once is serialized by render_lock
        proc = arm32_ptr(proc32); memset(proc, 0, 0x80);
    }
    call_v1pu(tmax, proc, 0xffffffffu); call_v2pz(setup, proc, cl, n); call_v1p(process, proc);
    if (dst) *nout = capture(a, cl, n, dst);   // PEANUTS: a
    // render time per frame (budget: 5 ms per frame): mean / max every 2000 frames
    static uint64_t sum, mx, cnt; uint64_t d = now_ns() - t0; sum += d; if (d > mx) mx = d;
    if (++cnt == 2000) { LOG("audren: render time mean %.2f ms / max %.2f ms (5 ms budget per frame, last 2000 frames); catch-up renders so far %llu", sum / 2000 / 1e6, mx / 1e6, (unsigned long long)atomic_load(&a->catchups)); sum = mx = cnt = 0; }   // PEANUTS: a->
    render_unlock();   // PEANUTS: render lock (see above)
    return RES_OK;
}
// Where the AudioRenderSystem sits inside AudioRendererImpl, read off the SDK's own ExecuteAudioRendererRendering: its prologue adds the offset to `this` (x0) before the first branch.
//   +0x60 in SDK 16 and 20 (`add x0, x0, #0x60` and a jump), +0x50 in SDK 3.4 (SteamWorld Dig: `add x19, x0, #0x50`, sdk+0x188a10). SDK 16's +0x60 taken for SDK 3.4 read other fields as
//   the execution mode and rendering device, so every render of the render thread failed with 0x40299 and played silence; only the game's updates rendered (catch-up frames, one per
//   update at 60 Hz), heard as chopped sound. Anything not found keeps +0x60
//   AArch32 program 3 sdk+0x167aec: the same prologue begins `add r5, r0, #0x30` (AudioRenderSystem at +0x30). The A32 probe reads
//   the ARM add-immediate before the first branch; if it cannot prove the offset it fails closed (no A64 +0x60 fallback on an A32 object).
static int impl_sys_off(size_t *out) {
    static _Atomic size_t found;   // the offset + 1 once looked up: an `add xd, x0, #0` gives +0; -1: A32 probe failed
    size_t k = atomic_load(&found);
    if (k) { if (k == (size_t)-1) return 0; *out = k - 1; return 1; }
    size_t off = 0x60;
    const uint32_t *f = guest_sym("_ZN2nn5audio6server24AudioRendererManagerImpl17AudioRendererImpl29ExecuteAudioRendererRenderingEv");
    if (g_is_arm32) {
        int ok = 0;
        for (int i = 0; f && i < 16; i++) {
            uint32_t w = f[i];
            if ((w >> 28) != 0xe) continue;
            if ((w & 0x0fe00000u) == 0x02800000u && ((w >> 16) & 15u) == 0) { off = arm32_imm12(w); ok = 1; break; }   // add rd, r0, #imm12
            if ((w & 0x0f000000u) == 0x0a000000u) break;   // b / bl: no offset before the first branch
        }
        if (!ok) {
            if (!atomic_exchange(&found, (size_t)-1))
                LOG("[RED] audren: cannot determine the A32 AudioRenderSystem offset in AudioRendererImpl::ExecuteAudioRendererRendering; not rendering");
            return 0;
        }
    } else {
        for (int i = 0; f && i < 16; i++) {
            uint32_t w = f[i];
            if ((w & 0xffc003e0u) == 0x91000000u) { off = (w >> 10) & 0xfff; break; }   // add xd, x0, #imm12
            if ((w & 0x7c000000u) == 0x14000000u) break;   // b / bl: no offset before the first branch
        }
    }
    if (!atomic_exchange(&found, off + 1)) LOG("audren: AudioRenderSystem at +%#zx in AudioRendererImpl", off);
    *out = off; return 1;
}
// PEANUTS: a render from the host's render thread names the thread's renderer and its system; a game that executes its own CPU renderer renders into that renderer's frame, which nothing plays, as before
static Result ar_exec(uint8_t *sys) {
    ar_t *a = t_ar;
    if (a && !a->sys) { pthread_mutex_lock(&g_ar_mu); a->sys = sys; pthread_cond_broadcast(&g_ar_cv); pthread_mutex_unlock(&g_ar_mu); }   // an update may wait for it (ar_of_sys_wait)
    if (!a) a = ar_of_sys(sys);
    if (!a) { LOG("[RED] audren: a render of a renderer the host did not open"); return RES_FAIL; }
    return render_once(a, sys, a->frame, &a->frame_n);
}
HLE_FORCE("_ZN2nn5audio6server24AudioRendererManagerImpl17AudioRendererImpl29ExecuteAudioRendererRenderingEv", "render one frame manually: SDK generates commands + CPU processing, the host takes the DeviceSink output",
          Result, h_ar_ImplExec, uint8_t *impl) { size_t off; if (!impl_sys_off(&off)) return RES_FAIL; return ar_exec(impl + off); }   // PEANUTS: ar_exec
// SDK 20 (The Legend of Zelda: Breath of the Wild 1.9.0): the public ExecuteAudioRendererRendering (sdk+0x221e90) calls the AudioRendererImpl version through the vtable (sdk+0x22ca88, just x0 += 0x60 and a jump through the PLT to here),
// so the takeover above is never reached. The original generates commands here without the update lock; with the render thread on the original and the game thread's RequestUpdate rendering catch-up frames ("nothing rendered since the last update"),
// both sides wrote the same command buffer at once and CommandListProcessor::Process sometimes read a half-written command list and crashed (once at 60 s and once at 134 s in the shrine). Taken over here, so rendering goes through the host's locked render as well
HLE_FORCE("_ZN2nn5audio6server17AudioRenderSystem29ExecuteAudioRendererRenderingEv", "render one frame manually (SDK 20, reached through the PLT): same as above, through the host's locked rendering",
          Result, h_ars_Exec, uint8_t *sys) { return ar_exec(sys); }   // PEANUTS: ar_exec

// At least one rendered frame between two RequestUpdates. An effect's "needs initialization" is set only by the update in which the game flags it as new (e.g. LightLimiterInfo::Update: isNew → parameter status 0);
// the next update overwrites it with the game's value; if no commands were generated in between, the DSP never receives the initialization and ApplyLightLimiterEffect later reads a null pointer. The real renderer produces a frame every 5 ms on its own
// and the game waits on the renderer event, so normally it is one update per frame; but at start-up the game updates twice in a row (0.04 ms apart), and with real audio output the sound card opens slowly and the first frame comes late, leaving no frame in between.
// Here, when nothing has been rendered since the last update, one catch-up frame is rendered on the current thread first; its output is queued and played by the render thread in place of its next render.
// Catch-up frames keep real time: when the queue is full the update waits for the render thread to play one (at most 50 ms). Square Enix's sound driver (DRAGON QUEST XI S,
// SQEX::Sd::Driver::Core::CoreAudioOut, main+0x442c5c0) refills its voices in a loop: append a wave buffer, RequestUpdate, take the next released buffer, and it waits on the renderer
// event only when none is released. Every update there renders a catch-up frame, which releases the buffer just appended, so the loop never waits: discarding catch-up output when the
// queue was full ran it at 11,000 updates a second on one core, the game's sound about 50 times faster than the output. Waiting keeps the queue full instead: the render thread then
// only plays queued frames, and the driver's own updates render every frame. A queued frame does not signal the renderer event: the SDK signals it in each render, and a game woken by a
// queued frame updated with nothing rendered since, which rendered the next catch-up frame, and so on (Big Brain Academy: Brain vs. Brain, one catch-up per update instead of 37 a run)
// Only a renderer with effects is held (ar_holds): the frame in between is for an effect's initialization, and a renderer opened without effects has none to initialize. Its updates go
// straight to the SDK, as the console's renderer takes an update whenever it comes. Held, each update of a game that updates many times a frame waited for the render thread's next
// frame, up to 5 ms each, and a game that updates under a lock its other threads take stalled them all for that long
HLE_FORCE("_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm", "renderer update: for a renderer with effects, if nothing was rendered since the last update, render a catch-up frame first (so effects get initialized), then hand over to the SDK",
          Result, h_ars_Update, uint8_t *sys, void *o, size_t on, void *p, size_t pn, const void *in, size_t inn) {
    static void *orig; if (!orig) orig = gsym_a32("_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm", "_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvjS3_jPKvj");
    // PEANUTS: the update's own renderer (nxnative 18b435ac38): its counts, queue and render thread, in every a-> below
    ar_t *a = ar_of_sys(sys);
    if (!a) return call_update(orig, sys, o, on, p, pn, in, inn);   // two renderers just opened, neither has rendered: at most one catch-up frame less
    uint64_t u = atomic_fetch_add(&a->updates, 1) + 1, r = atomic_load(&a->renders);
    // PEANUTS: an update with nothing rendered since the one before first waits for the render thread's next frame (at most 15 ms; DM_AUDREN_WAIT=0: no wait, as before), and
    // renders a catch-up frame only when none came. The console's renderer runs by its own 5 ms timer whatever the game does, so a sound thread that wakes late and updates
    // twice in a row moves nothing there; a catch-up frame here ran the voices 5 ms ahead of the clock each time. Fire Emblem: Three Houses streams its music through a
    // voice's four 5 ms wave buffers and refills them by the clock: one update in four rendered a catch-up frame, the voice reached buffers not refilled yet, and a quarter
    // of the sounding blocks were exact copies of the block 20 ms before (crackle); Animal Crossing: New Horizons the same
    int hold = ar_holds(a);
    if (hold && a->updated && r == a->last_r) {   // PEANUTS: a->
        static int wait_on = -1; if (wait_on < 0) { const char *e = getenv("DM_AUDREN_WAIT"); wait_on = !e || atoi(e); }
        if (wait_on && atomic_load(&a->cq_tail) == atomic_load(&a->cq_head)) {   // (no queued frame: the render thread renders its next one itself)   PEANUTS: a->
            struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_nsec += 15000000; if (dl.tv_nsec >= 1000000000) { dl.tv_sec++; dl.tv_nsec -= 1000000000; }
            pthread_mutex_lock(&a->cq_mu);   // PEANUTS: a->, to the end of this wait
            dm_host_work++;   // a wait for the render thread is not a thread running on its core (see render_lock)
            while (atomic_load(&a->open) && atomic_load(&a->renders) == r && !pthread_cond_timedwait(&a->cq_cv, &a->cq_mu, &dl)) {}   // PEANUTS: a->
            dm_host_work--;
            pthread_mutex_unlock(&a->cq_mu);   // PEANUTS: a->
            // PEANUTS: the frame this update waited for also signaled the renderer event, and the update answers that frame. Left set, the event let the game's next wait return
            // at once, so its next update again found nothing rendered and waited for the following frame, and so on until something delayed the game past a frame: every
            // update waited about 5 ms. A game that updates under its own sound lock then held that lock almost all the time, and every sound call of its other threads waited
            // up to 5 ms for it. Xenoblade Chronicles 2 (one update a frame under its sound mutex), traced for 2 minutes: 79 s with every update held (197 a second, no real
            // wait on the event), its main thread waiting 135 ms a second for that mutex, frames of about 100 ms as a menu opened with the CPU and GPU mostly idle; 33 s
            // with none held (200 real waits a second), 12 ms a second. Cleared under the render lock, which the render thread holds from its count through its signal, so a
            // later frame's signal is never lost
            if (atomic_load(&a->renders) != r) {
                void *ev = rev_find(a->handle[0]);
                render_lock(); if (ev) hle_clear_system_event(ev); r = atomic_load(&a->renders); render_unlock();
            }
        }
    }
    if (hold && a->updated && r == a->last_r) {   // PEANUTS: a->, to the end of this block
        uint64_t c = atomic_fetch_add(&a->catchups, 1) + 1;
        if (c <= 3) LOG("audren: renderer %d: no frame rendered before update %llu, rendering a catch-up frame first (%llu so far)", ar_index(a), (unsigned long long)u, (unsigned long long)c);
        uint32_t t = atomic_load(&a->cq_tail);
        if (t - atomic_load(&a->cq_head) >= CQ) {   // queue full: wait for the render thread to play one (every 5 ms), so catch-up frames keep real time; at most 50 ms (an output that stopped)
            struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_nsec += 50000000; if (dl.tv_nsec >= 1000000000) { dl.tv_sec++; dl.tv_nsec -= 1000000000; }
            pthread_mutex_lock(&a->cq_mu);   // PEANUTS: a->
            dm_host_work++;   // PEANUTS: a wait for the render thread is not a thread running on its core (same-core handoff, see render_lock)
            while (atomic_load(&a->open) && t - atomic_load(&a->cq_head) >= CQ && !pthread_cond_timedwait(&a->cq_cv, &a->cq_mu, &dl)) {}   // PEANUTS: a->
            dm_host_work--;   // PEANUTS
            pthread_mutex_unlock(&a->cq_mu);   // PEANUTS: a->
        }
        // PEANUTS: render lock around the catch-up render too (see above), so it cannot cross a render-thread render
        if (t - atomic_load(&a->cq_head) < CQ) { render_lock(); render_once(a, sys, a->cq[t % CQ], &a->cq_n[t % CQ]); atomic_store(&a->cq_tail, t + 1); render_unlock(); }
        else render_once(a, sys, NULL, NULL);   // still full (the output stopped): render anyway, output discarded   (PEANUTS: a, in the two lines)
    }
    static int tr = -1; if (tr < 0) tr = getenv("DM_AUDREN_TRACE") != NULL;
    if (tr && u < 200) LOG("audren update #%llu t=%.3f ms, %llu frames rendered since the last update", (unsigned long long)u, now_ns() / 1e6, (unsigned long long)(atomic_load(&a->renders) - (a->updated ? a->last_r : 0)));   // PEANUTS: a->
    Result res = call_update(orig, sys, o, on, p, pn, in, inn);
    a->last_r = atomic_load(&a->renders); a->updated = 1;   // PEANUTS: a->
    return res;
}

// PEANUTS: the renderer's state for the thread dump (hle_thread.c svc_thread_dump): a stalled audio clock shows as a render count that stops while the updates go on
void dm_audren_dump(void) {   // PEANUTS: one line per renderer opened so far (a closed one's slot keeps its counts until the next open takes it)
    int n = 0;
    for (int i = 0; i < AR_MAX; i++) {
        ar_t *a = &g_ar[i]; if (!a->handle[0] && !atomic_load(&a->updates) && !atomic_load(&a->renders)) continue;
        LOG("audren: renderer %d %s, %d effects (%s), %llu renders, %llu updates (%llu catch-up), catch-up queue %u of %d", i, atomic_load(&a->open) ? "open" : "closed", a->effects,
            ar_holds(a) ? "held" : "not held", (unsigned long long)atomic_load(&a->renders),
            (unsigned long long)atomic_load(&a->updates), (unsigned long long)atomic_load(&a->catchups), (unsigned)(atomic_load(&a->cq_tail) - atomic_load(&a->cq_head)), CQ);
        n++;
    }
    if (!n) LOG("audren: closed, no renderer opened yet");
}

// Output device: one built-in speaker, stereo (the audio device service still goes through IPC; the host answers directly)
enum { DEVNAME = 0x100 };
static void out_devname(char *out) { memset(out, 0, DEVNAME); strlcpy(out, "AudioBuiltInSpeakerOutput", DEVNAME); }
HLE_FORCE("_ZN2nn5audio25ListAudioOutputDeviceNameEPNS0_15AudioDeviceNameEi", "output device list: 1 built-in speaker", int, h_ad_List, char *names, int n) { if (n <= 0 || !names) return 0; out_devname(names); return 1; }
HLE_FORCE("_ZN2nn5audio30GetActiveAudioOutputDeviceNameEPNS0_15AudioDeviceNameE", "active output device: built-in speaker", void, h_ad_Active, char *name) { out_devname(name); }
// The SDK 12 names (Engage): the same service, the same answers
HLE_FORCE("_ZN2nn5audio19ListAudioDeviceNameEPNS0_15AudioDeviceNameEi", "output device list (SDK 12 name): 1 built-in speaker", int, h_ad_List12, char *names, int n) { return h_ad_List(names, n); }
HLE_FORCE("_ZN2nn5audio24GetActiveAudioDeviceNameEPNS0_15AudioDeviceNameE", "active output device (SDK 12 name): built-in speaker", void, h_ad_Active12, char *name) { out_devname(name); }
HLE_FORCE("_ZN2nn5audio41GetActiveAudioDeviceChannelCountForOutputEv", "output channel count: 2", int, h_ad_Channels, void) { return 2; }
// Device volume: kept and read back (DRAGON QUEST VII Reimagined reads it at boot, main+0xee8edc), not applied: the host's output has the system's own volume
static _Atomic float g_dev_vol = 1.0f;
HLE_FORCE("_ZN2nn5audio26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf", "device volume; kept for the getter, not applied by the host", void, h_ad_SetVol, const char *name, float v) { (void)name; atomic_store(&g_dev_vol, v); }
HLE_FORCE("_ZN2nn5audio26GetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameE", "device volume: what the game last set (1.0 at start)", float, h_ad_GetVol, const char *name) { (void)name; return atomic_load(&g_dev_vol); }
// Output volume auto-tune (Switch 2 SDKs, through the audio device service the host does not serve; Donkey Kong Bananza reads it at boot, main+0x57dc7c): kept and read back, off at start
static atomic_uchar g_dev_autotune;
HLE_FORCE("_ZN2nn5audio40SetDeviceOutputVolumeAutoTuneModeEnabledEb", "device volume auto-tune; kept for the getter, not applied by the host", void, h_ad_SetAutoTune, unsigned on) { atomic_store(&g_dev_autotune, on & 1); }
HLE_FORCE("_ZN2nn5audio39IsDeviceOutputVolumeAutoTuneModeEnabledEv", "device volume auto-tune: what the game last set (off at start)", unsigned, h_ad_AutoTune, void) { return atomic_load(&g_dev_autotune); }
// Returns a Result (Metroid Dread's sdk+0x534a0): 0, or 0x499 when the notification is already acquired (a flag the SDK keeps for the process), before which it binds nothing
static atomic_int g_ad_notify;
HLE_FORCE("_ZN2nn5audio39AcquireAudioDeviceNotificationForOutputEPNS_2os11SystemEventE", "output device change notification: bound, never signaled", Result, h_ad_Notify, void *ev) {
    if (atomic_exchange(&g_ad_notify, 1)) return 0x499;
    hle_bind_system_event(ev, 0); return RES_OK;
}
// SDK 21's name of the same call (Splatoon Raiders' main+0x353b4d8; it tests the Result as above)
HLE_FORCE("_ZN2nn5audio36AcquireAudioOutputDeviceNotificationEPNS_2os11SystemEventE", "output device change notification (SDK 21 name): bound, never signaled", Result, h_ad_Notify21, void *ev) { return h_ad_Notify(ev); }
// The input twin (Portal 2's main+0x19f37c, on its audio thread at start): the same shape with a flag of its own (SDK 13.3.0 sdk+0x56300: +0x851, the output's +0x852)
static atomic_int g_ad_notify_in;
HLE_FORCE("_ZN2nn5audio38AcquireAudioDeviceNotificationForInputEPNS_2os11SystemEventE", "input device change notification: bound, never signaled (the host has no microphone)", Result, h_ad_NotifyIn, void *ev) {
    if (atomic_exchange(&g_ad_notify_in, 1)) return 0x499;
    hle_bind_system_event(ev, 0); return RES_OK;
}
// SDK 7 names of the two above (Super Mario Odyssey): the device-switch event and the active channel count
HLE_FORCE("_ZN2nn5audio36AcquireAudioDeviceSwitchNotificationEPNS_2os11SystemEventE", "output device switch notification (SDK 7 name): bound, never signaled", void, h_ad_Notify7, void *ev) { hle_bind_system_event(ev, 0); }
HLE_FORCE("_ZN2nn5audio21GetActiveChannelCountEv", "output channel count (SDK 7 name): 2", int, h_ad_Channels7, void) { return 2; }
