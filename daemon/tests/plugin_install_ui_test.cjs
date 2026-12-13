const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');
const assert = require('node:assert/strict');
const source = fs.readFileSync(path.join(__dirname, '../web_ui/plugins.js'), 'utf8');
const begin = source.indexOf('  let pluginInstallBusy = false;');
const end = source.indexOf('  $("plModalEnabledSwitch")?.addEventListener(', begin);
assert(begin >= 0 && end > begin);
function fixture() {
  const nodes = new Map();
  for (const id of ['btnPlInstallUrl','btnPlInstallJson','pluginImportModal','plManifestUrlInput','plCustomJsonInput']) {
    nodes.set(id, {value:'', disabled:false, style:{display:'flex'}, listeners:{}, addEventListener(type, cb) {this.listeners[type]=cb;}});
  }
  const state = {requests:[], toasts:[], refreshed:0, send: async () => ({ok:true,id:'music-assistant'})};
  const context = {URL, $:id=>nodes.get(id), reqJson:async (...args)=>{state.requests.push(args);return await state.send();}, toast:(...args)=>state.toasts.push(args), refresh:async()=>{state.refreshed++;}};
  vm.runInNewContext(source.slice(begin,end), context);
  return {state, nodes, click:id=>nodes.get(id).listeners.click()};
}
(async () => {
  let f=fixture();
  f.nodes.get('plManifestUrlInput').value=' https://example.test/releases/1.7.2/plugin.json ';
  await f.click('btnPlInstallUrl');
  assert.equal(f.state.requests.length,1);
  assert.equal(f.state.requests[0][0],'/api/plugins/install');
  assert.equal(f.state.requests[0][1],'POST');
  assert.equal(f.state.requests[0][2].url,'https://example.test/releases/1.7.2/plugin.json');
  assert.equal(f.nodes.get('pluginImportModal').style.display,'none');
  assert.equal(f.state.refreshed,1);

  for (const url of ['javascript:alert(1)','file:///plugin.json','/relative/plugin.json','https://user:pass@example.test/plugin.json','https://example.test/plugin.json#part']) {
    f=fixture();f.nodes.get('plManifestUrlInput').value=url;await f.click('btnPlInstallUrl');
    assert.equal(f.state.requests.length,0);assert.equal(f.state.toasts.at(-1)[1],true);
  }

  for (const manifest of ['invalid','null','[]',JSON.stringify({id:'music-assistant',files:[{path:'plugin.jar'}]})]) {
    f=fixture();f.nodes.get('plCustomJsonInput').value=manifest;await f.click('btnPlInstallJson');
    assert.equal(f.state.requests.length,0);assert.equal(f.state.toasts.at(-1)[1],true);
    assert.equal(f.nodes.get('pluginImportModal').style.display,'flex');
  }

  f=fixture();f.nodes.get('plCustomJsonInput').value=JSON.stringify({id:'simple',files:[]});
  await f.click('btnPlInstallJson');assert.equal(f.state.requests[0][2].manifest.id,'simple');

  f=fixture();let complete;f.state.send=()=>new Promise(resolve=>{complete=resolve;});
  f.nodes.get('plManifestUrlInput').value='http://127.0.0.1:8000/plugin.json';
  const first=f.click('btnPlInstallUrl');await Promise.resolve();
  assert(f.nodes.get('btnPlInstallUrl').disabled && f.nodes.get('btnPlInstallJson').disabled);
  await f.click('btnPlInstallUrl');assert.equal(f.state.requests.length,1);
  complete({ok:true,id:'music-assistant'});await first;
  assert(!f.nodes.get('btnPlInstallUrl').disabled && !f.nodes.get('btnPlInstallJson').disabled);

  f=fixture();f.state.send=async()=>{throw new Error('sha256 mismatch');};
  f.nodes.get('plManifestUrlInput').value='https://example.test/plugin.json';await f.click('btnPlInstallUrl');
  assert.equal(f.state.toasts.at(-1)[0],'sha256 mismatch');
  assert.equal(f.state.toasts.at(-1)[1],true);assert.equal(f.state.refreshed,0);
  assert.equal(f.nodes.get('pluginImportModal').style.display,'flex');assert.equal(f.nodes.get('btnPlInstallUrl').disabled,false);
  console.log('PASS plugin install UI: URL validation, local JSON compatibility, payload guidance, duplicate suppression, failure recovery');
})().catch(err=>{console.error(err);process.exitCode=1;});
