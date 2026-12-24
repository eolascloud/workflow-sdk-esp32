#pragma once

// URLs, access tokens, base64 and mu-law audio. No I/O in here.

#include <Arduino.h>

namespace eolas_sdk
{
// ── URLs ────────────────────────────────────────────────────────────────────

struct Url
{
  bool secure = true;
  String host;
  uint16_t port = 443;
  String path;  // starts with "/"
  String query; // "?..." or empty
  String error; // why the URL is not valid; empty when it is

  bool valid() const { return error.length() == 0 && host.length() > 0; }
  String authority() const; // host, plus the port when it isn't the default one
};

// Without spaces and control characters, which would let a text add lines to a request.
bool isPlain(const String &text);

// http(s):// and ws(s):// URLs. eolas.cloud and *.eolas.cloud are always TLS.
Url parseUrl(const String &text);

// The part of a workflow URL after /api/wf-external/ (percent-decoded); empty when it isn't one.
String publicTokenOf(const Url &url);

// ── Access tokens (server/external_ws_auth.py, server/webhook_auth.py) ──────

String hmacHex(const String &secret, const String &message);
// "<expiry>.<hmac>", or "<expiry>.<scope>.<hmac>" with a scope.
String signAccessToken(const String &publicToken, const String &secret, uint32_t expiry, const String &scope);
// The X-Eolas-Signature header: "t=<unix>,v1=<hmac>".
String signWebhookBody(const String &secret, const String &body, uint32_t now);

// ── Encoding ────────────────────────────────────────────────────────────────

String base64(const uint8_t *data, size_t length);
inline size_t base64Length(size_t bytes) { return (bytes + 2) / 3 * 4; }
// Encodes whole or final groups into `out` (base64Length(length) characters, not terminated).
void base64Encode(const uint8_t *data, size_t length, char *out);
// Decodes in place and returns the number of bytes.
size_t base64DecodeInPlace(char *text, size_t length);

// "text" with quotes, escaped for JSON.
String jsonQuote(const String &text);

// Seconds since 1970 from an HTTP Date header, 0 when it can't be read.
uint32_t parseHttpDate(const String &value);

// ── Audio: 16 kHz G.711 mu-law ("mulaw16k", server/realtime_codec.py) ───────

uint8_t mulawEncode(int16_t sample);
int16_t mulawDecode(uint8_t byte);
} // namespace eolas_sdk
