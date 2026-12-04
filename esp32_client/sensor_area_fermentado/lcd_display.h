#pragma once
#include <LiquidCrystal_I2C.h>
#include "time.h"
#include <Wire.h>

// LCD on I2C bus 0 (Wire). The SHT41 has its own bus (Wire1).
#define LCD_SDA_PIN 8
#define LCD_SCL_PIN 9
LiquidCrystal_I2C lcd(0x27, 16, 2);

void lcdInit() {
  Wire.begin(LCD_SDA_PIN, LCD_SCL_PIN);
  lcd.init();
  lcd.backlight();
}

void lcdClear() {
  lcd.clear();
}

// Print `text` on `row`, padded with spaces to the full 16 columns so the
// previous contents are overwritten without a flickering lcd.clear().
void lcdPrintRow(int row, const char* text) {
  char buf[17];
  snprintf(buf, sizeof(buf), "%-16s", text);
  lcd.setCursor(0, row);
  lcd.print(buf);
}

void lcdShowNetwork(const char* ssid, int rssi) {
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print(ssid);
  lcd.setCursor(0, 1); lcd.print(rssi); lcd.print(" dBm");
}

void lcdShowTrying(const char* ssid) {
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print("Trying:");
  lcd.setCursor(0, 1); lcd.print(ssid);
}

void lcdShowConnected(const char* ssid) {
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print("Connected:");
  lcd.setCursor(0, 1); lcd.print(ssid);
}

void lcdShowNoWifi() {
  lcd.clear();
  lcd.print("No WiFi found");
}

void lcdShowSyncingTime() {
  lcd.clear();
  lcd.print("Syncing time...");
}

void lcdShowSensorError() {
  lcd.clear();
  lcd.print("SHT41 not found");
}

void lcdShowUploadResult(bool success, int count) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(success ? "Upload OK" : "Upload FAILED");
  lcd.setCursor(0, 1);
  lcd.print(count);
  lcd.print(" entries");
}

// Row 0: "11/16 10:21:05"
// Row 1: "25.1\xDF" "C   80.5%"  (\xDF is the degree sign on HD44780 LCDs)
void lcdShowReadings(const struct tm& timeinfo, float temp, float humidity) {
  char row[17];
  strftime(row, sizeof(row), "%m/%d %H:%M:%S", &timeinfo);
  lcdPrintRow(0, row);

  if (isnan(temp) || isnan(humidity)) {
    lcdPrintRow(1, "--.-\xDF" "C   --.-%");
  } else {
    snprintf(row, sizeof(row), "%4.1f\xDF" "C   %4.1f%%", temp, humidity);
    lcdPrintRow(1, row);
  }
}
