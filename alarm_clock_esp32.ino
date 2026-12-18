#include <Arduino.h>
#include <ctype.h>
#include <math.h>
#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>
#include <sys/time.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <DHT.h>
#include <pcf8563.h>
#include "melodies/melodies_registry.h"

// ---------------- Hardware ----------------
#define SCREEN_WIDTH    128
#define SCREEN_HEIGHT   64
#define OLED_ADDR       0x3C
#define I2C_SDA         21
#define I2C_SCL         22

#define DHT_PIN         4
#define DHT_TYPE        DHT22
#define BUZZER_PIN      26

//5 push buttons (all connected to GND using INPUT_PULLUP)
#define BTN_VIEW_PIN    33  // RTC wake: displays time/humidity every 10 seconds
#define BTN_ALARM_PIN   32  // RTC wake: turns off alarm / toggles ON-OFF
#define BTN_MENU_PIN    27  // Enters/exits alarm setting mode
#define BTN_PLUS_PIN    14  // Increase hour/minute
#define BTN_OK_PIN      13  // Change field and save to RTC RAM

// ---------------- Network and time zone ----------------
const char* WIFI_SSID = "yourWIFI";
const char* WIFI_PASS = "your_PASS";
const char* TZ_FALLBACK_POSIX = "<-03>3"; // Code-based support (e.g., mainland Chile)

// ---------------- Objects ----------------
PCF8563_Class rtc;
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
DHT dht(DHT_PIN, DHT_TYPE);

// ---------------- State in RAM RTC (without writing to Flash) ----------------
RTC_DATA_ATTR int alarmHour = 7;
RTC_DATA_ATTR int alarmMinute = 0;
RTC_DATA_ATTR bool alarmEnabled = true;
RTC_DATA_ATTR int lastAlarmDay = -1;
RTC_DATA_ATTR int lastSyncDay = -1;
RTC_DATA_ATTR long fallbackOffsetSec = -3L * 3600L;

RTC_DATA_ATTR float lastTemp = NAN;
RTC_DATA_ATTR float lastHum = NAN;
RTC_DATA_ATTR uint32_t wakeCount = 0;

struct DhtJob {
  DHT* sensor;
  volatile bool done;
};

// ---------------- RTC <-> System Synchronization ----------------
void writeSystemTimeToRtc() {
  struct tm ti;
  if (!getLocalTime(&ti, 200)) return;
  rtc.setDateTime(
    ti.tm_year + 1900,
    ti.tm_mon + 1,
    ti.tm_mday,
    ti.tm_hour,
    ti.tm_min,
    ti.tm_sec
  );
}

bool syncSystemTimeFromRtc() {
  RTC_Date dt = rtc.getDateTime();
  if (dt.year < 2024) return false;
  struct tm ti = {};
  ti.tm_year = dt.year - 1900;
  ti.tm_mon  = dt.month - 1;
  ti.tm_mday = dt.day;
  ti.tm_hour = dt.hour;
  ti.tm_min  = dt.minute;
  ti.tm_sec  = dt.second;
  time_t epoch = mktime(&ti);
  struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
  settimeofday(&tv, nullptr);
  return true;
}

// ---------------- Alarm RTTTL (30 s or button) ----------------
static int rtttlNoteFreq(char note, int octave, bool sharp) {
  int semitone = 0;
  switch (note) {
    case 'c': semitone = 0;  break;
    case 'd': semitone = 2;  break;
    case 'e': semitone = 4;  break;
    case 'f': semitone = 5;  break;
    case 'g': semitone = 7;  break;
    case 'a': semitone = 9;  break;
    case 'b':
    case 'h': semitone = 11; break;
    default:  return 0;
  }
  if (sharp) semitone++;
  int midi = (octave + 1) * 12 + semitone;
  // A4 = 440 Hz (MIDI 69)
  double freq = 440.0 * pow(2.0, (midi - 69) / 12.0);
  return static_cast<int>(freq + 0.5);
}

static bool playRtttlOnce(const char* p, uint8_t buzzerPin, int stopPin, unsigned long deadlineMs) {
  if (!p || !*p) return false;

  int defaultDur = 4;
  int defaultOct = 6;
  int bpm = 63;

  // Nombre
  while (*p && *p != ':') p++;
  if (*p == ':') p++;

  // Cabecera: d=...,o=...,b=...
  while (*p && *p != ':') {
    while (*p == ' ' || *p == ',') p++;
    if (*p == 'd' && *(p + 1) == '=') {
      p += 2;
      int v = 0;
      while (isdigit(*p)) { v = v * 10 + (*p - '0'); p++; }
      if (v > 0) defaultDur = v;
    } else if (*p == 'o' && *(p + 1) == '=') {
      p += 2;
      int v = 0;
      while (isdigit(*p)) { v = v * 10 + (*p - '0'); p++; }
      if (v >= 3 && v <= 8) defaultOct = v;
    } else if (*p == 'b' && *(p + 1) == '=') {
      p += 2;
      int v = 0;
      while (isdigit(*p)) { v = v * 10 + (*p - '0'); p++; }
      if (v > 0) bpm = v;
    } else {
      p++;
    }
  }
  if (*p == ':') p++;

  unsigned long wholenote = (60UL * 1000UL * 4UL) / static_cast<unsigned long>(bpm);

  // Notas
  while (*p) {
    if (millis() >= deadlineMs || digitalRead(stopPin) == LOW) {
      noTone(buzzerPin);
      return true;
    }
    while (*p == ',' || *p == ' ') p++;
    if (!*p) break;

    int num = 0;
    while (isdigit(*p)) { num = num * 10 + (*p - '0'); p++; }
    unsigned long duration = (num > 0) ? (wholenote / static_cast<unsigned long>(num))
                                       : (wholenote / static_cast<unsigned long>(defaultDur));

    char note = tolower(*p);
    if (*p) p++;

    bool sharp = false;
    if (*p == '#') { sharp = true; p++; }

    if (*p == '.') {
      duration = (duration * 3UL) / 2UL;
      p++;
    }

    int scale = defaultOct;
    if (isdigit(*p)) {
      scale = *p - '0';
      p++;
    }

    if (*p == '.') {
      duration = (duration * 3UL) / 2UL;
      p++;
    }

    int freq = (note == 'p') ? 0 : rtttlNoteFreq(note, scale, sharp);
    if (freq > 0) {
      tone(buzzerPin, freq);
    } else {
      noTone(buzzerPin);
    }

    unsigned long noteEnd = millis() + duration;
    while (millis() < noteEnd) {
      if (millis() >= deadlineMs || digitalRead(stopPin) == LOW) {
        noTone(buzzerPin);
        return true;
      }
      delay(10);
    }
    noTone(buzzerPin);

    while (*p && *p != ',') p++;
  }

  noTone(buzzerPin);
  return false;
}

void playRandomMelody30s(uint8_t buzzerPin, int stopPin) {
  if (MELODY_COUNT == 0) return;

  size_t idx = static_cast<size_t>(random(0, static_cast<long>(MELODY_COUNT)));
  const char* rtttl = MELODY_REGISTRY[idx].rtttl;
  unsigned long deadline = millis() + 30000UL;

  while (millis() < deadline) {
    if (digitalRead(stopPin) == LOW) break;
    bool stopped = playRtttlOnce(rtttl, buzzerPin, stopPin, deadline);
    if (stopped) break;
    delay(120);
  }
  noTone(buzzerPin);
}

// ---------------- Wi-Fi, NTP with retries and IP timezone ----------------
bool tryNtpOnce() {
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000UL) {
    delay(200);
  }
  if (WiFi.status() != WL_CONNECTED) return false;

  configTime(fallbackOffsetSec, 0, "pool.ntp.org", "time.nist.gov");
  struct tm ti;
  if (!getLocalTime(&ti, 5000)) return false;

  writeSystemTimeToRtc();
  return true;
}

bool syncNtpWithRetries() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  if (tryNtpOnce()) return true;
  delay(60000UL);                  if (tryNtpOnce()) return true; // 1 min
  delay(60000UL);                  if (tryNtpOnce()) return true; // 1 min
  for (int i = 0; i < 5; i++) {
    delay(5UL * 60000UL);                                        // 5 times every 5 minutes
    if (tryNtpOnce()) return true;
  }
  for (int i = 0; i < 10; i++) {
    delay(30UL * 60000UL);                                       // 10x times every  30 minutes
    if (tryNtpOnce()) return true;
  }
  return false;
}

void updateTimezoneByIpWithRetry() {
  if (WiFi.status() != WL_CONNECTED) return;

  for (int attempt = 0; attempt < 3; attempt++) {
    HTTPClient http;
    http.setTimeout(4000);
    if (http.begin("http://worldtimeapi.org/api/ip")) {
      int code = http.GET();
      if (code == 200) {
        String payload = http.getString();
        int idx = payload.indexOf("\"raw_offset\":");
        if (idx >= 0) {
          fallbackOffsetSec = payload.substring(idx + 13).toInt();
          configTime(fallbackOffsetSec, 0, "pool.ntp.org", "time.nist.gov");
          struct tm ti;
          if (getLocalTime(&ti, 3000)) {
            writeSystemTimeToRtc();
          }
          http.end();
          return;
        }
      }
      http.end();
    }
    delay(2000);
  }
}

void turnOffWifi() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

// ---------------- DHT22 on core 0 ----------------
void dhtTask(void* param) {
  DhtJob* job = static_cast<DhtJob*>(param);
  float h = job->sensor->readHumidity();
  float t = job->sensor->readTemperature();
  if (!isnan(h) && !isnan(t)) {
    lastHum = h;
    lastTemp = t;
  }
  job->done = true;
  vTaskDelete(nullptr);
}

// ---------------- On-demand OLED display (10 s) ----------------
void showClockAndHumidity10s() {
  RTC_Date now = rtc.getDateTime();

  display.ssd1306_command(SSD1306_DISPLAYON);
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(2);
  display.setCursor(0, 0);
  display.printf("%02d:%02d:%02d", now.hour, now.minute, now.second);
  display.setTextSize(1);
  display.setCursor(0, 32);
  if (!isnan(lastHum)) display.printf("Hum: %.1f%%  T: %.1fC", lastHum, lastTemp);
  else display.print("Leyendo DHT22...");
  display.setCursor(0, 50);
  display.printf("Alm %02d:%02d [%s]", alarmHour, alarmMinute, alarmEnabled ? "ON" : "OFF");
  display.display();

  DhtJob job{ &dht, false };
  if ((wakeCount % 2) == 1) {
    dht.begin();
    xTaskCreatePinnedToCore(dhtTask, "dht", 3072, &job, 1, nullptr, 0);
  } else {
    job.done = true;
  }

  unsigned long start = millis();
  while (millis() - start < 10000UL) {
    now = rtc.getDateTime();
    display.clearDisplay();
    display.setTextSize(2);
    display.setCursor(0, 0);
    display.printf("%02d:%02d:%02d", now.hour, now.minute, now.second);

    display.setTextSize(1);
    display.setCursor(0, 32);
    if (!isnan(lastHum)) display.printf("Hum: %.1f%%  T: %.1fC", lastHum, lastTemp);
    else display.print(job.done ? "DHT22 sin dato" : "Midiento...");

    display.setCursor(0, 50);
    display.printf("Alm %02d:%02d [%s]", alarmHour, alarmMinute, alarmEnabled ? "ON" : "OFF");
    display.display();
    delay(250);
  }

  display.ssd1306_command(SSD1306_DISPLAYOFF);
}

// ---------------- Alarm menu in RAM ----------------
void configureAlarmMenu() {
  int field = 0; // 0 = hour, 1 = minute
  int tempHour = alarmHour;
  int tempMin = alarmMinute;
  unsigned long lastActivity = millis();

  display.ssd1306_command(SSD1306_DISPLAYON);
  while (digitalRead(BTN_MENU_PIN) == LOW) delay(20);

  while (millis() - lastActivity < 20000UL) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.print("AJUSTAR ALARMA (RAM)");

    display.setTextSize(2);
    display.setCursor(0, 22);
    if (field == 0) display.printf("[%02d]:%02d", tempHour, tempMin);
    else            display.printf(" %02d:[%02d]", tempHour, tempMin);

    display.setTextSize(1);
    display.setCursor(0, 52);
    display.print("+ :Subir  OK:Sig/Save");
    display.display();

    if (digitalRead(BTN_PLUS_PIN) == LOW) {
      if (field == 0) tempHour = (tempHour + 1) % 24;
      else            tempMin  = (tempMin + 1) % 60;
      lastActivity = millis();
      delay(180);
    }

    if (digitalRead(BTN_OK_PIN) == LOW) {
      lastActivity = millis();
      delay(180);
      if (field == 0) {
        field = 1;
      } else {
        alarmHour = tempHour;
        alarmMinute = tempMin;
        alarmEnabled = true;
        break;
      }
    }

    if (digitalRead(BTN_MENU_PIN) == LOW) {
      delay(180);
      break;
    }
    delay(40);
  }

  display.ssd1306_command(SSD1306_DISPLAYOFF);
}

// ---------------- Deep Sleep ----------------
void goToDeepSleep() {
  uint64_t mask = (1ULL << BTN_VIEW_PIN) | (1ULL << BTN_ALARM_PIN);
  esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ALL_LOW);
  esp_deep_sleep_start();
}

void setup() {
  pinMode(BTN_VIEW_PIN, INPUT_PULLUP);
  pinMode(BTN_ALARM_PIN, INPUT_PULLUP);
  pinMode(BTN_MENU_PIN, INPUT_PULLUP);
  pinMode(BTN_PLUS_PIN, INPUT_PULLUP);
  pinMode(BTN_OK_PIN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  noTone(BUZZER_PIN);

  randomSeed(esp_random());
  setenv("TZ", TZ_FALLBACK_POSIX, 1);
  tzset();

  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(400000);
  rtc.begin(Wire);
  syncSystemTimeFromRtc();

  display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  display.ssd1306_command(SSD1306_DISPLAYOFF);

  wakeCount++;

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  if (cause == ESP_SLEEP_WAKEUP_EXT1) {
    uint64_t wakePins = esp_sleep_get_ext1_wakeup_status();
    if (wakePins & (1ULL << BTN_ALARM_PIN)) {
      alarmEnabled = !alarmEnabled;
    }
    if (wakePins & (1ULL << BTN_VIEW_PIN)) {
      showClockAndHumidity10s();
    }
  }

  if (digitalRead(BTN_MENU_PIN) == LOW) {
    configureAlarmMenu();
  }

  RTC_Date now = rtc.getDateTime();

  // Daily synchronization at 00:02 with retries
  if (now.hour == 0 && now.minute == 2 && now.day != lastSyncDay) {
    if (syncNtpWithRetries()) {
      updateTimezoneByIpWithRetry();
      lastSyncDay = now.day;
    }
    turnOffWifi();
  }

  // Morning alarm (30 s or until BTN_ALARM_PIN is pressed)
  if (alarmEnabled && now.hour == alarmHour && now.minute == alarmMinute && now.day != lastAlarmDay) {
    lastAlarmDay = now.day;
    playRandomMelody30s(BUZZER_PIN, BTN_ALARM_PIN);
  }

  goToDeepSleep();
}

void loop() {}