package dev.nxnative.android;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

/**
 * WebPauseProtocol (and PadMap) without Android: the callback URL that ends the page, the HtmlDocument file boundary, the Switch buttons as the page's DOM keys and
 * virtual gamepad, and the messages held until the shim is ready. Run by dm/tools/tests/test_android_web_pause.py.
 */
public final class WebPauseJvmTest {
    private WebPauseJvmTest() {}

    private static void check(boolean c, String what) {
        if (!c) throw new AssertionError(what);
    }

    public static void main(String[] args) throws Exception {
        urls();
        files();
        input();
        messages();
        document();
        System.out.println("ok");
    }

    private static void urls() {
        String base = "http://localhost/";
        for (String p : new String[] {"continue", "return_to_launcher", "request_play_1p", "request_play_2p"}) {
            check(("http://localhost/" + p).equals(WebPauseProtocol.callbackUrl(base, "http://localhost/" + p)), "Sunshine callback " + p);
        }
        check("http://localhost/continue?x=1#f".equals(WebPauseProtocol.callbackUrl(base, "http://localhost/continue?x=1#f")), "query and fragment kept");
        check(WebPauseProtocol.callbackUrl(base, "http://localhost.evil/continue") == null, "lookalike host refused");
        check(WebPauseProtocol.callbackUrl(base, "http://localhost:8080/continue") == null, "another port refused");
        check(WebPauseProtocol.callbackUrl(base, "https://localhost/continue") == null, "another scheme refused");
        check(WebPauseProtocol.callbackUrl(base, "not a url") == null, "malformed refused");
        check(WebPauseProtocol.callbackUrl(base, "/continue") == null, "relative refused");
        check(WebPauseProtocol.callbackUrl(base, null) == null, "null refused");
        check(WebPauseProtocol.callbackUrl("http://localhost/base", "http://localhost/base") != null, "the prefix itself");
        check(WebPauseProtocol.callbackUrl("http://localhost/base", "http://localhost/base/continue") != null, "under the prefix");
        check(WebPauseProtocol.callbackUrl("http://localhost/base", "http://localhost/basex") == null, "not a path boundary");
        check(WebPauseProtocol.callbackUrl("http://localhost/?a=1", "http://localhost/continue?a=1") != null, "callback query matched");
        check(WebPauseProtocol.callbackUrl("http://localhost/?a=1", "http://localhost/continue?a=2") == null, "callback query differs");
        WebPauseProtocol p = new WebPauseProtocol(PadMap.defaults(0), base);
        check("http://localhost/continue".equals(p.exit("http://localhost/continue")), "first exit taken");
        check(p.exit("http://localhost/return_to_launcher") == null, "a later exit ignored");
        check("http://localhost/continue".equals(p.exitUrl()), "the first exit kept");
    }

    private static void files() throws Exception {
        Path root = Files.createTempDirectory("webp");
        Files.write(root.resolve("a.html"), "x".getBytes("UTF-8"));
        Files.createDirectories(root.resolve("sub"));
        Files.write(root.resolve("sub/b.css"), "y".getBytes("UTF-8"));
        File r = root.toFile().getCanonicalFile();
        check(WebPauseProtocol.resolve(r, "http://localhost/a.html") != null, "a file under the root");
        check(WebPauseProtocol.resolve(r, "http://localhost/a.html?x=1") != null, "the query is not the path");
        check(WebPauseProtocol.resolve(r, "http://localhost/sub/b.css") != null, "a nested file");
        check(WebPauseProtocol.resolve(r, "http://localhost/sub/../a.html") != null, "a traversal that stays inside");
        check(WebPauseProtocol.resolve(r, "http://localhost/../a.html") == null, "a traversal out of the root");
        check(WebPauseProtocol.resolve(r, "http://localhost/%2e%2e/a.html") == null, "an encoded traversal out of the root");
        check(WebPauseProtocol.resolve(r, "http://localhost/etc/passwd") == null, "an absolute path is under the root only");
        check(WebPauseProtocol.resolve(r, "http://localhost/sub") == null, "a directory is not a file");
        check(WebPauseProtocol.resolve(r, "http://localhost.evil/a.html") == null, "another host refused");
        check(WebPauseProtocol.resolve(r, "http://localhost:8080/a.html") == null, "another port refused");
        check(WebPauseProtocol.resolve(r, "file:///etc/passwd") == null, "file: refused");
        Path out = Files.createTempFile("webp-outside", ".txt");
        Files.write(out, "z".getBytes("UTF-8"));
        try {
            Files.createSymbolicLink(root.resolve("link"), out);
            check(WebPauseProtocol.resolve(r, "http://localhost/link") == null, "a symlink out of the root refused");
        } catch (UnsupportedOperationException | java.io.IOException e) {
            // a filesystem without symlinks: the canonical check is covered by the traversals above
        }
        // The page's stylesheet names ../../img/x.png, which resolves to /img/x.png: the document's top folder is tried as well, as web_apple.m does
        Files.createDirectories(root.resolve("doc/img"));
        Files.write(root.resolve("doc/img/p.png"), "p".getBytes("UTF-8"));
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost/doc/img/p.png") != null, "a file inside the top folder");
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost/img/p.png") != null, "a file that climbed out of the top folder found in it");
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost/img/no.png") == null, "a missing file still denied");
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost/../a.html") == null, "a traversal still refused");
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost/%2e%2e/img/p.png") == null, "an encoded traversal through the fallback refused");
        check(WebPauseProtocol.resolvePage(r, "doc", "https://localhost/img/p.png") == null, "https through the fallback refused");
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost:8080/img/p.png") == null, "another port through the fallback refused");
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost.evil/img/p.png") == null, "a lookalike through the fallback refused");
        check(WebPauseProtocol.resolvePage(r, "../doc", "http://localhost/img/p.png") == null, "a top folder that climbs out refused");
        check(WebPauseProtocol.resolvePage(r, "doc", "http://localhost/doc/img/p.png") != null, "a file already under the top is served as asked");
        check("index.html".equals(WebPauseProtocol.topFolder("index.html")), "a root-level document's top is its own name");
        check(WebPauseProtocol.pageFont("http://localhost/__dm_font/nintendo_ext.ttf"), "the font on the page's own origin");
        check(!WebPauseProtocol.pageFont("https://localhost/__dm_font/nintendo_ext.ttf"), "the font over https refused");
        check(!WebPauseProtocol.pageFont("http://localhost:8080/__dm_font/nintendo_ext.ttf"), "the font on another port refused");
        check(!WebPauseProtocol.pageFont("http://localhost.evil/__dm_font/nintendo_ext.ttf"), "the font on a lookalike host refused");
        check("doc".equals(WebPauseProtocol.topFolder("/doc/sub/index.html?x=1")), "the top folder from a document path");
        check("text/css".equals(WebPauseProtocol.mime("a.css")), "css");
        check("audio/wav".equals(WebPauseProtocol.mime("x.WAV")), "wav, any case");
        check("application/octet-stream".equals(WebPauseProtocol.mime("x.bin")), "unknown");
    }

    private static void input() {
        WebPauseProtocol p = new WebPauseProtocol(PadMap.defaults(0), "http://localhost/");
        List<WebPauseProtocol.Edge> e = p.key(PadMap.KEYCODES[0], true);   // BUTTON_A, bottom: Switch B
        check(e.size() == 1 && e.get(0).kind == WebPauseProtocol.Edge.PAD && e.get(0).code == WebPauseProtocol.PAD_B && e.get(0).down, "position: A is B");
        e = p.key(PadMap.KEYCODES[0], false);
        check(e.size() == 1 && e.get(0).kind == WebPauseProtocol.Edge.PAD && e.get(0).code == WebPauseProtocol.PAD_B && !e.get(0).down, "B release");
        e = p.key(PadMap.KEYCODES[1], true);   // BUTTON_B, right: Switch A
        check(e.size() == 1 && e.get(0).kind == WebPauseProtocol.Edge.DOM && e.get(0).code == WebPauseProtocol.DOM_A && e.get(0).down, "position: B is A");

        WebPauseProtocol labelled = new WebPauseProtocol(PadMap.defaults(1), "http://localhost/");
        e = labelled.key(PadMap.KEYCODES[0], true);
        check(e.size() == 1 && e.get(0).kind == WebPauseProtocol.Edge.DOM && e.get(0).code == WebPauseProtocol.DOM_A, "labelled: A is A");
        labelled.key(PadMap.KEYCODES[0], false);

        WebPauseProtocol mapped = new WebPauseProtocol(PadMap.parse("BUTTON_A=A", 0), "http://localhost/");
        e = mapped.key(PadMap.KEYCODES[0], true);
        check(e.size() == 1 && e.get(0).kind == WebPauseProtocol.Edge.DOM && e.get(0).code == WebPauseProtocol.DOM_A, "DM_PAD_MAP: A stays A");
        mapped.key(PadMap.KEYCODES[0], false);

        WebPauseProtocol h = new WebPauseProtocol(PadMap.defaults(0), "http://localhost/");
        e = h.hat(1, WebPauseProtocol.HAT_UP);
        check(e.size() == 1 && e.get(0).kind == WebPauseProtocol.Edge.DOM && e.get(0).code == WebPauseProtocol.DOM_UP && e.get(0).down, "hat up");
        e = h.hat(1, WebPauseProtocol.HAT_RIGHT);
        check(e.size() == 2 && e.get(0).code == WebPauseProtocol.DOM_UP && !e.get(0).down && e.get(1).code == WebPauseProtocol.DOM_RIGHT && e.get(1).down, "up to right: release then press");
        e = h.hat(1, 0);
        check(e.size() == 1 && e.get(0).code == WebPauseProtocol.DOM_RIGHT && !e.get(0).down, "hat neutral releases");

        e = h.hat(1, WebPauseProtocol.HAT_UP);
        h.hat(2, WebPauseProtocol.HAT_UP);
        e = h.hat(1, 0);
        check(e.isEmpty(), "a second device still holds up");
        e = h.hat(2, 0);
        check(e.size() == 1 && e.get(0).code == WebPauseProtocol.DOM_UP && !e.get(0).down, "the last device releases up");

        WebPauseProtocol r = new WebPauseProtocol(PadMap.defaults(0), "http://localhost/");
        r.key(PadMap.KEYCODES[1], true);
        r.clearInput();   // the screen went: the release never came
        e = r.hat(1, WebPauseProtocol.HAT_UP);
        check(e.size() == 1 && e.get(0).code == WebPauseProtocol.DOM_UP && e.get(0).down, "a released key leaves no state behind");
        e = r.key(PadMap.KEYCODES[1], true);
        check(e.size() == 1 && e.get(0).code == WebPauseProtocol.DOM_A && e.get(0).down, "the key presses again after a reattach");

        // A menu, a pause or a gamepad that went takes the page's input: the held keys and hats come up first
        WebPauseProtocol rel = new WebPauseProtocol(PadMap.defaults(0), "http://localhost/");
        rel.key(PadMap.KEYCODES[1], true);
        rel.hat(1, WebPauseProtocol.HAT_UP);
        List<WebPauseProtocol.Edge> up = rel.releaseAll();
        check(up.size() == 2 && up.get(0).code == WebPauseProtocol.DOM_A && !up.get(0).down && up.get(1).code == WebPauseProtocol.DOM_UP && !up.get(1).down, "releaseAll: every held target up");
        check(rel.releaseAll().isEmpty(), "releaseAll is idempotent");
    }

    private static void messages() {
        WebPauseProtocol p = new WebPauseProtocol(PadMap.defaults(0), "http://localhost/");
        p.post("a");
        p.post("b");
        check(p.takePending().isEmpty(), "held before ready");
        p.ready();
        List<String> got = p.takePending();
        check(got.size() == 2 && got.get(0).equals("a") && got.get(1).equals("b"), "delivered in order");
        check(p.takePending().isEmpty(), "taken once");
        p.post("c");
        got = p.takePending();
        check(got.size() == 1 && got.get(0).equals("c"), "later message");
        check("\"a\\n\\\"b\\\\c\"".equals(WebPauseProtocol.jsString("a\n\"b\\c")), "js escaping");
        check("\"\\u2028\"".equals(WebPauseProtocol.jsString("\u2028")), "U+2028 escaped");
    }

    private static void document() {
        String html = "<!DOCTYPE html>\n<html><head>\n"
                + "<meta name=\"viewport\" content=\"width=device-width,height=device-height\" />\n"
                + "<meta name=viewport content=\"width=device-width\">\n"
                + "<META CONTENT='width=device-width' NAME='viewport'>\n"
                + "<meta content=\"width=device-width\" name=Viewport>\n"
                + "<meta charset=\"utf-8\" />\n</head><body><script src=\"../../js/index.js\"></script></body></html>";
        String out = WebPauseProtocol.withShim(html, "SHIM");
        int meta = out.indexOf("width=1280"), shim = out.indexOf("SHIM"), charset = out.indexOf("charset");
        check(meta > 0 && shim > meta && charset > shim, "the viewport and the shim come before the page's head");
        check(out.indexOf("device-width") < 0, "the page's own viewport declarations are removed (quoted, unquoted and any case)");
        int count = 0;
        for (int i = out.toLowerCase(java.util.Locale.ROOT).indexOf("viewport"); i >= 0; i = out.toLowerCase(java.util.Locale.ROOT).indexOf("viewport", i + 1)) count++;
        check(count == 1, "exactly one viewport meta remains (the injected one)");
        check(out.indexOf("</script>") > shim, "the shim is a script block");
        check("http://localhost/a/b.html?game=sunshine&current_assist=on".equals(WebPauseProtocol.baseUrl("a/b.html?game=sunshine&current_assist=on")), "base url with the query");
        check("http://localhost/a/b.html".equals(WebPauseProtocol.baseUrl("a/b.html")), "base url without a query");
    }
}
