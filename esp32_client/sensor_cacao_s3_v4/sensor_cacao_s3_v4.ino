// ---- Board ----------------------------------------------------------------
// 0 = ESP32-S3 Dev Module, 1 = Seeed XIAO ESP32-C3
#define BOARD_ESP32C3 0
//
// ESP32-S3:  Board "ESP32S3 Dev Module", Flash 16MB, PSRAM: OPI PSRAM,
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
#define SAMPLES_URL  "https://cacao.parkerlabs.dev/api/monitor/samples"

// Circular buffer for temperature readings (allocated in PSRAM)
#define PSRAM_READINGS    8640      // 30 days at 5 min
#if BOARD_ESP32C3
  #define FALLBACK_READINGS 1000    // C3 has no PSRAM: ~3.5 days in internal RAM (~99 KB)
#else
  #define FALLBACK_READINGS 100     // internal RAM if PSRAM is unavailable
#endif
#define READING_LEN       99
#define UPLOAD_BATCH      200       // entries per POST (new endpoint allows max 500)
#define READ_INTERVAL    5000UL    // 5 seconds
#define SAVE_INTERVAL    300000UL  // 5 minutes
#define BUFFER_FILE      "/buffer.csv"
#if ENABLE_HEALTH
#define HEALTH_INTERVAL  300000UL  // 5 minutes
#define DHT_INTERVAL     12000UL   // 12 seconds between DHT11 reads
#define HEALTH_VERSION   "01"

#ifndef HEALTH_URL
#define HEALTH_URL "https://cacao.parkerlabs.dev/api/monitor/health"
#endif
#endif

char (*readingBuffer)[READING_LEN] = nullptr;
int  maxReadings = 0;
int  bufferHead  = 0;
int  bufferCount = 0;

unsigned long lastReadTime = 0;
unsigned long lastSaveTime = 0;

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

void allocateBuffer() {
  if (psramFound()) {
    readingBuffer = (char (*)[READING_LEN]) ps_malloc(PSRAM_READINGS * READING_LEN);
    maxReadings   = PSRAM_READINGS;
  }
  if (!readingBuffer) {
    Serial.println("PSRAM unavailable, using internal RAM");
    readingBuffer = (char (*)[READING_LEN]) malloc(FALLBACK_READINGS * READING_LEN);
    maxReadings   = FALLBACK_READINGS;
  }
  Serial.print("Buffer capacity: "); Serial.print(maxReadings); Serial.println(" readings");
}

void loadBufferFromFlash() {
  File f = LittleFS.open(BUFFER_FILE, "r");
  if (!f) 
  {
    Serial.print("Buffer file doesn't exist, skipping loading from flash ");
    return;
  }
  while (f.available() && bufferCount < maxReadings) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    strncpy(readingBuffer[bufferHead], line.c_str(), 95);
    readingBuffer[bufferHead][95] = '\0';
    bufferHead = (bufferHead + 1) % maxReadings;
    bufferCount++;
  }
  f.close();
  Serial.print("Loaded "); Serial.print(bufferCount); Serial.println(" entries from flash");
}

int oldestIndex() {
  return (bufferHead - bufferCount + maxReadings) % maxReadings;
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

// POST n entries to the monitor readings API as JSON
bool postBatchMonitor(int start, int n) {
  String payload = "{\"monitor_id\":\"" SENSOR_ID "\",\"readings\":[";
  payload.reserve(n * 110 + 40);
  int added = 0;
  for (int i = 0; i < n; i++) {
    if (appendReadingJson(payload, readingBuffer[(start + i) % maxReadings], added > 0)) added++;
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

// POST n entries starting at buffer index start, one entry per line
bool postBatch(int start, int n) {
  String payload = "";
  payload.reserve(n * 72);
  for (int i = 0; i < n; i++) {
    payload += readingBuffer[(start + i) % maxReadings];
    payload += "\n";
  }

  HTTPClient http;
  http.begin(SAMPLES_URL);
  http.addHeader("Content-Type", "text/plain");
  int code = http.POST(payload);
  Serial.print("POST "); Serial.print(n); Serial.print(" entries, status: "); Serial.println(code);
  http.end();

  return code >= 200 && code < 300;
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

void rewriteBufferFile() {
  File f = LittleFS.open(BUFFER_FILE, FILE_WRITE);
  if (!f) {
    Serial.println("Failed to rewrite buffer file");
    return;
  }
  int start = oldestIndex();
  for (int i = 0; i < bufferCount; i++) {
    f.println(readingBuffer[(start + i) % maxReadings]);
  }
  f.close();
}

void sendBuffer() {
  if (bufferCount == 0 || WiFi.status() != WL_CONNECTED) return;

  // Send oldest entries first, in batches; stop at the first failure
  int sent = 0;
  bool success = true;
  while (bufferCount > 0) {
    int n = min(bufferCount, UPLOAD_BATCH);
    // New API first: re-sending to it is harmless, so if the old endpoint
    // fails afterwards the retry won't create duplicates there.
    if (!postBatchMonitor(oldestIndex(), n) || !postBatch(oldestIndex(), n)) {
      success = false;
      break;
    }
    bufferCount -= n;
    sent += n;
  }

  lcdShowUploadResult(success, sent);

  if (bufferCount == 0) {
    bufferHead = 0;
    deleteFile(LittleFS, BUFFER_FILE);
  } else if (sent > 0) {
    // Partial upload: drop the sent entries from flash so a reboot doesn't resend them
    rewriteBufferFile();
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);  // let the 1-Wire sensors power up before enumerating
  sensors.begin();
  sensors.requestTemperatures();  // warm-up conversion; result discarded
#if ENABLE_HEALTH
  dht.begin();
#endif

  lcdInit();

  if (!LittleFS.begin(FORMAT_LITTLEFS_IF_FAILED)) {
    Serial.println("LittleFS Mount Failed");
  }
  allocateBuffer();
  loadBufferFromFlash();

  wifiSetup();

  lcdShowSyncingTime();
  syncTime();
  lcdClear();

  // First save after one full averaging window
  lastSaveTime = millis();
#if ENABLE_HEALTH
  lastHealthTime = millis() - HEALTH_INTERVAL;
#endif
}

void loop() {
  reconnectWiFi();

  unsigned long now = millis();

#if ENABLE_HEALTH
  if (now - lastDhtTime >= DHT_INTERVAL) {
    lastDhtTime = now;
    readInternalSensor();
  }
#endif

  if (now - lastReadTime >= READ_INTERVAL) {
    lastReadTime = now;

    // Timeout 0: don't block the loop if NTP hasn't synced yet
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

#if ENABLE_HEALTH
    // Only the latest reading matters, so a failed send just waits for the next interval
    if (now - lastHealthTime >= HEALTH_INTERVAL && !isnan(internalTemp)) {
      lastHealthTime = now;
      sendHealth();
    }
#endif

    // Every 5 minutes, save the average of the readings taken in that window.
    // If no probe gave a real value in the whole window (e.g. all disconnected),
    // keep the window open and retry on the next read.
    bool anyValid = tempCount[0] > 0 || tempCount[1] > 0 || tempCount[2] > 0;

    if (now - lastSaveTime >= SAVE_INTERVAL && !anyValid) {
      Serial.println("No valid temperature reading in this window, skipping save");
    }

    // Without a synced clock the timestamp would be 1970, so keep the window
    // open (still averaging) until NTP succeeds.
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

      snprintf(readingBuffer[bufferHead], READING_LEN, "%s,%s,%s,%s,%s,%s",
               DATA_VERSION, SENSOR_ID, datetime,
               t[0], t[1], t[2]);

      char line[100];
      snprintf(line, sizeof(line), "%s\n", readingBuffer[bufferHead]);
      appendFile(LittleFS, BUFFER_FILE, line);

      bufferHead = (bufferHead + 1) % maxReadings;
      if (bufferCount < maxReadings) bufferCount++;

      Serial.print("Saved: "); Serial.println(readingBuffer[(bufferHead - 1 + maxReadings) % maxReadings]);

      sendBuffer();
    }
  }
}
