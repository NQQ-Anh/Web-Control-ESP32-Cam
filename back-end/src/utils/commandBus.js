const deviceCommandWaiters = new Map();
const commandTerminalWaiters = new Map();
const deviceCommandSeq = new Map();
const commandTerminalSeq = new Map();

const createWaiter = (store, key, timeoutMs, signal) => {
    const ms = Math.max(0, Number(timeoutMs) || 0);
    if (ms === 0 || signal?.aborted) return Promise.resolve(false);

    return new Promise((resolve) => {
        let bucket = store.get(key);
        if (!bucket) {
            bucket = new Set();
            store.set(key, bucket);
        }

        const cleanup = () => {
            clearTimeout(timer);
            signal?.removeEventListener('abort', onAbort);
            const current = store.get(key);
            if (current) {
                current.delete(entry);
                if (current.size === 0) store.delete(key);
            }
        };

        const finish = (notified) => {
            cleanup();
            resolve(notified);
        };

        const onAbort = () => finish(false);
        const timer = setTimeout(() => finish(false), ms);
        const entry = (notified) => finish(notified);

        bucket.add(entry);
        signal?.addEventListener('abort', onAbort, { once: true });
    });
};

const notifyWaiters = (store, seqStore, key) => {
    seqStore.set(key, (seqStore.get(key) || 0) + 1);
    const bucket = store.get(key);
    if (!bucket) return 0;
    const entries = Array.from(bucket);
    store.delete(key);
    for (const notify of entries) notify(true);
    return entries.length;
};

const getDeviceCommandSeq = (deviceId) => deviceCommandSeq.get(deviceId) || 0;
const getCommandTerminalSeq = (commandId) => commandTerminalSeq.get(commandId) || 0;

const waitForPendingCommands = (deviceId, timeoutMs, signal) =>
    createWaiter(deviceCommandWaiters, deviceId, timeoutMs, signal);

const notifyDeviceCommand = (deviceId) =>
    notifyWaiters(deviceCommandWaiters, deviceCommandSeq, deviceId);

const waitForCommandTerminal = (commandId, timeoutMs, signal) =>
    createWaiter(commandTerminalWaiters, commandId, timeoutMs, signal);

const notifyCommandTerminal = (commandId) =>
    notifyWaiters(commandTerminalWaiters, commandTerminalSeq, commandId);

module.exports = {
    getDeviceCommandSeq,
    getCommandTerminalSeq,
    waitForPendingCommands,
    notifyDeviceCommand,
    waitForCommandTerminal,
    notifyCommandTerminal
};
