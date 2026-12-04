require('dotenv').config();

const app = require('./src/app');
const { startDeviceMonitor } = require('./src/services/deviceMonitor.service');
const { attachStreamWebSocketServer } = require('./src/utils/streamWs');

const PORT = process.env.PORT || 5000;

let stopMonitoringDevices;
let closeStreamWs;

const server = app.listen(PORT, () => {
    console.log(`Server running at http://localhost:${PORT}`);
    stopMonitoringDevices = startDeviceMonitor();
});

closeStreamWs = attachStreamWebSocketServer(server);

server.on('close', () => {
    stopMonitoringDevices?.();
    closeStreamWs?.();
});
