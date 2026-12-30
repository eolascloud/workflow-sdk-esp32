# Eolas Cloud Workflow SDK for the ESP32

Run [Eolas Cloud](https://eolas.cloud) workflows from an ESP32: a sensor, an approval button, a camera or a voice assistant. For the Arduino IDE and PlatformIO.

- Start runs and get their results
- Follow each step, and stream an agent's text as it's written
- Answer questions with a button, and send photos and recordings
- Hold live voice conversations
- Trigger webhooks from a board that sleeps

**Contents:** [Install](#install) · [Quick start](#quick-start) · [Examples](#examples) · [Runs](#runs) · [Events](#events) · [Realtime voice](#realtime-voice) · [Tasks](#tasks) · [Webhooks](#webhooks) · [Security](#security) · [Problems](#problems) · [Limits](#limits)

## Install

You need a board with an ESP32, S2, S3 or C3. The C5 and C6 work too, with version 3 or newer of the esp32 core and the **Huge APP** partition scheme. The only dependency is ArduinoJson 7.

### Arduino IDE

1. **Boards Manager:** install **esp32** by Espressif Systems, 2.0.17 or newer.
2. **Library Manager:** install **ArduinoJson** by Benoit Blanchon.
3. [Download this library](https://github.com/eolascloud/workflow-sdk-esp32/archive/refs/heads/main.zip), then choose **Sketch → Include Library → Add .ZIP Library**.

The examples are in **File → Examples → EolasWorkflow**.

### PlatformIO

`platformio.ini`:

```ini
[env:esp32dev]
platform = espressif32@6.9.0
board = esp32dev
framework = arduino
monitor_speed = 115200
lib_deps = https://github.com/eolascloud/workflow-sdk-esp32.git
```

ArduinoJson comes with it.

### Boards with PSRAM

Turn it on, and the SDK receives messages of up to 2 MB instead of 48 KB. In the Arduino IDE that is **Tools → PSRAM**. In PlatformIO, add `build_flags = -DBOARD_HAS_PSRAM`.

## Quick start

**1. Turn on the connection.** In the Eolas Cloud app, add a **Workflow SDK** node to your workflow. It needs no edges. Open it and press **Generate Keys**. You get:

- a **URL**: `wss://api.eolas.cloud/api/wf-external/<public token>`
- a **secret**, shown once. It can start runs on your account: see [Security](#security) before you give a board away

No Eolas Cloud account yet? [Create your first workflow](https://eolas.cloud/docs/getting-started).

**2. Run it:**

```cpp
#include <EolasWorkflow.h>
#include <WiFi.h>

EolasWorkflow eolas;

void setup() {
  Serial.begin(115200);
  WiFi.begin("wifi", "password");
  eolas.begin("wss://api.eolas.cloud/api/wf-external/YOUR_KEY", "YOUR_SECRET");

  JsonDocument inputs;
  inputs["city"] = "Dublin";                       // {{input.city}} in the workflow
  EolasResult result = eolas.runAndWait(inputs);   // waits for Wi-Fi and the connection too
  Serial.println(result.ok() ? result.finalOutput : result.error);
}

void loop() { eolas.loop(); }
```

The SDK takes care of the access tokens, TLS, reconnecting, the clock (no NTP setup needed) and messages of any size.

## Examples

| Example | What it shows |
|---|---|
| [RunWorkflow](examples/RunWorkflow/RunWorkflow.ino) | Start a run, print the agent's text as it is written |
| [HumanInput](examples/HumanInput/HumanInput.ino) | An approval button: short press yes, long press no |
| [CameraPhoto](examples/CameraPhoto/CameraPhoto.ino) | Take a photo each time the workflow asks for one |
| [PushToTalk](examples/PushToTalk/PushToTalk.ino) | Voice assistant with an I2S microphone and amplifier (ESP32 or S3) |
| [SensorWebhook](examples/SensorWebhook/SensorWebhook.ino) | Wake up, send a reading, go back to deep sleep |

## Runs

```cpp
eolas.run(inputs, [](const EolasResult &result) {   // returns at once
  result.status;             // "completed", "failed", "cancelled" or "disconnected"
  result.finalOutput;        // the last step's output
  result.output("summary");  // any step's output, by key
});
```

`run()` returns `false` when there is no connection. Otherwise the callback is called once, when the run ends or the connection drops. In the second case the status is `disconnected`: the run goes on in Eolas Cloud, but the board can't get its result any more. `cancel(runId)` stops a run.

By default a board sees and controls **only the runs it starts**. For a dashboard, or a button that approves runs started elsewhere, call `watchAllRuns()` before `begin()`.

## Events

Set callbacks before `begin()`.

| Callback | When |
|---|---|
| `onConnected(info)`, `onDisconnected(reason)` | The connection. It comes back by itself |
| `onError(message)` | Says what is wrong in plain words, e.g. a wrong secret |
| `onRunStarted(runId)`, `onFinished(result)` | Any run |
| `onStep(step)` | A step is `running`, `completed`, `failed`, `skipped` or `paused` |
| `onText(runId, nodeKey, delta)` | An agent's answer as it is written |
| `onInput(input)` | A Human Input or Files step waits for an answer |
| `onListen(listen)`, `onListenResult(...)` | A Speech to Text step waits for a recording; its transcript |
| `onTts(tts)`, `onTtsAudio(samples, count, rate)` | A Text to Speech step, and its audio |
| `onFile(file)` | A File Preview step |
| `onRealtime(session)` | A Realtime Speech step |
| `onEvent(json)` | Every message, for anything not listed here |

### Answering

```cpp
eolas.onInput([](const EolasInput &input) {
  if (input.wantsFiles()) {
    eolas.answerFile(input, photo->buf, photo->len);   // named as the workflow asked
  } else {
    JsonDocument answers;
    answers["decision"] = "yes";                       // keys from input.fields()
    eolas.answer(input, answers);
  }
});

eolas.onListen([](const EolasListen &listen) {
  eolas.answerAudio(listen, samples, count, 16000);    // 16-bit mono PCM; Eolas Cloud transcribes it
});
```

You can keep a copy of `input` and answer later, for example when a button is pressed. When `tts.requireConfirmation` is set, call `eolas.confirm(tts)` once the audio has played.

**Cameras:** the `look` function of the Eolas Cloud workflow is only offered to boards that say they have one. Start the run with `inputs["camera"] = true`.

## Realtime voice

```cpp
eolas.onRealtime([](EolasRealtime &session) { session.start(); });
eolas.realtime().onAudio([](const int16_t *samples, size_t count, uint32_t rate) { /* queue for the speaker */ });

// In your microphone task, 16 or 24 kHz mono:
eolas.realtime().sendAudio(samples, count, 16000);
eolas.realtime().commit();   // the user finished: the model answers
```

- Audio is compact by default (16 kHz mu-law, about 21 KB/s), because an ESP32 often can't keep up with 24 kHz PCM. The SDK converts it. `start(EolasRealtime::Format::Full)` asks for 24 kHz.
- Some models notice by themselves when the user stops talking. When `providerTurns()` is true, stream the microphone all the time and don't call `commit()`, `clear()` or `interrupt()`.
- `speaksFirst()` is true when the step is set to speak first: show that it is getting ready until `onAudio` brings the greeting. Start the run with the input `speak_first` set to `false` when the person is already talking, after a wake word for example: that run has no greeting.
- Also: `sendText()`, `interrupt(playedMs)`, `clear()`, `end()`, `onTranscript`, `onSpeechStarted`, `onReplyStarted`, `onReplyEnded`, `onTool`, `onEnd`.

## Tasks

`loop()` must run often, and connecting blocks it for 1–4 seconds. With a display or audio, give the SDK a task of its own instead:

```cpp
eolas.begin(URL, SECRET);
eolas.startTask();
```

Callbacks then run in that task. Sending is safe from any task. `runAndWait()` works anywhere except inside a callback.

## Webhooks

For a sensor that sleeps between readings, one request is cheaper than a live connection:

```cpp
EolasWebhookResult result = EolasWorkflow::triggerWebhook(WEBHOOK_URL, inputs, SIGNING_SECRET);
```

`SIGNING_SECRET` is only needed when the webhook requires signed requests (Eolas Cloud format).

## Security

- **The secret is in the board's flash**, where someone who has the board can read it. That's fine for boards you keep. For boards you hand out, keep the secret on your server and have it sign tokens: `eolas.setTokenProvider([]() { return fetchTokenFromMyServer(); });` It is called for every connection. [How to sign one](https://eolas.cloud/docs/live-connections#in-the-browser-never-ship-the-secret).
- **TLS certificates are checked** against the ones built into the Arduino core. Use `setCACert()` for a server with its own certificate authority. `setInsecure()` turns the check off: only for tests.
- **Treat outputs as untrusted.** An agent's text can contain whatever somebody asked it to write. Check an output before it switches something on, and don't use the name of a file from `onFile` as a path on your SD card.
- **Allowed origins:** if the node restricts them, add `eolas-esp32`, or set another with `setOrigin()`.

## Problems

`onError` says in plain words what is wrong, and `lastError()` returns the last message. Print them first:

```cpp
eolas.onError([](const String &message) { Serial.println("Eolas Cloud: " + message); });
```

| Problem | Try this |
|---|---|
| Nothing happens | `loop()` must run often: no long `delay()`. Or call `startTask()` |
| "Eolas Cloud refused the secret" | Copy the URL and the secret again, or press **Generate Keys** for new ones |
| "No workflow has this URL" | Copy the whole URL from the Workflow SDK node |
| "Cannot reach …" | Check the Wi-Fi. An ESP32 only uses 2.4 GHz networks |
| "Memory allocation failed" | TLS needs memory: see [Limits](#limits), or use a board with PSRAM |
| "Sketch too big" | Arduino IDE: **Tools → Partition Scheme → Huge APP**. PlatformIO: `board_build.partitions = huge_app.csv` |

Still stuck? [Open an issue](https://github.com/eolascloud/workflow-sdk-esp32/issues) with the board, the version of the esp32 core and the serial output. Leave out your secret.

## Limits

- Without PSRAM, results over 48 KB arrive as `result.truncated`, with the first 300 characters in `finalOutput`. The same happens on any board when one step's output is over 64 KB. `setMaxMessageSize()` changes the 48 KB. Files that don't fit are skipped and reported to `onError`.
- One answer (photo, recording) can be up to about 3 MB.
- TLS needs two blocks of 16 KB of memory. With PSRAM the SDK puts them there; without it, keep that much internal memory free.
- A sketch with TLS takes 1 to 1.3 MB of flash.
- Realtime conversations: one at a time per connection.
- Works with versions 2.0.17, 3 and 4 of the esp32 core. PlatformIO's `espressif32@6.9.0` has 2.0.17.

## License

[MIT](LICENSE)
