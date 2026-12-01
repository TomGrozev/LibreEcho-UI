/* The Lidar Device page offers only the two EFR32 personalities this build
 * implements: Thread and Off.  Zigbee firmware switching does not exist, so no
 * option, note or success message may claim it happened, and a zigbee value
 * left by an older build is shown as unsupported rather than selected. */
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ROOT = path.resolve(__dirname, '..');
const SCRIPT = path.join(ROOT, 'src/adapter/targets/lidar/web/js/radio.js');
const failures = [];
function check(ok, message) {
    if (ok) { console.log('  ok: ' + message); return true; }
    failures.push(message);
    console.error('  FAIL: ' + message);
    return false;
}
function checkEqual(actual, expected, message) {
    return check(actual === expected, `${message} (expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)})`);
}

async function render(savedRadio) {
    const mutations = [];
    const elements = new Map();
    const element = id => {
        if (!elements.has(id)) elements.set(id, { id, value: '', onclick: null });
        return elements.get(id);
    };
    const $ = selector => (selector.startsWith('#') ? element(selector.slice(1)) : null);
    const grid = {
        html: '',
        querySelector(selector) {
            return selector === '#radio-setting' && this.html.includes('id="radio-setting"')
                ? $('radio-setting') : null;
        },
        querySelectorAll() { return []; },
        insertAdjacentHTML(_position, html) { this.html += html; }
    };
    const content = {
        innerHTML: '',
        querySelector(selector) { return selector === '.settings-grid' ? grid : null; }
    };
    const sandbox = {
        console,
        state: { page: 'Device', renderGeneration: 1 },
        content,
        panel: (title, body) => `<section class="panel"><h3>${title}</h3>${body}</section>`,
        saveButton: id => `<button id="${id}">Save</button>`,
        bindDirty() {},
        mutate(url, body, message) {
            mutations.push({ url, body, message });
            return Promise.resolve({ ok: true });
        },
        api: async request => {
            if (request !== '/radio') throw new Error('unexpected request ' + request);
            return { radio: savedRadio };
        },
        $,
        devicePage: async () => { content.innerHTML = '<div class="settings-grid"></div>'; }
    };
    sandbox.window = sandbox;
    vm.createContext(sandbox);
    vm.runInContext(fs.readFileSync(SCRIPT, 'utf8'), sandbox, { filename: SCRIPT });
    await sandbox.window.devicePage();
    return { grid, elements, mutations };
}

async function caseThreadAndOff() {
    const { grid, elements, mutations } = await render('thread');
    const html = grid.html;
    check(html.includes('id="radio-setting"'), 'the Device page renders the radio panel');
    check(/<option value="thread" selected>/.test(html), 'the saved Thread value is selected');
    check(/<option value="none">/.test(html), 'Off is offered');
    check(!html.includes('value="zigbee"'), 'Zigbee is not offered');
    check(html.includes('Zigbee switching is not implemented'), 'the note says Zigbee switching does not exist');
    check(!html.toLowerCase().includes('stock echo plus runs zigbee'), 'the note no longer implies the radio runs Zigbee');

    elements.get('radio-setting').value = 'thread';
    await elements.get('save-radio').onclick();
    checkEqual(mutations.length, 1, 'saving sends one request');
    checkEqual(mutations[0] && mutations[0].url, '/radio', 'saving targets /radio');
    checkEqual(JSON.stringify(mutations[0] && mutations[0].body), JSON.stringify({ radio: 'thread' }), 'saving sends the Thread choice');
    checkEqual(mutations[0] && mutations[0].message, 'Radio set to thread', 'the success text names Thread');

    elements.get('radio-setting').value = 'none';
    await elements.get('save-radio').onclick();
    checkEqual(JSON.stringify(mutations[1] && mutations[1].body), JSON.stringify({ radio: 'none' }), 'saving sends the Off choice');
    checkEqual(mutations[1] && mutations[1].message, 'Radio set to none', 'the success text names Off');
}

async function caseStoredZigbeeFailsClosed() {
    const { grid, elements, mutations } = await render('zigbee');
    const html = grid.html;
    check(!html.includes('value="zigbee"'), 'a stored zigbee value is never offered as an option');
    check(/<option value="none" selected>/.test(html), 'a stored zigbee value is shown as Off, not as active');
    check(html.includes('not supported by this build'), 'the panel surfaces the stored value as unsupported');
    check(!html.includes('Radio set to zigbee'), 'no rendered text claims Zigbee was set');

    elements.get('radio-setting').value = 'none';
    await elements.get('save-radio').onclick();
    checkEqual(JSON.stringify(mutations[0] && mutations[0].body), JSON.stringify({ radio: 'none' }), 'the only save from the unsupported state is Off');
    check(!mutations.some(m => JSON.stringify(m.body) === JSON.stringify({ radio: 'zigbee' })), 'no request can send zigbee');
}

(async () => {
    await caseThreadAndOff();
    await caseStoredZigbeeFailsClosed();
    if (failures.length) {
        console.error(`radio personality UI: ${failures.length} failure(s)`);
        process.exit(1);
    }
    console.log('radio personality UI: Thread and Off only, Zigbee fails closed: ok');
})();
