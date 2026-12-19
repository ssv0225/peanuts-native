package dev.nxnative.android;

import android.os.Handler;
import android.os.Looper;
import android.view.KeyEvent;
import android.view.View;
import android.widget.FrameLayout;

import java.nio.charset.StandardCharsets;

/**
 * The controller applet's join screen (nn::hid::ShowControllerSupport; the host's nxhost_ctrl_callback, through nxlaunch.c), drawn as the Players window
 * (dev.peanuts.controllers.JoinScreen): one card per player the game asks for, filled as controllers press L and R together; A on a joined controller ends it
 * once enough have joined, B cancels, as on the console. The host takes the pad keys while it shows (input_android.c), so this is an overlay that never takes the
 * keys' focus: the cards follow the host's state (Native.ctrlState), read every 100 ms. Its own buttons are for touch: Cancel, Continue, and, on a device without
 * controls of its own, Play with touch (the on-screen controls as player 1, kept shown beside the controllers after it: GameActivity.touchPlays). Back cancels it,
 * and so does the game's screen closing for good. The game waits until it ends. A game in handheld mode that asks again right after two or more joined gets the
 * one-tap switch to Docked (JoinScreen.again).
 */
final class CtrlScreen {
    private CtrlScreen() {}

    private static final Handler UI = new Handler(Looper.getMainLooper());
    private static GameActivity screen;   // UI thread
    private static View view;             // the overlay shown, or null
    private static volatile boolean open;

    /** From nxlaunch.c (a thread of its own), when the host's join screen opens (true) and ends (false); returns at once */
    @SuppressWarnings("unused")
    static void changed(boolean on) {
        open = on;
        String end = on ? null : state();   // how it ended, read now: a game that asks again opens the next one before the UI thread runs
        UI.post(() -> { if (end != null) ended(end); sync(); });
    }

    /** A window ended: with OK, the on-screen controls stay shown beside the controllers while they are player 1 */
    private static void ended(String state) {
        int[] end = dev.peanuts.controllers.JoinState.ended(state);   // OK with how many, the on-screen controls on player 1
        if (end != null && end[0] == 1 && screen != null) screen.touchPlays(end[2] == 1);
    }

    static void screen(GameActivity a) { screen = a; open = state().startsWith("open"); sync(); }

    static void gone(GameActivity a) {
        if (screen != a) return;
        hide(); screen = null;
        if (open && a.isFinishing()) { Native.note("[RED] controller applet: the game's screen closed while it was up: the game gets a cancel"); Native.ctrlButton(0); }
    }

    /**
     * A controller key while the screen shows, before the host gets it (GameActivity): true when it is taken here. A held key's repeats are dropped, so only a new
     * press counts (the A held from the menu that opened the screen does not end it); A on a controller without L and R joins it, as L + R together would
     */
    static boolean key(KeyEvent e) {
        if (!open || e.getDevice() == null) return false;
        if (e.getRepeatCount() > 0) return true;
        if (e.getKeyCode() != KeyEvent.KEYCODE_BUTTON_A || e.getAction() != KeyEvent.ACTION_DOWN || last == null || joined(e.getDeviceId())) return false;
        boolean[] lr = e.getDevice().hasKeys(KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_R1);
        if (lr[0] && lr[1]) return false;
        int id = e.getDeviceId();
        Native.key(id, KeyEvent.KEYCODE_BUTTON_L1, true); Native.key(id, KeyEvent.KEYCODE_BUTTON_R1, true);
        Native.key(id, KeyEvent.KEYCODE_BUTTON_L1, false); Native.key(id, KeyEvent.KEYCODE_BUTTON_R1, false);
        Native.note("controller applet: device " + id + " has no L and R: its A joins it");
        return true;
    }

    private static boolean joined(int device) {
        dev.peanuts.controllers.JoinState s = last;
        if (s != null) for (dev.peanuts.controllers.JoinState.Slot x : s.slots) if (x.device == device) return true;
        return false;
    }

    /** Back: cancels the screen while it shows; false when it does not */
    static boolean back() { if (!open) return false; Native.ctrlButton(0); return true; }

    /** Whether the join screen is up: the host takes the pad keys then, so the offline page must not (GameActivity.dispatchKeyEvent). */
    static boolean showing() { return open; }

    private static String state() { byte[] b = Native.ctrlState(); return b == null ? "closed" : new String(b, StandardCharsets.UTF_8); }

    private static void sync() {   // UI thread
        if (!open || screen == null || screen.isFinishing() || screen.isDestroyed()) { hide(); return; }
        if (view == null) show(screen);
    }

    private static void hide() {
        if (view == null) return;
        UI.removeCallbacks(TICK);
        if (view.getParent() instanceof FrameLayout) ((FrameLayout) view.getParent()).removeView(view);
        view = null;
        join = null;
        last = null;
    }

    private static dev.peanuts.controllers.JoinScreen join;
    private static dev.peanuts.controllers.JoinState last;   // the state the window shows
    private static boolean againShown;   // the window shows Switch to Docked already

    private static void show(GameActivity a) {
        join = new dev.peanuts.controllers.JoinScreen(a, a.game().name, new dev.peanuts.controllers.JoinScreen.Actions() {
            @Override public void cancel() { Native.ctrlButton(0); }
            @Override public void ok() { Native.ctrlButton(1); }
            @Override public void touch() { Native.ctrlButton(2); }
        });
        FrameLayout root = a.rootView();
        int at = root.indexOfChild(a.panelView());   // under the in-game panel, so Stop stays reachable
        root.addView(join, at < 0 ? root.getChildCount() : at, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        view = join;
        againShown = false;
        TICK.run();
    }

    /** Asked again right after two or more joined, in handheld mode (the host's flag): the game takes one player only there, as Mario Kart 8 Deluxe does while player 1 stays on the Handheld npad (GitHub issue #533).
     *  Docked in one tap, for a game whose console mode the player may choose */
    private static void again(GameActivity a, dev.peanuts.controllers.JoinState s) {
        String id = a.game().titleId;
        if (againShown || !s.again || ScreenMode.fixed(id) != null) return;
        againShown = true;
        Native.note("controller applet: asked again right after two or more players joined in handheld mode: the window offers Docked");
        join.again(() -> {
            ScreenMode.set(a, id, 0);
            if (!Native.graphicsModeSet(-1, 1)) Native.note("Console mode: this host cannot change it while the game runs; it applies at the next start");
            else Native.note("Console mode: Docked from the Players window");
        });
    }

    private static final Runnable TICK = new Runnable() {
        @Override public void run() {
            if (view == null) return;
            String raw = state();
            dev.peanuts.controllers.JoinState s = dev.peanuts.controllers.JoinState.parse(raw);
            if (s != null && join != null) {   // closed: the host's close follows
                last = s;
                join.update(s, raw, screen != null && screen.touchOffered());
                if (screen != null) again(screen, s);
            }
            UI.postDelayed(this, 100);
        }
    };
}
