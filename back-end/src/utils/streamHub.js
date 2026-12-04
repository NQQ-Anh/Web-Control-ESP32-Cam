const crypto = require('crypto');
const jwt = require('jsonwebtoken');
const { createHttpError } = require('./http');
const { notifyDeviceCommand } = require('./commandBus');

const MAX_VIEWERS_PER_DEVICE = 2;
const MAX_FRAME_BYTES = 64 * 1024;
const STREAM_IDLE_MS = 90_000;
const LAST_FRAME_REPLAY_MS = 3_000;
const MAX_WRITABLE_BACKLOG_BYTES = 128 * 1024;

let fallbackStreamSecret = null;
const devicesState = new Map();
const captureRequests = new Map();

const streamSecret = () => {
    const configured = process.env.STREAM_TOKEN_SECRET || process.env.DEVICE_TOKEN_SECRET || process.env.DEVICE_JWT_SECRET;
    if (configured && configured.length >= 32) return configured;
    if (!fallbackStreamSecret) fallbackStreamSecret = crypto.randomBytes(32).toString('hex');
    return fallbackStreamSecret;
};

const getOrCreateDeviceState = (deviceId) => {
    let state = devicesState.get(deviceId);
    if (!state) {
        state = { viewers: new Set(), lastFrame: null, lastFrameAt: 0, idleTimer: null };
        devicesState.set(deviceId, state);
    }
    return state;
};

const scheduleIdleCleanup = (deviceId, state) => {
    if (state.idleTimer) clearTimeout(state.idleTimer);
    if (state.viewers.size === 0) {
        state.idleTimer = null;
        return;
    }
    state.idleTimer = setTimeout(() => {
        const latest = devicesState.get(deviceId);
        if (!latest) return;
        for (const res of Array.from(latest.viewers)) {
            try {
                if (!res.writableEnded && !res.destroyed) res.end();
            } catch {
                // Ignore closed sockets during idle sweep.
            }
        }
        latest.viewers.clear();
        latest.lastFrame = null;
        latest.lastFrameAt = 0;
        latest.idleTimer = null;
        devicesState.delete(deviceId);
    }, STREAM_IDLE_MS);
    if (typeof state.idleTimer.unref === 'function') state.idleTimer.unref();
};

const createStreamToken = (deviceId, userId) => {
    const token = jwt.sign(
        { type: 'stream', uid: userId || null },
        streamSecret(),
        {
            subject: deviceId,
            issuer: 'face-access-control-api',
            audience: 'face-access-control-stream',
            expiresIn: '5m'
        }
    );
    return { token, expires_in: 300 };
};

const verifyStreamToken = (token, deviceId) => {
    if (typeof token !== 'string' || !token.trim()) {
        throw createHttpError(401, 'Thiếu token xem trực tiếp');
    }
    let claims;
    try {
        claims = jwt.verify(token.trim(), streamSecret(), {
            issuer: 'face-access-control-api',
            audience: 'face-access-control-stream'
        });
    } catch {
        throw createHttpError(401, 'Token xem trực tiếp không hợp lệ hoặc đã hết hạn');
    }
    if (claims.type !== 'stream' || claims.sub !== deviceId) {
        throw createHttpError(401, 'Token xem trực tiếp không thuộc thiết bị này');
    }
    return claims;
};

const writeMjpegFrame = (res, buffer) => {
    const header = `--frame\r\nContent-Type: image/jpeg\r\nContent-Length: ${buffer.length}\r\n\r\n`;
    res.write(header);
    res.write(buffer);
    res.write('\r\n');
};

const addViewer = (deviceId, res) => {
    const state = getOrCreateDeviceState(deviceId);
    if (state.viewers.size >= MAX_VIEWERS_PER_DEVICE) {
        throw createHttpError(429, 'Quá số lượng người xem stream đồng thời trên thiết bị này');
    }
    const prevCount = state.viewers.size;
    state.viewers.add(res);
    scheduleIdleCleanup(deviceId, state);

    if (prevCount === 0) {
        notifyDeviceCommand(deviceId);
    }

    if (state.lastFrame && Date.now() - state.lastFrameAt <= LAST_FRAME_REPLAY_MS) {
        try {
            if (!res.writableEnded && !res.destroyed) {
                writeMjpegFrame(res, state.lastFrame);
            }
        } catch {
            // Viewer closed immediately.
        }
    }
    return state.viewers.size;
};

const removeViewer = (deviceId, res) => {
    const state = devicesState.get(deviceId);
    if (!state) return 0;
    state.viewers.delete(res);
    if (state.viewers.size === 0) {
        if (state.idleTimer) clearTimeout(state.idleTimer);
        state.idleTimer = null;
        state.lastFrame = null;
        state.lastFrameAt = 0;
        devicesState.delete(deviceId);
        return 0;
    }
    scheduleIdleCleanup(deviceId, state);
    return state.viewers.size;
};

const publishFrame = (deviceId, buffer) => {
    if (!Buffer.isBuffer(buffer) || buffer.length < 4) {
        throw createHttpError(400, 'Khung hình JPEG không hợp lệ');
    }
    if (buffer.length > MAX_FRAME_BYTES) {
        throw createHttpError(413, 'Khung hình vượt quá giới hạn 64 KB');
    }
    if (buffer[0] !== 0xFF || buffer[1] !== 0xD8) {
        throw createHttpError(400, 'Dữ liệu ảnh không phải định dạng JPEG');
    }

    const state = devicesState.get(deviceId);
    if (!state || state.viewers.size === 0) {
        return { stream_active: false, viewer_count: 0 };
    }

    state.lastFrame = buffer;
    state.lastFrameAt = Date.now();
    scheduleIdleCleanup(deviceId, state);

    for (const res of Array.from(state.viewers)) {
        if (res.writableEnded || res.destroyed) {
            state.viewers.delete(res);
            continue;
        }
        if ((res.writableLength || 0) > MAX_WRITABLE_BACKLOG_BYTES) {
            continue;
        }
        try {
            writeMjpegFrame(res, buffer);
        } catch {
            state.viewers.delete(res);
        }
    }

    if (state.viewers.size === 0) {
        removeViewer(deviceId, null);
        return { stream_active: false, viewer_count: 0 };
    }
    return { stream_active: true, viewer_count: state.viewers.size };
};

const isStreamActive = (deviceId) => {
    const state = devicesState.get(deviceId);
    return Boolean(state && state.viewers.size > 0);
};

const isStreamFull = (deviceId) => {
    const state = devicesState.get(deviceId);
    return Boolean(state && state.viewers.size >= MAX_VIEWERS_PER_DEVICE);
};

const requestCapture = (deviceId, { modality, slotIndex = null, timeoutMs = 15_000 } = {}) => {
    const previous = captureRequests.get(deviceId);
    if (previous) {
        clearTimeout(previous.timer);
        captureRequests.delete(deviceId);
        previous.reject(createHttpError(409, 'Có một yêu cầu chụp mẫu mới thay thế yêu cầu trước'));
    }

    const requestId = crypto.randomUUID();
    const boundedTimeout = Math.min(25_000, Math.max(2_000, Number(timeoutMs) || 15_000));

    return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
            const current = captureRequests.get(deviceId);
            if (current && current.request_id === requestId) {
                captureRequests.delete(deviceId);
            }
            reject(createHttpError(504, 'Thiết bị không phản hồi chụp ảnh kịp thời'));
        }, boundedTimeout);
        if (typeof timer.unref === 'function') timer.unref();

        captureRequests.set(deviceId, {
            request_id: requestId,
            modality,
            slot_index: slotIndex,
            created_at: new Date().toISOString(),
            resolve,
            reject,
            timer
        });

        notifyDeviceCommand(deviceId);
    });
};

const completeCapture = (deviceId, requestId, payload) => {
    const active = captureRequests.get(deviceId);
    if (!active || active.request_id !== requestId) {
        return false;
    }
    clearTimeout(active.timer);
    captureRequests.delete(deviceId);

    if (payload && payload.ok === false) {
        active.reject(createHttpError(422, payload.error_message || 'Không phát hiện được mẫu sinh trắc học rõ nét'));
        return true;
    }

    active.resolve(payload);
    return true;
};

const getDeviceSessionMeta = (deviceId) => {
    const activeCapture = captureRequests.get(deviceId);
    return {
        stream_active: isStreamActive(deviceId),
        capture_request: activeCapture
            ? {
                request_id: activeCapture.request_id,
                modality: activeCapture.modality,
                slot_index: activeCapture.slot_index
            }
            : null
    };
};

const resetStreamHub = () => {
    for (const [, state] of devicesState.entries()) {
        if (state.idleTimer) clearTimeout(state.idleTimer);
        state.viewers.clear();
        state.lastFrame = null;
    }
    devicesState.clear();
    for (const [, req] of captureRequests.entries()) {
        clearTimeout(req.timer);
    }
    captureRequests.clear();
};

module.exports = {
    MAX_VIEWERS_PER_DEVICE,
    MAX_FRAME_BYTES,
    createStreamToken,
    verifyStreamToken,
    addViewer,
    removeViewer,
    publishFrame,
    isStreamActive,
    isStreamFull,
    requestCapture,
    completeCapture,
    getDeviceSessionMeta,
    resetStreamHub
};
