'use strict';
// OPTIONS, C_SOURCE, SGSR_SOURCE, AA_SOURCE and WARP_SOURCE come from the launcher.
// IR source size: 640x512 stock, 1280x1024 with the full-resolution front cameras.
const IR_W = (OPTIONS.irSize || [640, 512])[0], IR_H = (OPTIONS.irSize || [640, 512])[1];
const SGSR_SIZED = SGSR_SOURCE.replace('const vec2 size = vec2(640.0, 512.0);', 'const vec2 size = vec2(' + IR_W + '.0, ' + IR_H + '.0);');
// Camera buffers are read only. The compositor samples our own YUV images.
const gl = Process.getModuleByName('libGLESv3.so');
const egl = Process.getModuleByName('libEGL.so');
const nw = Process.getModuleByName('libnativewindow.so');
const libc = Process.getModuleByName('libc.so');
const tracking = Process.getModuleByName('libtrackingserviceclients.so');
const native = (m, name, ret, args) => new NativeFunction(m.getExportByName(name), ret, args);
const g = (name, ret, args) => native(gl, name, ret, args);
const getProc = native(egl, 'eglGetProcAddress', 'pointer', ['pointer']);
const extension = (name, ret, args) => {
    const address = getProc(Memory.allocUtf8String(name));
    if (address.isNull()) throw Error('Missing EGL extension ' + name);
    return new NativeFunction(address, ret, args);
};

// Colour looks, as in the VaM DLSS Companion's room looks: the camera's grey
// passes through three colours for black, mid-grey and white (as displayed),
// or a heat ramp. A custom colour 'rrggbb' becomes mid-grey; black stays black
// and white nearly white. Returns irLook: 3 x vec4, mode in [3].
const LOOK_RAMPS = {
    night: [0, 0.03, 0,        0.12, 0.78, 0.16,   0.80, 1, 0.78],
    amber: [0.04, 0.015, 0,    0.86, 0.50, 0.10,   1, 0.95, 0.78],
    blue:  [0, 0.012, 0.045,   0.24, 0.52, 0.82,   0.90, 0.97, 1],
    sepia: [0.05, 0.03, 0.02,  0.62, 0.48, 0.36,   1, 0.96, 0.88]
};
function lookValues(value) {
    let mode = 1, ramp = LOOK_RAMPS[value];
    if (value === 'grey') { mode = 0; ramp = new Array(9).fill(0); }
    else if (value === 'heat') { mode = 2; ramp = new Array(9).fill(0); }
    else if (!ramp) {
        if (typeof value !== 'string' || !/^[0-9a-fA-F]{6}$/.test(value)) throw Error('Invalid look');
        const c = [0, 2, 4].map(i => parseInt(value.substr(i, 2), 16) / 255);
        ramp = [...c.map(v => v * 0.04), ...c, ...c.map(v => v + (1 - v) * 0.75)];
    }
    return [ramp[0], ramp[1], ramp[2], mode, ramp[3], ramp[4], ramp[5], 0, ramp[6], ramp[7], ramp[8], 0];
}
// Shared by the warp and anti-aliasing shaders: grey -> the look -> YUV
// (BT.601, chroma centred on 0.5, like the grey output it replaces). The output keeps
// chroma at half size, where a dark scene's grain turned into squares of colour: the
// chroma comes from a smoothed grey, the luma from the sharp one.
const LOOK_SOURCE = `
uniform vec4 irLook[3];
const vec3 IR_HEAT[6] = vec3[6](vec3(0.0, 0.0, 0.03), vec3(0.33, 0.0, 0.5), vec3(0.82, 0.08, 0.3),
    vec3(1.0, 0.5, 0.0), vec3(1.0, 0.9, 0.2), vec3(1.0, 1.0, 1.0));
bool irColoured() { return irLook[0].a > 0.5; }
vec3 irColour(float y) {
    if (irLook[0].a < 1.5) return y < 0.5 ? mix(irLook[0].rgb, irLook[1].rgb, y * 2.0) : mix(irLook[1].rgb, irLook[2].rgb, y * 2.0 - 1.0);
    float s = y * 5.0; int i = min(int(s), 4); return mix(IR_HEAT[i], IR_HEAT[i + 1], s - float(i));
}
// The mean of p and four bilinear samples 1.7 pixels around it.
float irSmooth(highp sampler2D image, vec2 p) {
    vec2 a = vec2(1.5, 0.75) / vec2(textureSize(image, 0)), b = vec2(-0.75, 1.5) / vec2(textureSize(image, 0));
    return 0.2 * (texture(image, p).r + texture(image, p + a).r + texture(image, p - a).r + texture(image, p + b).r + texture(image, p - b).r);
}
vec4 irOutput(float y, float smoothed) {
    if (!irColoured()) return vec4(y, 0.5, 0.5, 1.0);
    const vec3 weights = vec3(0.299, 0.587, 0.114);
    vec3 rgb = irColour(smoothed);
    float luma = dot(rgb, weights);
    return vec4(dot(irColour(y), weights), clamp(0.5 + 0.564 * (rgb.b - luma), 0.0, 1.0), clamp(0.5 + 0.713 * (rgb.r - luma), 0.0, 1.0), 1.0);
}
`;

const G = {
    integer: g('glGetIntegerv', 'void', ['uint', 'pointer']),
    string: g('glGetString', 'pointer', ['uint']),
    genTex: g('glGenTextures', 'void', ['int', 'pointer']),
    delTex: g('glDeleteTextures', 'void', ['int', 'pointer']),
    bindTex: g('glBindTexture', 'void', ['uint', 'uint']),
    param: g('glTexParameteri', 'void', ['uint', 'uint', 'int']),
    texImage: g('glTexImage2D', 'void', ['uint', 'int', 'int', 'int', 'int', 'int', 'uint', 'uint', 'pointer']),
    texStorage: g('glTexStorage2D', 'void', ['uint', 'int', 'uint', 'int', 'int']),
    imageTarget: g('glEGLImageTargetTexture2DOES', 'void', ['uint', 'pointer']),
    genFbo: g('glGenFramebuffers', 'void', ['int', 'pointer']),
    delFbo: g('glDeleteFramebuffers', 'void', ['int', 'pointer']),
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
    location: g('glGetUniformLocation', 'int', ['uint', 'pointer']),
    genQueries: g('glGenQueries', 'void', ['int', 'pointer']),
    delQueries: g('glDeleteQueries', 'void', ['int', 'pointer'])
};
const allocate = native(nw, 'AHardwareBuffer_allocate', 'int', ['pointer', 'pointer']);
const release = native(nw, 'AHardwareBuffer_release', 'void', ['pointer']);
const getDisplay = native(egl, 'eglGetCurrentDisplay', 'pointer', []);
const getContext = native(egl, 'eglGetCurrentContext', 'pointer', []);
const queryContext = native(egl, 'eglQueryContext', 'uint', ['pointer', 'pointer', 'int', 'pointer']);
const queryString = native(egl, 'eglQueryString', 'pointer', ['pointer', 'int']);
const nativeBuffer = extension('eglGetNativeClientBufferANDROID', 'pointer', ['pointer']);
const createImage = extension('eglCreateImageKHR', 'pointer', ['pointer', 'pointer', 'uint', 'pointer', 'pointer']);
const destroyImage = extension('eglDestroyImageKHR', 'uint', ['pointer', 'pointer']);
const renderers = new Map(), retired = [];
const pendingContexts = new Set();
const mappings = [{mapping: null}, {mapping: null}];
let running = true, managerErrors = 0, createdContexts = 0, observerApi;
// Every ingest thread runs code and reads memory of this script, so each one is
// joined before the script goes away, on dispose and on any other unload.
function stopIngestThreads() {
    for (const renderer of renderers.values()) renderer.stopIngest();
    for (const renderer of retired) renderer.api.stopIngest();
    // Unset (temporal dead zone) when the script failed while starting up.
    try { if (directFrames) directFrames.release(); } catch (e) { }
}
const unloadGuard = {};
Script.bindWeak(unloadGuard, () => { running = false; stopIngestThreads(); });
let lastHeartbeat = Date.now();
let brightness = OPTIONS.brightness === undefined ? 1.0 : Number(OPTIONS.brightness);

// Direct frames (1280x1024): the sensor service's full-size copies and their
// completion index (tools/gammashim), mapped read-only once for all contexts.
// OPTIONS.directFrames = {dir, left: [13 buffer inodes], right: [13]}.
const directFrames = OPTIONS.directFrames ? (() => {
    const spec = OPTIONS.directFrames;
    const openFile = native(libc, 'open', 'int', ['pointer', 'int']);
    const closeFile = native(libc, 'close', 'int', ['int']);
    const mmap = native(libc, 'mmap', 'pointer', ['pointer', 'ulong', 'int', 'int', 'int', 'long']);
    const munmap = native(libc, 'munmap', 'int', ['pointer', 'ulong']);
    const mapped = [];
    function map(path, size) {
        const fd = openFile(Memory.allocUtf8String(path), 0x80000); // O_RDONLY | O_CLOEXEC
        if (fd < 0) throw Error('Cannot open ' + path);
        const address = mmap(ptr(0), size, 1, 1, fd, 0); // PROT_READ, MAP_SHARED
        closeFile(fd);
        if (address.add(1).isNull()) throw Error('Cannot map ' + path);
        mapped.push([address, size]);
        return address;
    }
    function release() { while (mapped.length) { const [address, size] = mapped.pop(); munmap(address, size); } }
    try {
        const index = map(spec.dir + 'index.bin', 4096);
        if (index.readU32() !== 0x31495347) throw Error('Frame index has no GSI1 header');
        const version = index.add(4).readU32();
        const eyes = [spec.left, spec.right].map(inodes => {
            if (!Array.isArray(inodes) || inodes.length < 1 || inodes.length > 13) throw Error('Bad direct frame list');
            const frames = Memory.alloc(13 * 8), entries = Memory.alloc(13 * 8);
            inodes.forEach((inode, i) => {
                let slot = -1;
                for (let j = 0; j < 64 && slot < 0; j++) if (index.add(16 + j * 32).readU64().toNumber() === inode) slot = j;
                if (slot < 0) throw Error('Frame index lacks buffer ' + inode);
                frames.add(i * 8).writePointer(map(spec.dir + inode + '.raw', IR_W * IR_H));
                entries.add(i * 8).writePointer(index.add(16 + slot * 32));
            });
            return {frames, entries, count: inodes.length};
        });
        return {version, eyes, wake: version >= 2 ? index.add(8) : ptr(0), release};
    } catch (e) { release(); throw e; }
})() : null;

// Each native hook owns exactly one EGL context. This also gives each context
// its own GLuint namespace, pose/frame caches, CPU staging and YUV images.
function createRenderer(context) {
const scratch = Memory.alloc(32), descriptor = Memory.alloc(40), attrs = Memory.alloc(20);
const STORAGE_BYTES = 65536;
const storage = Memory.alloc(STORAGE_BYTES);
storage.writeByteArray(new Uint8Array(STORAGE_BYTES));
const owner = Memory.alloc(Process.pointerSize);
owner.writePointer(context);
// Legacy direct-mode records need 136 bytes each. Reserve padding; all writable
// CModule state comes from external memory, including image-mode pose caches.
const poseRecords = Memory.alloc(1024 * 144);
poseRecords.writeByteArray(new Uint8Array(1024 * 144));
const sources = ['left', 'right'].map((eye, i) => ({
    eye, path: Memory.allocUtf8String(OPTIONS.directory + '/' + eye + '.raw'),
    sequence: Memory.allocUtf8String(OPTIONS.directory + '/' + eye + '.raw.rgba.seq'),
    stamp: Memory.allocUtf8String(OPTIONS.directory + '/' + eye + '.raw.stamp'),
    pixels: directFrames ? ptr(0) : Memory.alloc(IR_W * IR_H), upload: 0, yuv: 0, map: 0, mapping: mappings[i].mapping,
    ahbFine: ptr(0), imageFine: ptr(0), yuvFine: 0, antialiasFine: 0,
    ahb: ptr(0), image: ptr(0), antialias: 0, display: 0, table: 0, queries: null
}));
let program = 0, framebuffer = 0, display = ptr(0), api;
let irDelayMs = OPTIONS.irDelayMs;
let poseTracker = ptr(0);
let cubicSupported = false;
let antialiasProgram = 0;
let prepassProgram = 0, prepassFramebuffer = 0;
let disposed = false;
let protectedContent = false;
const imageWarp = OPTIONS.poseCorrection && OPTIONS.poseMethod === 'image';
const createPoseTracker = native(tracking, 'createHeadTrackingFbs', 'pointer', ['ulong']);
const destroyPoseTracker = native(tracking, 'destroyHeadTrackingFbs', 'void', ['ulong', 'pointer']);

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
        throw Error(log.readUtf8String());
    }
    return id;
}

function textureParameters(target) {
    G.param(target, 0x2801, 0x2601);
    G.param(target, 0x2800, 0x2601);
    G.param(target, 0x2802, 0x812f);
    G.param(target, 0x2803, 0x812f);
}

function configureOutput(display, extensions) {
    const eglExtensions = queryString(display, 0x3055);
    if (eglExtensions.isNull()) throw Error('Cannot query EGL output capabilities');
    const supportsProtection = eglExtensions.readUtf8String().split(' ').includes('EGL_EXT_protected_content');
    protectedContent = false;
    if (supportsProtection) {
        if (!queryContext(display, context, 0x32c0, scratch))
            throw Error('Cannot query EGL context protection');
        protectedContent = scratch.readS32() !== 0;
    }
    if (extensions.includes('GL_EXT_protected_textures')) {
        G.integer(0x821e, scratch); // GL_CONTEXT_FLAGS
        if (!!(scratch.readS32() & 0x10) !== protectedContent)
            throw Error('EGL/GL context protection mismatch');
    }
    if (protectedContent && OPTIONS.antialiasing === 'edge' &&
        !extensions.includes('GL_EXT_protected_textures'))
        throw Error('Protected antialiasing requires GL_EXT_protected_textures');
    descriptor.writeByteArray(new Uint8Array(40));
    descriptor.writeU32(OPTIONS.outputSize[0]); descriptor.add(4).writeU32(OPTIONS.outputSize[1]);
    descriptor.add(8).writeU32(1); descriptor.add(12).writeU32(0x23);
    // Never render a protected fragment stage into an unprotected output.
    // These are our IR buffers; native app/camera buffers are not modified.
    descriptor.add(16).writeU64(0x300 | (protectedContent ? 0x4000 : 0));
    attrs.writeU32(0x30d2); attrs.add(4).writeU32(1);
    if (protectedContent) {
        attrs.add(8).writeU32(0x32c0); attrs.add(12).writeU32(1);
        attrs.add(16).writeU32(0x3038);
    } else attrs.add(8).writeU32(0x3038);
}

function allocateAntialias(source, size = OPTIONS.outputSize, key = 'antialias') {
    G.genTex(1, scratch); source[key] = scratch.readU32();
    G.bindTex(0x0de1, source[key]); textureParameters(0x0de1);
    if (protectedContent) {
        // EXT_protected_textures requires setting protection before TexStorage.
        G.param(0x0de1, 0x8bfa, 1);
        G.texStorage(0x0de1, 1, 0x8229, size[0], size[1]);
    } else G.texImage(0x0de1, 0, 0x8229, size[0], size[1],
        0, 0x1903, 0x1401, ptr(0));
}

// One image the compositor samples instead of the camera's, size pixels large.
function allocateOutput(source, size, suffix) {
    descriptor.writeU32(size[0]); descriptor.add(4).writeU32(size[1]);
    const result = allocate(descriptor, scratch);
    if (result !== 0) throw Error('YUV AHardwareBuffer allocation failed: ' + result);
    const ahb = source['ahb' + suffix] = scratch.readPointer();
    const image = source['image' + suffix] = createImage(display, ptr(0), 0x3140, nativeBuffer(ahb), attrs);
    if (image.isNull()) throw Error('YUV EGLImage creation failed');
    G.genTex(1, scratch); source['yuv' + suffix] = scratch.readU32();
    G.bindTex(0x8d65, source['yuv' + suffix]); textureParameters(0x8d65);
    G.imageTarget(0x8d65, image);
}

function compileAntialias() {
    const vs = compileShader(0x8b31, '#version 310 es\nout highp vec2 uv;void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);uv=p;gl_Position=vec4(p*2.0-1.0,0.0,1.0);}');
    let fs = 0;
    try {
        fs = compileShader(0x8b30, '#version 310 es\n#extension GL_EXT_YUV_target : require\nprecision highp float;\n' + LOOK_SOURCE + AA_SOURCE);
        antialiasProgram = G.program();
        G.attachShader(antialiasProgram, vs); G.attachShader(antialiasProgram, fs);
        G.link(antialiasProgram); G.programiv(antialiasProgram, 0x8b82, scratch);
        if (scratch.readS32() !== 1) {
            const log = Memory.alloc(8192);
            G.programlog(antialiasProgram, 8192, ptr(0), log);
            throw Error(log.readUtf8String());
        }
    } finally { G.delShader(vs); if (fs) G.delShader(fs); }
}

// Camera-space pre-pass: optional edge-preserving denoising, each neighbour
// weighted max(0, T - |difference|), then the frame's brightness-match table
// (256 x 1 texture, read once per pixel). irDenoise = (T, radius 0..2, 0, 0).
// Kept cheap: it runs inside the compositor's frame.
const PREPASS_SOURCE = `
uniform highp sampler2D irRaw;
uniform highp sampler2D irTable;
uniform vec4 irDenoise;
layout(location = 0) out vec4 displayValue;
const ivec2 LAST = ivec2(IR_W - 1, IR_H - 1);
float raw(ivec2 p) { return texelFetch(irRaw, clamp(p, ivec2(0), LAST), 0).r; }
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    float c = raw(p), value = c;
    int radius = int(irDenoise.y + 0.5);
    if (radius > 0) {
        float t = max(irDenoise.x, 0.004), total = c * t, weights = t;
        for (int dy = -2; dy <= 2; dy++) {
            if (abs(dy) > radius) continue;
            for (int dx = -2; dx <= 2; dx++) {
                if (abs(dx) > radius || (dx == 0 && dy == 0)) continue;
                float v = raw(p + ivec2(dx, dy));
                float w = max(t - abs(v - c), 0.0);
                total += w * v; weights += w;
            }
        }
        value = total / weights;
    }
    float x = clamp(value, 0.0, 1.0) * 255.0;
    int i = min(int(x), 254);
    float a = texelFetch(irTable, ivec2(i, 0), 0).r, b = texelFetch(irTable, ivec2(i + 1, 0), 0).r;
    displayValue = vec4(mix(a, b, x - float(i)), 0.0, 0.0, 1.0);
}`;

function allocateTexture(format, type, internal, width = IR_W, height = IR_H) {
    G.genTex(1, scratch); const texture = scratch.readU32();
    G.bindTex(0x0de1, texture); textureParameters(0x0de1);
    if (protectedContent) {
        G.param(0x0de1, 0x8bfa, 1);
        G.texStorage(0x0de1, 1, internal, width, height);
    } else G.texImage(0x0de1, 0, internal, width, height, 0, format, type, ptr(0));
    return texture;
}

// Returns false (pre-pass off, IR unchanged) when this context cannot run it.
function setupPrepass(extensions) {
    if (protectedContent && !extensions.includes('GL_EXT_protected_textures')) return false;
    const vs = compileShader(0x8b31, '#version 310 es\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.0-1.0,0.0,1.0);}');
    let fs = 0;
    try {
        fs = compileShader(0x8b30, '#version 310 es\nprecision highp float;\n#define IR_W ' + IR_W + '\n#define IR_H ' + IR_H + '\n' + PREPASS_SOURCE);
        prepassProgram = G.program();
        G.attachShader(prepassProgram, vs); G.attachShader(prepassProgram, fs); G.link(prepassProgram);
        G.programiv(prepassProgram, 0x8b82, scratch);
        if (scratch.readS32() !== 1) {
            const log = Memory.alloc(8192);
            G.programlog(prepassProgram, 8192, ptr(0), log);
            throw Error('Pre-pass link: ' + log.readUtf8String());
        }
    } finally { G.delShader(vs); if (fs) G.delShader(fs); }
    for (const source of sources) {
        source.display = allocateTexture(0x1903, 0x1401, 0x8229);
        // 256 x 1 float table, read with texelFetch: float textures need nearest filtering to be complete.
        source.table = allocateTexture(0x1903, 0x1406, 0x822e, 256, 1);
        G.param(0x0de1, 0x2801, 0x2600); G.param(0x0de1, 0x2800, 0x2600);
    }
    G.genFbo(1, scratch); prepassFramebuffer = scratch.readU32();
    const where = name => G.location(prepassProgram, Memory.allocUtf8String(name));
    api.prepass(prepassProgram, prepassFramebuffer, sources[0].display, sources[1].display,
        sources[0].table, sources[1].table, where('irRaw'), where('irTable'), where('irDenoise'));
    // GPU timestamps around the pass, to measure what it costs the compositor.
    if (timerSupported && extensions.includes('GL_EXT_disjoint_timer_query')) {
        const ids = [Memory.alloc(32), Memory.alloc(32)];
        for (let i = 0; i < 2; i++) { G.genQueries(8, ids[i]); sources[i].queries = ids[i]; }
        api.timerQueries(ids[0], ids[1]);
    }
    return true;
}

function warpConstants() {
    if (!imageWarp) return '';
    const constant = (name, values, type) => '#define ' + name + ' ' + type + '(' +
        values.map(value => Number(value).toExponential(12)).join(',') + ')\n';
    return OPTIONS.warpParameters.map((eye, i) =>
        constant('IR_ROTATION_' + i, eye.rotation, 'mat3') +
        constant('IR_PROJECTION_' + i, eye.projection, 'vec3') +
        constant('IR_RADIAL_A_' + i, eye.distortion.slice(0, 4), 'vec4') +
        constant('IR_RADIAL_B_' + i, eye.distortion.slice(4, 6), 'vec2') +
        constant('IR_TANGENTIAL_' + i, eye.distortion.slice(6, 8), 'vec2') +
        constant('IR_SIZE_' + i, eye.size, 'vec2')).join('');
}

function initialize() {
    if (OPTIONS.calibration && sources.some(s => s.mapping === null)) return;
    try {
        const extensions = G.string(0x1f03).readUtf8String().split(' ');
        display = getDisplay();
        configureOutput(display, extensions);
        if (extensions.includes('GL_EXT_clip_cull_distance') || extensions.includes('GL_APPLE_clip_distance')) {
            G.integer(0x0d32, scratch);
            const count = scratch.readS32();
            if (count < 0 || count > 8) throw Error('Unsupported clip-plane count ' + count);
            api.clips(count);
        }
        cubicSupported = extensions.includes('GL_IMG_texture_filter_cubic');
        if (OPTIONS.filter === 'cubic' && !cubicSupported)
            throw Error('Cubic filtering requires GL_IMG_texture_filter_cubic');
        if (OPTIONS.calibration && !extensions.includes('GL_OES_texture_float_linear'))
            throw Error('Float calibration maps require GL_OES_texture_float_linear');
        const vs = compileShader(0x8b31, '#version 310 es\nout highp vec2 uv;void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);uv=p;gl_Position=vec4(p*2.0-1.0,0.0,1.0);}');
        // Camera texture coordinates invert the visible direction of rotation.
        const transforms = ['', 'p=vec2(p.y,1.0-p.x);', 'p=vec2(1.0-p.x,1.0-p.y);', 'p=vec2(1.0-p.y,p.x);'];
        const transform = transforms[OPTIONS.rotate / 90] + (OPTIONS.mirror ? 'p.x=1.0-p.x;' : '');
        const crop = OPTIONS.stretch ? [1, 1] : (OPTIONS.rotate % 180 === 90 ? [0.6006872852, 1] : [1, 0.9385738832]);
        const fit = 'p=(p-0.5)*vec2(' + crop.map(v => v.toFixed(8)).join(',') + ')+0.5;';
        const coordinates = OPTIONS.calibration
            ? (imageWarp ? 'p=warpCoordinates(p);' : 'p=texture(irMapping,p).rg;')
            : transform + fit;
        const output = OPTIONS.antialiasing === 'edge' ? 'out vec4 color;' : 'layout(yuv) out vec4 color;';
        const fragment = '#version 310 es\n#extension GL_EXT_YUV_target : require\n#define SGSR_SHARPNESS ' + Number(OPTIONS.sgsrSharpness).toFixed(6) + '\nprecision highp float;in highp vec2 uv;uniform highp sampler2D irImage;uniform highp sampler2D irMapping;uniform vec2 irRange;uniform int irFilter;' + output + '\n' + SGSR_SIZED + '\n' + LOOK_SOURCE + '\n' + (imageWarp ? warpConstants() + WARP_SOURCE : '') + '\nvoid main(){vec2 p=(uv-0.5)/' + Number(OPTIONS.zoom).toFixed(6) + '+0.5;' + coordinates + 'float sampleY=irFilter==2?sgsrLuma(p):texture(irImage,p).r;float y=clamp((sampleY-irRange.x)*irRange.y,0.0,1.0);bool outside=any(lessThan(p,vec2(0.0)))||any(greaterThan(p,vec2(1.0)));if(outside)y=0.0;' + (OPTIONS.antialiasing === 'edge' ? 'color=vec4(y,0.5,0.5,1.0)' : 'float s=y;if(irColoured()&&!outside)s=clamp((irSmooth(irImage,p)-irRange.x)*irRange.y,0.0,1.0);color=irOutput(y,s)') + ';}';
        let fs = 0;
        try {
            fs = compileShader(0x8b30, fragment);
            program = G.program();
            G.attachShader(program, vs); G.attachShader(program, fs); G.link(program);
            G.programiv(program, 0x8b82, scratch);
            if (scratch.readS32() !== 1) {
                const log = Memory.alloc(8192);
                G.programlog(program, 8192, ptr(0), log);
                throw Error(log.readUtf8String());
            }
        } finally {
            G.delShader(vs); if (fs) G.delShader(fs);
        }
        G.genFbo(1, scratch); framebuffer = scratch.readU32();
        for (const source of sources) {
            if (OPTIONS.antialiasing === 'edge') allocateAntialias(source);
            if (OPTIONS.calibration) {
                G.genTex(1, scratch); source.map = scratch.readU32();
                G.bindTex(0x0de1, source.map); textureParameters(0x0de1);
                G.texImage(0x0de1, 0, 0x8230, 640, 512, 0, 0x8227, 0x1406, source.mapping);
            }
            G.genTex(1, scratch); source.upload = scratch.readU32();
            G.bindTex(0x0de1, source.upload); textureParameters(0x0de1);
            G.texImage(0x0de1, 0, 0x8229, IR_W, IR_H, 0, 0x1903, 0x1401, ptr(0));
            allocateOutput(source, OPTIONS.outputSize, '');
            // The format keeps colour at half size: a colour look gets a larger image.
            if (OPTIONS.lookSize) {
                allocateOutput(source, OPTIONS.lookSize, 'Fine');
                if (OPTIONS.antialiasing === 'edge') allocateAntialias(source, OPTIONS.lookSize, 'antialiasFine');
            }
        }
        const imageLocation = G.location(program, Memory.allocUtf8String('irImage'));
        const rangeLocation = G.location(program, Memory.allocUtf8String('irRange'));
        api.filterLocation(G.location(program, Memory.allocUtf8String('irFilter')));
        if (imageWarp) api.warpLocations(
            G.location(program, Memory.allocUtf8String('irPoseTop')),
            G.location(program, Memory.allocUtf8String('irPoseBottom')),
            G.location(program, Memory.allocUtf8String('irEye')));
        if (OPTIONS.antialiasing === 'edge') {
            compileAntialias();
            api.antialias(antialiasProgram, sources[0].antialias, sources[1].antialias,
                G.location(antialiasProgram, Memory.allocUtf8String('irResolvedImage')));
        }
        if (OPTIONS.lookSize) api.fine(sources[0].yuvFine, sources[1].yuvFine, sources[0].antialiasFine, sources[1].antialiasFine,
            OPTIONS.lookSize[0], OPTIONS.lookSize[1]);
        api.lookLocations(G.location(program, Memory.allocUtf8String('irLook')),
            antialiasProgram ? G.location(antialiasProgram, Memory.allocUtf8String('irLook')) : -1);
        if (OPTIONS.calibration) api.maps(sources[0].map, sources[1].map,
            G.location(program, Memory.allocUtf8String('irMapping')));
        let prepass = false;
        try { prepass = setupPrepass(extensions); }
        catch (error) { send({kind: 'prepass-error', error: String(error)}); }
        api.resources(program, framebuffer, sources[0].upload, sources[1].upload,
            sources[0].yuv, sources[1].yuv, imageLocation, rangeLocation,
            OPTIONS.outputSize[0], OPTIONS.outputSize[1]);
        send({kind: 'ready', strategy: 'owned-yuv-native', context: context.toString(), protectedContent, program, framebuffer, prepass});
    } catch (error) {
        api.fail();
        send({kind: 'error', error: String(error)});
    }
}

function cleanup(allowGl = true) {
    if (disposed) return;
    if (allowGl && !getContext().equals(context)) throw Error('Refusing GL cleanup in another context');
    // NativeFunction calls release the JS lock. A second teardown callback may
    // therefore arrive while the first is releasing tracking/EGL resources.
    disposed = true;
    // The ingest thread uses the pose tracker. This runs on the draw thread as soon as
    // it sees the stop flag, which can be before the script has stopped that thread.
    if (api) api.stopIngest();
    if (!poseTracker.isNull()) { destroyPoseTracker(9, poseTracker); poseTracker = ptr(0); }
    for (const source of sources) {
        for (const texture of [source.upload, source.yuv, source.map, source.antialias, source.display, source.table,
            source.yuvFine, source.antialiasFine]) {
            if (allowGl && texture) { scratch.writeU32(texture); G.delTex(1, scratch); }
        }
        source.upload = 0; source.yuv = 0; source.map = 0; source.antialias = 0; source.display = 0; source.table = 0;
        source.yuvFine = 0; source.antialiasFine = 0;
        if (allowGl && source.queries) G.delQueries(8, source.queries);
        source.queries = null;
        for (const key of ['image', 'imageFine']) if (!source[key].isNull()) { destroyImage(display, source[key]); source[key] = ptr(0); }
        for (const key of ['ahb', 'ahbFine']) if (!source[key].isNull()) { release(source[key]); source[key] = ptr(0); }
    }
    if (allowGl && framebuffer) { scratch.writeU32(framebuffer); G.delFbo(1, scratch); }
    if (allowGl && program) G.delProgram(program);
    if (allowGl && antialiasProgram) G.delProgram(antialiasProgram);
    if (allowGl && prepassFramebuffer) { scratch.writeU32(prepassFramebuffer); G.delFbo(1, scratch); }
    if (allowGl && prepassProgram) G.delProgram(prepassProgram);
    framebuffer = 0; program = 0; antialiasProgram = 0; prepassFramebuffer = 0; prepassProgram = 0;
    send({kind: 'cleaned', context: context.toString(), glDeletesDeferred: !allowGl});
}

const initializeCallback = new NativeCallback(initialize, 'void', []);
const cleanupCallback = new NativeCallback(cleanup, 'void', []);
// Exact-build historical tracking query, validated against its v9 interface.
// Guards the per-eye frame rings between the ingest timer and the draw thread.
const ingestLock = Memory.alloc(64);
ingestLock.writeByteArray(new Uint8Array(64));
if (native(libc, 'pthread_mutex_init', 'int', ['pointer', 'pointer'])(ingestLock, ptr(0)) !== 0)
    throw Error('Ingest mutex failed');
// Ingest thread only: memory ordering for direct frames (full_fence in the C module).
const fenceLock = Memory.alloc(64);
fenceLock.writeByteArray(new Uint8Array(64));
if (native(libc, 'pthread_mutex_init', 'int', ['pointer', 'pointer'])(fenceLock, ptr(0)) !== 0)
    throw Error('Fence mutex failed');
const imports = {control: storage, pose_records: poseRecords, ingest_lock: ingestLock, fence_lock: fenceLock, initialize_resources: initializeCallback, release_resources: cleanupCallback,
    render_context: owner, eglGetCurrentContext: egl.getExportByName('eglGetCurrentContext'),
    historical_pose: tracking.base.add(0x66954),
    glBufferStorageEXT: getProc(Memory.allocUtf8String('glBufferStorageEXT')),
    glQueryCounterEXT: getProc(Memory.allocUtf8String('glQueryCounterEXT')),
    glGetQueryObjectui64vEXT: getProc(Memory.allocUtf8String('glGetQueryObjectui64vEXT'))};
const timerSupported = !imports.glQueryCounterEXT.isNull() && !imports.glGetQueryObjectui64vEXT.isNull();
for (const name of ['clock_gettime', 'open', 'read', 'close', 'memcpy', 'syscall',
    'pthread_mutex_lock', 'pthread_mutex_trylock', 'pthread_mutex_unlock', 'pthread_create', 'pthread_join', 'pthread_self'])
    imports[name] = libc.getExportByName(name);
for (const name of ['glGetIntegerv', 'glGetBooleanv', 'glIsEnabled', 'glEnable', 'glDisable',
    'glGetUniformLocation', 'glGetUniformiv', 'glActiveTexture', 'glBindTexture', 'glTexParameteri', 'glBindSampler',
    'glBindFramebuffer', 'glFramebufferTexture2D', 'glCheckFramebufferStatus', 'glGetError',
    'glBindBuffer', 'glPixelStorei', 'glTexSubImage2D', 'glViewport', 'glColorMask',
    'glUseProgram', 'glUniform1i', 'glUniform2f', 'glUniform4f', 'glUniform4fv', 'glDrawArrays', 'glGetIntegeri_v', 'glGetInteger64i_v',
    'glGetBufferPointerv', 'glGetBufferParameteriv', 'glIsBuffer', 'glGenBuffers', 'glDeleteBuffers', 'glBufferData', 'glBufferSubData',
    'glBindBufferRange', 'glGetUniformIndices', 'glGetActiveUniformsiv', 'glGetActiveUniformBlockiv',
    'glMapBufferRange', 'glFenceSync', 'glClientWaitSync', 'glDeleteSync', 'glGetQueryObjectuiv']) imports[name] = gl.getExportByName(name);
const module = new CModule('#define IR_W ' + IR_W + '\n#define IR_H ' + IR_H + '\n' + C_SOURCE, imports);
api = {
    configure: new NativeFunction(module.configure, 'void', ['pointer', 'pointer', 'pointer', 'pointer', 'pointer', 'pointer', 'int', 'int']),
    resources: new NativeFunction(module.set_resources, 'void', ['uint', 'uint', 'uint', 'uint', 'uint', 'uint', 'int', 'int', 'uint', 'uint']),
    fine: new NativeFunction(module.set_fine, 'void', ['uint', 'uint', 'uint', 'uint', 'uint', 'uint']),
    fineLooks: new NativeFunction(module.set_fine_looks, 'void', ['uint']),
    heartbeat: new NativeFunction(module.heartbeat, 'void', []),
    delay: new NativeFunction(module.set_delay, 'void', ['uint']),
    filter: new NativeFunction(module.set_filter, 'void', ['uint']),
    clips: new NativeFunction(module.set_clip_count, 'void', ['uint']),
    filterLocation: new NativeFunction(module.set_filter_location, 'void', ['int']),
    warpLocations: new NativeFunction(module.set_warp_locations, 'void', ['int', 'int', 'int']),
    antialias: new NativeFunction(module.set_antialias, 'void', ['uint', 'uint', 'uint', 'int']),
    pose: new NativeFunction(module.configure_pose, 'void', ['pointer', 'pointer', 'uint', 'pointer', 'pointer']),
    poseAge: new NativeFunction(module.set_pose_age, 'void', ['uint']),
    poseMethod: new NativeFunction(module.set_pose_method, 'void', ['uint']),
    frameSelect: new NativeFunction(module.set_frame_select, 'void', ['uint']),
    brightness: new NativeFunction(module.set_brightness, 'void', ['double']),
    match: new NativeFunction(module.set_match, 'void', ['uint']),
    look: new NativeFunction(module.set_look, 'void', ['pointer']),
    lookLocations: new NativeFunction(module.set_look_locations, 'void', ['int', 'int']),
    denoise: new NativeFunction(module.set_denoise, 'void', ['uint']),
    prepass: new NativeFunction(module.set_prepass, 'void', ['uint', 'uint', 'uint', 'uint', 'uint', 'uint', 'int', 'int', 'int']),
    timerQueries: new NativeFunction(module.set_timer_queries, 'void', ['pointer', 'pointer']),
    controlSize: new NativeFunction(module.control_size, 'uint', []),
    maps: new NativeFunction(module.set_maps, 'void', ['uint', 'uint', 'int']),
    stop: new NativeFunction(module.stop, 'void', []),
    fail: new NativeFunction(module.fail, 'void', []),
    cleanupCurrent: new NativeFunction(module.cleanup_current, 'int', []),
    invalidate: new NativeFunction(module.invalidate_program_cache, 'void', []),
    stats: new NativeFunction(module.stats, 'void', ['pointer']),
    ingest: new NativeFunction(module.ingest, 'void', []),
    direct: new NativeFunction(module.set_direct, 'int', ['uint', 'pointer', 'pointer', 'uint', 'pointer']),
    startIngest: new NativeFunction(module.start_ingest, 'int', []),
    stopIngest: new NativeFunction(module.stop_ingest, 'void', []),
    trackStart: new NativeFunction(module.track_start, 'void', ['pointer', 'uint', 'uint', 'pointer', 'uint']),
    trackCount: new NativeFunction(module.track_count, 'uint', []),
    nativeTrackCount: new NativeFunction(module.native_track_count, 'uint', []),
    quiesce: new NativeFunction(module.quiesce, 'void', [])
};
api.configure(sources[0].path, sources[1].path, sources[0].sequence, sources[1].sequence,
    sources[0].pixels, sources[1].pixels, OPTIONS.normalize ? 1 : 0, OPTIONS.swapEyes ? 1 : 0);
api.delay(irDelayMs);
const filterModes = ['linear', 'cubic', 'sgsr'];
api.filter(filterModes.indexOf(OPTIONS.filter));
api.poseMethod({shadow: 0, direct: 1, image: 2}[OPTIONS.poseMethod]);
api.frameSelect(OPTIONS.frameSelect === 'closest' ? 1 : 0);
api.brightness(brightness);
if (api.controlSize() > STORAGE_BYTES) throw Error('Control block larger than its storage');
const denoiseLevels = ['off', 'low', 'medium', 'high'];
api.match(OPTIONS.brightnessMatch === false ? 0 : 1);
const lookBuffer = Memory.alloc(48);
function applyLook(value) { lookBuffer.writeByteArray(new Float32Array(lookValues(value)).buffer); api.look(lookBuffer); }
applyLook(OPTIONS.look || 'grey');
api.fineLooks(OPTIONS.fineLooks ? 1 : 0);
api.denoise(Math.max(0, denoiseLevels.indexOf(OPTIONS.denoise || 'off')));
if (OPTIONS.poseCorrection) {
    const extrinsics = Memory.alloc(14 * 4);
    extrinsics.writeByteArray(new Float32Array(OPTIONS.cameraPoses.flat()).buffer);
    poseTracker = createPoseTracker(9);
    if (poseTracker.isNull()) throw Error('Historical tracking interface unavailable');
    if (!poseTracker.readPointer().readPointer().equals(tracking.base.add(0x66954))) {
        destroyPoseTracker(9, poseTracker); poseTracker = ptr(0);
        throw Error('Historical tracking interface changed');
    }
    api.pose(poseTracker, extrinsics, OPTIONS.poseAgeMs, sources[0].stamp, sources[1].stamp);
}
if (directFrames) directFrames.eyes.forEach((eye, i) => {
    if (!api.direct(i, eye.frames, eye.entries, eye.count, directFrames.wake)) throw Error('Direct frames unsupported by the C module');
});
// New IR frames are read and staged by the module's own ingest thread (with
// direct frames it sleeps until the sensor service finishes one), so the
// compositor's draw thread only selects a slot and starts a GPU copy. The
// script's timer is the fallback if the thread cannot be created.
let ingestTimer = api.startIngest() ? null : setInterval(() => {if (!disposed) api.ingest();}, 2);
// Diagnostic head-pose track for measuring camera latency. The requester
// creates posetrack.bin (mode 0666; the compositor cannot create files there)
// and writes "<id> <ms>" to posetrack.req in the frame directory. Each new id
// records the head pose every ~2 ms for <ms>, then fills posetrack.bin with
// 48-byte records (requested ns, sampled ns, rotation xyzw, position xyz, pad),
// and nativetrack.bin (also pre-created) with the left eye's native camera-row
// changes (96-byte records, see record_native).
// Failures are reported and never stop IR.
const trackRequest = OPTIONS.directory + '/posetrack.req';
let track = null, trackLastId = null;
let trackTimer = poseTracker.isNull() ? null : setInterval(() => {
    if (disposed) return;
    try {
        if (track) {
            if (Date.now() < track.until) return;
            const count = api.trackCount();
            const done = track; track = null;
            const natives = api.nativeTrackCount();
            File.writeAllBytes(OPTIONS.directory + '/posetrack.bin', done.buffer.readByteArray(count * 48));
            try {
                File.writeAllBytes(OPTIONS.directory + '/nativetrack.bin', done.natives.readByteArray(natives * 96));
            } catch (e) { send({kind: 'posetrack-error', message: 'nativetrack: ' + String(e.message || e)}); }
            send({kind: 'posetrack', id: done.id, samples: count, nativeSamples: natives});
            return;
        }
        let text;
        try { text = File.readAllText(trackRequest).trim(); } catch (e) { return; }
        const [id, msText] = text.split(/\s+/);
        if (!id || id === trackLastId) return;
        trackLastId = id;
        const ms = Math.min(Math.max(parseInt(msText, 10) || 0, 100), 30000);
        const capacity = Math.ceil(ms / 2) + 64;
        const nativeCapacity = Math.ceil(ms / 5) + 64;
        track = {id, buffer: Memory.alloc(capacity * 48), natives: Memory.alloc(nativeCapacity * 96),
            until: Date.now() + ms + 200};
        api.trackStart(track.buffer, capacity, ms, track.natives, nativeCapacity);
    } catch (e) {
        track = null;
        send({kind: 'posetrack-error', message: String(e.message || e)});
    }
}, 250);
function stopIngest() {
    api.stopIngest();
    if (ingestTimer !== null) {clearInterval(ingestTimer); ingestTimer = null;}
    if (trackTimer !== null) {clearInterval(trackTimer); trackTimer = null;}
    api.quiesce();
}
const statsBuffer = Memory.alloc(46 * 8);
function stats() {
    api.stats(statsBuffer);
    const values = Array.from({length: 46}, (_, i) => Number(statsBuffer.add(i * 8).readU64()));
    return {strategy: 'owned-yuv-native', sourceSize: [IR_W, IR_H], outputSize: OPTIONS.outputSize, irDelayMs,
        context: context.toString(), protectedContent, inFlight: values[26],
        enabled: !!values[0] && !disposed, ready: !!values[1] && !disposed,
        cleaned: !!values[2] || disposed, errors: values[3], substitutedDraws: values[4],
        poseCorrection: !!OPTIONS.poseCorrection, poseMethod: OPTIONS.poseMethod, poseCorrectedDraws: values[15],
        poseSamples: values[16], poseFailures: values[17], poseAgeMs: values[18],
        imageRemaps: values.slice(20, 22), nativePoseChanges: values.slice(22, 24),
        latchedFrames: values.slice(24, 26),
        drawThread: {refreshes: values[27], refreshAvgUs: Math.round(values[28] / 1000),
            refreshMaxUs: Math.round(values[29] / 1000), uploadSkips: values[32]},
        ingest: {frames: values[30], avgUs: Math.round(values[31] / 1000),
            thread: ['timer', 'poll', 'wake'][values[44]], wakes: values[45], direct: !!values[42], tornFrames: values[43]},
        exposureGridErrorUs: [Math.round(values[33] / 1000), Math.round(values[34] / 1000)],
        correctionDeg: [+(values[35] * 5.7296e-5).toFixed(3), +(values[36] * 5.7296e-5).toFixed(3)], frameSelect: OPTIONS.frameSelect,
        filter: filterModes[values[19]], sgsrSharpness: OPTIONS.sgsrSharpness, antialiasing: OPTIONS.antialiasing,
        brightness, denoise: denoiseLevels[values[37]], brightnessMatch: !!values[38],
        noiseLevel: +(values[39] / 1e6).toFixed(4),
        prepassGpuUs: {avg: Math.round(values[40] / 1000), max: Math.round(values[41] / 1000)},
        refreshes: values[5], lastSubstitution: values[6], sources: sources.map((s, i) =>
            ({eye: s.eye, uploads: values[7 + i], sequence: values[9 + i],
                changedSamples: values[13 + i], valid: !!values[11 + i]}))};
}
const listener = Interceptor.attach(gl.getExportByName('glDrawElements'), {onEnter: module.on_enter, onLeave: module.on_leave});
return {api, stats, listener, cleanup, context, sources, module, imports, stopIngest, ingestLock, fenceLock,
    storage, poseRecords, owner, initializeCallback, cleanupCallback,
    setDelay(value) {api.delay(value); irDelayMs = value;}, applyLook,
    supportsCubic() {return cubicSupported;}};
}

function stopAll() {
    running = false;
    if (observerApi) observerApi.disable();
    for (const renderer of renderers.values()) {renderer.api.stop(); renderer.stopIngest();}
}

function failAll(error) {
    managerErrors++;
    stopAll();
    send({kind: 'error', error: String(error)});
}

function retireContext(key) {
    const renderer = renderers.get(key);
    if (!renderer) return;
    renderer.api.stop();
    renderer.stopIngest();
    renderer.listener.detach();
    renderers.delete(key);
    observerApi.forget(renderer.context);
    retired.push(renderer); // Keep CModule callbacks alive for pending foreign draws.
    function finish() {
        if (renderer.stats().inFlight) {setTimeout(finish, 10); return;}
        // A context destroyed on another thread must never receive GL deletes
        // through that thread's current context. EGL/AHB references are released
        // independently; GL names then follow their native context/share lifetime.
        if (!renderer.stats().cleaned) renderer.cleanup(false);
        for (const source of renderer.sources) source.pixels = null;
    }
    finish();
}

const discovered = new NativeCallback(context => {
    let pendingKey = null;
    try {
        if (!running) return 0;
        if (Date.now() - lastHeartbeat > 4000) throw Error('Host heartbeat expired');
        const key = context.toString();
        if (renderers.has(key) || pendingContexts.has(key)) return 1;
        if (renderers.size + pendingContexts.size >= 8 || createdContexts >= 64) throw Error('Context budget exhausted; returning to RGB');
        // Reserve the budget before native calls can let another JS thread in.
        pendingContexts.add(key); pendingKey = key;
        createdContexts++;
        const renderer = createRenderer(context);
        renderers.set(key, renderer);
        if (!running) {retireContext(key); return 0;}
        send({kind: 'context', context: key, activeContexts: renderers.size});
        return 1;
    } catch (error) {failAll(error); return 0;}
    finally {if (pendingKey !== null) pendingContexts.delete(pendingKey);}
}, 'int', ['pointer']);
const registry = Memory.alloc(128), registryLock = Memory.alloc(64);
registry.writeByteArray(new Uint8Array(128));
registryLock.writeByteArray(new Uint8Array(64));
const initMutex = native(libc, 'pthread_mutex_init', 'int', ['pointer', 'pointer']);
if (initMutex(registryLock, ptr(0)) !== 0) throw Error('Context registry mutex failed');
const contextImports = {registry, registry_lock: registryLock, context_discovered: discovered,
    eglGetCurrentContext: egl.getExportByName('eglGetCurrentContext'),
    glGetIntegerv: gl.getExportByName('glGetIntegerv'),
    glGetUniformLocation: gl.getExportByName('glGetUniformLocation')};
for (const name of ['pthread_mutex_lock', 'pthread_mutex_trylock', 'pthread_mutex_unlock']) contextImports[name] = libc.getExportByName(name);
const contextModule = new CModule(CONTEXT_SOURCE, contextImports);
observerApi = {disable: new NativeFunction(contextModule.disable, 'void', []),
    forget: new NativeFunction(contextModule.forget, 'void', ['pointer'])};
const observer = Interceptor.attach(gl.getExportByName('glDrawElements'), {onEnter: contextModule.observe});

// Invalidate numeric-program caches when the native renderer relinks or deletes
// programs, including through a context in the same share group.
for (const name of ['glLinkProgram', 'glDeleteProgram']) Interceptor.attach(gl.getExportByName(name), {
    onEnter() {for (const renderer of renderers.values()) renderer.api.invalidate();}
});
Interceptor.attach(egl.getExportByName('eglDestroyContext'), {
    onEnter(args) {
        this.key = args[1].toString();
        const renderer = renderers.get(this.key);
        this.prepared = false;
        // The context's mapped frame rings die with it: stop writing first.
        if (renderer) renderer.stopIngest();
        if (renderer && getContext().equals(renderer.context)) {
            renderer.api.stop();
            this.prepared = !!renderer.api.cleanupCurrent();
        }
    },
    onLeave(result) {if (this.prepared || !result.isNull()) retireContext(this.key);}
});
Interceptor.attach(egl.getExportByName('eglCreateContext'), {
    onLeave(result) {if (!result.isNull()) retireContext(result.toString());}
});

function stats() {
    const live = Array.from(renderers.values()).map(renderer => renderer.stats());
    const contexts = live.concat(retired.map(renderer => renderer.stats()));
    const latest = contexts.slice().sort((a,b) => b.lastSubstitution - a.lastSubstitution)[0];
    const sum = name => contexts.reduce((total,item) => total + item[name], 0);
    const pairs = name => [0,1].map(eye => contexts.reduce((total,item) => total + item[name][eye], 0));
    return {strategy: 'owned-yuv-contexts', sourceSize: [IR_W, IR_H], outputSize: OPTIONS.outputSize,
        directFrames: !!directFrames,
        enabled: running && live.every(item => item.enabled), ready: live.some(item => item.ready),
        cleaned: !running && contexts.every(item => item.cleaned), errors: managerErrors + sum('errors'),
        substitutedDraws: sum('substitutedDraws'), refreshes: sum('refreshes'),
        lastSubstitution: latest ? latest.lastSubstitution : 0,
        poseCorrection: !!OPTIONS.poseCorrection, poseMethod: OPTIONS.poseMethod,
        poseCorrectedDraws: sum('poseCorrectedDraws'), poseSamples: sum('poseSamples'),
        poseFailures: sum('poseFailures'), poseAgeMs: OPTIONS.poseAgeMs, irDelayMs: OPTIONS.irDelayMs,
        imageRemaps: pairs('imageRemaps'), nativePoseChanges: pairs('nativePoseChanges'), latchedFrames: pairs('latchedFrames'),
        filter: OPTIONS.filter, sgsrSharpness: OPTIONS.sgsrSharpness, antialiasing: OPTIONS.antialiasing,
        brightness,
        drawThread: latest ? latest.drawThread : null, ingest: latest ? latest.ingest : null,
        sources: [0,1].map(eye => ({eye: ['left','right'][eye],
            uploads: contexts.reduce((total,item) => total + item.sources[eye].uploads, 0),
            changedSamples: contexts.reduce((total,item) => total + item.sources[eye].changedSamples, 0),
            sequence: latest ? latest.sources[eye].sequence : 0,
            valid: latest ? latest.sources[eye].valid : false})), contexts};
}
rpc.exports.stats = stats;
rpc.exports.heartbeat = () => {lastHeartbeat = Date.now(); for (const renderer of renderers.values()) renderer.api.heartbeat();};
rpc.exports.stop = stopAll;
rpc.exports.dispose = function () {
    stopAll();
    const deferred = [];
    for (const renderer of renderers.values()) {
        if (renderer.stats().inFlight) {deferred.push(renderer.context.toString()); continue;}
        renderer.listener.detach();
        if (!renderer.stats().cleaned) {
            if (!renderer.api.cleanupCurrent()) {
                deferred.push(renderer.context.toString());
                renderer.cleanup(false);
            }
        }
    }
    stopIngestThreads();
    return {deferredGlContexts: deferred};
};
rpc.exports.setdelay = function (value) {
    if (!Number.isInteger(value) || value < 0 || value > 200) throw Error('Invalid delay');
    OPTIONS.irDelayMs = value;
    for (const renderer of renderers.values()) renderer.setDelay(value);
};
rpc.exports.setposeage = function (value) {
    if (!Number.isInteger(value) || value < 0 || value > 100) throw Error('Invalid pose age');
    OPTIONS.poseAgeMs = value;
    for (const renderer of renderers.values()) renderer.api.poseAge(value);
};
rpc.exports.setbrightness = function (value) {
    if (typeof value !== 'number' || !(value >= 0 && value <= 4)) throw Error('Invalid brightness');
    brightness = value; OPTIONS.brightness = value;
    for (const renderer of renderers.values()) renderer.api.brightness(value);
};
rpc.exports.setlook = function (value) {
    lookValues(value);
    OPTIONS.look = value;
    for (const renderer of renderers.values()) renderer.applyLook(value);
};
rpc.exports.setfinelooks = function (value) {
    if (value !== 'on' && value !== 'off') throw Error('Invalid fine looks');
    OPTIONS.fineLooks = value === 'on';
    for (const renderer of renderers.values()) renderer.api.fineLooks(value === 'on' ? 1 : 0);
};
rpc.exports.setdenoise = function (value) {
    const levels = ['off', 'low', 'medium', 'high'];
    if (!levels.includes(value)) throw Error('Invalid denoise level');
    OPTIONS.denoise = value;
    for (const renderer of renderers.values()) renderer.api.denoise(levels.indexOf(value));
};
rpc.exports.setmatch = function (value) {
    if (value !== 'on' && value !== 'off') throw Error('Invalid brightness match');
    OPTIONS.brightnessMatch = value === 'on';
    for (const renderer of renderers.values()) renderer.api.match(value === 'on' ? 1 : 0);
};
rpc.exports.setframeselect = function (value) {
    if (value !== 'closest' && value !== 'newest') throw Error('Invalid frame selection');
    OPTIONS.frameSelect = value;
    for (const renderer of renderers.values()) renderer.api.frameSelect(value === 'closest' ? 1 : 0);
};
rpc.exports.setfilter = function (value) {
    const modes = ['linear','cubic','sgsr'];
    if (!modes.includes(value)) throw Error('Invalid filter');
    if (value === 'cubic' && Array.from(renderers.values()).some(renderer => !renderer.supportsCubic())) throw Error('Cubic filtering is unsupported');
    OPTIONS.filter = value;
    for (const renderer of renderers.values()) renderer.api.filter(modes.indexOf(value));
};
function armIfReady() {
    if (running && (!OPTIONS.calibration || mappings.every(source => source.mapping !== null))) registry.writeU32(1);
}
rpc.exports.setmap = function (eye, data) {
    if (eye !== 0 && eye !== 1) throw Error('Invalid eye');
    if (data.byteLength !== 640 * 512 * 8) throw Error('Invalid calibration map size');
    const mapping = Memory.alloc(data.byteLength);
    mapping.writeByteArray(data);
    mappings[eye].mapping = mapping;
    armIfReady();
};
rpc.exports.setmapchunk = function (eye, offset, data) {
    if (eye !== 0 && eye !== 1) throw Error('Invalid eye');
    const size = 640 * 512 * 8, source = mappings[eye];
    if (!Number.isInteger(offset) || offset < 0 || !data.byteLength || offset + data.byteLength > size)
        throw Error('Invalid calibration map chunk');
    if (offset === 0) {
        source.pendingMap = Memory.alloc(size);
        source.pendingBytes = 0;
    }
    if (!source.pendingMap || offset !== source.pendingBytes) throw Error('Calibration chunks out of order');
    source.pendingMap.add(offset).writeByteArray(data);
    source.pendingBytes += data.byteLength;
    // Rendering must not see a partly transferred map.
    if (source.pendingBytes === size) {
        source.mapping = source.pendingMap;
        source.pendingMap = null;
        armIfReady();
    }
};
armIfReady();
send({kind: 'armed', strategy: 'owned-yuv-contexts', watchdogSeconds: 4});
