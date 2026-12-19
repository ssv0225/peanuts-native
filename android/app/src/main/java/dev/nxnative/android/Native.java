package dev.nxnative.android;

import android.view.Surface;

/**
 * libnxlaunch.so (src/main/cpp/nxlaunch.c), which forwards to the C interface of libnxhost.so (dm/host/android/input_android.h, dm/gfx/vk_android/vk_android.h).
 * Loaded only in the game and selftest processes, and only one game's pair per process: {@link #load} before any other call (each game has its own host,
 * libnxhost_&lt;title ID&gt;.so, with its profile compiled in, and its own shim libnxlaunch_&lt;title ID&gt;.so; the JNI names are the same in each).
 * Each call does nothing (false, -1) in a host without that entry point.
 */
final class Native {
    private static String loaded;

    private Native() {}

    /** Loads the host of a game this APK runs (Profile). Throws IllegalStateException with a sentence for the user when it has none, or another game's is loaded */
    static synchronized void load(String titleId) {
        if (titleId.equals(loaded)) return;
        if (loaded != null) throw new IllegalStateException("this process runs the host of " + loaded + ", not " + titleId);
        String why = Profile.missing(titleId, null);
        if (why != null) throw new IllegalStateException(why);
        try {
            // PEANUTS: -PnxGenericHost=true builds one libnxhost.so/libnxlaunch.so for every title instead of a pair per title;
            // the title's own data comes from its profile.bin at start (DM_PROFILE_PATH, dm/host/main.c host_preload), not from which library got loaded.
            if (BuildConfig.NX_GENERIC_HOST) { System.loadLibrary("nxhost"); System.loadLibrary("nxlaunch"); }
            else { System.loadLibrary("nxhost_" + titleId); System.loadLibrary("nxlaunch_" + titleId); }
        } catch (UnsatisfiedLinkError e) {
            throw new IllegalStateException("The host of " + titleId + " cannot be loaded: " + e.getMessage());
        }
        loaded = titleId;
    }

    /** Starts nxhost_main(args) on a thread with an 8 MB stack after setting env (KEY=VALUE) and sending stdout / stderr to logPath. 0 = started. */
    static native int start(String[] args, String[] env, String logPath, String cwd);

    /** A launcher line in the host's log. */
    static native void note(String line);

    /** PEANUTS: a Nextendo game token renewed during the run, for the host's next sign-in (dm/peanuts/net/pn_account.c); nothing in a host without online play. */
    static native void nextendoToken(String token);

    /** The game screen's surface for the host (nxhost_set_window), null when it goes. */
    static native void setSurface(Surface surface);

    /** Whether this host takes input events (nxhost_input_*). */
    static native boolean hasInput();

    /** A gamepad connected (player 0..7, -1 when every player is taken) or gone. */
    static native int deviceAdded(int device, String name, boolean labelled);

    static native void deviceRemoved(int device);

    /** One controller's own setup (the Controllers page): its button map (as DM_PAD_MAP, "" for the default), each stick's dead zone (< 0: the default) and range (<= 0: 1); at once */
    static native void deviceSetup(int device, String map, float deadzoneLeft, float deadzoneRight, float rangeLeft, float rangeRight);

    /** A gamepad / D-pad key; true when it is a pad button (the event is consumed). */
    static native boolean key(int device, int keyCode, boolean down);

    /** One joystick MotionEvent: the axes the device has (MotionEvent.AXIS_*) and their values. True when any is used. */
    static native boolean axes(int device, int[] axes, float[] values);

    /** One pointer: MotionEvent.getActionMasked(), the pointer ID, the position divided by the view's width and height. */
    static native void touch(int action, int pointer, float x, float y);

    /** The same with the contact's size: MotionEvent.getTouchMajor divided by the view's height (0: none reported). An older host takes the touch without it. */
    static native void touch2(int action, int pointer, float x, float y, float size);

    /** How the on-screen buttons and D-pad feel: two at once and D-pad diagonals in % (0-100), D-pad slide, the method (0 finger point, 1 contact area, 2 both),
     *  the contact size in % (50-300). An older host keeps its own feel. */
    static native void touchTune(int pair, int diagonal, boolean dpadSlide, int method, int contact);

    /** The view's size in pixels and the game picture's rectangle in it, normalized. */
    static native void touchLayout(float viewW, float viewH, float picX, float picY, float picW, float picH);

    static native void touchControlsEnable(boolean on);

    /** The on-screen controls' layout, six floats per control: kind (0 button, 1 stick, 2 D-pad), buttons (DM_BTN_* bits), stick (0 left, 1 right), x, y (normalized
     *  to the view), r (in units of the view's height). The number the host kept; -1 when this host has no such entry point (no controls are drawn). */
    static native int touchControlsSet(float[] controls);

    /** What each control holds now (DM_BTN_* bits) and the sticks (lx, ly, rx, ry; -1..1, y up). */
    static native void touchControlsState(long[] pressed, float[] stick);

    /** One sample of a gamepad's own accelerometer (m/s², Android's specific force) and gyroscope (rad/s), PadMotion: the player's six-axis sensor. False: the host takes none (DM_MOTION=0 / DM_PAD_MOTION=0, or no such entry point). */
    static native boolean padMotion(int device, float ax, float ay, float az, float gx, float gy, float gz);

    static native boolean motionStart();

    static native void motionStop();

    /** The in-game panel's Motion sensitivity, live (a factor: 1 = the real turn). */
    static native void motionSens(float factor);

    /** Display.getRotation(). */
    static native void motionRotation(int rotation);

    /** 0 onPause, 1 onStop, 2 onStart, 3 onResume, 4 pause (the game suspended while its screen shows), 5 continue (input_android.h). */
    static native void lifecycle(int event);

    /** Whether the host is paused (4 until 5; nxhost_paused): 1 or 0, -1 when this host has no such entry point. */
    static native int paused();

    static native void audioInterrupt(boolean on);

    static native void audioRouteChanged();

    /** The overlay's frame rate (nxhost_fps): out[0] game frames a second, out[1] images presented a second, out[2] the game's frame time in ms, out[3] frame generation
     *  (0 off, 1 generating, 2 on and not generating, -1 unavailable), out[4] images per game frame, out[5] GPU ms a game frame (-1: none). False when stale (no present for 2.5 s) or not in this host. */
    static native boolean fps(float[] out);

    /** The overlay's block for the present to draw into the game's images (nxhost_overlay_set): slot 0 top left (the build tag), 1 top right (the frame rate and the other items);
     *  px a direct buffer with an ARGB_8888 bitmap's pixels (stride bytes a row), null to empty the slot. False: the present does not draw it, the launcher's views show it */
    static native boolean overlaySet(int slot, java.nio.ByteBuffer px, int w, int h, int stride);

    /** 1 = the present has drawn the overlay (the launcher's views hide), 0 = not yet, -1 = the present does not draw it (DM_VK_OVERLAY=0, a failure, or not in this host) */
    static native int overlayState();

    /** PEANUTS: active display's required buffer-queue lead in nanoseconds; zero means unavailable. */
    static native void presentationDeadlineSet(long deadlineNanos);

    /** Frame generation's settings for the next frames (nxhost_framegen_set): on, images per game frame 2..4, target rate (0 = fixed), flow scale % (0 = auto). */
    static native void frameGenSet(boolean on, int multiplier, int targetRate, int flowPct);

    /** "<state> <reason>": state 0 off, 1 generating, 2 on and not generating, -1 unavailable, -2 not in this host. */
    static native String frameGenStatus();
    /** PEANUTS: requested running FG state, including warm-up: 0 off, 1 enabled, -1 unavailable interface. */
    static native int frameGenEnabled();

    /** Where the letterboxed picture sits in the window's free space (nxhost_picture_place), never scaled: 0 = left / top, 0.5 = centred, 1 = right / bottom. */
    static native void picturePlace(float x, float y);

    /** The frame rate cap while the game runs: 0 = the game's own, else 15, 20, 30 or 60, the launcher's choices (Prefs.FPS_CAPS; nxhost_fps_cap_set) */
    static native void fpsCapSet(int fps);

    /** "<cap> <rates> <game fps>[ <limit held>]": the cap in effect, a bit per cap this game can hold (the host's bits: 15, 20, 30, 40, 45, 60), the game's frame rate now, and the rate
     *  the frame limit holds (0 = none; a game that steps in whole vsyncs holds 60, 30 or 20: 45 and 40 run at 30); "-1 0 0" without a cap in the host. rates 0: the game picks its own frame rate */
    static native String fpsCapStatus();

    /** The readiness check's Vulkan facts ("key=value" lines, nxhost_vk_readiness) on the driver env names (DM_VK_DRIVER / DM_VK_HOOKDIR; the other keys are not set);
     *  null when this host has no such entry point. Before start: the driver is opened once per process, and the host's replay gets the same one */
    static native String readiness(String[] env);

    /** Sends stdout / stderr to logPath (and logcat), without starting the host: for the selftest. 0 = done. */
    static native int openLog(String logPath);

    /** Whether this host has nxhost_vk_selftest. */
    static native boolean hasSelftest();

    /** nxhost_vk_selftest(window, frames): blocks for about frames / 60 s. 0 = passed, -1 = not in this host. */
    static native int selftest(Surface surface, int frames);
    /** PEANUTS: the environment the selftest's Vulkan device is made under (KEY=VALUE: the picked GPU driver), set and logged before {@link #selftest} */
    static native void selftestEnv(String[] env);

    /** The player a gamepad drives (0..7), -1 when it has none (yet). */
    static native int devicePlayer(int device);

    /** The gamepad becomes player 1 (PadOrder); player 1's device moves to its old player. 0, or -1 (every player taken, or not in this host). */
    static native int deviceFirst(int device, String name);

    /** The controller applet's join screen (CtrlScreen): its state as UTF-8 text (nxhost_ctrl_state: "closed", or "open" and a line per player). */
    static native byte[] ctrlState();

    /** The join screen's own buttons: 0 cancel (Back), 1 OK, 2 the on-screen controls join as player 1 (nxhost_ctrl_button). */
    static native void ctrlButton(int what);

    /** A content message from the offline HTML page (nx.sendMessage; WebPause → nxhost_web_message), UTF-8. */
    static native void webMessage(byte[] msg);

    /** The offline HTML page ended: its exit reason (0 end, 1 back, 3 callback URL, 4 window.close) and its last URL (null = none). */
    static native void webEnded(int reason, byte[] url);

    /** The offline HTML page could not be shown; the host's stand-in answers (nxhost_web_failed). */
    static native void webFailed(byte[] why);

    /** Rumble (Rumble.java): the listener's onRumble(player, intensity, sharpness) gets every change of a player's vibration; set once, before start. False without rumble in this host. */
    static native boolean setRumbleListener(Object listener);

    /** Whether a player has a vibrator: the host sends that player's vibration only while it has one. */
    static native void rumbleRoute(int player, boolean on);

    /** Places the replay thread on the phone's fastest cores and the encoder and the game's threads off the small ones (nxlaunch.c); the number placed by this call, -1 when the phone reports no clocks */
    static native int pinThreads(boolean separateMain);   // PEANUTS
    /** The placement of pinThreads undone: those threads get every core again (nxlaunch.c) */   // PEANUTS: thread placement undone in top-app (0.1.8)
    static native int unpinThreads();
    /** The frame limit while the game runs (games whose speed follows the measured rate: Prefs.paced); 0 = none */
    static native void fpsLimitSet(int fps);
    /** Full game speed at low frame rates while the game runs (games whose profile has fps_decouple sead: Prefs.paced; hle_fpslock.c nxhost_fps_decouple_set) */
    static native void decoupleSet(boolean on);
    /** Hold 60 fps while the game runs (games whose profile has fps_steps: Prefs.steps; hle_fpslock.c nxhost_fps_hold60_set) */
    static native void hold60Set(boolean on);
    /** A cheat on or off while the game runs, by its key (Cheats.Entry.key: the name, "Name #2" for a duplicate's second entry), for a game started with its Cheats switch on
     *  (hle_cheats.c nxhost_cheat_set, which also rewrites the folder's &lt;build&gt;.enabled): 1 now in that state, 0 no plain cheat, -1 no such key, -2 not in this host */
    static native int cheatSet(String key, boolean on);
    // PEANUTS begin: every cheat's state and a reload of the cheat file while the game runs (dm/peanuts/peanuts_cheats.inc nxhost_cheat_status / nxhost_cheats_reload)
    /** Every entry of the loaded cheat file, for a panel to poll: a line each, file order, "key\tstate\tflags\treason". key: as cheatSet takes it. state: on, off,
     *  refused, unsupported, master, label. flags, a comma list (unknown ones ignored): code (wrote main's code this run), hold (waits on a button), wait (a code write
     *  waits for the game's threads). reason: "" or "token:detail", tokens rewritten, nolist, region, unsupported, other, access, wait. null: no cheats loaded, or not in this host */
    static String cheatStatus() { byte[] b = cheatStatusUtf8(); return b == null || b.length == 0 ? null : new String(b, java.nio.charset.StandardCharsets.UTF_8); }
    private static native byte[] cheatStatusUtf8();
    /** Reads &lt;build&gt;.txt and &lt;build&gt;.enabled again: a cheat already loaded keeps its on / off by key, a new key takes &lt;build&gt;.enabled's, one that is gone puts its code
     *  back. The entries now loaded, -1 the file could not be read (the old list stays), -2 not in this host */
    static native int cheatsReload();
    // PEANUTS end
    /** Game resolution while the game runs, for a game with graphics_scale rows (Profile.resolutionLive): the graphics scale (0-2, -1 following the operation mode) and the operation mode
     *  (0 handheld, 1 console, -1 the profile's own); the host posts the console's change notifications and the game queries them again (hle_oe.c nxhost_graphics_mode_set). False when this host has no such call */
    static native boolean graphicsModeSet(int scale, int opmode);
    /** Donkey Kong Bananza's dynamic resolution range while it runs, % of the window (probe.c nxhost_drs_set); 100, 100 = off (the native size) */
    static native void drsSet(int minPct, int maxPct);
    /** Whether the running game has dispatched a neural upscaler network that the Upscaler can replace (vka_draw.c nxhost_ndsr_status): 1 yes, 0 not yet, -1 this host cannot say */
    static native int ndsrStatus();
    /** The skipped-work warning (vka_exec.c nxhost_skip_status): "<percent> <causes>" once the replay skipped a large share of the game's draws for causes of the GPU driver, "" before or when it is off; SkipNotice reads it */
    static native String skipStatus();
    static native long prewarmProgress();   // PEANUTS: startup shader progress
    static native void prewarmSkip();       // PEANUTS: Play anyway: the preparing step stops where it is
    /** PEANUTS: the "Preparing graphics" notice (vka_exec.c nxhost_warm_status; dev.peanuts.ui.WarmNotice): pipelines still being made while draws are skipped for them, 0 = none, -1 = this host cannot say */
    static native int warmStatus();
}
