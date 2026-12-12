import { createClient } from 'npm:@supabase/supabase-js@2.112.4';

const headers = {
  'Content-Type': 'application/json', 'Cache-Control': 'no-store',
  'Access-Control-Allow-Origin': '*',
  'Access-Control-Allow-Headers': 'authorization, x-client-info, apikey, content-type',
  'Access-Control-Allow-Methods': 'POST, OPTIONS',
};
const reply = (status: number, body: object) => new Response(JSON.stringify(body), { status, headers });
const unavailable = () => reply(503, { error: 'Activation is temporarily unavailable. Try again later.' });
const invalid = () => reply(400, { error: 'The temporary password is invalid or expired. Request a new one and try again.' });
const options = { auth: { persistSession: false, autoRefreshToken: false, detectSessionInUrl: false } };

Deno.serve(async request => {
  if (request.method === 'OPTIONS') return new Response(null, { headers });
  if (request.method !== 'POST') return reply(405, { error: 'Method not allowed' });
  try {
    const raw = await request.text();
    if (new TextEncoder().encode(raw).byteLength > 8192) return reply(400, { error: 'Invalid activation request.' });
    let input;
    try { input = JSON.parse(raw); } catch { return reply(400, { error: 'Invalid activation request.' }); }
    const email = typeof input?.email === 'string' ? input.email.trim().toLowerCase() : '';
    const { action, code, password } = input || {};
    if (email.length > 254 || !/^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(email) || !['request', 'activate'].includes(action)) {
      return reply(400, { error: 'Enter the email address on your staff account.' });
    }
    if (action === 'activate' && (typeof code !== 'string' || !/^\d{6,10}$/.test(code) || typeof password !== 'string'
      || password.length < 8 || password.length > 1024 || password === code)) {
      return reply(400, { error: 'Enter the emailed temporary password and a different new password of at least 8 characters.' });
    }
    const url = Deno.env.get('SUPABASE_URL');
    const anonKey = Deno.env.get('SUPABASE_ANON_KEY');
    const serviceKey = Deno.env.get('SUPABASE_SERVICE_ROLE_KEY');
    if (!url || !anonKey || !serviceKey) return unavailable();
    const admin = createClient(url, serviceKey, options);
    const verifier = createClient(url, anonKey, options);
    const address = (request.headers.get('x-forwarded-for') || 'unknown').split(',')[0].trim().slice(0,128);
    for (const scope of [`staff-${action}:ip:${address}`, `staff-${action}:email:${email}`]) {
      const bytes = await crypto.subtle.digest('SHA-256', new TextEncoder().encode(scope));
      const key = Array.from(new Uint8Array(bytes), b => b.toString(16).padStart(2, '0')).join('');
      const limited = await admin.rpc('ecotrack_auth_attempt', { p_key: key });
      if (limited.error) return unavailable();
      if (limited.data !== true) return reply(429, { error: 'Too many attempts. Wait before trying again.' });
    }
    const { data: staff, error } = await admin.from('staff').select('auth_user_id,status,is_archived,onboarding_required').eq('email', email).maybeSingle();
    if (error) return unavailable();
    const pending = staff?.auth_user_id && staff.onboarding_required && !staff.is_archived
      && !['archived','deactivated','disabled'].includes(String(staff.status).toLowerCase());
    if (action === 'request') {
      if (pending) {
        const account = await admin.auth.admin.getUserById(staff.auth_user_id);
        if (account.error || account.data.user?.email?.toLowerCase() !== email) return unavailable();
        const sent = account.data.user.email_confirmed_at
          ? await verifier.auth.signInWithOtp({ email, options: { shouldCreateUser: false } })
          : await verifier.auth.resend({ type: 'signup', email });
        if (sent.error) return unavailable();
      }
      return reply(200, { accepted: true });
    }
    if (!pending) return invalid();
    const verified = await verifier.auth.verifyOtp({ email, token: code, type: 'email' });
    if (verified.error || !verified.data.session || verified.data.user?.id !== staff.auth_user_id || !verified.data.user.email_confirmed_at) return invalid();
    try {
      const updated = await verifier.auth.updateUser({ password });
      if (updated.error || updated.data.user?.id !== staff.auth_user_id) {
        return reply(400, { error: 'The password could not be saved. Request a new temporary password and try again.' });
      }
      const completed = await admin.rpc('ecotrack_complete_staff_onboarding', { p_subject: staff.auth_user_id });
      if (completed.error || completed.data !== true) return unavailable();
      return reply(200, { activated: true });
    } finally {
      await verifier.auth.signOut({ scope: 'local' }).catch(() => {});
    }
  } catch { return unavailable(); }
});
