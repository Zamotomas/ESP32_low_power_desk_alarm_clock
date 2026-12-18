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

// 5 push buttons (all wired to GND with INPUT_PULLUP)
#define BTN_VIEW_PIN    33  // RTC wake: show time/humidity for 10 s
#define BTN_ALARM_PIN   32  // RTC wake: stop alarm / toggle ON-OFF
#define BTN_MENU_PIN    27  // Enter/exit alarm editor
#define BTN_PLUS_PIN    14  // Increment hour/minute
#define BTN_OK_PIN      13  // Advance field and save to RTC RAM

// ---------------- Network & Time Zone ----------------
const char* WIFI_SSID = "yourWIFI";
const char* WIFI_PASS = "your_PASS";
const char* TZ_FALLBACK_POSIX = "<-03>3"; // Fallback rule (e.g., continental Chile)

// ---------------- Objects ----------------
PCF8563_Class rtc;
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
DHT dht(DHT_PIN, DHT_TYPE);

// ---------------- Persistent RTC RAM State (No Flash Writes) ----------------
RTC_DATA_ATTR int alarmHour = 7;
RTC_DATA_ATTR int alarmMinute = 0;
RTC_DATA_ATTR bool alarmEnabled = true;
RTC_DATA_ATTR long lastAlarmKey = -1;
RTC_DATA_ATTR long lastSyncKey = -1;
RTC_DATA_ATTR long fallbackOffsetSec = -3L * 3600L;

// Non-blocking NTP retry schedule state
RTC_DATA_ATTR bool syncRetryActive = false;
RTC_DATA_ATTR int syncRetryStage = 0;      // 0: 2x 1min, 1: 5x 5min, 2: 10x 30min
RTC_DATA_ATTR int syncRetryRemaining = 0;
RTC_DATA_ATTR time_t nextSyncRetryEpoch = 0;

RTC_DATA_ATTR float lastTemp = NAN;
RTC_DATA_ATTR float lastHum = NAN;
RTC_DATA_ATTR uint32_t wakeCount = 0;

struct DhtJob {
  DHT* sensor;
  volatile bool done;
};

// ---------------- Time Helpers ----------------
static long makeDayKey(const RTC_Date& dt) {
  static const int daysBeforeMonth[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  int m = (dt.month >= 1 && dt.month <= 12) ? (dt.month - 1) : 0;
  int doy = daysBeforeMonth[m] + dt.day;
  bool leap = ((dt.year % 4 == 0 && dt.year % 100 != 0) || (dt.year % 400 == 0));
  if (leap && dt.month > 2) doy += 1;
  return static_cast<long>(dt.year) * 1000L + doy;
}

static time_t rtcToEpoch(const RTC_Date& dt) {
  struct tm ti = {};
  ti.tm_year = dt.year - 1900;
  ti.tm_mon  = dt.month - 1;
  ti.tm_mday = dt.day;
  ti.tm_hour = dt.hour;
  ti.tm_min  = dt.minute;
  ti.tm_sec  = dt.second;
  return mktime(&ti);
}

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
  time_t epoch = rtcToEpoch(dt);
  struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
  settimeofday(&tv, nullptr);
  return true;
}

// ---------------- RTTTL Alarm Player (30 s or Button) ----------------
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
  double freq = 440.0 * pow(2.0, (midi - 69) / 12.0);
  return static_cast<int>(freq + 0.5);
}

static bool playRtttlOnce(const char* p, uint8_t buzzerPin, int stopPin, unsigned long deadlineMs) {
  if (!p || !*p) return false;

  int defaultDur = 4;
  int defaultOct = 6;
  int bpm = 63;

  while (*p && *p != ':') p++;
  if (*p == ':') p++;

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

    if (*p == '.') { duration = (duration * 3UL) / 2UL; p++; }

    int scale = defaultOct;
    if (isdigit(*p)) { scale = *p - '0'; p++; }

    if (*p == '.') { duration = (duration * 3UL) / 2UL; p++; }

    int freq = (note == 'p') ? 0 : rtttlNoteFreq(note, scale, sharp);
    if (freq > 0) tone(buzzerPin, freq);
    else          noTone(buzzerPin);

    unsigned long noteEnd = millis() + duration;
    while (millis() < noteEnd) {
      if (millis() >= deadlineMs || digitalRead(stopPin) == LOW) {
        noTone(buzzerPin);
        return true;
      }
      delay(10);
      yield();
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

// ---------------- Wi-Fi, NTP & IP Time Zone ----------------
void turnOffWifi() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

bool attemptNtpSyncOnce() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000UL) {
    delay(200);
    yield();
  }
  if (WiFi.status() != WL_CONNECTED) {
    turnOffWifi();
    return false;
  }

  configTime(fallbackOffsetSec, 0, "pool.ntp.org", "time.nist.gov");
  struct tm ti;
  bool ok = getLocalTime(&ti, 5000);
  if (ok) {
    writeSystemTimeToRtc();
  }
  return ok;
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
    delay(1500);
    yield();
  }
}

static void armNextRetrySchedule(time_t nowEpoch) {
  syncRetryActive = true;
  if (syncRetryStage == 0) {
    nextSyncRetryEpoch = nowEpoch + 60;
  } else if (syncRetryStage == 1) {
    nextSyncRetryEpoch = nowEpoch + 5 * 60;
  } else {
    nextSyncRetryEpoch = nowEpoch + 30 * 60;
  }
}

static void advanceRetryAfterFailure(time_t nowEpoch) {
  if (syncRetryRemaining > 1) {
    syncRetryRemaining--;
    armNextRetrySchedule(nowEpoch);
    return;
  }
  if (syncRetryStage == 0) {
    syncRetryStage = 1;
    syncRetryRemaining = 5;
    armNextRetrySchedule(nowEpoch);
  } else if (syncRetryStage == 1) {
    syncRetryStage = 2;
    syncRetryRemaining = 10;
    armNextRetrySchedule(nowEpoch);
  } else {
    syncRetryActive = false;
    syncRetryStage = 0;
    syncRetryRemaining = 0;
    nextSyncRetryEpoch = 0;
  }
}

void handleDailySync(const RTC_Date& now, time_t nowEpoch) {
  long dayKey = makeDayKey(now);

  if (now.hour == 0 && now.minute == 2 && dayKey != lastSyncKey && !syncRetryActive) {
    if (attemptNtpSyncOnce()) {
      updateTimezoneByIpWithRetry();
      lastSyncKey = dayKey;
      turnOffWifi();
      return;
    }
    syncRetryStage = 0;
    syncRetryRemaining = 2;
    armNextRetrySchedule(nowEpoch);
    return;
  }

  if (syncRetryActive && nowEpoch >= nextSyncRetryEpoch) {
    if (attemptNtpSyncOnce()) {
      updateTimezoneByIpWithRetry();
      lastSyncKey = dayKey;
      syncRetryActive = false;
      syncRetryStage = 0;
      syncRetryRemaining = 0;
      nextSyncRetryEpoch = 0;
      turnOffWifi();
      return;
    }
    advanceRetryAfterFailure(nowEpoch);
  }
}

// ---------------- DHT22 on Core 0 (Heap-Safe Job) ----------------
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

// ---------------- On-Demand OLED Display (10 s) ----------------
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
  else display.print("Reading DHT22...");
  display.setCursor(0, 50);
  display.printf("Alm %02d:%02d [%s]", alarmHour, alarmMinute, alarmEnabled ? "ON" : "OFF");
  display.display();

  DhtJob* job = new DhtJob{ &dht, false };
  bool taskCreated = false;
  if ((wakeCount % 2) == 1) {
    dht.begin();
    taskCreated = (xTaskCreatePinnedToCore(dhtTask, "dht", 3072, job, 1, nullptr, 0) == pdPASS);
  }
  if (!taskCreated) {
    job->done = true;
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
    else display.print(job->done ? "DHT22 no data" : "Measuring...");

    display.setCursor(0, 50);
    display.printf("Alm %02d:%02d [%s]", alarmHour, alarmMinute, alarmEnabled ? "ON" : "OFF");
    display.display();
    delay(250);
    yield();
  }

  if (job->done || !taskCreated) {
    delete job;
  }
  display.ssd1306_command(SSD1306_DISPLAYOFF);
}

// ---------------- RAM Alarm Menu ----------------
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
    display.print("SET ALARM (RAM)");

    display.setTextSize(2);
    display.setCursor(0, 22);
    if (field == 0) display.printf("[%02d]:%02d", tempHour, tempMin);
    else            display.printf(" %02d:[%02d]", tempHour, tempMin);

    display.setTextSize(1);
    display.setCursor(0, 52);
    display.print("+ :Up  OK:Next/Save");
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
    yield();
  }

  display.ssd1306_command(SSD1306_DISPLAYOFF);
}

// ---------------- Deep Sleep with Next Event Timer ----------------
static uint64_t computeSleepSeconds(const RTC_Date& now, time_t nowEpoch) {
  struct tm nextAlarmTm = {};
  nextAlarmTm.tm_year = now.year - 1900;
  nextAlarmTm.tm_mon  = now.month - 1;
  nextAlarmTm.tm_mday = now.day;
  nextAlarmTm.tm_hour = alarmHour;
  nextAlarmTm.tm_min  = alarmMinute;
  nextAlarmTm.tm_sec  = 0;
  time_t alarmEpoch = mktime(&nextAlarmTm);
  if (alarmEpoch <= nowEpoch) alarmEpoch += 86400;

  struct tm nextSyncTm = {};
  nextSyncTm.tm_year = now.year - 1900;
  nextSyncTm.tm_mon  = now.month - 1;
  nextSyncTm.tm_mday = now.day;
  nextSyncTm.tm_hour = 0;
  nextSyncTm.tm_min  = 2;
  nextSyncTm.tm_sec  = 0;
  time_t syncEpoch = mktime(&nextSyncTm);
  if (syncEpoch <= nowEpoch) syncEpoch += 86400;

  time_t target = alarmEnabled ? std::min(alarmEpoch, syncEpoch) : syncEpoch;
  if (syncRetryActive && nextSyncRetryEpoch > nowEpoch) {
    target = std::min(target, nextSyncRetryEpoch);
  }

  time_t diff = target - nowEpoch;
  if (diff < 15) diff = 15;
  return static_cast<uint64_t>(diff);
}

void goToDeepSleep() {
  RTC_Date now = rtc.getDateTime();
  time_t nowEpoch = rtcToEpoch(now);
  uint64_t sleepSec = computeSleepSeconds(now, nowEpoch);

  uint64_t mask = (1ULL << BTN_VIEW_PIN) | (1ULL << BTN_ALARM_PIN);
  esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ALL_LOW);
  esp_sleep_enable_timer_wakeup(sleepSec * 1000000ULL);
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
  time_t nowEpoch = rtcToEpoch(now);

  handleDailySync(now, nowEpoch);

  long dayKey = makeDayKey(now);
  if (alarmEnabled && now.hour == alarmHour && now.minute == alarmMinute && dayKey != lastAlarmKey) {
    lastAlarmKey = dayKey;
    playRandomMelody30s(BUZZER_PIN, BTN_ALARM_PIN);
  }

  goToDeepSleep();
}

void loop() {}