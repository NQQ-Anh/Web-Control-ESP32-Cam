<script setup>
import { computed, onBeforeUnmount, ref, watch } from 'vue'
import api, { apiMessage } from '../api/client'
import { Eye, FlipHorizontal2, RefreshCw, ScanFace, Video, VideoOff } from '@lucide/vue'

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
const mirrored = ref(true)
const canvasEl = ref(null)
const useCanvas = ref(false)
const transportLabel = ref('')

let refreshTokenTimer = null
let streamToken = ''
let activeSessionId = 0
let abortController = null
let wsSocket = null
let wsFallbackTimer = null
let wsReconnectTimer = null
let wsEverOpened = false
let wsReconnectAttempts = 0
let pendingBlob = null
let drawingFrame = false
let eventSource = null
let sseFallbackTimer = null
let transportMode = 'ws'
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

const clearWsHandles = () => {
  if (wsFallbackTimer) {
    window.clearTimeout(wsFallbackTimer)
    wsFallbackTimer = null
  }
  if (wsReconnectTimer) {
    window.clearTimeout(wsReconnectTimer)
    wsReconnectTimer = null
  }
  if (wsSocket) {
    wsSocket.onopen = null
    wsSocket.onmessage = null
    wsSocket.onerror = null
    wsSocket.onclose = null
    try {
      if (wsSocket.readyState === 0 || wsSocket.readyState === 1) {
        wsSocket.close(1000)
      }
    } catch {
      // Ignore WebSocket close error.
    }
    wsSocket = null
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

const buildWsUrl = (token) => {
  const base = apiBaseUrl()
  const wsBase = /^https?:\/\//i.test(base)
    ? base.replace(/^http/i, 'ws')
    : `${window.location.protocol === 'https:' ? 'wss:' : 'ws:'}//${window.location.host}${base}`
  return `${wsBase}/devices/${props.deviceId}/stream/ws?token=${encodeURIComponent(token)}`
}

const flushLatestBlob = async (sessionId) => {
  if (drawingFrame || !pendingBlob || !streaming.value || activeSessionId !== sessionId) return
  drawingFrame = true
  try {
    while (pendingBlob && streaming.value && activeSessionId === sessionId) {
      const blob = pendingBlob
      pendingBlob = null
      const bitmap = await window.createImageBitmap(blob)
      try {
        const canvas = canvasEl.value
        if (canvas && streaming.value && activeSessionId === sessionId) {
          if (canvas.width !== bitmap.width) canvas.width = bitmap.width
          if (canvas.height !== bitmap.height) canvas.height = bitmap.height
          const ctx = canvas.getContext('2d')
          if (ctx) {
            ctx.drawImage(bitmap, 0, 0)
            firstFrameLoaded.value = true
            connecting.value = false
            error.value = ''
            recordFrameMetric()
          }
        }
      } finally {
        bitmap.close()
      }
    }
  } catch {
    useCanvas.value = false
  } finally {
    drawingFrame = false
  }
}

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
      if (streaming.value && activeSessionId === sessionAtIssue && transportMode === 'ws') {
        openWsStream(sessionAtIssue)
      } else if (streaming.value && activeSessionId === sessionAtIssue && transportMode === 'sse') {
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
  clearWsHandles()
  clearSseHandles()
  if (abortController) {
    abortController.abort()
    abortController = null
  }

  const tokenToRelease = streamToken
  const devId = props.deviceId
  streamToken = ''
  transportMode = 'ws'
  transportLabel.value = ''
  wsEverOpened = false
  wsReconnectAttempts = 0
  pendingBlob = null
  drawingFrame = false
  useCanvas.value = false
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

const switchToSseFallback = (sessionId) => {
  if (!streaming.value || activeSessionId !== sessionId || transportMode === 'sse') return
  clearWsHandles()
  pendingBlob = null
  useCanvas.value = false
  openSseStream(sessionId)
}

const openWsStream = (sessionId) => {
  if (!streaming.value || activeSessionId !== sessionId) return
  if (typeof window === 'undefined' || typeof window.WebSocket !== 'function') {
    switchToSseFallback(sessionId)
    return
  }

  const prevWs = wsSocket
  if (wsFallbackTimer) {
    window.clearTimeout(wsFallbackTimer)
    wsFallbackTimer = null
  }

  transportMode = 'ws'
  const ws = new window.WebSocket(buildWsUrl(streamToken))
  ws.binaryType = 'blob'
  wsSocket = ws

  ws.onopen = () => {
    if (!streaming.value || activeSessionId !== sessionId || wsSocket !== ws) return
    if (wsFallbackTimer) {
      window.clearTimeout(wsFallbackTimer)
      wsFallbackTimer = null
    }
    if (prevWs && prevWs !== ws) {
      prevWs.onopen = null
      prevWs.onmessage = null
      prevWs.onerror = null
      prevWs.onclose = null
      try { prevWs.close(1000) } catch { /* ignore */ }
    }
    wsEverOpened = true
    wsReconnectAttempts = 0
    transportLabel.value = 'WS'
  }

  wsFallbackTimer = window.setTimeout(() => {
    if (streaming.value && activeSessionId === sessionId && wsSocket === ws && !wsEverOpened) {
      switchToSseFallback(sessionId)
    }
  }, 8000)

  ws.onmessage = (event) => {
    if (!streaming.value || activeSessionId !== sessionId || wsSocket !== ws) return
    if (wsFallbackTimer) {
      window.clearTimeout(wsFallbackTimer)
      wsFallbackTimer = null
    }
    if (event.data instanceof Blob && event.data.size > 0) {
      transportLabel.value = 'WS'
      if (typeof window.createImageBitmap === 'function') {
        useCanvas.value = true
        pendingBlob = event.data
        flushLatestBlob(sessionId)
      } else {
        useCanvas.value = false
        const nextUrl = URL.createObjectURL(event.data)
        const prevUrl = currentObjectUrl
        currentObjectUrl = nextUrl
        imgSrc.value = nextUrl
        firstFrameLoaded.value = true
        connecting.value = false
        error.value = ''
        recordFrameMetric()
        if (prevUrl) window.setTimeout(() => URL.revokeObjectURL(prevUrl), 80)
      }
    }
  }

  const handleWsDisconnect = () => {
    if (!streaming.value || activeSessionId !== sessionId || wsSocket !== ws) return
    ws.onopen = null
    ws.onmessage = null
    ws.onerror = null
    ws.onclose = null
    clearWsHandles()

    if (!wsEverOpened || wsReconnectAttempts >= 3) {
      switchToSseFallback(sessionId)
      return
    }

    wsReconnectAttempts += 1
    wsReconnectTimer = window.setTimeout(() => {
      wsReconnectTimer = null
      if (streaming.value && activeSessionId === sessionId) {
        openWsStream(sessionId)
      }
    }, 800)
  }

  ws.onerror = handleWsDisconnect
  ws.onclose = handleWsDisconnect
}

const switchToPollFallback = (sessionId) => {
  if (!streaming.value || activeSessionId !== sessionId || transportMode === 'poll') return
  clearWsHandles()
  clearSseHandles()
  pendingBlob = null
  useCanvas.value = false
  transportMode = 'poll'
  transportLabel.value = 'HTTP'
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
  transportLabel.value = 'SSE'
  let sseErrorCount = 0
  const sseUrl = `${apiBaseUrl()}/devices/${props.deviceId}/stream/events?token=${encodeURIComponent(streamToken)}`
  const es = new window.EventSource(sseUrl)
  eventSource = es

  let sseEverOpened = false
  if (!firstFrameLoaded.value) {
    sseFallbackTimer = window.setTimeout(() => {
      if (streaming.value && activeSessionId === sessionId && !sseEverOpened && !firstFrameLoaded.value) {
        switchToPollFallback(sessionId)
      }
    }, 8000)
  }

  es.onopen = () => {
    if (!streaming.value || activeSessionId !== sessionId || eventSource !== es) return
    sseEverOpened = true
    if (sseFallbackTimer) {
      window.clearTimeout(sseFallbackTimer)
      sseFallbackTimer = null
    }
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
      transportLabel.value = 'SSE'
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
    openWsStream(sessionId)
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
        <span>{{ streaming ? (streamFps > 0 ? `Đang phát trực tiếp · ${streamFps} FPS${transportLabel ? ` (${transportLabel})` : ''}` : 'Đang kết nối luồng trực tiếp...') : (online ? 'Camera sẵn sàng phát khi bật' : 'Thiết bị ngoại tuyến') }}</span>
      </div>
      <div class="stream-controls">
        <button
          type="button"
          class="overlay-pill mirror-pill"
          :class="{ active: mirrored }"
          title="Lật gương ngang"
          @click="mirrored = !mirrored"
        >
          <FlipHorizontal2 :size="13" />
          <span>Lật gương</span>
        </button>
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
      <canvas
        v-show="streaming && firstFrameLoaded && useCanvas"
        ref="canvasEl"
        width="320"
        height="240"
        class="stream-img"
        :class="{ 'is-mirrored': mirrored }"
      />
      <img
        v-if="streaming && imgSrc && !useCanvas"
        v-show="firstFrameLoaded"
        :src="imgSrc"
        alt="Luồng trực tiếp ESP32-CAM"
        class="stream-img"
        :class="{ 'is-mirrored': mirrored }"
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
