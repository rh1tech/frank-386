/* prelude.js - what a page's scripts find in WINWEB.EXE besides the language:
 * window, events, timers, requests ... It runs before the first script of a
 * page. $ is what script.c gives it, the result is what script.c calls.
 * The tree itself (parentNode, setAttribute(), querySelector() ...) is C.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License. */
(function ($, window) {
'use strict';
const nothing = () => {};
const define = Object.defineProperty;
const hidden = (o, k, v) => { define(o, k, { value: v, writable: true, configurable: true }); return v; };
const own = (o, all) => { for (const k of Reflect.ownKeys(all)) define(o, k, { ...Object.getOwnPropertyDescriptor(all, k), enumerable: false }); };
/* The same ones in all pages of the window: a script may have nodes and events of another one */
const mark = (name) => Symbol.for('WinWeb.' + name);
const LISTENERS = mark('listeners'), STYLE = mark('style'), CLASSES = mark('classes'), DATA = mark('data'), CONTENT = mark('content'),
      COMPILED = mark('compiled'), RULES = mark('rules'), CUSTOM = mark('custom'), STATE = mark('state'), SHADOW = mark('shadow'),
      ATTRIBUTES = mark('attributes');
const document = $.document;
const Compile = Function, evaluate = eval;     /* the page may have others later */
const words = (t) => { t = String(t).trim(); return t ? t.split(/\s+/) : []; };
const error = (name, text) => new DOMException(text || name, name);

/* ---- errors ---- */

/* "Date", "Map", "Error" ... also for what comes from another page */
const sort_of = (v) => Object.prototype.toString.call(v).slice(8, -1);

function text_of(e) {
    try {
        if (sort_of(e) === 'Error' || e instanceof DOMException) return e.name + ': ' + e.message + (e.stack ? '\n' + e.stack : '');
        if (typeof e === 'object' && e) return JSON.stringify(e) || String(e);
        return String(e);
    } catch (x) { return '?'; }
}

let reporting = false;
function report(e, url) {
    if (reporting) return;
    reporting = true;
    try {
        const event = new ErrorEvent('error', { message: e && e.message !== undefined ? (e.name || 'Error') + ': ' + e.message : 'Uncaught ' + String(e),
            filename: url || location.href, lineno: 0, colno: 0, error: e, cancelable: true });
        if (fire(window, event)) $.log('Uncaught ' + text_of(e));
    } finally { reporting = false; }
}

function run(f, self, ...args) {
    try { return f.apply(self, args); } catch (e) { report(e); }
}

/* ---- events ---- */

class EventTarget {
    addEventListener(type, fn, options) {
        const t = this || window;
        if (!fn || (typeof fn !== 'function' && typeof fn !== 'object')) return;
        type = String(type);
        const o = typeof options === 'object' && options ? options : { capture: !!options };
        const all = t[LISTENERS] || hidden(t, LISTENERS, new Map());
        let list = all.get(type);
        if (!list) all.set(type, list = []);
        const capture = !!o.capture;
        for (const l of list) if (l.fn === fn && l.capture === capture) return;
        if (o.signal) {
            if (o.signal.aborted) return;
            o.signal.addEventListener('abort', () => t.removeEventListener(type, fn, capture), { once: true });
        }
        list.push({ fn, capture, once: !!o.once, gone: false });
        $.watch(type);
    }
    removeEventListener(type, fn, options) {
        const all = (this || window)[LISTENERS], list = all && all.get(String(type));
        if (!list) return;
        const capture = typeof options === 'object' && options ? !!options.capture : !!options;
        const i = list.findIndex((l) => l.fn === fn && l.capture === capture);
        if (i >= 0) {
            list[i].gone = true;
            all.set(String(type), list.filter((l, j) => j !== i));
        }
    }
    dispatchEvent(event) {
        if (!event || !event[STATE]) throw new TypeError('not an Event');
        return fire(this || window, event, true);
    }
}

const has_own = (o, k) => Object.prototype.hasOwnProperty.call(o, k);
/* onclick="..." of an element, or its property */
function handler(at, type) {
    const key = 'on' + type;
    if (has_own(at, key) || (at !== window && !at.nodeType)) {
        const f = at[key];
        if (typeof f === 'function') return f;
        if (at.nodeType) return null;
    }
    if (at === window) {
        const body = document.body;
        return body && (type === 'load' || type === 'beforeunload' || type === 'unload' || type === 'hashchange' ||
                        type === 'popstate' || type === 'resize' || type === 'scroll' || type === 'message') ? handler(body, type) : null;
    }
    if (at.nodeType !== 1) return null;
    const text = at.getAttribute(key);
    if (text === null) return null;
    let made = at[COMPILED];
    if (!made) made = hidden(at, COMPILED, {});
    if (!made[key] || made[key].text !== text) {
        let code = null;
        try { code = Compile('event', 'with(document)with(this.form||{})with(this){' + text + '\n}'); } catch (e) { report(e); }
        made[key] = { text, code };
    }
    return made[key].code;
}

function call_all(at, e, phase) {
    e.eventPhase = phase;
    e.currentTarget = at;
    if (phase !== 1) {
        const h = handler(at, e.type);
        if (h) {
            let r;
            if (e.type === 'error' && at === window) {
                r = run(h, at, e.message, e.filename, e.lineno, e.colno, e.error);
                if (r === true) e.preventDefault();
            } else {
                r = run(h, at, e);
                if (r === false) e.preventDefault();
            }
        }
    }
    const list = at[LISTENERS] && at[LISTENERS].get(e.type);
    if (!list) return;
    for (const l of list) {
        if (l.gone || (phase === 1 && !l.capture) || (phase === 3 && l.capture)) continue;
        if (l.once) at.removeEventListener(e.type, l.fn, l.capture);
        try {
            if (typeof l.fn === 'function') l.fn.call(at, e); else if (l.fn.handleEvent) l.fn.handleEvent(e);
        } catch (x) { report(x); }
        if (e[STATE].now) break;
    }
}

/* False: it was cancelled */
function fire(target, e, script) {
    const s = e[STATE], path = [target];
    if (target.nodeType) {
        for (let n = target.parentNode; n; n = n.parentNode) path.push(n);
        if (path[path.length - 1] === document && e.type !== 'load') path.push(window);
    }
    s.path = path;
    s.stop = s.now = false;
    s.trusted = !script;
    e.target = e.srcElement = target;
    const old = window.event;
    hidden(window, 'event', e);
    for (let i = path.length - 1; i > 0 && !s.stop; i--) call_all(path[i], e, 1);
    if (!s.stop) call_all(target, e, 2);
    if (e.bubbles) for (let i = 1; i < path.length && !s.stop; i++) call_all(path[i], e, 3);
    hidden(window, 'event', old);
    e.eventPhase = 0;
    e.currentTarget = null;
    return !e.defaultPrevented;
}

class Event {
    constructor(type, init) {
        this.type = String(type);
        this.bubbles = !!(init && init.bubbles);
        this.cancelable = !!(init && init.cancelable);
        this.composed = !!(init && init.composed);
        this.defaultPrevented = false;
        this.target = this.srcElement = this.currentTarget = null;
        this.eventPhase = 0;
        this.timeStamp = performance.now();
        hidden(this, STATE, { path: [], stop: false, now: false, trusted: false });
        const fields = new.target.fields;
        if (fields) for (const k in fields) if (!(k in this)) this[k] = init && init[k] !== undefined ? init[k] : fields[k];
    }
    get isTrusted() { return this[STATE].trusted; }
    get returnValue() { return !this.defaultPrevented; }
    set returnValue(v) { if (!v) this.preventDefault(); }
    get cancelBubble() { return this[STATE].stop; }
    set cancelBubble(v) { if (v) this[STATE].stop = true; }
    preventDefault() { if (this.cancelable) this.defaultPrevented = true; }
    stopPropagation() { this[STATE].stop = true; }
    stopImmediatePropagation() { this[STATE].stop = this[STATE].now = true; }
    composedPath() { return this[STATE].path.slice(); }
    initEvent(type, bubbles, cancelable) { this.type = String(type); this.bubbles = !!bubbles; this.cancelable = !!cancelable; }
    initCustomEvent(type, b, c, detail) { this.initEvent(type, b, c); this.detail = detail; }
    initUIEvent(type, b, c) { this.initEvent(type, b, c); }
    initMouseEvent(type, b, c) { this.initEvent(type, b, c); }
}
for (const [k, v] of [['NONE', 0], ['CAPTURING_PHASE', 1], ['AT_TARGET', 2], ['BUBBLING_PHASE', 3]])
    Event[k] = Event.prototype[k] = v;

const kinds = { Event, EventTarget };
function event_kind(name, Base, fields) {
    const C = { [name]: class extends Base {} }[name];
    C.fields = { ...Base.fields, ...fields };
    return kinds[name] = C;
}
const keys = { altKey: false, ctrlKey: false, shiftKey: false, metaKey: false };
const modifiers = { getModifierState(k) { return !!this[{ Alt: 'altKey', Control: 'ctrlKey', Shift: 'shiftKey', Meta: 'metaKey' }[k]]; } };
const UIEvent = event_kind('UIEvent', Event, { detail: 0, view: null, which: 0 });
const MouseEvent = event_kind('MouseEvent', UIEvent, { ...keys, button: 0, buttons: 0, clientX: 0, clientY: 0, screenX: 0, screenY: 0,
    offsetX: 0, offsetY: 0, movementX: 0, movementY: 0, relatedTarget: null });
define(MouseEvent.prototype, 'x', { get() { return this.clientX; }, configurable: true });
define(MouseEvent.prototype, 'y', { get() { return this.clientY; }, configurable: true });
define(MouseEvent.prototype, 'pageX', { get() { return this.clientX + $.view()[2]; }, configurable: true });
define(MouseEvent.prototype, 'pageY', { get() { return this.clientY + $.view()[3]; }, configurable: true });
own(MouseEvent.prototype, modifiers);
const PointerEvent = event_kind('PointerEvent', MouseEvent, { pointerId: 1, pointerType: 'mouse', isPrimary: true, width: 1, height: 1, pressure: 0 });
event_kind('WheelEvent', MouseEvent, { deltaX: 0, deltaY: 0, deltaZ: 0, deltaMode: 0 });
event_kind('DragEvent', MouseEvent, { dataTransfer: null });
const KeyboardEvent = event_kind('KeyboardEvent', UIEvent, { ...keys, key: '', code: '', keyCode: 0, charCode: 0, location: 0, repeat: false, isComposing: false });
own(KeyboardEvent.prototype, modifiers);
const FocusEvent = event_kind('FocusEvent', UIEvent, { relatedTarget: null });
const InputEvent = event_kind('InputEvent', UIEvent, { data: null, inputType: '', isComposing: false });
event_kind('CompositionEvent', UIEvent, { data: '' });
event_kind('CustomEvent', Event, { detail: null });
const ErrorEvent = event_kind('ErrorEvent', Event, { message: '', filename: '', lineno: 0, colno: 0, error: null });
const MessageEvent = event_kind('MessageEvent', Event, { data: null, origin: '', lastEventId: '', source: null, ports: [] });
const PopStateEvent = event_kind('PopStateEvent', Event, { state: null });
const HashChangeEvent = event_kind('HashChangeEvent', Event, { oldURL: '', newURL: '' });
const ProgressEvent = event_kind('ProgressEvent', Event, { lengthComputable: false, loaded: 0, total: 0 });
const SubmitEvent = event_kind('SubmitEvent', Event, { submitter: null });
event_kind('StorageEvent', Event, { key: null, oldValue: null, newValue: null, url: '', storageArea: null });
event_kind('PageTransitionEvent', Event, { persisted: false });
event_kind('TransitionEvent', Event, { propertyName: '', elapsedTime: 0, pseudoElement: '' });
event_kind('AnimationEvent', Event, { animationName: '', elapsedTime: 0, pseudoElement: '' });
event_kind('ClipboardEvent', Event, { clipboardData: null });
event_kind('BeforeUnloadEvent', Event, {});
const PromiseRejectionEvent = event_kind('PromiseRejectionEvent', Event, { promise: null, reason: undefined });

const handlers = ['abort', 'animationend', 'animationstart', 'beforeinput', 'blur', 'cancel', 'canplay', 'change', 'click', 'close',
    'contextmenu', 'copy', 'cut', 'dblclick', 'drag', 'dragend', 'dragenter', 'dragleave', 'dragover', 'dragstart', 'drop', 'ended', 'error',
    'focus', 'focusin', 'focusout', 'input', 'invalid', 'keydown', 'keypress', 'keyup', 'load', 'loadeddata', 'loadstart', 'mousedown',
    'mouseenter', 'mouseleave', 'mousemove', 'mouseout', 'mouseover', 'mouseup', 'mousewheel', 'paste', 'pause', 'play', 'pointercancel',
    'pointerdown', 'pointerenter', 'pointerleave', 'pointermove', 'pointerout', 'pointerover', 'pointerup', 'progress', 'reset', 'resize',
    'scroll', 'select', 'submit', 'toggle', 'transitionend', 'wheel'];
/* Their properties. The window has to know of some that somebody listens. */
const accessors = {};
const no_handlers = (o, more) => {
    for (const k of more ? handlers.concat(more) : handlers)
        define(o, 'on' + k, accessors[k] || (accessors[k] = { get() { return handler(this || window, k); }, set(v) { hidden(this || window, 'on' + k, v); $.watch(k); }, configurable: true, enumerable: true }));
};

/* ---- the kinds of nodes ---- */

let making = [];
const customs = new Map(), custom_names = new Map();

class Node extends EventTarget {
    constructor() {
        const target = new.target;
        if (making.length) {
            const n = making[making.length - 1];
            making[making.length - 1] = null;
            if (n) { Object.setPrototypeOf(n, target.prototype); return n; }
        }
        const name = custom_names.get(target);
        if (!name) throw new TypeError('Illegal constructor');
        const n = $.element(name);
        hidden(n, CUSTOM, true);
        Object.setPrototypeOf(n, target.prototype);
        return n;
    }
    get ownerDocument() { return this === document ? null : document; }
    get baseURI() { return $.base(); }
    get nodeName() { const t = this.nodeType; return t === 1 ? this.tagName : t === 3 ? '#text' : t === 8 ? '#comment' : t === 9 ? '#document' : '#document-fragment'; }
    get nodeValue() { return null; }
    set nodeValue(v) {}
    getRootNode() { let n = this; while (n.parentNode) n = n.parentNode; return n; }
    isSameNode(n) { return this === n; }
    isEqualNode(n) { return !!n && this.nodeType === n.nodeType && (this.nodeType === 1 ? this.outerHTML === n.outerHTML : this.textContent === n.textContent); }
    lookupNamespaceURI() { return null; }
}
[[1, 'ELEMENT_NODE'], [2, 'ATTRIBUTE_NODE'], [3, 'TEXT_NODE'], [4, 'CDATA_SECTION_NODE'], [7, 'PROCESSING_INSTRUCTION_NODE'], [8, 'COMMENT_NODE'],
 [9, 'DOCUMENT_NODE'], [10, 'DOCUMENT_TYPE_NODE'], [11, 'DOCUMENT_FRAGMENT_NODE'], [1, 'DOCUMENT_POSITION_DISCONNECTED'], [2, 'DOCUMENT_POSITION_PRECEDING'],
 [4, 'DOCUMENT_POSITION_FOLLOWING'], [8, 'DOCUMENT_POSITION_CONTAINS'], [16, 'DOCUMENT_POSITION_CONTAINED_BY']].forEach(([v, k]) => { Node[k] = Node.prototype[k] = v; });
$.install(0, Node.prototype);

const as_nodes = (list) => {
    if (list.length === 1 && typeof list[0] === 'object' && list[0]) return list[0];
    const f = $.fragment();
    for (const n of list) f.appendChild(typeof n === 'object' && n ? n : $.text(String(n)));
    return f;
};
const parent_methods = {
    append(...n) { this.appendChild(as_nodes(n)); },
    prepend(...n) { this.insertBefore(as_nodes(n), this.firstChild); },
    replaceChildren(...n) { const f = as_nodes(n); while (this.firstChild) this.removeChild(this.firstChild); this.appendChild(f); }
};
const child_methods = {
    before(...n) { if (this.parentNode) this.parentNode.insertBefore(as_nodes(n), this); },
    after(...n) { if (this.parentNode) this.parentNode.insertBefore(as_nodes(n), this.nextSibling); },
    replaceWith(...n) { const p = this.parentNode, next = this.nextSibling; if (!p) return; const f = as_nodes(n); p.removeChild(this); p.insertBefore(f, next && next.parentNode === p ? next : null); },
    remove() { if (this.parentNode) this.parentNode.removeChild(this); }
};

class CharacterData extends Node {
    get nodeValue() { return this.data; }
    set nodeValue(v) { this.data = v === null ? '' : v; }
    get length() { return this.data.length; }
    substringData(at, n) { return this.data.substr(at, n); }
    appendData(t) { this.data += t; }
    insertData(at, t) { this.replaceData(at, 0, t); }
    deleteData(at, n) { this.replaceData(at, n, ''); }
    replaceData(at, n, t) { const d = this.data; this.data = d.slice(0, at) + t + d.slice(at + n); }
    get nextElementSibling() { let n = this.nextSibling; while (n && n.nodeType !== 1) n = n.nextSibling; return n; }
    get previousElementSibling() { let n = this.previousSibling; while (n && n.nodeType !== 1) n = n.previousSibling; return n; }
}
own(CharacterData.prototype, child_methods);
$.install(1, CharacterData.prototype);
class Text extends CharacterData {
    constructor(t = '') { return $.text(String(t)); }
    get wholeText() { let a = this, t = ''; while (a.previousSibling && a.previousSibling.nodeType === 3) a = a.previousSibling; for (; a && a.nodeType === 3; a = a.nextSibling) t += a.data; return t; }
    splitText(at) { const n = $.text(this.data.slice(at)); this.data = this.data.slice(0, at); if (this.parentNode) this.parentNode.insertBefore(n, this.nextSibling); return n; }
}
class Comment extends CharacterData { constructor(t = '') { return $.comment(String(t)); } }

/* ---- lists ---- */

const list_methods = {
    item(i) { return this[i >>> 0] || null; },
    [Symbol.iterator]: Array.prototype.values, values: Array.prototype.values, keys: Array.prototype.keys,
    entries: Array.prototype.entries, forEach: Array.prototype.forEach
};
class NodeList {}
own(NodeList.prototype, list_methods);
class HTMLCollection {}
own(HTMLCollection.prototype, { item: list_methods.item, [Symbol.iterator]: Array.prototype.values });
$.install(4, NodeList.prototype);
$.install(4, HTMLCollection.prototype);
own(HTMLCollection.prototype, { namedItem(k) { for (const e of this) if (e.id === k || e.getAttribute('name') === k) return e; return null; } });
class HTMLOptionsCollection extends HTMLCollection {}
class RadioNodeList extends NodeList {
    get value() { for (const e of this) if (e.checked) return e.value; return ''; }
    set value(v) { for (const e of this) if (e.value === String(v)) { e.checked = true; break; } }
}
$.install(4, RadioNodeList.prototype);
const token = (t) => { t = String(t); if (!t) throw error('SyntaxError', 'The token must not be empty'); if (/\s/.test(t)) throw error('InvalidCharacterError', 'The token must not have a space'); return t; };

class DOMTokenList {
    constructor(e, name) { hidden(this, 'e', e); hidden(this, 'n', name); }
    get value() { return this.e.getAttribute(this.n) || ''; }
    set value(v) { this.e.setAttribute(this.n, v); }
    get length() { return words(this.value).length; }
    item(i) { return words(this.value)[i] || null; }
    contains(t) { return this.n === 'class' ? $.has_class(this.e, String(t)) : words(this.value).includes(String(t)); }
    add(...t) { t = t.map(token); const all = words(this.value), n = all.length; for (const w of t) if (!all.includes(w)) all.push(w); if (all.length !== n || !n) this.value = all.join(' '); }
    remove(...t) { t = t.map(token); const all = words(this.value), left = all.filter((w) => !t.includes(w)); if (left.length !== all.length) this.value = left.join(' '); }
    toggle(t, on) { t = token(t); const has = this.contains(t); if (on === undefined ? has : !on) { if (has) this.remove(t); return false; } if (!has) this.add(t); return true; }
    replace(a, b) { if (!this.contains(a)) return false; this.value = words(this.value).map((w) => w === a ? b : w).filter((w, i, l) => l.indexOf(w) === i).join(' '); return true; }
    supports() { return false; }
    toString() { return this.value; }
    forEach(f, self) { words(this.value).forEach(f, self); }
    keys() { return words(this.value).keys(); }
    entries() { return words(this.value).entries(); }
    values() { return words(this.value).values(); }
    [Symbol.iterator]() { return words(this.value).values(); }
}
for (let i = 0; i < 12; i++) define(DOMTokenList.prototype, i, { get() { return words(this.value)[i]; }, configurable: true });
const tokens = (e, name) => { const all = e[CLASSES] || hidden(e, CLASSES, {}); return all[name] || (all[name] = new DOMTokenList(e, name)); };

class Attr {
    constructor(name, value, owner) { this.name = this.localName = this.nodeName = name; hidden(this, 'v', value); this.ownerElement = owner || null; this.specified = true; this.namespaceURI = null; }
    get value() { return this.ownerElement ? this.ownerElement.getAttribute(this.name) || '' : this.v; }
    set value(v) { this.v = String(v); if (this.ownerElement) this.ownerElement.setAttribute(this.name, v); }
    get nodeValue() { return this.value; }
    get textContent() { return this.value; }
    get nodeType() { return 2; }
}

class DOMRect {
    constructor(x = 0, y = 0, w = 0, h = 0) { this.x = x; this.y = y; this.width = w; this.height = h; }
    get left() { return this.x; }
    get top() { return this.y; }
    get right() { return this.x + this.width; }
    get bottom() { return this.y + this.height; }
    toJSON() { return { x: this.x, y: this.y, width: this.width, height: this.height, left: this.x, top: this.y, right: this.right, bottom: this.bottom }; }
    static fromRect(r) { return new DOMRect(r.x, r.y, r.width, r.height); }
}

const dash = (k) => k.replace(/[A-Z]/g, (c) => '-' + c.toLowerCase());
const data_of = (e) => e[DATA] || hidden(e, DATA, new Proxy({}, {
    get: (t, k) => { if (typeof k !== 'string') return undefined; const v = e.getAttribute('data-' + dash(k)); return v === null ? Object.prototype[k] : v; },
    set: (t, k, v) => { e.setAttribute('data-' + dash(k), v); return true; },
    has: (t, k) => typeof k === 'string' && e.hasAttribute('data-' + dash(k)),
    deleteProperty: (t, k) => { e.removeAttribute('data-' + dash(k)); return true; },
    ownKeys: () => e.getAttributeNames().filter((n) => n.startsWith('data-')).map((n) => n.slice(5).replace(/-([a-z])/g, (m, c) => c.toUpperCase())),
    getOwnPropertyDescriptor: (t, k) => { const v = e.getAttribute('data-' + dash(String(k))); return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true }; }
}));

/* ---- Element ---- */

/* What insertRule() has changed has to count now */
const settle = () => { if (dirty.size) sheets_write(); };
const size_of = (e, what) => { settle(); return $.size(e, what); };
const rect_of = (e) => { settle(); const r = $.rect(e); return new DOMRect(r[0], r[1], r[2], r[3]); };
/* It changes with the element: React takes away [0] until there is none */
class NamedNodeMap {
    constructor(e) { hidden(this, ATTRIBUTES, e); }
    get length() { return this[ATTRIBUTES].getAttributeNames().length; }
    item(i) { const n = this[ATTRIBUTES].getAttributeNames()[i]; return n === undefined ? null : new Attr(n, '', this[ATTRIBUTES]); }
    getNamedItem(n) { return this[ATTRIBUTES].getAttributeNode(n); }
    getNamedItemNS(ns, n) { return this[ATTRIBUTES].getAttributeNode(n); }
    setNamedItem(a) { return this[ATTRIBUTES].setAttributeNode(a); }
    removeNamedItem(n) { const a = this.getNamedItem(n); if (!a) throw error('NotFoundError'); return this[ATTRIBUTES].removeAttributeNode(a); }
    *[Symbol.iterator]() { for (let i = 0; i < this.length; i++) yield this.item(i); }
}
const attributes_of = {
    get(t, k) { return typeof k === 'symbol' || k in t ? Reflect.get(t, k, t) : (/^\d+$/.test(k) ? t.item(k) : t.getNamedItem(k)) || undefined; },
    has: (t, k) => k in t || (typeof k === 'string' && (/^\d+$/.test(k) ? k < t.length : t[ATTRIBUTES].hasAttribute(k))),
    ownKeys: (t) => { const all = t[ATTRIBUTES].getAttributeNames(); return [ATTRIBUTES, ...all.map((n, i) => String(i)), ...all.filter((n) => !/^\d+$/.test(n))]; },
    getOwnPropertyDescriptor(t, k) { const v = k === ATTRIBUTES ? null : this.get(t, k); return v ? { value: v, enumerable: /^\d+$/.test(k), configurable: true, writable: false } : Reflect.getOwnPropertyDescriptor(t, k); }
};
class Element extends Node {
    get classList() { return tokens(this, 'class'); }
    set classList(v) { this.className = v; }
    get part() { return tokens(this, 'part'); }
    get attributes() { return this[ATTRIBUTES] || hidden(this, ATTRIBUTES, new Proxy(new NamedNodeMap(this), attributes_of)); }
    getAttributeNode(n) { return this.hasAttribute(n) ? new Attr(String(n).toLowerCase(), '', this) : null; }
    setAttributeNode(a) { this.setAttribute(a.name, a.v === undefined ? a.value : a.v); a.ownerElement = this; return null; }
    removeAttributeNode(a) { a.v = a.value; this.removeAttribute(a.name); a.ownerElement = null; return a; }
    getAttributeNS(ns, n) { return this.getAttribute(n); }
    setAttributeNS(ns, n, v) { this.setAttribute(n, v); }
    removeAttributeNS(ns, n) { this.removeAttribute(n); }
    hasAttributeNS(ns, n) { return this.hasAttribute(n); }
    hasAttributes() { return this.getAttributeNames().length > 0; }
    toggleAttribute(n, on) { const has = this.hasAttribute(n); if (on === undefined ? has : !on) { this.removeAttribute(n); return false; } if (!has) this.setAttribute(n, ''); return true; }
    get namespaceURI() { return this instanceof SVGElement ? 'http://www.w3.org/2000/svg' : 'http://www.w3.org/1999/xhtml'; }
    get prefix() { return null; }
    getBoundingClientRect() { return rect_of(this); }
    getClientRects() { const r = rect_of(this); return r.width || r.height ? [r] : []; }
    get clientWidth() { return size_of(this, 0); }
    get clientHeight() { return size_of(this, 1); }
    get clientLeft() { return size_of(this, 2); }
    get clientTop() { return size_of(this, 3); }
    get scrollWidth() { return size_of(this, 4); }
    get scrollHeight() { return size_of(this, 5); }
    get scrollTop() { return this === document.documentElement ? $.view()[3] : 0; }
    set scrollTop(v) { if (this === document.documentElement || this === document.body) window.scrollTo($.view()[2], v); }
    get scrollLeft() { return this === document.documentElement ? $.view()[2] : 0; }
    set scrollLeft(v) { if (this === document.documentElement || this === document.body) window.scrollTo(v, $.view()[3]); }
    scrollTo(x, y) { if (this === document.documentElement || this === document.body) window.scrollTo(x, y); }
    scroll(x, y) { this.scrollTo(x, y); }
    scrollBy(x, y) { if (this === document.documentElement || this === document.body) window.scrollBy(x, y); }
    scrollIntoView() { $.reveal(this); }
    scrollIntoViewIfNeeded() { $.reveal(this); }
    insertAdjacentElement(where, n) { this.insertAdjacent(where, n); return n; }
    insertAdjacentText(where, t) { this.insertAdjacent(where, $.text(String(t))); }
    insertAdjacentHTML(where, t) {
        const out = /^(before|after)begin$/i.test(where) || /^(before|after)end$/i.test(where) ? 0 : 1;
        this.insertAdjacent(where, $.parse(String(t), /^(beforebegin|afterend)$/i.test(where) && out === 0 && this.parentNode && this.parentNode.nodeType === 1 ? this.parentNode : this));
    }
    insertAdjacent(where, n) {
        switch (String(where).toLowerCase()) {
        case 'beforebegin': if (this.parentNode) this.parentNode.insertBefore(n, this); break;
        case 'afterbegin': this.insertBefore(n, this.firstChild); break;
        case 'beforeend': this.appendChild(n); break;
        case 'afterend': if (this.parentNode) this.parentNode.insertBefore(n, this.nextSibling); break;
        default: throw error('SyntaxError');
        }
    }
    setHTMLUnsafe(t) { this.innerHTML = t; }
    animate() { return { cancel: nothing, finish: nothing, play: nothing, pause: nothing, addEventListener: nothing, removeEventListener: nothing, finished: Promise.resolve(), onfinish: null, playState: 'finished' }; }
    getAnimations() { return []; }
    setPointerCapture() {}
    releasePointerCapture() {}
    hasPointerCapture() { return false; }
    requestFullscreen() { return Promise.reject(new TypeError('not supported')); }
    checkVisibility() { const r = rect_of(this); return r.width > 0 || r.height > 0; }
    /* What is in it is not shown: the page shows what the element has itself */
    attachShadow(o) {
        if (this[SHADOW]) throw error('NotSupportedError');
        const s = $.fragment();
        Object.setPrototypeOf(s, ShadowRoot.prototype);
        hidden(s, 'host', this);
        hidden(s, 'mode', o && o.mode === 'closed' ? 'closed' : 'open');
        return hidden(this, SHADOW, s);
    }
    get shadowRoot() { const s = this[SHADOW]; return s && s.mode === 'open' ? s : null; }
    get assignedSlot() { return null; }
}
own(Element.prototype, parent_methods);
own(Element.prototype, child_methods);
$.install(2, Element.prototype);
define(Element.prototype, Symbol.unscopables, { value: Object.assign(Object.create(null), { append: true, prepend: true, before: true, after: true, remove: true, replaceWith: true }) });

class HTMLElement extends Element {
    get style() { return this[STYLE] || hidden(this, STYLE, $.style(this)); }
    set style(v) { this.setAttribute('style', v); }
    get dataset() { return data_of(this); }
    get innerText() { return $.inner_text(this); }
    set innerText(t) {
        const f = $.fragment();
        String(t).split(/\r\n|\r|\n/).forEach((l, i) => { if (i) f.appendChild($.element('br')); if (l) f.appendChild($.text(l)); });
        this.replaceChildren(f);
    }
    get outerText() { return this.innerText; }
    get offsetWidth() { return size_of(this, 6); }
    get offsetHeight() { return size_of(this, 7); }
    get offsetLeft() { return size_of(this, 8); }
    get offsetTop() { return size_of(this, 9); }
    get offsetParent() { settle(); return $.offset_parent(this); }
    get contentEditable() { return this.getAttribute('contenteditable') || 'inherit'; }
    set contentEditable(v) { this.setAttribute('contenteditable', v); }
    get isContentEditable() { return false; }
    get tabIndex() { const v = parseInt(this.getAttribute('tabindex')); return isNaN(v) ? /^(a|button|input|select|textarea)$/.test(this.localName) ? 0 : -1 : v; }
    set tabIndex(v) { this.setAttribute('tabindex', v); }
    click() { if (!this.disabled) press(this, {}); }
    focus() { set_focus(this, true); }
    blur() { if (document.activeElement === this) set_focus(null, true); }
    attachInternals() { return { setFormValue: nothing, setValidity: nothing, states: new Set(), form: null }; }
    showPopover() { this.style.display = 'block'; }
    hidePopover() { this.style.display = 'none'; }
}
no_handlers(HTMLElement.prototype);
$.reflect('HTMLElement', HTMLElement.prototype);
$.proto('', HTMLElement.prototype);

const link_parts = {};
for (const k of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'username', 'password'])
    define(link_parts, k, { get() { try { return new URL(this.href)[k]; } catch (e) { return ''; } }, configurable: true, enumerable: true,
        set(v) { try { const u = new URL(this.href); u[k] = v; this.href = u.href; } catch (e) {} } });
own(link_parts, { get text() { return this.textContent; }, set text(v) { this.textContent = v; }, get relList() { return tokens(this, 'rel'); }, set relList(v) { this.rel = v; }, get origin() { try { return new URL(this.href).origin; } catch (e) { return ''; } }, toString() { return this.href; } });
for (const k of ['origin', 'toString', 'text', 'relList']) define(link_parts, k, { enumerable: true });

const checks = {
    get willValidate() { return !this.disabled; },
    get validity() {
        const v = this.value, r = { valueMissing: false, typeMismatch: false, patternMismatch: false, tooLong: false, tooShort: false, customError: !!this[STATE] };
        if (this.hasAttribute('required')) r.valueMissing = this.type === 'checkbox' || this.type === 'radio' ? !this.checked : !v;
        if (v && this.type === 'email') r.typeMismatch = !/^[^\s@]+@[^\s@]+$/.test(v);
        if (v && this.hasAttribute('pattern')) try { r.patternMismatch = !new RegExp('^(?:' + this.getAttribute('pattern') + ')$').test(v); } catch (e) {}
        r.valid = !r.valueMissing && !r.typeMismatch && !r.patternMismatch && !r.customError;
        return r;
    },
    get validationMessage() { return this[STATE] || (this.validity.valid ? '' : 'This field is not filled in properly.'); },
    setCustomValidity(t) { hidden(this, STATE, String(t)); },
    checkValidity() { return this.disabled || this.validity.valid || (fire(this, new Event('invalid', { cancelable: true })), false); },
    reportValidity() { return this.checkValidity(); },
    get labels() { return this.id ? document.querySelectorAll('label[for="' + CSS.escape(this.id) + '"]') : []; }
};
const text_field = {
    select() { set_focus(this, true); },
    setSelectionRange(a, b) { hidden(this, 'range', [a, b]); },
    get selectionStart() { return this.range ? this.range[0] : this.value.length; },
    set selectionStart(v) { this.setSelectionRange(v, this.selectionEnd); },
    get selectionEnd() { return this.range ? this.range[1] : this.value.length; },
    set selectionEnd(v) { this.setSelectionRange(this.selectionStart, v); },
    get selectionDirection() { return 'none'; },
    setRangeText(t) { this.value = t; }
};
const float = (e, k, none) => { const v = parseFloat(e.getAttribute(k)); return isNaN(v) ? none : v; };
const number = (e, k, none) => { const v = parseInt(e.getAttribute(k)); return isNaN(v) ? none : v; };

/* tags, the name of the class, what it has besides script.c's */
const frame_methods = {
    get contentWindow() { return window_of($.frame_of(this)); },
    get contentDocument() { const w = $.window($.frame_of(this)); return w ? w.document : null; }
};
const elements = [
    ['html', 'HTMLHtmlElement'], ['head', 'HTMLHeadElement'], ['title', 'HTMLTitleElement', { get text() { return this.textContent; }, set text(v) { this.textContent = v; } }],
    ['body', 'HTMLBodyElement'], ['div', 'HTMLDivElement'], ['span', 'HTMLSpanElement'], ['p', 'HTMLParagraphElement'], ['br', 'HTMLBRElement'], ['hr', 'HTMLHRElement'],
    ['h1 h2 h3 h4 h5 h6', 'HTMLHeadingElement'], ['ul', 'HTMLUListElement'], ['ol', 'HTMLOListElement'], ['li', 'HTMLLIElement'], ['dl', 'HTMLDListElement'],
    ['pre', 'HTMLPreElement'], ['blockquote q', 'HTMLQuoteElement'], ['base', 'HTMLBaseElement'], ['slot', 'HTMLSlotElement', { assignedNodes() { return []; }, assignedElements() { return []; } }],
    ['a', 'HTMLAnchorElement', link_parts], ['area', 'HTMLAreaElement', link_parts], ['meta', 'HTMLMetaElement'],
    ['link', 'HTMLLinkElement', { get relList() { const l = tokens(this, 'rel'); l.supports = (t) => t === 'stylesheet'; return l; }, get sheet() { return sheet_of(this); } }],
    ['style', 'HTMLStyleElement', { get sheet() { return sheet_of(this); } }],
    ['script', 'HTMLScriptElement', { get text() { return this.textContent; }, set text(v) { this.textContent = v; }, get async() { return this.hasAttribute('async'); }, set async(v) { this.toggleAttribute('async', !!v); } }],
    ['img', 'HTMLImageElement', { get complete() { return $.picture(this)[2]; }, get naturalWidth() { return $.picture(this)[0]; }, get naturalHeight() { return $.picture(this)[1]; },
        get width() { return this.isConnected ? this.offsetWidth : number(this, 'width', 0); }, set width(v) { this.setAttribute('width', v); },
        get height() { return this.isConnected ? this.offsetHeight : number(this, 'height', 0); }, set height(v) { this.setAttribute('height', v); },
        get currentSrc() { return this.src; }, decode() { return Promise.resolve(); } }],
    ['input', 'HTMLInputElement', { ...null }, [checks, text_field, {
        get files() { return this.type === 'file' ? [] : null; }, get list() { return document.getElementById(this.getAttribute('list')); },
        get valueAsNumber() { return this.value === '' ? NaN : +this.value; }, set valueAsNumber(v) { this.value = v; }, stepUp(n = 1) { this.value = +this.value + n; }, stepDown(n = 1) { this.value = +this.value - n; },
        get indeterminate() { return false; }, set indeterminate(v) {} }]],
    ['textarea', 'HTMLTextAreaElement', null, [checks, text_field, { get type() { return 'textarea'; }, get textLength() { return this.value.length; } }]],
    ['button', 'HTMLButtonElement', null, [checks]],
    ['select', 'HTMLSelectElement', null, [checks, {
        get type() { return this.multiple ? 'select-multiple' : 'select-one'; }, get length() { return this.options.length; }, item(i) { return this.options[i] || null; },
        get selectedOptions() { return Array.from(this.options).filter((o) => o.selected); },
        add(o, before) { this.insertBefore(o, typeof before === 'number' ? this.options[before] || null : before || null); },
        remove(i) { if (i === undefined) child_methods.remove.call(this); else if (this.options[i]) this.options[i].remove(); } }]],
    ['option', 'HTMLOptionElement', { get text() { return this.textContent.trim().replace(/\s+/g, ' '); }, set text(v) { this.textContent = v; },
        get label() { return this.getAttribute('label') || this.text; }, get index() { const s = this.closest('select'); return s ? Array.prototype.indexOf.call(s.options, this) : 0; } }],
    ['optgroup', 'HTMLOptGroupElement'], ['label', 'HTMLLabelElement', { get control() { const a = $.active(this); return a && a !== this ? a : null; } }],
    ['fieldset', 'HTMLFieldSetElement'], ['legend', 'HTMLLegendElement'], ['output', 'HTMLOutputElement', { get value() { return this.textContent; }, set value(v) { this.textContent = v; } }],
    ['form', 'HTMLFormElement', null, [{
        get length() { return this.elements.length; }, reset() { if (fire(this, new Event('reset', { bubbles: true, cancelable: true }))) $.reset(this); },
        submit() { $.submit(this, null); }, requestSubmit(by) { submit(this, by || null, true); },
        get enctype() { return this.getAttribute('enctype') || 'application/x-www-form-urlencoded'; }, set enctype(v) { this.setAttribute('enctype', v); },
        checkValidity() { let good = true; for (const e of this.elements) if (e.checkValidity && !e.checkValidity()) good = false; return good; },
        reportValidity() { return this.checkValidity(); }, get relList() { return tokens(this, 'rel'); }, [Symbol.iterator]() { return Array.from(this.elements).values(); } }]],
    ['iframe', 'HTMLIFrameElement', { get sandbox() { return tokens(this, 'sandbox'); }, get srcdoc() { return this.getAttribute('srcdoc') || ''; }, set srcdoc(v) { this.setAttribute('srcdoc', v); } }, [frame_methods]],
    ['frame', 'HTMLFrameElement', frame_methods], ['frameset', 'HTMLFrameSetElement'],
    ['canvas', 'HTMLCanvasElement', { getContext() { return null; }, toDataURL() { return 'data:,'; }, toBlob(f) { setTimeout(f, 0, null); },
        get width() { return number(this, 'width', 300); }, set width(v) { this.setAttribute('width', v); }, get height() { return number(this, 'height', 150); }, set height(v) { this.setAttribute('height', v); } }],
    ['template', 'HTMLTemplateElement', { get content() { return template(this); }, get innerHTML() { return $.html(template(this), false); }, set innerHTML(t) { const c = template(this); while (c.firstChild) c.removeChild(c.firstChild); c.appendChild($.parse(String(t), null)); } }],
    ['table', 'HTMLTableElement', { get rows() { return this.querySelectorAll(':scope>tr,:scope>thead>tr,:scope>tbody>tr,:scope>tfoot>tr'); }, get tBodies() { return this.querySelectorAll(':scope>tbody'); },
        get tHead() { return this.querySelector(':scope>thead'); }, get tFoot() { return this.querySelector(':scope>tfoot'); }, get caption() { return this.querySelector(':scope>caption'); },
        insertRow(i = -1) { const r = this.rows, n = $.element('tr'), at = i < 0 || i >= r.length ? null : r[i]; if (at) at.before(n); else (this.tBodies[this.tBodies.length - 1] || this.appendChild($.element('tbody'))).appendChild(n); return n; },
        deleteRow(i) { const r = this.rows; if (r.length) r[i < 0 ? r.length - 1 : i].remove(); },
        createTHead() { return this.tHead || this.insertBefore($.element('thead'), this.firstChild); }, createTBody() { return this.appendChild($.element('tbody')); } }],
    ['thead tbody tfoot', 'HTMLTableSectionElement', { get rows() { return this.querySelectorAll(':scope>tr'); }, insertRow(i = -1) { return this.insertBefore($.element('tr'), i < 0 ? null : this.rows[i] || null); }, deleteRow(i) { const r = this.rows; if (r.length) r[i < 0 ? r.length - 1 : i].remove(); } }],
    ['tr', 'HTMLTableRowElement', { get cells() { return this.querySelectorAll(':scope>td,:scope>th'); }, insertCell(i = -1) { return this.insertBefore($.element('td'), i < 0 ? null : this.cells[i] || null); }, deleteCell(i) { const c = this.cells; if (c.length) c[i < 0 ? c.length - 1 : i].remove(); },
        get rowIndex() { const t = this.closest('table'); return t ? Array.prototype.indexOf.call(t.rows, this) : -1; }, get sectionRowIndex() { return this.parentNode ? Array.prototype.indexOf.call(this.parentNode.rows || [], this) : -1; } }],
    ['td th', 'HTMLTableCellElement', { get cellIndex() { return this.parentNode ? Array.prototype.indexOf.call(this.parentNode.cells || [], this) : -1; } }],
    ['caption', 'HTMLTableCaptionElement'], ['col colgroup', 'HTMLTableColElement'],
    ['details', 'HTMLDetailsElement'], ['dialog', 'HTMLDialogElement', { show() { this.setAttribute('open', ''); }, showModal() { this.setAttribute('open', ''); }, close(v) { if (v !== undefined) this.returnValue = v; if (this.hasAttribute('open')) { this.removeAttribute('open'); fire(this, new Event('close')); } } }],
    ['progress', 'HTMLProgressElement', { get value() { return Math.min(float(this, 'value', 0), this.max); }, set value(v) { this.setAttribute('value', v); }, get max() { return float(this, 'max', 1) || 1; }, set max(v) { this.setAttribute('max', v); }, get position() { return this.hasAttribute('value') ? this.value / this.max : -1; } }],
    ['meter', 'HTMLMeterElement', { get value() { return float(this, 'value', 0); }, set value(v) { this.setAttribute('value', v); }, get max() { return float(this, 'max', 1); }, set max(v) { this.setAttribute('max', v); }, get min() { return float(this, 'min', 0); }, set min(v) { this.setAttribute('min', v); } }], ['time', 'HTMLTimeElement'], ['picture', 'HTMLPictureElement'], ['source', 'HTMLSourceElement'],
    ['object', 'HTMLObjectElement'], ['embed', 'HTMLEmbedElement'], ['font', 'HTMLFontElement'], ['datalist', 'HTMLDataListElement', { get options() { return this.querySelectorAll('option'); } }]
];
const media_methods = { play() { return Promise.reject(error('NotSupportedError')); }, pause() {}, load() {}, canPlayType() { return ''; }, get paused() { return true; }, get duration() { return NaN; }, get readyState() { return 0; } };
class HTMLMediaElement extends HTMLElement {}
own(HTMLMediaElement.prototype, media_methods);
class HTMLUnknownElement extends HTMLElement {}
class SVGElement extends Element { get tagName() { return this.localName; } get className() { return { baseVal: this.getAttribute('class') || '', animVal: '' }; } get ownerSVGElement() { return this.parentElement && this.parentElement.closest('svg'); } getBBox() { return rect_of(this); } }
for (const k of ['style', 'dataset', 'tabIndex', 'focus', 'blur']) define(SVGElement.prototype, k, Object.getOwnPropertyDescriptor(HTMLElement.prototype, k));
no_handlers(SVGElement.prototype);
const interfaces = { Node, CharacterData, Text, Comment, Element, HTMLElement, HTMLMediaElement, HTMLUnknownElement, SVGElement, NamedNodeMap, NodeList, RadioNodeList, HTMLCollection, HTMLOptionsCollection, DOMTokenList, Attr, DOMRect, DOMRectReadOnly: DOMRect };
for (const [tags, name, more, others] of elements) {
    const C = interfaces[name] = { [name]: class extends HTMLElement {} }[name];
    if (more) own(C.prototype, more);
    if (others) for (const o of others) own(C.prototype, o);
    $.reflect(name, C.prototype);
    for (const t of tags.split(' ')) $.proto(t, C.prototype);
}
for (const [tag, name] of [['audio', 'HTMLAudioElement'], ['video', 'HTMLVideoElement']]) {
    const C = interfaces[name] = { [name]: class extends HTMLMediaElement {} }[name];
    $.reflect('HTMLMediaElement', C.prototype);
    $.proto(tag, C.prototype);
}
interfaces.SVGSVGElement = class SVGSVGElement extends SVGElement {};
$.proto('svg', interfaces.SVGSVGElement.prototype);
$.proto('#svg', SVGElement.prototype);
$.proto('#text', Text.prototype);
$.proto('#comment', Comment.prototype);

function template(e) {
    return e[CONTENT] || hidden(e, CONTENT, $.content(e));
}

/* ---- documents ---- */

const query_methods = { getElementById(id) { return $.by_id(this, String(id)); } };
class DocumentFragment extends Node {
    constructor() { return $.fragment(); }
}
own(DocumentFragment.prototype, parent_methods);
own(DocumentFragment.prototype, query_methods);
$.install(5, DocumentFragment.prototype);
class ShadowRoot extends DocumentFragment {}
define(ShadowRoot.prototype, 'innerHTML', Object.getOwnPropertyDescriptor(Element.prototype, 'innerHTML'));
$.proto('#fragment', DocumentFragment.prototype);

const by_name = (tag) => ({ get() { return this.getElementsByTagName(tag); }, configurable: true });
let state = 'loading', current = null, written = null, reopened = false;
let left = false;                       /* the page is on its way out */
class Document extends Node {
    constructor() { return $.new_document(); }
    get documentElement() { return this.firstElementChild; }
    get head() { return $.part(this, 0); }
    get body() { return $.part(this, 1); }
    set body(b) { const old = this.body; if (old) old.replaceWith(b); }
    get title() { const t = this.querySelector('title'); return t ? t.textContent.trim().replace(/\s+/g, ' ') : ''; }
    set title(v) { let t = this.querySelector('title'); if (!t && this.head) t = this.head.appendChild($.element('title')); if (t) t.textContent = v; if (this === document) $.titled(); }
    get readyState() { return this === document ? state : 'complete'; }
    get currentScript() { return current; }
    get defaultView() { return this === document ? window : null; }
    get location() { return this === document ? location : null; }
    set location(v) { location.href = v; }
    get URL() { return $.url(); }
    get documentURI() { return $.url(); }
    get referrer() { return $.referrer(); }
    get domain() { return location.hostname; }
    set domain(v) {}
    get cookie() { return $.cookies(); }
    set cookie(v) { $.cookie(String(v)); }
    get characterSet() { return 'UTF-8'; }
    get charset() { return 'UTF-8'; }
    get inputEncoding() { return 'UTF-8'; }
    get contentType() { return 'text/html'; }
    get compatMode() { return $.quirks() ? 'BackCompat' : 'CSS1Compat'; }
    get doctype() { return $.quirks() ? null : { name: 'html', nodeType: 10, publicId: '', systemId: '', nodeName: 'html' }; }
    get activeElement() { return $.focused() || this.body; }
    hasFocus() { return true; }
    get hidden() { return left; }
    get visibilityState() { return left ? 'hidden' : 'visible'; }
    get fullscreenElement() { return null; }
    get scrollingElement() { return this.documentElement; }
    get implementation() { return { hasFeature: () => true, createHTMLDocument: (t) => { const d = $.new_document(); if (t !== undefined) d.title = t; return d; }, createDocument: () => $.new_document(), createDocumentType: () => null }; }
    get lastModified() { return new Date().toLocaleString(); }
    get styleSheets() { return Array.from(this.querySelectorAll('style,link[rel~=stylesheet]')).map(sheet_of); }
    get adoptedStyleSheets() { return adopted; }
    set adoptedStyleSheets(list) { adopt(Array.from(list)); }
    get fonts() { return { ready: Promise.resolve(), load: () => Promise.resolve([]), check: () => true, add: nothing, status: 'loaded', addEventListener: nothing, removeEventListener: nothing, forEach: nothing }; }
    createElement(name) {
        name = String(name);
        const C = customs.size && customs.get(name.toLowerCase());
        return C ? new C.type() : $.element(name);
    }
    createElementNS(ns, name) { const e = $.element(String(name).replace(/^.*:/, '')); if (ns === 'http://www.w3.org/2000/svg' && !(e instanceof SVGElement)) Object.setPrototypeOf(e, SVGElement.prototype); return e; }
    createTextNode(t) { return $.text(String(t)); }
    createComment(t) { return $.comment(String(t)); }
    createCDATASection(t) { return $.text(String(t)); }
    createDocumentFragment() { return $.fragment(); }
    createAttribute(n) { return new Attr(String(n).toLowerCase(), ''); }
    createEvent(kind) { const C = kinds[kind] || kinds[String(kind).replace(/s$/, '')] || { HTMLEvents: Event, MouseEvents: MouseEvent }[kind] || Event; return new C(''); }
    createRange() { return new Range(); }
    createTreeWalker(root, what, filter) { return new TreeWalker(root, what, filter); }
    createNodeIterator(root, what, filter) { return new TreeWalker(root, what, filter, true); }
    importNode(n, deep) { return n.cloneNode(deep); }
    adoptNode(n) { if (n.parentNode) n.parentNode.removeChild(n); return n; }
    getElementsByName(n) { return this.querySelectorAll('[name="' + CSS.escape(String(n)) + '"]'); }
    elementFromPoint(x, y) { return $.at_point(x, y); }
    elementsFromPoint(x, y) { const e = $.at_point(x, y), all = []; for (let n = e; n && n.nodeType === 1; n = n.parentNode) all.push(n); return all; }
    getSelection() { return window.getSelection(); }
    queryCommandSupported() { return false; }
    queryCommandEnabled() { return false; }
    execCommand() { return false; }
    exitFullscreen() { return Promise.resolve(); }
    open() { reopened = true; if (this.body) this.body.replaceChildren(); return this; }
    close() { reopened = false; written = null; }
    write(...t) {
        const f = $.parse(t.join(''), null, true);
        if (this !== document) { this.body.appendChild(f); return; }
        if (!current && !reopened && state !== 'loading') this.open();
        const after = written && written.parentNode ? written : current && current.parentNode ? current : null, last = f.lastChild;
        if (after) after.parentNode.insertBefore(f, after.nextSibling); else this.body.appendChild(f);
        if (last) written = last;
    }
    writeln(...t) { this.write(...t, '\n'); }
}
own(Document.prototype, parent_methods);
own(Document.prototype, query_methods);
no_handlers(Document.prototype, ['readystatechange', 'visibilitychange', 'DOMContentLoaded']);
for (const [k, t] of [['forms', 'form'], ['images', 'img'], ['scripts', 'script'], ['embeds', 'embed']]) define(Document.prototype, k, by_name(t));
define(Document.prototype, 'links', { get() { return this.querySelectorAll('a[href],area[href]'); }, configurable: true });
define(Document.prototype, 'anchors', { get() { return this.querySelectorAll('a[name]'); }, configurable: true });
define(Document.prototype, 'all', { get() { return this.getElementsByTagName('*'); }, configurable: true });
$.install(5, Document.prototype);
class HTMLDocument extends Document {}
$.proto('#document', HTMLDocument.prototype);
Object.setPrototypeOf(Document.prototype, $.names(document, Node.prototype));   /* document.myform */
Object.setPrototypeOf(document, HTMLDocument.prototype);
Object.assign(interfaces, { DocumentFragment, ShadowRoot, Document, HTMLDocument });

class DOMParser {
    parseFromString(text, type) {
        const d = $.new_document(), t = $.parse(String(text), null);
        d.body.appendChild(t);
        for (const e of Array.from(d.body.children)) { if (!/^(title|meta|link|base|style)$/.test(e.localName)) break; d.head.appendChild(e); }
        return d;
    }
}
class XMLSerializer { serializeToString(n) { const t = $.html(n, true); return n.nodeType === 1 && !n.hasAttribute('xmlns') ? t.replace(/^<[^\s>\/]+/, '$& xmlns="' + n.namespaceURI + '"') : t; } }

const NodeFilter = { FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3, SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 1, SHOW_TEXT: 4, SHOW_COMMENT: 128, SHOW_DOCUMENT: 256 };
class TreeWalker {
    constructor(root, what = NodeFilter.SHOW_ALL, filter = null, iterator = false) { this.root = this.currentNode = this.referenceNode = root; this.whatToShow = what >>> 0; this.filter = filter; hidden(this, 'first', iterator); }
    test(n) {
        if (!(this.whatToShow >>> (n.nodeType - 1) & 1)) return 3;
        const f = this.filter;
        return f ? typeof f === 'function' ? f(n) : f.acceptNode(n) : 1;
    }
    nextNode() {
        let n = this.currentNode, r = 3;
        if (this.first) { this.first = false; if (this.test(n) === 1) return n; }
        for (;;) {
            let next = r !== 2 ? n.firstChild : null;
            while (!next && n && n !== this.root) { next = n.nextSibling; if (!next) n = n.parentNode; }
            if (!next) return null;
            n = next;
            if ((r = this.test(n)) === 1) return this.currentNode = this.referenceNode = n;
        }
    }
    previousNode() {
        let n = this.currentNode;
        while (n !== this.root) {
            let p = n.previousSibling;
            if (p) while (p.lastChild) p = p.lastChild; else p = n.parentNode;
            if (!p) return null;
            n = p;
            if (this.test(n) === 1) return this.currentNode = n;
            if (n === this.root) break;
        }
        return null;
    }
    parentNode() { let n = this.currentNode; while (n && n !== this.root) { n = n.parentNode; if (n && this.test(n) === 1) return this.currentNode = n; } return null; }
    firstChild() { return this.child(this.currentNode.firstChild, 'nextSibling'); }
    lastChild() { return this.child(this.currentNode.lastChild, 'previousSibling'); }
    nextSibling() { return this.currentNode === this.root ? null : this.child(this.currentNode.nextSibling, 'nextSibling'); }
    previousSibling() { return this.currentNode === this.root ? null : this.child(this.currentNode.previousSibling, 'previousSibling'); }
    child(n, step) { for (; n; n = n[step]) if (this.test(n) === 1) return this.currentNode = n; return null; }
    detach() {}
}
class Range {
    constructor() { this.startContainer = this.endContainer = this.commonAncestorContainer = document; this.startOffset = this.endOffset = 0; }
    get collapsed() { return this.startContainer === this.endContainer && this.startOffset === this.endOffset; }
    setStart(n, o) { this.startContainer = this.commonAncestorContainer = n; this.startOffset = o; }
    setEnd(n, o) { this.endContainer = n; this.endOffset = o; }
    setStartBefore(n) { this.setStart(n.parentNode, Array.prototype.indexOf.call(n.parentNode.childNodes, n)); }
    setStartAfter(n) { this.setStart(n.parentNode, Array.prototype.indexOf.call(n.parentNode.childNodes, n) + 1); }
    setEndBefore(n) { this.setEnd(n.parentNode, Array.prototype.indexOf.call(n.parentNode.childNodes, n)); }
    setEndAfter(n) { this.setEnd(n.parentNode, Array.prototype.indexOf.call(n.parentNode.childNodes, n) + 1); }
    selectNode(n) { this.setStartBefore(n); this.setEndAfter(n); }
    selectNodeContents(n) { this.setStart(n, 0); this.setEnd(n, n.childNodes.length); }
    collapse(start) { if (start) this.setEnd(this.startContainer, this.startOffset); else this.setStart(this.endContainer, this.endOffset); }
    cloneRange() { return Object.assign(new Range(), this); }
    createContextualFragment(t) { return $.parse(String(t), null, true); }
    getBoundingClientRect() { const n = this.startContainer; return n.nodeType === 1 ? rect_of(n) : n.parentElement ? rect_of(n.parentElement) : new DOMRect(); }
    getClientRects() { return [this.getBoundingClientRect()]; }
    deleteContents() { if (this.startContainer === this.endContainer && this.startContainer.nodeType !== 3) for (let i = this.endOffset; i-- > this.startOffset;) this.startContainer.childNodes[i].remove(); }
    insertNode(n) { const c = this.startContainer; if (c.nodeType === 3) c.after(n); else c.insertBefore(n, c.childNodes[this.startOffset] || null); }
    toString() { return this.startContainer === this.endContainer ? this.startContainer.nodeType === 3 ? this.startContainer.data.slice(this.startOffset, this.endOffset) : this.startContainer.textContent : ''; }
    detach() {}
}
const selection = { rangeCount: 0, isCollapsed: true, anchorNode: null, focusNode: null, anchorOffset: 0, focusOffset: 0, type: 'None', removeAllRanges: nothing, addRange: nothing, getRangeAt: () => new Range(), collapse: nothing, selectAllChildren: nothing, empty: nothing, toString: () => '' };

/* ---- style sheets ---- */

class CSSStyleDeclaration {}
$.install(6, CSSStyleDeclaration.prototype);
const rules_of = (text) => {          /* roughly: where the outer braces end */
    const all = [];
    let depth = 0, from = 0, quote = '';
    text = text.replace(/\/\*[^]*?\*\//g, '');
    for (let i = 0; i < text.length; i++) {
        const c = text[i];
        if (quote) { if (c === '\\') i++; else if (c === quote) quote = ''; }
        else if (c === '"' || c === "'") quote = c;
        else if (c === '{') depth++;
        else if ((c === '}' && --depth <= 0) || (c === ';' && !depth)) { all.push(text.slice(from, i + 1).trim()); from = i + 1; depth = 0; }
    }
    return all;
};
class CSSRule {
    constructor(t) { this.cssText = t; this.type = t[0] === '@' ? 4 : 1; if (this.type === 1) this.selectorText = this.head; else this.conditionText = this.head.replace(/^@\S+\s*/, ''); }
    get head() { return this.cssText.slice(0, this.cssText.indexOf('{')).trim(); }
    get body() { return this.cssText.slice(this.cssText.indexOf('{') + 1, -1); }
    get style() { const e = $.element('i'); e.style.cssText = this.body; return e.style; }      /* a copy */
    get cssRules() { return rules_of(this.body).map((r) => new CSSRule(r)); }
    get media() { return { mediaText: this.conditionText || '' }; }
}
const dirty = new Set();
class CSSStyleSheet {
    constructor() { hidden(this, RULES, []); hidden(this, 'node', null); this.disabled = false; this.type = 'text/css'; }
    get ownerNode() { return this.node; }
    get href() { return this.node && this.node.localName === 'link' ? this.node.href : null; }
    get cssRules() { return this[RULES].map((t) => new CSSRule(t)); }
    get rules() { return this.cssRules; }
    changed() { if (!dirty.size) queueMicrotask(sheets_write); dirty.add(this); }
    insertRule(t, at = 0) { this[RULES].splice(at, 0, String(t)); this.changed(); return at; }
    addRule(s, t) { this.insertRule(s + '{' + t + '}', this[RULES].length); }
    deleteRule(at) { this[RULES].splice(at, 1); this.changed(); }
    removeRule(at) { this.deleteRule(at); }
    replaceSync(t) { this[RULES] = rules_of(String(t)); this.changed(); }
    replace(t) { this.replaceSync(t); return Promise.resolve(this); }
}
function sheets_write() {
    const all = Array.from(dirty);
    dirty.clear();
    for (const s of all) if (s.node && s.node.localName === 'style') $.sheet_text(s.node, s[RULES].join('\n'));
}
function sheet_of(e) {
    if (!e.isConnected) return null;
    let s = e[RULES];
    if (!s) {
        s = hidden(e, RULES, new CSSStyleSheet());
        s.node = e;
        if (e.localName === 'style') s[RULES] = rules_of(e.textContent);
    }
    return s;
}
let adopted = [];
function adopt(list) {
    for (const s of adopted) if (!list.includes(s) && s.node) { s.node.remove(); s.node = null; }
    for (const s of list) if (!s.node) { s.node = document.head.appendChild($.element('style')); s.changed(); }
    adopted = list;
}
const CSS = {
    supports: (a, b) => $.supports(b === undefined ? String(a) : a + ':' + b),
    escape: (t) => String(t).replace(/[^\w\-\u0080-\uFFFF]/g, '\\$&').replace(/^(-?)([0-9])/, (m, d, n) => d + '\\3' + n + ' ').replace(/^-$/, '\\-')
};
class MediaQueryList extends EventTarget {
    constructor(t) { super(); this.media = t; this.onchange = null; hidden(this, 'was', $.media(t)); }
    get matches() { return $.media(this.media); }
    addListener(f) { this.addEventListener('change', f); }
    removeListener(f) { this.removeEventListener('change', f); }
}
const media_lists = [];

/* ---- clicks, focus, forms ---- */

function set_focus(e, script) {
    const old = $.focused();
    if (old === e) return;
    if (old) {
        fire(old, new FocusEvent('blur', { relatedTarget: e }));
        fire(old, new FocusEvent('focusout', { bubbles: true, relatedTarget: e }));
    }
    if (script) $.focus(e);
    if (e) {
        fire(e, new FocusEvent('focus', { relatedTarget: old }));
        fire(e, new FocusEvent('focusin', { bubbles: true, relatedTarget: old }));
    }
}

const disabled = (e) => !!e && /^(button|input|select|textarea)$/.test(e.localName) && e.disabled;
const changed = (e) => { fire(e, new InputEvent('input', { bubbles: true })); fire(e, new Event('change', { bubbles: true })); };

/* The answer: it has not been cancelled */
function submit(form, by, check) {
    if (check && !form.hasAttribute('novalidate') && !(by && by.hasAttribute('formnovalidate')) && !form.checkValidity()) {
        for (const e of form.elements) if (e.validity && !e.validity.valid && !e.disabled) { set_focus(e, true); break; }
        $.say('This form is not filled in properly.');
        return;
    }
    if (fire(form, new SubmitEvent('submit', { bubbles: true, cancelable: true, submitter: by })) && form.isConnected) $.submit(form, by);
}

function press(e, init) {
    const a = $.active(e), of_label = a && a !== e && !a.contains(e);
    if (disabled(e) || (!of_label && disabled(a))) return;
    const kind = a && !of_label && a.localName === 'input' && (a.type === 'checkbox' || a.type === 'radio') ? a.type : '';
    const event = new PointerEvent('click', { bubbles: true, cancelable: true, composed: true, view: window, detail: 1, ...init });
    if (kind) {
        const was = a.checked, other = kind === 'radio' && !was ? $.radio(a) : null;
        a.checked = kind === 'radio' ? true : !was;
        if (!fire(e, event)) { a.checked = was; if (other) other.checked = true; }
        else if (a.checked !== was && a.isConnected) changed(a);
        return;
    }
    if (!fire(e, event) || !a || !a.isConnected) return;
    if (of_label) { if (!/^(input|select|textarea)$/.test(a.localName) || a.type === 'checkbox' || a.type === 'radio') press(a, {}); else { set_focus(a, false); $.activate(a); } return; }
    const type = a.type;
    if (a.localName === 'button' ? type === 'submit' : a.localName === 'input' && (type === 'submit' || type === 'image')) { if (a.form) submit(a.form, a, true); }
    else if (/^(button|input)$/.test(a.localName) && type === 'reset') { if (a.form) a.form.reset(); }
    else if (a.localName === 'a' && /^\s*javascript:/i.test(a.getAttribute('href') || '')) go(a.getAttribute('href'));
    else if (a.localName === 'summary') { const d = a.parentNode; $.activate(a); if (d) fire(d, new Event('toggle')); }
    else { if (/^(input|select|textarea)$/.test(a.localName)) set_focus(a, false); $.activate(a); }
}

const key_names = { 8: 'Backspace', 9: 'Tab', 13: 'Enter', 16: 'Shift', 17: 'Control', 18: 'Alt', 27: 'Escape', 32: ' ', 33: 'PageUp', 34: 'PageDown', 35: 'End', 36: 'Home',
    37: 'ArrowLeft', 38: 'ArrowUp', 39: 'ArrowRight', 40: 'ArrowDown', 45: 'Insert', 46: 'Delete' };
const key_codes = { 32: 'Space', 186: 'Semicolon', 187: 'Equal', 188: 'Comma', 189: 'Minus', 190: 'Period', 191: 'Slash', 192: 'Backquote', 219: 'BracketLeft', 220: 'Backslash', 221: 'BracketRight', 222: 'Quote' };

/* ---- addresses ---- */

const special = { 'http:': '80', 'https:': '443', 'ws:': '80', 'wss:': '443', 'ftp:': '21', 'file:': '' };
const IN_PATH = /[^\x21\x24-\x3b\x3d\x40-\x5f\x61-\x7a\x7c\x7e%]/gu, IN_QUERY = /[^\x21\x24-\x3b\x3d\x3f-\x7e%]/gu;
const escape_in = (t, set) => t.replace(set, (c) => { try { return encodeURIComponent(c).replace(/'/g, '%27').replace(/^([^%])$/, (x) => '%' + x.charCodeAt(0).toString(16).toUpperCase()); } catch (e) { return '%EF%BF%BD'; } });
function dots(path) {
    const out = [], all = path.split('/');
    all.shift();
    all.forEach((p, i) => {
        const last = i === all.length - 1, plain = p.replace(/%2e/gi, '.');
        if (plain === '..') { out.pop(); if (last) out.push(''); } else if (plain === '.') { if (last) out.push(''); } else out.push(p);
    });
    return '/' + out.join('/');
}
function split_url(text, base) {
    let t = String(text).trim().replace(/[\t\n\r]/g, ''), m = /^([a-z][a-z0-9+.\-]*):/i.exec(t);
    const u = { protocol: '', username: '', password: '', hostname: '', port: '', pathname: '', search: '', hash: '' };
    let b = null;
    if (base !== undefined && base !== null) b = split_url(base);
    if (m) { u.protocol = m[1].toLowerCase() + ':'; t = t.slice(m[0].length); if (b && b.protocol === u.protocol && u.protocol in special && !/^[\/\\]/.test(t)) m = null; }
    if (!m) { if (!b) throw new TypeError('Invalid URL: ' + String(text).slice(0, 200)); u.protocol = b.protocol; }
    const known = u.protocol in special;
    let i = t.indexOf('#');
    if (i >= 0) { u.hash = t.slice(i); t = t.slice(0, i); }
    i = t.indexOf('?');
    if (i >= 0) { u.search = t.slice(i); t = t.slice(0, i); }
    if (known) t = t.replace(/\\/g, '/');
    if (t.startsWith('//')) {
        const h = /^\/\/([^\/]*)(.*)$/s.exec(t), at = h[1].lastIndexOf('@');
        let host = h[1].slice(at + 1);
        if (at >= 0) { const c = h[1].slice(0, at).split(':'); u.username = c.shift(); u.password = c.join(':'); }
        const port = /:(\d*)$/.exec(host);
        if (port) { host = host.slice(0, port.index); u.port = port[1] === special[u.protocol] ? '' : port[1]; }
        try { host = decodeURIComponent(host); } catch (e) {}
        if ((!host && known && u.protocol !== 'file:') || /[\s<>^|%\/\\]/.test(host)) throw new TypeError('Invalid URL: ' + String(text).slice(0, 200));
        u.hostname = host.toLowerCase();
        t = h[2];
    } else if (known && m && u.protocol !== 'file:') {
        return split_url(u.protocol + '//' + t.replace(/^\/*/, '') + u.search + u.hash);
    } else if (!m) {
        u.username = b.username; u.password = b.password; u.hostname = b.hostname; u.port = b.port;
        if (!t) { t = b.pathname; if (!u.search && i < 0) u.search = b.search; }
        else if (t[0] !== '/') t = b.pathname.replace(/[^\/]*$/, '') + t;
    }
    if (known || t[0] === '/') t = dots(t[0] === '/' ? t : '/' + t);
    u.pathname = escape_in(t, IN_PATH);
    u.search = u.search === '?' ? '' : escape_in(u.search, IN_QUERY);
    u.hash = u.hash === '#' ? '' : escape_in(u.hash, /[^\x21\x23-\x3b\x3d\x3f-\x5f\x61-\x7e%]/gu);
    return u;
}

const form_escape = (t) => encodeURIComponent(t).replace(/[!'()~]/g, (c) => '%' + c.charCodeAt(0).toString(16).toUpperCase()).replace(/%20/g, '+');
const form_plain = (t) => { t = t.replace(/\+/g, ' '); try { return decodeURIComponent(t); } catch (e) { return t; } };
class URLSearchParams {
    constructor(from = '') {
        let list = [];
        if (typeof from === 'object' && from && typeof from[Symbol.iterator] === 'function') list = Array.from(from, ([k, v]) => [String(k), String(v)]);
        else if (typeof from === 'object' && from) list = Object.keys(from).map((k) => [k, String(from[k])]);
        else list = parse_query(String(from));
        hidden(this, 'list', list);
        hidden(this, 'of', null);
    }
    changed() { if (this.of) this.of.p.search = this.list.length ? '?' + this : ''; }
    append(k, v) { this.list.push([String(k), String(v)]); this.changed(); }
    delete(k, v) { this.list = this.list.filter((p) => p[0] !== k || (v !== undefined && p[1] !== String(v))); this.changed(); }
    get(k) { const p = this.list.find((p) => p[0] === String(k)); return p ? p[1] : null; }
    getAll(k) { return this.list.filter((p) => p[0] === String(k)).map((p) => p[1]); }
    has(k, v) { return this.list.some((p) => p[0] === String(k) && (v === undefined || p[1] === String(v))); }
    set(k, v) { k = String(k); const i = this.list.findIndex((p) => p[0] === k); if (i < 0) this.list.push([k, String(v)]); else { this.list[i][1] = String(v); this.list = this.list.filter((p, j) => j <= i || p[0] !== k); } this.changed(); }
    sort() { this.list.sort((a, b) => a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0); this.changed(); }
    get size() { return this.list.length; }
    forEach(f, self) { for (const [k, v] of this.list) f.call(self, v, k, this); }
    keys() { return this.list.map((p) => p[0]).values(); }
    values() { return this.list.map((p) => p[1]).values(); }
    entries() { return this.list.map((p) => p.slice()).values(); }
    [Symbol.iterator]() { return this.entries(); }
    toString() { return this.list.map(([k, v]) => form_escape(k) + '=' + form_escape(v)).join('&'); }
}
const parse_query = (t) => t.replace(/^\?/, '').split('&').filter((p) => p).map((p) => { const i = p.indexOf('='); return i < 0 ? [form_plain(p), ''] : [form_plain(p.slice(0, i)), form_plain(p.slice(i + 1))]; });

class URL {
    constructor(url, base) { hidden(this, 'p', split_url(url, base)); hidden(this, 'q', null); }
    get href() { const p = this.p; return p.protocol + (p.hostname || p.protocol === 'file:' ? '//' + (p.username ? p.username + (p.password ? ':' + p.password : '') + '@' : '') + this.host : '') + p.pathname + p.search + p.hash; }
    set href(v) { this.p = split_url(v); if (this.q) this.q.list = parse_query(this.p.search); }
    get origin() { const p = this.p; return p.protocol in special && p.protocol !== 'file:' ? p.protocol + '//' + this.host : 'null'; }
    get host() { return this.p.hostname + (this.p.port ? ':' + this.p.port : ''); }
    set host(v) { const m = /^([^:\/]*)(?::(\d+))?/.exec(v); this.p.hostname = m[1]; this.p.port = m[2] === special[this.p.protocol] ? '' : m[2] || ''; }
    get searchParams() { if (!this.q) { this.q = new URLSearchParams(this.p.search); this.q.of = this; } return this.q; }
    get search() { return this.p.search; }
    set search(v) { v = String(v); this.p.search = v && v !== '?' ? escape_in((v[0] === '?' ? v : '?' + v).replace(/#/g, '%23'), IN_QUERY) : ''; if (this.q) this.q.list = parse_query(this.p.search); }
    get hash() { return this.p.hash; }
    set hash(v) { v = String(v); this.p.hash = v && v !== '#' ? v[0] === '#' ? v : '#' + v : ''; }
    get protocol() { return this.p.protocol; }
    set protocol(v) { this.p.protocol = String(v).replace(/:.*$/, '').toLowerCase() + ':'; }
    get pathname() { return this.p.pathname; }
    set pathname(v) { v = String(v); this.p.pathname = escape_in((v[0] === '/' ? v : '/' + v).replace(/\?/g, '%3F').replace(/#/g, '%23'), IN_PATH); }
    toString() { return this.href; }
    toJSON() { return this.href; }
    static canParse(u, b) { try { new URL(u, b); return true; } catch (e) { return false; } }
    static parse(u, b) { try { return new URL(u, b); } catch (e) { return null; } }
    static createObjectURL(b) { const u = 'blob:' + location.origin + '/' + crypto.randomUUID(); blobs.set(u, b); return u; }
    static revokeObjectURL(u) { blobs.delete(u); }
}
for (const k of ['username', 'password', 'hostname', 'port'])
    define(URL.prototype, k, { get() { return this.p[k]; }, set(v) { this.p[k] = String(v); }, configurable: true });
const blobs = new Map();

/* ---- where the page is ---- */

function go(url, replace) {
    url = String(url);
    const m = /^\s*javascript:([^]*)$/i.exec(url);
    if (m) {
        let code = m[1];
        try { code = decodeURIComponent(code); } catch (e) {}
        setTimeout(() => { const r = evaluate(code); if (typeof r === 'string') { document.open(); document.write(r); document.close(); } }, 0);
        return;
    }
    $.go(new URL(url, $.base()).href, !!replace);
}
class Location {
    get href() { return $.url(); }
    set href(v) { go(v); }
    get ancestorOrigins() { return []; }
    assign(v) { go(v); }
    replace(v) { go(v, true); }
    reload() { $.reload(); }
    toString() { return $.url(); }
}
for (const k of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin'])
    define(Location.prototype, k, { get() { try { return new URL($.url())[k]; } catch (e) { return ''; } }, configurable: true, enumerable: true,
        set(v) { const u = new URL($.url()); const old = u.href; u[k] = v; if (k === 'hash' && u.href === old) return; go(u.href); } });
const location = new Location();

const as_state = (s) => s === undefined || s === null ? null : JSON.stringify(s);
const from_state = (s) => { if (s === null || s === undefined) return null; try { return JSON.parse(s); } catch (e) { return null; } };
let history_state = from_state($.state());
class History {
    get length() { return $.visits(); }
    get state() { return history_state; }
    get scrollRestoration() { return 'auto'; }
    set scrollRestoration(v) {}
    back() { $.back(-1); }
    forward() { $.back(1); }
    go(n = 0) { if (n) $.back(n | 0); else $.reload(); }
    pushState(s, t, url) { this.put(s, url, true); }
    replaceState(s, t, url) { this.put(s, url, false); }
    put(s, url, push) {
        const u = url === undefined || url === null ? new URL($.url()) : new URL(String(url), $.base());
        if (u.origin !== location.origin) throw error('SecurityError');
        history_state = from_state(as_state(s));
        $.put_state(u.href, as_state(s), push);
    }
}

/* ---- timers ---- */

let ids = 0, frames = [];
const timers = new Map(), started = $.now();
const now = () => $.now() - started;
function timer(f, ms, every, args) {
    const id = ++ids;
    ms = Math.max(+ms || 0, 0);
    if (every && ms < 10) ms = 10;
    timers.set(id, { id, f, at: $.now() + ms, every: every ? ms : -1, args });
    $.wake(ms);
    return id;
}
function tick() {
    const t = $.now(), due = [];
    for (const o of timers.values()) if (o.at <= t) due.push(o);
    due.sort((a, b) => a.at - b.at || a.id - b.id);
    if (frames.length) {
        const all = frames;
        frames = [];
        for (const o of all) if (o.f) run(o.f, window, now());
    }
    for (const o of due) {
        if (timers.get(o.id) !== o) continue;
        if (o.every >= 0) o.at = Math.max($.now(), o.at + o.every); else timers.delete(o.id);
        if (typeof o.f === 'function') run(o.f, window, ...o.args); else run(() => evaluate(String(o.f)));
        if ($.now() - t > 200) break;           /* the window has to live, too */
    }
    observe_sizes();
}
function next_timer() {
    let first = frames.length ? 0 : -1;
    const t = $.now();
    for (const o of timers.values()) { const d = Math.max(o.at - t, 0); if (first < 0 || d < first) first = d; }
    return first;
}
const setTimeout = (f, ms, ...args) => timer(f, ms, false, args), setInterval = (f, ms, ...args) => timer(f, ms, true, args);
const clearTimeout = (id) => { timers.delete(+id); };
const requestAnimationFrame = (f) => { const id = ++ids; frames.push({ id, f }); $.wake(30); return id; };
const cancelAnimationFrame = (id) => { frames = frames.filter((o) => o.id !== id); };
const requestIdleCallback = (f) => setTimeout(() => f({ didTimeout: false, timeRemaining: () => 40 }), 1);

const performance = new EventTarget();
own(performance, { now, timeOrigin: Date.now(), mark(name) { return { name, startTime: now(), duration: 0, entryType: 'mark' }; }, measure(name) { return { name, startTime: 0, duration: now() }; }, clearMarks: nothing, clearMeasures: nothing,
    getEntries: () => [], getEntriesByName: () => [], getEntriesByType: () => [], setResourceTimingBufferSize: nothing, clearResourceTimings: nothing, toJSON: () => ({}),
    timing: { navigationStart: Date.now(), fetchStart: Date.now(), domLoading: Date.now(), domInteractive: 0, domContentLoadedEventEnd: 0, loadEventEnd: 0, responseStart: Date.now(), requestStart: Date.now() }, navigation: { type: 0, redirectCount: 0 } });

/* ---- watching the tree, the places ---- */

const observers = new Set();
let delivering = false;
class MutationObserver {
    constructor(f) { hidden(this, 'f', f); hidden(this, 'on', []); hidden(this, 'records', []); }
    observe(n, o = {}) {
        o = { ...o };
        if (o.attributes === undefined && (o.attributeFilter || o.attributeOldValue)) o.attributes = true;
        if (o.characterData === undefined && o.characterDataOldValue) o.characterData = true;
        this.on = this.on.filter((x) => x.n !== n);
        this.on.push({ n, o });
        observers.add(this);
        $.observe(true);
    }
    disconnect() { this.on = []; this.records = []; observers.delete(this); if (!observers.size) $.observe(false); }
    takeRecords() { const r = this.records; this.records = []; return r; }
}
class MutationRecord {}
function mutated(type, target, name, old, added, removed, previousSibling, nextSibling) {
    for (const m of observers)
        for (const { n, o } of m.on) {
            if (!o[type] || (n !== target && !(o.subtree && n.contains(target))) || (type === 'attributes' && o.attributeFilter && !o.attributeFilter.includes(name))) continue;
            m.records.push(Object.assign(new MutationRecord(), { type, target, attributeName: name, attributeNamespace: null, oldValue: o[type === 'attributes' ? 'attributeOldValue' : 'characterDataOldValue'] ? old : null,
                addedNodes: added ? [added] : [], removedNodes: removed ? [removed] : [], previousSibling, nextSibling }));
            if (!delivering) { delivering = true; queueMicrotask(deliver); }
            break;
        }
}
function deliver() {
    delivering = false;
    for (const m of Array.from(observers)) { const r = m.takeRecords(); if (r.length) run(m.f, m, r, m); }
}

const seers = new Set(), sizers = new Set();
class IntersectionObserver {
    constructor(f, o = {}) { hidden(this, 'f', f); hidden(this, 'on', new Map()); this.root = o.root || null; this.rootMargin = o.rootMargin || '0px'; this.thresholds = [].concat(o.threshold || 0); }
    observe(e) { this.on.set(e, null); seers.add(this); $.watch('scroll'); $.wake(50); }
    unobserve(e) { this.on.delete(e); }
    disconnect() { this.on.clear(); seers.delete(this); }
    takeRecords() { return []; }
}
class ResizeObserver {
    constructor(f) { hidden(this, 'f', f); hidden(this, 'on', new Map()); }
    observe(e) { this.on.set(e, ''); sizers.add(this); $.wake(50); }
    unobserve(e) { this.on.delete(e); }
    disconnect() { this.on.clear(); sizers.delete(this); }
}
let sizes_at = -1000;
function observe_sizes() {
    if ((!seers.size && !sizers.size) || $.now() - sizes_at < 45) return;
    const v = $.view();
    for (const o of Array.from(sizers)) {
        const all = [];
        for (const [e, was] of o.on) {
            const r = e.isConnected ? rect_of(e) : new DOMRect(), is = r.width + 'x' + r.height;
            if (is === was) continue;
            o.on.set(e, is);
            const s = $.style(e, true), w = parseFloat(s.width) || 0, h = parseFloat(s.height) || 0;
            all.push({ target: e, contentRect: new DOMRect(0, 0, w, h), borderBoxSize: [{ inlineSize: r.width, blockSize: r.height }], contentBoxSize: [{ inlineSize: w, blockSize: h }] });
        }
        if (all.length) run(o.f, o, all, o);
    }
    for (const o of Array.from(seers)) {
        const all = [], m = parseInt(o.rootMargin) || 0;
        for (const [e, was] of o.on) {
            const r = e.isConnected ? rect_of(e) : new DOMRect();
            const seen = e.isConnected && r.bottom >= -m && r.top <= v[1] + m && r.right >= 0 && r.left <= v[0] && (r.width > 0 || r.height > 0 || r.top > 0);
            if (seen === was) continue;
            o.on.set(e, seen);
            all.push({ target: e, isIntersecting: seen, intersectionRatio: seen ? 1 : 0, boundingClientRect: r, intersectionRect: seen ? r : new DOMRect(), rootBounds: new DOMRect(0, 0, v[0], v[1]), time: now() });
        }
        if (all.length) run(o.f, o, all, o);
    }
    sizes_at = $.now();
}

/* ---- custom elements ---- */

const waiting = new Map();
function upgrade(e) {
    const d = customs.get(e.localName);
    if (!d || e[CUSTOM]) return !!d;
    hidden(e, CUSTOM, true);
    making.push(e);
    try { new d.type(); } catch (x) { report(x); return false; } finally { making.pop(); }
    if (d.attributes) for (const n of e.getAttributeNames()) if (d.attributes.includes(n)) run(e.attributeChangedCallback, e, n, null, e.getAttribute(n), null);
    return true;
}
const customElements = {
    define(name, type) {
        if (customs.has(name)) throw error('NotSupportedError', name + ' is defined already');
        const p = type.prototype;
        customs.set(name, { type, attributes: p.attributeChangedCallback ? Array.from(type.observedAttributes || [], String) : null });
        custom_names.set(type, name);
        $.customs(true);
        for (const e of Array.from(document.getElementsByTagName(name))) if (upgrade(e) && e.connectedCallback) run(e.connectedCallback, e);
        const w = waiting.get(name);
        if (w) { waiting.delete(name); w.done(type); }
    },
    get(name) { const d = customs.get(name); return d && d.type; },
    getName(type) { return custom_names.get(type) || null; },
    whenDefined(name) {
        const d = customs.get(name);
        if (d) return Promise.resolve(d.type);
        let w = waiting.get(name);
        if (!w) { w = {}; w.promise = new Promise((done) => { w.done = done; }); waiting.set(name, w); }
        return w.promise;
    },
    upgrade(e) { for (const n of [e, ...e.querySelectorAll('*')]) upgrade(n); }
};
class CustomElementRegistry {}
Object.setPrototypeOf(customElements, CustomElementRegistry.prototype);
/* script.c: what has happened to an element with a '-' in its name */
function react(what, e, name, old, value) {
    if (what === 0) { if (upgrade(e) && e.connectedCallback && e.isConnected) run(e.connectedCallback, e); }
    else if (!e[CUSTOM]) return;
    else if (what === 1) { if (e.disconnectedCallback) run(e.disconnectedCallback, e); }
    else { const d = customs.get(e.localName); if (d && d.attributes && d.attributes.includes(name)) run(e.attributeChangedCallback, e, name, old, value, null); }
}

/* ---- data ---- */

const bytes_of = (d) => typeof d === 'string' ? $.encode(d) : d instanceof ArrayBuffer ? new Uint8Array(d) : ArrayBuffer.isView(d) ? new Uint8Array(d.buffer, d.byteOffset, d.byteLength) : d instanceof Blob ? d.b : $.encode(String(d));
const joined = (list) => { let n = 0; for (const b of list) n += b.length; const to = new Uint8Array(n); n = 0; for (const b of list) { to.set(b, n); n += b.length; } return to; };
class TextEncoder { get encoding() { return 'utf-8'; } encode(t = '') { return $.encode(String(t)); } encodeInto(t, to) { const b = $.encode(t).subarray(0, to.length); to.set(b); return { read: t.length, written: b.length }; } }
class TextDecoder {
    constructor(name = 'utf-8') { this.encoding = String(name).toLowerCase(); this.fatal = false; this.ignoreBOM = false; hidden(this, 'rest', null); }
    decode(d, o) {
        let b = d === undefined ? new Uint8Array(0) : bytes_of(d);
        if (this.rest) { b = joined([this.rest, b]); this.rest = null; }
        if (o && o.stream && /^utf-?8$/.test(this.encoding)) {     /* a character may go on in the next piece */
            let n = b.length, i = 1;
            while (i < 4 && i <= n && (b[n - i] & 0xC0) === 0x80) i++;
            if (i <= n && b[n - i] >= 0xC0 && (b[n - i] >= 0xF0 ? 4 : b[n - i] >= 0xE0 ? 3 : 2) > i) { this.rest = b.slice(n - i); b = b.subarray(0, n - i); }
        }
        return $.decode(b, this.encoding);
    }
}
class Blob {
    constructor(parts = [], o = {}) { hidden(this, 'b', joined(Array.from(parts, bytes_of))); this.type = String(o.type || '').toLowerCase(); }
    get size() { return this.b.length; }
    slice(a, z, type) { const b = new Blob([], { type }); b.b = this.b.slice(a, z); return b; }
    text() { return Promise.resolve($.decode(this.b, 'utf-8')); }
    arrayBuffer() { return Promise.resolve(this.b.slice().buffer); }
}
class File extends Blob { constructor(parts, name, o = {}) { super(parts, o); this.name = String(name); this.lastModified = o.lastModified || Date.now(); } }
class FileReader extends EventTarget {
    constructor() { super(); this.result = null; this.readyState = 0; this.onload = this.onloadend = this.onerror = null; }
    done(v) { setTimeout(() => { this.result = v; this.readyState = 2; fire(this, new ProgressEvent('load')); fire(this, new ProgressEvent('loadend')); }, 0); }
    readAsText(b) { this.done($.decode(b.b, 'utf-8')); }
    readAsArrayBuffer(b) { this.done(b.b.slice().buffer); }
    readAsDataURL(b) { this.done('data:' + (b.type || 'application/octet-stream') + ';base64,' + btoa(Array.from(b.b, (c) => String.fromCharCode(c)).join(''))); }
    abort() {}
}
class FormData {
    constructor(form, by) { hidden(this, 'list', []); if (form) for (const [k, v] of parse_query($.form_data(form, by || null))) this.list.push([k, v.replace(/\r\n/g, '\n')]); }
    append(k, v) { this.list.push([String(k), v instanceof Blob ? v : String(v)]); }
    set(k, v) { this.delete(k); this.append(k, v); }
    get(k) { const p = this.list.find((p) => p[0] === k); return p ? p[1] : null; }
    getAll(k) { return this.list.filter((p) => p[0] === k).map((p) => p[1]); }
    has(k) { return this.list.some((p) => p[0] === k); }
    delete(k) { this.list = this.list.filter((p) => p[0] !== k); }
    forEach(f, self) { for (const [k, v] of this.list) f.call(self, v, k, this); }
    keys() { return this.list.map((p) => p[0]).values(); }
    values() { return this.list.map((p) => p[1]).values(); }
    entries() { return this.list.map((p) => p.slice()).values(); }
    [Symbol.iterator]() { return this.entries(); }
}
class Headers {
    constructor(from) {
        hidden(this, 'map', new Map());
        if (from) for (const [k, v] of typeof from[Symbol.iterator] === 'function' ? from : Object.entries(from)) this.append(k, v);
    }
    append(k, v) { k = String(k).toLowerCase(); this.map.set(k, this.map.has(k) ? this.map.get(k) + ', ' + v : String(v)); }
    set(k, v) { this.map.set(String(k).toLowerCase(), String(v)); }
    get(k) { const v = this.map.get(String(k).toLowerCase()); return v === undefined ? null : v; }
    has(k) { return this.map.has(String(k).toLowerCase()); }
    delete(k) { this.map.delete(String(k).toLowerCase()); }
    forEach(f, self) { for (const [k, v] of this.map) f.call(self, v, k, this); }
    keys() { return this.map.keys(); }
    values() { return this.map.values(); }
    entries() { return this.map.entries(); }
    [Symbol.iterator]() { return this.map.entries(); }
}

/* ---- requests ---- */

const asked = new Map();
/* The body as script.c wants it: [text or bytes, its type] */
function body_of(d) {
    if (d === undefined || d === null) return [null, ''];
    if (typeof d === 'string') return [d, 'text/plain;charset=UTF-8'];
    if (d instanceof URLSearchParams) return [d.toString(), 'application/x-www-form-urlencoded;charset=UTF-8'];
    if (d instanceof FormData) {
        const mark = '----murm386' + Math.random().toString(36).slice(2), parts = [];
        for (const [k, v] of d.list) {
            const file = v instanceof Blob;
            parts.push($.encode('--' + mark + '\r\nContent-Disposition: form-data; name="' + k.replace(/"/g, '%22') + '"' + (file ? '; filename="' + (v.name || 'blob') + '"\r\nContent-Type: ' + (v.type || 'application/octet-stream') : '') + '\r\n\r\n'), bytes_of(v), $.encode('\r\n'));
        }
        parts.push($.encode('--' + mark + '--\r\n'));
        return [joined(parts), 'multipart/form-data; boundary=' + mark];
    }
    if (d instanceof Blob) return [d.b, d.type];
    if (d instanceof ArrayBuffer || ArrayBuffer.isView(d)) return [bytes_of(d), ''];
    return [String(d), 'text/plain;charset=UTF-8'];
}
const clean = (t) => String(t).replace(/[\r\n]+/g, ' ');
/* done(status, url, headers, bytes); status 0: it has failed */
function request(method, url, headers, body, credentials, sync, done) {
    let own_type = null, lines = '';
    for (const [k, v] of headers) {
        if (k === 'content-type') own_type = clean(v);
        else if (!/^(host|cookie|content-length|connection|user-agent|accept-encoding|origin|referer)$/.test(k) && !/^(sec|proxy)-/.test(k)) lines += clean(k) + ': ' + clean(v) + '\r\n';
    }
    const [data, type] = body_of(body), id = ++ids;
    const blob = blobs.get(url);
    if (blob || /^data:/i.test(url)) {
        const b = blob ? blob.b : $.data(url), t = blob ? blob.type : url.slice(5, url.indexOf(',')).replace(/;base64$/i, '');
        const f = () => b ? done(200, url, 'content-type: ' + (t || 'text/plain'), b) : done(0);
        if (sync) f(); else setTimeout(f, 0);
        return id;
    }
    if (sync) { done(...$.request(0, method, url, lines, data, own_type || type, credentials)); return id; }
    asked.set(id, done);
    $.request(id, method, url, lines, data, own_type || type, credentials);
    return id;
}
function answer(id, status, url, head, bytes) {
    const done = asked.get(id);
    asked.delete(id);
    if (done) run(done, null, status, url, head, bytes);
}
const cancel = (id) => { if (asked.delete(id)) $.cancel(id); };
const head_lines = (t) => t.split(/\r?\n/).filter((l) => l.includes(':')).map((l) => { const i = l.indexOf(':'); return [l.slice(0, i).trim().toLowerCase(), l.slice(i + 1).trim()]; });
const charset_in = (type) => { const m = /charset="?([^";]+)/i.exec(type || ''); return m ? m[1].trim() : 'utf-8'; };

class AbortSignal extends EventTarget {
    constructor() { super(); this.aborted = false; this.reason = undefined; this.onabort = null; }
    throwIfAborted() { if (this.aborted) throw this.reason; }
    static abort(reason) { const c = new AbortController(); c.abort(reason); return c.signal; }
    static timeout(ms) { const c = new AbortController(); setTimeout(() => c.abort(error('TimeoutError')), ms); return c.signal; }
    static any(list) { const c = new AbortController(); for (const s of list) if (s.aborted) c.abort(s.reason); else s.addEventListener('abort', () => c.abort(s.reason)); return c.signal; }
}
class AbortController {
    constructor() { this.signal = new AbortSignal(); }
    abort(reason) { const s = this.signal; if (s.aborted) return; s.aborted = true; s.reason = reason === undefined ? error('AbortError', 'The operation was aborted') : reason; fire(s, new Event('abort')); }
}
/* ---- streams: whole pieces, no BYOB readers ---- */
const STREAM = Symbol('stream');
const quiet = (p) => { p.catch(nothing); return p; };
function ends(s, state, why) {
    if (s.state !== 'open') return;
    s.state = state;
    s.why = why;
    for (const [good, bad] of s.waits.splice(0)) if (state === 'closed') good({ done: true, value: undefined }); else bad(why);
    if (s.reader) s.reader.over();
}
function pull(s) {
    if (s.state !== 'open' || s.ending || !s.began || !s.source.pull || (!s.waits.length && s.queue.length >= s.mark)) return;
    if (s.pulling) { s.again = true; return; }
    s.pulling = true;
    let r;
    try { r = s.source.pull(s.control); } catch (e) { s.control.error(e); return; }
    Promise.resolve(r).then(() => { s.pulling = false; if (s.again) { s.again = false; pull(s); } }, (e) => s.control.error(e));
}
class ReadableStreamDefaultController {
    constructor(s) { hidden(this, STREAM, s); }
    get desiredSize() { const s = this[STREAM]; return s.state === 'open' ? s.mark - s.queue.length : s.state === 'closed' ? 0 : null; }
    enqueue(value) {
        const s = this[STREAM];
        if (s.state !== 'open' || s.ending) throw new TypeError('the stream has ended');
        if (s.waits.length) s.waits.shift()[0]({ done: false, value }); else s.queue.push(value);
        pull(s);
    }
    close() {
        const s = this[STREAM];
        if (s.state !== 'open' || s.ending) throw new TypeError('the stream has ended');
        s.ending = true;
        if (!s.queue.length) ends(s, 'closed');
    }
    error(e) { const s = this[STREAM]; s.queue = []; ends(s, 'errored', e); }
}
class ReadableStreamDefaultReader {
    constructor(stream) {
        const s = hidden(this, STREAM, stream[STREAM]);
        if (s.reader) throw new TypeError('the stream has a reader already');
        s.reader = this;
        hidden(this, 'end', null);
        hidden(this, 'closed', quiet(new Promise((good, bad) => { this.end = [good, bad]; })));
        if (s.state !== 'open') this.over();
    }
    over() { const s = this[STREAM]; if (s.state === 'closed') this.end[0](); else this.end[1](s.why); }
    read() {
        const s = this[STREAM];
        if (!s || s.reader !== this) return Promise.reject(new TypeError('the reader has been released'));
        if (s.owner) s.owner.bodyUsed = true;
        if (s.queue.length) {
            const value = s.queue.shift();
            if (s.ending && !s.queue.length) ends(s, 'closed'); else pull(s);
            return Promise.resolve({ done: false, value });
        }
        if (s.state === 'closed') return Promise.resolve({ done: true, value: undefined });
        if (s.state === 'errored') return Promise.reject(s.why);
        return new Promise((good, bad) => { s.waits.push([good, bad]); pull(s); });
    }
    cancel(why) { return stop_stream(this[STREAM], why); }
    releaseLock() {
        const s = this[STREAM];
        if (s.reader !== this) return;
        const e = new TypeError('the reader has been released');
        for (const [, bad] of s.waits.splice(0)) bad(e);
        this.end[1](e);
        s.reader = null;
    }
}
function stop_stream(s, why) {
    if (s.state === 'errored') return Promise.reject(s.why);
    if (s.state === 'closed') return Promise.resolve();
    s.queue = [];
    ends(s, 'closed');
    try { return Promise.resolve(s.source.cancel ? s.source.cancel(why) : undefined).then(() => {}); } catch (e) { return Promise.reject(e); }
}
class ReadableStream {
    constructor(source, o) {
        source = source || {};
        const s = hidden(this, STREAM, { source, queue: [], waits: [], state: 'open', why: undefined, mark: o && o.highWaterMark !== undefined ? +o.highWaterMark : 1, began: false, ending: false, pulling: false, again: false, reader: null, owner: null, control: null });
        s.control = new ReadableStreamDefaultController(s);
        const r = source.start ? source.start(s.control) : undefined;
        Promise.resolve(r).then(() => { s.began = true; pull(s); }, (e) => s.control.error(e));
    }
    get locked() { return !!this[STREAM].reader; }
    cancel(why) { return this.locked ? Promise.reject(new TypeError('the stream has a reader')) : stop_stream(this[STREAM], why); }
    getReader() { return new ReadableStreamDefaultReader(this); }
    tee() {
        const from = this.getReader(), to = [], open = [true, true];
        let busy = false;
        const next = () => {
            if (busy) return;
            busy = true;
            from.read().then(({ done, value }) => { busy = false; to.forEach((c, i) => { if (!open[i]) return; if (done) c.close(); else c.enqueue(value); }); }, (e) => to.forEach((c) => c.error(e)));
        };
        return [0, 1].map((i) => new ReadableStream({ start(c) { to[i] = c; }, pull: next, cancel(why) { open[i] = false; return open[0] || open[1] ? undefined : from.cancel(why); } }));
    }
    async pipeTo(to, o = {}) {
        const from = this.getReader(), w = to.getWriter(), signal = o.signal;
        try {
            for (;;) {
                if (signal) signal.throwIfAborted();
                const { done, value } = await from.read();
                if (done) break;
                await w.ready;
                await w.write(value);
            }
            if (!o.preventClose) await w.close();
        } catch (e) {
            if (!o.preventAbort) quiet(w.abort(e));
            if (!o.preventCancel) quiet(from.cancel(e));
            throw e;
        } finally {
            from.releaseLock();
            w.releaseLock();
        }
    }
    pipeThrough(by, o) { quiet(this.pipeTo(by.writable, o)); return by.readable; }
    async *values(o) {
        const from = this.getReader();
        let over = false;
        try {
            for (;;) {
                const { done, value } = await from.read();
                if (done) { over = true; return; }
                yield value;
            }
        } finally {
            if (!over && !(o && o.preventCancel)) quiet(from.cancel());
            from.releaseLock();
        }
    }
    static from(all) {
        const at = (all[Symbol.asyncIterator] || all[Symbol.iterator]).call(all);
        return new ReadableStream({ async pull(c) { const { done, value } = await at.next(); if (done) c.close(); else c.enqueue(value); }, cancel(why) { return at.return && at.return(why); } });
    }
}
hidden(ReadableStream.prototype, Symbol.asyncIterator, ReadableStream.prototype.values);
class WritableStreamDefaultController { constructor(s) { hidden(this, STREAM, s); this.signal = new AbortController().signal; } error(e) { fails(this[STREAM], e); } }
function fails(s, e) { if (s.state !== 'open') return; s.state = 'errored'; s.why = e; s.end[1](e); }
class WritableStream {
    constructor(sink, o) {
        const s = hidden(this, STREAM, { sink: sink || {}, state: 'open', why: undefined, mark: o && o.highWaterMark !== undefined ? +o.highWaterMark : 1, left: 0, last: null, writer: null, control: null, closed: null, end: null });
        s.closed = quiet(new Promise((good, bad) => { s.end = [good, bad]; }));
        s.control = new WritableStreamDefaultController(s);
        s.last = quiet(Promise.resolve(s.sink.start ? s.sink.start(s.control) : undefined));
        s.last.catch((e) => fails(s, e));
    }
    get locked() { return !!this[STREAM].writer; }
    getWriter() { return new WritableStreamDefaultWriter(this); }
    abort(why) { return this.locked ? Promise.reject(new TypeError('the stream has a writer')) : give_up(this[STREAM], why); }
    close() { return this.locked ? Promise.reject(new TypeError('the stream has a writer')) : write_end(this[STREAM]); }
}
function give_up(s, why) {
    if (s.state !== 'open') return Promise.resolve();
    fails(s, why);
    return Promise.resolve(s.sink.abort ? s.sink.abort(why) : undefined).then(() => {});
}
/* One after the other, as they have been asked for */
function in_turn(s, f) {
    s.left++;
    const r = s.last.then(() => { if (s.state === 'errored') throw s.why; return f(); }).then(() => { s.left--; }, (e) => { s.left--; fails(s, e); throw e; });
    s.last = quiet(r);
    return r;
}
function write_end(s) {
    if (s.state !== 'open') return Promise.reject(s.why || new TypeError('the stream has ended'));
    const r = in_turn(s, () => s.sink.close && s.sink.close()).then(() => { s.state = 'closed'; s.end[0](); });
    s.state = 'closing';
    return r;
}
class WritableStreamDefaultWriter {
    constructor(stream) {
        const s = hidden(this, STREAM, stream[STREAM]);
        if (s.writer) throw new TypeError('the stream has a writer already');
        s.writer = this;
    }
    get closed() { return this[STREAM].closed; }
    get ready() { const s = this[STREAM]; return s.left < s.mark ? Promise.resolve() : s.last; }
    get desiredSize() { const s = this[STREAM]; return s.state === 'errored' ? null : s.state === 'open' ? s.mark - s.left : 0; }
    write(v) { const s = this[STREAM]; return s.state === 'open' ? in_turn(s, () => s.sink.write && s.sink.write(v, s.control)) : Promise.reject(s.why || new TypeError('the stream has ended')); }
    close() { return write_end(this[STREAM]); }
    abort(why) { return give_up(this[STREAM], why); }
    releaseLock() { const s = this[STREAM]; if (s.writer === this) s.writer = null; }
}
class TransformStreamDefaultController {
    constructor(c, stop) { hidden(this, 'c', c); hidden(this, 'stop', stop); }
    get desiredSize() { return this.c.desiredSize; }
    enqueue(v) { this.c.enqueue(v); }
    error(e) { this.c.error(e); this.stop(e); }
    terminate() { this.c.close(); this.stop(new TypeError('the stream has been ended')); }
}
class TransformStream {
    constructor(by, o, other) {
        by = by || {};
        let c, began, more = null;
        const wants = () => { if (more) { more(); more = null; } };
        const readable = new ReadableStream({ start(to) { c = new TransformStreamDefaultController(to, (e) => { wants(); fails(writable[STREAM], e); }); }, pull: wants, cancel(why) { wants(); fails(writable[STREAM], why); return by.cancel && by.cancel(why); } }, other || { highWaterMark: 0 });
        const writable = new WritableStream({
            start() { began = by.start ? by.start(c) : undefined; return began; },
            async write(v) {
                if (c.desiredSize <= 0 && !readable[STREAM].waits.length) await new Promise((go) => { more = go; });
                try { if (by.transform) await by.transform(v, c); else c.enqueue(v); } catch (e) { c.c.error(e); throw e; }
            },
            async close() { if (by.flush) await by.flush(c); if (readable[STREAM].state === 'open' && !readable[STREAM].ending) c.c.close(); },
            abort(why) { c.c.error(why); }
        }, o);
        this.readable = readable;
        this.writable = writable;
    }
}
class TextDecoderStream extends TransformStream { constructor(label, o) { const d = new TextDecoder(label, o); super({ transform(v, c) { const t = d.decode(v, { stream: true }); if (t) c.enqueue(t); }, flush(c) { const t = d.decode(); if (t) c.enqueue(t); } }); this.encoding = d.encoding; } }
class TextEncoderStream extends TransformStream { constructor() { super({ transform(v, c) { c.enqueue($.encode(String(v))); } }); this.encoding = 'utf-8'; } }
class CountQueuingStrategy { constructor(o) { this.highWaterMark = o.highWaterMark; } size() { return 1; } }
class ByteLengthQueuingStrategy { constructor(o) { this.highWaterMark = o.highWaterMark; } size(v) { return v.byteLength; } }
async function all_of(stream) {
    const parts = [];
    for await (const v of stream) parts.push(bytes_of(v));
    return joined(parts);
}

class Body {
    take() {
        if (this.bodyUsed || (this.flow && this.flow.locked)) return Promise.reject(new TypeError('the body has been read already'));
        this.bodyUsed = true;
        return this.flow ? all_of(this.flow) : Promise.resolve(this.bytes || new Uint8Array(0));
    }
    text() { return this.take().then((b) => $.decode(b, charset_in(this.headers.get('content-type')))); }
    json() { return this.text().then(JSON.parse); }
    arrayBuffer() { return this.take().then((b) => b.slice().buffer); }
    blob() { return this.take().then((b) => { const r = new Blob([], { type: this.headers.get('content-type') || '' }); r.b = b; return r; }); }
    formData() { return this.text().then((t) => { const f = new FormData(); for (const [k, v] of parse_query(t)) f.append(k, v); return f; }); }
    get body() {
        const bytes = this.bytes;
        if (!this.flow && bytes) {
            hidden(this, 'flow', new ReadableStream({ start(c) { if (bytes.length) c.enqueue(bytes); c.close(); } }));
            this.flow[STREAM].owner = this;
        }
        return this.flow || null;
    }
}
class Response extends Body {
    constructor(body, o = {}) {
        super();
        const flow = body instanceof ReadableStream, [data, type] = body_of(flow ? null : body);
        this.status = o.status === undefined ? 200 : o.status;
        this.statusText = o.statusText || '';
        this.headers = new Headers(o.headers);
        if (type && !this.headers.has('content-type')) this.headers.set('content-type', type);
        this.type = 'default'; this.url = ''; this.redirected = false; this.bodyUsed = false;
        hidden(this, 'bytes', data === null ? null : bytes_of(data));
        if (flow) { hidden(this, 'flow', body); body[STREAM].owner = this; }
    }
    get ok() { return this.status >= 200 && this.status < 300; }
    clone() { const r = new Response(null, this); r.url = this.url; r.type = this.type; r.redirected = this.redirected; r.bytes = this.bytes; if (this.flow && !this.bytes) { const [x, y] = this.flow.tee(); hidden(this, 'flow', x); hidden(r, 'flow', y); } return r; }
    static error() { const r = new Response(); r.status = 0; r.type = 'error'; return r; }
    static json(d, o = {}) { return new Response(JSON.stringify(d), { ...o, headers: { 'content-type': 'application/json', ...o.headers } }); }
    static redirect(u, s = 302) { return new Response(null, { status: s, headers: { location: String(u) } }); }
}
class Request extends Body {
    constructor(from, o = {}) {
        super();
        const r = from instanceof Request ? from : null;
        this.url = r ? r.url : new URL(String(from), $.base()).href;
        this.method = String(o.method || (r ? r.method : 'GET')).toUpperCase();
        this.headers = new Headers(o.headers || (r ? r.headers : undefined));
        this.credentials = o.credentials || (r ? r.credentials : 'same-origin');
        this.signal = o.signal || (r ? r.signal : null);
        this.mode = o.mode || (r ? r.mode : 'cors'); this.cache = o.cache || 'default'; this.redirect = o.redirect || 'follow'; this.referrer = ''; this.bodyUsed = false;
        const [data, type] = body_of(o.body !== undefined ? o.body : r ? r.bytes : null);
        if (type && !this.headers.has('content-type') && o.body !== undefined) this.headers.set('content-type', type);
        hidden(this, 'bytes', data === null ? null : bytes_of(data));
    }
    clone() { return new Request(this); }
}
function fetch(from, o) {
    return new Promise((good, bad) => {
        const r = new Request(from, o), s = r.signal;
        if (s && s.aborted) { bad(s.reason); return; }
        let id = 0;
        const stop = () => { cancel(id); bad(s.reason); };
        id = request(r.method, r.url, r.headers, r.bytes, r.credentials, false, (status, url, head, bytes) => {
            if (s) s.removeEventListener('abort', stop);
            if (!status && r.mode !== 'no-cors') { bad(new TypeError('Failed to fetch')); return; }
            const a = new Response(null, { headers: status && r.mode !== 'no-cors' ? head_lines(head) : [] });
            a.status = r.mode === 'no-cors' ? 0 : status; a.url = url || r.url; a.redirected = a.url !== r.url; a.type = r.mode === 'no-cors' ? 'opaque' : 'basic'; a.bytes = bytes || new Uint8Array(0);
            good(a);
        });
        if (s) s.addEventListener('abort', stop);
    });
}

class XMLHttpRequestEventTarget extends EventTarget {}
class XMLHttpRequest extends XMLHttpRequestEventTarget {
    constructor() {
        super();
        this.readyState = 0; this.status = 0; this.statusText = ''; this.responseURL = ''; this.responseType = ''; this.timeout = 0; this.withCredentials = false;
        this.onreadystatechange = this.onload = this.onerror = this.onloadend = this.onabort = this.ontimeout = this.onprogress = this.onloadstart = null;
        hidden(this, 'x', { method: 'GET', url: '', headers: new Headers(), sync: false, head: [], bytes: null, id: 0, sent: false, value: undefined, late: 0 });
        this.upload = new XMLHttpRequestEventTarget();
    }
    open(method, url, async = true) {
        const x = this.x;
        cancel(x.id);
        x.method = String(method).toUpperCase(); x.url = new URL(String(url), $.base()).href; x.headers = new Headers(); x.sync = !async; x.sent = false; x.head = []; x.bytes = null; x.value = undefined;
        this.status = 0; this.statusText = ''; this.responseURL = '';
        this.turn(1);
    }
    setRequestHeader(k, v) { if (this.readyState !== 1) throw error('InvalidStateError'); this.x.headers.append(k, v); }
    turn(n) { this.readyState = n; fire(this, new Event('readystatechange')); }
    send(body) {
        const x = this.x;
        if (this.readyState !== 1 || x.sent) throw error('InvalidStateError');
        x.sent = true;
        if (!x.sync) { fire(this, new ProgressEvent('loadstart')); if (this.timeout) x.late = setTimeout(() => { cancel(x.id); this.end('timeout'); }, this.timeout); }
        x.id = request(x.method, x.url, x.headers, x.method === 'GET' || x.method === 'HEAD' ? null : body, this.withCredentials ? 'include' : 'same-origin', x.sync, (status, url, head, bytes) => {
            clearTimeout(x.late);
            if (!status) { this.end('error'); if (x.sync) throw error('NetworkError'); return; }
            this.status = status; this.statusText = status === 200 ? 'OK' : ''; this.responseURL = url; x.head = head_lines(head); x.bytes = bytes;
            if (!x.sync) { this.turn(2); this.turn(3); }
            this.turn(4);
            const o = { lengthComputable: true, loaded: bytes.length, total: bytes.length };
            fire(this, new ProgressEvent('progress', o)); fire(this, new ProgressEvent('load', o)); fire(this, new ProgressEvent('loadend', o));
        });
    }
    end(type) { const x = this.x; x.bytes = null; x.sent = false; this.status = 0; this.turn(4); fire(this, new ProgressEvent(type)); fire(this, new ProgressEvent('loadend')); }
    abort() { const x = this.x; if (x.sent && this.readyState < 4) { clearTimeout(x.late); cancel(x.id); this.end('abort'); } this.readyState = 0; }
    getResponseHeader(k) { k = String(k).toLowerCase(); const v = this.x.head.filter((h) => h[0] === k).map((h) => h[1]); return v.length ? v.join(', ') : null; }
    getAllResponseHeaders() { return this.x.head.map(([k, v]) => k + ': ' + v + '\r\n').join(''); }
    overrideMimeType(t) { this.x.type = t; }
    get responseText() { const x = this.x; if (this.responseType && this.responseType !== 'text') throw error('InvalidStateError'); if (!x.bytes) return ''; if (x.value === undefined) x.value = $.decode(x.bytes, charset_in(x.type || this.getResponseHeader('content-type'))); return x.value; }
    get responseXML() { return null; }
    get response() {
        const x = this.x, t = this.responseType;
        if (!t || t === 'text') return this.responseText;
        if (!x.bytes || this.readyState < 4) return null;
        if (x.value === undefined) {
            if (t === 'json') try { x.value = JSON.parse($.decode(x.bytes, 'utf-8')); } catch (e) { x.value = null; }
            else if (t === 'arraybuffer') x.value = x.bytes.slice().buffer;
            else if (t === 'blob') { x.value = new Blob([], { type: this.getResponseHeader('content-type') || '' }); x.value.b = x.bytes; }
            else x.value = new DOMParser().parseFromString($.decode(x.bytes, 'utf-8'), 'text/html');
        }
        return x.value;
    }
}
['UNSENT', 'OPENED', 'HEADERS_RECEIVED', 'LOADING', 'DONE'].forEach((k, i) => { XMLHttpRequest[k] = XMLHttpRequest.prototype[k] = i; });

/* ---- what is kept: localStorage ---- */

class Storage {}
function storage(kind) {
    const map = new Map($.stored(kind));
    const o = {
        getItem(k) { k = String(k); return map.has(k) ? map.get(k) : null; },
        setItem(k, v) { k = String(k); v = String(v); if (!$.store(kind, k, v)) throw error('QuotaExceededError'); map.set(k, v); },
        removeItem(k) { k = String(k); if (map.delete(k)) $.store(kind, k, null); },
        clear() { for (const k of Array.from(map.keys())) o.removeItem(k); },
        key(i) { return Array.from(map.keys())[i] || null; }
    };
    return new Proxy(Object.create(Storage.prototype), {
        get: (t, k) => typeof k !== 'string' ? t[k] : k === 'length' ? map.size : o[k] || (map.has(k) ? map.get(k) : t[k]),
        set: (t, k, v) => { o.setItem(k, v); return true; },
        has: (t, k) => k in o || map.has(k) || k in t,
        deleteProperty: (t, k) => { o.removeItem(k); return true; },
        ownKeys: () => Array.from(map.keys()),
        getOwnPropertyDescriptor: (t, k) => map.has(k) ? { value: map.get(k), writable: true, enumerable: true, configurable: true } : undefined
    });
}

/* ---- the rest of window ---- */

/* A port whose other end is in another page has a number, and so has that */
const ports = new Map();
class MessagePort extends EventTarget {
    constructor() { super(); hidden(this, 'peer', null); hidden(this, 'number', 0); hidden(this, 'other', 0); hidden(this, 'waits', []); hidden(this, 'heard', null); }
    get onmessage() { return this.heard; }
    set onmessage(f) { this.heard = f; this.start(); }
    postMessage(data, transfer) {
        const all = port_list(transfer && !Array.isArray(transfer) && transfer.transfer || transfer);
        data = copy(data);
        if (this.peer && !all.length) setTimeout(() => { if (this.peer) take(this.peer, data); else if (this.other) $.port_post(this.other, data, ''); }, 0);
        else { if (this.peer) number_ports(this); if (this.other) hand_over(all, (list) => $.port_post(this.other, data, list)); }
    }
    start() { const all = this.waits; this.waits = null; for (const e of all || []) setTimeout(() => fire(this, e), 0); }
    close() { ports.delete(this.number); if (this.peer) this.peer.peer = null; this.peer = null; this.other = 0; }
}
class MessageChannel { constructor() { this.port1 = new MessagePort(); this.port2 = new MessagePort(); this.port1.peer = this.port2; this.port2.peer = this.port1; } }
const port_list = (all) => Array.from(all || []).filter((p) => p instanceof MessagePort);

function take(port, data, given = []) {
    const e = new MessageEvent('message', { data, ports: given });
    if (port.waits) port.waits.push(e); else fire(port, e);
}

function number_ports(p) {
    const q = p.peer;
    if (!q) return;
    p.number = q.other = $.next_number();
    q.number = p.other = $.next_number();
    p.peer = q.peer = null;
    ports.set(p.number, p);
    ports.set(q.number, q);
}

/* They go to another page; what they have not told yet goes after them */
function hand_over(all, send) {
    for (const p of all) { number_ports(p); ports.delete(p.number); }
    send(all.map((p) => p.number + ',' + p.other).join(' '));
    for (const p of all) { for (const e of p.waits || []) $.port_post(p.number, e.data, ''); p.waits = []; p.other = 0; }
}

function received(list) {
    return list ? list.split(' ').map((l) => { const p = new MessagePort(); [p.number, p.other] = l.split(',').map(Number); ports.set(p.number, p); return p; }) : [];
}

/* postMessage() for the window with a number */
function post(id, data, to, transfer) {
    if (to && typeof to === 'object' && !Array.isArray(to)) { transfer = to.transfer; to = to.targetOrigin; }
    to = to === undefined ? '/' : String(to);
    if (to !== '*' && to !== '/') try { to = new URL(to).origin; } catch (e) { throw error('SyntaxError', 'not an origin: ' + to); }
    const all = port_list(transfer);
    data = copy(data);
    if (id === $.number && !all.length) {
        if (to === '*' || to === '/' || to === location.origin) setTimeout(() => fire(window, new MessageEvent('message', { data, origin: $.origin(), source: window })), 0);
        return;
    }
    hand_over(all, (list) => $.post(id, data, to, list));
}

/* ---- the windows of frames, and of the pages around this one ---- */

const denied = () => error('SecurityError', 'A page from another server is in this window');
const listener_methods = new Set(['addEventListener', 'removeEventListener', 'dispatchEvent']);

/* What a script gets for one: the same object all the time, whatever page is there.
 * One from another server only lets others send messages, or another page there. */
class Far {
    constructor(id) { this.id = id; this.post = (data, to, transfer) => post(id, data, to, transfer); }
    real() { const w = $.window(this.id); if (w === null) throw denied(); return w || {}; }
    get(t, k) {
        const id = this.id;
        switch (k) {
        case 'window': case 'self': case 'frames': case 'globalThis': return window_of(id);
        case 'parent': return window_of($.about(id, -1));
        case 'top': return window_of(1);
        case 'length': return $.about(id, -4);
        case 'closed': return !$.about(id, -2);
        case 'postMessage': return this.post;
        case 'focus': case 'blur': case 'close': return nothing;
        case 'opener': return null;
        }
        if (typeof k === 'string' && /^\d+$/.test(k)) return window_of($.about(id, +k)) || undefined;
        const w = $.window(id);
        if (w) return listener_methods.has(k) ? w[k].bind(w) : w[k];
        if (k === 'location') return { set href(v) { $.send(id, String(v), false); }, replace(v) { $.send(id, String(v), true); }, assign(v) { $.send(id, String(v), false); } };
        if (w === undefined || k === 'then' || typeof k === 'symbol') return undefined;
        throw denied();
    }
    set(t, k, v) { if (k === 'location') $.send(this.id, String(v), false); else this.real()[k] = v; return true; }
    has(t, k) { return k === 'postMessage' || k === 'location' || k in this.real(); }
    deleteProperty(t, k) { return Reflect.deleteProperty(this.real(), k); }
    ownKeys() { return Reflect.ownKeys(this.real()); }
    defineProperty(t, k, d) { return Reflect.defineProperty(this.real(), k, d); }
    getOwnPropertyDescriptor(t, k) { const d = Reflect.getOwnPropertyDescriptor(this.real(), k); if (d) d.configurable = true; return d; }
    getPrototypeOf() { const w = $.window(this.id); return w ? Object.getPrototypeOf(w) : null; }
}

const far_windows = new Map();
function window_of(id) {
    if (id === $.number) return window;
    if (!id) return null;
    if (!far_windows.has(id)) far_windows.set(id, new Proxy({}, new Far(id)));
    return far_windows.get(id);
}

const errors = { EvalError, RangeError, ReferenceError, SyntaxError, TypeError, URIError };
function copy(v, seen = new Map()) {
    if (typeof v !== 'object' || v === null) { if (typeof v === 'function' || typeof v === 'symbol') throw error('DataCloneError'); return v; }
    if (seen.has(v)) return seen.get(v);
    let to;
    if (Array.isArray(v)) { seen.set(v, to = []); for (const k of Object.keys(v)) to[k] = copy(v[k], seen); to.length = v.length; return to; }
    const sort = sort_of(v);
    if (sort === 'Date') return new Date(+v);
    if (sort === 'RegExp') return new RegExp(v.source, v.flags);
    if (sort === 'ArrayBuffer') return v.slice(0);
    if (ArrayBuffer.isView(v)) return v.slice ? v.slice() : new DataView(v.buffer.slice(0), v.byteOffset, v.byteLength);
    if (sort === 'Map') { seen.set(v, to = new Map()); for (const [k, x] of v) to.set(copy(k, seen), copy(x, seen)); return to; }
    if (sort === 'Set') { seen.set(v, to = new Set()); for (const x of v) to.add(copy(x, seen)); return to; }
    if (sort === 'Error') { to = new (errors[v.name] || Error)(v.message); to.stack = v.stack; return to; }
    if (v instanceof Blob) return v;
    if (v.nodeType) throw error('DataCloneError');
    seen.set(v, to = {});
    for (const k of Object.keys(v)) to[k] = copy(v[k], seen);
    return to;
}

const shown = (args) => args.map((a) => typeof a === 'string' ? a : text_of(a)).join(' ').replace(/%c/g, '');
const counts = {};
const console = { log: (...a) => $.log(shown(a)), assert: (ok, ...a) => { if (!ok) $.log('Assertion failed: ' + shown(a)); }, time: nothing, timeEnd: nothing, timeLog: nothing, group: nothing, groupCollapsed: nothing, groupEnd: nothing, clear: nothing,
    count: (k = 'default') => $.log(k + ': ' + (counts[k] = (counts[k] || 0) + 1)), countReset: (k = 'default') => { counts[k] = 0; }, trace: nothing, profile: nothing, profileEnd: nothing, dir: (a) => $.log(shown([a])), table: (a) => $.log(shown([a])) };
console.info = console.debug = console.log;
console.warn = (...a) => $.log('Warning: ' + shown(a));
console.error = (...a) => $.log('Error: ' + shown(a));

const crypto = {
    getRandomValues(to) { const b = new Uint8Array(to.buffer, to.byteOffset, to.byteLength); for (let i = 0; i < b.length; i++) b[i] = Math.random() * 256; return to; },
    randomUUID() { const b = crypto.getRandomValues(new Uint8Array(16)); b[6] = b[6] & 15 | 64; b[8] = b[8] & 63 | 128; const h = Array.from(b, (v) => v.toString(16).padStart(2, '0')).join(''); return h.slice(0, 8) + '-' + h.slice(8, 12) + '-' + h.slice(12, 16) + '-' + h.slice(16, 20) + '-' + h.slice(20); },
    subtle: undefined
};
const agent = $.agent();
const navigator = { userAgent: agent, appVersion: agent.replace(/^Mozilla\//, ''), appName: 'Netscape', appCodeName: 'Mozilla', product: 'Gecko', productSub: '20030107', vendor: '', vendorSub: '', platform: 'Win32', oscpu: 'Windows',
    language: 'en-US', languages: ['en-US', 'en'], onLine: true, cookieEnabled: true, doNotTrack: '1', hardwareConcurrency: 1, deviceMemory: 0.25, maxTouchPoints: 0, plugins: [], mimeTypes: [], webdriver: false,
    javaEnabled: () => false, sendBeacon(url, data) { request('POST', new URL(String(url), $.base()).href, new Headers(), data, 'include', false, nothing); return true; }, vibrate: () => false, registerProtocolHandler: nothing };
class Navigator {}
Object.setPrototypeOf(navigator, Navigator.prototype);

/* As much of Intl as pages use to write a number or a date */
if (typeof window.Intl === 'undefined') {
    const months = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'], days = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
    const two = (v) => String(v).padStart(2, '0');
    class Formatter { constructor(l, o = {}) { hidden(this, 'o', o || {}); } resolvedOptions() { return { locale: 'en-US', timeZone: 'UTC', calendar: 'gregory', numberingSystem: 'latn', ...this.o }; } formatToParts(v) { return [{ type: 'literal', value: this.format(v) }]; } static supportedLocalesOf() { return ['en-US']; } }
    class NumberFormat extends Formatter {
        constructor(l, o) { super(l, o); this.format = this.format.bind(this); }
        format(v) {
            const o = this.o, most = o.maximumFractionDigits !== undefined ? o.maximumFractionDigits : Math.max(o.minimumFractionDigits || 0, o.style === 'currency' ? 2 : o.style === 'percent' ? 0 : 3), least = Math.min(o.minimumFractionDigits !== undefined ? o.minimumFractionDigits : o.style === 'currency' ? 2 : 0, most);
            v = Number(v);
            if (!isFinite(v)) return String(v);
            if (o.style === 'percent') v *= 100;
            let end = '';
            if (o.notation === 'compact') for (const [n, s] of [[1e9, 'B'], [1e6, 'M'], [1e3, 'K']]) if (Math.abs(v) >= n) { v = Math.round(v / n * 10) / 10; end = s; break; }
            let [a, b = ''] = Math.abs(v).toFixed(most).split('.');
            while (b.length > least && b.endsWith('0')) b = b.slice(0, -1);
            if (o.useGrouping !== false) a = a.replace(/\B(?=(\d{3})+(?!\d))/g, ',');
            return (v < 0 ? '-' : '') + (o.style === 'currency' ? { USD: '$', EUR: '\u20AC', GBP: '\u00A3', RUB: '\u20BD', UAH: '\u20B4' }[o.currency] || o.currency + ' ' : '') + a + (b ? '.' + b : '') + end + (o.style === 'percent' ? '%' : '');
        }
    }
    class DateTimeFormat extends Formatter {
        constructor(l, o) { super(l, o); this.format = this.format.bind(this); }
        format(d) {
            d = d === undefined ? new Date() : new Date(d);
            const o = this.o, date = [], time = [];
            const day = o.dateStyle || o.year || o.month || o.day || o.weekday, clock = o.timeStyle || o.hour || o.minute || o.second;
            if (day || !clock) {
                const long = o.dateStyle === 'long' || o.dateStyle === 'full' || o.month === 'long', short = o.dateStyle === 'medium' || o.month === 'short';
                if (o.weekday || o.dateStyle === 'full') date.push(o.weekday === 'short' ? days[d.getDay()].slice(0, 3) + ',' : days[d.getDay()] + ',');
                const all = !day || o.dateStyle;
                if (long || short) { date.push(long ? months[d.getMonth()] : months[d.getMonth()].slice(0, 3)); if (all || o.day) date.push(d.getDate() + (all || o.year ? ',' : '')); if (all || o.year) date.push(d.getFullYear()); }
                else { const p = []; if (all || o.month) p.push(o.month === '2-digit' ? two(d.getMonth() + 1) : d.getMonth() + 1); if (all || o.day) p.push(o.day === '2-digit' ? two(d.getDate()) : d.getDate()); if (all || o.year) p.push(d.getFullYear()); if (p.length) date.push(p.join('/')); }
            }
            if (clock) { const h = d.getHours(), am = o.hour12 === undefined ? o.hourCycle !== 'h23' : o.hour12; time.push((am ? h % 12 || 12 : two(h)) + ':' + two(d.getMinutes()) + (o.second || o.timeStyle === 'medium' ? ':' + two(d.getSeconds()) : '') + (am ? h < 12 ? ' AM' : ' PM' : '')); }
            return date.concat(time.length && date.length ? [','] : [], time).join(' ').replace(' ,', ',');
        }
        formatRange(a, b) { return this.format(a) + ' - ' + this.format(b); }
    }
    class PluralRules extends Formatter { select(n) { return n === 1 ? 'one' : 'other'; } }
    class Collator extends Formatter { constructor(l, o) { super(l, o); this.compare = (a, b) => { a = String(a); b = String(b); const x = a.toLowerCase(), y = b.toLowerCase(); if (this.o.numeric) { const n = parseFloat(x) - parseFloat(y); if (n) return n < 0 ? -1 : 1; } return x < y ? -1 : x > y ? 1 : a < b ? 1 : a > b ? -1 : 0; }; } }
    class ListFormat extends Formatter { format(l) { l = Array.from(l); return l.length < 2 ? l.join('') : l.slice(0, -1).join(', ') + (this.o.type === 'disjunction' ? ' or ' : ' and ') + l[l.length - 1]; } }
    class RelativeTimeFormat extends Formatter { format(v, unit) { const n = Math.abs(v), u = String(unit).replace(/s$/, '') + (n === 1 ? '' : 's'); return v < 0 || Object.is(v, -0) ? n + ' ' + u + ' ago' : 'in ' + n + ' ' + u; } }
    class Segmenter extends Formatter { segment(t) { return Array.from(t, (segment, index) => ({ segment, index, isWordLike: /\w/.test(segment) })); } }
    class Locale { constructor(t) { this.baseName = this.language = String(t); } toString() { return this.baseName; } }
    window.Intl = { NumberFormat, DateTimeFormat, PluralRules, Collator, ListFormat, RelativeTimeFormat, Segmenter, Locale, getCanonicalLocales: (l) => [].concat(l || []) };
    define(window, 'Intl', { enumerable: false });
    own(Number.prototype, { toLocaleString(l, o) { return new NumberFormat(l, o).format(this); } });
    own(Date.prototype, {
        toLocaleDateString(l, o) { return new DateTimeFormat(l, o).format(this); },
        toLocaleTimeString(l, o) { return new DateTimeFormat(l, { hour: 'numeric', minute: '2-digit', second: '2-digit', ...o }).format(this); },
        toLocaleString(l, o) { return new DateTimeFormat(l, o || { year: 'numeric', month: 'numeric', day: 'numeric', hour: 'numeric', minute: '2-digit', second: '2-digit' }).format(this); }
    });
}

class Window extends EventTarget { constructor() { throw new TypeError('Illegal constructor'); } }
no_handlers(Window.prototype, ['beforeunload', 'hashchange', 'message', 'pagehide', 'pageshow', 'popstate', 'storage', 'unload', 'unhandledrejection', 'rejectionhandled', 'online', 'offline', 'orientationchange']);
Object.setPrototypeOf(Window.prototype, $.names(null, EventTarget.prototype));
Object.setPrototypeOf(window, Window.prototype);
define(window, Symbol.toStringTag, { value: 'Window', configurable: true });

const place = (x, y) => typeof x === 'object' && x ? [x.left, x.top] : [x, y];
const getters = {
    window: () => window, self: () => window, top: () => window_of(1), parent: () => window_of($.about($.number, -1)), frames: () => window, innerWidth: () => $.view()[0], innerHeight: () => $.view()[1], outerWidth: () => $.view()[0], outerHeight: () => $.view()[1],
    scrollX: () => $.view()[2], scrollY: () => $.view()[3], pageXOffset: () => $.view()[2], pageYOffset: () => $.view()[3], devicePixelRatio: () => 1, length: () => $.about($.number, -4), closed: () => false, name: () => $.about($.number, -3),
    frameElement: () => $.holder(), opener: () => null, screenX: () => 0, screenY: () => 0, screenLeft: () => 0, screenTop: () => 0, origin: () => $.origin(), isSecureContext: () => location.protocol === 'https:', crossOriginIsolated: () => false
};
for (const k of Object.keys(getters)) define(window, k, { get: getters[k], set(v) { define(window, k, { value: v, writable: true, configurable: true, enumerable: true }); }, configurable: true, enumerable: true });
define(window, 'document', { value: document, enumerable: true });
define(window, 'location', { get: () => location, set(v) { location.href = v; }, enumerable: true });
let local, session;
define(window, 'localStorage', { get: () => local || (local = storage(0)), configurable: true, enumerable: true });
define(window, 'sessionStorage', { get: () => session || (session = storage(1)), configurable: true, enumerable: true });

function Image(w, h) { const i = $.element('img'); if (w !== undefined) i.width = w; if (h !== undefined) i.height = h; return i; }
Image.prototype = interfaces.HTMLImageElement.prototype;
function Option(t = '', v, d, s) { const o = $.element('option'); if (t !== '') o.textContent = t; if (v !== undefined) o.value = v; if (d) o.defaultSelected = true; if (s) o.selected = true; return o; }
Option.prototype = interfaces.HTMLOptionElement.prototype;
function Audio(src) { const a = $.element('audio'); if (src !== undefined) a.src = src; return a; }
Audio.prototype = interfaces.HTMLAudioElement.prototype;

own(window, { ...kinds, ...interfaces, Window, Image, Option, Audio, DOMParser, XMLSerializer, NodeFilter, TreeWalker, NodeIterator: TreeWalker, Range, Location, History, Navigator, Storage, CSSStyleDeclaration, CSSStyleSheet, StyleSheet: CSSStyleSheet, CSSRule, CSS,
    MediaQueryList, URL, webkitURL: URL, URLSearchParams, MutationObserver, WebKitMutationObserver: MutationObserver, MutationRecord, IntersectionObserver, ResizeObserver, CustomElementRegistry, customElements, TextEncoder, TextDecoder, ReadableStream, ReadableStreamDefaultReader, ReadableStreamDefaultController, WritableStream, WritableStreamDefaultWriter, WritableStreamDefaultController, TransformStream, TransformStreamDefaultController, TextDecoderStream, TextEncoderStream, CountQueuingStrategy, ByteLengthQueuingStrategy, Blob, File, FileReader, FormData,
    Headers, Request, Response, AbortController, AbortSignal, XMLHttpRequest, XMLHttpRequestEventTarget, MessageChannel, MessagePort, history: new History(), navigator, clientInformation: navigator, performance, console, crypto,
    screen: { get width() { return $.view()[4]; }, get height() { return $.view()[5]; }, get availWidth() { return $.view()[4]; }, get availHeight() { return $.view()[5]; }, colorDepth: 8, pixelDepth: 8, orientation: { type: 'landscape-primary', angle: 0, addEventListener: nothing } },
    fetch, setTimeout, setInterval, clearTimeout, clearInterval: clearTimeout, requestAnimationFrame, cancelAnimationFrame, webkitRequestAnimationFrame: requestAnimationFrame, requestIdleCallback, cancelIdleCallback: clearTimeout, setImmediate: undefined,
    queueMicrotask(f) { Promise.resolve().then(() => run(f, window)); }, structuredClone: (v) => copy(v), reportError: (e) => report(e),
    alert(t = '') { $.dialog(0, String(t), ''); }, confirm(t = '') { return $.dialog(1, String(t), ''); }, prompt(t = '', d = '') { return $.dialog(2, String(t), String(d)); },
    getComputedStyle(e) { settle(); return $.style(e, true); }, matchMedia(t) { const m = new MediaQueryList(String(t)); media_lists.push(m); return m; }, getSelection: () => selection,
    scrollTo(x, y) { [x, y] = place(x, y); const v = $.view(); $.scroll(x === undefined ? v[2] : +x || 0, y === undefined ? v[3] : +y || 0); }, scroll(x, y) { window.scrollTo(x, y); }, scrollBy(x, y) { [x, y] = place(x, y); const v = $.view(); $.scroll(v[2] + (+x || 0), v[3] + (+y || 0)); },
    open(url, name = '') {
        name = String(name);
        const id = name === '_self' ? $.number : name === '_parent' ? $.about($.number, -1) : name === '_top' ? 1 : $.called(name);
        if (url && (id || $.number !== 1)) $.send(id || 1, String(url), false); else if (url) go(url);
        return id ? window_of(id) : null;
    },
    close: nothing, focus: nothing, blur: nothing, print: nothing, stop: nothing, moveTo: nothing, moveBy: nothing, resizeTo: nothing, resizeBy: nothing, find: () => false,
    postMessage(data, to, transfer) { post($.number, data, to, transfer); } });
delete window.setImmediate;
const queueMicrotask = window.queueMicrotask;
for (const C of [Node, Element, HTMLElement, Document, Window, HTMLCollection, NodeList, Storage, Location, History, Navigator, CSSStyleDeclaration, ...Object.values(kinds), ...Object.values(interfaces)])
    if (!Object.prototype.hasOwnProperty.call(C.prototype, Symbol.toStringTag)) define(C.prototype, Symbol.toStringTag, { value: C.name, configurable: true });

/* ---- what script.c calls ---- */

const refused = new Map();
let over = null;
return {
    script(e) { current = e; written = null; },
    report,
    state(s) {
        if (s === 'loaded') { performance.timing.domInteractive = Date.now(); fire(document, new Event('DOMContentLoaded', { bubbles: true })); performance.timing.domContentLoadedEventEnd = Date.now(); return; }
        state = s;
        fire(document, new Event('readystatechange'));
        if (s === 'complete') {
            /* <link rel=preload onload="this.rel='stylesheet'">, and those for other media */
            for (const l of Array.from(document.querySelectorAll('link[onload]'))) if (!$.sheet_there(l)) fire(l, new Event('load'));
            fire(window, new Event('load'));
            performance.timing.loadEventEnd = Date.now();
            fire(window, new kinds.PageTransitionEvent('pageshow'));
        }
    },
    event(e, type, bubbles) { return fire(e || window, new Event(type, { bubbles, cancelable: true })); },
    click(e, x, y, px, py, ctrl, shift, alt, detail) {
        press(e, { clientX: x, clientY: y, screenX: x, screenY: y, ctrlKey: ctrl, shiftKey: shift, altKey: alt, detail });
        if (detail > 1) fire(e, new MouseEvent('dblclick', { bubbles: true, cancelable: true, clientX: x, clientY: y, detail }));
    },
    mouse(e, type, x, y, px, py, button) {
        const o = { bubbles: true, cancelable: true, clientX: x, clientY: y, screenX: x, screenY: y, button, buttons: type === 'mousedown' ? 1 : 0, view: window };
        if (type === 'mousemove') {
            if (over !== e) {
                const old = over && over.isConnected ? over : null;
                over = e;
                if (old) { fire(old, new PointerEvent('pointerout', { ...o, relatedTarget: e })); fire(old, new MouseEvent('mouseout', { ...o, relatedTarget: e })); }
                for (let n = old; n && n.nodeType === 1 && !(e && n.contains(e)); n = n.parentNode) fire(n, new MouseEvent('mouseleave', { ...o, bubbles: false, relatedTarget: e }));
                if (e) {
                    fire(e, new PointerEvent('pointerover', { ...o, relatedTarget: old })); fire(e, new MouseEvent('mouseover', { ...o, relatedTarget: old }));
                    const all = [];
                    for (let n = e; n && n.nodeType === 1 && !(old && n.contains(old)); n = n.parentNode) all.unshift(n);
                    for (const n of all) fire(n, new MouseEvent('mouseenter', { ...o, bubbles: false, relatedTarget: old }));
                }
            }
            if (!e) return true;
        }
        const good = fire(e, new PointerEvent(type.replace('mouse', 'pointer'), o));
        return fire(e, new MouseEvent(type, o)) && good;
    },
    key(e, type, code, ch, ctrl, shift, alt, repeat) {
        const key = key_names[code] || (ch ? String.fromCodePoint(ch) : code >= 112 && code < 124 ? 'F' + (code - 111) : 'Unidentified');
        const name = code >= 65 && code <= 90 ? 'Key' + String.fromCharCode(code) : code >= 48 && code <= 57 ? 'Digit' + (code - 48) : key_codes[code] || key_names[code] || key;
        const o = { bubbles: true, cancelable: true, key, code: name, keyCode: code, which: code, ctrlKey: ctrl, shiftKey: shift, altKey: alt, repeat, view: window };
        e = e || document.activeElement || document.body;
        let good = fire(e, new KeyboardEvent(type, o));
        if (good && type === 'keydown' && !ctrl && !alt && (ch || code === 13)) good = fire(e, new KeyboardEvent('keypress', { ...o, keyCode: ch || code, charCode: ch || code, which: ch || code }));
        return good;
    },
    focus(e) { fire(e, new FocusEvent('focus')); fire(e, new FocusEvent('focusin', { bubbles: true })); },
    blur(e) { fire(e, new FocusEvent('blur')); fire(e, new FocusEvent('focusout', { bubbles: true })); },
    input(e) { fire(e, new InputEvent('input', { bubbles: true, inputType: 'insertText' })); },
    change(e, both) { if (both) changed(e); else fire(e, new Event('change', { bubbles: true })); },
    submit(form, by) { submit(form, by, true); },
    leave() {
        fire(window, new Event('beforeunload', { cancelable: true }));
        left = true;
        fire(window, new Event('pagehide'));
        fire(document, new Event('visibilitychange', { bubbles: true }));
        fire(window, new Event('unload'));
    },
    tick, next_timer, answer, mutated, react,
    moved(resized) {
        if (resized) { fire(window, new UIEvent('resize')); for (const m of media_lists) { const is = m.matches; if (is !== m.was) { m.was = is; const e = new Event('change'); e.matches = is; e.media = m.media; fire(m, e); } } }
        else { fire(document, new Event('scroll', { bubbles: true })); }
        if (seers.size || sizers.size) $.wake(50);
    },
    popstate(s) { history_state = from_state(s); fire(window, new PopStateEvent('popstate', { state: history_state })); },
    hashchange(oldURL, newURL) { fire(window, new HashChangeEvent('hashchange', { oldURL, newURL })); },
    window_of, has_port: (number) => ports.has(number),
    message(data, port, origin, from, list) {
        const all = received(list);
        if (port) { const p = ports.get(port); if (p) take(p, data, all); }
        else fire(window, new MessageEvent('message', { data, origin, source: window_of(from), ports: all }));
    },
    image(e) { setTimeout(() => { if (!e.isConnected) fire(e, new Event('load')); }, 0); },      /* new Image(): nobody sees it */
    rejected(promise, reason, handled) { if (handled) refused.delete(promise); else refused.set(promise, reason); },
    unhandled() {
        const all = Array.from(refused);
        refused.clear();
        for (const [promise, reason] of all) if (fire(window, new PromiseRejectionEvent('unhandledrejection', { promise, reason, cancelable: true }))) $.log('Uncaught (in promise) ' + text_of(reason));
    },
    imports(text) { try { const m = JSON.parse(text); return m && m.imports || {}; } catch (e) { return {}; } }
};
})
