#pragma once
#include "time.h"

const long gmtOffset_sec      = -6 * 3600;
const int  daylightOffset_sec = 0;

// Configures NTP and waits up to timeoutMs for the first sync.
// Returns false on timeout. SNTP keeps retrying in the background after that,
// so the clock can still sync later (check with getLocalTime(&t, 0)).
bool syncTime(uint32_t timeoutMs = 30000) {
  configTime(gmtOffset_sec, daylightOffset_sec, "pool.ntp.org", "time.google.com");
  struct tm timeinfo;
  uint32_t start = millis();
  while (!getLocalTime(&timeinfo, 1000)) {
    if (millis() - start >= timeoutMs) {
      Serial.println("NTP sync timed out, will keep retrying in background");
      return false;
    }
    Serial.println("Waiting for NTP...");
  }
  Serial.println("Time synced");
  return true;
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
