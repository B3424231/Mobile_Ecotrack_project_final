import { createClient } from 'npm:@supabase/supabase-js@2.112.4';
const headers = { 'Content-Type':'application/json','Access-Control-Allow-Origin':'*','Access-Control-Allow-Headers':'authorization, x-client-info, apikey, content-type','Cache-Control':'no-store' };
const reply = (status:number,body:unknown) => new Response(JSON.stringify(body),{status,headers});
Deno.serve(async request => {
 if(request.method==='OPTIONS')return new Response(null,{headers});
 if(request.method!=='POST')return reply(405,{error:'Method not allowed'});
 try {
  const url=Deno.env.get('SUPABASE_URL')!;
  const publicKey=Deno.env.get('SUPABASE_ANON_KEY')!;
  const authorization=request.headers.get('Authorization')||'';
  const caller=createClient(url,publicKey,{global:{headers:{Authorization:authorization}},auth:{persistSession:false,autoRefreshToken:false}});
  const identity=await caller.auth.getUser();
  if(identity.error||!identity.data.user)return reply(401,{error:'Sign in required'});
  const allowed=await caller.rpc('ecotrack_is_admin');
  if(allowed.error||allowed.data!==true)return reply(403,{error:'Administrator required'});
  const body=await request.text();if(body.length>10000)return reply(400,{error:'Invalid profile'});
 const {profile:p,operationId}=JSON.parse(body);
  if(!p||typeof operationId!=='string'||!/^desktop-[a-zA-Z0-9-]{8,90}$/.test(operationId)||typeof p.name!=='string'||!p.name.trim()||p.name.length>120
    ||typeof p.email!=='string'||!/^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(p.email)||typeof p.phone!=='string'||p.phone.replace(/\D/g,'').length<7
    ||p.password!==undefined)return reply(400,{error:'Update EcoTrack to register staff with an emailed temporary password. Name, email, phone and operation ID are required.'});
  const admin=createClient(url,Deno.env.get('SUPABASE_SERVICE_ROLE_KEY')!,{auth:{persistSession:false,autoRefreshToken:false}});
  const id='stf_'+operationId.slice(8),email=p.email.trim().toLowerCase();
  const deliver = async () => {
    const saved = await admin.from('staff').select('id,name,email,phone,role,status,room_id,assignment,onboarding_required,auth_user_id').eq('id',id).single();
    if (saved.error || !saved.data?.auth_user_id) return reply(503,{error:'Staff provisioning could not be confirmed. Retry this registration.'});
    const { auth_user_id: _subject, ...profile } = saved.data;
    if (!profile.onboarding_required) return reply(409,{error:'This staff account has already been activated.'});
    let emailSent = false;
    try {
      const mailer = createClient(url,publicKey,{auth:{persistSession:false,autoRefreshToken:false,detectSessionInUrl:false}});
      const account = await admin.auth.admin.getUserById(_subject);
      if (account.error || account.data.user?.email?.toLowerCase() !== email) return reply(200,{profile,emailSent});
      const sent = account.data.user.email_confirmed_at
        ? await mailer.auth.signInWithOtp({email,options:{shouldCreateUser:false}})
        : await mailer.auth.resend({type:'signup',email});
      emailSent = !sent.error;
    } catch (_) { /* The pending account can request a new code. */ }
    return reply(200,{profile,emailSent});
  };
  const prior=await admin.from('staff').select('id,name,email,phone,auth_user_id,onboarding_required').eq('id',id).maybeSingle();
  if(prior.error)return reply(503,{error:'Profile lookup failed'});
  if(prior.data){
    if(prior.data.email!==email||prior.data.name!==p.name.trim()||prior.data.phone!==p.phone.trim())return reply(409,{error:'Operation ID already used'});
    if(!prior.data.onboarding_required)return reply(409,{error:'This staff account is already active.'});
    if(prior.data.auth_user_id)return deliver();
  } else {
    const permitted=['role','building_name','floor_name','room_name','room_id','assignment','assignment_scope','assigned_floor_id','assigned_building_id'];
    const fields=Object.fromEntries(Object.entries(p).filter(([key])=>permitted.includes(key)));
    const created=await admin.from('staff').insert({id,...fields,name:p.name.trim(),email,phone:p.phone.trim(),status:'Offline',is_archived:false,onboarding_required:true,onboarding_created_by:identity.data.user.id,created:new Date().toISOString(),updated:new Date().toISOString()});
    if(created.error)return reply(409,{error:'Profile could not be created. Check duplicate email/phone and assignment.'});
  }
  // Auth requires a password at provisioning. The random placeholder is never issued;
  // the Auth-generated email OTP is the staff member's temporary password.
  const account=await admin.auth.admin.createUser({email,password:`${crypto.randomUUID()}!aA9`,email_confirm:false,app_metadata:{ecotrack_profile_id:id,ecotrack_account_type:'staff'}});
  if(account.error||!account.data.user){
    // Delete only this attempt's still-unlinked reservation. No existing user is reassigned.
    if (account.error?.status && account.error.status < 500 && account.error.status !== 429) {
      await admin.from('staff').delete().eq('id',id).is('auth_user_id',null);
    }
    return reply(409,{error:'Account provisioning failed; no account password was copied or issued. Retry or contact the administrator.'});
  }
  return deliver();
 }catch{return reply(400,{error:'Unable to provision staff account'});}
});
