"""Switch the Quest 3 front IR cameras to 1280x1024 by patching the SyncBoss MCU.

Once per headset: the MCU keeps its firmware across reboots. The patch is made
from the headset's own /odm/firmware/syncboss.bin; no Meta file is shipped or
stored by this project.

    python tools/mcu1280.py check     read the headset's image, show what would change
    python tools/mcu1280.py flash     patch and flash it
    python tools/mcu1280.py restore   flash the headset's own unpatched image back

    python tools/mcu1280.py check-switchable / flash-switchable
        (recommended; the app's "Flash camera firmware" does the same) leave the
        camera table stock and add the one missing
        piece of Meta's own "custom camera init" path instead, so 1280x1024 is
        switched on per boot by Full-res setup and a plain boot behaves like
        stock firmware: tracking works after a reboot without root.
        See tools/mcu_custom_init/custom_init.c.

Needs adb with root (adbd running as uid 0, e.g. Singularity/FuguQuest root) and
Horizon OS v79, build 51154110174900520. Other builds: see PORTING.md.

What changes: nine register values in the OG01A1B (front IR camera) table that
the MCU writes when it starts the cameras. Stock reads a 1280x1026 window and
the sensor bins and subsamples it to 640x513; the patch sets a 1280x1025 output
with binning off (1024 image lines plus one embedded-data line). The image
header the bootloader checks (app[8:0x32]) is never touched.

After flashing, hand and controller tracking only work while the per-boot setup is
in place (Quest IR app > "Full-res setup", or tools/ir1280/ir1280.sh setup).
It has to run again after every reboot. To go back, run `restore`.

The flash goes through the kernel's own updater (sysfs swd/update_firmware),
which skips the write-protected bootloader pages, so a failed write can be
repeated: the headset boots and the stock image can be flashed again.
"""
import argparse
import hashlib
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

BUILD = '51154110174900520'
STOCK_PATH = '/odm/firmware/syncboss.bin'
WORK = '/dev/quest3-ir-session/mcu'
APP = 0x1000  # app image offset inside syncboss.bin (the bootloader precedes it)

# (register, stock value, 1280x1024 value), in table order.
REGISTERS = [
    (0x3778, 0x10, 0x00),  # binning-mode analog setting; 0x00 in every full-size mode
    (0x3808, 0x02, 0x05),  # output width  640 -> 1280
    (0x3809, 0x80, 0x00),
    (0x380a, 0x02, 0x04),  # output height 513 -> 1025 (0x380b stays 0x01)
    (0x3814, 0x22, 0x11),  # horizontal subsample off
    (0x3815, 0x22, 0x11),  # vertical subsample off
    (0x3820, 0x60, 0x40),  # vertical binning off
    (0x3821, 0x05, 0x04),  # horizontal binning off
    (0x4509, 0x80, 0x00),  # binning-mode readout setting; 0x00 in every full-size mode
]


def table(values):
    """Table entries are u16 register (little endian), u8 value, u8 zero."""
    return b''.join(struct.pack('<HBB', register, value, 0) for register, value in values)


STOCK_BLOCK = table((r, s) for r, s, _ in REGISTERS)
FULL_BLOCK = table((r, f) for r, _, f in REGISTERS)

# Switchable image (flash-switchable). The HAL's test path reads
# /odm/etc/camera_init/<camera id>.txt when persist.vendor.syncbosshal.custom_camera_init
# is true and sends the list as SPI command 0x25; the MCU calls the camera
# type's write_custom_init slot, which is empty here. CUSTOM_CODE fills it for
# the OG01A1B: built from tools/mcu_custom_init/custom_init.c with
#   arm-none-eabi-gcc -mcpu=cortex-m4 -mthumb -mno-unaligned-access -Os
#   -ffreestanding -fno-stack-protector -fno-builtin -nostdlib
# (position independent; its only absolute addresses are checked below).
CUSTOM_CODE = bytes.fromhex(
    '2de9f04f2c4bd5b2d3f8fc4493f800654e2d85b007468846f6b24bd8002c49d0002322461846b3420ad3d0b905eb4505'
    '08eb050b4ff00009b14519d3002014e0d2f80cc01cea070f04d0117c012904d140ea0c0001331832e5e70229fad00220'
    '03e0164b98470028e0d005b0bde8f08fe3681f4203d109f101091834dce7d4f814a0daf82430019345465d45f3d06878'
    '2978ab788df80f3041ea0021ddf804c0daf81c000df10f030122e04703350028ebd0dae70120d8e70080012049a80200')
IMAGE_LENGTH = 0x5bc58      # v79 syncboss.bin: bootloader page, app, 64-byte trailer
CUSTOM_AT = 0x5bc60         # first free 8-byte boundary after the image (page 91)
OG01A1B_OPS = 0x5146c       # camera-type ops: name, type bit, then functions
CUSTOM_SLOT = OG01A1B_OPS + 0x60
# (offset, expected bytes): what CUSTOM_CODE relies on in this image.
CUSTOM_CHECKS = [
    (0x51464, b'og01a1b\0'),
    (OG01A1B_OPS, struct.pack('<II', 0x51464, 4)),
    (CUSTOM_SLOT, bytes(4)),                                     # write_custom_init: empty
    (0x2a848, bytes.fromhex('2de9f04f314983b0074601200ef0d8ff')),  # OG01A1B init
    (0x2a924, struct.pack('<II', 0x20018500, 0x200184fc)),        # its camera count, records
]
# Colour sensor modes (same switchable image). The IMX471 camera type's
# write_custom_init slot is empty as well; IMX471_CODE fills it and takes the
# IMX471 init slot (ops + 0x08) for a wrapper that puts the stock mode back.
# Built from tools/mcu_custom_init/imx471_mode.c with the flags above and
#   arm-none-eabi-ld -T (. = 0x5bd20; .text.entry, then .text.stock)
# imx471_write_custom_init at IMX471_AT, imx471_init_stock at IMX471_AT + 0x138.
IMX471_CODE = bytes.fromhex(
    '2de9f04f4a4b8846d2b2d3f8fc1393f810644e2a85b00746f6b200f2828000297fd002eb42024244444605254ff6ff70'
    'a2420fd1002289468c461046b24215d3052d28d100283cd14ff0000ab2453fd300203ae0237894f801c043ea0c238342'
    '02d1a578042d5ed80334e1e7dcf80ce01eea070f05d09cf81030012b05d140ea0e0001320cf1180cd8e7022b4dd1052d'
    'f7d0184619e014236b4303f5a92303f512734ff0000c6645ccd9ca68174218bf4a690cf1010c1cbf82f8265053641831'
    'f1e71c4b98470028bed005b0bde8f08fd9f80c301f4204d10af1010a09f11809b4e7d9f814b0dbf83c3001934546a542'
    'f2d06b78297841ea0321ab788df80f304ff6ff73994201d10335f0e7dbf83400ddf804c00df10f030122e0470028f3d0'
    'd3e70120d1e70320cfe70220cde700bf00800120f19702000d4bd3f8fc3370b413b970bc0b4b18470b4a0c4e117c0225'
    'c9b200229142f4d9dc68204218bf5c6902f101021cbf84f8265066641833f1e700800120f197020000840120704a0500')
IMX471_AT = CUSTOM_AT + len(CUSTOM_CODE)       # 0x5bd20
IMX471_STOCK_INIT_AT = IMX471_AT + 0x138
IMX471_OPS = 0x510b4        # camera-type ops: name, type bit, then functions
IMX471_INIT_SLOT = IMX471_OPS + 0x08
IMX471_CUSTOM_SLOT = IMX471_OPS + 0x60
IMX471_CHECKS = [
    (0x50a44, b'imx471\0'),
    (IMX471_OPS, struct.pack('<II', 0x50a44, 2)),
    (IMX471_INIT_SLOT, struct.pack('<I', 0x297f1)),                 # IMX471 init
    (IMX471_CUSTOM_SLOT, bytes(4)),                                 # write_custom_init: empty
    (0x297f0, bytes.fromhex('2de9f04fb44983b00546012010f004f8')),  # IMX471 init
    (0x29ad4, struct.pack('<I', 0x200183fc)),                       # its camera records
    (0x29ae8, struct.pack('<I', 0x20018410)),                       # its camera count
    (0x545c0, bytes.fromhex('12010a0013010a0014010300')),          # mode 0 register table
    (0x54a48, bytes.fromhex('0000a80d3012000014ae1341358200001e7e0000')),  # mode 0 facts
    (0x54a70, bytes.fromhex('0200d406')),                          # mode 2 facts (stock mode)
]
# IMX471 timing: seven places in the stock IMX471 code use the stock mode's frame
# period (11111 us, + 100 for the trigger) and row time (6.15 us) instead of the
# mode facts, which breaks shutter packet timestamps, trigger placement and
# exposure in the full-size mode. Each site gets a BL to a helper that reads the
# facts (stock mode: same values as before).
# Built from tools/mcu_custom_init/imx471_timing.S, linked at TIMING_AT.
TIMING_CODE = bytes.fromhex(
    'dff850c0dcf800c0dcf814c0dcf844c0dcf80cc00cf1640caceb02037047dff834c0dcf800c0dcf814c0dcf844c0'
    'dcf80cc00cf1640caceb02027047c06b90ed027a7047034a12685269526c92ed027a70470000fc830120d5f844b0'
    'dbf80cb000b5d3f80ee000bd6a6cd2687047dff81cc0dcf800c0dcf814c0dcf844c0dcf80cc00cf1640caceb0302'
    '7047fc830120')
TIMING_AT = IMX471_AT + len(IMX471_CODE)       # 0x5bea0
TIMING_PATCHES = [  # (offset, stock bytes, patched bytes)
    (0x293c0, '42f6673b', '32f09afd'),   # packet centre: movw fp, #11111 -> bl imx471_lat_fp
    (0x293fc, '42f66732', '32f084fd'),   # packet start:  movw r2, #11111 -> bl imx471_lat_r2
    (0x294e4, 'c3f52f52', '32f013fd'),   # next trigger:  rsb r2, r3, #11200 -> bl imx471_trig_r3_r2
    (0x294ec, '0b32', '00bf'),           #                adds r2, #11 -> nop
    (0x29244, 'c2f52f53', '32f02cfe'),   # set frame rate: rsb r3, r2, #11200 -> bl imx471_trig_r3
    (0x2924c, '0b33', '00bf'),           #                 adds r3, #11 -> nop
    (0x2985a, 'c2f52f52', '32f030fb'),   # init:           rsb r2, r2, #11200 -> bl imx471_trig_r2
    (0x2985e, '0b32', '00bf'),           #                 adds r2, #11 -> nop
    (0x33960, '9fed437a', '28f0bcfa'),   # set exposure:   vldr s14, =6.15 -> bl imx471_row_obj
    (0x340ae, '9fed167a', '27f019ff'),   # read exposure:  vldr s14, =6.15 -> bl imx471_row_cam0
]
TIMING_CHECKS = [(o, bytes.fromhex(old)) for o, old, _ in TIMING_PATCHES] + [
    (0x33a70, struct.pack('<f', 6.15)), (0x34108, struct.pack('<f', 6.15)),   # the literals replaced
    (0x292c8, struct.pack('<I', 0x200183fc)),                                 # set frame rate's camera records
    (0x295cc, struct.pack('<I', 0x200183fc)),                                 # trigger handler's camera records
    (0x29368, bytes.fromhex('5d69')),          # trigger handler: ldr r5, [r3, #20] (camera handle)
    (0x29392, bytes.fromhex('d3f80ee0')),      # ldr.w lr, [r3, #14] (frame count, reloaded by imx471_lat_fp)
    (0x293cc, bytes.fromhex('bef1000f')),      # cmp.w lr, #0
]
# Full-res setup (tools/ir1280/ir1280.sh) writes REGISTERS' 1280x1024 values to
# /odm/etc/camera_init/0.txt and 1.txt, with each camera's flip/mirror bits kept.
MARKER = '/data/local/tmp/quest3-ir-mcu'  # what was flashed last; read by Full-res setup

# Header for swd/update_firmware: flash the named image (syncboss.bin) found
# through the firmware search path. Same 14 bytes the kernel's own updater uses.
UPDATE_HEADER = bytes.fromhex('0000000000000010001000000000')

# Runs as root on the headset. $1 = folder holding syncboss.bin and header.bin.
FLASH_SCRIPT = r'''
set -u
DIR=$1
SWD=/sys/devices/virtual/misc/syncboss0/swd
STREAM=/sys/devices/virtual/misc/syncboss0/spi/control/streaming
FWPATH=/sys/module/firmware_class/parameters/path
SERVICES="trackingservice trackingfidelityservice sensorproxy vendor.oculus.hardware.sensorlock-service calibration_svr vendor.oculus.sensors-hal-1-0"
echo -n "$DIR" > $FWPATH
before=$(dmesg | grep -c "Done updating firmware")
for s in $SERVICES; do setprop ctl.stop $s; done
i=0; while [ $i -lt 100 ] && [ "$(cat $STREAM)" != 0 ]; do sleep 0.1; i=$((i + 1)); done
if [ "$(cat $STREAM)" = 0 ]; then
    cat $DIR/header.bin > $SWD/update_firmware && echo "update started"
    # The updater erases and writes in the background (about 30 s).
    t=0; while [ $t -lt 120 ]; do
        [ "$(dmesg | grep -c "Done updating firmware")" -gt "$before" ] && { echo "Done updating firmware"; break; }
        sleep 1; t=$((t + 1))
    done
    dmesg | grep -E "meta_swd.*(Updating firmware|protected|Done updating|failed|error)" | tail -5
else
    echo "MCU did not stop streaming; nothing written"
fi
printf '\n' > $FWPATH
for s in vendor.oculus.sensors-hal-1-0 sensorproxy trackingservice trackingfidelityservice vendor.oculus.hardware.sensorlock-service calibration_svr; do
    setprop ctl.start $s
done
sleep 8
# Services that do not reconnect by themselves after a sensor restart (v79).
setprop ctl.restart mrsystemservice
sleep 4
c=$(pidof com.oculus.vrruntimeservice) && [ -n "$c" ] && kill $c
echo "status=$(cat $SWD/update_status)"
'''


def adb(*args, data=None, check=True):
    result = subprocess.run(['adb', *args], input=data, capture_output=True)
    if check and result.returncode != 0:
        raise SystemExit('adb ' + ' '.join(args[:2]) + ' failed: ' + result.stderr.decode(errors='replace').strip())
    return result.stdout


def shell(command):
    return adb('shell', command).decode(errors='replace').strip()


def header_crc_ok(image):
    app = image[APP:]
    expected = struct.unpack_from('<I', app, 4)[0]
    length = struct.unpack_from('<I', app, 8)[0] + struct.unpack_from('<I', app, 0x10)[0] - 8
    return 0 < length < 0x100 and zlib.crc32(app[8:8 + length]) == expected


def read_stock():
    if shell('id -u') != '0':
        raise SystemExit('adb shell is not root. Enable temporary root (Singularity), then retry.')
    build = shell('getprop ro.build.version.incremental')
    if build != BUILD:
        raise SystemExit(f'Horizon OS build {build}; this tool knows {BUILD} (v79). See PORTING.md.')
    if shell(f'grep -c " {STOCK_PATH} " /proc/mounts || true') not in ('', '0'):
        raise SystemExit(f'{STOCK_PATH} has something mounted over it; reboot first.')
    with tempfile.TemporaryDirectory() as folder:
        local = Path(folder) / 'syncboss.bin'
        adb('pull', STOCK_PATH, str(local))
        image = local.read_bytes()
    if not header_crc_ok(image):
        raise SystemExit('The headset image fails its own header check; refusing to touch it.')
    return image


def patched(image):
    stock, full = image.count(STOCK_BLOCK), image.count(FULL_BLOCK)
    if stock != 1 or full != 0:
        raise SystemExit(f'Expected the stock camera block exactly once (found {stock}, patched {full}). '
                         'Different firmware: see PORTING.md.')
    offset = image.index(STOCK_BLOCK)
    if offset < APP + 0x100:
        raise SystemExit('Camera block inside the image header; refusing.')
    result = image[:offset] + FULL_BLOCK + image[offset + len(FULL_BLOCK):]
    assert len(result) == len(image) and header_crc_ok(result)
    return result, offset


def switchable(image):
    if len(image) != IMAGE_LENGTH:
        raise SystemExit(f'Image is {len(image)} bytes, expected {IMAGE_LENGTH}. Different firmware: see PORTING.md.')
    if image.count(STOCK_BLOCK) != 1:
        raise SystemExit('The camera table is not stock; this mode keeps it stock. Different firmware: see PORTING.md.')
    for offset, expected in CUSTOM_CHECKS + IMX471_CHECKS + TIMING_CHECKS:
        if image[offset:offset + len(expected)] != expected:
            raise SystemExit(f'Unexpected bytes at 0x{offset:x}. Different firmware: see PORTING.md.')
    result = bytearray(image) + b'\xff' * (CUSTOM_AT - len(image)) + CUSTOM_CODE + IMX471_CODE + TIMING_CODE
    for offset, _, patched in TIMING_PATCHES:
        result[offset:offset + len(patched) // 2] = bytes.fromhex(patched)
    struct.pack_into('<I', result, CUSTOM_SLOT, CUSTOM_AT | 1)
    struct.pack_into('<I', result, IMX471_CUSTOM_SLOT, IMX471_AT | 1)
    struct.pack_into('<I', result, IMX471_INIT_SLOT, IMX471_STOCK_INIT_AT | 1)
    result = bytes(result)
    assert header_crc_ok(result) and result[:len(image)].count(STOCK_BLOCK) == 1
    return result


def flash(image, label):
    print(f'Flashing {label} image (sha256 {hashlib.sha256(image).hexdigest()[:16]}...).')
    print('Head tracking, hands and passthrough stop for about a minute. Do not power off the headset.')
    shell(f'mkdir -p {WORK} && chmod 700 {WORK}')
    with tempfile.TemporaryDirectory() as folder:
        for name, data in [('syncboss.bin', image), ('header.bin', UPDATE_HEADER),
                           ('flash.sh', FLASH_SCRIPT.encode())]:
            (Path(folder) / name).write_bytes(data)
            adb('push', str(Path(folder) / name), f'{WORK}/{name}')
    remote = shell(f'sha256sum {WORK}/syncboss.bin').split()[0]
    if remote != hashlib.sha256(image).hexdigest():
        raise SystemExit('Upload corrupted; nothing flashed.')
    output = adb('shell', f'sh {WORK}/flash.sh {WORK}', check=False).decode(errors='replace')
    print(output.strip())
    shell(f'rm -rf {WORK}')
    if 'Done updating firmware' not in output:
        shell(f'rm -f {MARKER}')
        raise SystemExit('The updater did not report success. The headset still boots; run the same command again.')
    shell(f'echo {label.split()[-1]} > {MARKER}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=['check', 'flash', 'restore', 'check-switchable', 'flash-switchable'])
    options = parser.parse_args()
    image = read_stock()
    if options.command.endswith('switchable'):
        result = switchable(image)
        print(f'Camera table left stock; write_custom_init added for the OG01A1B at 0x{CUSTOM_AT:x} '
              f'({len(CUSTOM_CODE)} bytes, slot 0x{CUSTOM_SLOT:x}) and the IMX471 at 0x{IMX471_AT:x} '
              f'({len(IMX471_CODE)} bytes, slot 0x{IMX471_CUSTOM_SLOT:x}; stock-mode init wrapper at '
              f'0x{IMX471_STOCK_INIT_AT:x}, slot 0x{IMX471_INIT_SLOT:x}).')
        print(f'Image header check still passes; patched sha256 {hashlib.sha256(result).hexdigest()}')
        if options.command == 'flash-switchable':
            flash(result, 'switchable')
            print('Done. The cameras now start like stock until Full-res setup switches them to 1280x1024.')
        return
    if options.command == 'restore':
        flash(image, 'the headset\'s own stock')
        print('Stock MCU firmware is back. Undo the per-boot setup (or reboot) so tracking works again.')
        return
    result, offset = patched(image)
    print(f'Camera register block at 0x{offset:x} in {STOCK_PATH} ({len(image)} bytes):')
    for register, stock, full in REGISTERS:
        print(f'  0x{register:04x}: 0x{stock:02x} -> 0x{full:02x}')
    print(f'Image header check still passes; patched sha256 {hashlib.sha256(result).hexdigest()}')
    if options.command == 'flash':
        flash(result, 'patched 1280x1024')
        print('Done. Now run the per-boot setup (Quest IR app > Full-res setup) to get tracking back.')


if __name__ == '__main__':
    sys.exit(main())
