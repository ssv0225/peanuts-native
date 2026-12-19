// The nn::web offline HTML page session, portable: the page's life (hidden at boot, shown on Appear, its content messages both ways, its end), with a front end reached
// through web_page_ops so the same state machine runs in hle_web.c (the HLE adapter) and in tests/t_web.c on Linux. Path lookup (web_find) is here too.
#pragma once
#include <stddef.h>
#include <stdint.h>

// ShowOfflineHtmlPageArg's key repeat, in frames (0 = the browser's default)
typedef struct { uint32_t repeat_delay, repeat_pulse; } dm_web_opts;

typedef struct {
    int (*open)(const char *dir, const char *path, const char *callback, int hidden, const dm_web_opts *opts);   // 0 opened, -1 no web view
    void (*show)(void);
    void (*send)(const char *msg, size_t n);
    void (*close)(void);
    void (*hold)(int on);              // the page holds the game's input while shown
    void (*signal_event)(void);        // the guest's exit event
    void (*clear_event)(void);
    void (*log)(const char *line);
} web_page_ops;

void web_page_set_ops(const web_page_ops *ops);   // before any other call; the ops must outlive the session

// The folder that holds `path` (its query cut off): DM_HTML, its html-document and html<n>/html-document folders. 1 found, 0 not
int web_find(const char *path, char *dir, size_t n);

// A page: started hidden or shown; path is the document path with its query, callback the URL prefix whose loading ends it.
void web_page_start(const char *path, const char *callback, int hidden, const dm_web_opts *opts);
int web_page_appear(void);                 // show it; 1 (as OfflineWebSession::Appear)
int web_page_send_host(const char *msg, size_t n);   // a content message to the page; 1
int web_page_recv(char *buf, size_t n, size_t *out); // a content message from the page, oldest first; 1 taken
int web_page_needs_wait(void);
void web_page_request_exit(void);          // exit reason 2 at the game's request
void web_page_wait_end(void);
void web_page_return(void *rv);            // the result: u64 reason at +0, URL at +8 (0x1000 bytes), its size at +0x1008
void web_page_finalize(void);              // a page still open is closed (exit reason 2)
int web_page_open(void);                   // 1 while a page is started and not ended
int web_page_real(void);                   // 1 while a web view shows the page (0: the stand-in)

// The front end's reports (any thread): a content message from the page; the page ended (exit reason 0 end, 1 back, 3 callback URL,
// 4 window.close; url NULL = none); it could not be loaded
void web_page_message(const char *msg, size_t n);
void web_page_ended(uint32_t reason, const char *url);
void web_page_failed(const char *why);
