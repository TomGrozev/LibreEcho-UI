/* Echo Plus (2nd generation) only: stages over the shared web tree, so other
 * targets never load this file.  It wraps the shared Device page instead of
 * changing app.js, keeping the EFR32 setting out of every other product's UI. */
(function () {
  const baseDevicePage = window.devicePage;
  if (typeof baseDevicePage !== 'function') return;

  /* Zigbee firmware switching is not implemented, so the panel offers only
     Thread and Off.  A value stored by an older build is shown as
     unsupported and is never selected or reported as active. */
  const labels = {
    thread: 'Thread (OpenThread border router)',
    none: 'Off (leave the radio alone)'
  };
  const options = Object.keys(labels);

  function radioSettingPanel(radio) {
    const saved = options.includes(radio.radio) ? radio.radio : 'none';
    const unsupported = Boolean(radio.radio) && !options.includes(radio.radio);
    const selectOptions = options.map(v =>
      `<option value="${v}"${v === saved ? ' selected' : ''}>${labels[v]}</option>`
    ).join('');
    const note = unsupported
      ? `<p class="muted">The saved radio setting is not supported by this build, so the EFR32 is left alone. Choose Thread or Off.</p>`
      : `<p class="muted">The EFR32 runs the OpenThread border router, or is left alone. The choice applies at the next restart. Zigbee switching is not implemented: the radio keeps whatever firmware it already has.</p>`;
    return panel('Radio',
      `<label class="field"><span>802.15.4 radio</span><select id="radio-setting">${selectOptions}</select></label>` +
      saveButton('save-radio') + note);
  }

  function bindRadioSetting(radio) {
    const select = $('#radio-setting'), save = $('#save-radio');
    if (!radio || !select || !save) return;
    bindDirty(['#radio-setting'], '#save-radio');
    save.onclick = () => mutate('/radio', { radio: select.value },
      `Radio set to ${select.value}`);
  }

  window.devicePage = async function () {
    const generation = state.renderGeneration;
    await baseDevicePage.apply(this, arguments);
    if (state.page !== 'Device' || state.renderGeneration !== generation) return;
    const grid = content.querySelector('.settings-grid');
    if (!grid || grid.querySelector('#radio-setting')) return;
    const radio = await api('/radio').catch(() => null);
    if (!radio || state.page !== 'Device' ||
        state.renderGeneration !== generation) return;
    const platform = [...grid.querySelectorAll('.panel')]
      .find(p => p.querySelector('h3')?.textContent === 'Platform');
    if (platform) platform.insertAdjacentHTML('beforebegin', radioSettingPanel(radio));
    else grid.insertAdjacentHTML('beforeend', radioSettingPanel(radio));
    bindRadioSetting(radio);
  };
})();
