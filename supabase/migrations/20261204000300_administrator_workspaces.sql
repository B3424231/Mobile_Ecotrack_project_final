begin;

create role ecotrack_workspace_admin nologin noinherit nobypassrls;
grant ecotrack_workspace_admin to authenticator;
grant usage on schema public to ecotrack_workspace_admin;

create table ecotrack_private.workspaces (
  id uuid primary key default gen_random_uuid(),
  name text not null check (length(btrim(name)) between 2 and 120),
  is_campus boolean not null default false
);
insert into ecotrack_private.workspaces(id,name,is_campus)
values ('00000000-0000-4000-8000-000000000001','Existing campus',true);

create table ecotrack_private.administrator_workspace_invites (
  code_hash text primary key,
  workspace_id uuid not null references ecotrack_private.workspaces,
  email text not null,
  invited_by uuid not null references auth.users on delete cascade,
  expires_at timestamptz not null,
  accepted_at timestamptz
);
create table ecotrack_private.workspace_administrators (
  id text primary key,
  workspace_id uuid not null references ecotrack_private.workspaces,
  username text not null,
  registration_email text not null unique,
  reserved_at timestamptz not null default clock_timestamp(),
  auth_user_id uuid unique references auth.users on delete cascade,
  invitation_hash text references ecotrack_private.administrator_workspace_invites on delete set null,
  is_active boolean not null default true
);
alter table ecotrack_private.workspaces enable row level security;
alter table ecotrack_private.administrator_workspace_invites enable row level security;
alter table ecotrack_private.workspace_administrators enable row level security;
revoke all on ecotrack_private.workspaces, ecotrack_private.administrator_workspace_invites,
  ecotrack_private.workspace_administrators from public, anon, authenticated, service_role;

create function ecotrack_private.active_administrator_workspace(p_subject uuid) returns uuid
language sql stable security definer set search_path='' as $$
  select coalesce(
    (select a.workspace_id from ecotrack_private.workspace_administrators a
     where a.auth_user_id=p_subject and a.is_active),
    (select '00000000-0000-4000-8000-000000000001'::uuid from public.administrators a
     where a.auth_user_id=p_subject and a.is_active and not a.is_archived)
  )
$$;
revoke all on function ecotrack_private.active_administrator_workspace(uuid) from public, anon, authenticated, service_role;

create or replace function public.ecotrack_is_admin() returns boolean
language sql stable security definer set search_path='' as $$
  select exists (
    select 1 from public.administrators a join auth.users u on u.id=a.auth_user_id
    where a.auth_user_id=auth.uid() and not a.is_archived and a.is_active
      and public.ecotrack_session_valid(a.auth_valid_after)
      and ((u.raw_app_meta_data->>'ecotrack_account_type') is distinct from 'workspace-admin'
        or u.email_confirmed_at is not null)
  )
$$;

create function public.ecotrack_workspace_profile() returns jsonb
language plpgsql stable security definer set search_path='' as $$
declare
  profile jsonb;
  workspace ecotrack_private.workspaces%rowtype;
begin
  if not public.ecotrack_session_valid('-infinity') then
    raise exception 'Active administrator session required' using errcode='42501';
  end if;
  select * into workspace from ecotrack_private.workspaces
    where id=ecotrack_private.active_administrator_workspace(auth.uid());
  if workspace.is_campus and public.ecotrack_is_admin() then
    profile:=public.ecotrack_my_profile();
  elsif workspace.is_campus=false then
    select jsonb_build_object('id',a.id,'authUserId',u.id,'name',a.username,'email',u.email,
      'role','Facility Administrator','userType','admin')
    into profile
    from ecotrack_private.workspace_administrators a join auth.users u on u.id=a.auth_user_id
    where a.auth_user_id=auth.uid() and a.workspace_id=workspace.id and a.is_active
      and u.email_confirmed_at is not null and u.role='ecotrack_workspace_admin';
  end if;
  if profile is null then raise exception 'Active administrator account required' using errcode='42501'; end if;
  return profile || jsonb_build_object('workspaceId',workspace.id,'workspaceName',workspace.name,
    'isolatedWorkspace',not workspace.is_campus);
end $$;
revoke all on function public.ecotrack_workspace_profile() from public, anon;
grant execute on function public.ecotrack_workspace_profile() to authenticated, ecotrack_workspace_admin;

create function public.ecotrack_create_workspace_invite(p_email text) returns text
language plpgsql security definer set search_path='' as $$
declare
  profile jsonb:=public.ecotrack_workspace_profile();
  normalized_email text:=lower(btrim(p_email));
  code text:=replace(gen_random_uuid()::text,'-','') || replace(gen_random_uuid()::text,'-','');
begin
  if not exists(select 1 from auth.users where id=auth.uid() and email_confirmed_at is not null) then
    raise exception 'Verify your email before inviting an administrator' using errcode='42501';
  end if;
  if normalized_email is null or length(normalized_email)>254 or normalized_email !~ '^[^[:space:]@]+@[^[:space:]@]+\.[^[:space:]@]+$' then
    raise exception 'Enter a valid email address' using errcode='22023';
  end if;
  insert into ecotrack_private.administrator_workspace_invites(code_hash,workspace_id,email,invited_by,expires_at)
    values (encode(sha256(convert_to(code,'UTF8')),'hex'),(profile->>'workspaceId')::uuid,normalized_email,auth.uid(),now()+interval '48 hours');
  return code;
end $$;
revoke all on function public.ecotrack_create_workspace_invite(text) from public, anon;
grant execute on function public.ecotrack_create_workspace_invite(text) to authenticated, ecotrack_workspace_admin;

create function public.ecotrack_reserve_workspace_admin(
  p_id text,p_username text,p_email text,p_workspace_name text,p_invitation_hash text
) returns jsonb language plpgsql security definer set search_path='' as $$
declare
  workspace ecotrack_private.workspaces%rowtype;
  invitation ecotrack_private.administrator_workspace_invites%rowtype;
  abandoned_workspace uuid;
begin
  if p_id !~ '^admin_[a-f0-9]{32}$' or length(btrim(p_username)) not between 3 and 120
    or p_email is null or p_email<>lower(btrim(p_email))
    or (p_workspace_name is null)=(p_invitation_hash is null) then
    raise exception 'Invalid registration details' using errcode='22023';
  end if;
  delete from ecotrack_private.workspace_administrators where registration_email=p_email and auth_user_id is null
    and reserved_at < clock_timestamp()-interval '15 minutes' returning workspace_id into abandoned_workspace;
  delete from ecotrack_private.workspaces w where w.id=abandoned_workspace and not w.is_campus
    and not exists(select 1 from ecotrack_private.workspace_administrators a where a.workspace_id=w.id)
    and not exists(select 1 from ecotrack_private.administrator_workspace_invites i where i.workspace_id=w.id);

  if p_invitation_hash is not null then
    select * into invitation from ecotrack_private.administrator_workspace_invites i
      where i.code_hash=p_invitation_hash and i.email=p_email and i.expires_at>clock_timestamp()
        and i.accepted_at is null for update;
    if not found or ecotrack_private.active_administrator_workspace(invitation.invited_by) is distinct from invitation.workspace_id then
      raise exception 'Invitation is invalid or expired' using errcode='22023';
    end if;
    select * into workspace from ecotrack_private.workspaces where id=invitation.workspace_id;
  else
    insert into ecotrack_private.workspaces(name) values (btrim(p_workspace_name)) returning * into workspace;
  end if;
  if exists(select 1 from auth.users where lower(email)=p_email) then
    raise exception 'Account already exists' using errcode='23505';
  end if;
  insert into ecotrack_private.workspace_administrators(id,workspace_id,username,registration_email,invitation_hash)
    values(p_id,workspace.id,btrim(p_username),p_email,invitation.code_hash);
  return jsonb_build_object('role',case when workspace.is_campus then 'authenticated' else 'ecotrack_workspace_admin' end);
end $$;
revoke all on function public.ecotrack_reserve_workspace_admin(text,text,text,text,text) from public, anon, authenticated;
grant execute on function public.ecotrack_reserve_workspace_admin(text,text,text,text,text) to service_role;

create function public.ecotrack_cancel_workspace_admin(p_id text) returns void
language plpgsql security definer set search_path='' as $$
declare
  abandoned_workspace uuid;
begin
  delete from ecotrack_private.workspace_administrators where id=p_id and auth_user_id is null
    returning workspace_id into abandoned_workspace;
  delete from ecotrack_private.workspaces w where w.id=abandoned_workspace and not w.is_campus
    and not exists(select 1 from ecotrack_private.workspace_administrators a where a.workspace_id=w.id)
    and not exists(select 1 from ecotrack_private.administrator_workspace_invites i where i.workspace_id=w.id);
end $$;
revoke all on function public.ecotrack_cancel_workspace_admin(text) from public, anon, authenticated;
grant execute on function public.ecotrack_cancel_workspace_admin(text) to service_role;

create function public.ecotrack_admin_verification_candidate(p_email text) returns jsonb
language sql stable security definer set search_path='' as $$
  select coalesce(
    (select jsonb_build_object('auth_user_id',u.id,'is_active',a.is_active,'is_archived',false)
     from ecotrack_private.workspace_administrators a join auth.users u on u.id=a.auth_user_id
     where lower(u.email)=p_email),
    (select jsonb_build_object('auth_user_id',a.auth_user_id,'is_active',a.is_active,'is_archived',a.is_archived)
     from public.administrators a where lower(a.email)=p_email)
  )
$$;
revoke all on function public.ecotrack_admin_verification_candidate(text) from public, anon, authenticated;
grant execute on function public.ecotrack_admin_verification_candidate(text) to service_role;

-- GoTrue sets the actual Auth role and trusted metadata before this deferred trigger runs.
create or replace function public.ecotrack_on_auth_user_created() returns trigger
language plpgsql security definer set search_path='' as $$
declare
  subject auth.users%rowtype;
  pending ecotrack_private.workspace_administrators%rowtype;
  workspace ecotrack_private.workspaces%rowtype;
  invitation ecotrack_private.administrator_workspace_invites%rowtype;
  profile_id text;
  account_type text;
begin
  select * into subject from auth.users where id=new.id;
  if not found then return new; end if;
  profile_id:=subject.raw_app_meta_data->>'ecotrack_profile_id';
  account_type:=subject.raw_app_meta_data->>'ecotrack_account_type';
  if account_type='workspace-admin' then
    select * into pending from ecotrack_private.workspace_administrators
      where id=profile_id and registration_email=lower(subject.email) and auth_user_id is null for update;
    if not found then raise exception 'Administrator workspace reservation required'; end if;
    select * into workspace from ecotrack_private.workspaces where id=pending.workspace_id;
    if subject.role is distinct from (case when workspace.is_campus then 'authenticated' else 'ecotrack_workspace_admin' end) then
      raise exception 'Invalid administrator workspace role';
    end if;
    if pending.invitation_hash is not null then
      update ecotrack_private.administrator_workspace_invites set accepted_at=clock_timestamp()
        where code_hash=pending.invitation_hash and workspace_id=workspace.id and email=lower(subject.email)
          and accepted_at is null and expires_at>clock_timestamp()
          and ecotrack_private.active_administrator_workspace(invited_by)=workspace.id
        returning * into invitation;
      if not found then raise exception 'Invitation is invalid or expired'; end if;
    end if;
    if workspace.is_campus then
      if invitation.code_hash is null then raise exception 'Campus invitation required'; end if;
      insert into public.administrators(id,username,email,auth_user_id,role,is_active,is_archived,created,updated)
        values(profile_id,pending.username,lower(subject.email),subject.id,'admin',true,false,now(),now());
      delete from ecotrack_private.workspace_administrators where id=profile_id;
    else
      update ecotrack_private.workspace_administrators set auth_user_id=subject.id where id=profile_id;
    end if;
    return new;
  end if;
  if subject.role='ecotrack_workspace_admin' then raise exception 'Administrator workspace reservation required'; end if;
  if profile_id is not null then
    if account_type='admin' and (subject.raw_app_meta_data->>'ecotrack_verify_email') is distinct from 'true' then
      update public.administrators set auth_user_id=new.id where id=profile_id and auth_user_id is null and lower(email)=lower(subject.email);
    elsif account_type='staff' then
      update public.staff set auth_user_id=new.id where id=profile_id and auth_user_id is null and lower(email)=lower(subject.email);
    else raise exception 'Invalid provisioned profile type or desktop version'; end if;
    if not found then raise exception 'Provisioned profile could not be linked'; end if;
  else
    if length(btrim(coalesce(new.raw_user_meta_data->>'full_name',''))) not between 1 and 120
    or length(regexp_replace(coalesce(new.raw_user_meta_data->>'phone',''),'[^0-9]','','g')) not between 7 and 15 then
      raise exception 'A valid name and phone are required for registration';
    end if;
    if exists(select 1 from public.administrators where lower(email)=lower(new.email)) then raise exception 'Account already exists'; end if;
    insert into public.staff(id,auth_user_id,name,email,phone,role,assignment,status,created,updated)
      values ('staff_'||replace(new.id::text,'-',''),new.id,btrim(new.raw_user_meta_data->>'full_name'),lower(new.email),
        new.raw_user_meta_data->>'phone','HVAC / Aircon Technician','Unassigned','Active',now(),now());
  end if;
  return new;
end $$;

-- Abort the rollout if the hosted catalog grants this role any existing campus data access.
do $$
begin
  if exists (
    select 1 from pg_class c join pg_namespace n on n.oid=c.relnamespace
    where n.nspname in ('public','storage','ecotrack_private') and c.relkind in ('r','p','v','m','f')
      and (has_any_column_privilege('ecotrack_workspace_admin',c.oid,'SELECT,INSERT,UPDATE,REFERENCES')
           or has_table_privilege('ecotrack_workspace_admin',c.oid,'DELETE,TRUNCATE,TRIGGER'))
  ) or exists (
    select 1 from pg_proc p join pg_namespace n on n.oid=p.pronamespace
    where n.nspname in ('public','storage','ecotrack_private') and p.prosecdef
      and p.oid not in ('public.ecotrack_workspace_profile()'::regprocedure,'public.ecotrack_create_workspace_invite(text)'::regprocedure)
      and has_function_privilege('ecotrack_workspace_admin',p.oid,'EXECUTE')
  ) then raise exception 'Unexpected campus privileges for workspace administrators'; end if;
end $$;

commit;
