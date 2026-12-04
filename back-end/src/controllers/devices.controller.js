const devicesService = require('../services/devices.service');
const biometricsService = require('../services/biometrics.service');
const streamHub = require('../utils/streamHub');
const { createHttpError, isPlainObject, parsePagination, assertUuid } = require('../utils/http');

const deviceFields = ['device_code', 'device_name', 'location', 'firmware_version'];
const statuses = new Set(['online', 'offline', 'maintenance']);
const commands = new Set(['unlock', 'lock', 'sync_permissions', 'restart']);

const parseDevicePayload = (body, partial = false) => {
    if (!isPlainObject(body)) throw createHttpError(400, 'Dữ liệu thiết bị không hợp lệ');
    const unknown = Object.keys(body).filter((field) => !deviceFields.includes(field));
    if (unknown.length) throw createHttpError(400, `Trường không được hỗ trợ: ${unknown.join(', ')}`);
    const payload = {};
    for (const field of deviceFields) {
        if (!Object.prototype.hasOwnProperty.call(body, field)) continue;
        const value = body[field];
        if (value === null && ['location', 'firmware_version'].includes(field)) {
            payload[field] = null;
            continue;
        }
        if (typeof value !== 'string') throw createHttpError(400, `${field} phải là chuỗi`);
        const trimmed = value.trim();
        if (trimmed.length > 255) throw createHttpError(400, `${field} vượt quá độ dài cho phép`);
        if (['device_code', 'device_name'].includes(field) && !trimmed) throw createHttpError(400, `${field} không được để trống`);
        if (field === 'device_code' && !/^[a-zA-Z0-9._-]{2,64}$/.test(trimmed)) throw createHttpError(400, 'Mã thiết bị chỉ được gồm chữ, số, dấu chấm, gạch dưới hoặc gạch ngang');
        payload[field] = trimmed || null;
    }
    if (!partial && (!payload.device_code || !payload.device_name)) throw createHttpError(400, 'device_code và device_name là bắt buộc');
    if (partial && !Object.keys(payload).length) throw createHttpError(400, 'Không có thông tin cần cập nhật');
    return payload;
};

const list = async (req, res) => {
    const query = { ...req.query };
    if (query.is_active !== undefined) {
        if (!['true', 'false'].includes(query.is_active)) throw createHttpError(400, 'is_active chỉ nhận true hoặc false');
        query.is_active = query.is_active === 'true';
    }
    if (query.status !== undefined && !statuses.has(query.status)) throw createHttpError(400, 'Trạng thái thiết bị không hợp lệ');
    const result = await devicesService.listDevices(query, parsePagination(query));
    return res.json({ success: true, data: result.items, pagination: result.pagination });
};

const get = async (req, res) => res.json({ success: true, data: await devicesService.getDevice(assertUuid(req.params.id)) });
const status = async (req, res) => res.json({ success: true, data: await devicesService.getDeviceStatus(assertUuid(req.params.id)) });
const create = async (req, res) => res.status(201).json({ success: true, data: await devicesService.createDevice(parseDevicePayload(req.body), req.user.id) });
const update = async (req, res) => res.json({ success: true, data: await devicesService.updateDevice(assertUuid(req.params.id), parseDevicePayload(req.body, true), req.user.id) });

const setStatus = async (req, res) => {
    assertUuid(req.params.id);
    if (!isPlainObject(req.body) || !['offline', 'maintenance'].includes(req.body.status)) throw createHttpError(400, 'Chỉ được đặt offline hoặc maintenance; trạng thái online được cập nhật qua heartbeat');
    return res.json({ success: true, data: await devicesService.setDeviceStatus(req.params.id, req.body.status, req.user.id) });
};

const setActive = async (req, res) => {
    assertUuid(req.params.id);
    if (!isPlainObject(req.body) || typeof req.body.is_active !== 'boolean') throw createHttpError(400, 'is_active phải là boolean');
    return res.json({ success: true, data: await devicesService.setDeviceActive(req.params.id, req.body.is_active, req.user.id) });
};

const remove = async (req, res) => res.json({ success: true, message: 'Thiết bị đã được vô hiệu hóa', data: await devicesService.deactivateDevice(assertUuid(req.params.id), req.user.id) });
const rotateCredential = async (req, res) => res.json({ success: true, message: 'Thông tin xác thực mới chỉ hiển thị một lần', data: await devicesService.rotateCredential(assertUuid(req.params.id), req.user.id) });

const listCommands = async (req, res) => {
    const result = await devicesService.listDeviceCommands(assertUuid(req.params.id), parsePagination(req.query));
    return res.json({ success: true, data: result.items, pagination: result.pagination });
};

const createCommand = async (req, res) => {
    assertUuid(req.params.id);
    if (!isPlainObject(req.body) || !commands.has(req.body.command) || Object.keys(req.body).some((field) => field !== 'command')) {
        throw createHttpError(400, 'Lệnh thiết bị không hợp lệ');
    }
    const data = await devicesService.createCommand({ deviceId: req.params.id, command: req.body.command, actorId: req.user.id });
    return res.status(202).json({ success: true, message: 'Lệnh đã xếp hàng chờ xác nhận từ thiết bị', data });
};

const listEvents = async (req, res) => {
    const result = await devicesService.listDeviceEvents(assertUuid(req.params.id), parsePagination(req.query));
    return res.json({ success: true, data: result.items, pagination: result.pagination });
};

const createStreamToken = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    const device = await devicesService.getDevice(deviceId);
    if (!device.is_active) throw createHttpError(409, 'Thiết bị đã bị vô hiệu hóa');
    return res.json({ success: true, data: streamHub.createStreamToken(deviceId, req.user.id) });
};

const stream = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    streamHub.verifyStreamToken(req.query.token, deviceId);
    if (streamHub.isStreamFull(deviceId)) {
        throw createHttpError(429, 'Quá số lượng người xem stream đồng thời trên thiết bị này');
    }

    req.socket?.setNoDelay?.(true);
    res.status(200);
    res.setHeader('Content-Type', 'multipart/x-mixed-replace; boundary=frame');
    res.setHeader('Content-Encoding', 'identity');
    res.setHeader('Cache-Control', 'no-store, no-cache, must-revalidate, private');
    res.setHeader('Pragma', 'no-cache');
    res.setHeader('X-Accel-Buffering', 'no');
    res.setHeader('Cross-Origin-Resource-Policy', 'cross-origin');
    if (typeof res.flushHeaders === 'function') res.flushHeaders();
    res.write('--frame\r\n');

    streamHub.addViewer(deviceId, res);

    let cleaned = false;
    const cleanup = () => {
        if (cleaned) return;
        cleaned = true;
        clearTimeout(maxSessionTimer);
        streamHub.removeViewer(deviceId, res);
    };

    const maxSessionTimer = setTimeout(() => {
        cleanup();
        if (!res.writableEnded && !res.destroyed) res.end();
    }, 5 * 60_000);
    if (typeof maxSessionTimer.unref === 'function') maxSessionTimer.unref();

    // Chỉ lắng nghe res ('close'/'error'); trên Node >= 16 req 'close' nổ ngay khi đọc xong GET header.
    res.on('close', cleanup);
    res.on('error', cleanup);
};

const streamFrame = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    const claims = streamHub.verifyStreamToken(req.query.token, deviceId);
    const viewerId = claims.vid || claims.uid || 'default';

    let afterSeq = 0;
    if (req.query.after_seq !== undefined) {
        const parsed = Number(req.query.after_seq);
        if (!Number.isFinite(parsed) || parsed < 0) throw createHttpError(400, 'after_seq không hợp lệ');
        afterSeq = Math.floor(parsed);
    }

    let waitMs = 8_000;
    if (req.query.wait_ms !== undefined) {
        const parsed = Number(req.query.wait_ms);
        if (!Number.isFinite(parsed) || parsed < 0) throw createHttpError(400, 'wait_ms không hợp lệ');
        waitMs = Math.min(10_000, Math.floor(parsed));
    }

    const abortController = new AbortController();
    const onClose = () => {
        if (!res.writableEnded) abortController.abort();
    };
    res.on('close', onClose);
    try {
        const frame = await streamHub.waitForNextFrame(deviceId, {
            viewerId,
            afterSeq,
            waitMs,
            signal: abortController.signal
        });
        if (res.writableEnded || res.destroyed) return undefined;
        if (!frame) return res.status(204).end();

        res.setHeader('Content-Type', 'image/jpeg');
        res.setHeader('Content-Length', String(frame.buffer.length));
        res.setHeader('Cache-Control', 'no-store, no-cache, must-revalidate, private');
        res.setHeader('Cross-Origin-Resource-Policy', 'cross-origin');
        res.setHeader('X-Frame-Seq', String(frame.seq));
        return res.status(200).send(frame.buffer);
    } finally {
        res.off('close', onClose);
    }
};

const streamEvents = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    const claims = streamHub.verifyStreamToken(req.query.token, deviceId);
    const viewerId = claims.vid || claims.uid || 'default';
    if (streamHub.isStreamFull(deviceId, viewerId)) {
        throw createHttpError(429, 'Quá số lượng người xem stream đồng thời trên thiết bị này');
    }

    req.socket?.setNoDelay?.(true);
    res.status(200);
    res.setHeader('Content-Type', 'text/event-stream; charset=utf-8');
    res.setHeader('Content-Encoding', 'identity');
    res.setHeader('Cache-Control', 'no-store, no-cache, must-revalidate, no-transform');
    res.setHeader('Pragma', 'no-cache');
    res.setHeader('Connection', 'keep-alive');
    res.setHeader('X-Accel-Buffering', 'no');
    res.setHeader('Cross-Origin-Resource-Policy', 'cross-origin');
    if (typeof res.flushHeaders === 'function') res.flushHeaders();
    res.write(': connected\n\n');

    streamHub.addSseViewer(deviceId, res, viewerId);

    let cleaned = false;
    const cleanup = () => {
        if (cleaned) return;
        cleaned = true;
        clearInterval(keepAliveTimer);
        clearTimeout(maxSessionTimer);
        streamHub.removeSseViewer(deviceId, res, viewerId);
    };

    const keepAliveTimer = setInterval(() => {
        if (!res.writableEnded && !res.destroyed) {
            res.write(': ping\n\n');
        }
    }, 15_000);
    if (typeof keepAliveTimer.unref === 'function') keepAliveTimer.unref();

    const maxSessionTimer = setTimeout(() => {
        cleanup();
        if (!res.writableEnded && !res.destroyed) res.end();
    }, 5 * 60_000);
    if (typeof maxSessionTimer.unref === 'function') maxSessionTimer.unref();

    // Chỉ lắng nghe res ('close'/'error'); trên Node >= 16 req 'close' nổ ngay khi đọc xong GET header.
    res.on('close', cleanup);
    res.on('error', cleanup);
};

const stopStream = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    const token = req.query.token || req.body?.token;
    const claims = streamHub.verifyStreamToken(token, deviceId);
    const viewerId = claims.vid || claims.uid || 'default';
    streamHub.releaseViewerLease(deviceId, viewerId);
    return res.json({ success: true });
};

const listBiometrics = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    return res.json({ success: true, data: await biometricsService.listDeviceBiometrics(deviceId) });
};

const captureBiometric = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    if (!isPlainObject(req.body) || !['face', 'palm'].includes(req.body.modality)) {
        throw createHttpError(400, 'modality chỉ nhận face hoặc palm');
    }
    let slotIndex = null;
    if (req.body.slot_index !== undefined && req.body.slot_index !== null) {
        slotIndex = Number(req.body.slot_index);
        if (!Number.isInteger(slotIndex) || slotIndex < 0 || slotIndex > 4) {
            throw createHttpError(400, 'slot_index phải từ 0 đến 4');
        }
    }

    const device = await devicesService.getDevice(deviceId);
    if (!device.is_active) throw createHttpError(409, 'Thiết bị đã bị vô hiệu hóa');
    if (device.status !== 'online') throw createHttpError(409, 'Thiết bị đang ngoại tuyến, không thể chụp ảnh trực tiếp');

    const result = await streamHub.requestCapture(deviceId, {
        modality: req.body.modality,
        slotIndex,
        timeoutMs: 20_000
    });
    return res.json({ success: true, data: result });
};

const saveBiometricSlot = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    const data = await biometricsService.saveDeviceSlot({
        deviceId,
        rawSlotIndex: req.params.slotIndex,
        body: req.body,
        actorId: req.user.id
    });
    return res.json({ success: true, message: 'Đã lưu thông tin và đồng bộ sinh trắc học xuống thiết bị', data });
};

const deleteBiometricSlot = async (req, res) => {
    const deviceId = assertUuid(req.params.id);
    const data = await biometricsService.deleteDeviceSlot({
        deviceId,
        rawSlotIndex: req.params.slotIndex,
        actorId: req.user.id
    });
    return res.json({ success: true, message: 'Đã xóa slot sinh trắc học', data });
};

module.exports = {
    list,
    get,
    status,
    create,
    update,
    setStatus,
    setActive,
    remove,
    rotateCredential,
    listCommands,
    createCommand,
    listEvents,
    createStreamToken,
    stream,
    streamFrame,
    streamEvents,
    stopStream,
    listBiometrics,
    captureBiometric,
    saveBiometricSlot,
    deleteBiometricSlot
};
