/* Behavioral coverage for the live Timers-page refresh loop. */
'use strict';
const fs = require('fs');
const vm = require('vm');
function classes() { return { add() {}, remove() {}, toggle() {} }; }
function element(id) {
    return { id, innerHTML: '', textContent: '', value: '', disabled: false,
        classList: classes(), style: {}, dataset: {}, onclick: null,
        addEventListener() {}, appendChild() {}, querySelectorAll() { return []; },
        focus() { document.activeElement = this; } };
}
const elements = new Map();
const content = element('content');
const nav = element('nav');
const body = element('body');
globalThis.document = {
    querySelector(s) {
        if (s === '#content') return content;
        if (s === '#nav') return nav;
        if (s.startsWith('#')) {
            const id = s.slice(1);
            if (!elements.has(id)) elements.set(id, element(id));
            return elements.get(id);
        }
        return element(s);
    },
    querySelectorAll() { return []; },
    createElement: tag => element(tag),
    addEventListener() {}, body,
    activeElement: null
};
globalThis.window = { addEventListener() {} };
globalThis.location = { pathname: '/', hash: '', host: 'fake-device', replace() {} };
globalThis.history = { pushState() {}, replaceState() {} };
function storage() { const m = new Map(); return { getItem:k=>m.get(k)||null, setItem:(k,v)=>m.set(k,String(v)), removeItem:k=>m.delete(k), clear:()=>m.clear() }; }
globalThis.localStorage = storage();
globalThis.sessionStorage = storage();
globalThis.confirm = () => false;
globalThis.prompt = () => '';
globalThis.fetch = () => Promise.reject(new Error('startup fetch intentionally unavailable'));
globalThis.URL = { createObjectURL: () => 'blob:unused', revokeObjectURL() {} };
vm.runInThisContext(fs.readFileSync('web/js/app.js', 'utf8'), { filename: 'app.js' });
const state = vm.runInThisContext('state');
const timersPage = vm.runInThisContext('timersPage');
let scheduled;
globalThis.setTimeout = (fn) => { scheduled = fn; return 1; };
globalThis.clearTimeout = () => {};
let reads = 0;
let releaseRefresh;
let releaseNavigation;
let rejectNext;
globalThis.api = async path => {
    if (path !== '/timers') throw new Error(`unexpected API path ${path}`);
    reads++;
    if (rejectNext) {
        rejectNext = false;
        throw new Error('timer service temporarily unavailable');
    }
    if (reads === 2) await new Promise(resolve => { releaseRefresh = resolve; });
    if (reads === 3) await new Promise(resolve => { releaseNavigation = resolve; });
    return { available: reads !== 4 && reads !== 5, ringing: 0, missed: 0,
        timers: [{ id: 1, kind: 'countdown', state: 'pending',
            seconds_remaining: reads === 1 ? 10 : 9, label: 'tea' }] };
};
async function main() {
    state.page = 'Timers';
    await timersPage();
    if (!content.innerHTML.includes('10s')) throw new Error('initial timer state was not rendered');
    if (typeof scheduled !== 'function') throw new Error('Timers page did not schedule a refresh');
    const minutes = document.querySelector('#timer-minutes');
    const label = document.querySelector('#timer-label');
    minutes.value = '37';
    label.value = 'déjeuner';
    label.focus();
    const refresh = scheduled();
    if (typeof releaseRefresh !== 'function') throw new Error('refresh did not reach the slow API');
    releaseRefresh();
    await refresh;
    if (reads !== 2) throw new Error(`expected two timer reads, got ${reads}`);
    if (!content.innerHTML.includes('9s')) throw new Error('refreshed timer state was not rendered');
    if (minutes.value !== '37' || label.value !== 'déjeuner')
        throw new Error('timer form values were lost during refresh');
    if (document.activeElement !== label)
        throw new Error('timer form focus was lost during refresh');
    const navigationRefresh = scheduled();
    if (typeof releaseNavigation !== 'function')
        throw new Error('navigation refresh did not reach the slow API');
    state.page = 'Timers';
    state.renderGeneration++;
    content.innerHTML = 'new timers render sentinel';
    releaseNavigation();
    await navigationRefresh;
    if (content.innerHTML !== 'new timers render sentinel')
        throw new Error('stale timer refresh overwrote the page after navigation');

    // A failed refresh must obey the same navigation guard as a successful one.
    rejectNext = true;
    state.page = 'Timers';
    state.renderGeneration++;
    const failedNavigationRefresh = timersPage();
    state.page = 'Overview';
    state.renderGeneration++;
    content.innerHTML = 'new page after failed refresh sentinel';
    await failedNavigationRefresh;
    if (content.innerHTML !== 'new page after failed refresh sentinel')
        throw new Error('failed timer refresh overwrote the page after navigation');

    state.page = 'Timers';
    state.renderGeneration++;
    const draftMinutes = document.querySelector('#timer-minutes');
    const draftLabel = document.querySelector('#timer-label');
    draftMinutes.value = '42';
    draftLabel.value = 'préparation';
    draftLabel.focus();
    await timersPage();
    if (!content.innerHTML.includes('not running'))
        throw new Error('unavailable timer state was not rendered');
    if (typeof scheduled !== 'function')
        throw new Error('unavailable timer state did not schedule a retry');
    const retry = scheduled();
    await retry;
    if (!content.innerHTML.includes('9s'))
        throw new Error('timer service retry did not refresh the page');
    if (draftMinutes.value !== '42' || draftLabel.value !== 'préparation')
        throw new Error('timer form draft was lost during unavailable retry');
    if (document.activeElement !== draftLabel)
        throw new Error('timer form focus was lost during unavailable retry');

    // An active transient failure must preserve the view and keep polling.
    rejectNext = true;
    const activeFailure = scheduled();
    await activeFailure;
    if (!content.innerHTML.includes('9s'))
        throw new Error('active timer refresh failure discarded the current view');
    if (typeof scheduled !== 'function')
        throw new Error('active timer refresh failure did not schedule a retry');
    const recovered = scheduled();
    await recovered;
    if (!content.innerHTML.includes('9s'))
        throw new Error('timer polling did not recover after an active failure');

    // The alarm time picker must not be rebuilt under the user while it has focus (#385).
    const alarmTime = document.querySelector('#alarm-time');
    alarmTime.focus();
    content.innerHTML += '<!--picker sentinel-->';
    scheduled = null;
    await timersPage();
    if (!content.innerHTML.includes('picker sentinel'))
        throw new Error('timer refresh rebuilt the page while the alarm time picker had focus');
    if (typeof scheduled !== 'function')
        throw new Error('timer refresh stopped polling while the alarm time picker had focus');
    document.activeElement = null;
    await timersPage();
    if (content.innerHTML.includes('picker sentinel'))
        throw new Error('timer refresh did not resume after the alarm time picker lost focus');
    state.renderGeneration++;
    state.page = 'Timers';
    globalThis.api = async path => {
        if (path !== '/timers') throw new Error(`unexpected API path ${path}`);
        return { available: true, ringing: 1, missed: 0,
            timers: [{ id: 2, kind: 'countdown', state: 'ringing',
                seconds_remaining: 0, label: 'ring' }] };
    };
    await timersPage();
    if (content.innerHTML.includes('data-cancel'))
        throw new Error('ringing timer still exposed a cancel action');
    if (!content.innerHTML.includes('dismiss-timers'))
        throw new Error('ringing timer did not expose the dismiss action');
    let releaseSlow;
    globalThis.api = async path => {
        if (path !== '/timers') throw new Error(`unexpected API path ${path}`);
        return new Promise(resolve => {
            releaseSlow = () => resolve({ available: true, ringing: 0, missed: 0,
                timers: [] });
        });
    };
    state.page = 'Timers';
    state.timerViewReady = false;
    const slowNavigation = render();
    if (!content.innerHTML.includes('Loading device state'))
        throw new Error('initial timer navigation did not render loading state');
    releaseSlow();
    await slowNavigation;
    if (!content.innerHTML.includes('No timers set'))
        throw new Error('slow initial timer navigation did not render the page');
    console.log('timers UI refresh preserves form, navigation, and recovery: ok');
}
main().catch(error => { console.error(error); process.exitCode = 1; });
