#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <driver/i2s.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <math.h>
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

const int PIN_LED_STATUS = 18; // Active during Gemini + TTS turn
const int PIN_LED_BLUE   = 2;  // Wi-Fi heartbeat
const int PIN_BTN_PTT    = 0;  // BOOT button: tap/short = concise, >=1.2s hold = detailed

// --- BACKEND RELAY CONFIG (Gemini + Cloud TTS live behind handshake) ---
const char* API_BASE_URL  = "https://raj-gemini-tts-ai-voice-assistant.onrender.com";
const char* DEVICE_SECRET = "PASTE_YOUR_HEX_SECRET_HERE";

// --- AUDIO & TOKEN-SAVING CONFIG ---
#define SAMPLE_RATE        16000
#define PCM_CAP_BYTES      49152 // ~1.5s mono 16-bit safe heap buffer
#define SILENCE_RMS_MIN    220   // Skip API call on silence
#define LONG_HOLD_MS       1200  // Hold >= 1.2s for long/detailed answer
#define TURN_COOLDOWN_MS   1500
#define HANDSHAKE_RETRY_MS 10000

U8G2_SH1106_128X64_NONAME_F_SW_I2C oled(U8G2_R0, OLED_SCL, OLED_SDA, U8X8_PIN_NONE);
WebServer server(80);
Preferences prefs;

enum UiMode {
  UI_BOOT,
  UI_AP,
  UI_HANDSHAKE,
  UI_READY,
  UI_LISTENING,
  UI_THINKING,
  UI_SPEAKING,
  UI_SKIPPED,
  UI_RETRY
};
volatile UiMode uiMode = UI_BOOT;

String sessionToken = "";
bool handshakeOk = false;
unsigned long lastOledMs = 0;
unsigned long lastHsMs = 0;
unsigned long lastTurnMs = 0;
uint8_t frameIdx = 0;

typedef struct {
  size_t len;
  uint8_t data[1024];
} AudioChunk;
QueueHandle_t spkQueue = nullptr;

static const char B64[] =
  "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

String b64Encode(const uint8_t* data, size_t len) {
  String out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = ((uint32_t)data[i]) << 16;
    if (i + 1 < len) v |= ((uint32_t)data[i + 1]) << 8;
    if (i + 2 < len) v |= ((uint32_t)data[i + 2]);
    out += B64[(v >> 18) & 0x3F];
    out += B64[(v >> 12) & 0x3F];
    out += (i + 1 < len) ? B64[(v >> 6) & 0x3F] : '=';
    out += (i + 2 < len) ? B64[v & 0x3F] : '=';
  }
  return out;
}

uint32_t calcRms(const int16_t* samples, size_t count) {
  if (!samples || count == 0) return 0;
  uint64_t sumSq = 0;
  for (size_t i = 0; i < count; i++) {
    int32_t s = samples[i];
    sumSq += (uint64_t)(s * s);
  }
  return (uint32_t)sqrt((double)sumSq / (double)count);
}

void drawFace(bool blink, bool mouthOpen) {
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
  if (mouthOpen) oled.drawDisc(64, 43, 5);
  else oled.drawLine(58, 42, 70, 42);
}

void updateOled() {
  if (millis() - lastOledMs < 140) return;
  lastOledMs = millis();
  frameIdx++;

  oled.clearBuffer();
  oled.setFont(u8g2_font_6x10_tf);
  switch (uiMode) {
    case UI_BOOT:      drawFace((frameIdx % 20) == 0, false); oled.drawStr(24, 62, "GEMINI TTS"); break;
    case UI_AP:        drawFace(false, false); oled.drawStr(12, 10, "AP: 192.168.4.1"); oled.drawStr(12, 62, "Setup_Gemini_AI"); break;
    case UI_HANDSHAKE: drawFace(false, false); oled.drawStr(22, 10, "HANDSHAKE"); break;
    case UI_LISTENING: drawFace(false, false); oled.drawStr(30, 62, "LISTENING"); break;
    case UI_THINKING:  drawFace((frameIdx % 8) == 0, false); oled.drawStr(32, 62, "THINKING"); break;
    case UI_SPEAKING:  drawFace(false, (frameIdx % 2) == 0); oled.drawStr(34, 62, "SPEAKING"); break;
    case UI_SKIPPED:   drawFace(false, false); oled.drawStr(26, 62, "SILENT SKIP"); break;
    case UI_RETRY:     drawFace(true, false); oled.drawStr(28, 62, "RETRY..."); break;
    case UI_READY:
    default:           drawFace((frameIdx % 22) == 0, false); oled.drawStr(42, 62, "READY"); break;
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

void speakerTask(void* pv) {
  (void)pv;
  AudioChunk ch;
  for (;;) {
    if (spkQueue && xQueueReceive(spkQueue, &ch, pdMS_TO_TICKS(50))) {
      uiMode = UI_SPEAKING;
      size_t written = 0;
      i2s_write(I2S_NUM_0, ch.data, ch.len, &written, portMAX_DELAY);
    } else if (spkQueue && uxQueueMessagesWaiting(spkQueue) == 0 && uiMode == UI_SPEAKING) {
      uiMode = handshakeOk ? UI_READY : UI_HANDSHAKE;
    }
  }
}

bool doHandshake() {
  if (WiFi.status() != WL_CONNECTED) return false;
  uiMode = UI_HANDSHAKE;
  updateOled();

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, String(API_BASE_URL) + "/api/handshake")) {
    handshakeOk = false;
    uiMode = UI_RETRY;
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(15000);

  JsonDocument req;
  req["device_id"] = WiFi.macAddress();
  req["secret"] = DEVICE_SECRET;
  String body;
  serializeJson(req, body);

  int code = http.POST(body);
  if (code != 200) {
    Serial.printf("[HS] HTTP %d\n", code);
    http.end();
    handshakeOk = false;
    uiMode = UI_RETRY;
    return false;
  }

  String resp = http.getString();
  http.end();

  JsonDocument doc;
  if (deserializeJson(doc, resp) || !(doc["ok"] | false)) {
    handshakeOk = false;
    uiMode = UI_RETRY;
    return false;
  }

  sessionToken = String((const char*)(doc["session_token"] | ""));
  handshakeOk = sessionToken.length() > 0;
  uiMode = handshakeOk ? UI_READY : UI_RETRY;
  Serial.printf("[HS] OK=%d IP=%s\n", handshakeOk, WiFi.localIP().toString().c_str());
  return handshakeOk;
}

void streamPcm(Stream* s, size_t totalLen) {
  uint8_t buf[1024];
  size_t rem = totalLen;
  while (rem > 0) {
    size_t want = rem > sizeof(buf) ? sizeof(buf) : rem;
    int r = s->readBytes((char*)buf, want);
    if (r <= 0) {
      if (!s->connected()) break;
      delay(5);
      continue;
    }
    AudioChunk ch;
    ch.len = (size_t)r;
    memcpy(ch.data, buf, ch.len);
    xQueueSend(spkQueue, &ch, portMAX_DELAY);
    rem -= (size_t)r;
    updateOled();
  }
}

void sendVoiceTurn(const String& b64, bool longAnswer, int attempt = 0) {
  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, String(API_BASE_URL) + "/api/voice-turn")) {
    uiMode = UI_RETRY;
    return;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + sessionToken);
  http.setTimeout(45000);

  String payload = "{\"mime_type\":\"audio/pcm;rate=16000\",\"long_answer\":";
  payload += (longAnswer ? "true" : "false");
  payload += ",\"audio_b64\":\"";
  payload += b64;
  payload += "\"}";

  int code = http.POST(payload);
  if (code == 401 && attempt == 0) {
    http.end();
    handshakeOk = false;
    if (doHandshake()) {
      sendVoiceTurn(b64, longAnswer, 1);
    }
    return;
  }
  if (code != 200) {
    Serial.printf("[TURN] HTTP %d\n", code);
    http.end();
    uiMode = UI_RETRY;
    return;
  }

  int len = http.getSize();
  if (len > 0) {
    streamPcm(http.getStreamPtr(), (size_t)len);
  }
  http.end();
  uiMode = UI_READY;
}

void runTurn() {
  if (millis() - lastTurnMs < TURN_COOLDOWN_MS) return;
  if (!handshakeOk && !doHandshake()) return;

  uiMode = UI_LISTENING;
  updateOled();

  uint8_t* pcm = (uint8_t*)malloc(PCM_CAP_BYTES);
  if (!pcm) {
    uiMode = UI_RETRY;
    return;
  }

  size_t total = 0;
  unsigned long t0 = millis();
  while (digitalRead(PIN_BTN_PTT) == LOW && total + 1024 <= PCM_CAP_BYTES && (millis() - t0 < 5000)) {
    size_t br = 0;
    i2s_read(I2S_NUM_0, pcm + total, 1024, &br, pdMS_TO_TICKS(50));
    total += br;
    updateOled();
  }

  bool longAnswer = (millis() - t0) >= LONG_HOLD_MS;

  if (total < 1024) {
    free(pcm);
    uiMode = UI_READY;
    return;
  }

  uint32_t rms = calcRms((const int16_t*)pcm, total / 2);
  if (rms < SILENCE_RMS_MIN) {
    free(pcm);
    uiMode = UI_SKIPPED;
    updateOled();
    delay(450);
    uiMode = UI_READY;
    return;
  }

  String b64 = b64Encode(pcm, total);
  free(pcm);

  lastTurnMs = millis();
  uiMode = UI_THINKING;
  digitalWrite(PIN_LED_STATUS, HIGH);
  updateOled();

  sendVoiceTurn(b64, longAnswer, 0);
  digitalWrite(PIN_LED_STATUS, LOW);
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  setCpuFrequencyMhz(240);
  Serial.begin(115200);

  pinMode(PIN_LED_STATUS, OUTPUT);
  pinMode(PIN_LED_BLUE, OUTPUT);
  pinMode(PIN_BTN_PTT, INPUT_PULLUP);
  digitalWrite(PIN_LED_STATUS, LOW);
  digitalWrite(PIN_LED_BLUE, LOW);

  oled.begin();
  uiMode = UI_BOOT;
  updateOled();

  initI2S();
  spkQueue = xQueueCreate(32, sizeof(AudioChunk));
  xTaskCreatePinnedToCore(speakerTask, "SpkTask", 4096, nullptr, 5, nullptr, 1);

  prefs.begin("gemini_tts", false);
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");

  if (ssid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), pass.c_str());
    uiMode = UI_HANDSHAKE;
    unsigned long s0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - s0 < 15000) {
      delay(200);
      updateOled();
    }
  }

  if (WiFi.status() != WL_CONNECTED) {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("Setup_Gemini_AI");
    uiMode = UI_AP;
  } else {
    doHandshake();
    lastHsMs = millis();
  }

  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html",
      "<!doctype html><html><meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<body><h3>Gemini + TTS Setup</h3><form action='/save'>"
      "SSID:<br><input name='s'><br><br>PASS:<br><input name='p' type='password'><br><br>"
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
    server.send(200, "text/plain", "Cleared! Rebooting...");
    delay(400);
    ESP.restart();
  });
  server.begin();
}

void loop() {
  server.handleClient();
  updateOled();

  if (WiFi.status() == WL_CONNECTED) {
    digitalWrite(PIN_LED_BLUE, (millis() % 2000) < 150 ? HIGH : LOW);
    if (!handshakeOk && (millis() - lastHsMs > HANDSHAKE_RETRY_MS)) {
      lastHsMs = millis();
      doHandshake();
    }
    if (digitalRead(PIN_BTN_PTT) == LOW) {
      runTurn();
    }
  } else {
    digitalWrite(PIN_LED_BLUE, LOW);
    handshakeOk = false;
  }
}
