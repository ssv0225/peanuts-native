package dev.nxnative.android;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Process;
import android.view.Display;

import java.io.File;
import java.io.IOException;

/**
 * oe::ExecuteProgram's relay in the launcher's process (GameActivity.executeProgram starts it): a black screen while the game's :game process ends, then program
 * to_program of the same application in a new :game process, started by Home (launch), with the launch parameter file (GameActivity: DM_LAUNCH_PARAM). It must wait: the host starts once
 * per process and GameActivity is singleTask, so a start before the old process is gone would land in it. The program is the library's card of its title ID, else
 * program n of the card's dump folder or .nup (Edition.program). When it cannot start (no profile, no pack, a pack that does not fit), a dialog says why and offers the
 * application's program 0 again
 */
public final class ProgramSwitchActivity extends Activity {
    private static final String STATE_LAUNCHED = "launched";
    private boolean launched;   // the start went out; a recreation after that finishes instead of starting twice

    @Override protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        launched = saved != null && saved.getBoolean(STATE_LAUNCHED);
        if (launched) { finish(); return; }   // recreated after the start went out
        final Intent req = getIntent();
        new Thread(() -> runSwitch(req), "nx-prog-switch").start();
    }

    @Override protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putBoolean(STATE_LAUNCHED, launched);
    }

    private void runSwitch(Intent req) {
        int oldPid = req.getIntExtra("old_pid", 0), to = req.getIntExtra("to_program", 0);
        String cardId = req.getStringExtra("card_id"), gameDir = req.getStringExtra("game");
        // the old process: it exits by itself once the switch is taken (hle_oe.c, 1.5 s at most); killed after 1 s, given up after 3.5 s
        long t0 = System.currentTimeMillis();
        boolean killed = false;
        while (oldPid > 0 && ExitWatch.alive(this, oldPid)) {
            long ms = System.currentTimeMillis() - t0;
            if (!killed && ms >= 1000) { Process.killProcess(oldPid); killed = true; }
            if (ms >= 3500) break;
            try { Thread.sleep(25); } catch (InterruptedException e) { Thread.currentThread().interrupt(); break; }
        }
        Game card = null;
        for (Game g : Game.load(this)) if (g.titleId.equalsIgnoreCase(cardId) || card == null && g.gameDir.equals(gameDir)) card = g;
        if (card == null) { showError(req, null, "Cannot switch game", "The game is no longer on Home."); return; }
        Game target = Edition.program(this, card, to);
        if (target == null) { showError(req, card, "Cannot switch game", "Program " + to + " of " + card.name + " was not found, or it has no pack yet. Add its game files, then build it."); return; }
        String missing = Profile.missing(target.titleId, target.name);
        if (missing != null) { showError(req, card, "Not supported yet", missing); return; }
        // code mods (#514): the pack Play would take; never the plain pack in silence when the build with mods is not ready
        boolean[] notBuilt = {false};
        String modPack = dev.peanuts.settings.ModsSection.packToPlay(this, target.titleId, target.gameDir, target.packDir, () -> notBuilt[0] = true);
        if (!notBuilt[0] && modPack != null && !modPack.equals(target.packDir)) target = new Game(target.titleId, target.name, target.gameDir, modPack, target.used);
        if (notBuilt[0]) { showError(req, card, "The build with mods is not ready", target.name + " has code mods on and their build is not ready. Open its Game settings to build it or turn the mods off."); return; }
        String problem;
        try {
            File game = new File(target.gameDir), packDir = new File(target.packDir);
            Pack p = Pack.read(packDir);
            problem = PackCheck.blocking(this, p, game);
            if (problem == null && Pack.playableLibrary(packDir, target.titleId) == null) problem = Pack.libraryProblem(packDir, target.titleId);
        } catch (IOException e) {
            problem = e.getMessage();
        }
        if (problem != null) { showError(req, card, "Cannot start " + target.name, problem); return; }
        gameEnv(target);
        final Game c = card, t = target;
        runOnUiThread(() -> launch(req, c, t, req.getStringExtra("param_file")));
    }

    /**
     * The program's own env lines, which Play from the library writes before a start (dev.peanuts.ui.Library.play, FontGate.refusal): the shared fonts, the Miis
     * and the users' pictures, and PN_BUILD_ID. PN_BUILD_ID only when the game files are this program's own (a .nup of program n): program n of the card's dump
     * folder would get program 0's build ID
     */
    private void gameEnv(Game target) {
        File game = new File(target.gameDir);
        try {
            if (target.titleId.equalsIgnoreCase(Pack.titleIdOf(game))) dev.peanuts.build.GameEnv.ensureBuildId(this, target.titleId, game);
        } catch (IOException e) {
            android.util.Log.w("nxnative", "ExecuteProgram: no PN_BUILD_ID for " + target.titleId + ": " + e.getMessage());
        }
        dev.peanuts.build.GameEnv.ensureDefaults(this, target.titleId);
    }

    /**
     * The checked start goes to Home, which starts it as Play does (MainActivity.startWithDriver, the one start of a player's pack besides FrontendLaunch.play). Home
     * is exported: it takes the start only with this one-time token (take), never from the intent's own extras
     */
    private void launch(Intent req, Game card, Game target, String paramFile) {
        if (isFinishing() || isDestroyed() || launched) return;
        Handoff start = new Handoff(java.util.UUID.randomUUID().toString(), target, paramFile != null ? paramFile : "none",
                req.getStringExtra(dev.peanuts.users.WhoPlays.EXTRA), req.getIntExtra("display_id", Display.INVALID_DISPLAY),
                req.getBooleanExtra("no_pause", false), req.getBooleanExtra("show_when_locked", false), req.getIntExtra("from_program", -1));
        launched = true;
        handed.set(start);
        try {
            startActivity(new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_NO_ANIMATION).putExtra(TOKEN, start.token));
        } catch (RuntimeException e) {
            handed.compareAndSet(start, null);
            launched = false;
            if (paramFile != null && !paramFile.isEmpty() && !paramFile.equals("none")) new File(paramFile).delete();
            android.util.Log.w("nxnative", "ExecuteProgram: cannot start the launcher", e);
            showError(req, card, "Cannot switch game", "Android refused to open the launcher: " + e.getMessage());
            return;
        }
        finish();
        overridePendingTransition(0, 0);
    }

    /** A start the relay checked, for Home (take): the program, its launch parameter file ("none": no parameter), the user, the display of the program before */
    static final class Handoff {
        final String token, paramFile, who;
        final Game game;
        final int display;
        final boolean noPause, showWhenLocked;
        final int fromProgram;   // PEANUTS: the program that asked (oe::GetPreviousProgramIndex, DM_PREV_PROGRAM), -1 unknown

        Handoff(String token, Game game, String paramFile, String who, int display, boolean noPause, boolean showWhenLocked, int fromProgram) {
            this.token = token; this.game = game; this.paramFile = paramFile; this.who = who; this.display = display; this.noPause = noPause; this.showWhenLocked = showWhenLocked;
            this.fromProgram = fromProgram;
        }
    }

    private static final String TOKEN = "program_switch";
    private static final java.util.concurrent.atomic.AtomicReference<Handoff> handed = new java.util.concurrent.atomic.AtomicReference<>();

    /** Home's side (MainActivity.fromIntent): the start launch handed over when i carries its token, once; else null */
    static Handoff take(Intent i) {
        String token = i == null ? null : i.getStringExtra(TOKEN);
        Handoff start = handed.get();
        if (token == null || start == null || !token.equals(start.token) || !handed.compareAndSet(start, null)) return null;
        return start;
    }

    private void showError(Intent req, Game card, String title, String message) {
        int to = req.getIntExtra("to_program", 0);
        Game menu = card == null || to == 0 ? null : Edition.program(this, card, 0);
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed()) return;
            dev.peanuts.ui.Sheet b = new dev.peanuts.ui.Sheet(this).setTitle(title).setMessage(message).setCancelable(false)
                    .setNegativeButton("Close", (d, w) -> finish());
            if (menu != null && Profile.missing(menu.titleId, menu.name) == null) b.setPositiveButton("Return to " + menu.name, (d, w) -> launch(req, card, menu, null));
            b.show();
        });
    }
}
