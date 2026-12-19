// The offline HTML page session (web_page.c) on Linux, without the HLE layer: the page lookup, hidden and shown starts, the message queue both ways, the stand-in
// after a failure, RequestExit / Finalize, replacing a session, the input hold, and late callbacks. Run by dm/tools/tests/test_web_page.py.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // setenv, mkdtemp
#endif
#include "web_page.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct {
    int open_n, hidden, close_n, show_n, send_n, hold_n, hold_last, signal_n, clear_n;
    char dir[1024], path[1024], callback[256], send[256];
    size_t send_size;
} fake;
static fake f;
static int g_open_rc;

static int fake_open(const char *dir, const char *path, const char *callback, int hidden, const dm_web_opts *o) {
    (void)o;
    f.open_n++; f.hidden = hidden;
    snprintf(f.dir, sizeof f.dir, "%s", dir ? dir : "");
    snprintf(f.path, sizeof f.path, "%s", path ? path : "");
    snprintf(f.callback, sizeof f.callback, "%s", callback ? callback : "");
    return g_open_rc;
}
static void fake_show(void) { f.show_n++; }
static void fake_send(const char *msg, size_t n) { f.send_n++; f.send_size = n; snprintf(f.send, sizeof f.send, "%.*s", (int)n, msg ? msg : ""); }
static void fake_close(void) { f.close_n++; }
static void fake_hold(int on) { f.hold_n++; f.hold_last = on; }
static void fake_signal(void) { f.signal_n++; }
static void fake_clear(void) { f.clear_n++; }
static void fake_log(const char *line) { (void)line; }
static const web_page_ops ops = {fake_open, fake_show, fake_send, fake_close, fake_hold, fake_signal, fake_clear, fake_log};

static void reset(void) { memset(&f, 0, sizeof f); g_open_rc = 0; }

static char g_tmp[512], g_romfs[2048], g_doc[2048];

static int mkdirs(const char *path) {
    char b[1200]; snprintf(b, sizeof b, "%s", path);
    for (char *p = b + 1; *p; p++) if (*p == '/') { *p = 0; if (mkdir(b, 0777) && errno != EEXIST) return -1; *p = '/'; }
    if (mkdir(b, 0777) && errno != EEXIST) return -1;
    return 0;
}
static int touch(const char *path) {
    FILE *h = fopen(path, "w");
    if (!h) return -1;
    fputs("x", h); fclose(h);
    return 0;
}

static void use_root(void) {
    setenv("DM_ROMFS", g_romfs, 1);
    unsetenv("DM_HTML");
}

static void test_find(void) {
    char dir[1024];
    use_root();
    CHECK(web_find("index.html", dir, sizeof dir) && !strcmp(dir, g_doc), "beside the RomFS: %s", dir);
    CHECK(web_find("index.html?game=sunshine", dir, sizeof dir) && !strcmp(dir, g_doc), "the query cut off");
    CHECK(!web_find("../index.html", dir, sizeof dir), "a traversal refused");
    CHECK(!web_find("/index.html", dir, sizeof dir), "an absolute path refused");
    CHECK(!web_find("missing.html", dir, sizeof dir), "a missing page");
    char h3[1200], h3doc[1300]; snprintf(h3, sizeof h3, "%s/html3/html-document", g_tmp); snprintf(h3doc, sizeof h3doc, "%s/page.html", h3);
    CHECK(!mkdirs(h3) && !touch(h3doc), "the html3 tree");
    setenv("DM_HTML", g_tmp, 1);
    CHECK(web_find("page.html", dir, sizeof dir) && !strcmp(dir, h3), "html<n>/html-document under DM_HTML: %s", dir);
    use_root();
}

// The Android pack layout: DM_HTML is <pack>/html (the selected package's HtmlDocument tree), DM_ROMFS is a tree with no adjacent html at all
static void test_pack_root(void) {
    char base[700], pack[800], romfs[900], html[900], doc[1000], htdocs[1100], page[1200], dir[1024];
    snprintf(base, sizeof base, "%s/packcase", g_tmp);
    snprintf(pack, sizeof pack, "%s/pack", base);
    snprintf(romfs, sizeof romfs, "%s/game/romfs", base);
    snprintf(html, sizeof html, "%s/html", pack);
    snprintf(doc, sizeof doc, "%s/html1/html-document", html);
    snprintf(htdocs, sizeof htdocs, "%s/launcher_pause_menu.htdocs", doc);
    snprintf(page, sizeof page, "%s/index.html", htdocs);
    if (mkdirs(romfs) || mkdirs(htdocs) || touch(page)) { perror("make the pack tree"); return; }
    setenv("DM_ROMFS", romfs, 1);
    setenv("DM_HTML", html, 1);   // the pack's html/ root; there is no html beside the RomFS
    CHECK(web_find("launcher_pause_menu.htdocs/index.html", dir, sizeof dir) && !strcmp(dir, doc),
          "a pack html root with no html beside DM_ROMFS resolves html1/html-document: %s", dir);
    use_root();
}

// Start hidden, show, messages both ways, the callback end
static void test_hidden(void) {
    reset();
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 1, &o);
    CHECK(f.open_n == 1 && f.hidden == 1 && !strcmp(f.callback, "http://localhost/"), "hidden open (%d)", f.open_n);
    CHECK(web_page_open() && web_page_real(), "started and real");
    CHECK(f.hold_n == 0, "nothing held while hidden");
    CHECK(web_page_appear() == 1, "appear returns 1");
    CHECK(f.show_n == 1 && f.hold_n == 1 && f.hold_last == 1, "shown and held");
    web_page_message("end_sound_load", 14);
    char buf[64]; size_t n = 0;
    CHECK(web_page_recv(buf, sizeof buf, &n) && n == 14 && !strcmp(buf, "end_sound_load"), "the page's message (%zu)", n);
    web_page_send_host("hello", 5);
    CHECK(f.send_n == 1 && f.send_size == 5 && !strcmp(f.send, "hello"), "the game's message");
    CHECK(web_page_needs_wait(), "waiting for the end");
    web_page_ended(3, "http://localhost/continue");
    CHECK(f.signal_n == 1 && f.hold_n == 2 && f.hold_last == 0, "ended: signalled and released");
    unsigned char rv[0x1018]; memset(rv, 0, sizeof rv);
    web_page_return(rv);
    CHECK(*(uint64_t *)rv == 3, "exit reason 3 (%llu)", (unsigned long long)*(uint64_t *)rv);
    CHECK(!strcmp((char *)rv + 8, "http://localhost/continue"), "the last URL");
    CHECK(*(uint64_t *)(rv + 8 + 0x1000) == strlen("http://localhost/continue") + 1, "the URL size");
    CHECK(f.close_n == 1 && f.clear_n == 1 && !web_page_open() && !web_page_real(), "closed and cleared");
}

// Started shown: held at once; Appear does nothing more; RequestExit is reason 2
static void test_foreground(void) {
    reset();
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 0, &o);
    CHECK(f.hidden == 0 && f.hold_n == 1 && f.hold_last == 1, "shown and held at start");
    web_page_request_exit();
    CHECK(f.signal_n == 1 && f.hold_n == 2 && f.hold_last == 0, "request exit is reason 2");
    unsigned char rv[0x1018]; web_page_return(rv);
    CHECK(*(uint64_t *)rv == 2 && ((char *)rv)[8] == 0 && *(uint64_t *)(rv + 8 + 0x1000) == 0, "reason 2, no URL");
}

// A page that failed while hidden: the stand-in's ready message, then it closes when it appears
static void test_fail_hidden(void) {
    reset();
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 1, &o);
    web_page_failed("no renderer");
    CHECK(!web_page_real() && web_page_open() && f.signal_n == 0, "the stand-in while hidden");
    char buf[8]; size_t n = 1;
    CHECK(web_page_recv(buf, sizeof buf, &n) && n == 0, "the stand-in's empty ready message");
    web_page_appear();
    CHECK(f.signal_n == 1 && !web_page_real(), "the stand-in closes when it appears");
    unsigned char rv[0x1018]; web_page_return(rv);
    CHECK(*(uint64_t *)rv == 0 && f.close_n == 0, "reason 0, no close to a view that failed");
}

// A page that failed while shown: the stand-in ends it at once
static void test_fail_shown(void) {
    reset();
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 0, &o);
    web_page_failed("no renderer");
    CHECK(f.signal_n == 1 && f.hold_n == 2 && f.hold_last == 0 && !web_page_real(), "ended and released");
    unsigned char rv[0x1018]; web_page_return(rv);
    CHECK(*(uint64_t *)rv == 0, "reason 0");
}

// Finalize: a page still open is closed (reason 2) and the session ends
static void test_finalize(void) {
    reset();
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 1, &o);
    web_page_finalize();
    CHECK(f.signal_n == 1 && f.close_n == 1 && f.clear_n == 1 && !web_page_open(), "finalized");
    CHECK(web_page_needs_wait() == 0, "no wait");
}

// A second Start replaces the first: the old view is closed, the old hold released
static void test_replace(void) {
    reset();
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 0, &o);
    CHECK(f.open_n == 1 && f.hold_n == 1, "first");
    web_page_start("index.html", "http://localhost/", 1, &o);
    CHECK(f.open_n == 2 && f.close_n == 1 && f.hold_n == 2 && f.hold_last == 0, "replaced: closed and released");
    web_page_finalize();
}

// No web view: the stand-in answers (no hold, its ready message, closed when it appears)
static void test_no_view(void) {
    reset();
    g_open_rc = -1;
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 1, &o);
    CHECK(f.open_n == 1 && !web_page_real() && f.hold_n == 0, "the stand-in");
    char buf[8]; size_t n = 1;
    CHECK(web_page_recv(buf, sizeof buf, &n) && n == 0, "ready at once");
    web_page_appear();
    CHECK(f.signal_n == 1 && f.hold_n == 0, "closed when it appears, nothing held");
    web_page_return(NULL);
}

// After the session is over, late reports do nothing
static void test_late(void) {
    reset();
    dm_web_opts o = {0, 0};
    web_page_start("index.html", "http://localhost/", 0, &o);
    web_page_ended(3, "http://localhost/continue");
    web_page_return(NULL);
    int signal = f.signal_n, close = f.close_n;
    web_page_message("late", 4);
    web_page_ended(3, "http://localhost/continue");
    web_page_failed("late");
    char buf[8]; size_t n = 1;
    CHECK(!web_page_recv(buf, sizeof buf, &n), "a late message is dropped");
    CHECK(f.signal_n == signal && f.close_n == close, "late reports do nothing");
    CHECK(!web_page_open() && !web_page_real(), "no session");
}

int main(void) {
    snprintf(g_tmp, sizeof g_tmp, "/tmp/webp-XXXXXX");
    if (!mkdtemp(g_tmp)) { perror("mkdtemp"); return 2; }
    snprintf(g_romfs, sizeof g_romfs, "%s/updates/393216/program/2/romfs", g_tmp);
    snprintf(g_doc, sizeof g_doc, "%s/updates/393216/program/2/html/html-document", g_tmp);
    char page[2600];
    snprintf(page, sizeof page, "%s/launcher_pause_menu.htdocs/html/en-US/index.html", g_doc);
    char flat[2600];
    snprintf(flat, sizeof flat, "%s/index.html", g_doc);
    char parent[2600];
    snprintf(parent, sizeof parent, "%s/launcher_pause_menu.htdocs/html/en-US", g_doc);
    if (mkdirs(g_romfs) || mkdirs(parent) || touch(page) || touch(flat)) { perror("make the tree"); return 2; }
    web_page_set_ops(&ops);
    test_find();
    test_pack_root();
    test_hidden();
    test_foreground();
    test_fail_hidden();
    test_fail_shown();
    test_finalize();
    test_replace();
    test_no_view();
    test_late();
    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("ok\n");
    return 0;
}
