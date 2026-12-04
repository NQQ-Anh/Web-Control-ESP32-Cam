const { supabase, databaseError, getById } = require('./resource.service');
const { createHttpError } = require('../utils/http');
const { getDeviceCommandSeq, waitForPendingCommands, notifyCommandTerminal, notifyDeviceCommand } = require('../utils/commandBus');
const { getDeviceSessionMeta } = require('../utils/streamHub');
const { getDeviceSlotsMetaForSync } = require('./biometrics.service');

const EXPIRE_SWEEP_INTERVAL_MS = 15_000;
const lastExpireSweepAt = new Map();

const MAX_OFFLINE_CACHE_AGE_SECONDS = Math.min(900, Math.max(30, Number.parseInt(process.env.DEVICE_OFFLINE_MAX_AGE_SECONDS, 10) || 300));

const heartbeat = async (deviceId, body = {}) => {
    const { data: current, error: readError } = await supabase.from('devices')
        .select('id, status, is_active').eq('id', deviceId).maybeSingle();
    if (readError) throw databaseError(readError, 'Không thể cập nhật thiết bị');
    if (!current || !current.is_active) throw createHttpError(403, 'Thiết bị đã bị vô hiệu hóa');

    const now = new Date().toISOString();
    const values = { last_seen_at: now, updated_at: now };
    if (current.status !== 'maintenance') values.status = 'online';
    if (typeof body.firmware_version === 'string' && body.firmware_version.trim()) values.firmware_version = body.firmware_version.trim();
    if (body.door_state !== undefined) {
        values.door_state = body.door_state;
        values.door_state_updated_at = now;
    }
    const { data, error } = await supabase.from('devices').update(values).eq('id', deviceId)
        .select('id, status, door_state, door_state_updated_at, biometric_enabled, biometric_updated_at, last_seen_at').single();
    if (error) throw databaseError(error, 'Không thể cập nhật heartbeat');
    return data;
};

const bumpPermissionVersion = async (deviceId) => {
    const { data, error } = await supabase.rpc('bump_device_permission_version', { p_device_id: deviceId });
    if (error) throw databaseError(error, 'Không thể tăng phiên bản đồng bộ thiết bị');
    return Number(data);
};

const syncDevice = async (deviceId, sinceVersion) => {
    const now = new Date();
    const nowIso = now.toISOString();
    const { data: state, error: stateError } = await supabase.from('device_sync_state')
        .select('permission_version').eq('device_id', deviceId).maybeSingle();
    if (stateError) throw databaseError(stateError, 'Không thể đọc trạng thái đồng bộ');
    const version = Number(state?.permission_version || 0);

    const { data: deviceRow, error: deviceErr } = await supabase.from('devices')
        .select('biometric_enabled').eq('id', deviceId).maybeSingle();
    if (deviceErr) throw databaseError(deviceErr, 'Không thể đọc trạng thái sinh trắc học thiết bị');

    const biometricSlots = await getDeviceSlotsMetaForSync(deviceId);

    const { data: pendingEnrollments, error: enrollmentError } = await supabase.from('face_enrollments')
        .select('id, user_id, status, created_at, updated_at').eq('device_id', deviceId)
        .in('status', ['pending', 'completed', 'revoked']).order('updated_at', { ascending: true }).limit(5000);
    if (enrollmentError) throw databaseError(enrollmentError, 'Không thể đọc trạng thái đăng ký khuôn mặt');

    const response = {
        success: true,
        device_id: deviceId,
        permission_version: version,
        biometric_enabled: deviceRow?.biometric_enabled !== false,
        biometric_slots: biometricSlots,
        server_time: nowIso,
        expires_at: new Date(now.getTime() + MAX_OFFLINE_CACHE_AGE_SECONDS * 1000).toISOString(),
        offline_policy: { allow_access: false, deny_if_cache_older_than_seconds: MAX_OFFLINE_CACHE_AGE_SECONDS },
        enrollments: (pendingEnrollments || []).map(({ id, user_id, status, created_at, updated_at }) => ({ id, user_id, status, created_at, updated_at }))
    };

    if (Number.isSafeInteger(sinceVersion) && sinceVersion === version) {
        response.not_modified = true;
        await supabase.from('device_sync_state').upsert({ device_id: deviceId, last_synced_at: nowIso, updated_at: nowIso }, { onConflict: 'device_id' });
        return response;
    }

    const { data: permissions, error } = await supabase.from('access_permissions')
        .select('id, user_id, is_allowed, valid_from, valid_until, access_users!inner(is_active)')
        .eq('device_id', deviceId).lte('valid_from', nowIso)
        .or(`valid_until.is.null,valid_until.gt.${nowIso}`)
        .order('updated_at', { ascending: true }).limit(5001);
    if (error) throw databaseError(error, 'Không thể đồng bộ quyền truy cập');
    if ((permissions || []).length > 5000) throw createHttpError(413, 'Thiết bị có quá nhiều quyền để đồng bộ trong một lần');

    response.not_modified = false;
    response.permissions = (permissions || [])
        .filter((row) => row.access_users?.is_active === true)
        .map(({ id, user_id, is_allowed, valid_from, valid_until }) => ({ id, user_id, is_allowed, valid_from, valid_until }));

    const { error: touchError } = await supabase.from('device_sync_state')
        .upsert({ device_id: deviceId, last_synced_at: nowIso, updated_at: nowIso }, { onConflict: 'device_id' });
    if (touchError) throw databaseError(touchError, 'Không thể lưu thời gian đồng bộ');
    return response;
};

const fetchActiveCommands = async (deviceId) => {
    const now = new Date().toISOString();
    const { data: commands, error } = await supabase.from('device_commands').select('*')
        .eq('device_id', deviceId).in('status', ['pending', 'sent']).gte('expires_at', now)
        .order('requested_at', { ascending: true }).limit(50);
    if (error) throw databaseError(error, 'Không thể lấy lệnh đang chờ');
    return commands || [];
};

const markCommandsSent = async (deviceId, commands) => {
    const pendingIds = commands.filter((command) => command.status === 'pending').map((command) => command.id);
    if (pendingIds.length) {
        const { error: sentError } = await supabase.from('device_commands').update({ status: 'sent' })
            .eq('device_id', deviceId).in('id', pendingIds).eq('status', 'pending');
        if (sentError) throw databaseError(sentError, 'Không thể đánh dấu lệnh đã gửi');
    }
    return commands;
};

const listPendingCommands = async (deviceId, { waitMs = 0, signal } = {}) => {
    const nowMs = Date.now();
    const lastSweep = lastExpireSweepAt.get(deviceId) || 0;
    if (nowMs - lastSweep >= EXPIRE_SWEEP_INTERVAL_MS) {
        lastExpireSweepAt.set(deviceId, nowMs);
        const { error: expireError } = await supabase.from('device_commands').update({ status: 'expired' })
            .eq('device_id', deviceId).in('status', ['pending', 'sent']).lt('expires_at', new Date(nowMs).toISOString());
        if (expireError) throw databaseError(expireError, 'Không thể hết hạn lệnh cũ');
    }

    const seqBefore = getDeviceCommandSeq(deviceId);
    let commands = await fetchActiveCommands(deviceId);
    if (commands.length) return markCommandsSent(deviceId, commands);

    const cappedWait = Math.min(25_000, Math.max(0, Number(waitMs) || 0));
    if (cappedWait > 0 && !signal?.aborted) {
        let woken = getDeviceCommandSeq(deviceId) !== seqBefore;
        if (!woken) {
            woken = await waitForPendingCommands(deviceId, cappedWait, signal);
        }
        if (woken && !signal?.aborted) {
            commands = await fetchActiveCommands(deviceId);
            if (commands.length) return markCommandsSent(deviceId, commands);
        }
    }

    // Sent commands may be delivered more than once. Firmware must persist command IDs
    // and execute each ID at most once, then acknowledge it.
    return [];
};

const getDeviceRuntimeMeta = async (deviceId) => {
    const [{ data: deviceRow }, { data: syncRow }] = await Promise.all([
        supabase.from('devices').select('biometric_enabled').eq('id', deviceId).maybeSingle(),
        supabase.from('device_sync_state').select('permission_version').eq('device_id', deviceId).maybeSingle()
    ]);
    return {
        ...getDeviceSessionMeta(deviceId),
        biometric_enabled: deviceRow?.biometric_enabled !== false,
        permission_version: Number(syncRow?.permission_version || 0)
    };
};

const pollDeviceChannel = async (deviceId, { waitMs = 0, signal } = {}) => {
    const seqBefore = getDeviceCommandSeq(deviceId);
    let commands = await listPendingCommands(deviceId, { waitMs: 0, signal });
    let meta = await getDeviceRuntimeMeta(deviceId);

    if (commands.length > 0 || meta.capture_request !== null || (waitMs > 0 && meta.stream_active)) {
        return { commands, meta };
    }

    const cappedWait = Math.min(25_000, Math.max(0, Number(waitMs) || 0));
    if (cappedWait > 0 && !signal?.aborted) {
        let woken = getDeviceCommandSeq(deviceId) !== seqBefore;
        if (!woken) {
            woken = await waitForPendingCommands(deviceId, cappedWait, signal);
        }
        if (woken && !signal?.aborted) {
            commands = await listPendingCommands(deviceId, { waitMs: 0, signal });
            meta = await getDeviceRuntimeMeta(deviceId);
        }
    }

    return { commands, meta };
};

const acknowledgeCommand = async (deviceId, commandId, body) => {
    const { data, error } = await supabase.rpc('acknowledge_device_command', {
        p_command_id: commandId,
        p_device_id: deviceId,
        p_status: body.status,
        p_response: body.response || null,
        p_error_message: body.status === 'failed' ? (body.error_message || 'Thiết bị báo lệnh thất bại') : null
    });
    if (error) throw databaseError(error, 'Không thể xác nhận kết quả lệnh');
    if (data?.status === 'expired') throw createHttpError(409, 'Lệnh đã hết hạn');

    if (data?.status === 'acknowledged') {
        const now = new Date().toISOString();
        const updates = { last_seen_at: now, updated_at: now };
        const reportedDoorState = body.response?.door_state;
        if (['locked', 'unlocked', 'unknown'].includes(reportedDoorState)) {
            updates.door_state = reportedDoorState;
            updates.door_state_updated_at = now;
        }
        if (data.command === 'lock') {
            updates.biometric_enabled = false;
            updates.biometric_updated_at = now;
        } else if (data.command === 'unlock') {
            updates.biometric_enabled = true;
            updates.biometric_updated_at = now;
        }
        const { error: doorErr } = await supabase.from('devices').update(updates).eq('id', deviceId);
        if (doorErr) throw databaseError(doorErr, 'Không thể cập nhật trạng thái thiết bị sau ACK');
        if (data.command === 'lock' || data.command === 'unlock') {
            notifyDeviceCommand(deviceId);
        }
    }

    notifyCommandTerminal(commandId);
    return data;
};

const recordAccessEvent = async (deviceId, idempotencyKey, body) => {
    const device = await getById('devices', deviceId, 'id, is_active, status, biometric_enabled');
    const reportedUserId = body.user_id || null;
    let userId = reportedUserId;
    let finalDecision = 'denied';
    let reason;

    if (device.biometric_enabled === false && body.decision === 'allowed') {
        reason = 'biometric_disabled';
    } else if (reportedUserId) {
        const { data: user, error: userError } = await supabase.from('access_users')
            .select('id, is_active').eq('id', reportedUserId).maybeSingle();
        if (userError) throw databaseError(userError, 'Không thể xác minh người dùng');
        if (!user) {
            userId = null;
            reason = 'unknown_user';
        } else if (!user.is_active) {
            reason = 'user_inactive';
        } else if (body.decision === 'denied') {
            reason = body.reason || 'device_denied';
        } else if (!device.is_active || device.status === 'maintenance') {
            reason = 'device_unavailable';
        } else {
            const now = new Date().toISOString();
            const { data: permissionRows, error: permissionError } = await supabase.from('access_permissions')
                .select('is_allowed').eq('user_id', user.id).eq('device_id', deviceId)
                .lte('valid_from', now).or(`valid_until.is.null,valid_until.gt.${now}`).limit(100);
            if (permissionError) throw databaseError(permissionError, 'Không thể xác minh quyền truy cập');
            if ((permissionRows || []).some((permission) => permission.is_allowed === false)) {
                reason = 'explicit_denial';
            } else if (!(permissionRows || []).some((permission) => permission.is_allowed === true)) {
                reason = 'no_valid_permission';
            } else {
                const { data: enrollment, error: enrollmentError } = await supabase.from('face_enrollments')
                    .select('id').eq('user_id', user.id).eq('device_id', deviceId).eq('status', 'completed').limit(1).maybeSingle();
                if (enrollmentError) throw databaseError(enrollmentError, 'Không thể xác minh đăng ký khuôn mặt');
                if (!enrollment) reason = 'no_completed_enrollment';
                else {
                    finalDecision = 'allowed';
                    reason = null;
                }
            }
        }
    } else {
        reason = body.reason || 'unknown_user';
    }

    const occurredAt = body.occurred_at ? new Date(body.occurred_at) : new Date();
    if (Number.isNaN(occurredAt.getTime()) || Math.abs(Date.now() - occurredAt.getTime()) > 5 * 60_000) {
        throw createHttpError(400, 'occurred_at không hợp lệ hoặc đã quá hạn');
    }

    const event = {
        user_id: userId,
        device_id: deviceId,
        decision: finalDecision,
        confidence: body.confidence ?? null,
        event_source: ['face', 'palm'].includes(body.event_source) ? body.event_source : 'face',
        reason: reason ? String(reason).slice(0, 255) : null,
        idempotency_key: idempotencyKey,
        occurred_at: occurredAt.toISOString()
    };
    const { data, error } = await supabase.from('access_events').insert(event).select('*').single();
    if (error?.code === '23505') {
        const { data: existing, error: existingError } = await supabase.from('access_events')
            .select('*').eq('idempotency_key', idempotencyKey).eq('device_id', deviceId).maybeSingle();
        if (existingError) throw databaseError(existingError);
        if (existing) return { event: existing, duplicate: true };
    }
    if (error) throw databaseError(error, 'Không thể ghi nhận sự kiện truy cập');
    return { event: data, duplicate: false };
};

const recordEnrollmentResult = async (deviceId, enrollmentId, status) => {
    const { data, error } = await supabase.rpc('complete_face_enrollment', {
        p_enrollment_id: enrollmentId,
        p_device_id: deviceId,
        p_status: status
    });
    if (error) throw databaseError(error, 'Không thể lưu kết quả đăng ký');
    return data;
};

module.exports = { heartbeat, bumpPermissionVersion, syncDevice, listPendingCommands, pollDeviceChannel, acknowledgeCommand, recordAccessEvent, recordEnrollmentResult };
