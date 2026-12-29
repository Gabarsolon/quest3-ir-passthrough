# Direct ICameraProvider client — plan to capture 1280×1024 IR without the VR session

## Why
The front OG01A1B tracking cams can run at full 1280×1024 only via an MCU reg patch
(see `docs/ir-full-resolution.md`). But the live Horizon OS pipeline is bonded to the
native **binned 640×512** mode for SLAM: any 1280-derived image breaks head/hand/controller
tracking, so the passthrough/tracking session collapses before a frame can be grabbed, and
no consumer fills a 1280 buffer. The repo's irfeed approach only *piggybacks* on the running
session's dma-bufs, so it cannot capture 1280.

The remaining viable path: a standalone root client to the vendor camera HAL
`vendor.oculus.hardware.sensors@1.0::ICameraProvider` (hwbinder/HIDL), opening the front cam
with a raw/1280 stream directly — no VR runtime, no SLAM. Cams stream for whoever opens them.
Run with the headset idle in the 2D menu (front cams free), MCU flashed to 1280.

## Interface (reconstructed from /odm/lib64/vendor.oculus.hardware.sensors@1.0.so)
Service: `vendor.oculus.hardware.sensors@1.0::ICameraProvider/default` (lshal: served, pid varies).

ICameraProvider methods (exact signatures, demangled):
- `getProperties(cb(Result, hidl_vec<CameraProperties>))` — enumerate cameras/IDs.
- `getStream(hidl_string purpose, hidl_string cameraId) -> sp<ICameraStream>`
- `getStreamForAllActiveSlots(hidl_string purpose) -> ...`
- `getStreamController(hidl_string, hidl_string)`
- `controlStreams(hidl_vec<sp<ICameraStreamControlTarget>>, StreamCommand)`
- `getRawImageMode()`
- `getCalibrationData(uint32, cb(Result, hidl_handle))`
- `getChannels(cb(ChannelSettings))` / `setChannels(ChannelSettings)`
- `getPurposeMetadata(hidl_string, hidl_string, cb(Result, PurposeMetadata))`
- `applyMuxModes`, `getCameraMuxModeConfig`, `registerMuxModeTransitionCallback`,
  `setMipiClockRate`, `get/setUtilityFrequency`.

ICameraStream methods:
- `getConfiguration(sp<ISensorClient>, cb(Result, CameraStreamConfiguration))` — config incl. dma-buf.
- `getMetadata(cb(Result, CameraStreamMetadata))`
- `prepareStream(...)`, `streamControl(sp<ISensorClient>, StreamCommand)`
- `setCameraSyncMode(CameraSyncMode)`, `setPhaseOffset(uint64)`, `setConfigUpdateHandling(...)`,
  `writeSessionOcalData(hidl_string, hidl_vec<uint8>)`.

ISensorClient (client must implement; identity token, NOT a frame callback):
- `getSensorClientInfo(cb(Result, SensorClientInfo))` — return client info. One method.

Frames: delivered as `native_handle`/`hidl_handle` dma-buf inside `CameraStreamConfiguration`
(Parcel uses writeNativeHandleNoDup). Client maps the dma-buf and polls for new frames
(same as irfeed), no push callback.

## Call chain
1. `ICameraProvider::getService("default")`.
2. `getProperties` -> find the front OG01A1B camera id(s).
3. implement + hold an `ISensorClient`.
4. `getStream(purpose, cameraId)` -> `ICameraStream`.
5. `getConfiguration(mySensorClient, cb)` -> dma-buf handle + width/height/stride (expect 1280×1024,
   RAW10 stride 1600 if raw, or mono8 if processed).
6. `streamControl(mySensorClient, START)`.
7. map dma-buf, poll, dump a frame; RAW10 unpack -> PNG on PC.

## Purposes + camera IDs (from runtime logcat `FrameSetDispatcher` + `purpose:` lines)
Cameras (frameset index → sensor): 0,1 = front OG01A1B; 2,3 = lateral OV7251; 4,5 = RGB imx471.
Buffer counts seen: `{0,2}{1,2}{2,2}{3,2}` (tracking cams, 2 buffers) `{4,13}{5,13}` (RGB, 13).
Valid `purpose` strings: `passthrough`, `ocal`, `cam2bridge`, `active_slots`, `constellation`,
`hand`, `object`, `mr_monochrome`, `iobt`, `iot`, `ambient_controller`, `exposure_control_world`,
`projector_assisted_depth`. For the front IR mono stream try **`mr_monochrome`** first (then `hand`/`object`),
`cameraId` likely `"0"`/`"1"` (confirm with `getProperties`). Resolution follows the sensor+sensormodule,
so flash MCU→1280 and bind-mount the 1280 sensormodule before opening, then the stream config is 1280.
Open with the headset IDLE in the 2D menu (no VR session → front cams free → no SLAM conflict).

## Still TODO (to compile a working client)
- Reconstruct HIDL types: `CameraStreamConfiguration`, `SensorClientInfo`, `CameraProperties`,
  `ChannelSettings`, enums `StreamCommand`, `Result`, `CameraSyncMode`, `MipiClockRate`.
- Find valid `(purpose, cameraId)` strings the VR runtime uses (grep logcat / getPurposeMetadata /
  getProperties output).
- Write `.hal` subset + run `hidl-gen`, OR hand-write headers matching the vtable; link
  `vendor.oculus.hardware.sensors@1.0.so` + `libhidlbase`/`libhidltransport`/`libutils`/`libcutils`.
- NDK cross-compile (aarch64-linux-android), push to `/dev/quest3-ir-session`, run as root with
  the headset idle (front cams free), MCU at 1280.

## Build environment (ready)
WSL Ubuntu-24.04 distro provisioned (isolated from the PS3 distros). `hidl-gen` installed via apt
(`apt-get install hidl-gen`, v10.0.0+r36) — no AOSP build needed. NDK r30 at
`%LOCALAPPDATA%/quest3-ir/build/android-ndk-r30` (usable from WSL via /mnt/c or install in-distro).
Plan: write minimal `.hal`, `hidl-gen -L c++-headers -L c++-sources`, compile client + ISensorClient impl, NDK build, push.
Validation trick: match the generated interface hash to the device's (iterate `.hal` struct fields until hashes match → ABI correct).

## Struct layouts (reconstructed so far, from vendor::...::{read,write}EmbeddedToParcel)
- transaction codes: getStream (provider) — TBD; getConfiguration (stream) = **4**; it `writeStrongBinder(ISensorClient)`
  then transacts → client MUST host an `ISensorClient` Bn.
- `CameraStreamConfiguration` (writeEmbeddedToParcel @0x24b400 / read @0x24b3a0): begins with a
  **`hidl_vec<X>`** — ptr@offset0, u32 count@offset8, each element **0x78 (120) bytes**. X = a per-buffer
  config holding the dma-buf `native_handle` + dims (needs its own field reconstruction; nested struct).
- `SensorClientInfo` emb @0x24a0a0/0x24a0b0 (what the client returns); `CameraProperties` emb @0x24a... ;
  `ChannelSettings` = `hidl_vec<u32>` (ptr@0,count@8,elem 4B).
- HAL log (libxrcamerahal addStream) names the per-stream fields: `format(u32) width(u32) height(u32)
  streamType(enum) numBuffers(u32) pipeline(int)` + handle + stride — use these as field hints for X.
- enums still needed: `Result`, `StreamCommand` (need START value), `CameraSyncMode`, `MipiClockRate`.

## Full struct map (from vendor::...::writeEmbeddedToParcel decompiles) + frame-path finding
Element/field sizes (offset of embedded members, element strides):
- `CameraStreamConfiguration` = `vec<X>`, X = **0x78 (120) bytes, pure POD (no embedded handle)** → it's
  stream SETUP (per-slot format/width/height/stride/numBuffers/pipeline per the libxrcamerahal addStream log), NOT the frame buffers.
- `ImageBufferHandle` = { hidl_handle image@0; hidl_handle metadata@0x10 } — **this carries the dma-bufs**.
- `CameraMetadata` = vec<hidl_handle>(elem0x10)@8/0x10 + vec<?>(elem0x20)@0x18/0x20.
- `CameraStreamMetadata` = vec<Y>(elem 0x28)@0/8, Y has embedded members.
- `SensorInfo`/`CalibrationData`/`ControllerCalibrationData`/`MotionSensorProperties/Metadata` = hidl_strings/vecs.
- `CameraProperties` = {... hidl_string@8, hidl_string@0x18 ...}.
- `ChannelSettings` = vec<u32>. `FmqConfig`/`ImageMetadataBufferHandle` present (FMQ path).

IMPORTANT consequence: frames are NOT a single dma-buf inside `CameraStreamConfiguration`. They arrive as
`ImageBufferHandle` (image+metadata handles), likely via an FMQ (`FmqConfig`) or a buffer-exchange, not a
simple "map the config handle" poll. So the client needs the buffer-exchange/FMQ machinery too — bigger than first scoped.
This is a genuine multi-session driver-client build (host ISensorClient Bn + reconstruct full .hal incl. these
structs + wire the frame-delivery path). All groundwork above is saved so the next run starts at `.hal` authoring.

## 2026-12-27 evening: working client (tools/ircap.cpp) + where 1280 is blocked
- `tools/ircap.cpp` drives Meta's wrapper `/system_ext/lib64/libvrsensors-hidlwrapper.so` via dlsym (no .hal needed).
  Order: createCameraProvider -> getStreamInternal(cameraSystem, clientName, optional purpose) -> stream()
  -> setCallback (vtable slot 5) + addTo(compositeStream) (slot 2; registers the client, else getConfiguration=2)
  -> getConfiguration -> getMetadata (hands over the image dma-bufs: 13 mono8 + 13 x 32 KiB metadata per cam) -> start.
  Usage: `ircap worldTracking mr_monochrome ircap <frames>`. Registry keys are `<purpose>_<cameraSystem>`.
  VERIFIED: real 640x480 lateral IR frame captured this way (own client, no piggyback).
- Never pipe `lshal debug` into `head`: the HAL gets SIGPIPE and the sensor stack restarts. Write to a file.
- HAL pipeline: camx RAW10_NATIVE (dims from sensormodule raw) -> GammaCompressionTransform -> mono8 gamma buffer
  (size from /vendor/etc/peripheralconfig/pcl_config.bin, protobuf: Glacier 20.40.90.63.{22,23}=640x513 raw,
  20.40.120.30.1.{1,2}=640x512 out; 20.40.120.10.{4,5}=2,2 likely the 2x factor).
- Sensor at 1280 sends 1025 lines: raw 1024 -> IFE "Timed out waiting for results" (no frames).
  raw 1025 -> frames flow, but the HAL always uses `GammaCorrection::applyRAW10ApproxPoint5Offset` (0.5x) and writes
  513 rows into a 512-row buffer -> SIGSEGV loop. Still 0.5x after patching pcl out to 1280x1024 + raw 1280x1025
  (pcl_full.bin) with sm_patched. So the 0.5 factor comes from elsewhere (pcl 120.10 = 2,2 is the next candidate, or code).
- Next: patch pcl 20.40.120.10.4/5 from 2 to 1 (with pcl_full + sm_patched); or set pcl out to 640x513 so the 0.5x
  path fits (then the full-res data is only in the HAL's RAW10 input buffers: read them with tools/hdump.c).

Proxy `_hidl_*` methods decompiled (transaction codes + parcel marshalling),
at: `getStreamForAllActiveSlots`@0x197500, `getStream`@0x196f10,
`streamControl`@0x1aa700, `getConfiguration`@0x1aa0f0, `prepareStream`@0x1a9d60,
`getRawImageMode`@0x198eb0, `controlStreams`@0x197ea0, `getChannels`@0x1989c0.
If hand-marshalling instead of hidl-gen, read these for the exact codes.
