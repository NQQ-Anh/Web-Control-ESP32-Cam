<script setup>
import { computed, onBeforeUnmount, ref, watch } from 'vue'
import api, { apiMessage } from '../api/client'
import { Eye, RefreshCw, ScanFace, Video, VideoOff } from '@lucide/vue'

const props = defineProps({
  deviceId: { type: String, required: true },
  online: { type: Boolean, default: false },
  overlayMode: { type: String, default: 'none' },
  autoStart: { type: Boolean, default: false },
  compact: { type: Boolean, default: false },
})

const streaming = ref(false)
const connecting = ref(false)
const firstFrameLoaded = ref(false)
const error = ref('')
const imgSrc = ref('')
const localOverlay = ref(props.overlayMode)
let refreshTokenTimer = null

watch(() => props.overlayMode, (next) => {
  localOverlay.value = next
})

const effectiveOverlay = computed(() => props.overlayMode !== 'none' ? props.overlayMode : localOverlay.value)

const stopStream = () => {
  if (refreshTokenTimer) {
    window.clearTimeout(refreshTokenTimer)
    refreshTokenTimer = null
  }
  streaming.value = false
  connecting.value = false
  firstFrameLoaded.value = false
  imgSrc.value = ''
}

const startStream = async () => {
  if (!props.deviceId) return
  error.value = ''
  connecting.value = true
  firstFrameLoaded.value = false
  try {
    const { data } = await api.post(`/devices/${props.deviceId}/stream-token`)
    const token = data.data?.token
    if (!token) throw new Error('Không nhận được token stream')
    const base = (api.defaults.baseURL || '/api').replace(/\/$/, '')
    imgSrc.value = `${base}/devices/${props.deviceId}/stream?token=${encodeURIComponent(token)}&t=${Date.now()}`
    streaming.value = true

    if (refreshTokenTimer) window.clearTimeout(refreshTokenTimer)
    const expiresInMs = Math.max(60_000, ((data.data?.expires_in || 300) - 30) * 1000)
    refreshTokenTimer = window.setTimeout(() => {
      if (streaming.value) startStream()
    }, expiresInMs)
  } catch (requestError) {
    error.value = apiMessage(requestError, 'Không thể khởi tạo xem trực tiếp')
    stopStream()
  } finally {
    connecting.value = false
  }
}

const handleImageLoad = () => {
  error.value = ''
  connecting.value = false
  firstFrameLoaded.value = true
}

const handleImageError = () => {
  if (!streaming.value) return
  error.value = 'Mất luồng hình ảnh từ ESP32-CAM. Kiểm tra thiết bị đang trực tuyến và thử lại.'
  stopStream()
}

watch(() => props.deviceId, () => {
  stopStream()
  if (props.autoStart && props.online) startStream()
})

watch(() => [props.autoStart, props.online], ([auto, isOnline]) => {
  if (auto && isOnline && !streaming.value && !connecting.value) {
    startStream()
  } else if (!auto && props.compact && streaming.value) {
    stopStream()
  }
}, { immediate: true })

onBeforeUnmount(stopStream)
</script>

<template>
  <div
    class="stream-card"
    :class="{ 'stream-card-compact': compact }"
  >
    <div class="stream-toolbar">
      <div class="stream-status">
        <span
          class="stream-dot"
          :class="streaming ? 'is-live' : ''"
        />
        <span>{{ streaming ? 'Đang phát trực tiếp (QVGA MJPEG)' : (online ? 'Camera sẵn sàng phát khi bật' : 'Thiết bị ngoại tuyến') }}</span>
      </div>
      <div class="stream-controls">
        <div
          v-if="overlayMode === 'none'"
          class="overlay-toggle"
        >
          <button
            type="button"
            class="overlay-pill"
            :class="{ active: localOverlay === 'none' }"
            @click="localOverlay = 'none'"
          >
            Không khung
          </button>
          <button
            type="button"
            class="overlay-pill"
            :class="{ active: localOverlay === 'face' }"
            @click="localOverlay = 'face'"
          >
            Khung mặt
          </button>
          <button
            type="button"
            class="overlay-pill"
            :class="{ active: localOverlay === 'palm' }"
            @click="localOverlay = 'palm'"
          >
            Khung tay
          </button>
        </div>
        <Button
          v-if="!streaming"
          type="button"
          label="Xem trực tiếp"
          class="button-primary"
          :disabled="!online || connecting"
          :loading="connecting"
          @click="startStream"
        >
          <template #icon>
            <Video :size="15" />
          </template>
        </Button>
        <Button
          v-else
          type="button"
          label="Dừng xem"
          class="button-danger-outline"
          @click="stopStream"
        >
          <template #icon>
            <VideoOff :size="15" />
          </template>
        </Button>
      </div>
    </div>

    <div class="stream-viewport">
      <img
        v-if="streaming && imgSrc"
        v-show="firstFrameLoaded"
        :src="imgSrc"
        alt="Luồng trực tiếp ESP32-CAM"
        class="stream-img"
        @load="handleImageLoad"
        @error="handleImageError"
      >
      <div
        v-if="streaming && !firstFrameLoaded"
        class="stream-connecting"
      >
        <ProgressSpinner style="width: 28px; height: 28px" />
        <strong>Đang chờ khung hình từ ESP32-CAM...</strong>
        <small>Đang đánh thức luồng camera qua HTTPS.</small>
      </div>
      <div
        v-if="!streaming"
        class="stream-placeholder"
      >
        <ScanFace
          v-if="effectiveOverlay === 'face'"
          :size="34"
        />
        <Eye
          v-else
          :size="34"
        />
        <strong>{{ error ? 'Không nhận được khung hình' : (online ? 'Nhấn “Xem trực tiếp” để bật luồng camera' : 'Thiết bị đang ngoại tuyến') }}</strong>
        <small>{{ error || 'Stream chỉ truyền từ ESP32-CAM khi có người đang xem để tiết kiệm RAM.' }}</small>
        <Button
          v-if="error && online"
          type="button"
          label="Thử kết nối lại"
          class="button-secondary"
          @click="startStream"
        >
          <template #icon>
            <RefreshCw :size="14" />
          </template>
        </Button>
      </div>

      <svg
        v-if="effectiveOverlay !== 'none'"
        viewBox="0 0 320 240"
        class="stream-overlay-svg"
        preserveAspectRatio="none"
        aria-hidden="true"
      >
        <template v-if="effectiveOverlay === 'face'">
          <ellipse
            cx="160"
            cy="116"
            rx="68"
            ry="84"
            fill="none"
            stroke="#58cf9d"
            stroke-width="2.5"
            stroke-dasharray="8 5"
          />
        </template>
        <template v-else-if="effectiveOverlay === 'palm'">
          <rect
            x="88"
            y="48"
            width="144"
            height="144"
            rx="12"
            fill="none"
            stroke="#6593ff"
            stroke-width="2.5"
            stroke-dasharray="8 5"
          />
          <line
            x1="145"
            y1="120"
            x2="175"
            y2="120"
            stroke="#6593ff"
            stroke-width="1.5"
            opacity="0.7"
          />
          <line
            x1="160"
            y1="105"
            x2="160"
            y2="135"
            stroke="#6593ff"
            stroke-width="1.5"
            opacity="0.7"
          />
        </template>
      </svg>

      <div
        v-if="effectiveOverlay !== 'none'"
        class="stream-guide-caption"
      >
        {{ effectiveOverlay === 'face' ? 'Đưa khuôn mặt thẳng vào khung oval' : 'Đặt lòng bàn tay mở phẳng vừa khít khung vuông' }}
      </div>
    </div>
  </div>
</template>
