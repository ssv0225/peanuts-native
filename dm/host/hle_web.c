// nn::web offline HTML pages: the pages a game ships in its HtmlDocument NCA (nx_extract --html), shown by the web applet over the game. On the host a web view of the front end
// shows them over the game picture, with the Switch browser's JavaScript extension (window.nx: content messages both ways, the footer's buttons) and the controller as the page
// reads it (navigator.getGamepads and key events). The page ends when it goes to its callback URL (http://localhost/ by default: exit reason 3 with that URL as the last URL),
// when the default B goes back from its first page (reason 1), when it calls nx.endApplet (reason 0), when it calls window.close() (reason 4) or when the game asks (reason 2).
// While a page is shown it holds the input (dm_input_hold): the game reads nothing, as an application out of focus.
// Pages: in DM_HTML (default: the folder "html" beside the RomFS folder), in its html-document folder or in html<n>/html-document (one folder per HtmlDocument NCA, as nx_extract
// writes them). Without the page, or without a web view (a windowless run, and Android so far), the stand-in answers: the page loads at once, sends one empty content message and
// closes when it appears (exit reason 0, no last URL).
// This file is the HLE adapter: the SDK's argument (TLV) and SystemEvent, and the host's SystemEvent functions, over the portable session in web_page.c (tests/t_web.c).
// ShowOfflineHtmlPageArg (0x2000 bytes): u16 entry count at +0, entries from +8, each {u16 type, u16 size, u32 0} and its data. OfflineHtmlPageReturnValue: u64 exit reason at +0,
// the last URL at +8 (0x1000 bytes), its size at +0x1008; its getters stay in the SDK
#include "hle.h"
#include "front.h"
#include "dm_input.h"
#include "web_page.h"

enum { TLV_CALLBACK_URL = 0x3, TLV_DOCUMENT_PATH = 0x6, TLV_KEY_REPEAT_DELAY = 0x1c, TLV_KEY_REPEAT_PULSE = 0x1d, TLV_BOOT_MODE = 0x41 };
enum { ARG_SIZE = 0x2000 };
enum { BOOT_ALL_FOREGROUND = 0, BOOT_INITIALLY_HIDDEN = 1 };   // nn::web::WebSessionBootMode

// The value of entry `type`, NULL when the argument has none; *size = its size
static const uint8_t *web_tlv(const uint8_t *arg, unsigned type, unsigned *size) {
    unsigned n = *(const uint16_t *)arg; size_t o = 8;
    for (unsigned i = 0; i < n && o + 8 <= ARG_SIZE; i++) {
        unsigned t = *(const uint16_t *)(arg + o), sz = *(const uint16_t *)(arg + o + 2);
        if (o + 8 + sz > ARG_SIZE) break;
        if (t == type) { if (size) *size = sz; return arg + o + 8; }
        o += 8 + sz;
    }
    return NULL;
}
static void web_tlv_str(const uint8_t *arg, unsigned type, char *out, size_t n) {
    unsigned sz = 0; const uint8_t *v = web_tlv(arg, type, &sz);
    out[0] = 0; if (v) snprintf(out, n, "%.*s", (int)strnlen((const char *)v, sz), (const char *)v);
}
static uint32_t web_tlv_u32(const uint8_t *arg, unsigned type, uint32_t def) { unsigned sz = 0; const uint8_t *v = web_tlv(arg, type, &sz); return v && sz >= 4 ? *(const uint32_t *)v : def; }

// No front end that shows a page (a windowless run, and the Mac/iOS front ends so far): no web view, the stand-in answers. A front end with one defines these
#ifndef DM_TEST_WEB_FRONT
__attribute__((weak)) int front_web_open(const char *dir, const char *path, const char *callback, int hidden, const dm_web_opts *o) { (void)dir; (void)path; (void)callback; (void)hidden; (void)o; return -1; }
__attribute__((weak)) void front_web_show(void) {}
__attribute__((weak)) void front_web_send(const char *msg, size_t n) { (void)msg; (void)n; }
__attribute__((weak)) void front_web_close(void) {}
__attribute__((weak)) void front_web_shot(const char *path) { (void)path; }
#endif
// PEANUTS: the input hold belongs to a front end that shows the page (dm_input.h upstream). Without one, nothing is ever held; web_page.c is the only caller
__attribute__((weak)) void dm_input_hold(int on) { (void)on; }

// One page at a time, as the applet; the exit event the guest waits on. Synchronous callers wait
// on the host condition variable alone: ARM32 SDK code cannot write to a host static event pointer.
static int g_web_async;
static _Alignas(16) uint8_t g_ev_web[0x100];
static uint8_t *g_web_ev;
static uint8_t *web_event(void) {
    if (!g_is_arm32) return g_ev_web;
    if (!g_web_ev) g_web_ev = (uint8_t *)arm32_ptr(arm32_alloc_aux(0x100, 16));
    return g_web_ev;
}

static void web_signal_event(void) { if (g_web_async) hle_signal_system_event(web_event()); }
static void web_clear_event(void) { if (g_web_async) hle_clear_system_event(web_event()); }
static void web_log(const char *line) { LOG("%s", line); }
static const web_page_ops g_web_ops = { front_web_open, front_web_show, front_web_send, front_web_close, dm_input_hold, web_signal_event, web_clear_event, web_log };
// Installed once, at load, before any thread: the session core then only reads the table (no write races)
__attribute__((constructor)) static void web_ops_install(void) { web_page_set_ops(&g_web_ops); }

// Front end reports (main thread)
void dm_web_message(const char *msg, size_t n) { web_page_message(msg, n); }
void dm_web_ended(uint32_t reason, const char *url) { web_page_ended(reason, url); }
void dm_web_failed(const char *why) { web_page_failed(why); }

// The page as a session the game drives while it runs (Super Mario 3D All-Stars' Sunshine: its launcher pause menu, launcher_pause_menu.htdocs, started hidden at boot and shown with
// Appear when the player suspends; Super Mario 64 imports the same). The SDK's own Start creates a library applet (null read in applet::StartLibraryAppletImmediately)
HLE_FORCE("_ZN2nn3web17OfflineWebSessionC1Ev", "offline HTML session (host web view, no applet): nothing to construct", void, h_webs_Ctor, void *s) { (void)s; }
HLE_FORCE("_ZN2nn3web17OfflineWebSessionD1Ev", "offline HTML session (host web view)", void, h_webs_Dtor, void *s) { (void)s; }
HLE_FORCE("_ZN2nn3web17OfflineWebSession17GetWorkBufferSizeEv", "offline HTML session work buffer: the SDK's size (0xd0), unused by the host", size_t, h_webs_WorkSize, void) { return 0xd0; }
HLE_FORCE("_ZN2nn3web17OfflineWebSession10InitializeEPvm", "offline HTML session (host web view): the work buffer is not used", void, h_webs_Init, void *s, void *buf, size_t n) { (void)s; (void)buf; (void)n; }
HLE_FORCE("_ZN2nn3web17OfflineWebSession8FinalizeEv", "offline HTML session: a page still open is closed", void, h_webs_Fini, void *s) {
    (void)s; web_page_finalize(); }
HLE_FORCE_BIG("_ZN2nn3web17OfflineWebSession5StartEPPNS_2os15SystemEventTypeERKNS0_22ShowOfflineHtmlPageArgE", "start an offline HTML page in the host's web view (the stand-in without the page)",
          Result, h_webs_Start, void *s, void **ev, const uint8_t *arg) {
    (void)s;
    g_web_async = 1;
    uint8_t *evb = web_event();
    hle_bind_system_event(evb, 0); hle_clear_system_event(evb);
    if (ev) { if (g_is_arm32) *(uint32_t *)ev = arm32_addr(evb); else *ev = evb; }
    char path[0xc00], cb[0x400];
    web_tlv_str(arg, TLV_DOCUMENT_PATH, path, sizeof path); web_tlv_str(arg, TLV_CALLBACK_URL, cb, sizeof cb);
    int hidden = web_tlv_u32(arg, TLV_BOOT_MODE, BOOT_ALL_FOREGROUND) == BOOT_INITIALLY_HIDDEN;
    dm_web_opts o = {web_tlv_u32(arg, TLV_KEY_REPEAT_DELAY, 0), web_tlv_u32(arg, TLV_KEY_REPEAT_PULSE, 0)};
    web_page_start(path, cb, hidden, &o);
    return RES_OK;
}
HLE_FORCE("_ZN2nn3web17OfflineWebSession6AppearEv", "show the offline HTML page (the stand-in closes at once)", unsigned, h_webs_Appear, void *s) {
    (void)s; return (unsigned)web_page_appear();
}
HLE_FORCE("_ZN2nn3web17OfflineWebSession21TrySendContentMessageEPKcm", "content message to the offline HTML page", unsigned, h_webs_Send, void *s, const char *msg, size_t n) {
    (void)s; return (unsigned)web_page_send_host(msg, n);
}
HLE_FORCE("_ZN2nn3web17OfflineWebSession24TryReceiveContentMessageEPmPcm", "content message from the offline HTML page, oldest first (size without the terminating zero)",
          unsigned, h_webs_Recv, void *s, size_t *out, char *buf, size_t n) {
    (void)s; return (unsigned)web_page_recv(buf, n, out);
}
HLE_FORCE("_ZNK2nn3web17OfflineWebSession16NeedsWaitForExitEv", "whether the offline HTML page was started and not waited for", unsigned, h_webs_Needs, const void *s) {
    (void)s; return (unsigned)web_page_needs_wait();
}
HLE_FORCE("_ZN2nn3web17OfflineWebSession11RequestExitEv", "close the offline HTML page at the game's request (exit reason 2; the exit event fires)", void, h_webs_ReqExit, void *s) {
    (void)s; LOG("web::OfflineWebSession::RequestExit"); web_page_request_exit();
}
HLE_FORCE("_ZN2nn3web17OfflineWebSession11WaitForExitEPNS0_26OfflineHtmlPageReturnValueE", "wait for the offline HTML page's end: its exit reason and last URL", Result, h_webs_Wait, void *s, void *rv) {
    (void)s; web_page_wait_end(); web_page_return(rv); return RES_OK;
}

// The page as an applet the calling thread waits for (Octopath Traveler 0 imports it): shown at once; without the page the cut of before (fails)
HLE_FORCE_BIG("_ZN2nn3web19ShowOfflineHtmlPageEPNS0_26OfflineHtmlPageReturnValueERKNS0_22ShowOfflineHtmlPageArgE", "offline HTML page in the host's web view, waited for (fails without the page)",
          Result, h_web_Offline, void *rv, const uint8_t *arg) {
    g_web_async = 0;
    char path[0xc00], cb[0x400];
    web_tlv_str(arg, TLV_DOCUMENT_PATH, path, sizeof path); web_tlv_str(arg, TLV_CALLBACK_URL, cb, sizeof cb);
    dm_web_opts o = {web_tlv_u32(arg, TLV_KEY_REPEAT_DELAY, 0), web_tlv_u32(arg, TLV_KEY_REPEAT_PULSE, 0)};
    web_page_start(path, cb, 0, &o);
    if (!web_page_real()) { web_page_return(NULL); LOG("web::ShowOfflineHtmlPage: no page shown (cut)"); return RES_FAIL; }
    web_page_wait_end(); web_page_return(rv);
    return RES_OK;
}
