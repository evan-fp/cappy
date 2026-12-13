// capture.ino  -  wearable voice-capture puck
// Waveshare ESP32-S3-ePaper-1.54 (V2, no-touch, with LiPo)
//
// Press BOOT to capture: the board wakes, shows RECORDING on the e-paper,
// records from the onboard mic, POSTs the WAV to the Cloudflare Worker over
// whichever known Wi-Fi is in range, shows SENDING then SENT (with a snippet
// of what it heard), and drops back to a READY screen in deep sleep. The
// Worker transcribes it (Whisper) and emails the text.
//
// Audio + power come from Waveshare's own components, vendored under src/.
// Text on screen uses GxEPD2 (Library Manager).

#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <GxEPD2_BW.h>
#include "capy_bitmaps.h"
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_partition.h"
#include "soc/usb_serial_jtag_struct.h"
#include <atomic>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

extern "C" {
  #include "audio_bsp.h"
}
#include "src/power/board_power_bsp.h"

// ----------------------------- CONFIG --------------------------------------
// Wi-Fi networks it will try, in any order. It connects to whichever known one
// is in range (strongest wins). Add or remove lines freely; keep the braces.
struct Net { const char* ssid; const char* pass; };
#include "secrets.h"   // NETWORKS[], TOKEN and ENDPOINT live here (gitignored)

// ---------------------------------------------------------------------------

// Pins (Waveshare user_config.h)
static const int EPD_PWR = 6;     // active LOW
static const int AUDIO_PWR = 42;  // active LOW
static const int VBAT_PWR = 17;   // active HIGH, hold to stay on battery
static const int LED_PIN = 3;     // active LOW
static const int AMP_EN = 46;     // NS4150B speaker amp, active HIGH; on only while a sound plays
static const int EPD_BUSY = 8, EPD_RST = 9, EPD_DC = 10, EPD_CS = 11, EPD_SCLK = 12, EPD_MOSI = 13;
static const gpio_num_t BOOT_BTN = GPIO_NUM_0;
static const gpio_num_t PWR_BTN  = GPIO_NUM_18;   // power button; long-press powers off
static const int SAMPLE_RATE = 16000;
struct Note { uint16_t hz, hz2, ms; };   // tone sweeping hz -> hz2 (0 hz = gap); defined early for Arduino's prototypes   // one tone of a UI sound (defined early for Arduino's prototypes)

WiFiMulti wifiMulti;
board_power_bsp_t board_div(EPD_PWR, AUDIO_PWR, VBAT_PWR);
GxEPD2_BW<GxEPD2_154_GDEY0154D67, GxEPD2_154_GDEY0154D67::HEIGHT>
  display(GxEPD2_154_GDEY0154D67(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

// Survive deep sleep, so the home screen can show them.
RTC_DATA_ATTR static int g_wifiLevel = 0;   // 0 = no signal / unknown (empty fan); 1-4 = last known signal
RTC_DATA_ATTR static int g_unsentCode = 0;  // 0 = all sent; else error code of the last failed send

static bool g_hitLimit = false;             // true when a capture stopped on the time cap
static volatile bool g_showPending = false; // up-arrow while uploads are in flight

// Background upload queue. Main thread records and draws; the upload task only does Wi-Fi + HTTP.
struct Clip { uint8_t* buf; size_t len; int slot; };   // slot >= 0: loaded from the flash store
static QueueHandle_t g_queue = nullptr;
static std::atomic<int> g_pending(0);       // clips queued or uploading
static std::atomic<int> g_okCount(0), g_failCount(0);
static volatile int g_lastCode = 0;
static bool g_audioReady = false;
static bool g_displayReady = false;
static bool g_apsAdded = false;
RTC_DATA_ATTR static int g_storedClips = 0; // clips waiting in flash (shown beside the arrow)

// ----------------------------- offline clip store ---------------------------
// A clip that can't be sent is kept in a raw flash partition ("clips", see partitions.csv),
// so it survives sleep and goes out on the next capture or a tap of the power button.
// Flash writes pause both cores, so they only run on the main thread while nothing records.
static const uint32_t SLOT_SIZE = 0x170000, SLOT_HDR = 0x1000, CLIP_MAGIC = 0xCA99C11B;
static const int SLOT_COUNT = 3;
struct SlotHdr { uint32_t magic, len; };
static const esp_partition_t* clipPart() {
  static const esp_partition_t* p =
    esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "clips");
  return p;
}
static bool slotUsed(int i, uint32_t* len = nullptr) {
  const esp_partition_t* p = clipPart(); if (!p) return false;
  SlotHdr h;
  if (esp_partition_read(p, i * SLOT_SIZE, &h, sizeof(h)) != ESP_OK) return false;
  bool used = h.magic == CLIP_MAGIC && h.len > 44 && h.len <= SLOT_SIZE - SLOT_HDR;
  if (used && len) *len = h.len;
  return used;
}
static int storedCount() { int n = 0; for (int i = 0; i < SLOT_COUNT; i++) if (slotUsed(i)) n++; return n; }
static bool storeClip(const uint8_t* buf, size_t len) {
  const esp_partition_t* p = clipPart();
  if (!p || len > SLOT_SIZE - SLOT_HDR) return false;
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (slotUsed(i)) continue;
    uint32_t base = i * SLOT_SIZE, span = (SLOT_HDR + len + 0xFFF) & ~0xFFFu;
    if (esp_partition_erase_range(p, base, span) != ESP_OK) return false;
    if (esp_partition_write(p, base + SLOT_HDR, buf, len) != ESP_OK) return false;
    SlotHdr h = { CLIP_MAGIC, (uint32_t)len };
    return esp_partition_write(p, base, &h, sizeof(h)) == ESP_OK;   // header last = commit
  }
  return false;                                                     // all slots full
}
static uint8_t* loadClip(int i, size_t& len) {
  uint32_t l;
  if (!slotUsed(i, &l)) return nullptr;
  uint8_t* buf = (uint8_t*)ps_malloc(l);
  if (!buf) return nullptr;
  if (esp_partition_read(clipPart(), i * SLOT_SIZE + SLOT_HDR, buf, l) != ESP_OK) { free(buf); return nullptr; }
  len = l;
  return buf;
}
static void clearSlot(int i) { const esp_partition_t* p = clipPart(); if (p) esp_partition_erase_range(p, i * SLOT_SIZE, SLOT_HDR); }

// Results the upload task hands back to the main thread (which does the flash work).
static portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;
static Clip g_failed[8]; static int g_failedN = 0;          // fresh clips that didn't send
static int g_sentSlots[SLOT_COUNT]; static int g_sentSlotsN = 0;  // stored clips that did

// ----------------------------- sounds ---------------------------------------
// Short tones made in code, played on the onboard speaker. The amp is switched on
// only for the sound itself. Sounds play only from the main thread, never while recording.
static const float SOUND_LEVEL = 0.40f;      // 0..1 of full scale; raise for louder
static const bool SOUND_TEST_ON_BOOT = true; // play all four sounds after a flash or plug-in
// The speaker amp needs time to wake: sounds in its first ~100 ms came out quiet or not at all.
static const uint32_t AMP_WARM_MS = 200;
static uint32_t g_ampOnAt = 0, g_railOnAt = 0; static bool g_ampOn = false;
static void ampOn()  { if (!g_ampOn) { digitalWrite(AMP_EN, HIGH); g_ampOn = true; g_ampOnAt = millis(); } }
static void ampOff() { digitalWrite(AMP_EN, LOW); g_ampOn = false; }
static void audioUp() {
  if (g_audioReady) return;
  if (!g_railOnAt) { board_div.POWEER_Audio_ON(); g_railOnAt = millis(); delay(20); }
  audio_bsp_init();
  audio_play_init();
  pinMode(AMP_EN, OUTPUT); digitalWrite(AMP_EN, g_ampOn ? HIGH : LOW);   // codec open turns the amp on; keep our state
  g_audioReady = true;
}
// Play notes and return once they have really left the speaker. The amp is off again after.
static bool ampWarm() { return g_ampOn && millis() - max(g_ampOnAt, g_railOnAt) >= AMP_WARM_MS; }
static void writeNotes(const Note* notes, int n, int tailBufs) {
  audioUp();
  ampOn();
  while (!ampWarm()) delay(2);               // let the amp finish waking
  const int FR = 256;                        // frames per write
  static int16_t buf[FR * 2];
  memset(buf, 0, sizeof(buf));
  for (int i = 0; i < 2; i++) audio_speaker_write(buf, sizeof(buf));   // 32 ms lead-in silence
  float phase = 0;
  for (int k = 0; k < n; k++) {
    int total = (int)notes[k].ms * SAMPLE_RATE / 1000;
    int attack = SAMPLE_RATE / 200, release = total / 3;   // 5 ms in, soft tail
    for (int done = 0; done < total; ) {
      int f = min(FR, total - done);
      for (int i = 0; i < f; i++, done++) {
        int16_t v = 0;
        if (notes[k].hz) {
          float env = 1.0f;
          if (done < attack) env = (float)done / attack;
          else if (done > total - release) env = (float)(total - done) / release;
          float hz = notes[k].hz + (float)(notes[k].hz2 - notes[k].hz) * done / total;   // sweep
          v = (int16_t)(sinf(phase) * env * SOUND_LEVEL * 32767.0f);
          phase += 2.0f * PI * hz / SAMPLE_RATE; if (phase > 2.0f * PI) phase -= 2.0f * PI;
        }
        buf[i * 2] = v; buf[i * 2 + 1] = v;
      }
      audio_speaker_write(buf, f * 4);
    }
  }
  memset(buf, 0, sizeof(buf));               // push the sound out with real silence (I2S holds ~90 ms)
  for (int i = 0; i < tailBufs; i++) audio_speaker_write(buf, sizeof(buf));
}
static void playNotes(const Note* notes, int n) {
  writeNotes(notes, n, 8);                   // 128 ms of silence pushes the whole sound out
  delay(20);
  ampOff();
}
static const Note SND_START[] = { {1200, 2000, 110} };                       // one rising chirp: recording
static const Note SND_STOP[]  = { {2000, 1200, 110} };                       // one falling chirp: stopped
static const Note SND_SENT[]  = { {1568, 1568, 90}, {0, 0, 70}, {2093, 2093, 90} };   // two chirps up: sent
static const Note SND_FAIL[]  = { {1568, 1568, 90}, {0, 0, 70}, {1047, 1047, 90} };   // two chirps down: failed

static void ledBlink(int n, int onMs, int offMs) {   // LED is active LOW
  for (int i = 0; i < n; i++) { digitalWrite(LED_PIN, LOW); delay(onMs); digitalWrite(LED_PIN, HIGH); delay(offMs); }
}

// LiPo resting-voltage curve, 5% steps from 100% (4.20 V) down to 0% (3.27 V).
// A straight line from 3.3 to 4.2 V read low for most of the battery's life.
static int batteryPct() {
  uint32_t mv = 0;
  for (int i = 0; i < 8; i++) mv += analogReadMilliVolts(4);   // GPIO4 BATT_ADC
  mv = mv / 8 * 2;                                              // divider x2
  static const uint16_t V[21] = {4200,4150,4110,4080,4020,3980,3950,3910,3870,3850,
                                 3840,3820,3800,3790,3770,3750,3730,3710,3690,3610,3270};
  if (mv >= V[0]) return 100;
  for (int i = 0; i < 20; i++) {
    if (mv >= V[i + 1]) return 100 - 5 * i - (int)(5L * (V[i] - mv) / (V[i] - V[i + 1]));
  }
  return 0;
}
static void drawBattery() {
  int pct = batteryPct();
  int x = 166, y = 6, w = 26, h = 12;
  display.drawRect(x, y, w, h, GxEPD_BLACK);
  display.fillRect(x + w, y + 3, 2, h - 6, GxEPD_BLACK);   // terminal nub
  int fill = (w - 4) * pct / 100;
  display.fillRect(x + 2, y + 2, fill, h - 4, GxEPD_BLACK);
}
// Wi-Fi fan: a dot plus three arcs in a 90 degree fan. Lit arcs are 2 px thick;
// unlit arcs are a dotted 1 px line. Level 0 (no signal yet) drops the dot too.
// Always drawn, like the battery. Matches wifi_arcs_preview.png.
static void drawWifi() {
  const int x0 = 17, y0 = 19;
  const float radii[3] = {6, 10, 14};
  for (int yy = y0 - 16; yy <= y0; yy++) {
    for (int xx = x0 - 16; xx <= x0 + 16; xx++) {
      int dx = xx - x0, dy = y0 - yy;
      if (dy < 1 || abs(dx) > dy) continue;
      float r = sqrtf((float)(dx * dx + dy * dy));
      if (r <= 2.2f) { if (g_wifiLevel > 0) display.drawPixel(xx, yy, GxEPD_BLACK); continue; }
      for (int i = 0; i < 3; i++) {
        bool on = g_wifiLevel >= i + 2;
        float R = radii[i];
        if (on && r >= R - 1.3f && r < R + 0.9f) display.drawPixel(xx, yy, GxEPD_BLACK);
        else if (!on && fabsf(r - R) < 0.5f && ((xx + yy) % 2 == 0)) display.drawPixel(xx, yy, GxEPD_BLACK);
      }
    }
  }
}
// Up-arrow into a tray: an upload is in flight, or the last one failed (code shown beside it).
static void drawUnsent() {
  bool failed = g_unsentCode != 0 || g_storedClips > 0;
  if (!g_showPending && !failed) return;
  const int x = 36, y = 6;
  display.fillTriangle(x + 1, y + 4, x + 4, y, x + 5, y, GxEPD_BLACK);
  display.fillTriangle(x + 1, y + 4, x + 5, y, x + 8, y + 4, GxEPD_BLACK);
  display.fillRect(x + 4, y + 1, 2, 8, GxEPD_BLACK);
  display.drawFastVLine(x, y + 8, 4, GxEPD_BLACK);
  display.drawFastHLine(x, y + 11, 10, GxEPD_BLACK);
  display.drawFastVLine(x + 9, y + 8, 4, GxEPD_BLACK);
  if (failed && !g_showPending) {
    char t[24];
    if (g_storedClips > 0) snprintf(t, sizeof(t), "%d queued", g_storedClips);   // will retry
    else                   snprintf(t, sizeof(t), "E%d", g_unsentCode);         // lost (store full)
    display.setTextSize(1);
    display.setCursor(x + 14, y + 3);
    display.print(t);
  }
}
static void showState(const char* title, const char* sub, bool fast, const unsigned char* capy) {
  if (fast) display.setPartialWindow(0, 0, 200, 200);
  else      display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    drawBattery();
    drawWifi();
    drawUnsent();
    int16_t x1, y1; uint16_t tw, th, sw = 0, sh = 0;
    display.setTextSize(3);
    display.getTextBounds(title, 0, 0, &x1, &y1, &tw, &th);
    bool hasSub = sub && sub[0];
    if (hasSub) { display.setTextSize(2); display.getTextBounds(sub, 0, 0, &x1, &y1, &sw, &sh); }
    const int gapCapy = 10, gapSub = 8;
    int blockH = (capy ? CAPY_H + gapCapy : 0) + (int)th + (hasSub ? gapSub + (int)sh : 0);
    int y = (200 - blockH) / 2;
    if (y < 2) y = 2;
    if (capy) { display.drawBitmap((200 - CAPY_W) / 2, y, capy, CAPY_W, CAPY_H, GxEPD_BLACK); y += CAPY_H + gapCapy; }
    display.setTextSize(3);
    display.setCursor((200 - (int)tw) / 2, y);
    display.print(title);
    y += (int)th;
    if (hasSub) {
      y += gapSub;
      display.setTextSize(2);
      display.setCursor((200 - (int)sw) / 2, y);
      display.print(sub);
    }
  } while (display.nextPage());
}
static void drawHome(bool fast) { showState("CAPPY", "press to talk", fast, capy_ready); }

static void wavHeader(uint8_t* hdr, uint32_t dataBytes) {
  uint32_t rate = SAMPLE_RATE, byteRate = rate * 2;
  uint32_t riff = 36 + dataBytes;
  memcpy(hdr, "RIFF", 4);           memcpy(hdr + 4, &riff, 4);
  memcpy(hdr + 8, "WAVEfmt ", 8);
  uint32_t fmtLen = 16; uint16_t pcm = 1, ch = 1, bits = 16, blockAlign = 2;
  memcpy(hdr + 16, &fmtLen, 4);     memcpy(hdr + 20, &pcm, 2);  memcpy(hdr + 22, &ch, 2);
  memcpy(hdr + 24, &rate, 4);       memcpy(hdr + 28, &byteRate, 4);
  memcpy(hdr + 32, &blockAlign, 2); memcpy(hdr + 34, &bits, 2);
  memcpy(hdr + 36, "data", 4);      memcpy(hdr + 40, &dataBytes, 4);
}

static uint8_t* recordWav(size_t& outLen) {
  // Toggle recording: the press that started it must be let go; the NEXT press stops it.
  // Hard cap at MAX_SECONDS so a forgotten session can't run the battery down.
  const int MAX_SECONDS = 45;
  const size_t maxMonoBytes = (size_t)MAX_SECONDS * SAMPLE_RATE * 2;
  const size_t cap = 44 + maxMonoBytes;
  uint8_t* buf = (uint8_t*)ps_malloc(cap);
  if (!buf) { Serial.println("[rec] no PSRAM"); return nullptr; }
  const int STEREO_CHUNK = 8192;
  int16_t* stereo = (int16_t*)malloc(STEREO_CHUNK);
  if (!stereo) { free(buf); return nullptr; }
  int16_t* mono = (int16_t*)(buf + 44);
  size_t got = 0; const size_t maxWant = maxMonoBytes / 2;

  bool released = (digitalRead(0) == HIGH);   // start-press already let go?
  uint32_t t0 = millis();
  const uint32_t MIN_MS = 400;                // ignore a stop in the first moment

  // Honest start: the chirp plays only after the mic has delivered audio.
  audio_playback_read(stereo, 1024);          // 16 ms of audio: the mic is live
  while (!ampWarm()) audio_playback_read(stereo, 1024);   // amp still waking: keep the mic flowing
  writeNotes(SND_START, 1, 4);                // chirp: recording
  audio_playback_read(stereo, STEREO_CHUNK);  // 128 ms while the chirp plays out: dropped
  ampOff();                                   // amp off while recording

  int chunk = 0; bool ledOn = true;
  digitalWrite(LED_PIN, LOW);                 // recording: LED blinks ~2x a second
  while (got < maxWant) {
    audio_playback_read(stereo, STEREO_CHUNK);
    if ((++chunk & 3) == 0) { ledOn = !ledOn; digitalWrite(LED_PIN, ledOn ? LOW : HIGH); }
    int frames = STEREO_CHUNK / 4;
    for (int i = 0; i < frames && got < maxWant; i++) mono[got++] = stereo[i * 2];
    int b = digitalRead(0);
    if (!released) {
      if (b == HIGH) released = true;         // wait for the start-press to let go
    } else if (b == LOW && millis() - t0 > MIN_MS) {
      delay(40);                              // debounce
      if (digitalRead(0) == LOW) break;       // second press -> stop
    }
  }
  free(stereo);
  digitalWrite(LED_PIN, HIGH);
  playNotes(SND_STOP, 1);                     // chirp: stopped (mic is done, so it isn't recorded)
  g_hitLimit = (got >= maxWant);
  size_t monoBytes = got * 2;
  wavHeader(buf, monoBytes);
  outLen = 44 + monoBytes;
  return buf;
}

// ----------------------------- upload (background task) ---------------------
static bool connectWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  if (!g_apsAdded) { for (auto& n : NETWORKS) wifiMulti.addAP(n.ssid, n.pass); g_apsAdded = true; }
  uint32_t t0 = millis();
  while (wifiMulti.run() != WL_CONNECTED && millis() - t0 < 20000) delay(300);
  bool ok = WiFi.status() == WL_CONNECTED;
  if (!ok) g_wifiLevel = 0;
  if (ok) {
    int r = WiFi.RSSI();
    g_wifiLevel = (r >= -55) ? 4 : (r >= -67) ? 3 : (r >= -78) ? 2 : 1;
  }
  return ok;
}
// Returns the HTTP status, or a negative HTTPClient error (-1 connect failed, -11 read timeout...).
static int postCapture(uint8_t* buf, size_t len) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, ENDPOINT)) return -90;
  http.setTimeout(30000);                 // Worker now replies before transcribing; this is upload headroom
  http.addHeader("Content-Type", "audio/wav");
  http.addHeader("X-Token", TOKEN);
  int code = http.POST(buf, len);
  Serial.printf("[post] HTTP %d  %s\n", code, code > 0 ? http.getString().c_str() : http.errorToString(code).c_str());
  http.end();
  return code;
}
static const int CODE_NO_WIFI = 99;       // shown as E99 on the home screen
static void uploadTask(void*) {
  Clip c;
  for (;;) {
    if (xQueueReceive(g_queue, &c, portMAX_DELAY) != pdTRUE) continue;
    int code = 0;
    for (int attempt = 0; attempt < 3; attempt++) {     // first try + 2 retries
      if (!connectWifi()) { code = CODE_NO_WIFI; break; } // no known network: don't spin
      code = postCapture(c.buf, c.len);
      if (code == 200) break;
      if (code > 0 && code != 500 && code != 502 && code != 503) break;  // 4xx won't fix itself
      WiFi.disconnect(); delay(1500);                     // drop a bad link and reconnect
    }
    if (code == 200) {
      free(c.buf);
      if (c.slot >= 0) { portENTER_CRITICAL(&g_mux); g_sentSlots[g_sentSlotsN++] = c.slot; portEXIT_CRITICAL(&g_mux); }
    } else if (c.slot >= 0) {
      free(c.buf);                                      // still safe in flash; try again next time
    } else {
      bool kept = false;
      portENTER_CRITICAL(&g_mux);
      if (g_failedN < 8) { g_failed[g_failedN++] = c; kept = true; }
      portEXIT_CRITICAL(&g_mux);
      if (!kept) free(c.buf);
    }
    g_lastCode = code;
    if (code == 200) g_okCount++; else g_failCount++;
    g_pending--;
  }
}

// ----------------------------- power ----------------------------------------
static void releaseHolds() {
  gpio_set_level((gpio_num_t)AUDIO_PWR, 1);   // keep audio off as the hold lets go
  gpio_set_level((gpio_num_t)LED_PIN, 1);
  gpio_hold_dis((gpio_num_t)EPD_PWR);
  gpio_hold_dis((gpio_num_t)AUDIO_PWR);
  gpio_hold_dis((gpio_num_t)LED_PIN);
  gpio_hold_dis((gpio_num_t)AMP_EN);
  pinMode(AMP_EN, OUTPUT); digitalWrite(AMP_EN, LOW);
  pinMode(EPD_PWR, OUTPUT);
  pinMode(AUDIO_PWR, OUTPUT);
}
// Battery fix: cut the e-paper and audio rails and hold them OFF through deep sleep.
// Before this, both rails stayed powered (or floated) all night.
// Plugged into a computer, Cappy stays awake instead of deep sleeping, so the
// Arduino IDE can reset it and flash it with no button routine. A press restarts
// the chip straight into that action. On battery or a wall charger nothing changes.
RTC_NOINIT_ATTR static uint32_t g_usbWake;   // survives esp_restart()
static const uint32_t USB_WAKE_GEAR = 0xCA990001, USB_WAKE_PWR = 0xCA990002;
// A computer sends a USB start-of-frame every 1 ms, which moves this counter.
// A wall charger sends none. (The core's isPlugged() never saw the Mac.)
static bool usbHost() {
  uint32_t a = USB_SERIAL_JTAG.fram_num.sof_frame_index;
  delay(5);
  return USB_SERIAL_JTAG.fram_num.sof_frame_index != a;
}
static void usbIdle() {
  uint32_t t0 = millis(); bool seen = false;
  while (millis() - t0 < 300) { if (usbHost()) { seen = true; break; } delay(10); }
  if (!seen) return;                          // no computer: deep sleep as usual
  while (digitalRead(BOOT_BTN) == LOW || digitalRead(PWR_BTN) == LOW) delay(20);   // let go first
  uint32_t lostAt = 0;
  for (;;) {
    if (usbHost()) lostAt = 0;
    else if (!lostAt) lostAt = millis();
    else if (millis() - lostAt > 1000) return; // unplugged: deep sleep
    if (digitalRead(BOOT_BTN) == LOW) { delay(40); if (digitalRead(BOOT_BTN) == LOW) { g_usbWake = USB_WAKE_GEAR; esp_restart(); } }
    if (digitalRead(PWR_BTN)  == LOW) { delay(40); if (digitalRead(PWR_BTN)  == LOW) { g_usbWake = USB_WAKE_PWR;  esp_restart(); } }
    delay(20);
  }
}
static void goToSleep() {
  if (WiFi.getMode() != WIFI_OFF) { WiFi.disconnect(true); WiFi.mode(WIFI_OFF); }
  digitalWrite(LED_PIN, HIGH);
  pinMode(AMP_EN, OUTPUT); digitalWrite(AMP_EN, LOW);   // speaker amp held off in sleep (was floating)
  board_div.POWEER_Audio_OFF();
  board_div.POWEER_EPD_OFF();
  g_audioReady = false; g_railOnAt = 0; g_ampOn = false;
  usbIdle();                                  // returns only when not plugged into a computer
  gpio_hold_en((gpio_num_t)EPD_PWR);
  gpio_hold_en((gpio_num_t)AUDIO_PWR);
  gpio_hold_en((gpio_num_t)LED_PIN);
  gpio_hold_en((gpio_num_t)AMP_EN);
  gpio_hold_en((gpio_num_t)VBAT_PWR);
  gpio_deep_sleep_hold_en();
  // Wake on either button (both active-low): gear = capture, power = off-check.
  rtc_gpio_pullup_en(BOOT_BTN);  rtc_gpio_pulldown_dis(BOOT_BTN);
  rtc_gpio_pullup_en(PWR_BTN);   rtc_gpio_pulldown_dis(PWR_BTN);
  esp_sleep_enable_ext1_wakeup((1ULL << BOOT_BTN) | (1ULL << PWR_BTN), ESP_EXT1_WAKEUP_ANY_LOW);
  esp_deep_sleep_start();
}

static void displayOn() {
  g_displayReady = true;
  board_div.POWEER_EPD_ON();
  delay(10);
  SPI.begin(EPD_SCLK, -1, EPD_MOSI, EPD_CS);
  display.init(115200, true, 2, false);
  display.setRotation(0);
}

static void powerOff() {
  digitalWrite(LED_PIN, HIGH);
  displayOn();
  showState("OFF", "", false, capy_sleep); // sleeping Cappy stays on the e-paper while off
  display.hibernate();
  gpio_hold_dis((gpio_num_t)VBAT_PWR);
  board_div.VBAT_POWER_OFF();             // release battery latch -> off (when on battery)
  delay(200);
  goToSleep();                            // if still powered over USB, just sleep
}

// ----------------------------- capture --------------------------------------
// Record one clip, flash CAPTURED, and hand it to the upload task. Returns false on a mic/memory error.
// The RECORDING screen draws on core 0 while the mic starts on core 1, so the
// e-paper refresh (about half a second) doesn't delay recording.
static volatile bool g_drawBusy = false;
static void drawRecordingTask(void*) {
  if (!g_displayReady) displayOn();
  showState("RECORDING", "press to stop", true, capy_recording);
  g_drawBusy = false;
  vTaskDelete(nullptr);
}
static void waitDraw() { while (g_drawBusy) delay(5); }
static bool captureOnce() {
  digitalWrite(LED_PIN, LOW);                 // LED on at once; screen follows
  if (!g_railOnAt) { board_div.POWEER_Audio_ON(); g_railOnAt = millis(); }
  ampOn();                                    // amp warms up while the codec starts
  g_drawBusy = true;
  if (xTaskCreatePinnedToCore(drawRecordingTask, "draw", 8192, nullptr, 1, nullptr, 0) != pdPASS) {
    g_drawBusy = false;
    if (!g_displayReady) displayOn();
    showState("RECORDING", "press to stop", true, capy_recording);
  }
  audioUp();
  size_t len = 0;
  uint8_t* wav = recordWav(len);              // chirps once the mic is live
  digitalWrite(LED_PIN, HIGH);
  waitDraw();
  if (!wav) {
    showState("MIC ERROR", "", false, capy_failed);
    ledBlink(2, 450, 300);
    return false;
  }
  if (g_hitLimit) { showState("TIME LIMIT", "45s max", true, capy_recording); delay(1200); }
  Clip c = { wav, len, -1 };
  g_pending++;
  g_showPending = true;
  if (xQueueSend(g_queue, &c, 0) != pdTRUE) { free(wav); g_pending--; g_failCount++; g_lastCode = 98; }
  showState("CAPTURED", "", true, capy_sent);      // happy Cappy + check
  delay(700);
  return true;
}


static void startUploader() {
  g_queue = xQueueCreate(8, sizeof(Clip));
  xTaskCreatePinnedToCore(uploadTask, "upload", 16384, nullptr, 1, nullptr, 0);
}
static void enqueueStored() {
  for (int i = 0; i < SLOT_COUNT; i++) {
    size_t len = 0; uint8_t* b = loadClip(i, len);
    if (!b) continue;
    Clip c = { b, len, i };
    g_pending++; g_showPending = true;
    if (xQueueSend(g_queue, &c, 0) != pdTRUE) { free(b); g_pending--; }
  }
}
// Stay awake while anything uploads, then save failures to flash, redraw home, sleep.
static void runBackground() {
  // Stay awake while anything is uploading. A gear press now starts another capture,
  // which queues behind the first.
  int seenOk = 0, seenFail = 0;
  while (true) {
    if (digitalRead(BOOT_BTN) == LOW) {
      delay(40);
      if (digitalRead(BOOT_BTN) == LOW) { captureOnce(); drawHome(true); }
    }
    int ok = g_okCount, fail = g_failCount;
    if (ok != seenOk || fail != seenFail) {
      if (fail != seenFail) { g_unsentCode = g_lastCode < 0 ? -g_lastCode : g_lastCode; playNotes(SND_FAIL, 3); ledBlink(2, 450, 300); }
      else                  { playNotes(SND_SENT, 3); ledBlink(1, 400, 0); }   // sent: two chirps up + one brief flash
      seenOk = ok; seenFail = fail;
    }
    if (g_pending <= 0) break;
    // working in the background: short pulse once a second
    digitalWrite(LED_PIN, (millis() % 1000) < 40 ? LOW : HIGH);
    delay(20);
  }
  // Flash work, now that nothing is recording: drop sent clips, keep failed ones.
  for (int i = 0; i < g_sentSlotsN; i++) clearSlot(g_sentSlots[i]);
  bool lost = false;
  for (int i = 0; i < g_failedN; i++) { if (!storeClip(g_failed[i].buf, g_failed[i].len)) lost = true; free(g_failed[i].buf); }
  g_storedClips = storedCount();
  if (lost) g_unsentCode = 97;                         // E97: store full, a clip was lost
  else if (seenFail == 0 && g_storedClips == 0) g_unsentCode = 0;
  digitalWrite(LED_PIN, HIGH);             // idle: no light
  g_showPending = false;
  drawHome(false);                         // full refresh: this is the screen that stays up
  display.hibernate();
  goToSleep();
}

void setup() {
  setCpuFrequencyMhz(80);                  // battery: 80 MHz is enough for audio, Wi-Fi and the display
  Serial.begin(115200);
  delay(100);
  releaseHolds();
  pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, HIGH);
  pinMode(BOOT_BTN, INPUT_PULLUP);
  pinMode(PWR_BTN,  INPUT_PULLUP);
  board_div.POWEER_Audio_OFF();            // audio only powers up when recording
  board_div.VBAT_POWER_ON();
  gpio_hold_en((gpio_num_t)VBAT_PWR);

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  uint64_t st = (cause == ESP_SLEEP_WAKEUP_EXT1) ? esp_sleep_get_ext1_wakeup_status() : 0;
  bool gearWoke = st & (1ULL << BOOT_BTN);
  bool pwrWoke  = st & (1ULL << PWR_BTN);
  bool usbWoke = (esp_reset_reason() == ESP_RST_SW) && (g_usbWake == USB_WAKE_GEAR || g_usbWake == USB_WAKE_PWR);
  if (usbWoke) { gearWoke = (g_usbWake == USB_WAKE_GEAR); pwrWoke = !gearWoke; }
  g_usbWake = 0;
  if (gearWoke) digitalWrite(LED_PIN, LOW);  // instant feedback: LED on the moment we wake for a capture

  if (cause != ESP_SLEEP_WAKEUP_EXT1 && !usbWoke) {
    // Fresh power-on (after flashing or plugging in): show the home screen, then sleep.
    g_storedClips = storedCount();
    displayOn();
    drawHome(false);
    display.hibernate();
    if (SOUND_TEST_ON_BOOT) {               // start, stop, sent, failed: proves the speaker in one go
      playNotes(SND_START, 1); delay(500);
      playNotes(SND_STOP, 1);  delay(500);
      playNotes(SND_SENT, 3);  delay(500);
      playNotes(SND_FAIL, 3);
    }
    goToSleep();
  }

  if (pwrWoke && !gearWoke) {
    // Power button woke us: hold ~1.2s to power off; a quick tap just goes back to sleep.
    uint32_t t0 = millis(); bool held = true;
    while (millis() - t0 < 1200) { if (digitalRead(PWR_BTN) == HIGH) { held = false; break; } delay(20); }
    if (held) powerOff();                  // does not return on battery
    if (g_storedClips <= 0) goToSleep();
    // A quick tap with clips waiting: send them now.
    displayOn();
    startUploader();
    enqueueStored();
    drawHome(true);
    runBackground();                       // does not return
  }

  // Gear woke us -> capture, then send in the background with the home screen up.
  // The display comes up inside captureOnce, alongside the mic.
  startUploader();
  captureOnce();
  enqueueStored();                         // anything left from earlier goes out too
  drawHome(true);
  runBackground();                         // does not return
}

void loop() {}
