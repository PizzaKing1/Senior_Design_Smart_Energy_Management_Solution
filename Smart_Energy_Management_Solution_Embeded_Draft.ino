#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <math.h>

// ==================================================
// SYSTEM SETTINGS
// ==================================================

#define CHANNELS 3

const char* WIFI_SSID = "YOUR_WIFI";
const char* WIFI_PASSWORD = "YOUR_PASSWORD";

const char* CONFIG_URL =
  "http://YOUR_SERVER/api/config";

const char* LOG_URL =
  "http://YOUR_SERVER/api/log";

const char* RESET_TOKEN =
  "CHANGE_THIS_SECRET";

// GPIO assignment
const int voltagePins[CHANNELS] = {
  34, 33, 32
};

const int currentPins[CHANNELS] = {
  35, 36, 39
};

const int relayPins[CHANNELS] = {
  25, 26, 27
};

// Change if your relay driver is active LOW.
const int RELAY_ON = HIGH;
const int RELAY_OFF = LOW;

// ==================================================
// CONFIGURATION
// ==================================================

struct ChannelConfig {

  float R1;
  float R2;

  float shuntOhms;
  float amplifierGain;
  float zeroVoltage;

  float maxCurrent;
  float maxPower;

  // Conservative power reservation for startup.
  float startupPower;

  float maxVoltage;

  int priority;
};

ChannelConfig cfg[CHANNELS];

// Global limits
float systemMaxPower = 100.0;
float systemMaxCurrent = 10.0;

// Maximum configured operating voltage.
// Must be set to match the actual supply.
float systemMaxVoltage = 24.0;

// ==================================================
// CHANNEL STATE
// ==================================================

struct ChannelState {

  float voltage = 0;
  float current = 0;
  float power = 0;

  bool enabled = false;
  bool fault = false;

  String faultReason = "NONE";
};

ChannelState ch[CHANNELS];

bool systemFault = false;
bool configurationValid = false;

// ==================================================
// TIMERS
// ==================================================

unsigned long lastMeasurement = 0;
unsigned long lastLog = 0;
unsigned long lastConfig = 0;
unsigned long lastActivation = 0;

const unsigned long MEASURE_INTERVAL = 250;
const unsigned long LOG_INTERVAL = 5000;
const unsigned long CONFIG_INTERVAL = 30000;

const unsigned long STARTUP_SETTLE_MS = 1000;
const unsigned long STARTUP_GAP_MS = 1500;

// ==================================================
// ADC
// ==================================================

const float ADC_REFERENCE = 3.3;
const int ADC_MAX = 4095;

// ==================================================
// CONFIGURATION DEFAULTS
// ==================================================

void loadDefaults() {

  for (int i = 0; i < CHANNELS; i++) {

    cfg[i].R1 = 10000.0;
    cfg[i].R2 = 4700.0;

    cfg[i].shuntOhms = 0.01;
    cfg[i].amplifierGain = 50.0;
    cfg[i].zeroVoltage = 0.0;

    cfg[i].maxCurrent = 3.0;
    cfg[i].maxPower = 30.0;

    cfg[i].startupPower = 10.0;

    cfg[i].maxVoltage = 24.0;

    cfg[i].priority = i + 1;
  }
}

// ==================================================
// RELAY CONTROL
// ==================================================

void relayOff(int i) {

  digitalWrite(relayPins[i], RELAY_OFF);

  ch[i].enabled = false;
}

void relayOn(int i) {

  digitalWrite(relayPins[i], RELAY_ON);

  ch[i].enabled = true;
}

void allRelaysOff() {

  for (int i = 0; i < CHANNELS; i++) {
    relayOff(i);
  }
}

// ==================================================
// ADC READING
// ==================================================

float readADC(int pin) {

  uint32_t total = 0;

  const int samples = 16;

  for (int i = 0; i < samples; i++) {

    total += analogRead(pin);

    delayMicroseconds(200);
  }

  float average = (float)total / samples;

  return average * ADC_REFERENCE / ADC_MAX;
}

// ==================================================
// VOLTAGE MEASUREMENT
// ==================================================

float readVoltage(int i) {

  float adcVoltage = readADC(voltagePins[i]);

  return adcVoltage *
    ((cfg[i].R1 + cfg[i].R2) / cfg[i].R2);
}

// ==================================================
// CURRENT MEASUREMENT
// ==================================================

float readCurrent(int i) {

  float amplifierVoltage =
    readADC(currentPins[i]);

  float amplifierOffset =
    cfg[i].zeroVoltage;

  float shuntVoltage =
    (amplifierVoltage - amplifierOffset) /
    cfg[i].amplifierGain;

  float current =
    shuntVoltage / cfg[i].shuntOhms;

  // Small zero-current noise suppression.
  if (fabs(current) < 0.03) {
    current = 0;
  }

  return current;
}

// ==================================================
// MEASURE ALL CHANNELS
// ==================================================

void measureAll() {

  for (int i = 0; i < CHANNELS; i++) {

    ch[i].voltage = readVoltage(i);

    ch[i].current = readCurrent(i);

    ch[i].power =
      ch[i].voltage * ch[i].current;
  }
}

// ==================================================
// POWER CALCULATIONS
// ==================================================

float getTotalPower() {

  float total = 0;

  for (int i = 0; i < CHANNELS; i++) {

    if (ch[i].enabled) {
      total += ch[i].power;
    }
  }

  return total;
}

float getTotalCurrent() {

  float total = 0;

  for (int i = 0; i < CHANNELS; i++) {

    if (ch[i].enabled) {
      total += fabs(ch[i].current);
    }
  }

  return total;
}

float getReservedPower() {

  float reserved = getTotalPower();

  for (int i = 0; i < CHANNELS; i++) {

    if (!ch[i].enabled && !ch[i].fault) {
      // This function is used for budget
      // planning separately during activation.
    }
  }

  return reserved;
}

// ==================================================
// FAULT MANAGEMENT
// ==================================================

void tripChannel(int i, const String& reason) {

  relayOff(i);

  ch[i].fault = true;
  ch[i].faultReason = reason;

  Serial.printf(
    "CHANNEL %d FAULT: %s\n",
    i + 1,
    reason.c_str()
  );
}

void tripSystem(const String& reason) {

  allRelaysOff();

  systemFault = true;

  for (int i = 0; i < CHANNELS; i++) {

    ch[i].fault = true;
    ch[i].faultReason = reason;
  }

  Serial.println("SYSTEM FAULT: " + reason);
}

// ==================================================
// SENSOR VALIDATION
// ==================================================

bool sensorsValid(int i) {

  if (!isfinite(ch[i].voltage) ||
      !isfinite(ch[i].current) ||
      !isfinite(ch[i].power)) {
    return false;
  }

  if (ch[i].voltage < 0 ||
      ch[i].current < -0.1) {
    return false;
  }

  return true;
}

// ==================================================
// CONFIGURATION VALIDATION
// ==================================================

bool validateConfig() {

  if (systemMaxPower <= 0 ||
      systemMaxCurrent <= 0 ||
      systemMaxVoltage <= 0) {
    return false;
  }

  for (int i = 0; i < CHANNELS; i++) {

    if (cfg[i].R1 <= 0 ||
        cfg[i].R2 <= 0 ||
        cfg[i].shuntOhms <= 0 ||
        cfg[i].amplifierGain <= 0 ||
        cfg[i].maxCurrent <= 0 ||
        cfg[i].maxPower <= 0 ||
        cfg[i].startupPower < 0 ||
        cfg[i].maxVoltage <= 0 ||
        cfg[i].priority < 1 ||
        cfg[i].priority > CHANNELS) {

      return false;
    }

    if (cfg[i].zeroVoltage < 0 ||
        cfg[i].zeroVoltage >= ADC_REFERENCE) {
      return false;
    }

    float dividerRatio =
      cfg[i].R2 / (cfg[i].R1 + cfg[i].R2);

    if (dividerRatio <= 0 ||
        dividerRatio > 1) {
      return false;
    }

    if (cfg[i].maxVoltage > systemMaxVoltage ||
        cfg[i].startupPower > systemMaxPower) {
      return false;
    }
  }

  return true;
}

// ==================================================
// WIFI
// ==================================================

void connectWiFi() {

  WiFi.mode(WIFI_STA);

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - start < 15000) {

    delay(250);
  }

  Serial.println(
    WiFi.status() == WL_CONNECTED ?
    "WiFi connected" : "WiFi unavailable"
  );
}

// ==================================================
// FETCH REMOTE CONFIGURATION
// ==================================================

bool fetchConfiguration() {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  HTTPClient http;

  http.begin(CONFIG_URL);

  int status = http.GET();

  if (status != 200) {

    http.end();

    return false;
  }

  String payload = http.getString();

  http.end();

  StaticJsonDocument<2048> doc;

  if (deserializeJson(doc, payload)) {
    return false;
  }

  // Do not activate loads until the complete
  // configuration has passed validation.

  float newMaxPower =
    doc["maxPower"] | systemMaxPower;

  float newMaxCurrent =
    doc["maxCurrent"] | systemMaxCurrent;

  float newMaxVoltage =
    doc["maxVoltage"] | systemMaxVoltage;

  ChannelConfig temp[CHANNELS];

  for (int i = 0; i < CHANNELS; i++) {

    temp[i] = cfg[i];

    String key = "channel" + String(i + 1);

    if (!doc[key].is<JsonObject>()) {
      return false;
    }

    JsonObject item = doc[key];

    temp[i].R1 = item["R1"] | temp[i].R1;
    temp[i].R2 = item["R2"] | temp[i].R2;

    temp[i].shuntOhms =
      item["shuntOhms"] | temp[i].shuntOhms;

    temp[i].amplifierGain =
      item["amplifierGain"] | temp[i].amplifierGain;

    temp[i].zeroVoltage =
      item["zeroVoltage"] | temp[i].zeroVoltage;

    temp[i].maxCurrent =
      item["maxCurrent"] | temp[i].maxCurrent;

    temp[i].maxPower =
      item["maxPower"] | temp[i].maxPower;

    temp[i].startupPower =
      item["startupPower"] | temp[i].startupPower;

    temp[i].maxVoltage =
      item["maxVoltage"] | temp[i].maxVoltage;

    temp[i].priority =
      item["priority"] | temp[i].priority;
  }

  ChannelConfig previous[CHANNELS];

  for (int i = 0; i < CHANNELS; i++) {
    previous[i] = cfg[i];
    cfg[i] = temp[i];
  }

  float oldPower = systemMaxPower;
  float oldCurrent = systemMaxCurrent;
  float oldVoltage = systemMaxVoltage;

  systemMaxPower = newMaxPower;
  systemMaxCurrent = newMaxCurrent;
  systemMaxVoltage = newMaxVoltage;

  if (!validateConfig()) {

    for (int i = 0; i < CHANNELS; i++) {
      cfg[i] = previous[i];
    }

    systemMaxPower = oldPower;
    systemMaxCurrent = oldCurrent;
    systemMaxVoltage = oldVoltage;

    Serial.println("Rejected invalid configuration");

    return false;
  }

  Serial.println("Configuration accepted");

  return true;
}

// ==================================================
// PRIORITY SORT
// ==================================================

void sortPriority(int order[]) {

  for (int i = 0; i < CHANNELS; i++) {
    order[i] = i;
  }

  for (int i = 0; i < CHANNELS - 1; i++) {

    for (int j = i + 1; j < CHANNELS; j++) {

      if (cfg[order[j]].priority <
          cfg[order[i]].priority) {

        int temp = order[i];

        order[i] = order[j];
        order[j] = temp;
      }
    }
  }
}

// ==================================================
// SAFE CHANNEL ACTIVATION
// ==================================================

bool canStartChannel(int i) {

  if (systemFault ||
      !configurationValid ||
      ch[i].fault ||
      ch[i].enabled) {
    return false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  float reservedPower =
    getTotalPower() + cfg[i].startupPower;

  if (reservedPower > systemMaxPower) {
    return false;
  }

  return true;
}

void activateNextChannel() {

  if (systemFault || !configurationValid) {
    return;
  }

  if (millis() - lastActivation < STARTUP_GAP_MS) {
    return;
  }

  int order[CHANNELS];

  sortPriority(order);

  for (int n = 0; n < CHANNELS; n++) {

    int i = order[n];

    if (!canStartChannel(i)) {
      continue;
    }

    Serial.printf(
      "Starting channel %d\n",
      i + 1
    );

    relayOn(i);

    lastActivation = millis();

    // Start only one channel per call.
    return;
  }
}

// ==================================================
// CONTINUOUS PROTECTION
// ==================================================

void protectionCheck() {

  float totalPower = getTotalPower();
  float totalCurrent = getTotalCurrent();

  if (totalPower > systemMaxPower) {

    tripSystem("TOTAL POWER LIMIT");

    return;
  }

  if (totalCurrent > systemMaxCurrent) {

    tripSystem("TOTAL CURRENT LIMIT");

    return;
  }

  for (int i = 0; i < CHANNELS; i++) {

    if (!ch[i].enabled) {
      continue;
    }

    if (!sensorsValid(i)) {

      tripSystem("INVALID SENSOR READING");

      return;
    }

    if (ch[i].voltage > cfg[i].maxVoltage ||
        ch[i].voltage > systemMaxVoltage) {

      tripChannel(i, "OVERVOLTAGE");

      continue;
    }

    if (ch[i].current > cfg[i].maxCurrent) {

      tripChannel(i, "OVERCURRENT");

      continue;
    }

    if (ch[i].power > cfg[i].maxPower) {

      tripChannel(i, "CHANNEL POWER LIMIT");

      continue;
    }
  }
}

// ==================================================
// CLOUD LOGGING
// ==================================================

void pushLog() {

  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  HTTPClient http;

  http.begin(LOG_URL);

  http.addHeader(
    "Content-Type",
    "application/json"
  );

  StaticJsonDocument<2048> doc;

  doc["totalPower"] = getTotalPower();

  doc["totalCurrent"] = getTotalCurrent();

  doc["systemFault"] = systemFault;

  JsonArray channels =
    doc.createNestedArray("channels");

  for (int i = 0; i < CHANNELS; i++) {

    JsonObject item =
      channels.createNestedObject();

    item["channel"] = i + 1;

    item["voltage"] = ch[i].voltage;
    item["current"] = ch[i].current;
    item["power"] = ch[i].power;

    item["enabled"] = ch[i].enabled;
    item["fault"] = ch[i].fault;

    item["faultReason"] = ch[i].faultReason;

    item["priority"] = cfg[i].priority;
  }

  String payload;

  serializeJson(doc, payload);

  int result = http.POST(payload);

  Serial.printf("Log upload: %d\n", result);

  http.end();
}

// ==================================================
// SERIAL MONITOR
// ==================================================

void printStatus() {

  for (int i = 0; i < CHANNELS; i++) {

    Serial.printf(
      "CH%d | %.2f V | %.2f A | %.2f W | Relay:%d | Fault:%d\n",
      i + 1,
      ch[i].voltage,
      ch[i].current,
      ch[i].power,
      ch[i].enabled,
      ch[i].fault
    );
  }

  Serial.printf(
    "TOTAL: %.2f W | %.2f A\n",
    getTotalPower(),
    getTotalCurrent()
  );
}

// ==================================================
// SETUP
// ==================================================

void setup() {

  Serial.begin(115200);

  // Set output latches to OFF before enabling outputs.
  for (int i = 0; i < CHANNELS; i++) {

    digitalWrite(relayPins[i], RELAY_OFF);

    pinMode(relayPins[i], OUTPUT);

    relayOff(i);
  }

  analogReadResolution(12);

  analogSetPinAttenuation(
    34, ADC_11db
  );

  analogSetPinAttenuation(33, ADC_11db);
  analogSetPinAttenuation(32, ADC_11db);
  analogSetPinAttenuation(35, ADC_11db);
  analogSetPinAttenuation(36, ADC_11db);
  analogSetPinAttenuation(39, ADC_11db);

  loadDefaults();

  connectWiFi();

  if (WiFi.status() == WL_CONNECTED) {
    configurationValid = fetchConfiguration();
  }

  // No remote configuration = no automatic activation.
  allRelaysOff();

  Serial.println("Controller initialized");
}

// ==================================================
// MAIN LOOP
// ==================================================

void loop() {

  unsigned long now = millis();

  // Configuration refresh
  if (now - lastConfig >= CONFIG_INTERVAL) {

    lastConfig = now;

    if (WiFi.status() == WL_CONNECTED) {

      bool updated = fetchConfiguration();

      if (updated) {
        configurationValid = true;
      }
    }
  }

  // Measurement
  if (now - lastMeasurement >= MEASURE_INTERVAL) {

    lastMeasurement = now;

    measureAll();

    protectionCheck();

    activateNextChannel();

    printStatus();
  }

  // Logging
  if (now - lastLog >= LOG_INTERVAL) {

    lastLog = now;

    pushLog();
  }

  // No automatic fault reset.
  delay(5);
}
