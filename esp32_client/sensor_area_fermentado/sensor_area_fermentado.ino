// Board: ESP32S3 Dev Module
// Flash Size: 16MB (128Mb)
// PSRAM: Disabled
// Flash Mode: QIO 80MHz
// Partition Scheme: Custom (partitions.csv)
// USB CDC On Boot: Enabled
//
// Fermentation-area sensor: one SHT41 (ambient temp + humidity) and a 16x2
// I2C LCD, each on its own I2C bus.
//   LCD   (Wire,  bus 0): SDA GPIO8, SCL GPIO9   -- see lcd_display.h
//   SHT41 (Wire1, bus 1): SDA GPIO4, SCL GPIO5

// ---- Environment ----------------------------------------------------------
// 1 = production server, 0 = dev server (URLs and API keys live in secrets.h)
#define USE_PRODUCTION 1
// ---------------------------------------------------------------------------

#include "lcd_display.h"
#include <Adafruit_SHT4x.h>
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

#define SHT_SDA_PIN 4
#define SHT_SCL_PIN 5

Adafruit_SHT4x sht4;

#define SENSOR_ID    "fermentado"
#define DATA_VERSION "01"

// Readings waiting to upload are kept only in BUFFER_FILE on flash, so they
// survive reboots. Uploads read the file UPLOAD_BATCH lines at a time.
#define READING_LEN       80
#define UPLOAD_BATCH      200       // entries per POST (endpoint allows max 500)
#define READ_INTERVAL     5000UL    // 5 seconds
#define BOOT_SETTLE_MS    3000UL    // quiet time after time sync, before the loop starts
#define SAVE_INTERVAL     300000UL  // 5 minutes
#define BUFFER_FILE       "/buffer.csv"
#define BUFFER_TMP        "/buffer.tmp"

// One upload batch, read from BUFFER_FILE (~16 KB)
char batch[UPLOAD_BATCH][READING_LEN];

unsigned long lastReadTime = 0;
unsigned long lastSaveTime = 0;

// Set when a reading is saved; the upload runs as this pass's network step
bool uploadDue = false;

// Running sums of the valid readings taken since the last save.
// Each save stores the average over the window, then the sums are reset.
float tempSum     = 0;
float humiditySum = 0;
int   sampleCount = 0;

bool sensorFound = false;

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

// Append one buffer line (version,sensor_id,datetime,ambient_temp,ambient_humidity)
// to `json` as a reading object, preceded by a comma if `comma`. Returns false
// (and appends nothing) if the line is malformed.
bool appendReadingJson(String& json, const char* line, bool comma) {
  const int FIELDS = 5;
  String f[FIELDS];
  int field = 0, from = 0;
  String s(line);
  while (field < FIELDS) {
    int sep = s.indexOf(',', from);
    f[field++] = (sep < 0) ? s.substring(from) : s.substring(from, sep);
    if (sep < 0) break;
    from = sep + 1;
  }
  if (field < FIELDS) return false;
  for (int i = 0; i < FIELDS; i++) f[i].trim();

  char obj[160];
  snprintf(obj, sizeof(obj),
           "{\"time\":\"%s\",\"ambient_temp\":%.2f,\"ambient_humidity\":%.2f}",
           f[2].c_str(), f[3].toFloat(), f[4].toFloat());
  if (comma) json += ",";
  json += obj;
  return true;
}

// POST the first n entries of batch[] as JSON
bool postBatch(int n) {
  String payload = "{\"monitor_id\":\"" SENSOR_ID "\",\"format_version\":\"" DATA_VERSION "\",\"readings\":[";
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
  Serial.print("POST "); Serial.print(added); Serial.print(" readings, status: "); Serial.println(code);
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
    if (!postBatch(n)) {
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

// Reads the SHT41. Returns false (and leaves temp/humidity as NAN) on failure.
bool readSensor(float& temp, float& humidity) {
  temp = humidity = NAN;
  if (!sensorFound) {
    // Retry detection in case the sensor was plugged in / glitched at boot
    sensorFound = sht4.begin(&Wire1);
    if (!sensorFound) return false;
    sht4.setPrecision(SHT4X_HIGH_PRECISION);
    sht4.setHeater(SHT4X_NO_HEATER);
  }
  sensors_event_t hum, tmp;
  if (!sht4.getEvent(&hum, &tmp)) {
    Serial.println("SHT41 read failed");
    sensorFound = false;
    return false;
  }
  temp     = tmp.temperature;
  humidity = hum.relative_humidity;
  return true;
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

void setup() {
  Serial.begin(115200);
  delay(500);
  printResetReason();

  lcdInit();

  Wire1.begin(SHT_SDA_PIN, SHT_SCL_PIN);
  sensorFound = sht4.begin(&Wire1);
  if (sensorFound) {
    sht4.setPrecision(SHT4X_HIGH_PRECISION);
    sht4.setHeater(SHT4X_NO_HEATER);
    Serial.println("SHT41 found");
  } else {
    Serial.println("SHT41 not found");
    lcdShowSensorError();
    delay(2000);
  }

  if (!LittleFS.begin(FORMAT_LITTLEFS_IF_FAILED)) {
    Serial.println("LittleFS Mount Failed");
  }
  recoverBufferFile();

  setupWifi();

  lcdShowSyncingTime();
  syncTime();
  lcdClear();

  // Let WiFi/SNTP go idle before the loop starts reading and posting
  delay(BOOT_SETTLE_MS);

  // Force first save on the first valid read
  lastSaveTime = millis();  // first save after one full averaging window
}

// Every 5 minutes, save the average of the readings taken in that window.
// If the sensor gave no valid reading in the whole window, or the clock isn't
// set yet, keep the window open (still averaging) and retry on the next read.
// Only stores the reading; the upload happens as the loop's network step.
void saveIfDue(unsigned long now, bool timeValid, const struct tm& timeinfo) {
  if (now - lastSaveTime < SAVE_INTERVAL) return;
  if (sampleCount == 0) {
    Serial.println("No valid SHT41 reading in this window, skipping save");
    return;
  }
  // Without a set clock the timestamp would be 1970
  if (!timeValid) {
    Serial.println("Time not synced yet, delaying save");
    return;
  }
  lastSaveTime = now;

  float avgTemp     = tempSum / sampleCount;
  float avgHumidity = humiditySum / sampleCount;
  Serial.printf("Averaged %d readings\n", sampleCount);
  tempSum = humiditySum = 0;
  sampleCount = 0;

  char datetime[36];
  buildDatetimeString(datetime, sizeof(datetime), timeinfo);

  // Format (v01): version,sensor_id,datetime,ambient_temp,ambient_humidity
  char line[READING_LEN + 1];
  snprintf(line, sizeof(line), "%s,%s,%s,%.2f,%.2f\n",
           DATA_VERSION, SENSOR_ID, datetime, avgTemp, avgHumidity);
  appendFile(LittleFS, BUFFER_FILE, line);

  Serial.print("Saved: "); Serial.print(line);

  uploadDue = true;
}

void loop() {
  // A reconnect attempt is this pass's network step; nothing else this pass
  if (reconnectWiFi()) return;

  unsigned long now = millis();
  if (now - lastReadTime < READ_INTERVAL) return;
  lastReadTime = now;

  // Timeout 0: just checks whether the clock has been set
  struct tm timeinfo;
  bool timeValid = getLocalTime(&timeinfo, 0);

  float temp, humidity;
  bool valid = readSensor(temp, humidity);

  lcdShowReadings(timeinfo, temp, humidity);

  // Accumulate only successful reads so a failed one doesn't skew the average
  if (valid) {
    tempSum     += temp;
    humiditySum += humidity;
    sampleCount++;
  }

  saveIfDue(now, timeValid, timeinfo);

  // At most one network operation per pass, so requests never overlap or
  // run back to back. The upload goes first; a due time sync runs next pass.
  if (uploadDue) {
    uploadDue = false;
    sendBuffer();
  } else if (timeSyncDue(timeValid)) {
    syncTime();
  }
}
