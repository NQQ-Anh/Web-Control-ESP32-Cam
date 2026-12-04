const { supabase, databaseError, getById, insertOne, updateOne } = require('./resource.service');
const { recordAudit } = require('./audit.service');
const { createHttpError, isPlainObject, assertUuid } = require('../utils/http');
const { notifyDeviceCommand } = require('../utils/commandBus');
const { MAX_BIO_SLOTS, validateVectorList, encodeFloat32Base64 } = require('../utils/biometricVectors');

const assertSlotIndex = (rawSlot) => {
    const slotIndex = Number(rawSlot);
    if (!Number.isInteger(slotIndex) || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) {
        throw createHttpError(400, `slot_index phải là số nguyên từ 0 đến ${MAX_BIO_SLOTS - 1}`);
    }
    return slotIndex;
};

const userFields = ['employee_code', 'full_name', 'email', 'phone', 'department', 'avatar_url', 'notes'];

const sanitizeUserFields = (input, { requiredFullName = false } = {}) => {
    if (!isPlainObject(input)) throw createHttpError(400, 'Thông tin người dùng không hợp lệ');
    const out = {};
    for (const field of userFields) {
        if (!Object.prototype.hasOwnProperty.call(input, field)) continue;
        const val = input[field];
        if (val === null || val === '') {
            if (field === 'full_name' && requiredFullName) {
                throw createHttpError(400, 'Họ tên không được để trống');
            }
            out[field] = null;
            continue;
        }
        if (typeof val !== 'string') throw createHttpError(400, `${field} phải là chuỗi`);
        const trimmed = val.trim();
        const maxLength = field === 'notes' ? 2000 : field === 'avatar_url' ? 2048 : 255;
        if (trimmed.length > maxLength) throw createHttpError(400, `${field} vượt quá độ dài cho phép`);
        if (field === 'email' && trimmed && !/^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(trimmed)) {
            throw createHttpError(400, 'Email không hợp lệ');
        }
        out[field] = trimmed || null;
    }
    if (requiredFullName && (!out.full_name || typeof out.full_name !== 'string' || !out.full_name.trim())) {
        throw createHttpError(400, 'Họ tên là trường bắt buộc');
    }
    return out;
};

const bumpPermissionVersion = async (deviceId) => {
    const { data, error } = await supabase.rpc('bump_device_permission_version', { p_device_id: deviceId });
    if (error) throw databaseError(error, 'Không thể tăng phiên bản đồng bộ thiết bị');
    return Number(data);
};

const ensureDeviceAccessAndEnrollment = async ({ userId, deviceId, actorId = null, reason = 'Đăng ký sinh trắc học' }) => {
    const nowIso = new Date().toISOString();

    const { data: permRows, error: permError } = await supabase.from('access_permissions')
        .select('id, is_allowed, valid_until')
        .eq('user_id', userId)
        .eq('device_id', deviceId)
        .limit(50);
    if (permError) throw databaseError(permError, 'Không thể kiểm tra quyền truy cập');

    const hasValidAllow = (permRows || []).some((row) => row.is_allowed === true && (!row.valid_until || Date.parse(row.valid_until) > Date.now()));
    const deniedRow = (permRows || []).find((row) => row.is_allowed === false);

    if (deniedRow) {
        const { error: updatePermErr } = await supabase.rpc('save_access_permission', {
            p_id: deniedRow.id,
            p_user_id: userId,
            p_device_id: deviceId,
            p_valid_from: nowIso,
            p_valid_until: null,
            p_is_allowed: true,
            p_reason: reason,
            p_actor_id: actorId
        });
        if (updatePermErr) throw databaseError(updatePermErr, 'Không thể cập nhật quyền truy cập');
    } else if (!hasValidAllow) {
        const { error: createPermErr } = await supabase.rpc('save_access_permission', {
            p_id: null,
            p_user_id: userId,
            p_device_id: deviceId,
            p_valid_from: nowIso,
            p_valid_until: null,
            p_is_allowed: true,
            p_reason: reason,
            p_actor_id: actorId
        });
        if (createPermErr) throw databaseError(createPermErr, 'Không thể cấp quyền truy cập');
    }

    const { data: existingEnrollment, error: enrReadErr } = await supabase.from('face_enrollments')
        .select('id, status')
        .eq('user_id', userId)
        .eq('device_id', deviceId)
        .order('updated_at', { ascending: false })
        .limit(1)
        .maybeSingle();
    if (enrReadErr) throw databaseError(enrReadErr, 'Không thể kiểm tra trạng thái đăng ký');

    if (!existingEnrollment) {
        const { error: insErr } = await supabase.from('face_enrollments').insert({
            user_id: userId,
            device_id: deviceId,
            status: 'completed',
            enrolled_at: nowIso,
            updated_at: nowIso
        });
        if (insErr) throw databaseError(insErr, 'Không thể ghi nhận đăng ký sinh trắc học');
    } else if (existingEnrollment.status !== 'completed') {
        const { error: updErr } = await supabase.from('face_enrollments')
            .update({ status: 'completed', enrolled_at: nowIso, revoked_at: null, updated_at: nowIso })
            .eq('id', existingEnrollment.id);
        if (updErr) throw databaseError(updErr, 'Không thể hoàn tất đăng ký sinh trắc học');
    }
};

const buildEmptySlot = (slotIndex) => ({
    slot_index: slotIndex,
    occupied: false,
    role_required: slotIndex === 0 ? 'owner' : 'member',
    user_id: null,
    user: null,
    face_count: 0,
    face_dim: 0,
    palm_count: 0,
    palm_dim: 0,
    source: null,
    template_version: 0,
    updated_at: null
});

const listDeviceBiometrics = async (deviceId) => {
    const device = await getById('devices', deviceId, 'id, device_code, device_name, biometric_enabled');
    const { data: rows, error } = await supabase.from('biometric_templates')
        .select('id, slot_index, user_id, modality, vector_dim, sample_count, source, template_version, updated_at, access_users(id, employee_code, full_name, email, phone, department, member_role, is_active)')
        .eq('device_id', deviceId)
        .order('slot_index', { ascending: true });
    if (error) throw databaseError(error, 'Không thể tải danh sách sinh trắc học thiết bị');

    const slots = Array.from({ length: MAX_BIO_SLOTS }, (_, idx) => buildEmptySlot(idx));
    for (const row of rows || []) {
        if (row.slot_index < 0 || row.slot_index >= MAX_BIO_SLOTS) continue;
        const slot = slots[row.slot_index];
        slot.occupied = true;
        slot.user_id = row.user_id;
        slot.user = row.access_users || null;
        slot.source = row.source;
        slot.template_version = Math.max(slot.template_version, Number(row.template_version) || 0);
        if (!slot.updated_at || Date.parse(row.updated_at) > Date.parse(slot.updated_at)) {
            slot.updated_at = row.updated_at;
        }
        if (row.modality === 'face') {
            slot.face_count = row.sample_count;
            slot.face_dim = row.vector_dim;
        } else if (row.modality === 'palm') {
            slot.palm_count = row.sample_count;
            slot.palm_dim = row.vector_dim;
        }
    }

    return {
        device_id: device.id,
        device_name: device.device_name,
        biometric_enabled: device.biometric_enabled !== false,
        max_slots: MAX_BIO_SLOTS,
        slots
    };
};

const getDeviceSlotsMetaForSync = async (deviceId) => {
    const { data: rows, error } = await supabase.from('biometric_templates')
        .select('slot_index, user_id, modality, sample_count, vector_dim, template_version, source, updated_at, access_users(full_name, member_role, is_active)')
        .eq('device_id', deviceId)
        .order('slot_index', { ascending: true });
    if (error) throw databaseError(error, 'Không thể tải metadata sinh trắc học');

    const bySlot = new Map();
    for (const row of rows || []) {
        if (row.access_users && row.access_users.is_active === false) continue;
        let entry = bySlot.get(row.slot_index);
        if (!entry) {
            entry = {
                slot_index: row.slot_index,
                user_id: row.user_id,
                full_name: row.access_users?.full_name || '',
                member_role: row.slot_index === 0 ? 'owner' : (row.access_users?.member_role || 'member'),
                face_count: 0,
                palm_count: 0,
                template_version: Number(row.template_version) || 1
            };
            bySlot.set(row.slot_index, entry);
        }
        if (row.modality === 'face') entry.face_count = row.sample_count;
        if (row.modality === 'palm') entry.palm_count = row.sample_count;
        entry.template_version = Math.max(entry.template_version, Number(row.template_version) || 1);
    }

    return Array.from(bySlot.values()).sort((a, b) => a.slot_index - b.slot_index);
};

const getDeviceSlotForEsp32 = async (deviceId, rawSlotIndex, format = 'b64') => {
    const slotIndex = assertSlotIndex(rawSlotIndex);
    const { data: rows, error } = await supabase.from('biometric_templates')
        .select('slot_index, user_id, modality, vector_dim, vectors, sample_count, source, template_version, access_users(full_name, member_role, is_active)')
        .eq('device_id', deviceId)
        .eq('slot_index', slotIndex);
    if (error) throw databaseError(error, 'Không thể tải dữ liệu slot sinh trắc học');

    const activeRows = (rows || []).filter((r) => !r.access_users || r.access_users.is_active !== false);
    if (!activeRows.length) {
        return {
            slot_index: slotIndex,
            occupied: false,
            user_id: null,
            full_name: '',
            member_role: slotIndex === 0 ? 'owner' : 'member',
            template_version: 0,
            face_dim: 0,
            palm_dim: 0,
            face_vectors_b64: [],
            palm_vectors_b64: []
        };
    }

    const head = activeRows[0];
    const faceRow = activeRows.find((r) => r.modality === 'face');
    const palmRow = activeRows.find((r) => r.modality === 'palm');
    const faceVectors = Array.isArray(faceRow?.vectors) ? faceRow.vectors : [];
    const palmVectors = Array.isArray(palmRow?.vectors) ? palmRow.vectors : [];
    const templateVersion = activeRows.reduce((max, r) => Math.max(max, Number(r.template_version) || 0), 0);

    const payload = {
        slot_index: slotIndex,
        occupied: true,
        user_id: head.user_id,
        full_name: head.access_users?.full_name || (slotIndex === 0 ? 'Chủ nhà' : `Người nhà ${slotIndex}`),
        member_role: slotIndex === 0 ? 'owner' : (head.access_users?.member_role || 'member'),
        template_version: templateVersion,
        face_dim: faceRow?.vector_dim || 0,
        palm_dim: palmRow?.vector_dim || 0
    };

    if (format === 'json') {
        payload.face_vectors = faceVectors;
        payload.palm_vectors = palmVectors;
    } else {
        payload.face_vectors_b64 = faceVectors.map(encodeFloat32Base64);
        payload.palm_vectors_b64 = palmVectors.map(encodeFloat32Base64);
    }
    return payload;
};

const persistSlotRows = async ({ deviceId, userId, slotIndex, faceVectors, palmVectors, source, version }) => {
    const nowIso = new Date().toISOString();

    const { error: clearSlotErr } = await supabase.from('biometric_templates')
        .delete()
        .eq('device_id', deviceId)
        .eq('slot_index', slotIndex);
    if (clearSlotErr) throw databaseError(clearSlotErr, 'Không thể làm sạch slot sinh trắc học cũ');

    const { error: clearUserErr } = await supabase.from('biometric_templates')
        .delete()
        .eq('device_id', deviceId)
        .eq('user_id', userId);
    if (clearUserErr) throw databaseError(clearUserErr, 'Không thể cập nhật vị trí slot người dùng');

    const rowsToInsert = [];
    if (faceVectors.length > 0) {
        rowsToInsert.push({
            device_id: deviceId,
            user_id: userId,
            slot_index: slotIndex,
            modality: 'face',
            vector_dim: faceVectors[0].length,
            vectors: faceVectors,
            sample_count: faceVectors.length,
            source,
            template_version: version,
            created_at: nowIso,
            updated_at: nowIso
        });
    }
    if (palmVectors.length > 0) {
        rowsToInsert.push({
            device_id: deviceId,
            user_id: userId,
            slot_index: slotIndex,
            modality: 'palm',
            vector_dim: palmVectors[0].length,
            vectors: palmVectors,
            sample_count: palmVectors.length,
            source,
            template_version: version,
            created_at: nowIso,
            updated_at: nowIso
        });
    }

    if (rowsToInsert.length > 0) {
        const { error: insertErr } = await supabase.from('biometric_templates').insert(rowsToInsert);
        if (insertErr) throw databaseError(insertErr, 'Không thể lưu vector sinh trắc học');
    }
};

const saveDeviceSlot = async ({ deviceId, rawSlotIndex, body, actorId }) => {
    if (!isPlainObject(body)) throw createHttpError(400, 'Dữ liệu đăng ký sinh trắc học không hợp lệ');
    const slotIndex = assertSlotIndex(rawSlotIndex);
    const requiredRole = slotIndex === 0 ? 'owner' : 'member';

    const device = await getById('devices', deviceId, 'id, is_active');
    if (!device.is_active) throw createHttpError(409, 'Thiết bị đã bị vô hiệu hóa');

    const faceVectors = validateVectorList(body.face_vectors, 'khuôn mặt');
    const palmVectors = validateVectorList(body.palm_vectors, 'lòng bàn tay');
    if (faceVectors.length === 0 && palmVectors.length === 0) {
        throw createHttpError(400, 'Cần tối thiểu 1 mẫu khuôn mặt hoặc 1 mẫu lòng bàn tay');
    }

    let user;
    if (body.user_id) {
        const userId = assertUuid(body.user_id, 'user_id');
        const existingUser = await getById('access_users', userId);
        if (!existingUser.is_active) throw createHttpError(409, 'Người dùng đang bị vô hiệu hóa');
        const patch = body.user ? sanitizeUserFields(body.user, { requiredFullName: false }) : {};
        user = await updateOne('access_users', userId, {
            ...patch,
            member_role: requiredRole,
            updated_at: new Date().toISOString()
        });
    } else if (body.user) {
        const userPayload = sanitizeUserFields(body.user, { requiredFullName: true });
        user = await insertOne('access_users', {
            ...userPayload,
            member_role: requiredRole,
            is_active: true,
            created_by: actorId
        });
        await recordAudit({ actorId, action: 'access_user.create', resourceType: 'access_user', resourceId: user.id, metadata: { via: 'biometric_slot', slot_index: slotIndex } });
    } else {
        throw createHttpError(400, 'Phải cung cấp user_id hoặc thông tin người dùng mới (user)');
    }

    const templateVersion = Date.now();
    await persistSlotRows({
        deviceId,
        userId: user.id,
        slotIndex,
        faceVectors,
        palmVectors,
        source: 'web',
        version: templateVersion
    });

    await ensureDeviceAccessAndEnrollment({
        userId: user.id,
        deviceId,
        actorId,
        reason: slotIndex === 0 ? 'Chủ nhà (Slot 0)' : `Người nhà (Slot ${slotIndex})`
    });

    await bumpPermissionVersion(deviceId);
    notifyDeviceCommand(deviceId);

    await recordAudit({
        actorId,
        action: 'biometric.slot.save',
        resourceType: 'biometric_template',
        resourceId: user.id,
        metadata: { device_id: deviceId, slot_index: slotIndex, face_count: faceVectors.length, palm_count: palmVectors.length }
    });

    const board = await listDeviceBiometrics(deviceId);
    return board.slots[slotIndex];
};

const deleteDeviceSlot = async ({ deviceId, rawSlotIndex, actorId }) => {
    const slotIndex = assertSlotIndex(rawSlotIndex);
    await getById('devices', deviceId, 'id');

    const { error } = await supabase.from('biometric_templates')
        .delete()
        .eq('device_id', deviceId)
        .eq('slot_index', slotIndex);
    if (error) throw databaseError(error, 'Không thể xóa slot sinh trắc học');

    await bumpPermissionVersion(deviceId);
    notifyDeviceCommand(deviceId);

    await recordAudit({
        actorId,
        action: 'biometric.slot.delete',
        resourceType: 'device',
        resourceId: deviceId,
        metadata: { slot_index: slotIndex }
    });

    return { device_id: deviceId, slot_index: slotIndex, cleared: true };
};

const upsertOfflineSlotFromDevice = async (deviceId, rawSlotIndex, body) => {
    if (!isPlainObject(body)) throw createHttpError(400, 'Dữ liệu đồng bộ slot không hợp lệ');
    const slotIndex = assertSlotIndex(rawSlotIndex);
    const requiredRole = slotIndex === 0 ? 'owner' : 'member';

    const faceVectors = validateVectorList(body.face_vectors_b64 || body.face_vectors, 'khuôn mặt');
    const palmVectors = validateVectorList(body.palm_vectors_b64 || body.palm_vectors, 'lòng bàn tay');
    if (faceVectors.length === 0 && palmVectors.length === 0) {
        throw createHttpError(400, 'Slot đồng bộ từ thiết bị không có vector nào');
    }

    let user = null;
    if (body.user_id && typeof body.user_id === 'string') {
        const { data } = await supabase.from('access_users').select('*').eq('id', body.user_id).maybeSingle();
        if (data && data.is_active) user = data;
    }

    if (!user) {
        const { data: existingSlotRows } = await supabase.from('biometric_templates')
            .select('user_id').eq('device_id', deviceId).eq('slot_index', slotIndex).limit(1);
        const existingUserId = existingSlotRows?.[0]?.user_id;
        if (existingUserId) {
            const { data } = await supabase.from('access_users').select('*').eq('id', existingUserId).maybeSingle();
            if (data && data.is_active) user = data;
        }
    }

    const requestedName = typeof body.full_name === 'string' && body.full_name.trim()
        ? body.full_name.trim().slice(0, 100)
        : (slotIndex === 0 ? 'Chủ nhà (Serial)' : `Người nhà #${slotIndex} (Serial)`);

    if (!user) {
        user = await insertOne('access_users', {
            full_name: requestedName,
            member_role: requiredRole,
            is_active: true,
            notes: 'Đăng ký ngoại tuyến trực tiếp qua Serial trên ESP32-CAM'
        });
    } else if (body.full_name && typeof body.full_name === 'string' && body.full_name.trim() && body.full_name.trim() !== user.full_name) {
        user = await updateOne('access_users', user.id, {
            full_name: body.full_name.trim().slice(0, 100),
            member_role: requiredRole,
            updated_at: new Date().toISOString()
        });
    }

    const templateVersion = Date.now();
    await persistSlotRows({
        deviceId,
        userId: user.id,
        slotIndex,
        faceVectors,
        palmVectors,
        source: 'serial',
        version: templateVersion
    });

    await ensureDeviceAccessAndEnrollment({
        userId: user.id,
        deviceId,
        actorId: null,
        reason: 'Đăng ký trực tiếp trên thiết bị (Serial)'
    });

    await bumpPermissionVersion(deviceId);

    return {
        slot_index: slotIndex,
        user_id: user.id,
        full_name: user.full_name,
        member_role: user.member_role,
        face_count: faceVectors.length,
        palm_count: palmVectors.length,
        template_version: templateVersion
    };
};

module.exports = {
    listDeviceBiometrics,
    getDeviceSlotsMetaForSync,
    getDeviceSlotForEsp32,
    saveDeviceSlot,
    deleteDeviceSlot,
    upsertOfflineSlotFromDevice
};
