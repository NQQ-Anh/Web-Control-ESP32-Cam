const express = require('express');
const router = express.Router();
const authenticate = require('../middlewares/auth.middleware');
const authorize = require('../middlewares/role.middleware');
const { asyncHandler } = require('../utils/http');
const controller = require('../controllers/devices.controller');

// MJPEG stream và long-poll JPEG frame dùng token query ngắn hạn vì thẻ <img>/keepalive không cần JWT Supabase trên URL.
router.get('/:id/stream', asyncHandler(controller.stream));
router.get('/:id/stream/frame', asyncHandler(controller.streamFrame));
router.get('/:id/stream/events', asyncHandler(controller.streamEvents));
router.post('/:id/stream/stop', asyncHandler(controller.stopStream));

router.use(authenticate);
router.get('/', asyncHandler(controller.list));
router.get('/:id/status', asyncHandler(controller.status));
router.get('/:id', asyncHandler(controller.get));
router.post('/', authorize('admin', 'operator'), asyncHandler(controller.create));
router.put('/:id', authorize('admin', 'operator'), asyncHandler(controller.update));
router.patch('/:id/status', authorize('admin', 'operator'), asyncHandler(controller.setStatus));
router.patch('/:id/active', authorize('admin', 'operator'), asyncHandler(controller.setActive));
router.post('/:id/credentials/rotate', authorize('admin'), asyncHandler(controller.rotateCredential));
router.post('/:id/stream-token', asyncHandler(controller.createStreamToken));
router.get('/:id/biometrics', asyncHandler(controller.listBiometrics));
router.post('/:id/biometrics/capture', authorize('admin', 'operator'), asyncHandler(controller.captureBiometric));
router.put('/:id/biometrics/slots/:slotIndex', authorize('admin', 'operator'), asyncHandler(controller.saveBiometricSlot));
router.delete('/:id/biometrics/slots/:slotIndex', authorize('admin', 'operator'), asyncHandler(controller.deleteBiometricSlot));
router.get('/:id/events', asyncHandler(controller.listEvents));
router.get('/:id/commands', asyncHandler(controller.listCommands));
router.post('/:id/commands', authorize('admin', 'operator'), asyncHandler(controller.createCommand));
router.delete('/:id', authorize('admin', 'operator'), asyncHandler(controller.remove));

module.exports = router;
