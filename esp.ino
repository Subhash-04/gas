#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// ================= USER SETTINGS =================
const char* WIFI_SSID     = "iPhone";
const char* WIFI_PASSWORD = "danushya05";

const long  TS_CHANNEL_ID = 3560832;
const char* TS_API_KEY    = "HJLYPXGCG3Y2O7MZ";

LiquidCrystal_I2C lcd(0x27, 16, 2);   // use 0x3F if the screen is blank

#define BUZZER_PIN D5
#define HX_DT      D6
#define HX_SCK     D7
#define MQ_PIN     A0

float CAL_FACTOR   = -22800.0;   // raw units per kg (negative if wires reversed)
float EMPTY_WEIGHT = 0.0;        // kg
float GAS_CAPACITY = 10.0;       // kg of gas that equals 100%
float MAX_WEIGHT   = 50.0;       // weight never goes above this (kg)

#define MQ_WARMUP_SEC   10
#define ZERO_HOLD_MS    5000     // after warm-up, show 0 kg / 0% for this long
#define WEIGHT_DEADBAND 0.05     // |weight| below this (kg) is shown as 0

int LEAK_DELTA = 150;
int LEAK_HYST  = 40;

#define UPLOAD_INTERVAL_MS 20000
// =================================================

bool  scaleOk    = false;
long  hxOffset   = 0;
long  hxRaw      = 0;
int   mqBaseline = 0;
int   mqValue    = 0;
float weightKg   = 0;
int   gasPercent = 0;
bool  leakActive = false;

unsigned long zeroUntil = 0;     // weight forced to 0 until this time
unsigned long tMQ = 0, tWeight = 0, tLCD = 0, tUpload = 0, tBeep = 0, tSerial = 0;
bool beepState = false;

// ---------- Own HX711 driver (never blocks forever) ----------
bool hxRead(long &out) {
  unsigned long t = millis();
  while (digitalRead(HX_DT) == HIGH) {          // chip ready when DT is LOW
    if (millis() - t > 1000) return false;      // timeout
    delay(1);
  }
  noInterrupts();
  long v = 0;
  for (int i = 0; i < 24; i++) {
    digitalWrite(HX_SCK, HIGH);
    delayMicroseconds(2);
    v = (v << 1) | digitalRead(HX_DT);
    digitalWrite(HX_SCK, LOW);
    delayMicroseconds(2);
  }
  digitalWrite(HX_SCK, HIGH);                   // 25th pulse = channel A, gain 128
  delayMicroseconds(2);
  digitalWrite(HX_SCK, LOW);
  interrupts();
  if (v & 0x800000) v |= 0xFF000000;            // sign extend
  out = v;
  return true;
}

bool hxAverage(int n, long &out) {
  long long sum = 0;
  int got = 0;
  for (int i = 0; i < n; i++) {
    long v;
    if (hxRead(v)) { sum += v; got++; }
  }
  if (got == 0) return false;
  out = (long)(sum / got);
  return true;
}

// ---------- Helpers ----------
int readMQ() {
  long sum = 0;
  for (int i = 0; i < 10; i++) { sum += analogRead(MQ_PIN); delay(2); }
  return sum / 10;
}

void lcdLine(uint8_t row, const char* text) {
  char buf[17];
  snprintf(buf, sizeof(buf), "%-16s", text);
  lcd.setCursor(0, row);
  lcd.print(buf);
}

void connectWiFi() {
  lcdLine(0, "Connecting WiFi");
  lcdLine(1, "");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();
  lcdLine(0, WiFi.status() == WL_CONNECTED ? "WiFi Connected" : "WiFi Failed");
  if (WiFi.status() == WL_CONNECTED) Serial.println(WiFi.localIP());
  delay(1000);
}

void warmupAndCalibrateMQ() {
  for (int s = MQ_WARMUP_SEC; s > 0; s--) {
    char b[17];
    snprintf(b, sizeof(b), "Wait: %ds", s);
    lcdLine(0, "MQ-6 Warming up");
    lcdLine(1, b);
    delay(1000);
  }
  long sum = 0;
  for (int i = 0; i < 50; i++) { sum += readMQ(); delay(50); }
  mqBaseline = sum / 50;
  Serial.printf("MQ baseline: %d\n", mqBaseline);
}

// Tare the scale AFTER warm-up so the reading starts exactly at zero
void tareScale() {
  lcdLine(0, "Taring scale...");
  lcdLine(1, "Keep it empty");
  Serial.println("Taring HX711 (keep platform empty)...");
  delay(1000);
  long base;
  if (hxAverage(10, base)) {
    hxOffset = base;
    scaleOk = true;
    Serial.printf("HX711 OK. Tare offset = %ld\n", hxOffset);
    lcdLine(0, "HX711 OK");
    lcdLine(1, "Tared");
  } else {
    scaleOk = false;
    Serial.println("HX711 NOT RESPONDING -> DT=D6, SCK=D7, VCC=3V3, GND, E+/E-/A+/A-");
    lcdLine(0, "HX711 NOT FOUND");
    lcdLine(1, "Check wiring");
  }
  delay(1500);
}

void sendToCloud() {
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    return;
  }
  WiFiClient client;
  HTTPClient http;
  String url = String("http://api.thingspeak.com/update?api_key=") + TS_API_KEY +
               "&field1=" + String(weightKg, 2) +
               "&field2=" + String(gasPercent) +
               "&field3=" + String(mqValue) +
               "&field4=" + String(leakActive ? 1 : 0);
  http.begin(client, url);
  http.setTimeout(5000);
  int code = http.GET();
  Serial.printf("Channel %ld -> ThingSpeak response: %d\n", TS_CHANNEL_ID, code);
  http.end();
}

void updateLCD() {
  char l1[24], l2[24];
  if (scaleOk) {
    snprintf(l1, sizeof(l1), "M:%-4d W:%5.2fkg", mqValue, weightKg);
    snprintf(l2, sizeof(l2), "Gas:%3d%% %s", gasPercent, leakActive ? "LEAK!!!" : "SAFE");
  } else {
    snprintf(l1, sizeof(l1), "M:%-4d %s", mqValue, leakActive ? "LEAK!!!" : "SAFE");
    snprintf(l2, sizeof(l2), "Scale ERROR");
  }
  lcdLine(0, l1);
  lcdLine(1, l2);
}

// ---------- Setup ----------
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== Smart LPG Monitor start ===");

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  pinMode(HX_SCK, OUTPUT);
  pinMode(HX_DT, INPUT);
  digitalWrite(HX_SCK, LOW);

  Wire.begin(D2, D1);
  lcd.init();
  lcd.backlight();
  lcdLine(0, "Smart LPG Mon.");
  lcdLine(1, "Starting...");
  delay(1500);

  connectWiFi();
  warmupAndCalibrateMQ();
  tareScale();                         // tare after warm-up -> weight starts at 0

  weightKg   = 0;
  gasPercent = 0;
  zeroUntil  = millis() + ZERO_HOLD_MS;   // hold 0 kg / 0% for a few seconds
  lcd.clear();
}

// ---------- Loop ----------
void loop() {
  unsigned long now = millis();

  // 1) MQ-6 + leak decision
  if (now - tMQ >= 300) {
    tMQ = now;
    mqValue = readMQ();
    int onLevel  = mqBaseline + LEAK_DELTA;
    int offLevel = onLevel - LEAK_HYST;
    if (!leakActive && mqValue >= onLevel)  leakActive = true;
    if (leakActive  && mqValue <  offLevel) leakActive = false;
  }

  // 2) Weight + gas %
  if (now - tWeight >= 1000) {
    tWeight = now;
    long avg;
    if (hxAverage(3, avg)) {
      if (!scaleOk) {            // chip came alive after boot
        hxOffset = avg;
        scaleOk = true;
        Serial.println("HX711 detected late and tared.");
      }
      hxRaw = avg;

      if ((long)(now - zeroUntil) < 0) {
        // Right after warm-up: always show zero
        weightKg   = 0;
        gasPercent = 0;
      } else {
        // fabs() on both: works even if the load cell wires are reversed
        float w = fabs((float)(avg - hxOffset)) / fabs(CAL_FACTOR);
        if (w < WEIGHT_DEADBAND) w = 0;        // remove tiny noise
        if (w > MAX_WEIGHT)      w = MAX_WEIGHT; // never above 50 kg
        weightKg = w;

        float pct = ((weightKg - EMPTY_WEIGHT) / GAS_CAPACITY) * 100.0;
        if (pct < 0)   pct = 0;
        if (pct > 100) pct = 100;
        gasPercent = (int)(pct + 0.5);
      }
    } else {
      scaleOk = false;
    }
  }

  // 3) Buzzer
  if (leakActive) {
    if (now - tBeep >= 200) {
      tBeep = now;
      beepState = !beepState;
      digitalWrite(BUZZER_PIN, beepState);
    }
  } else {
    digitalWrite(BUZZER_PIN, LOW);
    beepState = false;
  }

  // 4) LCD
  if (now - tLCD >= 500) {
    tLCD = now;
    updateLCD();
  }

  // 5) Cloud
  if (now - tUpload >= UPLOAD_INTERVAL_MS) {
    tUpload = now;
    sendToCloud();
  }

  // 6) Serial debug
  if (now - tSerial >= 1000) {
    tSerial = now;
    Serial.printf("MQ:%d (base %d) | HX raw:%ld offset:%ld delta:%ld | Weight:%.3f kg | Gas:%d%% | Leak:%d | Scale:%s\n",
                  mqValue, mqBaseline, hxRaw, hxOffset, hxRaw - hxOffset, weightKg, gasPercent, leakActive,
                  scaleOk ? "OK" : "ERR");
  }
}