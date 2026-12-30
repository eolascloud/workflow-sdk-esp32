// Wakes up every 15 minutes, starts a workflow with a reading, and goes back to deep sleep.
// It uses the workflow's webhook rather than a live connection, so it's awake for a few seconds.
//
// In Eolas Cloud: open the workflow, choose Edit and press Generate Webhook URL. If you turn on signed
// requests (Eolas Cloud format), set SIGNING_SECRET too.

#include <EolasWorkflow.h>
#include <WiFi.h>

const char *WIFI_NAME = "your-wifi";
const char *WIFI_PASSWORD = "your-password";
const char *WEBHOOK_URL = "https://api.eolas.cloud/api/webhook/YOUR_TOKEN";
const char *SIGNING_SECRET = "";

const uint64_t SLEEP_MINUTES = 15;

void setup()
{
  Serial.begin(115200);
  WiFi.begin(WIFI_NAME, WIFI_PASSWORD);
  if (WiFi.waitForConnectResult(20000) == WL_CONNECTED)
  {
    JsonDocument inputs; // {{input.temperature}} and {{input.rssi}} in the workflow
    inputs["temperature"] = temperatureRead(); // the chip's own sensor: replace it with yours
    inputs["rssi"] = WiFi.RSSI();

    const EolasWebhookResult result = EolasWorkflow::triggerWebhook(WEBHOOK_URL, inputs, SIGNING_SECRET);
    if (result.ok())
    {
      Serial.printf("Run %d started\n", result.runId);
    }
    else
    {
      Serial.printf("Not started (%d): %s\n", result.httpStatus, result.error.c_str());
    }
  }
  esp_deep_sleep(SLEEP_MINUTES * 60 * 1000000ULL);
}

void loop() {}
