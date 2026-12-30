package com.gabarsolon.questir;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.os.Handler;
import android.graphics.Color;
import android.view.View;
import android.widget.*;
import java.io.*;
import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/** Small controller UI. The root process owns IR, independently of this activity. */
public class MainActivity extends Activity {
    private static final String BASE = "/dev/quest3-ir-session/headset";
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final Handler handler = new Handler();
    private final AtomicBoolean busy = new AtomicBoolean();     // a status poll or a live setting is running
    private final AtomicBoolean acting = new AtomicBoolean();   // a button's action is queued or running
    private TextView state, detail;
    private SeekBar brightness, colourBrightness, colourTexture, colourDetail;
    private static final String[] LEVELS = {"off", "low", "medium", "high"};
    private boolean removeDots = false;  // full-size colour: average the dot pattern away (softer)
    private int colourDenoise = 0, colourNoise = 0, colourTemporal = 0;  // full-size colour denoisers: LEVELS
    private TextView brightnessLabel, colourLabel;
    private Spinner look;
    private ColourPicker picker;
    /* Colour looks as in the VaM DLSS Companion; the last one shows the picker. */
    private static final String[] LOOK_NAMES = {"Camera's grey", "Night vision (green)", "Amber", "Cold blue", "Sepia", "Heat", "Custom colour"};
    private static final String[] LOOK_VALUES = {"grey", "night", "amber", "blue", "sepia", "heat", null};
    private Spinner filter, denoise;
    private CheckBox display, aa, match, fineLooks, colourFrames;
    private boolean resumed;
    private SharedPreferences settings;
    private String lastSetupLine = "", lastFirmwareLine = "";
    private String lastStatus = "Checking headset controller…";
    /* Loading: a spinner and the time in the status bar, everything below disabled. */
    private static final long SCRIPT_LIMIT_MS = 300000, START_LIMIT_MS = 90000;  // then the buttons come back
    private ProgressBar spinner;
    private LinearLayout columns;
    private Button pictureButton;
    private TextView heat;
    private Button refreshRate;
    /* The colour modes: name, the camera setup it runs on (ir1280.sh), button text. Two modes on
     * one setup change over live; any other change restarts the sensors. */
    private static final String[][] MODES = {
            {"new", "colour-chip", "Full-size colour, NEW (colour from the camera chip)"},
            {"grey", "colour-chip", "Full-size black and white (less GPU work than NEW)"},
            {"old", "colour-raw", "Full-size colour, OLD (all worked out by the GPU)"},
            {"pink", "colour-raw", "Full-size pink view (camera image as it is, least GPU work)"},
            {"normal", "colour-normal", "Normal colour (2328×1748, stock)"}};
    private final Button[] modeButtons = new Button[MODES.length];
    private String mode = "";  // the full-size mode that runs, from the status poll; empty = none
    /* The settings below the mode buttons, each with the modes it does something in. */
    private final java.util.Map<View, String> modeViews = new java.util.LinkedHashMap<>();
    private String remoteJob;            // what the headset is busy with, from the status poll; null = nothing
    private boolean remoteScript;        // a script does it (else the controller is starting or stopping)
    private long loadingSince, holdUntil;
    private boolean loading, overdue, polled;

    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        settings = getSharedPreferences("settings", MODE_PRIVATE);
        /* A status bar across the top, always in view, then two columns so everything
         * fits the panel: IR passthrough on the left; colour passthrough, camera
         * firmware and root on the right. Each column scrolls, with a visible
         * scrollbar and a hint while something is hidden below. */
        LinearLayout outer = new LinearLayout(this);
        outer.setOrientation(LinearLayout.VERTICAL); outer.setBackgroundColor(Color.rgb(22, 26, 32));
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.VERTICAL); header.setPadding(36, 12, 36, 8);
        header.setBackgroundColor(Color.rgb(32, 38, 48));
        outer.addView(header);
        LinearLayout titleRow = new LinearLayout(this); titleRow.setOrientation(LinearLayout.HORIZONTAL);
        titleRow.addView(label("Quest IR", 26));
        spinner = new ProgressBar(this); spinner.setVisibility(View.INVISIBLE);
        LinearLayout.LayoutParams place = new LinearLayout.LayoutParams(48, 48);
        place.gravity = android.view.Gravity.CENTER_VERTICAL; place.leftMargin = 40; titleRow.addView(spinner, place);
        state = label(lastStatus, 20); state.setPadding(20, 16, 0, 12);
        state.setSingleLine(true); state.setEllipsize(android.text.TextUtils.TruncateAt.END); titleRow.addView(state);
        header.addView(titleRow);
        detail = label("Temporary root must be active (Singularity: Root Now). A reboot clears root and every camera "
                + "patch; the camera firmware stays. You can close this app after starting IR or colour.", 15);
        detail.setTextColor(Color.rgb(170, 220, 255)); detail.setMaxLines(5);
        detail.setEllipsize(android.text.TextUtils.TruncateAt.END); header.addView(detail);
        heat = label("", 16); heat.setPadding(20, 16, 20, 12); titleRow.addView(heat);
        Button view = new Button(this); view.setText("Take a picture");
        LinearLayout.LayoutParams corner = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        corner.gravity = android.view.Gravity.CENTER_VERTICAL; state.setLayoutParams(new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        titleRow.addView(view, corner); view.setOnClickListener(v -> takePicture()); pictureButton = view;
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.HORIZONTAL); columns = root;
        outer.addView(root, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1));
        LinearLayout layout = column(root), right = column(root);
        setContentView(outer);

        layout.addView(section("IR passthrough (front cameras)"));
        Button start = new Button(this); start.setText("Start IR"); layout.addView(start); start.setOnClickListener(v -> startIR());
        Button stop = new Button(this); stop.setText("Stop IR / colour decoder (back to the camera image)"); layout.addView(stop);
        stop.setOnClickListener(v -> task(() -> root(MainActivity.this, "if [ -x " + BASE + "/ir-headset ]; then " + BASE + "/ir-headset --stop; else echo 'Nothing is running'; fi")));
        Button full = new Button(this); full.setText("Full-res setup (1280×1024, once after each reboot)"); layout.addView(full);
        full.setOnClickListener(v -> setupFullResolution());
        layout.addView(label("Full-res setup needs the camera firmware (right column). Without it IR runs at 640×512.", 14));
        layout.addView(section("IR options"));
        int savedBrightness = Math.max(0, Math.min(400, settings.getInt("brightness", 100)));
        brightnessLabel = label(String.format(Locale.ROOT, "Brightness: %.2f", savedBrightness / 100.0), 16); layout.addView(brightnessLabel);
        /* 0.00 to 4.00 in steps of 0.01. */
        brightness = new SeekBar(this); brightness.setMax(400); brightness.setProgress(savedBrightness);
        brightness.setPadding(30, 24, 30, 24); layout.addView(brightness);
        layout.addView(label("Reconstruction filter", 16));
        filter = new Spinner(this);
        ArrayAdapter<String> choices = new ArrayAdapter<>(this, android.R.layout.simple_spinner_dropdown_item,
                new String[]{"linear", "cubic", "sgsr"});
        filter.setAdapter(choices); layout.addView(filter);
        select(filter, settings.getString("filter", "linear"));
        layout.addView(label("Colour look", 16));
        look = new Spinner(this);
        look.setAdapter(new ArrayAdapter<>(this, android.R.layout.simple_spinner_dropdown_item, LOOK_NAMES));
        layout.addView(look);
        colourLabel = label("", 14); layout.addView(colourLabel);
        look.setSelection(Math.max(0, Math.min(LOOK_NAMES.length - 1, settings.getInt("look", 0))), false);
        picker = new ColourPicker(this); picker.setColour(settings.getInt("colour", Color.rgb(255, 77, 153)));
        picker.setPadding(0, 10, 0, 10); layout.addView(picker);
        picker.setListener((rgb, fromUser) -> { showLook(); if (fromUser) live("look", lookValue()); });
        look.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            private boolean first = true;
            @Override public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                showLook();
                if (first) { first = false; return; }
                live("look", lookValue());
            }
            @Override public void onNothingSelected(AdapterView<?> parent) { }
        });
        showLook();
        layout.addView(label("Denoise", 16));
        denoise = new Spinner(this);
        denoise.setAdapter(new ArrayAdapter<>(this, android.R.layout.simple_spinner_dropdown_item,
                new String[]{"off", "low", "medium", "high"}));
        layout.addView(denoise);
        select(denoise, settings.getString("denoise", "off"));
        match = new CheckBox(this); match.setText("Even out frame brightness (removes shimmer)"); match.setChecked(settings.getBoolean("match", true));
        match.setTextColor(Color.WHITE); layout.addView(match);
        fineLooks = new CheckBox(this); fineLooks.setText("Finer colour for the looks (more GPU work; full-res IR)"); fineLooks.setChecked(settings.getBoolean("fineLooks", true));
        fineLooks.setTextColor(Color.WHITE); layout.addView(fineLooks);
        aa = new CheckBox(this); aa.setText("Edge anti-aliasing"); aa.setChecked(settings.getBoolean("aa", false));
        aa.setTextColor(Color.WHITE); layout.addView(aa);
        display = new CheckBox(this); display.setText("120 Hz display (camera remains about 60 FPS)");
        display.setChecked(settings.getBoolean("display120", false));
        display.setTextColor(Color.WHITE); layout.addView(display);
        layout.addView(label("While IR runs, every option changes at once; only anti-aliasing restarts IR (a few seconds of normal passthrough).", 14));
        denoise.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            private boolean first = true;
            @Override public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                if (first) { first = false; return; }
                live("denoise", parent.getItemAtPosition(position).toString());
            }
            @Override public void onNothingSelected(AdapterView<?> parent) { }
        });
        fineLooks.setOnCheckedChangeListener((box, checked) -> live("fine-looks", checked ? "on" : "off"));
        match.setOnCheckedChangeListener((box, checked) -> live("match", checked ? "on" : "off"));
        brightness.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                brightnessLabel.setText(String.format(Locale.ROOT, "Brightness: %.2f", progress / 100.0));
                if (fromUser) live("brightness", String.format(Locale.ROOT, "%.2f", progress / 100.0));
            }
            @Override public void onStartTrackingTouch(SeekBar bar) { }
            @Override public void onStopTrackingTouch(SeekBar bar) { }
        });
        filter.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            private boolean first = true;
            @Override public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                if (first) { first = false; return; }
                live("filter", parent.getItemAtPosition(position).toString());
            }
            @Override public void onNothingSelected(AdapterView<?> parent) { }
        });
        display.setOnCheckedChangeListener((box, checked) -> live("refresh", checked ? "120" : "0"));
        aa.setOnCheckedChangeListener((box, checked) -> restartIfRunning());
        layout = right;
        layout.addView(section("Colour passthrough (RGB cameras)"));
        for (int i = 0; i < MODES.length; i++) {
            String[] entry = MODES[i];
            modeButtons[i] = new Button(this); layout.addView(modeButtons[i]);
            modeButtons[i].setOnClickListener(v -> switchColour(entry));
        }
        TextView noSettings = label("Sliders for a full-size mode appear here while it runs.", 14);
        layout.addView(noSettings); modeViews.put(noSettings, "none pink");
        int savedColourBrightness = Math.max(100, Math.min(400, settings.getInt("colourLevel", 100)));
        TextView colourBrightnessLabel = label(String.format(Locale.ROOT, "Brightness: %.2f (1.00 = like normal colour)", savedColourBrightness / 100.0), 16);
        layout.addView(colourBrightnessLabel);
        /* 1.00 (the camera's own levels) to 4.00; applies live while full-size colour runs. */
        colourBrightness = new SeekBar(this); colourBrightness.setMax(300); colourBrightness.setProgress(savedColourBrightness - 100);
        colourBrightness.setPadding(30, 24, 30, 24); layout.addView(colourBrightness);
        colourBrightness.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                colourBrightnessLabel.setText(String.format(Locale.ROOT, "Brightness: %.2f (1.00 = like normal colour)", (progress + 100) / 100.0));
            }
            @Override public void onStartTrackingTouch(SeekBar bar) { }
            @Override public void onStopTrackingTouch(SeekBar bar) { saveSettings(); applyColourSettings(); }
        });
        /* Fine detail the NEW mode keeps although it may be noise (chipTexture, 0.5 = 100 %); applies live. */
        int savedTexture = Math.max(0, Math.min(100, settings.getInt("colourTexture", 100)));
        TextView colourTextureLabel = label("Texture: " + savedTexture + " % (lower = smoother, less grain)", 16);
        layout.addView(colourTextureLabel);
        colourTexture = new SeekBar(this); colourTexture.setMax(100); colourTexture.setProgress(savedTexture);
        colourTexture.setPadding(30, 24, 30, 24); layout.addView(colourTexture);
        colourTexture.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                colourTextureLabel.setText("Texture: " + progress + " % (lower = smoother, less grain)");
            }
            @Override public void onStartTrackingTouch(SeekBar bar) { }
            @Override public void onStopTrackingTouch(SeekBar bar) { saveSettings(); applyColourSettings(); }
        });
        /* Strength of the raw frames' fine detail in the NEW mode (chipDetail, in tenths); applies live. */
        int savedDetail = Math.max(0, Math.min(30, settings.getInt("colourDetail", 28)));
        TextView colourDetailLabel = label(detailText(savedDetail), 16);
        layout.addView(colourDetailLabel);
        colourDetail = new SeekBar(this); colourDetail.setMax(30); colourDetail.setProgress(savedDetail);
        colourDetail.setPadding(30, 24, 30, 24); layout.addView(colourDetail);
        colourDetail.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) { colourDetailLabel.setText(detailText(progress)); }
            @Override public void onStartTrackingTouch(SeekBar bar) { }
            @Override public void onStopTrackingTouch(SeekBar bar) { saveSettings(); applyColourSettings(); }
        });
        /* Colour detail from several frames (frames in colour.json); applies live. */
        colourFrames = new CheckBox(this); colourFrames.setText("Sharper colour from several frames (middle of the view; more GPU work)");
        colourFrames.setChecked(settings.getBoolean("colourFrames", false)); layout.addView(colourFrames);
        colourFrames.setOnCheckedChangeListener((box, on) -> { saveSettings(); applyColourSettings(); });
        /* Full-size colour denoisers, each off/low/medium/high; they apply live. */
        colourDenoise = Math.max(0, Math.min(3, settings.getInt("grain", 2)));
        colourNoise = Math.max(0, Math.min(3, settings.getInt("speckle", 2)));
        colourTemporal = Math.max(0, Math.min(3, settings.getInt("temporalDenoise", 0)));
        Button denoise = new Button(this); layout.addView(denoise);
        denoise.setText("Grain denoise: " + LEVELS[colourDenoise]);
        denoise.setOnClickListener(v -> {
            colourDenoise = (colourDenoise + 1) % 4;
            denoise.setText("Grain denoise: " + LEVELS[colourDenoise]);
            saveSettings(); applyColourSettings();
        });
        Button chroma = new Button(this); layout.addView(chroma);
        chroma.setText("Colour speckle smoothing: " + LEVELS[colourNoise]);
        chroma.setOnClickListener(v -> {
            colourNoise = (colourNoise + 1) % 4;
            chroma.setText("Colour speckle smoothing: " + LEVELS[colourNoise]);
            saveSettings(); applyColourSettings();
        });
        Button temporal = new Button(this); layout.addView(temporal);
        temporal.setText("Temporal denoise (still scenes): " + LEVELS[colourTemporal]);
        temporal.setOnClickListener(v -> {
            colourTemporal = (colourTemporal + 1) % 4;
            temporal.setText("Temporal denoise (still scenes): " + LEVELS[colourTemporal]);
            saveSettings(); applyColourSettings();
        });
        removeDots = settings.getBoolean("removeDots", false);
        Button dots = new Button(this); layout.addView(dots);
        dots.setText("Remove dots (softer picture): " + (removeDots ? "on" : "off"));
        dots.setOnClickListener(v -> {
            removeDots = !removeDots;
            dots.setText("Remove dots (softer picture): " + (removeDots ? "on" : "off"));
            saveSettings(); applyColourSettings();
        });
        for (View each : new View[] {colourBrightnessLabel, colourBrightness}) modeViews.put(each, "new grey old");
        for (View each : new View[] {colourTextureLabel, colourTexture, colourDetailLabel, colourDetail}) modeViews.put(each, "new grey");
        for (View each : new View[] {denoise, chroma, temporal}) modeViews.put(each, "new old");
        modeViews.put(dots, "old");
        modeViews.put(colourFrames, "new");
        showMode("");
        refreshRate = new Button(this); layout.addView(refreshRate);
        showRefreshRate("");
        refreshRate.setOnClickListener(v -> cycleRefreshRate());
        layout.addView(label("NEW: the camera chip makes the colour and only fine detail comes from the full-size frames; no "
                + "pink, hardly any dots, less GPU load. OLD: the GPU makes everything from the full-size frames. "
                + "Pink view: the camera's own image, sharp but with the wrong colours. Black and white: NEW without colour and denoisers. "
                + "NEW and black and white change over at once, and so do OLD and pink. "
                + "All show 4160×3120 at 25 fps. Full size needs the camera firmware below. Every other switch restarts the sensors: the view goes dark "
                + "for about a minute. Brightness 1.00 looks like normal colour; higher also "
                + "shows more grain. Grain denoise smooths fine grain; colour speckle smoothing "
                + "removes coloured dots; temporal denoise averages frames where nothing moves (it can leave "
                + "faint trails behind moving things); remove dots clears the fine grid on coloured things but softens "
                + "the picture a little. Refresh rate: of the display, until the headset restarts; "
                + "lower is cooler, the cameras stay at 24-25 pictures a second (60 Hz does not work on this headset).", 14));
        layout.addView(section("Camera firmware (once per headset)"));
        Button flashMcu = new Button(this); flashMcu.setText("Flash camera firmware (1280×1024 IR + full-size colour)"); layout.addView(flashMcu);
        flashMcu.setOnClickListener(v -> confirmFirmware(true));
        Button restoreMcu = new Button(this); restoreMcu.setText("Restore stock camera firmware"); layout.addView(restoreMcu);
        restoreMcu.setOnClickListener(v -> confirmFirmware(false));
        layout.addView(label("The firmware stays after reboots. With it the cameras start like stock, so tracking works "
                + "after every boot; it adds the switches Full-res setup and full-size colour use.", 14));
        layout.addView(section("Root"));
        Button setup = new Button(this); setup.setText("Root setup (one-time)"); layout.addView(setup);
        setup.setOnClickListener(v -> task(() -> {
            String path = AdbShell.writeBootstrap(MainActivity.this);
            return "One-time root authorization. While rooted, in Singularity's rooted terminal run:\n\n"
                 + "cat " + path + " >> /data/misc/adb/adb_keys\n\n"
                 + "Then press Start IR. The key persists across reboots; root itself must be re-enabled "
                 + "via Singularity each boot.";
        }));
        layout.addView(label("Only needed once per install: it lets this app use Singularity's root. Root itself "
                + "must be switched on again (Root Now) after every reboot.", 14));
    }

    /** A scrolling column in parent: always-visible scrollbar, plus a hint shown while content is hidden below. */
    private LinearLayout column(LinearLayout parent) {
        LinearLayout frame = new LinearLayout(this);
        frame.setOrientation(LinearLayout.VERTICAL);
        parent.addView(frame, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1));
        ScrollView scroll = new ScrollView(this);
        scroll.setScrollbarFadingEnabled(false); scroll.setVerticalScrollBarEnabled(true);
        scroll.setScrollBarStyle(View.SCROLLBARS_OUTSIDE_INSET);
        scroll.setVerticalFadingEdgeEnabled(true); scroll.setFadingEdgeLength(80);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL); content.setPadding(36, 24, 36, 24);
        scroll.addView(content);
        frame.addView(scroll, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1));
        TextView more = label("▼  scroll down for more", 16);
        more.setGravity(android.view.Gravity.CENTER); more.setTextColor(Color.rgb(255, 210, 90));
        more.setBackgroundColor(Color.rgb(40, 46, 56)); more.setPadding(0, 10, 0, 10);
        frame.addView(more);
        Runnable update = () -> more.setVisibility(scroll.canScrollVertically(1) ? View.VISIBLE : View.GONE);
        scroll.setOnScrollChangeListener((v, x, y, oldX, oldY) -> update.run());
        scroll.getViewTreeObserver().addOnGlobalLayoutListener(update::run);
        return content;
    }

    private TextView section(String text) {
        TextView view = label(text, 21); view.setTextColor(Color.rgb(255, 210, 90)); view.setPadding(0, 28, 0, 6); return view;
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
            throw new NotRoot(text.isEmpty() ? "Temporary root is unavailable" : text);
        }
        text = text.substring(ROOT_MARKER.length()).trim();
        if (exit != 0) throw new CommandFailed(text.isEmpty() ? "Root command exited with " + exit : text);
        return text;
    }
    /** A shell answered, but not as root. */
    static final class NotRoot extends IOException {
        NotRoot(String message) { super(message); }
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
            // Only a refused connection or a shell that is not root means root is off.
            if (!(adbFailure instanceof AdbShell.NotConnected) && !(adbFailure instanceof NotRoot))
                throw new IOException("Root is on, but the command did not get through: " + adbFailure.getMessage());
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
        // Runs after a status check that may be in progress (one worker thread); only a
        // second button press while the first is still working is refused.
        if (!acting.compareAndSet(false, true)) { detail.setText("Still working on the last button; wait a moment."); return; }
        detail.setText("Working…");
        showLoading();
        worker.execute(() -> {
            try {
                String result = job.run();
                // Most actions go on by themselves on the headset: stay loading until a poll can see that.
                handler.post(() -> { holdUntil = now() + 4000; detail.setText(result); });
            }
            catch (Exception error) { handler.post(() -> detail.setText(error.getMessage())); }
            finally { acting.set(false); handler.post(this::pollNow); }
        });
    }
    private static long now() { return android.os.SystemClock.elapsedRealtime(); }
    /** Shows or ends the loading state; called every second while the app is open. */
    private void showLoading() {
        String job = remoteJob != null ? remoteJob : acting.get() || now() < holdUntil ? "Working" : null;
        if (job == null) { loadingSince = 0; overdue = false; }
        else if (loadingSince == 0) loadingSince = now();
        long passed = job == null ? 0 : now() - loadingSince;
        // Never lock the buttons for good, Stop among them: a job can hang, or wait for the headset to be worn.
        if (job != null && !acting.get() && !overdue && passed > (remoteScript ? SCRIPT_LIMIT_MS : START_LIMIT_MS)) {
            overdue = true;
            detail.setText("This takes longer than usual, so the buttons work again. " + detail.getText());
        }
        boolean show = job != null && !overdue;
        if (show != loading) {
            loading = show;
            spinner.setVisibility(show ? View.VISIBLE : View.INVISIBLE);
            enable(columns, !show); pictureButton.setEnabled(!show); columns.setAlpha(show ? 0.4f : 1f);
        }
        String text = show ? String.format(Locale.ROOT, "%s… %d:%02d", job, passed / 60000, passed / 1000 % 60) : lastStatus;
        if (!text.contentEquals(state.getText())) state.setText(text);
    }
    /** Every control in the columns; the scroll views stay on, so all can still be read. */
    private static void enable(View view, boolean on) {
        if (view instanceof android.view.ViewGroup && !(view instanceof AdapterView)) {
            android.view.ViewGroup group = (android.view.ViewGroup) view;
            for (int i = 0; i < group.getChildCount(); i++) enable(group.getChildAt(i), on);
        } else view.setEnabled(on);
    }
    private final Runnable tick = new Runnable() {
        @Override public void run() { if (!resumed) return; showLoading(); handler.postDelayed(this, 1000); }
    };
    private void pollNow() { if (resumed) { handler.removeCallbacks(poll); handler.post(poll); } }
    /* The scripts and decoder starts running now, one word each. "start" is the shell that
     * runs a colour switch and then the decoder, as long as the decoder lives. */
    private static final String JOBS = "ps -A -o ARGS | sed -nE "
            + "'s/^sh [^ ]*ir1280[.]sh (setup|colour|compare|picture|mcu-flash|mcu-restore).*/\\1/p; "
            + "s/^sh -c .*ir1280[.]sh colour-.*/start/p' | tr '\\n' ' '";
    /* The full-size mode that runs (a name from MODES), or nothing: from the decoder's arguments and settings.. ps leaves out the program's folder. */
    private static final String COLOUR_MODE = "d=$(ps -A -o ARGS | grep -E '^([^ ]*/)?ir-headset --colour --raw' | head -n 1); f=" + BASE + "/colour.json; "
            + "case \"$d\" in *--chip*) if grep -q '\"grey\":true' $f; then echo grey; else echo new; fi;; "
            + "?*) if grep -q '\"cameraView\":true' $f; then echo pink; else echo old; fi;; esac 2>/dev/null";
    /* Degrees C: surface, battery, GPU chip (its hottest sensor); then the GPU's load. */
    private static final String HEAT = "s=0; b=0; g=0; for z in /sys/class/thermal/thermal_zone*; do read t < $z/type; case $t in "
            + "surf-virt-usr) read s < $z/temp;; battery) read b < $z/temp;; "
            + "gpuss-[0-9]) read v < $z/temp; [ $v -gt $g ] && g=$v;; esac; done 2>/dev/null; "
            + "read l x < /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage; echo $((s/1000)) $((b/1000)) $((g/1000)) $l";
    /* The display's rate: the runtime follows this property at once and forgets it at a
       restart. It takes 72 to 120 and ignores 60; empty leaves the choice to the system. */
    private static final int[] RATES = {0, 72, 90, 120};
    private int rate;
    private void showRefreshRate(String value) {
        try { rate = value.isEmpty() ? 0 : Integer.parseInt(value); } catch (NumberFormatException error) { rate = 0; }
        refreshRate.setText("Refresh rate: " + (rate == 0 ? "automatic" : rate + " Hz"));
    }
    private void cycleRefreshRate() {
        int next = 0;
        for (int i = 0; i < RATES.length; i++) if (RATES[i] == rate) next = RATES[(i + 1) % RATES.length];
        String value = next == 0 ? "" : String.valueOf(next);
        showRefreshRate(value);
        worker.execute(() -> {
            try {
                root(MainActivity.this, "setprop debug.oculus.refreshRate '" + value + "'");
                handler.post(() -> detail.setText(value.isEmpty() ? "Refresh rate: the system chooses again after the headset has slept."
                        : "Refresh rate: " + value + " Hz, until the headset restarts."));
            } catch (Exception error) { handler.post(() -> detail.setText("Refresh rate: " + error.getMessage())); }
        });
    }
    /** Yellow from 46 C at the surface or battery, red from 50 (Android's "moderate" for the surface). */
    private void showHeat(String values) {
        String[] v = values.split(" ");
        if (v.length < 4) { heat.setText(""); return; }
        int worst;
        try { worst = Math.max(Integer.parseInt(v[0]), Integer.parseInt(v[1])); }
        catch (NumberFormatException error) { heat.setText(""); return; }
        heat.setText("Surface " + v[0] + "°C · Battery " + v[1] + "°C · GPU " + v[2] + "°C, " + v[3] + "% busy" + (worst >= 50 ? " · HOT" : ""));
        heat.setTextColor(worst >= 50 ? Color.rgb(255, 110, 100) : worst >= 46 ? Color.rgb(255, 210, 90) : Color.rgb(150, 220, 150));
    }
    /** The rest of the line that starts with tag. */
    private static String tagged(String text, String tag) {
        int at = text.indexOf("\n" + tag);
        if (at < 0) return "";
        int from = at + 1 + tag.length(), end = text.indexOf('\n', from);
        return text.substring(from, end < 0 ? text.length() : end).trim();
    }
    /** What the headset is busy with, for the status bar; null when nothing. */
    private static String jobName(String jobs, String status) {
        if (jobs.contains("mcu-")) return "Camera firmware, do not power off";
        if (jobs.contains("compare")) return "Taking pictures";
        if (jobs.contains("picture")) return "Taking a picture";
        if (jobs.contains("colour")) return "Switching the colour cameras";
        if (jobs.contains("setup")) return "Full-res setup";
        if (status.startsWith("stopping")) return "Stopping";
        if (status.startsWith("starting") || status.startsWith("waiting")) return "Starting";
        if (jobs.contains("start") && !status.equals("colour active")) return "Starting full-size colour";
        return null;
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
    private static final String CHECKS =
            "u=$(id -u); test \"$u\" = 0 || { echo \"Root shell runs as uid $u, not 0\"; exit 1; }; "
            + "test \"$(stat -f -c %t /dev)\" = 1021994 || { echo 'Unsupported root environment: /dev is not tmpfs'; exit 1; }; "
            + "b=$(getprop ro.build.version.incremental); test \"$b\" = 51154110174900520 || "
            + "{ echo \"Unsupported Horizon OS build $b; Quest IR needs build 51154110174900520 (v79)\"; exit 1; }; ";
    /** Runs ir1280.sh setup detached (it restarts the sensor stack, ~15-30 s); the status poll shows its log. */
    private void setupFullResolution() {
        task(() -> {
            String command = CHECKS
                    + "if [ -x " + BASE + "/ir-headset ]; then "
                    + BASE + "/ir-headset --status | grep -q '\"status\":\"stopped\"' || { echo 'Stop IR before the full-res setup'; exit 1; }; fi; "
                    + "mkdir -p " + BASE + " && chmod 0700 " + BASE + " || { echo " + quote("Could not create " + BASE) + "; exit 1; }; "
                    + stage("libgammashim.so", BuildInfo.SHIM_SHA256) + stage("ir1280.sh", BuildInfo.SETUP_SHA256)
                    + "echo 'Full-res setup started…' > " + BASE + "/ir1280.log; "
                    + "setsid sh " + BASE + "/ir1280.sh setup </dev/null >>" + BASE + "/ir1280.log 2>&1 &";
            root(MainActivity.this, command);
            return "Full-res setup running. The view goes dark for a few seconds while the sensors restart.";
        });
    }
    /** Switches the colour cameras (ir1280.sh colour-chip / colour-raw / colour-normal, detached like the setup).
     *  colour-chip: the camera chip delivers true colour at 2328×1748 and the controller adds the fine detail of the
     *  sensor's raw frames in the compositor (ir-headset --colour --raw --chip, which starts ir-rawcolour).
     *  colour-raw: the chip's colour is wrong (pink), so the controller makes the whole picture from the raw frames
     *  (--colour --raw); "pink" shows the camera image untouched. The switch back stops the decoder first (ir1280.sh stops any controller). */
    private void switchColour(String[] entry) {
        String name = entry[0], setup = entry[1], other = "";
        boolean full = !name.equals("normal"), chip = setup.equals("colour-chip");
        for (String[] each : MODES) if (each != entry && each[1].equals(setup)) other = each[0];
        String colourSettings = colourSettingsCommand(name);
        // The other mode on the same camera setup runs, with this app's decoder: only its settings change.
        String live = other.isEmpty() ? "" : "if [ \"$(" + COLOUR_MODE + ")\" = " + other + " ] && [ \"$(sha256sum " + BASE + "/ir-headset | cut -c1-64)\" = "
                + BuildInfo.CONTROLLER_SHA256 + " ]; then " + colourSettings + "echo live; exit 0; fi; ";
        task(() -> {
            // A running decoder stops first.
            String decoder = BASE + "/ir-headset --stop >/dev/null 2>&1; i=0; while [ $i -lt 30 ] && ! " + BASE
                    + "/ir-headset --status | grep -q '\"status\":\"stopped\"'; do sleep 0.5; i=$((i + 1)); done; "
                    + "sh " + BASE + "/ir1280.sh " + setup + " && TMPDIR=" + BASE + " "
                    + BASE + "/ir-headset --colour --raw " + (chip ? "--chip " : "") + ">" + BASE + "/controller.log 2>&1";
            String command = CHECKS
                    + "if [ -x " + BASE + "/ir-headset ]; then s=$(" + BASE + "/ir-headset --status); case \"$s\" in "
                    + "*'\"status\":\"stopped\"'*) ;; "
                    + "*'\"mode\":\"colour\"'*) ;; "
                    + "*) echo 'Stop IR before switching the colour cameras'; exit 1;; esac; fi; " + live
                    + "mkdir -p " + BASE + " && chmod 0700 " + BASE + " || { echo " + quote("Could not create " + BASE) + "; exit 1; }; "
                    + stage("ir1280.sh", BuildInfo.SETUP_SHA256) + (full ? stage("ir-headset", BuildInfo.CONTROLLER_SHA256)
                    + stage("ir-rawcolour", BuildInfo.RAWCOLOUR_SHA256) : "") + colourSettings
                    + "echo 'Colour cameras: starting…' > " + BASE + "/ir1280.log; "
                    + (full ? "setsid sh -c " + quote(decoder) : "setsid sh " + BASE + "/ir1280.sh colour-normal")
                    + " </dev/null >>" + BASE + "/ir1280.log 2>&1 &";
            if (root(MainActivity.this, command).trim().endsWith("live")) return "Changed at once; the sensors did not restart.";
            return (full ? "Switching the colour cameras to full size; the colour decoder starts after the switch."
                         : "Switching the colour cameras back to stock.")
                    + " The view goes dark for a few seconds while the sensors restart.";
        });
    }
    /** Writes the colour decoder's settings (BASE/colour.json); a running decoder picks them up at once. */
    /** Marks the running mode's button and shows only the settings that do something in it. */
    private void showMode(String name) {
        mode = name;
        for (int i = 0; i < MODES.length; i++) modeButtons[i].setText((MODES[i][0].equals(name) ? "✓ " : "") + MODES[i][2]);
        String shown = name.isEmpty() ? "none" : name;
        for (java.util.Map.Entry<View, String> entry : modeViews.entrySet())
            entry.getKey().setVisibility((" " + entry.getValue() + " ").contains(" " + shown + " ") ? View.VISIBLE : View.GONE);
    }
    private static String detailText(int tenths) {
        return String.format(Locale.ROOT, "Detail boost: %.1f (0 = none, 2.8 = default)", tenths / 10.0);
    }
    private String colourSettingsCommand(String name) {
        String json = String.format(Locale.ROOT, "{\"brightness\":%.2f,\"denoise\":\"%s\",\"colourNoise\":\"%s\",\"temporal\":\"%s\",\"removeDots\":%b,\"cameraView\":%b,\"chipTexture\":%.3f,\"chipDetail\":%.2f,\"grey\":%b,\"frames\":%b}",
                (colourBrightness.getProgress() + 100) / 100.0, LEVELS[colourDenoise], LEVELS[colourNoise], LEVELS[colourTemporal], removeDots, name.equals("pink"), colourTexture.getProgress() * 0.005,
                colourDetail.getProgress() / 10.0, name.equals("grey"), colourFrames.isChecked());
        return "mkdir -p " + BASE + " && chmod 0700 " + BASE + " && printf '%s' " + quote(json) + " > " + BASE
                + "/colour.json.new && mv " + BASE + "/colour.json.new " + BASE + "/colour.json || { echo "
                + quote("Could not write the colour settings") + "; exit 1; }; ";
    }
    private void applyColourSettings() {
        String command = colourSettingsCommand(mode);
        worker.execute(() -> {
            try {
                root(MainActivity.this, command);
                handler.post(() -> detail.setText("Saved; the picture changes at once."));
            } catch (Exception error) { handler.post(() -> detail.setText("Colour settings: " + error.getMessage())); }
        });
    }
    /* Camera MCU firmware (ir1280.sh mcu-flash / mcu-restore). The headset builds the
     * image from its own /odm/firmware/syncboss.bin; the script refuses any image but
     * the v79 one it was tested with, and checks the result byte for byte. */
    private void confirmFirmware(boolean flash) {
        String title = flash ? "Flash camera firmware?" : "Restore stock camera firmware?";
        String text = flash
                ? "This writes new firmware to the camera controller (MCU). It stays after reboots until you restore stock.\n\n"
                  + "It is this headset's own stock firmware plus the missing functions that let Full-res setup switch the "
                  + "front cameras to 1280×1024 and Full-size colour switch the colour cameras to 4656×3496. Without those "
                  + "buttons the cameras start exactly like stock, so tracking works after every reboot.\n\n"
                  + "Head tracking, hands and passthrough stop for about a minute. Do not power off the headset "
                  + "while it runs. If writing fails, the headset still boots and you can try again.\n\n"
                  + "Only Horizon OS v79 (build 51154110174900520) with its unmodified camera firmware is accepted."
                : "This writes this headset's own unmodified camera firmware back to the camera controller (MCU).\n\n"
                  + "Head tracking, hands and passthrough stop for about a minute. Do not power off while it runs. "
                  + "Afterwards Full-res setup no longer gives 1280×1024 and Full-size colour is not available.";
        new AlertDialog.Builder(this).setTitle(title).setMessage(text)
                .setNegativeButton("Cancel", null)
                .setPositiveButton(flash ? "Flash" : "Restore", (dialog, which) -> runFirmware(flash))
                .show();
    }
    private void runFirmware(boolean flash) {
        task(() -> {
            String command = CHECKS
                    + "if [ -x " + BASE + "/ir-headset ]; then "
                    + BASE + "/ir-headset --status | grep -q '\"status\":\"stopped\"' || { echo 'Stop IR before changing the camera firmware'; exit 1; }; fi; "
                    + "mkdir -p " + BASE + " && chmod 0700 " + BASE + " || { echo " + quote("Could not create " + BASE) + "; exit 1; }; "
                    + stage("ir1280.sh", BuildInfo.SETUP_SHA256) + stage("custom_init.bin", BuildInfo.MCU_CODE_SHA256)
                    + "sh " + BASE + "/ir1280.sh mcu-status >/dev/null 2>&1 || { sh " + BASE + "/ir1280.sh mcu-status 2>&1 | tail -1; exit 1; }; "
                    + "echo 'Camera firmware: starting…' > " + BASE + "/mcu.log; "
                    + "setsid sh " + BASE + "/ir1280.sh " + (flash ? "mcu-flash" : "mcu-restore")
                    + " </dev/null >>" + BASE + "/mcu.log 2>&1 &";
            root(MainActivity.this, command);
            return "Camera firmware: running. Keep the headset on; progress shows here.";
        });
    }
    /** What passthrough shows now, both eyes, whichever mode runs (ir1280.sh picture); app windows are not in it. */
    private void takePicture() {
        task(() -> {
            String command = CHECKS
                    + "mkdir -p " + BASE + " && chmod 0700 " + BASE + " || { echo " + quote("Could not create " + BASE) + "; exit 1; }; "
                    // While a controller runs, its own program stays in place.
                    + "case \"$(" + BASE + "/ir-headset --status 2>/dev/null)\" in *active*) ;; *) "
                    + stage("ir-headset", BuildInfo.CONTROLLER_SHA256) + ";; esac; "
                    + stage("ir1280.sh", BuildInfo.SETUP_SHA256) + stage("irshot", BuildInfo.SHOT_SHA256)
                    + "echo 'Pictures: starting…' > " + BASE + "/ir1280.log; "
                    + "setsid sh " + BASE + "/ir1280.sh picture /sdcard/Pictures/QuestIR </dev/null >>" + BASE + "/ir1280.log 2>&1 &";
            root(MainActivity.this, command);
            return "Taking a picture of passthrough (camera view only, without windows). It goes to Pictures/QuestIR.";
        });
    }
    /* Live settings for a running controller (ir-headset --set). Changes made in
     * quick succession are sent together; without a running controller they
     * simply apply at the next Start IR. */
    private final Map<String, String> pending = new LinkedHashMap<>();
    private void live(String key, String value) {
        saveSettings();
        synchronized (pending) { pending.put(key, value); }
        handler.removeCallbacks(flushSettings);
        handler.postDelayed(flushSettings, 300);
    }
    private final Runnable flushSettings = new Runnable() {
        @Override public void run() {
            if (!busy.compareAndSet(false, true)) { handler.postDelayed(this, 200); return; }
            final Map<String, String> batch;
            synchronized (pending) { batch = new LinkedHashMap<>(pending); pending.clear(); }
            if (batch.isEmpty()) { busy.set(false); return; }
            worker.execute(() -> {
                try {
                    StringBuilder command = new StringBuilder("test -x " + BASE + "/ir-headset || { echo stopped; exit 0; }; ");
                    for (Map.Entry<String, String> entry : batch.entrySet())
                        command.append(BASE).append("/ir-headset --set ").append(entry.getKey()).append(' ')
                                .append(quote(entry.getValue())).append(" || exit 1; ");
                    String out = root(MainActivity.this, command.toString());
                    String text = out.contains("queued") ? "Applied while running: " + batch : "Applies at the next Start IR.";
                    handler.post(() -> detail.setText(text));
                } catch (Exception error) {
                    handler.post(() -> detail.setText("Applies at the next Start IR (" + error.getMessage() + ")"));
                } finally { busy.set(false); }
            });
        }
    };
    /** Anti-aliasing builds different GPU programs: restart IR when it is running. */
    private void restartIfRunning() {
        if (!"IR active".equals(lastStatus)) return;
        if (!busy.compareAndSet(false, true)) { handler.postDelayed(this::restartIfRunning, 300); return; }
        if (!acting.compareAndSet(false, true)) { busy.set(false); return; }
        detail.setText("Restarting IR for the anti-aliasing change…");
        showLoading();
        worker.execute(() -> {
            boolean stopped = false;
            try {
                String out = root(MainActivity.this, BASE + "/ir-headset --stop >/dev/null; i=0; "
                        + "while [ $i -lt 60 ]; do " + BASE + "/ir-headset --status | grep -q '\"status\":\"stopped\"' && { echo stopped; exit 0; }; "
                        + "sleep 0.25; i=$((i+1)); done; echo still running");
                stopped = out.contains("stopped");
            } catch (Exception error) {
                handler.post(() -> detail.setText(error.getMessage()));
            } finally { busy.set(false); acting.set(false); }
            if (stopped) handler.post(this::startIR);
            else handler.post(() -> detail.setText("IR did not stop; try Stop IR, then Start IR."));
        });
    }
    /** Picks the entry with this text, if the spinner has one; before its listener is set. */
    private static void select(Spinner spinner, String value) {
        for (int i = 0; i < spinner.getCount(); i++)
            if (spinner.getItemAtPosition(i).toString().equals(value)) { spinner.setSelection(i, false); return; }
    }
    /** Remembers every option, so the app opens with the last choices. */
    private void saveSettings() {
        if (settings == null || brightness == null || colourBrightness == null) return;
        settings.edit()
                .putInt("brightness", brightness.getProgress())
                .remove("colourSharpness").putInt("colourTexture", colourTexture.getProgress()).putInt("colourDetail", colourDetail.getProgress()).putBoolean("colourFrames", colourFrames.isChecked()).putInt("colourLevel", colourBrightness.getProgress() + 100)
                .putInt("grain", colourDenoise).putInt("speckle", colourNoise)
                .putInt("temporalDenoise", colourTemporal).putBoolean("removeDots", removeDots)
                .putString("filter", filter.getSelectedItem().toString())
                .putInt("look", look.getSelectedItemPosition())
                .putInt("colour", picker.colour())
                .putString("denoise", denoise.getSelectedItem().toString())
                .putBoolean("match", match.isChecked()).putBoolean("fineLooks", fineLooks.isChecked())
                .putBoolean("aa", aa.isChecked())
                .putBoolean("display120", display.isChecked())
                .apply();
    }
    /** The look for the controller: a preset name, or the custom colour as rrggbb. */
    private String lookValue() {
        String preset = LOOK_VALUES[look.getSelectedItemPosition()];
        return preset != null ? preset : String.format(Locale.ROOT, "%06x", picker.colour() & 0xffffff);
    }
    private void showLook() {
        boolean custom = LOOK_VALUES[look.getSelectedItemPosition()] == null;
        picker.setVisibility(custom ? View.VISIBLE : View.GONE);
        colourLabel.setVisibility(custom ? View.VISIBLE : View.GONE);
        colourLabel.setText("Mid-grey becomes #" + String.format(Locale.ROOT, "%06x", picker.colour() & 0xffffff)
                + "; black stays black, white nearly white.");
        colourLabel.setTextColor(picker.colour() | 0xff000000);
    }
    private void startIR() {
        saveSettings();
        final double value = brightness.getProgress() / 100.0;
        String args = " --brightness " + String.format(Locale.ROOT, "%.5f", value)
                + " --filter " + quote(filter.getSelectedItem().toString())
                + (aa.isChecked() ? " --aa edge" : "") + (display.isChecked() ? " --display-refresh 120" : "")
                + " --denoise " + quote(denoise.getSelectedItem().toString())
                + " --brightness-match " + (match.isChecked() ? "on" : "off")
                + " --fine-looks " + (fineLooks.isChecked() ? "on" : "off") + " --look " + lookValue();
        task(() -> {
            // A running colour decoder gives way to IR (the cameras stay at full size).
            String stopped = BASE + "/ir-headset --status | grep -q '\"status\":\"stopped\"'";
            String command = CHECKS
                    + "if [ -x " + BASE + "/ir-headset ]; then s=$(" + BASE + "/ir-headset --status); case \"$s\" in "
                    + "*'\"status\":\"stopped\"'*) ;; "
                    + "*'\"mode\":\"colour\"'*) " + BASE + "/ir-headset --stop >/dev/null; i=0; "
                    + "while [ $i -lt 30 ] && ! " + stopped + "; do sleep 0.5; i=$((i+1)); done; "
                    + stopped + " || { echo 'The colour decoder did not stop'; exit 1; };; "
                    + "*) echo 'Stop the running controller before starting again'; exit 1;; esac; fi; "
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
            if (!acting.get() && busy.compareAndSet(false, true)) worker.execute(() -> {
                try {
                    String text = root(MainActivity.this, "if [ -x " + BASE + "/ir-headset ]; then " + BASE + "/ir-headset --status; else echo '{\"status\":\"ready to stage\"}'; fi; "
                            + "echo; echo \"#jobs $(" + JOBS + ")\"; echo \"#mode $(" + COLOUR_MODE + ")\"; echo \"#heat $(" + HEAT + ")\"; echo \"#rate $(getprop debug.oculus.refreshRate)\"; echo \"#setup $(tail -n 1 " + BASE + "/ir1280.log 2>/dev/null)\"; "
                            + "echo \"#firmware $(tail -n 1 " + BASE + "/mcu.log 2>/dev/null)\"; exit 0");
                    JSONObject obj = new JSONObject(text.split("\n", 2)[0]); String status = obj.optString("status", "Unknown");
                    String jobs = tagged(text, "#jobs "), warmth = tagged(text, "#heat "), setup = tagged(text, "#setup "), firmware = tagged(text, "#firmware ");
                    handler.post(() -> {
                        if (!acting.get()) showMode(tagged(text, "#mode "));
                        showHeat(warmth); showRefreshRate(tagged(text, "#rate "));
                        lastStatus = status; remoteJob = jobName(jobs, status);
                        remoteScript = !jobs.replace("start", "").trim().isEmpty();
                        showLoading();
                        if (!polled) {
                            // The logs' last lines from before the app opened are news only if that still runs.
                            polled = true;
                            if (!jobs.contains("mcu-")) lastFirmwareLine = firmware;
                            if (jobs.isEmpty() || jobs.contains("mcu-")) lastSetupLine = setup;
                        }
                        if (!setup.isEmpty() && !setup.equals(lastSetupLine)) { lastSetupLine = setup;
                            detail.setText(setup.contains("Colour") || setup.startsWith("Pictures") ? setup : "Full-res setup: " + setup); }
                        if (!firmware.isEmpty() && !firmware.equals(lastFirmwareLine)) { lastFirmwareLine = firmware;
                            detail.setText(firmware.startsWith("Camera firmware") ? firmware : "Camera firmware: " + firmware); }
                    });
                } catch (CommandFailed error) {
                    handler.post(() -> { lastStatus = "Status check failed"; remoteJob = null; showLoading(); });
                } catch (Exception error) {
                    handler.post(() -> { lastStatus = "No root: press Root Now in Singularity"; remoteJob = null; showLoading(); });
                }
                finally { busy.set(false); }
            });
            handler.postDelayed(this, loading ? 1500 : 3000);
        }
    };
    @Override public void onResume() { super.onResume(); resumed=true; handler.post(poll); handler.post(tick); }
    @Override public void onPause() { saveSettings(); resumed=false; handler.removeCallbacks(poll); handler.removeCallbacks(tick); super.onPause(); }
    @Override public void onDestroy() { worker.shutdown(); super.onDestroy(); }
}
