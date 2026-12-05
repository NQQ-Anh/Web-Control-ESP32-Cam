const crypto = require('crypto');
const jwt = require('jsonwebtoken');
const { createHttpError } = require('./http');
const { notifyDeviceCommand } = require('./commandBus');

const MAX_VIEWERS_PER_DEVICE = 2;
const MAX_FRAME_BYTES = 64 * 1024;
const STREAM_IDLE_MS = 90_000;
const LAST_FRAME_REPLAY_MS = 10_000;
const MAX_WRITABLE_BACKLOG_BYTES = 128 * 1024;
const DEFAULT_LEASE_TTL_MS = 15_000;

let fallbackStreamSecret = null;
const devicesState = new Map();
const captureRequests = new Map();
const devicePublishers = new Map();
const stopGraceTimers = new Map();

const cancelStopGrace = (deviceId) => {
    const timer = stopGraceTimers.get(deviceId);
    if (timer) {
        clearTimeout(timer);
        stopGraceTimers.delete(deviceId);
    }
};

const streamSecret = () => {
    const configured = process.env.STREAM_TOKEN_SECRET || process.env.DEVICE_TOKEN_SECRET || process.env.DEVICE_JWT_SECRET;
    if (configured && configured.length >= 32) return configured;
    if (!fallbackStreamSecret) fallbackStreamSecret = crypto.randomBytes(32).toString('hex');
    return fallbackStreamSecret;
};

const getOrCreateDeviceState = (deviceId) => {
    let state = devicesState.get(deviceId);
    if (!state) {
        state = {
            viewers: new Set(),
            sseViewers: new Map(),
            wsViewers: new Map(),
            leases: new Map(),
            frameWaiters: new Set(),
            frameSeq: 0,
            lastFrame: null,
            lastFrameAt: 0,
            idleTimer: null
        };
        devicesState.set(deviceId, state);
    }
    return state;
};

const pruneExpiredLeases = (state, now = Date.now()) => {
    for (const [vid, expiresAt] of state.leases.entries()) {
        if (expiresAt <= now) state.leases.delete(vid);
    }
};

const activeViewerCount = (state, now = Date.now()) => {
    pruneExpiredLeases(state, now);
    return state.viewers.size + state.sseViewers.size + state.wsViewers.size + state.leases.size;
};

const clearDeviceIfIdle = (deviceId, state, { graceMs = 0 } = {}) => {
    if (activeViewerCount(state) > 0) return false;
    if (state.idleTimer) clearTimeout(state.idleTimer);
    state.idleTimer = null;
    state.lastFrame = null;
    state.lastFrameAt = 0;
    const waiters = Array.from(state.frameWaiters);
    state.frameWaiters.clear();
    devicesState.delete(deviceId);
    for (const notify of waiters) notify(null);
    cancelStopGrace(deviceId);
    if (graceMs > 0) {
        const graceTimer = setTimeout(() => {
            stopGraceTimers.delete(deviceId);
            if (!isStreamActive(deviceId)) {
                pushDeviceControl(deviceId);
            }
        }, graceMs);
        if (typeof graceTimer.unref === 'function') graceTimer.unref();
        stopGraceTimers.set(deviceId, graceTimer);
    } else {
        pushDeviceControl(deviceId);
    }
    return true;
};

const scheduleIdleCleanup = (deviceId, state) => {
    if (state.idleTimer) clearTimeout(state.idleTimer);
    if (activeViewerCount(state) === 0) {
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
        for (const res of Array.from(latest.sseViewers.values())) {
            try {
                if (!res.writableEnded && !res.destroyed) res.end();
            } catch {
                // Ignore closed SSE sockets during idle sweep.
            }
        }
        for (const ws of Array.from(latest.wsViewers.values())) {
            try {
                if (typeof ws.close === 'function') ws.close(1000, 'Idle timeout');
            } catch {
                // Ignore closed WS sockets during idle sweep.
            }
        }
        latest.viewers.clear();
        latest.sseViewers.clear();
        latest.wsViewers.clear();
        latest.leases.clear();
        latest.lastFrame = null;
        latest.lastFrameAt = 0;
        latest.idleTimer = null;
        const waiters = Array.from(latest.frameWaiters);
        latest.frameWaiters.clear();
        devicesState.delete(deviceId);
        for (const notify of waiters) notify(null);
        pushDeviceControl(deviceId);
    }, STREAM_IDLE_MS);
    if (typeof state.idleTimer.unref === 'function') state.idleTimer.unref();
};

const createStreamToken = (deviceId, userId) => {
    const viewerId = crypto.randomUUID();
    const token = jwt.sign(
        { type: 'stream', uid: userId || null, vid: viewerId },
        streamSecret(),
        {
            subject: deviceId,
            issuer: 'face-access-control-api',
            audience: 'face-access-control-stream',
            expiresIn: '5m'
        }
    );
    return { token, expires_in: 300, viewer_id: viewerId };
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

const buildMjpegChunk = (buffer) => {
    const header = Buffer.from(
        `Content-Type: image/jpeg\r\nContent-Length: ${buffer.length}\r\n\r\n`,
        'latin1'
    );
    const footer = Buffer.from('\r\n--frame\r\n', 'latin1');
    return Buffer.concat([header, buffer, footer]);
};

const writeMjpegFrame = (res, buffer) => {
    res.write(buildMjpegChunk(buffer));
};

const writeSseFrame = (res, seq, buffer) => {
    res.write(`id: ${seq}\nevent: frame\ndata: ${buffer.toString('base64')}\n\n`);
};

const addSseViewer = (deviceId, res, viewerId = 'default') => {
    cancelStopGrace(deviceId);
    const id = String(viewerId || 'default');
    const state = getOrCreateDeviceState(deviceId);
    const existing = state.sseViewers.get(id);
    const prevCount = activeViewerCount(state);

    if (!existing && prevCount >= MAX_VIEWERS_PER_DEVICE) {
        throw createHttpError(429, 'Quá số lượng người xem stream đồng thời trên thiết bị này');
    }

    if (existing && existing !== res) {
        try {
            if (!existing.writableEnded && !existing.destroyed) existing.end();
        } catch {
            // Ignore stale SSE socket cleanup errors.
        }
    }

    state.sseViewers.set(id, res);
    scheduleIdleCleanup(deviceId, state);

    if (prevCount === 0) {
        notifyDeviceCommand(deviceId);
    }

    if (state.lastFrame && Date.now() - state.lastFrameAt <= LAST_FRAME_REPLAY_MS) {
        try {
            if (!res.writableEnded && !res.destroyed) {
                writeSseFrame(res, state.frameSeq || 1, state.lastFrame);
            }
        } catch {
            // Viewer closed immediately.
        }
    }
    return activeViewerCount(state);
};

const removeSseViewer = (deviceId, res, viewerId = null) => {
    const state = devicesState.get(deviceId);
    if (!state) return 0;
    if (viewerId !== null && viewerId !== undefined) {
        const id = String(viewerId);
        if (!res || state.sseViewers.get(id) === res) {
            state.sseViewers.delete(id);
        }
    } else if (res) {
        for (const [id, entry] of state.sseViewers.entries()) {
            if (entry === res) state.sseViewers.delete(id);
        }
    }
    if (clearDeviceIfIdle(deviceId, state)) return 0;
    scheduleIdleCleanup(deviceId, state);
    return activeViewerCount(state);
};

const addWsViewer = (deviceId, ws, viewerId = 'default') => {
    cancelStopGrace(deviceId);
    const id = String(viewerId || 'default');
    const state = getOrCreateDeviceState(deviceId);
    const existing = state.wsViewers.get(id);
    const prevCount = activeViewerCount(state);

    if (!existing && prevCount >= MAX_VIEWERS_PER_DEVICE) {
        throw createHttpError(429, 'Quá số lượng người xem stream đồng thời trên thiết bị này');
    }

    if (existing && existing !== ws) {
        try {
            if (typeof existing.close === 'function') existing.close(1000, 'Replaced by reconnect');
        } catch {
            // Ignore stale WS cleanup errors.
        }
    }

    state.wsViewers.set(id, ws);
    scheduleIdleCleanup(deviceId, state);

    if (prevCount === 0) {
        notifyDeviceCommand(deviceId);
        pushDeviceControl(deviceId);
    }

    if (state.lastFrame && Date.now() - state.lastFrameAt <= LAST_FRAME_REPLAY_MS) {
        try {
            if (ws.readyState === 1) {
                ws.send(state.lastFrame, { binary: true, compress: false });
            }
        } catch {
            // Viewer closed immediately.
        }
    }
    return activeViewerCount(state);
};

const removeWsViewer = (deviceId, ws, viewerId = null, options = {}) => {
    const state = devicesState.get(deviceId);
    if (!state) return 0;
    if (viewerId !== null && viewerId !== undefined) {
        const id = String(viewerId);
        if (!ws || state.wsViewers.get(id) === ws) {
            state.wsViewers.delete(id);
        }
    } else if (ws) {
        for (const [id, entry] of state.wsViewers.entries()) {
            if (entry === ws) state.wsViewers.delete(id);
        }
    }
    if (clearDeviceIfIdle(deviceId, state, { graceMs: options.graceMs || 0 })) return 0;
    scheduleIdleCleanup(deviceId, state);
    return activeViewerCount(state);
};

const setDevicePublisher = (deviceId, ws) => {
    const existing = devicePublishers.get(deviceId);
    if (existing && existing !== ws) {
        try {
            if (typeof existing.close === 'function') existing.close(1000, 'Replaced by new device stream');
        } catch {
            // Ignore stale device WS cleanup errors.
        }
    }
    devicePublishers.set(deviceId, ws);
};

const clearDevicePublisher = (deviceId, ws) => {
    if (!ws || devicePublishers.get(deviceId) === ws) {
        devicePublishers.delete(deviceId);
    }
};

function pushDeviceControl(deviceId, extra = {}) {
    const ws = devicePublishers.get(deviceId);
    if (!ws || ws.readyState !== 1) return false;
    try {
        ws.send(JSON.stringify({ type: 'ctrl', ...getDeviceSessionMeta(deviceId), ...extra }));
        return true;
    } catch {
        devicePublishers.delete(deviceId);
        return false;
    }
}

const getFrameSeq = (deviceId) => devicesState.get(deviceId)?.frameSeq || 0;

const addViewer = (deviceId, res) => {
    cancelStopGrace(deviceId);
    const state = getOrCreateDeviceState(deviceId);
    const prevCount = activeViewerCount(state);
    if (prevCount >= MAX_VIEWERS_PER_DEVICE) {
        throw createHttpError(429, 'Quá số lượng người xem stream đồng thời trên thiết bị này');
    }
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
    return activeViewerCount(state);
};

const removeViewer = (deviceId, res) => {
    const state = devicesState.get(deviceId);
    if (!state) return 0;
    state.viewers.delete(res);
    if (clearDeviceIfIdle(deviceId, state)) return 0;
    scheduleIdleCleanup(deviceId, state);
    return activeViewerCount(state);
};

const touchViewerLease = (deviceId, viewerId, ttlMs = DEFAULT_LEASE_TTL_MS) => {
    cancelStopGrace(deviceId);
    const id = String(viewerId || 'default');
    const state = getOrCreateDeviceState(deviceId);
    const now = Date.now();
    const prevCount = activeViewerCount(state, now);
    const alreadyActive = state.leases.has(id);

    if (!alreadyActive && prevCount >= MAX_VIEWERS_PER_DEVICE) {
        throw createHttpError(429, 'Quá số lượng người xem stream đồng thời trên thiết bị này');
    }

    state.leases.set(id, now + Math.max(2_000, Number(ttlMs) || DEFAULT_LEASE_TTL_MS));
    scheduleIdleCleanup(deviceId, state);

    if (prevCount === 0) {
        notifyDeviceCommand(deviceId);
    }
    return activeViewerCount(state, now);
};

const releaseViewerLease = (deviceId, viewerId) => {
    cancelStopGrace(deviceId);
    const state = devicesState.get(deviceId);
    if (!state) return 0;
    const id = String(viewerId || 'default');
    state.leases.delete(id);
    const sseRes = state.sseViewers.get(id);
    if (sseRes) {
        state.sseViewers.delete(id);
        try {
            if (!sseRes.writableEnded && !sseRes.destroyed) sseRes.end();
        } catch {
            // Ignore closed SSE response.
        }
    }
    const ws = state.wsViewers.get(id);
    if (ws) {
        state.wsViewers.delete(id);
        try {
            if (typeof ws.close === 'function') ws.close(1000, 'Viewer stopped stream');
        } catch {
            // Ignore closed WS viewer.
        }
    }
    if (clearDeviceIfIdle(deviceId, state)) return 0;
    scheduleIdleCleanup(deviceId, state);
    return activeViewerCount(state);
};

const waitForNextFrame = (deviceId, { viewerId, afterSeq = 0, waitMs = 8_000, signal } = {}) => {
    touchViewerLease(deviceId, viewerId);
    const state = getOrCreateDeviceState(deviceId);
    const since = Math.max(0, Number(afterSeq) || 0);

    if (state.lastFrame && state.frameSeq > since && Date.now() - state.lastFrameAt <= LAST_FRAME_REPLAY_MS) {
        return Promise.resolve({ buffer: state.lastFrame, seq: state.frameSeq });
    }

    const boundedWait = Math.min(10_000, Math.max(0, Number(waitMs) || 0));
    if (boundedWait === 0 || signal?.aborted) {
        return Promise.resolve(null);
    }

    return new Promise((resolve) => {
        const cleanup = () => {
            clearTimeout(timer);
            signal?.removeEventListener('abort', onAbort);
            state.frameWaiters.delete(entry);
        };

        const finish = (frame) => {
            cleanup();
            resolve(frame);
        };

        const onAbort = () => finish(null);
        const timer = setTimeout(() => finish(null), boundedWait);
        if (typeof timer.unref === 'function') timer.unref();
        const entry = (frame) => finish(frame);

        state.frameWaiters.add(entry);
        signal?.addEventListener('abort', onAbort, { once: true });
    });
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
    if (!state || activeViewerCount(state) === 0) {
        if (state) clearDeviceIfIdle(deviceId, state);
        return { stream_active: false, viewer_count: 0 };
    }

    state.frameSeq += 1;
    state.lastFrame = buffer;
    state.lastFrameAt = Date.now();
    scheduleIdleCleanup(deviceId, state);

    const framePayload = { buffer, seq: state.frameSeq };
    if (state.frameWaiters.size > 0) {
        const waiters = Array.from(state.frameWaiters);
        state.frameWaiters.clear();
        for (const notify of waiters) notify(framePayload);
    }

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

    for (const [id, sseRes] of Array.from(state.sseViewers.entries())) {
        if (sseRes.writableEnded || sseRes.destroyed) {
            state.sseViewers.delete(id);
            continue;
        }
        if ((sseRes.writableLength || 0) > MAX_WRITABLE_BACKLOG_BYTES) {
            continue;
        }
        try {
            writeSseFrame(sseRes, state.frameSeq, buffer);
        } catch {
            state.sseViewers.delete(id);
        }
    }

    for (const [id, ws] of Array.from(state.wsViewers.entries())) {
        if (ws.readyState !== 1) {
            state.wsViewers.delete(id);
            continue;
        }
        if ((ws.bufferedAmount || 0) > MAX_WRITABLE_BACKLOG_BYTES) {
            continue;
        }
        try {
            ws.send(buffer, { binary: true, compress: false });
        } catch {
            state.wsViewers.delete(id);
        }
    }

    const count = activeViewerCount(state);
    if (count === 0) {
        clearDeviceIfIdle(deviceId, state);
        return { stream_active: false, viewer_count: 0 };
    }
    return { stream_active: true, viewer_count: count };
};

const isStreamActive = (deviceId) => {
    const state = devicesState.get(deviceId);
    if (!state) return false;
    return activeViewerCount(state) > 0;
};

const isStreamFull = (deviceId, viewerId = null) => {
    const state = devicesState.get(deviceId);
    if (!state) return false;
    const count = activeViewerCount(state);
    if (viewerId) {
        const id = String(viewerId);
        if (state.leases.has(id) || state.sseViewers.has(id) || state.wsViewers.has(id)) return false;
    }
    return count >= MAX_VIEWERS_PER_DEVICE;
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
        pushDeviceControl(deviceId);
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
    for (const timer of stopGraceTimers.values()) {
        clearTimeout(timer);
    }
    stopGraceTimers.clear();
    for (const [, state] of devicesState.entries()) {
        if (state.idleTimer) clearTimeout(state.idleTimer);
        state.viewers.clear();
        state.sseViewers.clear();
        state.wsViewers.clear();
        state.leases.clear();
        state.frameWaiters.clear();
        state.lastFrame = null;
    }
    devicesState.clear();
    devicePublishers.clear();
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
    addSseViewer,
    removeSseViewer,
    addWsViewer,
    removeWsViewer,
    setDevicePublisher,
    clearDevicePublisher,
    pushDeviceControl,
    getFrameSeq,
    touchViewerLease,
    releaseViewerLease,
    waitForNextFrame,
    publishFrame,
    isStreamActive,
    isStreamFull,
    requestCapture,
    completeCapture,
    getDeviceSessionMeta,
    resetStreamHub
};
