#include "Codec.h"

#include "Platform.h"

namespace eolas_sdk
{
namespace
{
const char kWorkflowPath[] = "/api/wf-external/";
const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int hexValue(char c)
{
  if (c >= '0' && c <= '9')
  {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f')
  {
    return c - 'a' + 10;
  }
  return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int base64Value(char c)
{
  if (c >= 'A' && c <= 'Z')
  {
    return c - 'A';
  }
  if (c >= 'a' && c <= 'z')
  {
    return c - 'a' + 26;
  }
  if (c >= '0' && c <= '9')
  {
    return c - '0' + 52;
  }
  return c == '+' ? 62 : c == '/' ? 63 : -1;
}
} // namespace

bool isPlain(const String &text)
{
  for (size_t i = 0; i < text.length(); ++i)
  {
    if (static_cast<uint8_t>(text[i]) <= ' ' || text[i] == 0x7F)
    {
      return false;
    }
  }
  return true;
}

String Url::authority() const
{
  return port == (secure ? 443 : 80) ? host : host + ":" + String(static_cast<unsigned int>(port));
}

Url parseUrl(const String &input)
{
  Url url;
  String text = input;
  text.trim();
  if (text.length() == 0)
  {
    url.error = "The URL is empty";
    return url;
  }
  if (!isPlain(text))
  {
    url.error = "The URL has a space or another character that isn't allowed";
    return url;
  }
  const int schemeEnd = text.indexOf("://");
  String scheme = schemeEnd >= 0 ? text.substring(0, schemeEnd) : String("https");
  scheme.toLowerCase();
  if (scheme == "http" || scheme == "ws")
  {
    url.secure = false;
  }
  else if (scheme != "https" && scheme != "wss")
  {
    url.error = "The URL must start with wss://, https://, ws:// or http://";
    return url;
  }
  String rest = schemeEnd >= 0 ? text.substring(schemeEnd + 3) : text;
  for (const char *end : {"#", "?"})
  {
    const int at = rest.indexOf(end);
    if (at >= 0)
    {
      url.query = *end == '?' ? rest.substring(at) : String();
      rest = rest.substring(0, at);
    }
  }
  const int slash = rest.indexOf("/");
  String authority = slash >= 0 ? rest.substring(0, slash) : rest;
  url.path = slash >= 0 ? rest.substring(slash) : String("/");

  long port = 0;
  const int colon = authority.lastIndexOf(':');
  if (colon >= 0)
  {
    port = authority.substring(colon + 1).toInt();
    authority = authority.substring(0, colon);
    if (port < 1 || port > 65535)
    {
      url.error = "The port in the URL is not valid";
      return url;
    }
  }
  authority.toLowerCase();
  url.host = authority;
  if (url.host.length() == 0 || url.host.indexOf("@") >= 0)
  {
    url.error = "The URL has no valid host";
    return url;
  }
  if (url.host == "eolas.cloud" || url.host.endsWith(".eolas.cloud"))
  {
    url.secure = true;
  }
  url.port = port ? static_cast<uint16_t>(port) : (url.secure ? 443 : 80);
  return url;
}

String publicTokenOf(const Url &url)
{
  const int marker = url.path.indexOf(kWorkflowPath);
  if (marker < 0)
  {
    return String();
  }
  String raw = url.path.substring(marker + sizeof(kWorkflowPath) - 1);
  while (raw.endsWith("/"))
  {
    raw = raw.substring(0, raw.length() - 1);
  }
  if (raw.indexOf("/") >= 0)
  {
    return String();
  }
  String token;
  for (size_t i = 0; i < raw.length(); ++i)
  {
    const int high = raw[i] == '%' && i + 2 < raw.length() ? hexValue(raw[i + 1]) : -1;
    const int low = high >= 0 ? hexValue(raw[i + 2]) : -1;
    if (low >= 0)
    {
      token += static_cast<char>(high * 16 + low);
      i += 2;
    }
    else
    {
      token += raw[i];
    }
  }
  return token;
}

String hmacHex(const String &secret, const String &message)
{
  uint8_t digest[32];
  hmacSha256(reinterpret_cast<const uint8_t *>(secret.c_str()), secret.length(),
             reinterpret_cast<const uint8_t *>(message.c_str()), message.length(), digest);
  char hex[65];
  for (int i = 0; i < 32; ++i)
  {
    snprintf(hex + i * 2, 3, "%02x", digest[i]);
  }
  return String(hex);
}

String signAccessToken(const String &publicToken, const String &secret, uint32_t expiry, const String &scope)
{
  const String when(static_cast<unsigned long>(expiry));
  if (scope.length() == 0)
  {
    return when + "." + hmacHex(secret, publicToken + ":" + when);
  }
  return when + "." + scope + "." + hmacHex(secret, publicToken + ":" + when + ":" + scope);
}

String signWebhookBody(const String &secret, const String &body, uint32_t now)
{
  const String when(static_cast<unsigned long>(now));
  return String("t=") + when + ",v1=" + hmacHex(secret, when + "." + body);
}

void base64Encode(const uint8_t *data, size_t length, char *out)
{
  for (size_t i = 0; i < length; i += 3)
  {
    const size_t left = length - i;
    const uint32_t group = static_cast<uint32_t>(data[i]) << 16 | (left > 1 ? data[i + 1] << 8 : 0) | (left > 2 ? data[i + 2] : 0);
    *out++ = kBase64[group >> 18 & 63];
    *out++ = kBase64[group >> 12 & 63];
    *out++ = left > 1 ? kBase64[group >> 6 & 63] : '=';
    *out++ = left > 2 ? kBase64[group & 63] : '=';
  }
}

String base64(const uint8_t *data, size_t length)
{
  String text;
  char group[5] = "";
  for (size_t i = 0; i < length; i += 3)
  {
    base64Encode(data + i, length - i < 3 ? length - i : 3, group);
    text += group;
  }
  return text;
}

size_t base64DecodeInPlace(char *text, size_t length)
{
  uint8_t *out = reinterpret_cast<uint8_t *>(text);
  size_t written = 0;
  uint32_t bits = 0;
  int count = 0;
  for (size_t i = 0; i < length; ++i)
  {
    const int value = base64Value(text[i]);
    if (value < 0)
    {
      continue; // padding, line breaks, JSON's "\/"
    }
    bits = bits << 6 | static_cast<uint32_t>(value);
    count += 6;
    if (count >= 8)
    {
      count -= 8;
      out[written++] = static_cast<uint8_t>(bits >> count);
    }
  }
  return written;
}

String jsonQuote(const String &text)
{
  String out;
  out.reserve(text.length() + 2);
  out += '"';
  for (size_t i = 0; i < text.length(); ++i)
  {
    const char c = text[i];
    if (c == '"' || c == '\\')
    {
      out += '\\';
      out += c;
    }
    else if (static_cast<uint8_t>(c) < 0x20)
    {
      char escaped[7];
      snprintf(escaped, sizeof(escaped), "\\u%04x", c);
      out += escaped;
    }
    else
    {
      out += c;
    }
  }
  out += '"';
  return out;
}

uint32_t parseHttpDate(const String &value)
{
  // "Tue, 22 Dec 2026 23:23:00 GMT"
  int day, year, hour, minute, second; // the widths keep a hostile date from overflowing them
  char monthName[4] = "";
  const int comma = value.indexOf(",");
  if (comma < 0 ||
      sscanf(value.c_str() + comma + 1, " %2d %3s %4d %2d:%2d:%2d", &day, monthName, &year, &hour, &minute, &second) != 6)
  {
    return 0;
  }
  static const char kMonths[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *found = strstr(kMonths, monthName);
  if (!found || strlen(monthName) != 3 || year < 2024 || year > 2105 || day < 1 || day > 31 ||
      hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60)
  {
    return 0;
  }
  // Days since 1970 in the proleptic Gregorian calendar, with years starting in March.
  const int month = static_cast<int>(found - kMonths) / 3 + 1;
  const int y = month <= 2 ? year - 1 : year;
  const int era = y / 400;
  const int yearOfEra = y - era * 400;
  const int dayOfYear = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const int dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  const uint32_t days = static_cast<uint32_t>(era * 146097 + dayOfEra - 719468);
  return days * 86400UL + hour * 3600UL + minute * 60UL + second;
}

uint8_t mulawEncode(int16_t sample)
{
  int value = sample;
  const int sign = value < 0 ? 0x80 : 0;
  value = value < 0 ? -value : value;
  value = (value > 32635 ? 32635 : value) + 0x84;
  int exponent = 7;
  for (int mask = 0x4000; exponent > 0 && !(value & mask); mask >>= 1)
  {
    --exponent;
  }
  return static_cast<uint8_t>(~(sign | exponent << 4 | (value >> (exponent + 3) & 0x0F)));
}

int16_t mulawDecode(uint8_t byte)
{
  const int b = ~byte & 0xFF;
  const int sample = ((((b & 0x0F) << 3) + 0x84) << (b >> 4 & 0x07)) - 0x84;
  return static_cast<int16_t>(b & 0x80 ? -sample : sample);
}
} // namespace eolas_sdk
