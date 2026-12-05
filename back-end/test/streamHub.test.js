const test = require('node:test');
const assert = require('node:assert/strict');
const http = require('node:http');
const { Duplex } = require('node:stream');
const streamHub = require('../src/utils/streamHub');
const { handleDeviceWsMessage } = require('../src/utils/streamWs');
const { createHttpError } = require('../src/utils/http');
const { errorHandler } = require('../src/middlewares/error.middleware');

const createMockViewer = (backlogBytes = 0) => {
    const chunks = [];
    return {
        writableEnded: false,
        destroyed: false,
        writableLength: backlogBytes,
        chunks,
        write(data) {
            chunks.push(Buffer.isBuffer(data) ? Buffer.from(data) : Buffer.from(String(data)));
            return true;
        },
        end() {
            this.writableEnded = true;
        }
    };
};

test('streamHub signs and verifies stream tokens scoped to deviceId', () => {
    const { token, expires_in: expiresIn } = streamHub.createStreamToken('dev-1', 'user-1');
    assert.equal(expiresIn, 300);
    const claims = streamHub.verifyStreamToken(token, 'dev-1');
    assert.equal(claims.sub, 'dev-1');
    assert.equal(claims.uid, 'user-1');

    assert.throws(() => streamHub.verifyStreamToken(token, 'dev-2'), { statusCode: 401 });
    assert.throws(() => streamHub.verifyStreamToken('', 'dev-1'), { statusCode: 401 });
});

test('streamHub enforces max 2 viewers, relays valid JPEG frames, skips slow viewers, and frees buffer when empty', () => {
    streamHub.resetStreamHub();
    const deviceId = 'dev-stream-1';
    const v1 = createMockViewer(0);
    const v2 = createMockViewer(256 * 1024);
    const v3 = createMockViewer(0);

    assert.equal(streamHub.isStreamActive(deviceId), false);
    assert.equal(streamHub.addViewer(deviceId, v1), 1);
    assert.equal(streamHub.isStreamActive(deviceId), true);
    assert.equal(streamHub.addViewer(deviceId, v2), 2);
    assert.equal(streamHub.isStreamFull(deviceId), true);
    assert.throws(() => streamHub.addViewer(deviceId, v3), { statusCode: 429 });

    const fakeJpeg = Buffer.from([0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0xFF, 0xD9]);
    const pub = streamHub.publishFrame(deviceId, fakeJpeg);
    assert.deepEqual(pub, { stream_active: true, viewer_count: 2 });
    assert.ok(v1.chunks.length > 0);
    assert.equal(v2.chunks.length, 0);

    assert.throws(() => streamHub.publishFrame(deviceId, Buffer.from('not-jpeg')), { statusCode: 400 });
    assert.throws(() => streamHub.publishFrame(deviceId, Buffer.alloc(65 * 1024, 0xFF)), { statusCode: 413 });

    streamHub.removeViewer(deviceId, v1);
    streamHub.removeViewer(deviceId, v2);
    assert.equal(streamHub.isStreamActive(deviceId), false);
    assert.deepEqual(streamHub.publishFrame(deviceId, fakeJpeg), { stream_active: false, viewer_count: 0 });
    streamHub.resetStreamHub();
});

test('streamHub capture request resolves on completeCapture and rejects on failure or timeout', async () => {
    streamHub.resetStreamHub();
    const deviceId = 'dev-cap-1';

    const okPromise = streamHub.requestCapture(deviceId, { modality: 'palm', slotIndex: 0, timeoutMs: 2500 });
    const meta = streamHub.getDeviceSessionMeta(deviceId);
    assert.ok(meta.capture_request);
    assert.equal(meta.capture_request.modality, 'palm');

    const completed = streamHub.completeCapture(deviceId, meta.capture_request.request_id, {
        ok: true,
        modality: 'palm',
        dim: 160,
        vector: [0.1, 0.2],
        quality: 0.91
    });
    assert.equal(completed, true);
    const result = await okPromise;
    assert.equal(result.quality, 0.91);
    assert.equal(streamHub.getDeviceSessionMeta(deviceId).capture_request, null);

    const failPromise = streamHub.requestCapture(deviceId, { modality: 'face', timeoutMs: 2500 });
    const failMeta = streamHub.getDeviceSessionMeta(deviceId);
    streamHub.completeCapture(deviceId, failMeta.capture_request.request_id, {
        ok: false,
        error_message: 'Không thấy khuôn mặt'
    });
    await assert.rejects(() => failPromise, { statusCode: 422, message: 'Không thấy khuôn mặt' });
    streamHub.resetStreamHub();
});

test('Node ServerResponse MJPEG viewer stays active after IncomingMessage closes until response closes', async () => {
    streamHub.resetStreamHub();
    const deviceId = 'dev-http-stream-1';

    const chunks = [];
    const socket = new Duplex({
        read() {},
        write(chunk, _encoding, cb) {
            chunks.push(Buffer.from(chunk));
            cb();
        }
    });
    socket.remoteAddress = '127.0.0.1';

    const req = new http.IncomingMessage(socket);
    req.method = 'GET';
    req.url = '/stream';
    const res = new http.ServerResponse(req);
    res.assignSocket(socket);

    res.statusCode = 200;
    res.setHeader('Content-Type', 'multipart/x-mixed-replace; boundary=frame');
    res.flushHeaders();
    res.write('\r\n');

    streamHub.addViewer(deviceId, res);
    const cleanup = () => streamHub.removeViewer(deviceId, res);
    res.on('close', cleanup);
    res.on('error', cleanup);

    // Mô phỏng hành vi Node >= 16: req đóng ngay sau khi đọc xong GET header
    req.push(null);
    req.emit('close');
    assert.equal(streamHub.isStreamActive(deviceId), true);

    const fakeJpeg = Buffer.from([0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0xFF, 0xD9]);
    const pub = streamHub.publishFrame(deviceId, fakeJpeg);
    assert.equal(pub.stream_active, true);
    assert.equal(pub.viewer_count, 1);

    await new Promise((resolve) => setImmediate(resolve));
    const written = Buffer.concat(chunks).toString('latin1');
    assert.ok(written.includes('Content-Type: image/jpeg'));

    // Đóng response khi client rời trang -> tự động tắt stream và giải phóng viewer
    res.emit('close');
    assert.equal(streamHub.isStreamActive(deviceId), false);
    streamHub.resetStreamHub();
});

test('streamHub frame long-poll leases wake immediately on publishFrame, enforce cap, and clean up on release', async () => {
    streamHub.resetStreamHub();
    const deviceId = 'dev-poll-1';

    assert.equal(streamHub.isStreamActive(deviceId), false);
    const waitPromise = streamHub.waitForNextFrame(deviceId, { viewerId: 'v1', afterSeq: 0, waitMs: 2000 });
    assert.equal(streamHub.isStreamActive(deviceId), true);

    const frame1 = Buffer.from([0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0xFF, 0xD9]);
    setTimeout(() => {
        streamHub.publishFrame(deviceId, frame1);
    }, 15);

    const got1 = await waitPromise;
    assert.ok(got1);
    assert.equal(got1.seq, 1);
    assert.equal(got1.buffer.length, frame1.length);

    // Gọi ngay với afterSeq=0 trả ngay frame mới nhất; gọi với afterSeq=1 + waitMs=20 trả null khi hết giờ
    const immediate = await streamHub.waitForNextFrame(deviceId, { viewerId: 'v1', afterSeq: 0, waitMs: 100 });
    assert.equal(immediate?.seq, 1);

    const timedOut = await streamHub.waitForNextFrame(deviceId, { viewerId: 'v1', afterSeq: 1, waitMs: 25 });
    assert.equal(timedOut, null);

    // Giới hạn tối đa 2 viewer
    streamHub.touchViewerLease(deviceId, 'v2');
    assert.throws(() => streamHub.touchViewerLease(deviceId, 'v3'), { statusCode: 429 });

    streamHub.releaseViewerLease(deviceId, 'v1');
    assert.equal(streamHub.isStreamActive(deviceId), true);
    streamHub.releaseViewerLease(deviceId, 'v2');
    assert.equal(streamHub.isStreamActive(deviceId), false);
    streamHub.resetStreamHub();
});

test('streamHub SSE viewers receive base64 frames, replace duplicate viewerId, enforce cap, and release cleanly', () => {
    streamHub.resetStreamHub();
    const deviceId = 'dev-sse-1';
    const v1 = createMockViewer(0);
    const v1Reconnect = createMockViewer(0);
    const v2Slow = createMockViewer(256 * 1024);
    const v3 = createMockViewer(0);

    assert.equal(streamHub.addSseViewer(deviceId, v1, 'viewer-1'), 1);
    // Reconnecting with same viewerId must replace previous socket instead of returning 429
    assert.equal(streamHub.addSseViewer(deviceId, v1Reconnect, 'viewer-1'), 1);
    assert.equal(v1.writableEnded, true);

    assert.equal(streamHub.addSseViewer(deviceId, v2Slow, 'viewer-2'), 2);
    assert.equal(streamHub.isStreamFull(deviceId, 'viewer-1'), false);
    assert.equal(streamHub.isStreamFull(deviceId, 'viewer-3'), true);
    assert.throws(() => streamHub.addSseViewer(deviceId, v3, 'viewer-3'), { statusCode: 429 });

    const frame = Buffer.from([0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0xFF, 0xD9]);
    const pub = streamHub.publishFrame(deviceId, frame);
    assert.deepEqual(pub, { stream_active: true, viewer_count: 2 });

    const out = Buffer.concat(v1Reconnect.chunks).toString('utf8');
    assert.ok(out.includes('event: frame'));
    assert.ok(out.includes(`data: ${frame.toString('base64')}`));
    assert.equal(v2Slow.chunks.length, 0);

    streamHub.releaseViewerLease(deviceId, 'viewer-1');
    assert.equal(v1Reconnect.writableEnded, true);
    assert.equal(streamHub.isStreamActive(deviceId), true);
    streamHub.removeSseViewer(deviceId, v2Slow, 'viewer-2');
    assert.equal(streamHub.isStreamActive(deviceId), false);
    streamHub.resetStreamHub();
});

test('errorHandler preserves 504 and 422 messages while masking generic 500 errors', () => {
    const makeRes = () => {
        const res = {
            statusCode: 200,
            body: null,
            status(code) {
                this.statusCode = code;
                return this;
            },
            json(payload) {
                this.body = payload;
                return this;
            }
        };
        return res;
    };

    const req = { id: 'req-1', method: 'POST', path: '/api/devices/1/biometrics/capture' };
    const origConsoleError = console.error;
    console.error = () => {};
    try {
        const res504 = makeRes();
        errorHandler(createHttpError(504, 'Thiết bị không phản hồi chụp ảnh kịp thời'), req, res504);
        assert.equal(res504.statusCode, 504);
        assert.equal(res504.body.message, 'Thiết bị không phản hồi chụp ảnh kịp thời');

        const res422 = makeRes();
        errorHandler(createHttpError(422, 'Khong phat hien khuon mat trong khung hinh'), req, res422);
        assert.equal(res422.statusCode, 422);
        assert.equal(res422.body.message, 'Khong phat hien khuon mat trong khung hinh');

        const res500 = makeRes();
        errorHandler(new Error('secret db connection error'), req, res500);
        assert.equal(res500.statusCode, 500);
        assert.equal(res500.body.message, 'Đã xảy ra lỗi máy chủ');
    } finally {
        console.error = origConsoleError;
    }
});

test('streamHub WS viewers receive binary JPEG frames, skip backlogged sockets, enforce cap, and push capture/stop controls to device publisher', async () => {
    streamHub.resetStreamHub();
    const deviceId = 'dev-ws-1';
    const sentToPublisher = [];
    const mockPublisher = {
        readyState: 1,
        send(payload) {
            sentToPublisher.push(payload);
        },
        close() {
            this.readyState = 3;
        }
    };
    streamHub.setDevicePublisher(deviceId, mockPublisher);

    const makeMockWsViewer = (bufferedAmount = 0) => ({
        readyState: 1,
        bufferedAmount,
        frames: [],
        send(buf, opts) {
            this.frames.push({ buf: Buffer.from(buf), opts });
        },
        close() {
            this.readyState = 3;
        }
    });

    const v1 = makeMockWsViewer(0);
    const v1Reconnect = makeMockWsViewer(0);
    const v2Slow = makeMockWsViewer(256 * 1024);
    const v3 = makeMockWsViewer(0);

    assert.equal(streamHub.addWsViewer(deviceId, v1, 'vw-1'), 1);
    assert.equal(streamHub.addWsViewer(deviceId, v1Reconnect, 'vw-1'), 1);
    assert.equal(v1.readyState, 3);
    assert.equal(streamHub.addWsViewer(deviceId, v2Slow, 'vw-2'), 2);
    assert.equal(streamHub.isStreamFull(deviceId, 'vw-3'), true);
    assert.throws(() => streamHub.addWsViewer(deviceId, v3, 'vw-3'), { statusCode: 429 });

    const jpeg = Buffer.from([0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0xFF, 0xD9]);
    assert.deepEqual(streamHub.publishFrame(deviceId, jpeg), { stream_active: true, viewer_count: 2 });
    assert.equal(v1Reconnect.frames.length, 1);
    assert.equal(v1Reconnect.frames[0].opts.binary, true);
    assert.equal(v2Slow.frames.length, 0);

    // requestCapture pushes ctrl message to connected device publisher
    const capPromise = streamHub.requestCapture(deviceId, { modality: 'face', slotIndex: 0, timeoutMs: 2500 });
    const ctrlMsg = JSON.parse(sentToPublisher.at(-1));
    assert.equal(ctrlMsg.type, 'ctrl');
    assert.equal(ctrlMsg.capture_request.modality, 'face');
    const reqId = ctrlMsg.capture_request.request_id;

    // Simulate ESP32 returning capture_result over WS text frame
    const mockWsReply = [];
    const capHandled = handleDeviceWsMessage(
        deviceId,
        { readyState: 1, send(txt) { mockWsReply.push(JSON.parse(txt)); } },
        JSON.stringify({
            type: 'capture_result',
            request_id: reqId,
            ok: true,
            modality: 'face',
            dim: 16,
            quality: 0.88,
            vector: Array.from({ length: 16 }, (_, i) => (i === 0 ? 1 : 0))
        }),
        false,
        { streamHub }
    );
    assert.deepEqual(capHandled, { handled: 'capture_result', matched: true });
    assert.equal(mockWsReply[0].type, 'capture_ack');
    assert.equal(mockWsReply[0].matched, true);
    const resolved = await capPromise;
    assert.equal(resolved.modality, 'face');
    assert.equal(resolved.dim, 16);

    // Simulate ESP32 binary JPEG frame handled by handleDeviceWsMessage
    let beatCount = 0;
    const ackReplies = [];
    const frameHandled = handleDeviceWsMessage(
        deviceId,
        { readyState: 1, send(txt) { ackReplies.push(JSON.parse(txt)); } },
        jpeg,
        true,
        {
            streamHub,
            deviceApiService: { heartbeat: async () => { beatCount += 1; } },
            getDeviceCommandSeq: () => 42
        }
    );
    assert.equal(frameHandled.handled, 'frame');
    assert.equal(beatCount, 1);
    assert.deepEqual(ackReplies[0], {
        type: 'ack',
        seq: frameHandled.seq,
        stream_active: true,
        cmd_seq: 42
    });

    // Stopping all viewers pushes stream_active: false to publisher
    streamHub.releaseViewerLease(deviceId, 'vw-1');
    assert.equal(v1Reconnect.readyState, 3);
    streamHub.removeWsViewer(deviceId, v2Slow, 'vw-2');
    assert.equal(streamHub.isStreamActive(deviceId), false);
    const stopCtrl = JSON.parse(sentToPublisher.at(-1));
    assert.equal(stopCtrl.type, 'ctrl');
    assert.equal(stopCtrl.stream_active, false);

    streamHub.clearDevicePublisher(deviceId, mockPublisher);
    streamHub.resetStreamHub();
});

test('streamHub removeWsViewer with graceMs delays stream_active=false and cancels when viewer reconnects', async () => {
    streamHub.resetStreamHub();
    const deviceId = 'dev-grace-1';
    const sent = [];
    const mockPublisher = {
        readyState: 1,
        send(payload) { sent.push(JSON.parse(payload)); },
        close() { this.readyState = 3; }
    };
    const makeViewer = () => ({ readyState: 1, bufferedAmount: 0, send() {}, close() { this.readyState = 3; } });

    streamHub.setDevicePublisher(deviceId, mockPublisher);
    const v1 = makeViewer();
    streamHub.addWsViewer(deviceId, v1, 'vw-grace');
    const countAfterFirstConnect = sent.length;

    // Removing with graceMs must NOT immediately push stream_active: false
    streamHub.removeWsViewer(deviceId, v1, 'vw-grace', { graceMs: 40 });
    assert.equal(sent.length, countAfterFirstConnect);

    // Reconnecting before graceMs expires must cancel the stop control
    const v1Reconnect = makeViewer();
    streamHub.addWsViewer(deviceId, v1Reconnect, 'vw-grace');
    await new Promise((r) => setTimeout(r, 60));
    assert.equal(sent.some((m) => m.stream_active === false), false);

    // Removing again with graceMs and waiting past graceMs pushes stream_active: false
    streamHub.removeWsViewer(deviceId, v1Reconnect, 'vw-grace', { graceMs: 30 });
    await new Promise((r) => setTimeout(r, 55));
    assert.equal(sent.at(-1)?.stream_active, false);

    streamHub.clearDevicePublisher(deviceId, mockPublisher);
    streamHub.resetStreamHub();
});
