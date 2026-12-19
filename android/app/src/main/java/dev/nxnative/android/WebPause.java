package dev.nxnative.android;

import android.os.Handler;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.webkit.ConsoleMessage;
import android.webkit.JavascriptInterface;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Collections;
import java.util.List;

/**
 * The offline HTML page (nn::web) in a WebView over the game: Sunshine's launcher pause menu, built from the game's own HtmlDocument tree. The host's session
 * (dm/host/hle_web.c) starts it hidden at boot, shows it on Appear, and carries content messages both ways; this class is the Android front end (front_android.c,
 * nxlaunch.c). The page is loaded with {@code loadDataWithBaseURL} from a fake {@code http://localhost/} origin, with the committed shim (assets/web_pause.js) and a
 * 1280x720 viewport prepended, so the shim is in place before the page's scripts. Every resource request is served from the canonical HtmlDocument folder or answered
 * 403; only the page's callback URL may navigate, and it ends the session with reason 3.
 * <p>
 * States: opened (the host has a session), shown (the host called Appear), userVisible (the activity is resumed and not paused). The view is built hidden, and may be
 * rebuilt from the saved request when the activity is recreated. A failure (no file, no shim, a main-frame load error, a dead renderer, a closing screen) is reported
 * once through {@link Native#webFailed}; the host then answers with its stand-in.
 */
final class WebPause {
    private WebPause() {}

    private static final Handler UI = new Handler(Looper.getMainLooper());
    private static final java.util.concurrent.atomic.AtomicInteger REQUESTS = new java.util.concurrent.atomic.AtomicInteger();   // the first requests, for the run log
    private static final long READY_TIMEOUT_MS = 10000;   // a shim or page that never reports ready must not leave the game waiting
    private static volatile GameActivity screen;
    // UI thread only, except dir (read by shouldInterceptRequest on a WebView thread)
    private static volatile String dir;
    private static String docPath, callback;
    private static int repeatDelay, repeatPulse;
    private static WebPauseProtocol protocol;
    private static WebView view;
    private static boolean opened, shown, userVisible = true, ready, failed, ended;
    private static volatile int generation;   // the current WebView: callbacks from an older one are ignored
    private static boolean overlayHidden;     // a launcher menu took the screen: the page is hidden, its input released
    private static final Runnable READY_TIMEOUT = () -> { if (opened && !ready && !ended && !failed) reportFailed("the page did not become ready"); };
    private static final Runnable MENU_TICK = new Runnable() {
        @Override public void run() {
            if (!opened || ended || failed) return;
            GameActivity a = screen;
            boolean over = a != null && (InGamePanel.menusOpen(a) || CtrlScreen.showing());
            if (over && !overlayHidden) {
                overlayHidden = true;
                releaseInput();
                if (view != null) view.setVisibility(View.INVISIBLE);
            } else if (!over && overlayHidden) {
                overlayHidden = false;
                if (shown && userVisible && view != null) view.setVisibility(View.VISIBLE);
            }
            if (opened && !ended && !failed) UI.postDelayed(this, 100);
        }
    };

    // ---- The host's calls (nxlaunch.c; any thread) ----

    /** Open the page: true when the launcher took the request (the WebView is built on the UI thread; a failure follows through Native.webFailed). */
    @SuppressWarnings("unused")
    static boolean open(byte[] dirBytes, byte[] pathBytes, byte[] callbackBytes, boolean hidden, int delay, int pulse) {
        String d = utf8(dirBytes), p = utf8(pathBytes), c = utf8(callbackBytes);
        GameActivity a = screen;
        if (a == null || a.isFinishing() || a.isDestroyed()) return false;
        UI.post(() -> openOnUi(d, p, c, hidden, delay, pulse));
        return true;
    }

    @SuppressWarnings("unused")
    static void show() { UI.post(WebPause::showOnUi); }

    @SuppressWarnings("unused")
    static void send(byte[] msg) { String m = utf8(msg); UI.post(() -> sendOnUi(m)); }

    @SuppressWarnings("unused")
    static void close() { UI.post(WebPause::closeOnUi); }

    // ---- The game's screen (GameActivity) ----

    /** onCreate, before start()/attach(): a session still open after a recreation builds its view again from the saved request. */
    static void screen(GameActivity a) {
        screen = a;
        if (!opened || failed || ended) return;
        if (view != null && view.getContext() != a) destroyView();   // the old screen's view is going with it
        if (view == null) build(a);
        else if (shown && userVisible) view.setVisibility(View.VISIBLE);
    }

    /** onDestroy: the view goes; a screen closed for good reports the failure the host waits out. */
    static void gone(GameActivity a) {
        if (screen != a) return;
        screen = null;
        if (protocol != null) protocol.clearInput();
        if (a.isFinishing()) {
            if (opened && !ended && !failed) reportFailed("the game's screen closed");
            clearSession();
        } else {
            destroyView();   // recreated: screen() rebuilds it
        }
    }

    /** onPause / the launcher's Pause: the overlay owns the screen and the input until it comes back. */
    static void activityPaused() { releaseInput(); userVisible = false; if (view != null) view.setVisibility(View.INVISIBLE); }

    /** onResume / Continue: the page is shown again if the host still has it open and the launcher is not paused over it. */
    static void activityResumed(boolean canShow) {
        if (!canShow) releaseInput();   // the launcher's Paused overlay keeps the page hidden
        userVisible = true;
        if (view != null) view.setVisibility(canShow && shown && !ended && !overlayHidden ? View.VISIBLE : View.INVISIBLE);
    }

    /** A gamepad went: its hat and a held button must not stay down in the page. */
    static void deviceRemoved(int device) { releaseInput(); }

    /** Whether the page is on screen and has the controller now. */
    static boolean visible() { return opened && shown && userVisible && !overlayHidden && !ended && view != null && view.getVisibility() == View.VISIBLE; }

    // ---- Controller (GameActivity.dispatchKeyEvent / onGenericMotionEvent), UI thread ----

    /** A pad key for the page: true when it is the page's (or a mapped source's) and was consumed. Home, Back and the quick key stay the launcher's. */
    static boolean key(KeyEvent e) {
        if (!visible() || protocol == null) return false;
        int k = e.getKeyCode();
        if (k == PadPanel.KEY_MODE || k == KeyEvent.KEYCODE_BACK) return false;
        if (!padSource(e.getSource()) && !KeyEvent.isGamepadButton(k) && PadMap.sourceOfKey(k) < 0) return false;
        boolean down = e.getAction() == KeyEvent.ACTION_DOWN, up = e.getAction() == KeyEvent.ACTION_UP;
        if (!down && !up) return false;
        if (e.getRepeatCount() > 0) return true;   // a held key is one press for the page
        apply(protocol.key(k, down));
        return true;
    }

    /** The hat axes as the page's D-pad; true while the page is visible (the game's own stick is held by the host anyway). */
    static boolean hat(int device, float x, float y) {
        if (!visible() || protocol == null) return false;
        int mask = 0;
        if (x < -0.5f) mask |= WebPauseProtocol.HAT_LEFT;
        if (x > 0.5f) mask |= WebPauseProtocol.HAT_RIGHT;
        if (y < -0.5f) mask |= WebPauseProtocol.HAT_UP;
        if (y > 0.5f) mask |= WebPauseProtocol.HAT_DOWN;
        apply(protocol.hat(device, mask));
        return true;
    }

    private static boolean padSource(int source) {
        return (source & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD || (source & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                || (source & InputDevice.SOURCE_DPAD) == InputDevice.SOURCE_DPAD;
    }

    private static void apply(List<WebPauseProtocol.Edge> edges) {
        if (view == null || !ready || edges.isEmpty()) return;
        for (WebPauseProtocol.Edge e : edges) {
            if (e.kind == WebPauseProtocol.Edge.DOM) view.evaluateJavascript("window.__nxKey(" + e.code + "," + e.down + ")", null);
            else view.evaluateJavascript("window.__nxPad(" + e.code + "," + e.down + ")", null);
        }
    }

    /** The page loses the controller (a menu, a pause, a gamepad that went): every held key and hat comes up first. */
    static void releaseInput() {
        if (protocol == null) return;
        if (view == null || !ready) { protocol.clearInput(); return; }
        apply(protocol.releaseAll());
    }

    // ---- The page's reports (the shim's bridge; any thread) ----

    private static void onMessage(int gen, String m) {
        if (gen != generation || !opened || ended || failed) return;
        Native.webMessage(m.getBytes(StandardCharsets.UTF_8));
    }

    private static void onReady(int gen) {
        if (gen != generation || !opened || ended || failed || protocol == null) return;
        UI.removeCallbacks(READY_TIMEOUT);
        ready = true;
        protocol.ready();
        flush();
    }

    private static void onEnded(int gen, int reason, String url) {
        if (gen != generation || !opened || ended) return;
        ended = true;
        shown = false;
        if (view != null) view.setVisibility(View.INVISIBLE);
        Native.note("web: the page ended (reason " + reason + (url != null ? ", " + url : "") + ")");
        Native.webEnded(reason, url == null ? null : url.getBytes(StandardCharsets.UTF_8));
        UI.post(() -> clearIf(gen));   // the host has the result; the view is not needed (a later front_web_close is a no-op)
    }

    private static void reportFailed(int gen, String why) {
        if (gen != generation) return;
        reportFailed(why);
    }

    private static void reportFailed(String why) {
        if (failed || ended || !opened) return;
        UI.removeCallbacks(READY_TIMEOUT);
        int gen = generation;
        failed = true;
        shown = false;
        if (view != null) view.setVisibility(View.INVISIBLE);
        Native.note("[RED] web: " + why + "; the stand-in answers");
        Native.webFailed(why.getBytes(StandardCharsets.UTF_8));
        UI.post(() -> clearIf(gen));   // the host's stand-in owns the session now; a late callback finds nothing to do
    }

    // ---- UI thread ----

    private static void openOnUi(String d, String p, String c, boolean hidden, int delay, int pulse) {
        destroyView();
        dir = d; docPath = p; callback = c; repeatDelay = delay; repeatPulse = pulse;
        opened = true; shown = !hidden; userVisible = true; ready = false; failed = false; ended = false;
        protocol = null;
        GameActivity a = screen;
        if (a == null || a.isFinishing() || a.isDestroyed()) { reportFailed("no game screen for the page"); return; }
        overlayHidden = InGamePanel.menusOpen(a) || CtrlScreen.showing();   // a menu already over the game keeps the page hidden
        String id = String.valueOf(a.getIntent().getStringExtra("title_id"));
        protocol = new WebPauseProtocol(PadMap.parse(Prefs.padMap(a, id), 0), c);
        build(a);
        if (!failed) Native.note("web: the page goes to the launcher's WebView: " + p + " from " + d + (hidden ? " (hidden until it appears)" : ""));
        if (!failed && (delay > 0 || pulse > 0)) Native.note("web: the game's key repeat is " + delay + "/" + pulse + " frames (the page moves once a press)");
    }

    private static void showOnUi() {
        if (!opened || ended) return;
        shown = true;
        if (view != null && userVisible && !overlayHidden) { view.setVisibility(View.VISIBLE); view.requestFocus(); }
        else if (view == null && screen != null) build(screen);
    }

    private static void sendOnUi(String m) {
        if (!opened || ended || failed || protocol == null) return;
        protocol.post(m);
        flush();
    }

    private static void flush() {
        if (!ready || view == null) return;
        for (String m : protocol.takePending()) view.evaluateJavascript("window.__nxDispatch(" + WebPauseProtocol.jsString(m) + ")", null);
    }

    private static void closeOnUi() { clearSession(); }

    private static void clearIf(int gen) { if (gen == generation) clearSession(); }

    private static void clearSession() {
        destroyView();
        UI.removeCallbacks(READY_TIMEOUT);
        generation++;   // callbacks from the view that is going are refused
        opened = false; shown = false; ready = false; failed = false; ended = false;
        protocol = null; dir = null; docPath = null; callback = null;
        overlayHidden = false;
    }

    private static void destroyView() {
        UI.removeCallbacks(READY_TIMEOUT);
        UI.removeCallbacks(MENU_TICK);
        generation++;   // callbacks already queued by this view are refused
        if (view == null) return;
        ViewGroup parent = view.getParent() instanceof ViewGroup ? (ViewGroup) view.getParent() : null;
        if (parent != null) parent.removeView(view);
        view.stopLoading();
        view.destroy();
        view = null;
    }

    private static void build(GameActivity a) {
        if (docPath == null) { reportFailed("no page to open"); return; }
        ready = false;   // a rebuilt view (the screen was recreated) loads the page again
        int gen = ++generation;   // a callback from an older view is refused
        WebView w = new WebView(a);
        WebSettings s = w.getSettings();
        s.setJavaScriptEnabled(true);
        s.setAllowFileAccess(false);
        s.setAllowContentAccess(false);
        s.setAllowFileAccessFromFileURLs(false);
        s.setAllowUniversalAccessFromFileURLs(false);
        s.setDomStorageEnabled(false);
        s.setDatabaseEnabled(false);
        s.setCacheMode(WebSettings.LOAD_NO_CACHE);
        s.setUseWideViewPort(true);
        s.setLoadWithOverviewMode(true);
        s.setSupportZoom(false);
        s.setBuiltInZoomControls(false);
        s.setDisplayZoomControls(false);
        s.setMediaPlaybackRequiresUserGesture(false);
        s.setJavaScriptCanOpenWindowsAutomatically(false);
        s.setSupportMultipleWindows(false);
        s.setMixedContentMode(WebSettings.MIXED_CONTENT_NEVER_ALLOW);
        w.setBackgroundColor(Color.TRANSPARENT);   // the Switch browser's page is transparent: the game's last frame stays behind the menu
        w.setVerticalScrollBarEnabled(false);
        w.setHorizontalScrollBarEnabled(false);
        w.setOverScrollMode(View.OVER_SCROLL_NEVER);
        w.setFocusable(true);
        w.setFocusableInTouchMode(true);
        w.addJavascriptInterface(new Bridge(gen), "__nx");
        File pageDir;
        try { pageDir = dir == null ? null : new File(dir).getCanonicalFile(); }
        catch (Exception e) { reportFailed("the page folder is not readable: " + e.getMessage()); return; }
        String top = WebPauseProtocol.topFolder(docPath);
        w.setWebViewClient(new Client(gen, pageDir, top, a.getAssets()));
        w.setWebChromeClient(new Chrome());
        FrameLayout root = a.rootView();
        int at = root.indexOfChild(a.panelView());   // under the launcher's menus, over the game and its HUD
        root.addView(w, at < 0 ? root.getChildCount() : at, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        view = w;
        File doc = pageDir == null ? null : WebPauseProtocol.resolve(pageDir, WebPauseProtocol.baseUrl(docPath));
        if (doc == null) { reportFailed("the page is not under the HtmlDocument folder"); return; }
        String html;
        try { html = new String(Files.readAllBytes(doc.toPath()), StandardCharsets.UTF_8); }
        catch (Exception e) { reportFailed("the page could not be read: " + e.getMessage()); return; }
        String shim = asset(a, "web_pause.js");
        if (shim == null) { reportFailed("the page shim is missing from the APK"); return; }
        w.setVisibility(shown && userVisible && !overlayHidden ? View.VISIBLE : View.INVISIBLE);
        w.loadDataWithBaseURL(WebPauseProtocol.baseUrl(docPath), WebPauseProtocol.withShim(html, shim), "text/html", "utf-8", null);
        UI.removeCallbacks(READY_TIMEOUT);
        UI.postDelayed(READY_TIMEOUT, READY_TIMEOUT_MS);
        UI.removeCallbacks(MENU_TICK);
        UI.postDelayed(MENU_TICK, 100);
        if (shown && userVisible && !overlayHidden) w.requestFocus();
    }

    private static String asset(GameActivity a, String name) {
        try (InputStream in = a.getAssets().open(name)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] b = new byte[8192];
            for (int n; (n = in.read(b)) > 0;) out.write(b, 0, n);
            return out.toString("UTF-8");
        } catch (Exception e) {
            return null;
        }
    }

    private static String utf8(byte[] b) { return b == null ? "" : new String(b, StandardCharsets.UTF_8); }

    // ---- The WebView's bridge and clients ----

    private static final class Bridge {
        private final int gen;
        Bridge(int gen) { this.gen = gen; }
        @JavascriptInterface public void sendMessage(String m) { if (gen == generation) UI.post(() -> onMessage(gen, m)); }
        @JavascriptInterface public void ready() { if (gen == generation) UI.post(() -> onReady(gen)); }
        @JavascriptInterface public void ended(int reason) { if (gen == generation) UI.post(() -> onEnded(gen, reason, null)); }
        @JavascriptInterface public void failed(String why) { if (gen == generation) UI.post(() -> reportFailed(gen, why == null ? "the page failed" : why)); }
    }

    private static final class Client extends WebViewClient {
        private final int gen;
        private final File pageDir;   // the session's snapshot: a reentrant open or a recreated activity cannot change what this client serves
        private final String top;
        private final android.content.res.AssetManager assets;
        Client(int gen, File pageDir, String top, android.content.res.AssetManager assets) {
            this.gen = gen; this.pageDir = pageDir; this.top = top; this.assets = assets;
        }
        @Override public boolean shouldOverrideUrlLoading(WebView w, WebResourceRequest r) { return navigation(gen, r.getUrl() == null ? null : r.getUrl().toString()); }
        @SuppressWarnings("deprecation")
        @Override public boolean shouldOverrideUrlLoading(WebView w, String url) { return navigation(gen, url); }

        @Override public WebResourceResponse shouldInterceptRequest(WebView w, WebResourceRequest r) {
            Uri u = r.getUrl();
            if (u == null) return forbidden();
            String scheme = u.getScheme();
            if ("data".equalsIgnoreCase(scheme) || "blob".equalsIgnoreCase(scheme) || "about".equalsIgnoreCase(scheme)) return null;   // the document itself and WebView's own URLs
            if (gen != generation) return forbidden();
            if (WebPauseProtocol.pageFont(u.toString())) {   // the page's button icons, as web_apple.m serves them (GameFonts's stand-in), on the page's own origin only
                try { return new WebResourceResponse("font/ttf", null, assets.open("fonts/nintendo_ext.ttf")); }
                catch (Exception e) { return forbidden(); }
            }
            if (pageDir == null) return forbidden();
            File f = WebPauseProtocol.resolvePage(pageDir, top, u.toString());
            if (REQUESTS.incrementAndGet() <= 24) Native.note("web: request " + u + (f != null ? " -> file" : " -> denied") + " (gen " + gen + "/" + generation + ")");
            if (f == null || gen != generation) return forbidden();
            String mime = WebPauseProtocol.mime(f.getName());
            String enc = mime.startsWith("text/") || "application/javascript".equals(mime) || "application/json".equals(mime) || "image/svg+xml".equals(mime) ? "utf-8" : null;
            try { return new WebResourceResponse(mime, enc, new FileInputStream(f)); }
            catch (Exception e) { return forbidden(); }
        }

        @Override public void onReceivedError(WebView w, WebResourceRequest r, WebResourceError e) {
            if (gen == generation && r != null && r.isForMainFrame() && !ownScheme(r.getUrl())) reportFailed(gen, "the page did not load: " + (e == null ? "?" : e.getDescription()) + " for " + r.getUrl());
        }
        @Override public void onReceivedHttpError(WebView w, WebResourceRequest r, WebResourceResponse resp) {
            if (gen == generation && r != null && r.isForMainFrame() && !ownScheme(r.getUrl())) reportFailed(gen, "the page returned HTTP " + (resp == null ? "?" : resp.getStatusCode()) + " for " + r.getUrl());
        }
        @Override public boolean onRenderProcessGone(WebView w, RenderProcessGoneDetail d) {
            reportFailed(gen, "the page's renderer ended");
            return true;
        }
        @Override public void onPageStarted(WebView w, String url, Bitmap favicon) { }
        @Override public void onPageFinished(WebView w, String url) { }
    }

    private static boolean navigation(int gen, String url) {
        if (gen != generation || protocol == null || !opened || ended) return true;
        String exit = protocol.exit(url);
        if (exit != null) { onEnded(gen, 3, exit); return true; }
        Native.note("web: refused navigation to " + (url == null ? "?" : url));
        return true;
    }

    private static boolean ownScheme(Uri u) {
        String s = u == null ? null : u.getScheme();
        return s != null && ("data".equalsIgnoreCase(s) || "blob".equalsIgnoreCase(s) || "about".equalsIgnoreCase(s));
    }

    private static WebResourceResponse forbidden() {
        return new WebResourceResponse("text/plain", "utf-8", 403, "Forbidden", Collections.emptyMap(), new ByteArrayInputStream(new byte[0]));
    }

    private static final class Chrome extends WebChromeClient {
        @Override public boolean onConsoleMessage(ConsoleMessage m) {
            if (m != null && m.messageLevel() == ConsoleMessage.MessageLevel.ERROR) Native.note("web: console error: " + m.message() + " (" + m.sourceId() + ":" + m.lineNumber() + ")");
            return true;
        }
    }
}
