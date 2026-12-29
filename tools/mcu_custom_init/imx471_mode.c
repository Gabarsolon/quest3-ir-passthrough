/*
 * write_custom_init for the IMX471 (colour passthrough) cameras of the Quest 3
 * SyncBoss MCU, Horizon OS v79 app image (git f7bcded4e629).
 *
 * The MCU's IMX471 driver holds five sensor modes (register tables at 0x545c0,
 * 0xe8 bytes each, mode facts at 0x54a48, 0x14 bytes each):
 *     0  4656x3496 RAW10, 30 fps        3  4656x3496 RAW8, 30 fps
 *     1  2328x1748 RAW10 (2x2 binned)   4  2328x1748 RAW8 (2x2 binned)
 *     2  2328x1748 RAW10, 90 fps (the mode the stock firmware always uses)
 * The mode is a byte of each camera's driver object, set once from a constant
 * when the cameras are configured; nothing in the stock firmware changes it.
 *
 * This function fills the IMX471 camera type's empty write_custom_init slot
 * (ops + 0x60), which the HAL reaches through its custom camera init test path
 * (/odm/etc/camera_init/<camera id>.txt + persist.vendor.syncbosshal.custom_camera_init,
 * sent as SPI command 0x25). A list entry for register 0xffff is not written
 * to the sensor: its value selects the mode. The function sets the mode in the
 * driver object, runs the normal IMX471 init (which writes the common table and
 * the chosen mode's table), then writes the other entries on top. Without the
 * property or the files nothing calls it, so a boot behaves like stock firmware.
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

struct camera {                 /* the IMX471 manager's records, 0x18 bytes */
    u8 unused[12];
    u32 mask;                   /* +0x0c camera id bit */
    u8 state;                   /* +0x10 1 configured, 2 initialised, 3 streaming */
    u8 unused2[3];
    u8 *handle;                 /* +0x14 low-level driver handle; driver object at +8 */
};

typedef int (*init_fn)(u32 mask);
typedef int (*write_fn)(u32 context, u32 reg, u32 length, u8 *value);

#define CAMERAS (*(struct camera *volatile *)0x200183fcu)
#define CAMERA_COUNT (*(volatile u8 *)0x20018410u)
#define IMX471_INIT ((init_fn)0x000297f1u) /* Thumb */
#define MODE_FACTS 0x00054a48u
#define MODE_COUNT 5
#define MODE_STOCK 2
#define MODE_REGISTER 0xffffu
#define OBJ_MODE 0x1e           /* driver object: mode byte */
#define OBJ_CONTEXT 0x2c        /* bus context */
#define OBJ_WRITE 0x34          /* write(context, reg, length, buffer) */
#define OBJ_FACTS 0x3c          /* pointer to the mode's facts */

static void set_mode(struct camera *cameras, u32 n, u32 mask, u32 mode)
{
    u32 i;
    for (i = 0; i < n; i++) {
        u8 *object;
        if (!(cameras[i].mask & mask))
            continue;
        object = cameras[i].handle + 8;
        object[OBJ_MODE] = (u8)mode;
        *(u32 *)(object + OBJ_FACTS) = MODE_FACTS + mode * 0x14;
    }
}

__attribute__((section(".text.entry"), used))
int imx471_write_custom_init(u32 mask, const u8 *entries, u32 count, u32 last)
{
    struct camera *cameras = CAMERAS;
    u32 n = CAMERA_COUNT, uninitialised = 0, mode = MODE_COUNT, i, k;
    (void)last;
    count &= 0xff;
    if (count > 78 || cameras == 0)
        return 1;
    for (k = 0; k < count; k++) {
        const u8 *entry = entries + 3 * k;
        if ((entry[0] | (u32)entry[1] << 8) == MODE_REGISTER) {
            mode = entry[2];
            if (mode >= MODE_COUNT)
                return 3;
        }
    }
    for (i = 0; i < n; i++) {
        if (!(cameras[i].mask & mask))
            continue;
        if (cameras[i].state == 1)
            uninitialised |= cameras[i].mask;
        else if (cameras[i].state != 2 || mode != MODE_COUNT)
            return 2;           /* streaming, or a mode change after init: leave it alone */
    }
    if (mode != MODE_COUNT)
        set_mode(cameras, n, mask, mode);
    if (uninitialised) {
        int status = IMX471_INIT(uninitialised);
        if (status)
            return status;
    }
    for (i = 0; i < n; i++) {
        u8 *object;
        write_fn write;
        if (!(cameras[i].mask & mask))
            continue;
        object = cameras[i].handle + 8;
        write = *(write_fn *)(object + OBJ_WRITE);
        for (k = 0; k < count; k++) {
            const u8 *entry = entries + 3 * k;
            u32 reg = entry[0] | (u32)entry[1] << 8;
            u8 value = entry[2];
            int status;
            if (reg == MODE_REGISTER)
                continue;
            status = write(*(u32 *)(object + OBJ_CONTEXT), reg, 1, &value);
            if (status)
                return status;
        }
    }
    return 0;
}

/* The stock init path (ops + 0x08): stock mode first, then the normal init. */
__attribute__((section(".text.stock"), used))
int imx471_init_stock(u32 mask)
{
    struct camera *cameras = CAMERAS;
    if (cameras)
        set_mode(cameras, CAMERA_COUNT, mask, MODE_STOCK);
    return IMX471_INIT(mask);
}
