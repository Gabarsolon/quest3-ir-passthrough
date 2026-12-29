/* irshot: save one front IR camera frame at stock and at full resolution.
 *
 *   irshot <output directory> [left|right]
 *
 * Needs the full-resolution setup (tools/ir1280/ir1280.sh): the replacement
 * libgammacorrection writes each full 1280x1024 frame to FULL_DIR/<inode>.raw
 * next to the 640x512 frame the sensor service hands to the trackers, and
 * marks completed frames in FULL_DIR/index.bin. irshot takes the newest
 * completed frame of one camera, reads both versions of that same exposure and
 * writes three 8-bit grayscale PNGs:
 *
 *   QuestIR-<time>-<eye>-640x512.png     what the trackers (and stock Quest IR) get
 *   QuestIR-<time>-<eye>-1280x1024.png   the full-resolution frame
 *   QuestIR-<time>-<eye>-compare.png     both side by side at 1280x1024, the
 *                                        640x512 one scaled up bilinearly
 *
 * The images are the raw camera frames (fisheye, no lens correction), not the
 * corrected headset view. Prints the written paths, one per line.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define FULL_DIR "/dev/quest3-ir-session/full/"
#define SENSORS "vendor.oculus.hardware.sensors@1.0-service"
#define SW 640
#define SH 512
#define FW 1280
#define FH 1024

typedef struct { uint64_t inode, seq, done, score; } Entry;
typedef struct { unsigned long inode; int fd; } Buffer;

static int fail(const char *message) { fprintf(stderr, "irshot: %s\n", message); return 1; }

static int sensor_pid(void) {
    DIR *dir = opendir("/proc");
    struct dirent *entry; int found = 0;
    if (!dir) return 0;
    while (!found && (entry = readdir(dir))) {
        char path[64], line[256]; int fd; ssize_t n;
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
        snprintf(path, sizeof path, "/proc/%s/cmdline", entry->d_name);
        if ((fd = open(path, O_RDONLY)) < 0) continue;
        n = read(fd, line, sizeof line - 1); close(fd);
        if (n <= 0) continue;
        line[n] = 0;
        if (strstr(line, SENSORS)) found = atoi(entry->d_name);
    }
    closedir(dir);
    return found;
}

static int by_inode(const void *a, const void *b) {
    unsigned long x = ((const Buffer *)a)->inode, y = ((const Buffer *)b)->inode;
    return (x > y) - (x < y);
}

/* The 26 stock-size frame buffers of the sensor service, sorted by inode: the
 * first 13 belong to the left camera, the rest to the right (as in controller.c). */
static int stock_buffers(int pid, Buffer out[26]) {
    char path[64]; DIR *dir; struct dirent *entry; int count = 0;
    snprintf(path, sizeof path, "/proc/%d/fd", pid);
    if (!(dir = opendir(path))) return 0;
    while ((entry = readdir(dir))) {
        char link[96], target[128]; struct stat st; ssize_t n;
        snprintf(link, sizeof link, "/proc/%d/fd/%s", pid, entry->d_name);
        n = readlink(link, target, sizeof target - 1);
        if (n < 0) continue;
        target[n] = 0;
        if (!strstr(target, "dmabuf") || stat(link, &st) || st.st_size != SW * SH) continue;
        if (count < 26) out[count] = (Buffer){(unsigned long)st.st_ino, atoi(entry->d_name)};
        count++;
    }
    closedir(dir);
    if (count != 26) return 0;
    qsort(out, 26, sizeof *out, by_inode);
    return 1;
}

static int read_exact(const char *path, unsigned char *data, size_t size) {
    int fd = open(path, O_RDONLY); size_t done = 0;
    if (fd < 0) return 0;
    while (done < size) {
        ssize_t n = read(fd, data + done, size - done);
        if (n <= 0) break;
        done += (size_t)n;
    }
    close(fd);
    return done == size;
}

static void put32(unsigned char *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static int chunk(FILE *file, const char *type, const unsigned char *data, uint32_t size) {
    unsigned char head[8]; uLong crc;
    put32(head, size); memcpy(head + 4, type, 4);
    crc = crc32(crc32(0, (const Bytef *)type, 4), data, size);
    unsigned char tail[4]; put32(tail, (uint32_t)crc);
    return fwrite(head, 1, 8, file) == 8 && (!size || fwrite(data, 1, size, file) == size)
        && fwrite(tail, 1, 4, file) == 4;
}

/* 8-bit grayscale PNG, "Up" filter on every row. */
/* channels 1: grey; 3: RGB. */
static int write_png_as(const char *path, const unsigned char *pixels, int width, int height, int channels, int level) {
    size_t stride = (size_t)width * channels;
    size_t raw_size = (stride + 1) * height;
    unsigned char *raw = malloc(raw_size);
    uLongf packed_size = compressBound(raw_size);
    unsigned char *packed = malloc(packed_size);
    int ok = 0;
    if (raw && packed) {
        for (int y = 0; y < height; y++) {
            unsigned char *row = raw + (size_t)y * (stride + 1);
            const unsigned char *line = pixels + (size_t)y * stride;
            row[0] = 2;
            for (size_t x = 0; x < stride; x++) row[1 + x] = line[x] - (y ? line[x - stride] : 0);
        }
        if (compress2(packed, &packed_size, raw, raw_size, level) == Z_OK) {
            static const unsigned char signature[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
            unsigned char header[13];
            put32(header, (uint32_t)width); put32(header + 4, (uint32_t)height);
            header[8] = 8; header[9] = channels == 3 ? 2 : 0; header[10] = 0; header[11] = 0; header[12] = 0;
            char temp[512]; snprintf(temp, sizeof temp, "%s.part", path);
            FILE *file = fopen(temp, "wb");
            if (file) {
                ok = fwrite(signature, 1, 8, file) == 8 && chunk(file, "IHDR", header, 13)
                    && chunk(file, "IDAT", packed, (uint32_t)packed_size) && chunk(file, "IEND", NULL, 0);
                ok = (fclose(file) == 0) && ok;
                if (ok) ok = rename(temp, path) == 0;
                else unlink(temp);
            }
        }
    }
    free(raw); free(packed);
    if (ok) { chmod(path, 0664); printf("%s\n", path); }
    return ok;
}

static int write_png(const char *path, const unsigned char *pixels, int width, int height) {
    return write_png_as(path, pixels, width, height, 1, 9);
}

/* Full-size colour pictures: the colour decoder writes raw RGBA8 (top row first);
 * this turns one into an RGB PNG, turned by 180 degrees with `turn` (the right
 * colour camera is mounted upside down). */
static int rgba_to_png(const char *in, int width, int height, const char *out, int turn) {
    if (width < 1 || height < 1 || width > 8192 || height > 8192) return fail("bad picture size");
    size_t pixels = (size_t)width * height;
    unsigned char *rgba = malloc(pixels * 4), *rgb = malloc(pixels * 3);
    int ok = rgba && rgb && read_exact(in, rgba, pixels * 4);
    if (ok) {
        for (int y = 0; y < height; y++) {
            const unsigned char *src = rgba + (size_t)(turn ? height - 1 - y : y) * width * 4;
            unsigned char *dst = rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; x++) {
                const unsigned char *p = src + 4 * (turn ? width - 1 - x : x);
                dst[3 * x] = p[0]; dst[3 * x + 1] = p[1]; dst[3 * x + 2] = p[2];
            }
        }
        ok = write_png_as(out, rgb, width, height, 3, 3);
    }
    free(rgba); free(rgb);
    return ok ? 0 : fail("could not convert the colour picture");
}

int main(int argc, char **argv) {
    if ((argc == 6 || argc == 7) && !strcmp(argv[1], "--rgba"))
        return rgba_to_png(argv[2], atoi(argv[3]), atoi(argv[4]), argv[5], argc == 7 && !strcmp(argv[6], "turn"));
    if (argc < 2) return fail("usage: irshot <output directory> [left|right] | irshot --rgba <in> <width> <height> <out.png> [turn]");
    int right = argc > 2 && !strcmp(argv[2], "right");
    int pid = sensor_pid();
    if (!pid) return fail("sensor service not running");
    Buffer buffers[26];
    if (!stock_buffers(pid, buffers)) return fail("expected 26 camera buffers; are the cameras streaming (headset on)?");
    int process = (int)syscall(SYS_pidfd_open, pid, 0);
    if (process < 0) return fail("cannot open the sensor service process");
    int fd = open(FULL_DIR "index.bin", O_RDONLY);
    if (fd < 0) return fail("no full-size frames: run Full-res setup first");
    unsigned char *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED || *(uint32_t *)map != 0x31495347) return fail("unexpected frame index");
    volatile Entry *entries = (volatile Entry *)(map + 16);
    unsigned char *stock = malloc(SW * SH), *full = malloc(FW * FH);
    if (!stock || !full) return fail("out of memory");
    struct timespec nap = {0, 2000000};
    for (int attempt = 0; attempt < 200; attempt++, nanosleep(&nap, NULL)) {
        int best = -1;
        for (int i = 0; i < 64; i++) {
            uint64_t seq = __atomic_load_n(&entries[i].seq, __ATOMIC_ACQUIRE);
            unsigned long inode = (unsigned long)entries[i].inode;
            if (!seq || !inode) continue;
            int camera = -1;
            for (int b = 0; b < 26; b++) if (buffers[b].inode == inode) camera = b >= 13;
            if (camera != right) continue;
            if (best < 0 || seq > entries[best].seq) best = i;
        }
        if (best < 0) continue;
        uint64_t seq = __atomic_load_n(&entries[best].seq, __ATOMIC_ACQUIRE);
        unsigned long inode = (unsigned long)entries[best].inode;
        char path[160];
        snprintf(path, sizeof path, FULL_DIR "%lu.raw", inode);
        if (!read_exact(path, full, FW * FH)) continue;
        int b; for (b = 0; b < 26 && buffers[b].inode != inode; b++) {}
        /* A dma-buf cannot be reopened through /proc (ENXIO) or read(); take a
         * duplicate of the service's descriptor and map it, as irfeed does. */
        int buffer = (int)syscall(SYS_pidfd_getfd, process, buffers[b].fd, 0);
        if (buffer < 0) return fail("cannot duplicate the sensor service's frame buffer");
        void *view = mmap(NULL, SW * SH, PROT_READ, MAP_SHARED, buffer, 0);
        close(buffer);
        if (view == MAP_FAILED) continue;
        memcpy(stock, view, SW * SH);
        munmap(view, SW * SH);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&entries[best].seq, __ATOMIC_ACQUIRE) != seq) continue; /* overwritten meanwhile */
        char stamp[32], base[400], name[480];
        time_t now = time(NULL); struct tm local; localtime_r(&now, &local);
        strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &local);
        mkdir(argv[1], 0775);
        snprintf(base, sizeof base, "%s/QuestIR-%s-%s", argv[1], stamp, right ? "right" : "left");
        snprintf(name, sizeof name, "%s-640x512.png", base);
        if (!write_png(name, stock, SW, SH)) return fail("cannot write the 640x512 picture");
        snprintf(name, sizeof name, "%s-1280x1024.png", base);
        if (!write_png(name, full, FW, FH)) return fail("cannot write the 1280x1024 picture");
        unsigned char *pair = malloc((size_t)FW * 2 * FH);
        if (!pair) return fail("out of memory");
        for (int y = 0; y < FH; y++) {
            /* Bilinear 2x, pixel centres aligned: source = (dest + 0.5) / 2 - 0.5. */
            int sy = y ? (y - 1) / 2 : 0, wy = (y & 1) ? 3 : 1;
            if (!y) wy = 4;
            int sy1 = sy + 1 < SH ? sy + 1 : sy;
            for (int x = 0; x < FW; x++) {
                int sx = x ? (x - 1) / 2 : 0, wx = (x & 1) ? 3 : 1;
                if (!x) wx = 4;
                int sx1 = sx + 1 < SW ? sx + 1 : sx;
                int top = stock[sy * SW + sx] * wx + stock[sy * SW + sx1] * (4 - wx);
                int bottom = stock[sy1 * SW + sx] * wx + stock[sy1 * SW + sx1] * (4 - wx);
                pair[(size_t)y * FW * 2 + x] = (unsigned char)((top * wy + bottom * (4 - wy) + 8) / 16);
            }
            memcpy(pair + (size_t)y * FW * 2 + FW, full + (size_t)y * FW, FW);
        }
        snprintf(name, sizeof name, "%s-compare.png", base);
        if (!write_png(name, pair, FW * 2, FH)) return fail("cannot write the comparison picture");
        return 0;
    }
    return fail("no complete frame of that camera within 0.4 s");
}
