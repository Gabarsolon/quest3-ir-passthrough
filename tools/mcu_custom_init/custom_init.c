/*
 * write_custom_init for the OG01A1B (front IR) cameras of the Quest 3 SyncBoss
 * MCU, Horizon OS v79 app image (git f7bcded4e629).
 *
 * Meta's HAL already has a test path that replaces a camera's default init
 * with a register list from /odm/etc/camera_init/<camera id>.txt, switched on
 * by persist.vendor.syncbosshal.custom_camera_init. The HAL sends it as SPI
 * command 0x25; the MCU's general camera manager calls the camera type's
 * write_custom_init slot (ops + 0x60). On this image that slot is empty for
 * every camera type, so the command does nothing. This function fills it for
 * the OG01A1B: run the normal init (the stock register table), then write the
 * list on top. Without the property or the files nothing calls it, so a boot
 * behaves exactly like stock firmware.
 *
 * Called by the general camera manager as
 *     write_custom_init(camera mask, entries, entry count, last chunk)
 * where an entry is { u16 register (little endian), u8 value } and one chunk
 * holds at most 78 entries.
 *
 * Addresses are absolute and belong to this one image; tools/mcu1280.py checks
 * the bytes around them before it builds a patched image.
 */
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;

struct camera {                 /* the OG01A1B manager's records, 0x18 bytes */
    u8 unused[12];
    u32 mask;                   /* +0x0c camera id bit */
    u8 state;                   /* +0x10 1 configured, 2 initialised, 3 streaming */
    u8 unused2[3];
    u32 *driver;                /* +0x14 low-level driver handle */
};

typedef int (*init_fn)(u32 mask);
typedef int (*write_fn)(u32 context, u32 reg, u32 length, u8 *value);

#define CAMERAS (*(struct camera *volatile *)0x200184fcu)
#define CAMERA_COUNT (*(volatile u8 *)0x20018500u)
#define OG01A1B_INIT ((init_fn)0x0002a849u) /* Thumb */
#define DRIVER_CONTEXT 7        /* handle[7]: bus context */
#define DRIVER_WRITE 9          /* handle[9]: write(context, reg, length, buffer) */

__attribute__((section(".text.entry"), used))
int og01a1b_write_custom_init(u32 mask, const u8 *entries, u32 count, u32 last)
{
    struct camera *cameras = CAMERAS;
    u32 n = CAMERA_COUNT, uninitialised = 0, i, k;
    (void)last;
    count &= 0xff;
    if (count > 78 || cameras == 0)
        return 1;
    for (i = 0; i < n; i++) {
        if (!(cameras[i].mask & mask))
            continue;
        if (cameras[i].state == 1)
            uninitialised |= cameras[i].mask;
        else if (cameras[i].state != 2)
            return 2;           /* streaming: leave it alone */
    }
    if (uninitialised) {
        int status = OG01A1B_INIT(uninitialised);
        if (status)
            return status;
    }
    for (i = 0; i < n; i++) {
        u32 *driver;
        write_fn write;
        if (!(cameras[i].mask & mask))
            continue;
        driver = cameras[i].driver;
        write = (write_fn)driver[DRIVER_WRITE];
        for (k = 0; k < count; k++) {
            const u8 *entry = entries + 3 * k;
            u8 value = entry[2];
            int status = write(driver[DRIVER_CONTEXT], entry[0] | (u32)entry[1] << 8, 1, &value);
            if (status)
                return status;
        }
    }
    return 0;
}
