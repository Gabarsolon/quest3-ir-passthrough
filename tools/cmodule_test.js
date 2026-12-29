'use strict';
// ir-headset --test-cmodule PID: compiles the compositor C module in a throwaway
// process (no GL there: GL imports point at dummy memory and are never called)
// and checks the ingest thread, its futex wake and its join. C_SOURCE and
// IMPORT_NAMES come from the controller.
rpc.exports.test = function () {
    const libc = Process.getModuleByName('libc.so');
    const real = ['clock_gettime', 'open', 'read', 'close', 'memcpy', 'memset', 'syscall',
        'pthread_mutex_lock', 'pthread_mutex_trylock', 'pthread_mutex_unlock', 'pthread_create', 'pthread_join'];
    const control = Memory.alloc(65536); control.writeByteArray(new Uint8Array(65536));
    const init = new NativeFunction(libc.getExportByName('pthread_mutex_init'), 'int', ['pointer', 'pointer']);
    const lock = Memory.alloc(64), fence = Memory.alloc(64);
    lock.writeByteArray(new Uint8Array(64)); fence.writeByteArray(new Uint8Array(64));
    init(lock, ptr(0)); init(fence, ptr(0));
    const imports = {control, ingest_lock: lock, fence_lock: fence};
    for (const name of IMPORT_NAMES) if (!(name in imports))
        imports[name] = real.includes(name) ? libc.getExportByName(name) : Memory.alloc(64);
    const module = new CModule('#define IR_W 1280\n#define IR_H 1024\n' + C_SOURCE, imports);
    const fn = (name, ret, args) => new NativeFunction(module[name], ret, args);
    const result = {loaded: true, exports: Object.keys(module).length, controlSize: fn('control_size', 'uint', [])()};
    const stats = Memory.alloc(46 * 8), read = i => stats.add(i * 8).readU64().toNumber();
    const statsFn = fn('stats', 'void', ['pointer']);
    const start = fn('start_ingest', 'int', []), stop = fn('stop_ingest', 'void', []);
    const direct = fn('set_direct', 'int', ['uint', 'pointer', 'pointer', 'uint', 'pointer']);
    const syscall = new NativeFunction(libc.getExportByName('syscall'), 'long', ['long', 'pointer', 'long', 'long', 'long', 'long', 'long']);
    // 1: no wake word, the thread checks every 2 ms.
    result.pollStarted = start();
    Thread.sleep(0.1);
    statsFn(stats); result.pollThread = read(44); result.pollWakes = read(45);
    let t = Date.now(); stop(); result.pollJoinMs = Date.now() - t;
    // 2: a fake version 2 index: the thread sleeps on its wake word.
    const index = Memory.alloc(4096); index.writeByteArray(new Uint8Array(4096));
    const frame = Memory.alloc(1280 * 1024), frames = Memory.alloc(8), entries = Memory.alloc(8);
    frames.writePointer(frame); entries.writePointer(index.add(16));
    result.direct = direct(0, frames, entries, 1, index.add(8));
    result.wakeStarted = start();
    Thread.sleep(0.05);
    statsFn(stats); const before = read(45);
    for (let i = 0; i < 10; i++) {
        index.add(8).writeU32(index.add(8).readU32() + 1);
        syscall(98, index.add(8), 1, 0x7fffffff, 0, 0, 0);
        Thread.sleep(0.005);
    }
    statsFn(stats); result.wakeThread = read(44); result.wakesFor10 = read(45) - before;
    t = Date.now(); stop(); result.wakeJoinMs = Date.now() - t;
    statsFn(stats); result.stoppedThread = read(44);
    return result;
};
