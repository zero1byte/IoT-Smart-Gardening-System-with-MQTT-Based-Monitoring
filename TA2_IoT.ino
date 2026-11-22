
#include <Arduino.h>
#include <DHT.h>
#include <ESP32Servo.h>
#include <WiFi.h>
#include <PubSubClient.h>

// =================================
// PIN CONFIGURATION
// =================================

#define SOIL_PIN 34

#define DHT_PIN 4
#define DHT_TYPE DHT11

#define TRIG_PIN 5
#define ECHO_PIN 18

#define IR_PIN 19

#define SERVO_PIN 13

#define LED_R 25
#define LED_G 26
#define LED_B 27

// =================================
// WIFI AND MQTT CONFIGURATION
// =================================

const char* WIFI_SSID = "SABBATH H402_5G";
const char* WIFI_PASSWORD = "SABBATH@H402`";

const char* MQTT_SERVER = "192.168.1.33";
const int MQTT_PORT = 1883;

WiFiClient espClient;
PubSubClient mqttClient(espClient);

unsigned long lastMQTTAttempt = 0;

// =================================
// SENSOR CONFIGURATION
// =================================

// Calibrate using actual sensor readings
const int SOIL_DRY = 3000;
const int SOIL_WET = 1300;

const int DRY_THRESHOLD = 35;
const int WET_THRESHOLD = 45;

// Tank dimensions in cm
const float TANK_DEPTH = 20.0;

// Servo angles
const int VALVE_CLOSED = 0;
const int VALVE_OPEN = 90;

// Temperature warning
const float MAX_TEMPERATURE = 35.0;

// =================================
// OBJECTS
// =================================

DHT dht(DHT_PIN, DHT_TYPE);
Servo gardenServo;

// =================================
// VARIABLES
// =================================

int soilMoisture = 0;

float temperature = NAN;
float humidity = NAN;

float tankDistance = -1;
float waterLevel = -1;

bool irDetected = false;
bool valveOpen = false;

unsigned long lastRead = 0;

const unsigned long INTERVAL = 2500;

// =================================
// RGB LED CONTROL
// Common cathode assumption
// =================================

void setRGB(bool r, bool g, bool b) {

  digitalWrite(LED_R, r ? HIGH : LOW);
  digitalWrite(LED_G, g ? HIGH : LOW);
  digitalWrite(LED_B, b ? HIGH : LOW);

}

// =================================
// SOIL MOISTURE
// =================================

int readSoilMoisture() {

  long total = 0;

  for (int i = 0; i < 10; i++) {

    total += analogRead(SOIL_PIN);
    delay(10);

  }

  int raw = total / 10;

  int moisture = map(
    raw,
    SOIL_DRY,
    SOIL_WET,
    0,
    100
  );

  moisture = constrain(moisture, 0, 100);

  Serial.print("Soil Raw: ");
  Serial.println(raw);

  return moisture;

}

// =================================
// DHT11
// =================================

void readEnvironment() {

  temperature = dht.readTemperature();
  humidity = dht.readHumidity();

  if (isnan(temperature) || isnan(humidity)) {

    Serial.println("DHT11 ERROR");

    return;

  }

}

// =================================
// ULTRASONIC SENSOR
// =================================

float readDistance() {

  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);

  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);

  digitalWrite(TRIG_PIN, LOW);

  long duration = pulseIn(
    ECHO_PIN,
    HIGH,
    30000
  );

  if (duration == 0) return -1;

  return duration * 0.0343 / 2.0;

}

// =================================
// WATER LEVEL
// =================================

void readWaterLevel() {

  tankDistance = readDistance();

  if (
    tankDistance < 0 ||
    tankDistance > TANK_DEPTH
  ) {

    waterLevel = -1;

    Serial.println("TANK SENSOR ERROR");

    return;

  }

  waterLevel =
    ((TANK_DEPTH - tankDistance) /
    TANK_DEPTH) * 100.0;

  waterLevel = constrain(
    waterLevel,
    0.0,
    100.0
  );

}

// =================================
// IR SENSOR
// =================================

void readIR() {

  // Most IR modules are active LOW
  irDetected = (digitalRead(IR_PIN) == LOW);

}

// =================================
// SERVO CONTROL
// =================================

void openValve() {

  if (!valveOpen) {

    gardenServo.write(VALVE_OPEN);

    valveOpen = true;

    Serial.println("SERVO: OPEN");

  }

}

void closeValve() {

  if (valveOpen) {

    gardenServo.write(VALVE_CLOSED);

    valveOpen = false;

    Serial.println("SERVO: CLOSED");

  }

}

// =================================
// AUTOMATIC SERVO CONTROL
// =================================

void automaticControl() {

  // Invalid tank reading: close valve
  if (waterLevel < 0) {

    closeValve();

    return;

  }

  // Low water: close valve
  if (waterLevel < 15) {

    closeValve();

    return;

  }

  // Dry soil: open valve
  if (soilMoisture <= DRY_THRESHOLD) {

    openValve();

  }

  // Sufficiently wet soil: close valve
  else if (soilMoisture >= WET_THRESHOLD) {

    closeValve();

  }

}

// =================================
// RGB STATUS INDICATION
// =================================

void updateLED() {

  if (waterLevel < 0 || waterLevel < 15) {

    // Blue: Low water or sensor error
    setRGB(false, false, true);

  }

  else if (valveOpen) {

    // Red: Soil dry / valve open
    setRGB(true, false, false);

  }

  else if (
    !isnan(temperature) &&
    temperature > MAX_TEMPERATURE
  ) {

    // Yellow: High temperature
    setRGB(true, true, false);

  }

  else {

    // Green: Normal conditions
    setRGB(false, true, false);

  }

}

// =================================
// SERIAL DASHBOARD
// =================================

void displayData() {

  Serial.println();
  Serial.println("================================");
  Serial.println("     SMART GARDENING SYSTEM");
  Serial.println("================================");

  Serial.print("Soil Moisture: ");
  Serial.print(soilMoisture);
  Serial.println("%");

  Serial.print("Temperature: ");
  Serial.print(temperature);
  Serial.println(" C");

  Serial.print("Humidity: ");
  Serial.print(humidity);
  Serial.println("%");

  Serial.print("Tank Distance: ");
  Serial.print(tankDistance);
  Serial.println(" cm");

  Serial.print("Water Level: ");
  Serial.print(waterLevel);
  Serial.println("%");

  Serial.print("Servo Valve: ");
  Serial.println(valveOpen ? "OPEN" : "CLOSED");

  Serial.print("IR Detection: ");
  Serial.println(irDetected ? "DETECTED" : "CLEAR");

  Serial.println("================================");

}


// =================================
// MQTT CONNECTION
// =================================

void connectWiFi() {

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to WiFi");

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println("\nWiFi Connected!");
  Serial.println(WiFi.localIP());
}

void reconnectMQTT() {

  if (mqttClient.connected()) return;

  if (millis() - lastMQTTAttempt < 5000) return;

  lastMQTTAttempt = millis();

  Serial.print("Connecting to MQTT...");

  if (mqttClient.connect("SmartGardenESP32")) {

    Serial.println("Connected!");

  } else {

    Serial.print("Failed. State: ");
    Serial.println(mqttClient.state());

  }
}

// =================================
// PUBLISH SENSOR DATA
// =================================

void publishMQTTData() {

  if (!mqttClient.connected()) return;

  char buffer[20];

  // Soil moisture
  snprintf(buffer, sizeof(buffer), "%d", soilMoisture);
  mqttClient.publish("smartgarden/soil", buffer, true);

  // Temperature
  if (!isnan(temperature)) {
    snprintf(buffer, sizeof(buffer), "%.1f", temperature);
    mqttClient.publish("smartgarden/temperature", buffer, true);
  }

  // Humidity
  if (!isnan(humidity)) {
    snprintf(buffer, sizeof(buffer), "%.1f", humidity);
    mqttClient.publish("smartgarden/humidity", buffer, true);
  }

  // Water level
  snprintf(buffer, sizeof(buffer), "%.1f", waterLevel);
  mqttClient.publish("smartgarden/waterlevel", buffer, true);

  // Servo status
  mqttClient.publish(
    "smartgarden/servo",
    valveOpen ? "OPEN" : "CLOSED",
    true
  );

  // IR sensor
  mqttClient.publish(
    "smartgarden/ir",
    irDetected ? "DETECTED" : "CLEAR",
    true
  );

  Serial.println("MQTT: Data published");

}

// =================================
// SETUP
// =================================

void setup() {
  // Start WiFi
connectWiFi();

// Configure MQTT
mqttClient.setServer(MQTT_SERVER, MQTT_PORT);

  Serial.begin(115200);

  pinMode(SOIL_PIN, INPUT);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);

  pinMode(IR_PIN, INPUT);

  pinMode(LED_R, OUTPUT);
  pinMode(LED_G, OUTPUT);
  pinMode(LED_B, OUTPUT);

  dht.begin();

  gardenServo.setPeriodHertz(50);

  gardenServo.attach(
    SERVO_PIN,
    500,
    2400
  );

  gardenServo.write(VALVE_CLOSED);

  setRGB(false, false, false);

  Serial.println();
  Serial.println("SMART GARDENING SYSTEM STARTED");

}

// =================================
// MAIN LOOP
// =================================

void loop() {
  // Maintain MQTT connection
if (WiFi.status() == WL_CONNECTED) {

  if (!mqttClient.connected()) {
    reconnectMQTT();
  }

  mqttClient.loop();


  if (millis() - lastRead >= INTERVAL) {

    lastRead = millis();

    soilMoisture = readSoilMoisture();

    readEnvironment();

    readWaterLevel();

    readIR();

    automaticControl();

    updateLED();

    displayData();
    publishMQTTData();

  }

}
}
