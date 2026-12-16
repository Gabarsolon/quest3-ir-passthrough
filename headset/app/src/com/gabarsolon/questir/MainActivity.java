package com.gabarsolon.questir;

import android.app.Activity;
import android.content.Context;
import android.os.Bundle;
import android.os.Handler;
import android.graphics.Color;
import android.view.View;
import android.widget.*;
import java.io.*;
import java.util.Locale;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/** Small controller UI. The root process owns IR, independently of this activity. */
public class MainActivity extends Activity {
    private static final String BASE = "/dev/quest3-ir-session/headset";
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final Handler handler = new Handler();
    private final AtomicBoolean busy = new AtomicBoolean();
    private TextView state, detail;
    private EditText brightness;
    private Spinner filter;
    private CheckBox display, aa;
    private boolean resumed;

    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL); layout.setPadding(40, 30, 40, 30);
        layout.setBackgroundColor(Color.rgb(22, 26, 32));
        ScrollView scroll = new ScrollView(this); scroll.addView(layout); setContentView(scroll);
        TextView title = label("Quest IR", 28); layout.addView(title);
        state = label("Checking headset controller…", 20); layout.addView(state);
        layout.addView(label("Temporary root must already be active. Reboot clears root and IR patches.\nYou can close this app after starting IR.", 15));
        layout.addView(label("Brightness (0–4)", 16));
        brightness = new EditText(this); brightness.setText("1.0"); brightness.setSingleLine(true);
        brightness.setTextColor(Color.WHITE); brightness.setInputType(8194); layout.addView(brightness);
        layout.addView(label("Reconstruction filter", 16));
        filter = new Spinner(this);
        ArrayAdapter<String> choices = new ArrayAdapter<>(this, android.R.layout.simple_spinner_dropdown_item,
                new String[]{"linear", "cubic", "sgsr"});
        filter.setAdapter(choices); layout.addView(filter);
        aa = new CheckBox(this); aa.setText("Edge anti-aliasing"); aa.setTextColor(Color.WHITE); layout.addView(aa);
        display = new CheckBox(this); display.setText("120 Hz display (camera remains about 60 FPS)");
        display.setTextColor(Color.WHITE); layout.addView(display);
        Button start = new Button(this); start.setText("Start IR"); layout.addView(start); start.setOnClickListener(v -> startIR());
        Button stop = new Button(this); stop.setText("Stop IR / restore RGB"); layout.addView(stop);
        stop.setOnClickListener(v -> task(() -> root(MainActivity.this, "if [ -x " + BASE + "/ir-headset ]; then " + BASE + "/ir-headset --stop; else echo 'IR is not staged'; fi")));
        Button setup = new Button(this); setup.setText("Root setup (one-time)"); layout.addView(setup);
        setup.setOnClickListener(v -> task(() -> {
            String path = AdbShell.writeBootstrap(MainActivity.this);
            return "One-time root authorization. While rooted, in Singularity's rooted terminal run:\n\n"
                 + "cat " + path + " >> /data/misc/adb/adb_keys\n\n"
                 + "Then press Start IR. The key persists across reboots; root itself must be re-enabled "
                 + "via Singularity each boot.";
        }));
        detail = label("Options apply to the next run. New binaries, frames and logs stay in RAM.", 14); layout.addView(detail);
    }

    private TextView label(String text, int size) {
        TextView view = new TextView(this); view.setText(text); view.setTextSize(size);
        view.setTextColor(Color.rgb(225, 233, 242)); view.setPadding(0, 10, 0, 12); return view;
    }
    private static String quote(String value) { return "'" + value.replace("'", "'\"'\"'") + "'"; }
    // Root channels, tried in order. A su daemon is preferred when present: "su" is
    // resolved on PATH (Magisk, installed through Singularity's built-in installer),
    // the absolute paths cover other temporary-root providers. su is tried first
    // (cheap, no socket; first call shows the Magisk Superuser grant prompt). When
    // no su is installed every attempt fails fast and the app falls through to the
    // ADB-TCP channel: FuguQuest/Singularity root makes adbd uid 0, so AdbShell
    // talks to adbd on 127.0.0.1:5555 with the bundled key listed in
    // /data/misc/adb/adb_keys (a file in /data, so it survives reboot).
    private static final String[] ROOT_HELPERS = {
        "su", "/system/bin/su", "/data/local/tmp/fugu/su", "/data/local/tmp/su"
    };
    private static final String NO_ROOT_MSG =
        "No root channel is active. Press Root Now in Singularity (FuguQuest), then reopen this app; "
        + "Quest IR runs its root commands through its bundled ADB key while root is live.";
    // Printed before the command runs, only by a uid 0 shell. Its presence shows the
    // channel granted root, so a nonzero exit after it is the command's own
    // failure and must be reported as such, not as a missing root channel.
    private static final String ROOT_MARKER = "QUESTIR_ROOT_OK";
    private static String withMarker(String command) {
        return "if [ \"$(id -u)\" = 0 ]; then echo " + ROOT_MARKER + "; else echo \"shell is uid $(id -u), not root\"; exit 1; fi; "
                + command;
    }
    /** Returns the command output, or throws CommandFailed after root was reached, IOException before. */
    private static String unwrap(String output, int exit) throws IOException {
        String text = output.trim();
        if (!text.startsWith(ROOT_MARKER)) {
            // The command never ran as root: su missing or denied, or adbd not uid 0.
            throw new IOException(text.isEmpty() ? "Temporary root is unavailable" : text);
        }
        text = text.substring(ROOT_MARKER.length()).trim();
        if (exit != 0) throw new CommandFailed(text.isEmpty() ? "Root command exited with " + exit : text);
        return text;
    }
    /** The root channel worked; the command itself failed. Never falls through to another channel. */
    static final class CommandFailed extends IOException {
        CommandFailed(String message) { super(message); }
    }
    static String root(Context context, String command) throws Exception {
        Exception suFailure = null;
        for (String helper : ROOT_HELPERS) {
            // bare "su" is resolved on PATH (Magisk); absolute helpers must exist.
            if (helper.contains("/") && !new File(helper).canExecute()) continue;
            try { return rootVia(helper, command); }
            catch (CommandFailed error) { throw error; }
            catch (Exception error) { suFailure = error; }
        }
        try {
            AdbShell.loadKey(context);
            AdbShell.Result result = AdbShell.exec(withMarker(command));
            return unwrap(result.stdout, result.exit);
        } catch (CommandFailed commandFailure) {
            throw commandFailure;
        } catch (Exception adbFailure) {
            String detail = adbFailure.getClass().getSimpleName() + ": " + adbFailure.getMessage();
            if (suFailure != null) detail += " | su: " + suFailure.getMessage();
            throw new IOException(NO_ROOT_MSG + " [" + detail + "]");
        }
    }
    private static String rootVia(String helper, String command) throws Exception {
        Process process = new ProcessBuilder(helper, "-c", withMarker(command))
                .redirectErrorStream(true).start();
        ByteArrayOutputStream output = new ByteArrayOutputStream();
        Thread reader = new Thread(() -> {
            try (InputStream input = process.getInputStream()) {
                byte[] block = new byte[4096]; int size;
                while ((size = input.read(block)) >= 0) output.write(block, 0, size);
            } catch (IOException ignored) { }
        });
        reader.setDaemon(true); reader.start();
        if (!process.waitFor(20, TimeUnit.SECONDS)) {
            process.destroyForcibly(); reader.join(1000); throw new IOException("Root command timed out");
        }
        reader.join(1000);
        return unwrap(output.toString("UTF-8"), process.exitValue());
    }
    private interface Job { String run() throws Exception; }
    private void task(Job job) {
        if (!busy.compareAndSet(false, true)) { detail.setText("Checking status; tap again in a moment."); return; }
        worker.execute(() -> {
            try { String result = job.run(); handler.post(() -> detail.setText(result)); }
            catch (Exception error) { handler.post(() -> detail.setText(error.getMessage())); }
            finally { busy.set(false); }
        });
    }
    private String stage(String name, String digest) {
        String path = BASE + "/" + name;
        return "if [ \"$(sha256sum " + path + " 2>/dev/null | cut -d' ' -f1)\" != " + quote(digest) + " ]; then "
                + "unzip -p " + quote(getApplicationInfo().sourceDir) + " assets/" + name + " > " + path + ".new"
                + " || { echo " + quote("Could not extract " + name + " from the app") + "; exit 1; }; "
                + "test \"$(sha256sum " + path + ".new | cut -d' ' -f1)\" = " + quote(digest)
                + " || { echo " + quote("Checksum mismatch for extracted " + name + "; reinstall the app") + "; exit 1; }; "
                + "chmod 0700 " + path + ".new && mv " + path + ".new " + path
                + " || { echo " + quote("Could not install " + name + " into " + BASE) + "; exit 1; }; fi; ";
    }
    private void startIR() {
        final double value;
        try { value = Double.parseDouble(brightness.getText().toString()); }
        catch (Exception error) { detail.setText("Enter brightness from 0 to 4."); return; }
        if (Double.isNaN(value) || Double.isInfinite(value) || value < 0 || value > 4) { detail.setText("Enter brightness from 0 to 4."); return; }
        String args = " --brightness " + String.format(Locale.ROOT, "%.5f", value)
                + " --filter " + quote(filter.getSelectedItem().toString())
                + (aa.isChecked() ? " --aa edge" : "") + (display.isChecked() ? " --display-refresh 120" : "");
        task(() -> {
            String command = "u=$(id -u); test \"$u\" = 0 || { echo \"Root shell runs as uid $u, not 0\"; exit 1; }; "
                    + "test \"$(stat -f -c %t /dev)\" = 1021994 || { echo 'Unsupported root environment: /dev is not tmpfs'; exit 1; }; "
                    + "b=$(getprop ro.build.version.incremental); test \"$b\" = 51154110174900520 || "
                    + "{ echo \"Unsupported Horizon OS build $b; Quest IR needs build 51154110174900520 (v79)\"; exit 1; }; "
                    + "if [ -x " + BASE + "/ir-headset ]; then "
                    + BASE + "/ir-headset --status | grep -q '\"status\":\"stopped\"' || { echo 'Stop the running controller before starting again'; exit 1; }; fi; "
                    + "mkdir -p " + BASE + " && chmod 0700 " + BASE + " || { echo " + quote("Could not create " + BASE) + "; exit 1; }; "
                    + stage("irfeed", BuildInfo.READER_SHA256) + stage("ir-headset", BuildInfo.CONTROLLER_SHA256)
                    + "TMPDIR=" + BASE + " setsid " + BASE + "/ir-headset" + args
                    + " </dev/null >" + BASE + "/controller.log 2>&1 &";
            root(MainActivity.this, command); return "Starting IR on the headset…";
        });
    }
    private final Runnable poll = new Runnable() {
        public void run() {
            if (!resumed) return;
            if (busy.compareAndSet(false, true)) worker.execute(() -> {
                try {
                    String text = root(MainActivity.this, "if [ -x " + BASE + "/ir-headset ]; then " + BASE + "/ir-headset --status; else echo '{\"status\":\"ready to stage\"}'; fi");
                    JSONObject obj = new JSONObject(text); String status = obj.optString("status", "Unknown");
                    handler.post(() -> state.setText(status));
                } catch (Exception error) { handler.post(() -> state.setText("Temporary root unavailable")); }
                finally { busy.set(false); }
            });
            handler.postDelayed(this, 3000);
        }
    };
    @Override public void onResume() { super.onResume(); resumed=true; handler.post(poll); }
    @Override public void onPause() { resumed=false; handler.removeCallbacks(poll); super.onPause(); }
    @Override public void onDestroy() { worker.shutdown(); super.onDestroy(); }
}
