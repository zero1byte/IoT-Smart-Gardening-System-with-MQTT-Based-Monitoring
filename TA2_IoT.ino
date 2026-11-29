#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <DHT.h>

// =====================================================
// SMART GARDEN v3 - ESP32-WROOM (main controller)
//
// Sensors : DHT11, Soil moisture (LM393 comparator module), HC-SR04 (water tank)
// Soil    : Green LED = soil moisture perfect, Red LED = not in standard range
// Tank    : Keyes RGB module (common cathode)
//             GREEN          = tank OK
//             RED flashing   = tank LOW alert (max 1 minute, or until OFF command)
//             RED solid      = tank still LOW (alert finished / switched off)
//             YELLOW (R+G)   = tank sensor error (blue is too dim on 3.3V logic)
// Power   : HC-SR04 gets 5V from Arduino UNO (UNO GND shared with ESP32 GND)
//
// SERIAL LOG TAGS (115200 baud):
//   [BOOT] [WIFI] [MQTT] [SOIL] [DHT] [TANK] [LED] [RGB] [ALERT] [DIAG] [CMD]
// =====================================================

// ---------- Wi-Fi / MQTT ----------
const char* WIFI_SSID     = "YOUR_WIFI_NAME";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char* MQTT_SERVER   = "192.168.1.33";
const uint16_t MQTT_PORT  = 1883;

const char* T_SOIL        = "smartgarden/soil";          // % (0-100, -1 = sensor error)
const char* T_SOIL_STATE  = "smartgarden/soilstate";     // DRY / WET
const char* T_TEMP        = "smartgarden/temperature";
const char* T_HUM         = "smartgarden/humidity";
const char* T_WATER       = "smartgarden/waterlevel";    // % (-1 = sensor error)
const char* T_TANK_STATUS = "smartgarden/tankstatus";    // OK / LOW / ERROR
const char* T_GARDEN      = "smartgarden/garden";        // GOOD / ATTENTION (soil based)
const char* T_BUZZER      = "smartgarden/buzzer";        // ON / OFF  = tank alert flashing (topic name kept for your dashboard)
const char* T_BUZZER_CMD  = "smartgarden/buzzer/cmd";    // send OFF here to stop the alert
const char* T_STATUS      = "smartgarden/status";        // online / offline

WiFiClient espClient;
PubSubClient mqttClient(espClient);

unsigned long lastWiFiAttempt = 0;
unsigned long lastMQTTAttempt = 0;
const unsigned long WIFI_RETRY_INTERVAL = 10000;
const unsigned long MQTT_RETRY_INTERVAL = 5000;

// ---------- Pins ----------
#define SOIL_AO_PIN   34
#define SOIL_DO_PIN   27
#define DHT_PIN        4
#define DHT_TYPE   DHT11
#define TRIG_PIN       5
#define ECHO_PIN      18
#define LED_RED       25   // soil: not standard
#define LED_GREEN     26   // soil: perfect
#define RGB_R         19   // tank RGB module: R
#define RGB_G         21   // tank RGB module: G
#define RGB_B         22   // tank RGB module: B

// ---------- Calibration ----------
const int SOIL_DRY_RAW = 3000;
const int SOIL_WET_RAW = 1300;
const int SOIL_MIN_OK  = 40;     // % below = too dry  -> RED
const int SOIL_MAX_OK  = 70;     // % above = too wet  -> RED
const int SOIL_DO_DRY_LEVEL = HIGH;
const int SOIL_RAW_VALID_MIN = 50;
const int SOIL_RAW_VALID_MAX = 4090;

const float TANK_DEPTH_CM     = 20.0;
const float LOW_WATER_PCT     = 20.0;
const float RECOVER_WATER_PCT = 30.0;

const unsigned long ALERT_MAX_MS = 60000UL;   // flashing alert lasts max 1 minute
const unsigned long FLASH_ON_MS  = 500;
const unsigned long FLASH_OFF_MS = 500;
const bool HOLD_RED_AFTER_ALERT  = true;      // keep solid red while tank is still low

#define BOOT_SELF_TEST true

// ---------- State ----------
DHT dht(DHT_PIN, DHT_TYPE);

int   soilRaw = 0;
int   soilMoisture = 0;
bool  soilValid = false;
bool  soilDigitalDry = false;
float temperature = NAN;
float humidity = NAN;
float waterLevel = -1;
float tankDistance = -1;
const char* tankFault = "";    // "", "NO_ECHO", "OUT_OF_RANGE"

bool tankLow = false;          // tank currently below threshold (latched until refill)
bool lowWaterAlarmArmed = true;
bool alertActive = false;      // flashing alert running
bool flashOn = false;
unsigned long alertStart = 0;
unsigned long lastFlashToggle = 0;

unsigned long lastRead = 0;
const unsigned long INTERVAL = 2500;
unsigned long cycleCount = 0;
unsigned long publishFails = 0;
bool ledMismatch = false;

// =====================================================
// RGB MODULE (common cathode: HIGH = color on)
// =====================================================
void rgbSet(bool r, bool g, bool b) {
  digitalWrite(RGB_R, r ? HIGH : LOW);
  digitalWrite(RGB_G, g ? HIGH : LOW);
  digitalWrite(RGB_B, b ? HIGH : LOW);
}

const char* rgbName = "OFF";

// Steady (non-flashing) colour for the current tank state
void applyTankColor() {
  if (alertActive) return;  // flashing handled in updateAlert()
  if (waterLevel < 0)                         { rgbSet(1, 1, 0); rgbName = "YELLOW (sensor error)"; }
  else if (tankLow && HOLD_RED_AFTER_ALERT)   { rgbSet(1, 0, 0); rgbName = "RED solid (tank low)"; }
  else if (!tankLow)                          { rgbSet(0, 1, 0); rgbName = "GREEN (tank ok)"; }
  else                                        { rgbSet(0, 0, 0); rgbName = "OFF"; }
}

void publishText(const char* topic, const char* value, bool retain = true) {
  if (!mqttClient.connected()) return;
  if (!mqttClient.publish(topic, value, retain)) {
    publishFails++;
    Serial.printf("[MQTT] publish FAILED: %s\n", topic);
  }
}

// =====================================================
// TANK ALERT (flashing red, max 1 minute)
// =====================================================
void startAlert() {
  alertActive = true;
  alertStart = millis();
  lastFlashToggle = millis();
  flashOn = true;
  rgbSet(1, 0, 0);
  rgbName = "RED flashing (ALERT)";
  publishText(T_BUZZER, "ON");
  Serial.printf("[ALERT] START - tank %.1f%% < %.0f%% (flashes up to %lus)\n",
                waterLevel, LOW_WATER_PCT, ALERT_MAX_MS / 1000);
}

void stopAlert(const char* reason) {
  if (!alertActive) return;
  alertActive = false;
  publishText(T_BUZZER, "OFF");
  Serial.printf("[ALERT] STOP - reason: %s\n", reason);
  applyTankColor();
}

void updateAlert() {
  if (!alertActive) return;
  unsigned long now = millis();
  if (now - alertStart >= ALERT_MAX_MS) { stopAlert("1 minute timeout"); return; }
  unsigned long wait = flashOn ? FLASH_ON_MS : FLASH_OFF_MS;
  if (now - lastFlashToggle >= wait) {
    lastFlashToggle = now;
    flashOn = !flashOn;
    rgbSet(flashOn, 0, 0);
  }
}

// =====================================================
// MQTT COMMAND CALLBACK
// =====================================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  char msg[16];
  unsigned int n = length < sizeof(msg) - 1 ? length : sizeof(msg) - 1;
  memcpy(msg, payload, n);
  msg[n] = '\0';
  Serial.printf("[MQTT] RX  topic=%s  payload=%s\n", topic, msg);

  if (strcmp(topic, T_BUZZER_CMD) == 0) {
    if (strcasecmp(msg, "OFF") == 0) {
      if (alertActive) stopAlert("user OFF command");
      else Serial.println("[ALERT] OFF command ignored (alert not active)");
    } else {
      Serial.println("[ALERT] unknown command (only OFF is supported)");
    }
  }
}

// =====================================================
// WIFI + MQTT
// =====================================================
void startWiFi() {
  Serial.printf("[WIFI] connecting to \"%s\" ...\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWiFiAttempt = millis();
}

void maintainWiFi() {
  static bool wasConnected = false;
  bool now = (WiFi.status() == WL_CONNECTED);
  if (now && !wasConnected) {
    Serial.printf("[WIFI] CONNECTED  ip=%s  rssi=%d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else if (!now && wasConnected) {
    Serial.println("[WIFI] LOST connection");
  }
  wasConnected = now;
  if (now) return;

  if (millis() - lastWiFiAttempt >= WIFI_RETRY_INTERVAL) {
    Serial.printf("[WIFI] still disconnected (status=%d) - retrying\n", WiFi.status());
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    lastWiFiAttempt = millis();
  }
}

const char* mqttStateText(int s) {
  switch (s) {
    case -4: return "timeout";
    case -3: return "connection lost";
    case -2: return "cannot reach broker (check IP/port/firewall)";
    case -1: return "disconnected";
    case 1:  return "bad protocol";
    case 2:  return "bad client id";
    case 3:  return "broker unavailable";
    case 4:  return "bad credentials";
    case 5:  return "not authorised";
    default: return "unknown";
  }
}

void maintainMQTT() {
  static bool wasConnected = false;
  bool now = mqttClient.connected();
  if (!now && wasConnected) Serial.println("[MQTT] LOST connection");
  wasConnected = now;

  if (WiFi.status() != WL_CONNECTED || now) return;
  if (millis() - lastMQTTAttempt < MQTT_RETRY_INTERVAL) return;
  lastMQTTAttempt = millis();

  Serial.printf("[MQTT] connecting to %s:%u ...\n", MQTT_SERVER, MQTT_PORT);
  if (mqttClient.connect("SmartGardenESP32", nullptr, nullptr, T_STATUS, 0, true, "offline")) {
    Serial.printf("[MQTT] CONNECTED, subscribed to %s\n", T_BUZZER_CMD);
    mqttClient.subscribe(T_BUZZER_CMD);
    publishText(T_STATUS, "online");
    publishText(T_BUZZER, alertActive ? "ON" : "OFF");
    wasConnected = true;
  } else {
    int st = mqttClient.state();
    Serial.printf("[MQTT] connect FAILED rc=%d (%s)\n", st, mqttStateText(st));
  }
}

void publishNumber(const char* topic, float value, int decimals = 1) {
  if (!mqttClient.connected()) return;
  char payload[24];
  if (decimals == 0) snprintf(payload, sizeof(payload), "%d", (int)value);
  else dtostrf(value, 0, decimals, payload);
  if (!mqttClient.publish(topic, payload, true)) {
    publishFails++;
    Serial.printf("[MQTT] publish FAILED: %s\n", topic);
  }
}

// =====================================================
// SENSORS
// =====================================================
void readSoil() {
  long total = 0;
  for (int i = 0; i < 10; i++) { total += analogRead(SOIL_AO_PIN); delay(10); }
  soilRaw = total / 10;
  soilDigitalDry = (digitalRead(SOIL_DO_PIN) == SOIL_DO_DRY_LEVEL);

  soilValid = (soilRaw >= SOIL_RAW_VALID_MIN && soilRaw <= SOIL_RAW_VALID_MAX);
  if (soilValid) {
    soilMoisture = constrain(map(soilRaw, SOIL_DRY_RAW, SOIL_WET_RAW, 0, 100), 0, 100);
  } else {
    soilMoisture = -1;
  }
}

void readEnvironment() {
  temperature = dht.readTemperature();
  humidity = dht.readHumidity();
}

float readDistanceOnce() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);
  long duration = pulseIn(ECHO_PIN, HIGH, 30000);
  if (duration == 0) return -1;
  return duration * 0.0343 / 2.0;
}

float readDistance() {
  float a[3];
  int count = 0;
  for (int i = 0; i < 3; i++) {
    float d = readDistanceOnce();
    if (d > 0) a[count++] = d;
    delay(30);
  }
  if (count == 0) return -1;
  for (int i = 0; i < count - 1; i++)
    for (int j = i + 1; j < count; j++)
      if (a[j] < a[i]) { float t = a[i]; a[i] = a[j]; a[j] = t; }
  return a[count / 2];
}

void readWaterLevel() {
  tankDistance = readDistance();
  tankFault = "";
  if (tankDistance < 0) {
    waterLevel = -1;
    tankFault = "NO_ECHO";
    return;
  }
  if (tankDistance > TANK_DEPTH_CM + 5.0) {
    waterLevel = -1;
    tankFault = "OUT_OF_RANGE";
    return;
  }
  waterLevel = constrain(((TANK_DEPTH_CM - tankDistance) / TANK_DEPTH_CM) * 100.0, 0.0, 100.0);
}

// =====================================================
// LOGIC
// =====================================================
// Soil LEDs depend ONLY on soil moisture. Invalid soil reading = RED.
bool gardenNeedsAttention() {
  if (!soilValid) return true;
  return (soilMoisture < SOIL_MIN_OK) || (soilMoisture > SOIL_MAX_OK);
}

void checkWaterAlarm() {
  if (waterLevel < 0) {            // sensor error: stop flashing, show YELLOW
    if (alertActive) stopAlert("tank sensor error");
    return;
  }
  if (waterLevel < LOW_WATER_PCT) {
    tankLow = true;
    if (lowWaterAlarmArmed) {
      lowWaterAlarmArmed = false;  // one flashing alert per low-water event
      startAlert();
    }
  } else if (waterLevel >= RECOVER_WATER_PCT) {
    if (tankLow) Serial.println("[TANK] refilled - alert re-armed");
    tankLow = false;
    lowWaterAlarmArmed = true;
    if (alertActive) stopAlert("tank refilled");
  }
}

void updateLEDs() {
  bool red = gardenNeedsAttention();
  pinMode(LED_RED, OUTPUT);     // re-assert in case Wi-Fi/ADC code changed the pad mode
  pinMode(LED_GREEN, OUTPUT);
  digitalWrite(LED_RED,   red ? HIGH : LOW);
  digitalWrite(LED_GREEN, red ? LOW : HIGH);
}

const char* tankStatusText() {
  if (waterLevel < 0) return "ERROR";
  return tankLow ? "LOW" : "OK";
}

// =====================================================
// LOGGING
// =====================================================
void logCycle() {
  Serial.printf("\n---------- CYCLE #%lu  (uptime %lus) ----------\n", cycleCount, millis() / 1000);

  // SOIL
  if (soilValid) {
    const char* band = soilMoisture < SOIL_MIN_OK ? "TOO DRY" :
                       soilMoisture > SOIL_MAX_OK ? "TOO WET" : "PERFECT";
    Serial.printf("[SOIL]  OK    raw=%d  moisture=%d%%  band=%s (std %d-%d%%)  DO=%s\n",
                  soilRaw, soilMoisture, band, SOIL_MIN_OK, SOIL_MAX_OK,
                  soilDigitalDry ? "DRY" : "WET");
  } else {
    Serial.printf("[SOIL]  FAIL  raw=%d (valid %d-%d)  DO=%s\n",
                  soilRaw, SOIL_RAW_VALID_MIN, SOIL_RAW_VALID_MAX,
                  soilDigitalDry ? "DRY" : "WET");
  }

  // DHT
  if (isnan(temperature) || isnan(humidity)) {
    Serial.println("[DHT]   FAIL  no data from DHT11");
  } else {
    Serial.printf("[DHT]   OK    temp=%.1f C  humidity=%.1f%%\n", temperature, humidity);
  }

  // TANK
  if (waterLevel >= 0) {
    Serial.printf("[TANK]  OK    distance=%.1f cm  level=%.1f%%  status=%s  alert=%s\n",
                  tankDistance, waterLevel, tankStatusText(),
                  lowWaterAlarmArmed ? "armed" : "latched (waiting refill)");
  } else {
    Serial.printf("[TANK]  FAIL  %s  (distance=%.1f cm)\n", tankFault, tankDistance);
  }

  // SOIL LEDs (reads the real output pins back)
  bool wantRed = gardenNeedsAttention();
  bool redPad = digitalRead(LED_RED), greenPad = digitalRead(LED_GREEN);
  ledMismatch = (redPad != wantRed) || (greenPad != !wantRed);
  Serial.printf("[LED]   %s  RED(GPIO%d)=%s  GREEN(GPIO%d)=%s  -> commanded %s\n",
                ledMismatch ? "MISMATCH" : "OK      ",
                LED_RED, redPad ? "HIGH" : "LOW",
                LED_GREEN, greenPad ? "HIGH" : "LOW",
                wantRed ? "RED on" : "GREEN on");

  // TANK RGB
  Serial.printf("[RGB]   tank indicator: %s\n", rgbName);
  if (alertActive) {
    unsigned long left = (ALERT_MAX_MS - (millis() - alertStart)) / 1000;
    Serial.printf("[ALERT] ACTIVE  %lus left (send OFF to %s to stop)\n", left, T_BUZZER_CMD);
  } else {
    Serial.println("[ALERT] idle");
  }

  // NETWORK
  Serial.printf("[WIFI]  %s  rssi=%d dBm\n",
                WiFi.status() == WL_CONNECTED ? "CONNECTED" : "DISCONNECTED",
                WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);
  Serial.printf("[MQTT]  %s  publishFails=%lu\n",
                mqttClient.connected() ? "CONNECTED" : "DISCONNECTED", publishFails);
}

void logDiagnostics() {
  int problems = 0;
  Serial.println("[DIAG] ------------------------------------------");

  if (!soilValid) {
    problems++;
    if (soilRaw < SOIL_RAW_VALID_MIN)
      Serial.println("[DIAG] SOIL AO reads ~0 -> AO wire not on GPIO34, module VCC not on 3V3, or GND open.");
    else
      Serial.println("[DIAG] SOIL AO reads max (4095) -> AO shorted to 3V3 or floating; check AO wire.");
  }
  if (isnan(temperature) || isnan(humidity)) {
    problems++;
    Serial.println("[DIAG] DHT11 no data -> check DATA on GPIO4, VCC on 3V3, GND, 10k pull-up (bare sensor).");
  }
  if (waterLevel < 0) {
    problems++;
    if (strcmp(tankFault, "NO_ECHO") == 0) {
      Serial.println("[DIAG] HC-SR04 no echo -> check: 5V from UNO reaches VCC, UNO GND tied to ESP32 GND,");
      Serial.println("[DIAG]   TRIG on GPIO5, ECHO via 1k/2k divider to GPIO18 (swap TRIG/ECHO if reversed).");
    } else {
      Serial.printf("[DIAG] HC-SR04 reads %.1f cm (tank depth %.0f cm) -> sensor aimed wrong or depth setting off.\n",
                    tankDistance, TANK_DEPTH_CM);
    }
  }
  if (WiFi.status() != WL_CONNECTED) {
    problems++;
    Serial.println("[DIAG] Wi-Fi down -> check SSID/password, 2.4 GHz network, signal strength.");
  } else if (!mqttClient.connected()) {
    problems++;
    Serial.printf("[DIAG] MQTT down -> broker %s:%u unreachable (rc=%d %s).\n",
                  MQTT_SERVER, MQTT_PORT, mqttClient.state(), mqttStateText(mqttClient.state()));
  }
  if (ledMismatch) {
    problems++;
    Serial.println("[DIAG] Soil LED pin does NOT follow the command -> GPIO25/26 pulled to GND (short / wrong row).");
  }

  if (problems == 0) Serial.println("[DIAG] All sensors + network OK");
  else Serial.printf("[DIAG] %d problem(s) found above\n", problems);
  Serial.println("[DIAG] ------------------------------------------");
}

void publishSensorData() {
  if (!mqttClient.connected()) {
    Serial.println("[MQTT] skipped publish (offline)");
    return;
  }
  publishNumber(T_SOIL, soilMoisture, 0);
  publishText(T_SOIL_STATE, soilDigitalDry ? "DRY" : "WET");
  if (!isnan(temperature)) publishNumber(T_TEMP, temperature, 1);
  if (!isnan(humidity))    publishNumber(T_HUM, humidity, 1);
  publishNumber(T_WATER, waterLevel, 1);
  publishText(T_TANK_STATUS, tankStatusText());
  publishText(T_GARDEN, gardenNeedsAttention() ? "ATTENTION" : "GOOD");
  publishText(T_BUZZER, alertActive ? "ON" : "OFF");
  Serial.println("[MQTT] sensor data published");
}

// =====================================================
// TESTS
// =====================================================
void ledTest(uint16_t holdMs) {
  const uint8_t pins[2] = { LED_RED, LED_GREEN };
  const char* names[2]  = { "RED", "GREEN" };
  for (int i = 0; i < 2; i++) {
    digitalWrite(pins[i], HIGH);
    delay(150);
    bool pad = digitalRead(pins[i]);
    Serial.printf("[LED]   %s (GPIO%d) driven HIGH -> pad reads %s\n", names[i], pins[i], pad ? "HIGH" : "LOW");
    delay(holdMs);
    digitalWrite(pins[i], LOW);
  }
}

void rgbTest(uint16_t holdMs) {
  Serial.println("[RGB]   test: RED, GREEN, BLUE, WHITE");
  Serial.println("[RGB]   RED   (GPIO19)"); rgbSet(1, 0, 0); delay(holdMs);
  Serial.println("[RGB]   GREEN (GPIO21)"); rgbSet(0, 1, 0); delay(holdMs);
  Serial.println("[RGB]   BLUE  (GPIO22)"); rgbSet(0, 0, 1); delay(holdMs);
  Serial.println("[RGB]   WHITE");          rgbSet(1, 1, 1); delay(holdMs);
  rgbSet(0, 0, 0);
  rgbName = "OFF";
}

void bootSelfTest() {
  Serial.println("[BOOT] self-test: soil LEDs, then tank RGB ...");
  ledTest(700);
  rgbTest(600);
  Serial.println("[BOOT] self-test done. Type 'h' in the Serial Monitor for test commands.");
}

void handleSerialCommands() {
  while (Serial.available()) {
    char c = Serial.read();
    switch (c) {
      case 'h':
        Serial.println("[CMD] r=RGB test | l=soil LED test | f=force tank-low alert | s=stop alert");
        break;
      case 'r': if (!alertActive) { rgbTest(1000); applyTankColor(); } break;
      case 'l': ledTest(2000); updateLEDs(); break;
      case 'f':
        Serial.println("[CMD] forcing tank-low alert (flashes up to 60 s)");
        tankLow = true;
        lowWaterAlarmArmed = false;
        if (!alertActive) startAlert();
        break;
      case 's': stopAlert("serial command"); break;
      default: break;
    }
  }
}

// =====================================================
// SETUP / LOOP
// =====================================================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n[BOOT] ===== SMART GARDEN v3 =====");
  Serial.printf("[BOOT] pins: SOIL_AO=%d SOIL_DO=%d DHT=%d TRIG=%d ECHO=%d RED=%d GREEN=%d RGB(R,G,B)=%d,%d,%d\n",
                SOIL_AO_PIN, SOIL_DO_PIN, DHT_PIN, TRIG_PIN, ECHO_PIN, LED_RED, LED_GREEN, RGB_R, RGB_G, RGB_B);

  pinMode(SOIL_AO_PIN, INPUT);
  pinMode(SOIL_DO_PIN, INPUT);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(LED_RED, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(RGB_R, OUTPUT);
  pinMode(RGB_G, OUTPUT);
  pinMode(RGB_B, OUTPUT);
  digitalWrite(LED_RED, LOW);
  digitalWrite(LED_GREEN, LOW);
  rgbSet(0, 0, 0);

  dht.begin();

#if BOOT_SELF_TEST
  bootSelfTest();
#endif

  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(256);
  mqttClient.setKeepAlive(30);

  startWiFi();
}

void loop() {
  maintainWiFi();
  maintainMQTT();
  mqttClient.loop();
  updateAlert();
  handleSerialCommands();

  if (millis() - lastRead >= INTERVAL) {
    lastRead = millis();
    cycleCount++;

    readSoil();
    readEnvironment();
    readWaterLevel();

    checkWaterAlarm();
    applyTankColor();
    updateLEDs();

    logCycle();
    logDiagnostics();
    publishSensorData();
  }
}
