package dev.nxnative.android;

import android.content.Context;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Whether a pack folder fits the picked game folder and this APK, in three parts, each with a sentence the user can act on:
 * <ul>
 * <li>{@link #build}: the pack is of the game build in the folder. pack.tsv's version and its build rows (main=…, sdk=…: the NSO build IDs the code was rewritten
 *     from) against the folder's update of that version, and that build against the builds this APK's host of that game supports (game.tsv build rows, Profile.buildMap).
 *     A mismatch means the rewritten code is of another game version: the game would crash, so the launcher does not start it and offers Prepare again.</li>
 * <li>{@link #shaders}: the pack has this APK's shader library (Pack.libraryProblem).</li>
 * <li>{@link #code} (slower: hashes the modules, so it runs off the main thread): the pack's code was rewritten by this APK's rewriter. The key
 *     scripts/pack_android.py writes as &lt;module&gt;.android.key (rewrite_key: the rewriter's files, the module, the profile's patches.py, patches.tsv and game.tsv's build rows) is
 *     computed here (RewriteKey, which also accepts a key made with an earlier rewriter file of identical output, dm/tools/rewriter_equiv, and one of the earlier
 *     formula over the whole game.tsv, the APK's or the pack's copy when its build rows are the APK's) from the tools in the APK (assets/pack/tools.zip) and the folder's module
 *     (a remote APK: with the game's game.tsv and patches.tsv from its build kit on the phone, as Kits.place gave them to the build). Another key is not an error: a pack made by an earlier commit
 *     usually runs; the card says so and Prepare again brings the code up to date (the shaders are kept).</li>
 * </ul>
 */
final class PackCheck {
    private PackCheck() {}

    /** A module of the pack's version in a game (BuildCheck.mod) */
    static BuildCheck.Mod mod(File game, String version, String m) { return BuildCheck.mod(game, version, m); }

    /**
     * null when the pack's code can be started with the game folder, else why not: a module whose rewrite did not finish (no key file: Pack.unfinishedModule),
     * a job rewriting this pack's code now or stopped while it did (the job beside the dump, or the one the launcher shows), or code of another game build (build)
     */
    static String blocking(Context c, Pack p, File game) {
        String m = p.unfinishedModule();
        if (m != null) return "The pack's game code is unfinished (" + m + ".android.key is missing: an update of the pack was stopped part way). Prepare again finishes it (a few minutes; shaders are kept).";
        Job j = rewriting(c, p.dir, game, p.titleId);
        if (j != null) return "The pack's game code is being rewritten (" + j.name() + ": " + j.statusText(false) + "). Let preparing finish first.";
        return build(p, game);
    }

    /** The job that is rewriting the code of this pack folder or stopped while it did (its rewrite step is running in job.json), else null */
    static Job rewriting(Context c, File packDir, File game, String titleId) {
        File[] cands = {Job.remembered(c), Job.fileOf(DumpCheck.workOf(game, titleId))};
        for (File f : cands) {
            if (f == null || !f.isFile()) continue;
            try {
                Job j = Job.read(f);
                if (j.pack().getAbsolutePath().equals(packDir.getAbsolutePath()) && !"done".equals(j.state()) && "running".equals(j.stepState("rewrite"))) return j;
            } catch (IOException e) {
                // not a job of this app's format: it rewrites nothing
            }
        }
        return null;
    }

    /** null when the pack's code is of the game build in the folder and of a build this APK supports, else why not (BuildCheck.build; the build IDs that differ are in the message) */
    static String build(Pack p, File game) { return BuildCheck.build(p, game).message; }

    /** null when the pack has this APK's shader library, else why not */
    static String shaders(File packDir, String titleId) { return Pack.libraryProblem(packDir, titleId); }

    // ---- The rewriter's key (slow: off the main thread) ----

    private static final Map<String, Boolean> codeCache = new HashMap<>();
    private static final Object CODE_LOCK = new Object();
    private static Map<String, byte[]> tools;   // the rewriter's files from the APK's tools.zip, by repository path

    /**
     * True when every module's &lt;module&gt;.android.key in the pack is the key this APK's rewriter makes from the folder's module, false when one differs,
     * null when it cannot be told (no tools in this APK, or no key file). Cached by the files' sizes and times, in memory and across launches (Verdict, stored per pack with the APK's install time; only true or false).
     */
    static Boolean code(Context c, Pack p, File game) {
        String[] mods = p.modules;
        String gv = p.gameVersion(game);   // the dump's version with the pack's build (BuildCheck.build)
        StringBuilder id = new StringBuilder(p.dir.getPath()).append('|').append(game.getPath());
        for (String m : mods) {
            File k = new File(p.dir, m + ".android.key");
            id.append('|').append(k.length()).append(':').append(k.lastModified()).append(':').append(mod(game, gv, m).stamp());
            Profile prof = Profile.of(p.titleId);
            if (prof != null) for (String v : prof.variants.split(",")) {   // a variant's key (<pack>/<variant>/<module>.android.key) made since
                int eq = v.indexOf('='); if (eq <= 0) continue;
                File vk = new File(new File(p.dir, v.substring(0, eq)), m + ".android.key");
                id.append('|').append(vk.length()).append(':').append(vk.lastModified());
            }
        }
        File gt = new File(p.dir, "game.tsv");   // the pack's copy: an earlier key may have been made with it (RewriteKey)
        id.append('|').append(gt.length()).append(':').append(gt.lastModified());
        File kit = dev.peanuts.build.Kits.kit(c, p.titleId);   // PEANUTS: a remote APK makes the key from the game's kit (codeNow): another kit, another verdict
        if (kit != null) id.append('|').append(kit.getName()).append(':').append(kit.length()).append(':').append(kit.lastModified());
        synchronized (codeCache) {
            if (codeCache.containsKey(id.toString())) return codeCache.get(id.toString());
        }
        // The verdict of an earlier launch for the same files and the same APK: no decode at all (a normal start). Unknown (null) is never stored; a store that cannot
        // be read is no store (Forgejo #214: the check ran again at every start, and a crash in it kept the app from starting)
        String apk = apkStamp(c);
        String stamp = Verdict.stamp(id.toString(), apk);
        String slot = Verdict.stamp(p.dir.getPath() + "|" + game.getPath(), "slot").substring(0, 24);
        Boolean stored = apk == null ? null : Verdict.read(k -> Prefs.open(c, "packcheck").getString(k, null), slot, stamp);
        if (stored != null) { synchronized (codeCache) { codeCache.put(id.toString(), stored); } return stored; }
        // One check at a time: every game card checks on its own thread, and each hashes whole modules (streamed, but a ~33 MiB compressed extent and the zstd window
        // are in the heap per check). An out-of-memory is "cannot judge" (null), not a crash: a last net for a heap too small even for one streamed module, not the fix
        // (the fix is Nup.hashTo, which keeps no whole module); it is not cached or stored, so a later launch tries again
        Boolean r;
        synchronized (CODE_LOCK) {
            synchronized (codeCache) { if (codeCache.containsKey(id.toString())) return codeCache.get(id.toString()); }   // another card made it while this one waited
            try { r = codeNow(c, p, game); } catch (OutOfMemoryError e) { android.util.Log.w("nxnative", p.titleId + ": the code check ran out of memory; its result is left unknown"); return null; }
        }
        if (apk != null) Verdict.keep((k, v) -> Prefs.open(c, "packcheck").edit().putString(k, v).commit(), slot, stamp, r);
        synchronized (codeCache) { codeCache.put(id.toString(), r); }
        return r;
    }

    /** What changes with the APK (its rewriter and tools): its version and install/update time */
    private static String apkStamp(Context c) {
        try {
            android.content.pm.PackageInfo i = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            return i.versionName + ":" + i.lastUpdateTime;
        } catch (Exception e) { return null; }   // unknown APK: nothing is read from or kept in the store
    }

    private static KeyCache keyCache;

    /** RewriteKey.Accepts's answers, kept in the app's files (KeyCache): a cold start does not decompress and hash every built game's code again */
    private static synchronized KeyCache keyCache(Context c) {
        if (keyCache == null) keyCache = new KeyCache(new File(c.getApplicationContext().getFilesDir(), "rewrite-keys.tsv"));
        return keyCache;
    }

    private static Boolean codeNow(Context c, Pack p, File game) {
        if (p.arch32) {   // the dedicated AArch32 pack: keys bind each module's translated outputs to the original NSO bytes; no A64 rewriter key
            for (String m : p.modules) {
                File kf = new File(p.dir, m + ".android.key");
                if (!kf.isFile()) return null;
                BuildCheck.Mod nso = mod(game, p.gameVersion(game), m);
                if (nso.error != null || !nso.exists()) return null;
                try {
                    java.security.MessageDigest h = java.security.MessageDigest.getInstance("SHA-256");
                    nso.hash(h);
                    StringBuilder b = new StringBuilder();
                    for (byte x : h.digest()) b.append(String.format("%02x", x & 0xff));
                    String want = b.toString() + " arch32";
                    String have = new String(Files.readAllBytes(kf.toPath()), StandardCharsets.UTF_8).trim();
                    if (!want.equals(have)) return false;
                } catch (IOException | java.security.NoSuchAlgorithmException e) {
                    return null;
                }
            }
            return true;
        }
        Map<String, byte[]> t = tools(c);
        if (t == null) return null;
        String gd = "dm/games/" + p.titleId + "/";
        if (dev.peanuts.build.Kits.remote()) {
            // PEANUTS: a remote APK's build hashed the game's folder as Kits.place left it: the kit's game.tsv and patches.tsv (a remote tools.zip has no patches.tsv,
            // and a kit fix may change either), the APK's patches.py. So the key is made from the same kit (the unchecked one, the pinned one the build took, else the
            // manifest's); without it on the phone the key cannot be told. This also covers a game a build kit added (Kits.overlay), whose game.tsv tools.zip lacks
            Map<String, byte[]> kit = dev.peanuts.build.Kits.keyFiles(c, p.titleId);
            if (kit == null || !kit.containsKey(gd + "game.tsv")) return null;
            t = RewriteKey.placed(t, gd, kit);
        } else if (!t.containsKey(gd + "game.tsv")) return null;   // the APK carries the profiles of its own games only: another game's pack is not this APK's to judge
        byte[] packGt = null;   // the game.tsv the pack was made with (pack_android.py copies it after the rewrite): an earlier formula's key counts with it (RewriteKey)
        File gf = new File(p.dir, "game.tsv");
        try { if (gf.isFile()) packGt = Files.readAllBytes(gf.toPath()); } catch (IOException e) { packGt = null; }
        for (String m : p.modules) {
            File kf = new File(p.dir, m + ".android.key");
            BuildCheck.Mod nso = mod(game, p.gameVersion(game), m);
            if (!kf.isFile()) { android.util.Log.w("nxnative", p.titleId + ": the pack has no " + kf.getName() + ": its rewrite did not finish (or the pack is from before keys); ⋯ › Prepare again remakes it"); return null; }
            if (!nso.exists()) return null;
            try {
                String have = new String(Files.readAllBytes(kf.toPath()), StandardCharsets.UTF_8).trim();
                RewriteKey.Accepts ok = new RewriteKey.Accepts(keyCache(c), nso::source, t, BuildConfig.NX_REWRITER.split(" "), gd, m, nso::hash, packGt);   // answers kept across starts (KeyCache)
                if (!ok.test(have)) return false;   // this rewriter's key, an equivalent one's, an earlier formula's (RewriteKey)
                // The profile's variants of this module (game.tsv variant rows: a native 4:3 mod), rewritten into <pack>/<variant>/ and keyed "<module key> variant=<name>"
                // (pack_android.py rewrite_variants): a pack from before the variant, or with a stale one, is out of date too (Prepare again adds it)
                Profile prof = Profile.of(p.titleId);
                if (prof != null) for (String v : prof.variants.split(",")) {
                    int eq = v.indexOf('='); if (eq <= 0) continue;
                    String name = v.substring(0, eq);
                    if (!variantModules(t.get(gd + "game.tsv"), name).contains(m)) continue;
                    File vk = new File(new File(p.dir, name), m + ".android.key");
                    if (!vk.isFile()) return false;
                    String vh = new String(Files.readAllBytes(vk.toPath()), StandardCharsets.UTF_8).trim(), suffix = " variant=" + name;
                    if (!vh.endsWith(suffix) || !ok.test(vh.substring(0, vh.length() - suffix.length()))) return false;
                }
            } catch (IOException e) {
                return null;
            }
        }
        // The UI at the picture's shape (game.tsv ue_ui_layout, pack_android.py ui_overlay): a pack from before it has no ui_shape row; Prepare again (its pack step) adds it.
        // A pack step that tried and failed writes the row as "-", so the check does not ask again and again
        byte[] gt = t.get(gd + "game.tsv");
        if (gt != null && new String(gt, StandardCharsets.UTF_8).replace("\r", "").contains("\nue_ui_layout\t")) {
            if (p.uiShape.isEmpty()) return false;
            byte[] tool = t.get("dm/tools/ue_ui_aspect.py");   // made by another tool or from other rows: Prepare again remakes it
            if (!p.uiShape.equals("-") && tool != null && !uiStamp(tool, gt).equals(uiStampOf(new File(p.dir, p.uiShape)))) return false;
        }
        return true;
    }

    /** ue_ui_aspect.py stamp(): sha256 of the tool (CRLF as LF), a NUL, and the profile's ue_ui rows joined by LF; the first 16 hex digits */
    static String uiStamp(byte[] tool, byte[] gameTsv) {
        try {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("SHA-256");
            md.update(new String(tool, StandardCharsets.ISO_8859_1).replace("\r\n", "\n").getBytes(StandardCharsets.ISO_8859_1));
            md.update((byte) 0);
            StringBuilder rows = new StringBuilder();
            for (String l : new String(gameTsv, StandardCharsets.UTF_8).replace("\r", "").split("\n", -1))
                if (l.startsWith("ue_ui")) { if (rows.length() > 0) rows.append('\n'); rows.append(l.trim()); }
            md.update(rows.toString().getBytes(StandardCharsets.UTF_8));
            StringBuilder h = new StringBuilder();
            for (byte b : md.digest()) h.append(String.format(java.util.Locale.ROOT, "%02x", b));
            return h.substring(0, 16);
        } catch (java.security.NoSuchAlgorithmException e) { return ""; }
    }

    /** The stamp row of a pack's UI overlay folder (ue_ui_aspect.tsv), "" without one */
    static String uiStampOf(File dir) {
        try {
            for (String l : Files.readAllLines(new File(dir, "ue_ui_aspect.tsv").toPath(), StandardCharsets.UTF_8))
                if (l.startsWith("stamp\t")) return l.substring(6).trim();
        } catch (IOException e) { /* none */ }
        return "";
    }

    /** The modules game.tsv's variant row of that name rewrites (pack_android.py variants: its second cell, main when empty) */
    static List<String> variantModules(byte[] gameTsv, String name) {
        List<String> out = new java.util.ArrayList<>();
        if (gameTsv == null) return out;
        for (String row : new String(gameTsv, StandardCharsets.UTF_8).split("\n")) {
            String[] c = row.split("\t", -1);
            if (c.length > 1 && c[0].trim().equals("variant") && c[1].trim().equals(name)) {
                String mods = c.length > 2 && !c[2].trim().isEmpty() ? c[2].trim() : "main";
                for (String m : mods.replace(',', ' ').split(" +")) if (!m.isEmpty()) out.add(m);
            }
        }
        return out;
    }

    /**
     * dm/tools/*.py, dm/tools/rewriter_equiv/* and dm/games/&lt;id&gt;/{patches.py,patches.tsv,game.tsv} from assets/pack/tools.zip; null without it (-PnxPackEngine=fake).
     * A remote tools.zip has each game's game.tsv and patches.py only: codeNow takes the rest from the game's kit
     */
    private static synchronized Map<String, byte[]> tools(Context c) {
        if (tools != null) return tools;
        Map<String, byte[]> out = new HashMap<>();
        try (InputStream in = c.getAssets().open("pack/tools.zip"); ZipInputStream z = new ZipInputStream(in)) {
            ZipEntry e;
            while ((e = z.getNextEntry()) != null) {
                String n = e.getName();
                boolean want = n.startsWith("dm/tools/") && n.indexOf('/', 9) < 0 || n.startsWith(RewriteKey.EQUIV) && n.indexOf('/', RewriteKey.EQUIV.length()) < 0
                        || n.startsWith("dm/games/") && (n.endsWith("/patches.py") || n.endsWith("/patches.tsv") || n.endsWith("/game.tsv"));
                if (want && !e.isDirectory()) out.put(n, Streams.readAll(z));   // PEANUTS: Android 12 (Streams: the same call from API 33)
            }
        } catch (IOException e) {
            return null;
        }
        tools = out;
        return tools;
    }
}
