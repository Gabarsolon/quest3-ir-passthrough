// ir-rawcolour: the colour cameras' raw frames for the full-size colour decoder.
//
// In the full-size mode the camera stack hands passthrough 4160x3120 YUV frames
// whose colour is wrong: the ISP demosaics the IMX471's Quad Bayer mosaic as a
// plain Bayer one. With the raw stream switched on (ir1280.sh colour-raw), the
// sensor service also delivers each capture's RAW10 frame (4656x3496, Quad Bayer
// BGGR) to purpose cam2bridge, in the same frame set as the YUV frame. This
// helper is that client:
//  - it drives Meta's wrapper library (libvrsensors-hidlwrapper.so) through
//    dlsym, as tools/ircap.cpp does;
//  - it learns the image buffers by interposing libimagebuffer's ImageBuffer
//    constructor (the executable exports it, so the wrapper binds to ours, which
//    calls the real one);
//  - it wraps each raw buffer as an RGBA8 1280x3988 AHardwareBuffer over the same
//    bytes (1280 * 3988 * 4 = 20418560, the raw buffer's size): the handle of a
//    freshly allocated buffer of that layout, cloned with the raw buffer's dma-buf
//    in place of its own. The compositor's EGL has no
//    EGL_EXT_image_dma_buf_import, but it imports AHardwareBuffers;
//  - it serves them on the abstract unix socket "quest3-ir-raw"
//    (SOCK_SEQPACKET): a header, the buffers (AHardwareBuffer_sendHandleToUnixSocket),
//    then one record per frame set: per camera the YUV buffer index, the raw
//    buffer index and the capture time.
// Camera buffers are only read. When the camera stack hands over new buffers
// (a reconfiguration) the helper exits; the controller starts it again.
//
// Usage (root): ir-rawcolour [--seconds N] [--detached]
// It stops with its parent (the controller) unless --detached (manual tests).
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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

#include "rawcolour.h"

// Return slots. A non-trivial destructor makes the compiler pass the result
// address in x8, as the library's functions (returning unique_ptr / std::vector /
// structs) expect.
struct Ret8 { void *p = nullptr; ~Ret8() {} };
struct RetBig { uint64_t q[64]; RetBig() { memset(q, 0, sizeof q); } ~RetBig() {} };
struct GSpan { size_t n; void *p; };                            // gsl::span<T> = { size, data }
struct WaitArg { int64_t ns; uint32_t index; uint32_t pad; };   // variant<nanoseconds, time_point>
struct NativeHandle { int version, numFds, numInts; int data[]; };

static const uint32_t RAW_FORMAT = 0x25;       // HAL_PIXEL_FORMAT_RAW10
static const size_t RECORD_BYTES = 0x60;     // frame set: u64 id; 10 x 0x60 records; ...; u8 count at 0x3c9
static const uint32_t STREAM_RAW = 2, STREAM_YUV = 13;

static std::atomic<bool> g_stop{false};
static std::atomic<int> g_client{-1};
static std::atomic<uint64_t> g_sets{0}, g_sent{0}, g_dropped{0};
static std::atomic<bool> g_reconfigured{false};
static int g_slot_camera[2] = {-1, -1};

static uint64_t now_ns() {
  timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void *must(void *lib, const char *sym) {
  void *p = dlsym(lib, sym);
  if (!p) { fprintf(stderr, "dlsym %s: %s\n", sym, dlerror()); exit(2); }
  return p;
}

// ---- Image buffers the wrapper receives, in order ----

struct Handle {
  int fd;               // our own dup of the buffer's dma-buf
  int width, height;    // unaligned size
  int stride, format;
  size_t size;
};
static pthread_mutex_t g_handles_lock = PTHREAD_MUTEX_INITIALIZER;
static Handle g_handles[64];
static int g_handle_count = 0;
static bool g_handles_frozen = false;

// libimagebuffer: OVR::Sensors::ImageBuffer::ImageBuffer(native_handle const*, native_handle const*).
// The second handle is the gralloc buffer: fds {buffer, metadata}, then
// magic, flags, width (aligned), height, unaligned width, unaligned height, format.
extern "C" __attribute__((visibility("default"))) void
_ZN3OVR7Sensors11ImageBufferC1EPK13native_handleS4_(void *self, const NativeHandle *a, const NativeHandle *b) {
  using Ctor = void (*)(void *, const NativeHandle *, const NativeHandle *);
  static Ctor real = (Ctor)dlsym(RTLD_NEXT, "_ZN3OVR7Sensors11ImageBufferC1EPK13native_handleS4_");
  if (b && b->numFds >= 2 && b->numInts >= 7) {
    pthread_mutex_lock(&g_handles_lock);
    if (g_handles_frozen) g_reconfigured = true;
    else if (g_handle_count < 64) {
      Handle &h = g_handles[g_handle_count];
      h.fd = fcntl(b->data[0], F_DUPFD_CLOEXEC, 3);
      h.stride = b->data[4]; h.width = b->data[6]; h.height = b->data[7]; h.format = b->data[8];
      h.size = h.fd >= 0 ? (size_t)lseek(h.fd, 0, SEEK_END) : 0;
      if (h.fd >= 0) g_handle_count++;
    }
    pthread_mutex_unlock(&g_handles_lock);
  }
  if (real) real(self, a, b);
}

// ---- Stream configuration: which handles belong to which camera and stream ----

struct Entry { int camera, type, width, height, stride, format; };

// getConfiguration's vector: 120-byte entries {camera, stream type, width,
// height, stride, format, ...}. The image buffers come with getMetadata, in
// the entries' order (raw: 6 a camera; YUV: 9 a camera).
static int parse_configuration(const RetBig &r, Entry *out, int max) {
  const uint8_t *b = (const uint8_t *)r.q[0], *e = (const uint8_t *)r.q[1];
  if (!b || e <= b || (size_t)(e - b) % 120 || (size_t)(e - b) > 120u * 16) return -1;
  int n = 0;
  for (const uint8_t *p = b; p < e && n < max; p += 120, n++) {
    const int32_t *v = (const int32_t *)p;
    out[n] = {v[0], v[1], v[2], v[3], v[4], v[5]};
  }
  return n;
}

// The raw buffers as RGBA8 views, per camera slot and raw buffer index.
static AHardwareBuffer *g_views[2][RAW_PER_CAMERA];
static int g_raw_per_camera = 0;

static bool make_views(const Entry *entries, int n) {
  using GetHandle = const NativeHandle *(*)(const AHardwareBuffer *);
  using FromHandle = int (*)(const AHardwareBuffer_Desc *, const NativeHandle *, int32_t, AHardwareBuffer **);
  auto get_handle = (GetHandle)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getNativeHandle");
  auto from_handle = (FromHandle)dlsym(RTLD_DEFAULT, "AHardwareBuffer_createFromHandle");
  if (!get_handle || !from_handle) { printf("ERROR: AHardwareBuffer handle functions missing\n"); return false; }
  pthread_mutex_lock(&g_handles_lock);
  g_handles_frozen = true;
  // The raw buffers in order: the first raw entry's camera, then the second's.
  int raw_entry_camera[2] = {-1, -1}, raw_entries = 0;
  for (int i = 0; i < n; i++)
    if (entries[i].type == (int)STREAM_RAW && raw_entries < 2) raw_entry_camera[raw_entries++] = entries[i].camera;
  int raw_index[64], raw_count = 0;
  for (int i = 0; i < g_handle_count; i++) if (g_handles[i].format == (int)RAW_FORMAT) raw_index[raw_count++] = i;
  bool ok = raw_entries == 2 && raw_count >= 2 && raw_count % 2 == 0 && raw_count <= 2 * RAW_PER_CAMERA;
  if (!ok) printf("ERROR: %d raw buffers for %d raw streams (%d image buffers)\n", raw_count, raw_entries, g_handle_count);
  int per = raw_count / 2, raw_slots = 0;
  for (int j = 0; ok && j < raw_count; j++) {
    const Handle &h = g_handles[raw_index[j]];
    int camera = raw_entry_camera[j / per], k = j % per;
    int slot = camera == g_slot_camera[0] ? 0 : camera == g_slot_camera[1] ? 1 : -1;
    if (slot < 0 || h.width != RAW_WIDTH || h.height != RAW_HEIGHT || h.stride != RAW_STRIDE ||
        h.size != (size_t)VIEW_WIDTH * VIEW_HEIGHT * 4) {
      printf("ERROR: raw buffer %d: %dx%d stride %d size %zu, not the tested layout\n", raw_index[j], h.width, h.height,
             h.stride, h.size);
      ok = false; break;
    }
    {
      AHardwareBuffer_Desc d = {};
      d.width = VIEW_WIDTH; d.height = VIEW_HEIGHT; d.layers = 1;
      d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM; d.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
      AHardwareBuffer *layout = nullptr, *view = nullptr;
      if (AHardwareBuffer_allocate(&d, &layout) != 0) { printf("ERROR: view allocation failed\n"); ok = false; break; }
      AHardwareBuffer_Desc got;
      AHardwareBuffer_describe(layout, &got);
      const NativeHandle *lh = get_handle(layout);
      if (got.stride != VIEW_WIDTH || !lh || lh->numFds != 2) {
        printf("ERROR: view layout stride %u fds %d\n", got.stride, lh ? lh->numFds : -1);
        AHardwareBuffer_release(layout); ok = false; break;
      }
      size_t bytes = sizeof(NativeHandle) + (size_t)(lh->numFds + lh->numInts) * sizeof(int);
      NativeHandle *clone = (NativeHandle *)malloc(bytes);
      memcpy(clone, lh, bytes);
      clone->data[0] = h.fd;  // the raw buffer's bytes; the metadata stays the layout's
      int r = from_handle(&got, clone, 3 /* AHARDWAREBUFFER_CREATE_FROM_HANDLE_METHOD_CLONE */, &view);
      free(clone);
      AHardwareBuffer_release(layout);
      if (r != 0 || !view) { printf("ERROR: raw view import failed: %d\n", r); ok = false; break; }
      g_views[slot][k] = view;
      raw_slots++;
    }
  }
  pthread_mutex_unlock(&g_handles_lock);
  if (!ok) return false;
  for (int s = 0; s < 2; s++) {
    int k = 0;
    while (k < RAW_PER_CAMERA && g_views[s][k]) k++;
    if (s == 0) g_raw_per_camera = k;
    if (k == 0 || k != g_raw_per_camera) { printf("ERROR: raw buffers per camera: %d\n", k); return false; }
  }
  printf("raw views: %d (%d per camera)\n", raw_slots, g_raw_per_camera);
  return true;
}

// ---- Socket ----

static void close_client() {
  int fd = g_client.exchange(-1);
  if (fd >= 0) close(fd);
}

static void *serve(void *arg) {
  int server = (int)(intptr_t)arg;
  while (!g_stop) {
    int fd = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) { if (errno == EINTR) continue; usleep(100000); continue; }
    timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    RawHeader h = {};
    h.magic = RAW_MAGIC_HEADER; h.version = RAW_VERSION; h.per_camera = (uint32_t)g_raw_per_camera;
    h.width = RAW_WIDTH; h.height = RAW_HEIGHT; h.stride = RAW_STRIDE; h.view_width = VIEW_WIDTH; h.view_height = VIEW_HEIGHT;
    h.camera[0] = g_slot_camera[0]; h.camera[1] = g_slot_camera[1];
    bool ok = send(fd, &h, sizeof h, MSG_NOSIGNAL) == (ssize_t)sizeof h;
    for (int s = 0; ok && s < 2; s++)
      for (int k = 0; ok && k < g_raw_per_camera; k++) ok = AHardwareBuffer_sendHandleToUnixSocket(g_views[s][k], fd) == 0;
    if (!ok) { printf("client hand-over failed: %s\n", strerror(errno)); close(fd); continue; }
    int old = g_client.exchange(fd);
    if (old >= 0) close(old);
    printf("client connected; %d buffers sent\n", 2 * g_raw_per_camera);
    fflush(stdout);
  }
  return nullptr;
}

// One frame set: per camera the YUV and the raw buffer index of the same capture.
static void on_frame_set(const uint8_t *set) {
  g_sets++;
  int client = g_client.load();
  if (client < 0) return;
  RawFrame f = {};
  f.magic = RAW_MAGIC_FRAME; f.seq = (uint32_t)g_sets.load(); f.arrival_ns = now_ns();
  for (int s = 0; s < 2; s++) { f.cam[s].yuv = -1; f.cam[s].raw = -1; }
  int count = set[0x3c9];
  for (int r = 0; r < count && r < 10; r++) {
    const uint8_t *rec = set + 8 + RECORD_BYTES * r;
    uint32_t camera, index, type; uint64_t capture, publish;
    memcpy(&camera, rec, 4); memcpy(&index, rec + 4, 4); memcpy(&type, rec + 8, 4);
    memcpy(&capture, rec + 0x40, 8); memcpy(&publish, rec + 0x50, 8);
    int s = (int)camera == g_slot_camera[0] ? 0 : (int)camera == g_slot_camera[1] ? 1 : -1;
    if (s < 0 || !capture) continue;
    double exposure, gain;
    memcpy(&exposure, rec + 0x18, 8); memcpy(&gain, rec + 0x20, 8);
    if (type == STREAM_YUV) {
      f.cam[s].yuv = (int32_t)index; f.cam[s].capture_ns = capture;
      f.cam[s].gain = (float)gain; f.cam[s].exposure = (float)exposure;
    }
    else if (type == STREAM_RAW && index < (uint32_t)g_raw_per_camera) f.cam[s].raw = (int32_t)index;
    if (publish > f.publish_ns) f.publish_ns = publish;
  }
  // The raw frame must be the YUV frame's capture.
  for (int r = 0; r < count && r < 10; r++) {
    const uint8_t *rec = set + 8 + RECORD_BYTES * r;
    uint32_t camera, type; uint64_t capture;
    memcpy(&camera, rec, 4); memcpy(&type, rec + 8, 4); memcpy(&capture, rec + 0x40, 8);
    int s = (int)camera == g_slot_camera[0] ? 0 : (int)camera == g_slot_camera[1] ? 1 : -1;
    if (s >= 0 && type == STREAM_RAW && capture != f.cam[s].capture_ns) f.cam[s].raw = -1;
  }
  ssize_t n = send(client, &f, sizeof f, MSG_DONTWAIT | MSG_NOSIGNAL);
  if (n == (ssize_t)sizeof f) g_sent++;
  else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) g_dropped++;
  else { printf("client gone: %s\n", n < 0 ? strerror(errno) : "short write"); close_client(); }
}

static void on_signal(int) { g_stop = true; }

int main(int argc, char **argv) {
  double seconds = 0;
  bool detached = false;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
    else if (!strcmp(argv[i], "--detached")) detached = true;
  }
  setvbuf(stdout, nullptr, _IOLBF, 0);
  if (!detached) prctl(PR_SET_PDEATHSIG, SIGTERM);
  signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGPIPE, SIG_IGN);

  int server = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un addr = {};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path + 1, RAW_SOCKET_NAME, strlen(RAW_SOCKET_NAME));
  socklen_t len = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + strlen(RAW_SOCKET_NAME));
  if (server < 0 || bind(server, (sockaddr *)&addr, len) != 0 || listen(server, 2) != 0) {
    printf("ERROR: socket @%s: %s (another ir-rawcolour running?)\n", RAW_SOCKET_NAME, strerror(errno));
    return 3;
  }

  void *hb = dlopen("libhidlbase.so", RTLD_NOW | RTLD_GLOBAL);
  void *w = dlopen("/system_ext/lib64/libvrsensors-hidlwrapper.so", RTLD_NOW | RTLD_GLOBAL);
  if (!hb || !w) { printf("ERROR: dlopen: %s\n", dlerror()); return 2; }
  // hwbinder thread pool so the HAL can call back into the wrapper's ISensorClient.
  ((int (*)(size_t, bool))must(hb, "_ZN7android8hardware22configureRpcThreadpoolEmb"))(4, false);
  {
    Ret8 ps = ((Ret8(*)())must(hb, "_ZN7android8hardware12ProcessState4selfEv"))();
    ((void (*)(void *))must(hb, "_ZN7android8hardware12ProcessState15startThreadPoolEv"))(ps.p);
  }
  // 1 = log HIDL transport errors instead of aborting.
  ((void (*)(int))must(w, "_ZN3OVR7Sensors23setTransportErrorActionENS0_20TransportErrorActionE"))(1);
  auto createProvider = (Ret8(*)())must(w, "_ZN3OVR7Sensors11HidlWrapper2v120createCameraProviderEv");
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
  if (!prov.p) { printf("ERROR: no camera provider\n"); return 3; }
  // getStreamInternal(camera system, client name, purpose)
  std::optional<std::string> purpose = std::string("cam2bridge");
  Ret8 cs = getStream(prov.p, std::string("color"), std::string("quest3-ir-raw"), purpose);
  if (!cs.p) { printf("ERROR: no cam2bridge stream\n"); return 4; }
  // The HAL registers the client in prepareStream (the frame-set FMQ hand-over
  // done by addTo); getConfiguration answers for registered clients only.
  void *istream = streamOf(cs.p);
  void **vt = *(void ***)istream;
  auto addTo = (void (*)(void *, void *))vt[2];
  auto setCallback = (void (*)(void *, std::function<void(GSpan)> *))vt[5];
  {
    std::function<void(GSpan)> cb = [](GSpan s) {
      // outer span -> inner span {n, FrameSet*}
      if (!s.n || !s.p) return;
      const GSpan *in = (const GSpan *)s.p;
      if (in->n && in->p) on_frame_set((const uint8_t *)in->p);
    };
    setCallback(istream, &cb);
  }
  Ret8 comp = createComp();
  Ret8 composite = createCS(comp.p, std::string("quest3-ir-raw"));
  addTo(istream, composite.p);

  RetBig cfg = getConfig(cs.p);
  auto getMeta = (RetBig(*)(void *))must(w, "_ZN3OVR7Sensors11HidlWrapper12CameraStream11getMetadataEv");
  RetBig meta = getMeta(cs.p);  // hands over the image buffers
  (void)meta;
  Entry entries[16];
  int n = parse_configuration(cfg, entries, 16);
  if (n <= 0) { printf("ERROR: no stream configuration\n"); return 5; }
  bool raw = false, yuv = false;
  for (int i = 0; i < n; i++) {
    printf("stream %d: camera %d type %d %dx%d stride %d format %d\n", i, entries[i].camera, entries[i].type,
           entries[i].width, entries[i].height, entries[i].stride, entries[i].format);
    if (entries[i].type == (int)STREAM_RAW) raw = true;
    if (entries[i].type == (int)STREAM_YUV) yuv = true;
    if (g_slot_camera[0] < 0) g_slot_camera[0] = entries[i].camera;
    else if (g_slot_camera[1] < 0 && entries[i].camera != g_slot_camera[0]) g_slot_camera[1] = entries[i].camera;
  }
  // Slot 0 is the lower camera id: the left colour camera (4).
  if (g_slot_camera[1] >= 0 && g_slot_camera[1] < g_slot_camera[0]) std::swap(g_slot_camera[0], g_slot_camera[1]);
  if (!raw || !yuv || g_slot_camera[1] < 0) {
    printf("ERROR: cam2bridge does not carry raw and YUV frames of two cameras; run ir1280.sh colour-raw first\n");
    return 6;
  }
  // All buffers are in once the count stops growing.
  for (int t = 0, last = -1; t < 40; t++) {
    pthread_mutex_lock(&g_handles_lock); int c = g_handle_count; pthread_mutex_unlock(&g_handles_lock);
    if (c > 0 && c == last) break;
    last = c;
    usleep(50000);
  }
  if (!make_views(entries, n)) return 7;

  pthread_t th;
  pthread_create(&th, nullptr, serve, (void *)(intptr_t)server);
  startS(cs.p);
  printf("RAW COLOUR READY: cameras %d (left) and %d, socket @%s\n", g_slot_camera[0], g_slot_camera[1], RAW_SOCKET_NAME);
  uint64_t started = now_ns(), last_report = started, last_sets = 0, quiet_since = started;
  int status = 0;
  while (!g_stop) {
    WaitArg wa{100000000, 0, 0};
    waitCS(composite.p, &wa);
    uint64_t t = now_ns(), sets = g_sets.load();
    if (sets != last_sets) { last_sets = sets; quiet_since = t; }
    if (g_reconfigured) { printf("the camera stack handed over new buffers; exiting for a restart\n"); status = 8; break; }
    if (t - quiet_since > 10000000000ull) { printf("no frame sets for 10 s; exiting for a restart\n"); status = 9; break; }
    if (t - last_report > 10000000000ull) {
      printf("frame sets %llu, sent %llu, dropped %llu, client %s\n", (unsigned long long)sets,
             (unsigned long long)g_sent.load(), (unsigned long long)g_dropped.load(), g_client.load() >= 0 ? "yes" : "no");
      last_report = t;
    }
    if (seconds > 0 && t - started > (uint64_t)(seconds * 1e9)) break;
  }
  stopS(cs.p);
  close_client();
  printf("stopped (frame sets %llu)\n", (unsigned long long)g_sets.load());
  fflush(stdout);
  _exit(status);  // skip the wrapper's destructors
}
