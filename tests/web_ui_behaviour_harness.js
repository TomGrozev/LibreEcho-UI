/*
 * Behavioural cover for browser code that is worth running rather than grepping:
 * the Simulation page's radio barge-in pair, the System page's update-size row,
 * the Voice log page (filters, detail fetch, refresh without auto-open and
 * Clear) and the Keep audio switch on the Privacy page.
 *
 * web/js/app.js is a browser script with no exports, so it is loaded whole
 * into this process with a minimal DOM shim: top-level function declarations
 * land on globalThis, which is enough to drive simRadioStart and simRadioStop
 * against a fake device. That is deliberately the real page code rather than a
 * copy -- a copy would keep passing after the page stopped matching it.
 *
 * What this proves: the pair's control flow, its verdicts and its cleanup.
 * What it cannot prove: anything about the device. The fake answers instantly
 * and always agrees with itself; a real radiod does neither.
 */
'use strict';
const fs = require('fs');
const vm = require('vm');

/* ---- DOM shim -------------------------------------------------------- */
function stub() {
    const target = function () { return stub(); };
    return new Proxy(target, {
        get(_, k) {
            if (k === 'then') return undefined;              /* not thenable */
            if (k === Symbol.iterator) return function* () {};
            if (k === Symbol.toPrimitive) return () => '';
            return stub();
        },
        set() { return true; },
        apply() { return stub(); },
        has() { return true; }
    });
}
function storage() {
    const m = new Map();
    return {
        getItem: k => (m.has(k) ? m.get(k) : null),
        setItem: (k, v) => m.set(k, String(v)),
        removeItem: k => m.delete(k),
        clear: () => m.clear()
    };
}
globalThis.localStorage = storage();
globalThis.sessionStorage = storage();
globalThis.document = {
    querySelector: () => stub(),
    querySelectorAll: () => [],
    createElement: () => stub(),
    addEventListener: () => {},
    body: stub(),
    title: ''
};
globalThis.window = { addEventListener: () => {} };
globalThis.location = { pathname: '/', hash: '', host: 'fake-device', replace() {} };
globalThis.history = { pushState() {}, replaceState() {} };
globalThis.confirm = () => false;
globalThis.prompt = () => '';
globalThis.URL.createObjectURL = () => 'blob:fake';
globalThis.URL.revokeObjectURL = () => {};
/* The page fires api('/config') at load; let it fail, it is caught there. */
globalThis.fetch = () => Promise.reject(new Error('no device in this harness'));

vm.runInThisContext(fs.readFileSync('web/js/app.js', 'utf8'), { filename: 'app.js' });
const state = vm.runInThisContext('state');
const SIM_PHRASES = vm.runInThisContext('SIM_PHRASES');

/* ---- virtual clock ---------------------------------------------------- */
/* Every sleep in the page is `new Promise(r=>setTimeout(r,ms))`. Advancing a
   counter instead of waiting keeps the suite fast; it also means the durations
   asserted below are ordering facts, not measurements. */
let clock = 0;
globalThis.setTimeout = (fn, d) => { clock += Number(d) || 0; queueMicrotask(fn); return 0; };
globalThis.performance = { now: () => clock };

/* ---- fake device ------------------------------------------------------ */
function device(opt) {
    const d = {
        supported: opt.supported !== false,
        stations: opt.stations !== undefined ? opt.stations
            : [{ word: 'groove', name: 'Groove Salad', url: 'http://example/g', enabled: true }],
        playing: !!opt.playing,
        amplifier_on: !!opt.playing,
        voiceStops: !!opt.voiceStops,        /* does the spoken stop reach radiod? */
        simulateFails: !!opt.simulateFails,
        wake: 0,
        spoken: false,
        pending: -1,
        calls: []
    };
    d.api = async (path, o) => {
        const method = (o && o.method) || 'GET';
        d.calls.push(method + ' ' + path + (o && o.body ? ' ' + o.body : ''));
        /* The turn's log lines only exist once the phrase has been sent, so
           simRun's before/after mark actually selects something. */
        if (path === '/logs')
            return { entries: d.spoken ? [
                { boot_seconds: 10, level: 'info', message: 'Simulated audio queued' },
                { boot_seconds: 12, level: 'info', message: 'audio_ms=1800 processing_ms=2900 total_ms=4700 text_chars=31' },
                { boot_seconds: 13, level: 'info', message: 'ttsd streaming first PCM chunk' }] : [] };
        if (path === '/wake-word') return { detected_count: d.wake };
        if (path === '/audio/simulate') {
            if (d.simulateFails) throw new Error('The device is already playing a phrase');
            d.wake += 1; d.spoken = true;
            if (d.voiceStops && d.playing) d.pending = 2;   /* stops a couple of polls later */
            return {};
        }
        if (path === '/audio') return { amplifier_on: d.amplifier_on };
        if (path === '/integrations/radio') {
            if (d.pending > 0) d.pending -= 1;
            else if (d.pending === 0) { d.pending = -1; d.playing = false; d.amplifier_on = false; }
            return { max_stations: 32, playback_supported: d.supported,
                     playing: d.playing, playing_url: d.playing ? 'http://example/g' : '',
                     stations: d.stations };
        }
        if (path === '/integrations/radio/play') {
            if (!d.supported) throw new Error('Stream playback is not available on this image');
            d.playing = true; d.amplifier_on = true; return {};
        }
        if (path === '/integrations/radio/stop') { d.playing = false; d.amplifier_on = false; return {}; }
        throw new Error('unexpected path ' + path);
    };
    return d;
}
function install(d) {
    globalThis.api = d.api;
    globalThis.localStorage.clear();
    state.simRadio = undefined;
    return d;
}

/* ---- assertions ------------------------------------------------------- */
let failures = 0;
function check(name, cond, detail) {
    if (cond) { console.log('  ok   ' + name); return; }
    failures += 1;
    console.log('  FAIL ' + name + (detail === undefined ? '' : ' — ' + JSON.stringify(detail)));
}
const history = () => JSON.parse(globalThis.localStorage.getItem('libreecho-simulation-history') || '[]');
const posted = (d, path) => d.calls.some(c => c.startsWith('POST ' + path));

/* ---- voice log page --------------------------------------------------- */
/* app.js keeps its page container in a const captured when the script loads,
   so the page is loaded a second time in its own vm context with a recording
   DOM. That leaves the first context's globals untouched and lets the checks
   read the HTML the page actually writes. */
function makeCtxEl(id) {
    return {
        id, innerHTML: '', textContent: '', value: '', checked: false,
        hidden: false, disabled: false, isConnected: true, dataset: {},
        onclick: null, onchange: null, oninput: null,
        classList: { add() {}, remove() {}, toggle() {}, contains() { return false; } },
        setAttribute(name, value) { this[name] = String(value); },
        getAttribute(name) { return this[name] === undefined ? null : this[name]; },
        querySelector: () => null, querySelectorAll: () => [],
        addEventListener() {}, appendChild() {}, remove() {}, focus() {},
        click() { this.clicks = (this.clicks || 0) + 1; }
    };
}
function parseQuery(query) {
    const out = {};
    for (const part of query.split('&')) {
        if (!part) continue;
        const eq = part.indexOf('=');
        out[decodeURIComponent(part.slice(0, eq))] = decodeURIComponent(part.slice(eq + 1));
    }
    return out;
}
function voiceLogStamp(id) {
    return new Date(Date.UTC(2026, 8, 30, 21, 0, id)).toISOString().replace(/\.000Z$/, '+00:00');
}
/* Page records are summaries: no steps, wake or home_assistant. */
const VOICE_LOG_LONG_PREVIEW = 'turn on the lamp in the living room and then set it to a warm white at about forty percent please, thanks a lot';
const VOICE_LOG_CSV = 'date,wakes,turns,barge_ins,false_wakes_idle,false_wakes_playback,retries,re_wakes,' +
    'wake_to_transcript_p50_local,wake_to_transcript_p90_local,wake_to_reply_audio_p50_local,wake_to_reply_audio_p90_local,' +
    'wake_to_transcript_p50_home_assistant,wake_to_transcript_p90_home_assistant,wake_to_reply_audio_p50_home_assistant,wake_to_reply_audio_p90_home_assistant\n' +
    '2026-09-30,12,11,3,2,1,4,5,640,1240,2050,4200,,,2480,3900';
/* The strip's session block: seven tallies and the two latencies per path. The
   Home Assistant wake-to-transcript pair is unreported, which must read as Not
   reported rather than as a measured 0 ms. */
function voiceLogCountsFixture(extra) {
    return {
        session: Object.assign({
            wakes: 12, turns: 11, barge_ins: 3, false_wakes_idle: 2, false_wakes_playback: 1,
            retries: 4, re_wakes: 5,
            latency: {
                local: {
                    wake_to_transcript: { p50: 640, p90: 1240 },
                    wake_to_reply_audio: { p50: 2050, p90: 4200 }
                },
                home_assistant: {
                    wake_to_transcript: { p50: null, p90: null },
                    wake_to_reply_audio: { p50: 2480, p90: 3900 }
                }
            }
        }, extra)
    };
}
function voiceLogTurns() {
    const summary = (id, path, status, preview, kind = 'wake') => ({
        id, conversation_id: id, turn_index: 0, kind, path, request_id: 'req-' + id,
        timestamp: voiceLogStamp(id), status, transcript_preview: preview, response_preview: '',
        transcript_truncated: false, response_truncated: false,
        transcript_length: preview.length, response_length: 0, error: null, history_generation: 1,
        false_wake: false
    });
    return [
        summary(12, 'local', 'completed', VOICE_LOG_LONG_PREVIEW),
        summary(11, 'home_assistant', 'completed', 'pause the music'),
        summary(10, 'local', 'rejected', ''),
        summary(9, 'local', 'self_wake', ''),
        summary(8, 'home_assistant', 'stt_failed', '')
    ];
}
function voiceLogDetail(id, path, status, extra) {
    return Object.assign({
        id, conversation_id: id, turn_index: 0, kind: 'wake', path, request_id: 'req-' + id,
        timestamp: voiceLogStamp(id), status, transcript: '', response: '',
        transcript_truncated: false, response_truncated: false, transcript_length: 0, response_length: 0,
        error: null, audio: false, history_generation: 1, home_assistant: null
    }, extra);
}
function voiceLogDetails() {
    return {
        12: voiceLogDetail(12, 'local', 'completed', {
            audio: true,
            steps: {
                wake_ms: 0, capture_start_ms: 0, speech_start_ms: null, end_of_speech_ms: 640,
                transcript_ms: 1240, assistant_start_ms: 1260, assistant_end_ms: 1810,
                first_reply_audio_ms: 2050, end_of_playback_ms: 4200
            },
            wake: { word: 'alexa', score: 0.973, cutoff: 0.85, playback_active: false, pre_roll_ms: 0 },
            transcript: '<b>hello</b> turn on the lamp', response: 'hi & bye',
            transcript_length: 29, response_length: 8
        }),
        11: voiceLogDetail(11, 'home_assistant', 'completed', {
            steps: {
                wake_ms: 0, capture_start_ms: 180, speech_start_ms: 420, end_of_speech_ms: 1530,
                transcript_ms: 1890, assistant_start_ms: 1900, assistant_end_ms: 2310,
                first_reply_audio_ms: 2480, end_of_playback_ms: 3900
            },
            wake: { word: 'okay_nabu', score: null, cutoff: null, playback_active: true, pre_roll_ms: 200 },
            home_assistant: { conversation_id: '01JABCXYZ', continue_conversation: true, streamed_reply: true, error_code: null },
            transcript: 'pause the music', response: 'paused', transcript_length: 15, response_length: 6
        }),
        8: voiceLogDetail(8, 'home_assistant', 'stt_failed', {
            steps: {
                wake_ms: 0, capture_start_ms: 150, speech_start_ms: null, end_of_speech_ms: 2900,
                transcript_ms: null, assistant_start_ms: null, assistant_end_ms: null,
                first_reply_audio_ms: null, end_of_playback_ms: null
            },
            wake: { word: 'button', score: 1, cutoff: null, playback_active: false, pre_roll_ms: 200 },
            home_assistant: { conversation_id: null, continue_conversation: false, streamed_reply: false, error_code: 'stt-no-text-recognized' },
            error: 'speech recognition failed'
        })
    };
}
function voiceLogSettingsFixture(device) {
    return {
        keep_audio: device.keep, audio_count: device.audioCount, audio_bytes: 65536,
        max_count: 10, max_bytes: 8388608, max_samples: 480000, sample_rate: 16000
    };
}
function voiceLogHarness() {
    const elements = new Map();
    const documentEl = makeCtxEl('document');
    const contentEl = makeCtxEl('content');
    const bodyEl = makeCtxEl('body');
    const toastEl = makeCtxEl('toast');
    const listEl = makeCtxEl('voice-log-list');
    const settingsEl = makeCtxEl('privacy-voice-log-panel');
    elements.set('content', contentEl);
    elements.set('toast', toastEl);
    elements.set('voice-log-list', listEl);
    listEl.dataset.ready = '';
    listEl.rows = [];
    let listHtml = '';

    /* A fake <details> per data-open-key in the row's detail HTML, kept across
       reads so a test can open one and fire its toggle listener. */
    function fakeDetails(detail) {
        const found = [];
        const re = /<details[^>]*data-open-key="([^"]+)"([^>]*)>/g;
        let m;
        while ((m = re.exec(detail.innerHTML))) {
            const key = m[1];
            if (!detail.sections.has(key) || detail.sections.get(key).html !== detail.innerHTML) {
                const listeners = [];
                detail.sections.set(key, {
                    html: detail.innerHTML, open: / open/.test(m[2]), listeners,
                    getAttribute: name => name === 'data-open-key' ? key : null,
                    addEventListener: (type, fn) => { if (type === 'toggle') listeners.push(fn); },
                    setOpen(value) { this.open = value; listeners.forEach(fn => fn()); }
                });
            }
            found.push(detail.sections.get(key));
        }
        return found;
    }
    function makeRow(id, open) {
        const button = makeCtxEl('open-' + id);
        button.dataset = { id };
        button.ariaExpanded = open ? 'true' : 'false';
        button.setAttribute = (name, value) => { if (name === 'aria-expanded') button.ariaExpanded = String(value); };
        const player = makeCtxEl('player-' + id);
        const link = makeCtxEl('link-' + id);
        const audioBox = makeCtxEl('audio-' + id);
        const detail = makeCtxEl('detail-' + id);
        const mark = makeCtxEl('mark-' + id);
        mark.dataset = { id };
        detail.hidden = !open;
        detail.sections = new Map();
        detail.querySelector = selector =>
            selector === '[data-voice-audio]' ? (detail.innerHTML.includes('data-voice-audio') ? player : null)
            : selector === '[data-voice-download]' ? (detail.innerHTML.includes('data-voice-download') ? link : null)
            : selector === '.voice-detail-audio' ? audioBox : null;
        detail.querySelectorAll = selector => selector === 'details[data-open-key]' ? fakeDetails(detail) : [];
        return {
            dataset: { id }, body: detail, button, player, link, mark,
            section: key => fakeDetails(detail).find(el => el.getAttribute('data-open-key') === key),
            querySelector: selector => selector === '.voice-log-open' ? button
                : selector === '.voice-log-mark' ? mark
                : selector === '.voice-detail-body' ? detail : null
        };
    }
    function rebuildRows(html) {
        listHtml = html;
        /* A row carries state classes (open) after its base class, so match the
           row start rather than the exact attribute value. */
        listEl.rows = html.split(/<div class="voice-turn voice-log-row(?=[\s">])/).slice(1).map(block => {
            const id = /data-id="(\d+)"/.exec(block)[1];
            return makeRow(id, /aria-expanded="true"/.test(block));
        });
    }
    Object.defineProperty(listEl, 'innerHTML', {
        get() { return listHtml; },
        set(value) { rebuildRows(String(value)); }
    });
    listEl.querySelectorAll = selector => selector === '.voice-log-row' ? listEl.rows : [];
    documentEl.querySelector = selector => {
        if (selector === '#content') return contentEl;
        if (selector === '#toast') return toastEl;
        if (selector === 'body') return bodyEl;
        if (selector.startsWith('#')) {
            const id = selector.slice(1);
            if (!elements.has(id)) elements.set(id, makeCtxEl(id));
            return elements.get(id);
        }
        return makeCtxEl(selector);
    };
    documentEl.querySelectorAll = () => [];
    documentEl.createElement = tag => {
        const el = makeCtxEl(tag);
        if (tag === 'a') downloads.push(el);
        return el;
    };
    documentEl.body = bodyEl;
    documentEl.activeElement = null;
    documentEl.title = '';

    const device = {
        calls: [], detailCalls: {}, keep: false, audioCount: 2,
        turns: voiceLogTurns(), details: voiceLogDetails(),
        counts: voiceLogCountsFixture(), countsGets: 0, markPosts: 0,
        countsFails: false, csvFails: false, csv: VOICE_LOG_CSV
    };
    device.api = async (path, options) => {
        const method = (options && options.method) || 'GET';
        device.calls.push(method + ' ' + path + (options && options.body ? ' ' + options.body : ''));
        if (path.startsWith('/assistant/history?')) {
            const q = parseQuery(path.slice(path.indexOf('?') + 1));
            let rows = device.turns.slice();
            if (q.path) rows = rows.filter(turn => turn.path === q.path);
            if (q.status) rows = rows.filter(turn => turn.status === q.status);
            else if (q.wakes !== 'all') rows = rows.filter(turn => turn.status !== 'rejected' && turn.status !== 'self_wake');
            return { total: rows.length, next_offset: 0, turns: rows };
        }
        const detail = /^\/assistant\/history\/(\d+)$/.exec(path);
        if (detail && method === 'GET') {
            device.detailCalls[detail[1]] = (device.detailCalls[detail[1]] || 0) + 1;
            return device.details[detail[1]];
        }
        const mark = /^\/assistant\/history\/(\d+)\/false-wake$/.exec(path);
        if (mark && method === 'POST') {
            device.markPosts += 1;
            const turn = device.turns.find(entry => String(entry.id) === mark[1]);
            if (turn) turn.false_wake = true;
            return { id: Number(mark[1]), false_wake: true };
        }
        if (path === '/assistant/voice-log/counts') {
            device.countsGets += 1;
            if (device.countsFails) throw new Error('The device could not read its counters');
            return device.counts;
        }
        if (path === '/assistant/voice-log/counts/csv') {
            if (device.csvFails) throw new Error('The device could not build the CSV');
            return { csv: device.csv };
        }
        if (path === '/assistant/voice-log') {
            if (method === 'PUT') device.keep = !!JSON.parse(options.body).keep_audio;
            return voiceLogSettingsFixture(device);
        }
        if (path === '/assistant/history' && method === 'DELETE') {
            device.turns = [];
            device.audioCount = 0;
            return {};
        }
        throw new Error('unexpected path ' + path);
    };

    const queued = [];
    const audioFetches = [];
    const blobs = [];
    const downloads = [];
    const revoked = [];
    const context = vm.createContext({
        console,
        document: documentEl,
        window: { addEventListener() {}, LeI18n: null },
        location: { pathname: '/', hash: '', host: 'fake-device', replace() {} },
        history: { pushState() {}, replaceState() {} },
        localStorage: storage(), sessionStorage: storage(),
        confirm: () => false,
        fetch: async url => {
            audioFetches.push(String(url));
            return { ok: true, status: 200, blob: async () => ({ size: 1 }) };
        },
        URL: {
            createObjectURL: blob => { blobs.push(blob); return 'blob:voice-audio'; },
            revokeObjectURL: url => { revoked.push(String(url)); }
        },
        Blob: class Blob {
            constructor(parts, options) {
                this.parts = parts;
                this.type = (options && options.type) || '';
            }
        },
        setTimeout: (fn, delay) => { queued.push({ fn, delay, dead: false }); return queued.length; },
        clearTimeout: id => { const timer = queued[id - 1]; if (timer) timer.dead = true; },
        performance: { now: () => 0 },
        api: async () => { throw new Error('no device in this harness'); }
    });
    vm.runInContext(fs.readFileSync('web/js/app.js', 'utf8'), context, { filename: 'app.js' });
    vm.runInContext(fs.readFileSync('web/js/privacy-ui.js', 'utf8'), context, { filename: 'privacy-ui.js' });
    context.api = device.api;

    const historyGets = () => device.calls.filter(call => call.startsWith('GET /assistant/history?'));
    return {
        context, device, elements, contentEl, listEl, settingsEl, audioFetches, historyGets,
        blobs, downloads, revoked,
        element: id => documentEl.querySelector('#' + id),
        rows: () => listEl.rows,
        row: id => listEl.rows.find(row => row.dataset.id === id),
        listHtml: () => listHtml,
        lastHistoryGet: () => historyGets().slice(-1)[0] || '',
        runTimer: async ms => {
            const timer = queued.find(entry => !entry.dead && entry.delay === ms);
            if (!timer) return false;
            timer.dead = true;
            await timer.fn();
            for (let i = 0; i < 12; i += 1) await Promise.resolve();
            return true;
        }
    };
}
async function voiceLogScenario() {
    const h = voiceLogHarness();
    const ctx = h.context;
    await null;
    await null;
    const state = vm.runInContext('state', ctx);
    const navItems = vm.runInContext('navItems', ctx);
    const nav = navItems().map(([name]) => name);
    check('voice log sits right after Wake Word', nav.indexOf('Voice log') === nav.indexOf('Wake Word') + 1, nav);
    check('voice log has a menu description', !!vm.runInContext('descriptions', ctx)['Voice log']);

    state.page = 'Voice log';
    await vm.runInContext('render', ctx)();
    let html = h.contentEl.innerHTML;
    check('the page defaults to all paths and statuses with wakes off',
        h.element('voice-log-path').value === '' && h.element('voice-log-status').value === '' &&
        h.element('voice-log-wakes').checked === false);
    check('the list is newest first', html.indexOf('data-id="12"') < html.indexOf('data-id="11"'), html);
    check('rows show path, status and the long preview', html.includes('Home Assistant') &&
        html.includes('completed') && html.includes(VOICE_LOG_LONG_PREVIEW), html);
    check('rows carry no speaker label', !/speaker/i.test(html), html);
    check('rejected and self-wakes are hidden by default',
        !/data-id="10"/.test(html) && !/data-id="9"/.test(html), html);
    check('the filtered total is shown', html.includes('3 turns'),
        html.match(/voice-log-total[^<]*<\/p>/));
    check('the log page does not fetch the Keep audio setting',
        !h.device.calls.some(call => call.endsWith(' /assistant/voice-log')), h.device.calls);
    check('the log page has no Keep audio switch or warning', !html.includes('voice-keep-audio') &&
        !html.includes('Keep audio') && !html.includes('Audio is kept in RAM only'), html);
    check('the log page keeps its Clear button', html.includes('id="voice-log-clear"'), html);

    /* The strip is the device's since-boot session: seven counters and the two
       latencies per path, formatted like a timeline time. */
    const strip = html.slice(html.indexOf('id="voice-log-strip"'), html.indexOf('id="voice-log-list"'));
    check('the strip is above the filters', html.indexOf('voice-log-strip') < html.indexOf('voice-log-filters'), html);
    check('the strip is labelled as since boot', strip.includes('Since boot'), strip);
    const tiles = [['Wakes', 12], ['Turns', 11], ['Barge-ins', 3], ['False wakes, idle', 2],
        ['False wakes, playback', 1], ['Retries', 4], ['Re-wakes', 5]];
    check('the strip shows every counter', tiles.every(([label, value]) => strip.includes(
        `<span class="voice-log-tile-value">${value}</span><span class="voice-log-tile-label">${label}</span>`)), strip);
    check('a reported latency reads through the ms/s formatter',
        strip.includes('<span class="voice-log-pair-label">p50</span><span class="voice-time" title="640 ms">640 ms</span>') &&
        strip.includes('<span class="voice-log-pair-label">p90</span><span class="voice-time" title="1240 ms">1.24 s</span>') &&
        strip.includes('<span class="voice-log-pair-label">p50</span><span class="voice-time" title="2050 ms">2.05 s</span>'), strip);
    check('an unreported latency reads Not reported, never 0 ms',
        strip.includes('<span class="voice-log-pair-label">p50</span><span class="voice-log-not-reported">Not reported</span>') &&
        !/p50<\/span><span class="voice-time" title="0 ms"/.test(strip), strip);
    check('the strip names both paths', strip.includes('>Local</h4>') && strip.includes('>Home Assistant</h4>'), strip);

    const stamp = new Date();
    const today = `${stamp.getFullYear()}-${String(stamp.getMonth() + 1).padStart(2, '0')}-${String(stamp.getDate()).padStart(2, '0')}`;
    await h.element('voice-log-csv').onclick();
    check('the CSV button asks for the daily counts route',
        h.device.calls.includes('GET /assistant/voice-log/counts/csv'), h.device.calls);
    check('the download is named for today',
        h.downloads.length === 1 && h.downloads[0].download === 'voice-log-counts-' + today + '.csv' &&
        h.downloads[0].clicks === 1, h.downloads.map(a => [a.download, a.clicks]));
    check('the blob is the CSV the route returned',
        h.blobs.some(b => b.type === 'text/csv' && b.parts.join('') === VOICE_LOG_CSV),
        h.blobs.map(b => [b.type, b.parts && b.parts[0] && b.parts[0].length]));
    check('a successful download says so', /counts/i.test(h.element('toast').textContent),
        h.element('toast').textContent);
    await h.runTimer(1000);
    check('the download URL is revoked', h.revoked.includes('blob:voice-audio'), h.revoked);
    h.device.csvFails = true;
    await h.element('voice-log-csv').onclick();
    check('a failed download says so and downloads nothing',
        h.downloads.length === 1 && h.element('toast').textContent.includes('could not build the CSV'),
        [h.downloads.length, h.element('toast').textContent]);
    h.device.csvFails = false;

    h.element('voice-log-path').value = 'home_assistant';
    await h.element('voice-log-path').onchange();
    let request = h.lastHistoryGet();
    check('a path filter restarts at offset 0', request.includes('offset=0') && request.includes('path=home_assistant'), request);
    check('a path filter narrows the list', !/data-id="12"/.test(h.listHtml()) && /data-id="11"/.test(h.listHtml()), h.listHtml());

    h.element('voice-log-path').value = '';
    await h.element('voice-log-path').onchange();
    h.element('voice-log-status').value = 'rejected';
    await h.element('voice-log-status').onchange();
    request = h.lastHistoryGet();
    check('a status filter is sent and overrides the default hide',
        request.includes('status=rejected') && /data-id="10"/.test(h.listHtml()), request);

    h.element('voice-log-status').value = '';
    await h.element('voice-log-status').onchange();
    h.element('voice-log-wakes').checked = true;
    await h.element('voice-log-wakes').onchange();
    request = h.lastHistoryGet();
    check('show all wakes sends wakes=all', request.includes('wakes=all'), request);
    check('show all wakes includes rejected and self-wakes',
        /data-id="10"/.test(h.listHtml()) && /data-id="9"/.test(h.listHtml()), h.listHtml());
    h.element('voice-log-wakes').checked = false;
    await h.element('voice-log-wakes').onchange();

    /* The mark is a sibling of the open button, and one tap posts, re-reads the
       list and the strip, and opens nothing. */
    check('every row offers the false-wake mark', h.rows().every(row => !!row.mark),
        h.rows().map(row => row.dataset.id));
    check('the mark sits beside the open button, not inside it',
        /<\/button><button type="button" class="voice-log-mark/.test(h.listHtml()),
        h.listHtml().slice(0, 400));
    const countsBeforeMark = h.device.countsGets;
    await h.row('12').mark.onclick();
    check('a mark posts once to the turn route',
        h.device.markPosts === 1 && h.device.calls.includes('POST /assistant/history/12/false-wake'),
        h.device.calls);
    check('a mark opens no row',
        h.rows().every(row => row.button.ariaExpanded === 'false') && h.device.detailCalls['12'] === undefined,
        [h.rows().map(row => row.button.ariaExpanded), h.device.detailCalls]);
    check('a mark re-reads the strip with the list', h.device.countsGets > countsBeforeMark, h.device.countsGets);
    check('a marked turn shows the marked state and cannot be marked again',
        /class="voice-log-mark marked" data-id="12" aria-pressed="true" title="[^"]*" disabled>False wake marked<\/button>/.test(h.listHtml()),
        h.listHtml());
    check('an unmarked row is still markable',
        /class="voice-log-mark" data-id="11" aria-pressed="false"/.test(h.listHtml()), h.listHtml());

    const row12 = h.row('12');
    await row12.button.onclick();
    check('opening a row fetches its detail once', h.device.detailCalls['12'] === 1, h.device.detailCalls);
    let detail = row12.body.innerHTML;
    check('the detail shows a vertical timeline of expandable steps',
        detail.includes('voice-timeline') && detail.includes('<details data-open-key="wake_ms">') &&
        detail.includes('<summary><span class="voice-step-label">Wake word heard</span>'), detail);
    check('times under a second read in ms with the exact ms on hover',
        detail.includes('<span class="voice-time" title="640 ms">640 ms</span>'), detail);
    check('times from a second read in seconds with two decimals',
        detail.includes('<span class="voice-time" title="1240 ms">1.24 s</span>') &&
        detail.includes('<span class="voice-time" title="4200 ms">4.20 s</span>'), detail);
    check('a step shows the time since the previous measured step',
        detail.includes('<dt>Since transcript ready</dt><dd><span class="voice-time" title="20 ms">20 ms</span>'), detail);
    check('the phase summary adds up measured steps',
        detail.includes('Listening <span class="voice-time" title="640 ms">640 ms</span>') &&
        detail.includes('Understanding <span class="voice-time" title="1410 ms">1.41 s</span>') &&
        detail.includes('Replying <span class="voice-time" title="2150 ms">2.15 s</span>'), detail);
    check('the local timeline uses local wording and skips the unmeasured speech start',
        detail.includes('>Listening</span>') && detail.includes('>Assistant working</span>') &&
        !detail.includes('data-open-key="speech_start_ms"'), detail);
    check('the wake confidence sits next to its cutoff', detail.includes('0.97, needs 0.85'), detail);
    check('a local turn has no Home Assistant section', !detail.includes('<h4>Home Assistant</h4>'), detail);
    check('technical details start collapsed',
        detail.includes('<details class="voice-tech" data-open-key="technical"><summary>Technical details</summary>') &&
        detail.includes('req-12'), detail);
    check('the transcript and reply are escaped and shown', detail.includes('&lt;b&gt;hello&lt;/b&gt;') &&
        !detail.includes('<b>hello</b>') && detail.includes('hi &amp; bye'), detail);
    check('the audio player and WAV download are present when audio was kept',
        detail.includes('<audio controls') && detail.includes('Download WAV'), detail);
    check('the player fetched the turn audio route',
        h.audioFetches.some(url => url.endsWith('/assistant/history/12/audio')), h.audioFetches);
    const detailHtml = vm.runInContext('voiceLogDetailHtml', ctx);
    const noAudio = detailHtml({ id: 11, audio: false, steps: {} });
    check('a turn without audio says Audio not kept', noAudio.includes('Audio not kept') && !noAudio.includes('<audio'));
    const ha = detailHtml(h.device.details[11]);
    check('the Home Assistant timeline names its pipeline steps',
        ha.includes('>Streaming to Home Assistant</span>') && ha.includes('>Home Assistant processing</span>') &&
        ha.includes('>Speech detected</span>') && ha.includes('(stt-vad-start)') && ha.includes('(intent-end)'), ha);
    check('an unreported wake score says Not reported, never 0.00',
        ha.includes('<dt>Confidence</dt><dd>Not reported</dd>') && !ha.includes('0.00'), ha);
    check('the pre-roll reads as audio from before the wake word',
        ha.includes('Includes <span class="voice-time" title="200 ms">200 ms</span> from before the wake word'), ha);
    check('the Home Assistant section reports conversation, continuation and streaming',
        ha.includes('<h4>Home Assistant</h4>') && ha.includes('01JABCXYZ') &&
        ha.includes('<dt>Continued conversation</dt><dd>Yes</dd>') && ha.includes('<dt>Streamed reply</dt><dd>Yes</dd>') &&
        ha.includes('<dt>Continue conversation</dt><dd>Yes</dd>') && ha.includes('Streamed while Home Assistant'), ha);
    const failed = detailHtml(h.device.details[8]);
    check('the failing step carries the Home Assistant error code',
        /voice-step-failed"><details data-open-key="transcript_ms">.*?Failed.*?stt-no-text-recognized/.test(failed) &&
        failed.includes('speech recognition failed'), failed);
    check('unmeasured steps stay visible as Not reported',
        failed.includes('voice-step-empty"><details data-open-key="assistant_start_ms">') &&
        failed.includes('<span class="voice-step-time">Not reported</span>'), failed);
    check('an action-button wake shows its source and no confidence',
        failed.includes('<dt>Wake word</dt><dd>Action button</dd>') && !failed.includes('Confidence'), failed);
    check('no speaker or second-stage wording anywhere',
        ![html, detail, ha, failed, noAudio].some(text => /speaker|second.stage|verdict/i.test(text)));

    h.row('12').section('wake_ms').setOpen(true);
    h.row('12').section('technical').setOpen(true);
    const beforeRefresh = h.historyGets().length;
    check('the page schedules its 5 s refresh', await h.runTimer(5000));
    check('the timer refetches the list', h.historyGets().length > beforeRefresh, h.historyGets());
    check('refresh keeps the open detail without re-fetching it',
        h.device.detailCalls['12'] === 1 && !h.device.detailCalls['11'], h.device.detailCalls);

    /* The strip rides along with the list, and a failed read leaves the numbers
       that are already on screen rather than blanking them. */
    const countsBefore = h.device.countsGets;
    h.device.counts = voiceLogCountsFixture({ wakes: 21 });
    check('the strip refreshes with the list', await h.runTimer(5000) && h.device.countsGets > countsBefore,
        h.device.countsGets);
    check('a refresh shows the new strip numbers',
        h.element('voice-log-strip-body').innerHTML.includes('<span class="voice-log-tile-value">21</span>'),
        h.element('voice-log-strip-body').innerHTML.slice(0, 300));
    h.device.countsFails = true;
    check('a failed strip read still refreshes the list', await h.runTimer(5000));
    check('a failed strip read keeps the last numbers on screen',
        h.element('voice-log-strip-body').innerHTML.includes('<span class="voice-log-tile-value">21</span>'),
        h.element('voice-log-strip-body').innerHTML.slice(0, 300));
    h.device.countsFails = false;

    h.device.turns.unshift(Object.assign({}, h.device.turns[0],
        { id: 13, timestamp: voiceLogStamp(13), transcript_preview: 'what time is it' }));
    check('a new turn refreshes the list', await h.runTimer(5000) && /data-id="13"/.test(h.listHtml()), h.listHtml());
    check('refresh does not open a row by itself',
        h.rows().filter(row => row.button.ariaExpanded === 'true').map(row => row.dataset.id).join(',') === '12',
        h.rows().map(row => [row.dataset.id, row.button.ariaExpanded]));
    const redrawn = h.row('12').body.innerHTML;
    check('an open row still shows its detail after a list rebuild',
        redrawn.includes('title="640 ms"') && redrawn.includes('0.97, needs 0.85'), redrawn);
    check('open steps and technical details stay open across the rebuild',
        redrawn.includes('<details data-open-key="wake_ms" open>') &&
        redrawn.includes('data-open-key="technical" open>') &&
        redrawn.includes('<details data-open-key="transcript_ms">'), redrawn);
    check('the rebuild draws the open row from its cached detail',
        h.device.detailCalls['12'] === 1, h.device.detailCalls);
    check('refresh does not re-download the kept audio',
        h.audioFetches.filter(url => url.endsWith('/assistant/history/12/audio')).length === 1,
        h.audioFetches);
    h.row('12').section('wake_ms').setOpen(false);
    h.device.turns[0].transcript_preview = 'what time is it now';
    await h.runTimer(5000);
    check('a closed step stays closed after the next rebuild',
        h.row('12').body.innerHTML.includes('<details data-open-key="wake_ms">'), h.row('12').body.innerHTML);

    ctx.confirm = () => true;
    await h.element('voice-log-clear').onclick();
    check('Clear deletes records and kept audio', h.device.calls.includes('DELETE /assistant/history'), h.device.calls);
    check('Clear empties the list', /No turns match these filters/.test(h.listHtml()), h.listHtml());
    check('the log page still never fetched the Keep audio setting',
        !h.device.calls.some(call => call.endsWith(' /assistant/voice-log')), h.device.calls);

    /* Keep audio now lives on the Privacy page: its panel markup goes into the
       harness container and the real binder drives the switch. */
    h.device.audioCount = 2;
    const settings = await h.device.api('/assistant/voice-log');
    const privacyPanel = vm.runInContext('voiceLogPrivacyPanel', ctx)(settings);
    check('the Privacy panel offers the Keep audio switch', privacyPanel.includes('Keep audio for recent turns') &&
        privacyPanel.includes('id="privacy-keep-audio"'), privacyPanel);
    check('the Privacy panel warns that audio is RAM only',
        privacyPanel.includes('Audio is kept in RAM only and is lost on reboot or Clear.'), privacyPanel);
    check('the Privacy panel shows the kept clips',
        privacyPanel.includes('Kept clips') && privacyPanel.includes('id="privacy-voice-log-count"') &&
        privacyPanel.includes('2/10 clips'), privacyPanel);
    check('the Privacy panel links to the Voice log', privacyPanel.includes('id="privacy-voice-log-link"') &&
        privacyPanel.includes('Open the Voice log'), privacyPanel);
    h.settingsEl.innerHTML = privacyPanel;
    vm.runInContext('bindVoiceLogPrivacy', ctx)(settings);
    check('the Privacy switch starts off', h.element('privacy-keep-audio').checked === false);
    h.device.audioCount = 3;
    h.element('privacy-keep-audio').checked = true;
    await h.element('privacy-keep-audio').onchange();
    check('Keep audio sends a PUT with the new value',
        h.device.calls.includes('PUT /assistant/voice-log {"keep_audio":true}'), h.device.calls);
    check('the switch follows the saved value', h.element('privacy-keep-audio').checked === true);
    check('kept clips and bytes are updated in place',
        h.element('privacy-voice-log-count').textContent === '3/10 clips, 64 KiB of 8.0 MiB',
        h.element('privacy-voice-log-count').textContent);
}

async function main() {
    console.log('web ui behaviour harness');
    console.log('-- simulation radio barge-in pair --');

    /* The two halves are an ordered pair or they are nothing. */
    const labels = SIM_PHRASES.map(p => p[0]);
    const i = labels.indexOf('Play the radio');
    check('start half is present', i >= 0);
    check('stop half follows it immediately', labels[i + 1] === 'Stop the radio while it plays', labels.slice(i));
    check('the pair runs last', i + 2 === SIM_PHRASES.length, labels);
    check('start half says "Alexa, play the radio"', SIM_PHRASES[i][1] === 'Alexa, play the radio');
    check('stop half says "Alexa, stop"', SIM_PHRASES[i + 1][1] === 'Alexa, stop');
    check('start half carries its own runner', SIM_PHRASES[i][2] === globalThis.simRadioStart);
    check('stop half carries its own runner', SIM_PHRASES[i + 1][2] === globalThis.simRadioStop);

    /* 1. Start: the spoken phrase does not reach radiod, so the API does. */
    let d = install(device({}));
    let e = await globalThis.simRadioStart('Alexa, play the radio', 12000);
    check('start leaves the stream playing', e.radio_playing === true, e);
    check('start records who started it', e.radio_started_by === 'api', e.radio_started_by);
    check('start names the default station', e.radio_station === 'groove', e.radio_station);
    check('start asked radiod for that word', posted(d, '/integrations/radio/play') &&
          d.calls.some(c => c.includes('"word":"groove"')), d.calls);
    check('start still records the turn metrics', e.wake === true && e.processing_ms === 2900, e);
    check('start wrote exactly one history row', history().length === 1, history().length);

    /* 1b. A stream someone left playing is not credited to the voice turn. */
    d = install(device({ playing: true }));
    e = await globalThis.simRadioStart('Alexa, play the radio', 12000);
    check('pre-existing playback is not credited to voice',
          e.radio_started_by === 'already playing', e.radio_started_by);
    check('pre-existing playback asks radiod for nothing',
          !posted(d, '/integrations/radio/play'), d.calls);

    /* 2. Stop, on a device where the voice path does reach radiod. */
    d = install(device({ playing: true, voiceStops: true }));
    e = await globalThis.simRadioStop('Alexa, stop', 12000);
    check('voice stop is recorded as a pass', e.voice_stopped === true, e);
    check('voice stop attributes the stop to voice', e.radio_stopped_by === 'voice', e.radio_stopped_by);
    check('voice stop times the stop', Number.isFinite(e.radio_stop_ms) && e.radio_stop_ms >= 0, e.radio_stop_ms);
    check('voice stop times the amplifier too', Number.isFinite(e.amplifier_off_ms), e.amplifier_off_ms);
    check('voice stop consulted the amplifier', d.calls.includes('GET /audio'), d.calls.slice(0, 6));
    check('voice stop leaves nothing playing', e.radio_playing_after === false && d.playing === false, e);
    check('voice stop still ran the cleanup', posted(d, '/integrations/radio/stop'), d.calls);
    check('voice stop wrote exactly one history row', history().length === 1, history().length);

    /* 3. Stop, on this image: agentd has no radio path, so nothing stops. */
    d = install(device({ playing: true, voiceStops: false }));
    e = await globalThis.simRadioStop('Alexa, stop', 12000);
    check('unheard stop is recorded as a failure', e.voice_stopped === false, e);
    check('unheard stop says the stream kept playing',
          e.radio_status === 'still playing after the turn', e.radio_status);
    check('unheard stop reports no timing', e.radio_stop_ms === null, e.radio_stop_ms);
    check('unheard stop is cleaned up anyway', d.playing === false && posted(d, '/integrations/radio/stop'), d.calls);
    check('unheard stop attributes the stop to cleanup', e.radio_stopped_by === 'API cleanup', e.radio_stopped_by);

    /* 4. Stop with nothing playing is not a pass, and not barge-in either. */
    d = install(device({ playing: false }));
    e = await globalThis.simRadioStop('Alexa, stop', 12000);
    check('stop with no stream is skipped, not passed', e.voice_stopped === null, e);
    check('stop with no stream says so', /skipped/.test(e.radio_status), e.radio_status);

    /* 5. An image with no stream player is reported, not silently passed. */
    d = install(device({ supported: false }));
    e = await globalThis.simRadioStart('Alexa, play the radio', 12000);
    check('unsupported playback is reported', e.radio_status === 'no stream player on this image', e.radio_status);
    check('unsupported playback is not a pass', e.radio_playing === false, e);
    check('unsupported playback asks radiod for nothing', !posted(d, '/integrations/radio/play'), d.calls);

    /* 6. A configured-but-empty list is reported rather than crashing. */
    d = install(device({ stations: [] }));
    e = await globalThis.simRadioStart('Alexa, play the radio', 12000);
    check('empty station list is reported', e.radio_status === 'no station configured', e.radio_status);

    /* 7. The cleanup is in a finally: a turn that throws still leaves it off. */
    d = install(device({ playing: true, simulateFails: true }));
    let threw = false;
    try { await globalThis.simRadioStop('Alexa, stop', 12000); } catch (_) { threw = true; }
    check('a failing turn still propagates', threw);
    check('a failing turn still stops the radio', d.playing === false && posted(d, '/integrations/radio/stop'), d.calls);

    /* ---- Radio playback must use the persisted complete row -------------- */
    const oldRadioQuerySelector = document.querySelector;
    const oldRadioQuerySelectorAll = document.querySelectorAll;
    const oldRadioApi = globalThis.api;
    const radioHandlers = {};
    const radioCount = { textContent: '' };
    const radioNow = { textContent: '', set hidden(_) {} };
    const radioStop = { hidden: true };
    const radioAdd = {};
    const radioSave = { disabled: true };
    const radioToast = {
        textContent: '',
        classList: { toggle() {}, add() {}, remove() {} }
    };
    const radioInputs = {
        '.radio-word': { value: 'groove' },
        '.radio-name': { value: 'Groove Salad' },
        '.radio-url': { value: 'http://example/changed' },
        '.radio-enabled': { checked: true },
        '.radio-row-error': { textContent: '', hidden: true }
    };
    const radioRow = {
        classList: { toggle() {} },
        querySelector: selector => radioInputs[selector]
    };
    const radioPlay = {
        closest: selector => selector === '.radio-play' ? radioPlay
            : selector === '[data-radio-row]' ? radioRow : null
    };
    const radioList = {
        querySelectorAll: selector => selector === '[data-radio-row]' ? [radioRow] : [],
        addEventListener: (type, handler) => { radioHandlers[type] = handler; }
    };
    document.querySelector = selector => ({
        '#radio-list': radioList, '#save-radio': radioSave,
        '#radio-count': radioCount, '#radio-now': radioNow,
        '#radio-stop': radioStop, '#radio-add': radioAdd,
        '#toast': radioToast
    }[selector] || stub());
    document.querySelectorAll = () => [];
    let radioPlayed = false;
    globalThis.api = async () => { radioPlayed = true; return {}; };
    globalThis.bindRadio({
        stations: [{ word: 'groove', name: 'Groove Salad',
            url: 'http://example/original', enabled: true }],
        max_stations: 32, playback_supported: true
    });
    await radioHandlers.click({ target: radioPlay });
    check('edited radio row cannot play persisted station',
          radioPlayed === false && /Save the station/.test(radioToast.textContent),
          { played: radioPlayed, toast: radioToast.textContent });
    document.querySelector = oldRadioQuerySelector;
    document.querySelectorAll = oldRadioQuerySelectorAll;
    globalThis.api = oldRadioApi;

    /* ---- Action sound preview must preserve unsaved form state ---- */
    const oldQuerySelector = document.querySelector;
    const oldQuerySelectorAll = document.querySelectorAll;
    const oldApi = globalThis.api;
    const soundBox = {
        checked: true,
        dataset: { sound: 'action-1' },
        addEventListener() {}
    };
    const soundTry = { dataset: { try: 'action-2' } };
    const count = { textContent: '' };
    const toast = {
        textContent: '',
        classList: { toggle() {}, add() {}, remove() {} }
    };
    let previewRequest;
    document.querySelector = selector => {
        if (selector === '#ab-count') return count;
        if (selector === '#toast') return toast;
        return stub();
    };
    document.querySelectorAll = selector => {
        if (selector === '#content input[data-sound]') return [soundBox];
        if (selector === '#content .sound-try') return [soundTry];
        return [];
    };
    globalThis.api = async (path, options) => {
        previewRequest = { path, options };
        return { playing: true };
    };
    globalThis.bindActionSounds();
    check('sound preview handler is bound', typeof soundTry.onclick === 'function',
          typeof soundTry.onclick);
    check('sound preview starts idle', state.busy === false, state.busy);
    let prevented = false;
    let stopped = false;
    await soundTry.onclick({
        preventDefault() { prevented = true; },
        stopPropagation() { stopped = true; }
    });
    check('sound preview invokes the API', !!previewRequest, {
        request: previewRequest,
        toast: toast.textContent,
        busy: state.busy
    });
    check('sound preview sends the selected sample',
          previewRequest && previewRequest.path === '/audio/sample' &&
          previewRequest.options.method === 'POST' &&
          JSON.parse(previewRequest.options.body).name === 'action-2', previewRequest);
    check('sound preview prevents label default handling', prevented && stopped);
    check('sound preview preserves an unsaved checkbox', soundBox.checked === true,
          soundBox.checked);
    check('sound preview leaves the page busy state clear', state.busy === false, state.busy);
    document.querySelector = oldQuerySelector;
    document.querySelectorAll = oldQuerySelectorAll;
    globalThis.api = oldApi;

    /* ---- System update: loaded image size against the daemon's cap ---- */
    const cap = { max_upload_bytes: 33554432, max_upload_ceiling_bytes: 33554432 };
    check('the cap is shown before a file is chosen',
          globalThis.updateSizeText(null, cap) === 'No file selected of 32.0 MiB limit',
          globalThis.updateSizeText(null, cap));
    check('a selected file is sized against the cap',
          globalThis.updateSizeText({ size: 19293798 }, cap) === '18.4 MiB of 32.0 MiB limit',
          globalThis.updateSizeText({ size: 19293798 }, cap));
    check('the cap is read from the daemon, not hard-coded',
          globalThis.updateSizeText({ size: 1048576 }, { max_upload_bytes: 67108864 })
            === '1.0 MiB of 64.0 MiB limit',
          globalThis.updateSizeText({ size: 1048576 }, { max_upload_bytes: 67108864 }));
    check('a daemon that reports no cap still shows the size',
          globalThis.updateSizeText({ size: 1048576 }, {}) === '1.0 MiB',
          globalThis.updateSizeText({ size: 1048576 }, {}));
    check('32 MiB is binary, not 33.6 MB', globalThis.mib(33554432) === '32.0 MiB',
          globalThis.mib(33554432));
    /* A device short of staging space reports a limit below the ceiling; the row
       has to say which of the two is doing the limiting. */
    const tight = { max_upload_bytes: 4194304, max_upload_ceiling_bytes: 33554432 };
    check('a space-limited device says so',
          globalThis.updateSizeText(null, tight) ===
            'No file selected of 4.0 MiB limit — free space on the device, under the 32.0 MiB ceiling',
          globalThis.updateSizeText(null, tight));
    check('an unconstrained device does not editorialise',
          globalThis.updateSizeText(null, cap).indexOf('ceiling') === -1,
          globalThis.updateSizeText(null, cap));

    console.log('-- voice log page --');
    await voiceLogScenario();

    console.log(failures ? 'web ui behaviour: ' + failures + ' FAILED' : 'web ui behaviour: ok');
    process.exit(failures ? 1 : 0);
}
main().catch(e => { console.error(e); process.exit(1); });
