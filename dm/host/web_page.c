// The nn::web offline HTML page session (web_page.h), without the HLE layer: the page is looked up in the game's HtmlDocument folders, opened hidden or shown, carries
// content messages both ways, holds the input while it is shown, and ends with an exit reason and its last URL. hle_web.c parses the SDK argument and binds the guest's
// SystemEvent; this file owns the state.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // strnlen
#endif
#include "web_page.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { URL_SIZE = 0x1000, MSG_MAX = 32 };

static const web_page_ops *g_ops;

void web_page_set_ops(const web_page_ops *ops) { g_ops = ops; }

static void wp_log(const char *fmt, ...) {
    char line[512];
    va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    if (g_ops && g_ops->log) g_ops->log(line);
    else { fputs("[web] ", stderr); fputs(line, stderr); fputc('\n', stderr); }
}

// The folder that holds `path` (the document path, its query cut off): DM_HTML, its html-document and html<n>/html-document folders. 0 = not found
int web_find(const char *path, char *dir, size_t n) {
    char file[1024], root[1024]; snprintf(file, sizeof file, "%.*s", (int)strcspn(path ? path : "", "?#"), path ? path : "");
    if (!*file || *file == '/' || strstr(file, "..")) return 0;   // a path inside the document only
    const char *e = getenv("DM_HTML"), *rom = getenv("DM_ROMFS"), *r = getenv("DM_ROOT");
    if (e) snprintf(root, sizeof root, "%s", e);
    else if (rom) {   // beside the RomFS folder
        int k = (int)strlen(rom); while (k > 1 && rom[k - 1] == '/') k--;
        while (k > 0 && rom[k - 1] != '/') k--;
        if (k > 1) snprintf(root, sizeof root, "%.*shtml", k, rom); else snprintf(root, sizeof root, "%shtml", k ? "/" : "");
    } else snprintf(root, sizeof root, "%s%s/html", r ? r : getenv("HOME") ? getenv("HOME") : "", r ? "" : "/dm-work");   // as the RomFS's default, $DM_ROOT/romfs
    for (int k = -2; k < 16; k++) {
        char d[1200], f[2300]; struct stat st;
        if (k == -2) snprintf(d, sizeof d, "%s/html-document", root); else if (k == -1) snprintf(d, sizeof d, "%s", root); else snprintf(d, sizeof d, "%s/html%d/html-document", root, k);
        snprintf(f, sizeof f, "%s/%s", d, file);
        if (!stat(f, &st) && S_ISREG(st.st_mode)) { snprintf(dir, n, "%s", d); return 1; }
    }
    return 0;
}

// One page at a time, as the applet. state: 0 none, 1 started (loading or loaded, hidden), 2 shown, 3 ended (the exit event is signalled, WaitForExit takes the result)
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_state, g_real, g_held;   // g_real: a web view shows the page (0: the stand-in); g_held: the page holds the input
static uint32_t g_reason; static char g_url[URL_SIZE];
static char *g_msg[MSG_MAX]; static size_t g_msg_n[MSG_MAX]; static int g_msg_h, g_msg_c;   // messages from the page, oldest at g_msg_h

static void msg_clear(void) { while (g_msg_c) { free(g_msg[g_msg_h]); g_msg_h = (g_msg_h + 1) % MSG_MAX; g_msg_c--; } g_msg_h = 0; }
static void msg_push(const char *m, size_t n) {   // under g_mu
    if (g_msg_c == MSG_MAX) { wp_log("[RED] web: %d content messages from the page not taken by the game; the oldest is dropped", MSG_MAX); free(g_msg[g_msg_h]); g_msg_h = (g_msg_h + 1) % MSG_MAX; g_msg_c--; }
    int i = (g_msg_h + g_msg_c++) % MSG_MAX;
    g_msg[i] = malloc(n + 1); memcpy(g_msg[i], m, n); g_msg[i][n] = 0; g_msg_n[i] = n;
}
static void web_end_locked(uint32_t reason, const char *url) {   // the page ends: hidden, the input given back, the exit event fired
    if (g_state == 0 || g_state == 3) return;
    g_reason = reason; snprintf(g_url, sizeof g_url, "%s", url ? url : "");
    g_state = 3;
    if (g_held) { g_held = 0; if (g_ops && g_ops->hold) g_ops->hold(0); }
    if (g_ops && g_ops->signal_event) g_ops->signal_event();
    pthread_cond_broadcast(&g_cv);
}

// Front end reports (main thread)
void web_page_message(const char *msg, size_t n) {
    pthread_mutex_lock(&g_mu);
    static int logged; if (logged++ < 16) wp_log("web: content message from the page: \"%.*s\"", (int)(n > 80 ? 80 : n), msg ? msg : "");
    if (g_state == 1 || g_state == 2) msg_push(msg ? msg : "", n);
    pthread_mutex_unlock(&g_mu);
}
void web_page_ended(uint32_t reason, const char *url) {
    pthread_mutex_lock(&g_mu);
    if (g_state == 1 || g_state == 2) wp_log("web: the page ended: exit reason %u, last URL %s", reason, url && *url ? url : "(none)");
    web_end_locked(reason, url);
    pthread_mutex_unlock(&g_mu);
}
void web_page_failed(const char *why) {   // the page did not load: the stand-in takes over (its empty ready message, closed when it appears)
    pthread_mutex_lock(&g_mu);
    if (g_real && (g_state == 1 || g_state == 2)) {
        wp_log("[RED] web: the page could not be shown (%s); the stand-in answers", why ? why : "?");
        g_real = 0;
        if (g_state == 1) msg_push("", 0); else web_end_locked(0, NULL);
    }
    pthread_mutex_unlock(&g_mu);
}

// Start: the page is looked up and opened; hidden until Appear when the argument boots it initially hidden (forced off for the synchronous form).
void web_page_start(const char *path, const char *callback, int hidden, const dm_web_opts *opts) {
    char dir[1024];
    const char *cb = callback && *callback ? callback : "http://localhost/";
    pthread_mutex_lock(&g_mu);
    if (g_state) { if (g_ops && g_ops->close) g_ops->close(); if (g_held) { g_held = 0; if (g_ops && g_ops->hold) g_ops->hold(0); } }
    msg_clear(); g_held = 0; g_reason = 0; g_url[0] = 0; g_state = 1;
    int found = web_find(path, dir, sizeof dir);
    g_real = found && g_ops && g_ops->open && g_ops->open(dir, path ? path : "", cb, hidden, opts) == 0;
    static int n; if (n++ < 8) {
        if (g_real) wp_log("web: offline page %s from %s (%s, callback URL %s)", path ? path : "", dir, hidden ? "hidden until it appears" : "shown", cb);
        else wp_log("web: offline page %s: %s; the stand-in answers (it loads at once and closes when it appears)", path ? path : "", found ? "no web view (windowless)" : "not found (DM_HTML)");
    }
    if (!g_real) msg_push("", 0);   // the stand-in's ready message: the game waits for any message before Appear (the pause menu sends end_sound_load)
    if (g_real && !hidden) { g_state = 2; g_held = 1; if (g_ops && g_ops->hold) g_ops->hold(1); }
    pthread_mutex_unlock(&g_mu);
}

int web_page_appear(void) {
    pthread_mutex_lock(&g_mu);
    if (g_state == 1 && g_real) {
        static int n; if (n++ < 8) wp_log("web::OfflineWebSession::Appear: the page is shown and holds the input");
        g_state = 2; g_held = 1; if (g_ops && g_ops->hold) g_ops->hold(1); if (g_ops && g_ops->show) g_ops->show();
    }
    else if (g_state == 1 || g_state == 2) {
        static int n; if (n++ < 8) wp_log("web::OfflineWebSession::Appear: the stand-in closes at once (no page shown)");
        g_state = 2; web_end_locked(0, NULL);
    }
    pthread_mutex_unlock(&g_mu);
    return 1;
}

int web_page_send_host(const char *msg, size_t n) {
    pthread_mutex_lock(&g_mu);
    if (g_real && (g_state == 1 || g_state == 2) && g_ops && g_ops->send) g_ops->send(msg, msg ? strnlen(msg, n) : 0);
    pthread_mutex_unlock(&g_mu);
    return 1;
}

int web_page_recv(char *buf, size_t n, size_t *out) {
    pthread_mutex_lock(&g_mu);
    int got = g_msg_c > 0;
    if (got) {
        int i = g_msg_h; size_t k = g_msg_n[i] < n ? g_msg_n[i] : n ? n - 1 : 0;
        if (buf && n) { memcpy(buf, g_msg[i], k); buf[k] = 0; }
        if (out) *out = k;
        free(g_msg[i]); g_msg_h = (i + 1) % MSG_MAX; g_msg_c--;
    }
    pthread_mutex_unlock(&g_mu);
    return got;
}

int web_page_needs_wait(void) { pthread_mutex_lock(&g_mu); int r = g_state != 0; pthread_mutex_unlock(&g_mu); return r; }
int web_page_open(void) { pthread_mutex_lock(&g_mu); int r = g_state == 1 || g_state == 2; pthread_mutex_unlock(&g_mu); return r; }
int web_page_real(void) { pthread_mutex_lock(&g_mu); int r = g_real; pthread_mutex_unlock(&g_mu); return r; }

void web_page_request_exit(void) { web_page_ended(2, NULL); }

void web_page_wait_end(void) { pthread_mutex_lock(&g_mu); while (g_state == 1 || g_state == 2) pthread_cond_wait(&g_cv, &g_mu); pthread_mutex_unlock(&g_mu); }

void web_page_return(void *rv) {   // the ended page's result into the return value; the session is over
    pthread_mutex_lock(&g_mu);
    if (rv) {
        uint64_t reason = g_reason;
        memcpy(rv, &reason, sizeof reason);
        memcpy((char *)rv + 8, g_url, URL_SIZE);
        uint64_t len = g_url[0] ? strlen(g_url) + 1 : 0;
        memcpy((char *)rv + 8 + URL_SIZE, &len, sizeof len);
    }
    if (g_real && g_ops && g_ops->close) g_ops->close();
    msg_clear(); g_state = 0; g_real = 0;
    if (g_ops && g_ops->clear_event) g_ops->clear_event();
    pthread_mutex_unlock(&g_mu);
}

void web_page_finalize(void) {   // Finalize: a page still open is closed (exit reason 2), then the session ends
    if (web_page_open()) { web_page_ended(2, NULL); web_page_return(NULL); }
}
