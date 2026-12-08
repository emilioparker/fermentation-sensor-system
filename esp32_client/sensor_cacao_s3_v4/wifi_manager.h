#pragma once
#include <WiFi.h>
#include <LittleFS.h>
#include "lcd_display.h"

#define MAX_NETWORKS  10
#define MAX_SSID_LEN  32
#define MAX_PASS_LEN  64
#define MAX_CANDIDATES 20
#define WIFI_RETRY_INTERVAL 60000UL  // at most one reconnect attempt a minute

typedef struct {
  const char* ssid;
  const char* password;
} WifiNetwork;

// One access point from the scan that matches a saved network
typedef struct {
  int     net;       // index into networks[]
  int32_t rssi;
  int32_t channel;
  uint8_t bssid[6];
} WifiCandidate;


char      _ssidStore[MAX_NETWORKS][MAX_SSID_LEN + 1];
char      _passStore[MAX_NETWORKS][MAX_PASS_LEN + 1];
WifiNetwork networks[MAX_NETWORKS];
int       networkCount = 0;

WifiCandidate candidates[MAX_CANDIDATES];
int candidateCount = 0;

unsigned long lastAttempt = 0;

void loadNetworks() {
  File f = LittleFS.open("/wifi.csv", "r");
  if (!f) {
    Serial.println("wifi.csv not found");
    return;
  }
  while (f.available() && networkCount < MAX_NETWORKS) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    int comma = line.indexOf(',');
    if (comma < 0) continue;
    line.substring(0, comma).toCharArray(_ssidStore[networkCount], MAX_SSID_LEN + 1);
    line.substring(comma + 1).toCharArray(_passStore[networkCount], MAX_PASS_LEN + 1);
    networks[networkCount] = { _ssidStore[networkCount], _passStore[networkCount] };
    networkCount++;
  }
  f.close();
  Serial.print("Loaded "); Serial.print(networkCount); Serial.println(" WiFi networks");
}

// Connect to one network and wait up to ~11 s. If bssid is given, connect to
// that specific access point (on that channel) instead of any with the SSID.
bool tryConnect(const WifiNetwork& net, int32_t channel = 0, const uint8_t* bssid = nullptr) {
  Serial.print("Trying: "); Serial.print(net.ssid);
  if (bssid) Serial.printf(" (ch %d, %02X:%02X:%02X:%02X:%02X:%02X)",
                           (int)channel, bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
  Serial.println();
  lcdShowTrying(net.ssid);

  WiFi.begin(net.ssid, net.password, channel, bssid);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  delay(1000);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    attempts++;
    Serial.print("Waiting "); Serial.print(attempts);
    Serial.print(" - Status: "); Serial.println(WiFi.status());
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("Connected to: " + String(net.ssid));
    lcdShowConnected(net.ssid);
    delay(2000);
    return true;
  }
  WiFi.disconnect();
  delay(500);
  return false;
}

// Scan, then try the saved networks that are in range, strongest signal first.
// Each access point is tried separately, so with several APs sharing one SSID
// (mesh / repeaters) the closest is tried first. If no saved network shows up
// in the scan (hidden SSID, or the scan failed), try them all in file order.
void scanNetworks() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(500);

  candidateCount = 0;

  int n = WiFi.scanNetworks();
  for (int i = 0; i < n && candidateCount < MAX_CANDIDATES; i++) {
    String ssid = WiFi.SSID(i);
    for (int j = 0; j < networkCount; j++) {
      if (ssid == networks[j].ssid) {
        WifiCandidate& c = candidates[candidateCount++];
        c.net     = j;
        c.rssi    = WiFi.RSSI(i);
        c.channel = WiFi.channel(i);
        memcpy(c.bssid, WiFi.BSSID(i), 6);
        break;
      }
    }
  }
  WiFi.scanDelete();

  // Sort by signal strength, strongest first (insertion sort; the list is short)
  for (int i = 1; i < candidateCount; i++) {
    WifiCandidate c = candidates[i];
    int k = i - 1;
    while (k >= 0 && candidates[k].rssi < c.rssi) { candidates[k + 1] = candidates[k]; k--; }
    candidates[k + 1] = c;
  }

  if (candidateCount > 0) {
    Serial.printf("%d saved network(s) in range\n", candidateCount);
    for (int i = 0; i < candidateCount; i++) {
      Serial.printf("  %s: %d dBm\n", networks[candidates[i].net].ssid, (int)candidates[i].rssi);
    }
  } else {
    Serial.println("No saved network found in scan, trying all in file order");
  }
}

void tryAvailableNetworks()
{
  if (candidateCount > 0) {
    Serial.printf("%d saved network(s) in range\n", candidateCount);
    for (int i = 0; i < candidateCount; i++) {
      Serial.printf("  %s: %d dBm\n", networks[candidates[i].net].ssid, (int)candidates[i].rssi);
    }
    for (int i = 0; i < candidateCount; i++) {
      if (tryConnect(networks[candidates[i].net], candidates[i].channel, candidates[i].bssid)) return;
    }
  } else {
    Serial.println("No saved network found in scan, trying all in file order");
    for (int i = 0; i < networkCount; i++) {
      if (tryConnect(networks[i])) return;
    }
  }

  Serial.println("All networks failed.");
}

bool isWifiConnected() {
  return WiFi.status() == WL_CONNECTED;
}

// True when a reconnect attempt is allowed: right away if none has been made
// yet, then at most once per WIFI_RETRY_INTERVAL.
bool wifiRetryDue() {
  return lastAttempt == 0 || millis() - lastAttempt >= WIFI_RETRY_INTERVAL;
}

// Retries the connection at most once per WIFI_RETRY_INTERVAL while
// disconnected. Returns true if it attempted a reconnect (i.e. it used the
// network this loop pass), so the caller can skip any other network work.
bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return false;
  if (!wifiRetryDue()) return false;
  lastAttempt = millis();
  Serial.println("Connecting to wifi");
  scanNetworks();
  tryAvailableNetworks();
  return true;
}

// Scans available networks, then connects. Halts on failure.
void setupWifi() {
  loadNetworks();
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
}
