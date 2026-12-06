#include <Arduino.h>
#include "esp_camera.h"
#include "esp_err.h"
#include "img_converters.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// AI-Thinker ESP32-CAM Pinout
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

esp_err_t cameraInitResult = ESP_ERR_INVALID_STATE;
framesize_t activeFrameSize = FRAMESIZE_QQVGA;

struct ResolutionOption {
  framesize_t frameSize;
  const char* label;
  bool requiresPsram;
};

const ResolutionOption RESOLUTIONS[] = {
  {FRAMESIZE_QQVGA, "QQVGA (160x120)", false},
  {FRAMESIZE_QCIF,  "QCIF  (176x144)", false},
  {FRAMESIZE_QVGA,  "QVGA  (320x240)", true},
  {FRAMESIZE_VGA,   "VGA   (640x480)", true},
  {FRAMESIZE_SVGA,  "SVGA  (800x600)", true},
};
const size_t RESOLUTION_COUNT = sizeof(RESOLUTIONS) / sizeof(RESOLUTIONS[0]);
const size_t MAX_JPEG_BYTES = 40000; // Matches the WROOM receiver's MAX_JPG.

esp_err_t configureCamera(framesize_t frameSize) {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 10000000;
  config.pixel_format = PIXFORMAT_RGB565; // For GC2145 (0x2145)
  config.fb_count = 1;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

  config.frame_size = frameSize;
  config.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  return esp_camera_reconfigure(&config);
}

const char* cameraErrorName(esp_err_t error) {
  switch (error) {
    case ESP_ERR_CAMERA_NOT_DETECTED: return "ESP_ERR_CAMERA_NOT_DETECTED";
    case ESP_ERR_CAMERA_FAILED_TO_SET_FRAME_SIZE: return "ESP_ERR_CAMERA_FAILED_TO_SET_FRAME_SIZE";
    case ESP_ERR_CAMERA_FAILED_TO_SET_OUT_FORMAT: return "ESP_ERR_CAMERA_FAILED_TO_SET_OUT_FORMAT";
    case ESP_ERR_CAMERA_NOT_SUPPORTED: return "ESP_ERR_CAMERA_NOT_SUPPORTED";
    default: return esp_err_to_name(error);
  }
}

void printCameraDiagnostics() {
  Serial.println();
  Serial.printf("Camera init: %s (0x%X)\n",
                cameraErrorName(cameraInitResult), static_cast<unsigned>(cameraInitResult));
  Serial.printf("PSRAM: %s; free heap: %lu bytes\n",
                psramFound() ? "detected" : "not detected",
                static_cast<unsigned long>(ESP.getFreeHeap()));

  if (cameraInitResult == ESP_OK) {
    const sensor_t* sensor = esp_camera_sensor_get();
    if (sensor) {
      Serial.printf("Camera sensor PID: 0x%04X\n", static_cast<unsigned>(sensor->id.PID));
    }
  }
}

void printResolutionMenu() {
  Serial.println("\nCamera resolution — send a number:");
  const bool hasPsram = psramFound();
  for (size_t i = 0; i < RESOLUTION_COUNT; i++) {
    const ResolutionOption& option = RESOLUTIONS[i];
    Serial.printf("%u. %s", static_cast<unsigned>(i + 1), option.label);
    if (option.requiresPsram && !hasPsram) {
      Serial.print(" [requires PSRAM]");
    } else if (cameraInitResult == ESP_OK && option.frameSize == activeFrameSize) {
      Serial.print(" [current]");
    }
    Serial.println();
  }
}

void selectResolution(const ResolutionOption& option) {
  Serial.println();
  if (option.requiresPsram && !psramFound()) {
    Serial.printf("%s requires PSRAM. Send R to see available resolutions.\n", option.label);
    return;
  }

  if (cameraInitResult != ESP_OK || option.frameSize != activeFrameSize) {
    const bool restorePrevious = cameraInitResult == ESP_OK;
    cameraInitResult = configureCamera(option.frameSize);
    if (cameraInitResult != ESP_OK) {
      Serial.printf("Could not select %s: %s (0x%X)\n", option.label,
                    cameraErrorName(cameraInitResult), static_cast<unsigned>(cameraInitResult));
      if (restorePrevious) {
        cameraInitResult = configureCamera(activeFrameSize);
        Serial.println(cameraInitResult == ESP_OK ? "Previous resolution restored."
                                                  : "Restore failed. Send D for diagnostics.");
      }
      return;
    }
    activeFrameSize = option.frameSize;
  }

  Serial.printf("Camera resolution set to %s.\n", option.label);
}

void sendPhotoOverSerial() {
  if (cameraInitResult != ESP_OK) {
    Serial.write("ERR!", 4);
    return;
  }

  // Flush stale frame and grab fresh frame
  camera_fb_t* stale = esp_camera_fb_get();
  if (stale) esp_camera_fb_return(stale);

  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    Serial.write("ERR!", 4);
    return;
  }

  uint8_t* jpgBuf = nullptr;
  size_t jpgLen = 0;
  const uint8_t quality = activeFrameSize >= FRAMESIZE_VGA ? 50 : 80;
  bool ok = frame2jpg(fb, quality, &jpgBuf, &jpgLen);
  if (ok && jpgLen > MAX_JPEG_BYTES) {
    free(jpgBuf);
    jpgBuf = nullptr;
    jpgLen = 0;
    ok = frame2jpg(fb, 30, &jpgBuf, &jpgLen);
  }
  esp_camera_fb_return(fb);

  if (!ok || !jpgBuf || jpgLen == 0 || jpgLen > MAX_JPEG_BYTES) {
    free(jpgBuf);
    Serial.write("ERR!", 4);
    return;
  }

  // Send 4-byte sync header + 4-byte length + raw JPEG bytes
  uint32_t len32 = (uint32_t)jpgLen;
  Serial.write("JPG!", 4);
  Serial.write((uint8_t*)&len32, 4);
  Serial.write(jpgBuf, jpgLen);
  Serial.flush();

  free(jpgBuf);
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  setCpuFrequencyMhz(80); // Low ~85mA draw — Wi-Fi stays 100% OFF!
  Serial.begin(115200);   // Matched to WROOM Serial2 (115200 baud)

  activeFrameSize = psramFound() ? FRAMESIZE_QVGA : FRAMESIZE_QQVGA;
  cameraInitResult = configureCamera(activeFrameSize);
}

void loop() {
  if (Serial.available()) {
    char cmd = Serial.read();

    if (cmd == 'P') { 
      // Diagnostic Ping from WROOM
      if (cameraInitResult == ESP_OK) {
        Serial.print("PONG");
      } else {
        Serial.print("CAM_INIT_FAIL");
      }
      Serial.flush();
    } 
    else if (cmd == 'C' || cmd == 'c') { 
      // Capture request from WROOM
      sendPhotoOverSerial();
    }
    else if (cmd == 'D' || cmd == 'd') {
      printCameraDiagnostics();
    }
    else if (cmd == 'R' || cmd == 'r') {
      printResolutionMenu();
    }
    else if (cmd >= '1' && static_cast<size_t>(cmd - '1') < RESOLUTION_COUNT) {
      selectResolution(RESOLUTIONS[cmd - '1']);
    }
  }
}
