const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const ts = require('typescript');

function harness({ respond = () => ({ data: [], error: null }), request = async () => { throw Error('Unexpected hardware request'); }, initial = {}, os = 'android', wifiState = { type: 'cellular', isConnected: true, details: {} }, locationEnabled = true, locationPermission = { granted: true, android: { accuracy: 'fine' }, ios: { accuracy: 'full' } }, appOwnership = null, controllerTimeoutMs = 8000 } = {}) {
  const calls = [], requests = [], stored = new Map(Object.entries(initial)), loaded = new Map();
  const storage = {
    getItem: async key => stored.get(key) ?? null,
    setItem: async (key, value) => { stored.set(key, value); },
    removeItem: async key => { stored.delete(key); },
  };
  const client = {
    from(table) {
      const call = { table, ops: [] }; calls.push(call);
      const query = new Proxy({}, { get(_, method) {
        if (method === 'then') return (resolve, reject) => Promise.resolve().then(() => respond(call)).then(resolve, reject);
        return (...args) => { call.ops.push([method, ...args]); return query; };
      } }); return query;
    },
    rpc(name, args) { const call = { rpc: name, args }; calls.push(call); return Promise.resolve(respond(call)); },
  };
  function load(filename) {
    filename = path.resolve(filename);
    if (loaded.has(filename)) return loaded.get(filename).exports;
    const module = { exports: {} }; loaded.set(filename, module);
    const js = ts.transpileModule(fs.readFileSync(filename, 'utf8'), {
      compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022, esModuleInterop: true },
    }).outputText;
    const requireMock = spec => {
      if (spec === '@react-native-async-storage/async-storage') return storage;
      if (spec === 'react-native') return { Platform: { OS: os, Version: 31 }, PermissionsAndroid: { requestMultiple: async () => ({}), request: async () => 'granted', PERMISSIONS: {}, RESULTS: {} } };
      if (spec === '@react-native-community/netinfo') return { default: {
        configure: options => calls.push({ netInfoConfig: options }),
        refresh: async () => { calls.push({ netInfoRefresh: true }); return typeof wifiState === 'function' ? wifiState() : wifiState; },
      } };
      if (spec === 'expo-location') return {
        hasServicesEnabledAsync: async () => locationEnabled,
        requestForegroundPermissionsAsync: async () => { calls.push({ foregroundPermission: true }); return typeof locationPermission === 'function' ? locationPermission() : locationPermission; },
      };
      if (spec === 'expo-constants') return { default: { appOwnership } };
      if (spec === './supabase') return { supabase: client };
      if (spec.startsWith('.')) {
        const source = path.resolve(path.dirname(filename), spec);
        return load(source + (fs.existsSync(source + '.ts') ? '.ts' : '.js'));
      }
      throw Error(`Unexpected dependency ${spec}`);
    };
    vm.runInNewContext(js, {
      require: requireMock, module, exports: module.exports, Date, AbortController,
      setTimeout: (callback, ms) => setTimeout(callback, ms === 8000 ? controllerTimeoutMs : ms), clearTimeout,
      console: { warn() {}, log() {}, error() {} },
      fetch: async (...args) => { requests.push(args); return request(...args); },
    }, { filename });
    return module.exports;
  }
  return { load, calls, requests, stored };
}
const ac = h => h.load('src/services/ac-controller-service.ts').AcControllerService;
const device = h => h.load('src/services/device-service.ts').DeviceService;
const ble = h => h.load('src/services/device-service.ts').BleDeviceService;
const transport = h => h.load('src/services/device-transport.ts');
const response = data => ({ ok: true, json: async () => data });

test('removed mobile Aircon Control links return Home without rendering controls', () => {
  const source = fs.readFileSync('src/app/explore.tsx', 'utf8');
  const module = { exports: {} };
  vm.runInNewContext(ts.transpileModule(source, { compilerOptions: {
    module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022, jsx: ts.JsxEmit.ReactJSX,
  } }).outputText, { module, exports: module.exports, require: name => {
    if (name === 'expo-router') return { Redirect: 'Redirect' };
    if (name === 'react/jsx-runtime') return { jsx: (type, props) => ({ type, props }) };
    throw Error('Removed screen must not load UI or hardware services: ' + name);
  } });
  const rendered = module.exports.default();
  assert.equal(rendered.type, 'Redirect');
  assert.equal(rendered.props.href, '/');
  for (const file of ['src/components/dashboard-sidebar.tsx', 'src/components/floating-navbar.tsx']) {
    assert.doesNotMatch(fs.readFileSync(file, 'utf8'), /ac-control|AC Remote Controls|\/explore|name="explore"/);
  }
  assert.equal(fs.existsSync('src/components/add-ac-controller-modal.tsx'), false);
  assert.match(fs.readFileSync('src/app/index.tsx', 'utf8'), /AcControllerCard/);
});

test('unknown brands and unverified aliases never select a different vendor protocol', () => {
  const { CapabilityEngine } = harness().load('src/services/ac-controller-service.ts');
  for (const name of ['LG', 'Sharp', 'Condura', 'Fujidenzo', 'FakeMidea', '']) assert.equal(CapabilityEngine.resolveProtocolName(name), 'unverified');
  assert.equal(CapabilityEngine.resolveProtocolName('Midea'), 'midea_ir');
  assert.equal(CapabilityEngine.isSupported('Midea', 'POWER'), false);
});

test('diagnostics reject malformed and nonlocal controller destinations before fetch', async () => {
  const h = harness();
  for (const address of ['https://example.com', '192.168.1.2/path', '192.168.1.2:0', '192.168.1.2:65536', '192.168.1.2:', '192.168.1.2:80/path', '192.168.1.2@evil.local', '8.8.8.8:80', '192.168.256.1']) {
    await assert.rejects(transport(h).probeController(address, ['node-1']));
  }
  assert.equal(h.requests.length, 0);
});

test('controller diagnostics preserve local host restrictions and accept valid optional ports', async () => {
  for (const address of ['192.168.4.1:80', '192.168.1.50:8080', 'controller.local:65535']) {
    const h = harness({ request: async () => response({ status: 'online', node_id: 'node-1' }) });
    await transport(h).probeController(address, ['node-1']);
    assert.equal(h.requests[0][0], `http://${address}/ping`);
  }
});

test('local controller probe requires actual node identity instead of HTTP 200 alone', async () => {
  const h = harness({ request: async () => response({ status: 'online', node_id: 'other-node' }) });
  await assert.rejects(transport(h).probeController('192.168.1.5', ['node-1']), /identity/);
});

test('mobile control queues the exact protocol through cloud and requires a matching device acknowledgement', async () => {
  let commandId;
  const state = { node_id: 'node-one', device_id: 'esp32s3-111111111111', last_seen: new Date().toISOString(), capabilities: { ir_transmitter: true } };
  const h = harness({ respond: call => {
    if (call.rpc) { commandId = call.args.p_request_id; return { data: { id: commandId, node_id: 'node-one', kind: 'ac_intent' }, error: null }; }
    if (call.table === 'ecotrack_device_commands') return { data: { node_id: 'node-one', kind: 'ac_intent', status: 'completed', result: { success: true, command_id: commandId } }, error: null };
    if (call.table === 'ecotrack_device_state' && call.ops.some(op => op[0] === 'maybeSingle')) return { data: state, error: null };
    return { data: call.ops.some(op => op[0] === 'gt') ? [] :
      call.table === 'nodes' ? [{ id: 'node-one', name: 'Controller One' }] :
      call.table === 'aircons' ? [{ id: 'ac-one', asset_tag: 'AC-one', controller_node_id: 'node-one', protocol_name: 'DAIKIN2' }] :
      call.table === 'ecotrack_device_state' ? [state] : [], error: null };
  } });
  const payload = { protocol: 'DAIKIN2', aircon_id: 'ac-one', state: { power: 'on', temp: 23, mode: 'cool', fan: 'auto' } };
  assert.equal(await ac(h).dispatchIntent('node-one', payload), true);
  assert.equal(h.requests.length, 0);
  const queued = h.calls.find(call => call.rpc);
  assert.equal(queued.rpc, 'ecotrack_cloud_request');
  assert.equal(queued.args.p_payload.protocol, 'DAIKIN2');
  assert.equal(queued.args.p_payload.aircon_id, 'ac-one');
  assert.ok(!h.calls.some(call => call.rpc === 'ecotrack_ack_aircon_intent'));
});

test('local probe measures controller response and uses returned RSSI', async () => {
  const h = harness({ request: async () => response({ status: 'online', node_id: 'node-1', rssi: -65 }) });
  const result = await transport(h).probeController('ecotrack.local', ['node-1']);
  assert.equal(result.rssi, -65);
  assert.equal(h.requests[0][0], 'http://ecotrack.local/ping');
  assert.ok(result.pingMs >= 0);
});

test('controller requests abort when transport times out', async () => {
  const h = harness({ request: (_, { signal }) => new Promise((resolve, reject) => signal.addEventListener('abort', () => reject(Error('aborted')))) });
  await assert.rejects(transport(h).requestControllerJson('192.168.1.2', '/ping', 5), /aborted/);
  assert.equal(h.requests[0][1].signal.aborted, true);
});

test('controller HTTP failure and invalid JSON shape never become online success', async () => {
  const denied = harness({ request: async () => ({ ok: false, status: 503 }) });
  await assert.rejects(transport(denied).probeController('192.168.1.2', ['node-1']), /503/);
  const invalid = harness({ request: async () => response([]) });
  await assert.rejects(transport(invalid).probeController('192.168.1.2', ['node-1']), /Invalid/);
});

function cloudLearning(capture) {
  let commandId;
  return harness({ respond: call => {
    if (call.rpc) { commandId = call.args.p_request_id; return { data: { id: commandId, node_id: 'node_1', kind: 'learn_ir' }, error: null }; }
    return { data: call.table === 'ecotrack_device_state' ? { node_id: 'node_1', device_id: 'esp32s3-111111111111', last_seen: new Date().toISOString() } :
      { node_id: 'node_1', kind: 'learn_ir', status: 'completed', result: { ...capture, success: true, command_id: commandId } }, error: null };
  } });
}
test('sniff rejects guessed or synthetic RAW cloud acknowledgements', async () => {
  for (const frame of [{ raw_type: '', hex: '' }, { protocol: 'KOPPEL_RAW', raw_count: 227 }])
    assert.equal((await ac(cloudLearning(frame)).sniffProtocol('node_1')).success, false);
});
test('sniff accepts a known captured cloud protocol and preserves its exact variant', async () => {
  const h = cloudLearning({ protocol: 'DAIKIN2', raw_count: 227 });
  assert.equal((await ac(h).sniffProtocol('node_1')).protocol, 'DAIKIN2');
  assert.equal(h.requests.length, 0);
});

test('wizard IR detection works before registration and confirms the selected controller before listening', async () => {
  const h = harness({ request: async url => response(url.endsWith('/ping')
    ? { status: 'online', node_id: 'node-6' }
    : { success: true, protocol: 'daikin', brand: 'Incorrect claimed brand', raw_type: 'DAIKIN', hex: '0x12A45C' }) });
  const result = await device(h).sniffRemoteBrand(' 192.168.1.145 ', 'node-6');
  assert.equal(result.success, true);
  assert.equal(result.brand, undefined, 'A decoded IR family cannot identify the physical manufacturer');
  assert.equal(result.protocol, 'daikin');
  assert.equal(result.rawType, 'DAIKIN');
  assert.deepEqual(h.requests.map(call => call[0]), ['http://192.168.1.145/ping', 'http://192.168.1.145/sniff-protocol']);
  assert.equal(h.requests[1][1].method, 'POST');
  assert.equal(h.calls.length, 0);
  const wrongNode = harness({ request: async () => response({ status: 'online', node_id: 'wrong-node' }) });
  assert.equal((await device(wrongNode).sniffRemoteBrand('192.168.1.145', 'node-6')).success, false);
  assert.equal(wrongNode.requests.length, 1);
});

test('wizard IR detection never accepts firmware defaults, synthetic captures or inconsistent decoder results', async () => {
  const valid = { success: true, protocol: 'midea_ir', brand: 'Midea', raw_type: 'MIDEA', hex: '12AB' };
  for (const patch of [
    { raw_type: '', hex: '' }, { raw_type: 'KOPPEL_RAW', hex: '0x12A45C', protocol: 'koppel_ir', brand: 'Koppel' },
    { raw_type: 'UNKNOWN' }, { raw_type: 'RAW' }, { raw_type: 'NEC' }, { raw_type: 'DAIKIN999' },
    { success: false }, { success: 'true' }, { protocol: 'gree' }, { hex: '' }, { hex: '0x' }, { hex: 'not-a-capture' },
  ]) {
    const h = harness({ request: async () => response({ ...valid, ...patch }) });
    assert.equal((await device(h).sniffRemoteBrand('192.168.1.145')).success, false, JSON.stringify(patch));
    assert.equal(h.calls.length, 0);
  }
});

test('wizard IR detection recognizes actual AC family variants and preserves their decoder type', async () => {
  for (const [rawType, protocol] of [
    ['MIDEA24', 'midea_ir', 'Midea'], ['GREE', 'gree', 'Gree'], ['DAIKIN216', 'daikin', 'Daikin'],
    ['CARRIER_AC128', 'carrier', 'Carrier'], ['PANASONIC_AC32', 'panasonic', 'Panasonic'],
    ['SAMSUNG_AC', 'samsung', 'Samsung'], ['MITSUBISHI136', 'mitsubishi', 'Mitsubishi'],
  ]) {
    const h = harness({ request: async () => response({ success: true, protocol, raw_type: rawType, hex: '0' }) });
    const result = await device(h).sniffRemoteBrand('ecotrack.local');
    assert.equal(result.success, true);
    assert.equal(result.brand, undefined);
    assert.equal(result.rawType, rawType);
  }
});

test('wizard IR requests reject invalid or nonlocal destinations without issuing HTTP requests', async () => {
  const h = harness();
  for (const address of ['', ' ', '0.0.0.0', 'https://example.com', '8.8.8.8', '192.168.1.2/path', '192.168.1.2:0']) {
    assert.equal((await device(h).sniffRemoteBrand(address)).success, false);
  }
  assert.equal(h.requests.length, 0);
});

test('wizard IR HTTP, JSON and network failures return usable errors without claiming detection', async () => {
  for (const request of [
    async () => ({ ok: false, status: 503 }),
    async () => response([]),
    async () => ({ ok: true, json: async () => { throw Error('Invalid JSON'); } }),
    async () => { throw Error('Network unavailable'); },
  ]) {
    const result = await device(harness({ request })).sniffRemoteBrand('192.168.1.145');
    assert.equal(result.success, false);
    assert.ok(result.error);
    assert.equal(result.brand, undefined);
  }
});

test('wizard IR listening aborts at the transport deadline and returns a timeout message', async () => {
  const h = harness({ controllerTimeoutMs: 5, request: (_, { signal }) => new Promise((resolve, reject) => {
    signal.addEventListener('abort', () => { const error = Error('aborted'); error.name = 'AbortError'; reject(error); });
  }) });
  const result = await device(h).sniffRemoteBrand('192.168.1.145');
  assert.equal(result.success, false);
  assert.match(result.error, /timed out/);
  assert.equal(h.requests[0][1].signal.aborted, true);
});

function remoteWizard({ sniff = async () => ({ success: true, brand: 'Daikin', protocol: 'daikin' }), ip = '192.168.1.145', name = 'EcoTrack-node-6' } = {}) {
  const source = fs.readFileSync('src/app/devices.tsx', 'utf8');
  const parsed = ts.createSourceFile('devices.tsx', source, ts.ScriptTarget.Latest, true, ts.ScriptKind.TSX);
  const names = ['resetRemoteDetection', 'handleCloseAddModal', 'handleManualBrandChange', 'handleSniffRemote'];
  const pieces = [];
  const visit = node => {
    if (ts.isVariableDeclaration(node) && names.includes(node.name.getText(parsed))) pieces.push('const ' + node.getText(parsed) + ';');
    ts.forEachChild(node, visit);
  };
  visit(parsed);
  assert.equal(pieces.length, names.length);
  const state = { brand: 'Manual Brand', name, listening: false, info: null, error: null, visible: true, haptics: 0, customBrand: 'Old Custom' };
  const calls = [], alerts = [], module = { exports: {} };
  const set = key => value => { state[key] = typeof value === 'function' ? value(state[key]) : value; };
  const code = pieces.join('\n') + '\nexports.handlers = { ' + names.join(',') + ' };';
  vm.runInNewContext(ts.transpileModule(code, { compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022 } }).outputText, {
    module, exports: module.exports, Error, assignedIp: ip, targetBleDevice: { deviceId: 'node-6', name: 'EcoTrack-node-6', bleId: 'AA:BB:CC:DD:EE:FF' },
    remoteSniffRequest: { current: { id: 0, listening: false } },
    registrationSavePending: { current: false }, setWifiPassword() {},
    registrationStartRequest: { current: 0 }, bleScanRequest: { current: 0 }, wifiSearch: { current: { id: 0, pending: false } },
    setOpeningRegistration() {}, setScanningWifi() {}, setScanningBle() {},
    BleDeviceService: { disconnectBle: async () => {}, learnNearby: async (...args) => { calls.push(args); const result = await sniff(); if (!result.success) throw Error(result.error); return result; } },
    setIsListeningRemote: set('listening'), setDetectedRemoteInfo: set('info'), setSniffError: set('error'),
    setSelectedBrand: set('brand'), setCustomBrandInput: set('customBrand'), setFriendlyName: set('name'), setAddModalVisible: set('visible'),
    triggerHaptic: () => { state.haptics += 1; }, Alert: { alert: (...args) => alerts.push(args) },
  });
  return { state, calls, alerts, ...module.exports.handlers };
}

function registrationEntry({assignment=async()=>({isAssigned:true,roomId:'room-own'}),wifi=async()=>[],scan=async()=>[],scopeError=null}={}) {
 const source=fs.readFileSync('src/app/devices.tsx','utf8');
 const parsed=ts.createSourceFile('devices.tsx',source,ts.ScriptTarget.Latest,true,ts.ScriptKind.TSX);
 const names=['handleStartAddDevice','handleCloseAddModal','resetRemoteDetection','scanForNearbyBle'],pieces=[];
 function visit(node){if(ts.isVariableDeclaration(node)&&names.includes(node.name.getText(parsed)))pieces.push('const '+node.getText(parsed)+';');ts.forEachChild(node,visit);}
 visit(parsed);assert.equal(pieces.length,names.length);
 const state={},calls=[],module={exports:{}},code=pieces.join('\n');
 const context={module,exports:module.exports,Error,userType:'staff',userId:'staff-one',userEmail:'worker@example.test',openingRegistration:false, targetBleDevice:null, registrationSavePending:{current:false},
  registrationStartRequest:{current:0},installationAttempt:{current:null},bleScanRequest:{current:0},wifiSearch:{current:{id:0,pending:false}},remoteSniffRequest:{current:{id:0,listening:false}},triggerHaptic(){},
  createReadScope:()=>({assertSuccessful(){if(scopeError)throw Error(scopeError);}}),
  resolveWorkerAssignment:async(id,scope)=>{assert.equal(id,'staff-one');assert.equal(typeof scope.assertSuccessful,'function');calls.push('assignment');return assignment();},
  BleDeviceService:{async getSavedWifiNetworks(){calls.push('wifi');return wifi();},async scanNearbyDevices(){calls.push('scan');return scan();}},loadRooms:async()=>{calls.push('rooms');}};
 for(const name of new Set(code.match(/\bset[A-Z]\w+/g)))context[name]=value=>{const key=name.slice(3);state[key]=value;if(name==='setOpeningRegistration')context.openingRegistration=value;};
 vm.runInNewContext(ts.transpileModule(code+'\nexports.handlers={'+names.join(',')+'};',{compilerOptions:{module:ts.ModuleKind.CommonJS,target:ts.ScriptTarget.ES2022}}).outputText,context);
 return {state,calls,...module.exports.handlers};
}

test('staff Add Device prefills the verified room and uses the real scan and room load',async()=>{
 const h=registrationEntry();await h.handleStartAddDevice();
 assert.equal(h.state.RegistrationRoomId,'room-own');assert.equal(h.state.SelectedRoomId,'room-own');
 assert.equal(h.state.AddModalVisible,true);assert.equal(h.state.OpeningRegistration,false);
 assert.deepEqual(h.calls,['assignment','wifi','scan','rooms']);
});

test('unassigned and broad-scope staff cannot proceed to Bluetooth registration',async()=>{
 for(const result of [{isAssigned:false,roomId:null},{isAssigned:true,roomId:'ALL'},{isAssigned:true,roomId:'all_rooms'}]){
  const h=registrationEntry({assignment:async()=>result});await h.handleStartAddDevice();
  assert.match(h.state.ConnectError,/specific assigned room/);assert.equal(h.state.OpeningRegistration,false);
  assert.deepEqual(h.calls,['assignment']);
 }
});

test('registration startup surfaces assignment/network errors and releases its busy state',async()=>{
 for(const opts of [{scopeError:'Assignment unavailable'},{wifi:async()=>{throw Error('Wi-Fi history unavailable');}}]){
  const h=registrationEntry(opts);await h.handleStartAddDevice();
  assert.match(h.state.ConnectError,/unavailable/);assert.equal(h.state.OpeningRegistration,false);assert.ok(!h.calls.includes('scan'));
 }
});

test('closing registration ignores a late room lookup and late Bluetooth results',async()=>{
 let finish;const h=registrationEntry({assignment:()=>new Promise(resolve=>{finish=resolve;})});
 const pending=h.handleStartAddDevice();h.handleCloseAddModal();finish({isAssigned:true,roomId:'late-room'});await pending;
 assert.equal(h.state.AddModalVisible,false);assert.equal(h.state.RegistrationRoomId,null);assert.deepEqual(h.calls,['assignment']);
 let scanned;const s=registrationEntry({scan:()=>new Promise(resolve=>{scanned=resolve;})});
 const scanning=s.scanForNearbyBle();s.handleCloseAddModal();scanned([{deviceId:'late-device'}]);await scanning;
 assert.equal(s.state.DiscoveredDevices.length,0);assert.equal(s.state.AddModalVisible,false);
});

test('wizard remote success updates protocol and preserves controller name and manually entered brand', async () => {
  const capture = { protocol: 'DAIKIN', raw_data: '3500,1750,450', raw_count: 3 };
  for (const name of ['', 'EcoTrack-node-6', 'node-6 Aircon', 'EcoTrack Aircon Unit', 'Lab 204 AC']) {
    const h = remoteWizard({ name, sniff: async () => ({ success: true, brand: 'Daikin', protocol: 'daikin', capture }) });
    await h.handleSniffRemote();
    assert.equal(h.state.brand, 'Manual Brand');
    assert.equal(h.state.name, name);
    assert.equal(h.state.info.brand, '');
    assert.equal(h.state.info.protocol, 'daikin');
    assert.equal(h.state.info.capture, capture);
    assert.equal(h.state.customBrand, 'Old Custom');
    assert.equal(h.state.listening, false);
    assert.equal(h.state.error, null);
    assert.equal(h.state.haptics, 1);
    assert.deepEqual(h.calls[0], ['AA:BB:CC:DD:EE:FF', 'node-6']);
  }
});

test('Bluetooth IR detection works before Wi-Fi and preserves actionable receiver errors', async () => {
  for (const ip of ['', '0.0.0.0']) {
    const h = remoteWizard({ ip });
    await h.handleSniffRemote();
    assert.equal(h.calls.length, 1);
    assert.equal(h.alerts.length, 0);
    assert.equal(h.state.listening, false);
  }
  for (const sniff of [async () => ({ success: false, error: 'Listening timed out.' }), async () => { throw Error('Offline'); }]) {
    const h = remoteWizard({ sniff, name: 'Lab 204 AC' });
    await h.handleSniffRemote();
    assert.equal(h.state.brand, 'Manual Brand');
    assert.equal(h.state.name, 'Lab 204 AC');
    assert.equal(h.state.info, null);
    assert.equal(h.state.listening, false);
    assert.match(h.state.error, /Listening timed out|Offline/);
  }
});

test('wizard blocks duplicate listening, preserves brand edits, and ignores results after close or reset', async () => {
  for (const action of ['manual', 'close', 'reset']) {
    let resolve;
    const h = remoteWizard({ sniff: () => new Promise(done => { resolve = done; }) });
    const pending = h.handleSniffRemote();
    assert.equal(h.state.listening, true);
    await h.handleSniffRemote();
    assert.equal(h.calls.length, 1);
    if (action === 'manual') h.handleManualBrandChange('Carrier');
    else if (action === 'close') h.handleCloseAddModal();
    else h.resetRemoteDetection();
    resolve({ success: true, brand: 'Daikin', protocol: 'daikin' });
    await pending;
    assert.equal(h.state.brand, action === 'manual' ? 'Carrier' : 'Manual Brand');
    if (action === 'manual') {
      assert.equal(h.state.info.protocol, 'daikin');
      assert.equal(h.state.info.brand, '');
    } else assert.equal(h.state.info, null);
    assert.equal(h.state.listening, false);
    assert.equal(h.state.haptics, action === 'manual' ? 1 : 0);
    if (action === 'close') assert.equal(h.state.visible, false);
  }
});

test('wizard retry accepts the current request and ignores an earlier cancelled request', async () => {
  const pending = [];
  const h = remoteWizard({ sniff: () => new Promise(resolve => pending.push(resolve)) });
  const oldRequest = h.handleSniffRemote();
  h.resetRemoteDetection();
  h.handleManualBrandChange('Gree');
  const retry = h.handleSniffRemote();
  pending[0]({ success: true, brand: 'Daikin', protocol: 'daikin' });
  await oldRequest;
  assert.equal(h.state.brand, 'Gree');
  assert.equal(h.state.listening, true);
  pending[1]({ success: true, brand: 'Carrier', protocol: 'carrier' });
  await retry;
  assert.equal(h.state.brand, 'Gree');
  assert.equal(h.state.info.protocol, 'carrier');
  assert.equal(h.state.info.brand, '');
  assert.equal(h.state.listening, false);
  const accepted = h.state.info;
  h.handleManualBrandChange('Custom Brand');
  assert.equal(h.state.brand, 'Custom Brand');
  assert.equal(h.state.info, accepted);
});

test('remote detection card renders idle, listening, success and retry states with usable manual brand controls', () => {
  const source = fs.readFileSync('src/app/devices.tsx', 'utf8');
  const parsed = ts.createSourceFile('devices.tsx', source, ts.ScriptTarget.Latest, true, ts.ScriptKind.TSX);
  const pieces = [];
  const visit = node => {
    if (ts.isJsxElement(node) && node.openingElement.attributes.getText(parsed).includes('styles.inputGroup')) {
      const text = node.getText(parsed);
      if (text.includes('Auto-Detect Brand with Remote') || text.includes('Custom assign brand (e.g. Daikin, Carrier, Koppel, Midea)')) pieces.push(text);
    }
    ts.forEachChild(node, visit);
  };
  visit(parsed);
  assert.equal(pieces.length, 2);
  const js = ts.transpileModule('exports.render = () => <>' + pieces.join('\n') + '</>;', {
    compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022, jsx: ts.JsxEmit.React },
  }).outputText;
  for (const [status, flags, buttonText] of [
    ['idle', {}, 'Listen for Remote Signal'],
    ['listening', { isListeningRemote: true }, 'Listening for remote pulses...'],
    ['success', { detectedRemoteInfo: { brand: 'Daikin', protocol: 'DAIKIN216', capture: { raw_data: '3500,1750,450' } } }, 'Re-scan'],
    ['failure', { sniffError: 'No signal detected. Select manually or retry.' }, 'Retry'],
  ]) {
    const module = { exports: {} }, changes = [];
    const listen = () => changes.push('listen'), manual = value => changes.push(value);
    const themeModule = { exports: {} };
    const themeSource = fs.readFileSync('src/constants/theme.ts', 'utf8');
    vm.runInNewContext(ts.transpileModule(themeSource.slice(themeSource.indexOf('export const Colors'), themeSource.indexOf('export type ThemeColor')), { compilerOptions: { module: ts.ModuleKind.CommonJS } }).outputText, { exports: themeModule.exports });
    const UiColors = themeModule.exports.Colors;
    const context = {
      module, exports: module.exports,
      React: { Fragment: 'Fragment', createElement: (type, props, ...children) => ({ type, props: props || {}, children: children.flat() }) },
      styles: new Proxy({}, { get: () => ({}) }), isDark: false, effectiveTheme: 'light', UiColors, colors: UiColors.light,
      functionalDeviceText: harness().load('src/services/sensor-readings.ts').functionalDeviceText,
      isListeningRemote: false, detectedRemoteInfo: null, sniffError: null, selectedBrand: 'Daikin', selectedAirconType: 'Split Type',
      handleSniffRemote: listen, handleManualBrandChange: manual, triggerHaptic() {},
      ...flags,
    };
    for (const name of ['View', 'ThemedText', 'AppIcon', 'Pressable', 'ActivityIndicator', 'TextInput', 'ScrollView']) context[name] = name;
    vm.runInNewContext(js, context);
    const nodes = [];
    const collect = node => { if (node && typeof node === 'object') { nodes.push(node); node.children.forEach(collect); } };
    const text = node => typeof node === 'string' ? node : node && typeof node === 'object' ? node.children.map(text).join('') : '';
    const tree = module.exports.render(); collect(tree);
    const button = nodes.find(node => node.type === 'Pressable' && node.props.onPress === listen);
    assert.ok(text(button).includes(buttonText), status);
    assert.equal(button.props.disabled, status === 'listening');
    assert.equal(nodes.filter(node => node.type === 'ActivityIndicator').length, status === 'listening' ? 1 : 0);
    if (status === 'success') {
      assert.ok(text(tree).includes('Daikin')); assert.ok(text(tree).includes('DAIKIN216'));
      assert.ok(text(tree).includes('Captured signal will be saved with registration.'));
    }
    if (status === 'failure') assert.ok(text(tree).includes(flags.sniffError));
    const input = nodes.find(node => node.type === 'TextInput');
    assert.equal(input.props.onChangeText, manual);
    input.props.onChangeText('My Custom Brand');
    const carrier = nodes.find(node => node.type === 'Pressable' && text(node) === 'Carrier');
    assert.ok(carrier && !carrier.props.disabled);
    carrier.props.onPress();
    assert.deepEqual(changes, ['My Custom Brand', 'Carrier']);
  }
});

test('unregistered IR requests and legacy BLE stubs never claim completed operations', async () => {
  const h = harness(), controller = ac(h);
  await assert.rejects(controller.dispatchIntent('192.168.1.2', { protocol: 'gree', state: { power: false } }), /registered/);
  assert.equal((await controller.testTransmit('node-1', 'POWER_OFF')).success, false);
  assert.equal(await controller.deleteIrCommand('node-1', 'POWER_OFF'), false);
  assert.equal(await controller.deleteCustomFunction('node-1', 'Eco'), false);
  await assert.rejects(controller.captureIrSignal('node-1', 'POWER_OFF'), /registered/);
  await assert.rejects(controller.saveIrCommand({}), /registered/);
  await assert.rejects(controller.addCustomFunction('node-1', 'Eco'), /not implemented/);
  assert.equal(await ble(h).connectBle('node-1'), false);
  assert.equal((await ble(h).configureWifi('node-1', 'SSID', 'secret')).success, false);
  assert.equal(h.requests.length, 0);
});

test('remembered Wi-Fi networks contain no invented signal measurement', async () => {
  const h = harness({ initial: { '@ecotrack_saved_wifi_ssids': '["Campus"]' } });
  const networks = await ble(h).scanWifiNetworks();
  assert.equal(networks[0].ssid, 'Campus');
  assert.equal(networks[0].isSaved, true);
  assert.equal(networks[0].signalStrength, undefined);
  assert.equal(networks[0].signalLevel, undefined);
});

test('phone Wi-Fi is fetched fresh, unquoted, first and deduplicated with saved and registered names', async () => {
  let ssid = '"Campus"';
  const h = harness({
    initial: { '@ecotrack_saved_wifi_ssids': '["Campus","Staff"]' },
    wifiState: () => ({ type: 'wifi', isConnected: true, isInternetReachable: false, details: { ssid, frequency: 2412 } }),
    respond: () => ({ data: [{ wifi_ssid: 'Campus' }, { wifi_ssid: 'Lab' }] }),
  });
  const networks = await ble(h).scanWifiNetworks();
  assert.deepEqual(Array.from(networks, net => net.ssid), ['Campus', 'Staff', 'Lab']);
  assert.equal(networks[0].isConnectedPhone, true);
  assert.equal(networks[0].isSaved, true);
  assert.equal(networks[0].frequency, '2.4 GHz');
  assert.equal(networks[0].signalStrength, undefined);
  ssid = 'Other Network';
  assert.equal((await ble(h).getConnectedPhoneWifi()).ssid, 'Other Network');
  assert.equal(h.calls.filter(call => call.netInfoRefresh).length, 2);
});

test('unknown SSIDs and disconnected Wi-Fi never become selectable phone networks', async () => {
  for (const ssid of [null, '', '"<unknown ssid>"']) {
    const h = harness({ wifiState: { type: 'wifi', isConnected: true, details: { ssid } } });
    const phone = await ble(h).getConnectedPhoneWifi();
    assert.equal(phone.isWifi, true);
    assert.equal(phone.ssid, null);
    assert.equal((await ble(h).scanWifiNetworks(phone)).length, 0);
  }
  for (const state of [{ type: 'cellular', isConnected: true }, { type: 'none', isConnected: false }, { type: 'wifi', isConnected: false, details: { ssid: 'Old Network' } }]) {
    const phone = await ble(harness({ wifiState: state })).getConnectedPhoneWifi();
    assert.equal(phone.isWifi, false);
    assert.equal(phone.ssid, null);
  }
});

test('no mock networks are injected, while legitimately saved or registered names remain available', async () => {
  assert.equal((await ble(harness()).scanWifiNetworks()).length, 0);
  const h = harness({ initial: { '@ecotrack_saved_wifi_ssids': '["EcoTrack-IoT"]' }, respond: () => ({ data: [{ wifi_ssid: 'MobileHotspot' }] }) });
  assert.deepEqual(Array.from(await ble(h).scanWifiNetworks(), net => net.ssid), ['EcoTrack-IoT', 'MobileHotspot']);
});

test('Wi-Fi permission failures preserve saved networks and do not call the native SSID API', async () => {
  for (const [options, error] of [
    [{ locationEnabled: false }, 'location-disabled'],
    [{ locationPermission: { granted: false } }, 'permission-denied'],
    [{ locationPermission: { granted: true, android: { accuracy: 'coarse' } } }, 'precise-location-required'],
  ]) {
    const h = harness({ ...options, initial: { '@ecotrack_saved_wifi_ssids': '["Campus"]' } });
    const phone = await ble(h).getConnectedPhoneWifi();
    assert.equal(phone.error, error);
    assert.equal((await ble(h).scanWifiNetworks(phone))[0].ssid, 'Campus');
    assert.ok(!h.calls.some(call => call.netInfoRefresh));
  }
});

test('iOS enables SSID access only with precise permission and avoids resetting listeners on each search', async () => {
  let granted = true;
  const h = harness({ os: 'ios', locationPermission: () => ({ granted, ios: { accuracy: 'full' } }), wifiState: { type: 'wifi', isConnected: true, details: { ssid: 'Campus' } } });
  assert.equal((await ble(h).getConnectedPhoneWifi()).ssid, 'Campus');
  await ble(h).getConnectedPhoneWifi();
  assert.equal(h.calls.filter(call => call.netInfoConfig).length, 1);
  assert.equal(h.calls.find(call => call.netInfoConfig).netInfoConfig.shouldFetchWiFiSSID, true);
  granted = false;
  assert.equal((await ble(h).getConnectedPhoneWifi()).error, 'permission-denied');
  assert.equal(h.calls.at(-1).netInfoConfig.shouldFetchWiFiSSID, false);
  const reduced = harness({ os: 'ios', locationPermission: { granted: true, ios: { accuracy: 'reduced' } } });
  assert.equal((await ble(reduced).getConnectedPhoneWifi()).error, 'precise-location-required');
  assert.ok(!reduced.calls.some(call => call.netInfoConfig || call.netInfoRefresh));
});

test('web, Expo Go and unavailable native state keep manual Wi-Fi entry usable', async () => {
  for (const options of [{ os: 'web' }, { os: 'ios', appOwnership: 'expo' }]) {
    const h = harness(options);
    assert.equal((await ble(h).getConnectedPhoneWifi()).error, 'unsupported');
    assert.equal(h.calls.length, 0);
  }
  const broken = harness({ wifiState: () => { throw Error('Native module unavailable'); } });
  assert.equal((await ble(broken).getConnectedPhoneWifi()).error, 'unavailable');
});

test('phone frequency is reported accurately instead of presenting 5 GHz as 2.4 GHz', async () => {
  for (const [frequency, label] of [[5180, '5 GHz'], [5955, '6 GHz'], [undefined, undefined]]) {
    const h = harness({ wifiState: { type: 'wifi', isConnected: true, details: { ssid: 'Campus', frequency } } });
    assert.equal((await ble(h).scanWifiNetworks())[0].frequency, label);
  }
});

test('Add and Reconfigure Auto Search select current phone Wi-Fi and retain manual entry on failure', async () => {
  const source = fs.readFileSync('src/app/devices.tsx', 'utf8');
  const parsed = ts.createSourceFile('devices.tsx', source, ts.ScriptTarget.Latest, true, ts.ScriptKind.TSX);
  const pieces = [];
  const visit = node => {
    if (ts.isFunctionDeclaration(node) && node.name?.text === 'alertPhoneWifiUnavailable') pieces.push(node.getText(parsed));
    if (ts.isVariableDeclaration(node) && ['handleScanWifiNetworks', 'handleScanReconfigWifi'].includes(node.name.getText(parsed))) pieces.push('const ' + node.getText(parsed) + ';');
    ts.forEachChild(node, visit);
  };
  visit(parsed);
  assert.equal(pieces.length, 3);
  const js = ts.transpileModule(pieces.join('\n') + '\nexports.handlers = [handleScanWifiNetworks, handleScanReconfigWifi];', {
    compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022 },
  }).outputText;
  let phone = { ssid: 'Phone Network', isWifi: true };
  const module = { exports: {} }, alerts = [], args = [], deviceIds = [], loading = [], selection = ['Old Saved', 'Old Saved'];
  vm.runInNewContext(js, {
    module, exports: module.exports,
    wifiSearch: { current: { id: 0, pending: false } }, reconfigWifiSearch: { current: { id: 0, pending: false } },
    targetBleDevice: { bleId: 'ble-add' }, reconfigBleConnection: { current: 'ble-reconfig' },
    BleDeviceService: {
      getConnectedPhoneWifi: async () => phone,
      scanWifiNetworks: async (state, bleId) => { args.push(state); deviceIds.push(bleId); return [{ ssid: state.ssid || 'Saved Facility' }]; },
    },
    setSelectedWifiSsid: value => { selection[0] = value; },
    setReconfigSelectedSsid: value => { selection[1] = value; },
    setScanningWifi: value => loading.push(value), setReconfigScanningWifi: value => loading.push(value),
    setDiscoveredWifiNetworks() {}, setReconfigWifiNetworks() {},
    Alert: { alert: (...values) => alerts.push(values) }, console,
  });
  for (const handler of module.exports.handlers) await handler(true, true);
  assert.deepEqual(selection, ['Phone Network', 'Phone Network']);
  assert.equal(alerts.length, 0);
  assert.ok(args.every(arg => arg === phone));
  assert.deepEqual(deviceIds.slice(0, 2), ['ble-add', 'ble-reconfig']);
  assert.deepEqual(loading, [true, false, true, false]);
  phone = { ssid: null, isWifi: false };
  for (const handler of module.exports.handlers) await handler(true, true);
  assert.deepEqual(selection, ['Phone Network', 'Phone Network']);
  assert.equal(alerts.length, 2);
  assert.ok(alerts.every(alert => alert[0] === 'Phone Not Connected to Wi-Fi'));
  for (const handler of module.exports.handlers) await handler(true);
  assert.equal(alerts.length, 2);
  phone = { ssid: null, isWifi: false, error: 'permission-denied' };
  for (const handler of module.exports.handlers) await handler(true, true);
  assert.ok(alerts.slice(-2).every(alert => alert[0] === 'Wi-Fi Name Unavailable' && /location access/.test(alert[1])));
});

test('a database online flag alone cannot pass the connection test', async () => {
  const h = harness({ respond: () => ({ data: [{ id: 'node_1', name: 'node-1', status: 'online' }], error: null }) });
  assert.equal((await ble(h).testDeviceConnection('node_1')).online, false);
  assert.equal(h.requests.length, 0);
});

test('device save is a single atomic RPC and never fabricates online telemetry', async () => {
  const h = harness({ respond: q => q.rpc ? { data: { node: { id: 'node_1', room_id: 'room_1' }, aircon: { id: 'ac_1' } }, error: null } : { data: [], error: null } });
  const saved = await device(h).saveDevice({ deviceId: 'node_1', name: 'Node 1', roomId: 'custom:Campus', brand: 'Midea', temp: 24 });
  const rpc = h.calls.find(q => q.rpc);
  assert.equal(rpc.rpc, 'ecotrack_device_mutation');
  assert.equal(rpc.args.p_operation, 'save_node');
  assert.equal(rpc.args.p_payload.room_id, 'custom:Campus');
  assert.equal(rpc.args.p_payload.temp, undefined);
  assert.equal(rpc.args.p_payload.status, undefined);
  assert.equal(saved.status, 'offline');
  assert.equal(h.calls.some(q => q.ops?.some(([operation]) => ['insert', 'upsert', 'update'].includes(operation))), false);
});

test('failed atomic node save does not leave local success or owner cache', async () => {
  const h = harness({ respond: () => ({ data: null, error: { message: 'conflicting asset tag' } }) });
  await assert.rejects(device(h).saveDevice({ deviceId: 'node_1', name: 'Node 1', addedByUserId: 'staff-1' }), /conflicting/);
  assert.equal(h.stored.size, 0);
  assert.equal(h.calls.length, 1);
});

test('AC save uses the committed server identity and does not infer AC power', async () => {
  const h = harness({ respond: () => ({ data: { aircon: { id: 'ac_db', asset_tag: 'AC-1', brand: 'Midea', status: 'offline' } }, error: null }) });
  const saved = await ac(h).saveAircon({ deviceId: 'AC-1', brand: 'Midea', power: 'ON', status: 'online' });
  assert.equal(saved.id, 'ac_db');
  assert.equal(saved.status, 'offline');
  assert.equal(saved.power, undefined);
  assert.equal(h.calls.length, 1);
  assert.equal(h.calls[0].args.p_operation, 'save_aircon');
});

test('AC deletion clears cache only after the atomic delete is acknowledged', async () => {
  const initial = { '@ecotrack_aircons': JSON.stringify([{ id: 'ac_db', deviceId: 'AC-1' }]) };
  const denied = harness({ initial, respond: () => ({ error: { message: 'denied' }, data: null }) });
  assert.equal(await ac(denied).deleteAircon('AC-1'), false);
  assert.equal(JSON.parse(denied.stored.get('@ecotrack_aircons')).length, 1);
  const permitted = harness({ initial, respond: () => ({ data: { deleted: true, id: 'ac_db' }, error: null }) });
  assert.equal(await ac(permitted).deleteAircon('AC-1'), true);
  assert.equal(JSON.parse(permitted.stored.get('@ecotrack_aircons')).length, 0);
});

test('stale local AC cache cannot recreate a server-deleted controller', async () => {
  const h = harness({ initial: { '@ecotrack_aircons': JSON.stringify([{ deviceId: 'deleted-ac' }]) } });
  assert.equal((await ac(h).getAllAircons()).length, 0);
});

test('AC inventory retains exact configured protocol variants for physical intent', async()=>{
  const h=harness({respond:q=>({error:null,data:q.ops.some(op=>op[0]==='gt')?[]:q.table==='aircons'?[{id:'ac_db',asset_tag:'AC-1',brand:'Daikin',protocol:'daikin',protocol_name:'DAIKIN2',node_id:'node_1'}]:q.table==='nodes'?[{id:'node_1',name:'Node One',ip_address:'192.168.1.40',status:'online'}]:[]})});
  const saved=await ac(h).getAllAircons();assert.equal(saved[0].protocolName,'DAIKIN2');assert.equal(saved[0].nodeIp,'192.168.1.40');
});

test('an unacknowledged node deletion does not report success', async () => {
  const h = harness({ respond: () => ({ data: {}, error: null }) });
  assert.equal(await device(h).removeDevice('node_1'), false);
});
