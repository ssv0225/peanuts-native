package dev.nxnative.android;

import java.io.File;
import java.net.URI;
import java.net.URISyntaxException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * The offline HTML page's pure policy, no Android classes, so {@code WebPauseJvmTest} checks it on a JVM: the callback URL that ends the page, the file requests a
 * WebView may serve from the HtmlDocument folder, the Switch buttons as the page's DOM keys and gamepad buttons (through {@link PadMap}, the host's DM_PAD_MAP and
 * label rules), and the game-to-page messages held until the shim is ready.
 * <p>
 * The page is Sunshine's {@code launcher_pause_menu.htdocs}: it moves its focus with DOM arrows (37 to 40), confirms with DOM A (32), and polls
 * {@code navigator.getGamepads()[0]} for B (0), − (8) and + (9); the shim presents those three there. A callback URL is an exact same-origin, same-port URL under the
 * callback's path (a path boundary, not a string prefix), and the first accepted one wins. Files are served only from the canonical HtmlDocument root.
 */
final class WebPauseProtocol {
    // PadMap.SOURCES indices of the D-pad keys (the hat axes use them too, as the host's map does)
    static final int SRC_UP = 12, SRC_DOWN = 13, SRC_LEFT = 14, SRC_RIGHT = 15;
    // PadMap.SWITCH indices the page acts on
    static final int SW_A = 0, SW_B = 1, SW_PLUS = 10, SW_MINUS = 11, SW_LEFT = 12, SW_UP = 13, SW_RIGHT = 14, SW_DOWN = 15;
    // DOM key events the page reads
    static final int DOM_A = 32, DOM_LEFT = 37, DOM_UP = 38, DOM_RIGHT = 39, DOM_DOWN = 40;
    // navigator.getGamepads()[0].buttons the page reads
    static final int PAD_B = 0, PAD_MINUS = 8, PAD_PLUS = 9;
    // A hat axis as directions
    static final int HAT_LEFT = 1, HAT_UP = 2, HAT_RIGHT = 4, HAT_DOWN = 8;

    /** One web input edge: a DOM key (kind DOM), or a virtual gamepad button (kind PAD). */
    static final class Edge {
        static final int DOM = 1, PAD = 2;
        final int kind, code;
        final boolean down;
        Edge(int kind, int code, boolean down) { this.kind = kind; this.code = code; this.down = down; }
        @Override public String toString() { return (kind == DOM ? "dom " : "pad ") + code + (down ? " down" : " up"); }
    }

    private final PadMap map;
    private final String callback;
    private final boolean[] keyDown = new boolean[PadMap.SOURCES.length];
    private final Map<Integer, Integer> hats = new HashMap<>();   // device -> HAT_* bits
    private final boolean[] targetDown = new boolean[16];
    private final ArrayDeque<String> outbox = new ArrayDeque<>();
    private boolean ready;
    private String exitUrl;

    WebPauseProtocol(PadMap map, String callback) {
        this.map = map != null ? map : PadMap.defaults(0);
        this.callback = callback == null || callback.isEmpty() ? "http://localhost/" : callback;
    }

    // ---- Callback URLs ----

    private static URI parse(String url) {
        if (url == null) return null;
        try { return new URI(url); } catch (URISyntaxException e) { return null; }
    }

    private static int defaultPort(String scheme) {
        return "https".equalsIgnoreCase(scheme) ? 443 : "http".equalsIgnoreCase(scheme) ? 80 : -1;
    }

    private static boolean sameOrigin(URI a, URI b) {
        if (a.getScheme() == null || b.getScheme() == null || !a.getScheme().equalsIgnoreCase(b.getScheme())) return false;
        if (a.getHost() == null || b.getHost() == null || !a.getHost().equalsIgnoreCase(b.getHost())) return false;
        if (!Objects.equals(a.getUserInfo(), b.getUserInfo())) return false;
        int ap = a.getPort() < 0 ? defaultPort(a.getScheme()) : a.getPort();
        int bp = b.getPort() < 0 ? defaultPort(b.getScheme()) : b.getPort();
        return ap == bp;
    }

    private static boolean pathPrefix(String cb, String nav) {
        if (cb == null || cb.isEmpty() || "/".equals(cb)) return true;   // the default prefix: every path of the origin
        if (nav == null) return false;
        if (nav.equals(cb)) return true;
        return nav.startsWith(cb.endsWith("/") ? cb : cb + "/");
    }

    /**
     * The full navigation URL when it is the callback (the page ended), else null. Same origin, exact scheme, host, user info and port; the callback's path is a prefix
     * at a path boundary; a callback query or fragment must match. The navigation keeps its own query and fragment.
     */
    static String callbackUrl(String callback, String nav) {
        URI c = parse(callback);
        URI n = parse(nav);
        if (c == null || n == null || !sameOrigin(c, n)) return null;
        URI cn = c.normalize(), nn = n.normalize();
        if (!pathPrefix(cn.getPath(), nn.getPath())) return null;
        if (c.getRawQuery() != null && !Objects.equals(c.getRawQuery(), n.getRawQuery())) return null;
        if (c.getRawFragment() != null && !Objects.equals(c.getRawFragment(), n.getRawFragment())) return null;
        return n.toString();
    }

    /** The exit URL this page goes to: the first accepted callback, later navigations are ignored (null when it is not one, or one arrived before). */
    String exit(String nav) {
        if (exitUrl != null) return null;
        String u = callbackUrl(callback, nav);
        if (u != null) exitUrl = u;
        return u;
    }

    String exitUrl() { return exitUrl; }

    // ---- Files ----

    /** Whether a URL is the page's fake origin: http, localhost, and no port or port 80. */
    static boolean pageOrigin(String url) { URI u = parse(url); return u != null && pageOrigin(u); }
    private static boolean pageOrigin(URI u) {
        if (!"http".equalsIgnoreCase(u.getScheme())) return false;
        if (u.getHost() == null || !"localhost".equalsIgnoreCase(u.getHost())) return false;
        return u.getPort() == -1 || u.getPort() == 80;
    }

    /** The Nintendo extension font the page's shim asks for: only on the page's own origin (no other host may draw the APK's asset). */
    static boolean pageFont(String url) {
        URI u = parse(url);
        return u != null && pageOrigin(u) && "/__dm_font/nintendo_ext.ttf".equals(u.getPath());
    }

    /**
     * The file a request for the page's fake origin (http://localhost/&lt;the document path&gt;) may serve: under the canonical root, an existing file. Null for
     * another scheme or host, an absolute path, a traversal ({@code ..}, encoded or not), a symlink out of the root, a directory, or a malformed URL.
     */
    static File resolve(File root, String url) {
        URI u = parse(url);
        if (u == null || !pageOrigin(u)) return null;
        String p = u.getPath();
        if (p == null || p.indexOf('\0') >= 0) return null;
        while (p.startsWith("/")) p = p.substring(1);
        try {
            File f = new File(root, p);
            String rp = root.getCanonicalPath(), fp = f.getCanonicalPath();
            if (!(fp.equals(rp) || fp.startsWith(rp + File.separator))) return null;
            return f.isFile() ? f : null;
        } catch (Exception e) {
            return null;
        }
    }

    /**
     * The file a page request may serve: under the document root as asked, else inside the document's own top folder. The page's stylesheet at
     * {@code launcher_pause_menu.htdocs/css/index.css} names its images {@code ../../img/...}, which the browser resolves to {@code /img/...}; the Switch's browser
     * finds that inside the document folder, and so does this (web_apple.m's serve: the same fallback).
     */
    static File resolvePage(File root, String top, String url) {
        File f = resolve(root, url);
        if (f != null || top == null || top.isEmpty() || !pageOrigin(url)) return f;
        URI u = parse(url);
        String p = u == null ? null : u.getPath();
        if (p == null) return null;
        while (p.startsWith("/")) p = p.substring(1);
        if (p.isEmpty() || p.contains("..") || p.equals(top) || p.startsWith(top + "/")) return null;   // no traversal through the fallback
        return resolve(root, "http://localhost/" + top + "/" + p);
    }

    /** The document path's first folder (the folder the page may reach its own files through): "a/b/c.html" is "a". */
    static String topFolder(String path) {
        String p = path == null ? "" : path;
        int q = p.indexOf('?'); if (q >= 0) p = p.substring(0, q);
        while (p.startsWith("/")) p = p.substring(1);
        int s = p.indexOf('/');
        return s < 0 ? p : p.substring(0, s);
    }

    /** The Content-Type of a served file, by its extension. */
    static String mime(String name) {
        int d = name == null ? -1 : name.lastIndexOf('.');
        String e = d < 0 ? "" : name.substring(d + 1).toLowerCase(Locale.ROOT);
        switch (e) {
        case "html": case "htm": return "text/html";
        case "css": return "text/css";
        case "js": return "application/javascript";
        case "json": return "application/json";
        case "png": return "image/png";
        case "jpg": case "jpeg": return "image/jpeg";
        case "gif": return "image/gif";
        case "svg": return "image/svg+xml";
        case "webp": return "image/webp";
        case "wav": return "audio/wav";
        case "mp3": return "audio/mpeg";
        case "ogg": case "oga": return "audio/ogg";
        case "m4a": return "audio/mp4";
        case "woff": return "font/woff";
        case "woff2": return "font/woff2";
        case "ttf": return "font/ttf";
        case "otf": return "font/otf";
        case "ico": return "image/x-icon";
        default: return "application/octet-stream";
        }
    }

    // ---- The page's document ----

    /**
     * The document loaded into the WebView: a 1280x720 viewport meta and the shim script before the page's own scripts. The page's own viewport meta is removed:
     * WebView takes the last one, so the page's {@code width=device-width} would otherwise lay the page out at the screen's device-independent width (833 px on a
     * 1920 px screen) and draw the 1280 px page 1.5 times too large. With this one, the layout viewport is 1280 wide and WebView fits it to the screen. The shim is
     * prepended to the entry HTML and loaded with loadDataWithBaseURL, so it runs at document start without AndroidX WebKit.
     */
    static String withShim(String html, String shim) {
        html = stripViewportMetas(html);   // the last viewport meta wins: ours is the only one
        String head = "<meta name=\"viewport\" content=\"width=1280,height=720,user-scalable=no\">\n"
                + "<style>html,body{background:transparent !important;}</style>\n"
                + "<script>\n" + shim + "\n</script>\n";
        int at = indexOfIgnoreCase(html, "<head");
        if (at >= 0) {
            int gt = html.indexOf('>', at);
            if (gt >= 0) return html.substring(0, gt + 1) + "\n" + head + html.substring(gt + 1);
        }
        at = indexOfIgnoreCase(html, "<html");
        if (at >= 0) {
            int gt = html.indexOf('>', at);
            if (gt >= 0) return html.substring(0, gt + 1) + "\n<head>\n" + head + "</head>\n" + html.substring(gt + 1);
        }
        return head + html;
    }

    private static final Pattern META_TAG = Pattern.compile("(?is)<meta\\b[^>]*>");
    private static final Pattern META_NAME = Pattern.compile("(?is)\\bname\\s*=\\s*(?:\"([^\"]*)\"|'([^']*)'|([^\\s\"'>/]+))");

    /**
     * The document without its viewport metas. HTML takes an unquoted attribute value too ({@code <meta name=viewport ...>}), and the attributes come in any order
     * and case, so each meta tag is inspected rather than the whole tag pattern matched.
     */
    static String stripViewportMetas(String html) {
        Matcher m = META_TAG.matcher(html);
        StringBuffer out = new StringBuffer(html.length());
        while (m.find()) {
            String tag = m.group();
            Matcher n = META_NAME.matcher(tag);
            boolean viewport = false;
            if (n.find()) {
                String name = n.group(1) != null ? n.group(1) : n.group(2) != null ? n.group(2) : n.group(3);
                viewport = name != null && name.trim().equalsIgnoreCase("viewport");
            }
            m.appendReplacement(out, viewport ? "" : Matcher.quoteReplacement(tag));
        }
        m.appendTail(out);
        return out.toString();
    }

    private static int indexOfIgnoreCase(String s, String want) {
        int n = want.length();
        for (int i = 0; i + n <= s.length(); i++) if (s.regionMatches(true, i, want, 0, n)) return i;
        return -1;
    }

    /** The base URL of the document: http://localhost/&lt;path&gt;?&lt;query&gt;, so location.search and every relative resource see what the game passed. */
    static String baseUrl(String path) {
        String p = path == null ? "" : path;
        int q = p.indexOf('?');
        String query = q >= 0 ? p.substring(q + 1) : null;
        if (q >= 0) p = p.substring(0, q);
        try {
            return new URI("http", null, "localhost", -1, "/" + p, query, null).toString();
        } catch (URISyntaxException e) {
            return "http://localhost/" + p + (query != null ? "?" + query : "");
        }
    }

    // ---- Input ----

    /** A gamepad key: false when the keycode is not a Button-mapping source. Repeats (a held key) are ignored. */
    List<Edge> key(int keycode, boolean down) {
        int src = PadMap.sourceOfKey(keycode);
        if (src < 0) return Collections.emptyList();
        keyDown[src] = down;
        return update();
    }

    /** A device's hat (AXIS_HAT_X / Y) as HAT_* bits; 0 releases that device. Direct changes release the old direction before the new one. */
    List<Edge> hat(int device, int mask) {
        if (mask == 0) hats.remove(device); else hats.put(device, mask);
        return update();
    }

    /** Every key let go, with the edges: the page keeps its input off while a launcher menu, an applet or the pause overlay has the screen. */
    List<Edge> releaseAll() {
        java.util.Arrays.fill(keyDown, false);
        hats.clear();
        return update();
    }

    /** Every key let go (the screen went: their releases never arrive). Emits no edge. */
    void clearInput() {
        java.util.Arrays.fill(keyDown, false);
        hats.clear();
        java.util.Arrays.fill(targetDown, false);
    }

    private List<Edge> update() {
        boolean[] src = keyDown.clone();
        for (int m : hats.values()) {
            if ((m & HAT_LEFT) != 0) src[SRC_LEFT] = true;
            if ((m & HAT_UP) != 0) src[SRC_UP] = true;
            if ((m & HAT_RIGHT) != 0) src[SRC_RIGHT] = true;
            if ((m & HAT_DOWN) != 0) src[SRC_DOWN] = true;
        }
        boolean[] now = new boolean[16];
        for (int i = 0; i < src.length; i++) {
            int t = map.target[i];
            if (src[i] && t >= 0 && t < now.length) now[t] = true;
        }
        List<Edge> edges = new ArrayList<>();
        edge(edges, now, SW_A, Edge.DOM, DOM_A);
        edge(edges, now, SW_B, Edge.PAD, PAD_B);
        edge(edges, now, SW_PLUS, Edge.PAD, PAD_PLUS);
        edge(edges, now, SW_MINUS, Edge.PAD, PAD_MINUS);
        edge(edges, now, SW_LEFT, Edge.DOM, DOM_LEFT);
        edge(edges, now, SW_UP, Edge.DOM, DOM_UP);
        edge(edges, now, SW_RIGHT, Edge.DOM, DOM_RIGHT);
        edge(edges, now, SW_DOWN, Edge.DOM, DOM_DOWN);
        return edges;
    }

    private void edge(List<Edge> out, boolean[] now, int target, int kind, int code) {
        if (now[target] == targetDown[target]) return;
        targetDown[target] = now[target];
        out.add(new Edge(kind, code, now[target]));
    }

    // ---- Game → page messages ----

    /** A content message from the game, held until the page's shim reports it is ready. */
    void post(String msg) { outbox.addLast(msg == null ? "" : msg); }

    /** The page's shim is installed and its message listener registered: older messages may be delivered now. */
    void ready() { ready = true; }
    boolean isReady() { return ready; }

    /** The messages to deliver, oldest first, and forget them; empty before the shim is ready. */
    List<String> takePending() {
        if (!ready || outbox.isEmpty()) return Collections.emptyList();
        List<String> all = new ArrayList<>(outbox);
        outbox.clear();
        return all;
    }

    /** A JavaScript string literal for {@link #takePending}'s messages (quotes, backslashes and line breaks escaped; no raw U+2028/2029). */
    static String jsString(String s) {
        StringBuilder b = new StringBuilder((s == null ? 0 : s.length()) + 2);
        b.append('"');
        if (s != null) for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
            case '"': b.append("\\\""); break;
            case '\\': b.append("\\\\"); break;
            case '\b': b.append("\\b"); break;
            case '\f': b.append("\\f"); break;
            case '\n': b.append("\\n"); break;
            case '\r': b.append("\\r"); break;
            case '\t': b.append("\\t"); break;
            default:
                if (c < 0x20 || c == '\u2028' || c == '\u2029') { b.append("\\u"); String h = Integer.toHexString(c); for (int k = h.length(); k < 4; k++) b.append('0'); b.append(h); }
                else b.append(c);
            }
        }
        b.append('"');
        return b.toString();
    }
}
