// ---- Board ----------------------------------------------------------------
// 0 = ESP32-S3 Dev Module, 1 = Seeed XIAO ESP32-C3
#define BOARD_ESP32C3 0
//
// ESP32-S3:  Board "ESP32S3 Dev Module", Flash 16MB, PSRAM: Disabled,
//            Flash Mode QIO 80MHz, USB CDC On Boot: Enabled
//            DS18B20 GPIO2, DHT11 GPIO4, LCD SDA GPIO8 / SCL GPIO9
// ESP32-C3:  Board "XIAO_ESP32C3", USB CDC On Boot: Enabled
//            DS18B20 D0 (GPIO2), DHT11 D1 (GPIO3), LCD SDA D4 (GPIO6) / SCL D5 (GPIO7)
// Both use partitions.csv in this folder (4MB layout, fits either board).
// partitions_s3_16MB.csv is the previous S3-only layout (3MB app / 13MB files),
// kept for reference; the build ignores it. To use it on an S3, rename it to
// partitions.csv (note: changing layouts reformats the file storage).
// ---------------------------------------------------------------------------

// Catch a flag that doesn't match the board selected in Tools > Board
#if BOARD_ESP32C3 && !defined(CONFIG_IDF_TARGET_ESP32C3)
  #error "BOARD_ESP32C3 is 1 but the selected board is not an ESP32-C3"
#elif !BOARD_ESP32C3 && !defined(CONFIG_IDF_TARGET_ESP32S3)
  #error "BOARD_ESP32C3 is 0 but the selected board is not an ESP32-S3"
#endif

// ---- Environment ----------------------------------------------------------
// 1 = production server, 0 = dev server (URLs and API keys live in secrets.h)
#define USE_PRODUCTION 1
// ---------------------------------------------------------------------------

// ---- Health / DHT11 -------------------------------------------------------
// 1 = read the DHT11 (internal temp/humidity) and POST device health,
// 0 = no DHT11 and no health reports
#define ENABLE_HEALTH 1
// ---------------------------------------------------------------------------

#include "lcd_display.h"
#include "OneWire.h"
#include "DallasTemperature.h"
#if ENABLE_HEALTH
  #include "DHT.h"
#endif
#include "wifi_manager.h"
#include <HTTPClient.h>
#include "time_utils.h"
#include "file_manager.h"
#include "secrets.h"

#if USE_PRODUCTION
  #define MONITOR_URL     PRODUCTION_MONITOR_URL
  #define MONITOR_API_KEY PRODUCTION_MONITOR_API_KEY
#else
  #define MONITOR_URL     DEV_MONITOR_URL
  #define MONITOR_API_KEY DEV_MONITOR_API_KEY
#endif

#if BOARD_ESP32C3
  #define ONE_WIRE_BUS  2   // D0
  #define DHT_PIN       3   // D1
#else
  #define ONE_WIRE_BUS  2
  #define DHT_PIN       4
#endif

OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);

#if ENABLE_HEALTH
// DHT11 inside the enclosure, for device health (internal temp/humidity)
#define DHT_TYPE DHT11
DHT dht(DHT_PIN, DHT_TYPE);
#endif

#define SENSOR_ID    "sentry_stage_1"
#define DATA_VERSION "05"

// Readings waiting to upload are kept only in BUFFER_FILE on flash, so they
// survive reboots. Uploads read the file UPLOAD_BATCH lines at a time.
#define READING_LEN       99
#define UPLOAD_BATCH      200       // entries per POST (new endpoint allows max 500)
#define READ_INTERVAL    5000UL    // 5 seconds
#define BOOT_SETTLE_MS    3000UL    // pause at the end of setup(), before the loop starts
#define SAVE_INTERVAL    300000UL  // 5 minutes
#define BUFFER_FILE      "/buffer.csv"
#define BUFFER_TMP       "/buffer.tmp"
#if ENABLE_HEALTH
#define HEALTH_INTERVAL  300000UL  // 5 minutes
#define FIRST_HEALTH_DELAY 30000UL // first health POST ~30 s after boot
#define DHT_INTERVAL     12000UL   // 12 seconds between DHT11 reads
#define HEALTH_VERSION   "01"

#ifndef HEALTH_URL
#define HEALTH_URL "https://cacao.parkerlabs.dev/api/monitor/health"
#endif
#endif


enum class MonitorState : uint8_t {
    Starting,
    ConnectingToWifi,
    GettingTime,
    ReadingSensorData,
    SendingData
  };

MonitorState state = MonitorState::Starting;

// One upload batch, read from BUFFER_FILE (~20 KB)
char batch[UPLOAD_BATCH][READING_LEN];

unsigned long lastReadTime = 0;
unsigned long lastSaveTime = 0;

// Set when a reading is saved; the loop then switches to SendingData
bool uploadDue = false;

// Besides after each save, SendingData also runs this often: it retries
// readings a failed upload left in BUFFER_FILE, reconnects WiFi if it's down,
// and sends health when due
#define SEND_RETRY_INTERVAL 60000UL  // 1 minute
unsigned long lastSendAttempt = 0;

// Running sums of the valid readings taken since the last save, per probe.
// Each save stores the average over the window, then the sums are reset.
#define NUM_PROBES 3
float tempSum[NUM_PROBES]   = {0};
int   tempCount[NUM_PROBES] = {0};
#if ENABLE_HEALTH
unsigned long lastHealthTime = 0;
unsigned long lastDhtTime    = 0;

// Last valid DHT11 reading (only the latest is kept)
float internalTemp     = NAN;
float internalHumidity = NAN;
#endif

// DS18B20 returns -127 when unreachable and 85 (power-on reset value) before
// its first conversion completes; neither is a real reading.
bool isValidTemp(float t) {
  return t != DEVICE_DISCONNECTED_C && t != 85.0f;
}

// Read up to UPLOAD_BATCH non-blank lines from `f` into batch[]. Returns how
// many were read; 0 means the end of the file.
int readBatch(File& f) {
  int n = 0;
  while (n < UPLOAD_BATCH && f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    strncpy(batch[n], line.c_str(), READING_LEN - 1);
    batch[n][READING_LEN - 1] = '\0';
    n++;
  }
  return n;
}

// After a partial upload, keep only the part of BUFFER_FILE from byte `pos`
// on (the readings not sent yet). Copies it to BUFFER_TMP, then swaps it in.
void dropSentReadings(size_t pos) {
  File src = LittleFS.open(BUFFER_FILE, "r");
  File dst = LittleFS.open(BUFFER_TMP, FILE_WRITE);
  bool ok = src && dst && src.seek(pos);
  uint8_t buf[512];
  while (ok && src.available()) {
    size_t r = src.read(buf, sizeof(buf));
    ok = r > 0 && dst.write(buf, r) == r;
  }
  if (src) src.close();
  if (dst) dst.close();
  if (!ok) {
    // Keep the original file; the sent readings will be sent again next time
    Serial.println("Failed to trim buffer file");
    LittleFS.remove(BUFFER_TMP);
    return;
  }
  LittleFS.remove(BUFFER_FILE);
  LittleFS.rename(BUFFER_TMP, BUFFER_FILE);
}

// If a reboot hit between the remove and the rename in dropSentReadings(),
// only BUFFER_TMP is left; put it back. Then report what's waiting to upload.
void recoverBufferFile() {
  if (!LittleFS.exists(BUFFER_FILE) && LittleFS.exists(BUFFER_TMP)) {
    LittleFS.rename(BUFFER_TMP, BUFFER_FILE);
    Serial.println("Recovered buffer file");
  }
  File f = LittleFS.open(BUFFER_FILE, "r");
  if (!f) {
    Serial.println("No buffered readings in flash");
    return;
  }
  Serial.print("Buffered readings in flash: "); Serial.print(f.size()); Serial.println(" bytes");
  f.close();
}

// Append one buffer line (VERSION,SENSOR_ID,datetime,t0,t1,t2[,...]) to `json`
// as a reading object, preceded by a comma if `comma`. Returns false (and
// appends nothing) if the line is malformed.
bool appendReadingJson(String& json, const char* line, bool comma) {
  String f[6];
  int field = 0, from = 0;
  String s(line);
  while (field < 6) {
    int comma = s.indexOf(',', from);
    f[field++] = (comma < 0) ? s.substring(from) : s.substring(from, comma);
    if (comma < 0) break;
    from = comma + 1;
  }
  if (field < 6) return false;
  for (int i = 0; i < 6; i++) f[i].trim();

  char obj[160];
  snprintf(obj, sizeof(obj),
           "{\"time\":\"%s\",\"upper\":%.2f,\"middle\":%.2f,\"lower\":%.2f,\"format_version\":\"%s\"}",
           f[2].c_str(), f[3].toFloat(), f[4].toFloat(), f[5].toFloat(), f[0].c_str());
  if (comma) json += ",";
  json += obj;
  return true;
}


#if ENABLE_HEALTH
// Read the DHT11 and keep the value if it's valid; on a failed or out-of-range
// read the previous valid reading is retained.
// A misread can pass the checksum as all zeros (e.g. 0.0 C / 0.9 %RH), so values
// outside the DHT11's range (0-50 C, 20-90 %RH, with some margin) are rejected.
void readInternalSensor() {
  float h = dht.readHumidity();
  float t = dht.readTemperature();

  bool valid = !isnan(h) && !isnan(t) &&
               t >= 0.0 && t <= 60.0 &&
               h >= 5.0 && h <= 100.0;

  if (valid) {
    internalTemp     = t;
    internalHumidity = h;
  }

  // Testing output: every reading, plus the value being kept
  Serial.printf("DHT11 %s: %.1f C, %.1f %%RH | kept: %.1f C, %.1f %%RH\n",
                valid ? "ok" : "REJECTED", t, h, internalTemp, internalHumidity);
}

// POST device health as "version,sensor_id,temp,humidity,uptime_s".
// Uptime (not a wall-clock boot time) so it is correct even if NTP sync failed;
// the server derives the power-on time from it.
bool sendHealth() {
  if (isnan(internalTemp) || isnan(internalHumidity)) return false;
  if (WiFi.status() != WL_CONNECTED) return false;

  // esp_timer is 64-bit microseconds, so unlike millis() it doesn't wrap after 49 days
  unsigned long long uptimeS = esp_timer_get_time() / 1000000ULL;
  char payload[80];
  snprintf(payload, sizeof(payload), "%s,%s,%.1f,%.1f,%llu",
           HEALTH_VERSION, SENSOR_ID, internalTemp, internalHumidity, uptimeS);

  HTTPClient http;
  http.begin(HEALTH_URL);
  http.addHeader("Content-Type", "text/plain");
  int code = http.POST((uint8_t*)payload, strlen(payload));
  Serial.print("POST health "); Serial.print(payload); Serial.print(", status: "); Serial.println(code);
  http.end();

  return code >= 200 && code < 300;
}
#endif  // ENABLE_HEALTH

// POST the first n entries of batch[] to the monitor readings API as JSON
bool postBatchMonitor(int n) {
  String payload = "{\"monitor_id\":\"" SENSOR_ID "\",\"readings\":[";
  payload.reserve(n * 110 + 40);
  int added = 0;
  for (int i = 0; i < n; i++) {
    if (appendReadingJson(payload, batch[i], added > 0)) added++;
  }
  payload += "]}";
  if (added == 0) return true;  // nothing valid to send; don't block the queue

  HTTPClient http;
  http.begin(MONITOR_URL);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " MONITOR_API_KEY);
  int code = http.POST(payload);
  Serial.print("POST monitor "); Serial.print(added); Serial.print(" readings, status: "); Serial.println(code);
  http.end();

  return code >= 200 && code < 300;
}

// Upload the readings in BUFFER_FILE, oldest first, UPLOAD_BATCH at a time.
// Stops at the first failed batch and keeps the unsent readings in the file.
void sendBuffer() {
  if (WiFi.status() != WL_CONNECTED) return;
  File f = LittleFS.open(BUFFER_FILE, "r");
  if (!f) return;

  int sent = 0;
  bool success = true;
  size_t sentPos = 0;  // file offset just past the last uploaded line
  int n;
  while ((n = readBatch(f)) > 0) {
    if (!postBatchMonitor(n)) {
      success = false;
      break;
    }
    sent += n;
    sentPos = f.position();
  }
  f.close();

  if (success) {
    LittleFS.remove(BUFFER_FILE);
    if (sent == 0) return;  // file had no readings; nothing to show
  } else if (sent > 0) {
    // Partial upload: drop the sent readings so a reboot doesn't resend them
    dropSentReadings(sentPos);
  }
  lcdShowUploadResult(success, sent);
}

// Prints why the chip last reset. Survives the reboot, so it shows the cause
// of a crash/brownout even when the USB serial dropped before it was printed.
void printResetReason() {
  const char* r;
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   r = "power on"; break;
    case ESP_RST_SW:        r = "software restart"; break;
    case ESP_RST_PANIC:     r = "CRASH (panic/exception)"; break;
    case ESP_RST_INT_WDT:   r = "CRASH (interrupt watchdog)"; break;
    case ESP_RST_TASK_WDT:  r = "CRASH (task watchdog)"; break;
    case ESP_RST_WDT:       r = "CRASH (other watchdog)"; break;
    case ESP_RST_BROWNOUT:  r = "BROWNOUT (supply voltage dropped)"; break;
    case ESP_RST_DEEPSLEEP: r = "deep sleep wake"; break;
    case ESP_RST_EXT:       r = "reset pin"; break;
    default:                r = "other"; break;
  }
  Serial.print("Reset reason: "); Serial.println(r);
}


// Reads the DS18B20 probes every READ_INTERVAL, adds valid values to the
// running averages, shows them on the LCD, and every SAVE_INTERVAL appends
// the window average to BUFFER_FILE (setting uploadDue).
void readSensorData(unsigned long now) {
  if (now - lastReadTime < READ_INTERVAL) return;
  lastReadTime = now;

  // Timeout 0: just checks whether the clock has been set
  struct tm timeinfo;
  bool timeValid = getLocalTime(&timeinfo, 0);

  sensors.requestTemperatures();
  float temps[NUM_PROBES];
  for (int i = 0; i < NUM_PROBES; i++) {
    temps[i] = sensors.getTempCByIndex(i);
    // Accumulate only real values so a dropped read doesn't skew the average
    if (isValidTemp(temps[i])) {
      tempSum[i] += temps[i];
      tempCount[i]++;
    }
  }

  lcdShowReadings(timeinfo, temps[0], temps[1], temps[2]);

  // Every 5 minutes, save the average of the readings taken in that window.
  // If no probe gave a real value in the whole window (e.g. all disconnected),
  // keep the window open and retry on the next read.
  bool anyValid = tempCount[0] > 0 || tempCount[1] > 0 || tempCount[2] > 0;

  if (now - lastSaveTime >= SAVE_INTERVAL && !anyValid) {
    Serial.println("No valid temperature reading in this window, skipping save");
  }

  // Without a set clock the timestamp would be 1970, so keep the window
  // open (still averaging) until a time sync succeeds.
  if (now - lastSaveTime >= SAVE_INTERVAL && !timeValid) {
    Serial.println("Time not synced yet, delaying save");
  }

  if (anyValid && timeValid && now - lastSaveTime >= SAVE_INTERVAL) {
    lastSaveTime = now;

    char datetime[36];
    buildDatetimeString(datetime, sizeof(datetime), timeinfo);

    // Format (v04): DATA_VERSION,SENSOR_ID,datetime,t0,t1,t2
    // Each value is the window average; 0 if that probe had no valid reading.
    char t[NUM_PROBES][7];
    for (int i = 0; i < NUM_PROBES; i++) {
      float avg = tempCount[i] > 0 ? tempSum[i] / tempCount[i] : 0;
      dtostrf(avg, 5, 2, t[i]);
    }
    Serial.printf("Averaged %d/%d/%d readings\n", tempCount[0], tempCount[1], tempCount[2]);
    for (int i = 0; i < NUM_PROBES; i++) { tempSum[i] = 0; tempCount[i] = 0; }

    char line[READING_LEN + 1];
    snprintf(line, sizeof(line), "%s,%s,%s,%s,%s,%s\n",
             DATA_VERSION, SENSOR_ID, datetime,
             t[0], t[1], t[2]);
    appendFile(LittleFS, BUFFER_FILE, line);

    Serial.print("Saved: "); Serial.print(line);

    uploadDue = true;
  }
}

// True when SendingData should run: a reading was just saved, or
// SEND_RETRY_INTERVAL has passed since the last attempt.
bool sendDue(unsigned long now) {
  if (uploadDue) return true;
  return now - lastSendAttempt >= SEND_RETRY_INTERVAL;
}

void setup() {
  Serial.begin(115200);
  delay(500);  // let the 1-Wire sensors power up before enumerating
  printResetReason();
  sensors.begin();
  sensors.requestTemperatures();  // warm-up conversion; result discarded
#if ENABLE_HEALTH
  dht.begin();
#endif

  lcdInit();

  if (!LittleFS.begin(FORMAT_LITTLEFS_IF_FAILED)) {
    Serial.println("LittleFS Mount Failed");
  }
  recoverBufferFile();

  setupWifi();

  // Short settle time before the loop starts
  delay(BOOT_SETTLE_MS);

  // First save after one full averaging window
  lastSaveTime = millis();
#if ENABLE_HEALTH
  lastHealthTime = millis() - HEALTH_INTERVAL + FIRST_HEALTH_DELAY;
#endif
}

void loop() {
  unsigned long now = millis();

  switch (state) {
    case MonitorState::Starting:
      state = MonitorState::ConnectingToWifi;
      break;

    // One connection attempt (connectWiFi allows at most one a minute). Once
    // the clock has been set, go back to reading even if it failed, so
    // readings keep being saved to flash while WiFi is down.
    case MonitorState::ConnectingToWifi:
      connectWiFi();
      if (isWifiConnected()) {
        state = timeSyncedOnce ? MonitorState::ReadingSensorData : MonitorState::GettingTime;
      } else if (timeSyncedOnce) {
        state = MonitorState::ReadingSensorData;
      }
      break;

    case MonitorState::GettingTime:
      if (!isWifiConnected()) {
        state = MonitorState::ConnectingToWifi;
        break;
      }
      if (timeSyncDue()) {
        lcdShowSyncingTime();
        syncTime();
      }
      // Until the first sync succeeds, stay here (timeSyncDue retries every
      // 5 min). A failed re-sync keeps the clock that's already set.
      if (timeSyncedOnce) {
        state = MonitorState::ReadingSensorData;
      }
      break;

    // Doesn't need WiFi: readings only need the clock, which keeps running.
    case MonitorState::ReadingSensorData:
      readSensorData(now);

#if ENABLE_HEALTH
      if (now - lastDhtTime >= DHT_INTERVAL) {
        lastDhtTime = now;
        readInternalSensor();
      }
#endif

      if (sendDue(now)) {
        state = MonitorState::SendingData;
      } else if (isWifiConnected() && timeSyncDue()) {
        state = MonitorState::GettingTime;
      }
      break;

    case MonitorState::SendingData:
      // Counts as an attempt even without WiFi, so a reconnect is tried at
      // most once per SEND_RETRY_INTERVAL. Unsent readings stay in BUFFER_FILE.
      uploadDue = false;
      lastSendAttempt = now;

      if (!isWifiConnected()) {
        state = MonitorState::ConnectingToWifi;
        break;
      }

      sendBuffer();  // keeps any unsent readings in BUFFER_FILE for a retry

#if ENABLE_HEALTH
      // Only the latest reading matters, so a failed send just waits for the next interval
      if (now - lastHealthTime >= HEALTH_INTERVAL && !isnan(internalTemp)) {
        lastHealthTime = now;
        sendHealth();
      }
#endif

      state = MonitorState::ReadingSensorData;
      break;

    default:
      break;
  }
}
