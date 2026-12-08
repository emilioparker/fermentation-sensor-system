#pragma once
#include "time.h"
#include <sys/time.h>
#include <WiFi.h>
#include <WiFiUdp.h>

const long gmtOffset_sec      = -6 * 3600;
const int  daylightOffset_sec = 0;

// Time is synced with a single, blocking NTP request made by our own code.
// The ESP32's background SNTP client is never started, so no network work
// happens behind the loop's back (see syncTime / timeSyncDue).

#define TIME_RETRY_INTERVAL   300000UL    // while the clock isn't set: retry every 5 min
#define TIME_RESYNC_INTERVAL  21600000UL  // once set: re-sync every 6 h to correct drift
#define NTP_QUERY_TIMEOUT_MS  5000        // wait for one server's reply
#define NTP_LOCAL_PORT        4123

const char* NTP_SERVERS[] = { "pool.ntp.org", "time.google.com", "time.cloudflare.com" };
const int   NTP_SERVER_COUNT = sizeof(NTP_SERVERS) / sizeof(NTP_SERVERS[0]);

unsigned long lastTimeSyncAttempt = 0;

// True once an NTP sync has succeeded at least once since boot. Never goes
// back to false: later failed re-syncs keep the clock that was already set.
bool timeSyncedOnce = false;

// Sets the local time zone from gmtOffset_sec (what configTime() used to do).
// POSIX TZ offsets have the opposite sign: UTC-6 is "UTC6".
void setTimeZone() {
  char tz[16];
  snprintf(tz, sizeof(tz), "UTC%ld", -gmtOffset_sec / 3600);
  setenv("TZ", tz, 1);
  tzset();
}

// Sends one NTP request to `host` and waits up to timeoutMs for the reply.
// On success sets the system clock and returns true.
bool ntpQuery(const char* host, uint32_t timeoutMs) {
  IPAddress ip;
  if (!WiFi.hostByName(host, ip)) {
    Serial.printf("NTP: DNS lookup failed for %s\n", host);
    return false;
  }

  WiFiUDP udp;
  if (!udp.begin(NTP_LOCAL_PORT)) {
    Serial.println("NTP: could not open UDP socket");
    return false;
  }

  uint8_t pkt[48] = {0};
  pkt[0] = 0x1B;  // LI = 0, version 3, mode 3 (client)
  udp.beginPacket(ip, 123);
  udp.write(pkt, sizeof(pkt));
  udp.endPacket();

  bool ok = false;
  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    if (udp.parsePacket() >= 48) {
      udp.read(pkt, sizeof(pkt));
      // Transmit timestamp, seconds since 1900. Stratum 0 is a
      // "kiss-o'-death" (server refused), so ignore it.
      uint32_t secs = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) |
                      ((uint32_t)pkt[42] << 8)  |  (uint32_t)pkt[43];
      if (pkt[1] != 0 && secs != 0) {
        struct timeval tv = { (time_t)(secs - 2208988800UL), 0 };  // 1900 -> 1970
        settimeofday(&tv, nullptr);
        ok = true;
      }
      break;
    }
    delay(20);
  }
  udp.stop();

  if (ok) {
    struct tm t;
    getLocalTime(&t, 0);
    char buf[20];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &t);
    Serial.printf("NTP: clock set to %s (%s)\n", buf, host);
  } else {
    Serial.printf("NTP: no valid reply from %s\n", host);
  }
  return ok;
}

// True when the clock should be (re)synced: right away if no attempt has been
// made yet, every TIME_RETRY_INTERVAL until the first sync succeeds, then every
// TIME_RESYNC_INTERVAL to correct drift. Counts from the last attempt, so a
// failed attempt also waits a full interval before the next one.
bool timeSyncDue() {
  if (lastTimeSyncAttempt == 0) return true;
  unsigned long interval = timeSyncedOnce ? TIME_RESYNC_INTERVAL : TIME_RETRY_INTERVAL;
  return millis() - lastTimeSyncAttempt >= interval;
}

// Tries to set the clock: up to `attempts` attempts of `attemptTimeoutMs`
// each (default 2 x 20 s), cycling through NTP_SERVERS within an attempt.
// Blocking; nothing else uses the network while it runs.
void syncTime(int attempts = 2, uint32_t attemptTimeoutMs = 20000) {
  setTimeZone();

  lastTimeSyncAttempt = millis();
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("NTP: no WiFi, skipping sync");
    return;
  }

  int server = 0;
  for (int a = 1; a <= attempts; a++) {
    Serial.printf("NTP sync attempt %d/%d\n", a, attempts);
    uint32_t start = millis();
    while (millis() - start < attemptTimeoutMs) {
      if (ntpQuery(NTP_SERVERS[server], NTP_QUERY_TIMEOUT_MS)) {
        Serial.println("Time synced");
        timeSyncedOnce = true;
        return;
      }
      server = (server + 1) % NTP_SERVER_COUNT;
    }
    Serial.println("NTP attempt timed out");
  }
  Serial.println("NTP sync failed");
}

// Writes an ISO-8601 datetime string with fixed timezone offset into `out`.
// Requires `out` to be at least 36 bytes.
void buildDatetimeString(char* out, size_t size, const struct tm& timeinfo) {
  strftime(out, size, "%Y-%m-%dT%H:%M:%S.000000", &timeinfo);
  char tz[7];
  char tzSign = gmtOffset_sec >= 0 ? '+' : '-';
  int  tzHours = abs(gmtOffset_sec / 3600);
  sprintf(tz, "%c%02d:00", tzSign, tzHours);
  strncat(out, tz, size - strlen(out) - 1);
}
