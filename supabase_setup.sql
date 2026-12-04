-- ============================================================================
-- Schema de autenticação na nuvem, perfis e amigos do GABCORD (Supabase PostgreSQL + RLS)
-- Cole este arquivo inteiro no SQL Editor do seu projeto Supabase e clique RUN.
-- Depois, defina o dono do app (o e-mail não fica no repositório):
--   insert into private.app_owners(email) values ('seu-email@exemplo.com');
--   update public.profiles set handle = handle;
-- ============================================================================

create table if not exists public.profiles (
    id uuid primary key references auth.users(id) on delete cascade,
    handle text unique not null,
    display_name text not null default 'Jogador',
    accent_color integer not null default 5793266, -- 0x5865F2
    banner_color integer not null default 5793266,
    custom_status text not null default '',
    bio text not null default '',
    avatar_hash text not null default '',
    banner_hash text not null default '',
    is_app_owner boolean not null default false,
    last_seen_at timestamptz not null default now(),
    created_at timestamptz not null default now()
);

create table if not exists public.friendships (
    id bigint generated always as identity primary key,
    requester_id uuid not null references public.profiles(id) on delete cascade,
    addressee_id uuid not null references public.profiles(id) on delete cascade,
    status text not null check (status in ('pending', 'accepted')),
    created_at timestamptz not null default now(),
    unique (requester_id, addressee_id),
    check (requester_id <> addressee_id)
);

-- Dono do app: definido numa tabela privada (fora do código público e fora da API)
create schema if not exists private;
revoke all on schema private from public, anon, authenticated;

create table if not exists private.app_owners (email text primary key);
revoke all on private.app_owners from public, anon, authenticated;
-- O e-mail do dono é inserido à parte (não fica no repositório):
--   insert into private.app_owners(email) values ('seu-email@exemplo.com');

create or replace function public.is_gabcord_owner(p_uid uuid)
returns boolean language sql stable security definer set search_path = public as $$
    select exists (
        select 1 from auth.users u
        join private.app_owners o on o.email = lower(u.email)
        where u.id = p_uid and u.email_confirmed_at is not null
    );
$$;
revoke all on function public.is_gabcord_owner(uuid) from public, anon, authenticated;

create or replace function public.enforce_gabcord_owner()
returns trigger language plpgsql security definer set search_path = public as $$
begin
    new.handle := left(regexp_replace(trim(new.handle), '[^A-Za-z0-9_.-]', '', 'g'), 24);
    if length(new.handle) < 3 then
        new.handle := 'user_' || substr(replace(new.id::text, '-', ''), 1, 8);
    end if;
    new.is_app_owner := public.is_gabcord_owner(new.id);
    return new;
end;
$$;

create or replace function public.handle_new_gabcord_user()
returns trigger language plpgsql security definer set search_path = public as $$
declare
    raw_handle text;
    base_handle text;
    final_handle text;
    raw_name text;
    suffix integer := 0;
begin
    raw_handle := coalesce(new.raw_user_meta_data->>'handle', 'user_' || substr(replace(new.id::text, '-', ''), 1, 8));
    base_handle := regexp_replace(raw_handle, '[^A-Za-z0-9_.-]', '', 'g');
    if length(base_handle) < 3 then base_handle := 'user'; end if;
    base_handle := left(base_handle, 18);
    final_handle := base_handle;
    while exists (select 1 from public.profiles where lower(handle) = lower(final_handle)) loop
        suffix := suffix + 1;
        final_handle := base_handle || suffix::text;
    end loop;
    raw_name := coalesce(
        nullif(trim(new.raw_user_meta_data->>'display_name'), ''),
        nullif(trim(new.raw_user_meta_data->>'full_name'), ''),
        nullif(trim(new.raw_user_meta_data->>'name'), ''),
        final_handle);
    insert into public.profiles (id, handle, display_name)
    values (new.id, final_handle, left(raw_name, 32))
    on conflict (id) do nothing;
    return new;
end;
$$;

-- Normaliza o handle e marca o dono em todo insert/update
drop trigger if exists trg_enforce_gabcord_owner on public.profiles;
create trigger trg_enforce_gabcord_owner
before insert or update on public.profiles
for each row execute function public.enforce_gabcord_owner();

drop trigger if exists on_auth_user_created_gabcord on auth.users;
create trigger on_auth_user_created_gabcord
after insert on auth.users
for each row execute function public.handle_new_gabcord_user();

-- Achar amigo pelo e-mail sem expor a lista de e-mails
create or replace function public.find_profile_by_email(p_email text)
returns table (id uuid, handle text, display_name text)
language sql stable security definer set search_path = public as $$
    select p.id, p.handle, p.display_name
    from public.profiles p join auth.users u on u.id = p.id
    where auth.uid() is not null and lower(u.email) = lower(trim(p_email))
    limit 1;
$$;
revoke all on function public.find_profile_by_email(text) from public, anon;
grant execute on function public.find_profile_by_email(text) to authenticated;

-- @ aceita maiúsculas (ex.: @GabrielDVD), mas é único e buscado sem diferenciar maiúsculas/minúsculas
create unique index if not exists profiles_handle_lower_key on public.profiles (lower(handle));

create or replace function public.find_profile_by_handle(p_handle text)
returns table (id uuid, handle text, display_name text)
language sql stable security definer set search_path = public as $$
    select p.id, p.handle, p.display_name from public.profiles p
    where auth.uid() is not null and lower(p.handle) = lower(trim(leading '@' from trim(p_handle)))
    limit 1;
$$;
revoke all on function public.find_profile_by_handle(text) from public, anon;
grant execute on function public.find_profile_by_handle(text) to authenticated;

-- Row Level Security (RLS): cada usuário só edita o próprio perfil e gerencia suas amizades
alter table public.profiles enable row level security;
alter table public.friendships enable row level security;

drop policy if exists "profiles_read_authenticated" on public.profiles;
create policy "profiles_read_authenticated"
on public.profiles for select
to authenticated
using (true);

drop policy if exists "profiles_insert_own" on public.profiles;
create policy "profiles_insert_own"
on public.profiles for insert
to authenticated
with check (auth.uid() = id);

drop policy if exists "profiles_update_own" on public.profiles;
create policy "profiles_update_own"
on public.profiles for update
to authenticated
using (auth.uid() = id)
with check (auth.uid() = id);

drop policy if exists "friendships_select_own" on public.friendships;
create policy "friendships_select_own"
on public.friendships for select
to authenticated
using (auth.uid() = requester_id or auth.uid() = addressee_id);

drop policy if exists "friendships_insert_own" on public.friendships;
create policy "friendships_insert_own"
on public.friendships for insert
to authenticated
with check (auth.uid() = requester_id and status = 'pending');

drop policy if exists "friendships_update_addressee" on public.friendships;
create policy "friendships_update_addressee"
on public.friendships for update
to authenticated
using (auth.uid() = addressee_id)
with check (auth.uid() = addressee_id);

drop policy if exists "friendships_delete_own" on public.friendships;
create policy "friendships_delete_own"
on public.friendships for delete
to authenticated
using (auth.uid() = requester_id or auth.uid() = addressee_id);

-- ============================================================================
-- Diretório de servidores na nuvem, NAT Hole Punching e guilds 24/7 sempre ligadas do GABCORD
-- ============================================================================

create table if not exists public.server_hosts (
    invite_code text primary key,
    host_user_id uuid not null references auth.users(id) on delete cascade,
    server_name text not null default 'GABCORD',
    accent_color integer not null default 5793266,
    tcp_port integer not null default 47890,
    lan_ipv4 text not null default '',
    public_ipv6 text not null default '',
    stun_ipv4 text not null default '',
    stun_port integer not null default 0,
    upnp_ready boolean not null default false,
    updated_at timestamptz not null default now()
);

create table if not exists public.nat_signals (
    id bigserial primary key,
    invite_code text not null,
    from_user_id uuid not null references auth.users(id) on delete cascade,
    session_nonce text not null,
    client_lan_ipv4 text not null default '',
    client_ipv6 text not null default '',
    client_ipv6_port integer not null default 0,
    client_stun_ipv4 text not null default '',
    client_stun_port integer not null default 0,
    host_stun_ipv4 text not null default '',
    host_stun_port integer not null default 0,
    host_ipv6 text not null default '',
    host_port integer not null default 0,
    host_acked boolean not null default false,
    created_at timestamptz not null default now()
);

create index if not exists idx_nat_signals_code_created
    on public.nat_signals (invite_code, created_at desc);

create table if not exists public.cloud_guilds (
    invite_code text primary key,
    owner_user_id uuid not null references auth.users(id) on delete cascade,
    server_name text not null default 'GABCORD',
    accent_color integer not null default 5793266,
    state_json jsonb not null default '{}'::jsonb,
    state_rev bigint not null default 1,
    updated_at timestamptz not null default now()
);

create table if not exists public.cloud_messages (
    invite_code text not null references public.cloud_guilds(invite_code) on delete cascade,
    channel_id bigint not null,
    message_id bigint not null,
    msg_json jsonb not null,
    deleted boolean not null default false,
    updated_at timestamptz not null default now(),
    primary key (invite_code, channel_id, message_id)
);

create index if not exists idx_cloud_messages_guild_chan_id
    on public.cloud_messages (invite_code, channel_id, message_id asc);

alter table public.server_hosts enable row level security;
alter table public.nat_signals enable row level security;
alter table public.cloud_guilds enable row level security;
alter table public.cloud_messages enable row level security;

drop policy if exists "hosts_read_own" on public.server_hosts;
create policy "hosts_read_own" on public.server_hosts
    for select to authenticated using (auth.uid() = host_user_id);

create or replace function public.lookup_server_host(p_invite_code text)
returns setof public.server_hosts
language sql stable security definer set search_path = public as $$
    select * from public.server_hosts
    where auth.uid() is not null and invite_code = p_invite_code;
$$;
revoke all on function public.lookup_server_host(text) from public, anon;
grant execute on function public.lookup_server_host(text) to authenticated;

create or replace function public.guild_presence(p_codes text[])
returns table (invite_code text, host_updated_at timestamptz, in_cloud boolean)
language sql stable security definer set search_path = public as $$
    select c.code,
           (select h.updated_at from public.server_hosts h where h.invite_code = c.code),
           exists (select 1 from public.cloud_guilds g where g.invite_code = c.code)
    from unnest(p_codes[1:64]) as c(code)
    where auth.uid() is not null;
$$;
revoke all on function public.guild_presence(text[]) from public, anon;
grant execute on function public.guild_presence(text[]) to authenticated;


drop policy if exists "hosts_upsert_own" on public.server_hosts;
create policy "hosts_upsert_own" on public.server_hosts
    for insert to authenticated with check (auth.uid() = host_user_id);

drop policy if exists "hosts_update_own" on public.server_hosts;
create policy "hosts_update_own" on public.server_hosts
    for update to authenticated using (auth.uid() = host_user_id) with check (auth.uid() = host_user_id);

drop policy if exists "hosts_delete_own" on public.server_hosts;
create policy "hosts_delete_own" on public.server_hosts
    for delete to authenticated using (auth.uid() = host_user_id);

drop policy if exists "signals_read_own_or_host" on public.nat_signals;
create policy "signals_read_own_or_host" on public.nat_signals
    for select to authenticated using (
        auth.uid() = from_user_id or
        exists (select 1 from public.server_hosts h where h.invite_code = nat_signals.invite_code and h.host_user_id = auth.uid())
    );


drop policy if exists "signals_insert_own" on public.nat_signals;
create policy "signals_insert_own" on public.nat_signals
    for insert to authenticated with check (auth.uid() = from_user_id);

drop policy if exists "signals_update_host" on public.nat_signals;
create policy "signals_update_host" on public.nat_signals
    for update to authenticated using (
        exists (select 1 from public.server_hosts h where h.invite_code = nat_signals.invite_code and h.host_user_id = auth.uid())
    );

drop policy if exists "signals_delete_own_or_host" on public.nat_signals;
create policy "signals_delete_own_or_host" on public.nat_signals
    for delete to authenticated using (
        auth.uid() = from_user_id or
        exists (select 1 from public.server_hosts h where h.invite_code = nat_signals.invite_code and h.host_user_id = auth.uid())
    );

drop policy if exists "cloud_guilds_select_owner_or_host" on public.cloud_guilds;
create policy "cloud_guilds_select_owner_or_host" on public.cloud_guilds
    for select to authenticated using (
        auth.uid() = owner_user_id or
        exists (select 1 from public.server_hosts h where h.invite_code = cloud_guilds.invite_code and h.host_user_id = auth.uid())
    );


drop policy if exists "cloud_guilds_insert_auth" on public.cloud_guilds;
create policy "cloud_guilds_insert_auth" on public.cloud_guilds
    for insert to authenticated with check (auth.uid() = owner_user_id);

drop policy if exists "cloud_guilds_update_host_or_owner" on public.cloud_guilds;
create policy "cloud_guilds_update_host_or_owner" on public.cloud_guilds
    for update to authenticated using (
        auth.uid() = owner_user_id or
        exists (select 1 from public.server_hosts h where h.invite_code = cloud_guilds.invite_code and h.host_user_id = auth.uid())
    ) with check (
        auth.uid() = owner_user_id or
        exists (select 1 from public.server_hosts h where h.invite_code = cloud_guilds.invite_code and h.host_user_id = auth.uid())
    );

drop policy if exists "cloud_messages_select_owner_or_host" on public.cloud_messages;
create policy "cloud_messages_select_owner_or_host" on public.cloud_messages
    for select to authenticated using (
        exists (select 1 from public.cloud_guilds g where g.invite_code = cloud_messages.invite_code and g.owner_user_id = auth.uid()) or
        exists (select 1 from public.server_hosts h where h.invite_code = cloud_messages.invite_code and h.host_user_id = auth.uid())
    );


drop policy if exists "cloud_messages_upsert_host_or_owner" on public.cloud_messages;
create policy "cloud_messages_upsert_host_or_owner" on public.cloud_messages
    for insert to authenticated with check (
        exists (select 1 from public.cloud_guilds g where g.invite_code = cloud_messages.invite_code and g.owner_user_id = auth.uid()) or
        exists (select 1 from public.server_hosts h where h.invite_code = cloud_messages.invite_code and h.host_user_id = auth.uid())
    );

drop policy if exists "cloud_messages_update_host_or_owner" on public.cloud_messages;
create policy "cloud_messages_update_host_or_owner" on public.cloud_messages
    for update to authenticated using (
        exists (select 1 from public.cloud_guilds g where g.invite_code = cloud_messages.invite_code and g.owner_user_id = auth.uid()) or
        exists (select 1 from public.server_hosts h where h.invite_code = cloud_messages.invite_code and h.host_user_id = auth.uid())
    ) with check (
        exists (select 1 from public.cloud_guilds g where g.invite_code = cloud_messages.invite_code and g.owner_user_id = auth.uid()) or
        exists (select 1 from public.server_hosts h where h.invite_code = cloud_messages.invite_code and h.host_user_id = auth.uid())
    );

-- Host do convite: só o dono do servidor na nuvem (ou o host atual) pode assumir
create or replace function public.claim_server_host_lease(
    p_invite_code text, p_server_name text, p_accent_color integer, p_tcp_port integer,
    p_lan_ipv4 text, p_public_ipv6 text, p_stun_ipv4 text, p_stun_port integer,
    p_upnp_ready boolean, p_stale_seconds integer default 35)
returns table (claimed boolean, invite_code text, host_user_id uuid, server_name text, accent_color integer,
               tcp_port integer, lan_ipv4 text, public_ipv6 text, stun_ipv4 text, stun_port integer,
               upnp_ready boolean, updated_at timestamptz)
language plpgsql security definer set search_path = public as $$
declare
    v_uid uuid := auth.uid();
    v_stale integer := greatest(10, least(coalesce(p_stale_seconds, 35), 300));
    v_owner uuid;
begin
    if v_uid is null then raise exception 'Not authenticated'; end if;
    select g.owner_user_id into v_owner from public.cloud_guilds g where g.invite_code = p_invite_code;
    if v_owner is not null and v_owner <> v_uid
       and not exists (select 1 from public.server_hosts h where h.invite_code = p_invite_code and h.host_user_id = v_uid) then
        raise exception 'Not allowed';
    end if;

    insert into public.server_hosts (invite_code, host_user_id, server_name, accent_color, tcp_port,
                                     lan_ipv4, public_ipv6, stun_ipv4, stun_port, upnp_ready, updated_at)
    values (p_invite_code, v_uid, coalesce(nullif(p_server_name, ''), 'GABCORD'),
            coalesce(p_accent_color, 5793266), coalesce(p_tcp_port, 47890),
            coalesce(p_lan_ipv4, ''), coalesce(p_public_ipv6, ''), coalesce(p_stun_ipv4, ''),
            coalesce(p_stun_port, 0), coalesce(p_upnp_ready, false), now())
    on conflict (invite_code) do update set
        host_user_id = v_uid,
        server_name  = coalesce(nullif(excluded.server_name, ''), public.server_hosts.server_name),
        accent_color = excluded.accent_color, tcp_port = excluded.tcp_port,
        lan_ipv4 = excluded.lan_ipv4, public_ipv6 = excluded.public_ipv6,
        stun_ipv4 = excluded.stun_ipv4, stun_port = excluded.stun_port,
        upnp_ready = excluded.upnp_ready, updated_at = now()
    where public.server_hosts.host_user_id = v_uid
       or (public.server_hosts.updated_at < (now() - make_interval(secs => v_stale)) and v_owner = v_uid);

    return query
    select (h.host_user_id = v_uid), h.invite_code, h.host_user_id, h.server_name, h.accent_color, h.tcp_port,
           h.lan_ipv4, h.public_ipv6, h.stun_ipv4, h.stun_port, h.upnp_ready, h.updated_at
    from public.server_hosts h where h.invite_code = p_invite_code;
end;
$$;

revoke all on function public.claim_server_host_lease(
    text, text, integer, integer, text, text, text, integer, boolean, integer
) from public, anon;
grant execute on function public.claim_server_host_lease(
    text, text, integer, integer, text, text, text, integer, boolean, integer
) to authenticated;
