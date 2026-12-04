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
const streamFps = ref(0)
const error = ref('')
const imgSrc = ref('')
const localOverlay = ref(props.overlayMode)

let refreshTokenTimer = null
let streamToken = ''
let activeSessionId = 0
let abortController = null
let eventSource = null
let sseFallbackTimer = null
let transportMode = 'sse'
let currentObjectUrl = ''
let fpsFrameCount = 0
let fpsWindowStart = 0

watch(() => props.overlayMode, (next) => {
  localOverlay.value = next
})

const effectiveOverlay = computed(() => props.overlayMode !== 'none' ? props.overlayMode : localOverlay.value)

const revokeCurrentObjectUrl = () => {
  if (currentObjectUrl) {
    URL.revokeObjectURL(currentObjectUrl)
    currentObjectUrl = ''
  }
}

const recordFrameMetric = () => {
  const now = performance.now()
  if (!fpsWindowStart) fpsWindowStart = now
  fpsFrameCount += 1
  const elapsed = now - fpsWindowStart
  if (elapsed >= 1000) {
    streamFps.value = Number(((fpsFrameCount * 1000) / elapsed).toFixed(1))
    fpsFrameCount = 0
    fpsWindowStart = now
  }
}

const clearSseHandles = () => {
  if (sseFallbackTimer) {
    window.clearTimeout(sseFallbackTimer)
    sseFallbackTimer = null
  }
  if (eventSource) {
    eventSource.close()
    eventSource = null
  }
}

const apiBaseUrl = () => (api.defaults.baseURL || '/api').replace(/\/$/, '')

const fetchStreamToken = async () => {
  const { data } = await api.post(`/devices/${props.deviceId}/stream-token`)
  const token = data.data?.token
  if (!token) throw new Error('Không nhận được token stream')
  streamToken = token

  if (refreshTokenTimer) window.clearTimeout(refreshTokenTimer)
  const expiresInMs = Math.max(60_000, ((data.data?.expires_in || 300) - 30) * 1000)
  const sessionAtIssue = activeSessionId
  refreshTokenTimer = window.setTimeout(async () => {
    if (!streaming.value || activeSessionId !== sessionAtIssue) return
    try {
      await fetchStreamToken()
      if (streaming.value && activeSessionId === sessionAtIssue && transportMode === 'sse') {
        openSseStream(sessionAtIssue)
      }
    } catch {
      // Token refresh will retry inside loop if a 401 occurs.
    }
  }, expiresInMs)

  return token
}

const stopStream = () => {
  activeSessionId += 1
  if (refreshTokenTimer) {
    window.clearTimeout(refreshTokenTimer)
    refreshTokenTimer = null
  }
  clearSseHandles()
  if (abortController) {
    abortController.abort()
    abortController = null
  }

  const tokenToRelease = streamToken
  const devId = props.deviceId
  streamToken = ''
  transportMode = 'sse'
  streaming.value = false
  connecting.value = false
  firstFrameLoaded.value = false
  streamFps.value = 0
  fpsFrameCount = 0
  fpsWindowStart = 0
  imgSrc.value = ''
  revokeCurrentObjectUrl()

  if (tokenToRelease && devId) {
    fetch(`${apiBaseUrl()}/devices/${devId}/stream/stop?token=${encodeURIComponent(tokenToRelease)}`, {
      method: 'POST',
      keepalive: true,
    }).catch(() => {})
  }
}

const switchToPollFallback = (sessionId) => {
  if (!streaming.value || activeSessionId !== sessionId || transportMode === 'poll') return
  clearSseHandles()
  transportMode = 'poll'
  pumpFrames(sessionId)
}

const openSseStream = (sessionId) => {
  clearSseHandles()
  if (!streaming.value || activeSessionId !== sessionId) return
  if (typeof window === 'undefined' || typeof window.EventSource !== 'function') {
    switchToPollFallback(sessionId)
    return
  }

  transportMode = 'sse'
  let sseErrorCount = 0
  const sseUrl = `${apiBaseUrl()}/devices/${props.deviceId}/stream/events?token=${encodeURIComponent(streamToken)}`
  const es = new window.EventSource(sseUrl)
  eventSource = es

  if (!firstFrameLoaded.value) {
    sseFallbackTimer = window.setTimeout(() => {
      if (streaming.value && activeSessionId === sessionId && !firstFrameLoaded.value) {
        switchToPollFallback(sessionId)
      }
    }, 6000)
  }

  es.addEventListener('frame', (event) => {
    if (!streaming.value || activeSessionId !== sessionId || eventSource !== es) return
    if (sseFallbackTimer) {
      window.clearTimeout(sseFallbackTimer)
      sseFallbackTimer = null
    }
    sseErrorCount = 0
    if (event?.data) {
      revokeCurrentObjectUrl()
      imgSrc.value = `data:image/jpeg;base64,${event.data}`
      firstFrameLoaded.value = true
      connecting.value = false
      error.value = ''
      recordFrameMetric()
    }
  })

  es.onerror = () => {
    if (!streaming.value || activeSessionId !== sessionId || eventSource !== es) return
    sseErrorCount += 1
    if (sseErrorCount >= 2 || es.readyState === window.EventSource.CLOSED) {
      switchToPollFallback(sessionId)
    }
  }
}

const pumpFrames = async (sessionId) => {
  let seq = 0
  let consecutiveErrors = 0
  let refreshedOn401 = false

  while (streaming.value && activeSessionId === sessionId) {
    abortController = new AbortController()
    const url = `${apiBaseUrl()}/devices/${props.deviceId}/stream/frame?token=${encodeURIComponent(streamToken)}&after_seq=${seq}&wait_ms=8000`
    try {
      const response = await fetch(url, {
        cache: 'no-store',
        signal: abortController.signal,
      })

      if (!streaming.value || activeSessionId !== sessionId) break

      if (response.status === 204) {
        consecutiveErrors = 0
        continue
      }

      if (response.status === 401 && !refreshedOn401) {
        refreshedOn401 = true
        await fetchStreamToken()
        continue
      }

      if ([401, 403, 404, 409, 429].includes(response.status)) {
        let srvMessage = ''
        try {
          const payload = await response.json()
          srvMessage = payload?.message || ''
        } catch {
          // Ignore non-JSON error body.
        }
        error.value = srvMessage || 'Không thể duy trì luồng camera từ thiết bị.'
        stopStream()
        break
      }

      if (!response.ok) {
        throw new Error(`HTTP ${response.status}`)
      }

      const headerSeq = Number(response.headers.get('X-Frame-Seq'))
      const blob = await response.blob()
      if (!streaming.value || activeSessionId !== sessionId) break

      if (blob.size > 0) {
        const nextUrl = URL.createObjectURL(blob)
        const prevUrl = currentObjectUrl
        currentObjectUrl = nextUrl
        imgSrc.value = nextUrl
        firstFrameLoaded.value = true
        recordFrameMetric()
        if (prevUrl) window.setTimeout(() => URL.revokeObjectURL(prevUrl), 80)
      }

      seq = Number.isFinite(headerSeq) && headerSeq > seq ? headerSeq : seq + 1
      consecutiveErrors = 0
      refreshedOn401 = false
      error.value = ''
    } catch (fetchErr) {
      if (fetchErr?.name === 'AbortError' || !streaming.value || activeSessionId !== sessionId) {
        break
      }
      consecutiveErrors += 1
      if (consecutiveErrors >= 4) {
        error.value = 'Mất luồng hình ảnh từ ESP32-CAM. Kiểm tra thiết bị đang trực tuyến và thử lại.'
        stopStream()
        break
      }
      await new Promise((resolve) => window.setTimeout(resolve, 400))
    }
  }
}

const startStream = async () => {
  if (!props.deviceId) return
  stopStream()
  error.value = ''
  connecting.value = true
  firstFrameLoaded.value = false
  const sessionId = activeSessionId + 1
  activeSessionId = sessionId

  try {
    await fetchStreamToken()
    if (activeSessionId !== sessionId) return
    streaming.value = true
    connecting.value = false
    openSseStream(sessionId)
  } catch (requestError) {
    error.value = apiMessage(requestError, 'Không thể khởi tạo xem trực tiếp')
    stopStream()
  }
}

const handleImageLoad = () => {
  error.value = ''
  connecting.value = false
  firstFrameLoaded.value = true
}

const handleImageError = () => {
  if (!streaming.value || !imgSrc.value) return
  firstFrameLoaded.value = false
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
        <span>{{ streaming ? (streamFps > 0 ? `Đang phát trực tiếp · ${streamFps} FPS` : 'Đang kết nối luồng trực tiếp...') : (online ? 'Camera sẵn sàng phát khi bật' : 'Thiết bị ngoại tuyến') }}</span>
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
        <small>Đang đồng bộ khung ảnh trực tiếp qua HTTPS.</small>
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
