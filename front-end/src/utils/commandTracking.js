const terminalStatuses = new Set(['acknowledged', 'failed', 'expired'])

const pause = (milliseconds) => new Promise((resolve) => setTimeout(resolve, milliseconds))

export const waitForCommand = async (api, command, {
  intervalMs = 450,
  waitMs = 8000,
  graceMs = 8000,
  maxWaitMs = 125_000,
  sleep = pause,
  now = Date.now,
} = {}) => {
  if (!command?.id) throw new TypeError('A persisted command ID is required')

  let current = command
  if (terminalStatuses.has(current.status)) return current
  let lastError
  const expiresAt = Date.parse(command.expires_at)
  const deadline = Math.min(now() + maxWaitMs, Number.isFinite(expiresAt) ? expiresAt + graceMs : now() + maxWaitMs)
  const encodedId = encodeURIComponent(command.id)

  while (now() <= deadline) {
    const reqStart = now()
    try {
      const remainingBefore = Math.max(0, deadline - reqStart)
      const effectiveWaitMs = waitMs > 0 && remainingBefore > 0 ? Math.min(waitMs, remainingBefore) : 0
      const path = effectiveWaitMs > 0 ? `/commands/${encodedId}?wait_ms=${effectiveWaitMs}` : `/commands/${encodedId}`
      const { data } = await api.get(path)
      if (data?.data) current = data.data
      lastError = undefined
      if (terminalStatuses.has(current.status)) return current
    } catch (error) {
      // Status reads are safe to retry. Never recreate or resend the command here.
      lastError = error
    }

    const reqElapsed = now() - reqStart
    const remaining = deadline - now()
    if (remaining <= 0) break
    const nextDelay = reqElapsed >= 800 ? Math.min(50, intervalMs) : intervalMs
    await sleep(Math.min(nextDelay, remaining))
  }

  return {
    ...current,
    status: lastError ? 'unknown' : 'expired',
    poll_error_message: lastError?.message,
  }
}
