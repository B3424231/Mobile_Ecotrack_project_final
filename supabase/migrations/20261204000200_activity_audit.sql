begin;

create schema if not exists ecotrack_private;
create table ecotrack_private.activity_audit (
  id uuid primary key default gen_random_uuid(),
  occurred_at timestamptz not null default clock_timestamp(),
  actor_id uuid,
  actor_role text not null,
  module text not null,
  action text not null,
  record_id text,
  description text not null,
  status text,
  notification_event_key text
);
alter table ecotrack_private.activity_audit enable row level security;
revoke all on ecotrack_private.activity_audit from public, anon, authenticated, service_role;
create index activity_audit_recent on ecotrack_private.activity_audit (occurred_at desc, id desc);

create function ecotrack_private.record_application_activity() returns trigger
language plpgsql security definer set search_path = '' as $$
declare
  before_row jsonb := case when tg_op <> 'INSERT' then to_jsonb(old) end;
  row_data jsonb := case when tg_op = 'DELETE' then to_jsonb(old) else to_jsonb(new) end;
  meaningful text[] := string_to_array(tg_argv[1], ',');
  actor uuid := auth.uid();
  role_label text;
  activity text := lower(tg_op);
  target text := row_data->>'id';
  result_status text;
  event_key text;
begin
  if tg_op = 'UPDATE' and not exists (
    select 1 from unnest(meaningful) as k(field) where row_data->field is distinct from before_row->field
  ) then return null; end if;

  if tg_argv[0] = 'Notifications' then
    event_key := nullif(row_data->>'event_key', '');
    if event_key is null or tg_op = 'DELETE' then return null; end if;
    activity := case when tg_op = 'INSERT' then 'notification created' else 'notification updated' end;
    target := coalesce(row_data->>'related_report_id', row_data->>'report_id', row_data->'schedule_event'->>'id', target);
    result_status := row_data->'schedule_event'->>'status';
  elsif tg_table_name = 'staff' then
    if tg_op = 'INSERT' and actor is null then actor := nullif(row_data->>'onboarding_created_by', '')::uuid; end if;
    if tg_op = 'UPDATE' and row_data->>'onboarding_required' = 'false' and before_row->>'onboarding_required' = 'true' then
      activity := 'activate account';
      actor := (row_data->>'auth_user_id')::uuid;
    end if;
    result_status := case when row_data->>'is_archived' = 'true' then 'Archived'
      when row_data->>'onboarding_required' = 'true' then 'Activation pending' else row_data->>'status' end;
  elsif tg_table_name in ('maintenance_reports', 'ac_command_schedule_runs') then
    result_status := left(row_data->>'status', 80);
  end if;

  role_label := case
    when exists (select 1 from public.administrators a where a.auth_user_id = actor) then 'Administrator'
    when exists (select 1 from public.staff s where s.auth_user_id = actor) then 'Staff'
    when actor is null then 'System'
    else 'Account'
  end;
  insert into ecotrack_private.activity_audit(actor_id, actor_role, module, action, record_id, description, status, notification_event_key)
    values (actor, role_label, tg_argv[0], activity, target, tg_argv[0] || ' · ' || activity, result_status, event_key);
  return null;
end;
$$;
revoke all on function ecotrack_private.record_application_activity() from public, anon, authenticated, service_role;

do $$
declare item record;
begin
  for item in select * from (values
    ('staff','Staff','name,email,phone,role,is_archived,force_logout,assignment,assignment_scope,assigned_floor_id,assigned_building_id,room_id,onboarding_required'),
    ('administrators','Accounts','username,email,phone,is_archived,is_active'),
    ('maintenance_reports','Maintenance','status,staff_id,title,description,notes,due_date,parent_report_id,verification_remarks'),
    ('rules','Rules','name,type,enabled,condition,metric,operator,threshold,value,unit,duration,duration_minutes,scope,room_id,building_id,floor_id,start_date,end_date,start_time,end_time'),
    ('rule_nodes','Rules','rule_id,node_id'),
    ('ac_command_schedules','Schedules','name,enabled,action,node_id,aircon_id,local_time,weekdays,intent,archived_at'),
    ('ac_command_schedule_runs','Schedules','status,reason,command_id'),
    ('nodes','Device registry','name,device_id,room_id,device_role,is_archived'),
    ('aircons','Air conditioners','name,room_id,assigned_node_id,desired_state,command_id'),
    ('notifications','Notifications','event_key,schedule_event'),
    ('mobile_notifications','Notifications','event_key')
  ) as args(table_name,module,fields) loop
    if to_regclass('public.' || item.table_name) is not null then
      execute format('create trigger ecotrack_activity_audit after insert or update or delete on public.%I for each row execute function ecotrack_private.record_application_activity(%L,%L)', item.table_name,item.module,item.fields);
    end if;
  end loop;
end $$;

create function public.ecotrack_list_activity(p_query text default null, p_module text default null, p_before timestamptz default null, p_before_id uuid default null)
returns table(id uuid, occurred_at timestamptz, actor_id uuid, actor_role text, module text, action text, record_id text, description text, status text, notification_event_key text)
language plpgsql stable security definer set search_path = '' as $$
declare query_text text := lower(left(btrim(coalesce(p_query, '')), 120));
begin
  if not public.ecotrack_is_admin() then raise exception 'Administrator required' using errcode = '42501'; end if;
  return query
    with all_events as (
      select a.* from ecotrack_private.activity_audit a
      union all
      select l.id, l.created_at, u.id,
        case when admin_profile.auth_user_id is not null then 'Administrator' else 'Staff' end,
        'Authentication', l.payload->>'action', u.id::text,
        case l.payload->>'action'
          when 'login' then 'Sign-in recorded by Supabase Auth'
          when 'logout' then 'Sign-out recorded by Supabase Auth'
          when 'user_signedup' then 'Registration recorded by Supabase Auth'
          when 'user_updated_password' then 'Password updated'
          else 'Email confirmation requested'
        end,
        null::text, null::text
      from auth.audit_log_entries l
      join auth.users u on u.id::text = coalesce(l.payload->>'actor_id', l.payload->>'user_id')
      left join public.administrators admin_profile on admin_profile.auth_user_id = u.id
      left join public.staff staff_profile on staff_profile.auth_user_id = u.id
      where (admin_profile.auth_user_id is not null or staff_profile.auth_user_id is not null)
        and l.payload->>'action' in ('login','logout','user_signedup','user_updated_password','user_confirmation_requested')
    )
    select e.* from all_events e
    where (p_module is null or e.module = p_module)
      and (p_before is null or (e.occurred_at,e.id) < (p_before,p_before_id))
      and (query_text = '' or strpos(lower(concat_ws(' ',e.actor_id,e.actor_role,e.module,e.action,e.record_id,e.description,e.status,e.notification_event_key)),query_text) > 0)
    order by e.occurred_at desc,e.id desc limit 51;
end;
$$;
revoke all on function public.ecotrack_list_activity(text,text,timestamptz,uuid) from public, anon;
grant execute on function public.ecotrack_list_activity(text,text,timestamptz,uuid) to authenticated;

commit;
