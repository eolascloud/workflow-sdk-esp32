// An approval button. When a run stops at a Human Input step, the LED lights up:
// a short press of BOOT answers "yes", a long press (1 s) answers "no".
//
// The step needs a form field with the key "decision". This board also answers runs started
// elsewhere (the app, a schedule, a webhook), because of watchAllRuns().

#include <EolasWorkflow.h>
#include <WiFi.h>

const char *WIFI_NAME = "your-wifi";
const char *WIFI_PASSWORD = "your-password";
const char *WORKFLOW_URL = "wss://api.eolas.cloud/api/wf-external/YOUR_KEY";
const char *WORKFLOW_SECRET = "YOUR_SECRET";

const int BUTTON = 0;
const int LED = 2;

EolasWorkflow eolas;
EolasInput question; // kept until the button is pressed
bool waiting = false;

void decide(const char *decision)
{
  JsonDocument answers;
  answers["decision"] = decision;
  if (eolas.answer(question, answers))
  {
    Serial.printf("Answered: %s\n", decision);
    waiting = false;
    digitalWrite(LED, LOW);
  }
}

void setup()
{
  Serial.begin(115200);
  pinMode(BUTTON, INPUT_PULLUP);
  pinMode(LED, OUTPUT);
  WiFi.begin(WIFI_NAME, WIFI_PASSWORD);

  eolas.onInput([](const EolasInput &input)
                {
                  if (input.wantsFiles())
                  {
                    eolas.answerFiles(input, nullptr, 0); // this board has none
                    return;
                  }
                  question = input;
                  waiting = true;
                  digitalWrite(LED, HIGH);
                  Serial.println(input.question);
                  for (JsonObjectConst field : input.fields())
                  {
                    Serial.printf("  %s\n", field["label"] | "");
                  }
                });
  eolas.onFinished([](const EolasResult &result)
                   {
                     if (waiting && result.runId == question.runId) // someone else answered, or it was cancelled
                     {
                       waiting = false;
                       digitalWrite(LED, LOW);
                     }
                   });
  eolas.onError([](const String &message) { Serial.println("Eolas Cloud: " + message); });
  eolas.watchAllRuns();
  eolas.begin(WORKFLOW_URL, WORKFLOW_SECRET);
}

void loop()
{
  eolas.loop();

  static uint32_t pressedAt = 0;
  const bool pressed = digitalRead(BUTTON) == LOW;
  if (pressed && !pressedAt)
  {
    pressedAt = millis();
  }
  else if (!pressed && pressedAt)
  {
    const uint32_t held = millis() - pressedAt;
    pressedAt = 0;
    if (waiting && held > 30) // shorter: the contact bouncing
    {
      decide(held < 1000 ? "yes" : "no");
    }
  }
  delay(5);
}
