const devicesService = require('../services/devices.service');
const deviceApiService = require('../services/deviceApi.service');
const biometricsService = require('../services/biometrics.service');
const streamHub = require('../utils/streamHub');
const { getDeviceCommandSeq } = require('../utils/commandBus');
const { parseSingleVectorPayload } = require('../utils/biometricVectors');
const { createHttpError, isPlainObject, assertUuid } = require('../utils/http');

const authenticate = async (req, res) => {
    if (!isPlainObject(req.body)) throw createHttpError(400, 'Dữ liệu xác thực thiết bị không hợp lệ');
    const deviceId = assertUuid(req.body.device_id, 'device_id');
    if (typeof req.body.credential !== 'string' || req.body.credential.length < 32 || req.body.credential.length > 256) {
        throw createHttpError(401, 'Thông tin xác thực thiết bị không hợp lệ');
    }
    const accessToken = await devicesService.authenticateDevice(deviceId, req.body.credential);
    return res.json({ success: true, data: { access_token: accessToken, token_type: 'Bearer', expires_in: 300 } });
};

const sync = async (req, res) => {
    let sinceVersion;
    if (req.query.since_version !== undefined) {
        sinceVersion = Number(req.query.since_version);
        if (!Number.isSafeInteger(sinceVersion) || sinceVersion < 0) throw createHttpError(400, 'since_version không hợp lệ');
    }
    return res.json(await deviceApiService.syncDevice(req.device.id, sinceVersion));
};

const heartbeat = async (req, res) => {
    if (!isPlainObject(req.body)) throw createHttpError(400, 'Heartbeat không hợp lệ');
    const unknown = Object.keys(req.body).filter((field) => !['firmware_version', 'door_state'].includes(field));
    if (unknown.length) throw createHttpError(400, 'Heartbeat chứa trường không được hỗ trợ');
    if (req.body.firmware_version !== undefined && (typeof req.body.firmware_version !== 'string' || req.body.firmware_version.length > 100)) {
        throw createHttpError(400, 'firmware_version không hợp lệ');
    }
    if (req.body.door_state !== undefined && !['locked', 'unlocked', 'unknown'].includes(req.body.door_state)) {
        throw createHttpError(400, 'door_state chỉ nhận locked, unlocked hoặc unknown');
    }
    const data = await deviceApiService.heartbeat(req.device.id, req.body);
    return res.json({ success: true, data });
};

const pendingCommands = async (req, res) => {
    let waitMs = 0;
    if (req.query.wait_ms !== undefined) {
        const parsed = Number(req.query.wait_ms);
        if (!Number.isFinite(parsed) || parsed < 0) throw createHttpError(400, 'wait_ms không hợp lệ');
        waitMs = Math.min(25_000, Math.floor(parsed));
    }
    const abortController = new AbortController();
    const onClose = () => {
        if (!res.writableEnded) abortController.abort();
    };
    res.on('close', onClose);
    try {
        const result = await deviceApiService.pollDeviceChannel(req.device.id, { waitMs, signal: abortController.signal });
        if (!res.writableEnded && !res.destroyed) {
            return res.json({ success: true, data: result.commands, meta: result.meta });
        }
        return undefined;
    } finally {
        res.off('close', onClose);
    }
};

const accessEvent = async (req, res) => {
    const idempotencyKey = req.get('idempotency-key');
    if (typeof idempotencyKey !== 'string' || !/^[a-zA-Z0-9_-]{16,128}$/.test(idempotencyKey)) {
        throw createHttpError(400, 'Idempotency-Key hợp lệ là bắt buộc');
    }
    if (!isPlainObject(req.body)) throw createHttpError(400, 'Sự kiện truy cập không hợp lệ');
    const allowed = ['user_id', 'decision', 'confidence', 'event_source', 'reason', 'occurred_at'];
    if (Object.keys(req.body).some((field) => !allowed.includes(field))) throw createHttpError(400, 'Sự kiện chứa trường không được hỗ trợ');
    if (!['allowed', 'denied'].includes(req.body.decision)) throw createHttpError(400, 'decision chỉ nhận allowed hoặc denied');
    if (req.body.user_id !== undefined && req.body.user_id !== null) assertUuid(req.body.user_id, 'user_id');
    if (req.body.event_source !== undefined && !['face', 'palm'].includes(req.body.event_source)) {
        throw createHttpError(400, 'event_source chỉ nhận face hoặc palm');
    }
    if (req.body.confidence !== undefined && req.body.confidence !== null && (typeof req.body.confidence !== 'number' || !Number.isFinite(req.body.confidence) || req.body.confidence < 0 || req.body.confidence > 1)) {
        throw createHttpError(400, 'confidence phải nằm trong khoảng 0 đến 1');
    }
    if (req.body.reason !== undefined && (typeof req.body.reason !== 'string' || req.body.reason.length > 255)) throw createHttpError(400, 'reason không hợp lệ');
    const result = await deviceApiService.recordAccessEvent(req.device.id, idempotencyKey, req.body);
    return res.status(result.duplicate ? 200 : 201).json({ success: true, duplicate: result.duplicate, data: result.event });
};

const acknowledge = async (req, res) => {
    assertUuid(req.params.id, 'command_id');
    const body = req.body;
    if (!isPlainObject(body) || !['acknowledged', 'failed'].includes(body.status)) throw createHttpError(400, 'status phải là acknowledged hoặc failed');
    const allowed = ['status', 'response', 'error_message'];
    if (Object.keys(body).some((field) => !allowed.includes(field))) throw createHttpError(400, 'Phản hồi lệnh chứa trường không được hỗ trợ');
    if (body.error_message !== undefined && (typeof body.error_message !== 'string' || body.error_message.length > 255)) throw createHttpError(400, 'error_message không hợp lệ');
    if (body.response !== undefined && body.response !== null) {
        if (!isPlainObject(body.response) || Buffer.byteLength(JSON.stringify(body.response), 'utf8') > 4096) throw createHttpError(400, 'response phải là object tối đa 4 KB');
    }
    const data = await deviceApiService.acknowledgeCommand(req.device.id, req.params.id, body);
    return res.json({ success: true, data });
};

const enrollmentResult = async (req, res) => {
    assertUuid(req.params.id, 'enrollment_id');
    if (!isPlainObject(req.body) || !['completed', 'failed'].includes(req.body.status) || Object.keys(req.body).some((field) => field !== 'status')) {
        throw createHttpError(400, 'Kết quả enrollment chỉ nhận completed hoặc failed');
    }
    const data = await deviceApiService.recordEnrollmentResult(req.device.id, req.params.id, req.body.status);
    return res.json({ success: true, data });
};

const streamFrame = async (req, res) => {
    const result = streamHub.publishFrame(req.device.id, req.body);
    const meta = streamHub.getDeviceSessionMeta(req.device.id);
    return res.json({
        success: true,
        ...result,
        capture_request: meta.capture_request,
        cmd_seq: getDeviceCommandSeq(req.device.id)
    });
};

const captureResult = async (req, res) => {
    assertUuid(req.params.requestId, 'requestId');
    if (!isPlainObject(req.body)) throw createHttpError(400, 'Kết quả chụp mẫu không hợp lệ');

    const ok = req.body.ok !== false;
    if (!ok) {
        const matched = streamHub.completeCapture(req.device.id, req.params.requestId, {
            ok: false,
            error_message: typeof req.body.error_message === 'string' ? req.body.error_message : 'Không phát hiện được mẫu hợp lệ'
        });
        return res.json({ success: true, matched });
    }

    if (!['face', 'palm'].includes(req.body.modality)) {
        throw createHttpError(400, 'modality chỉ nhận face hoặc palm');
    }
    const vector = parseSingleVectorPayload(req.body);
    const quality = typeof req.body.quality === 'number' && Number.isFinite(req.body.quality)
        ? Math.min(1, Math.max(0, req.body.quality))
        : null;

    const matched = streamHub.completeCapture(req.device.id, req.params.requestId, {
        ok: true,
        modality: req.body.modality,
        dim: vector.length,
        vector,
        quality
    });

    return res.json({ success: true, matched });
};

const getBiometricSlot = async (req, res) => {
    const format = req.query.format === 'json' ? 'json' : 'b64';
    const data = await biometricsService.getDeviceSlotForEsp32(req.device.id, req.params.slotIndex, format);
    return res.json({ success: true, data });
};

const syncOfflineSlot = async (req, res) => {
    const data = await biometricsService.upsertOfflineSlotFromDevice(req.device.id, req.params.slotIndex, req.body);
    return res.json({ success: true, data });
};

module.exports = {
    authenticate,
    sync,
    heartbeat,
    pendingCommands,
    accessEvent,
    acknowledge,
    enrollmentResult,
    streamFrame,
    captureResult,
    getBiometricSlot,
    syncOfflineSlot
};
