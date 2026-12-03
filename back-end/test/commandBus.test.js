const test = require('node:test');
const assert = require('node:assert/strict');
const {
    getDeviceCommandSeq,
    getCommandTerminalSeq,
    waitForPendingCommands,
    notifyDeviceCommand,
    waitForCommandTerminal,
    notifyCommandTerminal
} = require('../src/utils/commandBus');
const { runLongPoll } = require('../src/utils/http');

test('notifyDeviceCommand wakes active long-poll waiter immediately', async () => {
    const deviceId = 'device-wake-1';
    const seq0 = getDeviceCommandSeq(deviceId);
    const waitPromise = waitForPendingCommands(deviceId, 2000);
    setTimeout(() => notifyDeviceCommand(deviceId), 10);
    const woken = await waitPromise;
    assert.equal(woken, true);
    assert.equal(getDeviceCommandSeq(deviceId), seq0 + 1);
});

test('waitForPendingCommands returns false on abort and timeout', async () => {
    const controller = new AbortController();
    const waitPromise = waitForPendingCommands('device-abort-1', 2000, controller.signal);
    controller.abort();
    assert.equal(await waitPromise, false);
    assert.equal(await waitForPendingCommands('device-timeout-1', 15), false);
});

test('notifyCommandTerminal wakes terminal command waiter and bumps sequence', async () => {
    const commandId = 'cmd-term-1';
    const seq0 = getCommandTerminalSeq(commandId);
    const waitPromise = waitForCommandTerminal(commandId, 2000);
    setTimeout(() => notifyCommandTerminal(commandId), 10);
    assert.equal(await waitPromise, true);
    assert.equal(getCommandTerminalSeq(commandId), seq0 + 1);
});

test('runLongPoll caps wait_ms, rejects invalid wait_ms, and sends JSON result', async () => {
    const EventEmitter = require('node:events');
    const makeRes = () => {
        const res = new EventEmitter();
        res.writableEnded = false;
        res.destroyed = false;
        res.payload = null;
        res.json = (body) => {
            res.payload = body;
            res.writableEnded = true;
            return res;
        };
        return res;
    };

    const res = makeRes();
    let capturedWait = -1;
    await runLongPoll({ query: { wait_ms: '99999' } }, res, 2500, ({ waitMs }) => {
        capturedWait = waitMs;
        return ['cmd-1'];
    });
    assert.equal(capturedWait, 2500);
    assert.deepEqual(res.payload, { success: true, data: ['cmd-1'] });

    await assert.rejects(
        () => runLongPoll({ query: { wait_ms: '-5' } }, makeRes(), 2500, () => []),
        { statusCode: 400 }
    );
});
