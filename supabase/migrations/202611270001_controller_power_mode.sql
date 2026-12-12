-- Queue a connected-standby command without changing the node's saved schedule.
create or replace function public.ecotrack_controller_power_mode(
  p_node_id text, p_mode text, p_request_id uuid
) returns jsonb
language plpgsql security definer set search_path = public, pg_temp as $$
declare
  command public.ecotrack_device_commands;
  body jsonb := jsonb_build_object('device_power_mode', p_mode);
begin
  if auth.uid() is null or not public.ecotrack_is_admin() then
    raise exception 'Administrator required' using errcode = '42501';
  end if;
  if p_request_id is null or p_mode is null or p_mode not in ('standby', 'awake', 'schedule') then
    raise exception 'Invalid device power mode';
  end if;
  perform 1 from public.nodes where id = p_node_id for update;
  if not found then raise exception 'Unknown controller'; end if;
  select * into command from public.ecotrack_device_commands where id = p_request_id;
  if found then
    if command.node_id <> p_node_id or command.kind <> 'configure' or command.payload <> body
       or command.created_by is distinct from auth.uid() then raise exception 'Request ID conflict'; end if;
    return to_jsonb(command);
  end if;
  perform 1 from public.ecotrack_device_state
    where node_id = p_node_id and last_seen >= now() - interval '45 seconds'
      and applied_config->>'device_power_mode' in ('awake','standby');
  if not found then raise exception 'Controller unavailable or running incompatible firmware'; end if;
  update public.ecotrack_device_commands set status = 'superseded',
    result = jsonb_build_object('error','Replaced by newer power mode')
    where node_id = p_node_id and kind = 'configure' and payload ? 'device_power_mode' and status = 'queued';
  insert into public.ecotrack_device_commands(id,node_id,kind,payload,created_by,expires_at)
    values(p_request_id,p_node_id,'configure',body,auth.uid(),now()+interval '30 seconds')
    returning * into command;
  return to_jsonb(command);
end;
$$;
revoke all on function public.ecotrack_controller_power_mode(text,text,uuid) from public,anon;
grant execute on function public.ecotrack_controller_power_mode(text,text,uuid) to authenticated;
