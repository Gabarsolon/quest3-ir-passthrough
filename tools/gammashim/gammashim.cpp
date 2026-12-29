// Drop-in replacement for /odm/lib64/libgammacorrection.so (Horizon OS v79).
//
// The sensor service converts each RAW10 camera frame to 8-bit with
// GammaCorrection. Its output buffers for the front (Glacier) cameras are sized
// for 640x512. With the cameras switched to their native 1280x1024 mode the
// stock code writes the whole 1280x1024 frame into that buffer and the service
// crashes. This build behaves like the stock library for stock-size frames and
// bins 2x2 (linear average, then the same curve) when the source frame holds
// four times the destination's pixels, so the trackers keep getting 640x512.
//
// Loaded by bind-mounting over the stock file (RAM only; a reboot removes it).
#include <android/log.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <arm_neon.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <new>

#include "gamma_tables.h"

// Full-size copy of a binned frame for the IR app (defined further down).
struct Shadow;
static Shadow *shadowFor(const uint8_t *dst, size_t bytes);
static uint8_t *shadowPixels(Shadow *sh);
static void shadowBegin(Shadow *sh);
static void shadowEnd(Shadow *sh, uint64_t score, uint64_t startedNs);
static uint64_t nowNs();
static void slog(const char *fmt, ...);

#define TAG "gammashim"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define FATAL(...) __android_log_assert(nullptr, TAG, __VA_ARGS__)

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {

struct SpanC { size_t n; const uint8_t *p; };
struct Span { size_t n; uint8_t *p; };
using Fn = std::function<void(SpanC, Span, unsigned long, unsigned long)>;

// Same layout as the stock object (the service allocates it and calls fn).
struct GC {
    Fn fn;           // 0x00 (libc++ std::function: 0x20 buffer + 0x08 pointer)
    double gamma;    // 0x30
    uint16_t fmt;    // 0x38
    uint8_t t[16];   // 0x3a
    uint8_t a[16];   // 0x4a
};
static_assert(sizeof(Fn) == 0x30, "std::function layout");
static_assert(offsetof(GC, gamma) == 0x30, "layout");
static_assert(offsetof(GC, fmt) == 0x38, "layout");
static_assert(offsetof(GC, t) == 0x3a, "layout");
static_assert(offsetof(GC, a) == 0x4a, "layout");
static_assert(sizeof(GC) <= 0x60, "the service reserves 0x60 bytes");

enum : uint16_t { kFmtMono8 = 1, kFmtMono8b = 0xc, kFmtRaw10 = 7, kFmtRaw10b = 0xd };

// 10-bit pixel k (0..3) of a 5-byte RAW10 group.
static inline unsigned px(const uint8_t *g, int k) { return (unsigned)g[k] << 2 | ((g[4] >> (2 * k)) & 3); }

// 16 RAW10 pixels (four 5-byte groups) to 10-bit values. Reads 32 bytes from p:
// callers only use it where 32 bytes are readable.
static inline void unpack16(const uint8_t *p, uint16x8_t &lo, uint16x8_t &hi) {
    static const uint8_t kHi[16] = {0, 1, 2, 3, 5, 6, 7, 8, 10, 11, 12, 13, 15, 16, 17, 18};
    static const uint8_t kLo[16] = {4, 4, 4, 4, 9, 9, 9, 9, 14, 14, 14, 14, 19, 19, 19, 19};
    static const int8_t kShift[16] = {0, -2, -4, -6, 0, -2, -4, -6, 0, -2, -4, -6, 0, -2, -4, -6};
    const uint8x16x2_t t = {{vld1q_u8(p), vld1q_u8(p + 16)}};
    const uint8x16_t h = vqtbl2q_u8(t, vld1q_u8(kHi));
    const uint8x16_t l = vandq_u8(vshlq_u8(vqtbl2q_u8(t, vld1q_u8(kLo)), vld1q_s8(kShift)), vdupq_n_u8(3));
    lo = vorrq_u16(vshll_n_u8(vget_low_u8(h), 2), vmovl_u8(vget_low_u8(l)));
    hi = vorrq_u16(vshll_high_n_u8(h, 2), vmovl_high_u8(l));
}

static uint8_t g_copy10[1024];

// Exact vector form of a 1024-entry table whose consecutive entries differ by
// 0 or 1 (true for the Point5Offset curve the service uses): with block b = v>>4
// and position p = v&15, lut[v] = lut[16b] + popcount(step bits of block b below
// p). Three 64-entry NEON table lookups replace 16 scalar loads.
struct VLut { uint8x16x4_t base, stepLo, stepHi; };

static bool makeVLut(const uint8_t *lut, VLut &L) {
    for (int i = 1; i < 1024; i++) if (lut[i] != lut[i - 1] && lut[i] != lut[i - 1] + 1) return false;
    alignas(16) uint8_t base[64], lo[64], hi[64];
    for (int b = 0; b < 64; b++) {
        unsigned m = 0;
        for (int j = 0; j < 15; j++) if (lut[16 * b + j + 1] != lut[16 * b + j]) m |= 1u << j;
        base[b] = lut[16 * b]; lo[b] = (uint8_t)m; hi[b] = (uint8_t)(m >> 8);
    }
    L.base = vld1q_u8_x4(base); L.stepLo = vld1q_u8_x4(lo); L.stepHi = vld1q_u8_x4(hi);
    return true;
}

static inline uint8x16_t vlut16(const VLut &L, uint16x8_t v0, uint16x8_t v1) {
    const uint8x16_t blk = vcombine_u8(vshrn_n_u16(v0, 4), vshrn_n_u16(v1, 4));
    const uint8x16_t pos = vandq_u8(vcombine_u8(vmovn_u16(v0), vmovn_u16(v1)), vdupq_n_u8(15));
    const uint8x16_t ones = vdupq_n_u8(0xff);
    // Bits below pos: (1<<pos)-1 in the low byte, (1<<(pos-8))-1 in the high byte.
    const uint8x16_t maskLo = vmvnq_u8(vshlq_u8(ones, vreinterpretq_s8_u8(pos)));
    const uint8x16_t maskHi = vmvnq_u8(vshlq_u8(ones, vreinterpretq_s8_u8(vqsubq_u8(pos, vdupq_n_u8(8)))));
    const uint8x16_t steps = vaddq_u8(vcntq_u8(vandq_u8(vqtbl4q_u8(L.stepLo, blk), maskLo)),
                                      vcntq_u8(vandq_u8(vqtbl4q_u8(L.stepHi, blk), maskHi)));
    return vaddq_u8(vqtbl4q_u8(L.base, blk), steps);
}

// Vector tables for the fixed curves, built once (nullptr: use the scalar table).
static const VLut *vlutFor(const uint8_t *lut) {
    static VLut p5o, c10;
    static const bool hasP5o = makeVLut(kPoint5Offset, p5o);
    if (lut == kPoint5Offset) return hasP5o ? &p5o : nullptr;
    if (lut == g_copy10) {
        static const bool hasC10 = makeVLut(g_copy10, c10);
        return hasC10 ? &c10 : nullptr;
    }
    return nullptr;
}

// 1:1 conversion of `groups` 5-byte groups. `end` bounds the readable source.
static void convert(const uint8_t *lut, const uint8_t *s, uint8_t *d, size_t groups, const uint8_t *end) {
    size_t g = 0;
    if (const VLut *vl = vlutFor(lut)) {
        for (; g + 4 <= groups && s + 32 <= end; g += 4, s += 20, d += 16) {
            uint16x8_t lo, hi;
            unpack16(s, lo, hi);
            vst1q_u8(d, vlut16(*vl, lo, hi));
        }
    }
    for (; g < groups; g++, s += 5, d += 4) {
        d[0] = lut[px(s, 0)]; d[1] = lut[px(s, 1)]; d[2] = lut[px(s, 2)]; d[3] = lut[px(s, 3)];
    }
}

// 2x2 bin of a frame whose rows hold 2*width pixels into width x rows, plus the
// optional full-size copy. Returns the sum of the binned output (brightness).
static uint64_t bin2x2(const uint8_t *lut, const uint8_t *src, const uint8_t *end, uint8_t *dst,
                       size_t width, size_t rows, uint8_t *full) {
    const size_t rowBytes = width * 2 * 5 / 4, groups = rowBytes / 5;
    const VLut *vl = vlutFor(lut);
    uint64_t score = 0;
    for (size_t y = 0; y < rows; y++) {
        const uint8_t *a = src + (2 * y) * rowBytes, *b = a + rowBytes;
        uint8_t *d = dst + y * width;
        uint8_t *fa = full ? full + (2 * y) * (2 * width) : nullptr, *fb = full ? fa + 2 * width : nullptr;
        size_t g = 0;
        // 32 source pixels of each row per step (reads up to 52 bytes ahead).
        for (; vl && g + 8 <= groups && b + 52 <= end; g += 8, a += 40, b += 40, d += 16) {
            uint16x8_t a0, a1, a2, a3, b0, b1, b2, b3;
            unpack16(a, a0, a1); unpack16(a + 20, a2, a3);
            unpack16(b, b0, b1); unpack16(b + 20, b2, b3);
            // Vertical pair sums, then horizontal pairs: 16 sums of 4 pixels.
            const uint16x8_t round = vdupq_n_u16(2);
            const uint16x8_t s01 = vshrq_n_u16(vaddq_u16(vpaddq_u16(vaddq_u16(a0, b0), vaddq_u16(a1, b1)), round), 2);
            const uint16x8_t s23 = vshrq_n_u16(vaddq_u16(vpaddq_u16(vaddq_u16(a2, b2), vaddq_u16(a3, b3)), round), 2);
            const uint8x16_t out = vlut16(*vl, s01, s23);
            vst1q_u8(d, out);
            score += vaddlvq_u8(out);
            if (fa) {
                vst1q_u8(fa, vlut16(*vl, a0, a1)); vst1q_u8(fa + 16, vlut16(*vl, a2, a3));
                vst1q_u8(fb, vlut16(*vl, b0, b1)); vst1q_u8(fb + 16, vlut16(*vl, b2, b3));
                fa += 32; fb += 32;
            }
        }
        for (; g < groups; g++, a += 5, b += 5, d += 2) {
            const unsigned a0 = px(a, 0), a1 = px(a, 1), a2 = px(a, 2), a3 = px(a, 3);
            const unsigned b0 = px(b, 0), b1 = px(b, 1), b2 = px(b, 2), b3 = px(b, 3);
            d[0] = lut[(a0 + a1 + b0 + b1 + 2) >> 2];
            d[1] = lut[(a2 + a3 + b2 + b3 + 2) >> 2];
            score += d[0] + d[1];
            if (fa) {
                fa[0] = lut[a0]; fa[1] = lut[a1]; fa[2] = lut[a2]; fa[3] = lut[a3];
                fb[0] = lut[b0]; fb[1] = lut[b1]; fb[2] = lut[b2]; fb[3] = lut[b3];
                fa += 4; fb += 4;
            }
        }
    }
    return score;
}

// Stock RAW10 frame walk with a per-pixel table, plus the 2x2 bin case.
static void raw10Lut(const uint8_t *lut, SpanC src, Span dst, size_t width, size_t stride, const char *who) {
    if (width > stride) FATAL("Destination width %zu invalid, must be <= destination stride %zu", width, stride);
    const bool padding = stride != width;
    const size_t srcWidthBytes = width * 5 / 4;
    if ((padding ? srcWidthBytes : src.n) % 5 != 0 || dst.n % 4 != 0)
        FATAL("Cannot apply gamma correction to invalid image sizes src %zu, dst %zu", src.n, dst.n);
    const uint8_t *end = src.p + src.n;

    if (!padding) {
        const size_t srcPix = src.n / 5 * 4;
        if (srcPix <= dst.n) {  // stock case: whole source, 1:1
            convert(lut, src.p, dst.p, src.n / 5, end);
            return;
        }
        if (srcPix == dst.n * 4 && width % 2 == 0 && width && dst.n % width == 0) {
            // 2x2 bin: source rows are 2*width pixels (2*width*5/4 bytes), no padding.
            static std::atomic<bool> said{false};
            if (!said.exchange(true)) slog("%s: 2x2 bin %zu px -> %zux%zu", who, srcPix, width, dst.n / width);
            const uint64_t started = nowNs();
            Shadow *sh = shadowFor(dst.p, dst.n * 4);
            if (sh) shadowBegin(sh);
            const uint64_t score = bin2x2(lut, src.p, end, dst.p, width, dst.n / width, sh ? shadowPixels(sh) : nullptr);
            if (sh) shadowEnd(sh, score, started);
            return;
        }
        // Anything else bigger than the destination: convert what fits, never overrun.
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) slog("%s: src %zu px > dst %zu, clamped", who, srcPix, dst.n);
        convert(lut, src.p, dst.p, dst.n / 4, end);
        return;
    }
    if (dst.n < stride) return;
    const size_t rows = dst.n / stride;
    const uint8_t *s = src.p;
    for (size_t y = 0; y < rows; y++, s += srcWidthBytes) convert(lut, s, dst.p + y * stride, srcWidthBytes / 5, end);
}

static void mono8Lut(const uint8_t *lut, SpanC src, Span dst, size_t width, size_t stride) {
    if (width > stride) FATAL("Destination width %zu invalid, must be <= destination stride %zu", width, stride);
    if (src.n > dst.n) FATAL("Image sizes incompatible: src %zu > dst %zu", src.n, dst.n);
    if (stride == width) {
        for (size_t i = 0; i < src.n; i++) dst.p[i] = lut ? lut[src.p[i]] : src.p[i];
        return;
    }
    const uint8_t *s = src.p, *end = src.p + src.n;
    for (uint8_t *d = dst.p; s < end; s += width, d += stride)
        for (size_t x = 0; x < width; x++) d[x] = lut ? lut[s[x]] : s[x];
}

static void initCopy10() { for (int v = 0; v < 1024; v++) g_copy10[v] = (uint8_t)(v >> 2); }

struct PowLut { uint8_t m8[256]; uint8_t r10[1024]; };

}  // namespace

// ---- in-process fix for the reported camera configuration ----
//
// With the front cameras in 1280x1024 mode the service reports their stream
// as 1280x1024 (from the camera driver's stream) while the frames it hands out
// stay 640x512 (binned above). The trackers check both and abort. The service
// builds the reported list in buildCameraConfigurationList (not exported); at
// load time this library patches that function's entry in memory to call the
// original and then report 1280x1024 entries as 640x512. Only done inside the
// sensor service binary whose bytes match the v79 build; otherwise skipped.

#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdarg.h>

static void slog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    __android_log_write(ANDROID_LOG_WARN, TAG, buf);
    int fd = open("/dev/quest3-ir-session/gammashim.log", O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd >= 0) {
        char line[560];
        int n = snprintf(line, sizeof line, "[%d] %s\n", getpid(), buf);
        if (n > 0) write(fd, line, (size_t)n);
        close(fd);
    }
}

static const uintptr_t kBcclOff = 0x8c940;  // vaddr in vendor.oculus.hardware.sensors@1.0-service (v79)
static const uint8_t kBcclHead[64] = {
    0xff, 0x03, 0x07, 0xd1, 0xea, 0xa3, 0x00, 0xfd, 0xe9, 0x23, 0x15, 0x6d, 0xfd, 0x7b, 0x16, 0xa9,
    0xfc, 0x6f, 0x17, 0xa9, 0xfa, 0x67, 0x18, 0xa9, 0xf8, 0x5f, 0x19, 0xa9, 0xf6, 0x57, 0x1a, 0xa9,
    0xf4, 0x4f, 0x1b, 0xa9, 0xfd, 0x83, 0x05, 0x91, 0xe2, 0x1b, 0x08, 0x29, 0xe5, 0x2b, 0x00, 0xf9,
    0xe1, 0x0b, 0x00, 0xf9, 0x49, 0xd0, 0x3b, 0xd5, 0x2a, 0x15, 0x40, 0xf9, 0xaa, 0x83, 0x1c, 0xf8,
};

extern "C" __attribute__((visibility("hidden"))) void *g_bccl_tramp = nullptr;
extern "C" __attribute__((visibility("hidden"))) void bccl_hook();

// Called with the returned std::vector<CameraConfiguration> (0x78-byte entries:
// u32 camId, u32 streamType, u32 width, u32 height, u32 stride, u16 format, ...).
extern "C" __attribute__((visibility("hidden"))) void bccl_fixup(void *v) {
    struct Vec { uint8_t *b, *e, *c; } *vec = (Vec *)v;
    static unsigned said;
    for (uint8_t *p = vec->b; p && p + 0x78 <= vec->e; p += 0x78) {
        uint32_t *w = (uint32_t *)(p + 8), *h = (uint32_t *)(p + 0xc), *st = (uint32_t *)(p + 0x10);
        if (*w == 1280 && *h == 1024) {
            uint32_t cam = *(uint32_t *)p;
            if (said < 8) { said++; slog("config cam %u: 1280x1024 stride %u -> 640x512", cam, *st); }
            *w = 640; *h = 512;
            if (*st == 1280) *st = 640;
        }
    }
}

// Preserves every argument register (x0-x8, d0-d7); the function takes no stack arguments.
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".type bccl_hook, %function\n"
    "bccl_hook:\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x8, [sp, #16]\n"
    "  adrp x16, g_bccl_tramp\n"
    "  ldr x16, [x16, :lo12:g_bccl_tramp]\n"
    "  blr x16\n"
    "  ldr x0, [sp, #16]\n"
    "  bl bccl_fixup\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
    ".size bccl_hook, .-bccl_hook\n");

static void writeJump(uint32_t *at, uintptr_t target) {
    at[0] = 0x58000050;  // ldr x16, #8
    at[1] = 0xd61f0200;  // br x16
    memcpy(at + 2, &target, 8);
}

__attribute__((constructor)) static void installConfigHook() {
    char exe[256] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0 || !strstr(exe, "vendor.oculus.hardware.sensors@1.0-service")) return;
    FILE *m = fopen("/proc/self/maps", "re");
    if (!m) { slog("hook: no maps"); return; }
    char line[512]; uintptr_t base = 0;
    while (fgets(line, sizeof line, m)) {
        unsigned long a, b, off; char perm[8];
        if (sscanf(line, "%lx-%lx %7s %lx", &a, &b, perm, &off) == 4 && off == 0 &&
            strstr(line, "vendor.oculus.hardware.sensors@1.0-service")) { base = a; break; }
    }
    fclose(m);
    if (!base) { slog("hook: service base not found"); return; }
    uint8_t *f = (uint8_t *)(base + kBcclOff);
    if (memcmp(f, kBcclHead, sizeof kBcclHead) != 0) { slog("hook: unexpected bytes at +0x%lx, skipped", (unsigned long)kBcclOff); return; }

    uint32_t *tr = (uint32_t *)mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tr == MAP_FAILED) { slog("hook: mmap failed"); return; }
    memcpy(tr, f, 16);  // sub sp / str d10 / stp d9,d8 / stp x29,x30: no PC-relative operands
    writeJump(tr + 4, (uintptr_t)(f + 16));
    if (mprotect(tr, 4096, PROT_READ | PROT_EXEC) != 0) { slog("hook: tramp mprotect failed"); return; }
    __builtin___clear_cache((char *)tr, (char *)tr + 64);
    g_bccl_tramp = tr;

    uintptr_t pg = (uintptr_t)f & ~(uintptr_t)4095;
    size_t len = ((uintptr_t)f + 16 - pg + 4095) & ~(size_t)4095;
    if (mprotect((void *)pg, len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) { slog("hook: text mprotect failed"); return; }
    writeJump((uint32_t *)f, (uintptr_t)&bccl_hook);
    __builtin___clear_cache((char *)f, (char *)f + 16);
    mprotect((void *)pg, len, PROT_READ | PROT_EXEC);
    slog("hook: buildCameraConfigurationList patched at %p", f);
}

// ---- full-size frames for the IR app ----
//
// When /dev/quest3-ir-session/full/ exists and is writable, each binned frame
// is also written at full size (mono8, same curve) to <dir>/<inode>.raw, where
// <inode> is the inode of the 640x512 dma-buf the service gave us. The IR app's
// reader (tools/irfeed.c) already knows which buffers belong to which eye and
// maps the matching files.
//
// <dir>/index.bin tells the reader when a copy is complete, so it neither scans
// pixels for changes nor waits for writes to settle. Layout (little endian):
//   0: u32 magic "GSI1", u32 version 2, u32 wake, u32 reserved
//  16: 64 entries of { u64 inode, u64 seq, u64 done_ns, u64 score }
// seq is 0 while the copy is being written, then a new nonzero number (release
// store). done_ns is CLOCK_MONOTONIC at completion; score is the sum of the
// binned frame (brightness). A reader that sees the same nonzero seq before and
// after copying the pixels got a whole frame. Version 2: after each finished
// copy, wake is incremented and futex-woken (shared futex on the file mapping),
// so the IR app's compositor hook can sleep until a frame is done instead of
// polling (tools/system_passthrough.c, ingest_main).

#include <climits>
#include <linux/futex.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>

static uint64_t nowNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *fullDir() {
    // Tests point this elsewhere; the sensor service never sets it.
    static const char *dir = [] { const char *e = getenv("GAMMASHIM_DIR"); return e && *e ? e : "/dev/quest3-ir-session/full/"; }();
    return dir;
}

struct IndexEntry { std::atomic<uint64_t> inode, seq, doneNs, score; };
struct IndexFile { uint32_t magic, version; std::atomic<uint32_t> wake; uint32_t reserved; IndexEntry e[64]; };
static_assert(sizeof(IndexEntry) == 32 && offsetof(IndexFile, e) == 16, "index layout");

struct Shadow { const uint8_t *dst; uint8_t *full; IndexEntry *entry; };

static Shadow g_shadow[64];
static std::atomic<int> g_nshadow{0};
static std::mutex g_shadowLock;
static IndexFile *g_index;
static std::atomic<uint64_t> g_seq{0};
static struct { std::atomic<uint64_t> frames, ns, maxNs; } g_cost;

static IndexFile *openIndex() {
    char path[160];
    snprintf(path, sizeof path, "%sindex.bin", fullDir());
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return nullptr;
    fchmod(fd, 0644);
    void *p = MAP_FAILED;
    struct stat st;
    // Never shrink it: a reader may have it mapped.
    if (fstat(fd, &st) == 0 && (st.st_size >= 4096 || ftruncate(fd, 4096) == 0))
        p = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return nullptr;
    IndexFile *ix = (IndexFile *)p;
    // Entries from an earlier service process name buffers that no longer exist.
    for (auto &e : ix->e) { e.seq.store(0); e.inode.store(0); }
    ix->version = 2;
    ix->magic = 0x31495347;  // "GSI1"
    return ix;
}

static Shadow *shadowFor(const uint8_t *dstp, size_t bytes) {
    const int n = g_nshadow.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) if (g_shadow[i].dst == dstp) return &g_shadow[i];
    static std::atomic<uint64_t> lastMiss{0};
    const uint64_t now = nowNs(), miss = lastMiss.load();
    if (miss && now - miss < 1000000000ull) return nullptr;  // re-check the folder once a second
    // Several camera threads can get here at once; registration is serialised.
    std::lock_guard<std::mutex> lock(g_shadowLock);
    const int m = g_nshadow.load();
    for (int i = 0; i < m; i++) if (g_shadow[i].dst == dstp) return &g_shadow[i];
    if (m >= 64 || access(fullDir(), W_OK) != 0) { lastMiss = now; return nullptr; }
    unsigned long inode = 0;
    FILE *f = fopen("/proc/self/maps", "re");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            unsigned long a, b, off, ino; char perm[8], dev[16];
            if (sscanf(line, "%lx-%lx %7s %lx %15s %lu", &a, &b, perm, &off, dev, &ino) == 6 &&
                (uintptr_t)dstp >= a && (uintptr_t)dstp < b) { inode = ino; break; }
        }
        fclose(f);
    }
    if (!inode) { lastMiss = now; return nullptr; }
    if (!g_index) g_index = openIndex();
    char path[160];
    snprintf(path, sizeof path, "%s%lu.raw", fullDir(), inode);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) { lastMiss = now; return nullptr; }
    fchmod(fd, 0644);
    void *p = MAP_FAILED;
    if (ftruncate(fd, (off_t)bytes) == 0) p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { lastMiss = now; return nullptr; }
    lastMiss = 0;
    Shadow &sh = g_shadow[m];
    sh.dst = dstp;
    sh.full = (uint8_t *)p;
    sh.entry = g_index ? &g_index->e[m] : nullptr;
    if (sh.entry) { sh.entry->seq.store(0); sh.entry->inode.store(inode, std::memory_order_release); }
    g_nshadow.store(m + 1, std::memory_order_release);
    slog("full-size copy %d: buffer inode %lu -> %s", m + 1, inode, path);
    return &sh;
}

static uint8_t *shadowPixels(Shadow *sh) { return sh->full; }

static void shadowBegin(Shadow *sh) {
    if (!sh->entry) return;
    sh->entry->seq.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);  // "being written" before any pixel
}

static void shadowEnd(Shadow *sh, uint64_t score, uint64_t startedNs) {
    const uint64_t done = nowNs();
    if (sh->entry) {
        sh->entry->doneNs.store(done, std::memory_order_relaxed);
        sh->entry->score.store(score, std::memory_order_relaxed);
        sh->entry->seq.store(++g_seq, std::memory_order_release);
        // Wake a reader sleeping on the index (no waiter: a cheap syscall).
        g_index->wake.fetch_add(1, std::memory_order_release);
        syscall(SYS_futex, &g_index->wake, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
    }
    const uint64_t spent = done - startedNs, frames = ++g_cost.frames;
    g_cost.ns += spent;
    uint64_t mx = g_cost.maxNs.load();
    while (spent > mx && !g_cost.maxNs.compare_exchange_weak(mx, spent)) {}
    if (frames % 1500 == 0) {
        slog("bin + full-size copy: %llu frames, avg %llu us, max %llu us",
             (unsigned long long)frames, (unsigned long long)(g_cost.ns.exchange(0) / 1500 / 1000),
             (unsigned long long)(g_cost.maxNs.exchange(0) / 1000));
    }
}

// ---- exported API (same symbols as the stock library) ----

EXPORT void gc_ctor(GC *self, double gamma, int curve, uint16_t fmt)
    __asm__("_ZN15GammaCorrectionC1EdNS_10GammaCurveEN5OSSDK7Sensors2v311PixelFormatE");
EXPORT void gc_ctor2(GC *self, double gamma, int curve, uint16_t fmt)
    __asm__("_ZN15GammaCorrectionC2EdNS_10GammaCurveEN5OSSDK7Sensors2v311PixelFormatE");

EXPORT void gc_ctor(GC *self, double gamma, int curve, uint16_t fmt) {
    new (&self->fn) Fn();
    self->gamma = gamma;
    self->fmt = fmt;
    memset(self->t, 0, sizeof self->t);
    memset(self->a, 0, sizeof self->a);
    if (gamma < 0.5 || gamma > 1.5)
        FATAL("gamma correction factor %f is out of range [%f, %f]", gamma, 0.5, 1.5);
    if (gamma != 1.0) {  // same table bytes as the stock constructor
        double rem = 256.0;
        for (int k = 1; k <= 8; k++) {
            double step = rem - exp2(gamma * -(double)k) * 256.0;
            rem -= step;
            self->a[k - 1] = (uint8_t)lround(step);   // stock: fcvtas
            self->t[k - 1] = (uint8_t)(int)ceil(rem);  // stock: fcvtps
        }
        self->a[8] = self->t[7];
    }
    initCopy10();
    LOGI("GammaCorrection gamma=%.2f curve=%d fmt=%u", gamma, curve, fmt);
    switch (fmt) {
    case kFmtMono8: case kFmtMono8b:
        if (gamma == 1.0) {
            self->fn = [](SpanC s, Span d, unsigned long w, unsigned long st) { mono8Lut(nullptr, s, d, w, st); };
        } else {
            LOGW("MONO8 gamma %.2f: approximate curve (not used by the stock service)", gamma);
            auto *L = new PowLut;
            for (int v = 0; v < 256; v++) L->m8[v] = (uint8_t)lrint(255.0 * pow(v / 255.0, gamma));
            self->fn = [L](SpanC s, Span d, unsigned long w, unsigned long st) { mono8Lut(L->m8, s, d, w, st); };
        }
        return;
    case kFmtRaw10: case kFmtRaw10b:
        if (gamma == 1.0) {
            self->fn = [](SpanC s, Span d, unsigned long w, unsigned long st) { raw10Lut(g_copy10, s, d, w, st, "copyRAW10"); };
        } else if (curve == 2) {
            self->fn = [](SpanC s, Span d, unsigned long w, unsigned long st) { raw10Lut(kPoint5Offset, s, d, w, st, "Point5Offset"); };
        } else if (curve == 1) {
            self->fn = [](SpanC s, Span d, unsigned long w, unsigned long st) { raw10Lut(kPoint5, s, d, w, st, "Point5"); };
        } else {
            LOGW("RAW10 gamma %.2f curve %d: approximate curve (not used by the stock service)", gamma, curve);
            auto *L = new PowLut;
            for (int v = 0; v < 1024; v++) L->r10[v] = (uint8_t)lrint(255.0 * pow(v / 1023.0, gamma));
            self->fn = [L](SpanC s, Span d, unsigned long w, unsigned long st) { raw10Lut(L->r10, s, d, w, st, "applyRAW10"); };
        }
        return;
    default:
        FATAL("Unsupported pixel format %d", fmt);
    }
}
EXPORT void gc_ctor2(GC *self, double gamma, int curve, uint16_t fmt) { gc_ctor(self, gamma, curve, fmt); }

EXPORT double gc_getGamma(const GC *self) __asm__("_ZNK15GammaCorrection8getGammaEv");
EXPORT double gc_getGamma(const GC *self) { return self->gamma; }
EXPORT uint16_t gc_getFmt(const GC *self) __asm__("_ZNK15GammaCorrection14getPixelFormatEv");
EXPORT uint16_t gc_getFmt(const GC *self) { return self->fmt; }

#define SPANFN(sym, name, body)                                                              \
    EXPORT void name(void *self, SpanC s, Span d, unsigned long w, unsigned long st) __asm__(sym); \
    EXPORT void name(void *self, SpanC s, Span d, unsigned long w, unsigned long st) { (void)self; body; }

SPANFN("_ZN15GammaCorrection28applyRAW10ApproxPoint5OffsetEN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_p5o, raw10Lut(kPoint5Offset, s, d, w, st, "Point5Offset"))
SPANFN("_ZN15GammaCorrection31applyRAW10ApproxPoint5OffsetRefEN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_p5or, raw10Lut(kPoint5Offset, s, d, w, st, "Point5OffsetRef"))
SPANFN("_ZN15GammaCorrection22applyRAW10ApproxPoint5EN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_p5, raw10Lut(kPoint5, s, d, w, st, "Point5"))
SPANFN("_ZN15GammaCorrection25applyRAW10ApproxPoint5RefEN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_p5r, raw10Lut(kPoint5, s, d, w, st, "Point5Ref"))
SPANFN("_ZN15GammaCorrection9copyRAW10EN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_c10, (initCopy10(), raw10Lut(g_copy10, s, d, w, st, "copyRAW10")))
SPANFN("_ZN15GammaCorrection9copyMONO8EN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_c8, mono8Lut(nullptr, s, d, w, st))
SPANFN("_ZN15GammaCorrection10applyRAW10EN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_a10, (LOGW("applyRAW10 called directly: not supported"), (void)0))
SPANFN("_ZN15GammaCorrection10applyMONO8EN3gsl4spanIKhLm18446744073709551615EEENS1_IhLm18446744073709551615EEEmm",
       gc_a8, (LOGW("applyMONO8 called directly: not supported"), (void)0))
