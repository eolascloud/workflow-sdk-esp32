// A voice assistant: hold BOOT to talk, release it to hear the answer.
// The workflow needs a Realtime Speech step.
//
// Parts: an ESP32 or ESP32-S3, an INMP441 microphone (L/R to GND) and a MAX98357A amplifier, both I2S.
// The pins below are for the ESP32: choose others on an ESP32-S3.

#include <EolasWorkflow.h>
#include <WiFi.h>
#include <freertos/stream_buffer.h>

#include "Sound.h"

const char *WIFI_NAME = "your-wifi";
const char *WIFI_PASSWORD = "your-password";
const char *WORKFLOW_URL = "wss://api.eolas.cloud/api/wf-external/YOUR_KEY";
const char *WORKFLOW_SECRET = "YOUR_SECRET";

const int BUTTON = 0;
const SoundPins MICROPHONE = {26, 25, 33}; // SCK, WS, SD
const SoundPins AMPLIFIER = {14, 27, 13};  // BCLK, LRC, DIN
const uint32_t RATE = 16000; // what compact realtime audio uses both ways

EolasWorkflow eolas;
StreamBufferHandle_t speaker;       // audio waiting to be played
volatile bool dropSpeaker = false;  // the user talked over the reply

void playTask(void *)
{
  static int16_t samples[256];
  for (;;)
  {
    const size_t bytes = xStreamBufferReceive(speaker, samples, sizeof(samples), pdMS_TO_TICKS(20));
    if (bytes && !dropSpeaker)
    {
      playSamples(samples, bytes / sizeof(samples[0]));
    }
  }
}

void micTask(void *)
{
  static int16_t samples[320]; // 20 ms
  bool talking = false;
  for (;;)
  {
    const size_t count = readMicrophone(samples, 320);
    const bool pressed = digitalRead(BUTTON) == LOW;
    EolasRealtime &session = eolas.realtime();
    if (!session.ready())
    {
      talking = false;
      continue;
    }
    if (session.providerTurns())
    {
      // This model hears by itself when you start and stop: it gets silence while the button is up.
      if (!pressed)
      {
        memset(samples, 0, sizeof(samples));
      }
      session.sendAudio(samples, count, RATE);
      dropSpeaker = pressed;
      continue;
    }
    if (pressed && !talking)
    {
      dropSpeaker = true; // stop the reply that is playing
      session.interrupt();
      session.clear();
      talking = true;
    }
    if (talking)
    {
      session.sendAudio(samples, count, RATE);
    }
    if (!pressed && talking)
    {
      talking = false;
      session.commit(); // your turn is over: the model answers
      dropSpeaker = false;
    }
  }
}

void setup()
{
  Serial.begin(115200);
  pinMode(BUTTON, INPUT_PULLUP);
  startMicrophone(MICROPHONE, RATE);
  startSpeaker(AMPLIFIER, RATE);
  speaker = xStreamBufferCreate(32 * 1024, 1); // 1 s; when full, the network waits for the speaker
  WiFi.begin(WIFI_NAME, WIFI_PASSWORD);

  eolas.onConnected([](const EolasInfo &info) { eolas.run(); });
  eolas.onFinished([](const EolasResult &result)
                   { Serial.printf("Run %s %s\n", result.status.c_str(), result.error.c_str()); });
  eolas.onError([](const String &message) { Serial.println("Eolas Cloud: " + message); });

  eolas.onRealtime([](EolasRealtime &session) { session.start(); });
  eolas.realtime().onReady([]() { Serial.println("Hold the button and talk"); });
  eolas.realtime().onAudio([](const int16_t *samples, size_t count, uint32_t rate)
                           {
                             if (!dropSpeaker)
                             {
                               xStreamBufferSend(speaker, samples, count * sizeof(int16_t), portMAX_DELAY);
                             }
                           });
  eolas.realtime().onTranscript([](const EolasTranscript &turn)
                                {
                                  if (turn.speaker == "assistant")
                                  {
                                    Serial.print(turn.delta);
                                  }
                                });
  eolas.realtime().onReplyEnded([](bool interrupted) { Serial.println(); });
  eolas.realtime().onEnd([](const String &reason) { Serial.println("Conversation over: " + reason); });

  eolas.begin(WORKFLOW_URL, WORKFLOW_SECRET);
  eolas.startTask(); // the network gets a task of its own, so audio never waits for loop()
  xTaskCreate(playTask, "play", 3072, nullptr, 5, nullptr);
  xTaskCreate(micTask, "mic", 6144, nullptr, 4, nullptr);
}

void loop()
{
  delay(1000);
}
