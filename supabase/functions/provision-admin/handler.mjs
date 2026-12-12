// The database reserves membership and sets which Auth role may claim it.
const headers = {
  'Content-Type': 'application/json', 'Cache-Control': 'no-store',
  'Access-Control-Allow-Origin': '*',
  'Access-Control-Allow-Headers': 'authorization, x-client-info, apikey, content-type',
  'Access-Control-Allow-Methods': 'POST, OPTIONS'
};
const reply = (status, body, extra = {}) => new Response(JSON.stringify(body), { status, headers: { ...headers, ...extra } });
const validId = value => typeof value === 'string' && /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(value);

export function createRegistrationHandler({ createClient, env, crypto: cryptoImpl = globalThis.crypto }) {
  async function hash(value) {
    const bytes = await cryptoImpl.subtle.digest('SHA-256', new TextEncoder().encode(value));
    return Array.from(new Uint8Array(bytes), byte => byte.toString(16).padStart(2, '0')).join('');
  }
  return async request => {
    if (request.method === 'OPTIONS') return new Response(null, { headers });
    if (request.method !== 'POST') return reply(405, { error: 'Method not allowed' });
    try {
      const raw = await request.text();
      if (new TextEncoder().encode(raw).byteLength > 4096) return reply(400, { error: 'Invalid administrator profile' });
      let input;
      try { input = JSON.parse(raw); } catch (_) { return reply(400, { error: 'Invalid administrator profile' }); }
      const action = input?.action;
      const registering = action === 'register-workspace';
      const source = registering ? input?.registration : input?.profile;
      const username = typeof source?.username === 'string' ? source.username.trim() : '';
      const email = typeof source?.email === 'string' ? source.email.trim().toLowerCase() : '';
      const password = source?.password;
      if (!registering && !['resend', 'verify'].includes(action)) return reply(400, { error: 'Update EcoTrack to register with a workspace.' });
      if (email.length > 254 || !/^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(email)) return reply(400, { error: 'Valid email required' });
      if (action === 'verify' && !/^\d{6,10}$/.test(input.code || '')) return reply(400, { error: 'Enter the verification code from your email.' });
      if (registering && (username.length < 3 || username.length > 120 || typeof password !== 'string' || password.length < 8 || password.length > 1024)) {
        return reply(400, { error: 'Valid name, email and password required' });
      }
      const workspaceName = typeof source?.workspaceName === 'string' ? source.workspaceName.trim() : '';
      const inviteCode = typeof source?.inviteCode === 'string' ? source.inviteCode.trim().toLowerCase() : '';
      if (registering && (inviteCode ? workspaceName || !/^[a-f0-9]{64}$/.test(inviteCode) : workspaceName.length < 2 || workspaceName.length > 120)) {
        return reply(400, { error: 'Enter a workspace name or a valid administrator invitation code.' });
      }
      const url = env.get('SUPABASE_URL'), key = env.get('SUPABASE_SERVICE_ROLE_KEY');
      const anonKey = env.get('SUPABASE_ANON_KEY');
      if (!url || !key || !anonKey) return reply(503, { error: 'Administrator registration is temporarily unavailable' });
      const options = { auth: { persistSession: false, autoRefreshToken: false, detectSessionInUrl: false } };
      const admin = createClient(url, key, options);
      const verifier = createClient(url, anonKey, options);
      const sendCode = async () => {
        try {
          const { error } = await verifier.auth.resend({ type: 'signup', email });
          return !error;
        } catch (_) { return false; }
      };
      // The existing service-only counter permits 10 attempts per 15-minute window.
      // Counters contain only hashes, with separate namespaces from sign-in limits.
      const address = (request.headers.get('x-forwarded-for') || request.headers.get('cf-connecting-ip') || 'unknown').split(',')[0].trim().slice(0, 128);
      for (const scope of [`administrator-${action}:ip:${address}`, `administrator-${action}:email:${email}`]) {
        const limited = await admin.rpc('ecotrack_auth_attempt', { p_key: await hash(scope) });
        if (limited.error) return reply(503, { error: 'Registration is temporarily unavailable. Try again later.' });
        if (limited.data !== true) return reply(429, { error: 'Too many registration attempts. Wait before trying again.' }, { 'Retry-After': '900' });
      }
      if (!registering) {
        const { data: profile, error } = await admin.rpc('ecotrack_admin_verification_candidate', { p_email: email });
        if (error) return reply(503, { error: 'Email verification is temporarily unavailable.' });
        const invalid = { error: 'The verification code is invalid or expired.' };
        if (!profile?.auth_user_id || !profile.is_active || profile.is_archived) {
          return action === 'resend' ? reply(200, { accepted: true }) : reply(400, invalid);
        }
        const identity = await admin.auth.admin.getUserById(profile.auth_user_id);
        if (identity.error) return reply(503, { error: 'Email verification is temporarily unavailable.' });
        if (identity.data.user?.app_metadata?.ecotrack_verify_email !== true) {
          return action === 'resend' ? reply(200, { accepted: true }) : reply(400, invalid);
        }
        if (action === 'resend') {
          if (identity.data.user.email_confirmed_at || await sendCode()) return reply(200, { accepted: true });
          return reply(503, { error: 'Verification email could not be sent. Wait before trying again.' });
        }
        const verified = await verifier.auth.verifyOtp({ email, token: input.code, type: 'email' });
        if (verified.error || verified.data.user?.id !== profile.auth_user_id || !verified.data.user.email_confirmed_at || !verified.data.session) return reply(400, invalid);
        await verifier.auth.signOut({ scope: 'local' }).catch(() => {});
        return reply(200, { verified: true });
      }
      const id = 'admin_' + cryptoImpl.randomUUID().replace(/-/g, '');
      const reservation = await admin.rpc('ecotrack_reserve_workspace_admin', {
        p_id: id, p_username: username, p_email: email, p_workspace_name: workspaceName || null,
        p_invitation_hash: inviteCode ? await hash(inviteCode) : null
      });
      if (reservation.error?.code === '22023') return reply(400, { error: 'The workspace name or invitation is invalid. Invitations expire after 48 hours.' });
      if (reservation.error?.code === '23505') return reply(409, { error: 'This email is already registered or has a pending registration. Try signing in or verifying your email.' });
      const role = reservation.data?.role;
      if (reservation.error || !['authenticated', 'ecotrack_workspace_admin'].includes(role)) return reply(503, { error: 'Workspace registration is temporarily unavailable.' });
      let created;
      try {
        created = await admin.auth.admin.createUser({ email, password, role, email_confirm: false,
          app_metadata: { ecotrack_profile_id: id, ecotrack_account_type: 'workspace-admin', ecotrack_verify_email: true } });
      } catch (_) {
        return reply(503, { error: 'Account creation could not be confirmed. Try signing in before submitting again.' });
      }
      if (created.error) {
        if (!created.error.status || created.error.status >= 500) return reply(503, { error: 'Account creation could not be confirmed. Try signing in before submitting again.' });
        // Delete only the just-inserted profile if it is still unlinked, after a
        // definite Auth rejection. An uncertain response may follow a committed write.
        const cleanup = await admin.rpc('ecotrack_cancel_workspace_admin', { p_id: id });
        if (cleanup.error) return reply(503, { error: 'Account creation could not be confirmed. Check the account before retrying.' });
        return reply(409, { error: 'Administrator credentials could not be created. Check whether the email is already registered.' });
      }
      if (!validId(created.data?.user?.id)) return reply(503, { error: 'Account creation could not be confirmed. Check the account before retrying.' });
      return reply(200, { adminId: id, authUserId: created.data.user.id, verificationRequired: true, emailSent: await sendCode() });
    } catch (_) {
      return reply(503, { error: 'Administrator registration could not be confirmed. Check your connection and account before retrying.' });
    }
  };
}
