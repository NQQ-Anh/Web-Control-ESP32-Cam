# Supabase schema checked by the backend

Checked read-only against the configured project's Supabase-generated REST OpenAPI on 2026-11-16. The OpenAPI reports the public columns, PostgreSQL types, primary keys, foreign-key descriptions and enum values below. It does not expose RLS policies.

| Table | Primary key | Foreign keys | Columns (PostgreSQL type) |
|---|---|---|---|
| `profiles` | `id` | — | `id uuid`, `full_name varchar`, `role admin_role`, `is_active boolean`, `created_at timestamptz`, `updated_at timestamptz` |
| `access_users` | `id` | `created_by → profiles.id` | `id uuid`, `employee_code varchar`, `full_name varchar`, `email varchar`, `phone varchar`, `department varchar`, `member_role text` (migration `202612040001`: `'owner' \| 'member'`), `avatar_url text`, `is_active boolean`, `notes text`, `created_by uuid`, `created_at timestamptz`, `updated_at timestamptz` |
| `devices` | `id` | — | `id uuid`, `device_code varchar`, `device_name varchar`, `location varchar`, `status device_status`, `door_state text`, `door_state_updated_at timestamptz`, `biometric_enabled boolean` (migration `202612040001`), `biometric_updated_at timestamptz`, `firmware_version varchar`, `last_seen_at timestamptz`, `device_token_hash text`, `is_active boolean`, `created_at timestamptz`, `updated_at timestamptz` |
| `face_enrollments` | `id` | `user_id → access_users.id`, `device_id → devices.id` | `id uuid`, `user_id uuid`, `device_id uuid`, `status enrollment_status`, `template_reference text`, `enrolled_at timestamptz`, `revoked_at timestamptz`, `created_at timestamptz`, `updated_at timestamptz` |
| `biometric_templates` | `id` | `device_id → devices.id`, `user_id → access_users.id` | `id uuid`, `device_id uuid`, `user_id uuid`, `slot_index smallint (0..4)`, `modality text ('face' \| 'palm')`, `vector_dim integer`, `vectors jsonb`, `sample_count integer (0..5)`, `source text ('web' \| 'serial')`, `template_version bigint`, `created_at timestamptz`, `updated_at timestamptz` (migration `202612040001`) |
| `access_permissions` | `id` | `user_id → access_users.id`, `device_id → devices.id`, `created_by → profiles.id` | `id uuid`, `user_id uuid`, `device_id uuid`, `valid_from timestamptz`, `valid_until timestamptz`, `is_allowed boolean`, `reason text`, `created_by uuid`, `created_at timestamptz`, `updated_at timestamptz` |
| `access_events` | `id` | `user_id → access_users.id`, `device_id → devices.id` | `id uuid`, `user_id uuid`, `device_id uuid`, `decision access_decision`, `confidence numeric`, `event_source varchar`, `reason text`, `snapshot_path text`, `idempotency_key varchar`, `occurred_at timestamptz`, `created_at timestamptz` |
| `device_commands` | `id` | `device_id → devices.id`, `requested_by → profiles.id` | `id uuid`, `device_id uuid`, `command command_type`, `status command_status`, `payload jsonb`, `requested_by uuid`, `requested_at timestamptz`, `expires_at timestamptz`, `executed_at timestamptz`, `response jsonb`, `error_message text` |
| `device_sync_state` | `device_id` | `device_id → devices.id` | `device_id uuid`, `permission_version bigint`, `last_synced_at timestamptz`, `last_event_synced_at timestamptz`, `updated_at timestamptz` |
| `audit_logs` | `id` | `actor_id → profiles.id` | `id uuid`, `actor_id uuid`, `action text`, `resource_type text`, `resource_id uuid`, `metadata jsonb`, `created_at timestamptz` |

The live enums are `admin_role = (admin, operator, viewer)`, `device_status = (online, offline, maintenance)`, `enrollment_status = (pending, completed, failed, revoked)`, `access_decision = (allowed, denied)`, `command_type = (unlock, sync_permissions, restart)`, and `command_status = (pending, sent, acknowledged, failed, expired)`.

The REST schema showed `audit_logs` and the safety RPC endpoints in the configured project, so the existing audit/safety migrations appear to be installed there. `202611160001_door_state_and_lock_command.sql` adds `devices.door_state` (`text`, default `unknown`), `devices.door_state_updated_at` (`timestamptz`), and the `lock` command enum value. `202612040001_biometrics_and_lockdown.sql` adds `devices.biometric_enabled` (`boolean`, default `true`), `devices.biometric_updated_at`, `access_users.member_role` (`owner` | `member`), and the RLS-protected `biometric_templates` table (up to 5 slots per device: slot 0 = owner, slots 1..4 = family members, storing up to 5 L2-normalized feature vectors per modality without storing raw images or running heavy AI inference on the API server).

## Data/API mapping

- Web login identity and role: Supabase Auth plus `profiles`.
- People enrolled for face/palm recognition: `access_users` (not a table named `users`).
- Device credentials: bcrypt hash in `devices.device_token_hash`; raw credential is returned once by Express.
- Biometric feature vectors (face & palm embeddings extracted on ESP32-CAM): `biometric_templates` synced between Supabase and ESP32-CAM `LittleFS` (5 slots/device); raw camera images are never stored in DB.
- Event history: `access_events` (`event_source` = `'face'` or `'palm'`); command requests and device ACK results: `device_commands`; synchronization version: `device_sync_state`.
- `/api/history` combines each access event with each command record; request and ACK outcome stay in one command row, so the same door action is not logged twice.
- Browser calls Express. Only the backend uses the Supabase service role key.
