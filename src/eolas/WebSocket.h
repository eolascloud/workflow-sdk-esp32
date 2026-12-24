#pragma once

// A small WebSocket client (RFC 6455) and one-shot HTTP requests over a Transport.
//
// Written for the workflow connection rather than using a general library, because it needs
// things those don't give: the server's reason when it refuses a connection, messages far
// larger than 15 KB, and skipping one that doesn't fit in memory without disconnecting.

#include <Arduino.h>

#include "Codec.h"
#include "Platform.h"

namespace eolas_sdk
{
extern const char kUserAgent[];

struct HttpReply
{
  int status = 0; // 0: no answer, see error
  String body;
  uint32_t date = 0; // the server's clock (Date header), 0 when missing
  long length = -1;  // Content-Length, -1 when missing
  String error;
};

// One HTTP request on a new connection. `headers`: complete lines, each ending in \r\n.
HttpReply httpRequest(const Url &url, const Tls &tls, const char *method, const String &target, const String &headers,
                      const String &body, uint32_t timeoutMs, size_t maxBody = 512);

class WebSocket
{
public:
  static constexpr size_t kEdge = 1024;        // kept from each end of a message that is too large

  enum class Event : uint8_t
  {
    None,
    Message,
    Closed,
  };

  ~WebSocket();

  // Opens the connection. False when refused; `reply` says why (status is 101 on success).
  bool open(const Url &url, const Tls &tls, const String &target, const String &origin, uint32_t timeoutMs, HttpReply &reply);
  void close();

  // Reads what has arrived, without waiting. After Message, use the message*() members until the next poll().
  Event poll(size_t maxMessage);
  char *message() { return reinterpret_cast<char *>(_buffer); }
  size_t messageLength() const { return _length; }
  // The message was larger than maxMessage (or free memory): only its first and last KB were kept.
  bool messageTruncated() const { return _truncated; }
  size_t messageFullSize() const { return _fullSize; }
  void releaseMessage(); // frees a large buffer once the message has been handled

  // A message is sent as begin(), any number of write()s that add up to `length`, then end().
  bool begin(bool binary, size_t length) { return beginFrame(binary ? 0x2 : 0x1, length); }
  bool write(const uint8_t *data, size_t length);
  // Base64 of all the bytes given until endBase64(): base64Length(total) characters.
  bool writeBase64(const uint8_t *data, size_t length);
  bool endBase64();
  bool end();
  bool ping();

  uint64_t lastReceivedMs() const { return _lastReceivedMs; }
  const String &closeReason() const { return _closeReason; }

private:
  static constexpr size_t kKeepBuffer = 16384; // larger buffers are freed after use

  bool beginFrame(uint8_t opcode, size_t length);
  bool flush();
  bool readHeader();
  bool reserve(size_t size);
  void append(const uint8_t *data, size_t length);
  Event finishFrame();
  Event fail(const char *reason);

  std::unique_ptr<Transport> _transport;
  String _closeReason;
  uint64_t _lastReceivedMs = 0;

  // Incoming frame
  uint8_t _header[10];
  uint8_t _headerLength = 0;
  bool _inFrame = false;
  uint8_t _opcode = 0;
  bool _final = false;
  uint64_t _frameLeft = 0;
  uint8_t _control[125];
  uint8_t _controlLength = 0;

  // Incoming message
  uint8_t *_buffer = nullptr;
  size_t _capacity = 0;
  size_t _length = 0;
  size_t _fullSize = 0;
  bool _truncated = false;
  bool _inMessage = false;
  bool _delivered = false;

  // Outgoing frame: masked in here, so small writes leave as one packet
  uint8_t _out[1400];
  size_t _outLength = 0;
  uint8_t _mask[4];
  size_t _maskAt = 0;
  uint8_t _group[3];
  size_t _groupLength = 0;
};
} // namespace eolas_sdk
