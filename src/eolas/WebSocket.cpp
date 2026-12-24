#include "WebSocket.h"

namespace eolas_sdk
{
const char kUserAgent[] = "eolas-workflow-sdk-esp32/1.0.0";

namespace
{
bool sendAll(Transport &transport, const String &text)
{
  return transport.write(reinterpret_cast<const uint8_t *>(text.c_str()), text.length());
}

// Waits for one byte. -1: closed or timed out.
int readByte(Transport &transport, uint64_t deadline)
{
  while (uptimeMs() < deadline)
  {
    if (transport.available() > 0)
    {
      uint8_t byte;
      if (transport.read(&byte, 1) == 1)
      {
        return byte;
      }
    }
    else if (!transport.connected())
    {
      return -1;
    }
    delay(1);
  }
  return -1;
}

// One header line without its line break. False at the end of the connection.
bool readLine(Transport &transport, String &line, uint64_t deadline)
{
  line = "";
  for (;;)
  {
    const int c = readByte(transport, deadline);
    if (c < 0)
    {
      return false;
    }
    if (c == '\n')
    {
      return true;
    }
    if (c != '\r' && line.length() < 1024)
    {
      line += static_cast<char>(c);
    }
  }
}

// Status line and headers; `accept` receives Sec-WebSocket-Accept.
bool readReplyHead(Transport &transport, HttpReply &reply, String &accept, uint64_t deadline)
{
  String line;
  if (!readLine(transport, line, deadline) || !line.startsWith("HTTP/1."))
  {
    reply.error = "The server did not answer";
    return false;
  }
  reply.status = static_cast<int>(line.substring(9).toInt());
  while (readLine(transport, line, deadline))
  {
    if (line.length() == 0)
    {
      return true;
    }
    const int colon = line.indexOf(":");
    if (colon < 0)
    {
      continue;
    }
    String name = line.substring(0, colon);
    String value = line.substring(colon + 1);
    name.toLowerCase();
    value.trim();
    if (name == "date")
    {
      reply.date = parseHttpDate(value);
    }
    else if (name == "content-length")
    {
      reply.length = value.toInt();
    }
    else if (name == "sec-websocket-accept")
    {
      accept = value;
    }
  }
  reply.status = 0;
  reply.error = "The server's answer was cut off";
  return false;
}

void readBody(Transport &transport, HttpReply &reply, size_t maxBody, uint64_t deadline)
{
  if (reply.length >= 0 && static_cast<size_t>(reply.length) < maxBody)
  {
    maxBody = static_cast<size_t>(reply.length);
  }
  while (reply.body.length() < maxBody)
  {
    const int c = readByte(transport, deadline);
    if (c < 0)
    {
      return;
    }
    reply.body += static_cast<char>(c);
  }
}

bool connectTransport(Transport &transport, const Url &url, uint32_t timeoutMs, HttpReply &reply)
{
  if (transport.connect(url.host, url.port, timeoutMs))
  {
    return true;
  }
  const String detail = transport.error();
  reply.error = String("Cannot reach ") + url.host + (detail.length() ? ": " + detail : String());
  return false;
}
} // namespace

HttpReply httpRequest(const Url &url, const Tls &tls, const char *method, const String &target, const String &headers,
                      const String &body, uint32_t timeoutMs, size_t maxBody)
{
  HttpReply reply;
  std::unique_ptr<Transport> transport = newTransport(url.secure, tls);
  if (!connectTransport(*transport, url, timeoutMs, reply))
  {
    return reply;
  }
  const uint64_t deadline = uptimeMs() + timeoutMs;
  // HTTP/1.0: the body ends with the connection, never chunked.
  String head = String(method) + " " + target + " HTTP/1.0\r\nHost: " + url.authority() + "\r\nUser-Agent: " + kUserAgent +
                "\r\nConnection: close\r\n" + headers;
  if (body.length())
  {
    head += String("Content-Length: ") + String(static_cast<unsigned int>(body.length())) + "\r\n";
  }
  String accept;
  if (!sendAll(*transport, head + "\r\n" + body))
  {
    reply.error = "The connection was lost while sending";
  }
  else if (readReplyHead(*transport, reply, accept, deadline) && strcmp(method, "HEAD") != 0)
  {
    readBody(*transport, reply, maxBody, deadline);
  }
  transport->stop();
  return reply;
}

WebSocket::~WebSocket()
{
  close();
  bigFree(_buffer);
}

bool WebSocket::open(const Url &url, const Tls &tls, const String &target, const String &origin, uint32_t timeoutMs, HttpReply &reply)
{
  std::unique_ptr<Transport> transport = newTransport(url.secure, tls);
  if (!connectTransport(*transport, url, timeoutMs, reply))
  {
    return false;
  }
  uint8_t nonce[16];
  for (size_t i = 0; i < sizeof(nonce); i += 4)
  {
    const uint32_t random = randomNumber();
    memcpy(nonce + i, &random, 4);
  }
  const String key = base64(nonce, sizeof(nonce));
  String request = String("GET ") + target + " HTTP/1.1\r\nHost: " + url.authority() + "\r\nUser-Agent: " + kUserAgent +
                   "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key + "\r\n";
  if (origin.length())
  {
    request += "Origin: " + origin + "\r\n";
  }
  const uint64_t deadline = uptimeMs() + timeoutMs;
  String accept;
  if (!sendAll(*transport, request + "\r\n"))
  {
    reply.error = "The connection was lost while sending";
    return false;
  }
  if (!readReplyHead(*transport, reply, accept, deadline))
  {
    return false;
  }
  if (reply.status != 101)
  {
    // A short wait is enough: the body only improves the error message.
    readBody(*transport, reply, 200, uptimeMs() + 1000);
    return false;
  }
  const String expected = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t digest[20];
  sha1(reinterpret_cast<const uint8_t *>(expected.c_str()), expected.length(), digest);
  if (accept != base64(digest, sizeof(digest)))
  {
    reply.status = 0;
    reply.error = "The server's WebSocket answer is not valid";
    return false;
  }
  _transport = std::move(transport);
  _lastReceivedMs = uptimeMs();
  return true;
}

void WebSocket::close()
{
  if (!_transport)
  {
    return;
  }
  if (_transport->connected() && _outLength == 0)
  {
    const uint8_t normal[2] = {0x03, 0xE8}; // 1000
    if (beginFrame(0x8, sizeof(normal)) && write(normal, sizeof(normal)))
    {
      flush();
    }
  }
  _transport->stop();
  _transport.reset();
}

// ── Receiving ───────────────────────────────────────────────────────────────

bool WebSocket::reserve(size_t size)
{
  if (size <= _capacity)
  {
    return true;
  }
  void *grown = bigRealloc(_buffer, size);
  if (!grown)
  {
    return false;
  }
  _buffer = static_cast<uint8_t *>(grown);
  _capacity = size;
  return true;
}

void WebSocket::releaseMessage()
{
  if (_delivered && _capacity > kKeepBuffer)
  {
    bigFree(_buffer);
    _buffer = nullptr;
    _capacity = 0;
  }
  if (_delivered)
  {
    _length = 0;
  }
}

WebSocket::Event WebSocket::fail(const char *reason)
{
  if (_closeReason.length() == 0)
  {
    _closeReason = reason;
  }
  if (_transport)
  {
    _transport->stop();
    _transport.reset();
  }
  return Event::Closed;
}

// Reads a frame header byte by byte. True once complete.
bool WebSocket::readHeader()
{
  for (;;)
  {
    size_t needed = 2;
    if (_headerLength >= 2)
    {
      const uint8_t size = _header[1] & 0x7F;
      needed += size == 126 ? 2 : size == 127 ? 8 : 0;
    }
    if (_headerLength == needed)
    {
      return true;
    }
    if (_transport->available() <= 0 || _transport->read(_header + _headerLength, 1) != 1)
    {
      return false;
    }
    ++_headerLength;
  }
}

// Keeps the first and the last KB of a message that doesn't fit.
void WebSocket::append(const uint8_t *data, size_t length)
{
  while (length > 0 && _length < kEdge)
  {
    _buffer[_length++] = *data++;
    --length;
  }
  if (length > kEdge)
  {
    data += length - kEdge;
    length = kEdge;
  }
  const size_t overflow = _length + length > 2 * kEdge ? _length + length - 2 * kEdge : 0;
  if (overflow)
  {
    memmove(_buffer + kEdge, _buffer + kEdge + overflow, _length - kEdge - overflow);
    _length -= overflow;
  }
  memcpy(_buffer + _length, data, length);
  _length += length;
}

WebSocket::Event WebSocket::poll(size_t maxMessage)
{
  if (!_transport)
  {
    return Event::Closed;
  }
  if (_delivered)
  {
    releaseMessage();
    _delivered = false;
    _length = _fullSize = 0;
    _truncated = false;
  }
  // Bounded, so a fast sender can't keep the caller in here.
  for (int budget = 64; budget > 0; --budget)
  {
    if (!_inFrame)
    {
      if (!readHeader())
      {
        break;
      }
      _headerLength = 0;
      _inFrame = true;
      _final = _header[0] & 0x80;
      _opcode = _header[0] & 0x0F;
      _controlLength = 0;
      _frameLeft = _header[1] & 0x7F;
      if (_header[0] & 0x70 || _header[1] & 0x80 || (_opcode & 0x7) > 2) // 3-7 and 11-15 are reserved
      {
        return fail("The server sent an invalid frame");
      }
      if (_frameLeft >= 126)
      {
        const int bytes = _frameLeft == 126 ? 2 : 8;
        _frameLeft = 0;
        for (int i = 0; i < bytes; ++i)
        {
          _frameLeft = _frameLeft << 8 | _header[2 + i];
        }
      }
      if (_opcode >= 0x8)
      {
        if (_frameLeft > sizeof(_control) || !_final)
        {
          return fail("The server sent an invalid frame");
        }
      }
      else
      {
        if ((_opcode == 0) != _inMessage)
        {
          return fail("The server sent an invalid frame");
        }
        _inMessage = true;
        _fullSize += static_cast<size_t>(_frameLeft);
        if (!_truncated && (_frameLeft > maxMessage || _fullSize > maxMessage || !reserve(_fullSize + 1)))
        {
          if (!reserve(2 * kEdge + 1))
          {
            return fail("Out of memory");
          }
          _truncated = true;
          _length = _length > kEdge ? kEdge : _length;
        }
      }
    }
    if (_frameLeft > 0)
    {
      const int waiting = _transport->available();
      if (waiting <= 0)
      {
        break;
      }
      size_t want = _frameLeft < static_cast<uint64_t>(waiting) ? static_cast<size_t>(_frameLeft) : static_cast<size_t>(waiting);
      int got;
      if (_opcode >= 0x8)
      {
        got = _transport->read(_control + _controlLength, want);
        _controlLength += got > 0 ? got : 0;
      }
      else if (_truncated)
      {
        uint8_t chunk[256];
        got = _transport->read(chunk, want < sizeof(chunk) ? want : sizeof(chunk));
        if (got > 0)
        {
          append(chunk, static_cast<size_t>(got));
        }
      }
      else
      {
        got = _transport->read(_buffer + _length, want);
        _length += got > 0 ? got : 0;
      }
      if (got <= 0)
      {
        break;
      }
      _lastReceivedMs = uptimeMs();
      _frameLeft -= got;
    }
    if (_frameLeft == 0)
    {
      const Event event = finishFrame();
      if (event != Event::None)
      {
        return event;
      }
    }
  }
  // Checked last: data that arrived before the server hung up still counts.
  if (_transport->available() <= 0 && !_transport->connected())
  {
    return fail("The connection was lost");
  }
  return Event::None;
}

WebSocket::Event WebSocket::finishFrame()
{
  _inFrame = false;
  _lastReceivedMs = uptimeMs();
  switch (_opcode)
  {
    case 0x8: // close
    {
      if (_controlLength > 2)
      {
        for (int i = 2; i < _controlLength; ++i)
        {
          _closeReason += static_cast<char>(_control[i]);
        }
      }
      close();
      return fail("The server closed the connection");
    }
    case 0x9: // ping
      if (!beginFrame(0xA, _controlLength) || !write(_control, _controlLength) || !flush())
      {
        return fail("The connection was lost");
      }
      return Event::None;
    case 0xA: // pong
      return Event::None;
    default:
      if (!_final)
      {
        return Event::None;
      }
      _inMessage = false;
      _delivered = true;
      _buffer[_length] = 0;
      return Event::Message;
  }
}

// ── Sending ─────────────────────────────────────────────────────────────────

bool WebSocket::beginFrame(uint8_t opcode, size_t length)
{
  if (!_transport)
  {
    return false;
  }
  const uint32_t mask = randomNumber();
  memcpy(_mask, &mask, 4);
  _maskAt = 0;
  _groupLength = 0;
  _outLength = 0;
  _out[_outLength++] = 0x80 | opcode;
  if (length < 126)
  {
    _out[_outLength++] = 0x80 | static_cast<uint8_t>(length);
  }
  else
  {
    const int bytes = length <= 0xFFFF ? 2 : 8;
    _out[_outLength++] = 0x80 | (bytes == 2 ? 126 : 127);
    for (int i = bytes - 1; i >= 0; --i)
    {
      _out[_outLength++] = static_cast<uint8_t>(static_cast<uint64_t>(length) >> (8 * i));
    }
  }
  memcpy(_out + _outLength, _mask, 4);
  _outLength += 4;
  return true;
}

bool WebSocket::write(const uint8_t *data, size_t length)
{
  for (size_t i = 0; i < length; ++i)
  {
    if (_outLength == sizeof(_out) && !flush())
    {
      return false;
    }
    _out[_outLength++] = data[i] ^ _mask[_maskAt++ & 3];
  }
  return true;
}

bool WebSocket::writeBase64(const uint8_t *data, size_t length)
{
  char text[256];
  while (length > 0)
  {
    if (_groupLength == 0 && length >= 3)
    {
      const size_t bytes = length < 192 ? length - length % 3 : 192; // 192 bytes -> 256 characters
      base64Encode(data, bytes, text);
      if (!write(reinterpret_cast<const uint8_t *>(text), base64Length(bytes)))
      {
        return false;
      }
      data += bytes;
      length -= bytes;
      continue;
    }
    _group[_groupLength++] = *data++;
    --length;
    if (_groupLength == 3 && !endBase64())
    {
      return false;
    }
  }
  return true;
}

bool WebSocket::endBase64()
{
  if (_groupLength == 0)
  {
    return true;
  }
  char text[4];
  base64Encode(_group, _groupLength, text);
  _groupLength = 0;
  return write(reinterpret_cast<const uint8_t *>(text), sizeof(text));
}

bool WebSocket::flush()
{
  const size_t length = _outLength;
  _outLength = 0;
  if (!_transport)
  {
    return false;
  }
  if (length && !_transport->write(_out, length))
  {
    _transport->stop(); // half a frame may be out: nothing can follow it
    return false;
  }
  return true;
}

bool WebSocket::end()
{
  return flush();
}

bool WebSocket::ping()
{
  return beginFrame(0x9, 0) && flush();
}
} // namespace eolas_sdk
