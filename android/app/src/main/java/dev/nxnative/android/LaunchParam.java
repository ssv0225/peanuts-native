package dev.nxnative.android;

/**
 * The launch-parameter byte source GameActivity gives the host: actual oe::ExecuteProgram bytes take precedence over a profile's fallback, and only the
 * selected file path is passed as DM_LAUNCH_PARAM (the host reads raw bytes and never parses launch_param syntax). "none", empty or null is no parameter.
 * No Android classes: LaunchParamJvmTest runs it on the JVM.
 */
final class LaunchParam {
    private LaunchParam() {}

    /** The selected parameter file path ("none" for no parameter): actual handoff bytes win over a profile fallback, never both */
    static String select(String actual, String fallback) {
        if (present(actual)) return actual;
        if (present(fallback)) return fallback;
        return "none";
    }

    private static boolean present(String file) {
        return file != null && !file.isEmpty() && !file.equals("none");
    }

    /** The DM_LAUNCH_PARAM line for the selected file, or null when "none" */
    static String envLine(String file) {
        return present(file) ? "DM_LAUNCH_PARAM=" + file : null;
    }

    /** The DM_PREV_PROGRAM line for a valid program index 0 to 15, else null */
    static String prevEnv(int previousProgram) {
        return previousProgram >= 0 && previousProgram < 16 ? "DM_PREV_PROGRAM=" + previousProgram : null;
    }
}
