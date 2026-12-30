#include "EolasWorkflow.h"

#include <algorithm>

using eolas_sdk::uptimeMs;

namespace
{
constexpr uint32_t kConnectTimeoutMs = 10000;
constexpr uint32_t kHelloTimeoutMs = 15000;
constexpr uint32_t kRunStartTimeoutMs = 15000;
constexpr uint32_t kPingIntervalMs = 25000;
constexpr uint32_t kSilenceTimeoutMs = 70000;
constexpr uint32_t kMaxRetryMs = 30000;
// Tokens work once, and two signed for the same second are the same token. A random lifetime keeps
// boards that start together (or one that reconnects at once) from sharing one. The server takes up to an hour.
constexpr uint32_t kTokenLifetime = 60; // seconds, plus up to:
constexpr uint32_t kTokenLifetimeSpread = 600;
constexpr size_t kMaxOutgoing = 4 * 1024 * 1024 - 1024; // the server closes the connection above 4 MB
constexpr size_t kAudioPiece = 512;     // samples per audio callback

// ── Clock ───────────────────────────────────────────────────────────────────
// Tokens carry an expiry time. When the board has no clock (NTP not set up) or a wrong one, the
// time comes from the server's Date header. The system clock is never changed.

std::atomic<int64_t> gClockOffset{0}; // server time minus uptime, in seconds; 0: not used

uint32_t unixNow()
{
  const int64_t offset = gClockOffset;
  if (offset)
  {
    return static_cast<uint32_t>(offset + static_cast<int64_t>(uptimeMs() / 1000));
  }
  const uint32_t now = eolas_sdk::systemTime();
  return now > 1700000000 ? now : 0;
}

void setClock(uint32_t date)
{
  gClockOffset = static_cast<int64_t>(date) - static_cast<int64_t>(uptimeMs() / 1000);
}

// ── JSON ────────────────────────────────────────────────────────────────────

struct BigAllocator : ArduinoJson::Allocator
{
  void *allocate(size_t size) override { return eolas_sdk::bigAlloc(size); }
  void deallocate(void *pointer) override { eolas_sdk::bigFree(pointer); }
  void *reallocate(void *pointer, size_t size) override { return eolas_sdk::bigRealloc(pointer, size); }
};

BigAllocator &bigAllocator()
{
  static BigAllocator allocator;
  return allocator;
}

// Feeds the parser a message without its base64 data, which is decoded where it is instead.
struct SkippingReader
{
  const char *at;
  const char *end;
  const char *skipFrom;
  const char *skipTo;

  int read()
  {
    if (at == skipFrom)
    {
      at = skipTo;
    }
    return at < end ? static_cast<uint8_t>(*at++) : -1;
  }
  size_t readBytes(char *buffer, size_t size)
  {
    size_t count = 0;
    for (int c; count < size && (c = read()) >= 0; ++count)
    {
      buffer[count] = static_cast<char>(c);
    }
    return count;
  }
};

// The closing quote of the JSON string that starts at `p`.
const char *endOfString(const char *p, const char *end)
{
  for (const char *from = p; p < end; ++p)
  {
    p = static_cast<const char *>(memchr(p, '"', end - p));
    if (!p)
    {
      return nullptr;
    }
    const char *slash = p;
    while (slash > from && slash[-1] == '\\')
    {
      --slash;
    }
    if ((p - slash) % 2 == 0)
    {
      return p;
    }
  }
  return nullptr;
}

// Finds the value of a key of the message itself. Steps choose the names inside "outputs", so
// those must never be taken for the message's own.
const char *findValue(const char *from, const char *end, const char *key)
{
  int depth = 0;
  for (const char *p = from; p < end; ++p)
  {
    if (*p == '{' || *p == '[')
    {
      ++depth;
    }
    else if (*p == '}' || *p == ']')
    {
      --depth;
    }
    else if (*p == '"')
    {
      const char *name = p + 1;
      p = endOfString(name, end);
      if (!p)
      {
        return nullptr;
      }
      if (depth != 1 || static_cast<size_t>(p - name) != strlen(key) || memcmp(name, key, p - name) != 0)
      {
        continue;
      }
      const char *value = p + 1;
      while (value < end && (*value == ' ' || *value == ':'))
      {
        ++value;
      }
      if (value > p + 1 && value < end)
      {
        return value;
      }
    }
  }
  return nullptr;
}

bool findString(const char *from, const char *end, const char *key, const char *&valueStart, const char *&valueEnd)
{
  const char *value = findValue(from, end, key);
  if (!value || *value != '"')
  {
    return false;
  }
  valueStart = value + 1;
  valueEnd = endOfString(valueStart, end);
  return valueEnd != nullptr;
}

const char *text(JsonVariantConst value, const char *fallback = "")
{
  return value | fallback;
}

String toText(JsonVariantConst value)
{
  if (value.isNull())
  {
    return String();
  }
  if (value.is<const char *>())
  {
    return String(value.as<const char *>());
  }
  String json;
  serializeJson(value, json);
  return json;
}

bool startsWith(const char *string, const char *prefix)
{
  return strncmp(string, prefix, strlen(prefix)) == 0;
}

String slice(const char *start, const char *stop)
{
  String out;
  while (start < stop)
  {
    out += *start++;
  }
  return out;
}

// {"type":"...","run_id":1,"node_key":"..."  (left open)
String messageHead(const char *type, int runId, const String &nodeKey)
{
  return String("{\"type\":\"") + type + "\",\"run_id\":" + String(runId) + ",\"node_key\":" + eolas_sdk::jsonQuote(nodeKey);
}

// Sketches set up their speaker with it, so a rate that can't be right is not passed on.
uint32_t sampleRateOf(JsonObjectConst message, uint32_t usual)
{
  const uint32_t rate = message["sample_rate"] | usual;
  return rate >= 4000 && rate <= 192000 ? rate : usual;
}

// Hands PCM or mu-law bytes to `callback` as aligned samples.
void deliverAudio(const char *format, const uint8_t *data, size_t size, uint32_t sampleRate,
                  const std::function<void(const int16_t *, size_t, uint32_t)> &callback)
{
  const bool mulaw = strcmp(format, "mulaw") == 0;
  const bool unsigned8 = strcmp(format, "pcm_u8") == 0;
  if (!callback || !(mulaw || unsigned8 || strcmp(format, "pcm16") == 0 || strcmp(format, "raw") == 0))
  {
    return;
  }
  std::unique_ptr<int16_t[]> samples(new int16_t[kAudioPiece]);
  const size_t width = mulaw || unsigned8 ? 1 : 2;
  const size_t total = size / width;
  for (size_t done = 0; done < total;)
  {
    const size_t count = std::min(kAudioPiece, total - done);
    if (width == 2)
    {
      memcpy(samples.get(), data + done * 2, count * 2);
    }
    else
    {
      for (size_t i = 0; i < count; ++i)
      {
        const uint8_t byte = data[done + i];
        samples[i] = mulaw ? eolas_sdk::mulawDecode(byte) : static_cast<int16_t>((byte - 128) * 256);
      }
    }
    callback(samples.get(), count, sampleRate);
    done += count;
  }
}

// <slug>.eolas.cloud goes through the relay, which only forwards text messages.
bool isRelay(const String &host)
{
  return host.endsWith(".eolas.cloud") && host != "api.eolas.cloud";
}
} // namespace

// ── Event data ──────────────────────────────────────────────────────────────

JsonArrayConst EolasInfo::inputSchema() const
{
  return message ? (*message)["input_schema"].as<JsonArrayConst>() : JsonArrayConst();
}

JsonObjectConst EolasResult::outputs() const
{
  return message ? (*message)["outputs"].as<JsonObjectConst>() : JsonObjectConst();
}

String EolasResult::output(const char *stepKey) const
{
  return toText(outputs()[stepKey]);
}

JsonArrayConst EolasInput::fields() const
{
  return message ? (*message)["form_fields"].as<JsonArrayConst>() : JsonArrayConst();
}

JsonArrayConst EolasInput::requiredFiles() const
{
  return message ? (*message)["required_files"].as<JsonArrayConst>() : JsonArrayConst();
}

// ── Connection ──────────────────────────────────────────────────────────────

EolasWorkflow::EolasWorkflow() : _realtime(*this) {}

EolasWorkflow::~EolasWorkflow() {}

bool EolasWorkflow::begin(const String &url, const String &secret)
{
  Target target;
  target.url = eolas_sdk::parseUrl(url);
  target.publicToken = eolas_sdk::publicTokenOf(target.url);
  target.secret = secret;
  target.secret.trim();
  if (target.url.valid() && target.publicToken.length() == 0)
  {
    target.url.error = "The URL must end in /api/wf-external/<key>: copy it from the Workflow SDK node";
  }
  Lock lock(_mutex);
  _next = target;
  if (_maxMessage == 0)
  {
    _maxMessage = eolas_sdk::hasPsram() ? 2 * 1024 * 1024 : 48 * 1024;
  }
  _error = target.url.error;
  _restart = true;
  return target.url.valid();
}

void EolasWorkflow::end()
{
  Lock lock(_mutex);
  _next = Target();
  _error = "";
  _restart = true;
}

String EolasWorkflow::lastError() const
{
  Lock lock(_mutex);
  return _error;
}

EolasInfo EolasWorkflow::info() const
{
  Lock lock(_mutex);
  return _info;
}

void EolasWorkflow::setError(const String &message)
{
  {
    Lock lock(_mutex);
    _error = message;
  }
  if (_onError)
  {
    _onError(message);
  }
}

bool EolasWorkflow::startTask(uint32_t stackSize, uint32_t priority, int core)
{
  if (_ownTask)
  {
    return true;
  }
  _ownTask = this; // not a task: from here on, loop() does nothing in any other one
  const bool started = eolas_sdk::startTask(
      [this]()
      {
        _ownTask = eolas_sdk::currentTask();
        for (;;)
        {
          loop();
          delay(_realtime._active ? 1 : 10);
        }
      },
      stackSize, priority, core);
  if (!started)
  {
    _ownTask = nullptr;
  }
  return started;
}

void EolasWorkflow::loop()
{
  void *self = eolas_sdk::currentTask();
  if (_loopTask == self || (_ownTask && _ownTask != self))
  {
    return; // called from a callback, or the SDK's own task does the work
  }
  _loopTask = self;
  step();
  _loopTask = nullptr;
}

void EolasWorkflow::step()
{
  if (_restart.exchange(false))
  {
    lost("");
    {
      Lock lock(_mutex);
      _target = _next;
    }
    _retryAtMs = 0;
    _retryDelayMs = 1000;
  }
  if (!_target.url.valid())
  {
    _state = EolasState::Stopped;
    return;
  }
  if (!eolas_sdk::networkUp())
  {
    if (_socket)
    {
      lost("The network is down");
    }
    _state = EolasState::WaitingForNetwork;
    _retryAtMs = 0;
    return;
  }
  if (!_socket)
  {
    if (uptimeMs() >= _retryAtMs)
    {
      connect();
    }
    return;
  }

  for (int i = 0; i < 16; ++i)
  {
    eolas_sdk::WebSocket::Event event;
    String reason;
    {
      Lock lock(_mutex);
      event = _socket->poll(_maxMessage);
      reason = _socket->closeReason();
    }
    if (event == eolas_sdk::WebSocket::Event::None)
    {
      break;
    }
    if (event == eolas_sdk::WebSocket::Event::Closed)
    {
      if (_ready)
      {
        lost(reason);
        return;
      }
      // The server can accept a connection and close it when the workflow refuses it: ask again
      // over HTTP, which does tell why.
      {
        Lock lock(_mutex);
        _socket.reset();
      }
      String error;
      const String token = accessToken(error);
      if (error.length())
      {
        retry(error);
        return;
      }
      refused(eolas_sdk::httpRequest(_target.url, _tls, "GET", _target.url.path + (token.length() ? "?t=" + token : String()),
                                 "Origin: " + _origin + "\r\n", String(), kConnectTimeoutMs));
      return;
    }
    // Only this task reads the socket, so the message can be used without the lock.
    if (_socket->messageTruncated())
    {
      handleTruncated(_socket->message(), _socket->messageLength(), _socket->messageFullSize());
    }
    else
    {
      handleMessage(_socket->message(), _socket->messageLength());
    }
    {
      Lock lock(_mutex);
      _socket->releaseMessage();
    }
    if (_restart)
    {
      return;
    }
  }

  const uint64_t now = uptimeMs();
  if (!_ready)
  {
    if (now - _connectedMs > kHelloTimeoutMs)
    {
      retry("The workflow did not answer");
    }
    return;
  }
  failRuns(true, "failed", "Eolas Cloud did not start the run in time");
  const uint64_t received = _socket->lastReceivedMs();
  if (now - received > kSilenceTimeoutMs)
  {
    lost("The connection went silent");
  }
  else if (now - received > kPingIntervalMs && now - _pingMs > kPingIntervalMs)
  {
    Lock lock(_mutex);
    _pingMs = now;
    _socket->ping();
  }
}

bool EolasWorkflow::learnTime(String &error)
{
  const eolas_sdk::HttpReply reply = eolas_sdk::httpRequest(_target.url, _tls, "HEAD", "/", String(), String(), kConnectTimeoutMs);
  if (reply.date)
  {
    setClock(reply.date);
    return true;
  }
  error = reply.error.length() ? reply.error : String("This board's clock is not set and the server did not send the time");
  return false;
}

String EolasWorkflow::accessToken(String &error)
{
  if (_tokenProvider)
  {
    String token = _tokenProvider();
    token.trim();
    if (token.length() == 0)
    {
      error = "The token provider returned no access token";
    }
    else if (!eolas_sdk::isPlain(token)) // for instance an error page
    {
      error = "The token provider returned something that isn't an access token";
    }
    return token;
  }
  if (_target.secret.length() == 0)
  {
    error = "No secret: pass the one from the Workflow SDK node to begin()";
    return String();
  }
  if (!unixNow() && !learnTime(error))
  {
    return String();
  }
  return eolas_sdk::signAccessToken(_target.publicToken, _target.secret, unixNow() + kTokenLifetime + eolas_sdk::randomNumber() % kTokenLifetimeSpread,
                                _watchAll ? "" : "own");
}

void EolasWorkflow::connect()
{
  _state = EolasState::Connecting;
  String error;
  const String token = accessToken(error);
  if (error.length())
  {
    retry(error);
    return;
  }
  // Opened without the lock: this takes seconds, and nothing else can use the socket yet.
  std::unique_ptr<eolas_sdk::WebSocket> socket(new eolas_sdk::WebSocket());
  eolas_sdk::HttpReply reply;
  if (!socket->open(_target.url, _tls, _target.url.path + "?t=" + token, _origin, kConnectTimeoutMs, reply))
  {
    refused(reply);
    return;
  }
  Lock lock(_mutex);
  _socket = std::move(socket);
  _binaryAudio = !isRelay(_target.url.host);
  _connectedMs = _pingMs = uptimeMs();
}

void EolasWorkflow::refused(const eolas_sdk::HttpReply &reply)
{
  if (reply.status == 401 && reply.date && !_clockFixed)
  {
    const uint32_t now = unixNow();
    const uint32_t drift = now > reply.date ? now - reply.date : reply.date - now;
    if (drift > 20)
    {
      // The secret may be fine and the board's clock wrong: use the server's time and try once more.
      setClock(reply.date);
      _clockFixed = true;
      _retryAtMs = 0;
      return;
    }
  }
  String reason = reply.body;
  reason.trim();
  if (reply.status == 403 && reason.indexOf("already used") >= 0 && !_tokenProvider)
  {
    _retryAtMs = uptimeMs() + 200; // another board signed the same token: a new one will do
    return;
  }
  switch (reply.status)
  {
    case 0:
      retry(reply.error);
      break;
    case 401:
      retry("Eolas Cloud refused the secret: copy the URL and the secret again, or generate new keys in the Workflow SDK node");
      break;
    case 403:
      retry("Eolas Cloud refused the connection: " + reason);
      break;
    case 404:
      retry("No workflow has this URL: copy it again from the Workflow SDK node");
      break;
    case 502:
    case 503:
    case 504:
      retry("Eolas Cloud can't be reached right now");
      break;
    case 400:
    case 426: // the check over HTTP passed, so only the connection itself failed
      retry("The connection was closed before the workflow answered");
      break;
    default:
      retry("The server answered HTTP " + String(reply.status));
      break;
  }
}

void EolasWorkflow::retry(const String &error)
{
  {
    Lock lock(_mutex);
    _socket.reset();
  }
  _clockFixed = false;
  _state = EolasState::Retrying;
  // A little random, so boards that lost the same server don't all come back at once.
  _retryAtMs = uptimeMs() + _retryDelayMs + eolas_sdk::randomNumber() % (_retryDelayMs / 4);
  _retryDelayMs = std::min(_retryDelayMs * 2, kMaxRetryMs);
  setError(error);
}

// The connection ended. An empty reason: on purpose.
void EolasWorkflow::lost(const String &reason)
{
  bool wasReady;
  {
    Lock lock(_mutex);
    wasReady = _ready.exchange(false);
    _socket.reset();
    if (reason.length())
    {
      _error = reason;
    }
  }
  _state = EolasState::Retrying;
  _retryDelayMs = 1000;
  _retryAtMs = uptimeMs() + 500 + eolas_sdk::randomNumber() % 1000;
  _realtime.finish("disconnected");
  failRuns(false, "disconnected", reason.length() ? reason : String("Disconnected"));
  if (wasReady && _onDisconnected)
  {
    _onDisconnected(reason.length() ? reason : String("Disconnected"));
  }
}

// ── Runs ────────────────────────────────────────────────────────────────────

bool EolasWorkflow::run(const JsonDocument &inputs, ResultCallback done)
{
  JsonDocument message;
  message["type"] = "run";
  message["input_data"].to<JsonObject>();
  if (inputs.is<JsonObjectConst>())
  {
    message["input_data"] = inputs;
  }
  Run entry;
  entry.sentMs = uptimeMs();
  entry.done = std::move(done);
  Lock lock(_mutex); // the server answers runs in the order they were sent
  if (!send(message))
  {
    return false;
  }
  _runs.push_back(std::move(entry));
  return true;
}

EolasResult EolasWorkflow::runAndWait(const JsonDocument &inputs, uint32_t timeoutMs)
{
  struct Shared
  {
    EolasResult result;
    std::atomic<bool> done{false};
  };
  auto shared = std::make_shared<Shared>();
  EolasResult failure;
  failure.status = "failed";
  if (_loopTask == eolas_sdk::currentTask())
  {
    failure.error = "runAndWait() can't be used in a callback: use run()";
    return failure;
  }
  const uint64_t deadline = uptimeMs() + timeoutMs;
  bool sent = false;
  while (uptimeMs() < deadline)
  {
    if (!sent && _ready)
    {
      sent = run(inputs, [shared](const EolasResult &result)
                 {
                   shared->result = result;
                   shared->done = true;
                 });
    }
    if (shared->done)
    {
      return shared->result;
    }
    if (!sent && _state == EolasState::Stopped && !_restart)
    {
      failure.error = lastError().length() ? lastError() : String("Call begin() first");
      return failure;
    }
    loop();
    delay(2);
  }
  failure.status = "timeout";
  failure.error = sent ? String("The run did not finish in time") : "Not connected to Eolas Cloud: " + lastError();
  return failure;
}

bool EolasWorkflow::cancel(int runId)
{
  return sendText("{\"type\":\"cancel\",\"run_id\":" + String(runId) + "}");
}

// Whether events of this run are for the sketch. With watchAllRuns() every run is followed.
bool EolasWorkflow::tracks(int runId)
{
  Lock lock(_mutex);
  for (const Run &run : _runs)
  {
    if (run.id == runId)
    {
      return true;
    }
  }
  if (!_watchAll || std::find(std::begin(_finished), std::end(_finished), runId) != std::end(_finished))
  {
    return false;
  }
  Run other;
  other.id = runId;
  _runs.push_back(std::move(other));
  return true;
}

void EolasWorkflow::finishRun(int runId, EolasResult result)
{
  Run run;
  {
    Lock lock(_mutex);
    auto found = std::find_if(_runs.begin(), _runs.end(), [runId](const Run &r) { return r.id == runId; });
    if (found == _runs.end())
    {
      return;
    }
    run = std::move(*found);
    _runs.erase(found);
    _finished[_finishedAt++ % 8] = runId;
  }
  result.runId = runId;
  for (auto step = run.steps.rbegin(); step != run.steps.rend() && result.finalOutput.length() == 0; ++step)
  {
    if (step->completed)
    {
      result.finalOutput = result.output(step->key.c_str());
      if (result.finalOutput.length() == 0)
      {
        result.finalOutput = step->preview;
      }
    }
  }
  if (result.status == "failed" && result.error.length() == 0)
  {
    result.error = run.error;
  }
  if (run.done)
  {
    run.done(result);
  }
  if (_onFinished)
  {
    _onFinished(result);
  }
}

// Ends every run, or only the ones the server never confirmed.
void EolasWorkflow::failRuns(bool onlyExpired, const char *status, const String &error)
{
  for (;;)
  {
    Run run;
    {
      Lock lock(_mutex);
      const uint64_t now = uptimeMs();
      auto found = std::find_if(_runs.begin(), _runs.end(), [&](const Run &r)
                                { return !onlyExpired || (r.id == 0 && now - r.sentMs > kRunStartTimeoutMs); });
      if (found == _runs.end())
      {
        return;
      }
      run = std::move(*found);
      _runs.erase(found);
    }
    EolasResult result;
    result.runId = run.id;
    result.status = status;
    result.error = error;
    if (run.done)
    {
      run.done(result);
    }
    if (_onFinished)
    {
      _onFinished(result);
    }
  }
}

// ── Receiving ───────────────────────────────────────────────────────────────

void EolasWorkflow::handleMessage(char *textStart, size_t length)
{
  const char *end = textStart + length;
  const char *blobStart = end;
  const char *blobEnd = end;
  if (!findString(textStart, end, "payload_b64", blobStart, blobEnd) && !findString(textStart, end, "file_data", blobStart, blobEnd))
  {
    blobStart = blobEnd = end;
  }
  auto document = std::make_shared<JsonDocument>(&bigAllocator());
  SkippingReader reader{textStart, end, blobStart < blobEnd ? blobStart : nullptr, blobEnd};
  const DeserializationError problem = deserializeJson(*document, reader, DeserializationOption::NestingLimit(30));
  if (problem == DeserializationError::NoMemory)
  {
    document.reset();
    handleTruncated(textStart, length, length);
    return;
  }
  if (problem)
  {
    return;
  }
  uint8_t *blob = reinterpret_cast<uint8_t *>(const_cast<char *>(blobStart));
  const size_t blobSize = blobStart < blobEnd ? eolas_sdk::base64DecodeInPlace(const_cast<char *>(blobStart), blobEnd - blobStart) : 0;

  const JsonObjectConst message = document->as<JsonObjectConst>();
  const char *type = text(message["type"]);
  if (_onEvent)
  {
    _onEvent(message);
  }

  if (strcmp(type, "connected") == 0)
  {
    EolasInfo info;
    info.workflowId = message["workflow_id"] | 0;
    info.title = text(message["workflow_title"]);
    info.message = document;
    {
      Lock lock(_mutex);
      _info = info;
      _error = "";
      _ready = true;
    }
    _state = EolasState::Connected;
    _retryDelayMs = 1000;
    _clockFixed = false;
    if (_onConnected)
    {
      _onConnected(info);
    }
    return;
  }
  if (strcmp(type, "run_started") == 0)
  {
    const int runId = message["run_id"] | 0;
    {
      Lock lock(_mutex);
      auto pending = std::find_if(_runs.begin(), _runs.end(), [](const Run &r) { return r.id == 0; });
      if (pending == _runs.end())
      {
        _runs.emplace_back(); // answered after the timeout, or sent with send()
        pending = _runs.end() - 1;
      }
      pending->id = runId;
    }
    if (_onRunStarted)
    {
      _onRunStarted(runId);
    }
    return;
  }
  if (strcmp(type, "error") == 0)
  {
    const String error = text(message["message"], "Workflow error");
    ResultCallback done;
    bool startFailed = false;
    if (message["run_id"].isNull())
    {
      Lock lock(_mutex);
      auto pending = std::find_if(_runs.begin(), _runs.end(), [](const Run &r) { return r.id == 0; });
      if (pending != _runs.end())
      {
        startFailed = true;
        done = std::move(pending->done);
        _runs.erase(pending);
      }
    }
    setError(error);
    if (startFailed)
    {
      EolasResult result;
      result.status = "failed";
      result.error = error;
      if (done)
      {
        done(result);
      }
      if (_onFinished)
      {
        _onFinished(result);
      }
    }
    return;
  }

  const int runId = message["run_id"] | 0;
  // Sub-workflows report under runs of their own; only this workflow's runs count.
  const int workflowId = message["workflow_id"] | _info.workflowId;
  if (runId <= 0 || workflowId != _info.workflowId || !tracks(runId))
  {
    return;
  }
  handleRun(runId, type, message, document, blob, blobSize);
}

// A message that doesn't fit in memory. Most can be skipped (the server sends recordings and
// files back a second time), but the end of a run must never be missed.
void EolasWorkflow::handleTruncated(const char *textStart, size_t length, size_t fullSize)
{
  // What follows the cut can't be told apart from a step's output: only the beginning counts.
  const char *end = textStart + (fullSize > length ? std::min(length, static_cast<size_t>(eolas_sdk::WebSocket::kEdge)) : length);
  const char *start;
  const char *stop;
  if (!findString(textStart, end, "event", start, stop))
  {
    return;
  }
  const String event = slice(start, stop);
  const char *id = findValue(textStart, end, "run_id");
  const int runId = id ? atoi(id) : 0;
  const char *idWorkflow = findValue(textStart, end, "workflow_id");
  if (!runId || (idWorkflow && atoi(idWorkflow) != _info.workflowId) || !tracks(runId))
  {
    return;
  }
  const String size = String(static_cast<unsigned int>(fullSize / 1024)) + " KB";
  if (event == "workflow_completed" || event == "workflow_cancelled")
  {
    EolasResult result;
    result.truncated = true;
    result.status = event == "workflow_cancelled" ? "cancelled" : "completed";
    if (event == "workflow_completed" && findString(textStart, end, "status", start, stop))
    {
      result.status = slice(start, stop);
    }
    if (_realtime._active && _realtime._runId == runId)
    {
      _realtime.finish("ended");
    }
    finishRun(runId, result);
  }
  else if (event == "node_file_preview")
  {
    setError("A file was skipped: " + size + " is more than this board can receive");
  }
}

void EolasWorkflow::setStep(int runId, const char *status, JsonObjectConst message)
{
  EolasStep step;
  step.runId = runId;
  step.key = text(message["node_key"]);
  step.type = text(message["node_type"]);
  step.status = status;
  step.output = toText(message["output_preview"]);
  step.error = text(message["error"]);
  {
    Lock lock(_mutex);
    auto run = std::find_if(_runs.begin(), _runs.end(), [runId](const Run &r) { return r.id == runId; });
    if (run != _runs.end())
    {
      auto known = std::find_if(run->steps.begin(), run->steps.end(), [&](const Step &s) { return s.key == step.key; });
      if (known == run->steps.end())
      {
        run->steps.push_back(Step{step.key, false, String()});
        known = run->steps.end() - 1;
      }
      known->completed = step.status == "completed";
      known->preview = step.output;
      if (step.status == "failed")
      {
        run->error = step.error;
      }
    }
  }
  if (_onStep)
  {
    _onStep(step);
  }
}

void EolasWorkflow::handleRun(int runId, const char *type, JsonObjectConst message, const std::shared_ptr<JsonDocument> &document,
                              const uint8_t *blob, size_t blobSize)
{
  const String nodeKey = text(message["node_key"]);
  const char *nodeType = text(message["node_type"]);
  const bool audio = strcmp(text(message["stream"]), "audio") == 0;

  if (_realtime._active && _realtime._runId == runId && _realtime._nodeKey == nodeKey &&
      ((startsWith(type, "node_realtime") && strcmp(type, "node_realtime_speech") != 0) || strcmp(type, "node_transcript") == 0 ||
       strcmp(type, "realtime_ready") == 0 || (strcmp(type, "node_data") == 0 && strcmp(nodeType, "realtime_speech") == 0)))
  {
    _realtime.handle(type, message, blob, blobSize);
  }
  else if (strcmp(type, "node_started") == 0)
  {
    setStep(runId, "running", message);
  }
  else if (strcmp(type, "node_completed") == 0)
  {
    setStep(runId, "completed", message);
  }
  else if (strcmp(type, "node_failed") == 0)
  {
    setStep(runId, "failed", message);
  }
  else if (strcmp(type, "node_skipped") == 0)
  {
    setStep(runId, "skipped", message);
  }
  else if (strcmp(type, "node_paused") == 0)
  {
    setStep(runId, "paused", message);
    if (_onInput)
    {
      EolasInput input;
      input.runId = runId;
      input.nodeKey = nodeKey;
      input.type = text(message["pause_type"], *nodeType ? nodeType : "human");
      input.question = text(message["message"]);
      input.message = document;
      _onInput(input);
    }
  }
  else if (strcmp(type, "node_text_chunk") == 0)
  {
    if (_onText)
    {
      _onText(runId, nodeKey, text(message["delta"]));
    }
  }
  else if (strcmp(type, "node_stt") == 0)
  {
    if (_onListen)
    {
      EolasListen listen;
      listen.runId = runId;
      listen.nodeKey = nodeKey;
      listen.autoRecord = message["auto_record"] | true;
      _onListen(listen);
    }
  }
  else if (strcmp(type, "stt_result") == 0)
  {
    if (_onListenResult)
    {
      _onListenResult(runId, nodeKey, text(message["text"]));
    }
  }
  else if (strcmp(type, "node_tts") == 0)
  {
    if (_onTts)
    {
      EolasTts tts;
      tts.runId = runId;
      tts.nodeKey = nodeKey;
      tts.text = text(message["text"]);
      tts.autoPlay = message["auto_play"] | true;
      tts.requireConfirmation = message["require_confirmation"] | false;
      _onTts(tts);
    }
  }
  else if (audio && strcmp(nodeType, "tts") == 0) // "node_event", or "node_data" on older servers
  {
    deliverAudio(text(message["audio_format"]), blob, blobSize, sampleRateOf(message, 22050), _onTtsAudio);
  }
  else if (strcmp(type, "node_file_preview") == 0)
  {
    if (_onFile)
    {
      EolasFile file;
      file.runId = runId;
      file.nodeKey = nodeKey;
      file.name = text(message["filename"]);
      file.mimeType = text(message["mime_type"]);
      file.data = blob;
      file.size = blobSize;
      _onFile(file);
    }
  }
  else if (strcmp(type, "node_realtime_speech") == 0)
  {
    _realtime.finish("ended");
    _realtime.open(runId, nodeKey, message["config"]);
    if (_onRealtime)
    {
      _onRealtime(_realtime);
    }
  }
  else if (strcmp(type, "workflow_completed") == 0 || strcmp(type, "workflow_cancelled") == 0)
  {
    if (_realtime._active && _realtime._runId == runId)
    {
      _realtime.finish("ended");
    }
    EolasResult result;
    result.status = strcmp(type, "workflow_cancelled") == 0 ? "cancelled" : text(message["status"], "completed");
    result.error = text(message["error"]);
    result.message = document;
    finishRun(runId, result);
  }
}

// ── Sending ─────────────────────────────────────────────────────────────────

bool EolasWorkflow::sendText(const String &json)
{
  return sendParts({Part{json}});
}

bool EolasWorkflow::sendParts(const std::vector<Part> &parts)
{
  size_t length = 0;
  for (const Part &part : parts)
  {
    length += part.text.length() + eolas_sdk::base64Length(part.size + part.size2);
  }
  if (!_ready || length > kMaxOutgoing)
  {
    return false;
  }
  Lock lock(_mutex);
  if (!_ready || !_socket || !_socket->begin(false, length))
  {
    return false;
  }
  for (const Part &part : parts)
  {
    if (!_socket->write(reinterpret_cast<const uint8_t *>(part.text.c_str()), part.text.length()) ||
        !_socket->writeBase64(part.data, part.size) || !_socket->writeBase64(part.data2, part.size2) || !_socket->endBase64())
    {
      return false; // poll() notices the lost connection
    }
  }
  return _socket->end();
}

bool EolasWorkflow::sendAudioFrame(const String &head, const std::vector<uint8_t> &audio)
{
  if (!_binaryAudio)
  {
    Part start(head + ",\"audio_b64\":\"");
    start.data = audio.data();
    start.size = audio.size();
    return sendParts({start, Part{"\"}"}});
  }
  Lock lock(_mutex);
  return _ready && _socket && _socket->begin(true, audio.size()) && _socket->write(audio.data(), audio.size()) && _socket->end();
}

bool EolasWorkflow::send(const JsonDocument &message)
{
  String json;
  serializeJson(message, json);
  return sendText(json);
}

bool EolasWorkflow::answer(const EolasInput &input, const JsonDocument &fields)
{
  String json;
  serializeJson(fields, json);
  return sendText(messageHead("resume", input.runId, input.nodeKey) + ",\"input_data\":" + json + "}");
}

bool EolasWorkflow::answer(const EolasInput &input, const String &text)
{
  return sendText(messageHead("resume", input.runId, input.nodeKey) + ",\"input_data\":{\"input\":" + eolas_sdk::jsonQuote(text) + "}}");
}

bool EolasWorkflow::answerFile(const EolasInput &input, const uint8_t *data, size_t size, const String &name)
{
  EolasUpload file{name, data, size};
  if (file.name.length() == 0)
  {
    file.name = text(input.requiredFiles()[0]);
  }
  if (file.name.length() == 0)
  {
    file.name = "file.bin";
  }
  return answerFiles(input, &file, 1);
}

bool EolasWorkflow::answerFiles(const EolasInput &input, const EolasUpload *files, size_t count)
{
  std::vector<Part> parts;
  String before = messageHead("resume", input.runId, input.nodeKey) + ",\"input_data\":{\"files\":[";
  for (size_t i = 0; i < count; ++i)
  {
    Part part{before + "{\"name\":" + eolas_sdk::jsonQuote(files[i].name) + ",\"data\":\""};
    part.data = files[i].data;
    part.size = files[i].size;
    parts.push_back(part);
    before = i + 1 < count ? "\"}," : "\"}";
  }
  parts.push_back(Part{before + "]}}"});
  return sendParts(parts);
}

bool EolasWorkflow::answerAudio(const EolasListen &listen, const int16_t *samples, size_t count, uint32_t sampleRate)
{
  uint8_t header[44];
  const uint32_t bytes = count * 2;
  auto put = [&header](size_t at, uint32_t value, int size)
  {
    for (int i = 0; i < size; ++i)
    {
      header[at + i] = static_cast<uint8_t>(value >> (8 * i));
    }
  };
  memcpy(header, "RIFF", 4);
  put(4, 36 + bytes, 4);
  memcpy(header + 8, "WAVEfmt ", 8);
  put(16, 16, 4);
  put(20, 1, 2); // PCM
  put(22, 1, 2); // mono
  put(24, sampleRate, 4);
  put(28, sampleRate * 2, 4);
  put(32, 2, 2);
  put(34, 16, 2);
  memcpy(header + 36, "data", 4);
  put(40, bytes, 4);
  Part part{messageHead("stt_audio", listen.runId, listen.nodeKey) + ",\"mime_type\":\"audio/wav\",\"audio_b64\":\""};
  part.data = header;
  part.size = sizeof(header);
  part.data2 = reinterpret_cast<const uint8_t *>(samples);
  part.size2 = bytes;
  return sendParts({part, Part{"\"}"}});
}

bool EolasWorkflow::answerAudioFile(const EolasListen &listen, const uint8_t *data, size_t size, const char *mimeType)
{
  Part part{messageHead("stt_audio", listen.runId, listen.nodeKey) + ",\"mime_type\":" + eolas_sdk::jsonQuote(mimeType) + ",\"audio_b64\":\""};
  part.data = data;
  part.size = size;
  return sendParts({part, Part{"\"}"}});
}

bool EolasWorkflow::confirm(const EolasTts &tts)
{
  return sendText(messageHead("resume", tts.runId, tts.nodeKey) + ",\"input_data\":{\"confirmed\":true}}");
}

// ── Realtime voice ──────────────────────────────────────────────────────────

void EolasRealtime::open(int runId, const String &nodeKey, JsonObjectConst config)
{
  EolasWorkflow::Lock lock(_client._mutex);
  _runId = runId;
  _nodeKey = nodeKey;
  _providerTurns = strcmp(text(config["turn_taking"], "client"), "provider") == 0;
  _speaksFirst = config["speak_first"] | false;
  _textMode = strcmp(text(config["mode"]), "text") == 0;
  _ready = false;
  _compact = false;
  _endReason = "ended";
  _batch.clear();
  _groupSize = 0;
  _active = true;
}

void EolasRealtime::finish(const char *reason)
{
  {
    EolasWorkflow::Lock lock(_client._mutex);
    if (!_active.exchange(false))
    {
      return;
    }
    _ready = false;
    _batch.clear();
    if (_endReason == "ended")
    {
      _endReason = reason;
    }
  }
  if (_onEnd)
  {
    _onEnd(_endReason);
  }
}

String EolasRealtime::head(const char *type) const
{
  return messageHead(type, _runId, _nodeKey);
}

bool EolasRealtime::control(const char *type, const String &extra)
{
  EolasWorkflow::Lock lock(_client._mutex);
  return _active && _client.sendText(head(type) + extra + "}");
}

bool EolasRealtime::start(Format format)
{
  return control("realtime_audio_start", format == Format::Compact ? ",\"audio_format\":\"mulaw16k\"" : "");
}

bool EolasRealtime::sendAudio(const int16_t *samples, size_t count, uint32_t sampleRate)
{
  if (!_ready || (sampleRate != 16000 && sampleRate != 24000))
  {
    return false;
  }
  EolasWorkflow::Lock lock(_client._mutex);
  if (!_ready)
  {
    return false;
  }
  if (_groupRate != sampleRate)
  {
    _groupRate = sampleRate;
    _groupSize = 0;
  }
  auto pcm = [this](int sample)
  {
    _batch.push_back(static_cast<uint8_t>(sample));
    _batch.push_back(static_cast<uint8_t>(sample >> 8));
  };
  const size_t full = _compact ? 1600 : 4800; // 100 ms: few writes, and incoming audio isn't held up
  bool sent = true;
  for (size_t i = 0; i < count; ++i)
  {
    if (_compact && sampleRate == 16000)
    {
      _batch.push_back(eolas_sdk::mulawEncode(samples[i]));
    }
    else if (!_compact && sampleRate == 24000)
    {
      pcm(samples[i]);
    }
    else
    {
      // Resampled in groups, like server/realtime_codec.py: 3 samples to 2, or 2 to 3.
      _group[_groupSize++] = samples[i];
      if (_compact && _groupSize == 3)
      {
        _batch.push_back(eolas_sdk::mulawEncode(_group[0]));
        _batch.push_back(eolas_sdk::mulawEncode(static_cast<int16_t>((_group[1] + _group[2]) >> 1)));
        _groupSize = 0;
      }
      else if (!_compact && _groupSize == 2)
      {
        pcm(_group[0]);
        pcm((_group[0] + 2 * _group[1]) / 3);
        pcm(_group[1]);
        _groupSize = 0;
      }
    }
    if (_batch.size() >= full)
    {
      sent = flushAudio() && sent;
    }
  }
  return sent;
}

bool EolasRealtime::flushAudio()
{
  if (_batch.empty())
  {
    return true;
  }
  const bool sent = _client.sendAudioFrame(head("realtime_audio_chunk"), _batch);
  _batch.clear();
  return sent;
}

bool EolasRealtime::commit()
{
  EolasWorkflow::Lock lock(_client._mutex);
  return _ready && flushAudio() && control("realtime_audio_commit");
}

bool EolasRealtime::clear()
{
  EolasWorkflow::Lock lock(_client._mutex);
  _batch.clear();
  _groupSize = 0;
  return control("realtime_audio_clear");
}

bool EolasRealtime::sendText(const String &text)
{
  return control("realtime_text", ",\"text\":" + eolas_sdk::jsonQuote(text));
}

bool EolasRealtime::interrupt(int playedMs)
{
  return control("realtime_interrupt", playedMs >= 0 ? ",\"played_ms\":" + String(playedMs) : String());
}

bool EolasRealtime::end()
{
  return control("realtime_end");
}

void EolasRealtime::handle(const char *type, JsonObjectConst message, const uint8_t *blob, size_t blobSize)
{
  if (strcmp(type, "node_data") == 0)
  {
    if (strcmp(text(message["stream"]), "audio") == 0)
    {
      deliverAudio(text(message["audio_format"], "pcm16"), blob, blobSize, sampleRateOf(message, 24000), _onAudio);
    }
  }
  else if (strcmp(type, "realtime_ready") == 0)
  {
    {
      EolasWorkflow::Lock lock(_client._mutex);
      _compact = strcmp(text(message["audio_format"]), "mulaw16k") == 0;
      _ready = true;
    }
    if (_onReady)
    {
      _onReady();
    }
  }
  else if (strcmp(type, "node_transcript") == 0)
  {
    if (_onTranscript)
    {
      const JsonObjectConst part = message["payload"];
      EolasTranscript transcript;
      transcript.index = part["index"] | 0;
      transcript.speaker = text(part["speaker"], "assistant");
      transcript.text = text(part["transcript"]);
      transcript.delta = text(part["delta"]);
      _onTranscript(transcript);
    }
  }
  else if (strcmp(type, "node_realtime_input_speech_start") == 0)
  {
    if (_onSpeechStarted)
    {
      _onSpeechStarted();
    }
  }
  else if (strcmp(type, "node_realtime_output_speech_start") == 0)
  {
    if (_onReplyStarted)
    {
      _onReplyStarted();
    }
  }
  else if (strcmp(type, "node_realtime_output_speech_end") == 0)
  {
    if (_onReplyEnded)
    {
      _onReplyEnded(message["interrupted"] | false);
    }
  }
  else if (strcmp(type, "node_realtime_tool") == 0)
  {
    if (_onTool)
    {
      _onTool(text(message["function"]), message["result"]);
    }
  }
  else if (strcmp(type, "node_realtime_timeout") == 0)
  {
    _endReason = "timeout"; // the end itself follows
  }
  else if (strcmp(type, "node_realtime_out_of_credits") == 0)
  {
    _endReason = "no_credits";
  }
  else if (strcmp(type, "node_realtime_session_end") == 0)
  {
    finish("ended");
  }
}

// ── Webhooks ────────────────────────────────────────────────────────────────

EolasWebhookResult EolasWorkflow::triggerWebhook(const String &address, const JsonDocument &inputs, const String &signingSecret,
                                                 const EolasTls &tls)
{
  EolasWebhookResult result;
  const eolas_sdk::Url url = eolas_sdk::parseUrl(address);
  if (!url.valid())
  {
    result.error = url.error;
    return result;
  }
  String body;
  serializeJson(inputs, body);
  if (inputs.isNull())
  {
    body = "{}";
  }
  // Twice at most: a refused signature may only mean that this board's clock is wrong.
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    String headers = "Content-Type: application/json\r\n";
    if (signingSecret.length())
    {
      if (!unixNow())
      {
        // Not from the webhook itself: any request to it starts a run.
        const eolas_sdk::HttpReply time = eolas_sdk::httpRequest(url, tls, "HEAD", "/", String(), String(), kConnectTimeoutMs);
        if (!time.date)
        {
          result.error = time.error.length() ? time.error : String("This board's clock is not set and the server did not send the time");
          return result;
        }
        setClock(time.date);
      }
      headers += "X-Eolas-Signature: " + eolas_sdk::signWebhookBody(signingSecret, body, unixNow()) + "\r\n";
    }
    const eolas_sdk::HttpReply reply = eolas_sdk::httpRequest(url, tls, "POST", url.path + url.query, headers, body, 15000);
    result.httpStatus = reply.status;
    result.error = reply.error;
    JsonDocument answer;
    if (reply.status && !deserializeJson(answer, reply.body))
    {
      result.runId = answer["run_id"] | 0;
      result.error = text(answer["error"]);
    }
    if (reply.status && !result.ok() && result.error.length() == 0)
    {
      result.error = "The server answered HTTP " + String(reply.status);
    }
    const uint32_t now = unixNow();
    const uint32_t drift = now > reply.date ? now - reply.date : reply.date - now;
    if (reply.status != 401 || !signingSecret.length() || !reply.date || drift < 20)
    {
      break;
    }
    setClock(reply.date);
  }
  return result;
}
