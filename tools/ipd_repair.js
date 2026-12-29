// IPD overlay repair, loaded into com.oculus.vrruntimeservice (Horizon OS v79 only).
//
// The compositor's IPD overlay (Compositor/InternalLayers/IpdNotifier.cpp) reads the lens
// distance through an IadSensor object kept in a global (tracking init in
// Common/Sensors/Sensor.cpp). That object owns its own sensor direct channel. After the
// compositor restarts, SensorService cleans up a leftover channel of the old process about
// 2 s late. The cleanup unregisters a channel number in the sensors HAL that the new
// compositor's first channel (the overlay's) has just been given. From then on the
// overlay's shared memory never receives another event, so turning the IPD wheel shows
// nothing until the next reboot.
//
// repair() checks whether that channel still receives events. If it does not, it gives the
// same IadSensor object a fresh channel (new ashmem, new channel, rate NORMAL, mapped
// read-only), exactly as the object's own constructor does. The dead channel stays open:
// destroying it would unregister a channel number that another client may own by now.
// Nothing is written unless the library and the object match the v79 layout.

const V79 = {
    globalSlot: 0xc11fa0 - 0x100000,   // DAT_00c11fa0: the IadSensor used by the overlay
    update: 0x570f0c,                  // IpdNotifier update, checked for the v79 bytes
    updateHead: [0xff, 0x03, 0x03, 0xd1, 0xeb, 0x2b, 0x07, 0x6d]
};
const IAD_SENSOR_TYPE = 0x10002;
const EVENT_BYTES = 0x68;

function sameBytes(address, expected) {
    const actual = new Uint8Array(address.readByteArray(expected.length));
    return expected.every((value, index) => actual[index] === value);
}

rpc.exports.repair = function () {
    const module = Process.findModuleByName('libvrruntimeservice.so');
    if (!module) return {status: 'skipped', reason: 'compositor library not found'};
    if (!sameBytes(module.base.add(V79.update), V79.updateHead))
        return {status: 'skipped', reason: 'compositor library is not the v79 one'};
    const object = module.base.add(V79.globalSlot).readPointer();
    if (object.isNull()) return {status: 'skipped', reason: 'no lens sensor object yet'};
    // Layout: std::string package (0x00), int fd (0x18), event memory (0x20),
    // its size (0x28), channel id (0x30).
    if (object.add(0x08).readU64().toNumber() !== 'com.oculus.systemdriver'.length ||
        object.add(0x28).readU64().toNumber() !== EVENT_BYTES || object.add(0x30).readS32() <= 0)
        return {status: 'skipped', reason: 'lens sensor object has an unexpected layout'};
    const events = () => object.add(0x20).readPointer().add(0x0c).readU32();
    const before = events();
    Thread.sleep(1.5);
    if (events() !== before) return {status: 'live', events: events()};

    const android = Process.getModuleByName('libandroid.so'), libc = Process.getModuleByName('libc.so');
    const native = (module, name, result, args) => new NativeFunction(module.getExportByName(name), result, args);
    const getManager = native(android, 'ASensorManager_getInstanceForPackage', 'pointer', ['pointer']);
    const getSensor = native(android, 'ASensorManager_getDefaultSensor', 'pointer', ['pointer', 'int']);
    const createMemory = native(android, 'ASharedMemory_create', 'int', ['pointer', 'size_t']);
    const createChannel = native(android, 'ASensorManager_createSharedMemoryDirectChannel', 'int', ['pointer', 'int', 'size_t']);
    const configure = native(android, 'ASensorManager_configureDirectReport', 'int', ['pointer', 'pointer', 'int', 'int']);
    const mmap = native(libc, 'mmap', 'pointer', ['pointer', 'size_t', 'int', 'int', 'int', 'long']);
    const close = native(libc, 'close', 'int', ['int']);

    const manager = getManager(Memory.allocUtf8String('com.oculus.systemdriver'));
    const sensor = manager.isNull() ? ptr(0) : getSensor(manager, IAD_SENSOR_TYPE);
    if (sensor.isNull()) return {status: 'failed', reason: 'IAD sensor not found'};
    const fd = createMemory(Memory.allocUtf8String('iad_sensor'), EVENT_BYTES);
    if (fd < 0) return {status: 'failed', reason: 'ASharedMemory_create failed'};
    const channel = createChannel(manager, fd, EVENT_BYTES);
    if (channel <= 0) { close(fd); return {status: 'failed', reason: 'direct channel not created'}; }
    const memory = mmap(ptr(0), EVENT_BYTES, 1 /* PROT_READ */, 1 /* MAP_SHARED */, fd, 0);
    if (memory.equals(ptr('0xffffffffffffffff'))) return {status: 'failed', reason: 'mmap failed'};
    const rate = configure(manager, sensor, channel, 1 /* ASENSOR_DIRECT_RATE_NORMAL */);
    if (rate < 0) return {status: 'failed', reason: 'configureDirectReport ' + rate};
    Thread.sleep(0.5);
    const fresh = memory.add(0x0c).readU32();
    if (fresh === 0) return {status: 'failed', reason: 'fresh channel received no events'};
    object.add(0x20).writePointer(memory);
    object.add(0x18).writeS32(fd);
    object.add(0x30).writeS32(channel);
    return {status: 'repaired', channel: channel, events: fresh, ipdMm: memory.add(0x18).readFloat() * 1000};
};
