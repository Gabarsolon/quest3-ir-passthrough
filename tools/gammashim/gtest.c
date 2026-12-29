// gtest <lib.so> <mode> : run GammaCorrection variants from a libgammacorrection build
// mode "maps": print per-value maps for every variant and some gammas
// mode "img <in> <w> <stride> <dstsize> <gamma> <curve> <fmt> <out>": run one image
// mode "bench <in> <dstfile> <iters> <out>": time the 1280x1024 -> 640x512 Point5Offset
//   call on a file-backed destination (so the shim also writes its full-size copy
//   and index under $GAMMASHIM_DIR); writes the binned result to <out>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
typedef struct { size_t n; const uint8_t *p; } SpanC;
typedef struct { size_t n; uint8_t *p; } Span;
typedef void (*ctor_t)(void *self, double g, int curve, int fmt);
typedef void (*call_t)(void *f, SpanC *s, Span *d, size_t *w, size_t *st);
static ctor_t ctor;
static void run(double g, int curve, int fmt, const uint8_t *src, size_t sn, uint8_t *dst, size_t dn, size_t w, size_t st) {
    _Alignas(16) uint8_t obj[0x80];
    memset(obj, 0xcc, sizeof obj);
    ctor(obj, g, curve, fmt);
    void *f = *(void **)(obj + 0x20);
    void **vt = *(void ***)f;
    SpanC s = { sn, src }; Span d = { dn, dst };
    ((call_t)vt[6])(f, &s, &d, &w, &st);
    ((void (*)(void *))vt[4])(f); // destroy (inline storage)
}
int main(int argc, char **argv) {
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
    ctor = (ctor_t)dlsym(h, "_ZN15GammaCorrectionC1EdNS_10GammaCurveEN5OSSDK7Sensors2v311PixelFormatE");
    if (!ctor) { printf("no ctor\n"); return 1; }
    if (!strcmp(argv[2], "maps")) {
        static uint8_t raw[1280], m8[256], out[1024];
        for (int i = 0; i < 256; i++) {
            int v[4]; for (int k = 0; k < 4; k++) v[k] = i * 4 + k;
            uint8_t *q = raw + i * 5;
            for (int k = 0; k < 4; k++) q[k] = v[k] >> 2;
            q[4] = (v[0] & 3) | (v[1] & 3) << 2 | (v[2] & 3) << 4 | (v[3] & 3) << 6;
        }
        for (int i = 0; i < 256; i++) m8[i] = i;
        double gs[] = { 0.5, 0.6, 0.7, 0.75, 0.8, 0.9, 1.0, 1.1, 1.25, 1.4, 1.5 };
        int curves[] = { 0, 1, 2 };
        for (unsigned gi = 0; gi < sizeof gs / sizeof *gs; gi++) for (int ci = 0; ci < 3; ci++) {
            memset(out, 0, sizeof out);
            run(gs[gi], curves[ci], 7, raw, 1280, out, 1024, 1024, 1024);
            printf("RAW10 g=%.2f c=%d", gs[gi], curves[ci]);
            for (int i = 0; i < 1024; i++) printf(" %d", out[i]);
            printf("\n");
            if (ci == 0) {
                memset(out, 0, sizeof out);
                run(gs[gi], 0, 1, m8, 256, out, 256, 256, 256);
                printf("MONO8 g=%.2f", gs[gi]);
                for (int i = 0; i < 256; i++) printf(" %d", out[i]);
                printf("\n");
            }
        }
        return 0;
    }
    if (!strcmp(argv[2], "img")) {
        FILE *fi = fopen(argv[3], "rb"); fseek(fi, 0, SEEK_END); size_t sn = ftell(fi); fseek(fi, 0, SEEK_SET);
        uint8_t *src = malloc(sn); fread(src, 1, sn, fi); fclose(fi);
        size_t w = strtoul(argv[4], 0, 0), st = strtoul(argv[5], 0, 0), dn = strtoul(argv[6], 0, 0);
        uint8_t *dst = calloc(1, dn + 4096);
        memset(dst + dn, 0xa5, 4096);
        run(atof(argv[7]), atoi(argv[8]), atoi(argv[9]), src, sn, dst, dn, w, st);
        for (int i = 0; i < 4096; i++) if (dst[dn + i] != 0xa5) { printf("OVERRUN at +%d\n", i); break; }
        FILE *fo = fopen(argv[10], "wb"); fwrite(dst, 1, dn, fo); fclose(fo);
        printf("ok %zu -> %zu\n", sn, dn);
        return 0;
    }
    if (!strcmp(argv[2], "bench")) {
        FILE *fi = fopen(argv[3], "rb"); fseek(fi, 0, SEEK_END); size_t sn = ftell(fi); fseek(fi, 0, SEEK_SET);
        uint8_t *src = malloc(sn); fread(src, 1, sn, fi); fclose(fi);
        int fd = open(argv[4], O_RDWR | O_CREAT, 0644);
        ftruncate(fd, 327680);
        uint8_t *dst = mmap(0, 327680, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        int iters = atoi(argv[5]);
        struct timespec a, b;
        run(0.5, 2, 7, src, sn, dst, 327680, 640, 640); /* warm-up, registers the copy */
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < iters; i++) run(0.5, 2, 7, src, sn, dst, 327680, 640, 640);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double us = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1e3 / iters;
        FILE *fo = fopen(argv[6], "wb"); fwrite(dst, 1, 327680, fo); fclose(fo);
        printf("bench %zu -> 327680: %.0f us per frame\n", sn, us);
        return 0;
    }
    return 1;
}
