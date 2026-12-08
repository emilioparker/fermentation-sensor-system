# sensor_cacao_s3_v4: function reference

All functions in the sketch, grouped by file. Functions marked *(unused)* are
defined but not called anywhere in the sketch.

## How it fits together

1. `setup()` starts the sensors, LCD and LittleFS, checks `/buffer.csv` for
   readings that were not uploaded before the last reboot, connects to WiFi and
   sets the clock via NTP.
2. `loop()` reads the three DS18B20 probes every 5 s and adds each valid value
   to a running average. Every 5 min it appends the averages as one CSV line to
   `/buffer.csv` on flash. That file is the upload queue; nothing is kept in RAM
   between uploads.
3. Each loop pass does at most one network operation. The order of priority is:
   WiFi reconnect, then upload of saved readings, then NTP re-sync, then the
   health report.

---

## sensor_cacao_s3_v4.ino (main sketch)

| Function | Description |
|---|---|
| `bool isValidTemp(float t)` | Returns `false` for the DS18B20 error values: `-127` (sensor disconnected) and `85` (the power-on value it reports before its first conversion). Returns `true` for anything else. |
| `int readBatch(File& f)` | Reads up to 200 non-blank lines from `f` into the `batch[]` array (about 20 KB of RAM) and returns how many it read. Returns 0 at the end of the file. |
| `void dropSentReadings(size_t pos)` | After a partial upload, keeps only the part of `/buffer.csv` from byte `pos` on. It copies that part to `/buffer.tmp`, then replaces `/buffer.csv` with it. If the copy fails, the original file is kept and the already-sent readings are sent again next time. |
| `void recoverBufferFile()` | Called at boot. If a reboot happened while `dropSentReadings()` was swapping files, only `/buffer.tmp` is left; this renames it back to `/buffer.csv`. Then it prints how many bytes are waiting to upload. |
| `bool appendReadingJson(String& json, const char* line, bool comma)` | Parses one buffer line (`version,sensor_id,datetime,t0,t1,t2`) and appends it to `json` as `{"time","upper","middle","lower","format_version"}`. If `comma` is true it adds a `,` first. Returns `false` without appending anything if the line has fewer than 6 fields. |
| `bool postBatchMonitor(int n)` | Builds a JSON payload (`{"monitor_id":..., "readings":[...]}`) from the first `n` entries of `batch[]` and POSTs it to `MONITOR_URL` with a Bearer API key. Malformed lines are skipped. Returns `true` on HTTP 2xx, and also when no entry was valid so the queue doesn't get stuck. |
| `void readInternalSensor()` | *(ENABLE_HEALTH only)* Reads the DHT11 inside the enclosure. Keeps the value in `internalTemp` and `internalHumidity` only if it is in range (0–60 °C, 5–100 %RH), which filters out bad reads that pass the checksum as zeros. Otherwise the last valid value stays. Prints every read. |
| `bool sendHealth()` | *(ENABLE_HEALTH only)* POSTs `version,sensor_id,temp,humidity,uptime_s` as plain text to `HEALTH_URL`. Uptime comes from the 64-bit `esp_timer`, so it doesn't wrap after 49 days. Returns `false` if there is no valid DHT reading or no WiFi, otherwise `true` on HTTP 2xx. |
| `void sendBuffer()` | Uploads the readings in `/buffer.csv`, oldest first, reading 200 lines at a time with `readBatch()`. Each batch goes to the monitor API, and the upload stops at the first failure. Shows the result on the LCD. If everything was sent it deletes the file; if only part was sent it calls `dropSentReadings()`. Does nothing if WiFi is down or the file doesn't exist. |
| `void printResetReason()` | Prints why the chip last reset: power on, software restart, crash or watchdog, brownout, deep sleep wake, reset pin, or other. This helps diagnose crashes and power problems after the fact. |
| `void setup()` | Runs once at boot. Starts serial, prints the reset reason, and starts the DS18B20 bus (with a throwaway first conversion), the DHT11 and the LCD. Mounts LittleFS, checks the buffer file, connects to WiFi and syncs time. Then it waits 3 s and sets up the save and health timers. The first health report is sent about 30 s after boot. |
| `void loop()` | Main loop. If a WiFi reconnect was attempted, it returns straight away. Otherwise it reads the DHT11 every 12 s. Every 5 s it reads the 3 probes, adds valid values to the averages and updates the LCD. Every 5 min, if at least one probe gave a valid reading and the clock is set, it appends the averages to `/buffer.csv` and marks an upload as due. Then it does one network step: upload, else NTP sync, else health report. |

## wifi_manager.h

| Function | Description |
|---|---|
| `void loadNetworks()` | Reads `/wifi.csv` (`ssid,password` per line) from LittleFS into the `networks[]` list, up to 10 entries. Skips blank or malformed lines. |
| `bool tryConnect(const WifiNetwork& net, int32_t channel = 0, const uint8_t* bssid = nullptr)` | Connects to one saved network and shows the attempt on the LCD. TX power is set to 19.5 dBm (the maximum). If `bssid` is given, it connects to that specific access point on that channel. Waits about 11 s. Returns `true` if connected. |
| `bool connectWiFi()` | Scans, keeps the access points whose SSID is in `wifi.csv` (up to 20), sorts them by signal strength and tries the strongest first with `tryConnect()`. Each access point is tried separately, so with mesh or repeaters the closest one goes first. If no saved network shows up in the scan (hidden SSID or scan failure), it tries all saved networks in file order. Returns `false` if all of them fail. |
| `bool reconnectWiFi()` | Called at the start of every loop pass. If WiFi is down and at least 60 s have passed since the last try, it calls `connectWiFi()` and returns `true`, which tells the loop to skip other network work on that pass. Otherwise it returns `false`. |
| `void wifiSetup()` | Called at boot. Loads the network list, scans for networks and prints each one found on serial and the LCD (3 s each). Then it retries `connectWiFi()` every 5 s until it connects, so the device does not continue booting without WiFi. |

## time_utils.h

| Function | Description |
|---|---|
| `void setTimeZone()` | Sets the POSIX `TZ` variable from `gmtOffset_sec`. UTC-6 becomes `"UTC6"`, because POSIX TZ offsets use the opposite sign. |
| `bool ntpQuery(const char* host, uint32_t timeoutMs)` | Looks up `host` in DNS and sends one NTP client packet over UDP. It waits up to `timeoutMs` for a reply. On a valid reply (not stratum 0 / kiss-o'-death) it sets the system clock and returns `true`. |
| `bool syncTime(int attempts = 2, uint32_t attemptTimeoutMs = 20000)` | Blocking time sync. Sets the time zone and records when the attempt happened. Then it cycles through `pool.ntp.org`, `time.google.com` and `time.cloudflare.com` for up to `attempts` × `attemptTimeoutMs`. Returns `true` once the clock is set, or `false` straight away if WiFi is down. |
| `bool timeSyncDue(bool timeValid)` | Returns `true` when the loop should call `syncTime()`: every 5 min while the clock is not set, every 6 h once it is (to correct drift). Always returns `false` without WiFi. |
| `void buildDatetimeString(char* out, size_t size, const struct tm& timeinfo)` | Writes an ISO-8601 timestamp with a fixed offset, for example `2026-12-04T11:56:00.000000-06:00`, into `out`. `out` needs at least 36 bytes. |

## lcd_display.h (16×2 I²C LCD at 0x27)

| Function | Description |
|---|---|
| `void lcdInit()` | Starts I²C on the board's SDA/SCL pins (S3: 8/9, C3: 6/7), then initializes the LCD and turns on the backlight. |
| `void lcdClear()` | Clears the screen. |
| `void lcdShowNetwork(const char* ssid, int rssi)` | Shows a scanned network's SSID on line 1 and its signal strength (dBm) on line 2. |
| `void lcdShowTrying(const char* ssid)` | Shows `Trying:` and the SSID being connected to. |
| `void lcdShowConnected(const char* ssid)` | Shows `Connected:` and the SSID. |
| `void lcdShowNoWifi()` | Shows `No WiFi found`. |
| `void lcdShowSyncingTime()` | Shows `Syncing time...`. |
| `void lcdShowUploadResult(bool success, int count)` | Shows `Upload OK` or `Upload FAILED` and the number of entries sent. |
| `void lcdShowReadings(const struct tm& timeinfo, float t0, float t1, float t2)` | Line 1 shows the date and time (`MM/DD HH:MM:SS`). Line 2 shows the three probe temperatures to one decimal place, or `---` for a disconnected probe. |

## file_manager.h (LittleFS helpers, from the Espressif / Random Nerd Tutorials example)

| Function | Description |
|---|---|
| `void listDir(fs::FS &fs, const char* dirname, uint8_t levels)` | *(unused)* Prints the files (with sizes) and folders in a directory, recursing `levels` deep. |
| `void createDir(fs::FS &fs, const char* path)` | *(unused)* Creates a directory. |
| `void removeDir(fs::FS &fs, const char* path)` | *(unused)* Removes a directory. |
| `void readFile(fs::FS &fs, const char* path)` | *(unused)* Prints a file's contents to serial. |
| `void writeFile(fs::FS &fs, const char* path, const char* message)` | *(unused)* Creates or overwrites a file with `message`. |
| `void appendFile(fs::FS &fs, const char* path, const char* message)` | Appends `message` to a file, creating the file if needed. Used to save each new reading to `/buffer.csv`. |
| `void renameFile(fs::FS &fs, const char* path1, const char* path2)` | *(unused)* Renames or moves a file. |
| `void deleteFile(fs::FS &fs, const char* path)` | *(unused)* Deletes a file. |
| `void testFileIO(fs::FS &fs, const char* path)` | *(unused)* Benchmark: writes 1 MB to a file, reads it back and prints the timings. |
