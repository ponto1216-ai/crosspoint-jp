const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const html = fs.readFileSync(path.join(__dirname, '..', 'flasher', 'index.html'), 'utf8');
const script = html.match(/<script>\s*([\s\S]*?)\s*<\/script>/)?.[1];
assert.ok(script, 'inline flasher script');

const elements = Object.fromEntries(
  ['no-serial', 'device', 'ch-dev', 'ch-stable', 'install-btn', 'install-activate',
   'install-status', 'version-dev', 'version-stable', 'classic-guide'].map(id => [id, {
    style: {}, disabled: false, hidden: false, checked: false, value: '', textContent: '', manifest: '',
    addEventListener() {}, removeAttribute(name) { if (name === 'manifest') this.manifest = ''; }
  }])
);
elements.device.value = 'x3-x4';
elements['ch-dev'].checked = true;
const manifests = {
  './manifest_dev.json': {version: 'dev-test', builds: [{chipFamily: 'ESP32-C3'}]},
  './manifest_stable.json': {version: 'yomuka-v0.8.5', builds: [{chipFamily: 'ESP32-C3'}]}
};
const context = vm.createContext({
  document: {getElementById: id => elements[id]},
  navigator: {serial: {}},
  fetch: async url => manifests[url]
    ? {ok: true, json: async () => manifests[url]}
    : {ok: false},
  console
});

(async () => {
  vm.runInContext(script, context);
  await vm.runInContext('refreshSelection()', context);
  assert.equal(elements['install-btn'].manifest, './manifest_dev.json');
  assert.equal(elements['install-activate'].disabled, false);
  assert.equal(elements['classic-guide'].hidden, true);

  elements.device.value = 'x4-classic';
  await vm.runInContext('refreshSelection()', context);
  assert.equal(elements['ch-dev'].disabled, true);
  assert.equal(elements['ch-stable'].checked, true);
  assert.equal(elements['install-activate'].disabled, true, 'v0.8.5 must not offer Classic');
  assert.equal(elements['classic-guide'].hidden, false);

  manifests['./manifest_stable_x4_classic.json'] =
    {version: 'yomuka-v0.8.6', builds: [{chipFamily: 'ESP32-C3'}]};
  await vm.runInContext('refreshSelection()', context);
  assert.equal(elements['install-activate'].disabled, true, 'Classic must remain disabled even if a stale manifest appears');

  manifests['./manifest_stable_x4_classic.json'].builds[0].chipFamily = 'ESP32-S3';
  await vm.runInContext('refreshSelection()', context);
  assert.equal(elements['install-btn'].manifest, '');
  assert.equal(elements['install-activate'].disabled, true, 'ESP Web Tools must not offer Classic full erase');
  console.log('PASS: C3 dev, Classic disabled even with stale S3 manifest');
})().catch(error => { console.error(error); process.exitCode = 1; });
