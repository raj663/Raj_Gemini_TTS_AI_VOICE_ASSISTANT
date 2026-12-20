#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <driver/i2s.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// --- LOCKED HARDWARE PINS (ESP32 DevKit V1) ---
#define I2S_BCLK        14   // MAX98357A BCLK
#define I2S_LRC         33   // MAX98357A LRC
#define I2S_SPEAKER_DIN 27   // MAX98357A DIN
#define I2S_MIC_SCK     26   // INMP441 SCK
#define I2S_MIC_WS      25   // INMP441 WS
#define I2S_MIC_SD      32   // INMP441 SD

#define OLED_SDA        4    // SH1106 1.3" SDA
#define OLED_SCL        15   // SH1106 1.3" SCL

const int PIN_LED_STATUS = 18; // Strictly controlled by server {"led":"ON"/"OFF"}
const int PIN_LED_BLUE   = 2;  // Wi-Fi connected 2s heartbeat blink

// --- SERVER CONFIG (Update with your always-on WS/WSS endpoint) ---
const char* SERVER_HOST = "raj-gemini-tts-ai-voice-assistant.onrender.com";
​const uint16_t SERVER_PORT = 443;
​const char* SERVER_PATH = "/ws";
​const bool USE_WSS = true; 

#define SAMPLE_RATE 24000
#define MIC_BUF_SAMPLES 512

U8G2_SH1106_128X64_NONAME_F_SW_I2C oled(U8G2_R0, OLED_SCL, OLED_SDA, U8X8_PIN_NONE);
WebServer server(80);
Preferences prefs;
WebSocketsClient webSocket;

enum OledMode {
  OLED_MODE_BOOT,
  OLED_MODE_AP,
  OLED_MODE_CONNECTING,
  OLED_MODE_STANDBY,
  OLED_MODE_LISTENING,
  OLED_MODE_SPEAKING,
  OLED_MODE_NO_TOKENS
};
volatile OledMode currentOledMode = OLED_MODE_BOOT;

bool isServerConnected = false;
bool isMicEnabled = false;
bool led18CommandOn = false;
volatile bool isAudioPlaying = false;
unsigned long lastAudioTime = 0;
unsigned long lastOledTime = 0;
uint8_t oledFrame = 0;

// --- WS RETRY & TOKEN-DRAIN GUARD ---
uint8_t wsShortFailCount = 0;
const uint8_t WS_MAX_SHORT_FAILS = 3;
unsigned long wsSessionStart = 0;
unsigned long wsCooldownUntil = 0;
unsigned long lastWsAttempt = 0;
bool wsRetryPaused = false;
bool wsStarted = false;

typedef struct {
  size_t len;
  uint8_t data[1024];
} AudioPacket;
QueueHandle_t audioQueue = nullptr;

void drawCuteFace(bool blink, bool happy, bool mouthOpen) {
  oled.drawDisc(22, 34, 3);
  oled.drawDisc(106, 34, 3);

  if (blink) {
    oled.drawLine(32, 26, 46, 26);
    oled.drawLine(82, 26, 96, 26);
  } else {
    oled.drawDisc(39, 26, 7);
    oled.drawDisc(89, 26, 7);
    oled.setDrawColor(0);
    oled.drawDisc(41, 24, 2);
    oled.drawDisc(91, 24, 2);
    oled.setDrawColor(1);
  }

  if (mouthOpen) {
    oled.drawDisc(64, 42, 6);
    oled.setDrawColor(0);
    oled.drawDisc(64, 40, 4);
    oled.setDrawColor(1);
  } else if (happy) {
    oled.drawCircle(64, 37, 7, U8G2_DRAW_LOWER_RIGHT | U8G2_DRAW_LOWER_LEFT);
  } else {
    oled.drawLine(59, 41, 69, 41);
  }
}

void updateOledAnimation() {
  if (millis() - lastOledTime < 140) return;
  lastOledTime = millis();
  oledFrame++;

  oled.clearBuffer();
  oled.setFont(u8g2_font_6x10_tf);

  switch (currentOledMode) {
    case OLED_MODE_BOOT:
      drawCuteFace((oledFrame % 20) == 0, true, false);
      oled.drawStr(28, 62, "KARVI AI");
      break;
    case OLED_MODE_AP:
      drawCuteFace((oledFrame % 16) == 0, true, false);
      oled.drawStr(14, 10, "AP: 192.168.4.1");
      oled.drawStr(10, 62, "ElectroPair_Karvi");
      break;
    case OLED_MODE_CONNECTING:
      drawCuteFace(false, false, false);
      oled.drawStr(24, 10, "CONNECTING");
      break;
    case OLED_MODE_LISTENING:
      drawCuteFace((oledFrame % 24) == 0, true, false);
      oled.drawCircle(16, 26, 3 + (oledFrame % 4));
      oled.drawCircle(112, 26, 3 + (oledFrame % 4));
      oled.drawStr(32, 62, "LISTENING");
      break;
    case OLED_MODE_SPEAKING:
      drawCuteFace((oledFrame % 22) == 0, true, (oledFrame % 2) == 0);
      for (int i = 0; i < 6; i++) {
        int h = 3 + ((oledFrame * 4 + i * 5) % 9);
        oled.drawBox(18 + i * 16, 56 - h, 8, h);
      }
      oled.drawStr(36, 10, "SPEAKING");
      break;
    case OLED_MODE_NO_TOKENS:
      oled.drawLine(32, 22, 46, 32);
      oled.drawLine(46, 22, 32, 32);
      oled.drawLine(82, 22, 96, 32);
      oled.drawLine(96, 22, 82, 32);
      oled.drawStr(28, 48, "NO TOKENS");
      break;
    case OLED_MODE_STANDBY:
    default:
      drawCuteFace((oledFrame % 18) == 0, true, false);
      oled.drawStr(42, 62, "READY");
      break;
  }
  oled.sendBuffer();
}

void initI2S() {
  i2s_config_t cfg = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_TX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 512,
    .use_apll = false,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0
  };
  i2s_pin_config_t pins = {
    .bck_io_num = I2S_BCLK,
    .ws_io_num = I2S_LRC,
    .data_out_num = I2S_SPEAKER_DIN,
    .data_in_num = I2S_MIC_SD
  };
  i2s_driver_install(I2S_NUM_0, &cfg, 0, nullptr);
  i2s_set_pin(I2S_NUM_0, &pins);
}

void audioPlaybackTask(void* pvParameters) {
  AudioPacket pkt;
  for (;;) {
    if (audioQueue != nullptr && xQueueReceive(audioQueue, &pkt, pdMS_TO_TICKS(50))) {
      isAudioPlaying = true;
      currentOledMode = OLED_MODE_SPEAKING;
      lastAudioTime = millis();
      size_t written = 0;
      i2s_write(I2S_NUM_0, pkt.data, pkt.len, &written, portMAX_DELAY);
      lastAudioTime = millis();
    } else if (audioQueue == nullptr || uxQueueMessagesWaiting(audioQueue) == 0) {
      isAudioPlaying = false;
    }
  }
}

void onWsEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      isServerConnected = true;
      isMicEnabled = true;
      wsSessionStart = millis();
      currentOledMode = OLED_MODE_LISTENING;
      Serial.println("[WS] Connected");
      break;

    case WStype_DISCONNECTED: {
      unsigned long dur = (wsSessionStart > 0) ? (millis() - wsSessionStart) : 0;
      wsSessionStart = 0;
      isServerConnected = false;
      isMicEnabled = false;
      wsStarted = false;
      led18CommandOn = false;
      digitalWrite(PIN_LED_STATUS, LOW);
      if (audioQueue != nullptr) xQueueReset(audioQueue);

      if (wsRetryPaused) {
        currentOledMode = OLED_MODE_NO_TOKENS;
        break;
      }
      if (dur >= 12000) {
        wsShortFailCount = 0;
        wsCooldownUntil = millis() + 5000;
        currentOledMode = OLED_MODE_STANDBY;
      } else {
        wsShortFailCount++;
        if (wsShortFailCount >= WS_MAX_SHORT_FAILS) {
          wsRetryPaused = true;
          wsCooldownUntil = millis() + 120000;
          webSocket.disconnect();
          currentOledMode = OLED_MODE_NO_TOKENS;
          Serial.println("[WS_GUARD] Retry paused to prevent loop");
        } else {
          wsCooldownUntil = millis() + (15000UL * wsShortFailCount);
          currentOledMode = OLED_MODE_STANDBY;
        }
      }
      break;
    }

    case WStype_TEXT: {
      JsonDocument doc;
      if (!deserializeJson(doc, payload, length)) {
        const char* ledCmd = doc["led"] | "";
        if (strcmp(ledCmd, "ON") == 0)  led18CommandOn = true;
        if (strcmp(ledCmd, "OFF") == 0) led18CommandOn = false;

        const char* mode = doc["mode"] | "";
        if (strcmp(mode, "SPEAKING") == 0)  currentOledMode = OLED_MODE_SPEAKING;
        if (strcmp(mode, "LISTENING") == 0) currentOledMode = OLED_MODE_LISTENING;
        if (strcmp(mode, "STANDBY") == 0)   currentOledMode = OLED_MODE_STANDBY;
        if (strcmp(mode, "NO_TOKENS") == 0) {
          currentOledMode = OLED_MODE_NO_TOKENS;
          wsRetryPaused = true;
          webSocket.disconnect();
        }

        const char* mic = doc["mic"] | "";
        if (strcmp(mic, "MUTE") == 0)   isMicEnabled = false;
        if (strcmp(mic, "UNMUTE") == 0) isMicEnabled = true;
      }
      break;
    }

    case WStype_BIN: {
      if (audioQueue == nullptr) break;
      size_t offset = 0;
      while (offset < length) {
        AudioPacket pkt;
        pkt.len = (length - offset > 1024) ? 1024 : (length - offset);
        memcpy(pkt.data, payload + offset, pkt.len);
        xQueueSend(audioQueue, &pkt, pdMS_TO_TICKS(25));
        offset += pkt.len;
      }
      break;
    }

    default:
      break;
  }
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  setCpuFrequencyMhz(240);
  Serial.begin(115200);

  pinMode(PIN_LED_STATUS, OUTPUT);
  digitalWrite(PIN_LED_STATUS, LOW);
  pinMode(PIN_LED_BLUE, OUTPUT);
  digitalWrite(PIN_LED_BLUE, LOW);

  oled.begin();
  currentOledMode = OLED_MODE_BOOT;
  updateOledAnimation();

  initI2S();
  audioQueue = xQueueCreate(30, sizeof(AudioPacket));
  xTaskCreatePinnedToCore(audioPlaybackTask, "AudioPlay", 4096, nullptr, 5, nullptr, 1);

  prefs.begin("karvi", false);
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");

  if (ssid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), pass.c_str());
    currentOledMode = OLED_MODE_CONNECTING;
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
      delay(200);
      updateOledAnimation();
    }
  }

  if (WiFi.status() != WL_CONNECTED) {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("ElectroPair_Karvi_AI");
    currentOledMode = OLED_MODE_AP;
  } else {
    currentOledMode = OLED_MODE_STANDBY;
    webSocket.onEvent(onWsEvent);
    webSocket.setReconnectInterval(60000);
  }

  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html",
      "<!doctype html><html><meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<body><h3>Karvi AI Wi-Fi Setup</h3>"
      "<form action='/save'>SSID:<br><input name='s'><br><br>"
      "PASS:<br><input name='p' type='password'><br><br>"
      "<button type='submit'>Save & Reboot</button></form>"
      "<br><a href='/reset_wifi'>Reset Wi-Fi</a></body></html>");
  });
  server.on("/save", HTTP_GET, []() {
    prefs.putString("ssid", server.arg("s"));
    prefs.putString("pass", server.arg("p"));
    server.send(200, "text/plain", "Saved! Rebooting...");
    delay(400);
    ESP.restart();
  });
  server.on("/reset_wifi", HTTP_GET, []() {
    prefs.remove("ssid");
    prefs.remove("pass");
    server.send(200, "text/plain", "Wi-Fi cleared! Rebooting...");
    delay(400);
    ESP.restart();
  });
  server.begin();
}

void loop() {
  server.handleClient();
  updateOledAnimation();

  // GPIO 18: Strictly ON only when server sends {"led":"ON"}
  digitalWrite(PIN_LED_STATUS, led18CommandOn ? HIGH : LOW);

  if (WiFi.status() == WL_CONNECTED) {
    // GPIO 2: Blue LED blinks every 2 seconds while Wi-Fi connected
    digitalWrite(PIN_LED_BLUE, (millis() % 2000) < 150 ? HIGH : LOW);

    if (wsRetryPaused && millis() >= wsCooldownUntil) {
      wsRetryPaused = false;
      wsShortFailCount = 0;
    }

    if (!wsRetryPaused && !wsStarted && millis() >= wsCooldownUntil && (millis() - lastWsAttempt > 3000)) {
      lastWsAttempt = millis();
      wsStarted = true;
      currentOledMode = OLED_MODE_CONNECTING;
      if (USE_WSS) {
        webSocket.beginSSL(SERVER_HOST, SERVER_PORT, SERVER_PATH);
      } else {
        webSocket.begin(SERVER_HOST, SERVER_PORT, SERVER_PATH);
      }
    }

    if (wsStarted || isServerConnected) {
      webSocket.loop();
    }

    bool canSendMic = isServerConnected && isMicEnabled && !isAudioPlaying && (millis() - lastAudioTime > 600);
    if (canSendMic) {
      int16_t buf[MIC_BUF_SAMPLES];
      size_t bytesRead = 0;
      i2s_read(I2S_NUM_0, buf, sizeof(buf), &bytesRead, pdMS_TO_TICKS(10));
      if (bytesRead > 0) {
        webSocket.sendBIN((uint8_t*)buf, bytesRead);
      }
    }
  } else {
    digitalWrite(PIN_LED_BLUE, LOW);
    wsStarted = false;
    isServerConnected = false;
    led18CommandOn = false;
    digitalWrite(PIN_LED_STATUS, LOW);
  }
}
