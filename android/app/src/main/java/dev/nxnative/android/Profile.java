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
    String resolution = "";   // what Game resolution sets (build.gradle resolutionOf): "window" (window_fn rows), "scale:<choice>=<scale>/<console|handheld>,…" or "" (nothing: not offered)
    String gpuTs = "segment";   // game.tsv gpu_timestamps (build.gradle gpuTsOf; without a row the host's default, segment): "segment" or "submission", what the host does without DM_NVN_GPU_TS (Game settings › GPU timing)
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
    String drsFloors = "";   // game.tsv drs_floor rows (build.gradle drsFloorOf): a native dynamic resolution's verified floor, passed as DM_DRS_FLOOR_ROWS at every start (hle_fpslock.c)
    String fpsLocks = "";   // PEANUTS: game.tsv fps_lock rows (build.gradle fpsLockOf): the engine frame-limit rows the host sets to the frame rate cap, passed as DM_FPS_LOCK_ROWS at every start (hle_fpslock.c)
    int fpsLimitMin = 20;   // checked lower bound for timing correction plans
    int fpsLimitMax = 60;   // launcher-only opt-in to higher caps; does not change the runtime profile ABI
    int fpsTarget;   // PEANUTS: game.tsv fps_target (build.gradle fpsTargetOf), 0 without one: the host's default target, which a game without a frame limit starts at until the player picks a cap (Prefs.fpsCap)
    boolean thermalCap;   // PEANUTS: game.tsv thermal_cap 1: the launcher passes DM_THERMAL_CAP=1 (rates above 30 hold 30 while the phone is hot; hle_nvn.c thermal_capped)
    private String threadTuning = "";   // PEANUTS: semicolon-separated model and main Build ID pairs from android_thread_tuning.
    String ueMalloc = "";   // PEANUTS: game.tsv ue_malloc rows (build.gradle ueMallocOf), passed as DM_UE_MALLOC: Unreal's allocator at fixed addresses of a main build (dm/host/ue_malloc_row.h)
    // The Console mode row (ScreenMode) and the firmware-font check (dev.peanuts.ui.FontGate, by reflection), game facts from game.tsv (build.gradle, columns 50-53)
    boolean screenModeFree;   // screen_mode_free 1: op_mode handheld for speed only, the player may choose the mode
    String screenModeHandheld = "";   // screen_mode_handheld: "always", "low_ram" (a phone of 12 GB or less without a built-in gamepad) or "" (the profile's op_mode)
    String screenModeNote = "";   // screen_mode_note: the sentence under the Console mode row, "" without one
    boolean firmwareFonts;   // needs_firmware_fonts 1: the game stops at boot with Android's fallback font
    String fpsRates = "";   // PEANUTS: "40,45" when every Android build's main has an engine row of a rate kind (game.tsv fps_lock, build.gradle fpsRatesOf): the host holds every rate whatever the build, known before a run without a pack (FrameRateCaps.startRates)
    boolean drs;   // game.tsv has drs_ctl rows (build.gradle drsOf): the host can steer the game's dynamic resolution (Prefs.drsGame)
    String recommend = "";   // game.tsv recommend rows (build.gradle recommendOf): "<match>|<setting>=<value> …", ';' between them; the recommended settings per phone (Recommend, Prefs.recommended)
    String skipLayers = "";   // game.tsv skip_layers (build.gradle skipLayersOf): pixel shader keys whose draws the Speedhack setting drops (Prefs.skipLayersGame), "" = not offered
    String presetFrom = "";   // game.tsv res_preset_from rows (build.gradle presetFromOf): "<old id>=<id>", ';' between them; a stored Resolution that the profile no longer has takes the id it maps to (ResPresets.mapStored)
    boolean cheats;   // game.tsv has cheats rows (build.gradle; Prepare puts the files into the pack): Game settings › Cheats and the in-game panel's Cheats section (Cheats.java)
    boolean handheld;   // PEANUTS: game.tsv op_mode handheld (build.gradle opModeOf); ScreenMode reads it only for a game a build kit added (kitAdded), the APK's games keep BuildConfig.NX_PEANUTS_HANDHELD
    boolean code;   // PEANUTS: the profile has a patches.py (build.gradle codeOf): such a game comes only with an APK (Kits.overlay refuses a kit row that would add it)
    boolean kitAdded;   // PEANUTS: a game of the build kit index that the APK's own table (BuildConfig.NX_PROFILES) lacks (Kits.overlay, all)
    String onlinePlay = "";   // game.tsv online_play (build.gradle onlinePlayOf): "tested ...", another word (offered, not tested yet) or "" (no online play); read by dev.peanuts.online.Nextendo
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
    boolean aspectUntested;   // the profile has aspect_plan rows that peanuts/aspect-tested.tsv does not list: candidates from a scan of the game's code, not run on a device; Fill says so
    // PEANUTS: Display › Fill for a pack whose main build is mainBuild (null: not known): the host's camera patch (aspect rows) holds for every build, aspect_plan
    // rows only for the builds they name, as the game's start passes them (GameActivity). Rows for another build offered Fill that then kept 16:9 (issue #362)
    boolean fillable(String mainBuild) { return !cameraAspects.isEmpty() || (!aspectPlan.isEmpty() && aspectPlanMatches(mainBuild)); }
    // PEANUTS: Fill as a card's choice: offered for that card's main build and stored for the title (fillStored: GameSettings reads the stored ScreenShape.CHOICE,
    // so Profile, which many tests compile on its own, does not need ScreenShape). The Display dialog, its checked item, the row's value and a stored Fill's
    // clearing take the build of the card they are about (GameSettings: the opened card), not the title's card played last (#701 review)
    boolean filling(String mainBuild, boolean fillStored) { return fillable(mainBuild) && fillStored; }
    boolean aspectPlanMatches(String mainBuild) {
        if (aspectPlan.isEmpty() || mainBuild == null) return true;
        for (String row : aspectPlan.split(";"))
            if (row.startsWith(mainBuild + ",")) return true;
        return false;
    }
    /** Display's one line where Fill is not offered (issue #362), null where it is: no shape rows at all, or aspect_plan rows only for other builds than the pack's */
    static String noFill(Profile p, String mainBuild) {
        if (p != null && p.fillable(mainBuild)) return null;
        return p != null && !p.aspectPlan.isEmpty() ? "Fill: not available for this version of the game yet" : "Fill: not available for this game yet";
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

    /** Whether Game resolution does something for this game (its profile has window_fn or graphics_scale rows) */
    boolean hasResolution() { return resolution.equals("window") || resolution.startsWith("scale:"); }

    /**
     * The host's environment lines for a Game resolution choice (Prefs.WINDOWS: "original", "2560x1440", "1920x1080", "1280x720", "960x540", "848x480"): DM_WINDOW_SIZE=&lt;choice&gt; for a game with
     * window_fn rows (its window size); DM_GRAPHICS_SCALE and DM_OPMODE from the choice's graphics_scale row for a game that sizes its scenes by the graphics scale. Such a
     * game has only the few sizes its scales give, so a size choice without a row of its own takes the row of the largest size that fits in it, or the smallest row when none fits (Phone 540p on a game whose
     * smallest is 1280x720); Original without a row sets nothing (the game's own).
     * None for a game with neither.
     */
    List<String> resolutionEnv(String choice) {
        List<String> env = new ArrayList<>();
        if (resolution.equals("window")) env.add("DM_WINDOW_SIZE=" + choice);
        else {
            int[] m = scaleRow(choice);
            if (m != null) { env.add("DM_GRAPHICS_SCALE=" + m[0]); env.add("DM_OPMODE=" + m[1]); }
        }
        return env;
    }

    public static final class Option {
        public final String env;
        public final String label;
        public final String description;
        public final boolean live;   // false = restart, true = live
        public final String implies; // env var of option implied by this option, or ""
        public final String needs;   // fixup marker required by this option (e.g. "TEST_MARKER"), or ""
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
     * live and posts the console's notifications (Native.graphicsModeSet). A window_fn game's window size is written into its code at load (loader.c): it applies at the next start.
     */
    boolean resolutionLive() { return resolution.startsWith("scale:"); }

    /**
     * The graphics scale and operation mode for a choice while the game runs (Native.graphicsModeSet): {scale, mode} of the row resolutionEnv takes;
     * {-1, -1} where it sets nothing (Original without a row: the game's own, as a start without the lines); null for a game without
     * graphics_scale rows.
     */
    int[] resolutionLive(String choice) {
        if (!resolutionLive()) return null;
        int[] m = scaleRow(choice);
        return m == null ? new int[] {-1, -1} : new int[] {m[0], m[1]};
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
            // c[29] was time_of_day: the column stays, blank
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
            p.aspectUntested = c.length > 40 && c[40].equals("1");   // PEANUTS: aspect_plan rows not in peanuts/aspect-tested.tsv
            try { p.fpsTarget = c.length > 41 && !c[41].isEmpty() ? Math.max(0, Integer.parseInt(c[41])) : 0; } catch (NumberFormatException e) { p.fpsTarget = 0; }   // PEANUTS: fps_target
            p.fpsRates = c.length > 42 ? c[42] : "";   // PEANUTS: the rates the engine rows hold beyond 60, 30, 20 and 15
            p.thermalCap = c.length > 43 && c[43].equals("1");   // PEANUTS: thermal_cap
            p.optionGroups = parseOptionGroups(c.length > 44 ? c[44] : "");   // PEANUTS: option groups
            p.localPlay = c.length > 45 ? c[45] : "";   // PEANUTS: local_play (Peanuts Local)
            p.threadTuning = c.length > 46 ? c[46] : "";   // PEANUTS: android_thread_tuning
            p.handheld = c.length > 47 && c[47].equals("handheld");   // PEANUTS: op_mode handheld
            p.code = c.length > 48 && c[48].equals("1");   // PEANUTS: the profile has code (patches.py)
            p.ueMalloc = c.length > 49 ? c[49] : "";   // PEANUTS: ue_malloc
            p.screenModeFree = c.length > 50 && c[50].equals("1");   // screen_mode_free
            p.screenModeHandheld = c.length > 51 ? c[51] : "";   // screen_mode_handheld
            p.screenModeNote = c.length > 52 ? c[52] : "";   // screen_mode_note
            p.firmwareFonts = c.length > 53 && c[53].equals("1");   // needs_firmware_fonts
            p.fpsLocks = c.length > 54 ? c[54] : "";   // PEANUTS: fps_lock
            p.drsFloors = c.length > 55 ? c[55] : "";   // drs_floor
            p.onlinePlay = c.length > 56 ? c[56] : "";   // online_play (Nextendo)
            out.add(p);
        }
        return Collections.unmodifiableList(out);
    }

    private static List<Profile> all;

    /** The games this APK runs, in build.gradle's order (the first is the default) */
    static synchronized List<Profile> all() {
        if (all == null) all = kitAdded(parse(kitIndex(BuildConfig.NX_PROFILES)), BuildConfig.NX_PROFILES);   // PEANUTS: a remote APK's build kit index: a fix release's rows of this APK's games, and data-only games it adds
        return all;
    }

    /** The games this APK runs, as the JVM tests need them: those of a table of their own (NupJvmTest), the APK's own when the test is over */
    static synchronized void setAll(List<Profile> ps) {
        all = ps;
    }

    // PEANUTS begin: which of the merged table's games the APK's own table lacks (a build kit added it: Kits.overlay). The APK's table is read here on purpose,
    // as the one list of what this APK itself carries; everything else reads the merged table (all)
    static List<Profile> kitAdded(List<Profile> merged, String apkTable) {
        java.util.Set<String> own = new java.util.HashSet<>();
        for (Profile p : parse(apkTable)) own.add(p.titleId);
        for (Profile p : merged) p.kitAdded = !own.contains(p.titleId);
        return merged;
    }

    /** Whether a game a build kit added (not in the APK's table) has op_mode handheld in its profile (ScreenMode: the APK's games keep NX_PEANUTS_HANDHELD) */
    static boolean kitHandheld(String titleId) {
        Profile p = of(titleId);
        return p != null && p.kitAdded && p.handheld;
    }
    // PEANUTS end

    // PEANUTS begin: the build kit index (dev.peanuts.build.Kits.index), called by name so Profile compiles without Peanuts' classes (its JVM tests)
    private static String kitIndex(String table) {
        try {
            String t = (String) Class.forName("dev.peanuts.build.Kits").getMethod("index", String.class).invoke(null, table);
            parse(t);   // a fetched row this parser cannot take: the APK's own table, so a damaged index never stops the app's start
            return t;
        } catch (ReflectiveOperationException | RuntimeException | LinkageError e) {
            try {   // without the games unsigned kits add: a row of one never costs the signed index's rows
                String t = (String) Class.forName("dev.peanuts.build.Kits").getMethod("index", String.class, boolean.class).invoke(null, table, false);
                parse(t);
                return t;
            } catch (ReflectiveOperationException | RuntimeException | LinkageError e2) { return table; }
        }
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
        String notAdded = kitNotAdded(titleId);   // PEANUTS: a game the build kit index names and does not add (a profile with code): say why
        if (notAdded != null) return "This app version does not include " + (name == null || name.isEmpty() || name.equals(titleId) ? "this game, " + titleId : name) + ": " + notAdded + ".";
        return notIncluded(titleId, name);
    }

    // PEANUTS: dev.peanuts.build.Kits.notAdded by name, as kitIndex
    private static String kitNotAdded(String titleId) {
        try { return (String) Class.forName("dev.peanuts.build.Kits").getMethod("notAdded", String.class).invoke(null, titleId); }
        catch (ReflectiveOperationException | RuntimeException | LinkageError e) { return null; }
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
