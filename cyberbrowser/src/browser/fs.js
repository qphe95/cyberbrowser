/*
 * fs.js - the File System Standard's origin private file system (https://fs.spec.whatwg.org/):
 * navigator.storage.getDirectory(), FileSystemHandle, FileSystemFileHandle (getFile, createWritable,
 * createSyncAccessHandle in dedicated workers, move, remove), FileSystemDirectoryHandle (get*Handle, removeEntry,
 * resolve, async iteration), FileSystemWritableFileStream (a WritableStream to a swap copy, written on close) and
 * FileSystemSyncAccessHandle, with the entries' locks.  The file system lives in memory, this realm's.  Installed
 * by platform_api_install (fn(global, window)), in windows and workers.
 */
(function (global, win) {
'use strict';
if (typeof global.FileSystemHandle === 'function') return;

if (typeof Array.fromAsync !== 'function') {
    Object.defineProperty(Array, 'fromAsync', { writable: true, configurable: true, value: function fromAsync(items, mapfn, thisArg) {
        var C = this;
        return new Promise(function (resolve, reject) {
            if (mapfn !== undefined && typeof mapfn !== 'function') throw new TypeError('Array.fromAsync: mapfn is not callable.');
            var out = typeof C === 'function' && C !== Array ? new C() : [], k = 0;
            var asyncIt = items != null ? items[Symbol.asyncIterator] : undefined;
            var done = function () { out.length = k; resolve(out); };
            var put = function (v) {
                return Promise.resolve(mapfn ? mapfn.call(thisArg, v, k) : v).then(function (m) { out[k++] = m; });
            };
            if (asyncIt != null) {
                var it = asyncIt.call(items);
                var step = function () {
                    Promise.resolve(it.next()).then(function (r) {
                        if (r.done) return done();
                        return put(r.value).then(step);
                    }).catch(reject);
                };
                step();
                return;
            }
            var syncIt = items != null ? items[Symbol.iterator] : undefined;
            var list = syncIt != null ? Array.from(items) : Array.prototype.slice.call(Object(items));
            var i = 0;
            var next = function () {
                if (i >= list.length) return done();
                Promise.resolve(list[i++]).then(put).then(next).catch(reject);
            };
            next();
        });
    } });
}
function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function rej(e) { return Promise.reject(e); }
function notFound() { return DE('NotFoundError', 'A requested file or directory could not be found at the time an operation was processed.'); }
function noMod() { return DE('NoModificationAllowedError', 'The file or directory is locked.'); }
function methods(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: k });
        Object.defineProperty(proto, k, { value: f, writable: true, enumerable: true, configurable: true });
    });
}
function getters(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: 'get ' + k });
        Object.defineProperty(proto, k, { get: f, enumerable: true, configurable: true });
    });
}
function lengths(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = proto[k];
        if (typeof f === 'function') Object.defineProperty(f, 'length', { value: list[k], configurable: true });
    });
}
function iface(name, C, parent) {
    if (parent) { Object.setPrototypeOf(C, parent); C.prototype = Object.create(parent.prototype, { constructor: { value: C, writable: true, configurable: true } }); }
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function illegal(name) { return function () { throw TE("Failed to construct '" + name + "': Illegal constructor"); }; }
function str(v) { return String(v); }
function ull(v, what) {
    var x = Number(v);
    if (typeof v === 'bigint') x = Number(v);
    if (!isFinite(x)) throw TE(what + ' is not a finite number.');
    x = Math.trunc(x);
    if (x < 0 || x > Number.MAX_SAFE_INTEGER) throw TE(what + ' is out of range.');
    return x;
}

/* ================================================================ entries */
var serial = 0;
function newDir(name, parent) { return { kind: 'directory', name: name, parent: parent, children: new Map(), lock: null, id: ++serial }; }
function newFile(name, parent) { return { kind: 'file', name: name, parent: parent, data: new Uint8Array(0), mtime: Date.now(), lock: null, id: ++serial, version: 0 }; }
/* (each origin's root, shared by the realms of this heap: windows, frames, workers) */
var ROOT_ = null;
function rootDir() {
    if (ROOT_) return ROOT_;
    var origin = 'null';
    try { origin = String((global.__cyberOriginGet ? global.__cyberOriginGet() : global.location.origin)); } catch (e) { }
    var shared = global.__cyberShared || {};
    var all = shared.opfs || (shared.opfs = Object.create(null));
    ROOT_ = all[origin] || (all[origin] = newDir('', null));
    return ROOT_;
}
function entryAt(path) {
    var e = rootDir();
    for (var i = 0; i < path.length; i++) {
        if (!e || e.kind !== 'directory') return null;
        e = e.children.get(path[i]) || null;
    }
    return e;
}
function badName(n) { return n === '' || n === '.' || n === '..' || /[\/\\]/.test(n); }
function checkName(n, what) { if (badName(n)) throw TE("Failed to execute '" + what + "': Name is not allowed."); }
/* (locks: one kind at a time, a shared one taken again by its own kind only) */
function takeLock(e, type, shared) {
    if (e.lock) {
        if (!e.lock.shared || !shared || e.lock.type !== type) return false;
        e.lock.count++;
        return true;
    }
    e.lock = { type: type, shared: shared, count: 1 };
    return true;
}
function releaseLock(e) {
    if (!e.lock) return;
    if (--e.lock.count <= 0) e.lock = null;
}
function anyLocked(e) {
    if (e.lock) return true;
    if (e.kind === 'directory') { var r = false; e.children.forEach(function (c) { if (anyLocked(c)) r = true; }); return r; }
    return false;
}

/* ================================================================ changes (FileSystemObserver, tentative) */
function pathOf(e) { var p = []; for (; e && e.parent; e = e.parent) p.unshift(e.name); return p; }
function obsAll() { var sh = global.__cyberShared || {}; return sh.fsObservers || (sh.fsObservers = []); }
/* (a change at path (and from oldPath for a move): each observer whose watch has it in scope gets a record, in a task) */
function changed(type, path, kind, oldPath) {
    var origin = 'null';
    try { origin = String((global.__cyberOriginGet ? global.__cyberOriginGet() : global.location.origin)); } catch (e) { }
    obsAll().forEach(function (o) {
        if (o.origin !== origin || o.dead) return;
        o.watches.forEach(function (w) {
            var inScope = function (p) {
                if (!p) return false;
                if (w.kind === 'file') return p.length === w.path.length && p.every(function (x, i) { return x === w.path[i]; });
                if (p.length <= w.path.length) return false;
                for (var i = 0; i < w.path.length; i++) if (p[i] !== w.path[i]) return false;
                return w.recursive || p.length === w.path.length + 1;
            };
            var a = inScope(path), b = oldPath ? inScope(oldPath) : false, t = type;
            if (type === 'moved') { if (a && !b) t = 'appeared'; else if (!a && b) t = 'disappeared'; else if (!a) return; }
            else if (!a) return;
            o.push({ watch: w, type: t, path: t === 'disappeared' && type === 'moved' ? oldPath : path, kind: kind, from: t === 'moved' ? oldPath : null });
        });
    });
}

/* ================================================================ handles */
var HS = new WeakMap();
function hs(o) { var s = HS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function hsp(o) { var s = HS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function makeHandle(kind, path) {
    var h = Object.create(kind === 'file' ? FileSystemFileHandle.prototype : FileSystemDirectoryHandle.prototype);
    HS.set(h, { kind: kind, path: path.slice() });
    return h;
}
function nameOf(s) { return s.path.length ? s.path[s.path.length - 1] : ''; }
var IDS = new Map();
function uuid() {
    var h = '0123456789abcdef', o = '';
    for (var i = 0; i < 32; i++) {
        var d = Math.floor(Math.random() * 16);
        if (i === 12) d = 4;
        if (i === 16) d = (d & 3) | 8;
        o += h[d];
        if (i === 7 || i === 11 || i === 15 || i === 19) o += '-';
    }
    return o;
}
/* (a promise whose work runs now: the operation's steps in order, its settling a task later as a file system's) */
function op(fn) {
    try { return Promise.resolve(fn()); } catch (e) { return rej(e); }
}

var FileSystemHandle = illegal('FileSystemHandle');
iface('FileSystemHandle', FileSystemHandle);
getters(FileSystemHandle.prototype, {
    kind: function () { return hs(this).kind; },
    name: function () { return nameOf(hs(this)); }
});
methods(FileSystemHandle.prototype, {
    isSameEntry: function (other) {
        var s, o;
        try { s = hs(this); } catch (e) { return rej(e); }
        o = isObj(other) ? HS.get(other) : null;
        if (!o) return rej(TE("Failed to execute 'isSameEntry' on 'FileSystemHandle': parameter 1 is not of type 'FileSystemHandle'."));
        return Promise.resolve(s.kind === o.kind && s.path.length === o.path.length && s.path.every(function (p, i) { return p === o.path[i]; }));
    },
    getUniqueId: function () {
        return op(function () {
            var s = hs(this), k = s.kind + ':' + s.path.join('/');
            if (!IDS.has(k)) IDS.set(k, uuid());
            return IDS.get(k);
        }.bind(this));
    },
    remove: function (options) {
        var self = this;
        return op(function () {
            var s = hs(self), o = options || {};
            var e = entryAt(s.path);
            if (!e) throw notFound();
            if (!s.path.length) {
                /* (the root: its contents) */
                if (anyLocked(e)) throw noMod();
                e.children.clear();
                return undefined;
            }
            if (e.kind === 'directory' && e.children.size && !o.recursive) throw DE('InvalidModificationError', 'The directory is not empty.');
            if (anyLocked(e)) throw noMod();
            e.lock = { type: 'remove', shared: false, count: 1 };
            return new Promise(function (resolve) {
                global.setTimeout(function () {
                    e.lock = null;
                    if (e.parent && e.parent.children.get(e.name) === e) { var rp = pathOf(e); e.parent.children.delete(e.name); changed('disappeared', rp, e.kind, null); }
                    resolve(undefined);
                }, 0);
            });
        });
    },
    move: function (a, b) {
        var self = this, args = arguments;
        return op(function () {
            var s = hs(self), dest = null, nm = null;
            if (args.length === 0) throw TE("Failed to execute 'move' on 'FileSystemHandle': 1 argument required, but only 0 present.");
            if (isObj(a) && HS.get(a)) { dest = HS.get(a); if (args.length > 1) nm = str(b); }
            else nm = str(a);
            if (dest && dest.kind !== 'directory') throw TE("Failed to execute 'move': The destination is not a directory.");
            if (nm !== null) checkName(nm, 'move');
            var e = entryAt(s.path);
            if (!e || !s.path.length) throw notFound();
            var dpath = dest ? dest.path.slice() : s.path.slice(0, -1);
            var dEntry = entryAt(dpath);
            if (!dEntry || dEntry.kind !== 'directory') throw notFound();
            if (nm === null) nm = e.name;
            /* (a directory into itself or its own descendant) */
            if (e.kind === 'directory') for (var x = dEntry; x; x = x.parent) if (x === e) throw DE('InvalidModificationError', 'A directory cannot be moved into itself.');
            if (anyLocked(e)) throw noMod();
            var there = dEntry.children.get(nm);
            if (there && there !== e) {
                if (there.lock || anyLocked(there)) throw noMod();
                if (there.kind !== e.kind || e.kind === 'directory') throw DE('InvalidModificationError', 'The destination exists.');
            }
            e.lock = { type: 'move', shared: false, count: 1 };
            return new Promise(function (resolve) {
                global.setTimeout(function () {
                    e.lock = null;
                    var from = pathOf(e);
                    if (e.parent) e.parent.children.delete(e.name);
                    e.name = nm;
                    e.parent = dEntry;
                    dEntry.children.set(nm, e);
                    s.path = dpath.concat([nm]);
                    changed('moved', s.path.slice(), e.kind, from);
                    resolve(undefined);
                }, 0);
            });
        });
    }
});
lengths(FileSystemHandle.prototype, { isSameEntry: 1, getUniqueId: 0, remove: 0, move: 1 });

/* ---- FileSystemObserver / FileSystemChangeRecord (tentative): window and worker realms with storage, not service workers ---- */
if (global.__cyberRealmKind !== 3 && typeof global.FileSystemObserver !== 'function') (function () {
    var FileSystemChangeRecord = illegal('FileSystemChangeRecord');
    iface('FileSystemChangeRecord', FileSystemChangeRecord, null);
    var RD = new WeakMap();
    getters(FileSystemChangeRecord.prototype, {
        root: function () { var d = RD.get(this); if (!d) throw TE('Illegal invocation'); return d.root; },
        changedHandle: function () { var d = RD.get(this); if (!d) throw TE('Illegal invocation'); return d.changedHandle; },
        relativePathComponents: function () { var d = RD.get(this); if (!d) throw TE('Illegal invocation'); return d.rel; },
        type: function () { var d = RD.get(this); if (!d) throw TE('Illegal invocation'); return d.type; },
        relativePathMovedFrom: function () { var d = RD.get(this); if (!d) throw TE('Illegal invocation'); return d.from; }
    });
    var OB = new WeakMap();
    var FileSystemObserver = function (callback) {
        if (!new.target) throw TE("Failed to construct 'FileSystemObserver': Please use the 'new' operator");
        if (typeof callback !== 'function') throw TE("Failed to construct 'FileSystemObserver': The callback provided as parameter 1 is not a function.");
        var self = Object.create(new.target.prototype);
        var origin = 'null';
        try { origin = String((global.__cyberOriginGet ? global.__cyberOriginGet() : global.location.origin)); } catch (e) { }
        var pending = [], queued = false;
        var rec = { origin: origin, watches: [], dead: false, push: function (r) {
            pending.push(r);
            if (queued) return;
            queued = true;
            global.setTimeout(function () {
                queued = false;
                var list = pending.splice(0).map(function (r) {
                    var x = Object.create(FileSystemChangeRecord.prototype);
                    var rel = Object.freeze(r.path.slice(r.watch.path.length));
                    RD.set(x, { root: r.watch.handle, changedHandle: r.type === 'disappeared' ? null : makeHandle(r.kind, r.path), rel: rel,
                                type: r.type, from: r.from ? Object.freeze(r.from.slice(r.watch.path.length)) : null });
                    return x;
                });
                if (list.length && rec.watches.length) { try { callback.call(self, list, self); } catch (e) { if (typeof global.reportError === 'function') global.reportError(e); } }
            }, 0);
        } };
        OB.set(self, rec);
        return self;
    };
    iface('FileSystemObserver', FileSystemObserver, null);
    var ob = function (o) { var r = OB.get(o); if (!r) throw TE('Illegal invocation'); return r; };
    methods(FileSystemObserver.prototype, {
        observe: function (handle, options) {
            var self = this;
            return op(function () {
                var r = ob(self), h = isObj(handle) ? HS.get(handle) : null;
                if (!h) throw TE("Failed to execute 'observe' on 'FileSystemObserver': parameter 1 is not of type 'FileSystemHandle'.");
                var e = entryAt(h.path);
                if (!e || e.kind !== h.kind) throw notFound();
                var rec = !!(options && options.recursive);
                r.watches = r.watches.filter(function (w) { return !(w.path.length === h.path.length && w.path.every(function (x, i) { return x === h.path[i]; })); });
                r.watches.push({ handle: handle, path: h.path.slice(), kind: h.kind, recursive: rec });
                if (obsAll().indexOf(r) < 0) obsAll().push(r);
                return undefined;
            });
        },
        unobserve: function (handle) {
            var r = ob(this), h = isObj(handle) ? HS.get(handle) : null;
            if (!h) return;
            r.watches = r.watches.filter(function (w) { return !(w.path.length === h.path.length && w.path.every(function (x, i) { return x === h.path[i]; })); });
        },
        disconnect: function () {
            var r = ob(this);
            r.watches = [];
            var all = obsAll(), i = all.indexOf(r);
            if (i >= 0) all.splice(i, 1);
        }
    });
    lengths(FileSystemObserver.prototype, { observe: 1, unobserve: 1, disconnect: 0 });
})();

/* ---- files ---- */
var FILES = new WeakMap();    /* (a File getFile() gave: its entry and version, for a write to check) */
var FileSystemFileHandle = illegal('FileSystemFileHandle');
iface('FileSystemFileHandle', FileSystemFileHandle, FileSystemHandle);
var WFS_MODES = ['siloed', 'exclusive'], SAH_MODES = ['readwrite', 'read-only', 'readwrite-unsafe'];
methods(FileSystemFileHandle.prototype, {
    getFile: function () {
        var self = this;
        return op(function () {
            var s = hs(self);
            if (s.kind !== 'file') throw TE('Illegal invocation');
            var e = entryAt(s.path);
            if (!e || e.kind !== 'file') throw notFound();
            var f = new global.File([e.data.slice()], e.name, { lastModified: e.mtime, type: '' });
            FILES.set(f, { entry: e, version: e.version });
            return f;
        });
    },
    createWritable: function (options) {
        var self = this;
        return op(function () {
            var s = hs(self);
            if (s.kind !== 'file') throw TE('Illegal invocation');
            var o = options === undefined || options === null ? {} : options;
            if (!isObj(o)) throw TE("Failed to execute 'createWritable': options is not an object.");
            var keep = !!o.keepExistingData;
            var mode = o.mode === undefined ? 'siloed' : str(o.mode);
            if (WFS_MODES.indexOf(mode) < 0) throw TE("Failed to execute 'createWritable': The provided value '" + mode + "' is not a valid enum value of type FileSystemWritableFileStreamMode.");
            var e = entryAt(s.path);
            if (!e || e.kind !== 'file') throw notFound();
            if (!takeLock(e, 'wfs-' + mode, mode === 'siloed')) throw noMod();
            return makeWritable(e, keep, mode);
        });
    },
    createSyncAccessHandle: function (options) {
        var self = this;
        return op(function () {
            var s = hs(self);
            if (s.kind !== 'file') throw TE('Illegal invocation');
            var o = options === undefined || options === null ? {} : options;
            var mode = o.mode === undefined ? 'readwrite' : str(o.mode);
            if (SAH_MODES.indexOf(mode) < 0) throw TE("Failed to execute 'createSyncAccessHandle': The provided value '" + mode + "' is not a valid enum value of type FileSystemSyncAccessHandleMode.");
            var e = entryAt(s.path);
            if (!e || e.kind !== 'file') throw notFound();
            if (!takeLock(e, 'sah-' + mode, mode !== 'readwrite')) throw noMod();
            var h = Object.create(FileSystemSyncAccessHandle.prototype);
            SAH.set(h, { entry: e, mode: mode, cursor: 0, closed: false });
            return h;
        });
    }
});
lengths(FileSystemFileHandle.prototype, { getFile: 0, createWritable: 0, createSyncAccessHandle: 0 });
/* (dedicated workers only) */
var isDedicated = global.__cyberRealmKind === 1;
if (!isDedicated) delete FileSystemFileHandle.prototype.createSyncAccessHandle;

/* ---- directories ---- */
var FileSystemDirectoryHandle = illegal('FileSystemDirectoryHandle');
iface('FileSystemDirectoryHandle', FileSystemDirectoryHandle, FileSystemHandle);
function dirOf(self) {
    var s = hs(self);
    if (s.kind !== 'directory') throw TE('Illegal invocation');
    var e = entryAt(s.path);
    if (!e || e.kind !== 'directory') throw notFound();
    return { s: s, e: e };
}
function getChild(self, name, options, kind, what) {
    return op(function () {
        var d = dirOf(self);
        name = str(name);
        checkName(name, what);
        var create = !!(options && options.create);
        var c = d.e.children.get(name);
        if (c) {
            if (c.kind !== kind) throw DE('TypeMismatchError', 'The path supplied exists, but was not an entry of requested type.');
        } else {
            if (!create) throw notFound();
            c = kind === 'file' ? newFile(name, d.e) : newDir(name, d.e);
            d.e.children.set(name, c);
            changed('appeared', d.s.path.concat([name]), kind, null);
        }
        return makeHandle(kind, d.s.path.concat([name]));
    });
}
/* (an async iterator over a directory's entries: each one there when it's asked for, none twice) */
var AsyncIterProto = Object.getPrototypeOf(Object.getPrototypeOf(Object.getPrototypeOf((async function* () { })())));
var DirIterProto = Object.create(AsyncIterProto);
var ITS = new WeakMap();
methods(DirIterProto, {
    next: function () {
        var it = ITS.get(this);
        if (!it) return rej(TE('Illegal invocation'));
        return op(function () {
            var e = entryAt(it.path);
            if (!e || e.kind !== 'directory') throw notFound();
            var found = null;
            e.children.forEach(function (c, n) { if (!found && !it.seen.has(n)) found = c; });
            if (!found) return { value: undefined, done: true };
            it.seen.add(found.name);
            var h = makeHandle(found.kind, it.path.concat([found.name]));
            var v = it.kind === 'keys' ? found.name : it.kind === 'values' ? h : [found.name, h];
            return { value: v, done: false };
        });
    }
});
Object.defineProperty(DirIterProto, Symbol.toStringTag, { value: 'FileSystemDirectoryHandle AsyncIterator', configurable: true });
function iter(self, kind) {
    var s = hs(self);
    var it = Object.create(DirIterProto);
    ITS.set(it, { path: s.path.slice(), kind: kind, seen: new Set() });
    return it;
}
methods(FileSystemDirectoryHandle.prototype, {
    getFileHandle: function (name, options) { return getChild(this, name, options, 'file', 'getFileHandle'); },
    getDirectoryHandle: function (name, options) { return getChild(this, name, options, 'directory', 'getDirectoryHandle'); },
    removeEntry: function (name, options) {
        var self = this;
        return op(function () {
            var d = dirOf(self);
            name = str(name);
            checkName(name, 'removeEntry');
            var c = d.e.children.get(name);
            if (!c) throw notFound();
            if (anyLocked(c)) throw noMod();
            if (c.kind === 'directory' && c.children.size && !(options && options.recursive)) throw DE('InvalidModificationError', 'The directory is not empty.');
            d.e.children.delete(name);
            changed('disappeared', d.s.path.concat([name]), c.kind, null);
            return undefined;
        });
    },
    resolve: function (possibleDescendant) {
        var self = this;
        return op(function () {
            var s = hs(self), o = isObj(possibleDescendant) ? HS.get(possibleDescendant) : null;
            if (!o) throw TE("Failed to execute 'resolve' on 'FileSystemDirectoryHandle': parameter 1 is not of type 'FileSystemHandle'.");
            if (o.path.length < s.path.length) return null;
            for (var i = 0; i < s.path.length; i++) if (s.path[i] !== o.path[i]) return null;
            return o.path.slice(s.path.length);
        });
    },
    entries: function () { return iter(this, 'entries'); },
    keys: function () { return iter(this, 'keys'); },
    values: function () { return iter(this, 'values'); }
});
Object.defineProperty(FileSystemDirectoryHandle.prototype, Symbol.asyncIterator, { value: FileSystemDirectoryHandle.prototype.entries, writable: true, configurable: true });
lengths(FileSystemDirectoryHandle.prototype, { getFileHandle: 1, getDirectoryHandle: 1, removeEntry: 1, resolve: 1, entries: 0, keys: 0, values: 0 });

/* ================================================================ writable streams */
var WS = global.WritableStream;
var FileSystemWritableFileStream = illegal('FileSystemWritableFileStream');
if (WS) iface('FileSystemWritableFileStream', FileSystemWritableFileStream, WS);
var enc = typeof global.TextEncoder === 'function' ? new global.TextEncoder() : null;
function bytesOf(data) {
    if (data instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && data instanceof SharedArrayBuffer)) return new Uint8Array(data).slice();
    if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer, data.byteOffset, data.byteLength).slice();
    if (typeof global.Blob === 'function' && data instanceof global.Blob) {
        var fe = FILES.get(data);
        if (fe && (!fe.entry.parent || fe.entry.parent.children.get(fe.entry.name) !== fe.entry || fe.entry.version !== fe.version || !entryLive(fe.entry))) throw notFound();
        var b = typeof global.__cyberBlobBytes === 'function' ? global.__cyberBlobBytes(data) : null;
        return b ? new Uint8Array(b).slice() : new Uint8Array(0);
    }
    return enc ? enc.encode(String(data)) : new Uint8Array(0);
}
function entryLive(e) {
    for (var x = e; x; x = x.parent) { if (x === rootDir()) return true; if (!x.parent || x.parent.children.get(x.name) !== x) return false; }
    return false;
}
function isChunkData(v) {
    return typeof v === 'string' || v instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && v instanceof SharedArrayBuffer) ||
        ArrayBuffer.isView(v) || (typeof global.Blob === 'function' && v instanceof global.Blob);
}
function grow(st, n) {
    if (n <= st.buf.length) return;
    var cap = Math.max(n, st.buf.length * 2, 64), nb = new Uint8Array(cap);
    nb.set(st.buf.subarray(0, st.size));
    st.buf = nb;
}
function writeAt(st, pos, bytes) {
    if (pos > st.size) { grow(st, pos); st.buf.fill(0, st.size, pos); st.size = pos; }
    grow(st, pos + bytes.length);
    st.buf.set(bytes, pos);
    st.size = Math.max(st.size, pos + bytes.length);
}
function resizeTo(st, n) {
    if (n > st.size) { grow(st, n); st.buf.fill(0, st.size, n); }
    st.size = n;
}
function writeChunk(st, chunk) {
    if (!isChunkData(chunk)) {
        if (chunk !== undefined && chunk !== null && !isObj(chunk)) throw TE("Failed to write: The chunk is not a valid type.");
        var p = chunk || {};
        if (p.type === undefined) throw TE("Failed to write: Failed to read the 'type' property from 'WriteParams': Required member is undefined.");
        var type = String(p.type);
        if (type === 'write') {
            if (p.data === undefined) throw DE('SyntaxError', 'write() requires data.');
            if (p.data === null) throw TE('write() data is null.');
            if (p.position !== undefined && p.position !== null) st.cursor = ull(p.position, 'position');
            var bw = bytesOf(p.data);
            writeAt(st, st.cursor, bw);
            st.cursor += bw.length;
            return;
        }
        if (type === 'seek') {
            if (p.position === undefined || p.position === null) throw DE('SyntaxError', 'seek() requires a position.');
            st.cursor = ull(p.position, 'position');
            return;
        }
        if (type === 'truncate') {
            if (p.size === undefined || p.size === null) throw DE('SyntaxError', 'truncate() requires a size.');
            var n = ull(p.size, 'size');
            resizeTo(st, n);
            if (st.cursor > n) st.cursor = n;
            return;
        }
        throw TE("Failed to write: The provided value '" + type + "' is not a valid enum value of type WriteCommandType.");
    }
    var b = bytesOf(chunk);
    writeAt(st, st.cursor, b);
    st.cursor += b.length;
}
var WMODE = new WeakMap();
function makeWritable(e, keep, mode) {
    var st = { mode: mode, entry: e, buf: keep ? e.data.slice() : new Uint8Array(0), size: keep ? e.data.length : 0, cursor: 0, done: false };
    var release = function () { if (!st.done) { st.done = true; releaseLock(e); } };
    var ws = new WS({
        write: function (chunk) {
            try { writeChunk(st, chunk); }
            catch (err) { release(); throw err; }
        },
        close: function () {
            if (!entryLive(e)) { release(); throw notFound(); }
            e.data = st.buf.slice(0, st.size);
            e.mtime = Date.now();
            e.version++;
            release();
            changed('modified', pathOf(e), 'file', null);
        },
        abort: function () { release(); }
    });
    Object.setPrototypeOf(ws, FileSystemWritableFileStream.prototype);
    WMODE.set(ws, st.mode);
    return ws;
}
function viaWriter(self, chunk) {
    if (!(self instanceof FileSystemWritableFileStream)) return rej(TE('Illegal invocation'));
    var w;
    try { w = WS.prototype.getWriter.call(self); } catch (e) { return rej(e); }
    var p = w.write(chunk);
    w.releaseLock();
    return p;
}
if (WS) {
    methods(FileSystemWritableFileStream.prototype, {
        write: function (data) { return viaWriter(this, data); },
        seek: function (position) { return viaWriter(this, { type: 'seek', position: position }); },
        truncate: function (size) { return viaWriter(this, { type: 'truncate', size: size }); }
    });
    getters(FileSystemWritableFileStream.prototype, { mode: function () { if (!WMODE.has(this)) throw TE('Illegal invocation'); return WMODE.get(this); } });
    lengths(FileSystemWritableFileStream.prototype, { write: 1, seek: 1, truncate: 1 });
}

/* ================================================================ sync access handles */
var SAH = new WeakMap();
var FileSystemSyncAccessHandle = illegal('FileSystemSyncAccessHandle');
function sah(o, write) {
    var s = SAH.get(o);
    if (!s) throw TE('Illegal invocation');
    if (s.closed) throw DE('InvalidStateError', 'The access handle was closed.');
    if (write && s.mode === 'read-only') throw noMod();
    return s;
}
function viewOf(b, what) {
    if (b instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && b instanceof SharedArrayBuffer)) return new Uint8Array(b);
    if (ArrayBuffer.isView(b)) return new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
    throw TE("Failed to execute '" + what + "' on 'FileSystemSyncAccessHandle': parameter 1 is not of type 'AllowSharedBufferSource'.");
}
if (isDedicated) {
    iface('FileSystemSyncAccessHandle', FileSystemSyncAccessHandle);
    methods(FileSystemSyncAccessHandle.prototype, {
        read: function (buffer, options) {
            var s = sah(this, false), v = viewOf(buffer, 'read');
            var at = options && options.at !== undefined ? ull(options.at, 'at') : s.cursor;
            var d = s.entry.data, n = Math.max(0, Math.min(v.length, d.length - at));
            if (n) v.set(d.subarray(at, at + n));
            s.cursor = at + n;
            return n;
        },
        write: function (buffer, options) {
            var s = sah(this, true), v = viewOf(buffer, 'write');
            var at = options && options.at !== undefined ? ull(options.at, 'at') : s.cursor;
            var e = s.entry, st = { buf: e.data, size: e.data.length };
            writeAt(st, at, v.slice());
            e.data = st.buf.length === st.size ? st.buf : st.buf.slice(0, st.size);
            e.mtime = Date.now();
            e.version++;
            s.cursor = at + v.length;
            changed('modified', pathOf(SAH.get(this).entry), 'file', null);
            return v.length;
        },
        truncate: function (newSize) {
            var s = sah(this, true), n = ull(newSize, 'newSize'), e = s.entry, st = { buf: e.data, size: e.data.length };
            resizeTo(st, n);
            e.data = st.buf.slice(0, st.size);
            e.mtime = Date.now();
            e.version++;
            if (s.cursor > n) s.cursor = n;
            changed('modified', pathOf(e), 'file', null);
        },
        getSize: function () { return sah(this, false).entry.data.length; },
        flush: function () { sah(this, true); },
        close: function () {
            var s = SAH.get(this);
            if (!s) throw TE('Illegal invocation');
            if (s.closed) return;
            s.closed = true;
            releaseLock(s.entry);
        }
    });
    getters(FileSystemSyncAccessHandle.prototype, { mode: function () { var s = SAH.get(this); if (!s) throw TE('Illegal invocation'); return s.mode; } });
    lengths(FileSystemSyncAccessHandle.prototype, { read: 1, write: 1, truncate: 1, getSize: 0, flush: 0, close: 0 });
}

/* (structured clone, platform_api.js: a handle is its kind, origin and path) */
Object.defineProperty(global, '__cyberFsWire', { configurable: true, value: function (h) {
    var s = HS.get(h);
    if (!s) return null;
    rootDir();
    return { kind: s.kind, path: s.path.slice() };
} });
Object.defineProperty(global, '__cyberFsMake', { configurable: true, value: function (w) {
    return makeHandle(w.kind === 'file' ? 'file' : 'directory', Array.isArray(w.path) ? w.path.map(String) : []);
} });

/* ================================================================ StorageManager */
var StorageManager = illegal('StorageManager');
iface('StorageManager', StorageManager);
var rootHandle = null;
var oldStorage = null;
try { oldStorage = global.navigator && global.navigator.storage; } catch (e) { }
methods(StorageManager.prototype, {
    getDirectory: function () {
        var o = 'null';
        try { o = String(global.origin); } catch (e) { }
        if (o === 'null') return rej(DE('SecurityError', 'Access to the file system is denied in this context.'));
        if (!rootHandle) rootHandle = makeHandle('directory', []);
        return Promise.resolve(rootHandle);
    },
    estimate: function () {
        var used = 0;
        (function walk(e) { if (e.kind === 'file') used += e.data.length; else e.children.forEach(walk); })(rootDir());
        return Promise.resolve({ quota: 10737418240, usage: used, usageDetails: { fileSystem: used } });
    },
    persisted: function () { return Promise.resolve(false); }
});
if (win) methods(StorageManager.prototype, { persist: function () { return Promise.resolve(false); } });
var storage = Object.create(StorageManager.prototype);
(function () {
    var N = global.WorkerNavigator && global.navigator instanceof global.WorkerNavigator ? global.WorkerNavigator : global.Navigator;
    var proto = N && N.prototype;
    if (!proto && global.navigator) proto = Object.getPrototypeOf(global.navigator);
    if (!proto) return;
    var get = function () { return storage; };
    Object.defineProperty(get, 'name', { value: 'get storage' });
    try {
        if (global.navigator && Object.getOwnPropertyDescriptor(global.navigator, 'storage')) delete global.navigator.storage;
        Object.defineProperty(proto, 'storage', { get: get, enumerable: true, configurable: true });
    } catch (e) { }
})();
void oldStorage;
/* ---- File System Access's pickers (window): their options checked (TypeError), then a user activation needed
 * (SecurityError); with one, the user (there is none here) cancels: AbortError ---- */
/* (not in a data: URL document, as browsers leave them out) */
if (win && global.document && typeof global.showOpenFilePicker !== 'function' && !/^data:/i.test(String(global.location && global.location.href))) (function () {
    var TOKEN = /^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/;
    var WELL_KNOWN = ['desktop', 'documents', 'downloads', 'music', 'pictures', 'videos'];
    var bad = function (what, m) { return new TypeError("Failed to execute '" + what + "' on 'Window': " + m); };
    var extOk = function (e) {
        e = String(e);
        if (e.length > 16 || e.charAt(0) !== '.' || e.charAt(e.length - 1) === '.') return false;
        return /^[A-Za-z0-9+.]+$/.test(e);
    };
    var mimeOk = function (m) {
        m = String(m).replace(/^[\t\n\r ]+|[\t\n\r ]+$/g, '');
        var sl = m.indexOf('/');
        if (sl <= 0) return false;
        var t = m.slice(0, sl), st = m.slice(sl + 1);
        return TOKEN.test(t) && TOKEN.test(st);
    };
    var common = function (what, o) {
        if (o.id !== undefined) {
            var id = String(o.id);
            if (id.length > 32 || !/^[A-Za-z0-9_-]*$/.test(id)) throw bad(what, 'Invalid id.');
        }
        if ('startIn' in o && o.startIn !== undefined) {
            var si = o.startIn;
            var isHandle = typeof global.FileSystemHandle === 'function' && si instanceof global.FileSystemHandle;
            if (!isHandle && WELL_KNOWN.indexOf(String(si)) < 0 || si === null) throw bad(what, "The provided value is not a valid starting directory.");
        }
    };
    var files = function (what, o) {
        var types = o.types === undefined ? [] : o.types;
        if (types === null || typeof types !== 'object' || typeof types[Symbol.iterator] !== 'function') throw bad(what, "The provided value is not of type 'sequence<FilePickerAcceptType>'.");
        types = Array.from(types);
        types.forEach(function (ty) {
            var acc = ty && ty.accept;
            if (acc === undefined) return;
            if (acc === null || typeof acc !== 'object') throw bad(what, 'Invalid accept.');
            Object.keys(acc).forEach(function (mime) {
                if (!mimeOk(mime)) throw bad(what, "Invalid type '" + mime + "'.");
                var ex = acc[mime];
                (typeof ex === 'string' ? [ex] : Array.from(ex || [])).forEach(function (e) {
                    if (!extOk(e)) throw bad(what, "Extension '" + e + "' is not valid.");
                });
            });
        });
        if (o.excludeAcceptAllOption && !types.length) throw bad(what, 'Need at least one accepted type.');
    };
    var picker = function (name, check) {
        var f = { [name]: function () {
            var o = arguments[0];
            try {
                if (o !== undefined && o !== null && typeof o !== 'object') throw bad(name, "The provided value is not of type 'Options'.");
                o = o || {};
                common(name, o);
                if (check) check(name, o);
                if (global.origin === 'null') throw new global.DOMException('Pickers are not allowed in an opaque origin.', 'SecurityError');
                var act = typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation();
                if (!act) throw new global.DOMException("Failed to execute '" + name + "' on 'Window': Must be handling a user gesture to show a file picker.", 'SecurityError');
                if (typeof global.__cyberConsumeActivation === 'function') global.__cyberConsumeActivation();
                return Promise.reject(new global.DOMException('The user aborted a request.', 'AbortError'));
            } catch (e) { return Promise.reject(e); }
        } }[name];
        Object.defineProperty(f, 'length', { value: 0 });
        Object.defineProperty(global, name, { value: f, writable: true, enumerable: true, configurable: true });
        if (global.__cyberSecureOnly) global.__cyberSecureOnly.push(name);
    };
    picker('showOpenFilePicker', files);
    picker('showSaveFilePicker', files);
    picker('showDirectoryPicker', null);
})();
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
