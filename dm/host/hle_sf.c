// Services whose client a game links into its own main (nn::sf::hipc), and sessions the SDK gets from another service (the Switch 2's camera, below): Animal Crossing: New Horizons 3.0.3 carries the clients of olsc:u (cloud save data backup settings,
// main+0x404bc6c) and npns (push notifications). The SDK's client code connects through sm (an abort in sm::Initialize under InitializeHipcServiceResolution, from main+0x5b8198) and talks
// HIPC through svcSendSyncRequest; the host has neither. It hands out sessions of its own instead and answers each request in the message buffer, for the services listed in sf_served:
// success, the output data zeroed, no objects or handles. For olsc that reads as "backup off for every user", so the game leaves the settings alone (main+0x2809c8c asks per user and
// switches backup off where it is on). Any other service name is refused with a red line, as sm refuses a service that is not registered.
// The SDK's own client functions are taken over where they reach the kernel (their calls inside sdk go through its PLT): the session manager's CreateNewSession runs natively on
// DuplicateSession, and ConvertToDomainImpl on QueryPointerBufferSize and ConvertSessionToDomain. DM_SF_TRACE=1 dumps every request.
// Message layout (Atmosphère / libnx): HIPC header {u16 type, counts of X / A / B / W descriptors; u32 data words, receive list, special header flag}, the special header and descriptors,
// then the data words, whose CMIF part starts 16-byte aligned to the buffer: in a domain session the domain header {u8 type, u8 objects, u16 size, u32 object, u32, u32 token} first,
// then {"SFCI", version, command, token} and the arguments. The response is the same with {u32 objects, 3 × u32} and {"SFCO", version, result, token}
#include "hle.h"
#include <pthread.h>

#define SF_H0 0xd0000u   // session handles: outside the kernel handle table (0x1000 + slot, 4096 slots, hle_thread.c)
#define SF_MAX 64
// A service's own answer to a command: its result, and a kernel handle to copy to the client in *copy (0: none). NULL: success, zeroed output (olsc:u)
typedef Result (*sf_answer)(unsigned cmd, uint32_t *copy);
static struct { char name[16]; int used, domain; uint64_t seen; sf_answer answer; sf_serve serve; unsigned next_obj; } g_sf[SF_MAX];   // PEANUTS: seen is a 64-bit set of the objects / commands logged; serve, next_obj: services that read their requests (hle.h sf_req)
static pthread_mutex_t g_sf_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *const sf_served[] = {"olsc:u", "caps:su", "caps:u", "caps:a", "caps:c", "caps:sc", "caps:ss", "bt", "btm:u"};   // PEANUTS(upstream-candidate): offline Bluetooth
// PEANUTS: services that read their requests and answer with data (hle.h sf_req), each only when its condition holds (the audio renderer service: an SDK with no renderer of its own)
Result dm_audren_serve(sf_req *r); int dm_audren_served(void);   // hle_audren_svc.c
static struct { const char *name; sf_serve serve; int (*when)(void); } const sf_serving[] = {{"audren:u", dm_audren_serve, dm_audren_served}};

static int sf_slot(uint32_t h) {
    unsigned i = h - SF_H0;
    return i < SF_MAX && g_sf[i].used ? (int)i : -1;
}
static uint32_t sf_new(const char *name, int domain, sf_answer answer) {
    pthread_mutex_lock(&g_sf_mu);
    unsigned i = 0; while (i < SF_MAX && g_sf[i].used) i++;
    if (i == SF_MAX) die("sf: more than %d host service sessions", SF_MAX);
    strlcpy(g_sf[i].name, name, sizeof g_sf[i].name); g_sf[i].used = 1; g_sf[i].domain = domain; g_sf[i].seen = 0; g_sf[i].answer = answer;
    g_sf[i].serve = NULL; g_sf[i].next_obj = 2;   // PEANUTS
    pthread_mutex_unlock(&g_sf_mu);
    return SF_H0 + i;
}
// PEANUTS begin: sessions of services that read their requests (hle.h)
uint32_t sf_new_session(const char *name, sf_serve serve) { uint32_t h = sf_new(name, 0, NULL); g_sf[h - SF_H0].serve = serve; return h; }
unsigned sf_new_object(int slot) { pthread_mutex_lock(&g_sf_mu); unsigned o = g_sf[slot].next_obj++; pthread_mutex_unlock(&g_sf_mu); return o; }
int sf_session_slot(uint32_t h) { return sf_slot(h); }
// PEANUTS end

// PEANUTS begin (upstream-candidate): Scarlet and Violet 4.0.0 initialize BLE during boot. Model a console with no nearby or connected devices.
// Command and reply layouts checked against nx2android v0.4.0's hle_sf.c and its Scarlet bring-up.
static Result bluetooth_answer(const char *name, int domain, unsigned object, unsigned cmd,
                               uint32_t *copy, uint32_t *move, uint32_t *child, uint32_t *value) {
    if (!strcmp(name, "bt")) {
        if (cmd != 9) return RES_FAIL;
        *copy = hle_new_event(NULL);
        return RES_OK;
    }
    if (!strcmp(name, "btm:u") && (!domain || object == 1)) {
        if (cmd != 0) return RES_FAIL;   // IBtmUser::GetCore
        if (domain) *child = 2;
        else *move = sf_new("btm:core", 0, NULL);
        return RES_OK;
    }
    if (strcmp(name, "btm:core") && (strcmp(name, "btm:u") || object != 2)) return RES_FAIL;
    switch (cmd) {
    case 0: case 17: case 21: case 26: case 33:
        *copy = hle_new_event(NULL);
        *value = 1;   // the SDK checks that it acquired the event
        return RES_OK;
    case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10:
    case 20: case 25: case 27: case 28: case 29: case 30: case 31: case 32: case 36: case 37:
        return RES_OK;   // scans and registrations succeed, enumeration is empty
    default:
        return RES_FAIL;   // connection, pairing or configuration of an absent device
    }
}
// PEANUTS end

// A host session the host hands out itself, not through sm: answered like the served services
uint32_t dm_sf_host_session(const char *name) { uint32_t h = sf_new(name, 0, NULL); LOG("sf: %s → host session %#x (every request succeeds with zeroed output)", name, h); return h; }

// The Switch 2's camera (a USB camera, for GameChat's video). nn::camera::sdk::CreateCameraContext asks the graphics system's user session (gsv) for a session to the camera service and
// gives it to the caller as a UniqueNativeHandle (a 32-bit handle; SDK 22.2.0 sdk+0x2c42c0 writes it), with 0x3af3 when the SDK has no gsv session, which the host never opens. The game then
// talks to the camera through that session with the SDK's HIPC client. The host has no camera, so the session answers as a console with none: by Mario Kart World 1.8.0 (pull request #1116,
// not checked here: the build is not on this Mac) the game opens the camera with command 3 and takes 0xdc4 as "no camera" (any other error aborts), then asks for the camera's event with
// command 21 (a copied handle it attaches to a SystemEvent; an error aborts). So 0xdc4 for every command, and an event that never fires for 21
// Star Fox (SDK 21.4.4, its own camera module subsdk3): nn::camera::Initialize sends command 3 with the device name "Default" and takes success or 0xdc4 (any other result aborts, subsdk3+0x1ef4).
// With 0xdc4 it returns that to the game, which reads it as "This platform does not support the camera function." (vwebcam.switch2.cpp:997) and then dereferences a null on a path a console
// never takes (main+0xba54e4c): a Switch 2 supports the camera whether or not one is plugged in. So command 3 succeeds here, and so does 4 from Finalize (the module aborts on any failure there,
// subsdk3+0x200c); QueryDeviceConnection's 29 and any other command answer 0x7c4, which the module and the game read as "No camera device detected.", and the first unknown command logs its number.
// Mario Kart World 1.8.0 is the game that took 0xdc4 for "no camera" above; that build is not on this Mac, so it has not been run with these answers
static Result camera_answer(unsigned cmd, uint32_t *copy) {
    if (cmd == 3 || cmd == 4) return RES_OK;
    if (cmd == 21) { *copy = hle_new_event(NULL); return RES_OK; }
    if (cmd != 29) { static int once; if (!once++) LOG("sf: camera command %u answered 0x7c4 (no camera device)", cmd); }
    return 0x7c4u;
}
// The camera module takes the applet's camera resource before it opens a device (nn::applet::BeginUsingCameraResource read a null service object at sdk+0x1dfeb4): the host runs the only
// application, so the resource is always this game's. The context's end: the SDK's DestroyCameraContext asks the gsv session the host never opened and fails, which aborts Finalize
// (subsdk3+0x2010); the module closes the context's handle itself, so there is nothing left to do here
HLE_FORCE("_ZN2nn6camera3sdk20DestroyCameraContextEv", "camera context destroyed: nothing to release on the host", Result, h_cam_ContextEnd, void) { return RES_OK; }
HLE_FORCE("_ZN2nn6applet24BeginUsingCameraResourceEv", "applet camera resource: always available to this game", Result, h_applet_CamBegin, void) { return RES_OK; }
HLE_FORCE("_ZN2nn6applet22EndUsingCameraResourceEv", "applet camera resource released", Result, h_applet_CamEnd, void) { return RES_OK; }
HLE_FORCE("_ZN2nn6camera3sdk19CreateCameraContextEPNS_5gsdrv18UniqueNativeHandleE", "camera context (a camera service session through gsv) → a host session with no camera", Result, h_cam_Context,
          uint32_t *out) {
    *out = sf_new("camera", 0, camera_answer); LOG("sf: camera context → host session %#x (no camera)", *out); return RES_OK;
}

HLE_FORCE("_ZN2nn2sf4hipc31InitializeHipcServiceResolutionEv", "service name resolution (connects to sm); the host resolves the names it serves itself", Result, h_sf_InitRes, void) { return RES_OK; }
HLE_FORCE("_ZN2nn2sf4hipc29FinalizeHipcServiceResolutionEv", "service name resolution (sm)", void, h_sf_FinRes, void) {}
HLE_FORCE_BIG("_ZN2nn2sf4hipc20ConnectToHipcServiceEPNS_3svc6HandleEPKc", "connect to a service through sm → a host session for the services the host serves", Result, h_sf_Connect,   // PEANUTS: big stack (LOG)
          uint32_t *out, const char *name) {
    for (size_t k = 0; k < sizeof sf_serving / sizeof *sf_serving; k++)   // PEANUTS: services that read their requests
        if (!strncmp(name, sf_serving[k].name, 8) && sf_serving[k].when()) { *out = sf_new_session(sf_serving[k].name, sf_serving[k].serve); LOG("sf: %s → host session %#x (served by the host)", sf_serving[k].name, *out); return RES_OK; }
    for (size_t k = 0; k < sizeof sf_served / sizeof *sf_served; k++)
        if (!strncmp(name, sf_served[k], 8)) { *out = sf_new(sf_served[k], 0, NULL); LOG("sf: %s → host session %#x", sf_served[k], *out); return RES_OK; }   // PEANUTS(upstream-candidate): Bluetooth has command-specific replies
    LOG("[RED] sf: the game connects to service %.8s itself, which the host does not serve", name);
    return 0xe15u;   // sm ResultNotRegistered
}
HLE_FORCE("_ZN2nn2sf4hipc24CloseClientSessionHandleENS_3svc6HandleE", "close a session (kernel handle) → the host session", void, h_sf_Close, uint32_t h) {
    int i = sf_slot(h);
    if (i < 0) { LOG("[RED] sf: CloseClientSessionHandle on %#x, not a host session", h); return; }
    if (g_sf[i].serve) { sf_req r = {.name = g_sf[i].name, .slot = i, .domain = g_sf[i].domain, .obj = 0, .cmd = SF_CLOSE}; g_sf[i].serve(&r); }   // PEANUTS: the service drops the session's objects
    pthread_mutex_lock(&g_sf_mu); g_sf[i].used = 0; pthread_mutex_unlock(&g_sf_mu);
}
// Control requests: the pointer buffer is the server's receive buffer for X descriptors (none: the host reads them in place), the domain conversion makes the session's object 1, a duplicate
// is a new session to the same object
HLE_FORCE("_ZN2nn2sf4hipc6client22QueryPointerBufferSizeEPtNS_3svc6HandleE", "control request: pointer buffer size of a session → 0 for a host session", Result, h_sf_PtrBuf, uint16_t *out, uint32_t h) {
    if (sf_slot(h) < 0) { LOG("[RED] sf: QueryPointerBufferSize on %#x, not a host session", h); return RES_FAIL; }
    *out = 0; return RES_OK;
}
HLE_FORCE("_ZN2nn2sf4hipc6client22ConvertSessionToDomainEPNS0_4cmif18CmifDomainObjectIdENS_3svc6HandleE", "control request: convert a session to a domain → the host session's object 1", Result, h_sf_ToDomain,
          uint32_t *out, uint32_t h) {
    int i = sf_slot(h);
    if (i < 0) { LOG("[RED] sf: ConvertSessionToDomain on %#x, not a host session", h); return RES_FAIL; }
    g_sf[i].domain = 1; *out = 1; return RES_OK;
}
HLE_FORCE("_ZN2nn2sf4hipc6client16DuplicateSessionEPNS_3svc6HandleES4_", "control request: clone a session → a new host session to the same service", Result, h_sf_Dup, uint32_t *out, uint32_t h) {
    int i = sf_slot(h);
    if (i < 0) { LOG("[RED] sf: DuplicateSession on %#x, not a host session", h); return RES_FAIL; }
    *out = sf_new(g_sf[i].name, g_sf[i].domain, g_sf[i].answer); g_sf[*out - SF_H0].serve = g_sf[i].serve; return RES_OK;   // PEANUTS: serve
}
HLE_FORCE("_ZN2nn2sf4hipc6client18DuplicateSessionExEPNS_3svc6HandleES4_j", "control request: clone a session (with a tag) → a new host session to the same service", Result, h_sf_DupEx,
          uint32_t *out, uint32_t h, unsigned tag) { (void)tag; return h_sf_Dup(out, h); }

// A64 descriptor guest address from its low word and the high-bit fields of its header word(s).
static uint64_t sf_desc_addr(uint32_t lo, uint32_t mid4, uint32_t hi) {
    return lo | (uint64_t)mid4 << 32 | (uint64_t)hi << 36;
}
// AArch32 HIPC (program 3 sdk.bin: HipcMessageBufferAccessor ParseHeader/SetupHeader/SetHeadPointers/SetPointer/SetSend/SetReceiveList):
// the header, special header (8-byte process ID, then 32-bit copied and moved handles), descriptor word sizes (X 8 bytes,
// A/B/W 12 bytes, receive list 8 bytes) and data alignment are identical to A64. Only the addresses are 32-bit, in the
// descriptor's address word, and the A64 high address/size fields are zero (X word0 is {size << 16 | flags & 0xe3f};
// A/B/W are {size, address, mode}; receive list is {address, size << 16}). Convert them to the 4 GiB guest-window base.
static uint64_t sf_a32_ptr(uint32_t guest) {
    return guest ? (uint64_t)(uintptr_t)arm32_ptr(guest) : 0;
}
Result sf_send_sync_request(uint32_t h, uint32_t *m, uint64_t size);
HLE_FORCE_BIG("_ZN2nn2sf4hipc15SendSyncRequestENS_3svc6HandleEPvm", "send a request on a session (svcSendSyncRequest) → answered by the host for its sessions", Result, h_sf_Send,   // PEANUTS: big stack (LOG)
          uint32_t h, uint32_t *m, uint64_t size) {
    return sf_send_sync_request(h, m, size);
}
Result sf_send_sync_request(uint32_t h, uint32_t *m, uint64_t size) {
    int i = sf_slot(h);
    if (i < 0 || size < 0x40) { LOG("[RED] sf: SendSyncRequest on %#x (%llu bytes), not a host session", h, (unsigned long long)size); return 0xe401u; }   // kernel ResultInvalidHandle
    uint8_t *base = (uint8_t *)m;
    unsigned type = m[0] & 0xffff, nx = m[0] >> 16 & 15, nabw = (m[0] >> 20 & 15) + (m[0] >> 24 & 15) + (m[0] >> 28 & 15), ndw = m[1] & 0x3ff;
    uint32_t *p = m + 2;
    uint32_t *copies = NULL; unsigned ncopies = 0;   // PEANUTS: the copied handles, for services that read their requests
    if (m[1] >> 31) { uint32_t sh = *p++; p += (sh & 1 ? 2 : 0); copies = p; ncopies = sh >> 1 & 15; p += (sh >> 1 & 15) + (sh >> 5 & 15); }   // special header: process ID, copy and move handles
    uint32_t *desc = p;   // PEANUTS: X, then A, B, W descriptors
    p += nx * 2 + nabw * 3;
    size_t data = (size_t)((uint8_t *)p - base), cm = (data + 15) & ~(size_t)15;
    int dom = g_sf[i].domain && (type == 4 || type == 6);
    unsigned dtype = dom ? base[cm] : 1, obj = dom ? *(uint32_t *)(base + cm + 4) : 0;
    size_t hin = cm + (dom ? 16 : 0);
    if (hin + 16 > size || data + ndw * 4 > size) { LOG("[RED] sf: %s: request of %u data words does not fit %llu bytes", g_sf[i].name, ndw, (unsigned long long)size); return 0xe401u; }
    uint32_t magic = *(uint32_t *)(base + hin), ver = *(uint32_t *)(base + hin + 4), cmd = *(uint32_t *)(base + hin + 8);
    static int trace = -1; if (trace < 0) trace = getenv("DM_SF_TRACE") && atoi(getenv("DM_SF_TRACE"));
    if (trace) { char hx[3 * 0x80 + 1] = ""; for (unsigned k = 0; k < 0x80 && k < size; k++) snprintf(hx + 3 * k, 4, "%02x ", base[k]); LOG("sf: %s request: %s", g_sf[i].name, hx); }
    if (type == 2) return 0xf601u;   // HIPC Close: the session ends, and the kernel answers the closed-session result (SDK 21's client sends one for a session it is done with: Star Fox's camera session)
    if (type != 4 && type != 6) { LOG("[RED] sf: %s: HIPC message type %u not served", g_sf[i].name, type); return 0xe401u; }
    if (dtype == 2) {   // a domain object closed: nothing to answer
        if (g_sf[i].serve) { sf_req r = {.name = g_sf[i].name, .slot = i, .domain = 1, .obj = obj, .cmd = SF_CLOSE}; g_sf[i].serve(&r); }   // PEANUTS
        memset(base, 0, 16); return RES_OK;
    }
    if (magic != 0x49434653) { LOG("[RED] sf: %s: request without SFCI (%#x)", g_sf[i].name, magic); return 0xe401u; }
    unsigned key = (obj & 0xff) << 16 | (cmd & 0xffff);   // log each object / command once
    pthread_mutex_lock(&g_sf_mu); uint64_t bit = 1ull << ((key * 2654435761u) >> 26); int first = !(g_sf[i].seen & bit); g_sf[i].seen |= bit; pthread_mutex_unlock(&g_sf_mu);   // PEANUTS: a set, not the last key
    // PEANUTS begin (upstream-candidate): BLE events, moved IBtmCore sessions and domain replies.
    uint32_t copy = 0, move = 0, child = 0, value = 0;
    const char *name = g_sf[i].name;
    Result res = RES_OK;
    // PEANUTS begin: a service that reads its request (hle.h sf_req): its arguments, buffers and handles in, its data, handle and object out
    static __thread sf_req rq;
    if (g_sf[i].serve) {
        memset(&rq, 0, sizeof rq);
        rq.name = name; rq.slot = i; rq.domain = dom; rq.obj = obj; rq.cmd = cmd & 0xffff;
        size_t raw = hin + 16, raw_end = data + ndw * 4;
        if (dom) { size_t pay = *(uint16_t *)(base + cm + 2); if (cm + 16 + pay < raw_end) raw_end = cm + 16 + pay; }
        rq.in = base + raw; rq.nin = raw_end > raw ? raw_end - raw : 0;
        for (unsigned k = 0; k < ncopies && k < 8; k++) rq.copy_in[rq.ncopy_in++] = copies[k];
        uint32_t *q = desc;
        for (unsigned k = 0; k < nx; k++, q += 2)
            if (k < 4) rq.x[rq.nx++] = g_is_arm32
                ? (sf_buf){sf_a32_ptr(q[1]), q[0] >> 16}
                : (sf_buf){sf_desc_addr(q[1], q[0] >> 12 & 15, q[0] >> 6 & 7), q[0] >> 16};
        unsigned na = m[0] >> 20 & 15, nb = m[0] >> 24 & 15;
        for (unsigned k = 0; k < na + nb; k++, q += 3) {
            sf_buf b = g_is_arm32
                ? (sf_buf){sf_a32_ptr(q[1]), q[0]}
                : (sf_buf){sf_desc_addr(q[1], q[2] >> 28 & 15, q[2] >> 2 & 7), q[0] | (uint64_t)(q[2] >> 24 & 15) << 32};
            if (k < na) { if (rq.na < 4) rq.a[rq.na++] = b; } else if (rq.nb < 4) rq.b[rq.nb++] = b;
        }
        unsigned cf = m[1] >> 10 & 15, nc = cf == 2 ? 1 : cf > 2 ? cf - 2 : 0;   // receive list: after the data words
        uint32_t *c = (uint32_t *)(base + data) + ndw;
        for (unsigned k = 0; k < nc && (uint8_t *)(c + 2) <= base + size; k++, c += 2) {
            sf_buf cb = g_is_arm32
                ? (sf_buf){sf_a32_ptr(c[0]), c[1] >> 16}
                : (sf_buf){sf_desc_addr(c[0], c[1] & 0xffff, 0), c[1] >> 16};
            if (k < 4) rq.c[rq.nc++] = cb;
        }
        res = g_sf[i].serve(&rq);
        copy = rq.copy; move = rq.move; child = rq.child;
    } else
    // PEANUTS end
    if (g_sf[i].answer) res = g_sf[i].answer(cmd & 0xffff, &copy);
    else if (!strcmp(name, "bt") || !strcmp(name, "btm:u") || !strcmp(name, "btm:core"))
        res = bluetooth_answer(name, dom, obj, cmd, &copy, &move, &child, &value);
    if (first || trace) LOG("sf: %s object %u command %u (%u data words in): result %#x", name, obj, cmd, ndw, res);
    // The response: no descriptors. Without a handle there is no special header, so the data words start at +8; with a copied or moved handle the special header word and its handle
    // words follow at +8, and the CMIF part starts at the next 16-byte boundary (+0x10 for up to one handle, +0x20 for two). The special header and handle words are the same on
    // AArch32 and A64 (32-bit handles); everything after the headers up to the buffer's end reads as zero
    unsigned ncopy = copy ? 1 : 0, nmove = move ? 1 : 0, nhandle = ncopy + nmove;
    size_t end = size < 0x1000 ? size : 0x1000, dw = 8 + (nhandle ? 4 + 4 * nhandle : 0);
    memset(base, 0, end);
    m[1] = (uint32_t)((end - dw) / 4 < 0x3ff ? (end - dw) / 4 : 0x3ff);
    if (nhandle) {
        m[1] |= 1u << 31;
        m[2] = (uint32_t)(ncopy << 1 | nmove << 5);   // special header: no process ID
        if (copy) m[3] = copy;
        if (move) m[3 + ncopy] = move;
    }
    size_t out = ((dw + 15) & ~(size_t)15) + (dom ? 16 : 0);
    uint32_t *o = (uint32_t *)(base + out); o[0] = 0x4f434653; o[1] = ver; o[2] = res; o[3] = 0;   // "SFCO"; a domain's out-object count before it stays 0
    // PEANUTS: the service's raw output, then its object after it, both within the message buffer (end)
    size_t room = end > out + 16 + 4 ? end - out - 16 - 4 : 0, nout = g_sf[i].serve ? (rq.nout < sizeof rq.out ? rq.nout : sizeof rq.out) : 0;
    if (nout > room) { LOG("[RED] sf: %s command %u: %zu bytes of output do not fit the %llu-byte message; cut to %zu", name, cmd & 0xffff, nout, (unsigned long long)size, room); nout = room; }
    if (nout) memcpy(o + 4, rq.out, nout);
    size_t after = (nout + 3) / 4;
    if (child) { m[4] = 1; o[4 + after] = child; }
    if (value) o[4] = value;
    // PEANUTS end
    return RES_OK;
}
