/* Echo Plus (2nd generation) only: stages over the shared web tree, so other
 * targets never load this file.  It wraps the shared Device page instead of
 * changing app.js, keeping the EFR32 setting out of every other product's UI. */
(function () {
  const baseDevicePage = window.devicePage;
  if (typeof baseDevicePage !== 'function') return;

  const labels = {
    thread: 'Thread (OpenThread border router)',
    zigbee: 'Zigbee',
    none: 'Off'
  };

  function radioSettingPanel(radio) {
    const options = ['thread', 'zigbee', 'none'].map(v =>
      `<option value="${v}"${v === radio.radio ? ' selected' : ''}>${labels[v]}</option>`
    ).join('');
    return panel('Radio',
      `<label class="field"><span>802.15.4 radio</span><select id="radio-setting">${options}</select></label>` +
      saveButton('save-radio') +
      `<p class="muted">The EFR32 radio runs Thread, Zigbee, or neither. The choice applies at the next restart. The stock Echo Plus runs Zigbee.</p>`);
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
