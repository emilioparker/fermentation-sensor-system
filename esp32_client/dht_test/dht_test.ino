// DHT11 diagnostic: compares two libraries and dumps raw pulse timings.
// Wire the sensor to DHT_PIN (GPIO4 on the S3, same as the main sketch).
#include <DHT.h>     // Adafruit
#include <DHT11.h>   // Dhruba Saha

#define DHT_PIN 4

DHT adafruit(DHT_PIN, DHT11);
// Adafruit's DHT.h declares a constant named DHT11, which hides the DHT11
// class from the other library; "class DHT11" refers to the class explicitly.
class DHT11 alt(DHT_PIN);

// ---- Test 3: raw pulse dump --------------------------------------------
// Sends the start signal, then times every LOW/HIGH level with micros().
// A healthy DHT11 shows: ~80us LOW + ~80us HIGH (response), then 40 bits of
// ~50us LOW followed by HIGH of ~26us (a 0) or ~70us (a 1).
void rawDump() {
  const int N = 90;
  uint16_t len[N];
  uint8_t lvl[N];
  int n = 0;

  pinMode(DHT_PIN, OUTPUT);
  digitalWrite(DHT_PIN, LOW);
  delay(20);                         // start signal (>18 ms)
  pinMode(DHT_PIN, INPUT_PULLUP);    // release the line

  noInterrupts();
  uint32_t t0 = micros();
  int level = digitalRead(DHT_PIN);
  while (n < N) {
    uint32_t start = micros();
    while (digitalRead(DHT_PIN) == level) {
      if (micros() - start > 300) { n = N; break; }  // line stuck: stop
    }
    if (n >= N) break;
    len[n] = micros() - start;
    lvl[n] = level;
    level = !level;
    n++;
  }
  interrupts();

  Serial.println("Raw levels (L/H : microseconds):");
  for (int i = 0; i < n; i++) {
    Serial.printf("%c%3u ", lvl[i] ? 'H' : 'L', len[i]);
    if (i % 10 == 9) Serial.println();
  }
  Serial.printf("\n%d levels captured (a full frame is ~84)\n", n);
}

void setup() {
  Serial.begin(115200);
  delay(2000);                       // DHT11 needs ~1 s after power-up
  adafruit.begin();
}

void loop() {
  Serial.println("\n==============================");

  // ---- Test 1: Adafruit library with different pull-up times -----------
  const uint8_t pulls[] = {55, 30, 80};
  for (uint8_t p : pulls) {
    adafruit.begin(p);
    delay(2100);                     // Adafruit caches reads for 2 s
    float h = adafruit.readHumidity(true);
    float t = adafruit.readTemperature(false, true);
    Serial.printf("Adafruit pullTime=%2u us: %.1f C, %.1f %%RH\n", p, t, h);
  }

  // ---- Test 2: the other library (different timing code) ---------------
  delay(2000);
  int t = 0, h = 0;
  int r = alt.readTemperatureHumidity(t, h);
  if (r == 0) Serial.printf("DHT11 lib: %d C, %d %%RH\n", t, h);
  else        Serial.printf("DHT11 lib error: %s\n", DHT11::getErrorString(r).c_str());

  delay(2000);
  rawDump();

  delay(3000);
}
