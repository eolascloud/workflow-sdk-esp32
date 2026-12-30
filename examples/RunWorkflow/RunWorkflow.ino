// Runs a workflow when the board starts, and again each time you press the BOOT button.
// Prints every step, the agent's text as it is written, and the result.
//
// In Eolas Cloud: add a "Workflow SDK" node to the workflow, open it and press Generate Keys.

#include <EolasWorkflow.h>
#include <WiFi.h>

const char *WIFI_NAME = "your-wifi";
const char *WIFI_PASSWORD = "your-password";
const char *WORKFLOW_URL = "wss://api.eolas.cloud/api/wf-external/YOUR_KEY";
const char *WORKFLOW_SECRET = "YOUR_SECRET";

const int BUTTON = 0;

EolasWorkflow eolas;

void startRun()
{
  JsonDocument inputs; // {{input.city}} in the workflow
  inputs["city"] = "Dublin";

  eolas.run(inputs, [](const EolasResult &result)
            {
              Serial.printf("\nRun %d %s\n", result.runId, result.status.c_str());
              Serial.println(result.ok() ? result.finalOutput : result.error);
            });
}

void setup()
{
  Serial.begin(115200);
  pinMode(BUTTON, INPUT_PULLUP);
  WiFi.begin(WIFI_NAME, WIFI_PASSWORD);

  eolas.onConnected([](const EolasInfo &info)
                    {
                      Serial.printf("Connected to \"%s\"\n", info.title.c_str());
                      startRun();
                    });
  eolas.onError([](const String &message) { Serial.println("Eolas Cloud: " + message); });
  eolas.onStep([](const EolasStep &step) { Serial.printf("[%s] %s\n", step.key.c_str(), step.status.c_str()); });
  eolas.onText([](int runId, const String &nodeKey, const String &delta) { Serial.print(delta); });
  eolas.begin(WORKFLOW_URL, WORKFLOW_SECRET);
}

void loop()
{
  eolas.loop();

  static bool wasPressed = false;
  const bool pressed = digitalRead(BUTTON) == LOW;
  if (pressed && !wasPressed && eolas.connected())
  {
    startRun();
  }
  wasPressed = pressed;
  delay(5);
}
