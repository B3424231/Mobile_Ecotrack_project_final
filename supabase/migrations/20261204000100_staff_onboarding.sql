begin;

alter table public.staff add column if not exists onboarding_required boolean not null default false;
alter table public.staff add column if not exists onboarding_created_by uuid;
grant select (onboarding_required) on public.staff to authenticated;

create or replace function public.ecotrack_staff_id() returns text
language sql stable security definer set search_path = '' as $$
 select s.id::text from public.staff s where s.auth_user_id = auth.uid()
 and not s.is_archived and not s.force_logout and not s.onboarding_required
 and public.ecotrack_session_valid(s.auth_valid_after)
 and lower(coalesce(s.status,'')) not in ('archived','deactivated','disabled') limit 1;
$$;

create or replace function public.ecotrack_complete_staff_onboarding(p_subject uuid) returns boolean
language sql security definer set search_path = '' as $$
 with completed as (
   update public.staff s set onboarding_required = false, auth_valid_after = clock_timestamp(), updated = clock_timestamp()
   where s.auth_user_id = p_subject and s.onboarding_required and not s.is_archived
     and lower(coalesce(s.status,'')) not in ('archived','deactivated','disabled')
     and exists (select 1 from auth.users u where u.id = p_subject and u.email_confirmed_at is not null)
   returning 1
 ) select exists (select 1 from completed);
$$;
revoke all on function public.ecotrack_complete_staff_onboarding(uuid) from public, anon, authenticated;
grant execute on function public.ecotrack_complete_staff_onboarding(uuid) to service_role;

commit;
