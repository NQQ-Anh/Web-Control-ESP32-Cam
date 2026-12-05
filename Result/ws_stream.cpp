#include "ws_stream.h"
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <mbedtls/version.h>
#include <string.h>

static void computeSha1(const uint8_t *input, size_t len, uint8_t out20[20]) {
#if defined(MBEDTLS_VERSION_NUMBER) && (MBEDTLS_VERSION_NUMBER >= 0x02070000) && (MBEDTLS_VERSION_NUMBER < 0x03000000)
  mbedtls_sha1_ret(input, len, out20);
#else
  mbedtls_sha1(input, len, out20);
#endif
}

WsStreamClient::WsStreamClient() {}

bool WsStreamClient::isConnected() const {
  return connected_ && tls_ != nullptr && tls_->connected();
}

uint32_t WsStreamClient::lastRxMs() const {
  return lastRxMs_;
}

void WsStreamClient::close() {
  if (connected_ && tls_ && tls_->connected()) {
    uint8_t closePayload[2] = {0x03, 0xE8}; // 1000 Normal Closure
    sendFrame(0x08, closePayload, sizeof(closePayload));
  }
  connected_ = false;
  if (tls_) tls_->stop();
}

bool WsStreamClient::writeAll(const uint8_t *data, size_t len, uint32_t timeoutMs) {
  if (!tls_ || !tls_->connected()) return false;
  size_t sent = 0;
  uint32_t start = millis();
  while (sent < len) {
    int n = tls_->write(data + sent, len - sent);
    if (n > 0) {
      sent += (size_t)n;
      continue;
    }
    if (!tls_->connected() || (uint32_t)(millis() - start) >= timeoutMs) {
      return false;
    }
    delay(2);
  }
  return true;
}

bool WsStreamClient::readExact(uint8_t *dst, size_t len, uint32_t timeoutMs) {
  if (!tls_) return false;
  size_t got = 0;
  uint32_t start = millis();
  while (got < len) {
    int avail = tls_->available();
    if (avail > 0) {
      int n = tls_->read(dst + got, len - got);
      if (n > 0) {
        got += (size_t)n;
        continue;
      }
    }
    if (!tls_->connected() || (uint32_t)(millis() - start) >= timeoutMs) {
      return false;
    }
    delay(1);
  }
  return true;
}

bool WsStreamClient::connect(WiFiClientSecure &tls, const char *host, uint16_t port,
                             const char *path, const char *deviceId, const char *bearerToken) {
  close();
  tls_ = &tls;
  if (!host || !*host || !path || !*path || !deviceId || !*deviceId || !bearerToken || !*bearerToken) {
    return false;
  }

  tls.stop();
  tls.setHandshakeTimeout(12);
  tls.setTimeout(5);

  if (!tls.connect(host, port)) {
    char err[96] = {0};
    tls.lastError(err, sizeof(err));
    Serial.printf("[WS] Ket noi TLS that bai: %s (InternalFree=%u)\n",
                  err, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return false;
  }

  uint8_t randKey[16];
  esp_fill_random(randKey, sizeof(randKey));
  uint8_t secKey[32] = {0};
  size_t keyOutLen = 0;
  if (mbedtls_base64_encode(secKey, sizeof(secKey) - 1, &keyOutLen, randKey, sizeof(randKey)) != 0) {
    tls.stop();
    return false;
  }
  secKey[keyOutLen] = '\0';

  // Tinh Sec-WebSocket-Accept = Base64(SHA1(Sec-WebSocket-Key + RFC6455_GUID))
  String acceptSeed((const char *)secKey);
  acceptSeed += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t sha[20];
  computeSha1((const uint8_t *)acceptSeed.c_str(), acceptSeed.length(), sha);
  uint8_t expectedAccept[40] = {0};
  size_t acceptLen = 0;
  if (mbedtls_base64_encode(expectedAccept, sizeof(expectedAccept) - 1, &acceptLen, sha, sizeof(sha)) != 0) {
    tls.stop();
    return false;
  }
  expectedAccept[acceptLen] = '\0';

  String req;
  req.reserve(512);
  req = "GET ";
  req += path;
  req += " HTTP/1.1\r\nHost: ";
  req += host;
  if (port != 443) {
    req += ":";
    req += String(port);
  }
  req += "\r\nUpgrade: websocket\r\n";
  req += "Connection: Upgrade\r\n";
  req += "Sec-WebSocket-Key: ";
  req += (const char *)secKey;
  req += "\r\nSec-WebSocket-Version: 13\r\n";
  req += "Authorization: Bearer ";
  req += bearerToken;
  req += "\r\nX-Device-Id: ";
  req += deviceId;
  req += "\r\nUser-Agent: ESP32-CAM/3.0\r\n\r\n";

  if (!writeAll((const uint8_t *)req.c_str(), req.length(), 3000)) {
    tls.stop();
    return false;
  }

  uint32_t start = millis();
  bool got101 = false;
  bool acceptOk = false;
  String line;
  line.reserve(160);

  while ((uint32_t)(millis() - start) < 5000) {
    while (tls.available() > 0) {
      int ch = tls.read();
      if (ch < 0) break;
      if (ch == '\n') {
        line.trim();
        if (line.length() == 0) {
          if (got101 && acceptOk) {
            connected_ = true;
            lastRxMs_ = millis();
            return true;
          }
          Serial.printf("[WS] Upgrade bi tu choi (101=%d accept=%d)\n", got101 ? 1 : 0, acceptOk ? 1 : 0);
          tls.stop();
          return false;
        }
        if (line.startsWith("HTTP/") && line.indexOf(" 101") > 0) {
          got101 = true;
        } else {
          String lower = line;
          lower.toLowerCase();
          if (lower.startsWith("sec-websocket-accept:")) {
            String val = line.substring(21);
            val.trim();
            if (val.equals((const char *)expectedAccept)) {
              acceptOk = true;
            }
          }
        }
        line = "";
      } else if (ch != '\r') {
        if (line.length() < 240) line += (char)ch;
      }
    }
    if (!tls.connected()) break;
    delay(2);
  }

  Serial.println("[WS] Het thoi gian cho HTTP 101 Switching Protocols");
  tls.stop();
  return false;
}

bool WsStreamClient::sendFrame(uint8_t opcode, const uint8_t *data, size_t len) {
  if (!isConnected()) return false;
  if (len > 0 && !data) return false;

  uint8_t hdr[14];
  size_t hdrLen = 2;
  hdr[0] = (uint8_t)(0x80 | (opcode & 0x0F));

  if (len < 126) {
    hdr[1] = (uint8_t)(0x80 | (uint8_t)len);
  } else if (len <= 0xFFFFU) {
    hdr[1] = (uint8_t)(0x80 | 126);
    hdr[2] = (uint8_t)((len >> 8) & 0xFF);
    hdr[3] = (uint8_t)(len & 0xFF);
    hdrLen = 4;
  } else {
    hdr[1] = (uint8_t)(0x80 | 127);
    uint64_t l64 = (uint64_t)len;
    for (int i = 0; i < 8; i++) {
      hdr[2 + i] = (uint8_t)((l64 >> ((7 - i) * 8)) & 0xFF);
    }
    hdrLen = 10;
  }

  uint8_t maskKey[4];
  esp_fill_random(maskKey, sizeof(maskKey));
  memcpy(hdr + hdrLen, maskKey, 4);
  hdrLen += 4;

  if (!writeAll(hdr, hdrLen, 2000)) {
    connected_ = false;
    tls_->stop();
    return false;
  }

  uint8_t chunk[512];
  size_t offset = 0;
  while (offset < len) {
    size_t n = len - offset;
    if (n > sizeof(chunk)) n = sizeof(chunk);
    for (size_t i = 0; i < n; i++) {
      chunk[i] = data[offset + i] ^ maskKey[(offset + i) & 3];
    }
    if (!writeAll(chunk, n, 2500)) {
      connected_ = false;
      tls_->stop();
      return false;
    }
    offset += n;
  }
  return true;
}

bool WsStreamClient::sendBinary(const uint8_t *data, size_t len) {
  return sendFrame(0x02, data, len);
}

bool WsStreamClient::sendText(const char *text, size_t len) {
  return sendFrame(0x01, (const uint8_t *)text, len);
}

bool WsStreamClient::sendPing() {
  return sendFrame(0x09, nullptr, 0);
}

bool WsStreamClient::sendPong(const uint8_t *data, size_t len) {
  return sendFrame(0x0A, data, len > 125 ? 125 : len);
}

WsPollResult WsStreamClient::pollIncoming(String &outText) {
  outText = "";
  if (!connected_ || !tls_) return WS_POLL_CLOSED;
  if (!tls_->connected()) {
    connected_ = false;
    return WS_POLL_CLOSED;
  }
  if (tls_->available() <= 0) return WS_POLL_NONE;

  uint8_t hdr[2];
  if (!readExact(hdr, 2, 1000)) {
    connected_ = false;
    tls_->stop();
    return WS_POLL_ERROR;
  }

  const uint8_t opcode = hdr[0] & 0x0F;
  const bool masked = (hdr[1] & 0x80) != 0;
  uint64_t payloadLen = hdr[1] & 0x7F;

  if (payloadLen == 126) {
    uint8_t ext[2];
    if (!readExact(ext, 2, 1000)) {
      connected_ = false;
      tls_->stop();
      return WS_POLL_ERROR;
    }
    payloadLen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
  } else if (payloadLen == 127) {
    uint8_t ext[8];
    if (!readExact(ext, 8, 1000)) {
      connected_ = false;
      tls_->stop();
      return WS_POLL_ERROR;
    }
    payloadLen = 0;
    for (int i = 0; i < 8; i++) payloadLen = (payloadLen << 8) | ext[i];
  }

  uint8_t maskKey[4] = {0};
  if (masked && !readExact(maskKey, 4, 1000)) {
    connected_ = false;
    tls_->stop();
    return WS_POLL_ERROR;
  }

  if (payloadLen > 16384) {
    connected_ = false;
    tls_->stop();
    return WS_POLL_ERROR;
  }

  uint8_t buf[1025];
  size_t keepLen = (payloadLen <= 1024) ? (size_t)payloadLen : 0;
  if (keepLen > 0) {
    if (!readExact(buf, keepLen, 1500)) {
      connected_ = false;
      tls_->stop();
      return WS_POLL_ERROR;
    }
    if (masked) {
      for (size_t i = 0; i < keepLen; i++) buf[i] ^= maskKey[i & 3];
    }
    buf[keepLen] = '\0';
  } else if (payloadLen > 0) {
    // Bo qua payload dai hon 1 KB de khong tran stack
    uint8_t sink[64];
    uint64_t rem = payloadLen;
    while (rem > 0) {
      size_t chunk = (rem > sizeof(sink)) ? sizeof(sink) : (size_t)rem;
      if (!readExact(sink, chunk, 1500)) {
        connected_ = false;
        tls_->stop();
        return WS_POLL_ERROR;
      }
      rem -= chunk;
    }
  }

  lastRxMs_ = millis();

  if (opcode == 0x08) {
    connected_ = false;
    tls_->stop();
    return WS_POLL_CLOSED;
  }
  if (opcode == 0x09) {
    sendPong(buf, keepLen);
    return WS_POLL_NONE;
  }
  if (opcode == 0x0A) {
    return WS_POLL_NONE;
  }
  if (opcode == 0x01 && keepLen > 0) {
    outText = (const char *)buf;
    return WS_POLL_TEXT;
  }
  return WS_POLL_NONE;
}
