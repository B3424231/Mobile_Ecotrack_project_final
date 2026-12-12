'use strict';
const assert = require('node:assert/strict');
const { test } = require('node:test');
const { readFileSync } = require('node:fs');
const vm = require('node:vm');
const ts = require('typescript');

const source = readFileSync('supabase/functions/activate-staff/index.ts', 'utf8').replace(/^import [^\n]+\n/, '');
const javascript = ts.transpileModule(source, { compilerOptions: { target: ts.ScriptTarget.ES2022 } }).outputText;
const email = 'staff@example.invalid';
const subject = '11111111-1111-4111-8111-111111111111';
const user = { id: subject, email, email_confirmed_at: '2030-01-01' };

function fixture(options = {}) {
  const calls = [];
  let pending = options.pending !== false;
  let used = false;
  const admin = {
    auth: { admin: { async getUserById() { return { data: { user: options.confirmed ? user : { ...user, email_confirmed_at: null } } }; } } },
    from() { return { select() { return { eq() { return { async maybeSingle() { return { data: { auth_user_id: subject, status: 'Offline', onboarding_required: pending, is_archived: options.archived === true } }; } }; } }; } }; },
    async rpc(name, args) {
      calls.push([name, args]);
      if (name === 'ecotrack_auth_attempt') return { data: !options.limited };
      pending = false;
      return { data: true };
    },
  };
  const verifier = { auth: {
    async resend(args) { calls.push(['resend', args]); return {}; },
    async signInWithOtp(args) { calls.push(['otp', args]); return {}; },
    async verifyOtp(args) {
      calls.push(['verifyOtp', args]);
      if (used || args.token !== '125890') return { error: { code: 'otp_expired' } };
      used = true;
      return { data: { user: options.wrongUser ? { ...user, id: 'unmatched' } : user, session: { access_token: 'fixture' } } };
    },
    async updateUser(args) { calls.push(['updateUser', args]); return options.updateError ? { error: true } : { data: { user } }; },
    async signOut() { calls.push(['signOut']); },
  } };
  let handler;
  vm.runInNewContext(javascript, {
    Deno: { serve(value) { handler = value; }, env: { get(name) { return { SUPABASE_URL: 'https://fixture.invalid', SUPABASE_ANON_KEY: 'anon-fixture', SUPABASE_SERVICE_ROLE_KEY: 'admin-fixture' }[name]; } } },
    createClient: (_url, key) => key === 'admin-fixture' ? admin : verifier,
    Request, Response, TextEncoder, crypto, Uint8Array,
  });
  return {
    calls,
    send: (data) => handler(new Request('https://fixture.invalid', { method: 'POST', body: JSON.stringify({ email, ...data }) })),
  };
}

test('an unconfirmed account receives a signup code and a confirmed pending account can request a fresh OTP', async () => {
  const fresh = fixture();
  assert.equal((await fresh.send({ action: 'request' })).status, 200);
  assert.equal(fresh.calls.find(([name]) => name === 'resend')[1].type, 'signup');
  const confirmed = fixture({ confirmed: true });
  assert.equal((await confirmed.send({ action: 'request' })).status, 200);
  assert.equal(confirmed.calls.find(([name]) => name === 'otp')[1].options.shouldCreateUser, false);
  for (const options of [{ pending: false }, { archived: true }]) {
    const blocked = fixture(options);
    assert.equal((await blocked.send({ action: 'request' })).status, 200);
    assert.equal(blocked.calls.some(([name]) => name === 'resend' || name === 'otp'), false);
  }
});

test('a valid temporary password sets a new password, completes onboarding, and never returns Auth tokens', async () => {
  const value = fixture();
  const input = { action: 'activate', code: '125890', password: 'New-fixture-password' };
  const verified = await value.send(input);
  assert.deepEqual(await verified.json(), { activated: true });
  assert.deepEqual(value.calls.slice(-4).map(([name]) => name), ['verifyOtp', 'updateUser', 'ecotrack_complete_staff_onboarding', 'signOut']);
  assert.equal(value.calls.at(-2)[1].p_subject, subject);
  assert.equal((await value.send(input)).status, 400);
  assert.equal(value.calls.filter(([name]) => name === 'updateUser').length, 1);
});

test('rate limits, wrong identity, invalid OTP and failed password changes leave onboarding pending', async () => {
  for (const options of [{ limited: true }, { wrongUser: true }, { updateError: true }, {}]) {
    const value = fixture(options);
    const result = await value.send({ action: 'activate', code: Object.keys(options).length ? '125890' : '123456', password: 'New-fixture-password' });
    assert.ok(result.status >= 400);
    assert.equal(value.calls.some(([name]) => name === 'ecotrack_complete_staff_onboarding'), false);
  }
});

test('account email templates keep literal OTP tokens and common EcoTrack branding', () => {
  for (const file of ['confirmation', 'magic_link', 'recovery']) {
    const template = readFileSync(`supabase/templates/${file}.html`, 'utf8');
    for (const marker of ['{{ .Token }}', 'ecotrack-logo.png', 'viewport', 'EcoTrack']) assert.ok(template.includes(marker));
  }
});

test('administrator provisioning creates a pending account and sends a temporary code without returning a credential', async () => {
  const source = readFileSync('supabase/functions/provision-staff/index.ts', 'utf8').replace(/^import [^\n]+\n/, '');
  const javascript = ts.transpileModule(source, { compilerOptions: { target: ts.ScriptTarget.ES2022 } }).outputText;
  const events = [];
  const actor = '22222222-2222-4222-8222-222222222222';
  const caller = { auth: { async getUser() { return {data:{user:{id:actor}}}; } }, async rpc() { return {data:true}; } };
  const mailer = { auth: { async resend(args) { events.push(['email',args]); return {}; } } };
  let record;
  const admin = {
    from() { return {
      select() { return { eq() { return { async maybeSingle() { return {data:null}; }, async single() { return {data:{...record,auth_user_id:subject}}; } }; } }; },
      async insert(data) { record=data; events.push(['insert', data]); return {}; },
    }; },
    auth: { admin: {
      async createUser(args) { events.push(['create',args]); return {data:{user:{id:subject}}}; },
      async getUserById() { return {data:{user:{id:subject,email}}}; },
    } },
  };
  let handle;
  vm.runInNewContext(javascript, {
    Deno:{serve(value){handle=value;},env:{get(name){return {SUPABASE_URL:'https://fixture.invalid',SUPABASE_ANON_KEY:'anon-fixture',SUPABASE_SERVICE_ROLE_KEY:'admin-fixture'}[name];}}},
    createClient: (_url,key,config) => key === 'admin-fixture' ? admin : config.global ? caller : mailer,
    Request, Response, crypto,
  });
  const profile={name:'Fixture technician',email,phone:'09123456789',room_id:'fixture-room'};
  const send=data=>handle(new Request('https://fixture.invalid',{method:'POST',body:JSON.stringify({profile:data,operationId:'desktop-test-operation'})}));
  assert.equal((await send({...profile,password:'legacy-password'})).status,400);
  assert.equal(events.length,0);
  const response=await send(profile);
  assert.equal(response.status,200);
  const receipt=await response.json();
  assert.equal(receipt.emailSent,true);
  assert.equal(receipt.profile.onboarding_required,true);
  assert.equal(receipt.profile.room_id,'fixture-room');
  assert.equal(record.onboarding_created_by,actor);
  assert.deepEqual(events.map(([name])=>name),['insert','create','email']);
  assert.equal(events[1][1].email_confirm,false);
  assert.equal(events[2][1].type,'signup');
  assert.equal(JSON.stringify(receipt).includes(events[1][1].password),false);
});
