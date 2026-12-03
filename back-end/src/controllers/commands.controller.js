const devicesService = require('../services/devices.service');
const { assertUuid, runLongPoll } = require('../utils/http');

const get = async (req, res) => runLongPoll(
    req,
    res,
    15_000,
    ({ waitMs, signal }) => devicesService.getCommand(assertUuid(req.params.id), { waitMs, signal })
);

module.exports = { get };
