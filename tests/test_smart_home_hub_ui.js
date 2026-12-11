/*
 * Target pages and the Lidar Smart Home Hub page.
 *
 * Shared builds load an empty web/js/target.js and their menu is unchanged.
 * The Lidar image overlays target.js; its Smart Home Hub page joins the menu
 * after Bluetooth, keeps radio modes locked until the stock firmware backup
 * exists, needs Thread firmware before Thread can be chosen, and shows
 * device-reported text only as escaped text.  app.js runs against a stubbed
 * DOM, as in the other UI contract tests.
 */
'use strict';
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

function classes() { return { add() {}, remove() {}, toggle() {}, contains() { return false; } }; }
function element(id) {
    return { id, innerHTML: '', textContent: '', value: '', disabled: false, hidden: false,
        classList: classes(), style: {}, dataset: {}, onclick: null, onchange: null,
        title: '', addEventListener() {}, appendChild() {}, setAttribute() {},
        insertAdjacentHTML(_, html) { this.inserted = (this.inserted || '') + html; },
        querySelectorAll() { return []; }, querySelector() { return null; }, focus() {} };
}
const elements = new Map();
const sprite = element('sprite');
globalThis.document = {
    title: '',
    head: element('head'),
    querySelector(s) {
        if (s === '.sprite') return sprite;
        if (s.startsWith('#')) {
            const id = s.slice(1);
            if (!elements.has(id)) elements.set(id, element(id));
            return elements.get(id);
        }
        return null;
    },
    getElementById(id) { return id === 'hub' && sprite.inserted ? {} : null; },
    querySelectorAll() { return []; },
    createElement: tag => element(tag),
    addEventListener() {}, body: element('body'), activeElement: null
};
globalThis.window = { addEventListener() {} };
globalThis.location = { pathname: '/', hostname: 'echo-plus', hash: '', host: 'fake-device', replace() {} };
globalThis.history = { pushState() {}, replaceState() {} };
function storage() {
    const m = new Map();
    return { getItem: k => m.get(k) || null, setItem: (k, v) => m.set(k, String(v)),
        removeItem: k => m.delete(k), clear: () => m.clear() };
}
globalThis.localStorage = storage();
globalThis.sessionStorage = storage();
globalThis.confirm = () => false;
globalThis.prompt = () => '';
globalThis.fetch = () => Promise.reject(new Error('startup fetch intentionally unavailable'));
globalThis.URL = { createObjectURL: () => 'blob:unused', revokeObjectURL() {} };

const html = fs.readFileSync('web/index.html', 'utf8');
assert(html.indexOf('/js/target.js') > 0 && html.indexOf('/js/target.js') < html.indexOf('/js/app.js'),
    'target.js loads before app.js so its pages exist when the menu is built');

const target = process.argv[2] || 'shared';
vm.runInThisContext(fs.readFileSync(target === 'lidar'
    ? 'src/adapter/targets/lidar/web/js/target.js' : 'web/js/target.js', 'utf8'), { filename: 'target.js' });
vm.runInThisContext(fs.readFileSync('web/js/app.js', 'utf8'), { filename: 'app.js' });
const names = vm.runInThisContext('navItems()').map(([name]) => name);

if (target === 'shared') {
    assert(!names.includes('Smart Home Hub'), 'shared builds have no Smart Home Hub page');
    assert.strictEqual(vm.runInThisContext('targetPages').length, 0);
    console.log('target pages: shared build menu unchanged: ok');
    process.exit(0);
}

assert.strictEqual(names[names.indexOf('Bluetooth') + 1], 'Smart Home Hub', 'page follows Bluetooth');
assert.strictEqual(vm.runInThisContext("pageSlug('Smart Home Hub')"), 'smart-home-hub');
assert(sprite.inserted.includes('<symbol id="hub"'), 'the page brings its own menu icon');

const state = vm.runInThisContext('state');
const content = vm.runInThisContext('content');
const page = vm.runInThisContext("targetPage('Smart Home Hub')");
assert(page && typeof page.render === 'function');

function hub(overrides) {
    return Object.assign({
        radio: 'off', zigbee_port: 6638, status: null, chunk_bytes: 8192, max_firmware_bytes: 1048576,
        firmware: { stock: { present: false }, zigbee: { present: false }, thread: { present: false } }
    }, overrides);
}
async function show(data) {
    vm.runInThisContext('api = async () => globalThis.__hub');
    globalThis.__hub = data;
    state.page = 'Smart Home Hub';
    state.renderGeneration = 7;
    await page.render();
    return content.innerHTML;
}
const radio = (out, mode) => out.match(new RegExp(`<input type="radio" name="hub-mode" value="${mode}"[^>]*>`))[0];

(async () => {
    /* No backup yet: only Off can be chosen and the reason is shown. */
    let out = await show(hub());
    assert(/disabled/.test(radio(out, 'zigbee')) && /disabled/.test(radio(out, 'thread')));
    assert(!/disabled/.test(radio(out, 'off')) && /checked/.test(radio(out, 'off')));
    assert(out.includes('Waiting for the stock firmware backup.'));
    assert(out.includes('The hub service has not reported yet'));
    assert(!out.includes('id="hub-download-stock"'));

    /* Backup present: Zigbee opens, Thread still waits for firmware. */
    const sha = 'a'.repeat(64);
    out = await show(hub({ firmware: { stock: { present: true, size: 186480, sha256: sha },
        zigbee: { present: false }, thread: { present: false } } }));
    assert(!/disabled/.test(radio(out, 'zigbee')) && /disabled/.test(radio(out, 'thread')));
    assert(out.includes('Upload Thread firmware first.'));
    assert(out.includes('id="hub-download-stock"') && out.includes('182.1 KiB'));

    /* Running Zigbee: status, bridge address, pending-restart note, and the
       device's message reaches the page as text only. */
    out = await show(hub({ radio: 'thread', status: { mode: 'zigbee', state: 'running', firmware: 'zigbee-ncp',
        message: '<img src=x onerror=alert(1)>', bridge_port: 6638 },
        firmware: { stock: { present: true, size: 10, sha256: sha }, zigbee: { present: false },
            thread: { present: true, size: 20, sha256: sha } } }));
    assert(!/disabled/.test(radio(out, 'thread')) && /checked/.test(radio(out, 'thread')));
    assert(out.includes('socket://echo-plus:6638'));
    assert(out.includes('Restart to apply'));
    assert(!out.includes('<img') && out.includes('&lt;img'));
    assert(out.includes('id="hub-remove-thread"'));
    // The server's CSP is style-src 'self': injected <style> or style="" is
    // silently dropped on the device, so the page's rules must live in app.css.
    const csp = fs.readFileSync('src/http_server.c', 'utf8');
    assert(/style-src 'self'/.test(csp) && !/style-src[^;"]*unsafe-inline/.test(csp));
    const page = fs.readFileSync('src/adapter/targets/lidar/web/js/target.js', 'utf8');
    assert(!/<style|style=|\.style\./.test(page), 'target.js must not use inline styles');
    const css = fs.readFileSync('web/css/app.css', 'utf8');
    for (const cls of ['.hub-firmware{', '.hub-mode small', '.hub-note{']) assert(css.includes(cls), cls);
    console.log('target pages: Lidar Smart Home Hub menu, locks and status: ok');
})().catch(e => { console.error(e); process.exit(1); });
