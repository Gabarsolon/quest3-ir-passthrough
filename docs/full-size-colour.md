# Full-size colour passthrough

The two colour cameras (Sony IMX471) have 4656×3496 pixels. Stock passthrough
runs them binned to 2328×1748. Quest IR can switch them to full size and show a
4160×3120 picture per eye. Horizon OS v79, build `51154110174900520` only.

## Why the full-size picture starts out pink

The IMX471 is a Quad Bayer sensor: each colour sits in 2×2 blocks of pixels. In
the binned mode the sensor merges each block, so the camera processor gets the
plain Bayer pattern it expects. At full size it gets the blocks, reads them as
plain Bayer, and the colours come out wrong (pink). The headset's camera
pipeline has no step that rearranges the pattern (remosaic).

## The two versions in the app

| | NEW (`ir1280.sh colour-chip`) | OLD (`ir1280.sh colour-raw`) |
|---|---|---|
| Colour | merged by the camera receiver, processed like stock | computed on the GPU from the raw frames |
| Fine detail | brightness detail from the raw frames, every pixel | the camera image and the raw frames |
| If a raw frame is missing | plain 2328×1748 colour | falls back to the camera image's estimate |
| GPU | about 55-63 % in total at 90 Hz | higher |

Both deliver 24-25 pictures a second. The sensor needs 33.3 ms to read a
full-size frame, so 30 is the limit in this mode.

**Colour itself is not full size.** The sensor repeats its colour pattern every
4 pixels, and the video format between the camera and the compositor stores one
colour value per 2×2 pixels. NEW has 1164×874 colour values per eye, the same as
stock passthrough. What full size adds is brightness detail, which is what makes
text and texture readable.

## How it works

1. **Camera MCU, once per headset.** The SyncBoss MCU starts the cameras. Its
   IMX471 driver already holds the 4656×3496 mode, but nothing selects it.
   `tools/mcu_custom_init/` fills the empty custom-init slot of the camera
   driver, which lets a register list from the HAL's own test path select the
   mode (`imx471_mode.c`), and corrects seven timing constants that assumed the
   stock mode (`imx471_timing.S`). Without the per-boot files nothing calls it, so a
   plain boot behaves like stock.
2. **Per boot, RAM only** (`tools/ir1280/ir1280.sh`). Patched copies of the
   headset's own files are bind-mounted: the two colour sensor modules (sensor
   size and timing), the tracking library (it aborts on the new frame shape), and
   two small camera libraries that make the camera stack hand out the RAW10
   frames. The raw-frame switch uses `debug.*` properties; the stock `persist.*`
   ones would survive a reboot.
3. **NEW only:** the sensor modules say "Quad Bayer", and a copy of
   `camera.qcom.so` gets seven small patches. The camera receiver (CSID) can merge
   each 2×2 block by itself. The driver only sets its enable and Quad Bayer
   bits; register `0x310` also needs the across and down bits (value `0x3d7202`),
   otherwise the picture has random vertical stripes.
4. **`ir-rawcolour`** (`headset/rawcolour.cpp`) is a client of the camera
   service that passes the raw frames to the compositor without copying them.
5. **The decoder** (`tools/colour_decode.c`, `.js`) runs in the system
   compositor. It makes our image on the GPU in a separate low-priority context
   and binds it in place of the camera's. Camera buffers are only read.

## Drawing without judder

- The compositor draws a frame in two halves. A new image is only swapped in
  at the start of a frame, otherwise the halves come from different pictures.
- The decoder's GPU work is split into short pieces, so the compositor can run
  in between.
- A decode finishes one or two display frames after its camera frame. Our image
  therefore needs the head pose of its own camera frame. Only the four camera pose
  fields are written into the compositor's uniform block: a copy of the whole block
  made the system panels judder, because the compositor updates their pose late.

## Settings

`/dev/quest3-ir-session/headset/colour.json` is read while the decoder runs; the
app writes it. `chipTexture` (app: Texture, 0.5 = 100 %, the default) is the share of the
fine detail that is kept although it may be noise. 0 gives a clean, smooth
picture that also loses faint texture.

## Limits

- Tested on one headset, mostly in a dim room.
- The headset gets warm. The app shows temperatures; it does not switch the mode
  off by itself.
- Combining the colour of several frames could give finer colour. Not built.

## Comparison pictures on the PC

`python tools/quest_pictures.py` saves both IR sizes and both colour sizes of one
eye, labelled and side by side. `--mode new|old` picks the version, `--eye
right` the other eye. Labels and side-by-side pictures need `pip install pillow`.
