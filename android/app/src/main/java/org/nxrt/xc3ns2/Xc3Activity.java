// XC3 NS2 Recomp Android activity. SDL's SDLActivity owns the window/input/audio Java glue; this subclass points the
// native libmain.so (xc3_boot.cpp) at the game data under the app's external files directory and exposes two test
// knobs through the launch Intent:
//   adb shell am start -n org.nxrt.xc3ns2/.Xc3Activity --es env "NXRT_NVN_MIRROR_CAPTURE=1,..."
//   adb shell am start -n org.nxrt.xc3ns2/.Xc3Activity --es args "--gfx headless --max-seconds 30"
// The environment values are set before SDLActivity.onCreate() starts SDLThread/libmain.so.
package org.nxrt.xc3ns2;

import android.content.Intent;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import org.libsdl.app.SDLActivity;

import java.io.File;

public class Xc3Activity extends SDLActivity {
    private static final String TAG = "Xc3Android";

    // dump/<package dir> -> dlc/<lowercase add-on id> symlink expected by nxrt's aoc service.
    private static final String[][] ADDONS = {
        {"010074f013263001", "01_addon_010074F013263001"},
        {"010074f013263002", "02_addon_010074F013263002"},
        {"010074f013263003", "03_addon_010074F013263003"},
        {"010074f013263004", "04_addon_010074F013263004"},
        {"010074f013263009", "05_addon_010074F013263009"},
    };

    // <external files>/xc3 by default. --es base <dir> points the activity at another data tree whose dump/run subtree
    // already exists (for bring-up: /data/local/tmp/xc3). Final installs use the external files directory.
    private File externalBase() {
        Intent it = getIntent();
        String b = it != null ? it.getStringExtra("base") : null;
        if (b != null && !b.isEmpty()) return new File(b);
        return new File(getExternalFilesDir(null), "xc3");
    }
    private File dumpDir() { return new File(externalBase(), "dump"); }
    private File runDir() { return new File(externalBase(), "run"); }

    private static void setenvDefault(String name, String value) throws ErrnoException {
        Os.setenv(name, value, false);   // do not replace an explicit test setting; applyIntentEnv runs later
    }

    private void setenv(String name, String value) throws ErrnoException {
        Os.setenv(name, value, true);
    }

    // Whether the launch Intent asks for the console's handheld operation mode ([am] operation_mode = handheld). The display
    // defaults depend on it (the 3D scene is left to the game in handheld, see prepareEnvironment), and the Intent is the only
    // place that says so before the native side reads the environment.
    private boolean intentWantsHandheld() {
        Intent it = getIntent();
        String env = it != null ? it.getStringExtra("env") : null;
        if (env == null) return false;
        for (String kv : env.trim().split("[,\\s]+")) {
            int eq = kv.indexOf('=');
            if (eq > 0 && kv.substring(0, eq).equals("NXRT_AM_OPERATION_MODE"))
                return kv.substring(eq + 1).trim().equalsIgnoreCase("handheld");
        }
        return false;
    }

    // A comma/space separated KEY=VALUE list from the launch Intent, like BOTWRecompAndroid's --es env.
    private void applyIntentEnv() {
        Intent it = getIntent();
        String env = it != null ? it.getStringExtra("env") : null;
        if (env == null || env.trim().isEmpty()) return;
        String name = null, value = null;
        try {
            for (String kv : env.trim().split("[,\\s]+")) {
                int eq = kv.indexOf('=');
                if (eq > 0) {
                    if (name != null) setenv(name, value);
                    name = kv.substring(0, eq);
                    value = kv.substring(eq + 1);
                } else if (name != null) {
                    value += "," + kv;
                }
            }
            if (name != null) setenv(name, value);
        } catch (ErrnoException e) {
            Log.e(TAG, "env extra: " + e);
        }
    }

    private void prepareEnvironment() {
        File base = externalBase();
        File dump = dumpDir();
        File run = runDir();
        run.mkdirs();
        new File(run, "save").mkdirs();
        new File(base, "shader_cache/spirv").mkdirs();
        // Saves and the pipeline cache must be writable even when the data tree is read-only (base override on
        // /data/local/tmp is shell_data_file: readable, not writable, for an untrusted app). Internal files always work.
        File appRun = new File(getFilesDir(), "run");
        appRun.mkdirs();
        new File(appRun, "save").mkdirs();

        // Internal app files can hold symlinks; the external FUSE dump cannot. nxrt's AOC service reads
        // <NXRT_AOC_DIR>/<hex id>/romfs, while the dump stores package directories named 0N_addon_<hex id>.
        File dlc;
        if (new File(base, "run/dlc").isDirectory()) {
            dlc = new File(base, "run/dlc");   // a pre-arranged tree (bring-up base override) already has the links
        } else {
            dlc = new File(getFilesDir(), "run/dlc");
            dlc.mkdirs();
            for (String[] addon : ADDONS) {
                File target = new File(dump, addon[1]);
                File link = new File(dlc, addon[0]);
                try {
                    Os.remove(link.getAbsolutePath());
                } catch (ErrnoException ignored) {
                    // not there yet
                }
                try {
                    Os.symlink(target.getAbsolutePath(), link.getAbsolutePath());
                } catch (ErrnoException e) {
                    Log.e(TAG, "dlc symlink " + link + " -> " + target + ": " + e);
                }
            }
        }

        try {
            setenvDefault("XC3_WORKDIR", run.getAbsolutePath());
            setenvDefault("NXRT_FS_ROMFS", new File(dump, "00_update_040074F013262001/program/1/romfs").getAbsolutePath());
            setenvDefault("NXRT_AOC_DIR", dlc.getAbsolutePath());
            setenvDefault("NXRT_NVN_SHADER_CACHE", new File(base, "shader_cache/spirv").getAbsolutePath());
            setenvDefault("NXRT_NVN_PIPELINE_CACHE", new File(appRun, "pipeline_cache.bin").getAbsolutePath());
            setenvDefault("NXRT_FS_SAVE_DIR", new File(appRun, "save").getAbsolutePath());
            File ini = new File(run, "nxrt.ini");
            if (ini.isFile()) setenvDefault("NXRT_INI", ini.getAbsolutePath());
            // Android PowerVR has no VK_EXT_external_memory_host: mirror_capture is the copy-only GPU path (every pool access
            // goes through a device-local copy populated by CPU uploads). pool_mirror_mb is explicit because the shared-memory
            // integrated-GPU default is 0; the 5.2 GiB of XC3 pools need room for whole-pool copies (6144 MiB covers the
            // mirror_capture 12 MiB chunk overlap too). Write-watch uses page protection on the VAMM pools (vamm_write_watch=0),
            // which works in an Android app (userfaultfd/pagemap are denied). present_ahead=0 for the first window bring-up.
            setenvDefault("NXRT_NVN_AUTO_PREPARE", "0");
            setenvDefault("NXRT_SCHED_RENDER_PLACE", "off");
            setenvDefault("NXRT_NVN_MIRROR_CAPTURE", "1");
            setenvDefault("NXRT_NVN_POOL_MIRROR_MB", "6144");
            // XC3's title/3D scene binds ranges larger than the default 32 MiB mirror granule (up to ~100 MiB): with the default
            // they escaped mirror_capture to the (unimportable) pool and every draw got the dummy buffer (black screen). A 256 MiB
            // granule (the import setting's maximum) with a 1024 MiB bind cap keeps those binds in the device-local mirror.
            setenvDefault("NXRT_NVN_POOL_IMPORT_GRANULE_MB", "256");
            setenvDefault("NXRT_NVN_MIRROR_BIND_MAX_MB", "1024");
            // The runtime reads shaders from the preload.pack by default; the exposure fix lives in the cache's .spv files
            // (android/shader_patches/53676352b864aaed.spv), so read the individual files instead of the prebuilt pack.
            setenvDefault("NXRT_NVN_SHADER_PACK", "0");
            // Output and 3D resolution defaults (2026-12-16). The output is 1080p in both modes: that is Switch 2's handheld
            // panel and the lowest output height this phone survives (1280x720/1600x720 are killed during the title-to-new-game
            // transition). The 3D scene then follows the mode, because the console itself does:
            //   - docked: the "performance" 50% preset (960x540; XC3's DLSS network refuses less than 0.5x). On the Pixel 10 Pro
            //     this raised the title from ~13 to ~19-25 fps and the opening from ~4.4 to ~7.5 fps.
            //   - handheld: `console`, the game's own dynamic resolution. The console's handheld mode runs ~468p internal,
            //     reconstructed to the 1080p panel; pinning the scene there instead made the guest rebuild its targets forever
            //     (8.9 GB footprint in 30 s, then Android kills the process) and fixed the scene at ~1/4 of the handheld output
            //     the game sizes for. In this mode the opening holds ~9 fps and the in-game field ~22 fps on the same phone.
            // Explicit NXRT_* env settings still override these.
            final boolean handheld = intentWantsHandheld();
            setenvDefault("NXRT_UPSCALE_RENDER_QUALITY", handheld ? "console" : "performance");
            setenvDefault("NXRT_AM_RESOLUTION", "1920x1080");
            setenvDefault("NXRT_MEMORY_VAMM_WRITE_WATCH", "0");
            setenvDefault("NXRT_NVN_PRESENT_AHEAD", "0");
            // PowerVR's driver crashes in vkCmdEndRendering2KHR when a transform-feedback pass is ended before any
            // stream-out draw (seen at the first 128x128 XFB pass, frame ~12). Stream-out draws then render without
            // their GPU-written particle/vertex output; set the env var to 1 to restore VK_EXT_transform_feedback.
            setenvDefault("NXRT_NVN_TRANSFORM_FEEDBACK", "0");
        } catch (ErrnoException e) {
            Log.e(TAG, "environment: " + e);
        }
        applyIntentEnv();
    }

    @Override
    protected void onCreate(Bundle state) {
        prepareEnvironment();
        setShowWhenLocked(true);
        setTurnScreenOn(true);
        super.onCreate(state);
    }

    @Override
    protected String[] getArguments() {
        File dump = dumpDir();
        File run = runDir();
        String[] base = {
            "--exefs", new File(dump, "00_update_040074F013262001/program/1/exefs").getAbsolutePath(),
            "--log", new File(run, "xc3_boot.log").getAbsolutePath(),
            "--gfx", "window",
        };
        Intent it = getIntent();
        String extra = it != null ? it.getStringExtra("args") : null;
        if (extra == null || extra.trim().isEmpty()) return base;
        // Append test arguments; xc3_boot parses flags last-wins, so an appended --gfx headless / --max-seconds N wins.
        String[] more = extra.trim().split("\\s+");
        String[] all = new String[base.length + more.length];
        System.arraycopy(base, 0, all, 0, base.length);
        System.arraycopy(more, 0, all, base.length, more.length);
        return all;
    }
}
