// Native Shell APIs are fixtures here: this suite proves extension ownership
// and locked-screen capture refusal, never graphical acceptance.
// Run with GNOME's own interpreter: gjs -m this-file extension-source-path strings-js-path.
import FileIO from 'gi://Gio';

function equal(actual, expected) {
    if (actual !== expected)
        throw new Error(`Expected ${String(expected)}, received ${String(actual)}`);
}
function deepEqual(actual, expected) {
    equal(JSON.stringify(actual), JSON.stringify(expected));
}
async function rejects(promise, predicate) {
    try {
        await promise;
    } catch (error) {
        if (predicate(error))
            return;
        throw error;
    }
    throw new Error('Expected the operation to reject');
}
const assert = {equal, deepEqual, rejects};
if (ARGV.length !== 2)
    throw new Error('Supply the production GNOME extension source path and the strings.js the build generated beside it');
const {str} = await import(FileIO.File.new_for_path(ARGV[1]).get_uri());
const [loaded, contents] = FileIO.File.new_for_path(ARGV[0]).load_contents(null);
if (!loaded)
    throw new Error('Could not read extension source');

const source = new TextDecoder('utf-8', {fatal: true}).decode(contents)
    .replace(/^import .*;$/gm, '')
    .replace('export default class PutgdExtension', 'globalThis.PutgdExtension = class PutgdExtension');
const resident = ':1.50';
const residentPid = 1000;
const helperPid = 2000;
let timerSerial = 0, signalSerial = 10;
const timers = new Map();
class Widget {
    constructor(p = {}) {Object.assign(this, {visible: true, text: ''}, p); this._s = new Map();}
    connect(n, fn) {const sid = ++signalSerial; this._s.set(sid, [n, fn]); return sid;}
    disconnect(sid) {this._s.delete(sid);}
    set_text(t) {this.text = t;}
    set_position(x, y) {this.x = x; this.y = y;}
    get_preferred_width() {return [40, Math.max(40, this.text.length * 7)];}
    destroy() {this._s.clear();}
}
const context = {
    Clutter: {EVENT_PROPAGATE: 0, EVENT_STOP: 1},
    Gio: {_promisify() {}, Cancellable: class {cancel() {}}, DBusCallFlags: {NONE: 0},
        DBus: {session: {call_sync(_service, _path, _iface, method) {
            return {deep_unpack: () => [method === 'GetNameOwner' ? resident : residentPid]};
        }}}},
    GLib: {Variant: class {constructor(_type, value) {this.value = value;}}, VariantType: class {},
        SOURCE_REMOVE: false, SOURCE_CONTINUE: true, PRIORITY_DEFAULT: 0,
        timeout_add(_prio, delay, fn) {const id = ++timerSerial; timers.set(id, {delay, fn}); return id;},
        source_remove(id) {timers.delete(id); return true;}},
    Shell: {Screenshot: class {}}, GObject: {registerClass: cls => cls},
    St: {Widget, Label: class extends Widget {}},
    Extension: class {},
    Main: {sessionMode: new Widget({isLocked: false}), panel: new Widget({height: 32}), layoutManager: null},
    global: {display: new Widget({focus_window: null, get_current_monitor: () => 1})},
    Meta: {},
};
const {Clutter, Gio, GLib, Shell, GObject, St, Extension, Main, global, Meta} = context;
eval(source);
context.PutgdExtension = globalThis.PutgdExtension;

function fixture() {
    const extension = new context.PutgdExtension();
    Object.assign(extension, {_enabled: true, _requests: new Map(), _copyEpoch: 0, _revision: 1,
        _uiProcess: 0, _uiProcessOwner: null});
    let layouts = 0;
    extension._layout = async () => {layouts++; return [];};
    return {extension, layouts: () => layouts};
}
function focused(pid) {
    const actor = {};
    return {get_pid: () => pid, get_compositor_private: () => actor, minimized: false,
        get_frame_rect: () => ({x: 10, y: 20, width: 30, height: 40})};
}
function register(extension, pid, sender = resident) {
    return new Promise(resolve => extension.SetUiProcessAsync([pid], {
        get_sender: () => sender, get_parameters: () => ({deep_unpack: () => [pid]}),
        return_value: value => resolve(JSON.parse(value.value[0])),
    }));
}
function bridge(extension, method, parameters, sender = resident) {
    return new Promise(resolve => extension[method](parameters, {
        get_sender: () => sender, get_parameters: () => ({deep_unpack: () => parameters}),
        return_value: value => resolve(JSON.parse(value.value[0])),
    }));
}
async function flush() {for (let i = 0; i < 40; i++) await Promise.resolve();}
function tick(delay) {
    for (const [tid, entry] of [...timers]) {
        if (entry.delay === delay) {
            timers.delete(tid);
            if (entry.fn() === GLib.SOURCE_CONTINUE) timers.set(tid, entry);
        }
    }
}
let serial = 0;
const id = () => `00000000-0000-0000-0000-${String(++serial).padStart(12, '0')}`;

// 1. Resident & registered helper windows rejected before layout; foreign caller cannot replace helper identity.
const own = fixture();
context.global.display.focus_window = focused(residentPid);
await assert.rejects(own.extension._prepare(id(), 'window', resident), e => e.bridgeCode === 'capture_target');
assert.equal(own.layouts(), 0);
print('PASS resident PID rejection before layout');

const helper = fixture();
assert.deepEqual(await register(helper.extension, helperPid), {});
context.global.display.focus_window = focused(helperPid);
await assert.rejects(helper.extension._prepare(id(), 'window', resident), e => e.bridgeCode === 'capture_target');
assert.equal(helper.layouts(), 0);
assert.equal((await register(helper.extension, 3000, ':1.99')).error.code, 'bridge_unauthorized');
await assert.rejects(helper.extension._prepare(id(), 'window', resident), e => e.bridgeCode === 'capture_target');
print('PASS helper PID rejection and unauthorized caller refusal');

// 2. Locked screen refuses capture countdown and disable-on-lock answers session_locked.
{
    const tokens = {surfaceRaised: '#2a2a2a', text: '#f0f0ec', borderStrong: '#737373'};
    const chrome = [];
    context.Main.layoutManager = {
        monitors: [{index: 0, x: 0, y: 0, width: 1920, height: 1080}, {index: 1, x: 1920, y: 0, width: 2560, height: 1440}],
        primaryIndex: 0,
        addTopChrome: actor => chrome.push(actor),
        removeChrome: actor => chrome.splice(chrome.indexOf(actor), 1),
    };
    const {extension} = fixture();
    const locked = id();
    const ending = bridge(extension, 'CountdownAsync', [locked, JSON.stringify({seconds: 3, appearance: {tokens}})]);
    await flush();
    tick(1000); tick(1000);
    context.Main.sessionMode.isLocked = true;
    tick(1000);
    assert.equal((await ending).error.code, 'session_locked');
    context.Main.sessionMode.isLocked = false;
    assert.equal(chrome.length, 0);
    print('PASS countdown ending on locked screen answers session_locked');

    const disabledByLock = id();
    const lockedOut = bridge(extension, 'CountdownAsync', [disabledByLock, JSON.stringify({seconds: 10, appearance: {tokens}})]);
    await flush();
    assert.equal(chrome.length, 1);
    Object.assign(extension, {_bindings: new Map(), _dbus: {emit_signal() {}, unexport() {}}});
    context.Main.sessionMode.isLocked = true;
    extension.disable();
    assert.equal((await lockedOut).error.code, 'session_locked');
    assert.equal(chrome.length, 0);
    context.Main.sessionMode.isLocked = false;
    print('PASS lock disabling extension mid-countdown answers session_locked');
}

// 3. Hotkeys are allowed in NORMAL, POPUP and OVERVIEW, never on lock/unlock/login/system-modal (#3765).
{
    context.Shell.ActionMode = {
        NONE: 0,
        NORMAL: 1 << 0,
        OVERVIEW: 1 << 1,
        LOCK_SCREEN: 1 << 2,
        UNLOCK_SCREEN: 1 << 3,
        LOGIN_SCREEN: 1 << 4,
        SYSTEM_MODAL: 1 << 5,
        LOOKING_GLASS: 1 << 6,
        POPUP: 1 << 7,
    };
    context.Meta.KeyBindingFlags = {IGNORE_AUTOREPEAT: 1};
    context.Meta.KeyBindingAction = {NONE: 0};
    context.Meta.external_binding_name_for_action = actionId => `external-grab-${actionId}`;
    let nextGrabId = 100;
    const grabbed = new Map();
    const allowed = new Map();
    context.global.display.grab_accelerator = accel => {
        const gid = ++nextGrabId;
        grabbed.set(gid, accel);
        return gid;
    };
    context.global.display.ungrab_accelerator = gid => grabbed.delete(gid);
    context.Main.wm = {allowKeybinding: (name, mode) => allowed.set(name, mode)};

    const {extension} = fixture();
    extension._bindings = new Map();
    const res = await bridge(extension, 'BindAsync', [JSON.stringify({
        desktop: {requested: 'Ctrl+Shift+3', accelerator: '<Control><Shift>3'},
        region: {requested: 'Ctrl+Shift+1', accelerator: '<Control><Shift>1'},
        window: {requested: 'Ctrl+Shift+2', accelerator: '<Control><Shift>2'},
    })]);
    assert.equal(res.bindings.desktop.bound, true);
    assert.equal(res.bindings.region.bound, true);
    assert.equal(res.bindings.window.bound, true);
    assert.equal(extension._bindings.size, 3);

    const expectedMode = Shell.ActionMode.NORMAL | Shell.ActionMode.POPUP | Shell.ActionMode.OVERVIEW;
    const forbiddenMask = Shell.ActionMode.LOCK_SCREEN | Shell.ActionMode.UNLOCK_SCREEN |
        Shell.ActionMode.LOGIN_SCREEN | Shell.ActionMode.SYSTEM_MODAL | Shell.ActionMode.LOOKING_GLASS;
    for (const gid of extension._bindings.keys()) {
        const mode = allowed.get(`external-grab-${gid}`);
        assert.equal(mode, expectedMode);
        assert.equal(mode & forbiddenMask, 0);
    }

    extension._unbind();
    assert.equal(extension._bindings.size, 0);
    assert.equal(grabbed.size, 0);
    for (const mode of allowed.values())
        assert.equal(mode, Shell.ActionMode.NONE);

    print('PASS hotkeys allow OVERVIEW without lock/modal modes');
}
