package dev.nxnative.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.Intent;
import android.content.res.Configuration;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * The launcher. Two pages in one activity (so every picker's result comes back here): Home, the short path to playing (pick your dump, prepare it, Play), and Settings
 * (the defaults of every game, GPU driver, folders, the Readiness check, the self-test, logs, the build), opened with the gear in Home's header; Back returns to Home.
 * <p>
 * Home: the All files access card while it is missing, a game being prepared (Ondevice: shown while there is a job), then the games, each a square tile (TileGrid) with its letter or icon, name,
 * state chip and warning badge, no button: a tap opens the game's page (GameSettings: its settings, saves, folders, Prepare again, removal; Play in its header);
 * a state that needs an action (Prepare, Pick it again) is done by tapping its chip. A controller works as in the in-game panel (PadFocus). With no game, a single card says what to do and has Add game. "Add game" takes a dump folder or .nup of any game this APK has a profile for
 * (Profile: one host per game), or a folder that holds several (all added, one summary: addAll): the best pack PackFind finds (the picked pack folder, the app's,
 * beside the game, &lt;id&gt;-work/&lt;any&gt; up to three folders above it) is used when it fits or only needs the automatic shader update, else the app offers to
 * prepare one on the phone (or a card with Prepare, from a folder of games). A game without a profile in this APK is refused with a sentence (Profile.missing),
 * never started.
 * <p>
 * Each page sits in one ScrollView over the drifting bananas, so it scrolls on any screen (the folded phone's outer display, landscape, a split window), at a
 * readable width, centered on a wide window. The activity handles rotation itself (configChanges), so a size change builds the page again (onConfigurationChanged).
 */
public final class MainActivity extends Activity {
    private static final int PICK_GAME = 1, PICK_PACK = 2, PICK_DLL = 3, PICK_DRIVER = 4, PICK_NUP = 5, PICK_NUP_HERE = 6;

    private final List<Game> games = new ArrayList<>();
    private LinearLayout gameBox;   // the game cards (refresh)
    private BananaBackgroundView bananas;   // the drifting bananas behind the screen
    private TextView poppedText;   // Settings › About: "Bananas Popped: n" (null when Settings is not shown)
    private Ui.Setting overlayRow, resRow, capRow, upsRow, sharpRow, drsRow, lsfgRow, gpuRow, updateRow, timeRow;
    private boolean resumed, settingsPage;
    private boolean advancedOpen;   // the Advanced page (AdvancedPage) is open over Settings or a game's page
    private String advancedTitleId, advancedName;   // its game (null: Settings' page for every game)
    private Game settingsGame;   // the game whose settings page shows (GameSettings), else null
    private boolean merged;   // the list's duplicates were merged (Game.collapse) since this activity started
    private File pendingGame;   // a game folder (or .nup) waiting for its pack folder
    private String pendingId;
    private File pendingPackPick;   // the pack folder the user just picked (remembered in Prefs once it is accepted)

    @Override protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        Prefs.dropXboxSwap(this);   // PEANUTS: Xbox button label swap removed
        if (saved != null) settingsPage = saved.getBoolean("settings");
        if (saved != null && saved.getString("game_settings") != null)   // a fold or unfold makes the activity again: the game's settings page stays open
            for (Game g : Game.load(this)) if (g.gameDir.equals(saved.getString("game_settings"))) { settingsGame = g; break; }
        FrameLayout frame = new FrameLayout(this);
        bananas = new BananaBackgroundView(this);
        frame.addView(bananas, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        bananas.setOnPop(() -> {   // a popped banana: counted, a light tick, and Settings' counter if it shows
            long n = Prefs.addBananaPopped(this);
            bananas.performHapticFeedback(android.view.HapticFeedbackConstants.CLOCK_TICK);
            if (poppedText != null) poppedText.setText(poppedLine(n));
        });
        dev.peanuts.ui.BottomScreen.onPop(this, () -> { long n = Prefs.addBananaPopped(this); if (poppedText != null) poppedText.setText(poppedLine(n)); });   // PEANUTS: a peanut popped on the bottom screen counts as these do (dev.peanuts.ui.BottomPanel; its own tick)
        setContentView(frame);
        PadFocus.watch(getWindow());   // a controller: the focus frame (PadFocus)
        build();
        if (!onHome()) dev.peanuts.ui.PagePlace.restore(saved, pageScroll());   // PEANUTS: made again (a fold, dark mode, Android ended the process): the page where it was (dev.peanuts.ui.PagePlace)
        if (saved == null) { setIntent(gated(getIntent())); fromIntent(getIntent()); if (!dev.peanuts.GameReturn.back(this, getIntent())) dev.peanuts.users.WhoPlaysActivity.appOpened(this, getIntent()); /* PEANUTS: Home made anew by the app's icon while a game runs (GameReturn); else, opened by the icon, "Who's playing?" first with two users or more (dev.peanuts.users) */ }   // start() reads no_pause from getIntent() too
        GpuGl.probe(this, () -> { if (!isFinishing() && settingsGame != null) gameSettingsAgain(); });   // the GPU's name and, before any readiness check, the system driver's facts for the recommendations
        Updater.onStart(this);   // the release app: a newer release on GitHub opens the update popup (once per process start: not on a resume or a rotation)
        dev.peanuts.ctl.Ctl.attach(this);   // PEANUTS: control commands that waited for this screen run now (they come from dev.peanuts.ctl's own queue, never from this intent)
    }

    @Override protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putBoolean("settings", settingsPage);
        if (settingsGame != null) out.putString("game_settings", settingsGame.gameDir);
        if (!onHome()) dev.peanuts.ui.PagePlace.save(out, pageScroll(), advancedOpen);   // PEANUTS: the page's scroll position and focused row (dev.peanuts.ui.PagePlace)
    }

    /** Rotation, a window resize: the same page again */
    @Override public void onConfigurationChanged(Configuration c) {
        super.onConfigurationChanged(c);
        int y = settingsGame != null ? scrollY() : 0;
        dev.peanuts.ui.PagePlace place = onHome() ? null : dev.peanuts.ui.PagePlace.of(pageScroll());   // PEANUTS: Settings and Advanced keep their place too, and every page its focused row (dev.peanuts.ui.PagePlace)
        build();
        if (settingsGame != null) scrollTo(y);
        if (place != null) place.restore(pageScroll());   // PEANUTS
        if (resumed) { onResumeViews(); if (onHome()) Ondevice.resume(this); }
    }

    /** Home shows (not Settings, not a game's settings page) */
    private boolean onHome() { return !settingsPage && settingsGame == null; }

    /** Home ↔ Settings */
    /** The Advanced page in place of the current one (AdvancedPage); Back returns to it */
    void openAdvanced(String titleId, String name) {
        advancedOpen = true;
        advancedTitleId = titleId;
        advancedName = name;
        dev.peanuts.ui.PagePlace.cover(pageScroll());   // PEANUTS: where the page under Advanced is, for Back (dev.peanuts.ui.PagePlace)
        build();
    }

    private void closeAdvanced() {
        advancedOpen = false;
        build();
        dev.peanuts.ui.PagePlace.uncover(pageScroll());   // PEANUTS: the page back where it was when Advanced opened
        if (resumed) onResumeViews();
    }

    private void page(boolean settings) {
        advancedOpen = false;
        if (settingsPage == settings && settingsGame == null) return;
        settingsPage = settings;
        settingsGame = null;
        if (settings) Ondevice.pause(this);   // its card is on Home only: no updates while Settings shows
        build();
        if (resumed) { onResumeViews(); if (!settings) Ondevice.resume(this); }
    }

    /** A game's settings page (a tap on its tile, GameSettings): a full page in place of Home; Back returns to Home */
    void gameSettings(Game g) {
        advancedOpen = false;
        settingsGame = g;
        settingsPage = false;
        Ondevice.pause(this);
        build();
        dev.peanuts.ui.Feel.page(pageRoot(), 0);   // PEANUTS: the page enters (not when it is built again after a choice: gameSettingsAgain)
        if (resumed) onResumeViews();
    }

    /** The game's settings page again, scrolled where it was, while it still shows titleId: a check read off the main thread came back (GameSettings.shaderUpdateCard) */
    void gameSettingsAgainFor(String titleId) {
        if (!isFinishing() && settingsGame != null && settingsGame.titleId.equals(titleId)) gameSettingsAgain();
    }

    /** The game's settings page again after a choice changed its rows, scrolled where it was */
    private void gameSettingsAgain() {
        if (settingsGame == null) return;
        int y = scrollY();
        View f = getCurrentFocus();
        int at = f == null ? -1 : PadFocus.focusables(pageRoot()).indexOf(f);   // a controller's focus stays on the same row after the page is built again
        build();
        scrollTo(y);
        if (at >= 0 && !pageRoot().isInTouchMode()) pageRoot().post(() -> { java.util.ArrayList<View> l = PadFocus.focusables(pageRoot()); if (at < l.size()) l.get(at).requestFocus(); });
    }

    private View pageRoot() { return bananas.getParent() instanceof View ? (View) bananas.getParent() : bananas; }

    /** Controller shortcuts for Home and settings pages. Android handles focus and activation. */
    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        int k = e.getKeyCode();
        // PEANUTS begin: handle Home's Settings shortcut before dispatching to the focused view
        if (k == KeyEvent.KEYCODE_BUTTON_X && !settingsPage && settingsGame == null && !advancedOpen) {
            if (e.getAction() == KeyEvent.ACTION_DOWN && e.getRepeatCount() == 0) page(true);
            return true;
        }
        // PEANUTS end
        if (PadFocus.isBack(k) && (settingsPage || settingsGame != null || advancedOpen)) {
            if (e.getAction() == KeyEvent.ACTION_UP) onBackPressed();
            return true;
        }
        int step = PadFocus.tabStep(k);
        if (step != 0 && settingsGame != null) {
            if (e.getAction() == KeyEvent.ACTION_DOWN && e.getRepeatCount() == 0 && GameSettings.stepTab(settingsGame, step)) gameSettingsTop();
            return true;
        }
        return super.dispatchKeyEvent(e);
    }

    /** The game's page at its top (another tab) */
    void gameSettingsTop() { if (settingsGame != null) dev.peanuts.ui.Feel.tab(pageRoot(), 2, this::build); }   // PEANUTS: was build(); a tab's tap and L1 / R1 click, and what is under the header and the tabs (children 0 and 1, GameSettings.build) enters

    /** The page's ScrollView (Ui.page: the first view above the bananas) */
    private android.widget.ScrollView pageScroll() {
        FrameLayout frame = (FrameLayout) bananas.getParent();
        return frame.getChildCount() > 1 && frame.getChildAt(1) instanceof android.widget.ScrollView ? (android.widget.ScrollView) frame.getChildAt(1) : null;
    }
    private int scrollY() { android.widget.ScrollView s = pageScroll(); return s == null ? 0 : s.getScrollY(); }
    private void scrollTo(int y) { android.widget.ScrollView s = pageScroll(); if (s != null && y > 0) s.post(() -> s.scrollTo(0, y)); }

    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() {
        if (ReleasePage.back(this)) return;   // the release page over Home
        if (dev.peanuts.ui.SettingsPage.onBack(this)) return;   // PEANUTS: a tablet's Settings: from a section's page back to the tiles of the sections (dev.peanuts.ui.SettingsPage)
        if (advancedOpen) closeAdvanced();
        else if (settingsPage || settingsGame != null) page(false);
        else super.onBackPressed();
    }

    /** (Re)builds the current page above the bananas (Ui.page: the same gutter, width and header spacing as every screen; a game's settings page wider on a wide window, for its rail) */
    private void build() {
        FrameLayout frame = (FrameLayout) bananas.getParent();
        while (frame.getChildCount() > 1) frame.removeViewAt(1);
        boolean wide = getResources().getConfiguration().screenWidthDp >= 600;
        LinearLayout content = Ui.page(this, frame, settingsGame != null && !advancedOpen && wide ? 1040 : 900);   // PEANUTS: four covers per row on a handheld (upstream: 640)
        poppedText = null;
        if (settingsGame != null) for (Game x : Game.load(this)) if (x.gameDir.equals(settingsGame.gameDir)) { settingsGame = x; break; }   // its folders as they are now (Folders, Import pack)
        if (advancedOpen) { gameBox = null; overlayRow = null; AdvancedPage.build(this, content, advancedTitleId, advancedName, this::closeAdvanced); }
        else if (settingsGame != null) { gameBox = null; overlayRow = null; GameSettings.build(this, content, settingsGame, this::gameSettingsAgain, () -> page(false)); }
        else if (settingsPage) buildSettings(content);
        else if (dev.peanuts.ui.BuildsPage.lay(this, content)) { gameBox = null; overlayRow = null; }   // PEANUTS: the Builds page in Home's place while it is open (dev.peanuts.ui.BuildsPage)
        else buildHome(content);
        bananaTaps(frame);
        if (settingsGame != null || settingsPage || advancedOpen) frame.post(() -> {   // a controller (not touch mode): the focus starts on the page's selected tab, else its first row (Home: refresh puts it on the first tile)
            if (frame.isInTouchMode() || getCurrentFocus() != null && frame.hasFocus()) return;
            View v = PadFocus.first(PadFocus.focusables(frame));
            if (v != null) v.requestFocus();
        });
        dev.peanuts.ctl.Ctl.screen();   // PEANUTS: the control interface's status file names the page that shows
    }

    /**
     * A tap on the page where nothing is (no button, no card, no text row with a background) pops the banana behind it (BananaBackgroundView.popAt). The page's
     * ScrollView gets only the touches no child took, and this never takes one: scrolling goes on, and a drag is not a tap.
     */
    private void bananaTaps(FrameLayout frame) {
        android.widget.ScrollView scroll = pageScroll();
        if (scroll == null) return;
        final float slop = android.view.ViewConfiguration.get(this).getScaledTouchSlop();
        final float[] down = new float[3];   // x, y, whether a tap may still follow (1)
        scroll.setOnTouchListener((v, e) -> {
            switch (e.getActionMasked()) {
                case android.view.MotionEvent.ACTION_DOWN:
                    down[0] = e.getX(); down[1] = e.getY(); down[2] = emptyAt(scroll, e.getX(), e.getY()) ? 1 : 0;
                    break;
                case android.view.MotionEvent.ACTION_MOVE:
                    if (Math.abs(e.getX() - down[0]) > slop || Math.abs(e.getY() - down[1]) > slop) down[2] = 0;
                    break;
                case android.view.MotionEvent.ACTION_UP:
                    if (down[2] == 1 && e.getEventTime() - e.getDownTime() < android.view.ViewConfiguration.getLongPressTimeout()) bananas.popAt(e.getX(), e.getY());
                    down[2] = 0;
                    break;
                default:
                    down[2] = 0;
            }
            return false;
        });
    }

    /** No view with a background (a card, a row, a button) is at this point of the scroll view: the bananas show there */
    private static boolean emptyAt(ViewGroup root, float x, float y) {
        for (int i = root.getChildCount() - 1; i >= 0; i--) {
            View c = root.getChildAt(i);
            float cx = x + root.getScrollX() - c.getLeft(), cy = y + root.getScrollY() - c.getTop();
            if (cx < 0 || cy < 0 || cx >= c.getWidth() || cy >= c.getHeight() || c.getVisibility() != View.VISIBLE) continue;
            if (c.getBackground() != null) return false;
            if (c instanceof ViewGroup && !emptyAt((ViewGroup) c, cx, cy)) return false;
        }
        return true;
    }

    /** PEANUTS: the count Peanuts' About shows (dev.peanuts.ui.Cracked, made from these taps), in its words: upstream's line said "Bananas Popped" (n: the taps, now in it) */
    private String poppedLine(long n) { return "Peanuts cracked: " + java.text.NumberFormat.getIntegerInstance().format(dev.peanuts.ui.Cracked.total(this)); }

    /** The player wiki (its pages are written and kept up to date on the project's site, so the app links to it and keeps no copy) */
    static final String WIKI_URL = "https://github.com/igawa6/peanuts-native/blob/main/peanuts/docs/FAQ.md";   // PEANUTS: this fork's questions and answers (upstream: Banana Native's player wiki, which describes that app's screens and games)

    // PEANUTS begin: Home header actions share their icon and caption style
    private View headerButtons() {
        LinearLayout row = Ui.row(this);
        row.setGravity(android.view.Gravity.TOP);
        row.addView(dev.peanuts.ui.Library.headerAction(this, R.drawable.ic_wiki, "FAQ",
                "Questions and answers", null, v -> openLink(WIKI_URL)));
        View settings = dev.peanuts.ui.Library.headerAction(this, R.drawable.ic_settings, "Settings",
                "Settings (X)", dev.peanuts.ui.BottomScreen.settingsGlyph(this, 14), v -> page(true));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMarginStart(Ui.dp(this, 10));
        row.addView(settings, lp);
        LinearLayout.LayoutParams mp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        mp.setMarginStart(Ui.dp(this, 10));
        row.addView(dev.peanuts.users.ProfileButton.make(this, () -> page(true)), mp);   // the user playing now, with two users or more: Profile and switching (dev.peanuts.users)
        return row;
    }
    // PEANUTS end

    private void buildHome(LinearLayout content) {
        overlayRow = null;
        // PEANUTS begin: "Screens off" left of upstream's header buttons (the wiki, Settings), shown only while a build runs (dev.peanuts.ui.Library.screensOffButton);
        // before them the library's Find, Sort, View and Build all (dev.peanuts.ui.Library.headerTools; on a phone held upright they are the dock's)
        LinearLayout trailing = new LinearLayout(this);
        trailing.setOrientation(LinearLayout.HORIZONTAL);
        trailing.setGravity(android.view.Gravity.TOP);   // as headerButtons' own row: the wiki's label hangs below its button
        trailing.addView(dev.peanuts.ui.Library.headerTools(this));
        LinearLayout.LayoutParams sop = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        sop.setMarginEnd(Ui.dp(this, 12));
        trailing.addView(dev.peanuts.ui.Library.screensOffButton(this), sop);
        trailing.addView(headerButtons());
        // PEANUTS end
        content.addView(dev.peanuts.ui.Library.homeHeader(Ui.header(this, Ui.badge(this, 44), "Peanuts Native", Prefs.buildId(), trailing)));   // the build identifier under the title (Prefs.buildId, the part of the overlay's build tag after the app's name), so a screenshot of Home names its build; Settings › About has the full tag   // PEANUTS: rebrand; homeHeader: the build line is no focus stop
        dev.peanuts.ui.BottomScreen.home(this, () -> page(true));   // PEANUTS: bottom screen (dev.peanuts.ui.BottomScreen)
        Ondevice.attach(this, content, content.getChildCount());   // a game being prepared and its progress (hidden when there is none)
        fixGap(content, Ui.GAP);
        gameBox = new LinearLayout(this);
        gameBox.setOrientation(LinearLayout.VERTICAL);
        Ui.add(content, gameBox, 16);
        refresh();
    }

    /** The Ondevice card is added without a margin: give it the cards' gap */
    private void fixGap(LinearLayout col, int gapDp) {
        for (int k = 1; k < col.getChildCount(); k++) {
            View v = col.getChildAt(k);
            ViewGroup.LayoutParams p = v.getLayoutParams();
            if (p instanceof LinearLayout.LayoutParams && ((LinearLayout.LayoutParams) p).topMargin == 0) ((LinearLayout.LayoutParams) p).topMargin = dp(gapDp);
        }
    }

    // ---- Settings page ----

    private void buildSettings(LinearLayout content) {
        gameBox = null;
        content.addView(Ui.header(this, Ui.back(this, v -> page(false)), "Settings", null));

        dev.peanuts.ui.LibrarySettings.add(this, content);   // PEANUTS: Settings › Library (folders, keys, fonts, rescan, the companions catalog)
        // Updates first, so the version and the check are easy to find (Updater: the release app also checks at every fresh start)
        Ui.add(content, Ui.section(this, "Updates"), 16);
        LinearLayout upd = settingsCard(content);
        updateRow = new Ui.Setting(this, "🔄", "Check for updates", v -> Updater.checkNow(this)).chevron(this);
        upd.addView(updateRow.view);
        upd.addView(new Ui.Setting(this, "📖", "Questions and answers", v -> openLink(WIKI_URL)).chevron(this)   // PEANUTS: was "Player wiki" (WIKI_URL)
                .value("Building, playing, updating and what to try when something fails (opens the browser)").view);   // PEANUTS

        Ui.add(content, Ui.section(this, "Display"), Ui.SECTION_GAP);
        LinearLayout play = settingsCard(content);
        Ui.add(content, Ui.section(this, "Controls"), Ui.SECTION_GAP);
        LinearLayout ctl = settingsCard(content);
        Ui.add(content, Ui.section(this, "Performance and picture"), Ui.SECTION_GAP);
        LinearLayout perf = settingsCard(content);
        overlayRow = new Ui.Setting(this, "👀", "Overlay", v -> overlayItems())
                .toggle(this, Prefs.overlay(this), (b, on) -> { Prefs.overlay(this, on); refreshSettings(); });
        play.addView(overlayRow.view);
        Ui.Setting touch = new Ui.Setting(this, "🎮", "On-screen controls", null).chevron(this);
        touch.view.setOnClickListener(v -> new PadFocus.Builder(this).setTitle("On-screen controls")
                .setSingleChoiceItems(TouchControls.MODE_NAMES, TouchControls.mode(this), (d, w) -> { TouchControls.mode(this, w); touch.value(touchLabel(w)); d.dismiss(); })
                .setNegativeButton("Cancel", null).show());
        touch.value(touchLabel(TouchControls.mode(this)));
        ctl.addView(touch.view);
        Ui.Setting rot = new Ui.Setting(this, "🔄", "Screen rotation", null).chevron(this);
        rot.view.setOnClickListener(v -> new PadFocus.Builder(this).setTitle("Screen rotation")
                .setSingleChoiceItems(Prefs.ROTATION_NAMES, Prefs.rotationAuto(this) ? 1 : 0, (d, w) -> { Prefs.rotationAuto(this, w == 1); rot.value(rotationLabel(w == 1)); d.dismiss(); })
                .setNegativeButton("Cancel", null).show());
        rot.value(rotationLabel(Prefs.rotationAuto(this)));
        play.addView(rot.view);
        ctl.addView(new Ui.Setting(this, "🔘", "Show / hide button", null).toggle(this, TouchControls.toggleButton(this), (b, on) -> TouchControls.toggleButton(this, on))
                .value("The small button at the top centre that hides the on-screen controls").view);
        // How a controller opens the in-game panel (PadPanel); the panel opens by touch with a swipe in from the right edge or Back
        Ui.Setting padPanel = new Ui.Setting(this, "🎛️", "Controller: in-game panel", null).chevron(this);
        padPanel.view.setOnClickListener(v -> new PadFocus.Builder(this).setTitle("Open the in-game panel with a controller")
                .setSingleChoiceItems(PadPanel.OPEN_NAMES, Prefs.panelPad(this), (d, w) -> { Prefs.panelPad(this, w); padPanel.value(padPanelLabel(w)); d.dismiss(); })
                .setNegativeButton("Cancel", null).show());
        padPanel.value(padPanelLabel(Prefs.panelPad(this)));
        ctl.addView(padPanel.view);
        resRow = new Ui.Setting(this, "🖼️", "Resolution", v -> gameRes()).chevron(this);
        perf.addView(resRow.view);
        if (!Profile.anyResolution()) resRow.view.setVisibility(View.GONE);   // no game of this APK has a window_fn or graphics_scale lever: the default would do nothing
        capRow = new Ui.Setting(this, "⏱️", "Frame rate cap", v -> fpsCap()).chevron(this);
        perf.addView(capRow.view);
        perf.addView(ScreenMode.defaultRow(this).view);   // PEANUTS: Console mode's default for every game
        perf.addView(ResScale.defaultRow(this).view);   // PEANUTS: Resolution scale's default for every game
        ctl.addView(new Ui.Setting(this, "📳", "Rumble", null).toggle(this, Prefs.rumble(this), (b, on) -> Prefs.rumbleDefault(this, on))
                .value("On the controller, or the phone without one").view);
        perf.addView(new Ui.Setting(this, "🚀", "Use fast cores", null).toggle(this, Prefs.pinThreads(this), (b, on) -> Prefs.pinThreadsDefault(this, on))
                .value("Keeps the busiest threads off the small cores").view);
        // PEANUTS: the Xbox button label swap row is removed (owner 2026-11-26; Prefs.dropXboxSwap)
        Ui.Setting padMap = new Ui.Setting(this, "🕹️", "Button mapping", null).chevron(this);
        padMap.view.setOnClickListener(v -> PadMapUi.forDefault(this, () -> padMap.value(PadMapUi.label(this, null))));
        padMap.value(PadMapUi.label(this, null));
        ctl.addView(padMap.view);
        upsRow = new Ui.Setting(this, "🔍", "Upscaler", v -> pick("Upscaler", GameUpscaler.MODES, GameUpscaler.mode(this), w -> GameUpscaler.modeDefault(this, w))).chevron(this);
        perf.addView(upsRow.view);
        sharpRow = new Ui.Setting(this, "✨", "FSR sharpness", v -> pick("FSR sharpness", GameUpscaler.SHARP_NAMES, GameUpscaler.sharpIndex(GameUpscaler.sharp(this)),
                w -> GameUpscaler.sharpDefault(this, GameUpscaler.SHARPS[w]))).chevron(this);
        perf.addView(sharpRow.view);
        Ui.Setting crt = new Ui.Setting(this, "📼", "CRT filter", null).chevron(this);   // PEANUTS: the default for every game (CrtFilter)
        crt.view.setOnClickListener(v -> new PadFocus.Builder(this).setTitle("CRT filter")
                .setSingleChoiceItems(CrtFilter.MODES, CrtFilter.mode(this), (d, w) -> { CrtFilter.modeDefault(this, w); crt.value(CrtFilter.label(w)); d.dismiss(); })
                .setNegativeButton("Cancel", null).show());
        crt.value(CrtFilter.label(CrtFilter.mode(this)));
        perf.addView(crt.view);
        if (dev.peanuts.CompanionCrt.supported())   // PEANUTS: the CRT filter on the companion's page too (dev.peanuts.CompanionCrt; Android 13 and later)
            perf.addView(new Ui.Setting(this, "🖥️", "CRT filter on the bottom screen", null).toggle(this, CrtFilter.bottom(this), (b, on) -> CrtFilter.bottom(this, on))
                    .value("The same look on a game's companion screen").view);
        drsRow = new Ui.Setting(this, "📐", "Dynamic resolution", v -> DrsSlider.dialog(this, "", Prefs.drs(this), null, true, w -> Prefs.drsDefault(this, w),
                this::refreshSettings)).chevron(this);
        perf.addView(drsRow.view);
        lsfgRow = new Ui.Setting(this, "✨", "Frame generation", v -> frameGen()).chevron(this);
        perf.addView(lsfgRow.view);
        TextView hint = Ui.small(this, "A game's own settings (tap its tile) override these.");
        hint.setPadding(dp(4), 0, dp(4), 0);
        Ui.add(content, hint, 8);

        Ui.add(content, Ui.section(this, "System"), Ui.SECTION_GAP);
        LinearLayout sys = settingsCard(content);
        gpuRow = new Ui.Setting(this, "🎮", "GPU driver", v -> dev.peanuts.ui.DriverActivity.open(this)).chevron(this);   // PEANUTS: the GPU driver page (dev.peanuts.ui.DriverActivity) in place of GpuDriver.dialog
        sys.addView(gpuRow.view);
        timeRow = new Ui.Setting(this, "🕒", "Time of day", v -> TimeOfDay.dialog(this, this::refreshSettings)).chevron(this);   // the clock the next start gives the game (Prefs.timeOverride → DM_TIME)
        sys.addView(timeRow.view);
        Ui.Setting usersRow = new Ui.Setting(this, "👤", "Users", null).chevron(this);   // the console's users and the one games start with (UsersUi.java)
        usersRow.view.setOnClickListener(v -> UsersUi.dialog(this, () -> usersRow.value(UsersUi.summary(this))));
        usersRow.value(UsersUi.summary(this));
        sys.addView(usersRow.view);
        Ui.Setting advRow = new Ui.Setting(this, "🛠️", "Advanced", null).chevron(this);   // every switch the host offers, by area, with search (AdvancedPage.java)
        advRow.view.setOnClickListener(v -> AdvancedPage.show(this, null, null, () -> advRow.value(AdvancedSettings.count(this, null) == 0 ? "Search every switch; each starts at Auto" : AdvancedSettings.count(this, null) + " set")));
        advRow.value(AdvancedSettings.count(this, null) == 0 ? "Search every switch; each starts at Auto" : AdvancedSettings.count(this, null) + " set");
        sys.addView(advRow.view);
        sys.addView(new Ui.Setting(this, "📁", "Folders", v -> Folders.dialog(this)).value("Game, pack and save folders").chevron(this).view);
        sys.addView(new Ui.Setting(this, "🧹", "Storage", v -> StorageUi.dialog(this)).value("Remove leftovers and old files; never saves").chevron(this).view);   // (StorageUi.java)
        // some phones stop or slow a background job once the screen is off (GitHub discussion 58): Home keeps the screen on while preparing (Ondevice), the service its wake lock
        sys.addView(new Ui.Setting(this, "🔆", "Keep the screen on while preparing", null).toggle(this, Prefs.keepScreenPreparing(this), (b, on) -> Prefs.keepScreenPreparing(this, on))
                .value("While Home shows a game being prepared").view);   // the game, pack and save folders, kept across updates (Folders.java)

        Ui.add(content, Ui.section(this, "Help"), Ui.SECTION_GAP);
        LinearLayout help = settingsCard(content);
        help.addView(new Ui.Setting(this, "📋", "Readiness check", v -> startActivityForResult(new Intent(this, ReadinessActivity.class), ReadinessActivity.REQUEST))
                .value("Can this phone run your games?").chevron(this).view);   // (ReadinessActivity.java)
        help.addView(new Ui.Setting(this, "🧪", "Graphics self-test", v -> startActivity(new Intent(this, SelftestActivity.class))).value("Needs no game").chevron(this).view);
        help.addView(new Ui.Setting(this, "📨", "Share log", v -> dev.peanuts.ui.BuildLogUi.shareLog(this, this::shareLog)).value("The newest log").chevron(this).view);   // PEANUTS: the newest build instead, when a build log changed after the newest run (Share build log)
        help.addView(new Ui.Setting(this, "🧰", "Tester settings", null).toggle(this, Prefs.testerRows(this), (b, on) -> Prefs.testerRows(this, on))
                .says("Showing the rows made for testing: Advanced resolution, Upscaler and Dynamic resolution", "Hidden: a game with Resolution choices shows just those").view);   // (Prefs.simpleRes)
        if (BuildConfig.NX_PLAY || BuildConfig.NX_RELEASE) {   // a test build always takes adb's commands (Prefs.adbControl); PEANUTS: the Peanuts release has the switch too
            Ui.Setting adb = new Ui.Setting(this, "🛠", "ADB control (debug)", null)
                    .value("Lets adb commands add games, start Prepare and install GPU drivers. Off: only you, in the app");
            adb.toggle(this, Prefs.adbControl(this), (b, on) -> {
                if (on == Prefs.adbControl(this)) return;   // the switch set back to what is stored (below): nothing to do
                if (!on) { Prefs.adbControl(this, false); return; }
                b.setChecked(false);   // stays off until confirmed
                Ui.confirmDanger(this, "Turn ADB control on?", "While it is on, adb, and any other app on this phone, can add games, start Prepare and install or pick a GPU "
                        + "driver through Peanuts Native's launcher, without asking you. A GPU driver is code that runs inside the game. Turn it on only while you use adb, then off again.",   // PEANUTS: rebrand
                        "Turn on", () -> { Prefs.adbControl(this, true); b.setChecked(true); });
            });
            help.addView(adb.view);
        }

        Ui.add(content, Ui.section(this, "About"), Ui.SECTION_GAP);
        LinearLayout about = Ui.add(content, Ui.card(this), 8);
        TextView tag = Ui.chip(this, Prefs.buildTag(this));   // which build this is (also the first line of every log)
        tag.setTextIsSelectable(true);
        about.addView(tag, Ui.wrap());
        poppedText = Ui.small(this, poppedLine(Prefs.bananasPopped(this)));   // the background's bananas pop when tapped (BananaBackgroundView)
        Ui.add(about, poppedText, 10);
        StringBuilder ids = new StringBuilder();   // the games this build includes, so a player can tell whether it has theirs (Profile.missing points here)
        for (Profile p : Profile.all()) ids.append("\n· ").append(p.name).append(" (").append(p.titleId).append(")");
        String basedOn = !BuildConfig.NX_PEANUTS_ID.isEmpty()   // PEANUTS: the fork credits Banana Native and its maker first (a Peanuts build, whatever its -PnxAppId)
                ? "Peanuts Native is a fork of Banana Native by moceure (GPL-3.0), which is based on nxnative by seedds. Companions run on the Eden Duo runtime. LSFG from Eden (GPL-3.0)."
                : "Based on nxnative by seedds. LSFG from Eden (GPL-3.0).";
        TextView t = Ui.small(this, "Games in this app:" + ids + "\n\n" + basedOn + (BuildConfig.NX_LSFG ? "" : " Built without LSFG."));   // PEANUTS: basedOn above
        t.setTextIsSelectable(true);
        Ui.add(about, t, 10);
        refreshSettings();
        dev.peanuts.ui.SettingsPage.lay(this, content);   // PEANUTS: these rows in ten sections, one shown: a sidebar of them on a wide window, a drawer on a phone (dev.peanuts.ui.SettingsPage)
    }

    /** A settings group's card of rows, under its section label */
    private LinearLayout settingsCard(LinearLayout content) { return Ui.add(content, Ui.listCard(this), 8); }

    /** The settings rows' current values (after a dialog, on resume) */
    private void refreshSettings() {
        if (overlayRow == null) return;
        updateRow.value("Peanuts Native " + Updater.version(this) + (Updater.available(this) ? "" : " · release app only"));   // PEANUTS: rebrand
        boolean ov = Prefs.overlay(this);
        if (overlayRow.toggle.isChecked() != ov) overlayRow.toggle.setChecked(ov);
        int n = 0;
        for (String[] it : Overlay.ITEMS) if (Prefs.overlayItem(this, it[0])) n++;
        overlayRow.value(ov ? "On · " + n + " of " + Overlay.ITEMS.length + " items" : "Off");
        resRow.value(resLabel());
        capRow.value(capLabel(Prefs.fpsCap(this)));
        upsRow.value(GameUpscaler.MODES[GameUpscaler.mode(this)]);
        sharpRow.value(GameUpscaler.sharpName(GameUpscaler.sharp(this)));
        sharpRow.view.setVisibility(GameUpscaler.mode(this) == GameUpscaler.MODE_FSR ? View.VISIBLE : View.GONE);
        drsRow.value(Prefs.DRS_NAMES[Prefs.drs(this)]);
        lsfgRow.value(!BuildConfig.NX_LSFG ? "Not in this build" : Lsfg.on(this) ? "On · " + Lsfg.multiplier(this) + "x" + (Lsfg.find(this) == null ? " · Lossless.dll missing" : "") : "Off");
        GpuDriver.Info d = GpuDriver.selected(this);
        gpuRow.value(d == null ? "System" : d.label());
        timeRow.value(TimeOfDay.label(this));
    }

    @Override public void onWindowFocusChanged(boolean focus) {
        super.onWindowFocusChanged(focus);
        if (focus) refreshSettings();   // back from a dialog (GPU driver, Folders, …)
    }

    @Override protected void onNewIntent(Intent i) {
        super.onNewIntent(i);
        if (dev.peanuts.GameReturn.back(this, i)) return;   // PEANUTS: the app's icon while a game runs: back to the game, not Home (the launcher's start closed the game's screen above this singleTask root)
        fromIntent(i);
        dev.peanuts.ctl.Ctl.attach(this);   // PEANUTS: as in onCreate
    }

    /** adb: am start -n dev.nxnative.android/.MainActivity --es game <game folder> [--es pack <pack folder>] [--es save <save folder>] [--ez run true] adds the game without
     *  the pickers (android/TESTING.md); --es add_game <folder or .nup> takes Add game's own path instead (gamePicked: all of a folder's games added, Prepare asked); save is the save folder Folders would pick for it (test runs of a play or release app keep away from the user's saves/<id>) */
    private void fromIntent(Intent i) {
        i = gated(i);
        ProgramSwitchActivity.Handoff switched = ProgramSwitchActivity.take(i);   // oe::ExecuteProgram: the next program, which ProgramSwitchActivity checked, starts as Play starts a game
        if (switched != null) { startWithDriver(switched.game, switched); return; }
        if ((settingsPage || settingsGame != null) && (i.hasExtra("game") || i.hasExtra("add_game") || i.hasExtra("ondevice_dump") || i.hasExtra("ondevice_pause"))) page(false);   // these act on Home's cards
        Ondevice.fromIntent(this, i);   // --es ondevice_dump <dump folder> [--ez ondevice_start true] (Ondevice)
        dev.peanuts.ui.BuildsPage.fromIntent(this, i);   // PEANUTS: a build's notification opens the Builds page (dev.peanuts.ui.BuildsPage)
        GpuDriver.fromIntent(this, i);   // --es gpu_driver_zip <zip> / --es gpu_driver <name | system>
        if (!BuildConfig.NX_LIVE && !BuildConfig.NX_RELEASE /* PEANUTS: nor in its release */ && i.getBooleanExtra("release_page_sample", false)) Updater.popup(this, ReleasePage.sample(this));   // test builds: --ez release_page_sample true shows the release page with a sample body
        PackUi.fromIntent(this, i);   // test app: --es pack_title <id> --es pack_export <folder> | --es pack_import <zip or folder>
        String fg = i.getStringExtra("frontend_game");   // FrontendLaunch: a game it could not start at once
        if (fg != null) { fromFrontend(new File(fg)); return; }
        String ag = i.getStringExtra("add_game");   // Add game's own path for a picked folder or .nup (gamePicked), without the picker
        if (ag != null) { if (!needAccess(new File(ag))) gamePicked(new File(ag)); return; }
        String game = i.getStringExtra("game");
        if (game == null) return;
        File dir = new File(game);   // a game folder or a .nup (NUP.md)
        String id;
        try { id = Pack.playableIdOf(dir); } catch (IOException e) { error(e.getMessage()); return; }   // (a Switch 2 Edition this APK runs beside a game it does not)
        String p = i.getStringExtra("pack");
        File pack = p != null ? new File(p) : Folders.packFor(this, dir, id);
        if (pack == null) { error("No pack found for " + id + " next to " + game + "."); return; }
        if (!addWithPack(dir, id, pack)) return;
        String save = i.getStringExtra("save");
        if (save != null) Prefs.folder(this, "save_" + id, new File(save).getPath());
        if (i.getBooleanExtra("run", false)) for (Game g : games) if (GameList.samePath(g.gameDir, dir.getPath())) { launch(g); break; }
    }

    /** The intent without its adb control extras (AdbControl) while Prefs.adbControl refuses them: MainActivity is exported, so any app may send them (a toast and a
     *  log line say that some were dropped). Ported from Anka Native 0.2.2 (EddizEge, MIT; its issue #7) */
    private Intent gated(Intent i) {
        if (i == null || Prefs.adbControl(this)) return i;
        List<String> asked = AdbControl.asked(i::hasExtra);
        if (asked.isEmpty()) return i;
        android.util.Log.w("nxnative", "launcher intent from " + getReferrer() + " with " + asked + " ignored: ADB control is off (Settings › Help › ADB control)");
        if (!dev.peanuts.smooth.DevView.plain(this)) Toast.makeText(this, "A command from another app was ignored (Settings › ADB control is off)", Toast.LENGTH_LONG).show();   // PEANUTS: Developer view off: the log only (the line above)
        Intent out = new Intent(i);
        for (String k : asked) out.removeExtra(k);
        return out;
    }

    /** A game a frontend sent that needs the user (FrontendLaunch.ready): its card's Play says what is missing and offers the fix; a new game takes the steps of a picked one */
    private void fromFrontend(File game) {
        if (!onHome()) page(false);
        refresh();   // FrontendLaunch may have added its card
        if (needAccess(game)) return;
        for (Game g : games) if (GameList.samePath(g.gameDir, game.getPath())) { launch(g); return; }
        gamePicked(game);
    }

    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        if (gameBox != null && Game.load(this).size() != games.size()) refresh();   // a card FrontendLaunch added while Home was in the background
        onResumeViews();
        Ondevice.resume(this);
        Updater.resume(this);   // back from "Install unknown apps" with an update download waiting
        dev.peanuts.ui.LibrarySettings.resume(this);   // PEANUTS: back from Android's All files access page: a firmware folder picked before the access is read now (GitHub issue #42)
        ExitWatch.resume(this);
        updateTick();   // a game that ended unexpectedly: "The game stopped unexpectedly", once (and every 2 s while a game runs and Home shows)
    }

    private void onResumeViews() {
        if (gameBox != null) dev.peanuts.ui.Library.accessNeeded(this, !Environment.isExternalStorageManager() && listNeedsAccess());   // Home: "Allow file access" over its tabs (Library.accessRow)
        bananas.setRunning(true);
        refreshSettings();
    }

    /** The bananas stop while the screen is covered (a game, the self-test, settings) or off */
    @Override protected void onPause() {
        resumed = false;
        bananas.setRunning(false);
        Ondevice.pause(this);
        ExitWatch.pause();
        updateUi.removeCallbacks(updateRun);
        super.onPause();
    }

    // ---- A game card whose shaders are updated in the background (Ondevice.autoUpdate) while it stays playable: its state line carries the update's count and time left,
    // every 2 s while Home shows ("Ready · updating shaders 1,234 / 22,852 · about 12 min left"); when the job is done the cards are checked again ----
    private final java.util.Map<TextView, Game> updating = new java.util.HashMap<>();
    private final android.os.Handler updateUi = new android.os.Handler(android.os.Looper.getMainLooper());
    private final Runnable updateRun = this::updateTick;
    private String updateDone;

    private void updateTick() {
        updateUi.removeCallbacks(updateRun);
        if (!resumed || updating.isEmpty()) return;
        boolean done = false;
        for (java.util.Map.Entry<TextView, Game> e : updating.entrySet()) {
            if (e.getKey().getParent() == null) continue;   // a card of an older list
            Game g = e.getValue();
            Job j = Ondevice.cardJob(this, g);
            if (j == null) {   // no update runs for this card: say why instead of "updating" with no count
                String why = Ondevice.busy(this) ? "Ready · shader update waits for the other game's preparing"
                        : Ondevice.deltaShaders(new File(g.packDir), g.titleId) < 0 ? "Ready · update" : "Ready · shader update starting";
                Ui.status(e.getKey(), why, R.color.bn_leaf);
                continue;
            }
            String s = j.state();
            if (s.equals("done")) {   // once per finished job: a card that still reads as updating after the check is not checked again and again
                String key = j.file.getPath() + ":" + j.file.lastModified();
                if (!key.equals(updateDone)) { updateDone = key; done = true; }
                continue;
            }
            if (j.currentStep().equals("rewrite")) { Ui.status(e.getKey(), s.equals("running") ? "Ready · updating game code" : "Ready · game code update paused", R.color.bn_leaf); continue; }   // (its progress once the rewrite step reports one)
            Ui.status(e.getKey(), ShaderLibs.updatingText(java.util.Locale.getDefault(), j.shadersDone(), j.shadersTotal(), Job.etaText(j.shadersEta()), !s.equals("running")), R.color.bn_leaf);
        }
        if (done) { refresh(); return; }   // the new library is in: the cards' states are checked again ("Ready")
        updateUi.postDelayed(updateRun, 2000);
    }

    private int dp(int v) { return Math.round(v * getResources().getDisplayMetrics().density); }

    /** Home's games: a heading with Add game over one card per game (also over no card while a game is being prepared); with none, a single card that says what to do */
    void refresh() {
        updating.clear();
        games.clear();
        games.addAll(Game.load(this));
        if (gameBox == null) return;
        if (!merged && games.size() > 1) {   // a list an older version left with two entries of one game: one card each (GameList.collapse; reads the dumps: off the main thread)
            merged = true;
            new Thread(() -> { if (Game.collapse(this)) runOnUiThread(() -> { if (!isFinishing()) refresh(); }); }, "nx-list-merge").start();
        }
        gameBox.removeAllViews();
        dev.peanuts.ui.Library.fill(this, gameBox, games, Ondevice.cardView(), Ondevice::shows, this::gameCard, this::manage, this::refresh);   // PEANUTS: the library is Home's game list (the cover grid, the Building filter with the build card and the progress card)
    }

    /** No game yet: the banana, the three steps, and Add game */
    private View emptyCard() {
        LinearLayout c = Ui.card(this);
        c.setGravity(Gravity.CENTER_HORIZONTAL);
        c.setPadding(dp(20), dp(28), dp(20), dp(20));
        ImageView im = new ImageView(this);
        im.setImageResource(R.drawable.ic_banana_happy);
        im.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        c.addView(im, new LinearLayout.LayoutParams(dp(80), dp(80)));
        TextView h = Ui.heading(this, "Add your game");
        h.setGravity(Gravity.CENTER);
        Ui.add(c, h, 12, Ui.wrap());
        TextView t = Ui.small(this, "Pick your dump folder, the one with base/ (and updates/), or your game's .nup or .nsp file.");
        t.setGravity(Gravity.CENTER);
        Ui.add(c, t, 6, Ui.wrap());
        LinearLayout steps = Ui.row(this);
        steps.setGravity(Gravity.CENTER);
        String[] s = {"1  Pick dump", "2  Prepare", "3  Play"};
        for (int k = 0; k < s.length; k++) {
            LinearLayout.LayoutParams lp = Ui.wrap();
            if (k > 0) lp.leftMargin = dp(6);
            TextView chip = Ui.chip(this, s[k]);
            chip.setSingleLine(true);
            steps.addView(chip, lp);
        }
        Ui.add(c, steps, 16, Ui.wrap());
        Ui.add(c, Ui.action(this, R.drawable.ic_add, "Add game", Ui.Kind.PRIMARY, v -> addGame()), 20);
        return c;
    }

    /**
     * A game's tile (TileGrid): its letter or icon, name, a state chip and, where there is one, a warning badge. No button or icon else: a tap (or a long press) opens
     * the game's page (GameSettings: settings, saves, storage, Play in its header). When the state needs an action (Prepare, Pick it again, Fix the save folder) the
     * state chip itself does it; a reason and its details sit behind a "Why?" badge
     */
    private View gameCard(Game g) {
        LinearLayout c = Ui.card(this);
        c.setGravity(Gravity.CENTER_HORIZONTAL);
        c.setPadding(dp(10), dp(14), dp(10), dp(12));
        TextView tile = Ui.tile(this, g.name, 56);
        c.addView(tile);
        TextView name = Ui.text(this, g.name, 15, R.color.bn_text, 700);
        // the full name, wrapped over as many lines as it needs (the grid row grows with its tallest tile)
        name.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams np = Ui.fill();
        np.topMargin = dp(8);
        c.addView(name, np);
        GameMeta.loadControl(new File(g.gameDir), Edition.control(this, g), m -> { if (m.icon != null) Ui.tileIcon(tile, m.icon); });   // with the edition switch on, program 1's icon
        boolean other = Profile.of(g.titleId) == null;   // no profile in this APK: it cannot run here (Profile.missing says why)
        TextView st = other ? Ui.status(this, getString(R.string.not_supported_yet), R.color.bn_danger) : Ui.status(this, "Checking\u2026", R.color.bn_text_2);   // PEANUTS: shared unsupported-game label
        st.setTextSize(12);
        st.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams sp = Ui.wrap();
        sp.topMargin = dp(8);
        c.addView(Ui.pill(st), sp);
        Ui.focusCard(this, c, v -> manage(g));   // the tile's tap and confirm open the game's page
        c.setForeground(Ui.ripple(this, Ui.round(0, dp(20), 0, 0)));   // a pressed state over the tile
        c.setOnLongClickListener(v -> { manage(g); return true; });
        if (other) {   // nothing on this tile can work in this app: the sentence is behind a badge (the page still has its folders, saves and Remove)
            TextView n = Ui.warnChip(this, "Why?", getString(R.string.not_supported_yet), Profile.missing(g.titleId, g.name));   // PEANUTS: shared unsupported-game label
            LinearLayout.LayoutParams wl = Ui.wrap();
            wl.topMargin = dp(8);
            c.addView(n, wl);
            return c;
        }
        // The action a state needs (check sets its label and click); it is never shown as a button: the state chip runs it
        Ui.Action act = Ui.action(this, 0, "", Ui.Kind.PRIMARY, v -> launch(g));
        check(g, st, act, c);
        return c;
    }

    /** Why a game cannot start as it is, in a few words (unfinished or busy pack code, another game build, no current shader library), and whether Prepare fixes it */
    private static final class Problem {
        final String label;
        final boolean prepare;   // Prepare (on the phone, from the dump) makes what is missing
        boolean shadersOnly;   // only the shader library is missing
        boolean playable;      // ... and an older library of the same ABI plays while the update makes it (Pack.playableLibrary)
        boolean legacy;        // ... or only one made before versioned updates, played with a warning (Pack.legacyLibrary)
        boolean anyway;        // Play still starts it after a warning (an untested game version, another version's RomFS: MainActivity.launch)
        boolean resume;        // a Prepare beside the dump stopped part way: the button continues it
        boolean repick;        // the game's file is gone (GameFile): the button picks it again
        File saveGone;         // the picked save folder is gone: the button asks (the app's save, or pick the folder again)
        String reason = "";    // one short line under the state: why, and what the button does
        String detail = "";    // the technical part (what was compared: build IDs, the pack's error, its folder), in the card's Details and the log

        Problem(String label, boolean prepare) { this.label = label; this.prepare = prepare; }
    }

    /** The card's short state when the game cannot start as it is; null when it can */
    private Problem problem(Game g) {
        File pd = new File(g.packDir), gd = new File(g.gameDir);
        File saveGone = Folders.goneSave(this, g);
        if (saveGone != null) {   // a picked save folder that is gone: the start would make a new empty save there, so it asks first
            Problem s = new Problem("Save folder gone", false);
            s.saveGone = saveGone;
            s.reason = GameFile.saveGoneText(saveGone.getName());
            s.detail = saveGone.getPath();
            return s;
        }
        String gone = gone(g);
        if (gone != null) {   // deleted, moved, renamed (or, for a .nup used where it is, its permission taken back): nothing else can be told
            Problem s = new Problem("Game file gone", false);
            s.repick = true;
            s.reason = GameFile.goneText(gd.getName());
            s.detail = gone;
            return s;
        }
        boolean dump = Ondevice.isDump(gd);
        Pack p;
        String readError = null;
        try { p = Pack.read(pd); } catch (IOException e) { p = null; readError = e.getMessage(); }
        String unfinished = p == null ? null : p.unfinishedModule();
        if (p == null || unfinished != null) {
            // Why it needs preparing, so the card does not only say "Needs preparing": no pack yet, one that cannot be read, code left unfinished, or a Prepare that
            // stopped part way (its job beside the dump: the button continues it rather than asking to start over)
            Job j = stoppedJob(gd, g.titleId);
            Problem s = new Problem(j != null ? "Build not finished" : dump ? "Not built yet" : p == null ? "No build" : "Build unfinished", dump || j != null);   // PEANUTS: build text in the player's words (0.1.8)
            s.resume = j != null;
            s.reason = dump || j != null ? PrepareText.needsPreparing(pd.isDirectory() && readError != null && new File(pd, "pack.tsv").isFile(), unfinished != null, j != null)
                    : "This game has no build that fits, and these game files cannot be built from here. Pick a build on the game page under Folders.";
            s.detail = (j != null ? j.statusText(false) + "\n\n" : "") + (readError != null ? readError : unfinished + ".android.key is missing: the rewrite of " + unfinished + " did not finish.")
                    + "\nPack: " + pd + (j != null ? "\n" + j.errorDetail() : "");
            return s;
        }
        if (PackCheck.rewriting(this, pd, gd, p.titleId) != null) return new Problem("Preparing…", false);
        BuildCheck.Result b = BuildCheck.build(p, gd);
        if (!b.ok()) {
            android.util.Log.w("nxnative", g.titleId + " " + g.gameDir + " with pack " + g.packDir + ": " + b.label() + ": " + b.detail);
            Problem s = new Problem(b.label(), dump && (b.kind == BuildCheck.Kind.OTHER_BUILD || b.kind == BuildCheck.Kind.MISSING));   // Prepare makes a pack of the dump's build; it cannot fix unreadable files, an unsupported build or another version's data
            s.anyway = b.kind == BuildCheck.Kind.UNSUPPORTED || b.kind == BuildCheck.Kind.ROMFS;
            s.reason = s.anyway ? "Untested: it may not start or may crash. Play asks first." : s.prepare ? "The pack is for another update of this game. Prepare again rewrites the game's code (a few minutes; shaders are kept)." : "";
            s.detail = b.message + "\n\n" + b.detail + "\nPack: " + pd;
            return s;
        }
        if (Pack.libraryProblem(pd, g.titleId) != null) {
            Problem s = new Problem("Shaders needed", dump);
            s.shadersOnly = true;
            s.playable = Pack.playableLibrary(pd, g.titleId) != null;
            s.legacy = !s.playable && Pack.legacyLibrary(pd, g.titleId) != null;
            if (!s.playable && !s.legacy) {
                int delta = Ondevice.deltaShaders(pd, g.titleId);
                Profile prof = Profile.of(g.titleId);
                if (dump && delta == 0) {
                    s.reason = "Shaders up to date: nothing to translate.";
                } else if (dump && delta > 0 && prof != null) {
                    s.reason = String.format(Locale.getDefault(), "Translating %,d new shaders (the other %,d are reused; code is kept).", delta, prof.shaderTotal - delta);
                } else {
                    s.reason = dump ? "This app version needs new shaders. Prepare shaders translates them from your dump (the game's code is kept)." : "The pack has no shaders for this app version.";
                }
                s.detail = Pack.libraryProblem(pd, g.titleId);
            }
            return s;
        }
        return null;
    }

    /** Why a game's file or folder is gone, for Details; null when it is there (or cannot be told: no All files access for a game read by its path) */
    String gone(Game g) {
        File gd = new File(g.gameDir);
        if (PickedNup.is(this, g.gameDir)) return PickedNup.problem(this, gd);
        boolean readable = Environment.isExternalStorageManager() || CopyPlan.inApp(AppStorage.root(this), g.gameDir);
        return GameFile.gone(gd.exists(), readable) ? gd.getPath() + " is not there." : null;
    }

    /** A Prepare of this dump that stopped part way (its job.json beside the dump, not done), else null */
    private static Job stoppedJob(File dump, String titleId) {
        File f = Job.fileOf(DumpCheck.workOf(dump, titleId));
        try {
            Job j = f.isFile() ? Job.read(f) : null;
            return j != null && !"done".equals(j.state()) && !j.state().isEmpty() ? j : null;
        } catch (IOException e) {
            return null;
        }
    }

    /** The card's state, checked off the main thread (NSO headers, the stamp, and for a ready pack the rewriter's key, which hashes the modules) */
    private void check(Game card, TextView st, Ui.Action play, LinearLayout info) {
        new Thread(() -> {
            Game g = Folders.repack(this, card);   // a remembered pack folder that is gone: the usual search instead (app storage first)
            // An APK update whose shaders did not change: the pack's older library becomes this version's by its header (Pack.restamp), before anything else is decided
            dev.peanuts.build.ShaderUpgrade.cleanStale(new File(g.packDir), BuildConfig.NX_DMSH_VK_CHAIN, System.currentTimeMillis());   // PEANUTS: a killed upgrade's .tmp would keep a restamp out of this version's folder
            String restamped = Pack.restamp(new File(g.packDir), g.titleId);
            if (restamped != null) android.util.Log.i("nxnative", g.titleId + ": shader library v-" + restamped + " taken over as v-" + BuildConfig.NX_DMSH_VK_CHAIN + " (restamp)");
            Problem problem = problem(g);
            Boolean ok = null;
            if (problem == null) try { ok = PackCheck.code(this, Pack.read(new File(g.packDir)), new File(g.gameDir)); } catch (IOException e) { ok = null; }
            Boolean code = ok;
            boolean variant = dev.peanuts.build.ModdedBuild.isVariantPack(new File(g.packDir));   // PEANUTS: a build with code mods (a variant's pack): only its own build remakes it (dev.peanuts.build.Prepare.runModded); upstream's background jobs would rewrite it as the game's own pack, without the mods
            boolean own = !variant && Boolean.FALSE.equals(ok) && Ondevice.ownPack(new File(g.gameDir), new File(g.packDir), g.titleId);   // the app's own pack, its code from older tools   // PEANUTS: !variant
            runOnUiThread(() -> {
                if (info.getParent() == null) return;
                // An APK update's new shaders: made in the background with no question when the pack's older library is one the delta manifest knows (Ondevice.autoUpdate)
                if (!variant && problem != null && problem.shadersOnly && problem.prepare) Ondevice.autoUpdate(this, new File(g.gameDir), new File(g.packDir), g.titleId);   // PEANUTS: !variant (above)
                if (problem == null) Ui.status(st, "Ready", R.color.bn_leaf);
                else if (problem.playable && Pack.deltaShaders(new File(g.packDir), g.titleId) < 0) Ui.status(st, "Ready · update", R.color.bn_accent);   // an optional shader update: the game's page offers it (GameSettings.shaderUpdateCard)
                else if (problem.playable) { Ui.status(st, "Ready · updating shaders", R.color.bn_leaf); updating.put(st, g); updateTick(); }   // the count follows (updateTick)
                else if (problem.legacy) Ui.status(st, "Ready · shaders need one update", R.color.bn_accent);
                else Ui.status(st, problem.label, problem.prepare || problem.anyway ? R.color.bn_accent : R.color.bn_danger);
                if (problem != null && !problem.playable && !problem.legacy && (!problem.reason.isEmpty() || !problem.detail.isEmpty())) {   // why, and what the chip does, behind a badge
                    TextView why = Ui.warnChip(this, "Why?", problem.label, problem.reason);
                    why.setOnClickListener(v -> Ui.explain(this, problem.label, problem.reason.isEmpty() ? problem.label : problem.reason, problem.detail).setPositiveButton("OK", null).show());
                    LinearLayout.LayoutParams wl = Ui.wrap();
                    wl.topMargin = dp(6);
                    info.addView(why, wl);
                }
                // an untested build: the tile opens the page; Play there asks first (launch)
                if (problem != null && problem.saveGone != null) {
                    play.setText("Fix the save folder");
                    play.setOnClickListener(v -> Folders.saveGoneDialog(this, g, problem.saveGone));
                    st.setOnClickListener(v -> play.performClick());   // the state chip does what the state needs
                    st.setContentDescription(play.label.getText() + ": " + st.getText());
                }
                if (problem != null && problem.repick) {
                    play.setText("Pick it again");
                    play.setIcon(R.drawable.ic_add);
                    play.setOnClickListener(v -> relink(g));
                    st.setOnClickListener(v -> play.performClick());   // the state chip does what the state needs
                    st.setContentDescription(play.label.getText() + ": " + st.getText());
                }
                if (problem != null && problem.legacy) {   // Play stays Play; a chip says why the shaders want one more update
                    TextView n = Ui.warnChip(this, "Shaders need one update", "Shaders need one update", ShaderLibs.LEGACY_WARNING);
                    LinearLayout.LayoutParams wl = Ui.wrap();
                    wl.topMargin = dp(6);
                    info.addView(n, wl);
                }
                if (problem != null && problem.prepare && !problem.playable && !problem.legacy) {   // the big button prepares (Ondevice asks first and says what it will make)
                    play.setText(problem.resume ? "Continue preparing" : problem.shadersOnly ? "Prepare shaders" : "Prepare");
                    play.setIcon(R.drawable.ic_build);
                    play.setOnClickListener(v -> { if (!needAccess(new File(g.gameDir))) Ondevice.prepare(this, new File(g.gameDir), false); });
                    st.setOnClickListener(v -> play.performClick());   // the state chip does what the state needs
                    st.setContentDescription(play.label.getText() + ": " + st.getText());
                }
                if (!Boolean.FALSE.equals(code)) return;
                // The app's own pack whose code older tools made (an APK update changed the rewriter or the profile's patches): updated in the background, no question;
                // the card says so like a shader update. Play stays on: the new code is swapped in only when the rewrite is complete
                if (own) {
                    if (Ondevice.autoCodeUpdate(this, new File(g.gameDir), new File(g.packDir))) {
                        Ui.status(st, "Ready · updating game code", R.color.bn_leaf);
                        updating.put(st, g); updateTick();
                    } else Ui.status(st, "Ready · game code update waits", R.color.bn_leaf);   // a game or another job runs (or it was tried this run): the next check starts it
                    return;
                }
                // A pack whose code other tools made shows no chip: it usually runs; the game page offers Prepare again
            });
        }, "nx-pack-check").start();
    }

    /** The game's Manage sheet, also from its progress card while it is being prepared (Ondevice) */
    void manageGame(Game g) { manage(g); }

    /** The optional shader update from the game's page: Home, then Prepare (Ondevice asks first and says what it will make) */
    // PEANUTS: the card's Update shaders opens this fork's build sheet, as the Build again row does (upstream: Ondevice.prepare(this, new File(g.gameDir), true)): a build
    // from the sheet keeps the pack's note, its companion and its builds with mods in step (dev.peanuts.build.Prepare), which upstream's own Prepare card does not know
    void updateShaders(Game g) {
        Runnable sheet = () -> { if (isFinishing() || isDestroyed()) return; page(false); dev.peanuts.ui.GameSheet.open(this, g.titleId); };
        if (dev.peanuts.build.ShaderUpgradeUi.before(this, g.titleId, new File(g.packDir), shaderInputs(g.titleId), false, sheet)) return;   // PEANUTS: an in-place upgrade first (seconds); the sheet then shows what is left
        sheet.run();
    }

    /** A game's page (a tap or long press on its tile; GameSettings): its settings, saves and storage under tabs, Play in its header */
    private void manage(Game g) { GameSettings.open(this, g); }

    /**
     * A game's page, its Saves tab (save backups in &lt;Switch2&gt;/save-backups/&lt;id&gt;/, verified; a restore backs up the current save first: SaveUi, SaveStore) or its
     * Storage tab: Prepare again from a dump, the pack as one .zip out and in (PackUi, PackZip: an import goes into the app's packs/&lt;id&gt; and is checked before
     * it replaces anything), its folders, the home screen shortcut, its log, its facts (title ID, folders) under a closed Details, and Remove from list apart at the
     * bottom (asked first; it deletes nothing on the storage). An action that works on Home's card (Prepare, Remove) goes back to Home first
     */
    void gameTab(LinearLayout content, Game g, boolean savesTab) {
        String noProfile = Profile.missing(g.titleId, g.name);
        if (savesTab) {
            UserSaves.picker(this, content, g);   // PEANUTS: whose save the rows work on, with two or more users (UserSaves, #422)
            LinearLayout saves = Ui.add(content, Ui.listCard(this), 16);
            saves.addView(new Ui.Setting(this, "💾", "Back up saves", v -> SaveUi.backup(this, g)).value(SaveUi.backupLine(this, g)).chevron(this).view);
            saves.addView(new Ui.Setting(this, "♻️", "Restore saves", v -> SaveUi.restoreList(this, g)).value("From a backup; the current save is backed up first").chevron(this).view);
            saves.addView(new Ui.Setting(this, "📥", "Import save", v -> SaveUi.importPick(this, g)).value("A .zip or a save folder").chevron(this).view);
            UserSaves.copyRow(this, saves, g);   // PEANUTS: Copy to another user
            saves.addView(new Ui.Setting(this, "🗑", "Delete save data", v -> SaveUi.delete(this, g)).value("Backed up first; the game starts from the beginning").chevron(this).view);   // PEANUTS
            File save = UserSaves.save(this, g);   // PEANUTS: the picked user's save (upstream: Folders.save)
            TextView where = Ui.add(content, Ui.small(this, "The save: " + (save != null ? save.getPath() : "not set")), 6);
            UserSaves.where(where, g);   // PEANUTS: kept on the picked user's
            where.setTextSize(12);
            where.setTextIsSelectable(true);
            where.setPadding(dp(4), 0, dp(4), 0);
            return;
        }
        // What the dump holds: base, updates, DLC (DumpLayout.contents, read off the main thread: a .nup's TOC is hashed)
        Ui.add(content, Ui.section(this, "Game files"), 16);
        LinearLayout files = Ui.add(content, Ui.listCard(this), 6);
        TextView reading = Ui.small(this, "Reading the game files…");
        reading.setPadding(dp(10), dp(10), dp(10), dp(10));
        files.addView(reading);
        new Thread(() -> {
            List<DumpLayout.Item> items = DumpLayout.contents(new File(g.gameDir), Profile.of(g.titleId));
            runOnUiThread(() -> {
                if (isFinishing()) return;
                files.removeAllViews();
                for (DumpLayout.Item it : items) {
                    String emoji = it.kind.equals("base") ? "🎮" : it.kind.equals("update") ? "⬆️" : it.kind.equals("dlc") ? "🧩" : "⚠️";
                    Ui.Setting s = new Ui.Setting(this, emoji, it.title, null).value(it.detail);
                    if (it.kind.equals("problem")) s.status(it.title);
                    s.view.setClickable(false);
                    s.view.setFocusable(false);
                    files.addView(s.view);
                }
                dev.peanuts.ui.Feel.added(files);   // PEANUTS: the rows read off the main thread fade in
            });
        }, "nx-game-files").start();
        Ui.add(content, Ui.section(this, "Pack"), 16);
        LinearLayout pack = Ui.add(content, Ui.listCard(this), 6);
        if (Ondevice.isDump(new File(g.gameDir)) && noProfile == null)
            pack.addView(new Ui.Setting(this, "🔁", "Prepare again", v -> { page(false); Ondevice.prepare(this, new File(g.gameDir), true); }).value("Remakes what does not fit").chevron(this).view);
        if (Ondevice.shows(g))   // its card is the progress card: the job's own Manage (Forget, the deletes)
            pack.addView(new Ui.Setting(this, "⏳", "Preparing", v -> { page(false); Ondevice.manageJob(this); }).value("Forget the job or delete its files").chevron(this).view);
        pack.addView(new Ui.Setting(this, "📦", "Export pack…", v -> PackUi.exportPick(this, g)).value("One .zip, into a folder you pick").chevron(this).view);
        if (noProfile == null)
            pack.addView(new Ui.Setting(this, "📲", "Import pack…", v -> PackUi.importPick(this, g)).value("A .zip or a pack folder").chevron(this).view);
        pack.addView(new Ui.Setting(this, "📁", "Folders", v -> Folders.dialog(this, g)).value("Game, pack and save folders").chevron(this).view);
        Ui.add(content, Ui.section(this, "More"), 16);
        LinearLayout more = Ui.add(content, Ui.listCard(this), 6);
        CharSequence played = dev.peanuts.launch.PlayTime.line(this, g.titleId); if (played != null) more.addView(new Ui.Setting(this, "⏱️", "Played", null).value(played).view);   // PEANUTS: total play time (dev.peanuts.launch.PlayTime)
        if (noProfile == null && Shortcuts.supported(this))
            more.addView(new Ui.Setting(this, "🏠", "Add to home screen", v -> Shortcuts.pin(this, g)).value("A shortcut that starts this game").chevron(this).view);
        more.addView(new Ui.Setting(this, "📨", "Share log…", v -> dev.peanuts.ui.BuildLogUi.shareLog(this, g.titleId, g.name, null, () -> shareLog(g.titleId))).value("This game's newest run or build").chevron(this).view);   // PEANUTS: one row asks which (dev.peanuts.ui.BuildLogUi.shareLog; upstream: Share log, shareLog(g.titleId))
        String lp = Pack.libraryProblem(new File(g.packDir), g.titleId);
        File save = Folders.save(this, g);
        Ui.Details info = Ui.details(this, "Title ID: " + g.titleId + "\nGame: " + (PickedNup.is(this, g.gameDir) ? new File(g.gameDir).getName() + " (.nup used where it is, picked with the file picker)"
                : g.gameDir + (Nup.isNup(new File(g.gameDir)) ? " (.nup)" : "")) + "\nPack: " + g.packDir
                + "\nShaders: " + (lp == null ? "present (" + BuildConfig.NX_DMSH_VK_CHAIN + ")" : lp) + "\nSaves: " + (save != null ? save.getPath() : "not set"));
        info.text.setTextSize(12);
        Ui.add(content, info, 8);
        Ui.add(content, Ui.divider(this), 12, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1)));
        Ui.add(content, Ui.button(this, "Remove from list", Ui.Kind.DANGER, v -> { page(false); confirmRemove(g); }), 12, Ui.wrap());
    }

    private void openAccessSettings() {
        try {
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + getPackageName())));
        } catch (Exception e) {
            startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
        }
    }

    /** A game in app storage (Copy into the app, GameCopy) or a .nup picked in place (PickedNup: its stand-in path is in app storage) is read without All files access */
    boolean needAccess(File game) { return (game == null || !CopyPlan.inApp(AppStorage.root(this), game.getPath())) && needAccess(); }

    /** Whether Home's access card is worth showing: no game yet, or one that is read where it is by its path */
    private boolean listNeedsAccess() {
        List<Game> l = Game.load(this);
        if (l.isEmpty()) return true;
        for (Game g : l) if (!CopyPlan.inApp(AppStorage.root(this), g.gameDir)) return true;
        return false;
    }

    /** A game copied into the app (Add game › Copy into the app): it is added as a picked one */
    void copied(File game) {
        Toast.makeText(this, "Copied into the app: " + game.getName(), Toast.LENGTH_LONG).show();
        gamePicked(game);
    }

    boolean needAccess() {
        if (Environment.isExternalStorageManager()) return false;
        new PadFocus.Builder(this).setTitle("Allow file access").setMessage("The app needs All files access to read your game dump. Allow it, then come back.")
                .setPositiveButton("Open settings", (d, w) -> openAccessSettings()).setNegativeButton("Cancel", null).show();
        return true;
    }

    void pickFolder(int request, String title) {
        Toast.makeText(this, title, Toast.LENGTH_LONG).show();
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        i.putExtra(DocumentsContract.EXTRA_INITIAL_URI, Uri.parse("content://com.android.externalstorage.documents/document/primary%3A"));
        startActivityForResult(i, request);
    }

    /** Add game: the dump is a folder (base/, updates/) or one .nup file (NUP.md); the user says which, then the system picker opens for it */
    void addGame() {
        if (!Environment.isExternalStorageManager()) { addWithoutAccess(); return; }
        new PadFocus.Builder(this).setTitle("Add game: your dump is…")
                .setItems(new String[] {"A folder (with base/, and updates/ if any)", "A .nup file, or an NSP Box .nsp file"}, (d, w) -> {
                    if (w == 0) pickFolder(PICK_GAME, "Pick your dump folder (with base/, and updates/ if any)");
                    else pickNup();
                })
                .setNegativeButton("Cancel", null).show();
    }

    /**
     * Add game without All files access: a .nup is used where it is (PickedNup: the picker's read permission, kept; nothing copied); a dump folder is copied into the
     * app's own storage (GameCopy: the game opens its RomFS files by path, and the picker gives no path); or the user turns All files access on to read dumps where
     * they are
     */
    private void addWithoutAccess() {
        new PadFocus.Builder(this).setTitle("Add game: your dump is…")
                .setItems(new String[] {"A .nup or .nsp file (used where it is)", "A dump folder (copied into the app: a folder needs All files access to be read where it is)",
                        "Allow All files access"}, (d, w) -> {
                    if (w == 0) pickNupHere();
                    else if (w == 1) { Toast.makeText(this, "Pick your dump folder (with base/, and updates/ if any)", Toast.LENGTH_LONG).show(); GameCopy.pickTree(this); }
                    else openAccessSettings();
                })
                .setNegativeButton("Cancel", null).show();
    }

    /** The file picker for a .nup used where it is (PickedNup) */
    void pickNupHere() {
        Toast.makeText(this, "Pick your game's .nup or .nsp file", Toast.LENGTH_LONG).show();
        startActivityForResult(PickedNup.pickIntent(), PICK_NUP_HERE);
    }

    /** The card whose gone file is being picked again (relink): the next picked game goes to it */
    private Game relinkFor;

    /**
     * Pick the file again for a card whose file is gone (GameFile): a .nup with the file picker (used where it is without All files access, by its path with it), a
     * dump folder with the folder picker (All files access). The picked file takes the card's place when it holds the same game (relinkTo)
     */
    void relink(Game g) {
        boolean nup = Nup.extOf(g.gameDir) != null;
        if (!nup && needAccess()) return;
        relinkFor = g;
        if (!nup) pickFolder(PICK_GAME, "Pick " + g.name + "'s dump folder again");
        else if (Environment.isExternalStorageManager()) pickNup();
        else pickNupHere();
    }

    /** The picked file in the card's place (its pack, settings and saves stay: they belong to the card and its title ID), when it holds the same game */
    private void relinkTo(Game g, File game) {
        new Thread(() -> {
            String id = null, err;
            try { id = Pack.playableIdOf(game); err = GameFile.relinkProblem(g.titleId, g.name, id, game.getName()); } catch (IOException e) { err = e.getMessage(); }
            if (err == null) {
                synchronized (Game.class) {
                    List<Game> list = Game.load(this);
                    int i = GameFile.index(list, g.gameDir);
                    if (i >= 0) list.set(i, new Game(g.titleId, g.name, game.getPath(), g.packDir, list.get(i).used));
                    else list.add(new Game(g.titleId, g.name, game.getPath(), g.packDir, g.used));
                    Game.save(this, list);
                }
                if (!game.getPath().equals(g.gameDir)) PickedNup.forget(this, new File(g.gameDir));   // the old .nup's permission, when it was one used where it is
            } else if (!game.getPath().equals(g.gameDir)) PickedNup.forget(this, game);   // a picked file of another game: not kept
            String fe = err;
            runOnUiThread(() -> {
                if (isFinishing()) return;
                if (fe != null) { error(fe); return; }
                Toast.makeText(this, g.name + " now uses " + game.getName() + ".", Toast.LENGTH_LONG).show();
                refresh();
            });
        }, "nx-relink").start();
    }

    /** A .nup picked to use where it is: its permission kept and the file opened off the main thread, then added as any picked game */
    private void nupHere(Uri u) {
        new Thread(() -> {
            File f = null;
            String err = null;
            boolean streamed = false;
            try { f = PickedNup.picked(this, u); } catch (PickedNup.Streamed e) { err = e.getMessage(); streamed = true; } catch (IOException e) { err = e.getMessage(); }
            File ff = f;
            String fe = err;
            boolean fs = streamed;
            runOnUiThread(() -> {
                if (isFinishing()) return;
                if (ff == null) {
                    relinkFor = null;
                    AlertDialog.Builder b = Ui.explain(this, "Cannot use this file", fe, u.toString()).setNegativeButton("OK", null);
                    if (fs) b.setPositiveButton("Copy into the app", (d, w) -> GameCopy.copyNup(this, u));
                    b.show();
                    return;
                }
                if (relinkFor != null) { Game g = relinkFor; relinkFor = null; relinkTo(g, ff); return; }
                addAll(List.of(ff), true);
            });
        }, "nx-pick-nup").start();
    }

    /**
     * The system file picker for a .nup; its document is turned into its /storage path (PathUtil.documentToPath), as a picked folder is. A document without such a path
     * (Recent, Downloads) is used where it is (PickedNup), so the picker asks for a lasting read permission too
     */
    private void pickNup() {
        Toast.makeText(this, "Pick your game's .nup or .nsp file", Toast.LENGTH_LONG).show();
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        i.putExtra(DocumentsContract.EXTRA_INITIAL_URI, Uri.parse("content://com.android.externalstorage.documents/document/primary%3A"));
        startActivityForResult(i, PICK_NUP);
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (dev.peanuts.ui.LibrarySettings.result(this, request, result, data)) return;   // PEANUTS: the library's pickers (keys, folders, the sheet's files)
        if (Ondevice.activityResult(this, request, result, data)) return;
        if (request == ReadinessActivity.REQUEST) { if (result == ReadinessActivity.FIX_DRIVER) dev.peanuts.ui.DriverActivity.open(this); return; }   // its "Pick a GPU driver"; PEANUTS: the GPU driver page
        if (request == dev.peanuts.ui.DriverActivity.REQUEST_GAME) {   // PEANUTS: refresh the driver label after returning from the game's driver page
            if (settingsGame != null) gameSettingsAgain();
            return;
        }
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (request == PICK_DRIVER) { GpuDriver.picked(this, data.getData()); return; }
        if (GameCopy.activityResult(this, request, data)) return;
        if (PackUi.documentResult(this, request, data.getData())) return;
        if (SaveUi.documentResult(this, request, data.getData())) return;
        if (CheatsUi.documentResult(this, request, data.getData())) return;
        if (request == PICK_NUP_HERE) { nupHere(data.getData()); return; }
        if (request == PICK_NUP) {
            String p = PathUtil.documentToPath(data.getData());
            if (p == null) { nupHere(data.getData()); return; }   // Recent, Downloads: no path, but the file can be used where it is (PickedNup)
            gamePicked(new File(p));
            return;
        }
        if (request == PICK_DLL) {
            String err = Lsfg.install(this, data.getData());
            Toast.makeText(this, err == null ? "Lossless.dll installed" : "Lossless.dll not installed: " + err, Toast.LENGTH_LONG).show();
            return;
        }
        String path = PathUtil.treeToPath(data.getData());
        if (path == null) { error("That folder is not on this phone's storage (" + data.getData() + ")."); return; }
        File dir = new File(path);
        if (Folders.activityResult(this, request, dir)) return;
        if (PackUi.activityResult(this, request, dir)) return;
        if (request == PICK_GAME) gamePicked(dir);
        else if (request == PICK_PACK && pendingGame != null) { pendingPackPick = dir; addWithPack(pendingGame, pendingId, dir); }
    }

    /**
     * A picked game: one .nup, one dump folder (base/exefs/main.npdm or exefs/main.npdm), or a folder that holds games (PackFind.gamesIn: its .nup files and
     * dump subfolders), all of which are added (addAll); a folder with one game is that game
     */
    private void gamePicked(File game) {
        if (relinkFor != null) { Game g = relinkFor; relinkFor = null; relinkTo(g, game); return; }
        if (Nup.isNup(game) || Nup.wrongCase(game)) { nupPicked(game); return; }
        if (Pack.npdmOf(game) != null) { addAll(List.of(game), true); return; }
        List<File> found = PackFind.gamesIn(game);
        if (found.size() == 1) { gamePicked(found.get(0)); return; }
        if (found.isEmpty()) {
            error(game + " has no main.npdm (base/exefs/, updates/<version>/exefs/ or exefs/), no .nup file and no game folder in it. Pick the game's own folder, its .nup file, or the folder that holds your games.");
            return;
        }
        addAll(found, false);
    }

    /** A single .nup (NUP.md): its name and access checked here, the rest as every game (addAll) */
    private void nupPicked(File nup) {
        if (Nup.wrongCase(nup)) { error(nup.getName() + ": rename it so that its name ends in \".nup\" or \".nsp\" (lower case); the game and the tools read only that name."); return; }
        if (!Nup.picked(nup) && !nup.canRead()) { error(nup + " cannot be read. Check that All files access is on."); return; }
        addAll(List.of(nup), true);
    }

    /** What the background check of Add game found for one game */
    private static final class Pick {
        final File game;
        String id, name, error;   // error: why it cannot be added (unreadable, no profile in this APK), in a sentence
        String plain;             // an NSP this app does not read (Nsp.Refused): what to tell the player; error is then the technical detail
        boolean unsupported;      // no profile in this APK
        boolean dump;             // a dump Prepare starts from (Pack.isDump)
        PackFind.Found pack;      // a pack that plays now or after the automatic shader update (Folders.find), null: none
        DumpLayout.Found found;   // without a pack: the version Prepare would start from, or why it cannot (DumpLayout.find)
        String key;               // its game build (Game.key: title, version, main's build ID), null when it cannot be told
        final List<Game> others = new ArrayList<>();   // Home's entries of the same title that are another dump (GameList.others): the user decides

        Pick(File game) { this.game = game; name = game.getName(); }
    }

    /**
     * Add game for one or more games: each is identified off the main thread (a .nup's TOC is hashed) with its best pack (Folders.find: the picked folder,
     * the app's, beside the game, &lt;id&gt;-work/&lt;any&gt; above it) and checked (PackCheck.blocking), then added on the main thread. A game with a pack that plays
     * now or after the automatic shader update is added with it, with no question. single: one picked game, as before: a dump without such a pack goes to Prepare
     * (Ondevice asks first; it offers an existing pack folder or Import pack… too), a one-version folder to the pack folder picker, and a problem is one message.
     * Several (a picked folder's games): a dump without a usable pack gets a card with its Prepare button (one job at a time is the user's to start), and one
     * message sums up what was added, what this app cannot run and what needs Prepare.
     * One card per game (GameList): the same file or the same title and build replaces its entry; another dump of a title on the list is asked about (single:
     * replace it or keep both) or kept beside it (several, said in the summary)
     */
    private void addAll(List<File> picked, boolean single) {
        Toast.makeText(this, single ? "Checking " + picked.get(0).getName() + "…" : "Checking " + picked.size() + " games…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            List<Pick> out = new ArrayList<>();
            for (File g : picked) {
                Pick k = new Pick(g);
                out.add(k);
                if (Nup.wrongCase(g)) { k.error = g.getName() + ": rename it so that its name ends in \".nup\" or \".nsp\" (lower case)."; continue; }
                try { k.id = Pack.playableIdOf(g); } catch (IOException e) {   // playableIdOf: program 0, else a program n > 0 this APK runs (a Switch 2 Edition)
                    k.error = e.getMessage();
                    if (e instanceof Nsp.Refused) k.plain = ((Nsp.Refused) e).plain;
                    android.util.Log.w("nxnative", "[RED] Add game: " + g.getName() + ": " + e);
                    continue;
                }
                String why = Profile.missing(k.id, single ? null : g.getName());
                if (why != null) { k.unsupported = true; k.error = why; continue; }
                k.name = Profile.of(k.id).name;
                k.dump = Pack.isDump(g);
                String pp = Folders.pickedPack(this, k.id);
                File pd = pp == null ? null : new File(pp);
                try { if (pd != null && !Pack.read(pd).titleId.equals(k.id)) pd = null; } catch (IOException e) { pd = null; }
                k.pack = Folders.find(this, pd, g, k.id);
                if (k.pack == null) k.found = DumpLayout.find(g);   // no pack: whether Prepare can start from it (any layout), or why not (another build, incomplete)
                else if (!k.pack.pack.gameVersion(g).equals(k.pack.pack.version))   // the pack's build under another version number of this dump: the same code, played as it is
                    android.util.Log.i("nxnative", "Add game: " + g.getName() + " keeps the pack's build (version " + k.pack.pack.version + ") as version " + k.pack.pack.gameVersion(g) + ": same build IDs, same code");
                k.key = Game.key(g.getPath(), k.id);   // read here, off the main thread: the add takes the keys from the cache
                List<Game> list = Game.load(this);
                for (int i : GameList.others(list, k.id, g.getPath(), k.key, Game::key)) k.others.add(list.get(i));
                android.util.Log.i("nxnative", "Add game: " + g + " (" + k.id + ", " + k.key + "): " + (k.pack == null ? "no usable pack" : "pack " + k.pack.dir + (k.pack.tier == PackFind.READY ? " (ready)" : " (shader update)"))
                        + (k.others.isEmpty() ? "" : "; " + k.others.size() + " other dump(s) of it on the list"));
            }
            runOnUiThread(() -> { if (!isFinishing()) added(out, single); });
        }, "nx-add-game").start();
    }

    private void added(List<Pick> picks, boolean single) {
        if (single) {
            Pick k = picks.get(0);
            if (k.error != null) {
                if (k.plain != null) Ui.explain(this, "Cannot use this NSP", k.plain, k.error).setPositiveButton("OK", null).show();
                else error(k.error);
                return;
            }
            askReplace(k.name, k.game, k.others, replace -> {
                if (k.pack != null) { addWithPack(k.game, k.id, k.pack.dir, replace); return; }
                if (replace != null) removeEntries(replace);   // the user chose this dump: the other's card goes now (nothing is deleted), this one's comes with its pack
                if (k.found != null && k.found.error == null) {
                    if (k.found.build >= 0 && k.found.build != k.found.version)
                        android.util.Log.i("nxnative", "Add game: " + k.game.getName() + " " + DumpLayout.name(k.found.version) + " is " + Profile.of(k.id).buildName(k.found.build) + " by its build IDs");
                    Ondevice.prepare(this, k.game, false);
                    return;
                }   // a dump of a supported build: Prepare makes its pack
                if (k.found != null && k.found.otherBuild) { Ondevice.prepare(this, k.game, false); return; }   // a build this app does not list: Prepare says so and offers Try anyway
                pendingGame = k.game;
                pendingId = k.id;
                String what = Nup.isNup(k.game) ? ".nup" : "folder";
                // Why Prepare cannot start from it (another build than this app's, an incomplete dump), plainly; a pack made elsewhere can still be picked
                String why = k.found != null && k.found.error != null ? k.found.error
                        : "No pack found for this " + what + ", and it is not a dump Prepare can start from.";
                Ui.explain(this, "No pack for this " + what, why + "\n\nIf you have a pack folder made for exactly this " + what + " (with pack.tsv), you can pick it.",
                                k.found != null ? k.found.detail : "")
                        .setPositiveButton("OK", null)
                        .setNeutralButton("Pick a pack folder", (d, w) -> pickFolder(PICK_PACK, "Pick the pack folder (android-pack, with pack.tsv)")).show();
            });
            return;
        }
        List<String> ok = new ArrayList<>(), unsupported = new ArrayList<>(), prepare = new ArrayList<>(), noPack = new ArrayList<>(), failed = new ArrayList<>(), twice = new ArrayList<>();
        for (Pick k : picks) {
            if (k.unsupported) { unsupported.add(k.game.getName() + " (" + k.id + ")"); continue; }
            if (k.error != null) { failed.add(k.plain != null ? k.game.getName() + ": " + k.plain : k.error); continue; }
            if (k.pack != null) {
                String err = add(k.game, k.id, k.pack.dir, null);
                if (err == null) ok.add(k.pack.pack.name.isEmpty() ? k.name : k.pack.pack.name);
                else failed.add(k.game.getName() + ": " + err);
            } else if (k.dump) {
                cardFor(k.game, k.id);
                prepare.add(k.name);
            } else noPack.add(k.game.getName());
            if (!k.others.isEmpty() && (k.pack != null || k.dump)) twice.add(k.game.getName());
        }
        refresh();
        StringBuilder m = new StringBuilder();
        if (!ok.isEmpty()) m.append("Added: ").append(TextUtils.join(", ", ok)).append(".");
        if (!prepare.isEmpty()) m.append(m.length() > 0 ? "\n\n" : "").append("Needs Prepare: ").append(TextUtils.join(", ", prepare))
                .append(". No pack that fits was found: its card's Prepare makes one on this phone (one game at a time).");
        if (!unsupported.isEmpty()) m.append(m.length() > 0 ? "\n\n" : "").append(getString(R.string.not_supported_yet)).append(": ").append(TextUtils.join(", ", unsupported))   // PEANUTS: shared unsupported-game label
                .append(". Install a build that includes them (Settings › About lists the games this one has).");
        if (!noPack.isEmpty()) m.append(m.length() > 0 ? "\n\n" : "").append("No pack found: ").append(TextUtils.join(", ", noPack))
                .append(". Add it on its own to pick its pack folder.");
        if (!failed.isEmpty()) m.append(m.length() > 0 ? "\n\n" : "").append("Not added: ").append(TextUtils.join(" ", failed));
        if (!twice.isEmpty()) m.append(m.length() > 0 ? "\n\n" : "").append("Another dump of the same game was on the list already, so both cards are kept: ")
                .append(TextUtils.join(", ", twice)).append(". the game page › Remove from list takes one away (nothing is deleted).");
        android.util.Log.i("nxnative", "Add game: " + m.toString().replace("\n\n", " | "));
        new PadFocus.Builder(this).setTitle(ok.isEmpty() && prepare.isEmpty() ? "No game added" : "Games added").setMessage(m).setPositiveButton("OK", null).show();
    }

    /**
     * Another dump of a game that is on the list (another file, another build or one that cannot be told): asks whether this one replaces it (its list entry
     * only; nothing is deleted) or both are kept. then gets the entries' game paths to replace, or null to keep them; nothing to ask: null at once
     */
    private void askReplace(String name, File game, List<Game> others, java.util.function.Consumer<List<String>> then) {
        if (others.isEmpty()) { then.accept(null); return; }
        List<String> dirs = new ArrayList<>();
        StringBuilder s = new StringBuilder();
        for (Game o : others) { dirs.add(o.gameDir); s.append("\n• ").append(o.gameDir); }
        new PadFocus.Builder(this).setTitle("Replace " + name + "?")
                .setMessage("Another dump of " + name + " is on your list:" + s + "\n\nUse " + game.getName() + " instead? Only the list entry changes: no dump, pack or save is deleted.")
                .setPositiveButton("Replace", (d, w) -> then.accept(dirs))
                .setNeutralButton("Keep both", (d, w) -> then.accept(null))
                .setNegativeButton("Cancel", null).show();
    }

    /** These game paths' list entries go (exact paths, as the list keeps them); nothing on the storage changes */
    private void removeEntries(List<String> gameDirs) {
        synchronized (Game.class) {
            List<Game> list = Game.load(this);
            list.removeIf(x -> gameDirs.contains(x.gameDir));
            Game.save(this, list);
        }
        refresh();
    }

    /**
     * The list entry of a game, made when it has none: a game that still needs its pack gets a card whose pack folder is the app's packs/&lt;id&gt;, where Prepare
     * and Import pack… put it (the card says "Needs preparing" and its button prepares). An existing entry of the same game (the same file, or the same title and
     * build: GameList.matches) is kept as it is
     */
    Game cardFor(File game, String id) {
        List<Game> list = Game.load(this);
        List<Integer> same = GameList.matches(list, id, game.getPath(), Game.key(game.getPath(), id), Game::key);
        if (!same.isEmpty()) return list.get(same.get(0));
        Profile p = Profile.of(id);
        Game g = Game.put(this, new Game(id, p == null ? id : p.name, game.getPath(), AppStorage.pack(this, id).getPath()));
        refresh();
        return g;
    }

    /** Prepare's "Use an existing pack…": the picked pack folder becomes the game's (addWithPack; remembered for this title like a pack picked in Folders) */
    void pickPackFor(File game, String id) {
        pendingGame = game;
        pendingId = id;
        pickFolder(PICK_PACK, "Pick the pack folder (the one with pack.tsv and shaders/)");
    }

    private boolean addWithPack(File game, String id, File packDir) { return addWithPack(game, id, packDir, null); }

    private boolean addWithPack(File game, String id, File packDir, List<String> replace) {
        String err = add(game, id, packDir, replace);
        if (err != null) { error(err); return false; }
        refresh();
        if (packDir.equals(pendingPackPick)) Folders.pickedPack(this, id, packDir.getPath());   // a pack folder the user picked is remembered for this game's next pick and updates
        String note = "";
        String lp = Pack.libraryProblem(packDir, id);
        if (lp != null) { note += " " + Pack.libraryText(packDir, id); android.util.Log.i("nxnative", id + ": added with " + packDir + ": " + lp); }   // PEANUTS: plain words in the toast; the folders in the log
        String name;
        try { name = Pack.read(packDir).name; } catch (IOException e) { name = id; }
        Toast.makeText(this, "Added " + (name.isEmpty() ? id : name) + "." + note, Toast.LENGTH_LONG).show();
        return true;
    }

    /**
     * The game into the list with this pack folder (Game.put: replacing the entries of the same file or the same title and build, and those in replace, which
     * the user chose to replace); null when added, else why not in a sentence
     */
    private String add(File game, String id, File packDir, List<String> replace) {
        Pack pack;
        try { pack = Pack.read(packDir); } catch (IOException e) { return e.getMessage(); }
        if (!pack.titleId.equals(id)) return "The pack is for " + pack.titleId + ", the game " + (Nup.isNup(game) ? ".nup" : "folder") + " holds " + id + ".";
        String why = Profile.missing(id, pack.name.isEmpty() ? null : pack.name);
        if (why != null) return why;
        if (Nup.isNup(game) || DumpLayout.Direct.is(game)) {   // PEANUTS: direct NSP/XCI has no romfs/ directory
            String romfs;
            try { romfs = pack.romfsPath(game); } catch (IOException e) { return game.getName() + " cannot be used: " + e.getMessage(); }
            if (romfs == null) return game.getName() + " has no " + pack.romfsSelector() + " with a RomFS (the pack is for version " + pack.version + ").";
        } else if (pack.romfs(game) == null) return "No RomFS in " + game + " (looked for " + pack.romfsRel + ", romfs/ and updates/<version>/romfs).";
        Game.put(this, new Game(id, pack.name.isEmpty() ? id : pack.name, game.getPath(), packDir.getPath()), replace);
        return null;
    }

    /** Remove from the list (the Manage sheet): says exactly what goes (the list entry) and what stays (the folders and the saves) */
    private void confirmRemove(Game g) {
        File save = Folders.save(this, g);
        if (CopyPlan.isCopy(AppStorage.root(this), g.gameDir)) { confirmRemoveCopy(g, save); return; }
        Ui.confirmDanger(this, "Remove " + g.name + "?",
                "Only the list entry goes. Your dump, its pack and your saves" + (save != null ? " (" + save.getPath() + ")" : "") + " stay on the phone; Add game brings it back.",
                "Remove", () -> {
                    List<Game> list = Game.load(this);
                    list.removeIf(x -> x.gameDir.equals(g.gameDir));
                    Game.save(this, list);
                    PickedNup.forget(this, new File(g.gameDir));   // a .nup used where it is: its read permission goes back (another entry of it keeps it)
                    refresh();
                });
    }

    /** A game copied into the app: Remove can take the copy too (it is the app's own, and only Remove can free its space short of uninstalling) */
    private void confirmRemoveCopy(Game g, File save) {
        Runnable drop = () -> { List<Game> list = Game.load(this); list.removeIf(x -> x.gameDir.equals(g.gameDir)); Game.save(this, list); refresh(); };
        new PadFocus.Builder(this).setTitle("Remove " + g.name + "?")
                .setMessage("This game is a copy in the app's storage (" + g.gameDir + "). Remove the list entry only, or delete the copy as well (it cannot be undone; "
                        + "your original dump, the pack and your saves" + (save != null ? " (" + save.getPath() + ")" : "") + " stay).")
                .setPositiveButton("Remove only", (d, w) -> drop.run())
                .setNeutralButton("Delete the copy", (d, w) -> Ui.confirmDanger(this, "Delete the copy?", "Deleted: " + g.gameDir + ". This cannot be undone.", "Delete", () -> {
                    drop.run();
                    if (!GameCopy.deleteCopy(this, new File(g.gameDir))) error("Not all of " + g.gameDir + " could be deleted.");
                }))
                .setNegativeButton("Cancel", null).show();
    }

    void launch(Game card) {
        final Game asked = card;   // PEANUTS: the card as asked for, before its edition switch: what Play without mods starts again (modsNotReady)
        if (needAccess(new File(card.gameDir))) return;
        if (Edition.on(this, card.titleId) && Edition.offered(card)) {   // the card's edition switch: program 1 of its set, as a game of its own (Edition.forPlay)
            Game e = Edition.forPlay(this, card);
            if (e == null) {
                Ui.explain(this, "No pack for the Switch 2 Edition yet", Edition.name(card) + " needs its own pack (its own code and shaders). Prepare it on a computer with "
                        + "scripts/pack_android.py --program 1 and put it in the app's packs/" + Edition.program1(new File(card.gameDir)) + ", or switch the edition back on the game's page.",
                        "Game: " + card.gameDir).setPositiveButton("OK", null).show();
                return;
            }
            card = e;
        }
        Game g0 = Folders.repack(this, card);   // a remembered pack folder that is gone: the usual search instead
        // PEANUTS begin: code mods that are on play from their own build's pack (dev.peanuts.settings.ModsSection), whatever started the game; off or deleted: the
        // normal pack. On and their build not ready (not made yet, or made by another version of the app): no start at all (issue #514: the game without its code
        // mods read the modded game's save and wrote over it at its start, before the first picture), but a question that says when the build is ready and offers
        // Play without mods after a warning (withoutMods: that one start of the normal pack)
        boolean plain = withoutMods.remove(g0.gameDir), notBuilt[] = {false};
        String modPack = dev.peanuts.settings.ModsSection.packToPlay(this, g0.titleId, g0.gameDir, g0.packDir, plain ? null : () -> notBuilt[0] = true);
        // ...and the same when the launcher's own check would refuse that pack (a variant built before the game was updated or rebuilt), in place of the "pack cannot
        // start" dialog, whose Prepare again makes the normal pack and never the variant
        Game gm = modPack == null || modPack.equals(g0.packDir) ? g0 : new Game(g0.titleId, g0.name, g0.gameDir, modPack, g0.used);
        boolean stale = false;
        if (gm != g0) {
            boolean refuse;
            boolean toVariant = dev.peanuts.build.ModdedBuild.isVariantPack(new File(gm.packDir));   // (not: the list named a variant and the Mods code gave the game's own pack back)
            try { refuse = PackCheck.blocking(this, Pack.read(new File(gm.packDir)), new File(gm.gameDir)) != null; } catch (IOException e) { refuse = true; }
            if (!refuse && toVariant && Pack.libraryProblem(new File(gm.packDir), gm.titleId) != null) refuse = true;   // no shader update of the game on a variant's folder (Ondevice.autoUpdate below): the Mods section rebuilds it
            if (refuse && toVariant) {
                gm = g0;
                stale = !plain;
            }
        }
        if (notBuilt[0] || stale) { modsNotReady(asked, gm, stale); return; }
        final Game g = gm;
        // PEANUTS end
        File saveGone = Folders.goneSave(this, g);
        if (saveGone != null) { Folders.saveGoneDialog(this, g, saveGone); return; }
        String gone = gone(g);
        if (gone != null) {
            Ui.explain(this, "Game file gone", GameFile.goneText(new File(g.gameDir).getName()), gone)
                    .setPositiveButton("Pick it again", (d, w) -> relink(g)).setNeutralButton("Remove", (d, w) -> confirmRemove(g)).setNegativeButton("Cancel", null).show();
            return;
        }
        String why = Profile.missing(g.titleId, g.name);
        if (why != null) { error(why); return; }
        if (SaveUi.busy(g.titleId)) { error("A save backup or restore of " + g.name + " is still working: Play waits for it."); return; }
        if (PackUi.busy(g.titleId)) { error("An export or import of " + g.name + "'s pack is still working: Play waits for it."); return; }
        File gd = new File(g.gameDir);
        boolean dump = Ondevice.isDump(gd);
        Runnable pickPack = () -> { pendingGame = gd; pendingId = g.titleId; pickFolder(PICK_PACK, "Pick the pack folder (the one with pack.tsv and shaders/)"); };
        Pack p;
        try {
            p = Pack.read(new File(g.packDir));
        } catch (IOException e) {
            if (dump) packProblem(g, "This game has no pack that can be used yet.", e.getMessage(), pickPack);
            else Ui.explain(this, "No pack for this game", "This game has no pack that can be used. the game page › Folders picks one.", e.getMessage() + "\nPack: " + g.packDir)
                    .setPositiveButton("OK", null).show();
            return;
        }
        // The pack's code must be of the game build in the folder (else the game crashes at once): a plain message, and Prepare again from the dump, instead of a
        // start that cannot work. A build this app has not been tested with (a pack made with Try anyway, or elsewhere) or another version's RomFS can still start:
        // Play anyway, after a warning
        String bad = PackCheck.blocking(this, p, gd);
        if (bad != null) {
            BuildCheck.Result b = BuildCheck.build(p, gd);
            boolean untested = p.unfinishedModule() == null && PackCheck.rewriting(this, p.dir, gd, p.titleId) == null
                    && (b.kind == BuildCheck.Kind.UNSUPPORTED || b.kind == BuildCheck.Kind.ROMFS);
            if (!untested) {
                int cut = bad.indexOf("\n\n");   // BuildCheck: the build IDs that differ follow the sentence
                packProblem(g, cut > 0 ? bad.substring(0, cut) : bad, cut > 0 ? bad.substring(cut + 2) : "", pickPack);
                return;
            }
            if (!playAnyway.contains(g.gameDir)) {
                Ui.explain(this, "Untested game version", b.message + "\n\n" + PrepareText.ANYWAY_WARNING, b.detail + "\nPack: " + g.packDir)
                        .setPositiveButton("Play anyway", (d, w) -> { playAnyway.add(g.gameDir); launch(g); })
                        .setNegativeButton("Cancel", null).show();
                return;
            }
            android.util.Log.w("nxnative", g.titleId + ": Play anyway: " + b.kind + ": " + b.detail);
        }
        // PEANUTS begin: an older app version's shaders that this version's tools upgrade in place (seconds, no game files: dev.peanuts.build.ShaderUpgradeUi)
        // are upgraded first, behind a short wait; then, or when there is nothing to upgrade or the upgrade cannot be made, the launch goes on as before
        if (dev.peanuts.build.ShaderUpgradeUi.before(this, g.titleId, new File(g.packDir), shaderInputs(g.titleId), true, () -> launchModShaders(g, gd, dump, pickPack))) return;
        launchModShaders(g, gd, dump, pickPack);
    }

    /** PEANUTS: the shaders the game's files mods bring, translated first where a mod has none for this app version yet (dev.peanuts.build.ModShadersUi); then launch's end */
    private void launchModShaders(Game g, File gd, boolean dump, Runnable pickPack) {
        if (isFinishing() || isDestroyed()) return;
        if (dev.peanuts.build.ModShadersUi.before(this, g.titleId, new File(g.packDir), dev.peanuts.build.NspDirect.gameHome(gd), true, () -> launchShaders(g, gd, dump, pickPack))) return;   // PEANUTS: the mods' home (beside direct/ for a direct NSP/XCI game)
        launchShaders(g, gd, dump, pickPack);
    }

    /** PEANUTS: the profile's shader inputs for the in-place shader upgrade (ShaderUpgradeUi: a library of other shader tables gets none), null without a profile */
    private static String shaderInputs(String titleId) { Profile p = Profile.of(titleId); return p == null ? null : p.shaderInputs; }

    /** PEANUTS: launch's end, from its shader check on (split off so that it can run after an in-place shader upgrade, ShaderUpgradeUi) */
    private void launchShaders(Game g, File gd, boolean dump, Runnable pickPack) {
        if (isFinishing() || isDestroyed()) return;   // PEANUTS: the launcher went while the shaders were upgraded
        // PEANUTS end
        // The host loads <pack>/shaders/v-<its DMSH_VK_CHAIN>/dmsh_vk.lib: without it the game runs but draws nothing. Say so, and offer to prepare the shaders
        // (a dump) or another pack folder
        String lp = Pack.libraryProblem(new File(g.packDir), g.titleId);
        if (lp != null && Pack.playableLibrary(new File(g.packDir), g.titleId) != null) {   // the older library plays while the update makes this version's (vka_shader.c lib_load)
            if (dump) Ondevice.autoUpdate(this, gd, new File(g.packDir), g.titleId);
            start(g);
            return;
        }
        if (lp != null && Pack.legacyLibrary(new File(g.packDir), g.titleId) != null) {   // made before versioned updates: never blocks Play, says so (the host warns in its log too)
            if (dump) Ondevice.autoUpdate(this, gd, new File(g.packDir), g.titleId);
            Toast.makeText(this, ShaderLibs.LEGACY_WARNING, Toast.LENGTH_LONG).show();
            start(g);
            return;
        }
        if (lp != null) {
            AlertDialog.Builder b = new PadFocus.Builder(this).setTitle("Shaders missing")
                    .setMessage((dump ? Ondevice.shadersText(new File(g.packDir), g.titleId) : "Without them the game draws nothing.")
                            + "\n\n" + lp)
                    .setNeutralButton("Pick pack folder", (d, w) -> pickPack.run()).setNegativeButton("Cancel", null);
            if (dump) b.setPositiveButton("Prepare", (d, w) -> Ondevice.prepare(this, gd, false));
            else b.setPositiveButton("Start anyway", (d, w) -> start(g));
            b.show();
            return;
        }
        start(g);
    }

    /** The games Play anyway was chosen for in this process (an untested game version): asked once per launcher start, not at every Play */
    private static final java.util.Set<String> playAnyway = new java.util.HashSet<>();

    // PEANUTS begin: Play while code mods are on and their build with mods is not ready (issue #514). The build is started when it is due (ModsSection.due, as
    // the game's page does), and the question says how far it is (ModsSection.waitText). Play without mods asks again, with the warning, and then starts the
    // normal pack once (withoutMods, by game folder: taken by that one start)
    private static final java.util.Set<String> withoutMods = new java.util.HashSet<>();

    private void modsNotReady(Game card, Game g, boolean stale) {
        dev.peanuts.settings.ModsSection.due(this, g.titleId, g.name, g.gameDir, g.packDir);
        Runnable plain = () -> Ui.confirmDanger(this, "Play without mods?", dev.peanuts.build.ModdedBuild.withoutModsWarning(g.name),
                "Play without mods", () -> { withoutMods.add(g.gameDir); launch(card); withoutMods.remove(g.gameDir); });   // removed again: a launch that stopped earlier (an access question) leaves no plain start for later
        if (dev.peanuts.settings.ModsSection.convertAsk(this, g.titleId, g.name, g.gameDir, g.packDir, plain)) return;   // a mod made for another version, which its mod kit converts
        new PadFocus.Builder(this).setTitle("The build with mods is not ready")
                .setMessage(dev.peanuts.settings.ModsSection.waitText(g.titleId, g.name, stale))
                .setPositiveButton("OK", null)
                .setNeutralButton("Play without mods", (d, w) -> plain.run())
                .show();
    }
    // PEANUTS end

    /** A pack that cannot run with this game folder: why (its technical part in Details), then Prepare again from the dump (the default), or another pack folder */
    private void packProblem(Game g, String why, String detail, Runnable pickPack) {
        File gd = new File(g.gameDir);
        boolean dump = Ondevice.isDump(gd);
        AlertDialog.Builder b = Ui.explain(this, "The pack cannot start this game", why + (dump ? "\n\nPrepare again rewrites the game's code from your dump (a few minutes; shaders are kept)." : ""),
                        (detail.isEmpty() ? "" : detail + "\n") + "Pack: " + g.packDir)
                .setNegativeButton("Cancel", null).setNeutralButton("Pick pack folder", (d, w) -> pickPack.run());
        if (dump) b.setPositiveButton("Prepare again", (d, w) -> Ondevice.prepare(this, gd, false));
        b.show();
    }

    private void start(Game g) {
        // PEANUTS begin: recommend Turnip before a system-driver launch, or warn before a known bad driver build's, each with a one-launch bypass.
        if (GpuDriver.launchesSystem(this, g.titleId) && Readiness.customDriversFit(Prefs.facts(this, Recommend.SYSTEM))) {   // only where a custom driver can load: a Mali, Xclipse or PowerVR GPU has its system driver alone
            new PadFocus.Builder(this).setTitle("Turnip recommended")
                    .setMessage("You're about to play with the system GPU driver. We recommend Turnip for better game compatibility and stability."
                            + (GpuDriver.selected(this, g.titleId) != null ? "\n\nAn extra driver setting is forcing the system driver. Change that setting to use your selected driver." : ""))
                    .setPositiveButton("Choose driver", (d, w) -> {
                        gameSettings(g);
                        dev.peanuts.ui.DriverActivity.openForGame(this, g.titleId, g.name);
                    })
                    .setNeutralButton("Play anyway", (d, w) -> startWithDriver(g))
                    .setNegativeButton("Cancel", null).show();
            return;
        }
        // A known bad build (KnownDrivers) on this GPU: asked at each start, the player decides
        KnownDrivers.Bad bad = GpuDriver.launchesSystem(this, g.titleId) ? null : GpuDriver.problem(this, GpuDriver.selected(this, g.titleId));
        if (bad != null) {
            new PadFocus.Builder(this).setTitle(KnownDrivers.NOTICE_TITLE)
                    .setMessage(KnownDrivers.notice(bad))
                    .setPositiveButton("Change driver", (d, w) -> {
                        gameSettings(g);
                        dev.peanuts.ui.DriverActivity.openForGame(this, g.titleId, g.name);
                    })
                    .setNeutralButton("Play anyway", (d, w) -> startWithDriver(g))
                    .setNegativeButton("Cancel", null).show();
            return;
        }
        startWithDriver(g);
        // PEANUTS end
    }

    private void startWithDriver(Game g) {   // PEANUTS: the existing launch continues after the driver choice
        startWithDriver(g, null);
    }

    /** switched: the start of oe::ExecuteProgram's next program (ProgramSwitchActivity.take), with its launch parameter, its user and the display of the program before */
    private void startWithDriver(Game g, ProgramSwitchActivity.Handoff switched) {
        Game.touch(this, g);   // the entry played last is the one kept if the list ever holds this game twice
        Intent intent = new Intent(this, GameActivity.class).putExtra("title_id", g.titleId).putExtra("name", g.name).putExtra("game", g.gameDir).putExtra("pack", g.packDir);
        if (getIntent().getBooleanExtra("no_pause", false) || switched != null && switched.noPause) intent.putExtra("no_pause", true);
        if (getIntent().getBooleanExtra("show_when_locked", false) || switched != null && switched.showWhenLocked) intent.putExtra("show_when_locked", true);   // PEANUTS: a test run over the lock screen (GameActivity, issue #198)
        if (switched != null) {
            intent.putExtra("oe_launch_param", switched.paramFile);
            if (switched.fromProgram >= 0) intent.putExtra("oe_prev_program", switched.fromProgram);   // PEANUTS: oe::GetPreviousProgramIndex
            if (switched.who != null) intent.putExtra(dev.peanuts.users.WhoPlays.EXTRA, switched.who);
        }
        // PEANUTS begin: the title ID the list holds for this game. A card whose edition switch is on starts program 1 as a game of its own (Edition.forPlay: another
        // title ID, the same game folder), which the list does not hold: a shortcut, the way back to the game and a control command's Play name the list's entry
        String listId = g.titleId;
        { boolean held = false; String byDir = null;
          for (Game x : Game.load(this)) { if (x.titleId.equalsIgnoreCase(g.titleId)) held = true; else if (x.gameDir.equals(g.gameDir) && byDir == null) byDir = x.titleId; }
          if (!held && byDir != null) listId = byDir; }
        if (!listId.equals(g.titleId)) intent.putExtra("peanuts_list_id", listId);
        // PEANUTS end
        dev.peanuts.ctl.Ctl.started(listId, g.gameDir, g.packDir);   // PEANUTS: a control command's Play learns that the game was started, and with which pack
        dev.peanuts.GameReturn.remember(this, listId, g.name, g.gameDir, g.packDir);   // PEANUTS: the app's icon goes back to this game while it runs (GameReturn)
        if (switched != null) {   // the next program on the display of the program before, else here
            int display = switched.display;
            if (display == android.view.Display.INVALID_DISPLAY || display == android.view.Display.DEFAULT_DISPLAY || !dev.peanuts.Screens.startOn(this, intent, display)) startActivity(intent);
            return;
        }
        dev.peanuts.Screens.startGame(this, intent);   // PEANUTS: Swap screens falls back to the current display if Android refuses the other one (#131)
    }

    /** The overlay's master switch and its items (Overlay.rows); the main screen's switch follows the master switch */
    private void overlayItems() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        Overlay.rows(this, box, null);
        dev.peanuts.overlay.HudSettings.rows(this, box);   // PEANUTS: overlay style and preset
        Ui.sheet(this, "Overlay", box).setPositiveButton("Done", null).setOnDismissListener(d -> refreshSettings()).show();
    }

    private String resLabel() { return Prefs.windowName(Prefs.window(this), true); }

    /** Game resolution: the window size the host gives the game (DM_WINDOW), from the next start */
    private void gameRes() {
        int i = Math.max(0, java.util.Arrays.asList(Prefs.WINDOWS).indexOf(Prefs.window(this)));
        new PadFocus.Builder(this).setTitle("Game resolution").setSingleChoiceItems(Prefs.WINDOW_NAMES, i, (d, w) -> { Prefs.window(this, Prefs.WINDOWS[w]); refreshSettings(); d.dismiss(); })
                .setNegativeButton("Cancel", null).show();
    }

    static String capLabel(int v) { return v < 0 ? "Default" : v == 0 ? "The game's own" : v + " fps"; }

    /** The frame rate cap the next start uses (Prefs.fpsCap, DM_FPS_TARGET); the in-game panel changes it while the game runs */
    private void fpsCap() {
        int cur = Prefs.fpsCap(this), n = Prefs.FPS_CAPS.length;
        String[] labels = new String[n + 1];
        labels[0] = capLabel(-1);
        int checked = 0;
        for (int k = 0; k < n; k++) {
            int v = Prefs.FPS_CAPS[k];
            labels[k + 1] = capLabel(v);
            if (v == cur) checked = k + 1;
        }
        new PadFocus.Builder(this).setTitle("Frame rate cap")
                .setSingleChoiceItems(labels, checked, (d, w) -> { Prefs.fpsCap(this, w == 0 ? -1 : Prefs.FPS_CAPS[w - 1]); refreshSettings(); d.dismiss(); })
                .setNegativeButton("Cancel", null).show();
    }

    /** Frame generation's settings and the Lossless.dll found (or a manual pick when it is in none of the known places) */
    private void frameGen() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        File dll = Lsfg.find(this);
        Lsfg.rows(this, box, Lsfg.note + (dll != null ? "" : ". Put it in Documents/Emulation/bios or Switch2, or pick it."), () -> {});
        Ui.add(box, Ui.small(this, "Ported from Eden (GPL-3.0-or-later). Lossless.dll is yours; it is never part of the app."), 10);
        Ui.sheet(this, "Frame generation", box).setPositiveButton("Done", null).setOnDismissListener(d -> refreshSettings())
                .setNeutralButton("Pick Lossless.dll", (d, w) -> {
                    Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
                    startActivityForResult(i, PICK_DLL);
                }).show();
    }

    private void shareLog() { shareLog((String) null); }

    /** The newest log of a game (titleId), or of any run (null) */
    private void shareLog(String titleId) {
        File log = LogProvider.newest(this, titleId);
        if (log == null) { error(titleId == null ? "No log yet." : "No log of this game yet."); return; }
        shareLog(log);
    }

    /** One log file */
    void shareLog(File log) { shareLog(log, null); }

    /** One log file, with its digest beside it when there is one (ExitWatch's notice: the log of the run that ended and LogDigest's text of it) */
    void shareLog(File log, File digest) {
        Uri uri = LogProvider.uri(log);
        Intent send;
        if (digest == null) send = new Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_STREAM, uri);
        else {
            Uri du = LogProvider.uri(digest);
            send = new Intent(Intent.ACTION_SEND_MULTIPLE).setType("text/plain").putParcelableArrayListExtra(Intent.EXTRA_STREAM, new ArrayList<>(List.of(uri, du)));
        }
        send.putExtra(Intent.EXTRA_SUBJECT, "nxnative log " + log.getName());
        ClipData clip = ClipData.newRawUri(log.getName(), uri);
        if (digest != null) clip.addItem(new ClipData.Item(LogProvider.uri(digest)));
        send.setClipData(clip);
        send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startActivity(Intent.createChooser(send, "Share " + log.getName()));
    }

    /** A web page (a rule's doc from ExitWatch's notice) in the phone's browser */
    void openLink(String url) {
        try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url))); }
        catch (android.content.ActivityNotFoundException e) { error("No app can open " + url); }
    }

    void error(String msg) { new PadFocus.Builder(this).setMessage(msg).setPositiveButton("OK", null).show(); }

    private static String padPanelLabel(int v) {
        return PadPanel.OPEN_NAMES[v] + ". By touch: swipe in from the left edge, or the right edge for the quick menu, or Back";   // PEANUTS: the in-game menus (InGamePanel)
    }
    private static String touchLabel(int m) { return m == TouchControls.MODE_AUTO ? "Auto: hidden while a controller is connected" : TouchControls.MODE_NAMES[m]; }
    private static String rotationLabel(boolean auto) { return auto ? "Automatic: the game follows the phone's rotation, portrait too" : "Landscape: the game window stays horizontal on a phone"; }
    /** A default's choice in Settings (no "Default" entry: this is the default) */
    private void pick(String title, String[] items, int cur, java.util.function.IntConsumer set) {
        new PadFocus.Builder(this).setTitle(title).setSingleChoiceItems(items, cur, (d, w) -> { set.accept(w); refreshSettings(); d.dismiss(); }).setNegativeButton("Cancel", null).show();
    }
}
