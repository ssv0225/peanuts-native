package dev.nxnative.android;

/**
 * The launch-parameter byte source on the JVM (LaunchParam): actual ExecuteProgram bytes take precedence over a profile fallback, never both; "none", empty
 * or null is no parameter; previous program only 0..15. dm/tools/tests/test_android_program_switch.py runs it.
 */
public final class LaunchParamJvmTest {
    static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] a) {
        check(LaunchParam.select("/cache/actual.bin", "/cache/fallback.bin").equals("/cache/actual.bin"), "actual bytes win over the profile fallback");
        check(LaunchParam.select(null, "/cache/fallback.bin").equals("/cache/fallback.bin"), "fallback used when there are no actual bytes");
        check(LaunchParam.select("none", "/cache/fallback.bin").equals("/cache/fallback.bin"), "none is no actual bytes (fallback may follow)");
        check(LaunchParam.select("", "/cache/fallback.bin").equals("/cache/fallback.bin"), "empty actual path is no actual bytes");
        check(LaunchParam.select(null, null).equals("none") && LaunchParam.select("none", "none").equals("none"), "no source is none");
        check(LaunchParam.envLine("/cache/actual.bin").equals("DM_LAUNCH_PARAM=/cache/actual.bin"), "one DM_LAUNCH_PARAM file line");
        check(LaunchParam.envLine("none") == null && LaunchParam.envLine(null) == null && LaunchParam.envLine("") == null, "none gives no DM_LAUNCH_PARAM line");
        check(LaunchParam.prevEnv(0).equals("DM_PREV_PROGRAM=0") && LaunchParam.prevEnv(15).equals("DM_PREV_PROGRAM=15"), "previous program 0 and 15");
        check(LaunchParam.prevEnv(-1) == null && LaunchParam.prevEnv(16) == null, "previous program outside 0..15 is omitted");
        System.out.println("ok");
    }
}
