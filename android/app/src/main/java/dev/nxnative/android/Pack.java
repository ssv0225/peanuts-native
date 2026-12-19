package dev.nxnative.android;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/** A pack folder made by scripts/pack_android.py (its pack.tsv) and what it says about a game folder. */
final class Pack {
    static final int FORMAT = 1;   // never raised (a raise makes every pack stale): a new fact is a new optional row, which this reader skips when it does not know it (Contract)

    final File dir;
    final String titleId, name, version;
    final String romfsRel;
    final String shadersRel;   // the shader library's path in the pack (its "shaders" row), null when the pack has none
    final boolean simulated;   // made by the on-device flow's simulated engine (FakeEngine): a placeholder, never started
    final boolean arch32;      // architecture prototype pack: AArch32 modules (main.bin, .tr.bin, .tr.idx, .fixups.tsv), never the A64 rewriter's outputs
    final Map<Integer, String> aoc = new LinkedHashMap<>();   // DLC index → its RomFS folder inside the game folder (a .nup game: <name>.nup:addon/<tid>/romfs beside it)
    final String[] modules;   // the profile's modules, rewritten in the pack
    final List<String> builds;   // "main=<build ID>" rows: the NSO builds the code was rewritten from (PackCheck.build)
    final String packer;   // the commit of the tools that made it ("" when not recorded)
    final Contract contract;   // its optional contract rows (rewrite_key, chain, packer): empty for a pack from before them
    final String madeBy;   // its made_by row: "app <version>" when this app's pack step made it, "" for a pack from other tools (or from before the row)
    final String uiShape;   // its ui_shape row: the RomFS overlay folder with the game's widgets re-anchored for another picture shape (pack_android.py ui_overlay), "-" when its pack step could not make it, "" when none
    final Map<String, String> scenes = new LinkedHashMap<>();   // its scene_res rows: Scene resolution preset → its RomFS overlay folder in the pack (SceneRes; none from older packs)
    // PEANUTS begin: its variant rows (pack_android.py variant_overlays): a variant whose code had its cuts for this main build and whose RomFS rows, if any, applied to the
    // player's own files → its RomFS overlay folder in the pack ("-" for none). A variant without a row (another game version, an older pack) is not started (GameActivity)
    final Map<String, String> variants = new LinkedHashMap<>();
    /** Whether the pack holds a complete variant of that name: its row and its main */
    boolean variantReady(String name) { return name != null && variants.containsKey(name) && new File(new File(dir, name), "main.patched.bin").isFile(); }
    /** The variant's RomFS overlay folder, null for none (or a row naming a folder that is not there) */
    File variantRomfs(String name) {
        String rel = variants.get(name);
        if (rel == null || rel.isEmpty() || rel.equals("-") || rel.startsWith("/") || java.util.Arrays.asList(rel.split("/")).contains("..")) return null;   // never outside the pack
        File f = new File(dir, rel);
        return f.isDirectory() ? f : null;
    }
    /** The files the variant's RomFS overlay was made from (pack_android.py variant_overlays: <its folder>-orig), null for none (a pack from before they were kept):
     *  what an enabled mod's copy of one of its files is merged against at a start (dev.peanuts.mods.VariantMerge) */
    File variantOriginals(String name) {
        File r = variantRomfs(name);
        File f = r == null ? null : new File(r.getParentFile(), r.getName() + "-orig");
        return f != null && f.isDirectory() ? f : null;
    }
    // PEANUTS end
    // A pack of program n > 0 of a dump folder (pack_android.py --program; a Switch 2 Edition's program 1, updates/<v>/program/1/): which program, its application (the save and the add-ons
    // are the application's) and each program index's RomFS (the host's DM_ROMFS_PROGRAM_<i>: 0 is the game's, the edition mounts it as "conorig"). 0 / "" / empty otherwise
    final int program;
    final String application;
    final Map<Integer, String> romfsProgram = new LinkedHashMap<>();

    private Pack(File dir, Map<String, List<String>> rows) throws IOException {
        this.dir = dir;
        String format = one(rows, "format");
        if (!String.valueOf(FORMAT).equals(format)) throw new IOException("pack format " + format + ", this launcher reads " + FORMAT + ": pack again with this commit's scripts/pack_android.py");
        if (!"android".equals(one(rows, "target"))) throw new IOException("not an Android pack (target " + one(rows, "target") + ")");
        titleId = one(rows, "title_id").toUpperCase(Locale.ROOT);
        name = one(rows, "name");
        version = one(rows, "version");
        romfsRel = one(rows, "romfs");
        List<String> sh = rows.get("shaders");
        shadersRel = sh == null || sh.isEmpty() || sh.get(0).isEmpty() ? null : sh.get(0);
        simulated = rows.containsKey("simulated");
        List<String> ar = rows.get("arch");
        String arch = ar == null || ar.isEmpty() ? "64" : ar.get(0).trim();
        if (!arch.equals("64") && !arch.equals("32")) throw new IOException("pack arch " + arch + ", this launcher reads 32 or 64");
        arch32 = arch.equals("32");
        for (String v : rows.getOrDefault("aoc", List.of())) {
            String[] c = v.split("\t", 2);
            if (c.length == 2) aoc.put(Integer.parseInt(c[0]), c[1]);
        }
        modules = one(rows, "modules").split(" ");
        for (String m : modules) {
            if (arch32) {
                for (String ext : new String[] { ".bin", ".tr.bin", ".tr.idx", ".fixups.tsv" })
                    if (!new File(dir, m + ext).isFile()) throw new IOException("the AArch32 pack has no " + m + ext);
            } else if (!new File(dir, m + ".patched.bin").isFile()) throw new IOException("the pack has no " + m + ".patched.bin");
        }
        builds = rows.getOrDefault("build", List.of());
        List<String> pk = rows.get("packer");
        packer = pk == null || pk.isEmpty() ? "" : pk.get(0);
        contract = Contract.of(rows);
        List<String> mb = rows.get("made_by");
        madeBy = mb == null || mb.isEmpty() ? "" : mb.get(0);
        List<String> us = rows.get("ui_shape");
        uiShape = us == null || us.isEmpty() ? "" : us.get(0).trim();
        for (String v : rows.getOrDefault("scene_res", List.of())) {
            String[] c = v.split("\t", 2);
            if (c.length == 2) scenes.put(c[0], c[1]);
        }
        for (String v : rows.getOrDefault("variant", List.of())) {   // PEANUTS: variants the pack step found complete (pack_android.py variant_overlays)
            String[] c = v.split("\t", 2);
            if (c.length == 2) variants.put(c[0], c[1]);
        }
        List<String> pg = rows.get("program"), ap = rows.get("application");
        program = pg == null || pg.isEmpty() ? 0 : Integer.parseInt(pg.get(0).trim());
        application = ap == null || ap.isEmpty() ? "" : ap.get(0).trim().toUpperCase(Locale.ROOT);
        for (String v : rows.getOrDefault("romfs_program", List.of())) {
            String[] c = v.split("\t", 2);
            if (c.length == 2) romfsProgram.put(Integer.parseInt(c[0]), c[1]);
        }
    }

    /** The pack's UI overlay folder for this start (its ui_shape row), when the env passes a picture shape other than 16:9 (DM_VK_PICTURE_ASPECT) and the folder is there; else null */
    static String uiOverlay(Pack pack, File packDir, List<String> env) {
        if (pack == null || pack.uiShape.isEmpty() || pack.uiShape.equals("-")) return null;
        boolean other = false;
        for (String kv : env) {
            if (!kv.startsWith("DM_VK_PICTURE_ASPECT=")) continue;
            String[] wh = kv.substring("DM_VK_PICTURE_ASPECT=".length()).split(":");
            try { other = wh.length == 2 && Math.abs(Double.parseDouble(wh[0]) / Double.parseDouble(wh[1]) - 16.0 / 9.0) > 0.01; } catch (NumberFormatException e) { other = false; }
        }
        File d = new File(packDir, pack.uiShape);
        return other && d.isDirectory() ? d.getPath() : null;
    }

    /** A program pack's code: "program/&lt;n&gt;" (BuildCheck.module reads it from DumpLayout.programDir), null for the game's own (program 0) */
    String programSelector() { return program > 0 ? "program/" + program : null; }

    /** A module's rewritten image in the pack: arch32's .bin, else the A64 rewriter's .patched.bin */
    File codeFile(String m) { return new File(dir, m + (arch32 ? ".bin" : ".patched.bin")); }

    /**
     * A program pack's DM_ROMFS_PROGRAM_&lt;i&gt; values for a dump folder: each romfs_program row's folder (relative to the dump, as pack_android.py writes it) when
     * it is there; for a .nup (PEANUTS: NUP.md, Programs), each row's package of this .nup when it has it with a RomFS (&lt;the .nup&gt;:&lt;selector&gt;/romfs);
     * empty for another pack
     */
    Map<Integer, String> romfsProgramPaths(File game) {
        Map<Integer, String> out = new LinkedHashMap<>();
        if (program == 0) return out;
        if (Nup.isNup(game)) {
            try {
                Nup n = Nup.open(game);
                for (Map.Entry<Integer, String> e : romfsProgram.entrySet()) {
                    Nup.Ref r;
                    try { r = Nup.parse(e.getValue()); } catch (IllegalArgumentException x) { continue; }
                    Nup.Pkg p = r == null || r.selector == null ? null : n.find(r.selector);
                    if (p != null && p.romfsDir != Nup.NONE) out.put(e.getKey(), Nup.spec(game, r.selector, "romfs"));
                }
            } catch (IOException x) {
                // unreadable: the host goes without them, as for a missing folder
            }
            return out;
        }
        for (Map.Entry<Integer, String> e : romfsProgram.entrySet()) {
            File d = new File(game, e.getValue());
            if (d.isDirectory()) out.put(e.getKey(), d.getPath());
        }
        return out;
    }

    /** Whether this app made the pack (its made_by row), so its code can be updated without asking when only the tools changed */
    boolean madeByApp() { return madeBy.startsWith("app "); }

    /** The shader library this APK's host loads from the pack: shaders/v-<DMSH_VK_CHAIN>/dmsh_vk.lib (vka_shader.c makes the path itself; pack.tsv's row is not read), null when missing */
    File library() { return libraryOf(dir); }

    static File libraryOf(File dir) {
        File f = new File(dir, "shaders/v-" + BuildConfig.NX_DMSH_VK_CHAIN + "/dmsh_vk.lib");
        return f.isFile() ? f : null;
    }

    /** This version's library made from an older one by its header alone, when the profile's manifest has a "stamp" row for it (ShaderLibs.restamp; seconds, no job) */
    static String restamp(File dir, String titleId) {
        Profile p = Profile.of(titleId);
        return p == null ? null : ShaderLibs.restamp(dir, titleId, BuildConfig.NX_DMSH_VK_CHAIN, BuildConfig.NX_DMSH_VK_ABI, p.stamp);
    }

    /** Shaders a delta update of this pack translates (the profile's manifest rows for the pack's older libraries, ShaderLibs.toTranslate), -1 when the manifest has none of them */
    static int deltaShaders(File dir, String titleId) {
        Profile p = Profile.of(titleId);
        return p == null ? -1 : ShaderLibs.toTranslate(p.delta, ShaderLibs.older(dir, titleId, BuildConfig.NX_DMSH_VK_CHAIN));
    }

    /**
     * A library of another version the host plays while the shader update makes this APK's (ShaderLibs.playable: the game's, with this APK's DMSH_VK_ABI, else with one of
     * the older ABIs its host also plays, DMSH_VK_ABI_COMPAT), null when none; only asked when {@link #libraryProblem} finds this version's missing
     */
    static File playableLibrary(File dir, String titleId) {
        if (guestVulkan(titleId)) return null;   // PEANUTS: an NVN library cannot replace the guest's embedded shaders.
        return ShaderLibs.playable(dir, titleId, BuildConfig.NX_DMSH_VK_CHAIN, BuildConfig.NX_DMSH_VK_ABI, BuildConfig.NX_DMSH_VK_ABI_COMPAT);
    }

    /**
     * An optional shader update: this APK's shader library is missing, an older one plays (ShaderLibs.playable) and no delta manifest says how to update it in the background
     * (deltaShaders &lt; 0), so nothing starts by itself: the card says an update is available and the game's page offers it. The game plays as before until the player asks
     */
    static boolean shaderUpdateAvailable(File dir, String titleId) {
        return libraryProblem(dir, titleId) != null && playableLibrary(dir, titleId) != null && deltaShaders(dir, titleId) < 0;
    }

    // PEANUTS begin: what a player reads about a build's shaders (the project's build text style notes: no path, no "library" or "pack" on the main line);
    // libraryProblem's sentence, with its folders, is for Details and the log
    /** The build's shaders in plain words, null when they are this app version's; libraryProblem says the same with the folders, for Details */
    static String libraryText(File dir, String titleId) {
        if (libraryProblem(dir, titleId) == null) return null;
        if (playableLibrary(dir, titleId) != null || legacyLibrary(dir, titleId) != null) return "Its shaders are from an earlier app version. The game plays with them until they are updated.";
        if (libraryOf(dir) != null) return "Its shaders were made from another version of the app's list for this game. Build makes them again.";
        return "It has no shaders for this app version yet. Build makes them.";
    }
    // PEANUTS end

    /** A library of another version made before versioned shader updates (no ABI): played with a warning when no playable one is there (ShaderLibs.legacy), null when none */
    static File legacyLibrary(File dir, String titleId) { return guestVulkan(titleId) ? null : ShaderLibs.legacy(dir, titleId, BuildConfig.NX_DMSH_VK_CHAIN); }   // PEANUTS

    // PEANUTS: a guest Vulkan pack has no translated shader library. Verify its identity and the embedded bytes.
    static boolean guestVulkan(String id) {
        Profile p = Profile.of(id);
        return p != null && (p.shaderInputs.startsWith("spirv:") || p.shaderInputs.startsWith("vulkan:"));   // PEANUTS: vulkan:<main build>: SPIR-V from RomFS files (Hades)
    }

    private static String embeddedShaders(File dir, Profile prof) {
        String[] bank = prof.shaderInputs.split(":");
        try {
            Pack pack = read(dir);
            if (bank.length == 2 && bank[0].equals("vulkan")) {   // PEANUTS: guest_vulkan (Hades): the game reads its SPIR-V from the RomFS; the identity is the whole check
                if (!pack.titleId.equals(prof.titleId) || !java.util.Arrays.asList(pack.modules).contains("main")
                        || !bank[1].equals(BuildCheck.builds(pack).get("main")) || pack.program != Profile.program(prof.titleId))
                    return "This pack is not for the registered guest Vulkan build.";
                return null;
            }
            if (bank.length != 5 || !pack.titleId.equals(prof.titleId) || !java.util.Arrays.asList(pack.modules).contains("main")
                    || !bank[1].equals(BuildCheck.builds(pack).get("main")) || pack.program != Profile.program(prof.titleId))
                return "This pack is not for the registered guest Vulkan shader build.";
            try (RandomAccessFile f = new RandomAccessFile(pack.codeFile("main"), "r")) {
                long at = Long.parseLong(bank[2], 16), left = Long.parseLong(bank[3], 16);
                if (at < 0 || left <= 0 || at > f.length() - left) return "The guest Vulkan shader bank is outside the rewritten main.";
                f.seek(at);
                java.security.MessageDigest digest = java.security.MessageDigest.getInstance("SHA-256");
                byte[] block = new byte[(int)Math.min(left, 16384)];
                while (left > 0) {
                    int n = (int)Math.min(left, block.length);
                    f.readFully(block, 0, n);
                    digest.update(block, 0, n);
                    left -= n;
                }
                byte[] actual = digest.digest();
                for (int i = 0; i < actual.length; i++)
                    if (Character.digit(bank[4].charAt(2 * i), 16) != (actual[i] & 255) >> 4
                            || Character.digit(bank[4].charAt(2 * i + 1), 16) != (actual[i] & 15))
                        return "The rewritten main's guest Vulkan shader bank differs from the registered build.";
                return null;
            }
        } catch (IOException | java.security.NoSuchAlgorithmException | NumberFormatException e) {
            return "Cannot verify this pack's embedded Vulkan shaders: " + e.getMessage();
        }
    }

    /**
     * The first module whose code is unfinished: its &lt;module&gt;.android.key is missing (scripts/pack_android.py removes it before a rewrite and writes it last,
     * after the module's files went in by rename), so its patched.bin and tables may be of two rewrites. null when every module has its key
     */
    String unfinishedModule() {
        for (String m : modules) if (!new File(dir, m + ".android.key").isFile()) return m;
        return null;
    }

    /** The library versions a pack folder holds (shaders/v-<V>/dmsh_vk.lib) */
    static List<String> libraryVersions(File dir) {
        List<String> out = new ArrayList<>();
        File[] l = new File(dir, "shaders").listFiles(f -> f.getName().startsWith("v-") && new File(f, "dmsh_vk.lib").isFile());
        if (l != null) for (File f : l) out.add(f.getName().substring(2));
        return out;
    }

    /**
     * PEANUTS: the shader inputs digest of the build kit the pack was built with, as its record names it (&lt;pack&gt;/kit/kit.tsv, Kits.keep), null without one.
     * A kit fix with new shader tables then counts from the build that takes it, and the library stays current for the kit it was made from until then
     */
    static String keptInputs(File dir) {
        try {
            for (String l : Files.readAllLines(new File(dir, "kit/kit.tsv").toPath(), StandardCharsets.UTF_8))
                if (l.startsWith("shader_inputs\t") && l.length() > 14) return l.substring(14).trim();
        } catch (IOException e) { /* no record: a bundled APK's pack, or one built before kits */ }
        return null;
    }

    /** Why the game (titleId) would draw nothing with this pack folder, in one sentence; null when it has this APK's shader library built from that game's profile */
    static String libraryProblem(File dir, String titleId) {
        try { if (read(dir).arch32) return null; } catch (IOException e) { /* let the caller report the unreadable pack */ }   // AArch32 prototype packs have no translated shader library yet
        Profile prof = Profile.of(titleId);
        if (guestVulkan(titleId)) return embeddedShaders(dir, prof);  // PEANUTS: do not accept an unrelated shader library.
        String kit = keptInputs(dir), inputs = kit != null ? kit : prof == null ? "unknown" : prof.shaderInputs;   // PEANUTS: those of the build kit the pack was built with
        File lib = libraryOf(dir);
        if (lib != null) {
            // Current only with the stamp of this APK's profile inputs, as pack_android.py's library_current asks: a library built from other shader tables
            // loads but lacks or misplaces shaders, and the pack step would refuse to take it
            if ("unknown".equals(inputs)) return null;
            Map<String, String> st = new LinkedHashMap<>();
            try {
                for (String l : Files.readAllLines(new File(lib.getParentFile(), "inputs.tsv").toPath(), StandardCharsets.UTF_8)) {
                    int t = l.indexOf('\t');
                    if (t > 0 && !l.startsWith("#")) st.put(l.substring(0, t), l.substring(t + 1).trim());
                }
            } catch (IOException e) {
                // no inputs.tsv (a library copied by hand): the library's own header carries the game and the inputs (dmsh_abi_vk.h: 16 bytes at 40 and 56)
                try (java.io.RandomAccessFile r = new java.io.RandomAccessFile(lib, "r")) {
                    byte[] h = new byte[72];
                    r.readFully(h);
                    st.put("inputs", new String(h, 56, 16, StandardCharsets.US_ASCII).replace("\0", "").trim());
                } catch (IOException e2) {
                    return "The pack's shader library (" + lib + ") cannot be read: " + e2.getMessage();
                }
            }
            if (inputs.equals(st.get("inputs"))) return null;
            return "The pack's shader library was built from other shader tables (inputs " + st.get("inputs") + ") than " + (kit != null ? "its build kit's" : "this app's")
                    + " (" + inputs + "): its shaders need making again.";
        }
        List<String> have = libraryVersions(dir);
        String need = BuildConfig.NX_DMSH_VK_CHAIN;
        if (have.isEmpty()) return "The pack folder " + dir + " has no shader library: this app needs shaders/v-" + need + "/dmsh_vk.lib in it.";
        return "The pack folder " + dir + " has the shader library version " + String.join(", ", have) + ", but this app needs version " + need + " (shaders/v-" + need + "/dmsh_vk.lib).";
    }

    /**
     * pack.tsv's optional rows of the pack contract (scripts/pack_android.py contract_rows; peanuts-docs/reference/packing.md, The pack contract), read tolerantly: a pack made
     * before a row has none of it, and the row is then empty here, never an error. The format stays 1 (FORMAT): a new fact is a new optional row (PackContractJvmTest).
     */
    static final class Contract {
        /** Each module's rewrite key as its &lt;module&gt;.android.key held it when pack.tsv was written (rewrite_key rows); the code check still reads the key files */
        final Map<String, String> rewriteKeys;
        /** The shader chain (DMSH_VK_CHAIN) of the library in the pack (its chain row), "" for none or a pack from before the row */
        final String chain;
        /** The commit of the tools that made the pack (its packer row), "" when not recorded */
        final String packer;

        private Contract(Map<String, String> rewriteKeys, String chain, String packer) {
            this.rewriteKeys = Collections.unmodifiableMap(rewriteKeys); this.chain = chain; this.packer = packer;
        }

        /** The contract rows of pack.tsv's rows (row name → its values, as Pack.read collects them); a malformed rewrite_key row is skipped */
        static Contract of(Map<String, List<String>> rows) {
            Map<String, String> keys = new LinkedHashMap<>();
            for (String v : rows.getOrDefault("rewrite_key", List.of())) {
                int t = v.indexOf('\t');
                if (t > 0 && t + 1 < v.length() && !keys.containsKey(v.substring(0, t))) keys.put(v.substring(0, t), v.substring(t + 1).trim());
            }
            return new Contract(keys, first(rows, "chain"), first(rows, "packer"));
        }

        private static String first(Map<String, List<String>> rows, String key) {
            List<String> v = rows.get(key);
            return v == null || v.isEmpty() ? "" : v.get(0).trim();
        }
    }

    private static String one(Map<String, List<String>> rows, String key) throws IOException {
        List<String> v = rows.get(key);
        if (v == null || v.isEmpty()) throw new IOException("pack.tsv has no " + key);
        return v.get(0);
    }

    static Pack read(File dir) throws IOException {
        File f = new File(dir, "pack.tsv");
        if (!f.isFile()) throw new IOException(dir + " has no pack.tsv");
        Map<String, List<String>> rows = new LinkedHashMap<>();
        for (String line : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
            int t = line.indexOf('\t');
            if (t > 0) rows.computeIfAbsent(line.substring(0, t), k -> new ArrayList<>()).add(line.substring(t + 1));
        }
        return new Pack(dir, rows);
    }

    /**
     * Whether a game folder or .nup is a whole dump Prepare can start from (DumpCheck then checks it fully against the profile's builds): a version with its own
     * exefs/main and main.npdm and a RomFS with files (its own or the base's), in any of the three layouts (DumpLayout: the base alone, such as Mario Kart World
     * 1.8.0, an update alone that carries the whole game, or both). One version's folder (exefs/, romfs/ at its top) is not one: it needs a pack made elsewhere.
     */
    static boolean isDump(File dir) { return DumpLayout.preparable(dir); }

    /** The ACI0 program ID of a main.npdm, as 16 upper-case hex digits (scripts/pack_dump.py program_id). */
    static String programId(File npdm) throws IOException {
        try (RandomAccessFile r = new RandomAccessFile(npdm, "r")) {
            byte[] h = new byte[0x80];
            r.readFully(h);
            if (h[0] != 'M' || h[1] != 'E' || h[2] != 'T' || h[3] != 'A') throw new IOException(npdm + ": not an NPDM");
            long off = le32(h, 0x70);
            byte[] aci = new byte[0x18];
            r.seek(off);
            r.readFully(aci);
            return aciProgramId(aci, npdm.toString());
        }
    }

    /** The same, of a main.npdm's bytes (a .nup's: Nup.programId); name says which in an error */
    static String programId(byte[] npdm, String name) throws IOException {
        if (npdm.length < 0x80 || npdm[0] != 'M' || npdm[1] != 'E' || npdm[2] != 'T' || npdm[3] != 'A') throw new IOException(name + ": not an NPDM");
        long off = le32(npdm, 0x70);
        if (off + 0x18 > npdm.length) throw new IOException(name + ": no ACI0 section");
        return aciProgramId(java.util.Arrays.copyOfRange(npdm, (int) off, (int) off + 0x18), name);
    }

    private static String aciProgramId(byte[] aci, String name) throws IOException {
        if (aci[0] != 'A' || aci[1] != 'C' || aci[2] != 'I' || aci[3] != '0') throw new IOException(name + ": no ACI0 section");
        long id = le32(aci, 0x10) | (le32(aci, 0x14) << 32);
        return String.format(Locale.ROOT, "%016X", id);
    }

    /** The title ID of a game: a folder's main.npdm (npdmOf), or a .nup's (Nup.programId). The IOException's message says what is wrong in a sentence */
    static String titleIdOf(File game) throws IOException {
        if (Nup.isNup(game)) {
            try {
                Nup n = Nup.open(game);
                if (n.base() == null && n.newest() == null && game.getName().endsWith(Nup.EXT_NSP))
                    throw new Nsp.Refused(Nsp.DLC_ONLY, game.getName() + " has neither a base package nor an update");
                return n.programId();
            } catch (Nsp.Refused e) {
                throw new Nsp.Refused(e.plain, game.getName() + " cannot be used: " + e.getMessage(), e);
            } catch (IOException e) {
                throw new IOException(game.getName() + " cannot be used: " + e.getMessage(), e);
            }
        }
        File npdm = npdmOf(game);
        if (npdm == null) throw new IOException(game + " has no main.npdm (base/exefs/, updates/<version>/exefs/ or exefs/).");
        return programId(npdm);
    }

    /**
     * The title a game's card is for: the dump's own (program 0, titleIdOf) when this APK runs it, else the first program n &gt; 0 of the dump this APK runs (a
     * Switch 2 Edition's program 1 beside a game the APK does not have: DumpLayout.programDir, its main.npdm's ID matching the profile), else the dump's own, so
     * Profile.missing says what is wrong (a Switch 1-only dump of a game whose Edition this APK runs: the dump lacks program 1). A card of program n plays it
     * with its own pack and the application's save (pack.tsv's application row), and has no edition switch (Edition.offered)
     */
    static String playableIdOf(File game) throws IOException {
        String id = titleIdOf(game);
        if (Profile.of(id) != null) return id;
        List<String> members = nupMembers(game);
        if (!members.isEmpty()) return members.get(0);
        for (Profile p : Profile.otherPrograms(id)) {
            File d = DumpLayout.programDir(game, Profile.program(p.titleId));
            File npdm = d == null ? null : new File(d, "exefs/main.npdm");
            if (npdm != null && npdm.isFile() && programId(npdm).equals(p.titleId)) return p.titleId;
        }
        return id;
    }

    /**
     * The games of a collection in a .nup: the programs n &gt; 0 this APK has a profile for, when it has none for program 0 (Kingdom Hearts HD 1.5+2.5 ReMIX is
     * one application: its menu is program 0, its games are programs 1 and 3). Each is a card of its own (Add game, the library), played from the same .nup with
     * its own pack (&lt;its ID&gt;-work/android-pack beside it, pack_android.py --program n), as oe::ExecuteProgram plays a program (Edition.program). Empty for a
     * dump folder and for every other .nup
     */
    static List<String> nupMembers(File game) {
        List<String> out = new ArrayList<>();
        if (!Nup.isNup(game)) return out;
        try {
            Nup n = Nup.open(game);
            String app = n.programId();
            if (app == null || Profile.of(app) != null) return out;
            for (int k = 1; k < 16; k++) {
                Nup.Pkg p = n.newestOf(k);
                if (p == null) continue;
                String id = String.format(Locale.ROOT, "%016X", (p.titleId & ~0xFFFL) + k);   // the application's title ID + k, as Edition.nupProgramId
                if (Profile.of(id) != null) out.add(id);
            }
        } catch (IOException e) { /* unreadable: titleIdOf says why */ }
        return out;
    }

    private static long le32(byte[] b, int o) {
        return (b[o] & 0xffL) | (b[o + 1] & 0xffL) << 8 | (b[o + 2] & 0xffL) << 16 | (b[o + 3] & 0xffL) << 24;
    }

    /** The game folder's main.npdm: a dump's (base/exefs, else the newest update's: an update-only dump) or one version's files' (exefs/). null when it is none of these */
    static File npdmOf(File game) {
        for (File f : new File[] {new File(DumpLayout.root(new File(game, "base")), "exefs/main.npdm"), new File(game, "exefs/main.npdm")}) if (f.isFile()) return f;
        long v = DumpLayout.newest(game);   // an update-only dump: the newest update's (an update's NPDM carries the base's program ID)
        File f = v > 0 ? new File(DumpLayout.dir(game, v), "exefs/main.npdm") : null;
        return f != null && f.isFile() ? f : null;
    }

    /** Where a pack for this game folder usually is: <game>/../<id>-work/android-pack, or a pack folder inside the game folder. null when none is found */
    static File find(File game, String titleId) {
        List<File> c = new ArrayList<>();
        File parent = game.getParentFile();
        if (parent != null) c.add(new File(parent, titleId + "-work/android-pack"));
        c.add(new File(game, "android-pack"));
        c.add(new File(game, titleId + "-work/android-pack"));
        File[] subs = game.listFiles(File::isDirectory);
        if (subs != null) for (File s : subs) c.add(s);
        for (File d : c) if (new File(d, "pack.tsv").isFile()) return d;
        return null;
    }

    /** The RomFS folder the host mounts: the one pack.tsv names, else the game folder's romfs/, else the newest updates/<version>/romfs */
    File romfs(File game) {
        if (program > 0) {  // PEANUTS: never launch a collection member against the menu's RomFS.
            File member = DumpLayout.programDir(game, program);
            File romfs = member == null ? null : new File(member, "romfs");
            return romfs != null && romfs.isDirectory() ? romfs : null;
        }
        File f = new File(game, romfsRel);
        if (f.isDirectory()) return f;
        f = new File(game, "romfs");
        if (f.isDirectory()) return f;
        File[] ups = new File(game, "updates").listFiles(File::isDirectory);
        File best = null;
        if (ups != null) for (File u : ups) {
            if (!u.getName().matches("\\d+") || !new File(DumpLayout.root(u), "romfs").isDirectory()) continue;
            if (best == null || Long.parseLong(u.getName()) > Long.parseLong(best.getName())) best = u;
        }
        if (best != null) return new File(DumpLayout.root(best), "romfs");
        f = new File(DumpLayout.root(new File(game, "base")), "romfs");   // an update without a RomFS of its own: the base's (DumpLayout)
        return f.isDirectory() ? f : null;
    }

    /**
     * The host's DM_ROMFS for a game: a folder's RomFS folder (romfs), or for a .nup the package pack.tsv's romfs names, applied to this .nup:
     * &lt;the .nup's absolute path&gt;:&lt;selector&gt;/romfs (NUP.md). The selector is pack.tsv's ({@code <name>.nup:update/<v>/romfs}; its file name is not used,
     * so a renamed .nup still plays), or, for a pack made from a folder, the pack's version's package (update/&lt;version&gt;, base for 0). null when the .nup has
     * no such package or it has no RomFS; IOException when the .nup cannot be read
     */
    String romfsPath(File game) throws IOException {
        // PEANUTS begin: direct NSP/XCI dump folder -> nsp:<base>[|<update>] for host DM_ROMFS
        if (DumpLayout.Direct.is(game)) {
            List<File> missing = DumpLayout.Direct.missing(game);
            if (!missing.isEmpty()) throw new IOException("missing NSP/XCI file for direct launch: " + missing.get(0));
            return DumpLayout.Direct.read(game).romfsSpec();
        }
        // PEANUTS end
        String gv = gameVersion(game);
        if (program == 0 && !gv.equals(version)) {   // (a program pack's RomFS is its own program/<n> folder's, whatever program 0's versions are) the pack's build under another version of this dump: that version's RomFS (its own, else the base's), as Prepare would pack it
            long v = Long.parseLong(gv);
            if (!DumpLayout.hasRomfs(game, v)) return null;
            return DumpLayout.path(game, v, "romfs");
        }
        if (!Nup.isNup(game)) {
            File f = romfs(game);
            return f == null ? null : f.getPath();
        }
        String sel = romfsSelector();
        File holder = Nup.holder(game, sel);   // the version may be an NSP of its own beside the game's
        Nup n = Nup.open(holder);
        Nup.Pkg p = n.find(sel);
        if (p != null && p.romfsDir == Nup.NONE && sel.startsWith("update/")) {   // an update without a RomFS of its own: the base's (DumpLayout)
            sel = DumpLayout.selector(game, p.version, true);
            holder = Nup.holder(game, sel);
            n = Nup.open(holder);
            p = n.find(sel);
        }
        if (p == null || p.romfsDir == Nup.NONE) return null;
        return Nup.spec(holder, sel, "romfs");
    }

    /**
     * The version of a game (folder or .nup) that holds this pack's build: the newest whose modules have the pack's build IDs (DumpLayout.versionWith), else the
     * pack's own version. A dump may keep the same build under another version number (Mario Kart World "1.8.1" with 1.8.0's code): identical build IDs are
     * identical code, so the pack plays it as it is; another build is not found here, and BuildCheck refuses it
     */
    String gameVersion(File game) {
        if (program > 0) return programSelector();   // a program pack: its program/<n> folder or .nup packages (BuildCheck.mod reads them), not one of program 0's versions
        long v = DumpLayout.versionWith(game, BuildCheck.builds(this));
        return v >= 0 ? String.valueOf(v) : version;
    }

    /** The package of a .nup game's RomFS: pack.tsv's romfs selector when it names a .nup package, else the pack's version's */
    String romfsSelector() {
        Nup.Ref r;
        try {
            r = Nup.parse(romfsRel);
        } catch (IllegalArgumentException e) {
            r = null;
        }
        if (r != null && r.selector != null) return r.selector;
        long v;
        try { v = Long.parseLong(version); } catch (NumberFormatException e) { v = 0; }
        return Nup.versionSelector(v);
    }

    /** Whether a .nup has the addon the host would pick for an index: the low 12 bits of its title ID (NUP.md), with a RomFS (nup_image.h skips one without) */
    static boolean hasAddon(File nup, int index) {
        try {
            for (Nup.Pkg p : Nup.open(nup).of(Nup.ADDON)) if ((p.titleId & 0xFFF) == index && p.romfsDir != Nup.NONE) return true;
        } catch (IOException e) {
            // unreadable: not this .nup
        }
        return false;
    }

    /**
     * The links GameActivity makes in DM_AOC_DIR (hle_fs.c aoc_dir), link name → target. A folder game: &lt;index&gt; → its DLC's RomFS folder in the game
     * folder, for each aoc row whose folder is there (as before). A .nup game: &lt;index&gt;.nup → a .nup file (the host picks the addon package by the index,
     * NUP.md), for each aoc row: the game's own .nup when it has that addon, else the .nup the row names (relative to the folder holding the game) when it is
     * there and has it, else no link: the game runs without that DLC, and skipped (when not null) gets a line naming it. The game's own .nup used to be linked
     * for a row it had no addon for (a pack made from a folder, or from another .nup with the DLC): the host reported the DLC as owned and stopped at its
     * mount (Forgejo #30, peanuts-docs/reference/packing.md)
     */
    /** Makes a symbolic link (GameActivity: Os.symlink, its errno in the message; the JVM tests: Files.createSymbolicLink) */
    interface Linker { void link(String target, String path) throws IOException; }

    /**
     * Makes the links of aocLinks in dir, after removing what an earlier run left there. Each target goes through target (a .nup used where it is: fd:&lt;n&gt;/&lt;name&gt;).
     * Returns one line for each link that could not be made (the game then runs without that DLC): the launcher logs each one as a [RED] line
     */
    static List<String> makeAocLinks(File dir, Map<String, String> links, java.util.function.UnaryOperator<String> target, Linker linker) {
        List<String> failed = new ArrayList<>();
        File[] old = dir.listFiles();
        if (old != null) for (File f : old) if (!f.delete()) failed.add("cannot remove " + f + " (left from an earlier run)");
        for (Map.Entry<String, String> e : links.entrySet()) {
            String to = target.apply(e.getValue()), at = new File(dir, e.getKey()).getPath();
            try { linker.link(to, at); } catch (IOException ex) { failed.add("cannot link " + at + " -> " + to + ": " + ex.getMessage()); }
        }
        return failed;
    }

    /** Removes a folder of links (its entries, never what they point to; it holds no subfolders), then the folder; nothing when it is not there */
    static void removeDir(File dir) {
        File[] l = dir.listFiles();
        if (l != null) for (File f : l) f.delete();
        dir.delete();
    }

    Map<String, String> aocLinks(File game) { return aocLinks(game, null); }

    Map<String, String> aocLinks(File game, List<String> skipped) {
        Map<String, String> out = new LinkedHashMap<>();
        // PEANUTS begin: direct NSP/XCI add-on links (<index>.nsp -> <dlc.nsp> in DM_AOC_DIR)
        if (DumpLayout.Direct.is(game)) {
            try {
                DumpLayout.Direct.Manifest m = DumpLayout.Direct.read(game);
                for (DumpLayout.Direct.Aoc a : m.aoc.values()) {
                    if (a.file.isFile()) out.put(a.index + Nup.EXT_NSP, a.file.getAbsolutePath());
                    else if (skipped != null) skipped.add("add-on " + a.index + ": missing file " + a.file + ": the game runs without it");
                }
            } catch (IOException e) {
                if (skipped != null) skipped.add("direct NSP add-ons unreadable (" + e.getMessage() + "): the game runs without them");
            }
            return out;
        }
        // PEANUTS end
        boolean nup = Nup.isNup(game);
        for (Map.Entry<Integer, String> e : aoc.entrySet()) {
            if (!nup) {
                File target = new File(game, e.getValue());
                if (target.isDirectory()) out.put(String.valueOf(e.getKey()), target.getPath());
                else if (skipped != null) skipped.add("add-on " + e.getKey() + ": no folder " + e.getValue() + " in " + game.getName() + ": the game runs without it");
                continue;
            }
            File target = hasAddon(game, e.getKey()) ? game.getAbsoluteFile() : null;
            if (target == null) {   // an NSP game's DLC are NSPs beside it: any of them that holds the add-on
                for (Nup c : Nup.companions(game)) if (hasAddon(c.file, e.getKey())) { target = c.file.getAbsoluteFile(); break; }
            }
            if (target == null) {
                try {
                    Nup.Ref r = Nup.parse(e.getValue());
                    File parent = game.getAbsoluteFile().getParentFile(), other = r == null || parent == null ? null : new File(parent, r.path);
                    if (other != null && Nup.isNup(other) && other.isFile() && hasAddon(other, e.getKey())) target = other;
                } catch (IllegalArgumentException ex) {
                    // not a .nup name: only the game's own, which has not got it
                }
            }
            if (target != null) out.put(e.getKey() + (target.getName().endsWith(Nup.EXT_NSP) ? Nup.EXT_NSP : Nup.EXT), target.getPath());
            else if (skipped != null) skipped.add("add-on " + e.getKey() + " (pack.tsv aoc row " + e.getValue() + ") is in neither " + game.getName() + " nor the .nup the row names: the game runs without it");
        }
        return out;
    }
}
