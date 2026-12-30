// Gives a workflow eyes. Each time a run asks for a file, the board takes a photo and sends it.
//
// Works with a Files step set to "ask the user", and with the `look` function of the Eolas Cloud
// workflow: that one is only offered to boards that say they have a camera, which is what the
// "camera" input below does.
//
// Arduino IDE: choose the board "AI Thinker ESP32-CAM".
// PlatformIO: add board_build.partitions = huge_app.csv and build_flags = -DBOARD_HAS_PSRAM

#include <EolasWorkflow.h>
#include <WiFi.h>
#include <esp_camera.h>

const char *WIFI_NAME = "your-wifi";
const char *WIFI_PASSWORD = "your-password";
const char *WORKFLOW_URL = "wss://api.eolas.cloud/api/wf-external/YOUR_KEY";
const char *WORKFLOW_SECRET = "YOUR_SECRET";

EolasWorkflow eolas;

bool startCamera()
{
  camera_config_t config = {};
#if CONFIG_IDF_TARGET_ESP32S3 // Waveshare ESP32-S3-Touch-LCD-3.5
  config.pin_pwdn = -1;
  config.pin_reset = -1;
  config.pin_xclk = 38;
  config.pin_sccb_sda = 8;
  config.pin_sccb_scl = 7;
  config.pin_d7 = 21;
  config.pin_d6 = 39;
  config.pin_d5 = 40;
  config.pin_d4 = 42;
  config.pin_d3 = 46;
  config.pin_d2 = 48;
  config.pin_d1 = 47;
  config.pin_d0 = 45;
  config.pin_vsync = 17;
  config.pin_href = 18;
  config.pin_pclk = 41;
#else // AI Thinker ESP32-CAM
  config.pin_pwdn = 32;
  config.pin_reset = -1;
  config.pin_xclk = 0;
  config.pin_sccb_sda = 26;
  config.pin_sccb_scl = 27;
  config.pin_d7 = 35;
  config.pin_d6 = 34;
  config.pin_d5 = 39;
  config.pin_d4 = 36;
  config.pin_d3 = 21;
  config.pin_d2 = 19;
  config.pin_d1 = 18;
  config.pin_d0 = 5;
  config.pin_vsync = 25;
  config.pin_href = 23;
  config.pin_pclk = 22;
#endif
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_SVGA; // 800x600
  config.jpeg_quality = 12;
  config.fb_count = 2;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.grab_mode = CAMERA_GRAB_LATEST;
  return esp_camera_init(&config) == ESP_OK;
}

void setup()
{
  Serial.begin(115200);
  if (!startCamera())
  {
    Serial.println("No camera");
  }
  WiFi.begin(WIFI_NAME, WIFI_PASSWORD);

  eolas.onConnected([](const EolasInfo &info)
                    {
                      JsonDocument inputs;
                      inputs["camera"] = true;
                      eolas.run(inputs, [](const EolasResult &result)
                                { Serial.println(result.ok() ? result.finalOutput : result.error); });
                    });
  eolas.onInput([](const EolasInput &input)
                {
                  if (!input.wantsFiles())
                  {
                    return;
                  }
                  camera_fb_t *photo = esp_camera_fb_get();
                  if (photo)
                  {
                    // Without a name, the photo gets the one the workflow asked for.
                    const bool sent = eolas.answerFile(input, photo->buf, photo->len);
                    Serial.printf("Photo of %u bytes %s\n", static_cast<unsigned>(photo->len), sent ? "sent" : "not sent");
                    esp_camera_fb_return(photo);
                  }
                  else
                  {
                    eolas.answerFiles(input, nullptr, 0); // go on without it
                  }
                });
  eolas.onError([](const String &message) { Serial.println("Eolas Cloud: " + message); });
  eolas.begin(WORKFLOW_URL, WORKFLOW_SECRET);
}

void loop()
{
  eolas.loop();
  delay(5);
}
