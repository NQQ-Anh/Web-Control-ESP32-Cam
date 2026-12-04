#pragma once
#include <Arduino.h>
#include <WiFiClientSecure.h>

enum WsPollResult {
  WS_POLL_NONE = 0,
  WS_POLL_TEXT = 1,
  WS_POLL_CLOSED = 2,
  WS_POLL_ERROR = 3
};

class WsStreamClient {
public:
  WsStreamClient();
  bool connect(WiFiClientSecure &tls, const char *host, uint16_t port,
               const char *path, const char *deviceId, const char *bearerToken);
  bool sendBinary(const uint8_t *data, size_t len);
  bool sendText(const char *text, size_t len);
  bool sendPing();
  bool sendPong(const uint8_t *data, size_t len);
  void close();
  WsPollResult pollIncoming(String &outText);
  bool isConnected() const;
  uint32_t lastRxMs() const;

private:
  WiFiClientSecure *tls_ = nullptr;
  bool connected_ = false;
  uint32_t lastRxMs_ = 0;

  bool writeAll(const uint8_t *data, size_t len, uint32_t timeoutMs);
  bool readExact(uint8_t *dst, size_t len, uint32_t timeoutMs);
  bool sendFrame(uint8_t opcode, const uint8_t *data, size_t len);
};
