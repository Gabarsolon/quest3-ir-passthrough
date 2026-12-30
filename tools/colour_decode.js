'use strict';
// Full-size colour passthrough. OPTIONS, C_SOURCE (tools/colour_decode.c) and
// CONTEXT_SOURCE (tools/system_contexts.c) come from the launcher.
//
// The sensor's full-size mode gives 4160x3120 frames whose colour planes are
// wrong (the ISP reads the Quad Bayer mosaic as plain Bayer). Their luma keeps
// the mosaic as four carriers; the passes in colour_decode.c turn those back
// into colour, in our own YUV images that the compositor samples instead of the
// camera's. Camera buffers are only read; nothing is written to them.
const gl = Process.getModuleByName('libGLESv3.so');
const egl = Process.getModuleByName('libEGL.so');
const nw = Process.getModuleByName('libnativewindow.so');
const libc = Process.getModuleByName('libc.so');
const native = (m, name, ret, args) => new NativeFunction(m.getExportByName(name), ret, args);
const g = (name, ret, args) => native(gl, name, ret, args);
const getProc = native(egl, 'eglGetProcAddress', 'pointer', ['pointer']);
const extension = (name, ret, args) => {
    const address = getProc(Memory.allocUtf8String(name));
    if (address.isNull()) throw Error('Missing EGL extension ' + name);
    return new NativeFunction(address, ret, args);
};
// Denoiser levels. denoise: luma threshold of the grain filter. colourNoise: the mip
// level the raw colour gains are read at (colour noise: the stock mode's processing
// removes nearly all of it). temporal: weight of the image shown now, and the luma
// change below which a pixel counts as still, above which as moving.
const DENOISE = {off: 0, low: 0.008, medium: 0.016, high: 0.03};
const COLOUR_NOISE = {off: 0, low: 1, medium: 2, high: 3};
const TEMPORAL = {off: [0, 0, 0], low: [0.35, 0.03, 0.07], medium: [0.5, 0.035, 0.09], high: [0.65, 0.045, 0.11]};
const SRC_W = 4160, SRC_H = 3120, END_W = SRC_W / 8, END_H = SRC_H / 8;
const SHARP = [0.5, 8 / 12];  // the part of the picture with per-pixel detail (colour_decode.c: SHARP_W, SHARP_STRIPS)
const KNOTS = [0.03, 0.06, 0.09, 0.12, 0.16, 0.20, 0.26, 0.34];

// Decoder model, fitted against the normal (binned, correct-colour) mode of the
// same sensors (two scenes, one of them with the headset standing still so the
// pair lines up exactly): per eye the carriers' axes (h, v, diagonal 1,
// diagonal 2) as cos/sin, and one 2x5 matrix from the four projected carriers
// (over luma) plus a constant to (r-b)/L and (r+b-2g)/L. sat1/sat2 scale those
// two by luma (knots at KNOTS): the ISP's noise reduction flattens the carriers
// in the shadows (1.2-1.5x too little colour there) and its sharpening lifts
// them in brighter parts; with the scale, cross-scene correlation went from
// 0.83/0.64 to 0.94/0.75 on flat areas. Fade: chroma goes to zero towards
// bright (from fade[0]-fade[1] to fade[0]) and black (below fade[2]+fade[3]).
// Above luma ~0.35 the sensor's sub-pixels start to clip: the model's chroma
// there grows about 3x too large and its variation turns against the truth
// (normal-mode reference, lamp scene), so the default fade ends at 0.5.
// blurSigma is in DEMOD's texels (8 pixels). edgeGain: luma edges leak into
// the carriers and come out as false colour (cyan rims on knobs, frames,
// highlights); chroma fades with the blurred luma's gradient over luma.
const DEFAULTS = {
    axes: [[-0.763198, 0.646165, -0.863788, 0.503856, 0.348904, -0.937159, 0.998093, -0.061733],
           [0.658982, -0.752159, 0.798565, -0.601909, -0.129549, -0.991573, 0.997376, -0.0724]],
    model: [136.4473, -74.0647, -121.5279, 22.5165, 0.9971, 60.9145, -8.3198, -80.936, 34.4755, 0.3648, 0, 0],
    sat1: [0.578, 1.191, 1.369, 0.805, 0.687, 0.592, 0, 0.1],
    sat2: [1.164, 1.485, 1.523, 0.421, 0.62, 0.402, 0.15, 0],
    fade: [0.5, 0.15, 0.015, 0.015],
    clipGain: 12, saturation: 1, edgeGain: 4, swapEyes: false, decode: true, blurSigma: 1.4,
    // Output brightness: a curve b*y / (1 + (b - 1)*y): the shadows times b, white stays
    // white. 1 = about as bright as the normal camera mode (see BRIGHTNESS_BASE).
    brightness: 1,
    // Denoiser: off, low, medium or high (luma deviations below 0.008 / 0.016 / 0.03
    // of full scale count as noise, before the brightness curve).
    outputScale: 1,         // output image size, times 4160x3120 (0.5..1), see OUT_W
    denoise: 'medium',
    colourNoise: 'medium',  // colour speckle smoothing (raw colour), see COLOUR_NOISE
    temporal: 'off',        // temporal denoiser, see TEMPORAL
    cameraView: false,     // show the camera's own (pink) image; nothing is decoded
    lensRadius: 1840,      // how far from the centre raw colour is worked out, of 4160 wide
    cameraDetail: 1.0,     // detail from the camera's image on grey things: its strength, 0 off (OUTRAW instead)
    removeDots: false,     // average the camera image's dot pattern away: no dots on coloured things, but softer
    // Chip colour (ir1280.sh colour-raw with the receiver's Quad Bayer merge): the camera's
    // image is already in colour (2328x1748); only fine detail comes from the raw frame.
    chip: false,
    chipDetail: 2.8,       // that detail's strength
    chipEdges: 0,          // sharpening of the camera image's edges, 0 off
    chipTexture: 0.5,      // share of the fine detail kept even where it may be noise, 0..0.5
    grey: false,           // black and white: fewer passes, no denoisers (chip mode only)
    frames: false,         // colour detail gathered over several frames, see MFGREY (chip mode only)
    debugSkip: 0,
    captureOnly: false,  // normal colour mode: decode nothing, only take pictures
    poseCopy: false,  // true: the old pose fix (a copy of the uniform block; panels judder)  // timing tests only: 1 keeps the camera's texture, 2 its pose block
    // Raw colour (OPTIONS.raw: ir1280.sh colour-raw and headset/rawcolour.cpp running).
    // rawCcm: camera RGB (white balanced) to linear display RGB, rows. rawWb: 'auto'
    // (grey world over mid-tones, smoothed by rawWbSmoothing a decode) or fixed
    // [r, g, b] gains; it is updated every 5th decode.
    raw: false,
    rawCcm: [2.742, -0.588, -0.360, -0.605, 2.672, -0.272, -0.150, -1.506, 3.451],
    // The normal mode's tone curve before gamma 2.2: its dark toe (depth, softness, end),
    // and its colour strength after it (r, g, b).
    rawCurve: [0.0298, 0.0254, 0.4905], rawSaturation: [0.859, 0.951, 0.826], rawSharpness: 1.2,
    rawWb: 'auto', rawWbSmoothing: 0.25,
    // Per camera (left, right): its Quad Bayer cells read RGGB instead of BGGR.
    rawSwapRB: [false, true]
};
const settings = Object.assign({}, DEFAULTS, OPTIONS || {});
settings.raw = !!settings.raw;
// The image we hand the compositor: SRC_W x SRC_H scaled by outputScale. Smaller than
// the camera frame, each of its pixels is the mean of the four camera pixels around
// it: less grain and no shimmer where the display shows fewer pixels than the camera.
if (!(settings.outputScale >= 0.5 && settings.outputScale <= 1)) throw Error('Invalid outputScale');
const BRIGHTNESS_BASE = settings.raw ? 1 : 1.5;
const OUT_W = Math.round(SRC_W * settings.outputScale / 8) * 8, OUT_H = Math.round(SRC_H * settings.outputScale / 8) * 8;

const HEADER = `#version 310 es
#extension GL_OES_EGL_image_external_essl3 : require
#extension GL_EXT_YUV_target : require
precision highp float;
precision highp int;
#define SRC_W ${SRC_W}
#define OUT_W ${OUT_W}
#define OUT_H ${OUT_H}
#define SRC_H ${SRC_H}
#define END_W ${END_W}
#define END_H ${END_H}
const float F = 0.279807;
const float TAU = 6.28318530718;
vec2 cmul(vec2 a, vec2 b) { return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
// The four half-size luma texels around uv: x their minimum, y maximum, z the
// bilinear value there.
vec3 lowAround(highp sampler2D lowLum, vec2 uv) {
    vec2 c = uv * vec2(SRC_W / 2, SRC_H / 2) - 0.5;
    ivec2 i0 = clamp(ivec2(floor(c)), ivec2(0), ivec2(SRC_W / 2 - 2, SRC_H / 2 - 2));
    float a = texelFetch(lowLum, i0, 0).r, b = texelFetch(lowLum, i0 + ivec2(1, 0), 0).r;
    float e = texelFetch(lowLum, i0 + ivec2(0, 1), 0).r, f = texelFetch(lowLum, i0 + ivec2(1, 1), 0).r;
    vec2 w = clamp(c - vec2(i0), 0.0, 1.0);
    return vec3(min(min(a, b), min(e, f)), max(max(a, b), max(e, f)), mix(mix(a, b, w.x), mix(e, f, w.x), w.y));
}
// Denoiser (settings.denoise): single bright or dark pixels (outside the range of
// the four nearest half-size texels by more than t) are pulled back to that range;
// then a deviation from the half-size luma below t is noise and goes, above 2t it is
// detail and stays.
float denoised(float lum, vec3 around, float t) {
    lum = clamp(lum, around.x - t, around.y + t);
    float d = lum - around.z;
    return around.z + d * smoothstep(t, 2.0 * t, abs(d));
}
// Temporal denoiser (settings.temporal): blend in the image shown now where this pixel
// barely changed (still scene); a change above temporal.w is motion and is kept. The
// old value is first clamped to the range of the luma around it now (as in temporal
// anti-aliasing), so an edge that moved away leaves no trail.
#define TEMPORAL(lum, img, p, around) if (temporal.y > 0.5) { \
    float prev = clamp(texelFetch(img, p, 0).x, tone(around.x - 0.004, mode.y), tone(around.y + 0.004, mode.y)); \
    lum = mix(lum, prev, temporal.x * (1.0 - smoothstep(temporal.z, temporal.w, abs(lum - prev)))); }
// Brightness curve (settings.brightness): slope b at black, 1 at white.
float tone(float y, float b) { b = max(b, 1.0); return b * y / (1.0 + (b - 1.0) * y); }
`;
const VERTEX = '#version 310 es\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.0-1.0,0.0,1.0);}';
// DEMOD: every 8 pixels a 16x16-tap kernel (taps 8i-4 .. 8i+11). Its response
// is 1 at 0 and has a double zero at F and a zero at 2F, so the luma around the
// carriers' frequency stays out of the carrier sums.
const K16 = [0.02201708, 0.03148877, 0.04930636, 0.06254339, 0.0687131, 0.08250718, 0.09191168, 0.09151244,
    0.09151244, 0.09191168, 0.08250718, 0.0687131, 0.06254339, 0.04930636, 0.03148877, 0.02201708];
const DEMOD = HEADER + `
const float K16[16] = float[16](${K16.join(', ')});
uniform highp __samplerExternal2DY2YEXT cam;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1;
layout(location = 2) out vec4 o2;
vec2 phase(int p) { float a = TAU * fract(F * float(p)); return vec2(cos(a), -sin(a)); }
vec2 conj(vec2 z) { return vec2(z.x, -z.y); }
void main() {
    ivec2 i = ivec2(gl_FragCoord.xy), b = i * 8 - 4;
    int xs[16];
    vec2 ex[16];
    for (int t = 0; t < 16; t++) { xs[t] = clamp(b.x + t, 0, SRC_W - 1); ex[t] = phase(xs[t]); }
    float l = 0.0, clip = 0.0;
    vec2 h = vec2(0.0), v = vec2(0.0), d1 = vec2(0.0), d2 = vec2(0.0);
    for (int ty = 0; ty < 16; ty++) {
        int y = clamp(b.y + ty, 0, SRC_H - 1);
        float r0 = 0.0, rc = 0.0;
        vec2 r1 = vec2(0.0);
        for (int tx = 0; tx < 16; tx++) {
            float yv = texelFetch(cam, ivec2(xs[tx], y), 0).x;
            r0 += K16[tx] * yv;
            r1 += K16[tx] * yv * ex[tx];
            rc += K16[tx] * step(0.93, yv);
        }
        vec2 ey = phase(y);
        float k = K16[ty];
        l += k * r0;
        h += k * r1;
        v += k * r0 * ey;
        d1 += k * cmul(r1, ey);
        d2 += k * cmul(r1, conj(ey));
        clip += k * rc;
    }
    o0 = vec4(l, h, v.x);
    o1 = vec4(v.y, d1, d2.x);
    o2 = vec4(d2.y, clip, 0.0, 1.0);
}`;
function blurSource(horizontal, sigma, tail) {
    const radius = Math.ceil(3 * sigma), weights = [];
    for (let k = -radius; k <= radius; k++) weights.push(Math.exp(-0.5 * (k / sigma) ** 2));
    const sum = weights.reduce((a, b) => a + b, 0), n = weights.length;
    const step = horizontal ? 'ivec2(clamp(o.x + k - R, 0, END_W - 1), o.y)' : 'ivec2(o.x, clamp(o.y + k - R, 0, END_H - 1))';
    return HEADER + `
#define R ${radius}
#define N ${n}
const float G[${n}] = float[${n}](${weights.map(w => (w / sum).toFixed(9)).join(', ')});
uniform highp sampler2D f0, f1, f2;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1;
layout(location = 2) out vec4 o2;
${tail ? tail.declarations : ''}
void main() {
    ivec2 o = ivec2(gl_FragCoord.xy);
    vec4 a = vec4(0.0), b = vec4(0.0), c = vec4(0.0);
    for (int k = 0; k < ${n}; k++) {
        ivec2 q = ${step};
        a += G[k] * texelFetch(f0, q, 0);
        b += G[k] * texelFetch(f1, q, 0);
        c += G[k] * texelFetch(f2, q, 0);
    }
    ${tail ? tail.body : 'o0 = a; o1 = b; o2 = c;'}
}`;
}
// End of BLUR_Y: from luma (a.x), the carriers and the clipped share to a gain
// per colour channel, so that rgb = luma * gain in display (gamma) terms.
const GAIN = {declarations: `
uniform vec4 axes[2];
uniform vec4 model[3];
uniform vec4 fade;
uniform vec4 extra;
uniform vec4 sat[4];
const float KN[8] = float[8](${KNOTS.join(', ')});
// Piecewise-linear luma scale: table t (0: r-b, 1: r+b-2g), constant outside the knots.
float scaleAt(int t, float l) {
    float x = clamp(l, KN[0], KN[7]);
    int i = 0;
    for (int k = 0; k < 6; k++) if (x > KN[k + 1]) i = k + 1;
    float w = (x - KN[i]) / (KN[i + 1] - KN[i]);
    float a = sat[t * 2 + i / 4][i % 4], b = sat[t * 2 + (i + 1) / 4][(i + 1) % 4];
    return mix(a, b, w);
}`, body: `
    vec2 h = a.yz, v = vec2(a.w, b.x), d1 = b.yz, d2 = vec2(b.w, c.x);
    float li = 1.0 / (a.x + 1e-3);
    vec4 pr = vec4(dot(h, axes[0].xy), dot(v, axes[0].zw), dot(d1, axes[1].xy), dot(d2, axes[1].zw)) * li;
    float c1 = (dot(model[0], pr) + model[1].x) * scaleAt(0, a.x);
    float c2 = (dot(vec4(model[1].yzw, model[2].x), pr) + model[2].y) * scaleAt(1, a.x);
    // Luma gradient (central differences of the blurred luma) over luma.
    float lx0 = 0.0, lx1 = 0.0, ly0 = 0.0, ly1 = 0.0;
    for (int k = 0; k < N; k++) {
        int y = clamp(o.y + k - R, 0, END_H - 1);
        lx0 += G[k] * texelFetch(f0, ivec2(max(o.x - 1, 0), y), 0).x;
        lx1 += G[k] * texelFetch(f0, ivec2(min(o.x + 1, END_W - 1), y), 0).x;
        ly0 += G[k] * texelFetch(f0, ivec2(o.x, clamp(y - 1, 0, END_H - 1)), 0).x;
        ly1 += G[k] * texelFetch(f0, ivec2(o.x, clamp(y + 1, 0, END_H - 1)), 0).x;
    }
    float slope = 0.5 * length(vec2(lx1 - lx0, ly1 - ly0)) / (a.x + 0.02);
    // The outer ring's taps were clamped at the frame edge: no colour there.
    float edge = all(greaterThan(o, ivec2(0))) && all(lessThan(o, ivec2(END_W - 1, END_H - 1))) ? 1.0 : 0.0;
    float k = clamp((fade.x - a.x) / fade.y, 0.0, 1.0) * clamp((a.x - fade.z) / fade.w, 0.0, 1.0)
        * clamp(1.0 - c.y * extra.x, 0.0, 1.0) * extra.y * edge * clamp(1.0 - slope * extra.z, 0.0, 1.0);
    c1 = clamp(c1 * k, -3.0, 3.0);
    c2 = clamp(c2 * k, -3.0, 3.0);
    vec3 f = vec3(1.0 + c2 * 0.25 + c1 * 0.5, 1.0 - c2 * 0.25, 1.0 + c2 * 0.25 - c1 * 0.5);
    o0 = vec4(h, v);
    o1 = vec4(d1, d2);
    o2 = vec4(pow(max(f, vec3(0.0)), vec3(1.0 / 2.2)), 1.0);`};
const OUTPUT = HEADER + `
uniform highp __samplerExternal2DY2YEXT cam;
uniform highp sampler2D f0, f1, f2, phases, lowLum;
uniform highp __samplerExternal2DY2YEXT prevImg;
layout(location = 20) uniform vec4 temporal;
uniform vec4 mode;
layout(yuv) out vec4 color;
// The camera's luma without the mosaic at source pixel q (a, b: the feature images
// there). Carrier phases e^(i*TAU*F*x) and e^(i*TAU*F*y) come from a table; remove the
// carriers at this pixel's phase:
// Re(h px + v py + d1 px py + d2 px conj(py)) = Re(px (h + d1 py + d2 conj(py)) + v py).
float lumaAt(ivec2 q, vec4 a, vec4 b) {
    q = clamp(q, ivec2(0), ivec2(SRC_W - 1, SRC_H - 1));
    vec2 px = texelFetch(phases, ivec2(q.x, 0), 0).xy, py = texelFetch(phases, ivec2(q.y, 1), 0).xy;
    vec2 s = a.xy + cmul(b.xy, py) + cmul(b.zw, vec2(py.x, -py.y));
    return clamp(texelFetch(cam, q, 0).x - 2.0 * (cmul(px, s).x + cmul(a.zw, py).x), 0.0, 1.0);
}
// The luma of the output pixel whose centre is at source position c: at full size that
// source pixel, smaller the mean of the four source pixels around c.
float lumaArea(vec2 c, vec4 a, vec4 b) {
#if OUT_W == SRC_W
    return lumaAt(ivec2(c), a, b);
#else
    ivec2 i = ivec2(floor(c - 0.5));
    return 0.25 * (lumaAt(i, a, b) + lumaAt(i + ivec2(1, 0), a, b) + lumaAt(i + ivec2(0, 1), a, b) + lumaAt(i + ivec2(1, 1), a, b));
#endif
}
void main() {
    // This output pixel's centre in the camera frame.
    vec2 c = gl_FragCoord.xy * vec2(float(SRC_W) / float(OUT_W), float(SRC_H) / float(OUT_H));
    ivec2 size = textureSize(cam, 0);
    if (mode.x < 0.5 || size != ivec2(SRC_W, SRC_H)) {
        // Not a full-size frame, or decoding off: the camera's own YUV.
        ivec2 q = min(ivec2(c * vec2(size) / vec2(SRC_W, SRC_H)), size - 1);
        color = vec4(texelFetch(cam, q, 0).xyz, 1.0);
        return;
    }
    vec2 uv = c / vec2(SRC_W, SRC_H);
    vec4 a = texture(f0, uv), b = texture(f1, uv);
    vec3 gain = texture(f2, uv).rgb;
    float lum = lumaArea(c, a, b);
    vec3 around = mode.z > 0.0 || temporal.y > 0.5 ? lowAround(lowLum, uv) : vec3(0.0, 1.0, lum);
    if (mode.z > 0.0) lum = denoised(lum, around, mode.z);
    lum = tone(lum, mode.y);
    TEMPORAL(lum, prevImg, ivec2(gl_FragCoord.xy), around)
    vec3 rgb = min(lum * gain, vec3(1.0));
    float yr = dot(rgb, vec3(0.299, 0.587, 0.114));
    color = vec4(lum, clamp(0.5 + 0.564 * (rgb.b - yr), 0.0, 1.0), clamp(0.5 + 0.713 * (rgb.r - yr), 0.0, 1.0), 1.0);
}`;
// RAWBIN: one Quad Bayer cell (4x4 pixels, BGGR: rows 0-1 B B G G, rows 2-3
// G G R R) of the RAW10 frame to linear RGB (black 64, white 1023) and whether
// any of its pixels clipped. The raw view is the buffer's bytes as RGBA8 texels,
// 1280 a row; a row of the frame is 5840 bytes, 4 pixels in 5 bytes (MIPI).
const RAW_READ = `
uniform highp sampler2D raw;
uvec4 bytes4(int t) { return uvec4(round(texelFetch(raw, ivec2(t % 1280, t / 1280), 0) * 255.0)); }
// The 4 pixels from byte g: 4 high bytes then one byte of low bit pairs. s = g & 3
// is the same for all 4 rows of a cell; selected with swizzles, not an array.
vec4 group(int g, int s) {
    int t = g >> 2;
    uvec4 a = bytes4(t), b = bytes4(t + 1), h;
    uint lo;
    if (s == 0) { h = a; lo = b.x; }
    else if (s == 1) { h = uvec4(a.yzw, b.x); lo = b.y; }
    else if (s == 2) { h = uvec4(a.zw, b.xy); lo = b.z; }
    else { h = uvec4(a.w, b.xyz); lo = b.w; }
    return vec4((h << 2) | ((uvec4(lo) >> uvec4(0u, 2u, 4u, 6u)) & 3u));
}`;
// Raw colour works on the sensor's own data only: the camera processor reads the Quad
// Bayer frame as plain Bayer, so its image has neither the right colour nor clean luma.
// BIN2 -> CELLS -> (WB) -> GUIDE -> SMOOTH twice -> LUMA -> STATS -> PIXELS -> OUTRAW.
// Levels are raw: 0 black, 1 white. A raw pixel's noise variance is noise.x +
// noise.y * level (measured, scaled with the sensor gain; colour_decode.c).
const RAW_COMMON = HEADER + `
layout(location = 24) uniform vec2 noise;
layout(location = 25) uniform float strength;    // differences below this many sigmas are noise
layout(location = 26) uniform vec4 ccm[3];       // white balanced raw to linear display RGB
float grey(vec3 c) { return dot(c, vec3(0.25, 0.5, 0.25)); }  // the mean of a cell's pixels
float variance(float level, float pixels) { return (noise.x + noise.y * max(level, 0.0)) / pixels; }
// Display brightness (linear) of a raw colour c is dot(brightness(wb), c).
vec3 brightness(vec3 wb) { return (0.299 * ccm[0].xyz + 0.587 * ccm[1].xyz + 0.114 * ccm[2].xyz) * wb; }
`;
// BIN2: the raw frame's same-colour 2x2 groups (the sensor's colour grid, a Bayer mosaic
// of 2328x1748), a cell's four in one texel (1164x874): x upper left, y upper right,
// z lower left, w lower right. The group's mean level, plus 2 when one of its pixels
// clipped (GROUPS takes that off again).
const BIN2 = HEADER + RAW_READ + `
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    int g = 4 * p.y * 5840 + p.x * 5, s = p.x & 3;
    vec4 a = group(g, s), b = group(g + 5840, s), c = group(g + 11680, s), d = group(g + 17520, s);
    vec4 q = 0.25 * vec4(a.x + a.y + b.x + b.y, a.z + a.w + b.z + b.w, c.x + c.y + d.x + d.y, c.z + c.w + d.z + d.w);
    vec4 ab = max(a, b), cd = max(c, d);
    o = (q - 64.0) / 959.0 + 2.0 * step(vec4(1000.0), vec4(max(ab.x, ab.y), max(ab.z, ab.w), max(cd.x, cd.y), max(cd.z, cd.w)));
}`;
const GROUPS = `
uniform highp sampler2D groups;
vec4 cell(ivec2 at) { vec4 q = texelFetch(groups, at, 0); return q - 2.0 * step(1.5, q); }
float level(ivec2 p) { return dot(cell(p >> 1), vec4(equal(ivec4((p.x & 1) + 2 * (p.y & 1)), ivec4(0, 1, 2, 3)))); }
`;
// CELLS: RGB per 4x4 cell (1164x874), alpha whether anything in it clipped.
const CELLS = HEADER + GROUPS + `
layout(location = 29) uniform float swap;  // the right camera is mounted turned 180 degrees: its cells read RGGB
layout(location = 0) out vec4 o;
void main() {
    vec4 c = texelFetch(groups, ivec2(gl_FragCoord.xy), 0), clipped = step(1.5, c), q = c - 2.0 * clipped;
    vec3 rgb = vec3(q.w, 0.5 * (q.y + q.z), q.x);
    o = vec4(swap > 0.5 ? rgb.bgr : rgb, max(max(clipped.x, clipped.y), max(clipped.z, clipped.w)));
}`;
// WB: one texel, the white balance gains. Grey world over level 6 of the cells
// (18x13 averages), mid-tones without clipping only and none that no lamp or daylight
// turns grey surfaces into (a red keyboard light made the rest teal), then mixed into
// the previous gains (smoothing); or fixed gains.
const WB = HEADER + `
uniform highp sampler2D bins, prev;
uniform vec4 wbp, wbm;
layout(location = 0) out vec4 o;
void main() {
    vec3 sum = vec3(0.0);
    float weight = 0.0;
    ivec2 n = textureSize(bins, 6);
    for (int y = 0; y < n.y; y++) for (int x = 0; x < n.x; x++) {
        vec4 c = texelFetch(bins, ivec2(x, y), 6);
        float l = dot(c.rgb, vec3(0.25, 0.5, 0.25));
        float w = smoothstep(0.004, 0.02, l) * (1.0 - smoothstep(0.4, 0.8, l)) * (1.0 - clamp(c.a * 4.0, 0.0, 1.0));
        vec2 tint = max(c.rb, vec2(0.0)) / max(c.g, 1e-4);
        vec2 likely = smoothstep(vec2(0.2), vec2(0.35), tint) * (1.0 - smoothstep(vec2(0.8), vec2(1.1), tint));
        w *= likely.x * likely.y;
        sum += w * max(c.rgb, vec3(0.0));
        weight += w;
    }
    vec4 p = texelFetch(prev, ivec2(0), 0);
    vec3 gains = weight > 0.5 ? vec3(sum.g / max(sum.r, 1e-6), 1.0, sum.g / max(sum.b, 1e-6)) : p.a > 0.5 ? p.rgb : vec3(1.75, 1.0, 1.75);
    gains = clamp(gains, vec3(1.1, 1.0, 1.1), vec3(2.8, 1.0, 3.0));
    vec3 g = p.a > 0.5 ? mix(p.rgb, gains, wbp.y) : gains;
    o = vec4(wbp.x > 0.5 ? wbm.rgb : g, 1.0);
}`;
// LUMHALF: OUTPUT's de-mosaiced luma, averaged over 2x2 pixels (the denoiser's
// reference). The feature images are smooth (1/8 size): sampled once per texel.
const LUMHALF = HEADER + `
uniform highp __samplerExternal2DY2YEXT cam;
uniform highp sampler2D f0, f1, phases;
layout(location = 0) out vec4 o;
void main() {
    ivec2 q = ivec2(gl_FragCoord.xy) * 2;
    vec2 uv = (vec2(q) + 1.0) / vec2(SRC_W, SRC_H);
    vec4 a = texture(f0, uv), b = texture(f1, uv);
    float sum = 0.0;
    for (int k = 0; k < 4; k++) {
        ivec2 p = q + ivec2(k & 1, k >> 1);
        vec2 px = texelFetch(phases, ivec2(p.x, 0), 0).xy, py = texelFetch(phases, ivec2(p.y, 1), 0).xy;
        vec2 s = a.xy + cmul(b.xy, py) + cmul(b.zw, vec2(py.x, -py.y));
        sum += clamp(texelFetch(cam, p, 0).x - 2.0 * (cmul(px, s).x + cmul(a.zw, py).x), 0.0, 1.0);
    }
    o = vec4(sum * 0.25, 0.0, 0.0, 1.0);
}`;
// GUIDE: the cells, with their brightness blurred a little in alpha (what SMOOTH compares).
// A cell's red group sits a quarter cell right of and below its centre, the blue one as
// far left and above: sample them back to the centre, or edges get coloured fringes.
const GUIDE = RAW_COMMON + `
uniform highp sampler2D cells;
layout(location = 29) uniform float swap;
layout(location = 0) out vec4 o;
void main() {
    vec2 t = 1.0 / vec2(1164.0, 874.0), uv = gl_FragCoord.xy * t;
    vec3 s = textureLod(cells, uv + vec2(-0.5, -0.5) * t, 0.0).rgb + textureLod(cells, uv + vec2(0.5, -0.5) * t, 0.0).rgb
        + textureLod(cells, uv + vec2(-0.5, 0.5) * t, 0.0).rgb + textureLod(cells, uv + vec2(0.5, 0.5) * t, 0.0).rgb;
    vec2 shift = (swap > 0.5 ? -0.25 : 0.25) * t;
    o = vec4(textureLod(cells, uv - shift, 0.0).r, texelFetch(cells, ivec2(gl_FragCoord.xy), 0).g,
        textureLod(cells, uv + shift, 0.0).b, grey(s) * 0.25);
}`;
// SMOOTH: the colour per cell, averaged over the neighbours whose brightness differs
// by less than the noise there; so neither grain nor bleeding across edges.
const smoothSource = (reach, step, pixels) => RAW_COMMON + `
uniform highp sampler2D guide;
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy), last = ivec2(1163, 873);
    float own = texelFetch(guide, p, 0).a, k = 0.7071 / (strength * sqrt(variance(own, ${pixels.toFixed(1)})));
    mediump vec4 sum = vec4(0.0);
    for (int y = -${reach}; y <= ${reach}; y++) for (int x = -${reach}; x <= ${reach}; x++) {
        if (abs(x) + abs(y) > 2) continue;
        vec4 c = texelFetch(guide, clamp(p + ivec2(x, y) * ${step}, ivec2(0), last), 0);
        mediump float d = min(abs(c.a - own) * k, 10.0);
        sum += vec4(c.rgb, 1.0) * exp(-d * d);
    }
    vec3 rgb = sum.rgb / sum.a;
    o = vec4(rgb, grey(rgb));
}`;
// LUMA: the brightness every 2x2 group measures at its place, over the smooth colour's:
// its level over the smooth colour's level in the group's own colour.
const LUMA = HEADER + GROUPS + `
uniform highp sampler2D colour;
layout(location = 29) uniform float swap;
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 c = textureLod(colour, gl_FragCoord.xy / vec2(2328.0, 1748.0), 0.0).rgb;
    float own = (p.x & 1) != (p.y & 1) ? c.g : ((p.x & 1) == 1) == (swap > 0.5) ? c.b : c.r;
    o = vec4(max(level(p) / max(own, 0.002), 0.0), 0.0, 0.0, 1.0);
}`;
// STATS, per 4x4 cell, where there is per-pixel detail or grain denoising: r how much of the variation
// in the 3x3 cells around is detail, not noise (0 none, 1 all). g and b: how far the
// groups of one colour read above the others here (the lower right and the upper left
// colour of a cell; green is minus their mean), which is the smooth colour's error at
// small coloured things and would show as a grid. a: the mean, which grain denoising
// shows where there is no detail. One gather reads a cell's four groups:
// x the lower left (green), y the lower right, z the upper right (green), w the upper left.
const near = (x, y) => Math.exp(-(x * x + y * y) / 3).toFixed(5);  // weight by distance in groups
const STATS = RAW_COMMON + `
uniform highp sampler2D luma, colour;
layout(location = 0) out vec4 o;
void main() {
    const vec2 size = vec2(2328.0, 1748.0);
    vec2 at = 2.0 * gl_FragCoord.xy;
    vec4 q;
    float mean = 0.0, squares = 0.0;
    vec4 sums = vec4(0.0), weights = vec4(0.0);
${[-2, 0, 2].flatMap(y => [-2, 0, 2].map(x => `    q = textureGather(luma, (at + vec2(${x}.0, ${y}.0)) / size, 0);
    mean += dot(q, vec4(1.0)); squares += dot(q, q);
    { const vec4 w = vec4(${near(x - 0.5, y + 0.5)}, ${near(x + 0.5, y + 0.5)}, ${near(x + 0.5, y - 0.5)}, ${near(x - 0.5, y - 0.5)}); sums += q * w; weights += w; }`)).join('\n')}
    mean /= 36.0;
    vec3 own = vec3(sums.y / weights.y, (sums.x + sums.z) / (weights.x + weights.z), sums.w / weights.w);
    vec2 error = own.xz - dot(own, vec3(0.25, 0.5, 0.25));
    float energy = max(squares / 36.0 - mean * mean, 1e-9);
    // The four groups' noise, relative to their level.
    vec3 c = max(texelFetch(colour, ivec2(gl_FragCoord.xy), 0).rgb, vec3(0.002));
    float spread = dot(vec3(variance(c.r, 4.0), variance(c.g, 4.0), variance(c.b, 4.0)) / (c * c), vec3(0.25, 0.5, 0.25));
    o = vec4(clamp(1.0 - 0.72 * strength * spread / energy, 0.0, 1.0), error, mean);
}`;
// PIXELS: every raw pixel measures the brightness too: its level over the smooth
// colour's level in its own colour, less that colour's error (STATS). The detail comes
// from here.
const PIXELS = HEADER + RAW_READ + `
uniform highp sampler2D colour, stats;
layout(location = 29) uniform float swap;
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    int cx = p.x >> 2, i = p.x & 3;
    vec4 four = group(p.y * 5840 + cx * 5, cx & 3);
    float level = ((i == 0 ? four.x : i == 1 ? four.y : i == 2 ? four.z : four.w) - 64.0) / 959.0;
    vec2 uv = gl_FragCoord.xy / vec2(4656.0, 3496.0), error = textureLod(stats, uv, 0.0).gb;
    vec3 c = textureLod(colour, uv, 0.0).rgb;
    bool right = i >= 2, lower = (p.y & 2) == 2;
    float own = right != lower ? c.g : (right == (swap > 0.5)) ? c.b : c.r;
    float off = right != lower ? -0.5 * (error.x + error.y) : right ? error.x : error.y;
    o = vec4(level / max(own, 0.002) - off, 0.0, 0.0, 1.0);
}`;
// With cameraDetail the picture is put together like a television signal: a sharp
// brightness and a soft colour. The level and the colour come from the raw frame, the
// detail from the camera processor's own (pink) image, which is cleaner and as sharp.
// On coloured things that image has a dot pattern, because the processor misreads the
// Quad Bayer cells. It repeats every 4 raw pixels both ways and is close to three waves
// (across, down, and their product), so BASE measures their heights and OUTMIX
// subtracts them, which leaves the detail as sharp as it was but some dots on strongly
// coloured things; with removeDots it averages the pattern away. LUMA, STATS, PIXELS and OUTRAW do not
// run then.
// BASE, per cell: the finished colour (display Y, Cb, Cr) and in alpha the pink image's
// mean brightness there; second, the heights of the waves (across and down, product) and that mean again.
const BASE = RAW_COMMON + GROUPS + `
uniform highp __samplerExternal2DY2YEXT cam;
uniform highp sampler2D colour, wb, curve;
layout(location = 29) uniform float swap;
layout(location = 30) uniform vec4 mixing;   // w: differences to grey of about this much are noise
layout(location = 31) uniform vec4 saturation;
layout(location = 0) out vec4 o;
layout(location = 1) out vec4 dots;
void main() {
    const float s = float(SRC_W) / 4656.0;
    // The cell's centre in the raw frame, half a pixel up where the waves peak at the four
    // points (measured); then in the camera's (as OUTRAW).
    vec2 at = gl_FragCoord.xy * 4.0 - vec2(0.0, 0.5);
    vec2 size = vec2(SRC_W, SRC_H), c = vec2(at.x, (at.y - 2.6) / 0.99965 + 0.5) * s;
    vec4 q = vec4(texture(cam, (c + vec2(-s, -s)) / size).x, texture(cam, (c + vec2(s, -s)) / size).x,
        texture(cam, (c + vec2(-s, s)) / size).x, texture(cam, (c + vec2(s, s)) / size).x);
    float low = dot(q, vec4(0.25));
    // The brightness of the cell's four groups over the smooth colour's.
    vec3 smoothed = max(texelFetch(colour, ivec2(gl_FragCoord.xy), 0).rgb, vec3(0.002)), own = swap > 0.5 ? smoothed.bgr : smoothed;
    float l = max(dot(cell(ivec2(gl_FragCoord.xy)) / own.bggr, vec4(0.25)), 0.0);
    vec3 lin = smoothed * texelFetch(wb, ivec2(0), 0).rgb;
    // The waves: across and down are equally high and go with blue against red (the other
    // way round in the right camera, which is mounted upside down), the product with both
    // against green. So the colour says how high they can be, and what is measured beyond
    // that is detail (measured on grey, orange and blue things; the bump: green clips first).
    float dark = max(low - 16.0 / 255.0, 0.0), side = swap > 0.5 ? -1.0 : 1.0;
    vec2 off = clamp(log2(max(lin.br, vec2(1e-4)) / max(lin.g, 1e-4)), -2.4, 2.4);   // blue, red to green, in stops
    float apart = off.x - off.y, bump = (dark - 0.48) / 0.13;
    bump = 0.05 * exp(-bump * bump);
    float across = side * clamp(side * 0.25 * (q.x - q.w), -dark * (0.006 + 0.05 * max(-apart - 0.1, 0.0)), dark * (0.012 + 0.07 * max(apart - 0.1, 0.0) + bump));
    float product = clamp(0.25 * (q.x - q.y - q.z + q.w), -dark * (0.03 + 0.07 * abs(apart) + 0.05 * max(abs(off.x), abs(off.y)) + 2.0 * bump), 0.0);
    dots = vec4(across, product, 0.0, dark);
    lin *= l;
    lin = max(vec3(dot(ccm[0].xyz, lin), dot(ccm[1].xyz, lin), dot(ccm[2].xyz, lin)), vec3(0.0));
    vec3 at3 = sqrt(min(lin, vec3(1.0))) * (1023.0 / 1024.0) + 0.5 / 1024.0;
    vec3 d = vec3(textureLod(curve, vec2(at3.r, 0.5), 0.0).r, textureLod(curve, vec2(at3.g, 0.5), 0.0).r, textureLod(curve, vec2(at3.b, 0.5), 0.0).r);
    float y = dot(d, vec3(0.299, 0.587, 0.114));
    // Near black the colour is only noise.
    d = clamp(y + (d - y) * saturation.rgb * smoothstep(0.01, 0.07, y), 0.0, 1.0);
    y = dot(d, vec3(0.299, 0.587, 0.114));
    float lum = tone(y, saturation.w);
    d = min(d * (lum / max(y, 1e-4)), vec3(1.0));
    y = dot(d, vec3(0.299, 0.587, 0.114));
    vec2 tint = vec2(0.564 * (d.b - y), 0.713 * (d.r - y));
    float much = dot(tint, tint);
    tint *= much / (much + mixing.w * mixing.w + 1e-9);
    o = vec4(lum, tint, max(low - 16.0 / 255.0, 0.0));
}`;
// OUTMIX: BASE enlarged, with the detail. mixing: x the detail's strength, y detail below
// about this much brightness is noise, z removeDots.
const OUTMIX = HEADER + `
uniform highp __samplerExternal2DY2YEXT cam, prevImg;
uniform mediump sampler2D base, dots;
layout(location = 20) uniform vec4 temporal;
layout(location = 30) uniform vec4 mixing;
layout(yuv) out vec4 color;
const float S = float(SRC_W) / 4656.0;
void main() {
    vec2 c = gl_FragCoord.xy * vec2(float(SRC_W) / float(OUT_W), float(SRC_H) / float(OUT_H));
    vec2 rc = vec2(c.x / S, (c.y / S - 0.5) * 0.99965 + 2.6) / vec2(4656.0, 3496.0);
    // Our brightness averaged over a few cells, plus the pink image's differences to its
    // own average there: the picture's level is ours (the pink one crushes the dark), its
    // noise the pink image's lower one.
    mediump vec4 b = textureLod(base, rc, 0.0), wide = textureLod(base, rc, 1.5);
    mediump float gain = (wide.x + 0.08) / (wide.a + 0.08);
    // This very pixel, less the waves.
    vec2 size = vec2(SRC_W, SRC_H);
    mediump vec4 waves = textureLod(dots, rc, 1.0);
    highp vec2 angle = fract((rc * vec2(4656.0, 3496.0) + vec2(0.0, 0.5)) * 0.25) * 6.2831853;
    mediump vec2 wave = sin(angle);
    mediump float at = texture(cam, c / size).x
        - 1.3 * min((b.a + 0.01) / (waves.a + 0.01), 2.0) * (waves.x * (wave.x + wave.y) + waves.y * wave.x * wave.y);
    if (mixing.z > 0.5) {
        // removeDots: the mean of four points 2 raw pixels apart cancels whatever repeats
        // every 4. On coloured things that is all (their dots are ten times higher and not
        // only waves; chart: 20 % of the brightness down to 2 %). Grey things add the
        // pixel's difference to it as far as it is more than dots and grain, and no more
        // than the four differ among themselves: a pixel that stands out alone is a speck.
        mediump vec4 four = vec4(texture(cam, (c + vec2(-S, -S)) / size).x, texture(cam, (c + vec2(S, -S)) / size).x,
            texture(cam, (c + vec2(-S, S)) / size).x, texture(cam, (c + vec2(S, S)) / size).x);
        mediump float mean = dot(four, vec4(0.25)), fine = at - mean, weak = 0.05 * b.a + 0.002;
        mediump vec2 tint = abs(b.yz + wide.yz) / (b.x + wide.x + 0.06);
        mediump float grey = 1.0 - smoothstep(0.04, 0.12, max(tint.x, tint.y));
        mediump float most = max(max(four.x, four.y), max(four.z, four.w)) - min(min(four.x, four.y), min(four.z, four.w)) + weak;
        at = mean + grey * clamp(fine * fine * fine / (fine * fine + weak * weak), -most, most);
    }
    mediump float d = max(at - 16.0 / 255.0, 0.0) - b.a;
    d *= d * d / (d * d + mixing.y * mixing.y + 1e-7);
    mediump float lum = clamp(wide.x + gain * (b.a - wide.a + mixing.x * d), 0.0, 1.0);
    mediump float follow = clamp(lum / (b.x + 0.01), 0.0, 1.5);
    if (temporal.y > 0.5) {
        float prev = clamp((texelFetch(prevImg, ivec2(gl_FragCoord.xy), 0).x - 16.0 / 255.0) * (255.0 / 219.0), lum - 0.06, lum + 0.06);
        lum = mix(lum, prev, temporal.x * (1.0 - smoothstep(temporal.z, temporal.w, abs(lum - prev))));
    }
    // Video range (luma 16..235, chroma 16..240 of 255): the compositor's sampler expands it.
    color = vec4((16.0 + 219.0 * lum) / 255.0, clamp(b.yz * follow, -0.5, 0.5) * (224.0 / 255.0) + 128.0 / 255.0, 1.0);
}`;
// OUTRAW: the smooth colour at LUMA's brightness, or PIXELS' where that has detail,
// through the normal camera mode's colour matrix and tone curve (fitted against its
// pictures of the same scene).
const OUTRAW = RAW_COMMON + `
uniform highp __samplerExternal2DY2YEXT cam;
// Half precision is enough for all values here, not for places in the images.
uniform mediump sampler2D colour, luma, stats, pixels, wb, curve;  // curve: raw brightness, by its root, to display
uniform highp __samplerExternal2DY2YEXT prevImg;
layout(location = 20) uniform vec4 temporal;
layout(location = 30) uniform vec4 sharpening;   // w; x 1: grain denoising
layout(location = 31) uniform vec4 saturation;   // rgb: differences to grey after the curve; w brightness
layout(yuv) out vec4 color;
const float S = float(SRC_W) / 4656.0;
void main() {
    vec2 c = gl_FragCoord.xy * vec2(float(SRC_W) / float(OUT_W), float(SRC_H) / float(OUT_H));
    ivec2 size = textureSize(cam, 0);
    if (size != ivec2(SRC_W, SRC_H)) {
        ivec2 q = min(ivec2(c * vec2(size) / vec2(SRC_W, SRC_H)), size - 1);
        color = vec4(texelFetch(cam, q, 0).xyz, 1.0);
        return;
    }
    // This pixel in the raw frame: the camera scales the frame by 4160/4656 about
    // its centre, vertically from about 2 rows down (registered against raw frames).
    vec2 rc = vec2(c.x / S, (c.y / S - 0.5) * 0.99965 + 2.6) / vec2(4656.0, 3496.0);
    vec2 t = 1.0 / vec2(4656.0, 3496.0);
    mediump vec3 smoothed = textureLod(colour, rc, 0.0).rgb, balance = texelFetch(wb, ivec2(0), 0).rgb;
    mediump float plain = textureLod(luma, rc, 0.0).r;
    if (sharpening.x > 0.0) {
        mediump vec4 s = textureLod(stats, rc, 0.0);
        plain = mix(s.a, plain, s.r);
    }
    // Per-pixel detail in the middle only, fading out over 200 pixels. The images it
    // comes from were never drawn outside.
    vec2 inside = (vec2(${SHARP[0].toFixed(4)}, ${SHARP[1].toFixed(4)}) * 0.5 - abs(gl_FragCoord.xy / vec2(OUT_W, OUT_H) - 0.5)) * vec2(OUT_W, OUT_H);
    mediump float detail = min(inside.x, inside.y) > 24.0 ? min((min(inside.x, inside.y) - 24.0) / 200.0, 1.0) * textureLod(stats, rc, 0.0).r : 0.0, l = plain;
    mediump vec4 n = vec4(l);
    if (detail > 0.0) {
    // The mean around: four taps, a pixel out each way. The centre's difference from it is
    // raised by sharpening.w (above 1 it sharpens).
    n = vec4(textureLod(pixels, rc - t, 0.0).r, textureLod(pixels, rc + t, 0.0).r,
        textureLod(pixels, rc + vec2(t.x, -t.y), 0.0).r, textureLod(pixels, rc + vec2(-t.x, t.y), 0.0).r);
    mediump float mean = dot(n, vec4(0.25)), centre = textureLod(pixels, rc, 0.0).r;
    l = max(plain + detail * (mean - plain + sharpening.w * (centre - mean)), 0.0);
    n = max(plain + detail * (n - plain), vec4(0.0));
    }
    mediump vec3 lin = smoothed * balance * l;
    lin = max(vec3(dot(ccm[0].xyz, lin), dot(ccm[1].xyz, lin), dot(ccm[2].xyz, lin)), vec3(0.0));
    vec3 at3 = sqrt(min(lin, vec3(1.0))) * (1023.0 / 1024.0) + 0.5 / 1024.0;
    mediump vec3 o = vec3(textureLod(curve, vec2(at3.r, 0.5), 0.0).r, textureLod(curve, vec2(at3.g, 0.5), 0.0).r, textureLod(curve, vec2(at3.b, 0.5), 0.0).r);
    mediump float y = dot(o, vec3(0.299, 0.587, 0.114));
    // Near black the colour is only noise.
    o = clamp(y + (o - y) * saturation.rgb * smoothstep(0.01, 0.07, y), 0.0, 1.0);
    y = dot(o, vec3(0.299, 0.587, 0.114));
    mediump float lum = tone(y, saturation.w);
    o = min(o * (lum / max(y, 1e-4)), vec3(1.0));
    if (temporal.y > 0.5) {
        // As TEMPORAL, the range from the neighbours' brightness.
        float lo = min(min(n.x, n.y), min(n.z, n.w)), hi = max(max(n.x, n.y), max(n.z, n.w)), at = max(l, 1e-5);
        float prev = clamp((texelFetch(prevImg, ivec2(gl_FragCoord.xy), 0).x - 16.0 / 255.0) * (255.0 / 219.0), lum * pow(min(lo / at, 1.0), 0.4545) - 0.006,
            lum * pow(max(hi / at, 1.0), 0.4545) + 0.006);
        lum = mix(lum, prev, temporal.x * (1.0 - smoothstep(temporal.z, temporal.w, abs(lum - prev))));
    }
    mediump float yr = dot(o, vec3(0.299, 0.587, 0.114));
    // Video range (luma 16..235, chroma 16..240 of 255): the compositor's sampler expands it.
    color = vec4((16.0 + 219.0 * lum) / 255.0, clamp(vec2(0.564 * (o.b - yr), 0.713 * (o.r - yr)), -0.5, 0.5) * (224.0 / 255.0) + 128.0 / 255.0, 1.0);
}`;
// SHOT: a picture of one of our decoded images, or of the camera's own image, as RGB,
// tile.zw pixels in all; this tile starts at pixel tile.xy.
// Chip colour (settings.chip): BIN2 without its clip flags -> CHIPDETAIL -> CHIPENERGY -> OUTCHIP.
// CHIPDETAIL: how much each raw pixel differs from its own colour's level there, as a
// share of it, four pixels in a texel (1164x3496). The level is interpolated between the
// 2x2 groups of that colour (BIN2, sampled so that the group's centre is the texel's).
const CHIPBIN = BIN2.replace(/ \+ 2\.0 \* step\(.*$/m, ';');
const CHIPDETAIL = HEADER + RAW_READ + `
uniform highp sampler2D groups;
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 level = (group(p.y * 5840 + p.x * 5, p.x & 3) - 64.0) / 959.0;
    bool lower = (p.y & 2) == 2;
    vec2 at = vec2(float(p.x) + 0.375, gl_FragCoord.y * 0.25 + (lower ? -0.25 : 0.25)), size = vec2(1164.0, 874.0);
    vec4 a = textureLod(groups, at / size, 0.0), b = textureLod(groups, (at + vec2(0.25, 0.0)) / size, 0.0);
    vec4 own = lower ? vec4(a.z, b.z, a.w, b.w) : vec4(a.x, b.x, a.y, b.y);
    o = 0.5 + 0.5 * clamp((level - own) / max(own, 0.004), -1.0, 1.0);
}`;
// CHIPENERGY, per cell: the mean square of CHIPDETAIL's differences, averaged over 2x2
// pixels (about what OUTCHIP shows of them), and what the sensor's noise alone would
// make of it; and the camera image's chroma (which has one value per cell), smoothed.
// The chip's light to the normal mode's (see OUTCHIP). The chip keeps its shadows below
// video black (16), down to about 6: pictureLight is negative there.
const LIKE_NORMAL = `
float likeNormal(float y) {
    if (y < 0.02) return max(0.03104 + y * (1.1141 + y * (10.379 - 11.804 * y)), 0.0) * smoothstep(-0.055, -0.039, y);
    return y + 0.042 * y / (y + 0.005) * (1.0 - y * y * y) + 0.19 * y * (1.0 - y) * (1.0 + 0.8 * y);
}
float pictureLight(float y) { return y * (255.0 / 219.0) - 16.0 / 219.0; }
`;
const CHIPENERGY = HEADER + LIKE_NORMAL + `
uniform highp sampler2D groups, detail;
uniform highp __samplerExternal2DY2YEXT cam;
layout(location = 24) uniform vec2 noise;
layout(location = 30) uniform vec4 mixing;  // w: chroma smoothing radius, in cells
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    float sum = 0.0;
    for (int i = 1; i < 4; i++) {
        // On the border of two rows the filter gives their mean.
        vec4 d = 2.0 * textureLod(detail, vec2(gl_FragCoord.x / 1164.0, float(4 * p.y + i) / 3496.0), 0.0) - 1.0;
        vec3 pairs = 0.5 * (d.xyz + d.yzw);
        sum += dot(pairs, pairs);
    }
    vec4 found = texelFetch(groups, p, 0), level = max(found, 0.0), own = max(level, 0.004);
    vec2 uv = gl_FragCoord.xy / vec2(1164.0, 874.0);
    vec3 here = texture(cam, uv).xyz;
    vec3 all = vec3(here.yz, 1.0);
    if (mixing.w > 0.0) {
        // Colour speckle: the mean over neighbours of about this brightness.
        for (int i = 0; i < 8; i++) {
            float angle = 0.785398 * float(i);
            vec2 to = vec2(cos(angle), sin(angle)) * mixing.w * ((i & 1) == 1 ? 1.0 : 2.0);
            vec3 c = texture(cam, uv + to / vec2(1164.0, 874.0)).xyz;
            float near = max(1.0 - 4.0 * abs(c.x - here.x) / (here.x + 0.06), 0.0);
            all += vec3(c.yz, 1.0) * near;
        }
    }
    float light = pictureLight(here.x), shown = likeNormal(light);
    float made = 0.25 * dot((noise.x + noise.y * level) / (own * own), vec4(0.25));
    // Faint texture cannot be told from noise and would be smoothed away: keep a share of
    // everything (mixing.z), except in the dark, where it is all noise.
    float keep = mixing.z * smoothstep(0.04, 0.16, shown);
    // The chip's own tint: a step at video black, 3-4 steps in its darkest shadows.
    float deep = clamp(-light / 0.036, 0.0, 1.0);
    vec2 purple = vec2(1.1, 1.2) * (1.0 - smoothstep(0.0, 0.08, light)) + vec2(2.6, 2.0) * deep * deep;
    o = vec4(clamp(1.0 - mixing.y * made / max(sum / 9.0, 1e-6), keep, 1.0), shown,
        // Colour strength of the normal mode.
        128.0 / 255.0 + mix(1.4, 1.15, smoothstep(0.04, 0.14, shown)) * min(45.0 * shown, 1.0) * (all.xy / all.z - 128.0 / 255.0 - purple / 255.0));
}`;
// Colour from several frames (settings.frames, chip mode). One raw frame holds red and
// blue only on every other 2x2 group, so fine coloured things come out pale with false
// colours around them. Head motion shifts the pattern over the scene from frame to frame;
// a colour picture carried along with the scene fills the gaps.
// Only the middle of the picture (AREA, the same as SHARP_ONLY in colour_decode.c, about
// 64 degrees each way): fine colour is not seen further out, and the GPU has no more time.
//   MFGREY    brightness per 4x4 cell without the colour pattern, its slopes, mip levels
//   MFMOTION  where each 8x8 cells were in the last frame: Lucas-Kanade, coarse to fine
//   MFSMOOTH  the same, weighted by how sure each place is
//   MFDIFF    what differs from the last frame once moved there, and how much lighter it is;
//             the range of colours around. One value per 2x2 cells
//   MFCARRY   the colour so far moved to its new place (xy), how far to trust it (w), and
//             the raw group minus that colour (z). With the right colour z is a plain
//             brightness picture; a pattern left in it is the colour's error.
//   MFUPDATE  corrects the colour with a trained 4x4 filter of z; also the chroma to show
//   MFWIDE    how far that chroma is from the chip's on average, per 32x32 cells
// Colour is two values per 2x2 raw group: the cell's last and first colour (red and blue
// on the left camera, the other way round on the right) minus L = (R + 2 G + B) / 4,
// white balanced with fixed gains. Cells are 1164x874, groups 2328x1748.
const MF_COMMON = HEADER + `
const vec2 CELLS = vec2(1164.0, 874.0);
const vec2 NODES = vec2(146.0, 110.0);  // one motion value per 8x8 cells
const vec4 AREA = vec4(291.0, 145.0, 873.0, 729.0);  // cells: left, top, right, bottom
layout(location = 28) uniform vec4 balance;  // white balance of a cell's four groups
`;
const MFGREY = MF_COMMON + `
uniform highp sampler2D groups;
layout(location = 0) out vec4 o;
float grey(ivec2 p) {
    p = clamp(p, ivec2(0), ivec2(CELLS) - 1);
    return sqrt(max(0.25 * 959.0 * dot(texelFetch(groups, p, 0), balance), 0.0) + 6.0);  // even noise
}
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    o = vec4(grey(p), 0.5 * (grey(p + ivec2(1, 0)) - grey(p - ivec2(1, 0))), 0.5 * (grey(p + ivec2(0, 1)) - grey(p - ivec2(0, 1))), 1.0);
}`;
const MFMOTION = MF_COMMON + `
uniform highp sampler2D now, before, coarser;
layout(location = 29) uniform vec4 stage;  // mip level, 1 if a coarser motion exists
layout(location = 0) out vec4 o;           // motion in cells (now(p) = before(p + motion)), mismatch, certainty
void main() {
    float size = exp2(stage.x);
    vec2 at = gl_FragCoord.xy * 8.0;
    vec2 motion = stage.y > 0.5 ? texture(coarser, gl_FragCoord.xy / NODES).xy : vec2(0.0);
    float n = 1e-4, sd = 0.0, sdd = 0.0;
    vec2 sg = vec2(0.0), sgd = vec2(0.0);
    vec3 sgg = vec3(0.0);
    for (int j = -2; j <= 2; j++) for (int i = -2; i <= 2; i++) {
        vec2 away = 2.4 * vec2(float(i), float(j)), p = at + away * size, q = p + motion;
        vec2 edge = min(min(p, CELLS - p), min(q, CELLS - q));
        float w = exp(-0.05 * dot(away, away)) * step(1.0, min(edge.x, edge.y));
        vec3 a = textureLod(now, p / CELLS, stage.x).xyz;
        float d = a.x - textureLod(before, q / CELLS, stage.x).x;
        n += w; sd += w * d; sdd += w * d * d;
        sg += w * a.yz; sgd += w * d * a.yz; sgg += w * vec3(a.y * a.y, a.y * a.z, a.z * a.z);
    }
    // Without the mean difference: the light may have changed.
    sgg -= vec3(sg.x * sg.x, sg.x * sg.y, sg.y * sg.y) / n; sgd -= sg * sd / n;
    sgg.xz += 0.004 * n;
    float det = max(sgg.x * sgg.z - sgg.y * sgg.y, 1e-9);
    motion += clamp(vec2(sgg.z * sgd.x - sgg.y * sgd.y, sgg.x * sgd.y - sgg.y * sgd.x) / det, -1.5 * size, 1.5 * size);
    o = vec4(clamp(motion, -200.0, 200.0), max(sdd - sd * sd / n, 0.0) / n, det / (sgg.x + sgg.z) / n);
}`;
const MFSMOOTH = MF_COMMON + `
uniform highp sampler2D coarser;
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 own = texelFetch(coarser, p, 0);
    vec3 sum = vec3(0.0);
    for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
        vec4 m = texelFetch(coarser, clamp(p + ivec2(i, j), ivec2(0), ivec2(NODES) - 1), 0);
        sum += vec3(m.xy, 1.0) * (m.w + 1e-4) / (m.z + 0.05) * (i == 0 && j == 0 ? 2.0 : 1.0);
    }
    o = vec4(sum.xy / sum.z, own.zw);
}`;
const MFDIFF = MF_COMMON + `
uniform highp sampler2D now, before, motion, groups;
layout(location = 29) uniform vec4 slack;  // how far a carried colour may lie outside this frame's: share of their range, of the brightness, noise
layout(location = 0) out vec4 o;       // difference to the last frame, how steep the picture is, light change, brightness
layout(location = 1) out vec4 limits;  // lowest and highest colour around, in this frame
void main() {
    vec2 here = 2.0 * gl_FragCoord.xy, there = here + texture(motion, here / CELLS).xy;
    // Changed light (lamps flicker, exposure moves): the colour scales with it.
    float a = textureLod(now, here / CELLS, 3.0).x, b = textureLod(before, there / CELLS, 3.0).x;
    float gain = clamp((a * a - 2.0) / (b * b - 2.0), 0.5, 2.0);
    // The mean over about 4x4 cells: small misplacements on edges and text cancel out.
    o = vec4(0.0, 0.0, gain, 0.0);
    for (int i = 0; i < 4; i++) {
        vec2 to = vec2((i & 1) == 0 ? -1.0 : 1.0, i < 2 ? -1.0 : 1.0);
        vec3 n = textureLod(now, (here + to) / CELLS, 0.0).xyz, m = textureLod(before, (there + to) / CELLS, 0.0).xyz;
        o += 0.25 * vec4(n.x - sqrt(max((m.x * m.x - 6.0) * gain, 0.0) + 6.0), max(dot(n.yz, n.yz), dot(m.yz, m.yz)), 0.0, n.x);
    }
    // Colour carried to a wrong place would linger, most of all in the dark.
    vec2 low = vec2(9.0), high = vec2(-9.0);
    float light = 0.0;
    for (int i = 0; i < 5; i++) {
        vec2 to = i == 4 ? vec2(0.0) : vec2((i & 1) == 0 ? -1.4 : 1.4, i < 2 ? -1.4 : 1.4);
        vec4 q = balance * textureLod(groups, (here + to) / CELLS, 0.0);
        float l = 0.25 * (q.x + q.y + q.z + q.w);
        low = min(low, q.wx - l); high = max(high, q.wx - l); light += 0.2 * l;
    }
    vec2 more = slack.x * (high - low) + slack.y * max(light, 0.0) + slack.z;
    limits = vec4(low - more, high + more);
}`;
const MFCARRY = MF_COMMON + `
uniform highp sampler2D groups, diff, limits, motion, last;
layout(location = 29) uniform vec4 trusting;  // 1 if there is a last frame, noise of the grey picture, tolerance on edges, -
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy), odd = p & 1;
    vec2 at = 0.5 * vec2(p) + 0.5;
    // This frame alone: each colour read bilinearly at its own groups' places.
    vec4 q = balance * vec4(textureLod(groups, at / CELLS, 0.0).x, textureLod(groups, (at - vec2(0.5, 0.0)) / CELLS, 0.0).y,
        textureLod(groups, (at - vec2(0.0, 0.5)) / CELLS, 0.0).z, textureLod(groups, (at - 0.5) / CELLS, 0.0).w);
    vec2 colour = q.wx - 0.25 * (q.x + q.y + q.z + q.w);
    float trust = 0.0;
    vec2 here = 0.5 * gl_FragCoord.xy, there = here + texture(motion, here / CELLS).xy, edge = min(there - AREA.xy, AREA.zw - there);
    if (trusting.x > 0.5 && min(edge.x, edge.y) > 1.0) {
        // Something else is there now (a hand, an edge that hid it): start again. Every
        // needless restart costs the colour detail of that place.
        vec4 d = textureLod(diff, here / CELLS, 0.0), within = textureLod(limits, here / CELLS, 0.0);
        float bound = trusting.y + 0.0012 * d.w * d.w + trusting.z * d.y;
        trust = 1.0 - smoothstep(bound, 2.0 * bound, d.x * d.x);
        // Bilinear: the blur of moving it 24 times a second is what MFUPDATE corrects anyway.
        vec2 old = clamp(d.z * textureLod(last, there / CELLS, 0.0).xy, within.xy, within.zw);
        if (!(abs(old.x) + abs(old.y) < 8.0)) { old = colour; trust = 0.0; }
        colour = mix(colour, old, trust);
    }
    vec4 mine = texelFetch(groups, p >> 1, 0) * balance;
    float value = odd.y == 0 ? (odd.x == 0 ? mine.x - colour.y : mine.y + 0.5 * (colour.x + colour.y))
        : (odd.x == 0 ? mine.z + 0.5 * (colour.x + colour.y) : mine.w - colour.x);
    o = vec4(colour, value, trust);
}`;
const MFUPDATE = MF_COMMON + LIKE_NORMAL + `
uniform highp sampler2D carry;
uniform highp __samplerExternal2DY2YEXT cam;
// Per phase in the cell (4) and gather (4): [first frame x, y, later frames x, y].
layout(location = 40) uniform vec4 taps[64];
layout(location = 30) uniform vec4 look;   // 1: the cell's first colour is red (right camera); noise of the colour: variance at black, per level
// Weights of the brightness around: 1 2 1 each way, in textureGather's order.
const vec4 near[4] = vec4[4](vec4(0.125, 0.25, 0.125, 0.0625), vec4(0.125, 0.0, 0.0, 0.0625), vec4(0.0, 0.0, 0.125, 0.0625), vec4(0.0, 0.0, 0.0, 0.0625));
layout(location = 0) out vec2 o;
layout(location = 1) out vec4 chroma;
const vec3 LIGHT = vec3(0.2126, 0.7152, 0.0722);
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec2 size = 2.0 * CELLS;
    vec4 own = texelFetch(carry, p, 0);
    int k = 16 * ((p.x & 1) + 2 * (p.y & 1));
    vec4 fix = vec4(0.0);
    float around = 0.0;
    for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) {
        vec4 g = textureGather(carry, (vec2(p) + vec2(float(2 * i), float(2 * j))) / size, 2);
        fix += vec4(dot(taps[k], g), dot(taps[k + 1], g), dot(taps[k + 2], g), dot(taps[k + 3], g));
        around += dot(near[2 * j + i], g);
        k += 4;
    }
    o = own.xy + mix(fix.xy, fix.zw, own.w);
    // As the chip shows it: its matrix, tone curve and colour strength (fitted on paired
    // frames, all hues within a few steps of 255), at the chip's own brightness; then the
    // strength CHIPENERGY gives colour. Near black the ratio to the brightness is noise.
    float y = 255.0 * texture(cam, gl_FragCoord.xy / size).x;
    // Colour speckle: a difference to the mean around that noise explains is not shown.
    vec2 mean = 0.25 * (textureLod(carry, (gl_FragCoord.xy + vec2(-1.0, -1.0)) / size, 0.0).xy + textureLod(carry, (gl_FragCoord.xy + vec2(1.0, -1.0)) / size, 0.0).xy
        + textureLod(carry, (gl_FragCoord.xy + vec2(-1.0, 1.0)) / size, 0.0).xy + textureLod(carry, (gl_FragCoord.xy + vec2(1.0, 1.0)) / size, 0.0).xy);
    vec2 detail = o - mean;
    float noise = look.y + look.z * max(around, 0.0);
    vec2 part = (mean + detail * smoothstep(1.0, 9.0, dot(detail, detail) / noise)) * around / (around * around + 7e-6);
    if (look.x > 0.5) part = part.yx;
    vec3 rgb = max(mat3(1.199, -0.216, 0.009, -0.119, 1.281, -0.728, -0.174, -0.065, 1.741) * (1.0 + vec3(part.x, -0.5 * (part.x + part.y), part.y)), 0.02);
    rgb *= max(pow(max(y + 123.5, 1.0) / 72.83, 4.183) - 13.76, 0.5) / dot(rgb, LIGHT);
    rgb = 72.83 * pow(rgb + 13.76, vec3(0.2391)) - 123.5;
    vec2 uv = 1.0228 * (rgb.zx - dot(rgb, LIGHT)) / vec2(1.8556, 1.5748);
    uv = mat2(1.323, -0.056, -0.188, 1.389) * uv * (1.0 - 0.0024 * min(length(uv), 100.0));
    float shown = likeNormal(pictureLight(y / 255.0));
    chroma = vec4((128.0 + mix(1.4, 1.15, smoothstep(0.04, 0.14, shown)) * min(45.0 * shown, 1.0) * uv) / 255.0, 0.0, 1.0);
}`;
const MFWIDE = MF_COMMON + `
uniform highp sampler2D energy, chroma;
layout(location = 0) out vec4 o;
void main() {
    vec2 sum = vec2(0.0);
    for (int i = 0; i < 64; i++) {
        vec2 p = clamp(32.0 * floor(gl_FragCoord.xy) + 4.0 * vec2(float(i & 7), float(i >> 3)) + 2.0, AREA.xy + 2.0, AREA.zw - 2.0) / CELLS;
        sum += textureLod(energy, p, 0.0).zw - textureLod(chroma, p, 0.0).xy;
    }
    o = vec4(sum / 64.0, 0.0, 1.0);
}`;
// MFUPDATE's filters, times 10000: per place in the cell and textureGather the weights for
// a colour seen for the first time (x, y), then for one carried along (x, y). Least squares
// on simulated head motion over photos and coloured text, 0.25 raw pixels of motion error.
const MF_TAPS = [
    280, 8014, 67, -2099, 5591, -32489, 5637, 2469, -56, -423, -146, 251, -402, 1281, -370, 31,
    166, 991, -215, -2508, 5857, -1239, 377, 2783, -20, -10, -86, 245, -565, 160, 77, 5,
    -411, 926, 81, -2207, 683, -1524, 6093, 2314, -95, -43, -81, 256, 114, 109, -508, 10,
    -427, 284, -232, -2722, 692, -56, 439, 2376, -68, -1, -102, 379, 90, -66, 87, -57,
    2985, 3986, -7314, 1257, -6123, 3004, 3322, 1134, -116, -457, 746, -196, 580, -904, -202, 20,
    3887, -775, 742, 760, -14254, 1887, 804, 2489, -207, 165, -52, -214, 708, -218, 19, 78,
    433, 807, -11302, 2013, 812, 5, 3491, 692, 67, -342, 830, -100, -102, 233, -227, 3,
    849, -349, 268, 1747, -1121, 398, 685, 2775, 5, 17, 42, -187, -22, 9, 5, 17,
    -7361, 4655, 2515, 1514, 3070, 2222, -5258, 874, 715, -403, -200, -160, -213, -997, 722, -1,
    -12093, 1371, 461, 2183, 3570, -420, 866, 423, 821, -307, 61, -99, -256, 156, -31, -43,
    788, -365, 2604, 1093, 653, 1457, -11978, 2072, -35, 146, -258, -174, 13, -214, 770, 80,
    -221, -38, 650, 2239, 580, 169, -535, 2238, -5, 43, 3, -151, -13, -12, 18, 23,
    5469, -27807, 5283, 1618, -229, 5897, -179, -1147, -430, 1759, -501, 20, -108, -782, -36, 281,
    5768, -816, 345, 1506, 92, 783, -208, -1373, -535, 124, 97, -63, -107, 4, -81, 342,
    413, -1004, 5487, 1500, -24, 563, 422, -1652, 108, 82, -608, -27, -42, -12, 21, 248,
    391, -27, 195, 1682, 230, 302, 248, -3727, 86, -54, 63, -122, -39, -20, -22, 354
];
// OUTCHIP: the camera's image (video range, as the compositor reads it) times the raw frame's detail, as far as there
// is more of it than noise.
//
// The chip's picture is darker than the normal mode's: its black point is lower, so most
// of its shadows lie below video black, and its light is about half. likeNormal() maps its
// brightness onto the normal mode's: measured on both pictures of one scene at night and,
// for the shadows, of a dark room with a bright window (2026-12-30; within a level there).
// energy.y is that brightness per cell: mixing.w sharpens edges against it, as the normal
// mode's own processing does.
const OUTCHIP = HEADER + LIKE_NORMAL + `
uniform highp __samplerExternal2DY2YEXT cam, prevImg;
uniform highp sampler2D detail, energy;
layout(location = 20) uniform vec4 temporal;
layout(location = 30) uniform vec4 mixing;  // strength, noise factor, brightness, edges
layout(yuv) out vec4 color;
void main() {
    vec2 uv = gl_FragCoord.xy / vec2(OUT_W, OUT_H);
    mediump float share = 1.0;
    highp vec4 e = textureLod(energy, uv, 0.0);
    if (mixing.x > 0.0) {
        highp float x = uv.x * 4656.0, first = floor((x - 2.0) * 0.25);
        mediump float u = x - 4.0 * first;
        mediump vec4 wa = max(1.0 - 0.75 * abs(vec4(0.5, 1.5, 2.5, 3.5) - u), 0.0), wb = max(1.0 - 0.75 * abs(vec4(4.5, 5.5, 6.5, 7.5) - u), 0.0);
        mediump vec4 a = textureLod(detail, vec2((first + 0.5) / 1164.0, uv.y), 0.0), b = textureLod(detail, vec2((first + 1.5) / 1164.0, uv.y), 0.0);
        mediump float d = 2.0 * (dot(a, wa) + dot(b, wb)) / dot(wa + wb, vec4(1.0)) - 1.0;
        share = clamp(1.0 + mixing.x * d * e.x, 0.45, 2.5);
    }
    highp float shown = likeNormal(pictureLight(texture(cam, uv).x));
    // Darkens by half at most: more draws black outlines around bright things.
    shown = max(shown + mixing.w * (0.65 * smoothstep(0.03, 0.12, e.y) + 0.35 * e.x) * (shown - e.y), 0.5 * shown);
    mediump float lum = clamp(tone(shown, mixing.z) * share, 0.0, 1.0);
    if (temporal.y > 0.5) {
        float prev = clamp((texelFetch(prevImg, ivec2(gl_FragCoord.xy), 0).x - 16.0 / 255.0) * (255.0 / 219.0), lum - 0.06, lum + 0.06);
        lum = mix(lum, prev, temporal.x * (1.0 - smoothstep(temporal.z, temporal.w, abs(lum - prev))));
    }
    // Video range (luma 16..235, chroma 16..240 of 255): the compositor's sampler expands it.
    color = vec4((16.0 + 219.0 * lum) / 255.0, clamp((e.zw - 128.0 / 255.0) * clamp(share, 0.5, 1.5) + 128.0 / 255.0, 16.0 / 255.0, 240.0 / 255.0), 1.0);
}`;
// OUTCHIP without the temporal denoiser: its unused half would cost registers.
const OUTCHIP_PLAIN = (() => {
    const old = OUTCHIP.indexOf('    if (temporal.y > 0.5) {'), rest = OUTCHIP.indexOf('    // Video range', old);
    return (OUTCHIP.slice(0, old) + OUTCHIP.slice(rest)).replace(', prevImg;', ';').replace(/^.*vec4 temporal;.*$/m, '');
})();
// The same with the colour gathered over several frames, in the middle (AREA), fading into
// the chip's own towards its border. The chip's colour stays the measure for everything
// wider than about 3 degrees (its white balance, its shading): MFWIDE.
const OUTFRAMES = OUTCHIP_PLAIN.replace('sampler2D detail, energy;', 'sampler2D detail, energy, chroma, wide;')
    .replace('    // Video range', `    highp vec2 border = min(uv - vec2(0.25, 1.0 / 6.0), vec2(0.75, 5.0 / 6.0) - uv);
    // Where it hardly differs from the chip's smooth colour, the difference is mostly noise.
    highp vec2 gain = textureLod(chroma, uv, 0.0).xy + textureLod(wide, uv * vec2(1164.0, 874.0) / vec2(1184.0, 896.0), 0.0).xy - e.zw;
    e.zw += gain * smoothstep(0.0098, 0.0275, length(gain)) * smoothstep(0.004, 0.03, min(border.x, border.y));
    // Video range`);
// OUTGREY (settings.grey, with chip): OUTCHIP in black and white, for the least GPU work.
// CHIPENERGY does not run, so the detail is not weighed against the noise: mixing.y is
// the share of all of it that shows, none of it near black.
const OUTGREY = HEADER + LIKE_NORMAL + `
uniform highp __samplerExternal2DY2YEXT cam;
uniform highp sampler2D detail;
layout(location = 30) uniform vec4 mixing;  // strength, share, brightness
layout(yuv) out vec4 color;
void main() {
    vec2 uv = gl_FragCoord.xy / vec2(OUT_W, OUT_H);
    highp float shown = likeNormal(pictureLight(texture(cam, uv).x));
    mediump float share = 1.0;
    if (mixing.x > 0.0) {
        highp float x = uv.x * 4656.0, first = floor((x - 2.0) * 0.25);
        mediump float u = x - 4.0 * first;
        mediump vec4 wa = max(1.0 - 0.75 * abs(vec4(0.5, 1.5, 2.5, 3.5) - u), 0.0), wb = max(1.0 - 0.75 * abs(vec4(4.5, 5.5, 6.5, 7.5) - u), 0.0);
        mediump vec4 a = textureLod(detail, vec2((first + 0.5) / 1164.0, uv.y), 0.0), b = textureLod(detail, vec2((first + 1.5) / 1164.0, uv.y), 0.0);
        mediump float d = 2.0 * (dot(a, wa) + dot(b, wb)) / dot(wa + wb, vec4(1.0)) - 1.0;
        share = clamp(1.0 + mixing.x * mixing.y * smoothstep(0.04, 0.16, shown) * d, 0.45, 2.5);
    }
    highp float lum = clamp(tone(shown, mixing.z) * share, 0.0, 1.0);
    color = vec4((16.0 + 219.0 * lum) / 255.0, 128.0 / 255.0, 128.0 / 255.0, 1.0);
}`;
const SHOT = `#version 310 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform highp samplerExternalOES img;
layout(location = 0) uniform vec4 tile;
layout(location = 0) out vec4 o;
void main() {
    o = vec4(texture(img, (gl_FragCoord.xy + tile.xy) / max(tile.zw, vec2(1.0))).rgb, 1.0);
}`;
const DUMP = HEADER + `
uniform highp __samplerExternal2DY2YEXT cam;
layout(location = 0) out vec4 o;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) * ivec2(4, 1);
    o = vec4(texelFetch(cam, p, 0).x, texelFetch(cam, p + ivec2(1, 0), 0).x,
        texelFetch(cam, p + ivec2(2, 0), 0).x, texelFetch(cam, p + ivec2(3, 0), 0).x);
}`;

const G = {
    integer: g('glGetIntegerv', 'void', ['uint', 'pointer']),
    string: g('glGetString', 'pointer', ['uint']),
    genTex: g('glGenTextures', 'void', ['int', 'pointer']),
    delTex: g('glDeleteTextures', 'void', ['int', 'pointer']),
    bindTex: g('glBindTexture', 'void', ['uint', 'uint']),
    param: g('glTexParameteri', 'void', ['uint', 'uint', 'int']),
    texStorage: g('glTexStorage2D', 'void', ['uint', 'int', 'uint', 'int', 'int']),
    imageTarget: g('glEGLImageTargetTexture2DOES', 'void', ['uint', 'pointer']),
    genFbo: g('glGenFramebuffers', 'void', ['int', 'pointer']),
    delFbo: g('glDeleteFramebuffers', 'void', ['int', 'pointer']),
    bindFbo: g('glBindFramebuffer', 'void', ['uint', 'uint']),
    attach: g('glFramebufferTexture2D', 'void', ['uint', 'uint', 'uint', 'uint', 'int']),
    status: g('glCheckFramebufferStatus', 'uint', ['uint']),
    drawBuffers: g('glDrawBuffers', 'void', ['int', 'pointer']),
    shader: g('glCreateShader', 'uint', ['uint']),
    source: g('glShaderSource', 'void', ['uint', 'int', 'pointer', 'pointer']),
    compile: g('glCompileShader', 'void', ['uint']),
    shaderiv: g('glGetShaderiv', 'void', ['uint', 'uint', 'pointer']),
    shaderlog: g('glGetShaderInfoLog', 'void', ['uint', 'int', 'pointer', 'pointer']),
    delShader: g('glDeleteShader', 'void', ['uint']),
    program: g('glCreateProgram', 'uint', []),
    attachShader: g('glAttachShader', 'void', ['uint', 'uint']),
    link: g('glLinkProgram', 'void', ['uint']),
    programiv: g('glGetProgramiv', 'void', ['uint', 'uint', 'pointer']),
    programlog: g('glGetProgramInfoLog', 'void', ['uint', 'int', 'pointer', 'pointer']),
    delProgram: g('glDeleteProgram', 'void', ['uint']),
    useProgram: g('glUseProgram', 'void', ['uint']),
    location: g('glGetUniformLocation', 'int', ['uint', 'pointer']),
    uniform1i: g('glUniform1i', 'void', ['int', 'int']),
    genQueries: g('glGenQueries', 'void', ['int', 'pointer']),
    delQueries: g('glDeleteQueries', 'void', ['int', 'pointer']),
    pixelStore: g('glPixelStorei', 'void', ['uint', 'int']),
    genBuf: g('glGenBuffers', 'void', ['int', 'pointer']),
    delBuf: g('glDeleteBuffers', 'void', ['int', 'pointer']),
    bindBuf: g('glBindBuffer', 'void', ['uint', 'uint']),
    mapRange: g('glMapBufferRange', 'pointer', ['uint', 'long', 'long', 'uint']),
    texSub: g('glTexSubImage2D', 'void', ['uint', 'int', 'int', 'int', 'int', 'int', 'uint', 'uint', 'pointer']),
    clearColor: g('glClearColor', 'void', ['float', 'float', 'float', 'float']),
    clear: g('glClear', 'void', ['uint'])
};
const allocate = native(nw, 'AHardwareBuffer_allocate', 'int', ['pointer', 'pointer']);
const release = native(nw, 'AHardwareBuffer_release', 'void', ['pointer']);
const getDisplay = native(egl, 'eglGetCurrentDisplay', 'pointer', []);
const getContext = native(egl, 'eglGetCurrentContext', 'pointer', []);
const queryContext = native(egl, 'eglQueryContext', 'uint', ['pointer', 'pointer', 'int', 'pointer']);
const queryString = native(egl, 'eglQueryString', 'pointer', ['pointer', 'int']);
const createContext = native(egl, 'eglCreateContext', 'pointer', ['pointer', 'pointer', 'pointer', 'pointer']);
const destroyContext = native(egl, 'eglDestroyContext', 'uint', ['pointer', 'pointer']);
const eglError = native(egl, 'eglGetError', 'int', []);
const nativeBuffer = extension('eglGetNativeClientBufferANDROID', 'pointer', ['pointer']);
const createImage = extension('eglCreateImageKHR', 'pointer', ['pointer', 'pointer', 'uint', 'pointer', 'pointer']);
const destroyImage = extension('eglDestroyImageKHR', 'uint', ['pointer', 'pointer']);
const bufferStorage = extension('glBufferStorageEXT', 'void', ['uint', 'long', 'pointer', 'uint']);
const describeBuffer = native(nw, 'AHardwareBuffer_describe', 'void', ['pointer', 'pointer']);
const receiveBuffer = native(nw, 'AHardwareBuffer_recvHandleFromUnixSocket', 'int', ['int', 'pointer']);
const socketFn = native(libc, 'socket', 'int', ['int', 'int', 'int']);
const connectFn = native(libc, 'connect', 'int', ['int', 'pointer', 'uint']);
const closeFn = native(libc, 'close', 'int', ['int']);
const recvFn = native(libc, 'recv', 'long', ['int', 'pointer', 'ulong', 'int']);
const setsockoptFn = native(libc, 'setsockopt', 'int', ['int', 'int', 'int', 'pointer', 'uint']);
const pthreadMutexInit = native(libc, 'pthread_mutex_init', 'int', ['pointer', 'pointer']);
const pthreadCondInit = native(libc, 'pthread_cond_init', 'int', ['pointer', 'pointer']);
const renderers = new Map(), retired = [];
const pendingContexts = new Set();
let running = true, managerErrors = 0, createdContexts = 0, observerApi;
let lastHeartbeat = Date.now();

function floats(values) {
    const memory = Memory.alloc(values.length * 4);
    memory.writeByteArray(new Float32Array(values).buffer);
    return memory;
}
function u32s(values) {
    const memory = Memory.alloc(Math.max(values.length, 1) * 4);
    values.forEach((v, i) => memory.add(i * 4).writeU32(v));
    return memory;
}
function int32s(values) {
    const memory = Memory.alloc(values.length * 4);
    values.forEach((v, i) => memory.add(i * 4).writeS32(v));
    return memory;
}
function attributeList(pairs) {
    const memory = Memory.alloc((pairs.length + 1) * 4);
    pairs.forEach((v, i) => memory.add(i * 4).writeS32(v));
    memory.add(pairs.length * 4).writeS32(0x3038);
    return memory;
}
function checkSettings(s) {
    if (!Array.isArray(s.axes) || s.axes.length !== 2 || s.axes.some(a => !Array.isArray(a) || a.length !== 8 || a.some(v => !Number.isFinite(v))))
        throw Error('Invalid axes');
    if (!Array.isArray(s.model) || s.model.length !== 12 || s.model.some(v => !Number.isFinite(v))) throw Error('Invalid model');
    if (!Array.isArray(s.fade) || s.fade.length !== 4 || s.fade.some(v => !Number.isFinite(v)) || !(s.fade[1] > 0) || !(s.fade[3] > 0))
        throw Error('Invalid fade');
    for (const key of ['sat1', 'sat2'])
        if (!Array.isArray(s[key]) || s[key].length !== 8 || s[key].some(v => !(v >= 0 && v <= 4))) throw Error('Invalid ' + key);
    if (!(s.clipGain >= 0 && s.clipGain <= 100)) throw Error('Invalid clip gain');
    if (!(s.saturation >= 0 && s.saturation <= 4)) throw Error('Invalid saturation');
    if (!(s.edgeGain >= 0 && s.edgeGain <= 50)) throw Error('Invalid edge gain');
    if (!(s.blurSigma >= 0.5 && s.blurSigma <= 3)) throw Error('Invalid blur');
    if (!(s.chipDetail >= 0 && s.chipDetail <= 3)) throw Error('Invalid chip detail');
    if (!(s.chipEdges >= 0 && s.chipEdges <= 8)) throw Error('Invalid chip edges');
    if (!(s.chipTexture >= 0 && s.chipTexture <= 0.5)) throw Error('Invalid chip texture');
    if (!(s.brightness >= 1 && s.brightness <= 4)) throw Error('Invalid brightness');
    if (!(s.denoise in DENOISE)) throw Error('Invalid denoise level');
    if (!(s.colourNoise in COLOUR_NOISE)) throw Error('Invalid colourNoise level');
    if (!(s.temporal in TEMPORAL)) throw Error('Invalid temporal level');
    if (!Array.isArray(s.rawCcm) || s.rawCcm.length !== 9 || s.rawCcm.some(v => !(v >= -8 && v <= 8))) throw Error('Invalid raw colour matrix');
    if (s.rawWb !== 'auto' && (!Array.isArray(s.rawWb) || s.rawWb.length !== 3 || s.rawWb.some(v => !(v > 0 && v <= 8))))
        throw Error('Invalid raw white balance');
    if (!(s.rawWbSmoothing > 0 && s.rawWbSmoothing <= 1)) throw Error('Invalid raw white balance smoothing');
    for (const [key, low, high] of [['rawCurve', 0.001, 2], ['rawSaturation', 0, 4]])
        if (!Array.isArray(s[key]) || s[key].length !== 3 || s[key].some(v => !(v >= low && v <= high))) throw Error('Invalid ' + key);
    if (!(s.rawSharpness >= 0 && s.rawSharpness <= 4)) throw Error('Invalid raw sharpness');
    if (!Array.isArray(s.rawSwapRB) || s.rawSwapRB.length !== 2 || s.rawSwapRB.some(v => typeof v !== 'boolean'))
        throw Error('Invalid raw channel swap');
}
checkSettings(settings);

// One renderer per compositor context that draws passthrough. Its decoding runs
// on a worker thread in our own context, created to share objects with the
// compositor's (camera textures in, our YUV images out) at low GPU priority.
function createRenderer(context) {
const scratch = Memory.alloc(64), descriptor = Memory.alloc(40), attrs = Memory.alloc(20);
const CONTROL_BYTES = 32768;
const control = Memory.alloc(CONTROL_BYTES);
control.writeByteArray(new Uint8Array(CONTROL_BYTES));
const owner = Memory.alloc(Process.pointerSize);
owner.writePointer(context);
const workerLock = Memory.alloc(64), workerWake = Memory.alloc(64);
workerLock.writeByteArray(new Uint8Array(64)); workerWake.writeByteArray(new Uint8Array(64));
if (pthreadMutexInit(workerLock, ptr(0)) !== 0 || pthreadCondInit(workerWake, ptr(0)) !== 0) throw Error('Worker lock failed');
const programs = new Array(27).fill(0), fbos = new Array(23).fill(0), textures = new Array(32).fill(0);
// Raw colour: the helper's socket and buffers (raw_connect / raw_release, worker thread).
const rawViews = [];
let rawSocket = -1;
const outputs = [0, 1, 2, 3].map(() => ({ahb: ptr(0), image: ptr(0)}));
let queries = null, disposed = false, api, own = ptr(0), priority = 0, poseRing = 0;
const display = getDisplay();

// Our context: protection as the compositor's; GLES 3; low priority when offered.
const eglExtensions = queryString(display, 0x3055).readUtf8String().split(' ');
let protectedContent = false;
if (eglExtensions.includes('EGL_EXT_protected_content')) {
    if (!queryContext(display, context, 0x32c0, scratch)) throw Error('Cannot query EGL context protection');
    protectedContent = scratch.readS32() !== 0;
}
if (!eglExtensions.includes('EGL_KHR_no_config_context') || !eglExtensions.includes('EGL_KHR_surfaceless_context'))
    throw Error('EGL lacks no-config or surfaceless contexts');
const base = [0x3098, 3].concat(eglExtensions.includes('EGL_IMG_context_priority') ? [0x3100, 0x3103] : [])
    .concat(protectedContent ? [0x32c0, 1] : []);
for (const extra of [[], [0x30bf, 1, 0x3138, 0x31bf], [0x3138, 0x31bf]]) {
    own = createContext(display, ptr(0), context, attributeList(base.concat(extra)));
    if (!own.isNull()) break;
}
if (own.isNull()) throw Error('Cannot create a shared context: EGL error 0x' + eglError().toString(16));
if (queryContext(display, own, 0x3100, scratch)) priority = scratch.readS32();

function compileShader(type, text) {
    const id = G.shader(type), source = Memory.allocUtf8String(text), array = Memory.alloc(8);
    array.writePointer(source);
    G.source(id, 1, array, ptr(0));
    G.compile(id);
    G.shaderiv(id, 0x8b81, scratch);
    if (scratch.readS32() !== 1) {
        const log = Memory.alloc(8192);
        G.shaderlog(id, 8192, ptr(0), log);
        G.delShader(id);
        throw Error('Shader: ' + log.readUtf8String());
    }
    return id;
}
function link(fragment, samplers) {
    const vs = compileShader(0x8b31, VERTEX);
    let fs = 0, program = 0;
    try {
        fs = compileShader(0x8b30, fragment);
        program = G.program();
        G.attachShader(program, vs); G.attachShader(program, fs); G.link(program);
        G.programiv(program, 0x8b82, scratch);
        if (scratch.readS32() !== 1) {
            const log = Memory.alloc(8192);
            G.programlog(program, 8192, ptr(0), log);
            G.delProgram(program);
            throw Error('Link: ' + log.readUtf8String());
        }
    } finally { G.delShader(vs); if (fs) G.delShader(fs); }
    G.useProgram(program);
    for (const [name, unit] of Object.entries(samplers)) {
        const location = G.location(program, Memory.allocUtf8String(name));
        if (location >= 0) G.uniform1i(location, unit); // the compiler drops unused samplers
    }
    return program;
}
function texture2d(internal, width, height, linear, levels = 1) {
    G.genTex(1, scratch);
    const id = scratch.readU32();
    G.bindTex(0x0de1, id);
    const filter = linear ? 0x2601 : 0x2600;
    G.param(0x0de1, 0x2801, filter); G.param(0x0de1, 0x2800, filter);
    G.param(0x0de1, 0x2802, 0x812f); G.param(0x0de1, 0x2803, 0x812f);
    // EXT_protected_textures: protection must be set before storage.
    if (protectedContent) G.param(0x0de1, 0x8bfa, 1);
    G.texStorage(0x0de1, levels, internal, width, height);
    return id;
}
function framebuffer(attachments, target = 0x0de1) {
    G.genFbo(1, scratch);
    const id = scratch.readU32();
    G.bindFbo(0x8ca9, id);
    attachments.forEach((texture, i) => G.attach(0x8ca9, 0x8ce0 + i, target, texture, 0));
    G.drawBuffers(attachments.length, u32s(attachments.map((_, i) => 0x8ce0 + i)));
    const status = G.status(0x8ca9);
    if (status !== 0x8cd5) throw Error('Framebuffer incomplete: 0x' + status.toString(16));
    return id;
}

// Runs on the worker thread, in our context.
function initialize() {
    try {
        if (!getContext().equals(own)) throw Error('Worker context is not current');
        const extensions = G.string(0x1f03).readUtf8String().split(' ');
        for (const name of ['GL_EXT_YUV_target', 'GL_OES_EGL_image_external_essl3', 'GL_EXT_buffer_storage'])
            if (!extensions.includes(name)) throw Error('Missing ' + name);
        if (!extensions.includes('GL_EXT_color_buffer_half_float') && !extensions.includes('GL_EXT_color_buffer_float'))
            throw Error('Half-float targets are not renderable');
        if (protectedContent && !extensions.includes('GL_EXT_protected_textures'))
            throw Error('Protected context without GL_EXT_protected_textures');
        // Units: 15 camera, 12-14 the three feature images.
        const features = {f0: 12, f1: 13, f2: 14};
        programs[0] = link(DEMOD, {cam: 15});
        programs[1] = link(blurSource(true, settings.blurSigma), features);
        programs[2] = link(blurSource(false, settings.blurSigma, GAIN), features);
        programs[3] = link(OUTPUT, Object.assign({cam: 15, phases: 11, lowLum: 6, prevImg: 5}, features));
        programs[10] = link(LUMHALF, Object.assign({cam: 15, phases: 11}, features));
        programs[4] = link(DUMP, {cam: 15});
        // Raw colour units: 10 the raw view, 9 each pass's main input, 8 the white
        // balance, 7 the 2x2 groups, 6 the smooth colour.
        if (settings.raw) {
            programs[5] = link(BIN2, {raw: 10});
            programs[6] = link(WB, {bins: 9, prev: 8});
            programs[7] = link(OUTRAW, {cam: 15, luma: 9, stats: 11, pixels: 7, wb: 8, colour: 6, prevImg: 5, curve: 4});
            programs[9] = link(CELLS, {groups: 7});
            programs[11] = link(GUIDE, {cells: 9});
            programs[12] = link(smoothSource(2, 1, 64), {guide: 9});
            programs[13] = link(smoothSource(1, 2, 160), {guide: 9});
            programs[14] = link(LUMA, {groups: 7, colour: 6});
            programs[15] = link(STATS, {luma: 9, colour: 6});
            programs[18] = link(BASE, {cam: 15, groups: 7, colour: 6, wb: 8, curve: 4});
            const units = {cam: 15, prevImg: 5, base: 12, dots: 13};
            programs[19] = link(OUTMIX, units);
            const from = OUTMIX.indexOf('    if (temporal.y > 0.5) {'), to = OUTMIX.indexOf('    // Video range', from);
            delete units.prevImg;
            programs[20] = link((OUTMIX.slice(0, from) + OUTMIX.slice(to)).replace(', prevImg;', ';').replace(/^.*vec4 temporal;.*$/m, ''), units);
            programs[16] = link(PIXELS, {raw: 10, colour: 6, stats: 11});
            programs[21] = link(CHIPBIN, {raw: 10});
            programs[22] = link(CHIPDETAIL, {raw: 10, groups: 7});
            programs[23] = link(CHIPENERGY, {cam: 15, groups: 7, detail: 9});
            programs[24] = link(OUTCHIP, {cam: 15, prevImg: 5, detail: 9, energy: 11});
            programs[25] = link(OUTCHIP_PLAIN, {cam: 15, detail: 9, energy: 11});
            programs[26] = link(OUTGREY, {cam: 15, detail: 9});
            // OUTRAW without the temporal denoiser: its unused half would cost registers.
            const start = OUTRAW.indexOf('    if (temporal.y > 0.5) {'), end = OUTRAW.indexOf('    mediump float yr');
            programs[17] = link((OUTRAW.slice(0, start) + OUTRAW.slice(end)).replace(/^.*(prevImg|vec4 temporal);.*$/gm, ''), {cam: 15, luma: 9, stats: 11, pixels: 7, wb: 8, colour: 6, curve: 4});
        }
        programs[8] = link(SHOT, {img: 7});
        const uniform = (program, name) => {
            const location = G.location(program, Memory.allocUtf8String(name));
            if (location < 0) throw Error('Missing uniform ' + name);
            return location;
        };
        const locations = ['axes', 'model', 'fade', 'extra'].map(name => uniform(programs[2], name))
            .concat([uniform(programs[3], 'mode'), uniform(programs[2], 'sat')])
            .concat(settings.raw ? [uniform(programs[6], 'wbp'), uniform(programs[6], 'wbm')] : [-1, -1]);
        // RGBA16F: DEMOD's and BLUR_X's outputs, then BLUR_Y's (sampled bilinearly).
        for (let i = 0; i < 9; i++) textures[i] = texture2d(0x881a, END_W, END_H, i >= 6);
        textures[9] = texture2d(0x8058, SRC_W / 4, SRC_H, false);            // RGBA8 debug luma
        // Phase table: row 0 e^(i*TAU*F*x) for x < SRC_W, row 1 the same for y < SRC_H.
        textures[14] = texture2d(0x8230, SRC_W, 2, false);                   // RG32F
        const table = new Float32Array(SRC_W * 4);
        for (let x = 0; x < SRC_W; x++) {
            const a = 2 * Math.PI * ((0.279807 * x) % 1);
            table[2 * x] = Math.cos(a); table[2 * x + 1] = Math.sin(a);
            table[2 * SRC_W + 2 * x] = x < SRC_H ? Math.cos(a) : 0; table[2 * SRC_W + 2 * x + 1] = x < SRC_H ? Math.sin(a) : 0;
        }
        const tableMemory = Memory.alloc(table.byteLength);
        tableMemory.writeByteArray(table.buffer);
        G.pixelStore(0x0cf5, 4);
        G.texSub(0x0de1, 0, 0, 0, SRC_W, 2, 0x8227, 0x1406, tableMemory);
        descriptor.writeByteArray(new Uint8Array(40));
        descriptor.writeU32(OUT_W); descriptor.add(4).writeU32(OUT_H);
        descriptor.add(8).writeU32(1); descriptor.add(12).writeU32(0x23);
        descriptor.add(16).writeU64(0x300 | (protectedContent ? 0x4000 : 0));
        attrs.writeU32(0x30d2); attrs.add(4).writeU32(1);
        if (protectedContent) { attrs.add(8).writeU32(0x32c0); attrs.add(12).writeU32(1); attrs.add(16).writeU32(0x3038); }
        else attrs.add(8).writeU32(0x3038);
        // Two YUV images per eye: the compositor samples one while we write the other.
        outputs.forEach((output, i) => {
            const result = allocate(descriptor, scratch);
            if (result !== 0) throw Error('YUV AHardwareBuffer allocation failed: ' + result);
            output.ahb = scratch.readPointer();
            output.image = createImage(display, ptr(0), 0x3140, nativeBuffer(output.ahb), attrs);
            if (output.image.isNull()) throw Error('YUV EGLImage creation failed');
            G.genTex(1, scratch); textures[10 + i] = scratch.readU32();
            G.bindTex(0x8d65, textures[10 + i]);
            G.param(0x8d65, 0x2801, 0x2601); G.param(0x8d65, 0x2800, 0x2601);
            G.param(0x8d65, 0x2802, 0x812f); G.param(0x8d65, 0x2803, 0x812f);
            G.imageTarget(0x8d65, output.image);
        });
        fbos[0] = framebuffer([textures[0], textures[1], textures[2]]);
        fbos[1] = framebuffer([textures[3], textures[4], textures[5]]);
        fbos[2] = framebuffer([textures[6], textures[7], textures[8]]);
        fbos[3] = framebuffer([textures[9]]);
        textures[22] = texture2d(0x822d, SRC_W / 2, SRC_H / 2, true);         // R16F half-size luma (denoiser)
        fbos[15] = framebuffer([textures[22]]);
        for (let i = 0; i < 4; i++) fbos[4 + i] = framebuffer([textures[10 + i]], 0x8d65);
        if (settings.raw) {
            // Two white balance texels (ping-pong); the other images serve both eyes in turn.
            for (let i = 0; i < 2; i++) {
                textures[17 + i] = texture2d(0x881a, 1, 1, false);
                fbos[10 + i] = framebuffer([textures[17 + i]]);
                G.clearColor(0, 0, 0, 0);
                G.clear(0x4000);
            }
            const stage = (texture, fbo, ...image) => { textures[texture] = texture2d(...image); fbos[fbo] = framebuffer([textures[texture]]); };
            stage(15, 8, 0x881a, 1164, 874, true, 11);      // CELLS, all mip levels for WB
            stage(16, 9, 0x881a, 1164, 874, true);          // BIN2
            stage(20, 13, 0x881a, 1164, 874, true);        // GUIDE
            stage(21, 14, 0x881a, 1164, 874, false);        // SMOOTH, first
            stage(23, 16, 0x881a, 1164, 874, true);         // SMOOTH, second: the smooth colour
            stage(25, 18, 0x822d, 2328, 1748, true);        // LUMA (R16F)
            stage(27, 19, 0x822d, 4656, 3496, true);        // PIXELS (R16F)
            stage(28, 20, 0x881a, 1164, 874, true);         // STATS
            stage(30, 21, 0x8058, 1164, 3496, true);        // CHIPDETAIL (RGBA8)
            stage(31, 22, 0x881a, 1164, 874, true);         // CHIPENERGY
            for (const i of [24, 29]) {                          // BASE's two, three mip levels
                textures[i] = texture2d(0x881a, 1164, 874, true, 3);
                G.param(0x0de1, 0x2801, 0x2703);
            }
            fbos[17] = framebuffer([textures[24], textures[29]]);
            // The normal mode's tone curve: display value by the root of the linear one.
            textures[26] = texture2d(0x822d, 1024, 1, true);
            const [depth, softness, end] = settings.rawCurve;
            const values = Float32Array.from({length: 1024}, (_, i) => {
                const x = (i / 1023) ** 2;
                return Math.min(Math.max(x - depth * (1 - Math.exp(-x / softness)) * Math.max(1 - x / end, 0), 0), 1) ** (1 / 2.2);
            });
            const curveMemory = Memory.alloc(values.byteLength);
            curveMemory.writeByteArray(values.buffer);
            G.pixelStore(0x0cf5, 4);
            G.texSub(0x0de1, 0, 0, 0, 1024, 1, 0x1903, 0x1406, curveMemory);
        }
        textures[19] = texture2d(0x8058, 1040, 780, false);                  // RGBA8 debug snapshot
        fbos[12] = framebuffer([textures[19]]);
        G.bindFbo(0x8ca9, 0);
        api.shadingRate(extensions.includes('GL_QCOM_shading_rate') && !shadingRate.isNull() ? 1 : 0);
        if (extensions.includes('GL_EXT_disjoint_timer_query') && !imports.glQueryCounterEXT.isNull() && !imports.glGetQueryObjectui64vEXT.isNull()) {
            queries = Memory.alloc(64 * 4);                    // 4 decodes in flight x 8 stamps, per eye
            G.genQueries(64, queries);
            api.timers(queries, queries.add(32 * 4));
        }
        // Ring of uniform-block copies the draw hook fills (pose of an older frame).
        G.integer(0x8a34, scratch);
        const alignment = scratch.readS32();
        if (!(alignment > 0 && alignment <= 4096)) throw Error('Unexpected uniform buffer alignment ' + alignment);
        const stride = Math.ceil(3184 / alignment) * alignment, ringBytes = stride * 4096;
        G.genBuf(1, scratch); poseRing = scratch.readU32();
        G.bindBuf(0x8a11, poseRing);
        bufferStorage(0x8a11, ringBytes, ptr(0), 0xc2);
        const mapping = G.mapRange(0x8a11, 0, ringBytes, 0xc2);
        G.bindBuf(0x8a11, 0);
        if (mapping.isNull()) throw Error('Cannot map the pose ring');
        api.poseRing(poseRing, mapping, stride);
        applySettings();
        api.resources(u32s(programs), int32s(locations), u32s(fbos), u32s(textures));
        send({kind: 'ready', context: context.toString(), ownContext: own.toString(), priority: '0x' + priority.toString(16),
            protectedContent, programs, timers: !!queries});
    } catch (error) {
        api.fail();
        send({kind: 'error', error: String(error)});
    }
}
function applySettings() {
    api.model(floats(settings.model));
    api.axes(0, floats(settings.axes[0]));
    api.axes(1, floats(settings.axes[1]));
    api.fade(floats(settings.fade));
    api.sat(floats(settings.sat1.concat(settings.sat2)));
    api.extra(floats([settings.clipGain, settings.saturation, settings.edgeGain, 0]));
    api.swap(settings.swapEyes ? 1 : 0);
    api.decode(settings.decode ? 1 : 0);
    // Raw colour already has the normal mode's tone curve; the camera's own full-size
    // image is darker (no 2x2 binning) and needs about 1.5.
    api.brightness(settings.brightness * BRIGHTNESS_BASE);
    api.outputSize(OUT_W, OUT_H);
    api.denoise(DENOISE[settings.denoise]);
    api.chromaLod(COLOUR_NOISE[settings.colourNoise]);
    api.temporal(...TEMPORAL[settings.temporal]);
    api.debugSkip(settings.debugSkip | 0);
    api.cameraView(settings.cameraView ? 1 : 0);
    api.lensRadius(settings.lensRadius);
    api.cameraDetail(settings.cameraDetail);
    api.chip(settings.chip && settings.raw ? 1 : 0, settings.chipDetail, settings.chipEdges, settings.chipTexture);
    api.grey(settings.grey ? 1 : 0);
    api.frames(settings.frames && settings.chip && settings.raw ? 1 : 0);
    api.removeDots(settings.removeDots ? 1 : 0);
    api.captureOnly(settings.captureOnly ? 1 : 0);
    api.poseCopy(settings.poseCopy ? 1 : 0);
    const m = settings.rawCcm, fixed = settings.rawWb !== 'auto';
    api.rawParams(floats([m[0], m[1], m[2], 0, m[3], m[4], m[5], 0, m[6], m[7], m[8], 0]),
        floats([...settings.rawCurve, settings.rawSharpness, ...settings.rawSaturation.map(v => v * settings.saturation), 0]),
        floats([fixed ? 1 : 0, settings.rawWbSmoothing, 0, 0]), floats(fixed ? settings.rawWb.concat([1]) : [1, 1, 1, 1]),
        floats(settings.rawSwapRB.map(v => v ? 1 : 0)));
}

// Raw colour, on the worker thread in our context: connect to headset/rawcolour.cpp
// (abstract socket, wire format in headset/rawcolour.h) and import its raw views.
// Colour from several frames (MF*): its programs and images are made when it is first
// switched on and freed when it is switched off, about 130 MB. Worker thread. If anything
// fails, the picture stays as it is without it.
const framesMade = {programs: [], textures: [], fbos: []};
function framesFree() {
    const allowGl = getContext().equals(own);
    for (const id of framesMade.programs) if (allowGl) G.delProgram(id);
    for (const id of framesMade.textures) if (allowGl) { scratch.writeU32(id); G.delTex(1, scratch); }
    for (const id of framesMade.fbos) if (allowGl) { scratch.writeU32(id); G.delFbo(1, scratch); }
    framesMade.programs = []; framesMade.textures = []; framesMade.fbos = [];
}
function framesMake() {
    try {
        const program = (source, samplers) => { framesMade.programs.push(link(source, samplers)); };
        const image = (internal, width, height, levels, linear = true) => {
            const id = texture2d(internal, width, height, linear, levels);
            framesMade.textures.push(id);
            if (levels > 1) G.param(0x0de1, 0x2801, 0x2701);           // linear, nearest mip level
            return id;
        };
        const target = images => { framesMade.fbos.push(framebuffer(images)); };
        program(MFGREY, {groups: 7});
        program(MFMOTION, {now: 0, before: 1, coarser: 2});
        program(MFSMOOTH, {coarser: 2});
        program(MFDIFF, {now: 0, before: 1, motion: 2, groups: 7});
        program(MFCARRY, {motion: 2, diff: 3, limits: 4, last: 5, groups: 7});
        program(MFUPDATE, {carry: 6, cam: 15});
        program(MFWIDE, {energy: 11, chroma: 12});
        program(OUTFRAMES, {cam: 15, detail: 9, energy: 11, chroma: 12, wide: 13});
        // Three of each: one per eye, and one to write the next into.
        for (let i = 0; i < 3; i++) target([image(0x881a, 1164, 874, 5)]);                      // grey, slopes
        const chroma = image(0x822b, 2328, 1748, 1);                                         // RG8
        for (let i = 0; i < 3; i++) target([image(0x822f, 2328, 1748, 1), chroma]);             // RG16F colour
        for (let i = 0; i < 2; i++) target([image(0x881a, 146, 110, 1)]);                       // motion
        target([image(0x881a, 582, 437, 1), image(0x881a, 582, 437, 1)]);                   // difference, limits
        target([image(0x881a, 2328, 1748, 1)]);                                             // carried
        target([image(0x881a, 37, 28, 1)]);                                                 // chroma against the chip's
        G.bindFbo(0x8ca9, 0);
        api.framesReady(u32s(framesMade.programs), u32s(framesMade.fbos), u32s(framesMade.textures), floats(MF_TAPS.map(v => v / 10000)));
    } catch (error) {
        framesFree();
        send({kind: 'frames', error: String(error)});
    }
}
function rawRelease() {
    const allowGl = getContext().equals(own);
    for (const view of rawViews) {
        if (allowGl && view.texture) { scratch.writeU32(view.texture); G.delTex(1, scratch); }
        if (!view.image.isNull()) destroyImage(display, view.image);
        if (!view.ahb.isNull()) release(view.ahb);
    }
    rawViews.length = 0;
    if (rawSocket >= 0) closeFn(rawSocket);
    rawSocket = -1;
    api.setRaw(-1, 0, ptr(0));
}
let rawFailures = 0;
function rawConnect() {
    try {
        rawRelease();
        const fd = socketFn(1, 5 | 0x80000, 0);  // AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC
        if (fd < 0) return;
        rawSocket = fd;
        const name = 'quest3-ir-raw', address = Memory.alloc(110);
        address.writeByteArray(new Uint8Array(110));
        address.writeU16(1);
        address.add(3).writeUtf8String(name);
        if (connectFn(fd, address, 2 + 1 + name.length) !== 0) { rawRelease(); return; }
        const timeout = Memory.alloc(16);
        timeout.writeS64(2); timeout.add(8).writeS64(0);
        setsockoptFn(fd, 1, 20, timeout, 16);  // SO_RCVTIMEO 2 s for the hand-over
        const header = Memory.alloc(64);
        if (Number(recvFn(fd, header, 64, 0)) !== 64 || header.readU32() !== 0x48524951 || header.add(4).readU32() !== 2)
            throw Error('raw colour helper: bad header');
        const perCamera = header.add(8).readU32();
        if (!(perCamera >= 1 && perCamera <= 8) || header.add(24).readU32() !== 1280 || header.add(28).readU32() !== 3988)
            throw Error('raw colour helper: unexpected layout');
        const desc = Memory.alloc(40), ids = [];
        for (let i = 0; i < 2 * perCamera; i++) {
            const view = {ahb: ptr(0), image: ptr(0), texture: 0};
            rawViews.push(view);
            if (receiveBuffer(fd, scratch) !== 0) throw Error('raw colour helper: buffer hand-over failed');
            view.ahb = scratch.readPointer();
            describeBuffer(view.ahb, desc);
            if (desc.readU32() !== 1280 || desc.add(4).readU32() !== 3988 || desc.add(12).readU32() !== 1)
                throw Error('raw colour helper: buffer is not an RGBA8 1280x3988 view');
            const pairs = Memory.alloc(12);
            pairs.writeU32(0x30d2); pairs.add(4).writeU32(1); pairs.add(8).writeU32(0x3038);
            view.image = createImage(display, ptr(0), 0x3140, nativeBuffer(view.ahb), pairs);
            if (view.image.isNull()) throw Error('raw colour: EGLImage creation failed');
            G.genTex(1, scratch); view.texture = scratch.readU32();
            G.bindTex(0x0de1, view.texture);
            G.param(0x0de1, 0x2801, 0x2600); G.param(0x0de1, 0x2800, 0x2600);
            G.param(0x0de1, 0x2802, 0x812f); G.param(0x0de1, 0x2803, 0x812f);
            G.imageTarget(0x0de1, view.image);
            ids.push(view.texture);
        }
        G.bindTex(0x0de1, 0);
        api.setRaw(fd, perCamera, u32s(ids));
        rawFailures = 0;
        send({kind: 'raw', connected: true, buffers: ids.length, cameras: [header.add(32).readS32(), header.add(36).readS32()]});
    } catch (error) {
        rawRelease();
        if (rawFailures++ < 3) send({kind: 'raw', connected: false, error: String(error)});
    }
}

// Runs on the worker thread as it ends, in our context.
function cleanup() {
    if (disposed) return;
    disposed = true;
    rawRelease();
    framesFree();
    const allowGl = getContext().equals(own);
    for (let i = 0; i < textures.length; i++) {
        if (allowGl && textures[i]) { scratch.writeU32(textures[i]); G.delTex(1, scratch); }
        textures[i] = 0;
    }
    for (const output of outputs) {
        if (!output.image.isNull()) { destroyImage(display, output.image); output.image = ptr(0); }
        if (!output.ahb.isNull()) { release(output.ahb); output.ahb = ptr(0); }
    }
    for (let i = 0; i < fbos.length; i++) {
        if (allowGl && fbos[i]) { scratch.writeU32(fbos[i]); G.delFbo(1, scratch); }
        fbos[i] = 0;
    }
    for (let i = 0; i < programs.length; i++) {
        if (allowGl && programs[i]) G.delProgram(programs[i]);
        programs[i] = 0;
    }
    if (allowGl && queries) G.delQueries(64, queries);
    queries = null;
    if (allowGl && poseRing) { scratch.writeU32(poseRing); G.delBuf(1, scratch); }
    poseRing = 0;
    send({kind: 'cleaned', context: context.toString(), glDeletesDeferred: !allowGl});
}

const initializeCallback = new NativeCallback(initialize, 'void', []);
const cleanupCallback = new NativeCallback(cleanup, 'void', []);
const rawConnectCallback = new NativeCallback(rawConnect, 'void', []);
const rawReleaseCallback = new NativeCallback(rawRelease, 'void', []);
const framesMakeCallback = new NativeCallback(framesMake, 'void', []);
const framesFreeCallback = new NativeCallback(framesFree, 'void', []);
const shadingRate = getProc(Memory.allocUtf8String('glShadingRateQCOM'));
const imports = {control, initialize_resources: initializeCallback, release_resources: cleanupCallback,
    raw_connect: rawConnectCallback, raw_release: rawReleaseCallback,
    frames_make: framesMakeCallback, frames_free: framesFreeCallback,
    render_context: owner, worker_lock: workerLock, worker_wake: workerWake,
    glShadingRateQCOM: shadingRate.isNull() ? gl.getExportByName('glFlush') : shadingRate,  // without it never called
    glQueryCounterEXT: getProc(Memory.allocUtf8String('glQueryCounterEXT')),
    glGetQueryObjectui64vEXT: getProc(Memory.allocUtf8String('glGetQueryObjectui64vEXT'))};
for (const name of ['eglGetCurrentContext', 'eglMakeCurrent']) imports[name] = egl.getExportByName(name);
for (const name of ['clock_gettime', 'pthread_create', 'pthread_join', 'pthread_self', 'pthread_mutex_lock', 'pthread_mutex_unlock',
    'pthread_cond_signal', 'pthread_cond_timedwait', 'recv', 'poll', '__errno'])
    imports[name] = libc.getExportByName(name);
for (const name of ['glGetIntegerv', 'glIsEnabled', 'glIsTexture', 'glEnable', 'glDisable', 'glGetUniformLocation',
    'glGetUniformiv', 'glActiveTexture', 'glBindTexture', 'glBindFramebuffer', 'glGetError', 'glViewport', 'glScissor',
    'glUseProgram', 'glUniform4fv', 'glUniform1f', 'glUniform2f', 'glDrawArrays', 'glReadBuffer', 'glReadPixels', 'glPixelStorei', 'glFlush',
    'glFenceSync', 'glClientWaitSync', 'glWaitSync', 'glDeleteSync', 'glGetQueryObjectuiv', 'glGetIntegeri_v',
    'glGetInteger64i_v', 'glBindBuffer', 'glBindBufferRange', 'glGetBufferPointerv', 'glGetBufferParameteriv',
    'glGetUniformIndices', 'glGetActiveUniformsiv', 'glGetActiveUniformBlockiv', 'glGenerateMipmap'])
    imports[name] = gl.getExportByName(name);
let module;
try { module = new CModule(C_SOURCE, imports); }
catch (error) { destroyContext(display, own); throw error; }
const fn = (name, ret, args) => new NativeFunction(module[name], ret, args);
api = {
    heartbeat: fn('heartbeat', 'void', []), stop: fn('stop', 'void', []), fail: fn('fail', 'void', []),
    invalidate: fn('invalidate_program_cache', 'void', []),
    timers: fn('set_timers', 'void', ['pointer', 'pointer']),
    resources: fn('set_resources', 'void', ['pointer', 'pointer', 'pointer', 'pointer']),
    shadingRate: fn('set_shading_rate', 'void', ['uint']),
    model: fn('set_model', 'void', ['pointer']), axes: fn('set_axes', 'void', ['uint', 'pointer']),
    fade: fn('set_fade', 'void', ['pointer']), extra: fn('set_extra', 'void', ['pointer']),
    sat: fn('set_sat', 'void', ['pointer']),
    swap: fn('set_swap', 'void', ['uint']), decode: fn('set_decode', 'void', ['uint']),
    requestDump: fn('request_dump', 'void', ['uint', 'pointer', 'pointer', 'pointer', 'pointer']),
    dumpStatus: fn('dump_status', 'uint', []),
    requestShot: fn('request_shot', 'void', ['uint', 'pointer', 'uint', 'uint', 'uint']), shotStatus: fn('shot_status', 'uint', []),
    captureOnly: fn('set_capture_only', 'void', ['uint']),
    startWorker: fn('start_worker', 'int', ['pointer', 'pointer']), stopWorker: fn('stop_worker', 'void', []),
    poseRing: fn('set_pose_ring', 'void', ['uint', 'pointer', 'uint']),
    stats: fn('stats', 'void', ['pointer']),
    setRaw: fn('set_raw', 'void', ['int', 'uint', 'pointer']),
    rawParams: fn('set_raw_params', 'void', ['pointer', 'pointer', 'pointer', 'pointer', 'pointer']),
    controlSize: fn('control_size', 'uint', []),
    brightness: fn('set_brightness', 'void', ['float']),
    outputSize: fn('set_output_size', 'void', ['uint', 'uint']),
    denoise: fn('set_denoise', 'void', ['float']),
    chromaLod: fn('set_chroma_lod', 'void', ['float']),
    temporal: fn('set_temporal', 'void', ['float', 'float', 'float']),
    cameraDetail: fn('set_camera_detail', 'void', ['float']),
    chip: fn('set_chip', 'void', ['uint', 'float', 'float', 'float']),
    removeDots: fn('set_remove_dots', 'void', ['int']),
    grey: fn('set_grey', 'void', ['uint']),
    frames: fn('set_frames', 'void', ['uint']),
    framesReady: fn('frames_ready', 'void', ['pointer', 'pointer', 'pointer', 'pointer']),
    lensRadius: fn('set_lens_radius', 'void', ['float']),
    cameraView: fn('set_camera_view', 'void', ['uint']),
    debugSkip: fn('set_debug_skip', 'void', ['uint']),
    poseCopy: fn('set_pose_copy', 'void', ['uint'])
};
if (api.controlSize() > CONTROL_BYTES) { destroyContext(display, own); throw Error('Control block too small'); }
control.writeU32(1); // enabled
api.heartbeat();
if (!api.startWorker(display, own)) { destroyContext(display, own); throw Error('Worker thread failed'); }
const statsBuffer = Memory.alloc(52 * 8);
function stats() {
    api.stats(statsBuffer);
    const v = Array.from({length: 52}, (_, i) => Number(statsBuffer.add(i * 8).readU64()));
    return {context: context.toString(), protectedContent, enabled: !!v[0] && !disposed, ready: !!v[1] && !disposed,
        cleaned: disposed, errors: v[3], substitutedDraws: v[4], lastSubstitution: v[5],
        decodes: [v[6], v[7]], swaps: [v[25], v[26]], cameraTextures: [v[8], v[9]],
        gpuUs: {avg: [Math.round(v[10] / 1000), Math.round(v[11] / 1000)], max: [Math.round(v[12] / 1000), Math.round(v[13] / 1000)]},
        cpuUs: {avg: Math.round(v[14] / 1000), max: Math.round(v[15] / 1000)},
        valid: [!!v[16], !!v[17]], inFlight: v[18], glErrors: v[19], decoding: !!v[20],
        passUs: v.slice(21, 25).map(ns => Math.round(ns / 1000)),
        worker: {running: !!v[27], failed: !!v[28], staleTextures: v[29]},
        poseCopies: v[30], poseMissing: v[31],
        poseDrift: v[48] / 1e6, frameStarts: v[47] % 4294967296, unsplitDraws: Math.floor(v[47] / 4294967296),
        raw: v[32] ? {connected: !!v[33], frameSets: v[34], decodes: [v[35], v[36]], unmapped: v[37], late: v[38],
            disagree: v[39], offline: v[40], connects: v[41], textures: [v[42], v[43]],
            passUs: v.slice(44, 47).map(ns => Math.round(ns / 1000)),
            gain: [v[49] % 4294967296 / 1000, Math.floor(v[49] / 4294967296) / 1000],
            exposureMs: [v[50] % 4294967296 / 1000, Math.floor(v[50] / 4294967296) / 1000],
            frames: {state: ['off', 'on', 'failed'][v[51] % 4], pictures: Math.floor(v[51] / 4)}} : undefined};
}
// Stop substituting, let a draw in progress finish, then end the worker (it
// frees its GL objects) and our context. With force (script unload) the worker
// is ended even if a draw is still in the hook: its code must not outlive the
// CModule.
let finished = false;
function finish(force = false) {
    if (finished) return true;
    api.stop();
    for (let i = 0; force && stats().inFlight && i < 50; i++) Thread.sleep(0.002);
    if (stats().inFlight && !force) return false;
    listener.detach();
    api.stopWorker();
    destroyContext(display, own);
    finished = true;
    return true;
}
const listener = Interceptor.attach(gl.getExportByName('glDrawElements'), {onEnter: module.on_enter, onLeave: module.on_leave});
return {api, stats, listener, context, module, imports, control, owner, workerLock, workerWake,
    initializeCallback, cleanupCallback, applySettings, finish};
}

function stopAll() {
    running = false;
    if (observerApi) observerApi.disable();
    for (const renderer of renderers.values()) renderer.api.stop();
}
function failAll(error) {
    managerErrors++;
    stopAll();
    send({kind: 'error', error: String(error)});
}
function retireContext(key) {
    const renderer = renderers.get(key);
    if (!renderer) return;
    renderers.delete(key);
    observerApi.forget(renderer.context);
    retired.push(renderer); // Keep CModule callbacks alive for pending draws.
    (function finishLater() { if (!renderer.finish()) setTimeout(finishLater, 10); })();
}
const discovered = new NativeCallback(context => {
    let pendingKey = null;
    try {
        if (!running) return 0;
        if (Date.now() - lastHeartbeat > 4000) throw Error('Host heartbeat expired');
        const key = context.toString();
        if (renderers.has(key) || pendingContexts.has(key)) return 1;
        if (renderers.size + pendingContexts.size >= 2 || createdContexts >= 16) throw Error('Context budget exhausted');
        pendingContexts.add(key); pendingKey = key;
        createdContexts++;
        const renderer = createRenderer(context);
        renderers.set(key, renderer);
        if (!running) { retireContext(key); return 0; }
        send({kind: 'context', context: key, activeContexts: renderers.size});
        return 1;
    } catch (error) { failAll(error); return 0; }
    finally { if (pendingKey !== null) pendingContexts.delete(pendingKey); }
}, 'int', ['pointer']);
const registry = Memory.alloc(128), registryLock = Memory.alloc(64);
registry.writeByteArray(new Uint8Array(128));
registryLock.writeByteArray(new Uint8Array(64));
if (pthreadMutexInit(registryLock, ptr(0)) !== 0) throw Error('Context registry mutex failed');
const contextImports = {registry, registry_lock: registryLock, context_discovered: discovered,
    eglGetCurrentContext: egl.getExportByName('eglGetCurrentContext'),
    glGetIntegerv: gl.getExportByName('glGetIntegerv'),
    glGetUniformLocation: gl.getExportByName('glGetUniformLocation')};
for (const name of ['pthread_mutex_lock', 'pthread_mutex_trylock', 'pthread_mutex_unlock']) contextImports[name] = libc.getExportByName(name);
const contextModule = new CModule(CONTEXT_SOURCE, contextImports);
observerApi = {disable: new NativeFunction(contextModule.disable, 'void', []),
    forget: new NativeFunction(contextModule.forget, 'void', ['pointer'])};
Interceptor.attach(gl.getExportByName('glDrawElements'), {onEnter: contextModule.observe});
for (const name of ['glLinkProgram', 'glDeleteProgram']) Interceptor.attach(gl.getExportByName(name), {
    onEnter() { for (const renderer of renderers.values()) renderer.api.invalidate(); }
});
// A compositor context going away takes its renderer (and our shared context) along.
Interceptor.attach(egl.getExportByName('eglDestroyContext'), {
    onEnter(args) {
        this.key = args[1].toString();
        const renderer = renderers.get(this.key);
        if (renderer) renderer.api.stop();
    },
    onLeave() { retireContext(this.key); }
});
Interceptor.attach(egl.getExportByName('eglCreateContext'), {
    onLeave(result) { if (!result.isNull()) retireContext(result.toString()); }
});

function stats() {
    const live = Array.from(renderers.values()).map(r => r.stats());
    const contexts = live.concat(retired.map(r => r.stats()));
    return {strategy: 'colour-decode', running, managerErrors, settings,
        enabled: running && live.length > 0 && live.every(c => c.enabled), contexts};
}
rpc.exports.stats = stats;
rpc.exports.heartbeat = () => { lastHeartbeat = Date.now(); for (const r of renderers.values()) r.api.heartbeat(); };
rpc.exports.stop = stopAll;
rpc.exports.dispose = function () {
    stopAll();
    const deferred = [];
    for (const renderer of renderers.values()) if (!renderer.finish(true)) deferred.push(renderer.context.toString());
    for (const renderer of retired) renderer.finish(true);
    return {deferredContexts: deferred};
};
rpc.exports.set = function (values) {
    const next = Object.assign({}, settings, values);
    checkSettings(next);
    if (next.blurSigma !== settings.blurSigma) throw Error('The blur is fixed when the shaders are built');
    if (!!next.raw !== settings.raw) throw Error('Raw colour is chosen when the decoder starts');
    if (String(next.rawCurve) !== String(settings.rawCurve)) throw Error('The raw tone curve is chosen when the decoder starts');
    if (next.outputScale !== settings.outputScale) throw Error('The output size is chosen when the decoder starts');
    Object.assign(settings, next);
    for (const renderer of renderers.values()) renderer.applySettings();
    return settings;
};
// One decode read back (debug): BLUR_Y's feature images and the camera's luma.
rpc.exports.dump = function (eye) {
    if (eye !== 0 && eye !== 1) throw Error('Invalid eye');
    const renderer = Array.from(renderers.values()).find(r => r.stats().ready && r.stats().decodes[eye] > 0);
    if (!renderer) throw Error('No decoding context yet');
    const feature = END_W * END_H * 16;
    const buffers = [Memory.alloc(feature), Memory.alloc(feature), Memory.alloc(feature), Memory.alloc(SRC_W * SRC_H)];
    renderer.api.requestDump(eye, buffers[0], buffers[1], buffers[2], buffers[3]);
    return new Promise((resolve, reject) => {
        const started = Date.now();
        (function poll() {
            const status = renderer.api.dumpStatus();
            if ((status & 0xff) === eye + 1) {
                if (status >> 8) { reject(Error('GL error during readback')); return; }
                buffers.forEach((buffer, part) => send({kind: 'dump', eye, part},
                    buffer.readByteArray(part < 3 ? feature : SRC_W * SRC_H)));
                resolve({eye, parts: 4});
            } else if (Date.now() - started > 3000) reject(Error('Dump timed out'));
            else setTimeout(poll, 20);
        })();
    });
};
// One decoded image as RGB (debug): 1040x780 RGBA8, sent as binary.
rpc.exports.shot = function (eye) {
    if (eye !== 0 && eye !== 1) throw Error('Invalid eye');
    const renderer = Array.from(renderers.values()).find(r => r.stats().ready && r.stats().decodes[eye] > 0);
    if (!renderer) throw Error('No decoding context yet');
    const bytes = 1040 * 780 * 4, buffer = Memory.alloc(bytes);
    renderer.api.requestShot(eye, buffer, 1040, 780, 0);
    return new Promise((resolve, reject) => {
        const started = Date.now();
        (function poll() {
            const status = renderer.api.shotStatus();
            if ((status & 0xff) === eye + 1) {
                send({kind: 'shot', eye, raw: !!(status >> 8)}, buffer.readByteArray(bytes));
                resolve({eye, raw: !!(status >> 8)});
            } else if (Date.now() - started > 3000) reject(Error('Shot timed out'));
            else setTimeout(poll, 20);
        })();
    });
};
// Pictures for the app: both eyes at full size, written as raw RGBA8 files (bottom row
// first) `<prefix>-left-<w>x<h>.rgba` and `-right-`. `camera`: the camera's own image
// (2328x1748 in the normal and the chip colour mode, else 4160x3120), else our decoded image.
rpc.exports.savePictures = function (prefix, camera) {
    camera = camera || settings.cameraView;  // what the wearer sees
    if (typeof prefix !== 'string' || !/^\/dev\/quest3-ir-session\/[A-Za-z0-9_\/.-]+$/.test(prefix) || prefix.includes('..'))
        throw Error('Invalid picture path');
    const renderer = Array.from(renderers.values()).find(r => r.stats().ready);
    if (!renderer) throw Error('No decoding context yet');
    const normal = camera && (settings.captureOnly || settings.chip);
    const width = normal ? 2328 : camera ? SRC_W : OUT_W, height = normal ? 1748 : camera ? SRC_H : OUT_H;
    const bytes = width * height * 4;
    const buffer = Memory.alloc(bytes), files = [];
    function one(eye) {
        renderer.api.requestShot(eye, buffer, width, height, camera ? 1 : 0);
        return new Promise((resolve, reject) => {
            const started = Date.now();
            (function poll() {
                const status = renderer.api.shotStatus();
                if ((status & 0xff) === eye + 1) {
                    const path = `${prefix}-${eye ? 'right' : 'left'}-${width}x${height}.rgba`;
                    try {
                        const file = new File(path, 'wb');
                        file.write(buffer.readByteArray(bytes));
                        file.close();
                    } catch (error) { reject(Error(`Cannot write ${path}: ${error.message}`)); return; }
                    files.push(path);
                    resolve();
                } else if (Date.now() - started > 4000) reject(Error('Picture timed out'));
                else setTimeout(poll, 20);
            })();
        });
    }
    return one(0).then(() => one(1)).then(() => ({files, raw: !!(renderer.api.shotStatus() >> 8)}));
};
registry.writeU32(1);
send({kind: 'armed', strategy: 'colour-decode', watchdogSeconds: 4});
