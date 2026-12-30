# quest3-ir-passthrough

Replace Quest 3 system RGB passthrough with a live stereo feed from its
infrared-sensitive tracking cameras. With an IR illuminator, this provides a
monochrome view of the room in the dark.

## Stock and full size compared

Whole view on top, close-up of the small rows below. The stock close-ups are
enlarged to the same size.

**IR:** 512×640 against 1024×1280 ([setup](#full-resolution-12801024))

![Stock IR next to full-resolution IR](docs/images/ir-stock-vs-full.png)

**Colour:** 2328×1748 against 4160×3120, a bright screen in a dark room. Crisper,
with more grain, most of it in dark areas ([details](#full-size-colour-passthrough)).

![Stock colour next to full-size colour](docs/images/colour-stock-vs-full.png)

## Status

This is a **firmware-specific prototype using temporary root and RAM hooks**.
It runs in the shared system compositor; Virtual Desktop is not required.
Normal system passthrough has been visually tested. Other applications and
rendering layouts still need individual validation.

**App compatibility is experimental.** An earlier app transition caused green
IR, rectangles and an automatic reboot. Per-context resources and protected IR
outputs now pass a short Browser-over-Virtual-Desktop visual test. A later
startup crash on Frida 17.17 prompted an isolated runtime upgrade. A two-minute
17.24.3 run completed without a compositor restart; visual confirmation of
repeated app switches is pending. See the
[crash investigation](docs/app-transition-crash.md).

## Current result

The user confirmed upright stereo IR, corrected proportions, aligned hands,
and removal of the recurring rectangles/tearing in the latest tested setup.
They called the current configuration the best version so far. Earlier motion
lag reports remain relevant; this is not a claim of perfect motion in every scene.

| Stage | Verified size / rate on the tested headset |
|---|---|
| Factory calibration for the front IR pair | 1280×1024 coordinates |
| Image input actually read by this project | **640×512 per eye, about 60 images/sec**; **1280×1024** with the full-resolution setup below |
| Owned, calibrated remap texture | 1280×960 per eye; larger output does not add captured detail |
| Preferred tested display timing | **120 Hz**, selected with `--display-refresh 120` |

Stock firmware runs the front IR pair (OmniVision OG01A1B) binned to 640×513.
**Full resolution, 1280×1024 per eye, works since v1.1.0** with hand and head
tracking intact: the camera MCU firmware is patched once, and a per-boot
RAM setup bins the frames back to 640×512 for the trackers while the IR view
gets every pixel. See [Full resolution](#full-resolution-12801024),
[how it was found](docs/ir-full-resolution.md) and [PORTING.md](PORTING.md).

The default `--pose-method image` corrects our IR pixels while leaving native
camera/menu uniform buffers untouched. Each eye holds one IR capture across its
rendered frame. Legacy `direct` and `shadow` methods produced recurring artifacts
and remain diagnostic options.

## Run

The **Quest IR** headset app runs the controller locally after temporary root
is established. Download the APK from the
[latest release](https://github.com/Gabarsolon/quest3-ir-passthrough/releases/latest),
then open **Quest IR** under Unknown Sources and select **Start IR**. See
[headset-only operation](docs/headset-controller.md) for controls, RAM scope,
and current validation limits. The user confirmed the corrected headset build
works; root still needs restoring after each reboot.
The instructions below describe the maintained laptop controller.

Requirements: Quest 3 on build **51154110174900520** (Horizon OS v79), active
temporary root, an authorized ADB connection, Python with NumPy, and LLVM clang.
Frida **17.23 or newer** is required for its ARM64 online-hook improvement;
the isolated setup below pins matching client/server **17.24.3**. Temporary root must already be established;
the passthrough launcher does not run the exploit.

Prepare the isolated runtime once in normal PowerShell. It downloads official
Frida packages to the laptop, verifies the server archive against the release's
SHA-256 digest, and leaves global Python and existing headset helpers unchanged:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\update_frida_runtime.ps1
```

Then launch from the repository:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\run_ir.ps1 --display-refresh 120
```

Add `--brightness 1.5` for a brighter IR image or `--brightness 0.7` for a dimmer
one. The default is `1.0`; accepted multipliers are 0 through 4. This adjusts the
IR pixels after normalization for this run, without changing camera exposure.
The wrapper stages its matching server in `/dev/quest3-ir-session/system` on
each boot as needed. It does not update the saved `/data/local/tmp` helper,
restart ADB, or rerun root.

Enable normal system passthrough. `IR ACTIVE` means the compositor has sampled
the replacement textures. Keep the command running. Ctrl+C restores RGB;
a second terminal can inspect or stop it:

```powershell
python .\tools\system_passthrough.py --status
python .\tools\system_passthrough.py --stop
```

Wireless ADB uses `QUEST3_ADB_SERIAL`, then the host file
`%LOCALAPPDATA%/quest3-ir/adb-target.txt`, then the USB serial.
Use `--serial IP:PORT` to select a target explicitly. Disconnecting USB alone
does not remove detached temporary root; the controller still needs its wireless
connection for IR. Reboot or power loss clears root and RAM hooks.

If the saved wireless connection is unavailable, the IR launcher can use this
same Quest's connected USB serial. An explicit `--serial` selection is never
silently replaced. To restore temporary root over USB, use
`tools/root_ionstack.ps1`; after success it enables Wi-Fi and requests existing
paired Wireless debugging. Accept the network approval popup when shown.

## Full resolution (1280×1024)

Optional, Quest 3 on v79 only. Two parts:

1. **Once per headset: Flash camera firmware** in the Quest IR app. The app builds
   the image from the headset's own `/odm/firmware/syncboss.bin`, checks it byte
   for byte and flashes it through the kernel's updater, which does not write the
   protected bootloader pages. It stays across reboots. **Restore stock camera
   firmware** flashes the headset's own stock image back. After a normal boot
   the cameras start like stock, so tracking works without root.
2. **After every reboot: Full-res setup** in the app (or
   `tools/ir1280/ir1280.sh setup` as root). It switches the front cameras to
   1280×1024 and bind-mounts patched copies of their two sensor-module files and a
   replacement `libgammacorrection.so` (RAM only), restarts the sensor stack and
   brings passthrough back. The view goes dark for up to a minute.

`tools/mcu1280.py` does the flash from a PC. Its older `flash` command always
starts the cameras at 1280×1024, so tracking stays broken after every reboot until
Full-res setup has run; use `flash-switchable` instead.

The replacement library (`tools/gammashim`) gives byte-identical output to the
stock one for stock-size frames, bins 1280×1024 frames 2×2 for the trackers and
writes the full-size frame for the IR app.

## Full-size colour passthrough

With the same camera firmware the app can run the colour cameras at full size:
4160×3120 per eye instead of 2328×1748, at 24-25 pictures a second. Press
**Full-size colour, NEW**; **Normal colour** goes back. All of it is in RAM and
gone after a reboot. See [how it works and its limits](docs/full-size-colour.md).

**Sharper colour from several frames** (a switch in the app, off by default) also
sharpens the colour itself in the middle of the view, for about half as much GPU load again:

![Small coloured lights on a monitor, without and with colour from several frames](docs/images/colour-several-frames.png)

There is also a **black and white** and a **pink** view (the camera's own picture).

`python tools/quest_pictures.py` saves stock and full-size pictures of the IR and
colour cameras on the PC, labelled and side by side. `python tools/quest_picture.py`
saves only what passthrough shows right now.

## Options and cleanup

- **Display:** `--display-refresh 120` improves frame spacing for the 60 Hz IR
  input. It changes display timing, not camera capture rate. Omit it to preserve
  native display settings. The exact prior override is restored on normal stop
  or startup failure; after a forced host termination or lost connection, reboot
  clears the nonpersistent override.
- **Live settings:** while IR runs, `ir-headset --set brightness|filter|refresh|denoise|match|pose-age|frame-select <value>`
  changes a setting at once; the app's controls use this. `refresh 0` restores the
  previous display rate.
- **Denoise and brightness match:** `--denoise off|low|medium|high` (default off) and
  `--brightness-match on|off` (default on). A camera-space pre-pass matches every
  frame to a running brightness distribution (the cameras alternate exposures),
  then applies an edge-preserving spatial filter (weights max(0, T - |difference|),
  T from the measured noise). No blending between frames (it flickered in the
  headset), and no table lookups inside the filter loop: the pass runs inside the
  compositor's frame, and a slow pass makes it miss its deadline (black blocks).
- **Filtering:** linear is the default, with AA off. `--filter cubic` and
  `--filter sgsr` are optional for each run. The previously accepted enhancement
  combination was `--filter sgsr --sgsr-sharpness 1.0 --aa edge`; it has not been
  revalidated with every later rendering change. The app remembers its options.
- **Resolution:** `--output-size` changes the remap texture, not the camera
  input. For 1280×1024 capture see [Full resolution](#full-resolution-12801024).
- **RAM scope:** new headset binaries, frames, and logs stay in tmpfs under
  `/dev/quest3-ir-session`. Apart from the optional camera firmware flash there is
  no firmware flashing, bootloader unlock, persistent root, or boot/system/vendor/odm partition writes are performed. Existing
  `/data/local/tmp` root helpers survive reboot.

See [system passthrough](docs/system-passthrough.md) for recovery, timing
measurements, and the current geometry/translation limits.

## Documentation and evidence

| Document | Contents |
|---|---|
| [System passthrough](docs/system-passthrough.md) | Maintained launcher, rendering methods, options, cleanup |
| [IR resolution](docs/ir-resolution.md) | Sensor specification versus live modes; full-resolution investigation |
| [Full resolution (1280×1024)](docs/ir-full-resolution.md) | Driving the OG01A1B at native 1280×1024 via the SyncBoss MCU: register table, SPL CRC, flash procedure, the tracking-scale blocker, recovery |
| [Full-size colour](docs/full-size-colour.md) | Colour cameras at 4656×3496: the pink picture, chip colour, the decoder, limits |
| [Session notes](docs/session-2026-10-25.md) | Chronological experiments, failures, measurements, visual feedback |
| [IR camera mapping](docs/ir-camera-mapping.md) | Physical eye mapping and DMA buffers; fd/PID examples are historical |
| [Live IR feed](docs/live-ir-feed.md) | Earlier PC reader/viewer work |
| [Root access](docs/root-access.md) | Temporary-root work log and recovery context |
| [Firmware analysis](docs/firmware-analysis.md) | Camera modules identified in the v79 image |
| [HAL analysis](docs/reverse-engineering.md) | Internal camera pipeline and public API boundary |
| [Camera provider](docs/camera-provider.md) | App-visible virtual camera registration on the tested build |
| [Camera inventory](docs/camera-inventory.md), [PCA](docs/passthrough-camera-api.md) | Public RGB camera API observations on v79 |
| [Earlier VD prototype](docs/vd-layer-injection.md), [prior art](docs/prior-art.md) | Historical approaches and background |

Stock Camera2/Passthrough Camera API access on the tested v79 headset exposes
RGB cameras, not the tracking cameras. This project reaches IR with temporary
root below that API. Older documents are research snapshots; the README and
system-passthrough guide describe the maintained implementation.

## Publishing

To push committed changes and create a new public prerelease from your normal
PowerShell terminal, choose an unused tag and first write matching notes in
`docs/releases/<tag>.md`, for example:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\publish_github.ps1 -Tag v0.2.0-preview.2
```

The current release is `v1.2.0`; its [release notes](docs/releases/v1.2.0.md)
list the features and known problems.
The script loads `docs/releases/<tag>.md` and does not replace a tag
that points elsewhere. `-DryRun` checks local prerequisites without network
access; publishing offers GitHub login if needed. It does not access the headset.

## License

MIT. See [LICENSE](LICENSE). The optional SGSR shader has its own
[upstream attribution and license](tools/vendor/sgsr1/README.md).
