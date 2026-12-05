const { WebSocketServer } = require('ws');
const streamHub = require('./streamHub');
const devicesService = require('../services/devices.service');
const deviceApiService = require('../services/deviceApi.service');
const { getDeviceCommandSeq } = require('./commandBus');
const { parseSingleVectorPayload } = require('./biometricVectors');
const { assertUuid, isPlainObject } = require('./http');

const WS_HEARTBEAT_INTERVAL_MS = 20_000;
const WS_MAX_SESSION_MS = 5 * 60_000;
const DEVICE_DB_HEARTBEAT_THROTTLE_MS = 25_000;
const lastWsHeartbeatAt = new Map();

const rejectUpgrade = (socket, statusCode, reason) => {
    try {
        if (!socket.destroyed && socket.writable) {
            socket.write(`HTTP/1.1 ${statusCode} ${reason}\r\nConnection: close\r\nContent-Length: 0\r\n\r\n`);
        }
    } catch {
        // Ignore socket write errors on reject.
    }
    socket.destroy();
};

const handleDeviceWsMessage = (deviceId, ws, rawData, isBinary, deps = {}) => {
    const hub = deps.streamHub || streamHub;
    const devApi = deps.deviceApiService || deviceApiService;
    const getCmdSeq = deps.getDeviceCommandSeq || getDeviceCommandSeq;

    if (isBinary) {
        const buffer = Buffer.isBuffer(rawData) ? rawData : Buffer.from(rawData);
        let pub;
        try {
            pub = hub.publishFrame(deviceId, buffer);
        } catch (err) {
            if (ws.readyState === 1) {
                ws.send(JSON.stringify({ type: 'error', message: err.message || 'Khung hình không hợp lệ' }));
            }
            return { handled: 'binary_error' };
        }

        if (ws.readyState === 1) {
            ws.send(JSON.stringify({
                type: 'ack',
                seq: hub.getFrameSeq(deviceId),
                stream_active: pub.stream_active,
                cmd_seq: getCmdSeq(deviceId)
            }));
        }

        const now = Date.now();
        const prevBeat = lastWsHeartbeatAt.get(deviceId) || 0;
        if (now - prevBeat >= DEVICE_DB_HEARTBEAT_THROTTLE_MS) {
            lastWsHeartbeatAt.set(deviceId, now);
            Promise.resolve(devApi.heartbeat(deviceId, {})).catch(() => {});
        }
        return { handled: 'frame', seq: hub.getFrameSeq(deviceId), stream_active: pub.stream_active };
    }

    let msg;
    try {
        msg = JSON.parse(Buffer.isBuffer(rawData) ? rawData.toString('utf8') : String(rawData));
    } catch {
        return { handled: 'invalid_json' };
    }
    if (!isPlainObject(msg)) return { handled: 'ignored' };

    if (msg.type === 'capture_result') {
        try {
            const requestId = assertUuid(msg.request_id, 'request_id');
            const ok = msg.ok !== false;
            let matched;
            if (!ok) {
                matched = hub.completeCapture(deviceId, requestId, {
                    ok: false,
                    error_message: typeof msg.error_message === 'string'
                        ? msg.error_message
                        : 'Không phát hiện được mẫu hợp lệ'
                });
            } else {
                if (!['face', 'palm'].includes(msg.modality)) {
                    throw new Error('modality chỉ nhận face hoặc palm');
                }
                const vector = parseSingleVectorPayload(msg);
                const quality = typeof msg.quality === 'number' && Number.isFinite(msg.quality)
                    ? Math.min(1, Math.max(0, msg.quality))
                    : null;
                matched = hub.completeCapture(deviceId, requestId, {
                    ok: true,
                    modality: msg.modality,
                    dim: vector.length,
                    vector,
                    quality
                });
            }

            if (ws.readyState === 1) {
                ws.send(JSON.stringify({ type: 'capture_ack', request_id: requestId, matched }));
            }
            return { handled: 'capture_result', matched };
        } catch (err) {
            if (ws.readyState === 1) {
                ws.send(JSON.stringify({ type: 'capture_ack', ok: false, message: err.message }));
            }
            return { handled: 'capture_error' };
        }
    }

    return { handled: 'ignored' };
};

const setupPingTimer = (ws) => {
    ws.isAlive = true;
    ws.on('pong', () => { ws.isAlive = true; });
    const timer = setInterval(() => {
        if (ws.readyState !== 1) return;
        if (!ws.isAlive) {
            ws.terminate();
            return;
        }
        ws.isAlive = false;
        try {
            ws.ping();
        } catch {
            ws.terminate();
        }
    }, WS_HEARTBEAT_INTERVAL_MS);
    if (typeof timer.unref === 'function') timer.unref();
    return timer;
};

const attachStreamWebSocketServer = (httpServer) => {
    const wss = new WebSocketServer({
        noServer: true,
        maxPayload: streamHub.MAX_FRAME_BYTES,
        perMessageDeflate: false
    });

    const onUpgrade = async (req, socket, head) => {
        let parsedUrl;
        try {
            parsedUrl = new URL(req.url || '/', 'http://localhost');
        } catch {
            rejectUpgrade(socket, 400, 'Bad Request');
            return;
        }

        const pathname = parsedUrl.pathname;
        const viewerMatch = /^\/api\/devices\/([0-9a-f-]{36})\/stream\/ws$/i.exec(pathname);
        if (viewerMatch) {
            try {
                const deviceId = assertUuid(viewerMatch[1], 'device_id');
                const claims = streamHub.verifyStreamToken(parsedUrl.searchParams.get('token'), deviceId);
                const viewerId = claims.vid || claims.uid || 'default';
                if (streamHub.isStreamFull(deviceId, viewerId)) {
                    rejectUpgrade(socket, 429, 'Too Many Viewers');
                    return;
                }

                if (socket.destroyed || !socket.writable) return;
                wss.handleUpgrade(req, socket, head, (ws) => {
                    req.socket?.setNoDelay?.(true);
                    streamHub.addWsViewer(deviceId, ws, viewerId);

                    const pingTimer = setupPingTimer(ws);
                    const maxTimer = setTimeout(() => {
                        if (ws.readyState === 1) ws.close(1000, 'Session expired');
                    }, WS_MAX_SESSION_MS);
                    if (typeof maxTimer.unref === 'function') maxTimer.unref();

                    let cleaned = false;
                    const cleanup = () => {
                        if (cleaned) return;
                        cleaned = true;
                        clearInterval(pingTimer);
                        clearTimeout(maxTimer);
                        streamHub.removeWsViewer(deviceId, ws, viewerId, { graceMs: 2500 });
                    };
                    ws.on('close', cleanup);
                    ws.on('error', cleanup);
                });
            } catch (err) {
                rejectUpgrade(socket, err.statusCode || 401, 'Unauthorized');
            }
            return;
        }

        if (pathname === '/api/device/stream/ws') {
            try {
                const deviceId = assertUuid(req.headers['x-device-id'], 'X-Device-Id');
                const authHeader = req.headers.authorization;
                if (typeof authHeader !== 'string' || !/^Bearer\s+\S+$/i.test(authHeader)) {
                    rejectUpgrade(socket, 401, 'Missing Device Token');
                    return;
                }
                const token = authHeader.slice(authHeader.indexOf(' ') + 1).trim();
                await devicesService.verifyDeviceToken(token, deviceId);
                if (socket.destroyed || !socket.writable) return;

                wss.handleUpgrade(req, socket, head, (ws) => {
                    req.socket?.setNoDelay?.(true);
                    streamHub.setDevicePublisher(deviceId, ws);

                    if (ws.readyState === 1) {
                        ws.send(JSON.stringify({
                            type: 'ctrl',
                            ...streamHub.getDeviceSessionMeta(deviceId),
                            cmd_seq: getDeviceCommandSeq(deviceId)
                        }));
                    }

                    const pingTimer = setupPingTimer(ws);
                    let cleaned = false;
                    const cleanup = () => {
                        if (cleaned) return;
                        cleaned = true;
                        clearInterval(pingTimer);
                        streamHub.clearDevicePublisher(deviceId, ws);
                    };

                    ws.on('message', (data, isBinary) => {
                        handleDeviceWsMessage(deviceId, ws, data, isBinary);
                    });
                    ws.on('close', cleanup);
                    ws.on('error', cleanup);
                });
            } catch (err) {
                rejectUpgrade(socket, err.statusCode || 401, 'Unauthorized');
            }
            return;
        }

        rejectUpgrade(socket, 404, 'Not Found');
    };

    httpServer.on('upgrade', onUpgrade);

    return () => {
        httpServer.off('upgrade', onUpgrade);
        wss.close();
    };
};

module.exports = {
    handleDeviceWsMessage,
    attachStreamWebSocketServer
};
