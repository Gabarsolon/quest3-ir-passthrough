/* Compiled in RAM by Frida CModule. Never modifies a camera-owned buffer. */
#include <gum/guminterceptor.h>

/* IR source size; the launcher prepends IR_W/IR_H (1280x1024 when the front
 * cameras run at full resolution, see tools/gammashim). */
#ifndef IR_W
#define IR_W 640
#define IR_H 512
#endif
typedef unsigned int U;
typedef unsigned long long Q;
enum { POSE_SHADOW, POSE_DIRECT, POSE_IMAGE };
/* IR frames kept per eye for the delay setting (8 frames = 320 ms at 25 fps). */
#define HIST 8
#define FRAME (IR_W * IR_H)
typedef struct { long sec, nsec; } Clock;
extern int clock_gettime(int, Clock *);
extern int open(const char *, int, ...);
extern long read(int, void *, unsigned long);
extern int close(int);
extern void *memcpy(void *, const void *, unsigned long);
extern int pthread_mutex_lock(void *), pthread_mutex_trylock(void *), pthread_mutex_unlock(void *);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);
extern long syscall(long, ...);
#define SYS_FUTEX 98L
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
/* Direct frames need acquire/release ordering against the sensor service's
 * writes, and TinyCC has no atomics. A mutex unlock (release) followed by the
 * next lock (acquire) orders every earlier memory access before every later one
 * on AArch64, so full_fence() does that on a lock of its own. */
extern unsigned char fence_lock[];
/* Guards the frame rings below between the ingest timer (Frida JS thread) and
 * the compositor's draw thread. The draw thread only ever uses trylock. */
extern unsigned char ingest_lock[];
extern void *pthread_self(void);
extern void *eglGetCurrentContext(void);
extern void *render_context;
extern void glGetIntegerv(U, int *);
extern void glGetBooleanv(U, unsigned char *);
extern unsigned char glIsEnabled(U);
extern void glEnable(U), glDisable(U);
extern int glGetUniformLocation(U, const char *);
extern void glGetUniformiv(U, int, int *);
extern void glActiveTexture(U), glBindTexture(U, U);
extern void glTexParameteri(U, U, int), glBindSampler(U, U);
extern void glBindFramebuffer(U, U);
extern void glFramebufferTexture2D(U, U, U, U, int);
extern U glCheckFramebufferStatus(U), glGetError(void);
extern void glBindBuffer(U, U), glPixelStorei(U, int);
extern void glTexSubImage2D(U, int, int, int, int, int, U, U, const void *);
extern void glViewport(int, int, int, int), glColorMask(unsigned char, unsigned char, unsigned char, unsigned char);
extern void glUseProgram(U), glUniform1i(int, int), glUniform2f(int, float, float);
extern void glUniform4f(int, float, float, float, float);
extern void glUniform4fv(int, int, const float *);
/* GPU timestamps (EXT_disjoint_timer_query), only called when timer_ready. */
extern void glQueryCounterEXT(U, U), glGetQueryObjectuiv(U, U, U *), glGetQueryObjectui64vEXT(U, U, Q *);
extern void glDrawArrays(U, int, int);
extern void glGetIntegeri_v(U, U, int *), glGetInteger64i_v(U, U, long long *);
extern void glGetBufferPointerv(U, U, void **), glGenBuffers(int, U *), glDeleteBuffers(int, const U *);
extern void glGetBufferParameteriv(U, U, int *);
extern unsigned char glIsBuffer(U);
extern void glBufferData(U, long, const void *, U), glBufferSubData(U, long, long, const void *);
extern void glBufferStorageEXT(U, long, const void *, U);
extern void *glMapBufferRange(U, long, long, U);
extern void *glFenceSync(U, U);
extern U glClientWaitSync(void *, U, Q);
extern void glDeleteSync(void *);
extern void glBindBufferRange(U, U, U, long, long);
extern void glGetUniformIndices(U, int, const char **, U *), glGetActiveUniformsiv(U, int, const U *, U, int *);
extern void glGetActiveUniformBlockiv(U, U, U, int *);
extern void initialize_resources(void), release_resources(void);
typedef struct { unsigned char bytes[168]; } Pose;
extern Pose historical_pose(void *, long *);
typedef struct {
  U buffer;
  long offset;
  unsigned char *pointer;
  float original[14], written[14];
} PoseRecord;
extern PoseRecord pose_records[];

typedef struct {
  const char *path, *sequence_path, *stamp_path;
  unsigned char *pixels; /* one-frame CPU staging, ingest thread only */
  U upload_texture, yuv_texture, map_texture, valid, uploads;
  Q sequence;
  int has_sequence;
  U last_hash, changed_samples;
  /* Frame ring in a persistently mapped pixel unpack buffer. The ingest timer
   * reads irfeed's file and fills a slot; the draw thread picks a slot and the
   * GPU copies it into the texture, so the draw thread neither reads files nor
   * copies pixels. Slot metadata is only touched under ingest_lock. */
  U pbo, writing;
  unsigned char *pbo_map;
  Q ingested_sequence, history_times[HIST], history_sequences[HIST];
  U has_ingested, history_count;
  Q history_capture_ns[HIST], history_used[HIST];
  U history_hash[HIST];
  float history_low[HIST], history_scale[HIST];
  /* Per slot: brightness-match table (raw level -> matched level, 0..1) and
   * the frame's noise sigma (same units), for the pre-pass. */
  float history_lut[HIST][256], history_noise[HIST];
  /* Ingest thread: noise averaged over frames, so the filter strength does
   * not change from one exposure to the next. */
  float noise_average;
  U noise_valid;
  /* Ingest thread: running reference distribution that every frame is matched
   * to (removes the exposure alternation between frames), as a CDF. */
  float reference_cdf[256];
  U reference_valid;
  /* Camera pose at each slot's exposure, looked up at ingest (0 = none). */
  float history_pose[HIST][7];
  U history_pose_valid[HIST];
  /* Ingest thread: previous frame's pose and the rotation between the last two
   * frames (radians, -1 = unknown), to tell when the head is still. */
  float previous_pose[4];
  U previous_pose_valid;
  float frame_motion;
  /* Draw thread: fixed rotation between our color-camera pose and the
   * runtime's (calibration differences), learnt while the head is still. */
  float offset[4];
  U offset_samples;
  float camera_pose[7];
  U pose_valid;
  U upload_filter;
  U antialias_texture;
  /* Output images [0] plain, [1] twice as large for a colour look (chroma is half size);
   * yuv_texture is the one drawn last, which the compositor samples. */
  U outputs[2], antialiased[2];
  /* Pre-pass (draw thread): the matched/denoised frame the warp samples, the
   * 256 x 1 table texture, and GPU timestamp pairs around the pass. */
  U display_texture, display_ready, display_filter, lut_texture;
  float lut[256], noise;
  U queries[8], query_head, query_pending;
  float range_low, range_scale, native_pose[8];
  U native_valid, remap_dirty;
  Q remaps, native_changes, image_frames, last_draw_ms;
  U frame_seen;
  int frame_y, frame_viewport[4];
  /* Exposure grid lock (snap_capture): a grid point near the first frame, the
   * running mean |residual| in ns, and the residual sum for the status file. */
  Q grid_phase, grid_error, grid_frames;
  U grid_init;
  /* Direct frames (1280x1024): the sensor service's own
   * full-size copies, mapped read-only, and their entries in its index
   * (u64 inode, seq, done_ns, score; tools/gammashim). Replaces irfeed and its
   * files: the ingest thread copies straight from these into the frame ring. */
  const unsigned char *direct_frames[13];
  const Q *direct_entries[13];
  Q direct_last[13];
  U direct_count, direct_good, direct_drops;
  Q direct_torn;
} Source;

/* What a draw's on_enter leaves for its on_leave. Kept in our own memory, not in
 * GUM_IC_GET_INVOCATION_DATA: Frida has room for two listeners per function
 * (GUM_MAX_LISTENERS_PER_FUNCTION) and does not check it. With both compositor
 * contexts rendering, glDrawElements has three (the context observer is the first), and
 * the third one's data overwrote Frida's own fields after it: on_leave was skipped, our
 * image stayed bound and was taken for a new camera frame. Also, a listener attached
 * during a draw gets that draw's on_leave without an on_enter: owner_call is 0 then.
 * A context is current on one thread only, so its draws never overlap. */
typedef struct {
  int active, texture, unit, replaced, ubo_replaced, ubo, generic_ubo, fence_block, owner_call;
  long long ubo_start, ubo_size;
  void *thread;
} Invocation;

typedef struct {
  volatile U enabled, ready, cleaned, errors;
  U normalize, swap_eyes, program, framebuffer, width, height, delay_ms;
  int image_location, range_location, map_location;
  Q heartbeat, last_refresh, last_substitution, draws, refreshes;
  Source sources[2];
  U cache_count;
  struct { U program; int location, pose_checked; } cache[64];
  void *tracker;
  float camera_from_device[2][7];
  U pose_age_ms, pose_buffer, pose_stride, pose_next;
  U pose_method, pose_record_count;
  /* 0: show the newest IR frame. 1: per native color frame, the IR frame whose
   * capture orientation is closest to it, i.e. taken nearest in time. */
  U frame_select;
  /* Output gain on top of the per-frame range (live setting). */
  float brightness;
  /* Colour look (irLook in the shaders): three colours a ramp passes through
   * for black, mid-grey and white (rgb), mode in look[3] (0 grey, 1 ramp, 2 heat). */
  float look[12];
  int look_location, antialias_look_location;
  /* Pre-pass: brightness match between frames (0/1) and denoise level (0..3). */
  U match, denoise;
  U fine_width, fine_height, fine_looks;  /* the larger output, only drawn with a colour look on */
  U prepass_program, prepass_framebuffer, timer_ready;
  int prepass_raw_location, prepass_lut_location, prepass_params_location;
  Q prepass_gpu_total, prepass_gpu_count, prepass_gpu_max;
  /* Rotation the image correction applied last, per eye, in micro-radians. */
  Q delta_urad[2];
  unsigned char *pose_mapping;
  void *pose_fences[32];
  struct { U buffer; unsigned char *pointer; } original_mappings[64];
  U original_mapping_count;
  Q pose_draws, pose_samples, pose_failures;
  unsigned char pose_scratch[4096];
  U filter_mode;
  int filter_location;
  U antialias_program;
  int antialias_image_location;
  int warp_top_location, warp_bottom_location, warp_eye_location;
  volatile U invalidate_cache;
  U owner_calls;
  U clip_count;
  /* Draw-thread cost of the refresh pass and ingest cost, for the status file. */
  Q refresh_ns_total, refresh_ns_max, refresh_count;
  Q ingest_ns_total, ingest_frames, upload_skips;
  /* Diagnostic head-pose track, sampled by the ingest timer while recording:
   * records of {Q requested_ns, Q sample_ns, float rotation[4], float position[3], float pad}. */
  unsigned char *track;
  U track_capacity, track_count;
  Q track_until;
  /* Same recording, draw thread: each native camera-row change as
   * {Q now_ns, float top_rotation[4], float pad[2], 64 bytes of uniform binding 2}. */
  unsigned char *native_track;
  U native_capacity, native_count;
  /* Ingest thread (replaces the script's 2 ms timer). With direct frames from
   * a version 2 index it sleeps on the index's wake word, which the sensor
   * service bumps after every finished frame; else it checks every 2 ms. */
  const U *direct_wake;
  unsigned long ingest_thread;
  volatile U ingest_stop, ingest_running;
  Q ingest_wakes;
  /* identity_lut(): module data stays read-only, so the table lives here. */
  float identity[256];
  U identity_ready;
  Invocation call;     /* the draw in progress */
} Control;

extern Control control;

static Q now_ms(void) {
  Clock t;
  clock_gettime(1, &t);
  return ((Q)t.sec * 1000) + ((Q)t.nsec / 1000000);
}

static Q now_ns(void) {
  Clock t;
  clock_gettime(1, &t);
  return ((Q)t.sec * 1000000000ULL) + (Q)t.nsec;
}

void configure(const char *left, const char *right, const char *left_seq,
    const char *right_seq, void *left_pixels, void *right_pixels,
    int normalize, int swap_eyes) {
  control.sources[0].path = left;
  control.sources[1].path = right;
  control.sources[0].sequence_path = left_seq;
  control.sources[1].sequence_path = right_seq;
  control.sources[0].pixels = left_pixels;
  control.sources[1].pixels = right_pixels;
  control.normalize = normalize;
  control.swap_eyes = swap_eyes;
  control.heartbeat = now_ms();
  control.enabled = 1;
}

void set_resources(U program, U framebuffer, U left_upload, U right_upload,
    U left_yuv, U right_yuv, int image_location, int range_location, U width, U height) {
  control.program = program;
  control.framebuffer = framebuffer;
  control.sources[0].upload_texture = left_upload;
  control.sources[1].upload_texture = right_upload;
  control.sources[0].yuv_texture = control.sources[0].outputs[0] = left_yuv;
  control.sources[1].yuv_texture = control.sources[1].outputs[0] = right_yuv;
  control.image_location = image_location;
  control.range_location = range_location;
  control.width = width;
  control.height = height;
  control.ready = 1;
}

void set_fine(U left_yuv, U right_yuv, U left_antialias, U right_antialias, U width, U height) {
  control.sources[0].outputs[1] = left_yuv;
  control.sources[1].outputs[1] = right_yuv;
  control.sources[0].antialiased[1] = left_antialias;
  control.sources[1].antialiased[1] = right_antialias;
  control.fine_width = width;
  control.fine_height = height;
}
void set_fine_looks(U on) {
  control.fine_looks = on;
  control.sources[0].remap_dirty = 1; control.sources[1].remap_dirty = 1;
}
void heartbeat(void) { control.heartbeat = now_ms(); }
void set_delay(U value) { if (value <= 200) control.delay_ms = value; }
void set_filter(U value) { if (value <= 2) control.filter_mode = value; }
void set_clip_count(U value) { if (value <= 8) control.clip_count = value; }
void set_filter_location(int location) { control.filter_location = location; }
void set_warp_locations(int top, int bottom, int eye) {
  control.warp_top_location = top;
  control.warp_bottom_location = bottom;
  control.warp_eye_location = eye;
}
void set_antialias(U program, U left, U right, int image_location) {
  control.antialias_program = program;
  control.antialias_image_location = image_location;
  control.sources[0].antialiased[0] = left;
  control.sources[1].antialiased[0] = right;
}
void configure_pose(void *tracker, const float *cameras, U age,
    const char *left_stamp, const char *right_stamp) {
  int i, j;
  control.tracker = tracker;
  control.pose_age_ms = age;
  control.sources[0].stamp_path = left_stamp;
  control.sources[1].stamp_path = right_stamp;
  for (i = 0; i < 2; i++) for (j = 0; j < 7; j++)
    control.camera_from_device[i][j] = cameras[i * 7 + j];
}
void set_pose_age(U value) { if (value <= 100) control.pose_age_ms = value; }
void set_pose_method(U method) { control.pose_method = method; }
void set_frame_select(U mode) { control.frame_select = mode; }
void set_brightness(double value) {
  if (!(value >= 0 && value <= 4)) return;
  control.brightness = (float)value;
  control.sources[0].remap_dirty = 1; control.sources[1].remap_dirty = 1;
}
static void reset_prepass(void) {
  int i;
  for (i = 0; i < 2; i++) {
    control.sources[i].display_ready = 0;
    control.sources[i].remap_dirty = 1;
  }
}
void set_look(const float *values) {
  int i;
  for (i = 0; i < 12; i++) if (!(values[i] >= 0 && values[i] <= 2)) return;
  for (i = 0; i < 12; i++) control.look[i] = values[i];
  control.sources[0].remap_dirty = 1; control.sources[1].remap_dirty = 1;
}
void set_look_locations(int warp, int antialias) {
  control.look_location = warp; control.antialias_look_location = antialias;
}
void set_match(U value) { control.match = value ? 1 : 0; reset_prepass(); }
void set_denoise(U value) { if (value <= 3) { control.denoise = value; reset_prepass(); } }
void set_prepass(U program, U framebuffer, U left_display, U right_display,
    U left_lut, U right_lut, int raw, int lut, int params) {
  control.sources[0].display_texture = left_display;
  control.sources[1].display_texture = right_display;
  control.sources[0].lut_texture = left_lut;
  control.sources[1].lut_texture = right_lut;
  control.prepass_raw_location = raw; control.prepass_lut_location = lut;
  control.prepass_params_location = params;
  control.prepass_framebuffer = framebuffer;
  control.prepass_program = program;
  reset_prepass();
}
U control_size(void) { return (U)sizeof(Control); }
void set_timer_queries(const U *left, const U *right) {
  int i;
  for (i = 0; i < 8; i++) { control.sources[0].queries[i] = left[i]; control.sources[1].queries[i] = right[i]; }
  control.timer_ready = 1;
}
void set_maps(U left, U right, int location) {
  control.sources[0].map_texture = left;
  control.sources[1].map_texture = right;
  control.map_location = location;
}
void stop(void) { control.enabled = 0; }
void fail(void) { control.errors++; control.enabled = 0; }
void invalidate_program_cache(void) { control.invalidate_cache = 1; }

void stats(Q *out) {
  out[0] = control.enabled; out[1] = control.ready;
  out[2] = control.cleaned; out[3] = control.errors;
  out[4] = control.draws; out[5] = control.refreshes;
  out[6] = control.last_substitution;
  out[7] = control.sources[0].uploads; out[8] = control.sources[1].uploads;
  out[9] = control.sources[0].sequence; out[10] = control.sources[1].sequence;
  out[11] = control.sources[0].valid; out[12] = control.sources[1].valid;
  out[13] = control.sources[0].changed_samples;
  out[14] = control.sources[1].changed_samples;
  out[15] = control.pose_draws; out[16] = control.pose_samples;
  out[17] = control.pose_failures; out[18] = control.pose_age_ms;
  out[19] = control.filter_mode;
  out[20] = control.sources[0].remaps; out[21] = control.sources[1].remaps;
  out[22] = control.sources[0].native_changes;
  out[23] = control.sources[1].native_changes;
  out[24] = control.sources[0].image_frames;
  out[25] = control.sources[1].image_frames;
  out[26] = control.owner_calls;
  out[27] = control.refresh_count;
  out[28] = control.refresh_count ? control.refresh_ns_total / control.refresh_count : 0;
  out[29] = control.refresh_ns_max;
  out[30] = control.ingest_frames;
  out[31] = control.ingest_frames ? control.ingest_ns_total / control.ingest_frames : 0;
  out[32] = control.upload_skips;
  out[33] = control.sources[0].grid_error; out[34] = control.sources[1].grid_error;
  out[35] = control.delta_urad[0]; out[36] = control.delta_urad[1];
  out[37] = control.denoise; out[38] = control.match && control.prepass_program;
  out[39] = (Q)(control.sources[0].noise * 1e6f);
  out[40] = control.prepass_gpu_count ? control.prepass_gpu_total / control.prepass_gpu_count : 0;
  out[41] = control.prepass_gpu_max;
  out[42] = control.sources[0].direct_count && control.sources[1].direct_count;
  out[43] = control.sources[0].direct_torn + control.sources[1].direct_torn;
  out[44] = control.ingest_running ? (control.direct_wake ? 2 : 1) : 0;
  out[45] = control.ingest_wakes;
  /* Averages and the maximum cover the time since the previous stats call. */
  control.refresh_count = 0; control.refresh_ns_total = 0; control.refresh_ns_max = 0;
  control.ingest_frames = 0; control.ingest_ns_total = 0;
}

static int integer(U key) { int value; glGetIntegerv(key, &value); return value; }

static int read_all(const char *path, void *buffer, int length) {
  int fd = open(path, 0);
  int total = 0;
  if (fd < 0) return 0;
  while (total < length) {
    long n = read(fd, (char *)buffer + total, length - total);
    if (n <= 0) break;
    total += n;
  }
  close(fd);
  return total == length;
}

static void multiply_quaternion(const float *a, const float *b, float *q) {
  q[0] = a[3]*b[0]+a[0]*b[3]+a[1]*b[2]-a[2]*b[1];
  q[1] = a[3]*b[1]-a[0]*b[2]+a[1]*b[3]+a[2]*b[0];
  q[2] = a[3]*b[2]+a[0]*b[1]-a[1]*b[0]+a[2]*b[3];
  q[3] = a[3]*b[3]-a[0]*b[0]-a[1]*b[1]-a[2]*b[2];
}

/* Camera pose (rotation xyzw, position) at observed_ns - pose age. */
static int compute_pose(int eye, Q observed_ns, float *q) {
  long timestamp = observed_ns - (Q)control.pose_age_ms * 1000000;
  Pose pose = historical_pose(control.tracker, &timestamp);
  float *head = (float *)(pose.bytes + 16), *position = (float *)(pose.bytes + 32);
  if (!pose.bytes[0] || !pose.bytes[160]) { control.pose_failures++; return 0; }
  float norm = head[0]*head[0]+head[1]*head[1]+head[2]*head[2]+head[3]*head[3];
  if (!(norm > 0.99f && norm < 1.01f)) { control.pose_failures++; return 0; }
  float inverse[4] = {-head[0], -head[1], -head[2], head[3]};
  const float *extrinsic = control.camera_from_device[eye];
  multiply_quaternion(extrinsic, inverse, q);
  float vx=position[0], vy=position[1], vz=position[2];
  float tx=2*(q[1]*vz-q[2]*vy), ty=2*(q[2]*vx-q[0]*vz), tz=2*(q[0]*vy-q[1]*vx);
  q[4] = extrinsic[4]-(vx+q[3]*tx+q[1]*tz-q[2]*ty);
  q[5] = extrinsic[5]-(vy+q[3]*ty+q[2]*tx-q[0]*tz);
  q[6] = extrinsic[6]-(vz+q[3]*tz+q[0]*ty-q[1]*tx);
  control.pose_samples++;
  return 1;
}

static int capture_pose(Source *source, Q observed_ns) {
  if (!compute_pose((int)(source - control.sources), observed_ns, source->camera_pose)) {
    source->pose_valid = 0; return 0;
  }
  source->pose_valid = 1;
  return 1;
}

/* Ingest timer (Frida JS thread, never the compositor's draw thread): take a
 * new irfeed frame into a free ring slot. Reading the file, the change hash and
 * the brightness range all happen here. */
/* Small-angle rotation (radians) between two unit quaternions. */
static double quaternion_angle(const float *a, const float *b) {
  double dot = (double)a[0]*b[0] + (double)a[1]*b[1] + (double)a[2]*b[2] + (double)a[3]*b[3];
  if (dot < 0) dot = -dot;
  double x = 8.0 * (1.0 - dot), r = x > 1e-12 ? x : 1e-12;
  int i;
  if (x <= 1e-12) return 0;
  for (i = 0; i < 24; i++) r = 0.5 * (r + x / r);  /* sqrt by Newton */
  return r;
}

/* The MCU triggers front camera exposures on a 1/150 s grid (gaps of 20 and
 * 13.3 ms in the IR tracking modes, 20 and 40 ms in others). Completion times
 * carry about +-1 ms of processing jitter, which turns into image shake once
 * the pose warp uses them. Lock onto the grid and use the grid point instead.
 * The grid period is 20000000/3 ns, kept exact by working in thirds of a ns. */
static long long grid_residual(Q done, Q phase) {
  long long x = ((long long)(done - phase) * 3) % 20000000LL;
  if (x < 0) x += 20000000LL;
  if (x >= 10000000LL) x -= 20000000LL;
  return x / 3;
}

static Q snap_capture(Source *s, Q done) {
  if (!done) return done;
  if (!s->grid_init) { s->grid_phase = done; s->grid_error = 1666667; s->grid_init = 1; }
  long long r = grid_residual(done, s->grid_phase);
  s->grid_phase += r / 16;
  s->grid_error += ((r < 0 ? -r : r) - (long long)s->grid_error) / 16;
  s->grid_frames++;
  /* Mean |residual| is G/4 = 1.67 ms for times unrelated to the grid and about
   * 0.55 ms when locked. Stay with the measured time until clearly locked. */
  if (s->grid_frames < 32 || s->grid_error > 1000000) return done;
  return done - grid_residual(done, s->grid_phase);
}

/* Median of about 4096 sampled pixels (as irfeed): in the dark the headset adds
 * very short controller-tracking exposures that a bright light does not lift. */
static U frame_median(const unsigned char *m) {
  U histogram[256], count = 0, sum = 0;
  int i, step = FRAME / 4096;
  for (i = 0; i < 256; i++) histogram[i] = 0;
  for (i = 0; i < FRAME; i += step) { histogram[m[i]]++; count++; }
  for (i = 0; i < 256; i++) { sum += histogram[i]; if (sum * 2 > count) return (U)i; }
  return 255;
}

static void full_fence(void) {
  pthread_mutex_lock(fence_lock); pthread_mutex_unlock(fence_lock);
  pthread_mutex_lock(fence_lock); pthread_mutex_unlock(fence_lock);
}
static Q load_relaxed(const Q *p) { return *(const volatile Q *)p; }

static int ingest_source(Source *s) {
  Q sequence, stamp[2] = {0, 0}, now;
  int i, slot = -1;
  const unsigned char *pixels;
  const Q *entry = 0;
  Q started = now_ns();
  if (s->direct_count) {
    /* The newest finished copy. seq is 0 while the service writes it. */
    Q best = 0;
    int pick = -1;
    if (!s->pbo_map) return 0; /* rechecked under the lock */
    for (i = 0; i < (int)s->direct_count; i++) {
      Q q = load_relaxed(&s->direct_entries[i][1]);
      if (!q || q == s->direct_last[i]) continue;
      s->direct_last[i] = q;
      if (q > best) { best = q; pick = i; }
    }
    if (pick < 0) return 0;
    full_fence(); /* the seq before any of its pixels */
    entry = s->direct_entries[pick];
    pixels = s->direct_frames[pick];
    /* Hold the last good frame over a controller exposure (a frame under a
     * third of the running median), but accept darkness lasting ~1.6 s. */
    U median = frame_median(pixels);
    if (s->direct_good >= 12 && median * 3 < s->direct_good && s->direct_drops < 40) { s->direct_drops++; return 0; }
    s->direct_drops = 0;
    s->direct_good = s->direct_good ? (s->direct_good * 7 + median) / 8 : median;
    sequence = best;
    stamp[0] = best;
    stamp[1] = load_relaxed(&entry[2]); /* the service's completion time, CLOCK_MONOTONIC */
  } else {
    if (!s->path || !s->pixels || !s->pbo_map) return 0; /* rechecked under the lock */
    if (!read_all(s->sequence_path, &sequence, 8)) return 0;
    if (s->has_ingested && sequence == s->ingested_sequence) return 0;
    started = now_ns();
    if (control.tracker && (!read_all(s->stamp_path, stamp, 16) || stamp[0] != sequence)) return 0;
    if (!read_all(s->path, s->pixels, FRAME)) return 0;
    pixels = s->pixels;
  }
  U hash = 2166136261U;
  int sample;
  for (sample = 0; sample < FRAME; sample += 16 * (IR_W / 640) * (IR_H / 512))
    hash = (hash ^ pixels[sample]) * 16777619U;
  float low = 0.0f, scale = 1.0f, noise;
  float lut[256];
  {
    /* 128 x 160 samples: the range (5 % and 90 % levels), the noise from
     * neighbour differences, and the brightness-match table. */
    U histogram[256], differences[64], pairs = 0;
    int x, y, sum = 0, lo = -1, hi = 255;
    for (x = 0; x < 256; x++) histogram[x] = 0;
    for (x = 0; x < 64; x++) differences[x] = 0;
    for (y = 0; y < IR_H; y += IR_H / 128)
      for (x = 0; x < IR_W; x += IR_W / 160) {
        int v = pixels[y * IR_W + x], w = pixels[y * IR_W + x + 1], d = v > w ? v - w : w - v;
        histogram[v]++;
        /* Clipped pixels have no noise; leave them out. */
        if (v < 3 || w < 3 || v > 250 || w > 250) continue;
        differences[d < 63 ? d : 63]++;
        pairs++;
      }
    noise = -1;
    if (pairs >= 64) {
      for (x = 0, sum = 0; x < 64; x++) { sum += differences[x]; if ((U)sum * 2 > pairs) break; }
      /* Median |difference| of two pixels -> one pixel's sigma: 1.4826 / sqrt(2). */
      noise = (float)x * 1.0484f / 255.0f;
    }
    if (noise >= 0) {
      if (!s->noise_valid) s->noise_average = noise;
      else s->noise_average += 0.1f * (noise - s->noise_average);
      s->noise_valid = 1;
    }
    noise = s->noise_valid ? s->noise_average : 0.02f;
    float cdf[256];
    for (x = 0, sum = 0; x < 256; x++) {
      cdf[x] = ((float)sum + 0.5f * (float)histogram[x]) / 20480.0f;
      sum += histogram[x];
    }
    if (control.match) {
      float *reference = s->reference_cdf;
      if (!s->reference_valid) { for (x = 0; x < 256; x++) reference[x] = cdf[x]; s->reference_valid = 1; }
      else for (x = 0; x < 256; x++) reference[x] += 0.25f * (cdf[x] - reference[x]);
      /* Each level goes to the reference level with the same CDF value. */
      int j = 0;
      for (x = 0; x < 256; x++) {
        float t = cdf[x], level;
        while (j < 254 && reference[j + 1] < t) j++;
        if (t <= reference[0]) level = 0.0f;
        else if (t >= reference[255]) level = 255.0f;
        else {
          float span = reference[j + 1] - reference[j];
          float f = span > 1e-9f ? (t - reference[j]) / span : 0.0f;
          level = (float)j + (f < 0 ? 0 : f > 1 ? 1 : f);
        }
        lut[x] = level / 255.0f;
      }
      /* Range from the reference, so it no longer jumps between frames. */
      float flo = -1, fhi = 255;
      for (x = 0; x < 256; x++) {
        if (flo < 0 && reference[x] >= 0.05f) flo = (float)x;
        if (reference[x] >= 0.9f) { fhi = (float)x; break; }
      }
      if (flo < 0) flo = 0;
      low = flo / 255.0f;
      scale = 255.0f / (fhi - flo < 12 ? 12 : fhi - flo);
    } else {
      for (x = 0; x < 256; x++) lut[x] = (float)x / 255.0f;
      s->reference_valid = 0;
      for (x = 0, sum = 0; x < 256; x++) {
        sum += histogram[x];
        if (lo < 0 && sum >= 1024) lo = x;
        if (sum >= 18432) { hi = x; break; }
      }
      low = (float)lo / 255.0f;
      scale = 255.0f / (float)(hi - lo < 12 ? 12 : hi - lo);
    }
    if (!control.normalize && !control.match) { low = 0.0f; scale = 1.0f; }
  }
  Q capture = snap_capture(s, stamp[1]);
  float slot_pose[7];
  U slot_pose_valid = control.tracker && capture
      ? (U)compute_pose((int)(s - control.sources), capture, slot_pose) : 0;
  if (slot_pose_valid) {
    s->frame_motion = s->previous_pose_valid ? (float)quaternion_angle(slot_pose, s->previous_pose) : -1.0f;
    for (i = 0; i < 4; i++) s->previous_pose[i] = slot_pose[i];
    s->previous_pose_valid = 1;
  } else s->frame_motion = -1.0f;
  now = now_ms();
  pthread_mutex_lock(ingest_lock);
  unsigned char *map = s->pbo_map;
  if (map) {
    /* An empty slot, else the oldest one the GPU has not been asked to read in
     * the last 100 ms (a slot upload completes within a frame). */
    for (i = 0; i < HIST; i++) {
      if (now - s->history_used[i] < 100) continue;
      if (!s->history_times[i]) { slot = i; break; }
      if (slot < 0 || s->history_times[i] < s->history_times[slot]) slot = i;
    }
  }
  if (slot >= 0) {
    /* Reserve the slot, copy without holding the lock, then publish. quiesce()
     * waits for `writing` to clear before the mapping may go away. */
    s->history_times[slot] = 0;
    s->writing = 1;
    pthread_mutex_unlock(ingest_lock);
    memcpy(map + (long)slot * FRAME, pixels, FRAME);
    /* The same seq after the copy: the service did not start rewriting it. */
    int torn = 0;
    if (entry) { full_fence(); torn = load_relaxed(&entry[1]) != sequence; }
    pthread_mutex_lock(ingest_lock);
    s->writing = 0;
    if (s->pbo_map != map) slot = -1;
    else if (torn) { s->direct_torn++; slot = -1; }
  }
  {
    if (slot >= 0) {
      s->history_times[slot] = now;
      s->history_capture_ns[slot] = capture;
      s->history_pose_valid[slot] = slot_pose_valid;
      for (i = 0; i < 7; i++) s->history_pose[slot][i] = slot_pose_valid ? slot_pose[i] : 0;
      s->history_sequences[slot] = sequence;
      s->history_hash[slot] = hash;
      s->history_low[slot] = low;
      s->history_scale[slot] = scale;
      s->history_noise[slot] = noise;
      memcpy(s->history_lut[slot], lut, sizeof(lut));
      if (s->history_count < HIST) s->history_count++;
      s->ingested_sequence = sequence;
      s->has_ingested = 1;
      control.ingest_frames++;
      control.ingest_ns_total += now_ns() - started;
    }
  }
  pthread_mutex_unlock(ingest_lock);
  return slot >= 0;
}

void track_start(unsigned char *buffer, U capacity, U ms, unsigned char *native, U native_capacity) {
  control.track_count = 0;
  control.track_capacity = capacity;
  control.native_count = 0;
  control.native_capacity = native_capacity;
  control.track_until = now_ns() + (Q)ms * 1000000;
  control.native_track = native;
  control.track = buffer;
}

U track_count(void) { return control.track_count; }
U native_track_count(void) { return control.native_count; }

/* Draw thread, read only: the camera rows that changed plus the start of the
 * uniform block at binding 2 (it holds the runtime's pose time). */
static void record_native(const float *rows) {
  if (!control.native_track || control.native_count >= control.native_capacity) return;
  Q now = now_ns();
  if (now > control.track_until) { control.native_track = 0; return; }
  unsigned char *record = control.native_track + (long)control.native_count * 96;
  *(Q *)record = now;
  memcpy(record + 8, rows, 16);
  int buffer = 0, old = integer(0x8a28), capacity = 0, flags = 0, i;
  long long start = 0, size = 0;
  unsigned char *pointer = 0;
  glGetIntegeri_v(0x8a28, 2, &buffer);
  glGetInteger64i_v(0x8a29, 2, &start);
  glGetInteger64i_v(0x8a2a, 2, &size);
  for (i = 0; i < 64; i++) record[32 + i] = 0;
  if (buffer && size >= 64) {
    glBindBuffer(0x8a11, buffer);
    glGetBufferPointerv(0x8a11, 0x88bd, (void **)&pointer);
    glGetBufferParameteriv(0x8a11, 0x8764, &capacity);
    glGetBufferParameteriv(0x8a11, 0x911f, &flags);
    glBindBuffer(0x8a11, old);
    if (pointer && (flags & 0x40) && start >= 0 && start + 64 <= capacity) memcpy(record + 32, pointer + start, 64);
  }
  control.native_count++;
}

static void track_sample(void) {
  Q now = now_ns();
  if (now > control.track_until || control.track_count >= control.track_capacity) { control.track = 0; return; }
  long timestamp = (long)(now - 20000000);
  Q requested = (Q)timestamp;
  Pose pose = historical_pose(control.tracker, &timestamp);
  if (!pose.bytes[0] || !pose.bytes[160]) return;
  unsigned char *record = control.track + (long)control.track_count * 48;
  *(Q *)record = requested;
  *(Q *)(record + 8) = (Q)timestamp;
  memcpy(record + 16, pose.bytes + 16, 16);
  memcpy(record + 32, pose.bytes + 32, 12);
  control.track_count++;
}

void ingest(void) {
  if (control.track && control.tracker) track_sample();
  if (!control.enabled || !control.ready || control.cleaned) return;
  ingest_source(&control.sources[0]);
  ingest_source(&control.sources[1]);
}

/* Direct frames for one eye: count mapped copies and their index entries. */
int set_direct(U eye, const unsigned char **frames, const Q **entries, U count, const U *wake) {
  Source *s;
  U i;
  if (eye > 1 || !count || count > 13) return 0;
  s = &control.sources[eye];
  for (i = 0; i < count; i++) {
    s->direct_frames[i] = frames[i];
    s->direct_entries[i] = entries[i];
    s->direct_last[i] = load_relaxed(&entries[i][1]); /* only frames finished from now on */
  }
  s->direct_count = count;
  if (wake) control.direct_wake = wake;
  return 1;
}

static void *ingest_main(void *unused) {
  U seen = control.direct_wake ? *(const volatile U *)control.direct_wake : 0;
  /* Created from the compositor's draw thread, this thread inherits its name
   * and its single-core affinity, shared with the real-time TimeWarp thread.
   * Allow every core the compositor may use and give it its own name. */
  unsigned long cores[2] = {~0UL, ~0UL};
  syscall(122L /* sched_setaffinity */, 0L, (long)sizeof(cores), (long)cores, 0L, 0L, 0L);
  syscall(167L /* prctl */, 15L /* PR_SET_NAME */, (long)"questir-ingest", 0L, 0L, 0L, 0L);
  while (!control.ingest_stop) {
    /* Sleep until the service finishes a frame (20 ms at most), else 2 ms.
     * Pose-track recording samples every ~2 ms, so it always uses 2 ms. */
    long timeout[2] = {0, 2000000};
    if (control.direct_wake) {
      if (!control.track) timeout[1] = 20000000;
      if (*(const volatile U *)control.direct_wake == seen)
        syscall(SYS_FUTEX, (long)control.direct_wake, (long)FUTEX_WAIT, (long)seen, (long)timeout, 0L, 0L);
      seen = *(const volatile U *)control.direct_wake;
    } else {
      syscall(SYS_FUTEX, (long)&control.ingest_stop, (long)FUTEX_WAIT, 0L, (long)timeout, 0L, 0L);
    }
    if (control.ingest_stop) break;
    control.ingest_wakes++;
    ingest();
  }
  return 0;
}

int start_ingest(void) {
  if (control.ingest_running) return 1;
  control.ingest_stop = 0;
  if (pthread_create(&control.ingest_thread, 0, ingest_main, 0) != 0) return 0;
  control.ingest_running = 1;
  return 1;
}

/* Wakes and joins the thread: returns within microseconds, so it is safe on
 * the compositor's draw thread (eglDestroyContext) and before unload. The draw
 * thread and the script's thread may both call it: whoever comes second waits,
 * so for every caller the thread is gone afterwards. ingest_running: 2 = being joined. */
void stop_ingest(void) {
  U mine;
  pthread_mutex_lock(ingest_lock);
  mine = control.ingest_running == 1;
  if (mine) control.ingest_running = 2;
  pthread_mutex_unlock(ingest_lock);
  if (!mine) {
    long pause[2] = {0, 100000};
    while (control.ingest_running == 2)
      syscall(SYS_FUTEX, (long)&control.ingest_running, (long)FUTEX_WAIT, 2L, (long)pause, 0L, 0L);
    return;
  }
  control.ingest_stop = 1;
  syscall(SYS_FUTEX, (long)&control.ingest_stop, (long)FUTEX_WAKE, 0x7fffffffL, 0L, 0L, 0L);
  if (control.direct_wake) syscall(SYS_FUTEX, (long)control.direct_wake, (long)FUTEX_WAKE, 0x7fffffffL, 0L, 0L, 0L);
  pthread_join(control.ingest_thread, 0);
  control.ingest_running = 0;
}

/* Before a context goes away: no further writes into its mapped rings. */
void quiesce(void) {
  pthread_mutex_lock(ingest_lock);
  control.sources[0].pbo_map = 0;
  control.sources[1].pbo_map = 0;
  /* A copy in progress (about a millisecond) finishes before we return. */
  while (control.sources[0].writing || control.sources[1].writing) {
    pthread_mutex_unlock(ingest_lock);
    pthread_mutex_lock(ingest_lock);
  }
  pthread_mutex_unlock(ingest_lock);
}

/* Draw thread, owning context current. */
static int create_ring(Source *s) {
  U buffer = 0;
  long size = (long)HIST * FRAME;
  int i;
  glGenBuffers(1, &buffer);
  glBindBuffer(0x88ec, buffer);
  glBufferStorageEXT(0x88ec, size, 0, 0xc2); /* write | persistent | coherent */
  unsigned char *map = glMapBufferRange(0x88ec, 0, size, 0xc2);
  glBindBuffer(0x88ec, 0);
  if (!map || glGetError()) { if (buffer) glDeleteBuffers(1, &buffer); fail(); return 0; }
  pthread_mutex_lock(ingest_lock);
  s->pbo = buffer;
  for (i = 0; i < HIST; i++) { s->history_times[i] = 0; s->history_used[i] = 0; }
  s->history_count = 0;
  s->has_ingested = 0;
  s->pbo_map = map;
  pthread_mutex_unlock(ingest_lock);
  return 1;
}

static void release_rings(void) {
  int i;
  quiesce();
  for (i = 0; i < 2; i++) if (control.sources[i].pbo) {
    glDeleteBuffers(1, &control.sources[i].pbo);
    control.sources[i].pbo = 0;
  }
}


/* The compositor shows the native color frame as seen from its capture pose.
 * Among the stored IR frames not older than the one on screen, pick the one
 * whose capture orientation is closest to that pose: the IR exposure nearest
 * in time to the color exposure. Content then changes in step with the color
 * frames, and the rotation-only correction only has to bridge a few ms. While
 * the head is (nearly) still, every candidate is equally close: use the newest. */
static int closest_frame(Source *s, int newest) {
  float mid[4]; int i, index, best = newest;
  float sign = 0;
  double n = 0, r;
  for (i = 0; i < 4; i++) sign += s->native_pose[i] * s->native_pose[4 + i];
  for (i = 0; i < 4; i++) {
    mid[i] = s->native_pose[i] + (sign < 0 ? -1 : 1) * s->native_pose[4 + i];
    n += (double)mid[i] * mid[i];
  }
  if (n <= 1e-12) return newest;
  r = n;
  for (i = 0; i < 24; i++) r = 0.5 * (r + n / r);
  for (i = 0; i < 4; i++) mid[i] = (float)(mid[i] / r);
  /* Compare against offset * native, so the calibration difference does not
   * bias the choice towards frames whose motion happens to cancel it. */
  if (s->offset_samples >= 16) {
    float target[4];
    multiply_quaternion(s->offset, mid, target);
    for (i = 0; i < 4; i++) mid[i] = target[i];
  }
  double best_angle = 1e9, newest_angle = 1e9;
  for (index = 0; index < HIST; index++) {
    if (!s->history_times[index] || !s->history_pose_valid[index]) continue;
    if (s->has_sequence && s->history_sequences[index] < s->sequence) continue;
    double angle = quaternion_angle(s->history_pose[index], mid);
    if (index == newest) newest_angle = angle;
    if (angle < best_angle) { best_angle = angle; best = index; }
  }
  /* 0.1 degree: below that the choice does not matter; prefer fresh content. */
  if (newest_angle < best_angle + 0.0017453) return newest;
  return best;
}

static int poll_source(Source *s) {
  Q sequence;
  if (!s->pbo && !create_ring(s)) return 0;
  /* Never wait on the ingest timer here: if it is mid-copy, try next frame. */
  if (pthread_mutex_trylock(ingest_lock) != 0) { control.upload_skips++; return 0; }
  if (!s->history_count || !s->pbo_map) { pthread_mutex_unlock(ingest_lock); return 0; }
  Q now = now_ms(), target = now - control.delay_ms;
  int best = -1, oldest = -1, index;
  for (index = 0; index < HIST; index++) {
    if (!s->history_times[index]) continue;
    if (oldest < 0 || s->history_times[index] < s->history_times[oldest]) oldest = index;
    if (s->history_times[index] <= target &&
        (best < 0 || s->history_times[index] > s->history_times[best])) best = index;
  }
  if (best < 0) best = oldest;
  if (best < 0) { pthread_mutex_unlock(ingest_lock); return 0; }
  if (control.frame_select && control.tracker && control.pose_method == POSE_IMAGE && s->native_valid)
    best = closest_frame(s, best);
  sequence = s->history_sequences[best];
  if (s->has_sequence && sequence == s->sequence) { pthread_mutex_unlock(ingest_lock); return 0; }
  Q capture = s->history_capture_ns[best];
  float slot_pose[7]; int slot_pose_valid = (int)s->history_pose_valid[best], k;
  for (k = 0; k < 7; k++) slot_pose[k] = s->history_pose[best][k];
  U hash = s->history_hash[best];
  float low = s->history_low[best], scale = s->history_scale[best];
  memcpy(s->lut, s->history_lut[best], sizeof(s->lut));
  s->noise = s->history_noise[best];
  s->history_used[best] = now;
  pthread_mutex_unlock(ingest_lock);
  if (control.tracker) {
    if (slot_pose_valid) {
      for (k = 0; k < 7; k++) s->camera_pose[k] = slot_pose[k];
      s->pose_valid = 1;
    } else if (!capture_pose(s, capture)) return 0;
  }
  if (!s->has_sequence || hash != s->last_hash) s->changed_samples++;
  s->last_hash = hash;
  glBindTexture(0x0de1, s->upload_texture);
  if (s->upload_filter != control.filter_mode + 1) {
    int filter = control.filter_mode == 1 ? 0x9139 : 0x2601;
    glTexParameteri(0x0de1, 0x2801, filter);
    glTexParameteri(0x0de1, 0x2800, filter);
    s->upload_filter = control.filter_mode + 1;
  }

  /* Source is an offset into the bound unpack buffer: a GPU-side copy. */
  glBindBuffer(0x88ec, s->pbo);
  glTexSubImage2D(0x0de1, 0, 0, 0, IR_W, IR_H, 0x1903, 0x1401, (const void *)((long)best * FRAME));
  glBindBuffer(0x88ec, 0);
  s->range_low = low; s->range_scale = scale;
  s->sequence = sequence;
  s->has_sequence = 1;
  s->uploads++;
  return 1;
}

static void image_pose_delta(const Source *s, float *top, float *bottom) {
  float inverse[4]; int row, i;
  for (row = 0; row < 2; row++) {
    const float *q = s->native_pose + row * 4;
    for (i = 0; i < 3; i++) inverse[i] = -q[i];
    inverse[3] = q[3];
    multiply_quaternion(s->camera_pose, inverse, row ? bottom : top);
  }
  float dot = 0;
  for (i = 0; i < 4; i++) dot += top[i] * bottom[i];
  if (dot < 0) for (i = 0; i < 4; i++) bottom[i] = -bottom[i];
}

static const float *identity_lut(void) {
  if (!control.identity_ready) {
    int i;
    for (i = 0; i < 256; i++) control.identity[i] = (float)i / 255.0f;
    control.identity_ready = 1;
  }
  return control.identity;
}

static int prepass_active(void) {
  return control.prepass_program && (control.match || control.denoise);
}

/* GPU time of earlier pre-passes, from timestamp pairs that are done. */
static void collect_timers(Source *s) {
  int k;
  for (k = 0; k < 4; k++) {
    if (!(s->query_pending & (1U << k))) continue;
    U available = 0;
    glGetQueryObjectuiv(s->queries[k * 2 + 1], 0x8867, &available);
    if (!available) continue;
    Q start = 0, end = 0;
    glGetQueryObjectui64vEXT(s->queries[k * 2], 0x8866, &start);
    glGetQueryObjectui64vEXT(s->queries[k * 2 + 1], 0x8866, &end);
    s->query_pending &= ~(1U << k);
    if (end > start && end - start < 100000000) {
      Q spent = end - start;
      control.prepass_gpu_total += spent;
      control.prepass_gpu_count++;
      if (spent > control.prepass_gpu_max) control.prepass_gpu_max = spent;
    }
  }
}

/* Camera-space pass on each new frame: optional edge-preserving denoising
 * (each neighbour weighted max(0, T - |difference|), so edges stay sharp),
 * then the frame's brightness-match table. Writes the texture the warp
 * samples. Each frame on its own: blending frames smeared and flickered.
 * Kept cheap (plain fetches, no table lookups in the loop): this runs inside
 * the compositor's frame, and a slow pass makes it miss its deadline. */
static void run_prepass(Source *s) {
  /* Per level: T as a multiple of the noise sigma, and the radius. */
  static const float strength[4] = {0.0f, 2.0f, 3.0f, 3.0f};
  static const float radius[4] = {0.0f, 1.0f, 1.0f, 2.0f};
  U level = control.denoise;
  int timed = control.timer_ready && !(s->query_pending & (1U << s->query_head));
  if (control.timer_ready) collect_timers(s);
  glBindFramebuffer(0x8ca9, control.prepass_framebuffer);
  glFramebufferTexture2D(0x8ca9, 0x8ce0, 0x0de1, s->display_texture, 0);
  if (glCheckFramebufferStatus(0x8ca9) != 0x8cd5) { fail(); return; }
  glViewport(0, 0, IR_W, IR_H);
  glUseProgram(control.prepass_program);
  glActiveTexture(0x84cc);
  glBindTexture(0x0de1, s->lut_texture);
  glTexSubImage2D(0x0de1, 0, 0, 0, 256, 1, 0x1903, 0x1406, control.match ? s->lut : identity_lut());
  glActiveTexture(0x84cd);
  glBindTexture(0x0de1, s->upload_texture);
  glActiveTexture(0x84cf);
  glUniform1i(control.prepass_raw_location, 13);
  glUniform1i(control.prepass_lut_location, 12);
  glUniform4f(control.prepass_params_location, strength[level] * s->noise, radius[level], 0.0f, 0.0f);
  if (timed) glQueryCounterEXT(s->queries[s->query_head * 2], 0x8e28);
  glDrawArrays(4, 0, 3);
  if (timed) {
    glQueryCounterEXT(s->queries[s->query_head * 2 + 1], 0x8e28);
    s->query_pending |= 1U << s->query_head;
    s->query_head = (s->query_head + 1) & 3;
  }
  s->display_ready = 1;
  glBindFramebuffer(0x8ca9, control.framebuffer);
  glUseProgram(control.program);
  glViewport(0, 0, control.width, control.height);
}

static void refresh_source(Source *s, int poll) {
  int uploaded = poll ? poll_source(s) : 0;
  if ((!uploaded && !s->remap_dirty) || !s->has_sequence) return;
  if (uploaded && prepass_active()) { run_prepass(s); if (!control.enabled) return; }
  if (control.tracker && control.pose_method == POSE_IMAGE) {
    float top[4], bottom[4];
    if (!s->pose_valid || !s->native_valid) return;
    image_pose_delta(s, top, bottom);
    {
      const float identity[4] = {0, 0, 0, 1};
      control.delta_urad[s - control.sources] = (Q)(quaternion_angle(top, identity) * 1e6);
      /* Head still (under ~0.03 degree between frames, about 2 deg/s): the
       * correction is then the fixed calibration offset. Average it. */
      float motion = s->frame_motion;
      if (motion >= 0 && motion < 0.0005f) {
        float mid[4], dot = 0, n = 0; int i;
        for (i = 0; i < 4; i++) mid[i] = 0.5f * (top[i] + bottom[i]);
        if (s->offset_samples == 0) { s->offset[0] = 0; s->offset[1] = 0; s->offset[2] = 0; s->offset[3] = 1; }
        for (i = 0; i < 4; i++) dot += mid[i] * s->offset[i];
        float alpha = s->offset_samples < 16 ? 1.0f / (float)(s->offset_samples + 1) : 0.05f;
        for (i = 0; i < 4; i++) {
          s->offset[i] += alpha * ((dot < 0 ? -mid[i] : mid[i]) - s->offset[i]);
          n += s->offset[i] * s->offset[i];
        }
        if (n > 0) { double r = n; for (i = 0; i < 20; i++) r = 0.5 * (r + n / r); for (i = 0; i < 4; i++) s->offset[i] = (float)(s->offset[i] / r); }
        if (s->offset_samples < 1000000) s->offset_samples++;
      }
    }
    glUniform4f(control.warp_top_location, top[0], top[1], top[2], top[3]);
    glUniform4f(control.warp_bottom_location, bottom[0], bottom[1], bottom[2], bottom[3]);
    glUniform1i(control.warp_eye_location, (int)(s - control.sources));
  }
  int prepassed = prepass_active() && s->display_ready;
  glBindTexture(0x0de1, prepassed ? s->display_texture : s->upload_texture);
  if (prepassed && s->display_filter != control.filter_mode + 1) {
    int filter = control.filter_mode == 1 ? 0x9139 : 0x2601;
    glTexParameteri(0x0de1, 0x2801, filter);
    glTexParameteri(0x0de1, 0x2800, filter);
    s->display_filter = control.filter_mode + 1;
  }
  if (s->map_texture) {
    glActiveTexture(0x84ce);
    glBindTexture(0x0de1, s->map_texture);
    glActiveTexture(0x84cf);
  }
  int fine = control.fine_looks && control.fine_width && control.look[3] > 0.5f;
  U output = s->outputs[fine];
  s->antialias_texture = s->antialiased[fine];
  glViewport(0, 0, fine ? control.fine_width : control.width, fine ? control.fine_height : control.height);
  glFramebufferTexture2D(0x8ca9, 0x8ce0, control.antialias_program ? 0x0de1 : 0x8d65,
      control.antialias_program ? s->antialias_texture : output, 0);
  if (glCheckFramebufferStatus(0x8ca9) != 0x8cd5) { fail(); return; }
  glUniform2f(control.range_location, s->range_low, s->range_scale * control.brightness);
  glDrawArrays(4, 0, 3);
  if (control.antialias_program) {
    glUseProgram(control.antialias_program);
    glUniform1i(control.antialias_image_location, 15);
    if (control.antialias_look_location >= 0) glUniform4fv(control.antialias_look_location, 3, control.look);
    glBindTexture(0x0de1, s->antialias_texture);
    glFramebufferTexture2D(0x8ca9, 0x8ce0, 0x8d65, output, 0);
    if (glCheckFramebufferStatus(0x8ca9) != 0x8cd5) { fail(); return; }
    glDrawArrays(4, 0, 3);
    glUseProgram(control.program);
  }
  if (glGetError() != 0) { fail(); return; }
  s->yuv_texture = output;
  s->valid = 1;
  s->remap_dirty = 0;
  s->remaps++;
}

static void refresh(int eye, int poll) {
  const U caps[] = {0x0be2, 0x0b71, 0x0b44, 0x0b90, 0x0c11, 0x8c89, 0x809e, 0x80a0, 0x8e51};
  Q started = now_ns();
  int viewport[4], i;
  unsigned char enabled[9], mask[4], clip_enabled[8];
  int active = integer(0x84e0), program = integer(0x8b8d);
  int framebuffer = integer(0x8ca6), unpack = integer(0x88ef);
  int alignment = integer(0x0cf5), row = integer(0x0cf2);
  int skip_rows = integer(0x0cf3), skip_pixels = integer(0x0cf4);
  glGetIntegerv(0x0ba2, viewport);
  glGetBooleanv(0x0c23, mask);
  for (i = 0; i < 9; i++) enabled[i] = glIsEnabled(caps[i]);
  glActiveTexture(0x84cf);
  int texture_2d = integer(0x8069), texture_external = integer(0x8d67);
  int image_sampler = integer(0x8919);
  glActiveTexture(0x84ce);
  int map_binding = integer(0x8069);
  int map_sampler = integer(0x8919);
  /* Units 12 and 13: the pre-pass's table and raw frame. */
  glActiveTexture(0x84cc);
  int unit12 = integer(0x8069), sampler12 = integer(0x8919);
  glActiveTexture(0x84cd);
  int unit13 = integer(0x8069), sampler13 = integer(0x8919);
  /* Use our texture's filtering rather than an unrelated inherited sampler. */
  glBindSampler(12, 0); glBindSampler(13, 0);
  glBindSampler(14, 0); glBindSampler(15, 0);
  glActiveTexture(0x84cf);
  glBindBuffer(0x88ec, 0);
  glPixelStorei(0x0cf5, 1); glPixelStorei(0x0cf2, 0);
  glPixelStorei(0x0cf3, 0); glPixelStorei(0x0cf4, 0);

  if (!control.ready) initialize_resources();
  /* initialize_resources discovers extension support. Snapshot clipping after
   * that discovery, including on the very first remap in a new context. Our
   * full-screen shader does not write gl_ClipDistance. Native window planes
   * could otherwise discard its pixels and leave the YUV target unwritten. */
  U clip_count = control.clip_count;
  for (i = 0; i < (int)clip_count; i++) clip_enabled[i] = glIsEnabled(0x3000 + i);
  if (control.ready && control.enabled) {
    glBindFramebuffer(0x8ca9, control.framebuffer);
    glUseProgram(control.program);
    glUniform1i(control.image_location, 15);
    glUniform1i(control.filter_location, control.filter_mode);
    if (control.look_location >= 0) glUniform4fv(control.look_location, 3, control.look);
    if (control.sources[0].map_texture) glUniform1i(control.map_location, 14);
    glViewport(0, 0, control.width, control.height);
    glColorMask(1, 1, 1, 1);
    for (i = 0; i < 9; i++) glDisable(caps[i]);
    for (i = 0; i < (int)clip_count; i++) glDisable(0x3000 + i);
    if (eye < 0 || eye == 0) refresh_source(&control.sources[0], poll);
    if (control.enabled && (eye < 0 || eye == 1)) refresh_source(&control.sources[1], poll);
    control.refreshes++;
  }

  glBindFramebuffer(0x8ca9, framebuffer);
  glUseProgram(program);
  glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  for (i = 0; i < 9; i++) { if (enabled[i]) glEnable(caps[i]); else glDisable(caps[i]); }
  for (i = 0; i < (int)clip_count; i++) {
    if (clip_enabled[i]) glEnable(0x3000 + i); else glDisable(0x3000 + i);
  }
  glBindTexture(0x0de1, texture_2d);
  glBindTexture(0x8d65, texture_external);
  glActiveTexture(0x84ce);
  glBindTexture(0x0de1, map_binding);
  glActiveTexture(0x84cc);
  glBindTexture(0x0de1, unit12);
  glActiveTexture(0x84cd);
  glBindTexture(0x0de1, unit13);
  glBindSampler(12, sampler12); glBindSampler(13, sampler13);
  glBindSampler(14, map_sampler); glBindSampler(15, image_sampler);
  glActiveTexture(0x84cf);
  glBindBuffer(0x88ec, unpack);
  glPixelStorei(0x0cf5, alignment); glPixelStorei(0x0cf2, row);
  glPixelStorei(0x0cf3, skip_rows); glPixelStorei(0x0cf4, skip_pixels);
  glActiveTexture(active);
  Q spent = now_ns() - started;
  control.refresh_ns_total += spent;
  control.refresh_count++;
  if (spent > control.refresh_ns_max) control.refresh_ns_max = spent;
}


static int validate_pose_layout(U program) {
  const char *names[] = {"ColorCameraTopRowRotationQuaternion", "ColorCameraTopRowTranslation",
      "ColorCameraBottomRowRotationQuaternion", "ColorCameraBottomRowTranslation"};
  U indices[4]; int offsets[4], blocks[4], binding, i;
  glGetUniformIndices(program, 4, names, indices);
  for (i = 0; i < 4; i++) if (indices[i] == 0xffffffffU) return 0;
  glGetActiveUniformsiv(program, 4, indices, 0x8a3b, offsets);
  glGetActiveUniformsiv(program, 4, indices, 0x8a3a, blocks);
  for (i = 0; i < 4; i++) if (offsets[i] != 2912 + i*16 || blocks[i] != blocks[0]) return 0;
  glGetActiveUniformBlockiv(program, blocks[0], 0x8a3f, &binding);
  return binding == 0;
}

/* Image correction only reads the currently bound camera rows. Never cache a
 * native pointer across draws: the runtime can reallocate a buffer name. */
static int read_native_pose(Source *source) {
  int buffer = 0, old = integer(0x8a28), capacity = 0, flags = 0, i;
  long long start = 0, size = 0;
  unsigned char *pointer = 0;
  float rows[8];
  glGetIntegeri_v(0x8a28, 0, &buffer);
  glGetInteger64i_v(0x8a29, 0, &start);
  glGetInteger64i_v(0x8a2a, 0, &size);
  if (!buffer || size != 3184) { fail(); return 0; }
  glBindBuffer(0x8a11, buffer);
  glGetBufferPointerv(0x8a11, 0x88bd, (void **)&pointer);
  glGetBufferParameteriv(0x8a11, 0x8764, &capacity);
  glGetBufferParameteriv(0x8a11, 0x911f, &flags);
  glBindBuffer(0x8a11, old);
  if (!pointer || (flags & 0xc0) != 0xc0 || start < 0 || start+3184 > capacity) {
    fail(); return 0;
  }
  for (i = 0; i < 8; i++) rows[i] = *(float *)(pointer + start + 2912 + (i/4)*32 + (i%4)*4);
  for (i = 0; i < 2; i++) {
    float *q = rows+i*4;
    float norm = q[0]*q[0]+q[1]*q[1]+q[2]*q[2]+q[3]*q[3];
    if (!(norm > 0.99f && norm < 1.01f)) { fail(); return 0; }
  }
  for (i = 0; i < 8; i++) if (rows[i] != source->native_pose[i]) break;
  if (!source->native_valid || i != 8) {
    if (source == &control.sources[0]) record_native(rows);
    for (i = 0; i < 8; i++) source->native_pose[i] = rows[i];
    source->native_valid = 1;
    source->remap_dirty = 1;
    source->native_changes++;
  }
  return 1;
}

/* The validated runtime draws each eye in two scanout halves. Latch a new IR
 * capture when scissor Y wraps to the first half, then keep it for every strip
 * and layer in that eye/frame. A whole-height draw path has no Y wrap; its idle
 * gap is the fallback boundary. A pause within a split frame is not a boundary. */
static int begin_image_frame(Source *source, const int *viewport,
    const int *scissor, Q now) {
  int i, changed = 0;
  for (i = 0; i < 4; i++) if (source->frame_viewport[i] != viewport[i]) changed = 1;
  int whole_height = scissor[3] >= viewport[3];
  int begin = !source->frame_seen || changed || scissor[1] < source->frame_y ||
      (whole_height && now - source->last_draw_ms >= 4);
  source->frame_seen = 1;
  source->frame_y = scissor[1];
  source->last_draw_ms = now;
  for (i = 0; i < 4; i++) source->frame_viewport[i] = viewport[i];
  if (begin) source->image_frames++;
  return begin;
}

static const int camera_offsets[14] = {
  2912,2916,2920,2924,2928,2932,2936,
  2944,2948,2952,2956,2960,2964,2968
};

static void restore_direct_poses(void) {
  U i, j;
  int old = integer(0x8a28);
  for (i = 0; i < control.pose_record_count; i++) {
    PoseRecord *record = &pose_records[i];
    if (!glIsBuffer(record->buffer)) continue;
    void *pointer = 0;
    glBindBuffer(0x8a11, record->buffer);
    glGetBufferPointerv(0x8a11, 0x88bd, &pointer);
    /* A name can be reused after a buffer allocation. Restore only the exact
     * current mapping and fields still containing our last correction. */
    int capacity = 0;
    glGetBufferParameteriv(0x8a11, 0x8764, &capacity);
    if (pointer != record->pointer || record->offset < 0 || record->offset+3184 > capacity) continue;
    unsigned char *group = (unsigned char *)pointer + record->offset;
    for (j = 0; j < 14; j++) if (*(float *)(group+camera_offsets[j]) != record->written[j]) break;
    if (j != 14) continue;
    for (j = 0; j < 14; j++) *(float *)(group+camera_offsets[j]) = record->original[j];
  }
  glBindBuffer(0x8a11, old);
  control.pose_record_count = 0;
}

static int write_ir_pose(Source *source, Invocation *call) {
  int buffer = 0, old = integer(0x8a28), i;
  long long start = 0, size = 0;
  unsigned char *pointer = 0;
  if (!source->pose_valid) return 0;
  glGetIntegeri_v(0x8a28, 0, &buffer);
  glGetInteger64i_v(0x8a29, 0, &start);
  glGetInteger64i_v(0x8a2a, 0, &size);
  if (!buffer || size != 3184) { fail(); return 0; }
  glBindBuffer(0x8a11, buffer);
  glGetBufferPointerv(0x8a11, 0x88bd, (void **)&pointer);
  int flags = 0, capacity = 0;
  glGetBufferParameteriv(0x8a11, 0x911f, &flags);
  glGetBufferParameteriv(0x8a11, 0x8764, &capacity);
  glBindBuffer(0x8a11, old);
  if (!pointer || (flags & 0xc2) != 0xc2 || start < 0 || start+3184 > capacity) { fail(); return 0; }
  PoseRecord *record = 0;
  for (i = 0; i < (int)control.pose_record_count; i++)
    if (pose_records[i].buffer == buffer && pose_records[i].offset == start && pose_records[i].pointer == pointer) {
      record = &pose_records[i]; break;
    }
  if (!record) {
    if (control.pose_record_count >= 1024) { fail(); return 0; }
    record = &pose_records[control.pose_record_count++];
    record->buffer = buffer; record->offset = start; record->pointer = pointer;
    for (i = 0; i < 14; i++) record->original[i] = *(float *)(pointer+start+camera_offsets[i]);
  } else {
    for (i = 0; i < 14; i++) if (*(float *)(pointer+start+camera_offsets[i]) != record->written[i]) break;
    if (i != 14) for (i = 0; i < 14; i++) record->original[i] = *(float *)(pointer+start+camera_offsets[i]);
  }
  for (i = 0; i < 14; i++) {
    float value = source->camera_pose[i % 7];
    *(float *)(pointer+start+camera_offsets[i]) = value;
    record->written[i] = value;
  }
  control.pose_draws++;
  return 1;
}

static int bind_ir_pose(Source *source, Invocation *call) {
  unsigned char *pointer = 0;
  if (!source->pose_valid) return 0;
  glGetIntegeri_v(0x8a28, 0, &call->ubo);
  glGetInteger64i_v(0x8a29, 0, &call->ubo_start);
  glGetInteger64i_v(0x8a2a, 0, &call->ubo_size);
  if (!call->ubo || call->ubo_size != 3184) { fail(); return 0; }
  call->generic_ubo = integer(0x8a28);
  int i;
  for (i = 0; i < (int)control.original_mapping_count; i++)
    if (control.original_mappings[i].buffer == call->ubo) { pointer = control.original_mappings[i].pointer; break; }
  if (!pointer) {
    glBindBuffer(0x8a11, call->ubo);
    glGetBufferPointerv(0x8a11, 0x88bd, (void **)&pointer);
    if (pointer && control.original_mapping_count < 64) {
      U slot = control.original_mapping_count++;
      control.original_mappings[slot].buffer = call->ubo;
      control.original_mappings[slot].pointer = pointer;
    }
  }
  if (!pointer) { glBindBuffer(0x8a11, call->generic_ubo); fail(); return 0; }
  if (!control.pose_buffer) {
    int alignment = integer(0x8a34);
    if (alignment <= 0 || alignment > 4096) { glBindBuffer(0x8a11, call->generic_ubo); fail(); return 0; }
    control.pose_stride = (3184 + alignment - 1) / alignment * alignment;
    glGenBuffers(1, &control.pose_buffer);
    glBindBuffer(0x8a11, control.pose_buffer);
    long size = (long)control.pose_stride * 4096;
    glBufferStorageEXT(0x8a11, size, 0, 0xc2);
    control.pose_mapping = glMapBufferRange(0x8a11, 0, size, 0xc2);
    glBindBuffer(0x8a11, call->generic_ubo);
    if (!control.pose_mapping || glGetError()) { fail(); return 0; }
  }
  U slot = control.pose_next, block = slot >> 7;
  if (!(slot & 127) && control.pose_fences[block]) {
    U result = glClientWaitSync(control.pose_fences[block], 0, 0);
    if (result != 0x911a && result != 0x911c) { fail(); return 0; }
    glDeleteSync(control.pose_fences[block]); control.pose_fences[block] = 0;
  }
  long offset = (long)control.pose_stride * slot;
  unsigned char *target = control.pose_mapping + offset;
  for (i = 0; i < 3184 / 8; i++) ((Q *)target)[i] = ((Q *)(pointer + call->ubo_start))[i];
  /* Own UBO storage: never edit the compositor's persistently mapped memory.
   * All other geometry, depth, eye prediction and distortion stay intact. */
  for (i = 0; i < 4; i++) {
    ((float *)(target+2912))[i] = source->camera_pose[i];
    ((float *)(target+2944))[i] = source->camera_pose[i];
  }
  for (i = 0; i < 3; i++) {
    ((float *)(target+2928))[i] = source->camera_pose[4+i];
    ((float *)(target+2960))[i] = source->camera_pose[4+i];
  }
  control.pose_next = (control.pose_next+1) & 4095;
  glBindBufferRange(0x8a11, 0, control.pose_buffer, offset, 3184);
  glBindBuffer(0x8a11, call->generic_ubo);
  if ((slot & 127) == 127) call->fence_block = block;
  call->ubo_replaced = 1;
  control.pose_draws++;
  return 1;
}

static void release_owned_resources(void) {
  if (control.cleaned) return;
  if (control.pose_method == POSE_DIRECT) restore_direct_poses();
  int j;
  for (j = 0; j < 32; j++) if (control.pose_fences[j]) {
    glDeleteSync(control.pose_fences[j]); control.pose_fences[j] = 0;
  }
  if (control.pose_buffer) { glDeleteBuffers(1, &control.pose_buffer); control.pose_buffer = 0; }
  release_rings();
  release_resources(); control.cleaned = 1;
}

/* Also used just before an owning context is destroyed. Never delete GLuints
 * through another context, even if it happens to use the same numeric names. */
int cleanup_current(void) {
  if (!render_context || eglGetCurrentContext() != render_context || control.owner_calls) return 0;
  control.enabled = 0;
  release_owned_resources();
  return 1;
}

void on_enter(GumInvocationContext *ic) {
  (void)ic;
  if (!render_context || eglGetCurrentContext() != render_context) return;
  Invocation *call = &control.call;
  call->replaced = 0;
  call->ubo_replaced = 0;
  call->fence_block = -1;
  call->thread = pthread_self();
  call->owner_call = 1;
  control.owner_calls++;
  Q now = now_ms();
  if (now - control.heartbeat > 4000) control.enabled = 0;
  if (!control.enabled) {
    release_owned_resources();
    return;
  }
  if (control.invalidate_cache) {
    control.cache_count = 0;
    control.invalidate_cache = 0;
  }
  U program = integer(0x8b8d);
  if (!program) return;
  int location = -1;
  U i;
  for (i = 0; i < control.cache_count; i++)
    if (control.cache[i].program == program) { location = control.cache[i].location; break; }
  if (i == control.cache_count) {
    location = glGetUniformLocation(program, "PassthroughColorImage");
    if (control.cache_count < 64) {
      control.cache[i].program = program;
      control.cache[i].location = location;
      control.cache_count++;
    }
  }
  if (location < 0) return;
  if (control.tracker && (i >= control.cache_count || !control.cache[i].pose_checked)) {
    if (!validate_pose_layout(program)) { fail(); return; }
    if (i < control.cache_count) control.cache[i].pose_checked = 1;
  }
  int viewport[4], scissor[4], eye;
  glGetIntegerv(0x0ba2, viewport);
  glGetIntegerv(0x0c10, scissor);
  int middle = viewport[0] + viewport[2] / 2;
  if (!glIsEnabled(0x0c11) || scissor[2] <= 0 || scissor[2] > viewport[2] / 2) return;
  if (scissor[0] + scissor[2] <= middle) eye = 0;
  else if (scissor[0] >= middle) eye = 1;
  else return;
  if (control.swap_eyes) eye = 1 - eye;
  Source *source = &control.sources[eye];
  if (control.tracker && control.pose_method == POSE_IMAGE) {
    int begin = begin_image_frame(source, viewport, scissor, now);
    if (!read_native_pose(source)) return;
    /* Native row rotations can still change between layers. Correct that
     * projection using the latched IR capture, without polling a newer image. */
    if (begin || source->remap_dirty) refresh(eye, begin);
  } else if (now - control.last_refresh >= 12) { refresh(-1, 1); control.last_refresh = now; }
  if (!control.enabled || !source->valid) return;
  if (control.tracker) {
    if (control.pose_method == POSE_IMAGE) control.pose_draws++;
    else if (!(control.pose_method ? write_ir_pose(source, call) : bind_ir_pose(source, call))) return;
  }
  glGetUniformiv(program, location, &call->unit);
  call->active = integer(0x84e0);
  glActiveTexture(0x84c0 + call->unit);
  call->texture = integer(0x8d67);
  glBindTexture(0x8d65, source->yuv_texture);
  glActiveTexture(call->active);
  call->replaced = 1;
  control.draws++;
  control.last_substitution = now;
}

void on_leave(GumInvocationContext *ic) {
  (void)ic;
  Invocation *call = &control.call;
  if (!render_context) return;
  if (eglGetCurrentContext() != render_context) {
    /* Another context's draw, or ours changed its context on the way: then stop. */
    if (call->owner_call && call->thread == pthread_self()) { call->owner_call = 0; fail(); control.owner_calls--; }
    return;
  }
  if (!call->owner_call) return;
  call->owner_call = 0;
  if (call->ubo_replaced) {
    if (call->fence_block >= 0) control.pose_fences[call->fence_block] = glFenceSync(0x9117, 0);
    glBindBufferRange(0x8a11, 0, call->ubo, call->ubo_start, call->ubo_size);
    glBindBuffer(0x8a11, call->generic_ubo);
  }
  if (call->replaced) {
    glActiveTexture(0x84c0 + call->unit);
    glBindTexture(0x8d65, call->texture);
    glActiveTexture(call->active);
  }
  control.owner_calls--;
}
