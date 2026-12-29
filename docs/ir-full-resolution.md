# Full-resolution (1280×1024) IR on the tested Quest 3

**Result: the OG01A1B front IR cameras can be driven at their native 1280×1024
instead of the stock binned 640×513. The sensor-side change works and streams.
The remaining blocker to a *usable* mode is the tracking consumer, which is
hardcoded to a 0.5× working scale.** Tested on Eureka build
`51154110174900520`, SyncBoss firmware hash `f7bcded4e629` (ver 1.12.0).

This supersedes the "no full-resolution stream found" conclusion in
[ir-resolution.md](ir-resolution.md): there is no full-res *Android/camx* mode,
because these cameras are not driven through camx — they are driven by the
**SyncBoss MCU** firmware, where the readout mode is a register table.

> All changes here are RAM-mounts plus a reflashable MCU update. No partition is
> written. See [Reversibility and recovery](#reversibility-and-recovery). Keep
> root temporary (see [root-access.md](root-access.md)); nothing here is
> persistent beyond the MCU flash, which is force-reflashed back to stock.

## Where the resolution actually lives

The monochrome tracking cameras (2× OG01A1B front, 2× OV7251 lateral) are
configured and timed by the **SyncBoss microcontroller** (a Nordic nRF on SPI
`a88000.spi:syncboss_nrf@0`), not by the SoC camera stack. The image data still
flows over MIPI CSI → CSID/IFE (camx) → `libxrcamerahal` → the Oculus tracking
consumer, but the sensor's **readout window / binning** is set by the MCU over
its own I²C, from a register table baked into the MCU firmware.

Evidence: only the SyncBoss firmware (`/odm/firmware/syncboss*.bin`) references
`og01a1b`; `cam_mgr_og01a1b.c` strings live in `syncboss-app.bin`; the sensor
module files `/vendor/etc/camera/com.qti.sensormodule.*og01a1b*.bin` carry only
metadata (one 640×513 mode), not the register tables.

## SyncBoss firmware layout

`/odm/firmware/syncboss.bin` (the image `fw_init` flashes, per
`/odm/etc/fw_init.cfg` `[syncboss] path`) is an archive:

| Region | Offset | Contents |
|---|---|---|
| SPL bootloader | `0x0`–`0x1000` | nRF second-stage loader (verifies + launches the app) |
| App | `0x1000`–end | `syncboss-app.bin` verbatim |

The app has a header at its start (archive `0x1000`):

| App offset | Field |
|---|---|
| `+0x00` | magic/id `0x48654164` |
| `+0x04` | **header CRC32** (`0xda61ef4e` stock) |
| `+0x08` | header length word (`0x2e`) |
| `+0x0c` | byte-order marker `0x01020304` |
| `+0x10`,`+0x14` | version words |
| `+0x20`..`+0x2b` | 12-char build hash (`f7bcded4e629`) |

## The OG01A1B register table

Inside `syncboss-app.bin` at file offset ≈ `0x52244` is the OmniVision register
list, entries `{u16 reg (LE), u8 value, u8 pad=0}`. Stock values decode to the
full window read then 2× binned down to 640×513:

| Register(s) | Stock | Meaning |
|---|---|---|
| `0x3800`–`0x3807` | X 8..1287, Y 8..1033 | crop window ≈ 1280×1026 (already full) |
| `0x3808/09` | `0x0280` = 640 | output width |
| `0x380a` (+ `0x380b` default `0x01`) | `0x0201` = 513 | output height |
| `0x3814/15` | `0x22` | X/Y subsample (2×) |
| `0x3820/21` | `0x60` / `0x05` | binning/format bits |
| `0x380c/0d` | `0x046a` = 1130 | HTS (line length) |
| `0x380e/0f` | `0x06e8` = 1768 | VTS (frame length) |

So **640×513 is the full frame binned 2×**, not a smaller readout. Reference
full-res values were cross-checked against the mainline Linux `og01a1b` driver
(`drivers/media/i2c/og01a1b.c`, GPL-2.0).

### Full-resolution patch (in-place, body only)

Change these value bytes (file offsets in `syncboss-app.bin`); keep HTS/VTS so
the MCU's shutter/IR-LED sync is undisturbed (lower frame rate, valid readout):

| File offset | Register | Stock → Full-res |
|---|---|---|
| `0x525c6` | `0x3808` | `0x02` → `0x05` (width 1280) |
| `0x525ca` | `0x3809` | `0x80` → `0x00` |
| `0x525ce` | `0x380a` | `0x02` → `0x04` (height 1024) |
| `0x525d2` | `0x3814` | `0x22` → `0x11` (no subsample) |
| `0x525d6` | `0x3815` | `0x22` → `0x11` |
| `0x525da` | `0x3820` | `0x60` → `0x40` (no binning) |
| `0x525de` | `0x3821` | `0x05` → `0x04` |
| `0x523d0` | repurpose `0x3826=0x00` → `0x380b=0x00` | gives exact 1024 (else `0x380b` defaults to `0x01` → 1025) |

All edits are in the app **body**, which the SPL does not checksum (next
section), so no CRC fix is needed. Splice the patched app back into the archive
at `0x1000`.

To match the host, also declare 1280×1024 in the two
`com.qti.sensormodule.*og01a1b*.bin` files (in-place, same size):
`streamConfiguration` width @ `0x1303` (640→1280) and height @ `0x1307`
(513→1024), and the `sensorDriverData` dimensions @ `0xf7c`/`0xf80`
(640/512→1280/1024).

## SPL integrity check (header only)

The SPL verifies the app before launching it, but the check covers **only the
42-byte metadata header**, not the code/registers:

```
expected = *(app + 4)                      # 0xda61ef4e
computed = crc32(0, app + 8, *(app+8) + *(app+0x10) - 8)   # len = 0x2e + 4 - 8 = 42
launch app iff expected == computed
```

Standard reflected CRC32 (poly `0xEDB88320`), seed 0, final XOR — i.e. zlib
`crc32`. Confirmed: `crc32(app[8:8+0x2a]) == 0xda61ef4e`.

Consequence: patching registers in the body is fine. **Do not touch bytes in
`app[8:0x32]`** (version/hash/sizes) — e.g. bumping the build hash at `0x20` to
force an update breaks this CRC and the SPL refuses the app (symptom:
`syncboss open ... failed to increment streaming client count (-110)` /
`Failed Syncboss Init`).

## Flashing the MCU

`fw_init` only flashes when the MCU's running version differs from the expected
version in `/odm/etc/versions_info.txt` (`SYNCBOSS_FW_HASH`). Force an update by
bind-mounting a `versions_info.txt` with a changed hash — **not** by editing the
app header.

The MCU must be idle (not streaming) or `meta_swd` returns
`Cannot update firmware while the MCU is busy`. Stock boots flash before
sensors start; to flash live, stop the streaming client first.

```sh
# 1. stage patched files somewhere writable, e.g. /data/local/tmp/fr/
#    (syncboss.bin = SPL + patched app;  versions_info.txt with changed SYNCBOSS_FW_HASH)

# 2. bind-mount over the read-only /odm targets (RAM only, reverts on reboot)
mount -o bind /data/local/tmp/fr/syncboss.bin      /odm/firmware/syncboss.bin
mount -o bind /data/local/tmp/fr/versions_info.txt /odm/etc/versions_info.txt

# 3. quiesce the MCU
stop vendor.oculus.sensors-hal-1-0
stop vendor.oculus.hardware.sensorlock-service
# wait until /sys/devices/virtual/misc/syncboss0/spi/control/streaming == 0

# 4. flash (oneshot: use `start`, not ctl.restart)
start fw_init
# watch: dmesg | grep "Update Progress"  → "firmware update success!" (~20–40 s)

# 5. restore the stock versions_info BEFORE restarting the HAL, or SensorService
#    aborts: syncboss_init(): rc: -84 (HAL/FW version mismatch)
umount /odm/etc/versions_info.txt

# 6. bind the patched sensor modules, then restart the stack
mount -o bind /data/local/tmp/fr/og_left.bin  /vendor/etc/camera/com.qti.sensormodule.cam00_none_eureka_og01a1b_left_csi4.bin
mount -o bind /data/local/tmp/fr/og_right.bin /vendor/etc/camera/com.qti.sensormodule.cam01_none_eureka_og01a1b_right_csi1.bin
start vendor.oculus.hardware.sensorlock-service
start vendor.oculus.sensors-hal-1-0
```

The firmware version check can also be disabled entirely with
`setprop persist.vendor.syncbosshal.disable_fw_version_check true` or env
`SYNCBOSS_DISABLE_FW_VERSION_CHECK=1` (per a `libsyncboss.so` string), but the
`versions_info` method is used here because it is a clean RAM-mount.

## Result and the remaining blocker

With the patched MCU + sensor modules, the sensor streams **1280×1024**. This is
confirmed by the compute-tracking consumer aborting with:

```
[CT] Check 'std::abs(scale - intrinsicsScale) < 1e-2' failed:
     std::abs(scale - intrinsicsScale): 0.5
```

`0.5 = 640 / 1280`: the tracking stack runs at a fixed 0.5× *working* scale of
the calibration. The **factory calibration already describes 1280×1024** for
these cameras (`/persist/calibration/camera_calibration.json`, OG01A1B
`ImageSize = [1280, 1024]`), so the geometry is valid; the consumer simply
refuses a stream that is not at its expected 0.5× working resolution and
crash-loops (`libdevicesensors`).

So a usable full-resolution mode needs one of:

1. Patch the tracking stack's working scale from 0.5 to 1.0 (RE of
   `libdevicesensors` / the `[CT]` consumer). Calibration already supports it.
2. Run a separate consumer that requests 1280×1024 directly, with system
   tracking disabled.

One physical sensor has one hardware mode at a time, shared by tracking and the
passthrough view, so "full res only for the view" is not possible without a
software path that downscales a 640 copy for tracking.

## Solved: bin in the sensor service (v1.1.0, 2026-12-27)

The last paragraph above named the way out: keep one 1280×1024 sensor mode and
make the 640×512 copy for tracking in software. That copy is made where the
sensor service already converts RAW10 to 8-bit, in `libgammacorrection.so`:

1. **MCU table, 9 values** (`tools/mcu1280.py`). The earlier 7-byte patch left
   `0x3778=0x10` and `0x4509=0x80` at their binning values; with them the sensor
   sent real pixels only on even lines (odd-line mean 8 against 108). Setting
   both to `0x00`, as every full-size mode in the Linux `og01a1b`/`ov9282`
   drivers does, gives all 1024 lines (even/odd means 105.5/105.5).
2. **Sensor modules**: raw size 1280×1025 (1024 image lines + 1 embedded line).
   With 1024 the front cameras deliver nothing.
3. **Replacement `libgammacorrection.so`** (`tools/gammashim`). The stock
   gamma step never scales: given 1280×1024 RAW10 and a 640×512 output buffer it
   writes 1.31 MB into 327,680 bytes and the service crashes. The replacement
   averages 2×2 (then the same curve) when the source holds 4× the
   destination's pixels, is byte-identical to stock otherwise, and writes the
   full-size frame to `/dev/quest3-ir-session/full/<buffer inode>.raw` plus a
   completion index (`index.bin`). The compositor hook maps these files itself
   (direct frames, no `irfeed`), and sleeps on the index's wake word (version 2),
   which the library bumps and futex-wakes after each finished copy.
4. **Reported size**: the service still reports the driver's 1280×1024 to the
   trackers, which abort on the stride mismatch. The library patches
   `buildCameraConfigurationList` (`0x8c940`) in memory to report 640×512.

The `scale - intrinsicsScale` abort above does not happen: the trackers get
640×512 frames and 640×512 configuration, exactly as with stock firmware.
Measured after the change: 6DoF head tracking, hand tracking at 25 Hz, color
passthrough at 50 fps, IR at 60 frames/s per eye at 1280×1024. The bin plus
full-size copy costs about 1.1 ms per frame in the sensor service (NEON, exact
table lookup through `tbl`).

Restarting the sensor service needs three follow-ups on v79:
`calibration_svr` may stay stopped, `mrsystemservice` must be restarted, and
the compositor must be restarted so it asks for passthrough again.
`tools/ir1280/ir1280.sh` does all of it.

A standalone camera client was also tried (`docs/icameraprovider-client.md`):
it gets the same shared 640×512 output as every other client, so it cannot
give more resolution by itself.

## Reversibility and recovery

* The bind-mounts are RAM only and vanish on reboot. No partition is written.
  `/persist` calibration is **never** written (bind-mount only if needed).
* The **MCU flash is persistent**. Because the patched app reports the stock
  version (`f7bcded4e629`), a reboot will **not** auto-restore stock (fw_init
  sees a version match and skips). Restore stock explicitly by force-reflashing
  with the stock `/odm/firmware/syncboss.bin` (unmount every bind over it first)
  and a changed `versions_info` to force the flash, then restore `versions_info`
  and restart the sensor services.
* Verify the staged/`/odm` image is stock by reading the register byte at
  archive offset `0x1000 + 0x525c6` (`0x02` = stock, `0x05` = patched) and the
  build hash at `0x1004` (`f7bcded4e629`).
* A bad MCU app leaves sensors/tracking down (kernel `meta_swd`/syncboss WARNs,
  SensorService aborts); the fixes above recover it without a reboot.
