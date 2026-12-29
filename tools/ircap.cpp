// ircap: standalone camera client for the Quest 3 camera HAL.
//
// Drives Meta's own wrapper library (/system_ext/lib64/libvrsensors-hidlwrapper.so)
// through dlsym, so no HIDL headers are needed:
//   createCameraProvider() -> getProperties() -> getStreamInternal(purpose, client, cameraId)
//   -> getConfiguration() -> stream()->setCallback() + addTo(compositeStream) -> start()
//   -> CompositeStream::wait() loop -> stop().
// The wrapper hosts the ISensorClient binder and builds the frame-set FMQ itself.
// Frames are dumped by scanning this process's own dma-buf fds (the image buffers the
// HAL handed over in getConfiguration) once frame-set callbacks have arrived.
//
// Usage (root, headset awake): ircap <purpose> <cameraId|-> [client] [frames] [outdir]
// Build: NDK clang++ --target=aarch64-linux-android34 -static-libstdc++ (see build line in docs).
#include <dlfcn.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <optional>
#include <string>

// Return slots. A non-trivial destructor makes the compiler pass the result address in x8,
// as the library's functions (returning unique_ptr / std::vector / structs) expect.
struct Ret8 { void *p = nullptr; ~Ret8() {} };
struct RetBig { uint64_t q[64]; RetBig() { memset(q, 0, sizeof q); } ~RetBig() {} };
struct GSpan { size_t n; void *p; };          // gsl::span<T> = { size, data }
struct WaitArg { int64_t ns; uint32_t index; uint32_t pad; };  // variant<nanoseconds, time_point>

static std::atomic<int> g_frames{0};
static std::atomic<bool> g_stop{false};
static GSpan g_last{};
static uint8_t g_fs[0x3d0];

static void *must(void *lib, const char *sym) {
  void *p = dlsym(lib, sym);
  if (!p) { fprintf(stderr, "dlsym %s: %s\n", sym, dlerror()); exit(2); }
  return p;
}

static void hexdump(const char *tag, const void *base, size_t len) {
  const uint8_t *b = (const uint8_t *)base;
  printf("-- %s (%zu bytes @%p)\n", tag, len, base);
  for (size_t i = 0; i < len; i += 16) {
    printf("  %04zx:", i);
    for (size_t j = 0; j < 16 && i + j < len; j++) printf(" %02x", b[i + j]);
    printf("  ");
    for (size_t j = 0; j < 16 && i + j < len; j++) putchar(b[i + j] >= 32 && b[i + j] < 127 ? b[i + j] : '.');
    putchar('\n');
  }
}

// Print a libc++ std::string at p if it looks like one.
static void maybe_str(const char *tag, const uint8_t *p) {
  if ((p[0] & 1) == 0) {
    size_t n = p[0] >> 1;
    if (n > 0 && n < 23) printf("    %s short-str \"%.*s\"\n", tag, (int)n, (const char *)p + 1);
  } else {
    size_t n; const char *d; memcpy(&n, p + 8, 8); memcpy(&d, p + 16, 8);
    if (n > 0 && n < 512 && ((uintptr_t)d >> 40) != 0) printf("    %s long-str \"%.*s\"\n", tag, (int)n, d);
  }
}

static void dump_vector(const char *tag, const RetBig &r, size_t maxbytes) {
  const uint8_t *b = (const uint8_t *)r.q[0], *e = (const uint8_t *)r.q[1];
  printf("%s: vector begin=%p end=%p (%zu bytes)\n", tag, b, e, (size_t)(e - b));
  if (!b || e <= b || (size_t)(e - b) > (1u << 20)) { hexdump(tag, &r, 64); return; }
  size_t n = (size_t)(e - b);
  hexdump(tag, b, n < maxbytes ? n : maxbytes);
  for (size_t i = 0; i + 24 <= n; i += 8) {
    char t[32]; snprintf(t, sizeof t, "+%zx", i); maybe_str(t, b + i);
  }
}

struct DmaBuf { int fd; size_t size; };

static size_t fd_dmabuf_size(int fd) {
  char path[64], link[128];
  snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(path, link, sizeof link - 1);
  if (n <= 0) return 0;
  link[n] = 0;
  if (getenv("IRCAP_LISTFD")) printf("    fd %d -> %s\n", fd, link);
  if (!strstr(link, "dmabuf")) return 0;
  snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  char line[256]; size_t sz = 0;
  while (fgets(line, sizeof line, f)) if (!strncmp(line, "size:", 5)) sz = strtoull(line + 5, nullptr, 10);
  fclose(f);
  return sz;
}

#define DMA_BUF_SYNC_READ (1 << 0)
#define DMA_BUF_SYNC_START (0 << 2)
#define DMA_BUF_SYNC_END (1 << 2)
struct dma_buf_sync { uint64_t flags; };
#define DMA_BUF_IOCTL_SYNC _IOW('b', 0, struct dma_buf_sync)

static int dump_dmabufs(const char *outdir, const char *tag) {
  DIR *d = opendir("/proc/self/fd");
  if (!d) return 0;
  int count = 0;
  while (dirent *e = readdir(d)) {
    int fd = atoi(e->d_name);
    if (fd <= 2) continue;
    size_t sz = fd_dmabuf_size(fd);
    if (!sz) continue;
    void *m = mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { printf("  fd %d size %zu: mmap failed\n", fd, sz); continue; }
    dma_buf_sync s{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
    const uint8_t *p = (const uint8_t *)m;
    uint64_t sum = 0; size_t nz = 0;
    for (size_t i = 0; i < sz; i += 64) { sum += p[i]; nz += p[i] != 0; }
    printf("  fd %d dmabuf size %zu  sampled-nonzero %zu/%zu  mean %.1f\n", fd, sz, nz, sz / 64,
           (double)sum / (double)(sz / 64));
    // IRCAP_MINDUMP / IRCAP_MAXDUMP: write only buffers of at least that many bytes, and
    // at most that many files per call (full-size raw colour buffers are ~20 MB each).
    const char *mn = getenv("IRCAP_MINDUMP"), *mx = getenv("IRCAP_MAXDUMP");
    if (sz >= (mn ? strtoull(mn, nullptr, 10) : 4096) && (!mx || count < atoi(mx))) {
      char out[256];
      snprintf(out, sizeof out, "%s/%s_fd%d_%zu.bin", outdir, tag, fd, sz);
      int o = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (o >= 0) { size_t w = 0; while (w < sz) { ssize_t k = write(o, p + w, sz - w); if (k <= 0) break; w += k; } close(o); }
      count++;
    }
    s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
    munmap(m, sz);
  }
  closedir(d);
  return count;
}

static void on_signal(int) { g_stop = true; }

int main(int argc, char **argv) {
  const char *purpose = argc > 1 ? argv[1] : "mr_monochrome";
  const char *camid = argc > 2 ? argv[2] : "0";
  const char *client = argc > 3 ? argv[3] : "ircap";
  int want = argc > 4 ? atoi(argv[4]) : 10;
  const char *outdir = argc > 5 ? argv[5] : "/dev/quest3-ir-session";
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGALRM, on_signal);
  setvbuf(stdout, nullptr, _IOLBF, 0);

  void *hb = dlopen("libhidlbase.so", RTLD_NOW | RTLD_GLOBAL);
  void *w = dlopen("/system_ext/lib64/libvrsensors-hidlwrapper.so", RTLD_NOW | RTLD_GLOBAL);
  if (!hb || !w) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }

  // hwbinder thread pool so the HAL can call back into the wrapper's ISensorClient.
  ((int (*)(size_t, bool))must(hb, "_ZN7android8hardware22configureRpcThreadpoolEmb"))(4, false);
  {
    Ret8 ps = ((Ret8(*)())must(hb, "_ZN7android8hardware12ProcessState4selfEv"))();
    ((void (*)(void *))must(hb, "_ZN7android8hardware12ProcessState15startThreadPoolEv"))(ps.p);
  }
  // 1 = log HIDL transport errors instead of aborting.
  ((void (*)(int))must(w, "_ZN3OVR7Sensors23setTransportErrorActionENS0_20TransportErrorActionE"))(1);

  auto createProvider = (Ret8(*)())must(w, "_ZN3OVR7Sensors11HidlWrapper2v120createCameraProviderEv");
  auto getProperties = (RetBig(*)(void *))must(w, "_ZN3OVR7Sensors11HidlWrapper14CameraProvider13getPropertiesEv");
  auto getStream = (Ret8(*)(void *, const std::string &, const std::string &, const std::optional<std::string> &))must(
      w, "_ZN3OVR7Sensors11HidlWrapper14CameraProvider17getStreamInternalERKNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEESB_RKNS3_8optionalIS9_EE");
  auto getConfig = (RetBig(*)(void *))must(w, "_ZN3OVR7Sensors11HidlWrapper12CameraStream16getConfigurationEv");
  auto streamOf = (void *(*)(void *))must(w, "_ZN3OVR7Sensors11HidlWrapper12CameraStream6streamEv");
  auto startS = (void (*)(void *))must(w, "_ZN3OVR7Sensors11HidlWrapper12CameraStream5startEv");
  auto stopS = (void (*)(void *))must(w, "_ZN3OVR7Sensors11HidlWrapper12CameraStream4stopEv");
  auto createComp = (Ret8(*)())must(w, "_ZN3OVR7Sensors11HidlWrapper2v122createStreamCompositorEv");
  auto createCS = (Ret8(*)(void *, const std::string &))must(
      w, "_ZN3OVR7Sensors11HidlWrapper16StreamCompositor21createCompositeStreamERKNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEE");
  auto waitCS = (uint32_t(*)(void *, const WaitArg *))must(
      w, "_ZN3OVR7Sensors11HidlWrapper15CompositeStream4waitERKNSt3__17variantIJNS3_6chrono8durationIxNS3_5ratioILl1ELl1000000000EEEEENS5_10time_pointINS5_12steady_clockES9_EEEEE");

  Ret8 prov = createProvider();
  printf("provider %p\n", prov.p);
  if (!prov.p) return 3;

  RetBig props = getProperties(prov.p);
  dump_vector("properties", props, 4096);
  if (!strcmp(purpose, "props")) _exit(0);

  std::optional<std::string> cam;
  if (!strcmp(camid, "empty")) cam = std::string();
  else if (strcmp(camid, "-")) cam = std::string(camid);
  printf("getStream purpose=%s camera=%s client=%s\n", purpose, cam ? cam->c_str() : "(all active slots)", client);
  Ret8 cs = getStream(prov.p, std::string(purpose), std::string(client), cam);
  printf("cameraStream %p\n", cs.p);
  if (!cs.p) return 4;

  // The HAL registers the client in prepareStream (the frame-set FMQ hand-over done by addTo);
  // getConfiguration answers 2 for an unregistered client, so addTo comes first.
  void *istream = streamOf(cs.p);
  void **vt = *(void ***)istream;
  auto addTo = (void (*)(void *, void *))vt[2];
  auto setCallback = (void (*)(void *, std::function<void(GSpan)> *))vt[5];
  {
    std::function<void(GSpan)> cb = [](GSpan s) {
      g_last = s;
      // outer span -> inner span {n, FrameSet*}; FrameSet = {u64 id; 10 x 0x60 frame records; u8; u8 count}
      if (s.n && s.p) {
        const GSpan *in = (const GSpan *)s.p;
        if (in->n && in->p) memcpy(g_fs, in->p, sizeof g_fs);
      }
      g_frames++;
    };
    setCallback(istream, &cb);
  }
  Ret8 comp = createComp();
  Ret8 composite = createCS(comp.p, std::string("ircap"));
  printf("istream %p compositor %p composite %p\n", istream, comp.p, composite.p);
  addTo(istream, composite.p);
  printf("addTo done\n");

  RetBig cfg = getConfig(cs.p);
  hexdump("configuration (return object)", cfg.q, 64);
  dump_vector("configuration[0]", cfg, 2048);
  auto getMeta = (RetBig(*)(void *))must(w, "_ZN3OVR7Sensors11HidlWrapper12CameraStream11getMetadataEv");
  RetBig meta = getMeta(cs.p);
  hexdump("metadata (return object)", meta.q, 64);
  dump_vector("metadata[0]", meta, 1024);
  printf("dma-bufs after getConfiguration + getMetadata:\n");
  dump_dmabufs(outdir, "precfg");
  if (want < 0) { printf("probe only (frames<0): not starting\n"); _exit(0); }

  printf("start\n");
  startS(cs.p);
  alarm(30);
  int dumped = 0;
  time_t t0 = time(nullptr);
  while (!g_stop) {
    WaitArg wa{100000000, 0, 0};
    waitCS(composite.p, &wa);
    int f = g_frames.load();
    if (f && (f == 1 || f % 30 == 0)) printf("frames %d span n=%zu p=%p (t+%lds)\n", f, g_last.n, g_last.p, (long)(time(nullptr) - t0));
    if (f >= want && !dumped) {
      printf("last frame set: id %llu count %u\n", (unsigned long long)*(uint64_t *)g_fs, g_fs[0x3c9]);
      for (int k = 0; k < g_fs[0x3c9] && k < 10; k++) {
        char t[32]; snprintf(t, sizeof t, "frame record %d", k);
        hexdump(t, g_fs + 8 + 0x60 * k, 0x60);
      }
      printf("dumping dma-bufs at frame %d:\n", f);
      dump_dmabufs(outdir, "frame");
      dumped = 1;
      break;
    }
  }
  if (!dumped) { printf("no/too few frames (%d); dumping anyway:\n", g_frames.load()); dump_dmabufs(outdir, "nofr"); }
  printf("stop\n");
  stopS(cs.p);
  printf("done, frames=%d\n", g_frames.load());
  fflush(stdout);
  _exit(0);  // skip wrapper destructors
}
