#pragma once

// Eolas Cloud workflow SDK for the ESP32 (Arduino framework).
//
// Connects a board to the "Workflow SDK" node of an Eolas Cloud workflow: start runs, follow them live,
// answer questions, send photos and recordings, and hold realtime voice conversations.
//
//   EolasWorkflow eolas;
//   void setup() { WiFi.begin(...); eolas.begin(URL, SECRET); }
//   void loop()  { eolas.loop(); }
//
// Guide: README.md. The other SDKs: https://github.com/eolascloud

#include <Arduino.h>
#include <ArduinoJson.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "eolas/WebSocket.h"

#if ARDUINOJSON_VERSION_MAJOR < 7
#error "EolasWorkflow needs ArduinoJson 7: install it with the Library Manager, or add bblanchon/ArduinoJson@^7 to lib_deps"
#endif

// How TLS servers are checked: {caCert, insecure}. Default: the certificates built into the core.
using EolasTls = eolas_sdk::Tls;

enum class EolasState : uint8_t
{
  Stopped,           // begin() not called, or its URL is not valid (see lastError())
  WaitingForNetwork, // no Wi-Fi or Ethernet address yet
  Connecting,
  Connected,
  Retrying, // see lastError(); tries again by itself
};

// The structs below own their data: copy them and use them after the callback, e.g. to answer a
// question when a button is pressed. (EolasFile::data and audio samples are the exceptions.)

struct EolasInfo
{
  int workflowId = 0;
  String title;
  JsonArrayConst inputSchema() const;

  std::shared_ptr<JsonDocument> message;
};

struct EolasResult
{
  int runId = 0;
  // "completed", "failed", "cancelled", "disconnected" (the connection was lost: the run goes on in
  // Eolas Cloud, but its result can't reach this board) or "timeout" (runAndWait() gave up waiting).
  String status;
  String finalOutput; // the output of the last step that produced one
  String error;
  bool truncated = false; // too large for this board (or a step's output is over 64 KB): finalOutput
                          // has the first 300 characters, outputs() is empty

  bool ok() const { return status == "completed"; }
  String output(const char *stepKey) const; // the output of one step
  JsonObjectConst outputs() const;          // all of them, by step key

  std::shared_ptr<JsonDocument> message;
};

struct EolasStep
{
  int runId = 0;
  String key;
  String type;   // "agent", "human", "tts"... only with status "running"
  String status; // "running", "completed", "failed", "skipped" or "paused"
  String output; // the first 300 characters, with status "completed"
  String error;
};

// A Human Input step ("human") or a Files step that asks for files ("files_upload").
struct EolasInput
{
  int runId = 0;
  String nodeKey;
  String type;
  String question;

  bool wantsFiles() const { return type == "files_upload"; }
  JsonArrayConst fields() const;        // [{key, label, type, options, required}], may be empty
  JsonArrayConst requiredFiles() const; // file names, "" when any name will do

  std::shared_ptr<JsonDocument> message;
};

// A Speech to Text step that waits for a recording.
struct EolasListen
{
  int runId = 0;
  String nodeKey;
  bool autoRecord = true; // false: wait for the user to start the recording
};

// A Text to Speech step. Its audio follows through onTtsAudio().
struct EolasTts
{
  int runId = 0;
  String nodeKey;
  String text;
  bool autoPlay = true;
  bool requireConfirmation = false; // the run waits for confirm() (at most 2 minutes)
};

// A file from a File Preview step. `data` is only valid during the callback.
struct EolasFile
{
  int runId = 0;
  String nodeKey;
  String name; // chosen by the workflow: don't use it as a path on your SD card
  String mimeType;
  const uint8_t *data = nullptr;
  size_t size = 0;
};

struct EolasUpload
{
  String name;
  const uint8_t *data;
  size_t size;
};

struct EolasTranscript
{
  int index = 0;  // the turn: a later transcript with the same index replaces this one
  String speaker; // "user" or "assistant"
  String text;    // the whole turn so far
  String delta;   // what is new
};

struct EolasWebhookResult
{
  int httpStatus = 0; // 202: accepted. 0: no answer
  int runId = 0;
  String error;
  bool ok() const { return httpStatus == 202; }
};

class EolasWorkflow;

// The voice conversation of a Realtime Speech step. One at a time; reach it with eolas.realtime().
// Audio is mono 16-bit PCM both ways.
class EolasRealtime
{
public:
  enum class Format : uint8_t
  {
    Compact, // 16 kHz mu-law on the wire: a third of the data, right for most boards
    Full,    // 24 kHz PCM16 on the wire
  };

  // Joins the conversation. Call it when onRealtime() fires; audio flows after onReady().
  bool start(Format format = Format::Compact);

  // Microphone audio, 16000 or 24000 Hz. False until the session is ready.
  bool sendAudio(const int16_t *samples, size_t count, uint32_t sampleRate = 16000);
  bool commit(); // the user finished speaking: the model answers
  bool clear();  // forget the audio sent since the last commit()
  bool sendText(const String &text);
  bool interrupt(int playedMs = -1); // stop the reply; playedMs: how much of it was heard
  bool end();                        // hang up; the workflow continues with the transcript

  bool active() const { return _active; }
  bool ready() const { return _ready; }
  int runId() const { return _runId; }
  // True: the model notices by itself when the user starts and stops talking. Stream the microphone
  // all the time and never call commit(), clear() or interrupt().
  // False: call commit() after each turn (push to talk).
  bool providerTurns() const { return _providerTurns; }
  // The step is set to speak first: a greeting is on its way, so say "one moment" until onAudio()
  // brings it. Servers from before December 2026 don't tell: false.
  bool speaksFirst() const { return _speaksFirst; }
  // The conversation is typed (run input conversation_mode = "text"): sendText() and transcripts only.
  bool textMode() const { return _textMode; }

  void onReady(std::function<void()> callback) { _onReady = std::move(callback); }
  // The model's voice, in pieces of up to 512 samples. It arrives faster than it plays: queue it.
  void onAudio(std::function<void(const int16_t *samples, size_t count, uint32_t sampleRate)> callback) { _onAudio = std::move(callback); }
  void onTranscript(std::function<void(const EolasTranscript &)> callback) { _onTranscript = std::move(callback); }
  // The user started talking over the reply (providerTurns() only): drop the audio you queued.
  void onSpeechStarted(std::function<void()> callback) { _onSpeechStarted = std::move(callback); }
  void onReplyStarted(std::function<void()> callback) { _onReplyStarted = std::move(callback); }
  void onReplyEnded(std::function<void(bool interrupted)> callback) { _onReplyEnded = std::move(callback); }
  void onTool(std::function<void(const String &name, JsonVariantConst result)> callback) { _onTool = std::move(callback); }
  // reason: "ended", "timeout", "no_credits" or "disconnected".
  void onEnd(std::function<void(const String &reason)> callback) { _onEnd = std::move(callback); }

private:
  friend class EolasWorkflow;
  explicit EolasRealtime(EolasWorkflow &client) : _client(client) {}

  void open(int runId, const String &nodeKey, JsonObjectConst config);
  void handle(const char *type, JsonObjectConst message, const uint8_t *blob, size_t blobSize);
  void finish(const char *reason);
  String head(const char *type) const;
  bool control(const char *type, const String &extra = String());
  bool flushAudio();

  EolasWorkflow &_client;
  std::atomic<bool> _active{false};
  std::atomic<bool> _ready{false};
  std::atomic<int> _runId{0};
  bool _providerTurns = false;
  bool _speaksFirst = false;
  bool _textMode = false;
  bool _compact = false; // the format in effect, from realtime_ready
  String _nodeKey;
  String _endReason;

  std::vector<uint8_t> _batch; // encoded audio, sent about every 100 ms
  int16_t _group[3];           // samples waiting for the resampler
  uint8_t _groupSize = 0;
  uint32_t _groupRate = 0;

  std::function<void()> _onReady;
  std::function<void(const int16_t *, size_t, uint32_t)> _onAudio;
  std::function<void(const EolasTranscript &)> _onTranscript;
  std::function<void()> _onSpeechStarted;
  std::function<void()> _onReplyStarted;
  std::function<void(bool)> _onReplyEnded;
  std::function<void(const String &, JsonVariantConst)> _onTool;
  std::function<void(const String &)> _onEnd;
};

// Callbacks run in the task that calls loop() (or the SDK's own task after startTask()). Everything
// else may be called from any task, and from callbacks, except runAndWait().
class EolasWorkflow
{
public:
  using ResultCallback = std::function<void(const EolasResult &)>;

  EolasWorkflow();
  ~EolasWorkflow();
  EolasWorkflow(const EolasWorkflow &) = delete;
  EolasWorkflow &operator=(const EolasWorkflow &) = delete;

  // ── Connection ────────────────────────────────────────────────────────────

  // The URL and secret of the workflow's Workflow SDK node. Connects in loop(), once there is a
  // network, and reconnects by itself. False when the URL is not valid. Call it again to change them.
  bool begin(const String &url, const String &secret = String());
  // Instead of a secret: called for every connection, returns a one-time access token signed by
  // your own server. Set it before begin().
  void setTokenProvider(std::function<String()> provider) { _tokenProvider = std::move(provider); }
  // Also receive runs started elsewhere (the app, a schedule, other boards). By default the
  // board only sees and controls the runs it starts. Set it before begin().
  void watchAllRuns(bool enabled = true) { _watchAll = enabled; }

  // TLS servers are checked against the certificates built into the Arduino core. Before begin():
  void setCACert(const char *pem) { _tls.caCert = pem; } // trust this one instead (must stay valid)
  void setInsecure() { _tls.insecure = true; }           // trust anyone: for tests only
  // Sent as the Origin header, for the node's allowed origins.
  void setOrigin(const String &origin) { _origin = origin; }
  // Larger messages are skipped. Default: 2 MB with PSRAM, 48 KB without.
  void setMaxMessageSize(size_t bytes) { _maxMessage = bytes; }

  // Call it often. Connecting takes 1-3 s; if that is too long for your sketch, use startTask().
  void loop();
  // Runs loop() in a task of its own, so the sketch doesn't need to. core -1: either.
  bool startTask(uint32_t stackSize = 12288, uint32_t priority = 2, int core = -1);
  void end(); // disconnects, until the next begin()

  EolasState state() const { return _state; }
  bool connected() const { return _ready; }
  String lastError() const;
  EolasInfo info() const;

  // ── Runs ──────────────────────────────────────────────────────────────────

  // Starts a run. Inputs are {{input.<key>}} in the workflow. False when not connected; otherwise
  // `done` is called once, however the run ends.
  bool run(ResultCallback done = nullptr) { return run(JsonDocument(), std::move(done)); }
  bool run(const JsonDocument &inputs, ResultCallback done = nullptr);
  // Starts a run and waits for its result, connecting first if needed. Not from a callback.
  EolasResult runAndWait(const JsonDocument &inputs = JsonDocument(), uint32_t timeoutMs = 120000);
  bool cancel(int runId);

  // ── Answers ───────────────────────────────────────────────────────────────

  bool answer(const EolasInput &input, const JsonDocument &fields); // {"decision": "yes"}
  bool answer(const EolasInput &input, const String &text);         // for a question without fields
  // `name` empty: the first name the step asked for.
  bool answerFile(const EolasInput &input, const uint8_t *data, size_t size, const String &name = String());
  // `count` 0: declines, the run continues without files.
  bool answerFiles(const EolasInput &input, const EolasUpload *files, size_t count);
  // A recording: 16-bit mono PCM (sent as WAV), or a file in WAV, MP3, OGG, FLAC, MP4 or WebM.
  bool answerAudio(const EolasListen &listen, const int16_t *samples, size_t count, uint32_t sampleRate);
  bool answerAudioFile(const EolasListen &listen, const uint8_t *data, size_t size, const char *mimeType);
  bool confirm(const EolasTts &tts); // playback finished, continue the run
  // Any protocol message.
  bool send(const JsonDocument &message);

  EolasRealtime &realtime() { return _realtime; }

  // ── Events. Set them before begin(). ──────────────────────────────────────

  void onConnected(std::function<void(const EolasInfo &)> callback) { _onConnected = std::move(callback); }
  void onDisconnected(std::function<void(const String &reason)> callback) { _onDisconnected = std::move(callback); }
  void onError(std::function<void(const String &message)> callback) { _onError = std::move(callback); }
  void onRunStarted(std::function<void(int runId)> callback) { _onRunStarted = std::move(callback); }
  void onFinished(ResultCallback callback) { _onFinished = std::move(callback); }
  void onStep(std::function<void(const EolasStep &)> callback) { _onStep = std::move(callback); }
  // An agent's answer as it is written.
  void onText(std::function<void(int runId, const String &nodeKey, const String &delta)> callback) { _onText = std::move(callback); }
  void onInput(std::function<void(const EolasInput &)> callback) { _onInput = std::move(callback); }
  void onListen(std::function<void(const EolasListen &)> callback) { _onListen = std::move(callback); }
  void onListenResult(std::function<void(int runId, const String &nodeKey, const String &text)> callback) { _onListenResult = std::move(callback); }
  void onTts(std::function<void(const EolasTts &)> callback) { _onTts = std::move(callback); }
  // Mono 16-bit PCM, in pieces of up to 512 samples. It arrives faster than it plays: queue it.
  void onTtsAudio(std::function<void(const int16_t *samples, size_t count, uint32_t sampleRate)> callback) { _onTtsAudio = std::move(callback); }
  void onFile(std::function<void(const EolasFile &)> callback) { _onFile = std::move(callback); }
  void onRealtime(std::function<void(EolasRealtime &)> callback) { _onRealtime = std::move(callback); }
  // Every message as received; base64 audio and files are left out of it.
  void onEvent(std::function<void(JsonObjectConst message)> callback) { _onEvent = std::move(callback); }

  // ── Webhooks ──────────────────────────────────────────────────────────────

  // Starts a run with one HTTPS request and doesn't wait for it: right for a sensor that sleeps
  // between readings. `signingSecret`: when the webhook requires signed requests (Eolas Cloud format).
  static EolasWebhookResult triggerWebhook(const String &url, const JsonDocument &inputs, const String &signingSecret = String(),
                                           const EolasTls &tls = EolasTls());

private:
  friend class EolasRealtime;
  using Lock = std::lock_guard<std::recursive_mutex>;

  struct Step
  {
    String key;
    bool completed;
    String preview;
  };
  struct Run
  {
    int id = 0; // 0: sent, run_started not received yet
    uint64_t sentMs = 0;
    ResultCallback done;
    String error; // of the last step that failed
    std::vector<Step> steps;
  };
  // A message is JSON text with base64 data in between: text, data, text, data...
  struct Part
  {
    explicit Part(const String &json) : text(json) {}

    String text;
    const uint8_t *data = nullptr;
    size_t size = 0;
    const uint8_t *data2 = nullptr; // continues `data`
    size_t size2 = 0;
  };

  void step();
  void connect();
  void refused(const eolas_sdk::HttpReply &reply);
  void retry(const String &error);
  void lost(const String &reason);
  void setError(const String &message);
  String accessToken(String &error);
  bool learnTime(String &error);

  void handleMessage(char *text, size_t length);
  void handleTruncated(const char *text, size_t length, size_t fullSize);
  void handleRun(int runId, const char *type, JsonObjectConst message, const std::shared_ptr<JsonDocument> &document,
                 const uint8_t *blob, size_t blobSize);
  void setStep(int runId, const char *status, JsonObjectConst message);
  bool tracks(int runId);
  void finishRun(int runId, EolasResult result);
  void failRuns(bool onlyExpired, const char *status, const String &error);

  bool sendText(const String &json);
  bool sendParts(const std::vector<Part> &parts);
  bool sendAudioFrame(const String &head, const std::vector<uint8_t> &audio);

  struct Target
  {
    eolas_sdk::Url url;
    String publicToken;
    String secret;
  };

  mutable std::recursive_mutex _mutex; // the socket, the runs and what other tasks set; never held in callbacks
  Target _next;                        // from begin(), taken over by the loop
  Target _target;
  std::function<String()> _tokenProvider;
  EolasTls _tls;
  String _origin = "eolas-esp32";
  size_t _maxMessage = 0;
  bool _watchAll = false;

  std::atomic<EolasState> _state{EolasState::Stopped};
  std::atomic<bool> _ready{false};   // the workflow said hello
  std::atomic<bool> _restart{false}; // begin() or end() was called
  std::atomic<void *> _ownTask{nullptr};
  std::atomic<void *> _loopTask{nullptr}; // the task inside loop()
  std::unique_ptr<eolas_sdk::WebSocket> _socket;
  bool _binaryAudio = false;
  bool _clockFixed = false; // the clock was corrected for this attempt
  uint64_t _connectedMs = 0;
  uint64_t _pingMs = 0;
  uint64_t _retryAtMs = 0;
  uint32_t _retryDelayMs = 1000;
  String _error;
  EolasInfo _info;
  std::vector<Run> _runs;
  int _finished[8] = {}; // the last runs that ended: late events must not bring them back
  uint8_t _finishedAt = 0;
  EolasRealtime _realtime;

  std::function<void(const EolasInfo &)> _onConnected;
  std::function<void(const String &)> _onDisconnected;
  std::function<void(const String &)> _onError;
  std::function<void(int)> _onRunStarted;
  ResultCallback _onFinished;
  std::function<void(const EolasStep &)> _onStep;
  std::function<void(int, const String &, const String &)> _onText;
  std::function<void(const EolasInput &)> _onInput;
  std::function<void(const EolasListen &)> _onListen;
  std::function<void(int, const String &, const String &)> _onListenResult;
  std::function<void(const EolasTts &)> _onTts;
  std::function<void(const int16_t *, size_t, uint32_t)> _onTtsAudio;
  std::function<void(const EolasFile &)> _onFile;
  std::function<void(EolasRealtime &)> _onRealtime;
  std::function<void(JsonObjectConst)> _onEvent;
};
