const test = require('node:test');
const assert = require('node:assert/strict');
const http = require('node:http');
const { Duplex } = require('node:stream');
const streamHub = require('../src/utils/streamHub');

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
