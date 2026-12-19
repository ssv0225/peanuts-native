package dev.nxnative.android;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * A game this APK runs: its profile (dm/games/&lt;title ID&gt;) was compiled into a host of its own, libnxhost_&lt;title ID&gt;.so (build.gradle nxGames,
 * src/main/cpp/CMakeLists.txt), and what the launcher needs of it comes from build.gradle as BuildConfig.NX_PROFILES: one line per game, tab-separated: title ID,
 * name, the shader count Prepare translates, the shader inputs digest, the builds (game.tsv build rows, "version module=build ID …", ';' between builds), and, when the APK has them, the readiness rows (the profile's readiness.tsv: "level|fact|min|what", ';' between rows: Readiness.parseReqs), its status row (playable or bring-up; dm/games/README.md "Readiness rows"), the shader delta rows (vk_delta.tsv's "from" rows: "version=count", ',' between them), its "stamp" rows ("version:old SHA-256:new SHA-256", ';' between them), what Game resolution sets (resolutionEnv), the RomFS checks (romfsChecks), the GPU timestamp mode (gpuTs), the default Game resolution (window), whether the game is paced (decoupled), dynamic resolution (drs), the default frame limit (fpsLimit) and whether the game's DLSS runs on the host's stand-in (dlss), and, after the vegetation flag and the option rows, the 3D scene overlays (scenes), the Resolution presets (presets), the Speedhack's layers (skipLayers) and the recommended settings (recommend).
 * A game without a profile here cannot run in this APK (its host has no profile for it): the launcher says so instead of starting it.
 * No Android classes: the JVM test (android/app/src/jvmtest) runs it on the Mac.
 */
final class Profile {
    final String titleId, name, shaderInputs, builds, reqs, status;
    final int shaderTotal;
    String delta = "";   // the shader delta manifest's "from" rows: "version=shaders to translate", ',' between them (ShaderLibs.toTranslate)
    String stamp = "";   // its "stamp" rows: "version:old SHA-256:new SHA-256", ';' between them (ShaderLibs.restamp)
    String resolution = "";   // what Game resolution sets (build.gradle resolutionOf): "window", "scale:<choice>=<scale>/<console|handheld>,…" or "" (nothing: not offered)
    String gpuTs = "submission";   // game.tsv gpu_timestamps (build.gradle gpuTsOf): "segment" or "submission", what the host does without DM_NVN_GPU_TS (Game settings › GPU timing)
    String window = "";   // game.tsv android_window (build.gradle windowOf): the default Game resolution when the player chose none (Prefs.gameWindow), "" for the main screen's
    boolean vegetationDetail;
    List<Option> options = Collections.emptyList();
    List<OptionGroup> optionGroups = Collections.emptyList();   // PEANUTS: game.tsv option_group rows (build.gradle optionGroupsOf): options shown as one radio choice
    String scenes = "";   // game.tsv scene_scale rows with a scene_scale_palette, then scene_arg rows (build.gradle sceneOf): "name|label|scale|mode" or "name|label|scale|arg|arguments", ';' between them; Game settings › Resolution › Advanced › 3D scene (SceneRes.presets)
    String presets = "";   // game.tsv res_preset rows with their windows' scene_output rows (build.gradle presetsOf): "id|label|window|mode|height|outW|outH|measured", ';' between them; Game settings › Resolution (ResPresets)
    boolean steps;   // game.tsv has fps_steps rows (build.gradle stepsOf): a framework of whole fixed steps a frame, which Hold 60 fps keeps at one (Prefs.steps)
    boolean presentOnly;   // game.tsv fps_limit_present 1 (build.gradle presentOnlyOf): the frame limit only paces the presents, the game's own logic is not known to follow it (Prefs.presentOnly)
    boolean elapsedFrameStep; // PEANUTS: Android hooks derive game time from elapsed time.
    boolean ownedByDefault;   // PEANUTS: game.tsv fps_owned_default 1: Game owned until the player picked a rate before 0.1.8; it starts at 60 fps now (FrameRateCaps.defaultLimit)
    int fpsLimit;   // game.tsv fps_limit (build.gradle fpsLimitOf): the host's frame limit by default, frames a second (0 = none); the launcher offers a frame limit for it (Prefs.limited)
    String fpsLockerPlan = "";
    String fpsModes = "";   // explicit supported numeric rates; Game owned is always available
    String fpsPlan120 = "";   // static timing plan, selected at launch only
    String fpsLocker = "";   // reviewed build-gated FPSLocker memory writes, serialized by build.gradle
    int fpsLimitMin = 20;   // checked lower bound for timing correction plans
    int fpsLimitMax = 60;   // launcher-only opt-in to higher caps; does not change the runtime profile ABI
    int fpsTarget;   // PEANUTS: game.tsv fps_target (build.gradle fpsTargetOf), 0 without one: the host's default target, which a game without a frame limit starts at until the player picks a cap (Prefs.fpsCap)
    boolean thermalCap;   // PEANUTS: game.tsv thermal_cap 1: the launcher passes DM_THERMAL_CAP=1 (rates above 30 hold 30 while the phone is hot; hle_nvn.c thermal_capped)
    private String threadTuning = "";   // PEANUTS: semicolon-separated model and main Build ID pairs from android_thread_tuning.
    String fpsRates = "";   // PEANUTS: "40,45" when every Android build's main has an engine row of a rate kind (hle_fpslock.c k_locks, build.gradle fpsRatesOf): the fps_target list offers them too (FrameRateCaps.targetCaps)
    boolean drs;   // game.tsv has drs_ctl rows (build.gradle drsOf): the host can steer the game's dynamic resolution (Prefs.drsGame)
    String recommend = "";   // game.tsv recommend rows (build.gradle recommendOf): "<match>|<setting>=<value> …", ';' between them; the recommended settings per phone (Recommend, Prefs.recommended)
    String skipLayers = "";   // game.tsv skip_layers (build.gradle skipLayersOf): pixel shader keys whose draws the Speedhack setting drops (Prefs.skipLayersGame), "" = not offered
    String presetFrom = "";   // game.tsv res_preset_from rows (build.gradle presetFromOf): "<old id>=<id>", ';' between them; a stored Resolution that the profile no longer has takes the id it maps to (ResPresets.mapStored)
    boolean cheats;   // game.tsv has cheats rows (build.gradle; Prepare puts the files into the pack): Game settings › Cheats and the in-game panel's Cheats section (Cheats.java)
    boolean timeOfDay;   // game.tsv time_of_day 1: a day/night cycle that follows the user clock; the Game tab gets the Time of day row (TimeOfDay)
    String localPlay = "";   // PEANUTS: game.tsv local_play (build.gradle localPlayOf): "0", "tested <hints>" or "<hints>", "" without the row; read by dev.peanuts.local.LdnGames
    boolean linkPlay;   // game.tsv link_play 1: offer the opt-in phone-to-PC join settings (LinkPlay); absent means no row.
    String cameraAspects = "";   // game.tsv aspect rows (build.gradle aspectsOf): "21:9,4:3", ',' between them; picture shapes the host's own 3D camera patch follows, with no module variant (Game settings › Aspect ratio)
    String variants = "";   // game.tsv variant rows (build.gradle variantsOf): "<name>=<label>", ',' between them; a native 4:3 mod is "43=4:3" (Game settings › Aspect ratio)

    // PEANUTS: Leave present-only rates opt-in: fps_limit_present with no fps_limit starts at 60 fps (30 without 60: FrameRateCaps.defaultLimit; Game owned before 0.1.8) and offers the frame limits up to fps_limit_max (60 without one).
    // Before 0.1.8 this also needed fps_limit_max above 60, so the max-60 profiles (Yoshi's Crafted World, Star Ocean The Second Story R, Trails in the Sky 1st
    // Chapter, Hogwarts Legacy) fell to the fps_target list and lost their caps (fps cap audit B1; FrameRateCaps.legacyLimited keeps the old rule for saved values)
    boolean optInPresentRate() { return presentOnly && fpsLimit == 0 && !decoupled; }

    int[] fpsModeCaps() {
        if (fpsModes.isEmpty()) return new int[0];
        String[] values = fpsModes.split(",");
        int[] caps = new int[values.length + 1]; caps[0] = -2;
        for (int i = 0; i < values.length; i++) { int rate = Integer.parseInt(values[values.length - 1 - i]); caps[i + 1] = rate == 60 ? 0 : rate; }
        return caps;
    }
    int fpsMode(int selected) {
        int value = selected == 60 || selected == -1 ? 0 : selected;
        if (fpsModes.isEmpty()) return value;
        for (int cap : fpsModeCaps()) if (cap == value) return value;
        return 0;   // an unsupported saved choice returns to the safe 60 fps default
    }
    // PEANUTS: game.tsv aspect_plan rows (build.gradle aspectPlanOf): "<main build>,<kind>,m0x<offset>,<expected word>", ';' between them.
    // The host's loader makes the game's own 16:9 number the picture's shape (dm/host/aspect_plan.h); exact main build only.
    String aspectPlan = "";
    boolean aspectUntested;   // game.tsv aspect_plan_untested 1: the rows are candidates from a scan of the game's code, not seen on a device; Fill says so
    // PEANUTS: Display › Fill for a pack whose main build is mainBuild (null: not known): the host's camera patch (aspect rows) holds for every build, aspect_plan
    // rows only for the builds they name, as the game's start passes them (GameActivity). Rows for another build offered Fill that then kept 16:9 (issue #362)
    boolean fillable(String mainBuild) { return !cameraAspects.isEmpty() || (!aspectPlan.isEmpty() && aspectPlanMatches(mainBuild)); }
    boolean aspectPlanMatches(String mainBuild) {
        if (aspectPlan.isEmpty() || mainBuild == null) return true;
        for (String row : aspectPlan.split(";"))
            if (row.startsWith(mainBuild + ",")) return true;
        return false;
    }
    // PEANUTS begin: tuning is opt-in for an exact device model and pack build.
    boolean threadTuningMatches(String model, String mainBuild) {
        if (mainBuild == null || threadTuning.isEmpty()) return false;
        String key = model + "|" + mainBuild;
        for (String row : threadTuning.split(";")) if (row.equals(key)) return true;
        return false;
    }
    // PEANUTS end

    // PEANUTS: the ordinary FPSLocker code plan requires a matching main build.
    boolean fpsLockerPlanMatches(String mainBuild) {
        if (fpsLockerPlan.isEmpty() || mainBuild == null) return true;
        for (String row : fpsLockerPlan.split(";"))
            if (row.startsWith(mainBuild + ",")) return true;
        return false;
    }

    boolean fpsRestart(int started, int selected) {
        return (started == -2) != (selected == -2) || !fpsPlan120.isEmpty() && (started == 120) != (selected == 120);
    }
    // PEANUTS: native timing modes need an engine target as well as a presentation limit.
    boolean usesFpsModeTarget() {
        return !fpsPlan120.isEmpty() || (!fpsModes.isEmpty() && fpsLocker.isEmpty() && fpsLockerPlan.isEmpty());
    }
    int fpsModeTarget(int selected) { return fpsMode(selected) == 120 ? 0 : fpsMode(selected) == 30 ? 30 : 60; }
    List<String> fpsModeEnv(int selected) {
        List<String> env = new ArrayList<>();
        boolean high = fpsMode(selected) == 120;
        int rate = high ? 120 : fpsMode(selected) == 30 ? 30 : 60;
        env.add("DM_FPSLOCKER_PLAN=" + (high ? fpsPlan120 : ""));
        env.add("DM_FPSLOCKER=" + (high ? fpsLocker : ""));
        env.add("DM_FPSLOCKER_INTERVAL=" + (high ? 1 : 0));
        env.add("DM_FPS_TARGET=" + fpsModeTarget(selected));
        env.add("DM_FPS_LIMIT=" + rate);
        env.add("DM_PRESENT_INTERVAL=game");
        env.add("DM_PRESENT_HZ=" + (high ? 120 : 60));
        env.add("DM_VSYNC_HZ=" + (high ? 120 : 60));
        return env;
    }

    /** The variant whose label is w:h (a native aspect mod: "43" for "4:3"), or null when the profile has none */
    String aspectVariant(String label) {
        for (String v : variants.split(",")) { int eq = v.indexOf('='); if (eq > 0 && v.substring(eq + 1).equals(label)) return v.substring(0, eq); }
        return null;
    }
    // PEANUTS begin: a frame rate that starts another version of the game's code (game.tsv variant row labelled "<rate>fps": Animal Crossing: New Horizons' 60 fps
    // speed fix, dm/games/01006F8002326000/speedfix60). The frame limit list's cap of that rate starts the pack's <variant>/ modules and its RomFS overlay, display paced
    /** The variant the frame rate cap of this rate starts (60 for the stored 0 of the frame limit list), or null when the profile has none for it */
    String fpsVariant(int rate) {
        for (String v : variants.split(",")) { int eq = v.indexOf('='); if (eq > 0 && v.substring(eq + 1).equals(rate + "fps")) return v.substring(0, eq); }
        return null;
    }
    /** Whether any frame rate starts a variant: its cap then applies at the next start, from Game owned and back (GameActivity.settingsEnv) */
    boolean hasFpsVariant() {
        for (String v : variants.split(",")) if (v.matches("[^=]+=[0-9]+fps")) return true;
        return false;
    }
    // PEANUTS end
    boolean dlss;   // game.tsv has dlss_standin rows (build.gradle dlssOf): the game's DLSS runs on the host's GSR2 stand-in, with its Upscaler modes and sliders (Prefs.dlssGame)
    boolean decoupled;   // game.tsv has fps_decouple rows (build.gradle decoupleOf): the game's speed follows its measured frame rate, so it gets a frame limit (Prefs.paced)
    String romfsChecks = "";   // game.tsv romfs_check rows (build.gradle romfsChecksOf): "<path>|<line>|<expected or main>", ';' between them (RomfsCheck)

    /** Whether Game resolution does something for this game (its profile has window_fn, res_levels or graphics_scale rows) */
    boolean hasResolution() { return resolution.equals("window") || resolution.startsWith("scale:"); }

    /**
     * The host's environment lines for a Game resolution choice (Prefs.WINDOWS: "original", "2560x1440", "1920x1080", "1280x720", "960x540", "848x480"): DM_WINDOW_SIZE=&lt;choice&gt; for a game with
     * window_fn rows (its window size) or res_levels rows (a cap on its dynamic resolution); DM_GRAPHICS_SCALE and DM_OPMODE from the choice's graphics_scale row for a game that sizes its scenes by the graphics scale. Such a
     * game has only the few sizes its scales give, so a size choice without a row of its own takes the row of the largest size that fits in it, or the smallest row when none fits (Phone 540p on a game whose
     * smallest is 1280x720); Original without a row sets nothing (the game's own). A row whose scale and mode a larger row also has is a size the scales do not give: it adds
     * DM_GRAPHICS_SIZE=&lt;its size&gt;, which the game's size gate draws (Mario Tennis Fever's 960x540, android/mtf_size.c). None for a game with neither.
     */
    List<String> resolutionEnv(String choice) {
        List<String> env = new ArrayList<>();
        if (resolution.equals("window")) env.add("DM_WINDOW_SIZE=" + choice);
        else {
            int[] m = scaleRow(choice);
            if (m != null) { env.add("DM_GRAPHICS_SCALE=" + m[0]); env.add("DM_OPMODE=" + m[1]); }
            int[] g = gateSize(scalePick(choice));
            if (g != null) env.add("DM_GRAPHICS_SIZE=" + g[0] + "x" + g[1]);
        }
        return env;
    }

    public static final class Option {
        public final String env;
        public final String label;
        public final String description;
        public final boolean live;   // false = restart, true = live
        public final String implies; // env var of option implied by this option, or ""
        public final String needs;   // fixup marker required by this option (e.g. "OOT_PATCHES"), or ""
        public final String patches; // exact-build literal code words, '~' between rows
        public final String group;   // PEANUTS: the option_group it belongs to (one radio choice, at most one member on), or ""

        public Option(String env, String label, String description, boolean live, String implies, String needs) {
            this(env, label, description, live, implies, needs, "");
        }

        public Option(String env, String label, String description, boolean live, String implies, String needs, String patches) {
            this(env, label, description, live, implies, needs, patches, "");
        }

        public Option(String env, String label, String description, boolean live, String implies, String needs, String patches, String group) {   // PEANUTS: group
            this.group = group != null ? group : "";
            this.env = env != null ? env : "";
            this.label = label != null ? label : "";
            this.description = description != null ? description : "";
            this.live = live;
            this.implies = implies != null ? implies : "";
            this.needs = needs != null ? needs : "";
            this.patches = patches != null ? patches : "";
        }

        public Option(String env, String label, String description, boolean live) {
            this(env, label, description, live, "", "");
        }

        public boolean hasImplies() { return !implies.isEmpty(); }
        public boolean hasNeeds() { return !needs.isEmpty(); }

        public String envLine() { return env + "=1"; }

        /** Whether this option's required fixup marker (if any) is present in the pack */
        public boolean isSupported(File packDir) {
            return needs.isEmpty() || hasFixupMarker(packDir, needs);
        }

        @Override public boolean equals(Object o) {
            if (this == o) return true;
            if (!(o instanceof Option)) return false;
            Option that = (Option) o;
            return live == that.live && env.equals(that.env) && label.equals(that.label)
                    && description.equals(that.description) && implies.equals(that.implies)
                    && needs.equals(that.needs) && patches.equals(that.patches) && group.equals(that.group);   // PEANUTS: group
        }

        @Override public int hashCode() {
            return java.util.Objects.hash(env, label, description, live, implies, needs, patches, group);   // PEANUTS: group
        }

        @Override public String toString() {
            return env + "|" + label + "|" + description + "|" + (live ? "live" : "restart")
                    + (hasImplies() ? "|implies=" + implies : "") + (hasNeeds() ? "|needs=" + needs : "")
                    + (patches.isEmpty() ? "" : "|patches=" + patches) + (group.isEmpty() ? "" : "|group=" + group);   // PEANUTS: group
        }
    }

    // PEANUTS begin: option groups (game.tsv option_group <name> <label> <description>, members' group=<name>): Game settings and the in-game panel show the
    // members as one radio choice, Default (none on) first; choosing one turns the others off (Prefs.gameOptionGroup), and the launch takes at most one member
    public static final class OptionGroup {
        public final String name, label, description;
        public OptionGroup(String name, String label, String description) {
            this.name = name != null ? name : ""; this.label = label != null ? label : ""; this.description = description != null ? description : "";
        }
    }

    /** Parse option_group rows encoded as "<name>|<label>|<description>", ';' between them */
    static List<OptionGroup> parseOptionGroups(String text) {
        if (text == null || text.trim().isEmpty()) return Collections.emptyList();
        List<OptionGroup> out = new ArrayList<>();
        for (String row : text.split(";")) {
            String[] f = row.trim().split("\\|", -1);
            if (f.length >= 3 && !f[0].trim().isEmpty()) out.add(new OptionGroup(f[0].trim(), f[1].trim(), f[2].trim()));
        }
        return Collections.unmodifiableList(out);
    }

    /** A group's members, in the profile's order */
    static List<Option> groupMembers(List<Option> options, String group) {
        List<Option> out = new ArrayList<>();
        if (options != null && group != null && !group.isEmpty()) for (Option o : options) if (group.equals(o.group)) out.add(o);
        return out;
    }

    /** The group's member that is on (the first, should stored settings have more), or null for Default */
    static Option groupChoice(List<Option> options, String group, java.util.function.Predicate<String> isOptionOn) {
        for (Option o : groupMembers(options, group)) if (isOptionOn.test(o.env)) return o;
        return null;
    }

    /** The groups that have members, in the profile's order */
    List<OptionGroup> shownGroups() {
        List<OptionGroup> out = new ArrayList<>();
        for (OptionGroup gr : optionGroups) if (!groupMembers(options, gr.name).isEmpty()) out.add(gr);
        return out;
    }
    // PEANUTS end

    /** Parse option rows encoded as "<env>|<label>|<description>|<restart|live>[|<implies>[|<needs>[|<patches>[|<key>=<value>...]]]]", ';' between them.
     *  PEANUTS: from the 8th field on, <key>=<value> tokens written only when set, in any order, unknown keys ignored: group=<name> (option_group) */
    static List<Option> parseOptions(String text) {
        if (text == null || text.trim().isEmpty()) return Collections.emptyList();
        List<Option> out = new ArrayList<>();
        for (String row : text.split(";")) {
            String r = row.trim();
            if (r.isEmpty()) continue;
            String[] f = r.split("\\|", -1);
            if (f.length >= 3 && !f[0].trim().isEmpty()) {
                boolean live = f.length > 3 && "live".equalsIgnoreCase(f[3].trim());
                String implies = f.length > 4 ? f[4].trim() : "";
                String needs = f.length > 5 ? f[5].trim() : "";
                String patches = f.length > 6 ? f[6].trim() : "";
                String group = "";   // PEANUTS begin: fields from the 8th on are <key>=<value> tokens in any order (build.gradle optionsOf); a key this build does not know is ignored
                for (int k = 7; k < f.length; k++) {
                    String tok = f[k].trim();
                    if (tok.startsWith("group=")) group = tok.substring("group=".length()).trim();
                }
                // PEANUTS end
                out.add(new Option(f[0].trim(), f[1].trim(), f[2].trim(), live, implies, needs, patches, group));
            }
        }
        return Collections.unmodifiableList(out);
    }

    /** Find an enabled option that implies targetOpt, or null */
    static Option findImpliedBy(List<Option> options, Option targetOpt, java.util.function.Predicate<String> isOptionOn) {
        if (options == null || targetOpt == null) return null;
        for (Option opt : options) {
            if (opt != targetOpt && !opt.implies.isEmpty() && opt.implies.equals(targetOpt.env) && isOptionOn.test(opt.env)) {
                return opt;
            }
        }
        return null;
    }

    /** Build environment lines ("<ENV>=1") for enabled options */
    static List<String> buildOptionsEnv(List<Option> options, java.util.function.Predicate<String> isOptionOn) {
        List<String> env = new ArrayList<>();
        if (options == null || options.isEmpty()) return env;
        List<String> patches = new ArrayList<>();
        for (Option opt : options) {
            boolean on = isOptionOn.test(opt.env) || findImpliedBy(options, opt, isOptionOn) != null;
            if (!opt.group.isEmpty()) on = groupChoice(options, opt.group, isOptionOn) == opt;   // PEANUTS: one member of a group at most
            if (on) {
                env.add(opt.envLine());
                if (!opt.patches.isEmpty()) patches.add(opt.patches.replace('~', ';'));
            }
        }
        if (!patches.isEmpty()) env.add("DM_OPTION_PATCHES=" + String.join(";", patches));
        return env;
    }

    /** Environment lines ("<ENV>=1") for options enabled for this profile */
    List<String> optionsEnv(java.util.function.Predicate<String> isOptionOn) {
        return buildOptionsEnv(options, isOptionOn);
    }

    /** Whether a pack's main.fixups.tsv has "# <marker> 1" */
    static boolean hasFixupMarker(File packDir, String marker) {
        if (packDir == null || !packDir.isDirectory() || marker == null || marker.trim().isEmpty()) return false;
        File f = new File(packDir, "main.fixups.tsv");
        if (!f.isFile()) return false;
        String target = "# " + marker.trim();
        try (BufferedReader r = Files.newBufferedReader(f.toPath(), StandardCharsets.UTF_8)) {
            String line;
            while ((line = r.readLine()) != null) {
                if (line.startsWith(target)) {
                    String[] parts = line.split("\\s+");
                    if (parts.length >= 3 && "1".equals(parts[2])) return true;
                }
            }
        } catch (IOException e) {
            return false;
        }
        return false;
    }


    /**
     * Whether Game resolution changes while the game runs (the in-game panel): only for a game with graphics_scale rows, whose host changes the graphics scale and operation mode
     * live and posts the console's notifications (Native.graphicsSet). A window_fn game's window size is written into its code at load, and a res_levels game's level lists
     * are rewritten in its read-only data at load (loader.c): both apply at the next start.
     */
    boolean resolutionLive() { return resolution.startsWith("scale:"); }

    /**
     * The graphics scale, operation mode and graphics size for a choice while the game runs (Native.graphicsSet): {scale, mode, width, height} of the row resolutionEnv takes, the size
     * 0x0 unless the row has DM_GRAPHICS_SIZE; {-1, -1, 0, 0} where it sets nothing (Original without a row: the game's own, as a start without the lines); null for a game without
     * graphics_scale rows.
     */
    int[] resolutionLive(String choice) {
        if (!resolutionLive()) return null;
        int[] m = scaleRow(choice), g = gateSize(scalePick(choice));
        return m == null ? new int[] {-1, -1, 0, 0} : new int[] {m[0], m[1], g != null ? g[0] : 0, g != null ? g[1] : 0};
    }

    /**
     * A graphics_scale row's size when the scales do not give it: another row has the same scale and mode and is larger on both sides (Mario Tennis Fever's 960x540 beside its
     * 1280x720, both handheld scale 2), so the host's size gate for that game draws it (DM_GRAPHICS_SIZE); null for any other row
     */
    private int[] gateSize(String row) {
        if (row == null || !resolution.startsWith("scale:")) return null;
        int eq = row.indexOf('=');
        int[] s = size(row.substring(0, eq));
        if (s == null) return null;
        for (String r : resolution.substring(6).split(",")) {
            int e = r.indexOf('=');
            if (e <= 0 || r.equals(row) || !r.substring(e).equals(row.substring(eq))) continue;
            int[] o = size(r.substring(0, e));
            if (o != null && o[0] > s[0] && o[1] > s[1]) return s;
        }
        return null;
    }

    /** The choice's graphics_scale row as {scale, operation mode (0 handheld, 1 console)}: its own row, else the largest that fits in it, else the smallest; null when none applies */
    private int[] scaleRow(String choice) {
        String r = scalePick(choice);
        if (r == null) return null;
        int eq = r.indexOf('='), sl = r.indexOf('/');
        try { return new int[] {Integer.parseInt(r.substring(eq + 1, sl)), r.substring(sl + 1).equals("handheld") ? 0 : 1}; } catch (NumberFormatException e) { return null; }
    }

    /**
     * A choice's label for this game: Prefs' name, plus the size the game really draws when its graphics_scale rows have no row of that size
     * ("Phone 540p (960x540) · draws 1280x720 here"), so a choice that falls back to another does not look like it did nothing
     */
    String windowLabel(String choice, String name) {
        String r = scalePick(choice);
        if (r == null || r.startsWith(choice + "=")) return name;
        String c = r.substring(0, r.indexOf('='));
        return size(c) == null ? name : name + " \u00b7 draws " + c + " here";
    }

    static final String[] MODE_NAMES = {"Docked", "Handheld"};

    /**
     * The two-choice form of Game resolution: a game whose graphics_scale rows are one console row and one handheld row, both sizes (the game's docked and handheld
     * outputs, nothing between them), gets the choices Docked and Handheld instead of the phone sizes (Game settings, the in-game panel). {the console row's size,
     * the handheld row's size}: the values the two choices store. Null for any other game
     */
    String[] modes() {
        if (!resolution.startsWith("scale:")) return null;
        String[] rs = resolution.substring(6).split(",");
        if (rs.length != 2) return null;
        String[] m = new String[2];
        for (String r : rs) {
            int eq = r.indexOf('='), sl = r.indexOf('/');
            if (eq <= 0 || sl < eq || size(r.substring(0, eq)) == null) return null;
            String mode = r.substring(sl + 1);
            int k = mode.equals("console") ? 0 : mode.equals("handheld") ? 1 : -1;
            if (k < 0 || m[k] != null) return null;
            m[k] = r.substring(0, eq);
        }
        return m;
    }

    /** A two-choice form's label (k: 0 docked, 1 handheld): "Docked (1152p)" for a console row of 2048x1152, "Handheld (1080p)" for a handheld row of 1920x1080; null without the form */
    String modeLabel(int k) {
        String[] m = modes();
        return m == null ? null : MODE_NAMES[k] + " (" + size(m[k])[1] + "p)";
    }

    /**
     * Which of the two choices a Game resolution value takes (the row resolutionEnv takes): 0 docked, 1 handheld; -1 without the form. Original takes no row and starts the
     * game as its profile's op_mode says; it shows as Docked (an older choice, or Settings' default), and picking Docked stores the console row's size
     */
    int modeOf(String choice) {
        String[] m = modes();
        if (m == null) return -1;
        String r = scalePick(choice);
        if (r == null) return choice.equals("original") ? 0 : -1;
        String c = r.substring(0, r.indexOf('='));
        return c.equals(m[0]) ? 0 : c.equals(m[1]) ? 1 : -1;
    }

    /**
     * The window a Game resolution value gives this game, as a comparable choice (ResPresets.current): the choice of the graphics_scale row it takes (Phone 540p → "1280x720"
     * on a game whose smallest row is 1280x720), null where it takes none; the value itself for a game without graphics_scale rows
     */
    String windowRow(String choice) {
        if (choice == null || !resolution.startsWith("scale:")) return choice;
        String r = scalePick(choice);
        return r == null ? null : r.substring(0, r.indexOf('='));
    }

    /** The graphics_scale row a choice takes ("WxH=scale/mode"): its own, else the largest that fits in it, else the smallest; null without rows */
    private String scalePick(String choice) {
        if (!resolution.startsWith("scale:")) return null;
        String hit = null, fit = null, least = null;
        long fitPx = -1, leastPx = Long.MAX_VALUE;
        int[] want = size(choice);
        for (String r : resolution.substring(6).split(",")) {
            int eq = r.indexOf('='), sl = r.indexOf('/');
            if (eq <= 0 || sl < eq) continue;
            String c = r.substring(0, eq);
            if (c.equals(choice)) { hit = r; break; }
            int[] s = size(c);
            if (s == null || want == null) continue;
            long px = (long) s[0] * s[1];
            if (s[0] <= want[0] && s[1] <= want[1] && px > fitPx) { fit = r; fitPx = px; }
            if (px < leastPx) { least = r; leastPx = px; }
        }
        return hit != null ? hit : fit != null ? fit : least;
    }

    /** "WxH" as {w, h}; null for "original" or anything else */
    private static int[] size(String c) {
        int x = c.indexOf('x');
        if (x <= 0) return null;
        try { return new int[] {Integer.parseInt(c.substring(0, x)), Integer.parseInt(c.substring(x + 1))}; } catch (NumberFormatException e) { return null; }
    }

    // ---- Resolution, Upscaling quality and Graphics quality: a game whose profile has a render_cfg row (the host writes its output and render size into the game's render
    // configurations, hle_render.c; build.gradle resolutionOf: "render:<min output height>:<original WxH>:<render_cfg max_render WxH>:<the game's own pool MiB>:<MiB=WxH>/…:<out_h>",
    // the last three from its rt_pool row, empty without one). Three rows in Game settings and the in-game panel instead of Game resolution ----

    /** The launcher's sizes (Prefs.WINDOWS without Original, here because the JVM test has no Prefs), largest first */
    static final String[] SIZES = {"2560x1440", "1920x1080", "1280x720", "960x540", "848x480"};
    /** The upscaling choices, best first: the render size in percent of the output (DM_RENDER_PCT); 100 is the output itself (the upscaler only anti-aliases) */
    static final int[] RENDER_PCTS = {100, 67, 59, 50, 33};
    static final int RENDER_PCT_DEFAULT = 50;

    /** A render setting: the output (a size of SIZES or "original"), the render scale in percent and the graphics quality (true quality, false performance) */
    static final class Render {
        final String out; final int pct; final boolean quality;
        Render(String out, int pct, boolean quality) { this.out = out; this.pct = pct; this.quality = quality; }
        @Override public boolean equals(Object o) { return o instanceof Render && ((Render) o).out.equals(out) && ((Render) o).pct == pct && ((Render) o).quality == quality; }
        @Override public int hashCode() { return out.hashCode() * 31 + pct * 2 + (quality ? 1 : 0); }
        @Override public String toString() { return out + "@" + pct + (quality ? "/quality" : "/performance"); }
    }

    /** Whether the profile has a render_cfg row: the three rows are shown only then */
    boolean renderCfg() { return resolution.startsWith("render:"); }
    private String renderField(int i) { String[] f = resolution.split(":", -1); return f.length > i ? f[i] : ""; }
    private int renderMin() { try { return Integer.parseInt(renderField(1)); } catch (NumberFormatException e) { return 720; } }
    private int[] renderOriginal() { int[] s = size(renderField(2)); return s != null ? s : new int[] {1920, 1080}; }
    private int[] renderCap() { int[] s = size(renderField(3)); return s != null ? s : new int[] {1280, 720}; }
    private String[] renderTiers() { return renderField(5).isEmpty() ? new String[0] : renderField(5).split("/"); }

    /** The Resolution choices, largest first: the launcher's sizes from the row's smallest output height up, and Original (the row's original size) in its place */
    String[] renderOutputs() {
        int oh = renderOriginal()[1];
        List<String> l = new ArrayList<>();
        boolean orig = false;
        for (String w : SIZES) {
            int[] s = size(w);
            if (s[1] < renderMin()) continue;
            if (!orig && s[1] <= oh) { l.add("original"); orig = true; }
            if (s[1] != oh) l.add(w);
        }
        if (!orig) l.add("original");
        return l.toArray(new String[0]);
    }
    /** An output choice's size: Original is the row's original */
    int[] renderOut(String out) { return out.equals("original") ? renderOriginal() : size(out); }

    /**
     * A Resolution choice's label: "<height>p" from heightFmt ("%dp"), Original from originalFmt with its height ("%dp (original docked)"), and heavyFmt around a size above the
     * original ("%s (heavy)"). The formats are the app's string resources (render_res_height, render_res_original, render_heavy)
     */
    String renderOutLabel(String out, String heightFmt, String originalFmt, String heavyFmt) {
        if (out.equals("original")) return String.format(Locale.ROOT, originalFmt, renderOriginal()[1]);
        int[] s = size(out);
        String l = String.format(Locale.ROOT, heightFmt, s[1]);
        return s[1] > renderOriginal()[1] ? String.format(Locale.ROOT, heavyFmt, l) : l;
    }
    /** An Upscaling quality choice's label: names[i] for RENDER_PCTS[i] (render_upscale), heavyFmt around 100 % */
    static String renderPctLabel(int pct, String[] names, String heavyFmt) {
        for (int i = 0; i < RENDER_PCTS.length; i++) if (RENDER_PCTS[i] == pct) return pct == 100 ? String.format(Locale.ROOT, heavyFmt, names[i]) : names[i];
        return pct + " %";
    }

    /**
     * The setting stored for this game, read the way the launcher shows it (a lazy migration: nothing is rewritten until the player picks): window = Prefs.gameWindow (the old Game
     * resolution value), pct and quality -1 when not stored. An old 2048x1152 or Original (the old Docked) gives Original with Performance upscaling (50 %) and Quality graphics;
     * a size below the smallest offered (540p, 480p) gives the smallest (720p); a size not offered, or none, gives the profile's default (android_window, else 1080p); unset pct 50,
     * unset quality Performance
     */
    Render renderSetting(String window, int pct, int quality) {
        List<String> outs = java.util.Arrays.asList(renderOutputs());
        String o = window == null ? "" : window;
        int[] orig = renderOriginal(), s = size(o);
        boolean docked = o.equals("original") || (s != null && s[0] == orig[0] && s[1] == orig[1]);
        if (docked) o = "original";
        else if (s != null && s[1] < renderMin()) o = outs.get(outs.size() - 1);
        else if (!outs.contains(o)) o = outs.contains(this.window) ? this.window : "1920x1080";
        int p = RENDER_PCT_DEFAULT;
        for (int k : RENDER_PCTS) if (k == pct) p = pct;
        boolean q = quality < 0 ? docked && pct < 0 : quality == 1;
        return new Render(o, p, q);
    }

    /** The host's lines for a setting: DM_WINDOW_SIZE, DM_RENDER_PCT and DM_GFX_QUALITY (hle_render.c; the loader picks the render target pool from the first two) */
    static List<String> renderEnv(Render r) {
        return List.of("DM_WINDOW_SIZE=" + r.out, "DM_RENDER_PCT=" + r.pct, "DM_GFX_QUALITY=" + (r.quality ? "quality" : "performance"));
    }
    /** The output height the in-game panel sends (Native.renderSet): 0 for Original */
    int renderOutH(Render r) { return r.out.equals("original") ? 0 : renderOut(r.out)[1]; }
    /**
     * The in-game panel's live call for a pick (Native.renderSet): the output height (0 for Original), the render scale and the graphics quality (1 Quality, 0 Performance), each
     * -1 when the pick leaves it as it was; null when nothing changed. All three apply at once; the pool size the game started with never changes (renderRestartNote)
     */
    int[] renderLive(Render was, Render pick) {
        if (pick.equals(was)) return null;
        return new int[] {pick.out.equals(was.out) ? -1 : renderOutH(pick), pick.pct == was.pct ? -1 : pick.pct, pick.quality == was.quality ? -1 : pick.quality ? 1 : 0};
    }

    /** The render size before any cap, as the host computes it (render_cfg.h rcfg_render: even sides, 33 % exactly a third, 67 % exactly two thirds, 100 % the output) */
    int[] renderSize(Render r) {
        int[] o = renderOut(r.out);
        if (r.pct == 100) return o;
        if (r.pct == 33) return new int[] {o[0] / 3, o[1] / 3};
        int num = r.pct == 67 ? 2 : r.pct == 50 ? 1 : r.pct, den = r.pct == 67 ? 3 : r.pct == 50 ? 2 : 100;
        return new int[] {even(o[0], num, den), even(o[1], num, den)};
    }
    private static int even(int x, int num, int den) { long q = ((long) x * num + den) / (2L * den) * 2; return q < 2 ? 2 : (int) q; }

    /**
     * The render target pool (MiB) the host's loader picks for a setting the game starts with (rt_pool.h rtp_need and rtp_choose, without DM_RT_POOL_MB): the game's own while the
     * render size fits render_cfg's cap and the output is below out_h, else the smallest larger size whose cap holds it (the largest when none does); at least the first larger
     * size on a device of more than 12 GB (lowRam false). 0 without an rt_pool row
     */
    int renderPool(Render r, boolean lowRam) {
        String[] tiers = renderTiers();
        int base, outh;
        try { base = Integer.parseInt(renderField(4)); } catch (NumberFormatException e) { return 0; }
        try { outh = Integer.parseInt(renderField(6)); } catch (NumberFormatException e) { outh = 0; }
        int[] rs = renderSize(r), cap = renderCap();
        int need = rs[0] <= cap[0] && rs[1] <= cap[1] ? -1 : tiers.length - 1;
        if (need >= 0) for (int i = 0; i < tiers.length; i++) { int[] c = size(tiers[i].substring(tiers[i].indexOf('=') + 1)); if (c != null && rs[0] <= c[0] && rs[1] <= c[1]) { need = i; break; } }
        if (outh > 0 && renderOut(r.out)[1] >= outh && need < 0) need = 0;
        if (!lowRam && need < 0 && tiers.length > 0) need = 0;
        return need < 0 ? base : Integer.parseInt(tiers[need].substring(0, tiers[need].indexOf('=')));
    }
    /** The render size cap a pool gives (render_cfg's below the larger sizes: rt_pool.h rtp_cap) */
    int[] renderPoolCap(int mb) {
        int[] cap = renderCap();
        for (String t : renderTiers()) { int eq = t.indexOf('='); if (eq > 0 && mb >= Integer.parseInt(t.substring(0, eq))) cap = size(t.substring(eq + 1)); }
        return cap;
    }

    /**
     * Whether a pick shows the one line "This change will apply on game restart." (render_restart_note): it needs another render target pool than the one that matters now.
     * In the in-game panel (running: the setting the game started with): the pick's render size is above the started pool's cap, so the host clamps it until the next start
     * (hle_render.c pend_set). In Game settings (running null, no game runs; before: the setting stored before the pick): the pick needs another pool size than the stored one
     */
    boolean renderRestartNote(Render pick, Render running, Render before, boolean lowRam) {
        if (renderTiers().length == 0) return false;   // no rt_pool row: no pool to change
        if (running != null) { int[] cap = renderPoolCap(renderPool(running, lowRam)), rs = renderSize(pick); return rs[0] > cap[0] || rs[1] > cap[1]; }
        return before != null && renderPool(before, lowRam) != renderPool(pick, lowRam);
    }

    /** Whether any game of this APK has Game resolution (Settings shows its default only then) */
    static boolean anyResolution() { for (Profile p : all()) if (p.hasResolution()) return true; return false; }

    Profile(String titleId, String name, int shaderTotal, String shaderInputs, String builds, String reqs, String status) {
        this.reqs = reqs;
        this.status = status;
        this.titleId = titleId;
        this.name = name;
        this.shaderTotal = shaderTotal;
        this.shaderInputs = shaderInputs;
        this.builds = builds;
    }

    /** The profiles of a BuildConfig.NX_PROFILES table; a malformed line is skipped */
    static List<Profile> parse(String table) {
        List<Profile> out = new ArrayList<>();
        for (String line : table.split("\n")) {
            String[] c = line.split("\t", -1);
            if (c.length < 5 || !c[0].matches("[0-9A-F]{16}")) continue;
            int total;
            try { total = Integer.parseInt(c[2]); } catch (NumberFormatException e) { total = 0; }
            Profile p = new Profile(c[0], c[1].isEmpty() ? c[0] : c[1], total, c[3], c[4], c.length > 5 ? c[5] : "", c.length > 6 ? c[6] : "");
            p.delta = c.length > 7 ? c[7] : "";
            p.stamp = c.length > 8 ? c[8] : "";
            p.resolution = c.length > 9 ? c[9] : "";
            p.romfsChecks = c.length > 10 ? c[10] : "";
            if (c.length > 11 && !c[11].isEmpty()) p.gpuTs = c[11];
            p.window = c.length > 12 ? c[12] : "";
            p.decoupled = c.length > 13 && c[13].equals("1");
            p.drs = c.length > 14 && c[14].equals("1");
            try { p.fpsLimit = c.length > 15 && !c[15].isEmpty() ? Math.max(0, Integer.parseInt(c[15])) : 0; } catch (NumberFormatException e) { p.fpsLimit = 0; }
            p.dlss = c.length > 16 && c[16].equals("1");
            p.presentOnly = c.length > 17 && c[17].equals("1");
            p.steps = c.length > 18 && c[18].equals("1");
            p.vegetationDetail = c.length > 19 && c[19].equals("1");
            p.options = parseOptions(c.length > 20 ? c[20] : "");
            p.scenes = c.length > 21 ? c[21] : "";
            p.presets = c.length > 22 ? c[22] : "";
            p.skipLayers = c.length > 23 ? c[23] : "";
            p.recommend = c.length > 24 ? c[24] : "";
            p.variants = c.length > 25 ? c[25] : "";
            p.presetFrom = c.length > 26 ? c[26] : "";
            p.linkPlay = c.length > 27 && c[27].equals("1");
            p.cameraAspects = c.length > 28 ? c[28] : "";
            p.timeOfDay = c.length > 29 && c[29].equals("1");
            p.cheats = c.length > 30 && c[30].equals("1");
            try { int maximum = c.length > 31 ? Integer.parseInt(c[31]) : 60; p.fpsLimitMax = maximum == 90 || maximum == 120 ? maximum : 60; } catch (NumberFormatException e) { p.fpsLimitMax = 60; }
            p.fpsLocker = c.length > 32 ? c[32] : "";
            p.fpsLockerPlan = c.length > 33 ? c[33] : "";
            p.fpsLimitMin = c.length > 34 && "30".equals(c[34]) ? 30 : 20;
            p.fpsModes = c.length > 35 ? c[35] : "";
            p.fpsPlan120 = c.length > 36 ? c[36] : "";
            p.elapsedFrameStep = c.length > 37 && c[37].equals("1"); // PEANUTS: Optional trailing field for older profile tables.
            p.ownedByDefault = c.length > 38 && c[38].equals("1");   // PEANUTS: fps_owned_default
            p.aspectPlan = c.length > 39 ? c[39] : "";   // PEANUTS: aspect_plan
            p.aspectUntested = c.length > 40 && c[40].equals("1");   // PEANUTS: aspect_plan_untested
            try { p.fpsTarget = c.length > 41 && !c[41].isEmpty() ? Math.max(0, Integer.parseInt(c[41])) : 0; } catch (NumberFormatException e) { p.fpsTarget = 0; }   // PEANUTS: fps_target
            p.fpsRates = c.length > 42 ? c[42] : "";   // PEANUTS: the rates the engine rows hold beyond 60, 30, 20 and 15
            p.thermalCap = c.length > 43 && c[43].equals("1");   // PEANUTS: thermal_cap
            p.optionGroups = parseOptionGroups(c.length > 44 ? c[44] : "");   // PEANUTS: option groups
            p.localPlay = c.length > 45 ? c[45] : "";   // PEANUTS: local_play (Peanuts Local)
            p.threadTuning = c.length > 46 ? c[46] : "";   // PEANUTS: android_thread_tuning
            out.add(p);
        }
        return Collections.unmodifiableList(out);
    }

    private static List<Profile> all;

    /** The games this APK runs, in build.gradle's order (the first is the default) */
    static synchronized List<Profile> all() {
        if (all == null) all = parse(kitIndex(BuildConfig.NX_PROFILES));   // PEANUTS: a remote APK's build kit index: a fix release's rows of this APK's games
        return all;
    }

    // PEANUTS begin: the build kit index (dev.peanuts.build.Kits.index), called by name so Profile compiles without Peanuts' classes (its JVM tests)
    private static String kitIndex(String table) {
        try {
            String t = (String) Class.forName("dev.peanuts.build.Kits").getMethod("index", String.class).invoke(null, table);
            parse(t);   // a fetched row this parser cannot take: the APK's own table, so a damaged index never stops the app's start
            return t;
        } catch (ReflectiveOperationException | RuntimeException | LinkageError e) { return table; }
    }
    // PEANUTS end

    /** This APK's profile of a title ID, null when it has none */
    static Profile of(String titleId) {
        for (Profile p : all()) if (p.titleId.equals(titleId)) return p;
        return null;
    }

    /** The default game (the first): the graphics self-test runs its host */
    static Profile first() { return all().get(0); }

    /**
     * Why this APK cannot run a title, in one plain sentence (null when it has its profile). Nothing inside this app can fix it (the host has the profile compiled in),
     * so the sentence says what to get and no button offers Prepare or Retry. name: the game's name when known (a pack's, a job's), else null. The title IDs this app
     * runs are in Settings › About
     */
    static String missing(String titleId, String name) {
        if (of(titleId) != null) return null;
        Profile other = null;
        for (Profile p : otherPrograms(titleId)) {
            if (titleId != null && titleId.startsWith("01") && p.titleId.startsWith("04")) { other = p; break; }   // PEANUTS: only a Switch 2 Edition (04... beside 01...) asks for an Edition upgrade re-dump; a Switch 1 multi-program application's other program does not
        }
        if (other != null)   // a dump of the game alone, whose other program (a Switch 2 Edition) this APK runs: say what the dump lacks (Pack.playableIdOf)
            return "These game files hold only the Switch game. This app version runs " + other.name + ", which they do not hold. Dump the game again with its "   // PEANUTS: build text in the player's words (0.1.8)
                    + "Nintendo Switch 2 Edition upgrade, then add the new game files.";
        return notIncluded(titleId, name);
    }

    /** missing's sentence for a title this APK has no profile of, whatever else it has (a dump that holds the other program says only this: DumpLayout.find) */
    static String notIncluded(String titleId, String name) {
        return "This app version does not include " + (name == null || name.isEmpty() || name.equals(titleId) ? "this game, " + titleId : name) + ". Install an app version that includes it.";   // PEANUTS: build text in the player's words (0.1.8)
    }

    /** A title ID without its platform byte (01 Switch, 04 Switch 2): scripts/pack_dump.py TITLE_NUMBER */
    static final long TITLE_NUMBER = 0x00FFFFFFFFFFFFFFL;

    /** The program index of a program ID: its low byte (0 for the game itself, 1 for a Switch 2 Edition's program beside it) */
    static int program(String titleId) {
        try { return (int) (Long.parseUnsignedLong(titleId, 16) & 0xFF); } catch (NumberFormatException e) { return 0; }
    }

    /**
     * This APK's profiles of other programs of titleId's application, lowest program first: program n &gt; 0's ID is the application's with n in its low byte, under
     * its own platform byte (Super Mario Bros. Wonder - Nintendo Switch 2 Edition, 040015100B514001, is program 1 of 010015100B514000). Empty for none, and for a
     * title ID that is not a game's own program 0
     */
    static List<Profile> otherPrograms(String titleId) {
        List<Profile> out = new ArrayList<>();
        long app;
        try { app = Long.parseUnsignedLong(titleId, 16); } catch (NumberFormatException e) { return out; }
        if ((app & 0xFF) != 0) return out;
        for (Profile p : all()) {
            long id;
            try { id = Long.parseUnsignedLong(p.titleId, 16); } catch (NumberFormatException e) { continue; }
            if ((id & 0xFF) != 0 && (id & TITLE_NUMBER & ~0xFFL) == (app & TITLE_NUMBER)) out.add(p);
        }
        out.sort((x, y) -> Integer.compare(program(x.titleId), program(y.titleId)));
        return out;
    }

    /** A version of a dump in words: 0 is the base game itself (no update installed; Mario Kart World 1.8.0's supported build), any other an update */
    static String versionName(long version) { return version == 0 ? "the base game" : "update " + version; }

    /** A version for a card's main text: "version 1.8.0" when game.tsv names it, else "" (versionName's "update 458752" is for Details only) */   // PEANUTS: build text in the player's words (0.1.8)
    static String shownVersion(String titleId, long version) {
        Profile p = of(titleId);
        String d = p == null ? null : p.display(version);
        return d == null ? "" : "version " + d;
    }

    /** Which versions of this game the APK supports, as a sentence for a dump it refuses (DumpCheck): its builds, by display version when game.tsv names one */
    String supported() {
        List<String> all = new ArrayList<>();
        for (Long v : buildMap().keySet()) all.add(buildName(v));
        return "This app supports " + name + " (" + titleId + ") " + String.join(" or ", all) + " only.";
    }

    /** The builds this APK supports, in the player's words only ("1.8.0", "update 458752 or the base game"), for a refusal's main text (supported() has the build IDs) */
    String supportedShort() {
        List<String> all = new ArrayList<>();
        for (Long v : buildMap().keySet()) { String d = display(v); all.add(d != null ? d : versionName(v)); }
        return String.join(" or ", all);
    }

    /** One of the profile's builds in words: "1.8.0 (the base game, version 0, main d00e4f399e411d06…)", "update 458752 (main e25c90c1c1366388…)" */
    String buildName(long v) {
        String d = display(v), main = buildMap().getOrDefault(v, Map.of()).get("main");
        String ids = main == null ? "" : "main " + main.substring(0, Math.min(16, main.length())) + "…";
        if (d != null) return d + " (" + (v == 0 ? "the base game, version 0" : "update " + v) + (ids.isEmpty() ? "" : ", " + ids) + ")";
        return versionName(v) + (ids.isEmpty() ? "" : " (" + ids + ")");
    }

    /** The display version game.tsv's build row gives a build ("1.8.0"), null when it gives none */
    String display(long v) {
        for (String b : builds.split(";")) {
            String[] c = b.trim().split(" ");
            if (c.length > 1 && c[0].equals(String.valueOf(v))) for (String t : c) if (t.startsWith("@")) return t.substring(1);
        }
        return null;
    }

    /** The profile's builds: version → module → build ID (the first 16 bytes, lower case, as game.tsv writes them) */
    Map<Long, Map<String, String>> buildMap() {
        Map<Long, Map<String, String>> out = new LinkedHashMap<>();
        for (String b : builds.split(";")) {
            String[] c = b.trim().split(" ");
            if (c.length < 2 || !c[0].matches("\\d+")) continue;
            Map<String, String> m = new LinkedHashMap<>();
            for (int i = 1; i < c.length; i++) {
                int eq = c[i].indexOf('=');
                if (eq > 0) m.put(c[i].substring(0, eq), c[i].substring(eq + 1).toLowerCase(Locale.ROOT));
            }
            out.put(Long.parseLong(c[0]), m);
        }
        return out;
    }
}
