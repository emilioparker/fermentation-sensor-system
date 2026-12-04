// Board: ESP32S3 Dev Module
// Flash Size: 16MB (128Mb)
// PSRAM: OPI PSRAM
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

// Circular buffer for readings (allocated in PSRAM)
#define PSRAM_READINGS    8640      // 30 days at 5 min
#define FALLBACK_READINGS 100       // internal RAM if PSRAM is unavailable
#define READING_LEN       80
#define UPLOAD_BATCH      200       // entries per POST (endpoint allows max 500)
#define READ_INTERVAL     5000UL    // 5 seconds
#define SAVE_INTERVAL     300000UL  // 5 minutes
#define BUFFER_FILE       "/buffer.csv"

char (*readingBuffer)[READING_LEN] = nullptr;
int  maxReadings = 0;
int  bufferHead  = 0;
int  bufferCount = 0;

unsigned long lastReadTime = 0;
unsigned long lastSaveTime = 0;

// Running sums of the valid readings taken since the last save.
// Each save stores the average over the window, then the sums are reset.
float tempSum     = 0;
float humiditySum = 0;
int   sampleCount = 0;

bool sensorFound = false;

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
  if (!f) {
    Serial.println("Buffer file doesn't exist, skipping loading from flash");
    return;
  }
  while (f.available() && bufferCount < maxReadings) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    strncpy(readingBuffer[bufferHead], line.c_str(), READING_LEN - 1);
    readingBuffer[bufferHead][READING_LEN - 1] = '\0';
    bufferHead = (bufferHead + 1) % maxReadings;
    bufferCount++;
  }
  f.close();
  Serial.print("Loaded "); Serial.print(bufferCount); Serial.println(" entries from flash");
}

int oldestIndex() {
  return (bufferHead - bufferCount + maxReadings) % maxReadings;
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

// POST n buffer entries starting at index `start` as JSON
bool postBatch(int start, int n) {
  String payload = "{\"monitor_id\":\"" SENSOR_ID "\",\"format_version\":\"" DATA_VERSION "\",\"readings\":[";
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
  Serial.print("POST "); Serial.print(added); Serial.print(" readings, status: "); Serial.println(code);
  http.end();

  return code >= 200 && code < 300;
}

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
    if (!postBatch(oldestIndex(), n)) {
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

void setup() {
  Serial.begin(115200);
  delay(500);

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
  allocateBuffer();
  loadBufferFromFlash();

  wifiSetup();

  lcdShowSyncingTime();
  syncTime();
  lcdClear();

  // Force first save on the first valid read
  lastSaveTime = millis();  // first save after one full averaging window
}

void loop() {
  reconnectWiFi();

  unsigned long now = millis();
  if (now - lastReadTime < READ_INTERVAL) return;
  lastReadTime = now;

  struct tm timeinfo;
  getLocalTime(&timeinfo);

  float temp, humidity;
  bool valid = readSensor(temp, humidity);

  lcdShowReadings(timeinfo, temp, humidity);

  // Accumulate only successful reads so a failed one doesn't skew the average
  if (valid) {
    tempSum     += temp;
    humiditySum += humidity;
    sampleCount++;
  }

  // Every 5 minutes, save the average of the readings taken in that window.
  // If the sensor gave no valid reading in the whole window, keep the window
  // open and retry on the next read.
  if (now - lastSaveTime < SAVE_INTERVAL) return;
  if (sampleCount == 0) {
    Serial.println("No valid SHT41 reading in this window, skipping save");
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

  // Format (v06): version,sensor_id,datetime,ambient_temp,ambient_humidity
  snprintf(readingBuffer[bufferHead], READING_LEN, "%s,%s,%s,%.2f,%.2f",
           DATA_VERSION, SENSOR_ID, datetime, avgTemp, avgHumidity);

  char line[READING_LEN + 2];
  snprintf(line, sizeof(line), "%s\n", readingBuffer[bufferHead]);
  appendFile(LittleFS, BUFFER_FILE, line);

  Serial.print("Saved: "); Serial.println(readingBuffer[bufferHead]);

  bufferHead = (bufferHead + 1) % maxReadings;
  if (bufferCount < maxReadings) bufferCount++;

  sendBuffer();
}
