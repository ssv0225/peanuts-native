// The launcher's web view, the host's side of nn::web's offline pages (front.h): nxlaunch.c registers the callbacks that reach WebPause.java, and the launcher
// reports the page's messages and its end back through the nxhost_web_* entry points. Every entry may be called from any thread; the launcher works on its UI thread.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "../web_page.h"   // dm_web_opts (dm/host is an include dir of the host; nxlaunch has only dm/host/android)
#define NXHOST_API __attribute__((visibility("default")))

// open: dir = the HtmlDocument's html-document folder, path = the document path with its query, callback = the URL prefix whose loading ends the page, hidden =
// loaded without being shown. 0 = the launcher accepted it (the WebView is built on its UI thread; a failure arrives later as nxhost_web_failed), -1 = no web view.
typedef int (*nxhost_web_open_fn)(void *ctx, const char *dir, const char *path, const char *callback, int hidden, const dm_web_opts *opts);
typedef void (*nxhost_web_show_fn)(void *ctx);
typedef void (*nxhost_web_send_fn)(void *ctx, const char *msg, size_t n);
typedef void (*nxhost_web_close_fn)(void *ctx);
// Before nxhost_main: without it (or with open NULL) front_web_open answers -1 and the host's stand-in takes over
NXHOST_API void nxhost_web_callback(nxhost_web_open_fn open, nxhost_web_show_fn show, nxhost_web_send_fn send, nxhost_web_close_fn close, void *ctx);

// The launcher's reports (any thread): a content message from the page (nx.sendMessage), the page ended (exit reason 0 end, 1 back, 3 callback URL, 4 window.close;
// url NULL = none), and it could not be shown (the host's stand-in answers)
NXHOST_API void nxhost_web_message(const char *msg, size_t n);
NXHOST_API void nxhost_web_ended(uint32_t reason, const char *url);
NXHOST_API void nxhost_web_failed(const char *why);
