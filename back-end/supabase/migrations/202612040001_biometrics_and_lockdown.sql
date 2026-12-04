-- Add biometric lockdown toggle on devices, member roles on access_users,
-- and per-device biometric template storage (max 5 slots: 0 = owner, 1..4 = member).
-- Apply after 202611160001_door_state_and_lock_command.sql.

alter table public.devices
    add column if not exists biometric_enabled boolean not null default true,
    add column if not exists biometric_updated_at timestamptz;

alter table public.access_users
    add column if not exists member_role text not null default 'member';

do $$
begin
    if not exists (
        select 1 from pg_constraint
         where conname = 'access_users_member_role_check'
           and conrelid = 'public.access_users'::regclass
    ) then
        alter table public.access_users
            add constraint access_users_member_role_check
            check (member_role in ('owner', 'member'));
    end if;
end;
$$;

create table if not exists public.biometric_templates (
    id uuid primary key default gen_random_uuid(),
    device_id uuid not null references public.devices(id) on delete cascade,
    user_id uuid not null references public.access_users(id) on delete cascade,
    slot_index smallint not null check (slot_index between 0 and 4),
    modality text not null check (modality in ('face', 'palm')),
    vector_dim integer not null check (vector_dim between 16 and 1024),
    vectors jsonb not null default '[]'::jsonb,
    sample_count integer not null default 0 check (sample_count between 0 and 5),
    source text not null default 'web' check (source in ('web', 'serial')),
    template_version bigint not null default 1,
    created_at timestamptz not null default now(),
    updated_at timestamptz not null default now(),
    unique (device_id, slot_index, modality),
    unique (device_id, user_id, modality)
);

create index if not exists idx_biometric_templates_device_slot
    on public.biometric_templates (device_id, slot_index);

alter table public.biometric_templates enable row level security;

revoke all on table public.biometric_templates from public, anon, authenticated;
grant select, insert, update, delete on table public.biometric_templates to service_role;

comment on column public.access_events.event_source is 'Biometric or trigger source reported by device, e.g. face or palm';
comment on column public.devices.biometric_enabled is 'False when remote Web lock disables local face/palm unlock until remote Web unlock is acknowledged';
