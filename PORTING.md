# Porting Quest IR to another Horizon OS build

Quest IR is built and tested on one firmware: Quest 3 (eureka), Horizon OS v79,
build incremental `51154110174900520`. Every piece that depends on that build
checks for it and refuses to run elsewhere. This guide lists those pieces, how
each one was found on v79, and how to find the same thing on your build.

Check your build with `adb shell getprop ro.build.version.incremental`.

> Root comes first. Everything here needs temporary root (uid 0 shell,
> SELinux permissive). Quest IR does not provide an exploit; it uses whatever
> root your build has. Without root on your build there is nothing to port.

## What depends on the build

| Piece | File | Build-specific part |
|---|---|---|
| Build checks | `headset/controller.c` (`BUILD`), `MainActivity.java` (`CHECKS`), `tools/ir1280/ir1280.sh`, `tools/mcu1280.py`; on the PC `tools/system_passthrough.py`, `tools/headset_ir.py` | the build string |
| Tracking mode switch (PC controller only, optional) | `tools/tracking_mode.js` | function offsets and object layout in the tracking service |
| Compositor hook | `tools/system_passthrough.js`, `tools/system_passthrough.c` | `libtrackingserviceclients.so` + `0x66954` (historical head pose); passthrough shader uniform layout (offsets 2912…2968, block size 3184) |
| IR buffer discovery | `headset/controller.c` (`buffers`) | 26 sensor-service dma-bufs of 327680 bytes, inode step 2, eyes split at 13 |
| IR calibration | `headset/controller.c` (`calibration`), `headset/calibration.c` | `/persist/calibration/camera_calibration.json`, Fisheye62 model |
| Full-res: MCU table | `tools/mcu1280.py` | the 36-byte OG01A1B register block in `/odm/firmware/syncboss.bin` |
| Full-res: sensor modules | `tools/ir1280/ir1280.sh` (`patch_module`) | raw-size fields at `0x1303`/`0x1307` |
| Camera firmware (app) | `tools/ir1280/ir1280.sh` (`FW_*_SHA`, `mcu_image`), `tools/mcu_custom_init/` | absolute addresses in the MCU image, custom-init slots |
| Full-size colour | `tools/ir1280/ir1280.sh` (`patch_colour_module`, `patch_tracking_lib`, `patch_raw_libs`, `patch_chip_*`) | byte offsets and SHA-256 of six camera and tracking files |
| Full-size colour: raw frames | `headset/rawcolour.cpp`, `headset/rawcolour.h` | symbols of `libvrsensors-hidlwrapper.so`, two vtable slots, frame-set layout, raw buffer size |
| Full-res: gamma library | `tools/gammashim/gammashim.cpp` | `GammaCorrection` object layout, exported symbols, curve tables |
| Full-res: config fix | `tools/gammashim/gammashim.cpp` (`kBcclOff`, `kBcclHead`) | `buildCameraConfigurationList` at `0x8c940` in the sensor service |
| Full-res: service recovery | `tools/ir1280/ir1280.sh` (`restart_stack`) | which services need a restart after the sensor service restarts |
| IPD overlay repair | `tools/ipd_repair.js` (`V79`) | the overlay's `IadSensor` global (`0xc11fa0`), its field layout, and the IpdNotifier update bytes in `libvrruntimeservice.so` |

Start with the plain IR app (640×512). It needs only the first four rows. Add
full resolution once that works, and full-size colour last.

## Tools

- Ghidra with `pyghidra` for the disassembly work. Pull binaries with
  `adb pull` (they are read-only in `/odm`, `/vendor`, `/system_ext`).
- `frida` 17.23 or newer (the app embeds frida-core 17.24.3).
- The Android NDK r30 (`python tools/build_headset.py --download` fetches it).
- `tools/gammashim/gtest.c`: loads any `libgammacorrection.so` and runs its
  curves or one image through it (build it with the NDK clang, run as root).

## 1. Compositor hook

The IR picture replaces the color camera image inside the system compositor
(`com.oculus.vrruntimeservice`). Two things in it are build-specific.

**Historical head pose.** `system_passthrough.js` calls the function at
`libtrackingserviceclients.so + 0x66954` through the object returned by
`createHeadTrackingFbs(9)`, and checks that the object's vtable points there.
On a new build, find `createHeadTrackingFbs` (exported), follow the returned
object's vtable, and take the slot that returns a pose for a timestamp. The JS
refuses to run if the vtable check fails, so a wrong offset is caught at start.

**Uniform layout.** `validate_pose_layout()` in `system_passthrough.c` looks up
the passthrough shader's `ColorCameraTopRow…`/`BottomRow…` uniforms and
expects them at byte offsets 2912, 2928, 2944, 2960 of a 3184-byte block at
binding 0. If the runtime changed its shader, the check fails and IR stops
with an error instead of drawing garbage. Read the new offsets with
`glGetActiveUniformsiv` (the same calls the check makes) and update
`camera_offsets`, the 2912/2944/2928/2960 constants and the 3184 size.

## 2. IR buffers and calibration

`controller.c` finds the front IR camera buffers by scanning the sensor
service's open file descriptors for 26 dma-bufs of 327680 bytes (640×512),
then sorts them by inode: 13 per eye, inode numbers 2 apart, the eyes split
between the 13th and 14th. It refuses to guess if that pattern changes. On a
new build, list them with `ls -l /proc/<sensor service pid>/fd` plus `stat -L`
and adjust the count and split; check which half is the left eye by covering
one camera.

The controller reads the factory calibration from
`/persist/calibration/camera_calibration.json` (read only; never write
`/persist`) and accepts only the Fisheye62 model; the front IR cameras are in
1280×1024 coordinates on v79. Run `ir-headset --calibration-json` on a new build
to see what it parsed before trusting it.

## 3. Full resolution (1280×1024)

The front IR cameras (OmniVision OG01A1B) are started by the SyncBoss MCU, not
by the camera HAL. Stock firmware programs them to bin and subsample 2×, so
the sensor sends 640×513 (512 image lines plus one embedded-data line). Full
resolution needs four changes. Background: `docs/ir-full-resolution.md`.

### 3a. Camera MCU (persistent, once)

There are two ways. The app and `mcu1280.py flash-switchable` use the switchable
one: the stock register table stays, and our code fills the empty
`write_custom_init` slots of the two camera types. A boot then behaves like stock,
and `ir1280.sh` switches the mode through the HAL's own custom camera init path.
The sources in `tools/mcu_custom_init/` explain the slots; every address in them
belongs to one MCU image, so on a new image find each one again before flashing.

The simpler way, described next, changes only the table. It is easier to port, but
tracking stays broken after every reboot until the per-boot setup has run.

`tools/mcu1280.py` looks for this exact block in the headset's own
`/odm/firmware/syncboss.bin`: nine table entries, each `u16 register (little
endian), u8 value, u8 0`:

```
0x3778=0x10 0x3808=0x02 0x3809=0x80 0x380a=0x02 0x3814=0x22
0x3815=0x22 0x3820=0x60 0x3821=0x05 0x4509=0x80
```

It sets them to `00 05 00 04 11 11 40 04 00`: output 1280×1025 with binning and
subsampling off. `0x3778` and `0x4509` matter: with them left at their binning
values the sensor sends real pixels only on every other line. Each full-size
mode in the Linux `og01a1b` and `ov9282` drivers uses `0x00` for both.

If your image does not contain the block, the table moved or changed. Search
for `78 37 10 00 08 38` and check the neighbours. The table writes `0x3778` and
`0x4509` twice: `0x00` early in the start-up sequence, then the binning values
in the mode block near its end. Patch the mode block; the later write wins. Only patch the image body:
the bootloader checks a CRC over `app[8:0x32]` (the app starts at `0x1000`), and
the tool refuses images where that check fails before or after patching.

Flashing uses the kernel's own updater: put the image in a folder, point
`/sys/module/firmware_class/parameters/path` at it, stop the sensor services
until `/sys/devices/virtual/misc/syncboss0/spi/control/streaming` reads 0,
write the 14-byte header to `.../swd/update_firmware`, then restart the
services. The updater skips the write-protected bootloader pages ("Bootloader
pages are protected! Writes to them will be skipped" in `dmesg`), so the
headset still boots after a bad write and the stock image can be flashed
again with `python tools/mcu1280.py restore`.

Check the result with the per-boot setup in place: a full-size copy
(`/dev/quest3-ir-session/full/*.raw`, 1280×1024 mono8) should show the same
mean brightness on even and odd rows.

### 3b. Sensor modules (RAM, every boot)

The camera driver only accepts the frame size its sensor module file names.
In `/vendor/etc/camera/com.qti.sensormodule.cam00_none_eureka_og01a1b_left_csi4.bin`
and `...cam01..._right_csi1.bin`, the raw width is a `u16` at `0x1303` (640)
and the raw height a `u16` at `0x1307` (513). `ir1280.sh` checks the six bytes
`80 02 00 00 01 02` there, writes 1280 and 1025 into a copy in RAM and
bind-mounts it. On another build, search the file for `80 02` followed two
bytes later by `01 02`, and update the offsets in `patch_module`.

### 3c. Replacement libgammacorrection (RAM, every boot)

The sensor service converts each RAW10 frame to 8-bit with `GammaCorrection`
from `/odm/lib64/libgammacorrection.so`. With a 1280×1024 frame and a 640×512
output buffer the stock code overflows the buffer and the service crashes.
`tools/gammashim` is a drop-in replacement: identical output for stock-size
frames, a 2×2 average for 4× frames (trackers keep getting 640×512), and a
full-size copy for the IR app.

To port it:

1. Compare the exports: `llvm-nm -D --defined-only` on the stock library must
   list the same 12 symbols as `gammashim.cpp`'s `__asm__` names.
2. Confirm the object layout from the stock constructor's disassembly:
   a libc++ `std::function` at 0x00 (0x30 bytes), `double gamma` at 0x30,
   `u16 format` at 0x38, threshold bytes at 0x3a and step bytes at 0x4a, at most
   0x60 bytes in total. The `static_assert`s encode this.
3. Compare every curve with the stock library:
   `gtest /odm/lib64/libgammacorrection.so maps > stock.txt`, the same for the
   new build, then compare the `c=1` and `c=2` lines (those are the curves the
   service uses; `c=0` is an approximation in the replacement). If they differ,
   re-measure `gamma_tables.h` from the stock library's `maps` output.
4. Bench and exactness: `GAMMASHIM_DIR=<scratch dir>/ gtest <lib> bench
   <1280x1024 RAW10 file> <scratch>/dst.bin 300 <scratch>/out.bin`.

### 3d. Reported camera size (in the sensor service)

The service reports each stream's size from the camera driver, which now says
1280×1024, while the frames are 640×512. The trackers compare the two and abort
(`image.strideInBytes() == imageFormats()[camIdx].stride()`). The replacement
library patches the function that builds that list, `buildCameraConfigurationList`
(not exported, at `0x8c940` in the v79 service), to report the front cameras as
640×512.

To find it on another build: in Ghidra, find the strings the service logs while
building its camera configuration and follow their references. It fills a
vector of 0x78-byte entries `{u32 camera id, u32 stream type, u32 width,
u32 height, u32 stride, u16 format, ...}`. Then:

- set `kBcclOff` to its offset in the service binary (file offset 0 = load base),
- copy its first 64 bytes into `kBcclHead` (the hook refuses to patch when they
  differ, so a wrong offset is harmless),
- check that its first 16 bytes contain no PC-relative instructions; the
  trampoline copies them as they are.

The library logs `hook: buildCameraConfigurationList patched` and the
`config cam N: 1280x1024 ... -> 640x512` lines to
`/dev/quest3-ir-session/gammashim.log`.

### 3e. Restarting the sensor service

The sensor service has to restart to load the mounted files. On v79 three
things then stay broken until they are restarted too: `calibration_svr` can
stay stopped (compositor: "Passthrough has no valid calibration data"),
`mrsystemservice` stops receiving color frames ("Frame Color delayed"), and
the compositor no longer asks for passthrough (`mr_passthrough:0` in
TrackingFidelityService). `restart_stack` in `ir1280.sh` handles all three.
On a new build, watch the same log lines after a restart.

Never pipe the sensor service's `lshal debug` output into `head`: the broken
pipe kills the service. Write it to a file instead.

### 3f. The IPD overlay after a compositor restart

Killing the compositor breaks the IPD overlay (the lens-distance display that
appears when you turn the wheel). The overlay reads the lens sensor through a
sensor direct channel of its own. When the compositor restarts, SensorService
cleans up a leftover channel of the old process about 2 s late. That cleanup
unregisters a channel number in the sensors HAL that the new compositor's
first channel, the overlay's, has just been given. The HAL log shows it as
`Direct Channel Unregister ChannelId:3` right after `Allocated direct channel
handle 3`, and `dumpsys sensorservice` lists the same HAL channel handle twice.
The overlay's shared memory then never receives another event.

`tools/ipd_repair.js` checks that channel and, when it is dead, gives the same
`IadSensor` object a fresh channel. It never destroys the dead one, because
destroying it would unregister a number that another client may own by then.
`ir-headset --repair-ipd` runs it. `restart_stack` calls it 10 s after the
compositor restart, and Start IR calls it before hooking. On a new build, find
the global through the strings `Using IAD sensor direct channel` (the
initializer stores the object) and `Initial Ipd: %f` (the overlay). Then check
the layout: package string at 0x00, fd at 0x18, event memory at 0x20, its size
`0x68` at 0x28, channel id at 0x30. Update the `V79` block. The script does
nothing when the bytes do not match.

### 3g. After any sensor service restart: parfait

A restart can also leave the `parfait` daemon hung. `trackingservice` then aborts
every 12 s with `State transition appears stuck (SLEEP->STANDBY,
curObserver:bolt)` and passthrough stays black. `setprop ctl.restart parfait` fixes
it. `settle_stack` in `ir1280.sh` watches the crash log and does this.

## 4. Full-size colour

Background: [docs/full-size-colour.md](docs/full-size-colour.md). It needs the
switchable camera firmware. Every file is copied to RAM, patched there, checked by
SHA-256 and bind-mounted; the script stops when the stock file is a different one.

- **Sensor modules** (`...cam04_none_eureka_imx471_left_csi0.bin`, `...cam05...`):
  `patch_colour_module` changes raw size, line and frame length, pixel clock and
  frame rate. On another build, search for the stock values
  `00 0a 00 00 0a 07 00 00` (line length 2560, frame length 1802).
- **`libtrackingengines.so`**: one branch at `0x18e5d74`. Without it tracking
  aborts with `std::floor(1. / scale) > 0.0`. Find it through that string.
- **`libxrthal_qc_sysprops.so`, `com.qti.chiusecaseselector.so`**: the names of the
  `persist.vendor.camera.multistream.*` properties, replaced with `debug.qir.*`.
  Do not set the `persist` ones: they survive a reboot, and a camera service that
  fails with them at boot leaves you without root to undo it.
- **`camera.qcom.so`** (NEW version only): seven patches, listed with their purpose
  above `patch_chip_module`. Start with the OLD version, which does not need them.
- **Raw frames** (both versions): `ir-rawcolour` (`headset/rawcolour.cpp`) is a client of
  the sensor service, see the section below.
- **Compositor**: the decoder replaces the 2328×1748 or 4160×3120 camera
  textures and uses the same uniform layout as the IR hook (section 1).

Test the RAM steps first; a reboot clears them. If the camera service keeps
crashing, reboot.

### The raw frame reader

`ir-rawcolour` calls Meta's `/system_ext/lib64/libvrsensors-hidlwrapper.so` and
opens the camera system `color` with the purpose `cam2bridge`. It has no build check
of its own. Check these on a new build:

- **Exported symbols:** a missing one stops it with `dlsym <name>`. Compare the
  `must(...)` names with `llvm-nm -D --defined-only` on your library. The
  `ImageBuffer` constructor it interposes is a symbol of `libimagebuffer`; if that
  one changed there is no `dlsym` error, only `0 raw buffers`.
- **Vtable slots** of the stream object: 2 (`addTo`) and 5 (`setCallback`). Nothing
  checks these, and a wrong slot calls the wrong function. Confirm them in Ghidra
  before the first run.
- **Stream list:** `getConfiguration` returns 120-byte entries that start with camera,
  stream type, width, height, stride and format. The raw stream is type 2 and the
  YUV stream type 13. The helper prints every entry, so compare them with your
  camera sizes.
- **Raw buffers:** RAW10, 4656×3496, 5840 bytes a row, 20418560 bytes in total. Other
  values stop it with `not the tested layout`. The buffer is shown to the GPU as an
  RGBA8 image of 1280×3988 (the same number of bytes). If the size changes, pick a new
  view size and change it in `rawcolour.h`. The decoder has the numbers written out:
  search `tools/colour_decode.js` for 1280, 3988, 5840, 4656 and 3496, and
  `tools/colour_decode.c` for `RAW_W`, `RAW_H` and `BIN_W`.
- **Frame sets:** records of 0x60 bytes from offset 8, with their count at `0x3c9`.
  In a record: camera at 0x00, buffer index at 0x04, stream type at 0x08, exposure at
  0x18, gain at 0x20, capture time at 0x40, publish time at 0x50. Nothing checks these.

With `ir1280.sh colour-raw` active, run `ir-rawcolour --seconds 5 --detached` on its
own first. It should print `RAW COLOUR READY`, then `stopped` with about 25 frame sets
a second.

## 5. Testing checklist

- `ir1280.sh status`: three mounts, the hook line, `2x2 bin`, 26 full-size copies.
- No tombstones from `trackingservice`; `Vega: [INSIGHTS] Mode=...6DoF` in logcat.
- Hand tracking: `HTEngine: Hand Tracking Processed FPS = 25.00 Hz`.
- Color cameras 4 and 5 at 50 fps (`CameraFPS` lines of the sensor service).
- IR: `read directly from the sensor service's copies` in the controller log; in
  the status file `ingest.direct` true, `ingest.thread` `wake`, `ingest.tornFrames`
  0, and `drawThread.refreshMaxUs` well under a millisecond.

## 6. Sending a port back

Open a pull request that adds your build next to v79 (keep v79 working):
a table of build string, offsets and byte checks per build is enough, plus the
test results above. Do not add Meta binaries, firmware images, or anything from
`/persist` to the repository: the tools patch each headset's own files.
