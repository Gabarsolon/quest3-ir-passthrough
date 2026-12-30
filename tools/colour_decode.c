/* Full-size colour for the compositor's passthrough (tools/colour_decode.js).
 *
 * In the full-size sensor mode the ISP treats the IMX471's Quad Bayer mosaic as
 * a normal Bayer one, so its colour planes are wrong (purple), but its luma
 * plane still carries the mosaic: the colour differences ride on four carriers
 * at a fixed frequency. For each new camera frame of an eye a worker thread runs
 * four GPU passes in its own low-priority EGL context, which shares objects with
 * the compositor's context (the compositor's GPU work preempts ours):
 *   DEMOD  a 16x16-tap kernel every 8 pixels (520x390): luma, the four
 *          carriers and the share of clipped pixels. The kernel has a double
 *          zero at the carrier frequency, so luma edges barely leak in;
 *   BLUR_X, BLUR_Y  a small Gaussian; BLUR_Y also turns the carriers into
 *          per-channel colour gains;
 *   OUTPUT at full size: the carriers are removed from luma and the gains
 *          give the colour, written into one of our two YUV images for that eye.
 * The compositor's draw hook only asks for decodes and, once a decode's fence
 * has signalled, binds our image in place of the camera's for that draw. Camera
 * buffers are only read. Writable state lives in memory supplied by the script
 * (CModule data is read only).
 *
 * Head pose: the compositor reprojects each camera frame with that frame's
 * camera pose (ColorCamera{Top,Bottom}Row{RotationQuaternion,Translation} in
 * its uniform block, binding 0). A decode is ready one or two display frames
 * after its camera frame arrives; until then our image is the previous frame.
 * Drawing it with the new frame's pose made the view swim behind head turns
 * (up to 40 ms of mismatch). The hook records each camera texture's pose
 * fields and, when our image comes from another camera texture than the bound
 * one, draws with a copy of the uniform block that carries that texture's
 * pose. Everything else in the block (display pose, depth) stays the
 * compositor's. The copy lives in our own buffer; the compositor's mapped
 * memory is only read.
 *
 * Raw colour (OPTIONS.raw, ir1280.sh colour-raw): headset/rawcolour.cpp hands
 * over the cameras' RAW10 buffers (as RGBA8 views of their bytes) and, per
 * frame set, each camera's YUV and raw buffer index of the same capture. The
 * compositor's camera textures stand for fixed YUV buffers, but which is which
 * is not visible here, so the worker learns it: when a texture shows up, the
 * newest frame set published before that moment gets a vote for its YUV index.
 * Once the votes agree, a decode of that texture takes its colour from the raw
 * frame of the same capture: RAWBIN bins each Quad Bayer 4x4 cell (BGGR) to
 * linear RGB, WB keeps a smoothed grey-world white balance, and OUTRAW combines
 * the de-mosaiced luma (as OUTPUT) with the raw colour's chromaticity. Until
 * then, and whenever the raw frame is missing, the decode is the usual one. */
#include <gum/guminterceptor.h>

typedef unsigned int U;
typedef unsigned long long Q;
typedef struct { long sec, nsec; } Clock;
extern int clock_gettime(int, Clock *);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);
extern int pthread_mutex_lock(void *), pthread_mutex_unlock(void *);
extern int pthread_cond_signal(void *), pthread_cond_timedwait(void *, void *, const Clock *);
extern void *pthread_self(void);
extern void *eglGetCurrentContext(void);
extern U eglMakeCurrent(void *, void *, void *, void *);
extern void *render_context;
extern unsigned char worker_lock[], worker_wake[];
extern void glGetIntegerv(U, int *);
extern unsigned char glIsEnabled(U), glIsTexture(U);
extern int glGetUniformLocation(U, const char *);
extern void glGetUniformiv(U, int, int *);
extern void glActiveTexture(U), glBindTexture(U, U);
extern void glBindFramebuffer(U, U);
extern U glGetError(void);
extern void glViewport(int, int, int, int), glScissor(int, int, int, int);
extern void glEnable(U), glDisable(U);
extern void glUseProgram(U), glUniform4fv(int, int, const float *), glUniform1f(int, float);
extern void glDrawArrays(U, int, int);
extern void glReadBuffer(U), glReadPixels(int, int, int, int, U, U, void *);
extern void glPixelStorei(U, int), glFlush(void);
extern void *glFenceSync(U, U);
extern U glClientWaitSync(void *, U, Q);
extern void glWaitSync(void *, U, Q), glDeleteSync(void *);
extern void glShadingRateQCOM(U);
extern void glQueryCounterEXT(U, U), glGetQueryObjectuiv(U, U, U *), glGetQueryObjectui64vEXT(U, U, Q *);
extern void glGetIntegeri_v(U, U, int *), glGetInteger64i_v(U, U, long long *);
extern void glBindBuffer(U, U), glBindBufferRange(U, U, U, long, long);
extern void glGetBufferPointerv(U, U, void **), glGetBufferParameteriv(U, U, int *);
extern void glGetUniformIndices(U, int, const char **, U *), glGetActiveUniformsiv(U, int, const U *, U, int *);
extern void glGetActiveUniformBlockiv(U, U, U, int *);
extern void initialize_resources(void), release_resources(void);
extern void raw_connect(void), raw_release(void), frames_make(void), frames_free(void);
extern void glGenerateMipmap(U);
extern void glUniform2f(int, float, float);
extern long recv(int, void *, unsigned long, int);
extern int poll(void *, unsigned long, int);
extern int *__errno(void);

#define SRC_W 4160
#define SRC_H 3120
#define END_W 520
#define END_H 390
#define STRIPS 12 /* OUTPUT draws in bands, so the compositor can preempt between them */

enum { P_DEMOD, P_BLUR_X, P_BLUR_Y, P_OUTPUT, P_DUMP, P_BIN2, P_WB, P_OUTRAW, P_SHOT, P_CELLS, P_LUMHALF, P_GUIDE,
       P_SMOOTH1, P_SMOOTH2, P_LUMA, P_STATS, P_PIXELS, P_OUTRAW_PLAIN, P_BASE, P_OUTMIX, P_OUTMIX_PLAIN,
       P_CHIPBIN, P_CHIPDETAIL, P_CHIPENERGY, P_OUTCHIP, P_OUTCHIP_PLAIN, P_OUTGREY, PROGRAMS };
enum { MF_GREY, MF_MOTION, MF_SMOOTH, MF_DIFF, MF_CARRY, MF_UPDATE, MF_WIDE, MF_OUT, MF_PROGRAMS };
#define NODES_W 146        /* motion: one value per 8x8 cells */
#define NODES_H 110
#define SHOT_W 1040        /* debug snapshot of a decoded image, RGBA8 */
#define SHOT_H 780
/* Uniform locations: P_BLUR_Y's model, P_OUTPUT's mode, then the raw passes'. */
enum { L_AXES, L_MODEL, L_FADE, L_EXTRA, L_MODE, L_SAT, L_WBP, L_WBM, LOCATIONS };
#define BIN_W 1164         /* raw Quad Bayer cells: 4656 x 3496 pixels / 4 */
#define BIN_H 874
#define GROUP_W 2328       /* its same-colour 2x2 groups */
#define GROUP_H 1748
#define RAW_W 4656
#define RAW_H 3496
/* Raw colour wire format: headset/rawcolour.h (RawFrame), keep in step. */
#define RAW_MAGIC_FRAME 0x46524951u
typedef struct { U magic, seq; Q publish_ns, arrival_ns; struct { int yuv, raw; Q capture_ns; float gain, exposure; } cam[2]; } RawFrame;
#define RAW_RING 32
#define WB_EVERY 5         /* white balance update every 5th raw decode (odd: both eyes take turns) */
#define RAW_PER_CAMERA 8
#define VOTE_TEXTURES 24
#define VOTE_INDICES 16
#define STAMPS 8         /* start, DEMOD, BLUR_X, BLUR_Y, -, -, -, output; raw colour: start, BIN2,
                          * CELLS + WB, GUIDE, SMOOTH, RELATIVE, LUMA + PIXELS, output */
#define BLOCK_BYTES 3184   /* the compositor's passthrough uniform block */
#define POSE_SLOTS 4096
#define POSE_FIELDS 14     /* top and bottom row: rotation xyzw, translation xyz */
static const int pose_offsets[POSE_FIELDS] = {
  2912, 2916, 2920, 2924, 2928, 2932, 2936,
  2944, 2948, 2952, 2956, 2960, 2964, 2968
};

typedef struct { U program; int location, pose_ok; } CacheEntry;
typedef struct { U texture; float fields[POSE_FIELDS]; } PoseEntry;
/* What a draw's on_enter leaves for its on_leave. Kept in our own memory, not in
 * GUM_IC_GET_INVOCATION_DATA: Frida has room for two listeners per function
 * (GUM_MAX_LISTENERS_PER_FUNCTION) and does not check it. With both compositor
 * contexts rendering, glDrawElements has three (the context observer is the first), and
 * the third one's data overwrote Frida's own fields after it: on_leave was skipped, our
 * image stayed bound and was taken for a new camera frame. Also, a listener attached
 * during a draw gets that draw's on_leave without an on_enter: owner_call is 0 then.
 * A context is current on one thread only, so its draws never overlap. */
typedef struct {
  int unit, active, texture, replaced, owner_call, ubo_replaced, generic_ubo, fence_block, ubo;
  long long ubo_start, ubo_size;
  void *thread;
} Invocation;

typedef struct {
  /* Draw-hook (compositor thread) side. */
  U enabled, cleaned, errors, swap_eyes;
  Q heartbeat;
  U cache_count, invalidate_cache;
  CacheEntry cache[64];
  U owner_calls;
  U last_camera[2], seen[2][32], seen_count[2];
  U front[2], valid[2];          /* image the compositor samples */
  U image_camera[2][2];          /* camera texture each image was decoded from */
  Q draws, last_substitution, swaps[2];
  PoseEntry poses[2][32];
  U pose_count[2];
  Q pose_draws, pose_missing;
  Q last_draw_ns[2], frame_starts[2], unsplit_draws;
  U debug_skip;
  U chip;                      /* the camera's image is in colour already (chip merge) */
  float chip_detail, chip_edges, chip_texture;           /* strength of the raw frame's detail on it */
  float camera_detail;         /* OUTRAW: detail from the camera's image where it is grey */
  U grey;                      /* chip mode in black and white: P_OUTGREY, no P_CHIPENERGY */
  int remove_dots;             /* OUTMIX: average the dot pattern away (softer) */
  float lens_radius;           /* of SRC_W */
  U camera_view;               /* show the camera image as it is */
  Q pose_drift;
  U pose_copy;  /* 1: draw from a copy of the block (old way); 0: write the pose fields in place */
  unsigned char *written_block; float written[POSE_FIELDS];  /* largest change of one camera frame's pose fields between draws, x 1e6 (since the last stats) */  /* timing tests: 1 = keep the camera's texture, 2 = keep the camera's pose block */
  U pose_buffer, pose_stride, pose_next;
  unsigned char *pose_mapping;
  void *pose_fences[POSE_SLOTS / 128];
  /* Shared, under worker_lock. */
  U request[2], published[2], published_index[2], published_camera[2], dirty[2];
  void *publish_fence[2], *release_fence[2][2];
  U quit, worker_running, worker_done;
  /* Worker side. */
  void *display, *context;
  unsigned long thread;
  U ready, worker_failed;
  U programs[PROGRAMS];
  int locations[LOCATIONS];
  U fbo_demod, fbo_blur, fbo_feat, fbo_dump, fbo_out[2][2];
  U tex_demod[3], tex_blur[3], tex_feat[3], tex_dump, tex_out[2][2], tex_phases;
  U timers, queries[2][4 * STAMPS], query_head[2], query_pending[2];
  Q gpu_ns_total[2], gpu_count[2], gpu_ns_max[2], pass_ns[STAMPS - 1], pass_count;
  Q decodes[2], cpu_ns_total, cpu_ns_max, gl_errors, stale_textures;
  float axes[2][8], model[12], fade[4], extra[4], sat[16];
  U decode_on;
  U dump_eye, dump_done, dump_error;
  void *dump_target[4];
  /* Raw colour. The hook's request: the camera slot (screen eye) and when the texture showed up. */
  U request_slot[2]; Q request_ns[2];
  /* Worker side. */
  U raw_mode, raw_connected, raw_per_camera;
  int raw_socket;
  Q raw_next_try;
  U raw_tex[2][RAW_PER_CAMERA];
  RawFrame raw_ring[RAW_RING];
  Q raw_received;
  U vote_tex[2][VOTE_TEXTURES], vote_count[2];
  U votes[2][VOTE_TEXTURES][VOTE_INDICES];
  Q raw_decodes[2], raw_unmapped, raw_late, raw_disagree, raw_offline, raw_connects;
  float raw_ccm[12], raw_out[8], raw_wbp[4], raw_wbm[4], raw_swap[2];
  float brightness;  /* output tone curve: slope at black (1 = off), white stays white */
  U fbo_wb[2], tex_wb[2], wb_front, raw_wb_tick;
  /* Raw colour stages (colour_decode.js), shared by both eyes: decodes run one at a time. */
  U fbo_cells, tex_cells, fbo_bin2, tex_bin2, fbo_guide, tex_guide, fbo_smooth[2], tex_smooth[2];
  U fbo_base, tex_base, tex_dots, fbo_luma, tex_luma, fbo_pixels, tex_pixels, fbo_stats, tex_stats, tex_curve;
  U fbo_detail, tex_detail, fbo_energy, tex_energy;  /* chip colour */
  /* Colour from several frames (MF* in colour_decode.js). The images rotate: each eye
   * keeps its last grey picture and colour in a slot, the third slot takes the next. */
  U frames, frames_state;      /* wanted; 0 not made, 1 there, 2 failed */
  U mf_program[MF_PROGRAMS], mf_grey[3], mf_colour[3], mf_nodes[2], mf_diff, mf_limits, mf_carry, mf_chroma, mf_wide;
  U mf_grey_fbo[3], mf_colour_fbo[3], mf_nodes_fbo[2], mf_diff_fbo, mf_carry_fbo, mf_wide_fbo;
  U mf_slot[2], mf_spare, mf_have[2];
  Q mf_time[2], mf_pictures;
  U shading_rate;              /* glShadingRateQCOM is there */
  U lens, lens_painted[2][2];  /* draw only the lens circle; images whose corners are black already */
  float raw_gain[2], raw_exposure[2];   /* the sensor's, from the newest frame set */
  U fbo_shot, tex_shot, shot_eye, shot_done, shot_raw;
  U shot_w, shot_h, shot_camera;  /* picture size; shot_camera 1 = the camera's own image */
  U capture_only;             /* normal colour mode: no decoding, only pictures of the camera image */
  U fbo_low, tex_low;  /* half-size de-mosaiced luma for the denoiser */
  float denoise;       /* denoiser threshold in luma (0 = off) */
  U out_w, out_h;      /* size of our output images (outputScale) */
  float chroma_lod;    /* raw colour: mip level the colour gains are read at (0 = per cell) */
  float temporal[4];   /* temporal denoiser: weight of the last image, -, still/moving thresholds */
  void *shot_target;
  Invocation call;     /* the draw in progress */
} Control;
extern Control control;


static Q now_ns(void) {
  Clock c; clock_gettime(1, &c);
  return (Q)c.sec * 1000000000ULL + (Q)c.nsec;
}
static Q now_ms(void) { return now_ns() / 1000000ULL; }
static int integer(U key) { int value = 0; glGetIntegerv(key, &value); return value; }
static void lock(void) { pthread_mutex_lock(worker_lock); }
static void unlock(void) { pthread_mutex_unlock(worker_lock); }

void heartbeat(void) { control.heartbeat = now_ms(); }
void stop(void) { control.enabled = 0; }
void fail(void) { control.errors++; control.enabled = 0; }
void invalidate_program_cache(void) { control.invalidate_cache = 1; }
void set_timers(const U *left, const U *right) {
  int i;
  for (i = 0; i < 4 * STAMPS; i++) { control.queries[0][i] = left[i]; control.queries[1][i] = right[i]; }
  control.timers = 1;
}
void set_shading_rate(U on) { control.shading_rate = on; }
U control_size(void) { return sizeof(Control); }
void set_resources(const U *programs, const int *locations, const U *fbos, const U *textures) {
  int i;
  for (i = 0; i < PROGRAMS; i++) control.programs[i] = programs[i];
  for (i = 0; i < LOCATIONS; i++) control.locations[i] = locations[i];
  control.fbo_demod = fbos[0]; control.fbo_blur = fbos[1]; control.fbo_feat = fbos[2]; control.fbo_dump = fbos[3];
  for (i = 0; i < 4; i++) control.fbo_out[i >> 1][i & 1] = fbos[4 + i];
  for (i = 0; i < 2; i++) { control.fbo_wb[i] = fbos[10 + i]; control.tex_wb[i] = textures[17 + i]; }
  control.fbo_cells = fbos[8]; control.tex_cells = textures[15];
  control.fbo_bin2 = fbos[9]; control.tex_bin2 = textures[16];
  control.fbo_guide = fbos[13]; control.tex_guide = textures[20];
  control.fbo_smooth[0] = fbos[14]; control.tex_smooth[0] = textures[21];
  control.fbo_smooth[1] = fbos[16]; control.tex_smooth[1] = textures[23];
  control.fbo_base = fbos[17]; control.tex_base = textures[24]; control.tex_dots = textures[29];
  control.fbo_luma = fbos[18]; control.tex_luma = textures[25];
  control.tex_curve = textures[26];
  control.fbo_pixels = fbos[19]; control.tex_pixels = textures[27];
  control.fbo_stats = fbos[20]; control.tex_stats = textures[28];
  control.fbo_detail = fbos[21]; control.tex_detail = textures[30];
  control.fbo_energy = fbos[22]; control.tex_energy = textures[31];
  control.fbo_shot = fbos[12];
  control.fbo_low = fbos[15];
  for (i = 0; i < 3; i++) {
    control.tex_demod[i] = textures[i]; control.tex_blur[i] = textures[3 + i]; control.tex_feat[i] = textures[6 + i];
  }
  control.tex_dump = textures[9];
  for (i = 0; i < 4; i++) control.tex_out[i >> 1][i & 1] = textures[10 + i];
  control.tex_phases = textures[14];
  control.tex_shot = textures[19];
  control.tex_low = textures[22];
  control.raw_mode = control.programs[P_OUTRAW] != 0;
  control.ready = 1;
}
/* From raw_connect (worker thread): the socket and the raw views' textures,
 * slot 0's buffers first. A socket of -1: not connected. */
void set_raw(int socket, U per_camera, const U *textures) {
  int s, k;
  control.raw_socket = socket;
  control.raw_per_camera = per_camera <= RAW_PER_CAMERA ? per_camera : 0;
  for (s = 0; s < 2; s++) for (k = 0; k < RAW_PER_CAMERA; k++)
    control.raw_tex[s][k] = k < (int)control.raw_per_camera && textures ? textures[s * control.raw_per_camera + k] : 0;
  control.raw_connected = socket >= 0 && control.raw_per_camera > 0;
  if (control.raw_connected) control.raw_connects++;
}
/* Our copy ring of the compositor's uniform block: persistently mapped, coherent. */
void set_pose_ring(U buffer, unsigned char *mapping, U stride) {
  control.pose_buffer = buffer; control.pose_mapping = mapping; control.pose_stride = stride;
}
/* A new model, axes, fade or switch: decode the current frames again. */
static void touch(void) { lock(); control.dirty[0] = control.dirty[1] = 1; pthread_cond_signal(worker_wake); unlock(); }
void set_model(const float *values) { int i; for (i = 0; i < 12; i++) control.model[i] = values[i]; touch(); }
void set_axes(U eye, const float *values) {
  int i; if (eye > 1) return;
  for (i = 0; i < 8; i++) control.axes[eye][i] = values[i];
  touch();
}
void set_fade(const float *values) { int i; for (i = 0; i < 4; i++) control.fade[i] = values[i]; touch(); }
void set_extra(const float *values) { int i; for (i = 0; i < 4; i++) control.extra[i] = values[i]; touch(); }
void set_sat(const float *values) { int i; for (i = 0; i < 16; i++) control.sat[i] = values[i]; touch(); }
void set_swap(U value) { control.swap_eyes = value ? 1 : 0; }
void set_decode(U value) { control.decode_on = value ? 1 : 0; touch(); }
void set_brightness(float value) { control.brightness = value; touch(); }
void set_output_size(U width, U height) { control.out_w = width; control.out_h = height; }
void set_denoise(float value) { control.denoise = value; touch(); }
void set_chroma_lod(float value) { control.chroma_lod = value; touch(); }
void set_temporal(float weight, float still, float moving) {
  control.temporal[0] = weight; control.temporal[2] = still; control.temporal[3] = moving; touch();
}
void set_camera_detail(float value) { control.camera_detail = value; }
void set_chip(U on, float detail, float edges, float texture) { control.chip = on; control.chip_detail = detail; touch(); control.chip_edges = edges; control.chip_texture = texture; }
void set_remove_dots(int value) { control.remove_dots = value; }
void set_grey(U value) { control.grey = value; touch(); }
void set_frames(U value) {
  control.frames = value;
  if (!value && control.frames_state == 2) control.frames_state = 0;  /* off and on again tries once more */
  touch();
}
/* From frames_make (worker thread). */
void frames_ready(const U *programs, const U *fbos, const U *textures, const float *taps) {
  int i;
  for (i = 0; i < MF_PROGRAMS; i++) control.mf_program[i] = programs[i];
  for (i = 0; i < 3; i++) {
    control.mf_grey[i] = textures[i]; control.mf_grey_fbo[i] = fbos[i];
    control.mf_colour[i] = textures[4 + i]; control.mf_colour_fbo[i] = fbos[3 + i];
  }
  control.mf_chroma = textures[3];
  for (i = 0; i < 2; i++) { control.mf_nodes[i] = textures[7 + i]; control.mf_nodes_fbo[i] = fbos[6 + i]; control.mf_slot[i] = i; control.mf_have[i] = 0; }
  control.mf_spare = 2;
  control.mf_diff = textures[9]; control.mf_limits = textures[10]; control.mf_diff_fbo = fbos[8];
  control.mf_carry = textures[11]; control.mf_carry_fbo = fbos[9];
  control.mf_wide = textures[12]; control.mf_wide_fbo = fbos[10];
  glUseProgram(control.mf_program[MF_UPDATE]);
  glUniform4fv(40, 64, taps);
  control.frames_state = 1;
}
void set_lens_radius(float value) { control.lens_radius = value; }
void set_camera_view(U value) { control.camera_view = value; }
void set_debug_skip(U value) { control.debug_skip = value; }
void set_capture_only(U value) { control.capture_only = value ? 1 : 0; }
void set_pose_copy(U value) { control.pose_copy = value ? 1 : 0; }
/* Raw colour: colour matrix (3 rows of 4), output (tone curve's toe: depth, softness,
 * end; sharpening; colour strength r, g, b, -), white balance (mode 0 grey world / 1 fixed, smoothing) and fixed gains. */
void set_raw_params(const float *ccm, const float *out, const float *wbp, const float *wbm, const float *swap) {
  int i;
  for (i = 0; i < 12; i++) control.raw_ccm[i] = ccm[i];
  for (i = 0; i < 8; i++) control.raw_out[i] = out[i];
  for (i = 0; i < 4; i++) { control.raw_wbp[i] = wbp[i]; control.raw_wbm[i] = wbm[i]; }
  control.raw_swap[0] = swap[0]; control.raw_swap[1] = swap[1];
  touch();
}
/* Debug readback of one decode: targets get 3 x END_W*END_H*16 bytes (float
 * RGBA of BLUR_Y's output) and SRC_W*SRC_H bytes (the camera's luma as read). */
void request_dump(U eye, void *a, void *b, void *c, void *d) {
  if (eye > 1) return;
  lock();
  control.dump_target[0] = a; control.dump_target[1] = b;
  control.dump_target[2] = c; control.dump_target[3] = d;
  control.dump_done = 0; control.dump_error = 0;
  control.dump_eye = eye + 1;
  control.dirty[eye] = 1;
  pthread_cond_signal(worker_wake);
  unlock();
}
U dump_status(void) { return control.dump_done | (control.dump_error << 8); }
/* The next image of `eye` as RGBA8, width x height x 4 bytes into target, bottom row
 * first: our decoded image, or with `camera` the camera's own one. */
void request_shot(U eye, void *target, U width, U height, U camera) {
  if (eye > 1 || width < 1 || height < 1 || width > 8192 || height > 8192) return;
  lock();
  control.shot_w = width; control.shot_h = height; control.shot_camera = camera ? 1 : 0;
  control.shot_target = target; control.shot_done = 0; control.shot_raw = 0; control.shot_eye = eye + 1;
  control.dirty[eye] = 1;
  pthread_cond_signal(worker_wake);
  unlock();
}
/* Low byte: eye + 1 once done; bit 8: the image came from the raw frame. */
U shot_status(void) { return control.shot_done | (control.shot_raw << 8); }

void stats(Q *out) {
  int n;
  out[0] = control.enabled; out[1] = control.ready; out[2] = control.cleaned; out[3] = control.errors;
  out[4] = control.draws; out[5] = control.last_substitution;
  out[6] = control.decodes[0]; out[7] = control.decodes[1];
  out[8] = control.seen_count[0]; out[9] = control.seen_count[1];
  out[10] = control.gpu_count[0] ? control.gpu_ns_total[0] / control.gpu_count[0] : 0;
  out[11] = control.gpu_count[1] ? control.gpu_ns_total[1] / control.gpu_count[1] : 0;
  out[12] = control.gpu_ns_max[0]; out[13] = control.gpu_ns_max[1];
  Q total = control.decodes[0] + control.decodes[1];
  out[14] = total ? control.cpu_ns_total / total : 0; out[15] = control.cpu_ns_max;
  out[16] = control.valid[0]; out[17] = control.valid[1]; out[18] = control.owner_calls;
  out[19] = control.gl_errors; out[20] = control.decode_on;
  for (n = 0; n < 4; n++) out[21 + n] = control.pass_count ? control.pass_ns[n < 3 ? n : STAMPS - 2] / control.pass_count : 0;
  for (n = 0; n < 3; n++) out[44 + n] = control.pass_count ? control.pass_ns[3 + n] / control.pass_count : 0;
  out[25] = control.swaps[0]; out[26] = control.swaps[1];
  out[27] = control.worker_running; out[28] = control.worker_failed; out[29] = control.stale_textures;
  out[30] = control.pose_draws; out[31] = control.pose_missing;
  out[47] = control.frame_starts[0] | (control.unsplit_draws << 32);
  out[48] = control.pose_drift; control.pose_drift = 0;
  out[49] = (Q)(control.raw_gain[0] * 1000.0f) | ((Q)(control.raw_gain[1] * 1000.0f) << 32);
  out[50] = (Q)(control.raw_exposure[0] * 1e6f) | ((Q)(control.raw_exposure[1] * 1e6f) << 32);
  out[32] = control.raw_mode; out[33] = control.raw_connected; out[34] = control.raw_received;
  out[35] = control.raw_decodes[0]; out[36] = control.raw_decodes[1];
  out[37] = control.raw_unmapped; out[38] = control.raw_late; out[39] = control.raw_disagree;
  out[40] = control.raw_offline; out[41] = control.raw_connects;
  out[42] = control.vote_count[0]; out[43] = control.vote_count[1];
  out[51] = control.frames_state | (control.mf_pictures << 2);
}

/* ---- Worker thread: our own context, no compositor state to keep. ---- */

static void collect_timers(int eye) {
  int k, n;
  for (k = 0; k < 4; k++) {
    U bit = 1U << k, available = 0;
    Q t[STAMPS];
    const U *q = &control.queries[eye][k * STAMPS];
    if (!(control.query_pending[eye] & bit)) continue;
    glGetQueryObjectuiv(q[STAMPS - 1], 0x8867, &available);
    if (!available) continue;
    for (n = 0; n < STAMPS; n++) { t[n] = 0; glGetQueryObjectui64vEXT(q[n], 0x8866, &t[n]); }
    control.query_pending[eye] &= ~bit;
    if (t[STAMPS - 1] > t[0] && t[STAMPS - 1] - t[0] < 1000000000ULL) {
      Q spent = t[STAMPS - 1] - t[0];
      control.gpu_ns_total[eye] += spent; control.gpu_count[eye]++;
      if (spent > control.gpu_ns_max[eye]) control.gpu_ns_max[eye] = spent;
      for (n = 0; n < STAMPS - 1; n++) if (t[n + 1] >= t[n]) control.pass_ns[n] += t[n + 1] - t[n];
      control.pass_count++;
    }
  }
}
static void stamp(int eye, int timed, int n) {
  if (timed) glQueryCounterEXT(control.queries[eye][control.query_head[eye] * STAMPS + n], 0x8e28);
}
/* Every pass of more than a few rows draws in STRIPS bands, each flushed on its own:
 * the compositor's GPU work (higher priority) can only take over between draws, and
 * one long draw (RAWBIN, DEMOD: 1-1.5 ms) made it late, which showed as black
 * rectangles flickering over the view. */
/* The lens' picture is a circle about the image centre, radius 1776 of 4160 (measured
 * on both cameras); the corners stay black. Raw passes leave them out (control.lens),
 * after a first full round per output image that writes the black. */
/* Per-pixel detail only in the middle of the picture, SHARP_W of the width by
 * SHARP_STRIPS of the strips (colour_decode.js: SHARP, keep in step); towards the edge
 * of the lens one shader run covers 2x2 pixels. That is most of the GPU load saved:
 * everything at full rate kept the GPU at 99 % and heated the headset to its limit. */
#define SHARP_W 0.5f
#define SHARP_STRIPS 8
enum { ALL, SHARP_ONLY, SHARP_MIDDLE, EDGES };  /* EDGES: all but the middle */
static void draw_strips(int width, int height, int area) {
  int i;
  glEnable(0x0c11);
  for (i = 0; i < STRIPS; i++) {
    int y0 = height * i / STRIPS, y1 = height * (i + 1) / STRIPS, left = 0;
    if (control.lens) {
      float a = (float)y0 / height - 0.5f, b = 0.5f - (float)y1 / height, near = a > b ? a : b;
      near = near > 0.0f ? near * SRC_H : 0.0f;
      float square = control.lens_radius * control.lens_radius - near * near, half = control.lens_radius;
      int k;
      if (square <= 0.0f) continue;
      for (k = 0; k < 5; k++) half = 0.5f * (half + square / half);  /* its root (no libm here) */
      left = (int)((0.5f - half / SRC_W) * width);
      if (left < 0) left = 0;
    }
    if (area == ALL) {
      glScissor(left, y0, width - 2 * left, y1 - y0);
      glDrawArrays(4, 0, 3);
    } else {
      int middle = i >= (STRIPS - SHARP_STRIPS) / 2 && i < (STRIPS + SHARP_STRIPS) / 2;
      int x0 = (int)(width * (0.5f - SHARP_W / 2.0f)) & ~1, x1 = width - x0;
      if ((area == SHARP_MIDDLE || area == EDGES) && !(control.debug_skip & 8)) {
        if (area == SHARP_MIDDLE && control.shading_rate && !(control.debug_skip & 4) && control.camera_detail <= 0.0f) glShadingRateQCOM(0x96a9);  /* 2x2 */
        glScissor(left, y0, (middle ? x0 : width - left) - left, y1 - y0);
        glDrawArrays(4, 0, 3);
        if (middle) {
          glScissor(x1, y0, width - left - x1, y1 - y0);
          glDrawArrays(4, 0, 3);
        }
        if (control.shading_rate) glShadingRateQCOM(0x96a6);  /* 1x1 */
      }
      if (middle && area != EDGES && !(area == SHARP_MIDDLE && (control.debug_skip & 16))) {
        glScissor(x0, y0, x1 - x0, y1 - y0);
        glDrawArrays(4, 0, 3);
      }
    }
    glFlush();
  }
  glDisable(0x0c11);
}
static void pass_area(U fbo, U program, int width, int height, int area) {
  glBindFramebuffer(0x8ca9, fbo);
  glViewport(0, 0, width, height);
  glUseProgram(program);
  if (height < 64) { glDrawArrays(4, 0, 3); return; }
  draw_strips(width, height, area);
}
static void pass(U fbo, U program, int width, int height) { pass_area(fbo, program, width, height, ALL); }
static void bind_units(const U *textures) {
  int i;
  for (i = 0; i < 3; i++) { glActiveTexture(0x84cc + i); glBindTexture(0x0de1, textures[i]); }
}
static void read_dump(void) {
  int i;
  glPixelStorei(0x0d05, 1);
  glBindFramebuffer(0x8ca8, control.fbo_feat);
  for (i = 0; i < 3; i++) {
    glReadBuffer(0x8ce0 + i);
    glReadPixels(0, 0, END_W, END_H, 0x1908, 0x1406, control.dump_target[i]);
  }
  glBindFramebuffer(0x8ca8, control.fbo_dump);
  glReadBuffer(0x8ce0);
  glReadPixels(0, 0, SRC_W / 4, SRC_H, 0x1908, 0x1401, control.dump_target[3]);
  glBindFramebuffer(0x8ca8, 0);
}

/* ---- Raw colour: frame sets from the helper, and which raw frame a texture shows ---- */

static void raw_drop(void) {
  if (control.raw_connected) { control.raw_connected = 0; raw_release(); }
  control.raw_next_try = now_ms() + 1000;
}
/* Take every frame set waiting on the socket into the ring. */
static void raw_poll(void) {
  RawFrame f;
  while (control.raw_connected) {
    long n = recv(control.raw_socket, &f, sizeof f, 0x40 /* MSG_DONTWAIT */);
    if (n < 0) {
      int e = *__errno();
      if (e != 11 /* EAGAIN */ && e != 4 /* EINTR */) raw_drop();
      return;
    }
    if (n == 0) { raw_drop(); return; }
    if (n != (long)sizeof f || f.magic != RAW_MAGIC_FRAME) continue;
    control.raw_ring[control.raw_received % RAW_RING] = f;
    control.raw_received++;
  }
}
static void raw_wait(int ms) {
  struct { int fd; short events, revents; } p;
  if (!control.raw_connected) return;
  p.fd = control.raw_socket; p.events = 1; p.revents = 0;
  poll(&p, 1, ms);
  raw_poll();
}
static const RawFrame *raw_newest(void) {
  return control.raw_received ? &control.raw_ring[(control.raw_received - 1) % RAW_RING] : 0;
}
/* The raw view to colour `texture` (camera slot `slot`, shown since `shown`)
 * with, or 0. With `vote`, the texture's first appearance also counts as a vote
 * for the YUV index of the newest frame set published before it. */
static U raw_select(U slot, U texture, Q shown, int vote) {
  Q received, k, count;
  int t, i, best = -1, second = 0, found = -1;
  const RawFrame *newest, *timed = 0;
  if (slot > 1 || !control.raw_connected) { control.raw_offline++; return 0; }
  raw_poll();
  /* Frame sets come every 40 ms; the one of this texture's capture is usually in already. */
  newest = raw_newest();
  if (!newest || newest->publish_ns + 25000000ULL < shown) { raw_wait(15); newest = raw_newest(); }
  if (!control.raw_connected) { control.raw_offline++; return 0; }
  received = control.raw_received;
  count = received < RAW_RING ? received : RAW_RING;
  for (k = 0; k < count; k++) {
    const RawFrame *f = &control.raw_ring[(received - 1 - k) % RAW_RING];
    if (f->publish_ns <= shown) { if (shown - f->publish_ns < 45000000ULL) timed = f; break; }
  }
  for (t = 0; t < (int)control.vote_count[slot] && control.vote_tex[slot][t] != texture; t++) {}
  if (t == (int)control.vote_count[slot]) {
    if (t >= VOTE_TEXTURES) { control.raw_unmapped++; return 0; }
    control.vote_tex[slot][t] = texture;
    for (i = 0; i < VOTE_INDICES; i++) control.votes[slot][t][i] = 0;
    control.vote_count[slot]++;
  }
  U *v = control.votes[slot][t];
  if (vote && timed && timed->cam[slot].yuv >= 0 && timed->cam[slot].yuv < VOTE_INDICES) {
    v[timed->cam[slot].yuv]++;
    if (v[timed->cam[slot].yuv] >= 64) for (i = 0; i < VOTE_INDICES; i++) v[i] >>= 1;
  }
  for (i = 0; i < VOTE_INDICES; i++) {
    if (best < 0 || v[i] > v[best]) { if (best >= 0 && (int)v[best] > second) second = v[best]; best = i; }
    else if ((int)v[i] > second) second = v[i];
  }
  if (best < 0 || v[best] < 3 || (int)v[best] < 2 * second) { control.raw_unmapped++; return 0; }
  if (vote && timed && timed->cam[slot].yuv != best) control.raw_disagree++;
  /* The newest frame set with that YUV index is this texture's capture. */
  for (k = 0; k < count; k++) {
    const RawFrame *f = &control.raw_ring[(received - 1 - k) % RAW_RING];
    if (f->cam[slot].yuv == best) {
      long long age = (long long)(shown - f->publish_ns);
      if (age > -5000000LL && age < 120000000LL) found = f->cam[slot].raw;
      break;
    }
  }
  if (found < 0 || found >= (int)control.raw_per_camera) { control.raw_late++; return 0; }
  return control.raw_tex[slot][found];
}
static void bind_2d(U unit, U texture) {
  glActiveTexture(0x84c0 + unit);
  glBindTexture(0x0de1, texture);
}
/* Raw colour from one raw frame up to the smooth colour (unit 6) and the brightness
 * (unit 9), which the output pass combines. Stages: colour_decode.js. */
/* Setting a uniform the shader leaves out is a GL error here: strength < 0 and
 * matrix 0 say this pass has none. */
static void raw_uniforms(int eye, float strength, int matrix) {
  /* A raw pixel's noise, measured at gain 17.7: 4.25 counts dark, variance 2.94 counts
   * per count of light; of 959 counts. It follows the sensor gain. */
  float g = control.raw_gain[eye];
  if (!(g >= 0.5f && g <= 256.0f)) g = 17.7f;
  g /= 17.7f;
  glUniform2f(24, 1.96e-5f * g * g + 3e-7f, 3.06e-3f * g);
  if (strength >= 0.0f) glUniform1f(25, strength > 0.3f ? strength : 0.3f);
  if (matrix) glUniform4fv(26, 3, control.raw_ccm);
}
static void raw_pass(int eye, float strength, U program, U fbo, int width, int height) {
  glUseProgram(control.programs[program]);
  raw_uniforms(eye, strength, 0);
  pass(fbo, control.programs[program], width, height);
}
/* The sensor's gain and exposure for this raw view; returns its raw_swap. */
static float raw_sensor(int eye, U raw) {
  const RawFrame *newest = raw_newest();
  float swap = 0.0f;
  int s, k;
  for (s = 0; s < 2; s++)
    for (k = 0; k < RAW_PER_CAMERA; k++)
      if (control.raw_tex[s][k] == raw) {
        swap = control.raw_swap[s];
        if (newest && newest->cam[s].gain > 0.0f) {
          control.raw_gain[eye] = newest->cam[s].gain;
          control.raw_exposure[eye] = newest->cam[s].exposure;
        }
      }
  return swap;
}
/* A small image in one draw, only what the middle (AREA) needs: two motion values or one wide mean more each way. */
static void whole(U fbo, int width, int height) {
  glBindFramebuffer(0x8ca9, fbo);
  glViewport(0, 0, width, height);
  glEnable(0x0c11);
  if (width == NODES_W) glScissor(34, 16, 78, 78);
  else glScissor(8, 3, 21, 21);
  glDrawArrays(4, 0, 3);
  glDisable(0x0c11);
}
/* Colour from several frames: this eye's colour moved to where the scene is now and
 * corrected with this raw frame (its groups on unit 7, the camera's image on 15). Leaves
 * the chroma to show on unit 12. */
static void frames_passes(int eye, float swap, int timed) {
  U slot = control.mf_spare, old = control.mf_slot[eye];
  Q now = now_ns();
  int have = control.mf_have[eye] && now - control.mf_time[eye] < 300000000ULL, level, k = 0;
  float gain = control.raw_gain[eye], root = 1.0f;
  if (!(gain >= 0.5f && gain <= 256.0f)) gain = 17.7f;
  for (level = 0; level < 6; level++) root = 0.5f * (root + gain / 6.8f / root);
  float balance[4] = {swap > 0.5f ? 2.0f : 1.8f, 1.0f, 1.0f, swap > 0.5f ? 1.8f : 2.0f};
  float trusting[4] = {have ? 1.0f : 0.0f, 0.0068f * gain, 0.8f, 0.0f}, slack[4] = {0.8f, 0.2f, 0.004f * root, 0.0f};
  float g = gain / 17.7f, look[4] = {swap > 0.5f ? 1.0f : 0.0f, 0.2f * (1.96e-5f * g * g + 3e-7f), 0.2f * 3.06e-3f * g, 0.0f};
  const U *program = control.mf_program;
  glUseProgram(program[MF_GREY]);
  glUniform4fv(28, 1, balance);
  pass(control.mf_grey_fbo[slot], program[MF_GREY], BIN_W, BIN_H);
  bind_2d(0, control.mf_grey[slot]);
  glGenerateMipmap(0x0de1);
  if (have) {
    bind_2d(1, control.mf_grey[old]);
    glUseProgram(program[MF_MOTION]);
    for (level = 4; level >= 0; level--) {
      float stage[4] = {(float)level, level == 4 ? 0.0f : 1.0f, 0.0f, 0.0f};
      glUniform4fv(29, 1, stage);
      bind_2d(2, control.mf_nodes[1 - k]);
      whole(control.mf_nodes_fbo[k], NODES_W, NODES_H);
      k = 1 - k;
    }
    bind_2d(2, control.mf_nodes[1 - k]);
    glUseProgram(program[MF_SMOOTH]);
    whole(control.mf_nodes_fbo[k], NODES_W, NODES_H);
    bind_2d(2, control.mf_nodes[k]);
    glUseProgram(program[MF_DIFF]);
    glUniform4fv(28, 1, balance);
    glUniform4fv(29, 1, slack);
    glBindFramebuffer(0x8ca9, control.mf_diff_fbo);
    glViewport(0, 0, BIN_W / 2, BIN_H / 2);
    glEnable(0x0c11); glScissor(145, 72, 292, 293); glDrawArrays(4, 0, 3); glDisable(0x0c11);
    bind_2d(3, control.mf_diff);
  } else { bind_2d(2, control.mf_nodes[0]); bind_2d(3, control.mf_diff); }
  stamp(eye, timed, 4);
  bind_2d(4, control.mf_limits);
  bind_2d(5, control.mf_colour[old]);
  glUseProgram(program[MF_CARRY]);
  glUniform4fv(28, 1, balance);
  glUniform4fv(29, 1, trusting);
  pass_area(control.mf_carry_fbo, program[MF_CARRY], GROUP_W, GROUP_H, SHARP_ONLY);
  stamp(eye, timed, 5);
  bind_2d(6, control.mf_carry);
  glUseProgram(program[MF_UPDATE]);
  glUniform4fv(30, 1, look);
  pass_area(control.mf_colour_fbo[slot], program[MF_UPDATE], GROUP_W, GROUP_H, SHARP_ONLY);
  bind_2d(12, control.mf_chroma);
  glUseProgram(program[MF_WIDE]);
  whole(control.mf_wide_fbo, 37, 28);
  bind_2d(13, control.mf_wide);
  stamp(eye, timed, 6);
  control.mf_slot[eye] = slot; control.mf_spare = old;
  control.mf_have[eye] = 1; control.mf_time[eye] = now;
  control.mf_pictures++;
}
/* Chip colour: the raw frame's fine detail (unit 9), and how much of it is noise with
 * the smoothed chroma (11). Without a raw frame (0) only the chroma. */
static int chip_passes(int eye, U raw, int timed) {
  float mixing[4] = {0.0f, 0.0f, 0.0f, control.chroma_lod};
  mixing[0] = raw && control.chip_detail > 0.0f ? 1.0f : 0.0f;   /* the raw frame's brightness is there */
  mixing[1] = 1.6f + 75.0f * control.denoise;
  mixing[2] = control.chip_texture;
  int i, frames;
  float swap = 0.0f;
  if (raw) swap = raw_sensor(eye, raw);
  if (!control.frames && control.frames_state == 1) { frames_free(); control.frames_state = 0; }
  if (control.frames && raw && !control.grey && !control.frames_state) {
    frames_make();
    if (control.frames_state != 1) control.frames_state = 2;
  }
  frames = control.frames && raw && !control.grey && control.frames_state == 1;
  if (raw && (control.chip_detail > 0.0f || frames)) {
    bind_2d(10, raw);
    pass(control.fbo_bin2, control.programs[P_CHIPBIN], BIN_W, BIN_H);
    stamp(eye, timed, 1);
    bind_2d(7, control.tex_bin2);
    pass(control.fbo_detail, control.programs[P_CHIPDETAIL], BIN_W, RAW_H);
    stamp(eye, timed, 2);
  } else { stamp(eye, timed, 1); stamp(eye, timed, 2); }
  bind_2d(7, control.tex_bin2);
  bind_2d(9, control.tex_detail);
  if (control.grey) {
    for (i = 3; i < STAMPS - 1; i++) stamp(eye, timed, i);
    return 0;
  }
  glUseProgram(control.programs[P_CHIPENERGY]);
  glUniform4fv(30, 1, mixing);
  raw_pass(eye, -1.0f, P_CHIPENERGY, control.fbo_energy, BIN_W, BIN_H);
  bind_2d(11, control.tex_energy);
  if (frames) { stamp(eye, timed, 3); frames_passes(eye, swap, timed); return 1; }
  for (i = 3; i < STAMPS - 1; i++) stamp(eye, timed, i);
  return 0;
}
static void raw_passes(int eye, U raw, int timed) {
  U front = control.wb_front;
  float swap = raw_sensor(eye, raw), chroma = control.chroma_lod * 1.25f, luma = control.denoise * 156.0f;
  bind_2d(10, raw);
  pass(control.fbo_bin2, control.programs[P_BIN2], BIN_W, BIN_H);
  stamp(eye, timed, 1);
  bind_2d(7, control.tex_bin2);
  glUseProgram(control.programs[P_CELLS]);
  glUniform1f(29, swap);
  pass(control.fbo_cells, control.programs[P_CELLS], BIN_W, BIN_H);
  bind_2d(9, control.tex_cells);
  if (control.raw_wb_tick++ % WB_EVERY == 0) {
    glGenerateMipmap(0x0de1);
    bind_2d(8, control.tex_wb[front]);
    glUseProgram(control.programs[P_WB]);
    glUniform4fv(control.locations[L_WBP], 1, control.raw_wbp);
    glUniform4fv(control.locations[L_WBM], 1, control.raw_wbm);
    pass(control.fbo_wb[1 - front], control.programs[P_WB], 1, 1);
    control.wb_front = front = 1 - front;
  }
  bind_2d(8, control.tex_wb[front]);
  stamp(eye, timed, 2);
  glUseProgram(control.programs[P_GUIDE]);
  glUniform1f(29, swap);
  pass(control.fbo_guide, control.programs[P_GUIDE], BIN_W, BIN_H);
  stamp(eye, timed, 3);
  if (control.chroma_lod > 0.0f) {
    bind_2d(9, control.tex_guide);
    raw_pass(eye, chroma, P_SMOOTH1, control.fbo_smooth[0], BIN_W, BIN_H);
    bind_2d(9, control.tex_smooth[0]);
    raw_pass(eye, chroma, P_SMOOTH2, control.fbo_smooth[1], BIN_W, BIN_H);
  }
  stamp(eye, timed, 4);
  bind_2d(6, control.chroma_lod > 0.0f ? control.tex_smooth[1] : control.tex_guide);
  if (control.camera_detail > 0.0f) {
    bind_2d(4, control.tex_curve);
    glUseProgram(control.programs[P_BASE]);
    glUniform1f(29, swap);
    glUniform4fv(26, 3, control.raw_ccm);
    float strengths[4] = {control.raw_out[4], control.raw_out[5], control.raw_out[6], control.brightness};
    glUniform4fv(31, 1, strengths);
    float g = control.raw_gain[eye], root = 4.0f;
    int n;
    if (!(g >= 0.5f && g <= 256.0f)) g = 17.7f;
    for (n = 0; n < 6; n++) root = 0.5f * (root + g / root);
    float mixing[4] = {0.0f, 0.0f, 0.0f, 0.002f * root * control.chroma_lod};
    glUniform4fv(30, 1, mixing);
    pass(control.fbo_base, control.programs[P_BASE], BIN_W, BIN_H);
    bind_2d(12, control.tex_base);
    glGenerateMipmap(0x0de1);
    bind_2d(13, control.tex_dots);
    glGenerateMipmap(0x0de1);
    stamp(eye, timed, 5);
    stamp(eye, timed, 6);
    return;
  }
  glUseProgram(control.programs[P_LUMA]);
  glUniform1f(29, swap);
  pass(control.fbo_luma, control.programs[P_LUMA], GROUP_W, GROUP_H);
  bind_2d(9, control.tex_luma);
  stamp(eye, timed, 5);
  glUseProgram(control.programs[P_STATS]);
  raw_uniforms(eye, luma, 0);
  if (!(control.debug_skip & 64))
    pass_area(control.fbo_stats, control.programs[P_STATS], BIN_W, BIN_H, luma > 0.3f ? ALL : SHARP_ONLY);
  bind_2d(11, control.tex_stats);
  glUseProgram(control.programs[P_PIXELS]);
  glUniform1f(29, swap);
  if (!(control.debug_skip & 32)) pass_area(control.fbo_pixels, control.programs[P_PIXELS], RAW_W, RAW_H, SHARP_ONLY);
  bind_2d(7, control.tex_pixels);
  bind_2d(4, control.tex_curve);
  stamp(eye, timed, 6);
}

/* Read `texture` (external), scaled to shot_w x shot_h, into the shot target in tiles
 * of up to SHOT_W x SHOT_H. */
static void take_shot(U texture) {
  U width = control.shot_w ? control.shot_w : SHOT_W, height = control.shot_h ? control.shot_h : SHOT_H, x, y;
  float tile[4];
  glActiveTexture(0x84c7);
  glBindTexture(0x8d65, texture);
  glUseProgram(control.programs[P_SHOT]);
  glPixelStorei(0x0d05, 1);
  glPixelStorei(0x0d02, (int)width);  /* GL_PACK_ROW_LENGTH */
  for (y = 0; y < height; y += SHOT_H)
    for (x = 0; x < width; x += SHOT_W) {
      U w = width - x < SHOT_W ? width - x : SHOT_W, h = height - y < SHOT_H ? height - y : SHOT_H;
      tile[0] = (float)x; tile[1] = (float)y; tile[2] = (float)width; tile[3] = (float)height;
      glUseProgram(control.programs[P_SHOT]);
      glUniform4fv(0, 1, tile);
      pass(control.fbo_shot, control.programs[P_SHOT], SHOT_W, SHOT_H);
      glBindFramebuffer(0x8ca8, control.fbo_shot);
      glReadBuffer(0x8ce0);
      glReadPixels(0, 0, (int)w, (int)h, 0x1908, 0x1401,
                   (unsigned char *)control.shot_target + ((Q)y * width + x) * 4);
      glBindFramebuffer(0x8ca8, 0);
    }
  glPixelStorei(0x0d02, 0);
}

/* Decode one camera frame into image `index` of `eye`, its colour from the raw
 * view `raw` if not 0. Returns 1 on success. */
static int decode(int eye, U camera, U index, int dump, U raw) {
  Q started = now_ns();
  int i, timed = control.timers && !(control.query_pending[eye] & (1U << control.query_head[eye]));
  if (control.timers) collect_timers(eye);
  glActiveTexture(0x84cb);
  glBindTexture(0x0de1, control.tex_phases);
  glActiveTexture(0x84cf);
  glBindTexture(0x8d65, camera);
  stamp(eye, timed, 0);
  if (!control.decode_on) raw = 0;
  int chip = control.chip && control.decode_on;  /* without a raw frame: the camera's image as it is */
  control.lens = (raw || chip) && control.lens_painted[eye][index];
  int frames = chip ? chip_passes(eye, raw, timed) : 0;
  if (chip) {}
  else if (raw) raw_passes(eye, raw, timed);
  else if (control.decode_on && !chip) {
    pass(control.fbo_demod, control.programs[P_DEMOD], END_W, END_H);
    stamp(eye, timed, 1);
    bind_units(control.tex_demod);
    pass(control.fbo_blur, control.programs[P_BLUR_X], END_W, END_H);
    stamp(eye, timed, 2);
    bind_units(control.tex_blur);
    glUseProgram(control.programs[P_BLUR_Y]);
    glUniform4fv(control.locations[L_AXES], 2, control.axes[eye]);
    glUniform4fv(control.locations[L_MODEL], 3, control.model);
    glUniform4fv(control.locations[L_FADE], 1, control.fade);
    glUniform4fv(control.locations[L_EXTRA], 1, control.extra);
    glUniform4fv(control.locations[L_SAT], 4, control.sat);
    pass(control.fbo_feat, control.programs[P_BLUR_Y], END_W, END_H);
    stamp(eye, timed, 3);
    bind_units(control.tex_feat);
    if (control.denoise > 0.0f || control.temporal[0] > 0.0f) {
      /* Denoiser: half-size luma on unit 6; the output pass keeps only the larger
       * deviations from it (edges, detail) and drops the small ones (noise). */
      pass(control.fbo_low, control.programs[P_LUMHALF], SRC_W / 2, SRC_H / 2);
      glActiveTexture(0x84c6);
      glBindTexture(0x0de1, control.tex_low);
    }
  } else if (!chip) for (i = 1; i < 4; i++) stamp(eye, timed, i);
  if (!raw && !chip) for (i = 4; i < STAMPS - 1; i++) stamp(eye, timed, i);
  {
    float mode[4];
    mode[0] = control.decode_on ? 1.0f : 0.0f; mode[1] = control.brightness; mode[2] = control.denoise; mode[3] = control.chroma_lod;
    float temporal[4];
    temporal[0] = control.temporal[0]; temporal[1] = 0.0f; temporal[2] = control.temporal[2]; temporal[3] = control.temporal[3];
    /* Temporal denoiser: where the picture holds still, blend in the image shown now
     * (the other one of this eye's two; the compositor only reads it). */
    if (temporal[0] > 0.0f && control.valid[eye] && control.front[eye] != index) {
      glActiveTexture(0x84c5);
      glBindTexture(0x8d65, control.tex_out[eye][control.front[eye]]);
      temporal[1] = 1.0f;
    }
    int out_w = control.out_w ? (int)control.out_w : SRC_W, out_h = control.out_h ? (int)control.out_h : SRC_H;
    glBindFramebuffer(0x8ca9, control.fbo_out[eye][index]);
    glViewport(0, 0, out_w, out_h);
    if (chip && control.grey) {
      float mixing[4] = {raw ? control.chip_detail : 0.0f, 1.5f * control.chip_texture, control.brightness, 0.0f};
      temporal[1] = 0.0f;  /* no temporal denoiser here */
      glUseProgram(control.programs[P_OUTGREY]);
      glUniform4fv(30, 1, mixing);
    } else if (chip) {
      float mixing[4] = {raw ? control.chip_detail : 0.0f, 1.6f + 75.0f * control.denoise, control.brightness, raw ? control.chip_edges : 0.0f};
      if (frames) temporal[1] = 0.0f;  /* no temporal denoiser here either */
      glUseProgram(frames ? control.mf_program[MF_OUT] : control.programs[temporal[1] > 0.5f ? P_OUTCHIP : P_OUTCHIP_PLAIN]);
      glUniform4fv(30, 1, mixing);
    } else if (raw && control.camera_detail > 0.0f) {
      /* Pink noise, about 0.02 of brightness at gain 60, goes with the root of the gain. */
      float g = control.raw_gain[eye], root = 4.0f, mixing[4];
      if (!(g >= 0.5f && g <= 256.0f)) g = 17.7f;
      for (i = 0; i < 6; i++) root = 0.5f * (root + g / root);
      mixing[0] = control.camera_detail; mixing[1] = 0.0026f * root * control.denoise * 62.5f;
      mixing[2] = control.remove_dots ? 1.0f : 0.0f; mixing[3] = 0.0f;
      glUseProgram(control.programs[temporal[1] > 0.5f ? P_OUTMIX : P_OUTMIX_PLAIN]);
      glUniform4fv(30, 1, mixing);
    } else if (raw) {
      glUseProgram(control.programs[temporal[1] > 0.5f ? P_OUTRAW : P_OUTRAW_PLAIN]);
      float strengths[4] = {control.raw_out[4], control.raw_out[5], control.raw_out[6], control.brightness};
      glUniform4fv(26, 3, control.raw_ccm);
      /* Less sharpening in dim light: single pixels are mostly noise at a high sensor gain. */
      float g = control.raw_gain[eye] / 17.7f, sharpening[4] = {control.denoise > 0.0f ? 1.0f : 0.0f, 0.0f, 0.0f, control.raw_out[3]};
      if (g > 1.0f && g <= 16.0f) sharpening[3] /= 0.5f + 0.5f * g;
      glUniform4fv(30, 1, sharpening);
      glUniform4fv(31, 1, strengths);
    } else {
      glUseProgram(control.programs[P_OUTPUT]);
      glUniform4fv(control.locations[L_MODE], 1, mode);
    }
    if ((!raw && !chip) || temporal[1] > 0.5f) glUniform4fv(20, 1, temporal);
    draw_strips(out_w, out_h, frames ? SHARP_ONLY : raw && !chip ? SHARP_MIDDLE : ALL);
    if (frames) {
      float mixing[4] = {control.chip_detail, 1.6f + 75.0f * control.denoise, control.brightness, control.chip_edges};
      glUseProgram(control.programs[P_OUTCHIP_PLAIN]);
      glUniform4fv(30, 1, mixing);
      draw_strips(out_w, out_h, EDGES);
    }
    control.lens_painted[eye][index] = raw || chip ? 1 : 0;
  }
  control.lens = 0;
  if (timed) {
    stamp(eye, timed, STAMPS - 1);
    control.query_pending[eye] |= 1U << control.query_head[eye];
    control.query_head[eye] = (control.query_head[eye] + 1) & 3;
  }
  if (dump && control.decode_on) {
    pass(control.fbo_dump, control.programs[P_DUMP], SRC_W / 4, SRC_H);
    read_dump();
    control.dump_error = glGetError() != 0;
    control.dump_done = eye + 1;
  }
  if (control.shot_eye == (U)eye + 1 && control.shot_target && !control.shot_camera) {
    take_shot(control.tex_out[eye][index]);
    control.shot_raw = raw ? 1 : 0;
    control.shot_eye = 0;
    control.shot_done = eye + 1;
  }
  if (glGetError() != 0) { control.gl_errors++; return 0; }
  control.decodes[eye]++;
  if (raw) control.raw_decodes[eye]++;
  Q spent = now_ns() - started;
  control.cpu_ns_total += spent;
  if (spent > control.cpu_ns_max) control.cpu_ns_max = spent;
  return 1;
}

static void *worker_main(void *unused) {
  (void)unused;
  if (!eglMakeCurrent(control.display, 0, 0, control.context)) { control.worker_failed = 1; control.worker_done = 1; return 0; }
  initialize_resources();
  if (!control.ready) control.worker_failed = 1;
  lock();
  while (!control.quit && control.ready) {
    int eye, work = -1;
    if (control.raw_mode && !control.raw_connected && now_ms() >= control.raw_next_try) {
      unlock();
      raw_connect();
      if (!control.raw_connected) control.raw_next_try = now_ms() + 1000;
      lock();
      continue;
    }
    for (eye = 0; eye < 2 && work < 0; eye++)
      if ((control.request[eye] || control.dirty[eye]) && !control.published[eye] && control.last_camera[eye]) work = eye;
    if (work < 0) {
      Clock deadline; clock_gettime(0, &deadline);
      deadline.nsec += 100000000L;
      if (deadline.nsec >= 1000000000L) { deadline.sec++; deadline.nsec -= 1000000000L; }
      pthread_cond_timedwait(worker_wake, worker_lock, &deadline);
      continue;
    }
    int fresh = control.request[work] != 0;
    U camera = fresh ? control.request[work] : control.last_camera[work];
    U slot = control.request_slot[work];
    Q shown = control.request_ns[work];
    U index = control.valid[work] ? 1 - control.front[work] : 0;
    void *release = control.release_fence[work][index];
    int dump = control.dump_eye == (U)work + 1;
    control.release_fence[work][index] = 0;
    control.request[work] = 0;
    control.dirty[work] = 0;
    if (dump) control.dump_eye = 0;
    unlock();
    /* The compositor may still read the image we are about to overwrite. */
    if (release) { glWaitSync(release, 0, 0xffffffffffffffffULL); glDeleteSync(release); }
    int ok = 0, alive = glIsTexture(camera);
    if (control.shot_camera && control.shot_eye == (U)work + 1 && control.shot_target && alive) {
      take_shot(camera);
      control.shot_eye = 0;
      control.shot_done = work + 1;
    }
    if (control.capture_only) {
      /* Normal colour mode (pictures only): nothing is decoded or published. */
      if (!alive) control.stale_textures++;
      if (glGetError() != 0) control.gl_errors++;
      glFlush();
      lock();
      continue;
    }
    U raw = alive && control.raw_mode ? raw_select(slot, camera, shown, fresh) : 0;
    if (alive) ok = decode(work, camera, index, dump, raw);
    else control.stale_textures++;
    void *fence = ok ? glFenceSync(0x9117, 0) : 0;
    glFlush();
    lock();
    if (ok && fence) {
      control.publish_fence[work] = fence;
      control.published_index[work] = index;
      control.published_camera[work] = camera;
      control.published[work] = 1;
    } else if (fence) glDeleteSync(fence);
    if (!ok && alive) { control.worker_failed = 1; break; }
  }
  /* Fences the compositor never consumed belong to us now. */
  {
    int e, k;
    for (e = 0; e < 2; e++) {
      if (control.publish_fence[e]) { glDeleteSync(control.publish_fence[e]); control.publish_fence[e] = 0; }
      control.published[e] = 0;
      for (k = 0; k < 2; k++) if (control.release_fence[e][k]) { glDeleteSync(control.release_fence[e][k]); control.release_fence[e][k] = 0; }
    }
    for (k = 0; k < POSE_SLOTS / 128; k++) if (control.pose_fences[k]) { glDeleteSync(control.pose_fences[k]); control.pose_fences[k] = 0; }
  }
  unlock();
  raw_drop();
  release_resources();
  eglMakeCurrent(control.display, 0, 0, 0);
  control.worker_done = 1;
  return 0;
}

int start_worker(void *display, void *context) {
  control.display = display; control.context = context;
  control.quit = 0; control.worker_done = 0;
  if (pthread_create(&control.thread, 0, worker_main, 0) != 0) return 0;
  control.worker_running = 1;
  return 1;
}
/* Joins the worker; it releases its GL objects in its own context first. The
 * hook stops substituting first (enabled = 0), so no draw binds our images. */
void stop_worker(void) {
  if (!control.worker_running) return;
  control.enabled = 0;
  lock(); control.quit = 1; pthread_cond_signal(worker_wake); unlock();
  pthread_join(control.thread, 0);
  control.worker_running = 0;
}
U worker_done(void) { return control.worker_done; }

/* ---- Compositor draw hook. ---- */

/* The four camera pose fields at the offsets the copy relies on, in the block bound at 0. */
static int validate_pose_layout(U program) {
  const char *names[] = {"ColorCameraTopRowRotationQuaternion", "ColorCameraTopRowTranslation",
      "ColorCameraBottomRowRotationQuaternion", "ColorCameraBottomRowTranslation"};
  U indices[4]; int offsets[4], blocks[4], binding = -1, size = 0, i;
  glGetUniformIndices(program, 4, names, indices);
  for (i = 0; i < 4; i++) if (indices[i] == 0xffffffffU) return 0;
  glGetActiveUniformsiv(program, 4, indices, 0x8a3b, offsets);
  glGetActiveUniformsiv(program, 4, indices, 0x8a3a, blocks);
  for (i = 0; i < 4; i++) if (offsets[i] != 2912 + i * 16 || blocks[i] != blocks[0] || blocks[i] < 0) return 0;
  glGetActiveUniformBlockiv(program, blocks[0], 0x8a3f, &binding);
  glGetActiveUniformBlockiv(program, blocks[0], 0x8a40, &size);
  return binding == 0 && size == BLOCK_BYTES;
}

/* The block bound at 0 for this draw, through the compositor's own mapping
 * (read only; looked up per draw, a buffer name can be reallocated). */
static unsigned char *bound_block(Invocation *call) {
  unsigned char *pointer = 0;
  int capacity = 0, flags = 0;
  call->ubo = 0; call->ubo_start = 0; call->ubo_size = 0;
  glGetIntegeri_v(0x8a28, 0, &call->ubo);
  glGetInteger64i_v(0x8a29, 0, &call->ubo_start);
  glGetInteger64i_v(0x8a2a, 0, &call->ubo_size);
  if (!call->ubo || call->ubo_size != BLOCK_BYTES || call->ubo_start < 0) return 0;
  call->generic_ubo = integer(0x8a28);
  glBindBuffer(0x8a11, call->ubo);
  glGetBufferPointerv(0x8a11, 0x88bd, (void **)&pointer);
  glGetBufferParameteriv(0x8a11, 0x8764, &capacity);
  glGetBufferParameteriv(0x8a11, 0x911f, &flags);
  glBindBuffer(0x8a11, call->generic_ubo);
  if (!pointer || (flags & 0xc0) != 0xc0 || call->ubo_start + BLOCK_BYTES > capacity) return 0;
  return pointer + call->ubo_start;
}

static PoseEntry *pose_entry(int eye, U texture, int create) {
  U i;
  for (i = 0; i < control.pose_count[eye]; i++) if (control.poses[eye][i].texture == texture) return &control.poses[eye][i];
  if (!create || control.pose_count[eye] >= 32) return 0;
  PoseEntry *entry = &control.poses[eye][control.pose_count[eye]++];
  entry->texture = texture;
  return entry;
}

/* Bind a copy of the block with `pose` in the camera fields for this draw. */
static int bind_pose_copy(Invocation *call, const unsigned char *block, const PoseEntry *pose) {
  U slot = control.pose_next, group = slot >> 7, i;
  if (!control.pose_mapping) return 0;
  if (!(slot & 127) && control.pose_fences[group]) {
    U result = glClientWaitSync(control.pose_fences[group], 0, 0);
    if (result != 0x911a && result != 0x911c) return 0; /* the GPU still reads that part: skip */
    glDeleteSync(control.pose_fences[group]); control.pose_fences[group] = 0;
  }
  unsigned char *target = control.pose_mapping + (long)control.pose_stride * slot;
  for (i = 0; i < BLOCK_BYTES / 8; i++) ((Q *)target)[i] = ((const Q *)block)[i];
  for (i = 0; i < POSE_FIELDS; i++) *(float *)(target + pose_offsets[i]) = pose->fields[i];
  control.pose_next = (slot + 1) & (POSE_SLOTS - 1);
  glBindBufferRange(0x8a11, 0, control.pose_buffer, (long)control.pose_stride * slot, BLOCK_BYTES);
  glBindBuffer(0x8a11, call->generic_ubo);
  if ((slot & 127) == 127) call->fence_block = (int)group;
  call->ubo_replaced = 1;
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
  if (!control.enabled || control.worker_failed || !control.worker_running || !control.ready) return;
  if (control.invalidate_cache) { control.cache_count = 0; control.invalidate_cache = 0; }
  U program = integer(0x8b8d);
  if (!program) return;
  int location = -1;
  U i;
  for (i = 0; i < control.cache_count; i++)
    if (control.cache[i].program == program) { location = control.cache[i].location; break; }
  int pose_ok = 0;
  if (i == control.cache_count) {
    location = glGetUniformLocation(program, "PassthroughColorImage");
    pose_ok = location >= 0 && validate_pose_layout(program);
    if (control.cache_count < 64) {
      control.cache[i].program = program;
      control.cache[i].location = location;
      control.cache[i].pose_ok = pose_ok;
      control.cache_count++;
    }
  } else pose_ok = control.cache[i].pose_ok;
  if (location < 0) return;
  /* Without the validated pose layout an older image would be drawn with the
   * wrong pose: leave such draws alone. */
  if (!pose_ok) { control.pose_missing++; return; }
  int viewport[4], scissor[4], eye;
  glGetIntegerv(0x0ba2, viewport);
  glGetIntegerv(0x0c10, scissor);
  int middle = viewport[0] + viewport[2] / 2;
  if (!glIsEnabled(0x0c11) || scissor[2] <= 0 || scissor[2] > viewport[2] / 2) { control.unsplit_draws++; return; }
  if (scissor[0] + scissor[2] <= middle) eye = 0;
  else if (scissor[0] >= middle) eye = 1;
  else { control.unsplit_draws++; return; }
  U screen_eye = (U)eye;
  if (control.swap_eyes) eye = 1 - eye;
  glGetUniformiv(program, location, &call->unit);
  if (call->unit < 0 || call->unit > 31) return;
  call->active = integer(0x84e0);
  glActiveTexture(0x84c0 + call->unit);
  call->texture = integer(0x8d67);
  glActiveTexture(call->active);
  if (!call->texture) return;
  if (control.camera_view && !control.shot_eye) return;  /* a picture still needs the worker */
  U camera = (U)call->texture;
  if (control.seen_count[eye] < 32) {
    U k;
    for (k = 0; k < control.seen_count[eye] && control.seen[eye][k] != camera; k++) {}
    if (k == control.seen_count[eye]) control.seen[eye][control.seen_count[eye]++] = camera;
  }
  const unsigned char *block = bound_block(call);
  if (!block) { control.pose_missing++; return; }
  PoseEntry *current = pose_entry(eye, camera, 1);
  /* Skip the capture when the block still holds the pose we wrote into it. */
  if (current && block == control.written_block) {
    U f;
    for (f = 0; f < POSE_FIELDS && *(const float *)(block + pose_offsets[f]) == control.written[f]; f++) {}
    if (f == POSE_FIELDS) current = 0;
  }
  if (current) {
    U f; float drift = 0.0f;
    int known = current->fields[0] != 0.0f || current->fields[3] != 0.0f;
    for (f = 0; f < POSE_FIELDS; f++) {
      float value = *(const float *)(block + pose_offsets[f]), change = value - current->fields[f];
      if (change < 0.0f) change = -change;
      if (change > drift) drift = change;
      current->fields[f] = value;
    }
    if (known && (Q)(drift * 1e6f) > control.pose_drift) control.pose_drift = (Q)(drift * 1e6f);
  }
  /* The compositor races the display beam: each frame it draws the top half of both
   * eyes (scissor y 0), then about 2 ms later the bottom half (y 1104), ~18 draws a
   * slice. A new decoded image may only take over at the first draw of a frame's top
   * slice, or one frame would mix two camera frames (chopped edges around panels
   * while moving). */
  Q draw_ns = now_ns();
  int frame_start = scissor[1] == 0 && draw_ns - control.last_draw_ns[eye] > 5000000ULL;
  if (frame_start) { control.last_draw_ns[eye] = draw_ns; control.frame_starts[eye]++; }
  lock();
  if (camera != control.last_camera[eye]) {
    control.last_camera[eye] = camera;
    control.request[eye] = camera;
    control.request_slot[eye] = screen_eye;
    control.request_ns[eye] = now_ns();
    pthread_cond_signal(worker_wake);
  }
  if (frame_start && control.published[eye] && control.publish_fence[eye]) {
    U state = glClientWaitSync(control.publish_fence[eye], 0, 0);
    if (state == 0x911a || state == 0x911c) {
      U old = control.front[eye];
      glDeleteSync(control.publish_fence[eye]);
      control.publish_fence[eye] = 0;
      if (control.valid[eye]) {
        /* Earlier draws of this context may still sample the old image. */
        if (control.release_fence[eye][old]) glDeleteSync(control.release_fence[eye][old]);
        control.release_fence[eye][old] = glFenceSync(0x9117, 0);
      }
      control.front[eye] = control.published_index[eye];
      control.image_camera[eye][control.front[eye]] = control.published_camera[eye];
      control.valid[eye] = 1;
      control.published[eye] = 0;
      control.swaps[eye]++;
      pthread_cond_signal(worker_wake);
    }
  }
  U image = control.valid[eye] ? control.tex_out[eye][control.front[eye]] : 0;
  U source = control.valid[eye] ? control.image_camera[eye][control.front[eye]] : 0;
  unlock();
  if (!image) return;
  if (source != camera && !(control.debug_skip & 2)) {
    /* Our image is an older camera frame: draw it with that frame's pose. */
    /* The block also carries the layers' (panels') transforms, which the compositor
     * updates after this call, just before the GPU runs the frame (late latching).
     * A copy taken now would draw the panels at an earlier head pose (they juddered);
     * so only the four camera pose fields are written, into the compositor's own block. */
    PoseEntry *pose = pose_entry(eye, source, 0);
    if (!pose) { control.pose_missing++; return; }
    if (control.pose_copy) {
      if (!bind_pose_copy(call, block, pose)) { control.pose_missing++; return; }
    } else {
      unsigned char *target = (unsigned char *)block;
      U f;
      for (f = 0; f < POSE_FIELDS; f++) { *(float *)(target + pose_offsets[f]) = pose->fields[f]; control.written[f] = pose->fields[f]; }
      control.written_block = target;
    }
    control.pose_draws++;
  }
  if (control.debug_skip & 1) return;
  glActiveTexture(0x84c0 + call->unit);
  glBindTexture(0x8d65, image);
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
  if (call->replaced) {
    glActiveTexture(0x84c0 + call->unit);
    glBindTexture(0x8d65, call->texture);
    glActiveTexture(call->active);
  }
  if (call->ubo_replaced) {
    glBindBufferRange(0x8a11, 0, (U)call->ubo, (long)call->ubo_start, (long)call->ubo_size);
    glBindBuffer(0x8a11, call->generic_ubo);
    if (call->fence_block >= 0) {
      if (control.pose_fences[call->fence_block]) glDeleteSync(control.pose_fences[call->fence_block]);
      control.pose_fences[call->fence_block] = glFenceSync(0x9117, 0);
    }
  }
  control.owner_calls--;
}
