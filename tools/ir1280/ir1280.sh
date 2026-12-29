#!/system/bin/sh
# Full-resolution (1280x1024) front IR cameras, per-boot part.
#
#   ir1280.sh setup    patch copies of this headset's own camera files in RAM,
#                      bind-mount them and the replacement libgammacorrection,
#                      restart the sensor stack and bring passthrough back
#   ir1280.sh status   show what is mounted and what the sensor service reports
#   ir1280.sh undo     remove the mounts and restart the stack (tracking only
#                      works again after this if the MCU runs stock firmware)
#   ir1280.sh mcu-flash    once per headset: flash the switchable camera MCU
#                      firmware, built from this headset's own syncboss.bin
#   ir1280.sh mcu-restore  flash this headset's own stock camera MCU firmware
#   ir1280.sh mcu-status   what was flashed last and whether this headset's
#                      image is the one these commands know
#   ir1280.sh colour-full    colour passthrough cameras at their full 4656x3496
#                      (30 fps; the camera stack delivers 4160x3120 frames) instead
#                      of 2328x1748; needs the switchable image flashed by this
#                      version (it carries the colour mode switch)
#   ir1280.sh colour-raw     full size as colour-full, and the camera stack also
#                      hands the sensors' RAW10 frames (4656x3496) to
#                      ir-rawcolour, for colour from the raw frames
#   ir1280.sh colour-chip    as colour-raw, but the camera chip's receiver merges
#                      each 2x2 group of equally coloured pixels: the camera
#                      stack's frames are 2328x1748 in true colour (no pink), and
#                      only the fine detail has to come from the raw frames
#   ir1280.sh colour-normal  colour cameras back to the stock mode
#
# Needs root, Horizon OS v79 (build 51154110174900520), and patched MCU
# firmware (tools/mcu1280.py, once; it survives reboots). Two kinds:
#   table       (mcu1280.py flash) the MCU always starts the cameras at
#               1280x1024, so head and hand tracking stay broken after every
#               reboot until this runs again.
#   switchable  (mcu1280.py flash-switchable, being tested) the MCU starts them
#               like stock; this script switches them to 1280x1024 through
#               Meta's own custom camera init (camera_init files + property).
# mcu1280.py records which one it flashed in /data/local/tmp/quest3-ir-mcu.
# Everything here is RAM only: the mounts and files vanish on reboot.
#
# libgammashim.so (and custom_init.bin for mcu-flash) are expected next to this script.

set -u
BUILD=51154110174900520
SESSION=/dev/quest3-ir-session
STAGE=$SESSION/ir1280
FULL=$SESSION/full
LIB=/odm/lib64/libgammacorrection.so
SM_LEFT=/vendor/etc/camera/com.qti.sensormodule.cam00_none_eureka_og01a1b_left_csi4.bin
SM_RIGHT=/vendor/etc/camera/com.qti.sensormodule.cam01_none_eureka_og01a1b_right_csi1.bin
SMC_LEFT=/vendor/etc/camera/com.qti.sensormodule.cam04_none_eureka_imx471_left_csi0.bin
SMC_RIGHT=/vendor/etc/camera/com.qti.sensormodule.cam05_none_eureka_imx471_right_csi3.bin
COLOUR_ON=$STAGE/colour.on
RAW_ON=$STAGE/raw.on
SYSPROPS_LIB=/vendor/lib64/libxrthal_qc_sysprops.so
SYSPROPS_SHA=9125974e9d810f5de32f0bd76a2f4d630e005a0b89e4e80dfc0d669d02e5647c
SYSPROPS_QIR_SHA=c495801a522f16b4ac0a49173a073d7f44901e597019701e4bce1dd46a53762d
SELECTOR_LIB=/vendor/lib64/com.qti.chiusecaseselector.so
SELECTOR_SHA=5ff3cc518a93df87f86db4981e3c70bf8550975fe13001e9b2474c8865131148
SELECTOR_QIR_SHA=9a5aae5f7e3192229a70ff210217e3df05e87ef332d42b6c79078895e7652a8f
CAMX_LIB=/vendor/lib64/hw/camera.qcom.so
CAMX_SHA=a44eac16d8c9fb26316bebd7c95427c2582f6b3b865dd1da6c3973303c96457f
CAMX_CHIP_SHA=ab95db84f7dbd89effd936039948e51d99d669e321fe250f0366a9b6764ab574
SMC_CHIP_LEFT_SHA=7401ff966737184443642646db5045531f6165669e49bf9b938cd93229b98540
SMC_CHIP_RIGHT_SHA=d70a55a1f262b500762e08ff4be5f89a5f0adcb46d37a3e19aef66259a449a01
CHIP_ON=$STAGE/chip.on
TE_LIB=/system_ext/lib64/libtrackingengines.so
TE_SHA=19dfe7bec680b9189d4c94a5d858f71ff9b27f15907256b3202b0f2fa258ceac
HAL=vendor.oculus.sensors-hal-1-0
HAL_EXE=vendor.oculus.hardware.sensors@1.0-service
SHIM_LOG=$SESSION/gammashim.log
MARKER=/data/local/tmp/quest3-ir-mcu
ODM_ETC=/odm/etc
INIT_PROP=persist.vendor.syncbosshal.custom_camera_init
HERE=${0%/*}

say() { echo "$*"; }
die() { echo "ERROR: $*"; exit 1; }

mounted() { grep -q " $1 " /proc/mounts; }

# Remove every bind mount stacked on a path (lazy: a running process keeps its
# mapping until it restarts).
unbind() { n=0; while mounted "$1" && [ $n -lt 16 ]; do umount -l "$1" || break; n=$((n + 1)); done; }

bytes() { od -A n -t x1 -j "$2" -N "$3" "$1" | tr -d ' \n'; }

# Sensor module: raw mode 640x513 (u16 LE at 0x1303 and 0x1307) -> 1280x1025.
# The sensor sends 1024 image lines plus one embedded-data line.
patch_module() {
    src=$1 dst=$2
    got=$(bytes "$src" 4867 6)
    [ "$got" = "800200000102" ] || die "$src: unexpected bytes at 0x1303 ($got); not the v79 module"
    cp "$src" "$dst" || die "cannot copy $src"
    printf '\000\005' | dd of="$dst" bs=1 seek=4867 conv=notrunc 2>/dev/null
    printf '\004' | dd of="$dst" bs=1 seek=4872 conv=notrunc 2>/dev/null
    [ "$(bytes "$dst" 4867 6)" = "000500000104" ] || die "$dst: patch did not apply"
    chmod 644 "$dst"
}

# Colour sensor module: its one mode (2328x1748, 2x2 binned, 90 fps) becomes the
# sensor's full 4656x3496 at 30 fps, as in the MCU's own mode 0 table: line length
# 5120, frame length 3610 lines, pixel clock 554496000, no binning. The right
# camera's file has a one byte longer name, so its fields sit one byte later.
patch_colour_module() {
    src=$1 dst=$2 o=$3
    got="$(bytes "$src" $((o + 4775)) 8)$(bytes "$src" $((o + 4791)) 20)$(bytes "$src" $((o + 5035)) 8)"
    [ "$got" = "000a00000a070000""0084d71702000000020000000000000000805640""18090000d4060000" ] \
        || die "$src: unexpected bytes ($got); not the v79 module"
    cp "$src" "$dst" || die "cannot copy $src"
    printf '\000\024\000\000\032\016\000\000' | dd of="$dst" bs=1 seek=$((o + 4775)) conv=notrunc 2>/dev/null
    printf '\000\360\014\041\001\000\000\000\001\000\000\000\000\000\000\000\000\000\076\100' \
        | dd of="$dst" bs=1 seek=$((o + 4791)) conv=notrunc 2>/dev/null
    printf '\060\022\000\000\250\015\000\000' | dd of="$dst" bs=1 seek=$((o + 5035)) conv=notrunc 2>/dev/null
    got="$(bytes "$dst" $((o + 4775)) 8)$(bytes "$dst" $((o + 4791)) 20)$(bytes "$dst" $((o + 5035)) 8)"
    [ "$got" = "001400001a0e0000""00f00c2101000000010000000000000000003e40""30120000a80d0000" ] \
        || die "$dst: patch did not apply ($got)"
    chmod 644 "$dst"
}

# Tracking library. At start-up tracking compares each camera's frame size with its
# calibration; a frame of another shape it accepts only as an integer downscale.
# Full-size colour frames are 4160x3120 (the largest size the camera stack offers
# once the sensor runs 4656x3496): 1.79x the 2328x1748 calibration and a hair
# wider in shape, so tracking aborts ("std::floor(1. / scale) > 0.0") and keeps
# restarting. One branch (b.eq -> b at 0x18e5d74) sends that case down the
# scale-and-crop path that frames of the calibration's own shape already take.
patch_tracking_lib() {
    [ "$(sha256sum "$TE_LIB" | cut -d' ' -f1)" = "$TE_SHA" ] || die "$TE_LIB: not the v79 library"
    [ "$(bytes "$TE_LIB" 26107252 4)" = e0000054 ] || die "$TE_LIB: unexpected code at 0x18e5d74"
    cp "$TE_LIB" "$STAGE/libtrackingengines.so" || die "cannot copy $TE_LIB"
    printf '\007\000\000\024' | dd of="$STAGE/libtrackingengines.so" bs=1 seek=26107252 conv=notrunc 2>/dev/null
    [ "$(bytes "$STAGE/libtrackingengines.so" 26107252 4)" = 07000014 ] || die "tracking library patch did not apply"
    chmod 644 "$STAGE/libtrackingengines.so"
}
# Whether the running trackingservice mapped the patched copy (same inode).
tracking_patched() {
    tp=$(pidof trackingservice) && [ -n "$tp" ] && ti=$(stat -c %i "$STAGE/libtrackingengines.so" 2>/dev/null) \
        && grep libtrackingengines "/proc/$tp/maps" | grep -q " $ti "
}

# Raw colour frames. With its multistream properties on, the camera stack hands a
# client the colour cameras' RAW10 frames next to the YUV ones. Those are persist.*
# properties: they would survive a reboot, and a sensor service that failed with
# them at boot would leave no way back without root. So copies of the two
# libraries that read them get the names of debug.qir.* properties instead (RAM
# only, gone at reboot), written over the old names and NUL padded.
put_bytes() { printf "$2" | dd of="$1" bs=1 seek="$3" conv=notrunc 2>/dev/null; }
patch_raw_libs() {
    [ "$(sha "$SYSPROPS_LIB")" = "$SYSPROPS_SHA" ] || die "$SYSPROPS_LIB: not the v79 library"
    [ "$(sha "$SELECTOR_LIB")" = "$SELECTOR_SHA" ] || die "$SELECTOR_LIB: not the v79 library"
    cp "$SYSPROPS_LIB" "$STAGE/sysprops_qir.so" && cp "$SELECTOR_LIB" "$STAGE/selector_qir.so" \
        || die "cannot copy the camera libraries"
    pad='\000\000\000\000\000\000\000\000\000\000\000\000'
    # persist.vendor.camera.multistream.{add_raw_native,enable} at 0x1672 and 0x16d6;
    # persist.vendor.camera.multistream.enable at 0x5a44.
    put_bytes "$STAGE/sysprops_qir.so" "debug.qir.multistream.add_raw_native$pad" 5746
    put_bytes "$STAGE/sysprops_qir.so" "debug.qir.multistream.enable$pad" 5846
    put_bytes "$STAGE/selector_qir.so" "debug.qir.multistream.enable$pad" 23108
    [ "$(sha "$STAGE/sysprops_qir.so")" = "$SYSPROPS_QIR_SHA" ] && [ "$(sha "$STAGE/selector_qir.so")" = "$SELECTOR_QIR_SHA" ] \
        || die "camera library patch did not apply"
    chmod 644 "$STAGE/sysprops_qir.so" "$STAGE/selector_qir.so"
}
# Chip colour: the receiver in front of the camera processor (CSID) can average each
# 2x2 group of a Quad Bayer sensor. Meta's camera stack never uses it here, so:
#  - the colour sensor modules (after patch_colour_module) say the sensor is Quad
#    Bayer: a RemosaicTypeInfo record is added and the mode's fields point to it;
#  - a copy of the camera library gets seven small patches (file offsets):
#      0x5f2cbc  use the receiver's merge for remosaic type 0
#      0x5d7548  do not halve the crop a second time
#      0x95b464, 0x546ecc  offer and accept the full-size RAW10 stream in this mode
#      0xb34524  in place of an error message: write register 0x310 = 0x3d7202 for the
#                receiver. The driver itself sets only the merge and Quad Bayer bits (18,
#                19); without the across and down bits (20, 21) the picture has stripes
#      0xb346ec, 0xb34338  jump there; room for it in the command buffer
patch_chip_module() {  # patch_chip_module <file> <sha> <record number, octal> <offset:octal byte>...
    f=$1 want=$2 link="\\$3"; shift 3
    head -c 3620 "$f" > "$f.new" && printf '\076\000\000\000\122\145\155\157\163\141\151\143\124\171\160\145\111\156\146\157\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\001\000\000\000\000\000\000\000\377\377\377\377'"$link"'\007\000\000\004\000\000\000' >> "$f.new" \
        && tail -c +3621 "$f" >> "$f.new" && printf '\000\000\000\000' >> "$f.new" || die "cannot write $f.new"
    for change in "$@"; do put_bytes "$f.new" "\\${change#*:}" "${change%%:*}"; done
    [ "$(sha "$f.new")" = "$want" ] || die "$f: chip colour patch did not apply"
    mv "$f.new" "$f" && chmod 644 "$f"
}
patch_chip_colour() {
    [ "$(sha "$CAMX_LIB")" = "$CAMX_SHA" ] || die "$CAMX_LIB: not the v79 library"
    patch_chip_module "$STAGE/smc_left.bin" "$SMC_CHIP_LEFT_SHA" 137 \
        28:323 176:220 184:134 188:143 196:277 4983:001 4987:076 5187:004 5579:000 5580:000 5581:000 5582:000 5583:377 5584:377 5585:377 5586:377
    patch_chip_module "$STAGE/smc_right.bin" "$SMC_CHIP_RIGHT_SHA" 140 \
        28:324 176:220 184:134 188:144 196:300 4984:001 4988:076 5188:004 5580:000 5581:000 5582:000 5583:000 5584:377 5585:377 5586:377 5587:377
    c=$STAGE/camera_chip.so
    cp "$CAMX_LIB" "$c" || die "cannot copy $CAMX_LIB"
    put_bytes "$c" '\037\040\003\325' 5533388
    put_bytes "$c" '\037\040\003\325' 6124872
    put_bytes "$c" '\077\001\000\161' 6237372
    put_bytes "$c" '\065\000\200\122' 9811044
    put_bytes "$c" '\000\003\200\122' 11748152
    put_bytes "$c" '\147\000\000\024\327\001\000\020\341\002\100\271\041\001\000\064\340\003\024\252\042\000\200\122\343\022\000\221\314\264\376\227\367\042\000\221\363\003\000\052\000\377\377\064\134\000\000\024\363\003\037\052\132\000\000\024\121\111\122\124\020\003\000\000\002\162\075\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000' 11748644
    put_bytes "$c" '\217\377\377\027' 11749100
    [ "$(sha "$c")" = "$CAMX_CHIP_SHA" ] || die "camera library patch did not apply"
    chmod 644 "$c"; chcon u:object_r:vendor_file:s0 "$c" 2>/dev/null
}
chip_on() { [ -f "$CHIP_ON" ] && mounted "$CAMX_LIB"; }
raw_on() {
    [ -f "$RAW_ON" ] && mounted "$SYSPROPS_LIB" && mounted "$SELECTOR_LIB" \
        && [ "$(getprop debug.qir.multistream.enable)" = true ]
}
drop_raw() {
    [ -n "$(getprop debug.qir.multistream.enable)" ] && setprop debug.qir.multistream.enable false
    [ -n "$(getprop debug.qir.multistream.add_raw_native)" ] && setprop debug.qir.multistream.add_raw_native false
    unbind "$SYSPROPS_LIB"; unbind "$SELECTOR_LIB"; unbind "$CAMX_LIB"
    rm -f "$RAW_ON" "$CHIP_ON" "$STAGE/camera_chip.so" "$STAGE/sysprops_qir.so" "$STAGE/selector_qir.so"
}

hal_pid() { pidof "$HAL_EXE"; }

mcu_kind() { cat "$MARKER" 2>/dev/null | head -1; }
# The switchable image with the colour mode switch writes its sha as line 2.
mcu_has_colour() { [ "$(sed -n 2p "$MARKER" 2>/dev/null)" = "$FW_SWITCHABLE_SHA" ]; }

# Switchable firmware: the HAL reads /odm/etc/camera_init/<camera id>.txt
# (register,value lines) when $INIT_PROP is true and sends them to the MCU,
# which writes them after its stock table and its per-camera flip/mirror.
# Cameras 0 (left) and 1 (right) are the front OG01A1B. The values are REGISTERS
# in tools/mcu1280.py (1280x1025 output, binning off). 0x3820 and 0x3821 also
# hold vertical flip and mirror (bit 2 each), which the MCU sets per camera
# before the list arrives: the left camera is mounted rotated 180 degrees
# against the right one, so it has flip on and mirror off (0x44, 0x00) where the
# right one has flip off and mirror on (0x40, 0x04).
# /odm is read-only and has no camera_init folder, so a RAM copy of /odm/etc
# with the folder added is mounted over it.
# Which files: the front cameras' while the 1280x1024 mounts are in (switchable
# image), the colour cameras' (register 0xffff = mode 0, full size) while colour
# full size is on. Neither: back to the stock start-up.
apply_custom_init() {
    ir=0; colour=0
    [ "$(mcu_kind)" = switchable ] && mounted "$SM_LEFT" && ir=1
    [ -f "$COLOUR_ON" ] && colour=1
    drop_custom_init
    [ $ir = 1 ] || [ $colour = 1 ] || return 0
    cp -a "$ODM_ETC" "$STAGE/odm_etc" || die "cannot copy $ODM_ETC"
    mkdir -p "$STAGE/odm_etc/camera_init" || die "cannot create camera_init"
    if [ $ir = 1 ]; then
        for id in 0 1; do
            if [ $id = 0 ]; then orient='0x3820,0x44\n0x3821,0x00'; else orient='0x3820,0x40\n0x3821,0x04'; fi
            printf "0x3778,0x00\n0x3808,0x05\n0x3809,0x00\n0x380a,0x04\n0x3814,0x11\n0x3815,0x11\n$orient\n0x4509,0x00\n" \
                > "$STAGE/odm_etc/camera_init/$id.txt" || die "cannot write camera_init/$id.txt"
        done
    fi
    if [ $colour = 1 ]; then
        for id in 4 5; do
            printf '0xffff,0x00\n' > "$STAGE/odm_etc/camera_init/$id.txt" || die "cannot write camera_init/$id.txt"
        done
        # Colour camera rate. A full-size frame takes 33 ms to read out, so the camera
        # MCU must not trigger the colour cameras more than 30 times a second (at 72 it
        # gets a frame now and then and stalls). The sensor service takes the rate from
        # this file: config "display" (passthrough synced to the display) gives it in
        # Hz, 72 -> 24 (every third display frame at 72 Hz); config "default" gives it
        # as a multiple of the mains frequency (50 or 60 Hz), 1.0 -> 0.5.
        j="$STAGE/odm_etc/cameramuxmode/configv2.json"
        sed -i '/"color": {/,/"modes"/{s/"frameRateMultiplier": 1.0,/"frameRateMultiplier": 0.5,/;s/"frameRateMultiplier": 72,/"frameRateMultiplier": 24,/}' "$j" \
            || die "cannot edit $j"
        [ "$(grep -c '"frameRateMultiplier": 24,' "$j")" = 1 ] && [ "$(grep -c '"frameRateMultiplier": 0.5,' "$j")" = 2 ] \
            || die "$j: colour camera rates not as expected; not the v79 file"
        if [ -f "$RAW_ON" ]; then
            # Raw colour: every colour purpose names its stream; cam2bridge (the
            # purpose ir-rawcolour asks for) takes the raw frames too. 5 modes x 4 purposes.
            sed -i -E '/"color": \{/,$ {s/(\{"name": "(passthrough|ocal|active_slots)", "slots": [^}]*)\}/\1, "streamTypes": ["STREAM_YUV420_FULL_POSTPROCESS"]}/;s/(\{"name": "cam2bridge", "slots": [^}]*)\}/\1, "streamTypes": ["STREAM_YUV420_FULL_POSTPROCESS", "STREAM_RAW10_NATIVE"]}/;}' "$j" \
                || die "cannot edit $j"
            [ "$(grep -c '"streamTypes": \["STREAM_YUV420_FULL_POSTPROCESS"\]}' "$j")" = 15 ] \
                && [ "$(grep -c '"STREAM_RAW10_NATIVE"\]}' "$j")" = 5 ] \
                || die "$j: colour purposes not as expected; not the v79 file"
        fi
    fi
    chmod 755 "$STAGE/odm_etc/camera_init" && chmod 644 "$STAGE/odm_etc/camera_init"/*.txt
    mount -o bind "$STAGE/odm_etc" "$ODM_ETC" || die "mount failed: $ODM_ETC"
    setprop "$INIT_PROP" true
}

# Back to the stock start-up. A stale true property is harmless (the HAL falls
# back to the default init when the files are missing), but clear it anyway.
drop_custom_init() {
    unbind "$ODM_ETC"
    [ -n "$(getprop $INIT_PROP)" ] && setprop "$INIT_PROP" false
    rm -rf "$STAGE/odm_etc"
}

wait_for() {  # wait_for <seconds> <command...>
    t=$1; shift
    while [ "$t" -gt 0 ]; do "$@" && return 0; sleep 1; t=$((t - 1)); done
    return 1
}

# The library logs this from inside the sensor service once its config fix is in.
shim_loaded() { p=$(hal_pid) && [ -n "$p" ] && grep -q "^\[$p\] hook: buildCameraConfigurationList patched" "$SHIM_LOG" 2>/dev/null; }
svc_running() { [ "$(getprop init.svc.$1)" = running ]; }
color_streaming() {
    p=$(hal_pid) || return 1
    logcat -d -t 400 --pid="$p" 2>/dev/null | grep CameraFPS | tail -1 | grep -q '"id":4'
}

# Restart the sensor service and the services that do not reconnect on their
# own after it (found on v79): calibration_svr may stay stopped, mrsystemservice
# stops receiving color frames, and the compositor must ask for passthrough again.
CTL=$SESSION/headset/ir-headset

stop_ir() {
    if [ -x "$CTL" ] && ! "$CTL" --status 2>/dev/null | grep -q '"status":"stopped"'; then
        say "Stopping IR first..."
        "$CTL" --stop >/dev/null 2>&1
        wait_for 15 sh -c "'$CTL' --status | grep -q '\"status\":\"stopped\"'" || die "IR did not stop; stop it in the app and retry"
    fi
}

restart_stack() {
    stop_ir
    old=$(hal_pid)
    say "Restarting the sensor service (the view goes dark for a few seconds)..."
    setprop ctl.restart "$HAL"
    wait_for 20 sh -c "p=\$(pidof $HAL_EXE) && [ -n \"\$p\" ] && [ \"\$p\" != \"$old\" ]" || die "sensor service did not restart"
    settle_stack
}

# After the sensor service came back: bring back what does not reconnect by itself.
settle_stack() {
    ctl=$CTL
    since=$(date '+%m-%d %H:%M:%S.000')
    svc_running calibration_svr || setprop ctl.start calibration_svr
    wait_for 20 svc_running trackingservice || say "warning: trackingservice not running yet"
    sleep 3
    setprop ctl.restart mrsystemservice
    sleep 4
    c=$(pidof com.oculus.vrruntimeservice) && [ -n "$c" ] && kill "$c"
    # Keep the headset awake so the cameras stream (same as putting it on).
    am broadcast -a com.oculus.vrpowermanager.prox_close >/dev/null 2>&1
    input keyevent KEYCODE_WAKEUP 2>/dev/null
    # A compositor restart leaves the IPD overlay's lens sensor channel dead (a late
    # cleanup of the old process frees its channel number). Repair it once things settle.
    if [ -n "$c" ] && [ -x "$ctl" ]; then
        wait_for 20 sh -c "p=\$(pidof com.oculus.vrruntimeservice) && [ -n \"\$p\" ] && [ \"\$p\" != \"$c\" ]" || say "warning: compositor did not restart"
        sleep 10
        "$ctl" --repair-ipd 2>&1 | grep -E "^IPD overlay" | head -2
    fi
    # A sensor service restart can leave the parfait daemon hung. trackingservice then
    # aborts every 12 s waiting for it and the view stays black (seen 2026-12-28 and
    # 2026-12-29). The first abort comes about 16 s after the restart.
    if wait_for 8 tracking_stuck; then
        say "Tracking is stuck; restarting the parfait service..."
        setprop ctl.restart parfait
        sleep 14
    fi
}
tracking_stuck() { logcat -d -b crash -T "$since" 2>/dev/null | grep "Abort message" | grep -q "State transition appears stuck"; }

# Camera MCU firmware, once per headset (the MCU keeps it across reboots); the same
# steps as tools/mcu1280.py flash-switchable / restore. The image is built here
# from this headset's own /odm/firmware/syncboss.bin (no Meta file ships with the
# app): the stock image plus write_custom_init for the front cameras (our code,
# custom_init.bin, appended after the image) and a pointer to it in the
# OG01A1B camera ops (file offset 0x514cc). Both the input and the result must
# match the tested images byte for byte, so on any other firmware nothing is
# flashed. The kernel's updater (swd/update_firmware) skips the MCU's
# write-protected bootloader page, so a failed write can be repeated.
FW=/odm/firmware/syncboss.bin
FW_STOCK_SHA=46cc615b681f27f781636ec3af520a4d7c71347ba9ba2f7910b796602dc34ba1
FW_SWITCHABLE_SHA=9e0c74db5e410f0d86f62013cb8b87c43fb509c6ef63dc1b9e9963ee088b46cc
MCU_WORK=$SESSION/mcu
SWD=/sys/devices/virtual/misc/syncboss0/swd
STREAM=/sys/devices/virtual/misc/syncboss0/spi/control/streaming
FWPATH=/sys/module/firmware_class/parameters/path
FLASH_STOP="trackingservice trackingfidelityservice sensorproxy vendor.oculus.hardware.sensorlock-service calibration_svr $HAL"
FLASH_START="$HAL sensorproxy trackingservice trackingfidelityservice vendor.oculus.hardware.sensorlock-service calibration_svr"

sha() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1; }

mcu_image() {  # mcu_image switchable|stock: build and verify $MCU_WORK/syncboss.bin
    mounted "$FW" && die "something is mounted over $FW; reboot first"
    [ "$(sha "$FW")" = "$FW_STOCK_SHA" ] || die "$FW is not the v79 image these buttons know; nothing flashed (see PORTING.md)"
    rm -rf "$MCU_WORK" && mkdir -p "$MCU_WORK" && chmod 700 "$MCU_WORK" || die "cannot create $MCU_WORK"
    cp "$FW" "$MCU_WORK/syncboss.bin" || die "cannot copy $FW"
    want=$FW_STOCK_SHA
    if [ "$1" = switchable ]; then
        [ -f "$HERE/custom_init.bin" ] || die "custom_init.bin not found next to $0"
        # Thumb addresses, little endian: OG01A1B ops + 0x60 = 0x5bc61 (code at 0x5bc60),
        # IMX471 ops + 0x60 = 0x5bd21 and IMX471 ops + 0x08 = 0x5be59 (stock-mode init).
        printf '\141\274\005\000' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=333004 conv=notrunc 2>/dev/null
        printf '\041\275\005\000' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=332052 conv=notrunc 2>/dev/null
        printf '\131\276\005\000' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=331964 conv=notrunc 2>/dev/null
        # IMX471 timing (mcu1280.py TIMING_PATCHES): BLs to the helpers at 0x5bea0 that
        # read the sensor mode's frame period and row time, and two NOPs.
        printf '\062\360\232\375' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=168896 conv=notrunc 2>/dev/null
        printf '\062\360\204\375' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=168956 conv=notrunc 2>/dev/null
        printf '\062\360\023\375' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=169188 conv=notrunc 2>/dev/null
        printf '\000\277' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=169196 conv=notrunc 2>/dev/null
        printf '\062\360\054\376' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=168516 conv=notrunc 2>/dev/null
        printf '\000\277' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=168524 conv=notrunc 2>/dev/null
        printf '\062\360\060\373' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=170074 conv=notrunc 2>/dev/null
        printf '\000\277' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=170078 conv=notrunc 2>/dev/null
        printf '\050\360\274\372' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=211296 conv=notrunc 2>/dev/null
        printf '\047\360\031\377' | dd of="$MCU_WORK/syncboss.bin" bs=1 seek=213166 conv=notrunc 2>/dev/null
        printf '\377\377\377\377\377\377\377\377' >> "$MCU_WORK/syncboss.bin"
        cat "$HERE/custom_init.bin" >> "$MCU_WORK/syncboss.bin"
        want=$FW_SWITCHABLE_SHA
    fi
    [ "$(sha "$MCU_WORK/syncboss.bin")" = "$want" ] || die "the built image does not match the tested one; nothing flashed"
    # Header for swd/update_firmware: flash syncboss.bin found through the firmware path.
    printf '\000\000\000\000\000\000\000\020\000\020\000\000\000\000' > "$MCU_WORK/header.bin"
}

mcu_flash() {  # mcu_flash switchable|stock
    check_env
    mcu_image "$1"
    say "Camera firmware: $1 image built and checked."
    stop_ir
    # Remove the full-res mounts first, so tracking works with either firmware afterwards.
    unbind "$LIB"; unbind "$SM_LEFT"; unbind "$SM_RIGHT"; unbind "$SMC_LEFT"; unbind "$SMC_RIGHT"; unbind "$TE_LIB"
    drop_raw
    rm -f "$COLOUR_ON" "$STAGE/libtrackingengines.so"; drop_custom_init; rm -f "$FULL"/*.raw
    say "Camera firmware: flashing. Tracking and passthrough stop for about a minute; do not power off."
    before=$(dmesg | grep -c "Done updating firmware")
    echo -n "$MCU_WORK" > "$FWPATH"
    for s in $FLASH_STOP; do setprop ctl.stop "$s"; done
    i=0; while [ $i -lt 100 ] && [ "$(cat $STREAM)" != 0 ]; do sleep 0.1; i=$((i + 1)); done
    ok=0
    if [ "$(cat $STREAM)" = 0 ]; then
        cat "$MCU_WORK/header.bin" > "$SWD/update_firmware" && say "Camera firmware: writing (about 30 s)..."
        t=0; while [ $t -lt 120 ]; do
            [ "$(dmesg | grep -c "Done updating firmware")" -gt "$before" ] && { ok=1; break; }
            sleep 1; t=$((t + 1))
        done
    else
        say "Camera firmware: the MCU did not stop streaming; nothing written."
    fi
    printf '\n' > "$FWPATH"
    for s in $FLASH_START; do setprop ctl.start "$s"; done
    wait_for 20 sh -c "pidof $HAL_EXE >/dev/null" || say "warning: sensor service not running yet"
    sleep 8
    settle_stack
    rm -rf "$MCU_WORK"
    if [ $ok = 1 ]; then
        if [ "$1" = switchable ]; then printf 'switchable\n%s\n' "$FW_SWITCHABLE_SHA" > "$MARKER"; else echo "$1" > "$MARKER"; fi
        if [ "$1" = switchable ]; then
            say "Camera firmware: done. Tracking works as stock after every boot; press Full-res setup for 1280x1024 IR or Full-size colour."
        else
            say "Camera firmware: stock firmware is back."
        fi
    else
        rm -f "$MARKER"
        die "Camera firmware: the updater did not report success. The headset still boots; try again."
    fi
}

mcu_status() {
    check_env
    say "flashed last by this tool: $(mcu_kind)"
    case "$(sha "$FW")" in
        "$FW_STOCK_SHA") say "headset image: v79 stock syncboss.bin, supported" ;;
        *) say "headset image: unknown syncboss.bin; the flash buttons refuse it"; return 1 ;;
    esac
    # Build both images without flashing, as the buttons would.
    for kind in switchable stock; do
        if (mcu_image $kind) >/dev/null 2>&1; then say "$kind image: builds and matches the tested one"
        else say "$kind image: does not build"; rm -rf "$MCU_WORK"; return 1; fi
    done
    rm -rf "$MCU_WORK"
}

check_env() {
    [ "$(id -u)" = 0 ] || die "needs root"
    b=$(getprop ro.build.version.incremental)
    [ "$b" = "$BUILD" ] || die "Horizon OS build $b; this setup is for $BUILD (v79). See PORTING.md."
    [ -d "$SESSION" ] || { mkdir -p "$SESSION" && chmod 755 "$SESSION"; } || die "cannot create $SESSION"
}

setup() {
    check_env
    [ -f "$HERE/libgammashim.so" ] || die "libgammashim.so not found next to $0"
    mkdir -p "$STAGE" "$FULL" && chmod 755 "$STAGE" && chmod 777 "$FULL" || die "cannot create $STAGE"
    kind=$(mcu_kind)
    # Stock files: read them with the mounts out of the way.
    unbind "$SM_LEFT"; unbind "$SM_RIGHT"; unbind "$LIB"; drop_custom_init
    patch_module "$SM_LEFT" "$STAGE/sm_left.bin"
    patch_module "$SM_RIGHT" "$STAGE/sm_right.bin"
    cp "$HERE/libgammashim.so" "$STAGE/libgammacorrection.so" && chmod 644 "$STAGE/libgammacorrection.so" || die "cannot stage the library"
    # Full-size copies from an earlier sensor service process are dead weight.
    rm -f "$FULL"/*.raw
    touch "$SHIM_LOG" && chmod 666 "$SHIM_LOG"
    mount -o bind "$STAGE/sm_left.bin" "$SM_LEFT" || die "mount failed: $SM_LEFT"
    mount -o bind "$STAGE/sm_right.bin" "$SM_RIGHT" || die "mount failed: $SM_RIGHT"
    mount -o bind "$STAGE/libgammacorrection.so" "$LIB" || die "mount failed: $LIB"
    if [ "$kind" = switchable ]; then
        say "MCU firmware: switchable; switching the front cameras to 1280x1024."
    fi
    apply_custom_init
    restart_stack
    wait_for 20 shim_loaded || die "the sensor service did not load the replacement library (see $SHIM_LOG)"
    p=$(hal_pid)
    if wait_for 20 sh -c "grep -q '^\[$p\] .*2x2 bin' '$SHIM_LOG'"; then
        say "Front cameras deliver 1280x1024; trackers get 640x512."
    else
        # With the stock MCU the front cameras send nothing at this size, and
        # head and hand tracking stop. Put the stock files back.
        say "The front cameras sent no 1280x1024 frames: the camera MCU is probably not patched (tools/mcu1280.py flash)."
        say "Undoing the setup so tracking works again..."
        unbind "$LIB"; unbind "$SM_LEFT"; unbind "$SM_RIGHT"; apply_custom_init
        restart_stack
        rm -f "$FULL"/*.raw
        die "setup undone; the headset runs the stock camera files"
    fi
    wait_for 20 color_streaming && say "Color cameras streaming; passthrough is back." || say "warning: color cameras not streaming yet; if passthrough stays black, run setup again"
    say "Done. Start IR in the Quest IR app."
}

status() {
    for f in "$LIB" "$SM_LEFT" "$SM_RIGHT" "$SMC_LEFT" "$SMC_RIGHT" "$TE_LIB" "$ODM_ETC" "$SYSPROPS_LIB" "$SELECTOR_LIB" "$CAMX_LIB"; do
        if mounted "$f"; then say "mounted: $f"; else say "stock:   $f"; fi
    done
    say "MCU firmware flashed by mcu1280.py: $(mcu_kind)  ($INIT_PROP=$(getprop $INIT_PROP))"
    mcu_has_colour && say "colour mode switch: in the MCU image" || say "colour mode switch: not in the MCU image"
    [ -f "$COLOUR_ON" ] && say "colour cameras: full size requested" || say "colour cameras: stock mode"
    chip_on && say "chip colour: on"
    if raw_on; then say "raw colour frames: on"; elif [ -f "$RAW_ON" ]; then say "raw colour frames: requested, not fully in place"; fi
    colour_report
    p=$(hal_pid)
    say "sensor service pid: ${p:-none}"
    [ -n "$p" ] && grep "^\[$p\]" "$SHIM_LOG" 2>/dev/null | tail -4
    say "full-size copies: $(ls "$FULL" 2>/dev/null | grep -c '\.raw$')"
    say "calibration_svr: $(getprop init.svc.calibration_svr)  trackingservice: $(getprop init.svc.trackingservice)"
}

undo() {
    check_env
    unbind "$LIB"; unbind "$SM_LEFT"; unbind "$SM_RIGHT"; apply_custom_init
    restart_stack
    rm -f "$FULL"/*.raw
    if [ "$(mcu_kind)" = switchable ] || [ "$(mcu_kind)" = stock ]; then
        say "Mounts removed. The front cameras run at 640x512 again; tracking works as stock."
    else
        say "Mounts removed. With the MCU still at 1280x1024, head and hand tracking stay broken until setup runs again or the MCU is restored."
    fi
}

# What the colour cameras run at: the sensor service's CameraFPS log line for
# camera 4, and the size of the colour frame buffers the compositor holds.
colour_report() {
    p=$(hal_pid)
    [ -n "$p" ] && logcat -d -t 2000 --pid="$p" 2>/dev/null | grep CameraFPS | tail -1 \
        | grep -oE '"id":[45][^}]*' | head -2 | sed 's/^/Colour cameras: CameraFPS /'
    c=$(pidof com.oculus.vrruntimeservice)
    [ -n "$c" ] || return 0
    for f in /proc/$c/fdinfo/*; do grep -m1 '^size:' "$f" 2>/dev/null; done | sort | uniq -c \
        | awk '$3 == 6422528 {print "Colour cameras: the compositor holds " $1 " buffers of 2328x1748"} $3 == 19869696 {print "Colour cameras: the compositor holds " $1 " buffers of 4160x3120"}'
}

# The compositor holds 4160x3120 colour buffers: the cameras run at full size.
full_buffers() {
    c=$(pidof com.oculus.vrruntimeservice) && [ -n "$c" ] || return 1
    for f in /proc/$c/fdinfo/*; do grep -m1 '^size:' "$f" 2>/dev/null; done | grep -qE 'size:[[:space:]]+19869696$'
}

# The compositor holds 2328x1748 colour buffers (chip colour, or the stock mode).
small_buffers() {
    c=$(pidof com.oculus.vrruntimeservice) && [ -n "$c" ] || return 1
    for f in /proc/$c/fdinfo/*; do grep -m1 '^size:' "$f" 2>/dev/null; done | grep -qE 'size:[[:space:]]+6422528$'
}

colour_full() {  # colour_full [raw|chip]
    check_env
    mcu_has_colour || die "Colour cameras: the camera MCU does not have the colour mode switch yet; flash the camera firmware first"
    want_raw=0 want_chip=0
    case "${1:-}" in raw) want_raw=1 ;; chip) want_raw=1 want_chip=1 ;; esac
    # Already switched (for example the decoder was stopped for IR): keep the cameras as they are.
    if [ -f "$COLOUR_ON" ] && mounted "$SMC_LEFT" && mounted "$SMC_RIGHT" && chip_on; then
        if [ $want_chip = 1 ] && raw_on && small_buffers; then say "Colour cameras: already at full size with chip colour."; return 0; fi
    elif [ $want_chip = 0 ] && [ -f "$COLOUR_ON" ] && mounted "$SMC_LEFT" && mounted "$SMC_RIGHT" && full_buffers; then
        if [ $want_raw = 1 ] && raw_on; then say "Colour cameras: already at full size with raw frames."; return 0; fi
        if [ $want_raw = 0 ] && [ ! -f "$RAW_ON" ]; then say "Colour cameras: already at full size."; return 0; fi
    fi
    mkdir -p "$STAGE" && chmod 755 "$STAGE" || die "cannot create $STAGE"
    unbind "$SMC_LEFT"; unbind "$SMC_RIGHT"; unbind "$TE_LIB"; drop_raw
    patch_colour_module "$SMC_LEFT" "$STAGE/smc_left.bin" 0
    patch_colour_module "$SMC_RIGHT" "$STAGE/smc_right.bin" 1
    patch_tracking_lib
    [ $want_raw = 1 ] && patch_raw_libs
    [ $want_chip = 1 ] && patch_chip_colour
    mount -o bind "$STAGE/smc_left.bin" "$SMC_LEFT" || die "mount failed: $SMC_LEFT"
    mount -o bind "$STAGE/smc_right.bin" "$SMC_RIGHT" || die "mount failed: $SMC_RIGHT"
    mount -o bind "$STAGE/libtrackingengines.so" "$TE_LIB" || die "mount failed: $TE_LIB"
    if [ $want_raw = 1 ]; then
        mount -o bind "$STAGE/sysprops_qir.so" "$SYSPROPS_LIB" || die "mount failed: $SYSPROPS_LIB"
        mount -o bind "$STAGE/selector_qir.so" "$SELECTOR_LIB" || die "mount failed: $SELECTOR_LIB"
        setprop debug.qir.multistream.enable true
        setprop debug.qir.multistream.add_raw_native true
        touch "$RAW_ON"
    fi
    if [ $want_chip = 1 ]; then
        mount -o bind "$STAGE/camera_chip.so" "$CAMX_LIB" || die "mount failed: $CAMX_LIB"
        touch "$CHIP_ON"
    fi
    touch "$COLOUR_ON"
    apply_custom_init
    if [ $want_chip = 1 ]; then say "Colour cameras: switching to full size with chip colour (sensor 4656x3496) at 24-25 fps."
    elif [ $want_raw = 1 ]; then say "Colour cameras: switching to full size with raw frames (sensor 4656x3496) at 24-25 fps."
    else say "Colour cameras: switching to full size (sensor 4656x3496, frames 4160x3120) at 24-25 fps."; fi
    restart_stack
    # trackingservice restarts with the sensor service; if it did not, restart it so
    # it loads the patched library.
    if ! tracking_patched; then
        setprop ctl.restart trackingservice
        wait_for 20 tracking_patched || say "Colour cameras: warning: trackingservice did not load the patched library"
    fi
    if wait_for 30 color_streaming; then say "Colour cameras: streaming."
    else say "Colour cameras: no frames yet; if passthrough stays black, press Normal colour"; fi
    if [ $want_chip = 1 ]; then
        # A camera service that keeps crashing takes head tracking with it: do not leave it so.
        p=$(hal_pid); sleep 4
        if [ -z "$p" ] || [ "$p" != "$(hal_pid)" ]; then
            say "Colour cameras: the camera service does not stay up with chip colour; going back to normal colour."
            colour_normal
            die "chip colour did not start"
        fi
    fi
    colour_report
}

colour_normal() {
    check_env
    unbind "$SMC_LEFT"; unbind "$SMC_RIGHT"; unbind "$TE_LIB"; drop_raw
    rm -f "$COLOUR_ON" "$STAGE/libtrackingengines.so"
    apply_custom_init
    say "Colour cameras: back to the stock mode."
    restart_stack
    wait_for 30 color_streaming && say "Colour cameras: streaming." || say "Colour cameras: no frames yet"
    colour_report
}

# Pictures for comparing the two colour modes: the same view from full-size colour
# (what the decoder shows) and from the stock colour mode, both eyes, as PNGs in
# <folder>; with "input" also the full-size camera image before decoding. Full-size
# colour must be running; it is started again at the end.
# The view is dark for about a minute each way while the sensors restart.
COLOUR_BASE=/dev/quest3-ir-session/headset
decoder() { "$COLOUR_BASE/ir-headset" "$@"; }
decoder_state() { decoder --status 2>/dev/null | grep -o '"status":"[^"]*"' | head -1 | cut -d'"' -f4; }
stop_decoder() {
    decoder --stop >/dev/null 2>&1
    n=0; while [ $n -lt 60 ] && [ "$(decoder_state)" != stopped ] && [ "$(decoder_state)" != "stopped after error" ]; do sleep 0.5; n=$((n + 1)); done
}
start_decoder() {  # start_decoder <arguments...>
    setsid sh -c "TMPDIR=$COLOUR_BASE $COLOUR_BASE/ir-headset --colour $* >$COLOUR_BASE/controller.log 2>&1" </dev/null >/dev/null 2>&1 &
}
take_pictures() {  # take_pictures <prefix>: up to 5 tries while the cameras start
    tries=0
    while [ $tries -lt 5 ]; do
        rm -f "$COLOUR_BASE/pictures.result"
        echo "$1" > "$COLOUR_BASE/pictures.request.new" && mv "$COLOUR_BASE/pictures.request.new" "$COLOUR_BASE/pictures.request"
        n=0; while [ $n -lt 60 ] && [ ! -f "$COLOUR_BASE/pictures.result" ]; do sleep 0.5; n=$((n + 1)); done
        grep -q '"files"' "$COLOUR_BASE/pictures.result" 2>/dev/null && return 0
        tries=$((tries + 1)); sleep 2
    done
    return 1
}
compare_pictures() {  # compare_pictures <folder> [input]
    folder="${1:-/sdcard/Pictures/QuestIR}"; input="${2:-}"
    [ -x "$COLOUR_BASE/ir-headset" ] && [ -x "$COLOUR_BASE/irshot" ] || die "Pictures: the app's helpers are missing"
    [ "$(decoder_state)" = "colour active" ] || die "Pictures: start full-size colour first"
    mode=""; [ -f "$RAW_ON" ] && mode=raw; chip_on && mode=chip
    stamp=$(date +%Y%m%d-%H%M%S)
    mkdir -p "$folder" || die "Pictures: cannot create $folder"
    pictures=/dev/quest3-ir-session/pictures
    rm -f "$pictures"/pic-*.rgba
    say "Pictures: full-size colour…"
    take_pictures "$pictures/pic-$stamp-fullsize" || die "Pictures: the full-size pictures failed ($(cat "$COLOUR_BASE/pictures.result" 2>/dev/null))"
    if [ "$input" = input ]; then
        take_pictures "$pictures/pic-$stamp-fullsize_input camera" || say "Pictures: the camera input pictures failed"
    fi
    say "Pictures: switching to normal colour (dark for about a minute)…"
    stop_decoder
    colour_normal
    start_decoder --capture-only
    n=0; while [ $n -lt 120 ] && [ "$(decoder_state)" != "colour pictures ready" ]; do sleep 0.5; n=$((n + 1)); done
    ok=1; take_pictures "$pictures/pic-$stamp-normal" || ok=0
    stop_decoder
    say "Pictures: switching back to full-size colour (dark for about a minute)…"
    if [ "$mode" = chip ]; then colour_full chip; start_decoder --raw --chip
    elif [ "$mode" = raw ]; then colour_full raw; start_decoder --raw; else colour_full; start_decoder; fi
    [ $ok = 1 ] || say "Pictures: the normal-colour pictures failed ($(cat "$COLOUR_BASE/pictures.result" 2>/dev/null))"
    save_pictures "$stamp" "$folder" QuestColour
    say "Pictures: done."
}
save_pictures() {  # save_pictures <stamp> <folder> <name>: the decoder's pictures as PNGs, shown in the gallery
    for f in "$pictures"/pic-"$1"-*.rgba; do
        [ -f "$f" ] || continue
        name=$(basename "$f" .rgba); size=${name##*-}; w=${size%x*}; h=${size#*x}
        png="$2/$3-${name#pic-}.png"
        if "$COLOUR_BASE/irshot" --rgba "$f" "$w" "$h" "$png" >/dev/null; then
            am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file://$png" >/dev/null 2>&1
            say "Pictures: saved ${png##*/}"
        fi
        rm -f "$f"
    done
}
# One picture per eye of what passthrough shows now, without any switch: full-size
# colour as decoded, normal colour (or the undecoded pink one) as the camera gives it,
# or the infrared cameras' frames while IR runs.
picture() {  # picture <folder>
    folder="${1:-/sdcard/Pictures/QuestIR}"
    [ -x "$COLOUR_BASE/ir-headset" ] && [ -x "$COLOUR_BASE/irshot" ] || die "Pictures: the app's helpers are missing"
    stamp=$(date +%Y%m%d-%H%M%S); pictures=/dev/quest3-ir-session/pictures
    mkdir -p "$folder" || die "Pictures: cannot create $folder"
    case "$(decoder_state)" in
        "colour active")
            take_pictures "$pictures/pic-$stamp" || die "Pictures: failed ($(cat "$COLOUR_BASE/pictures.result" 2>/dev/null))" ;;
        "IR active")
            for eye in left right; do
                for f in $("$COLOUR_BASE/irshot" "$folder" $eye); do
                    am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file://$f" >/dev/null 2>&1; say "Pictures: saved ${f##*/}"
                done
            done
            say "Pictures: done."; return 0 ;;
        stopped|"stopped after error"|"")
            start_decoder --capture-only
            n=0; while [ $n -lt 60 ] && [ "$(decoder_state)" != "colour pictures ready" ]; do sleep 0.5; n=$((n + 1)); done
            ok=1; take_pictures "$pictures/pic-$stamp" || ok=0
            stop_decoder
            [ $ok = 1 ] || die "Pictures: failed ($(cat "$COLOUR_BASE/pictures.result" 2>/dev/null))" ;;
        *) die "Pictures: passthrough is just starting or stopping; try again in a moment" ;;
    esac
    save_pictures "$stamp" "$folder" QuestView
    say "Pictures: done, in ${folder#/sdcard/}."
}

case "${1:-}" in
    setup) setup ;;
    status) status ;;
    undo) undo ;;
    mcu-flash) mcu_flash switchable ;;
    mcu-restore) mcu_flash stock ;;
    mcu-status) mcu_status ;;
    colour-full) colour_full ;;
    colour-raw) colour_full raw ;;
    colour-chip) colour_full chip ;;
    colour-normal) colour_normal ;;
    picture) picture "${2:-}" ;;
    compare-pictures) compare_pictures "${2:-}" "${3:-}" ;;
    *) echo "usage: $0 setup|status|undo|mcu-flash|mcu-restore|mcu-status|colour-full|colour-raw|colour-chip|colour-normal|picture [folder]|compare-pictures [folder]"; exit 2 ;;
esac
