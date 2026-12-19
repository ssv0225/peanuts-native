// AArch32 HIPC request/response test for dm/host/hle_sf.c:
// the A32 SDK (Super Mario 3D All-Stars program 3 sdk.bin, HipcMessageBufferAccessor) keeps the same word counts and
// header/special-header layout as A64, with 32-bit descriptor addresses: X is 8 bytes {size<<16|flags, addr32},
// A/B/W are 12 bytes {size, addr32, mode}, and the receive list is two words {addr32, size<<16}. The host must convert
// those descriptor addresses to guest-window host pointers and write the response special header with 32-bit handles.
#define DM_ARM32_IMPL
#include "../hle.h"
#undef HLE_FORCE
#define HLE_FORCE(mangled, why, ret, cname, ...) static ret cname(__VA_ARGS__)
#undef HLE_FORCE_BIG
#define HLE_FORCE_BIG HLE_FORCE
#include "../hle_sf.c"
#include <sys/mman.h>
#include <unistd.h>

int g_is_arm32 = 1;
uint8_t *g_guest32_base;

static int checks, fails;
#define CHECK(c, msg) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); } } while (0)
Result dm_audren_serve(sf_req *r) { (void)r; return 0; }
int dm_audren_served(void) { return 0; }
uint32_t hle_new_event(uint32_t *write_end) { if (write_end) *write_end = 0x2001; return 0x1001; }

static sf_req cap;
static uint32_t reply_copy, reply_move, reply_child;
static uint32_t reply_out[4];
static size_t reply_nout;
static int serve_calls;
static int raw_ok;
static uint32_t raw_first;

static Result test_serve(sf_req *q) {
    cap = *q;
    serve_calls++;
    raw_first = (q->nin >= 4 && q->in) ? *(const uint32_t *)q->in : 0;
    raw_ok = q->nin == 16 && q->in && raw_first == 0xcafebabeu && ((const uint32_t *)q->in)[3] == 0x22222222u;
    // Prove each converted pointer addresses the guest window page we mapped.
    if (g_is_arm32) {
        if (q->nx >= 1 && q->x[0].addr) *(volatile uint32_t *)(uintptr_t)q->x[0].addr = 0x58333258u;
        if (q->na >= 1 && q->a[0].addr) *(volatile uint32_t *)(uintptr_t)q->a[0].addr = 0x41333258u;
        if (q->nb >= 1 && q->b[0].addr) *(volatile uint32_t *)(uintptr_t)q->b[0].addr = 0x42333258u;
        if (q->nc >= 1 && q->c[0].addr) *(volatile uint32_t *)(uintptr_t)q->c[0].addr = 0x43333258u;
    }
    q->copy = reply_copy; q->move = reply_move; q->child = reply_child;
    q->nout = reply_nout;
    memcpy(q->out, reply_out, reply_nout);
    return RES_OK;
}

// Build a non-domain HIPC type-4 request with a special header (process ID + one copied + one moved handle), X/A/B/W
// descriptors and a one-entry receive list, all laid out as the A32 SDK accesses them.
static size_t build_a32_request(uint8_t *base, unsigned cmd, uint32_t x_addr, uint32_t a_addr, uint32_t b_addr, uint32_t c_addr) {
    uint32_t *w = (uint32_t *)base;
    memset(base, 0xcc, 0x100);
    uint32_t x_size = 0x123, a_size = 0x4567, b_size = 0x89ab, w_size = 0x40, c_size = 0x234;
    unsigned nx = 1, na = 1, nb = 1, nw = 1;
    w[0] = 4u | nx << 16 | na << 20 | nb << 24 | nw << 28;
    w[1] = 0;                    // filled after ndw/CMIF placement
    w[2] = 1u | (1u << 1) | (1u << 5);          // special: PID, 1 copy handle, 1 move handle
    w[3] = 0x55667788u; w[4] = 0x11223344u;     // 64-bit process ID (SetProcessId writes two words)
    w[5] = 0xbadc0de1u;                         // copied handle
    w[6] = 0x000d0042u;                         // moved handle
    unsigned q = 7;
    w[q++] = (x_size << 16) | 0xe3fu; w[q++] = x_addr;   // SetPointer: flags mask 0xe3f, then 32-bit address
    w[q++] = a_size; w[q++] = a_addr; w[q++] = 0x00ffffe3u; // SetSend: size, address, mode 3 + allowed bits 5..23
    w[q++] = b_size; w[q++] = b_addr; w[q++] = 0x00ffffe1u; // mode 1 + allowed bits 5..23
    w[q++] = w_size; w[q++] = 0x0e100000u; w[q++] = 2u;     // W descriptor (host skips it, advances 12 bytes)
    size_t data = q * 4;                         // 72: after special + descriptors
    size_t cm = (data + 15) & ~(size_t)15;       // 80: CMIF payload is 16-byte aligned
    memset(base + data, 0, cm - data);           // padding data words before the CMIF header
    uint32_t *c = (uint32_t *)(base + cm);
    c[0] = 0x49434653u; c[1] = 7; c[2] = cmd; c[3] = 0;
    c[4] = 0xcafebabeu; c[5] = 0x01020304u; c[6] = 0x11111111u; c[7] = 0x22222222u;
    size_t end = cm + 32;
    unsigned ndw = (unsigned)((end - data) / 4); // 10: 2 padding + 8 CMIF words
    w[1] = ndw | (2u << 10) | (1u << 31);        // receive list flag 2 = one entry, special header present
    uint32_t *rl = (uint32_t *)(base + data) + ndw; // after the data words
    rl[0] = c_addr; rl[1] = c_size << 16;        // SetReceiveList: 32-bit address, size in the upper 16 bits
    return cm;
}

// A64 descriptor regression: 39-bit guest address and 36-bit size split across the A64 high-bit fields are returned
// unchanged by sf_send_sync_request (the host's A64 path does not apply the A32 guest-window conversion).
static void build_a64_request(uint8_t *base, unsigned cmd, uint64_t x_addr, uint64_t x_size, uint64_t a_addr, uint64_t a_size) {
    uint32_t *w = (uint32_t *)base;
    memset(base, 0, 0x100);
    w[0] = 4u | 1u << 16 | 1u << 20;             // type 4, nx=1 na=1
    w[2] = (uint32_t)((x_size << 16) | ((x_addr >> 32 & 15) << 12) | ((x_addr >> 36 & 7) << 6)); // X word0 high fields
    w[3] = (uint32_t)x_addr;                     // X word1 low address
    w[4] = (uint32_t)a_size;                     // A word0 size low
    w[5] = (uint32_t)a_addr;                     // A word1 address low
    w[6] = (uint32_t)(((a_addr >> 32 & 15) << 28) | ((a_addr >> 36 & 7) << 2) | ((a_size >> 32 & 15) << 24));
    size_t data = 7 * 4;                         // 28
    size_t cm = (data + 15) & ~(size_t)15;       // 32 = +0x10
    uint32_t *c = (uint32_t *)(base + cm);
    c[0] = 0x49434653u; c[1] = 9; c[2] = cmd; c[3] = 0;
    w[1] = (uint32_t)((cm + 16 - data) / 4);     // words from data through SFCI header (incl. 1 padding word)
}

int main(void) {
    uint8_t *win = mmap(NULL, 0x100010000ULL, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(win != MAP_FAILED, "reserve 4 GiB guest window");
    if (win == MAP_FAILED) return 1;
    g_guest32_base = win;
    const uint32_t req32 = 0x0A000000u;
    const uint32_t x32 = 0x80001000u;   // bit 31 set: exercises unsigned 32-bit -> host window conversion
    const uint32_t a32 = 0x0C000000u;
    const uint32_t b32 = 0x0D000000u;
    const uint32_t c32 = 0x0E000000u;
    CHECK(mprotect(win + req32, 0x1000, PROT_READ | PROT_WRITE) == 0, "map A32 request page");
    CHECK(mprotect(win + x32, 0x1000, PROT_READ | PROT_WRITE) == 0, "map A32 X page");
    CHECK(mprotect(win + a32, 0x1000, PROT_READ | PROT_WRITE) == 0, "map A32 A page");
    CHECK(mprotect(win + b32, 0x1000, PROT_READ | PROT_WRITE) == 0, "map A32 B page");
    CHECK(mprotect(win + c32, 0x1000, PROT_READ | PROT_WRITE) == 0, "map A32 C page");
    uint8_t *req = arm32_ptr(req32);
    memset(win + x32, 0, 0x1000); memset(win + a32, 0, 0x1000); memset(win + b32, 0, 0x1000); memset(win + c32, 0, 0x1000);

    uint32_t h = sf_new_session("testsvc", test_serve);
    CHECK(h != 0, "create a served host session");

    // ---- A32 request with X/A/B/W descriptors, receive list, PID, copy and move handles; reply with copy + move ----
    reply_copy = 0x55667788u; reply_move = 0x000d0043u; reply_child = 0; reply_nout = 8;
    memcpy(reply_out, "RPLY1234", 8);
    size_t cm = build_a32_request(req, 0x1234, x32, a32, b32, c32);
    CHECK(cm == 0x50, "request CMIF header at 16-byte aligned +0x50 after descriptors");
    serve_calls = 0;
    Result rr = h_sf_Send(h, (uint32_t *)req, 0x100);
    CHECK(rr == RES_OK && serve_calls == 1, "A32 request answered once");
    CHECK(cap.nx == 1 && cap.na == 1 && cap.nb == 1 && cap.nc == 1, "X/A/B/C descriptor counts");
    CHECK(cap.x[0].addr == (uint64_t)(uintptr_t)arm32_ptr(x32) && cap.x[0].size == 0x123, "X descriptor addr/size converted");
    CHECK(cap.a[0].addr == (uint64_t)(uintptr_t)arm32_ptr(a32) && cap.a[0].size == 0x4567, "A descriptor addr/size converted");
    CHECK(cap.b[0].addr == (uint64_t)(uintptr_t)arm32_ptr(b32) && cap.b[0].size == 0x89ab, "B descriptor addr/size converted");
    CHECK(cap.c[0].addr == (uint64_t)(uintptr_t)arm32_ptr(c32) && cap.c[0].size == 0x234, "receive-list addr/size converted");
    CHECK(cap.ncopy_in == 1 && cap.copy_in[0] == 0xbadc0de1u, "special header: PID skipped, copy handle read, move handle skipped");
    CHECK(cap.cmd == 0x1234 && cap.obj == 0 && cap.domain == 0, "command decoded after PID/copy/move and descriptors");
    CHECK(raw_ok && cap.nin == 16, "raw arguments after aligned SFCI header");
    CHECK(*(volatile uint32_t *)arm32_ptr(x32) == 0x58333258u, "X buffer write lands in guest page");
    CHECK(*(volatile uint32_t *)arm32_ptr(a32) == 0x41333258u, "A buffer write lands in guest page");
    CHECK(*(volatile uint32_t *)arm32_ptr(b32) == 0x42333258u, "B buffer write lands in guest page");
    CHECK(*(volatile uint32_t *)arm32_ptr(c32) == 0x43333258u, "C buffer write lands in guest page");
    uint32_t *rsp = (uint32_t *)req;
    CHECK((rsp[0] & 0xffff) == 0 && ((rsp[0] >> 16) & 0xffff) == 0, "reply has no descriptors");
    CHECK((rsp[1] & 0x3ff) == (0x100 - 0x14) / 4, "reply data words account for special header + two handles");
    CHECK((rsp[1] >> 31) == 1 && (rsp[2] & 1) == 0, "reply special header: no PID");
    CHECK(((rsp[2] >> 1) & 15) == 1 && ((rsp[2] >> 5) & 15) == 1, "reply special header: one copy and one move handle");
    CHECK(rsp[3] == 0x55667788u && rsp[4] == 0x000d0043u, "reply copy and move handles are 32-bit words");
    CHECK(rsp[8] == 0x4f434653u && rsp[9] == 7 && rsp[10] == RES_OK && rsp[11] == 0, "SFCO at +0x20 after two handles");
    CHECK(memcmp((uint8_t *)req + 0x30, "RPLY1234", 8) == 0, "reply output data after SFCO at +0x30");
    CHECK(rsp[14] == 0 && rsp[15] == 0, "reply tail zeroed");

    // ---- A32 reply with only a move handle: SFCO stays at +0x10 ----
    reply_copy = 0; reply_move = 0x000d0099u; reply_nout = 4; reply_out[0] = 0xa1b2c3d4u;
    build_a32_request(req, 0x2345, x32, a32, b32, c32);
    CHECK(h_sf_Send(h, (uint32_t *)req, 0x100) == RES_OK, "A32 request with move-handle reply");
    CHECK((rsp[1] & 0x3ff) == (0x100 - 0x10) / 4 && (rsp[1] >> 31), "move-handle reply data-word count");
    CHECK(((rsp[2] >> 1) & 15) == 0 && ((rsp[2] >> 5) & 15) == 1, "move-handle reply special header counts");
    CHECK(rsp[3] == 0x000d0099u && rsp[4] == 0x4f434653u && rsp[6] == RES_OK, "move handle at +0xc, SFCO at +0x10");
    CHECK(rsp[8] == 0xa1b2c3d4u, "move-handle reply output data at +0x20");

    // ---- A32 reply with no handles: no special header, data words start at +8, SFCO at +0x10 ----
    reply_copy = 0; reply_move = 0; reply_nout = 8; memcpy(reply_out, "NOHANDLE", 8);
    build_a32_request(req, 0x3456, x32, a32, b32, c32);
    CHECK(h_sf_Send(h, (uint32_t *)req, 0x100) == RES_OK, "A32 request with no-handle reply");
    CHECK((rsp[1] & 0x3ff) == (0x100 - 8) / 4 && !(rsp[1] >> 31), "no-handle reply has 0x3e data words and no special header");
    CHECK(rsp[4] == 0x4f434653u && rsp[5] == 7 && rsp[6] == RES_OK && rsp[7] == 0, "no-handle SFCO at +0x10");
    CHECK(memcmp((uint8_t *)req + 0x20, "NOHANDLE", 8) == 0, "no-handle reply output data at +0x20");

    // ---- A64 regression: 39-bit address and 36-bit size are decoded without A32 window conversion ----
    g_is_arm32 = 0;
    g_guest32_base = NULL;
    uint32_t h64 = sf_new_session("testsvc64", test_serve);
    CHECK(h64 != 0, "create A64 test session");
    uint8_t m64[0x100];
    uint64_t xa = 0x52ull << 32 | 0x12345678ull;
    uint64_t xs = 0x2345ull;
    uint64_t aa = 0x13ull << 32 | 0x89abcdefull;
    uint64_t asz = 0x200000123ull;
    build_a64_request(m64, 0x3456, xa, xs, aa, asz);
    reply_copy = 0; reply_move = 0; reply_nout = 0;
    CHECK(sf_send_sync_request(h64, (uint32_t *)m64, sizeof m64) == RES_OK, "A64 request answered");
    CHECK(cap.nx == 1 && cap.na == 1 && cap.nb == 0 && cap.nc == 0, "A64 descriptor counts");
    CHECK(cap.x[0].addr == xa && cap.x[0].size == xs, "A64 X descriptor high address/size bits preserved");
    CHECK(cap.a[0].addr == aa && cap.a[0].size == asz, "A64 A descriptor high address/size bits preserved");
    CHECK(cap.cmd == 0x3456 && cap.nin == 0, "A64 command decoded");
    g_is_arm32 = 1;
    g_guest32_base = win;

    printf("t_sf_a32: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
