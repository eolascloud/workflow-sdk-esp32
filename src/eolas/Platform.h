#pragma once

// Everything the SDK needs from the chip. Platform.cpp implements it for the
// ESP32; test/host/ implements it for a computer, so the protocol code can be tested there.

#include <Arduino.h>

#include <functional>
#include <memory>

namespace eolas_sdk
{
// How a TLS server is checked. Default: the certificate bundle built into the Arduino core.
struct Tls
{
  const char *caCert = nullptr; // PEM; must stay valid
  bool insecure = false;
};

// A TCP or TLS connection.
class Transport
{
public:
  virtual ~Transport() = default;
  virtual bool connect(const String &host, uint16_t port, uint32_t timeoutMs) = 0;
  virtual int available() = 0; // bytes that can be read without waiting
  virtual int read(uint8_t *buffer, size_t size) = 0;
  virtual bool write(const uint8_t *data, size_t size) = 0; // all or nothing
  virtual bool connected() = 0;
  virtual void stop() = 0;
  virtual String error() = 0; // why connect() failed, may be empty
};

std::unique_ptr<Transport> newTransport(bool secure, const Tls &tls);
bool networkUp(); // any interface (Wi-Fi, Ethernet, PPP) has an address
uint64_t uptimeMs();
uint32_t systemTime(); // seconds since 1970, or a small number when the clock was never set
uint32_t randomNumber();

// Large buffers: PSRAM when the board has it, otherwise the normal heap.
void *bigAlloc(size_t size);
void *bigRealloc(void *pointer, size_t size);
void bigFree(void *pointer);
bool hasPsram();

void hmacSha256(const uint8_t *key, size_t keyLength, const uint8_t *data, size_t length, uint8_t out[32]);
void sha1(const uint8_t *data, size_t length, uint8_t out[20]);

bool startTask(std::function<void()> body, uint32_t stackSize, uint32_t priority, int core);
void *currentTask();
} // namespace eolas_sdk
