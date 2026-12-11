/* Smart Home Hub: Echo Plus (2nd generation) only.  This file replaces the
 * shared, empty web/js/target.js in the Lidar image, so no other product shows
 * the page.  It drives /api/v1/radio (src/adapter/targets/lidar/api_radio.c).
 *
 * The EFR32 radio runs one firmware at a time.  Changing the mode can rewrite
 * that firmware, which the chip cannot hand back, so the device backs up its
 * stock Zigbee firmware first and this page lets the owner keep a copy.
 * Nothing here talks to the radio: the mode is saved and applied by the
 * device's hub service when the device next starts. */
(function () {
  'use strict';

  const MODES = {
    off: {
      label: 'Off',
      detail: 'The radio is left exactly as it is. Nothing is flashed.'
    },
    zigbee: {
      label: 'Zigbee',
      detail: 'A Zigbee coordinator on your network, for Zigbee2MQTT or Home Assistant (ZHA). ' +
        'Uses your uploaded Zigbee firmware, or the stock firmware when none is uploaded.'
    },
    thread: {
      label: 'Thread',
      detail: 'A Thread border router (OpenThread), for Matter-over-Thread devices. ' +
        'Needs OpenThread RCP firmware uploaded below.'
    }
  };
  const STATES = {
    off: 'Off', starting: 'Starting', flashing: 'Writing firmware',
    running: 'Running', error: 'Needs attention'
  };
  const FIRMWARE = {
    'zigbee-ncp': 'Zigbee (EmberZNet NCP)', 'openthread-rcp': 'Thread (OpenThread RCP)',
    bootloader: 'Bootloader only (no application)', unknown: 'Not recognised',
    untouched: 'Not checked (hub off)'
  };
  /* EB 17 A6 03: the Gecko bootloader image header tag, little-endian. */
  const GBL_MAGIC = [0xEB, 0x17, 0xA6, 0x03];

  function addIcon() {
    const sprite = document.querySelector('.sprite');
    if (!sprite || document.getElementById('hub')) return;
    sprite.insertAdjacentHTML('beforeend',
      '<symbol id="hub" viewBox="0 0 24 24"><circle cx="12" cy="12" r="2.5"/>' +
      '<path d="M8 8a5.7 5.7 0 0 0 0 8M16 8a5.7 5.7 0 0 1 0 8M5 5a10 10 0 0 0 0 14M19 5a10 10 0 0 1 0 14"/></symbol>');
  }

  function addStyle() {
    if (document.getElementById('hub-style')) return;
    document.head.insertAdjacentHTML('beforeend', '<style id="hub-style">' +
      '.hub-mode small{display:block;margin-top:2px}' +
      '.hub-mode input[type=radio]{width:18px;height:18px;flex:none}' +
      '.hub-firmware{display:flex;justify-content:space-between;gap:16px;align-items:flex-start;' +
      'padding:12px 0;border-top:1px solid var(--line,rgba(127,127,127,.2))}' +
      '.hub-firmware small{display:block}.hub-firmware .button-row{flex:none;margin:0}' +
      '@media (max-width:640px){.hub-firmware{flex-direction:column}}</style>');
  }

  function bytes(n) {
    return n >= 1024 ? `${(n / 1024).toFixed(1)} KiB` : `${n} bytes`;
  }

  function shortHash(h) {
    return h ? `${h.slice(0, 12)}…` : '';
  }

  function statusPanel(hub) {
    const s = hub.status;
    if (!s) {
      return panel('Status', '<p class="muted">The hub service has not reported yet. It starts with the device; ' +
        'if this stays empty after a restart, this image does not include it.</p>');
    }
    const pending = s.mode && s.mode !== hub.radio;
    const rows = [
      ['Running mode', MODES[s.mode] ? MODES[s.mode].label : s.mode || '—'],
      ['State', STATES[s.state] || s.state || '—'],
      ['Radio firmware', FIRMWARE[s.firmware] || s.firmware || '—']
    ];
    if (s.mode === 'zigbee' && s.bridge_port) {
      rows.push(['Zigbee address', `socket://${location.hostname}:${s.bridge_port}`]);
    }
    const facts = rows.map(([k, v]) => `<dt>${esc(k)}</dt><dd>${esc(v)}</dd>`).join('');
    return panel('Status',
      `<div class="status-line"><span class="status-dot ${s.state === 'running' || s.state === 'off' ? 'ok' : ''}"></span>` +
      `<div><strong>${esc(STATES[s.state] || s.state || 'Unknown')}</strong>` +
      `<small>${esc(s.message || '')}</small></div></div>` +
      `<dl class="facts">${facts}</dl>` +
      (pending ? `<p class="muted"><strong>Restart to apply:</strong> the saved mode is ${esc(MODES[hub.radio].label)}.</p>` : ''));
  }

  function modePanel(hub) {
    const stock = hub.firmware.stock.present;
    const thread = hub.firmware.thread.present;
    const blocked = {
      off: '',
      zigbee: stock ? '' : 'Waiting for the stock firmware backup.',
      thread: !stock ? 'Waiting for the stock firmware backup.' : thread ? '' : 'Upload Thread firmware first.'
    };
    const choices = Object.keys(MODES).map(m =>
      `<label class="switch-row hub-mode"><span><strong>${MODES[m].label}</strong>` +
      `<small class="muted">${esc(blocked[m] || MODES[m].detail)}</small></span>` +
      `<input type="radio" name="hub-mode" value="${m}" ${m === hub.radio ? 'checked' : ''} ${blocked[m] && m !== hub.radio ? 'disabled' : ''}></label>`
    ).join('');
    return panel('Mode', choices +
      `<div id="hub-port-row" ${hub.radio === 'zigbee' ? '' : 'hidden'}>` +
      field('Zigbee network port', String(hub.zigbee_port), 'hub-port', 'number', 'min="1024" max="65535"') +
      `<p class="muted">Address: <code>socket://${esc(location.hostname)}:${hub.zigbee_port}</code>. ` +
      'In Home Assistant add ZHA, choose radio type EZSP and enter that address. ' +
      'Zigbee2MQTT (adapter <code>ember</code>, port <code>tcp://…</code>) needs EmberZNet 7.4 or newer, ' +
      'which the stock firmware is probably too old for; upload your own Zigbee firmware for it.</p></div>' +
      '<p class="muted">The radio holds one firmware at a time. Changing mode can rewrite it; this happens when the device restarts.</p>' +
      `<div class="button-row">${action('Save', 'hub-save')}${action('Save and restart', 'hub-save-restart', 'primary-btn')}</div>`);
  }

  function firmwareRow(title, item, slot, note) {
    const facts = item.present
      ? `<small>${bytes(item.size)} · SHA-256 <code title="${esc(item.sha256)}">${esc(shortHash(item.sha256))}</code></small>`
      : '<small>None</small>';
    const buttons = slot === 'stock'
      ? (item.present ? action('Download', 'hub-download-stock') : '')
      : action(item.present ? 'Replace' : 'Upload', `hub-upload-${slot}`) +
        (item.present ? action('Remove', `hub-remove-${slot}`, 'danger-btn') : '') +
        `<input type="file" id="hub-file-${slot}" accept=".gbl" hidden>`;
    return `<div class="hub-firmware"><div><strong>${esc(title)}</strong>${facts}` +
      `<p class="muted">${note}</p></div><div class="button-row">${buttons}</div></div>`;
  }

  function firmwarePanel(hub) {
    const f = hub.firmware;
    return panel('Firmware',
      firmwareRow('Stock Zigbee backup', f.stock, 'stock', f.stock.present
        ? 'Amazon\'s original radio firmware, copied from this device. Keep a copy: it is the way back to stock.'
        : 'Made automatically by the device the next time it starts. Mode changes are locked until it exists.') +
      firmwareRow('Zigbee firmware', f.zigbee, 'zigbee',
        'Optional. An EmberZNet NCP image (.gbl) for this radio; without one, Zigbee mode uses the stock backup.') +
      firmwareRow('Thread firmware', f.thread, 'thread',
        'An OpenThread RCP image (.gbl) built for this radio, 115200 baud, no hardware flow control.') +
      '<p class="muted">LibreEcho does not include radio firmware. Files must be unencrypted Gecko bootloader images (.gbl); ' +
      'the device checks each one before it is used.</p>', 'wide');
  }

  function toBase64(view) {
    let text = '';
    for (let i = 0; i < view.length; i += 0x8000) {
      text += String.fromCharCode.apply(null, view.subarray(i, i + 0x8000));
    }
    return btoa(text);
  }

  async function upload(hub, slot, file, button) {
    if (!file) return;
    if (file.size > hub.max_firmware_bytes) {
      toast(`That file is larger than ${bytes(hub.max_firmware_bytes)}`, true);
      return;
    }
    const data = new Uint8Array(await file.arrayBuffer());
    if (data.length < 12 || GBL_MAGIC.some((b, i) => data[i] !== b)) {
      toast('That is not a Gecko bootloader image (.gbl)', true);
      return;
    }
    const step = hub.chunk_bytes;
    const label = button.textContent;
    setBusy(true);
    try {
      for (let offset = 0; offset < data.length; offset += step) {
        button.textContent = `Uploading ${Math.floor(offset * 100 / data.length)}%`;
        await api(`/radio/firmware/${slot}`, {
          method: 'POST',
          body: JSON.stringify({ offset, data: toBase64(data.subarray(offset, offset + step)) })
        });
      }
      button.textContent = 'Checking…';
      await api(`/radio/firmware/${slot}/commit`, { method: 'POST', body: '{}' });
      toast(`${slot === 'thread' ? 'Thread' : 'Zigbee'} firmware stored`);
    } catch (e) {
      toast(e.message, true);
    } finally {
      button.textContent = label;
      setBusy(false);
      await render();
    }
  }

  async function downloadStock(hub, button) {
    const label = button.textContent;
    const parts = [];
    let offset = 0, size = hub.firmware.stock.size;
    setBusy(true);
    try {
      while (offset < size) {
        button.textContent = `Downloading ${Math.floor(offset * 100 / size)}%`;
        const chunk = await api(`/radio/firmware/stock/${offset}`);
        const text = atob(chunk.data);
        const part = new Uint8Array(text.length);
        for (let i = 0; i < text.length; i++) part[i] = text.charCodeAt(i);
        if (!part.length) throw new Error('The download stopped early');
        parts.push(part);
        offset += part.length;
        size = chunk.size;
      }
      const url = URL.createObjectURL(new Blob(parts, { type: 'application/octet-stream' }));
      const link = document.createElement('a');
      link.href = url;
      link.download = `echo-plus-stock-zigbee-${hub.firmware.stock.sha256.slice(0, 8)}.gbl`;
      document.body.appendChild(link);
      link.click();
      link.remove();
      setTimeout(() => URL.revokeObjectURL(url), 10000);
    } catch (e) {
      toast(e.message, true);
    } finally {
      button.textContent = label;
      setBusy(false);
    }
  }

  async function save(hub, restart) {
    const mode = (document.querySelector('input[name="hub-mode"]:checked') || {}).value || hub.radio;
    const body = { radio: mode };
    if (mode === 'zigbee') {
      const port = Number($('#hub-port').value);
      if (!Number.isInteger(port) || port < 1024 || port > 65535) {
        toast('The Zigbee port must be from 1024 to 65535', true);
        return;
      }
      body.zigbee_port = port;
    }
    setBusy(true);
    try {
      await api('/radio', { method: 'PUT', body: JSON.stringify(body) });
      toast(`Smart Home Hub set to ${MODES[mode].label}`);
    } catch (e) {
      toast(e.message, true);
      setBusy(false);
      await render();
      return;
    }
    setBusy(false);
    if (restart) {
      await power('reboot', 'Reboot', `Restart now to switch the Smart Home Hub to ${MODES[mode].label}?` +
        (mode === 'off' ? '' : ' The radio firmware may be rewritten during start-up.'));
      return;
    }
    await render();
  }

  function bind(hub) {
    $$('input[name="hub-mode"]').forEach(input => input.addEventListener('change', () => {
      $('#hub-port-row').hidden = input.value !== 'zigbee';
    }));
    $('#hub-save').onclick = () => save(hub, false);
    $('#hub-save-restart').onclick = () => save(hub, true);
    const download = $('#hub-download-stock');
    if (download) download.onclick = () => downloadStock(hub, download);
    ['zigbee', 'thread'].forEach(slot => {
      const button = $(`#hub-upload-${slot}`), input = $(`#hub-file-${slot}`), remove = $(`#hub-remove-${slot}`);
      if (button && input) {
        button.onclick = () => input.click();
        input.onchange = () => upload(hub, slot, input.files[0], button);
      }
      if (remove) {
        remove.onclick = async () => {
          if (!confirm(`Remove the uploaded ${slot === 'thread' ? 'Thread' : 'Zigbee'} firmware from this device?`)) return;
          try {
            await api(`/radio/firmware/${slot}`, { method: 'DELETE' });
            toast('Firmware removed');
          } catch (e) {
            toast(e.message, true);
          }
          await render();
        };
      }
    });
  }

  async function smartHomeHubPage() {
    const generation = state.renderGeneration;
    const hub = await api('/radio');
    if (generation !== state.renderGeneration || state.page !== 'Smart Home Hub') return;
    content.innerHTML = `<div class="settings-grid">${statusPanel(hub)}${modePanel(hub)}${firmwarePanel(hub)}</div>`;
    bind(hub);
  }

  addIcon();
  addStyle();
  globalThis.LIBREECHO_TARGET_PAGES = [{
    name: 'Smart Home Hub',
    icon: 'hub',
    after: 'Bluetooth',
    description: 'Zigbee and Thread from the built-in radio',
    render: smartHomeHubPage
  }];
})();
