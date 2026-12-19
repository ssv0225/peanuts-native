// GLSLC at run time. Fire Emblem: Three Houses (KTGL, SDK 6.5.0) compiles 9 built-in GLSL shaders at boot with the game's own runtime compiler (subsdk0, glslcCompile called through a function
// table from main+0x9c89f8; the sources are plain strings in main, e.g. "in vec3 ktglPosition0; …"). Their outputs are in no game file, and shaders are translated offline only, so the
// outputs are captured once on the Mac: DM_GLSLC_CAPTURE=<dir> writes every successful compile's GLSLC output (magic 0x19866891, the whole output's length at +0x44) to
// <dir>/<FNV-1a of the output>.glslc. shader_split.py reads that folder like any other source of GLSLC outputs (the NSP script makes it for a game whose main holds GLSL sources and imports glslcCompile).
// The compile object's first word points at its last results {GLSLCcompilationStatus *, GLSLCoutput *}; the status has "success" at +0xc and "allocation error" at +0xd, which is what the
// game itself reads after the call (main+0x9c8a04)
#include "hle.h"
#include <sys/stat.h>

static void capture(const void *obj) {
    static const char *dir; static int init;
    if (!init) { init = 1; dir = getenv("DM_GLSLC_CAPTURE"); if (dir) { mkdir(dir, 0755); LOG("glslc: run-time compile outputs are saved to %s", dir); } }
    if (!dir) return;
    const uint8_t *status = NULL, *out = NULL;
    if (g_is_arm32) {
        uint32_t res32 = 0, st32 = 0, out32 = 0;
        memcpy(&res32, obj, 4);
        const uint8_t *res = arm32_ptr(res32);
        if (!res) return;
        memcpy(&st32, res, 4); memcpy(&out32, res + 4, 4);
        status = arm32_ptr(st32); out = arm32_ptr(out32);
    } else {
        const uint8_t *const *res = *(const uint8_t *const *const *)obj;
        if (res) { status = res[0]; out = res[1]; }
    }
    if (!status || !out || !status[0xc] || status[0xd]) return;
    uint32_t n = *(const uint32_t *)(out + 0x44);
    if (*(const uint32_t *)out != 0x19866891 || n < 0x48 || n > (64u << 20)) { LOG("[RED] glslc: unknown output header (magic %#x length %#x), not saved", *(const uint32_t *)out, n); return; }
    uint64_t h = 0xcbf29ce484222325ull; for (uint32_t i = 0; i < n; i++) h = (h ^ out[i]) * 0x100000001b3ull;
    char path[1024]; snprintf(path, sizeof path, "%s/%016llx.glslc", dir, (unsigned long long)h);
    struct stat st; if (!stat(path, &st)) return;
    FILE *f = fopen(path, "wb"); if (!f) { LOG("[RED] glslc: cannot write %s", path); return; }
    fwrite(out, 1, n, f); fclose(f);
    LOG("glslc: saved a run-time compile output %s (%u bytes)", path, n);
}

// The GPU code version the game's own GLSLC writes (glslcGetVersion returns GLSLCversion {apiMajor, apiMinor, gpuCodeVersionMajor, gpuCodeVersionMinor, package, …}, 0x34 bytes, through x8),
// 0 when the game carries no GLSLC. nvnDeviceGetInteger reports at least this as the driver's newest supported GPU code version (hle_nvn.c): a game's driver, in the same SDK, runs that code
int dm_glslc_gpu_code(int *major, int *minor) {
    static int v[2] = {-1, -1};
    if (v[0] < 0) {
        typedef struct { uint32_t w[16]; } glslc_version_t;
        void *get = guest_sym("glslcGetVersion");
        v[0] = v[1] = 0;
        if (get && g_is_arm32) {
            static uint32_t slot; if (!slot) slot = arm32_alloc_aux(sizeof(glslc_version_t), 8);
            memset(arm32_ptr(slot), 0, sizeof(glslc_version_t));
            arm32_call(arm32_addr(get), slot, 0, 0, 0);   // AAPCS32: 0x40-byte struct returned through hidden r0
            glslc_version_t r; memcpy(&r, arm32_ptr(slot), sizeof r);
            v[0] = (int)r.w[2]; v[1] = (int)r.w[3]; LOG("glslc: GLSLC API %u.%u, GPU code version %d.%d", r.w[0], r.w[1], v[0], v[1]);
        } else if (get) {
            glslc_version_t r = ((glslc_version_t (*)(void))get)(); v[0] = (int)r.w[2]; v[1] = (int)r.w[3]; LOG("glslc: GLSLC API %u.%u, GPU code version %d.%d", r.w[0], r.w[1], v[0], v[1]);
        }
    }
    *major = v[0]; *minor = v[1];
    return v[0] > 0;
}

HLE_FORCE("glslcCompile", "run-time GLSL compile (the game's own GLSLC compiles as usual; with DM_GLSLC_CAPTURE the outputs are saved to disk for offline translation)", uint8_t, h_glslc_Compile, void *obj) {
    static void *orig;
    if (!orig && !(orig = guest_sym("glslcCompile"))) die("glslcCompile missing");
    uint8_t ok;
    if (g_is_arm32) ok = (uint8_t)arm32_call(arm32_addr(orig), arm32_addr(obj), 0, 0, 0);
    else ok = ((uint8_t (*)(void *))orig)(obj);
    if (ok) capture(obj);
    return ok;
}
