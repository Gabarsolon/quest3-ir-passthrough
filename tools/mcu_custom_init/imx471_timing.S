@ IMX471 timing helpers for the switchable SyncBoss image (Horizon OS v79).
@
@ Seven places in the stock IMX471 code use numbers of the stock sensor mode
@ (2328x1748 binned, row time 6.15 us, frame period 11111 us) instead of the
@ mode facts the driver keeps (driver object + 0x3c, 20 bytes a mode: u16 index,
@ u16 height, u32 width, float row time us, u32 frame period us, u32 max
@ exposure us). With imx471_mode.c switching the sensor to full size those
@ numbers are wrong: the shutter packet for each frame says the frame started
@ 22 ms before the frame the camera stack sees (the sensor service drops every
@ frame: "Failed to match imx471 frame to timestamp packet"), the trigger is
@ placed 22 ms late, and exposure lines come out 1.5x too long.
@
@ The per-frame trigger handler (0x292ee) stamps each shutter packet with the
@ trigger time plus the sensor's trigger-to-frame latency, which the stock code
@ takes as 11111 us (1333 us for the first frame); it then places the next
@ trigger 11211 us + half the frame before the frame's slot. Both are the stock
@ mode's frame period (+ 100 us). The latency measured in the full-size mode is
@ the full-size frame period (33333 us; seen: 22.4 ms = 33333 - 11111 + 0.2).
@
@ Each helper replaces one or two instructions at its site (a BL, plus a NOP)
@ and reads the same number from the mode facts. In the stock mode they give
@ exactly the stock values (11111 + 100 = 11211 us, row time 6.15 us).
@
@   0x293c0 movw fp, #11111                            (packet: centre)  -> imx471_lat_fp
@   0x293fc movw r2, #11111                            (packet: start)   -> imx471_lat_r2
@   0x294e4 rsb r2, r3, #11200 / 0x294ec adds r2, #11  (next trigger)    -> imx471_trig_r3_r2
@   0x29244 rsb r3, r2, #11200 / 0x2924c adds r3, #11  (set frame rate)  -> imx471_trig_r3
@   0x2985a rsb r2, r2, #11200 / 0x2985e adds r2, #11  (init)            -> imx471_trig_r2
@   0x33960 vldr s14, =6.15                             (set exposure)    -> imx471_row_obj
@   0x340ae vldr s14, =6.15                             (read exposure)   -> imx471_row_cam0
@
@ The trigger sites and the read-back use camera 0's mode (the stock code at the
@ trigger sites reads camera 0 too); the colour cameras always share one mode.
@ The packet sites use the camera the handler is stamping (its handle is in r5).

    .syntax unified
    .cpu cortex-m4
    .fpu fpv4-sp-d16
    .thumb
    .section .text.timing, "ax"

    .equ CAMERAS, 0x200183fc        @ IMX471 camera records, 0x18 each, +0x14 handle

@ r3 = frame period + 100 - r2. Only r3 and ip change.
    .global imx471_trig_r3
    .thumb_func
imx471_trig_r3:
    ldr     ip, =CAMERAS
    ldr     ip, [ip]
    ldr     ip, [ip, #0x14]
    ldr     ip, [ip, #0x44]         @ handle + 8 + 0x3c: mode facts
    ldr     ip, [ip, #0x0c]         @ frame period, us
    add     ip, ip, #100
    sub     r3, ip, r2
    bx      lr

@ r2 = frame period + 100 - r2. Only r2 and ip change.
    .global imx471_trig_r2
    .thumb_func
imx471_trig_r2:
    ldr     ip, =CAMERAS
    ldr     ip, [ip]
    ldr     ip, [ip, #0x14]
    ldr     ip, [ip, #0x44]
    ldr     ip, [ip, #0x0c]
    add     ip, ip, #100
    sub     r2, ip, r2
    bx      lr

@ s14 = row time of the driver object in r0. Only r0 and s14 change.
    .global imx471_row_obj
    .thumb_func
imx471_row_obj:
    ldr     r0, [r0, #0x3c]
    vldr    s14, [r0, #8]
    bx      lr

@ s14 = row time of camera 0. Only r2 and s14 change (r0 holds the status).
    .global imx471_row_cam0
    .thumb_func
imx471_row_cam0:
    ldr     r2, =CAMERAS
    ldr     r2, [r2]
    ldr     r2, [r2, #0x14]
    ldr     r2, [r2, #0x44]
    vldr    s14, [r2, #8]
    bx      lr

    .ltorg

@ Helpers below were added after the four above; keep those bytes and addresses.

@ fp = frame period of the camera whose handle is in r5. Replaces a MOVW at a
@ point where lr holds the packet's frame count (loaded from [r3, #14]) and the
@ carry flag is still needed, so lr is loaded again and no flag changes.
    .global imx471_lat_fp
    .thumb_func
imx471_lat_fp:
    ldr     fp, [r5, #0x44]
    ldr     fp, [fp, #0x0c]
    push    {lr}
    ldr     lr, [r3, #14]
    pop     {pc}

@ r2 = frame period of the camera whose handle is in r5. Only r2 changes.
    .global imx471_lat_r2
    .thumb_func
imx471_lat_r2:
    ldr     r2, [r5, #0x44]
    ldr     r2, [r2, #0x0c]
    bx      lr

@ r2 = frame period + 100 - r3. Only r2 and ip change.
    .global imx471_trig_r3_r2
    .thumb_func
imx471_trig_r3_r2:
    ldr     ip, =CAMERAS
    ldr     ip, [ip]
    ldr     ip, [ip, #0x14]
    ldr     ip, [ip, #0x44]
    ldr     ip, [ip, #0x0c]
    add     ip, ip, #100
    sub     r2, ip, r3
    bx      lr

    .ltorg
