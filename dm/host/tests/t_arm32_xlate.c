// Native hardware execution tests for AOT ARM32 -> AArch64 translation (arm32_xlate + arm32_entry.S).
// Runs real translated AArch64 code on Apple Silicon and checks registers, flags, memory, VFP, NEON, branches, SVC, HLE.
#include <assert.h>
#include <math.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __ANDROID__
#define TEST_DIR "/data/local/tmp"
static inline void sys_icache_invalidate(void *p, size_t n) { __builtin___clear_cache((char *)p, (char *)p + n); }
#else
#include <libkern/OSCacheControl.h>
#define TEST_DIR "/tmp"
#endif
#define DM_ARM32_IMPL
#include "../arm32.h"

extern char **environ;
static int mixed;
static const char *g_xlate_path = TEST_DIR "/arm32_xlate";

int g_is_arm32 = 1;
uint8_t *g_guest32_base;
arm32_mod_desc_t *g_arm32_mod_dir[65536];

static uint32_t g_last_svc = 0xFFFFFFFFu;
static uint32_t g_last_hle = 0xFFFFFFFFu;
static uint32_t g_last_fb_word = 0;
static uint64_t g_fake_ticks = 0x123456789ABCDEF0ULL;

void *arm32_resolve_slow(arm32_ctx_t *ctx) {
    uint32_t pc = ctx->r[15];
    void *target = arm32_thumb_target(g_arm32_mod_dir[pc >> 16], pc);
    if (target) return target;
    fprintf(stderr, "FAIL: arm32_bad_target pc=%#x lr=%#x\n", ctx->r[15], ctx->r[14]);
    abort();
}
void arm32_hle_dispatch(uint32_t slot, arm32_ctx_t *ctx) {
    g_last_hle = slot;
    if (slot == 1) {
        // Test HLE: return r0 + r1 * 10
        ctx->r[0] = ctx->r[0] + ctx->r[1] * 10;
    } else if (slot == 2) {
        // Test nested callback: call guest function at r0 with arg r1!
        uint32_t cb = ctx->r[0], arg = ctx->r[1];
        uint32_t saved_lr = ctx->r[14];
        ctx->r[0] = arg;
        ctx->r[14] = ARM32_RETURN_SENTINEL;
        arm32_enter(ctx, cb);
        ctx->r[14] = saved_lr;
    }
}
void arm32_svc_dispatch(uint32_t imm, arm32_ctx_t *ctx) {
    g_last_svc = imm;
    ctx->r[0] = 0;
    ctx->r[1] = imm + 0x100;
}
uint32_t arm32_fallback_insn(uint32_t pc, uint32_t raw_word, arm32_ctx_t *ctx) {
    (void)pc; (void)ctx;
    g_last_fb_word = raw_word;
    return 0;
}
uint64_t arm32_read_cntpct(void) { return g_fake_ticks; }

static void run_arm32_prog(const uint32_t *insns, size_t ninsns, arm32_ctx_t *ctx, uint32_t guest_base) {
    char p_in[128], p_tr[128], p_idx[128];
    unsigned pid = (unsigned)getpid();
    snprintf(p_in, sizeof p_in, TEST_DIR "/t_arm32_%u.in", pid);
    snprintf(p_tr, sizeof p_tr, TEST_DIR "/t_arm32_%u.tr", pid);
    snprintf(p_idx, sizeof p_idx, TEST_DIR "/t_arm32_%u.idx", pid);

    // Write raw ARM32 text to guest memory AND to temp input file
    memcpy(g_guest32_base + guest_base, insns, ninsns * 4);
    FILE *f = fopen(p_in, "wb");
    assert(f);
    fwrite(insns, 4, ninsns, f);
    fclose(f);

    char *argv[] = { (char *)g_xlate_path, "--raw", p_in, p_tr, p_idx, mixed ? "--thumb" : NULL, NULL };
    pid_t child = 0;
    // The Thumb front end is tested separately without adding Python packages to host tests.
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    int fd[2];
    if (mixed) {
        const uint32_t records[][4] = {
            {16, 0, 0, 0xe92d4010}, {18, 0, 0, 0xe2900001}, {20, 2, 4, 28},
            {24, 0, 0, 0xe2900004}, {26, 0, 0, 0xe8bd8010},
        };
        assert(pipe(fd) == 0);
        assert(write(fd[1], records, sizeof records) == sizeof records);
        close(fd[1]);
        posix_spawn_file_actions_adddup2(&actions, fd[0], STDIN_FILENO);
    }
    int sp_rc = posix_spawn(&child, g_xlate_path, &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (mixed) close(fd[0]);
    assert(sp_rc == 0);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Read translated code and index
    FILE *ft = fopen(p_tr, "rb");
    assert(ft);
    fseek(ft, 0, SEEK_END); size_t tr_sz = (size_t)ftell(ft); fseek(ft, 0, SEEK_SET);
    uint8_t *map = mmap(NULL, tr_sz + 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(map != MAP_FAILED);
    *(uint32_t *)map = guest_base; // meta_page at tr_base - 0x4000!
    uint8_t *tr_base = map + 0x4000;
    assert(fread(tr_base, 1, tr_sz, ft) == tr_sz);
    fclose(ft);
    assert(mprotect(tr_base, tr_sz, PROT_READ | PROT_EXEC) == 0);
    sys_icache_invalidate(tr_base, tr_sz);

    FILE *fi = fopen(p_idx, "rb");
    assert(fi);
    uint32_t hdr[4];
    assert(fread(hdr, 4, 4, fi) == 4);
    assert(hdr[0] == ARM32_TR_MAGIC);
    fseek(fi, 0, SEEK_END);
    size_t words = (ftell(fi) - 16) / 4;
    fseek(fi, 16, SEEK_SET);
    assert(words >= ninsns);
    uint32_t *tr_off = malloc(words * 4);
    assert(fread(tr_off, 4, words, fi) == words);
    fclose(fi);
    unlink(p_in); unlink(p_tr); unlink(p_idx);

    arm32_mod_desc_t desc = { guest_base, (uint32_t)(ninsns * 4), tr_base, tr_off, "test", (uint32_t)(ninsns * 4), (uint32_t)((words - ninsns) / 2) };
    g_arm32_mod_dir[guest_base >> 16] = &desc;

    ctx->svc_tramp = (void *)arm32_svc_trampoline;
    ctx->fallback_tramp = (void *)arm32_fallback_trampoline;
    ctx->cntpct_tramp = (void *)arm32_cntpct_trampoline;
    ctx->hle_tramp = (void *)arm32_hle_trampoline;
    ctx->mod_dir = g_arm32_mod_dir;
    ctx->guest_base = g_guest32_base;
    ctx->r[14] = ARM32_RETURN_SENTINEL;

    arm32_enter(ctx, guest_base);

    g_arm32_mod_dir[guest_base >> 16] = NULL;
    munmap(map, tr_sz + 0x4000);
    free(tr_off);
}

static uint32_t ref_smmul_family(int32_t a, int32_t b, int32_t ra, int has_acc, int is_sub, int round) {
    __int128 acc = (__int128)ra * ((__int128)1 << 32);
    __int128 res = (__int128)a * (__int128)b;
    if (is_sub) res = acc - res;
    else if (has_acc) res = acc + res;
    if (round) res += ((__int128)1 << 31);
    return (uint32_t)((unsigned __int128)res >> 32);
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1][0]) g_xlate_path = argv[1];
    // Map a 4 GiB guest window (only commit 16 MiB around test area)
    g_guest32_base = mmap(NULL, 0x100000000ULL, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(g_guest32_base != MAP_FAILED);
    assert(mprotect(g_guest32_base + 0x00400000, 0x00100000, PROT_READ | PROT_WRITE) == 0);
    assert(mprotect(g_guest32_base + 0x10000000, 0x00100000, PROT_READ | PROT_WRITE) == 0);
    // Test 1: ALU, shifts, carry-out, conditional exec, MUL/SMULL/UDIV, bitfields, LDR literal pool, LDM/STM, BL/BX
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u; // guest SP
        ctx.tls32 = 0x0A001200u;
        const uint32_t prog[] = {
            0xE3010234u, // movw r0, #0x1234
            0xE34A0BCDu, // movt r0, #0xABCD -> r0 = 0xABCD1234
            0xE59F1048u, // ldr  r1, [pc, #0x48] -> loads literal at offset 0x08 + 8 + 0x48 = 0x58 (index 22)
            0xE0802001u, // add  r2, r0, r1
            0xE2903001u, // adds r3, r0, #1
            0xE3500000u, // cmp  r0, #0 (negative! N=1, Z=0)
            0x43A0402Au, // movmi r4, #42 (executed)
            0x53A04063u, // movpl r4, #99 (skipped!)
            0xE92D4010u, // push {r4, lr}
            0xEB000006u, // bl   +0x18 (offset 0x24 + 8 + 0x18 = 0x44 -> index 17)
            0xE8BD4010u, // pop  {r4, lr}
            // Test LSR #1 with carry out: r5 = 3; movs r6, r5, lsr #1 -> r6=1, C=1; adc r7, r6, #10 -> 12
            0xE3A05003u, // mov  r5, #3
            0xE1B060A5u, // movs r6, r5, lsr #1
            0xE2A6700Au, // adc  r7, r6, #10
            // Test MRC TPIDRURO -> r8, SVC #0x29 (clobbers r0, sets r1=0x129), restore r0 from r2
            0xEE1D8F70u, // mrc  p15, 0, r8, c13, c0, 3
            0xEF000029u, // svc  #0x29
            0xE12FFF1Eu, // bx   lr
            // Subfunction at index 17 (offset 0x44): r9 = 7 * 6, r10 = r9 / 5 (udiv), bx lr
            0xE3A09007u, // mov  r9, #7
            0xE3A0A006u, // mov  r10, #6
            0xE0090A99u, // mul  r9, r9, r10  (r9 = 42)
            0xE3A0B005u, // mov  r11, #5
            0xE73AFB19u, // udiv r10, r9, r11 (r10 = 8)
            0xE12FFF1Eu, // bx   lr
            // Literal pool at index 23? Wait: index 17..22 is 6 insns (0x44..0x58). Put literal at index 22!
        };
        uint32_t prog2[24];
        memcpy(prog2, prog, sizeof prog);
        // Fix ldr pc offset: ldr is at index 2 (off 8), pc+8 = 16; literal at index 23 (off 92) -> imm = 76 = 0x4C
        prog2[2] = 0xE59F104Cu;
        prog2[23] = 0x11223344u;
        run_arm32_prog(prog2, 24, &ctx, 0x00400000u);
        assert(ctx.r[2] == (0xABCD1234u + 0x11223344u));
        assert(ctx.r[3] == 0xABCD1235u);
        assert(ctx.r[4] == 42u);
        assert(ctx.r[6] == 1u);
        assert(ctx.r[7] == 12u);
        assert(ctx.r[8] == 0x0A001200u);
        assert(ctx.r[9] == 42u);
        assert(ctx.r[10] == 8u);
        assert(g_last_svc == 0x29u);
        assert(ctx.r[1] == 0x129u);
        assert(ctx.r[13] == 0x10080000u);
        printf("PASS test 1 (ALU, shifts+carry, cond, literal pool, push/pop, bl/bx, mul/udiv, mrc, svc)\n");
    }

    // Test 2: VFP scalar (f32 + f64, s0..s3 aliasing d0..d1, vcmp + vmrs, vcvt, vsel) & NEON (vadd.f32, vdup, vtbl)
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        float f_a = 3.5f, f_b = 2.25f;
        memcpy(&ctx.r[0], &f_a, 4);
        memcpy(&ctx.r[1], &f_b, 4);
        const uint32_t prog[] = {
            0xEE000A10u, // vmov s0, r0 (3.5)
            0xEE001A90u, // vmov s1, r1 (2.25)
            0xEE301A20u, // vadd.f32 s2, s0, s1 (5.75) -> should NOT clobber s0 or s1!
            0xEE601A20u, // vmul.f32 s3, s0, s1 (7.875) -> s0..s3 all in q0!
            0xEEB41AE0u, // vcmpe.f32 s2, s1 (5.75 > 2.25 -> GT)
            0xEEF1FA10u, // vmrs APSR_nzcv, FPSCR
            0xC3A04001u, // movgt r4, #1
            0xEEBD2AC1u, // vcvt.s32.f32 s4, s2 (5)
            0xEE100A10u, // vmov r0, s0 (verify s0 intact!)
            0xEE101A90u, // vmov r1, s1 (verify s1 intact!)
            0xEE112A10u, // vmov r2, s2
            0xEE113A90u, // vmov r3, s3
            0xEE125A10u, // vmov r5, s4
            // HLE call test: r0=7, r1=5 -> call HLE slot 1 (0x08000004) -> returns 57
            0xE3A06007u, // mov r6, #7
            0xE3A07005u, // mov r7, #5
            0xE1A00006u, // mov r0, r6
            0xE1A01007u, // mov r1, r7
            0xE300C004u, // movw r12, #4
            0xE340C800u, // movt r12, #0x0800 -> r12 = 0x08000004 (HLE slot 1)
            0xE92D4000u, // push {lr}
            0xE12FFF3Cu, // blx r12
            0xE8BD8000u, // pop {pc}
        };
        run_arm32_prog(prog, sizeof(prog)/4, &ctx, 0x00400000u);
        float out0, out1, out2, out3;
        memcpy(&out0, &ctx.v[0], 4);
        memcpy(&out1, &ctx.v[4], 4);
        memcpy(&out2, &ctx.v[8], 4);
        memcpy(&out3, &ctx.v[12], 4);
        assert(out0 == 3.5f && out1 == 2.25f && out2 == 5.75f && out3 == 7.875f);
        assert(ctx.r[4] == 1u);
        assert(ctx.r[5] == 5u);
        assert(g_last_hle == 1u);
        assert(ctx.r[0] == 57u);
        printf("PASS test 2 (VFP s0..s3 lane coherence, vadd/vmul/vcmp/vmrs/vcvt, HLE trampoline, pop {pc})\n");
    }

    // Test 3: Nested guest -> HLE -> guest callback -> return -> return!
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        const uint32_t prog[] = {
            0xE3000018u, // movw r0, #0x0018
            0xE3400040u, // movt r0, #0x0040 -> callback = 0x00400018 (index 6)
            0xE3A01021u, // mov  r1, #33
            0xE300C008u, // movw r12, #8
            0xE340C800u, // movt r12, #0x0800 -> HLE slot 2
            0xE12FFF1Cu, // bx   r12 (tail call HLE slot 2!)
            // Callback at index 6 (0x00400018): return r0 * 3
            0xE0800080u, // add r0, r0, r0, lsl #1
            0xE12FFF1Eu, // bx lr
        };
        run_arm32_prog(prog, sizeof(prog)/4, &ctx, 0x00400000u);
        assert(ctx.r[0] == 99u);
        printf("PASS test 3 (nested guest -> HLE -> guest callback -> return)\n");
    }

    // Test 4: Exclusives (ldrex/strex) + CNTPCT (mrrc p15, 1)
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        *(uint32_t *)(g_guest32_base + 0x10000100u) = 100u;
        const uint32_t prog[] = {
            0xE3000100u, // movw r0, #0x0100
            0xE3410000u, // movt r0, #0x1000 -> r0 = 0x10000100
            0xE1901F9Fu, // ldrex r1, [r0]
            0xE2811005u, // add r1, r1, #5
            0xE1802F91u, // strex r2, r1, [r0]
            0xE3520000u, // cmp r2, #0 (retry: STREX may fail spuriously after an interrupt, as ARM permits)
            0x1AFFFFFAu, // bne back to ldrex
            0xEC543F1Eu, // mrrc p15, 1, r3, r4, c14 (CNTVCT)
            0xE12FFF1Eu, // bx lr
        };
        run_arm32_prog(prog, sizeof(prog)/4, &ctx, 0x00400000u);
        assert(ctx.r[2] == 0u);
        assert(*(uint32_t *)(g_guest32_base + 0x10000100u) == 105u);
        assert(ctx.r[3] == 0x9ABCDEF0u && ctx.r[4] == 0x12345678u);
        printf("PASS test 4 (ldrex/strex + mrrc cntvct)\n");
    }

    // Test 5: CRC32/CRC32C, VDUP.32/8 (Q vs B bits), 64-bit NEON D-reg ops (Q=0 -> 2D scratch), VMRS Rt, FPSCR
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        uint64_t init_d0 = 0x0000000012345678ULL;
        uint64_t init_d1 = 0xDEADBEEFCAFEBABEULL; // must remain untouched by Q=0 ops on d0!
        uint64_t init_d2 = 0x0000000100000001ULL;
        memcpy(&ctx.v[0], &init_d0, 8);
        memcpy(&ctx.v[8], &init_d1, 8);
        memcpy(&ctx.v[16], &init_d2, 8);
        const uint32_t prog[] = {
            0xE3A00000u, // mov r0, #0
            0xE3A01041u, // mov r1, #0x41 ('A')
            0xE1000041u, // crc32b  r0, r0, r1
            0xE3A02000u, // mov r2, #0
            0xE1022241u, // crc32cb r2, r2, r1
            // VDUP.32 q4 (d8,d9), r3 (0x12345678): EE A8 3B 10 (Q=1 bit21=1, B=0 bit22=0, E=0 bit5=0, Vd=8)
            0xE3053678u, // movw r3, #0x5678
            0xE3413234u, // movt r3, #0x1234 -> r3 = 0x12345678
            0xEEA83B10u, // vdup.32 q4, r3
            // VDUP.8 d6, r1 (0x41): EE C6 1B 10 (B=1 bit22=1, Q=0 bit21=0, Vd=6)
            0xEEC61B10u, // vdup.8 d6, r1
            // 64-bit NEON D-reg (Q=0): vshl.i64 d0, d0, #32; vshr.u64 d0, d0, #16; vadd.i64 d0, d0, d2
            0xF2A00590u, // vshl.i64 d0, d0, #32  -> 0x1234567800000000
            0xF3B00090u, // vshr.u64 d0, d0, #16  -> 0x0000123456780000
            0xF2300802u, // vadd.i64 d0, d0, d2   -> 0x0000123556780001
            // VMRS r4, FPSCR -> EE F1 4A 10
            0xEEF14A10u, // vmrs r4, fpscr
            0xE12FFF1Eu, // bx lr
        };
        run_arm32_prog(prog, sizeof(prog)/4, &ctx, 0x00400000u);
        uint32_t want_crc = __builtin_arm_crc32b(0u, 0x41u);
        uint32_t want_crcc = __builtin_arm_crc32cb(0u, 0x41u);
        assert(ctx.r[0] == want_crc);
        assert(ctx.r[2] == want_crcc);
        uint32_t q4[4];
        memcpy(q4, &ctx.v[4 * 16], 16);
        assert(q4[0] == 0x12345678u && q4[1] == 0x12345678u && q4[2] == 0x12345678u && q4[3] == 0x12345678u);
        uint64_t d6;
        memcpy(&d6, &ctx.v[3 * 16], 8);
        assert(d6 == 0x4141414141414141ULL);
        uint64_t out_d0, out_d1;
        memcpy(&out_d0, &ctx.v[0], 8);
        memcpy(&out_d1, &ctx.v[8], 8);
        assert(out_d0 == 0x0000123556780001ULL);
        assert(out_d1 == init_d1);
        printf("PASS test 5 (crc32b/cb, vdup.32/8 Q/B bits, 64-bit NEON D-reg ops, vmrs fpscr)\n");
    }

    // Test 6: VREV64.32 and VTRN.32 (a19_18=size, b17_16=op1)
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        uint32_t q9_in[4] = { 1, 2, 3, 4 };
        uint32_t q0_in[4] = { 10, 20, 30, 40 };
        memcpy(&ctx.v[9 * 16], q9_in, 16);
        memcpy(&ctx.v[0 * 16], q0_in, 16);
        const uint32_t prog[] = {
            0xF3F82062u, // vrev64.32 q9, q9 -> {2, 1, 4, 3}
            0xF3FA20C0u, // vtrn.32 q9, q0   -> q9={2, 10, 4, 30}, q0={1, 20, 3, 40}
            0xE12FFF1Eu, // bx lr
        };
        run_arm32_prog(prog, sizeof(prog)/4, &ctx, 0x00400000u);
        uint32_t q9_out[4], q0_out[4];
        memcpy(q9_out, &ctx.v[9 * 16], 16);
        memcpy(q0_out, &ctx.v[0 * 16], 16);
        assert(q9_out[0] == 2 && q9_out[1] == 10 && q9_out[2] == 4 && q9_out[3] == 30);
        assert(q0_out[0] == 1 && q0_out[1] == 20 && q0_out[2] == 3 && q0_out[3] == 40);
        printf("PASS test 6 (vrev64.32 + vtrn.32)\n");
    }

    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        ctx.r[0] = 0x10001000u;
        ctx.r[3] = ctx.r[0];
        int16_t input[] = { -32768, 32767, 17, -9 };
        memcpy(g_guest32_base + ctx.r[0], input, sizeof input);
        int16_t lanes[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        memcpy(ctx.v + 14 * 16, lanes, sizeof lanes);
        float samples[] = { 1.0f + 0x1p-13f, -2, 0.5f, -0.25f };
        float scale[] = { 1.0f - 0x1p-13f, 0, 0, 0 };
        float acc[] = { -1, 0, 0, 0 };
        memcpy(ctx.v + 8 * 16, samples, 16);
        memcpy(ctx.v + 9 * 16, scale, 16);
        memcpy(ctx.v + 10 * 16, acc, 16);
        const uint32_t prog[] = {
            0xF2424CF0u, // vfma.f32 q10, q9, q8
            0xF2F10F70u, // vcvt.s32.f32 q8, q8, #15
            0xF3F602A0u, // vqmovn.s32 d16, q8
            0xF4E0C58Du, // vld2.16 {d28[2], d29[2]}, [r0]!
            0xF2DDC2ACu, // vsubl.s16 q14, d29, d28
            0xF4A3070Fu, // vld4.16 {d0[0], d1[0], d2[0], d3[0]}, [r3]
            0xE12FFF1Eu,
        };
        run_arm32_prog(prog, sizeof(prog)/4, &ctx, 0x00400000u);
        memcpy(acc, ctx.v + 10 * 16, 16);
        assert(acc[0] == -0x1p-26f); // separate multiply and add would give zero
        int16_t pcm[] = { 32767, -32768, 16384, -8192 };
        int32_t delta[] = { 4, 4, 65535, 4 };
        assert(!memcmp(ctx.v + 8 * 16, pcm, sizeof pcm));
        assert(!memcmp(ctx.v + 14 * 16, delta, sizeof delta));
        assert(ctx.r[0] == 0x10001004u);
        for (int i = 0; i < 4; i++) assert(!memcmp(ctx.v + 8 * i, &input[i], 2));
        printf("PASS test 7 (fused multiply-add, fixed-point conversion, saturation, lane load and widening)\n");
    }
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        ctx.r[6] = 0x1234abcd;
        float input[] = { -1.25f, 0.5f, 3.75f, 5.0f };
        memcpy(ctx.v + 8 * 16, input, 16);
        const uint32_t prog[] = {
            0xf3602fa1, // vpmin.f32 d18, d16, d17
            0xf26248b2, // vtst.32 d20, d18, d18
            0xf3fa86e0, // vrintm.f32 q12, q8
            0xee076bb0, // vmov.16 d23[0], r6
            0xe12fff1e,
        };
        g_last_fb_word = 0;
        run_arm32_prog(prog, sizeof prog / 4, &ctx, 0x00400000u);
        float rounded[4], mins[2];
        memcpy(rounded, ctx.v + 12 * 16, sizeof rounded);
        memcpy(mins, ctx.v + 18 * 8, sizeof mins);
        uint32_t mask[] = {UINT32_MAX, UINT32_MAX};
        assert(!g_last_fb_word);
        assert(rounded[0] == -2 && rounded[1] == 0 && rounded[2] == 3 && rounded[3] == 5);
        assert(mins[0] == -1.25f && mins[1] == 3.75f);
        assert(!memcmp(ctx.v + 20 * 8, mask, sizeof mask));
        assert(ctx.v[23 * 8] == 0xcd && ctx.v[23 * 8 + 1] == 0xab && ctx.v[23 * 8 + 2] == 0);
    }
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        int32_t samples[] = { -1, 32768, -65536, INT32_MIN, 1, INT32_MAX, 4, 0 };
        int32_t sums[] = { 0, INT32_MIN, 2, -65536 };
        uint64_t pair[] = { 7, UINT64_C(0x80000000ffffffff) };
        memcpy(ctx.v + 14 * 16, samples, sizeof samples);
        memcpy(ctx.v, pair, sizeof pair);
        const uint32_t prog[] = {
            0xf2f1e17c, // vsra.s32 q15, q14, #15
            0xf2800191, // vsra.s64 d0, d1, #64
            0xf3b01111, // vsra.u32 d1, d1, #16
            0xe12fff1e,
        };
        g_last_fb_word = 0;
        run_arm32_prog(prog, sizeof prog / 4, &ctx, 0x00400000u);
        assert(!g_last_fb_word);
        assert(!memcmp(ctx.v + 15 * 16, sums, sizeof sums));
        memcpy(pair, ctx.v, sizeof pair);
        assert(pair[0] == 6 && pair[1] == UINT64_C(0x800080000000fffe));
    }
    {
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        ctx.r[2] = ctx.r[3] = 0x10001000u;
        ctx.r[1] = 0x10000800u;
        ctx.r[5] = 0xff018002u;
        ctx.r[0] = 0xff0201ffu;
        uint32_t rows[] = { 1, 2, 3, 4, 5, 6 };
        uint32_t columns[] = { 1, 4, 2, 5, 3, 6 };
        for (int i = 0; i < 3; i++) memcpy(ctx.v + (8 + i) * 16, columns + 2 * i, 8);
        {
            const uint32_t prog[] = {
                0xe6750f90, // uhadd8 r0, r5, r0
                0xf442058d, // vst3.32 {d16, d18, d20}, [r2]!
                0xf423048f, // vld3.32 {d0, d1, d2}, [r3]
                0xe12fff1e,
            };
            g_last_fb_word = 0;
            run_arm32_prog(prog, sizeof prog / 4, &ctx, 0x00400000u);
            assert(!g_last_fb_word && ctx.r[0] == 0xff014080u);
            assert(ctx.r[2] == 0x10001018u && ctx.r[3] == 0x10001000u);
            assert(!memcmp(g_guest32_base + ctx.r[3], rows, sizeof rows));
            assert(!memcmp(ctx.v, columns, sizeof columns));
        }
        // One 32-bit lane from each of four registers, `[r1]!` (Galaxy main+0x523554 uses this with d16..d19). ctx.v holds
        // d0..d15 only, so the fixture drives the form with d0..d3, whose lanes are 0 and 1 of q0/q1.
        // The writeback is the element size times the register count, not rm.
        // ctx.v is q0..q15, so d0/d1 are the two halves of q0 and d2/d3 those of q1: lane 0 of d0..d3 is q0[0], q0[2],
        // q1[0], q1[2], and lane 1 is q0[1], q0[3], q1[1], q1[3].
        const uint32_t lane_vals[] = { 0x1111u, 0x2222u, 0x3333u, 0x4444u };
        const uint32_t lane1_vals[] = { 0xAAAAu, 0xBBBBu, 0xCCCCu, 0xDDDDu };
        {
            const uint32_t q0[] = { lane_vals[0], lane1_vals[0], lane_vals[1], lane1_vals[1] };
            const uint32_t q1[] = { lane_vals[2], lane1_vals[2], lane_vals[3], lane1_vals[3] };
            memcpy(ctx.v + 0, q0, sizeof q0);
            memcpy(ctx.v + 16, q1, sizeof q1);
        }
        {
            static const uint32_t vst4[] = { 0xf4810b0d, 0xe12fff1e }; // vst4.32 {d0[0], d1[0], d2[0], d3[0]}, [r1]!
            ctx.r[1] = 0x10000800u;
            run_arm32_prog(vst4, 2, &ctx, 0x00400000u);
            assert(!g_last_fb_word);
            assert(ctx.r[1] == 0x10000800u + 4u * 4u); // four 32-bit elements, in order
            assert(!memcmp(g_guest32_base + 0x10000800u, lane_vals, sizeof lane_vals));
            // Lane 1 of the same registers: bit 7 selects the lane (bit 4 is only an alignment hint, so 0xf4810b1d would be
            // lane 0 with an alignment qualifier and would pass on the lane-0 values left in memory).
            static const uint32_t vst4_l1[] = { 0xf4810b8d, 0xe12fff1e }; // vst4.32 {d0[1], d1[1], d2[1], d3[1]}, [r1]!
            ctx.r[1] = 0x10000900u;
            run_arm32_prog(vst4_l1, 2, &ctx, 0x00400000u);
            assert(!g_last_fb_word);
            assert(ctx.r[1] == 0x10000900u + 4u * 4u);
            const uint32_t lane1[] = { 0xAAAAu, 0xBBBBu, 0xCCCCu, 0xDDDDu };
            assert(!memcmp(g_guest32_base + 0x10000900u, lane1, sizeof lane1));
            // Bit 6 is a register stride of two: {d0, d2, d4, d6} instead of four consecutive registers.
            static const uint32_t vst4_stride[] = { 0xf4810b4d, 0xe12fff1e }; // vst4.32 {d0[0], d2[0], d4[0], d6[0]}, [r1]!
            // Distinct value per source register, so a wrong stride cannot pass: d0=q0.lo, d2=q1.lo, d4=q2.lo, d6=q3.lo.
            const uint32_t stride_out[] = { 0x5100u, 0x5200u, 0x5300u, 0x5400u };
            for (int i = 0; i < 4; i++) memcpy(ctx.v + i * 16, &stride_out[i], 4);
            ctx.r[1] = 0x10000A00u;
            run_arm32_prog(vst4_stride, 2, &ctx, 0x00400000u);
            assert(!g_last_fb_word);
            assert(ctx.r[1] == 0x10000A00u + 4u * 4u);
            assert(!memcmp(g_guest32_base + 0x10000A00u, stride_out, sizeof stride_out));
            g_last_fb_word = 0;
        }
        // VADDL / VSUBL (Galaxy main+0x5238bc): a widening add/sub of two byte vectors into halfwords. ctx.v is q based,
        // so d0 is q0[0..7], d2 is q1[0..7], and the result occupies the whole q0.
        {
            arm32_ctx_t w = {0};
            w.r[13] = 0x10080000u;
            const uint8_t dn[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
            const uint8_t dm[8] = { 16, 32, 48, 64, 80, 96, 112, 128 };
            memcpy(w.v + 0, dn, sizeof dn);    // d0 = low half of q0
            memcpy(w.v + 16, dm, sizeof dm);   // d2 = low half of q1
            g_last_fb_word = 0;
            {
                static const uint32_t p[] = { 0xf3800002, 0xe12fff1e }; // vaddl.u8 q0, d0, d2
                run_arm32_prog(p, 2, &w, 0x00400000u);
            }
            assert(!g_last_fb_word);
            const uint16_t *r = (const uint16_t *)w.v;
            for (int i = 0; i < 8; i++) assert(r[i] == (uint16_t)(dn[i] + dm[i]));
            // VSUBL.U8, then the signed spelling: 1 - 16 is negative and must wrap in 16 bits.
            memcpy(w.v + 0, dn, sizeof dn);
            memcpy(w.v + 16, dm, sizeof dm);
            g_last_fb_word = 0;
            {
                static const uint32_t p[] = { 0xf3800202, 0xe12fff1e }; // vsubl.u8 q0, d0, d2
                run_arm32_prog(p, 2, &w, 0x00400000u);
            }
            assert(!g_last_fb_word);
            for (int i = 0; i < 8; i++) assert(r[i] == (uint16_t)(dn[i] - dm[i]));
            // The rest of the long family (Galaxy main+0x5238c4 is vabdl): VABDL, and VADDW/VSUBW whose first source is wide.
            const uint8_t a8[8] = { 10, 20, 30, 40, 50, 60, 70, 80 };
            const uint8_t b8[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
            struct { uint32_t insn; int sub; int wide_first; } lat[] = {
                { 0xf3800702, 0, 0 }, // vabdl.u8 q0, d0, d2 -> |a-b|
                { 0xf3800302, 1, 1 }, // vsubw.u8 q0, q0, d2 -> q0 - widen(d2)
                { 0xf3800102, 0, 1 }, // vaddw.u8 q0, q0, d2 -> q0 + widen(d2)
            };
            for (size_t t = 0; t < sizeof lat / sizeof lat[0]; t++) {
                memset(w.v, 0, sizeof w.v);
                uint16_t wide[8] = { 100, 110, 120, 130, 140, 150, 160, 170 }; // q0 as halfwords for the *W forms
                if (lat[t].wide_first) memcpy(w.v, wide, sizeof wide);
                else { memcpy(w.v + 0, a8, sizeof a8); memcpy(w.v + 16, b8, sizeof b8); }
                if (lat[t].wide_first) memcpy(w.v + 16, b8, sizeof b8);
                g_last_fb_word = 0;
                { const uint32_t p[] = { lat[t].insn, 0xe12fff1e }; run_arm32_prog(p, 2, &w, 0x00400000u); }
                assert(!g_last_fb_word);
                const uint16_t *o = (const uint16_t *)w.v;
                for (int i = 0; i < 8; i++) {
                    uint16_t want;
                    if (lat[t].wide_first) want = (uint16_t)(wide[i] + (lat[t].sub ? -(int)b8[i] : (int)b8[i]));
                    else want = (uint16_t)(a8[i] > b8[i] ? a8[i] - b8[i] : b8[i] - a8[i]);
                    assert(o[i] == want);
                }
            }
        }
        // VABD / VABA (same-length |Vn - Vm|; Galaxy main+0x5238cc is vabd.u16). ctx.v is q based: d0/d2 are q0.lo/q1.lo.
        {
            arm32_ctx_t a = {0};
            a.r[13] = 0x10080000u;
            const uint8_t vn8[8] = { 10, 3, 200, 1, 0, 255, 7, 9 };
            const uint8_t vm8[8] = { 4, 30, 5, 1, 200, 10, 7, 100 };
            memcpy(a.v + 0, vn8, sizeof vn8);
            memcpy(a.v + 16, vm8, sizeof vm8);
            g_last_fb_word = 0;
            { const uint32_t p[] = { 0xf3000702, 0xe12fff1e }; run_arm32_prog(p, 2, &a, 0x00400000u); } // vabd.u8 d0, d0, d2
            assert(!g_last_fb_word);
            for (int i = 0; i < 8; i++) assert(a.v[i] == (uint8_t)(vn8[i] > vm8[i] ? vn8[i] - vm8[i] : vm8[i] - vn8[i]));
            // VHADD / VRHADD / VHSUB (Galaxy main+0x523684 is vhadd): halving add/sub, d0 and d2 are q0.lo and q1.lo.
            struct { uint32_t insn; int mode; } hal[] = { { 0xf3000002, 0 }, { 0xf3000102, 1 }, { 0xf3000202, 2 } };
            for (size_t t = 0; t < sizeof hal / sizeof hal[0]; t++) {
                memset(a.v, 0, sizeof a.v);
                memcpy(a.v + 0, vn8, sizeof vn8);
                memcpy(a.v + 16, vm8, sizeof vm8);
                g_last_fb_word = 0;
                { const uint32_t p[] = { hal[t].insn, 0xe12fff1e }; run_arm32_prog(p, 2, &a, 0x00400000u); }
                assert(!g_last_fb_word);
                for (int i = 0; i < 8; i++) {
                    int v = hal[t].mode == 2 ? (vn8[i] - vm8[i]) : (vn8[i] + vm8[i]);
                    uint8_t want = (uint8_t)((hal[t].mode == 1 ? v + 1 : v) >> 1); // rounding adds 1 before the shift
                    assert(a.v[i] == want);
                }
            }
            // VABAL and the signed spellings of the long family: VABAL accumulates into an existing wide destination, and a
            // signed form sign-extends its narrow source, so a wrong U bit or a zero-extend would both show here.
            {
                struct { uint32_t insn; const char *name; } cases[] = {
                    { 0xf3840502u, "vabal.u8" }, { 0xf2840502u, "vabal.s8" },
                    { 0xf2840002u, "vaddl.s8" }, { 0xf2840202u, "vsubl.s8" }, { 0xf2840702u, "vabdl.s8" },
                };
                // lanes -1 and -2 (%256 = 255, 254) exercise sign extension; d2 lanes are 1 and 2.
                const uint8_t sn[8] = { 255, 254, 3, 4, 5, 6, 7, 8 };
                const uint8_t sm[8] = { 1, 2, 1, 2, 1, 2, 1, 2 };
                const uint16_t acc[8] = { 100, 200, 300, 400, 500, 600, 700, 800 };
                for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
                    arm32_ctx_t x = {0};
                    x.r[13] = 0x10080000u;
                    // q0 is the wide destination (accumulator for vabal, result for the others); the narrow sources are
                    // d4 (low half of q2) and d2 (low half of q1), so the accumulator and the sources never alias.
                    memcpy(x.v + 0, acc, sizeof acc);
                    memcpy(x.v + 32, sn, sizeof sn);
                    memcpy(x.v + 16, sm, sizeof sm);
                    g_last_fb_word = 0;
                    { const uint32_t p[] = { cases[c].insn, 0xe12fff1e }; run_arm32_prog(p, 2, &x, 0x00400000u); }
                    assert(!g_last_fb_word);
                    const uint16_t *o = (const uint16_t *)x.v;
                    for (int i = 0; i < 4; i++) {
                        int a = (int8_t)sn[i], b = (int8_t)sm[i];
                        int want;
                        // unsigned vabal reads u8 sources; the signed ones sign-extend, so 255 is -1 there.
                        int ua = (cases[c].insn == 0xf3840502u) ? sn[i] : a;
                        int ub = (cases[c].insn == 0xf3840502u) ? sm[i] : b;
                        int diff = ua > ub ? ua - ub : ub - ua;
                        if (cases[c].insn == 0xf3840502u || cases[c].insn == 0xf2840502u) want = acc[i] + diff;  // vabal accumulates
                        else if (cases[c].insn == 0xf2840002u) want = (int16_t)(a + b);
                        else if (cases[c].insn == 0xf2840202u) want = (int16_t)(a - b);
                        else want = (int16_t)diff;                                                          // vabdl.s8
                        assert(o[i] == (uint16_t)want);
                    }
                }
            }
            // ARMv8-A AES (Galaxy main+0x5e4924: four AESE then four AESMC). Byte-exact against the ARM operation order:
            // AESE = SubBytes(ShiftRows(Qd xor Qm)); AESMC = MixColumns(its input); AESIMC = InvMixColumns(its input). Each
            // case puts the input in a register distinct from the destination, which starts zeroed, so a wrong source
            // register cannot pass. The vectors are the FIPS-197 state 00010203..0f and its one-round products.
            {
                static const uint8_t fips[16] = { 0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
                                                  0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f };
                // AESE(fips, zero key): SubBytes(ShiftRows(fips)).
                static const uint8_t want_aese[16] = { 0x63,0x6b,0x67,0x76,0xf2,0x01,0xab,0x7b,
                                                       0x30,0xd7,0x77,0xc5,0xfe,0x7c,0x6f,0x2b };
                // MixColumns(fips).
                static const uint8_t want_aesmc[16] = { 0x02,0x07,0x00,0x05,0x06,0x03,0x04,0x01,
                                                        0x0a,0x0f,0x08,0x0d,0x0e,0x0b,0x0c,0x09 };
                // InvMixColumns(fips).
                static const uint8_t want_aesimc[16] = { 0x0a,0x0f,0x08,0x0d,0x0e,0x0b,0x0c,0x09,
                                                         0x02,0x07,0x00,0x05,0x06,0x03,0x04,0x01 };
                struct { uint32_t insn; int qd, qm; const uint8_t *want; const char *name; } aes[] = {
                    { 0xf3f0a382u, 13, 1,  want_aesmc,  "aesmc q13, q1" },   // the game's main+0x5e4948: qd != qm
                    { 0xf3b0232au, 1, 13,  want_aese,   "aese  q1, q13" },   // the game's main+0x5e4924
                    { 0xf3b023aau, 1, 13,  want_aesmc,  "aesmc q1, q13" },
                    { 0xf3b023eau, 1, 13,  want_aesimc, "aesimc q1, q13" },
                    { 0xf3b0236au, 1, 13,  NULL,        "aesd  q1, q13" },   // AESD: translation and operand selection only
                };
                for (size_t t = 0; t < sizeof aes / sizeof aes[0]; t++) {
                    arm32_ctx_t x = {0};
                    x.r[13] = 0x10080000u;
                    // AESE/AESD read both operands (state in Qd, round key in Qm, here a zero key); AESMC/AESIMC read only
                    // Qm. The unused register stays zero, so a case that reads the wrong one produces the wrong bytes.
                    memset(x.v, 0, sizeof x.v);
                    if (aes[t].insn == 0xf3b0232au || aes[t].insn == 0xf3b0236au) memcpy(x.v + 16 * aes[t].qd, fips, 16);
                    else memcpy(x.v + 16 * aes[t].qm, fips, 16);
                    g_last_fb_word = 0;
                    { const uint32_t p[] = { aes[t].insn, 0xe12fff1e }; run_arm32_prog(p, 2, &x, 0x00400000u); }
                    assert(!g_last_fb_word);
                    if (aes[t].want) {
                        assert(!memcmp(x.v + 16 * aes[t].qd, aes[t].want, 16));
                    } else {
                        assert(memcmp(x.v + 16 * aes[t].qd, fips, 16) != 0);   // it wrote the destination
                    }
                    // The source is untouched, so a destination/source mix-up fails above rather than passing.
                    if (aes[t].insn == 0xf3b0232au || aes[t].insn == 0xf3b0236au) {
                        static const uint8_t zero[16] = { 0 };
                        assert(!memcmp(x.v + 16 * aes[t].qm, zero, 16));
                    } else {
                        assert(!memcmp(x.v + 16 * aes[t].qm, fips, 16));
                    }
                }
            }
            // VABA adds the difference to the existing destination.
            const uint8_t acc8[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
            memcpy(a.v + 0, acc8, sizeof acc8);
            memcpy(a.v + 16, vm8, sizeof vm8);
            memcpy(a.v + 0, acc8, sizeof acc8);
            g_last_fb_word = 0;
            { const uint32_t p[] = { 0xf3000712, 0xe12fff1e }; run_arm32_prog(p, 2, &a, 0x00400000u); } // vaba.u8 d0, d0, d2
            assert(!g_last_fb_word);
            for (int i = 0; i < 8; i++) {
                uint8_t diff = (uint8_t)(acc8[i] > vm8[i] ? acc8[i] - vm8[i] : vm8[i] - acc8[i]);
                assert(a.v[i] == (uint8_t)(acc8[i] + diff));
            }
        }
    }
    // Test 8: SMMUL[R] / SMMLA[R] / SMMLS[R] signed arithmetic, rounding boundaries, overflow, aliasing, and reserved encodings
    {
        static const struct { int32_t a, b, ra; } cases[] = {
            { 0, 0, 0 },
            { 1, 0x7FFFFFFF, 0 },                     // low32 = 0x7FFFFFFF (just below rounding threshold)
            { 2, 0x40000000, 0 },                     // low32 = 0x80000000 (exact rounding threshold)
            { -2, 0x40000000, 0 },                    // negative exact rounding boundary (-0x80000000)
            { -1, 0x7FFFFFFF, 0 },                    // negative just above -0x80000000
            { -3, 0x2AAAAAAB, 0 },                    // -0x80000001 (just below negative rounding threshold)
            { -1, (int32_t)0x80000000u, 0 },          // -1 * INT32_MIN = +0x80000000
            { (int32_t)0x80000000u, (int32_t)0x80000000u, 0x7FFFFFFF },          // INT32_MIN^2 + INT32_MAX<<32 overflow
            { (int32_t)0x80000000u, (int32_t)0x80000000u, (int32_t)0xC0000000u }, // unsigned 64-bit wrap to 0
            { (int32_t)0x80000000u, (int32_t)0x80000000u, (int32_t)0x80000000u }, // SMMLS underflow below INT64_MIN
            { 2, 0x40000000, -1 },                    // rounding carry wraps -1 -> 0
            { 2, 0x40000000, 0x7FFFFFFF },            // rounding carry crosses INT32_MAX -> INT32_MIN
            { -123456789, 987654321, -555555555 },    // general negative/positive operands
            { -123456789, -987654321, 555555555 },    // negative * negative
        };
        const uint32_t prog[] = {
            0xE754F211u, // smmul  r4, r1, r2
            0xE755F231u, // smmulr r5, r1, r2
            0xE7563211u, // smmla  r6, r1, r2, r3
            0xE7573231u, // smmlar r7, r1, r2, r3
            0xE75832D1u, // smmls  r8, r1, r2, r3
            0xE75932F1u, // smmlsr r9, r1, r2, r3
            0xE7511231u, // smmlar r1, r1, r2, r1 (dst == a == ra aliasing)
            0xE12FFF1Eu, // bx lr
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            arm32_ctx_t ctx = {0};
            ctx.r[13] = 0x10080000u;
            ctx.r[1] = (uint32_t)cases[i].a;
            ctx.r[2] = (uint32_t)cases[i].b;
            ctx.r[3] = (uint32_t)cases[i].ra;
            ctx.nzcv = 0xA0000000u; // N=1, Z=0, C=1, V=0: verify flags stay untouched
            g_last_fb_word = 0;
            run_arm32_prog(prog, sizeof(prog) / 4, &ctx, 0x00400000u);
            assert(g_last_fb_word == 0);
            assert(ctx.r[4] == ref_smmul_family(cases[i].a, cases[i].b, 0, 0, 0, 0));
            assert(ctx.r[5] == ref_smmul_family(cases[i].a, cases[i].b, 0, 0, 0, 1));
            assert(ctx.r[6] == ref_smmul_family(cases[i].a, cases[i].b, cases[i].ra, 1, 0, 0));
            assert(ctx.r[7] == ref_smmul_family(cases[i].a, cases[i].b, cases[i].ra, 1, 0, 1));
            assert(ctx.r[8] == ref_smmul_family(cases[i].a, cases[i].b, cases[i].ra, 1, 1, 0));
            assert(ctx.r[9] == ref_smmul_family(cases[i].a, cases[i].b, cases[i].ra, 1, 1, 1));
            assert(ctx.r[1] == ref_smmul_family(cases[i].a, cases[i].b, cases[i].a, 1, 0, 1));
            assert(ctx.nzcv == 0xA0000000u);
        }
        // Reserved mop2 encodings (2, 3, 4, 5) and SMMLS[R] with Ra==15 must stay on fallback.
        static const uint32_t invalid[] = {
            0xE750F251u, 0xE750F271u, 0xE750F291u, 0xE750F2B1u,
            0xE750F2D1u, 0xE750F2F1u,
        };
        for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
            arm32_ctx_t ctx = {0};
            ctx.r[13] = 0x10080000u;
            const uint32_t fb_prog[] = { invalid[i], 0xE12FFF1Eu };
            g_last_fb_word = 0;
            run_arm32_prog(fb_prog, 2, &ctx, 0x00400000u);
            assert(g_last_fb_word == invalid[i]);
        }
        printf("PASS test 8 (smmul[r]/smmla[r]/smmls[r] arithmetic, rounding, overflow, aliasing, reserved fallbacks)\n");
    }
    {
        mixed = 1;
        arm32_ctx_t ctx = {0};
        ctx.r[13] = 0x10080000u;
        const uint32_t prog[] = {
            0xe1a0400e, 0xfa000001, 0xe12fff14, 0, // save LR, BLX +16, BX r4
            0x3001b510, 0xe802f000, 0xbd103004,    // Thumb: push, add 1, BLX +28, add 4, pop PC
            0xe2800002, 0xe12fff1e,                // ARM: add 2, BX LR
        };
        run_arm32_prog(prog, sizeof prog / 4, &ctx, 0x00400000u);
        assert(ctx.r[0] == 7 && ctx.r[13] == 0x10080000u);
        printf("PASS ARM to Thumb and back through an ARM call\n");
    }
    printf("ALL ARM32 TRANSLATOR HARDWARE TESTS PASSED!\n");
    return 0;
}
