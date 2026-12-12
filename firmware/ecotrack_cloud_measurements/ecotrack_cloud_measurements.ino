// EcoTrack ESP32-S3 combined AC monitoring + IR control. No hardcoded Wi-Fi credentials.
// Arduino ESP32 core 3.3.12, ArduinoJson 7, IRremoteESP8266 2.9.0.
// Board: Heltec Wireless Stick Lite(V3), ESP32 core 3.3.12.
// Receiver OUT=IR_RX_PIN. Transmitter module S/IN=IR_TX_PIN; common GND.
// Power the transmitter at its rated supply; its signal input must accept 3.3V.
// Battery/USB charging are MOCKED; no ADC or charger-status input is connected.
// Blue LED=GPIO6 (>20%), red LED=GPIO7 (<=20%); GPIO2 stays unused.
// Measured temperature is excluded; GPIO47 and GPIO48 are not used by this sketch.
// IR transmission does not prove measured AC power.
// Bluetooth: encrypted Just Works pairing and bonding, with no six-digit PIN.
#include <WiFi.h>
#include <math.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLESecurity.h>
#include <ArduinoJson.h>
#include <IRrecv.h>
#include <IRutils.h>
#include <IRac.h>
#include <ir_Tcl.h>
#include <ir_Fujitsu.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <initializer_list>
#include <mbedtls/base64.h>
#include <time.h>
#include <sys/time.h>
// Persistent measurement queue is embedded below: this is a single-file sketch.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <esp_partition.h>
#include <vector>
#include <algorithm>

// Each fully flushed file is one immutable, CRC-checked reading. Atomic rename
// commits append; only an explicit cloud acknowledgement may remove a reading.
class TelemetryOutbox {
 public:
  static constexpr size_t CAPACITY = 1024;
  struct Identity { uint32_t boot, sequence; };
  bool ready = false;
  String error;
  std::vector<Identity> entries;

  bool begin() {
    if (!LittleFS.begin(false)) {
      // Initialize only a provably erased partition. Never format existing data
      // after a mount/corruption failure.
      const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
      bool erased = part != nullptr; uint8_t bytes[256];
      for (size_t at = 0; erased && at < part->size; at += sizeof(bytes)) {
        size_t amount = (part->size - at < sizeof(bytes) ? part->size - at : sizeof(bytes));
        if (esp_partition_read(part, at, bytes, amount) != ESP_OK) { erased = false; break; }
        for (size_t i = 0; i < amount; i++) if (bytes[i] != 0xff) { erased = false; break; }
      }
      if (!erased || !LittleFS.format() || !LittleFS.begin(false)) {
        error = "Measurement storage unavailable; existing flash was preserved."; return false;
      }
    }
    if (!LittleFS.exists("/telemetry") && !LittleFS.mkdir("/telemetry")) {
      error = "Measurement queue folder unavailable."; return false;
    }
    File folder = LittleFS.open("/telemetry");
    if (!folder || !folder.isDirectory()) { error = "Measurement queue unavailable."; return false; }
    std::vector<String> recovery;
    for (File file = folder.openNextFile(); file; file = folder.openNextFile()) {
      String name = file.name(); name = name.substring(name.lastIndexOf('/') + 1);
      if (name.endsWith(".tmp")) recovery.push_back(String("/telemetry/") + name);
      else { Identity item; if (identity(name, item)) entries.push_back(item); }
      file.close();
    }
    folder.close();
    // Recover complete writes interrupted between flush and final rename.
    for (const String &temporary : recovery) {
      JsonDocument envelope; File file = LittleFS.open(temporary, "r");
      bool valid = file && !deserializeJson(envelope, file) && check(envelope);
      if (file) file.close();
      String final = temporary.substring(0, temporary.length() - 4) + ".json";
      Identity item;
      if (valid && !LittleFS.exists(final) && identity(final.substring(final.lastIndexOf('/') + 1), item) && LittleFS.rename(temporary, final)) entries.push_back(item);
    }
    std::sort(entries.begin(), entries.end(), [](const Identity &a, const Identity &b) { return a.boot == b.boot ? a.sequence < b.sequence : a.boot < b.boot; });
    ready = true; return true;
  }

  size_t pending() const { return entries.size(); }
  bool append(JsonDocument &reading, uint32_t boot, uint32_t sequence) {
    if (!ready) return false;
    if (entries.size() >= CAPACITY || LittleFS.totalBytes() < LittleFS.usedBytes() + 32768) {
      error = "Measurement queue full; unconfirmed readings retained."; return false;
    }
    Identity item{boot, sequence}; String final = filename(item), temporary = final.substring(0, final.length() - 5) + ".tmp";
    if (LittleFS.exists(final)) { error = "Measurement identity already queued."; return false; }
    JsonDocument envelope; envelope["reading"].set(reading.as<JsonVariantConst>());
    String payload; serializeJson(envelope["reading"], payload); envelope["crc"] = checksum(payload);
    File file = LittleFS.open(temporary, "w");
    if (!file) { error = "Unable to persist measurement."; return false; }
    const size_t expected = measureJson(envelope), written = serializeJson(envelope, file);
    file.flush(); file.close();
    if (written != expected || !LittleFS.rename(temporary, final)) { error = "Measurement write was not confirmed."; return false; }
    entries.push_back(item); error = ""; return true;
  }

  size_t batch(JsonArray readings, size_t limit = 20) {
    if (!ready) return 0;
    for (size_t i = 0; i < entries.size() && i < limit; i++) {
      JsonDocument envelope; File file = LittleFS.open(filename(entries[i]), "r");
      bool valid = file && !deserializeJson(envelope, file) && check(envelope);
      if (file) file.close();
      if (!valid || envelope["reading"]["sequence"].as<uint32_t>() != entries[i].sequence) {
        error = "Stored measurement needs attention; unconfirmed files retained."; break;
      }
      readings.add(envelope["reading"]);
    }
    return readings.size();
  }

  bool acknowledge(JsonArrayConst sent, JsonArrayConst acknowledged) {
    // A malformed or partial response never erases a queued reading.
    if (sent.size() != acknowledged.size()) { error = "Measurement acknowledgement incomplete."; return false; }
    for (size_t i = 0; i < sent.size(); i++) {
      if (!acknowledged[i].is<const char *>() || sent[i]["report_id"].as<String>() != acknowledged[i].as<String>()) {
        error = "Measurement acknowledgement did not match."; return false;
      }
    }
    for (size_t i = 0; i < acknowledged.size(); i++) {
      if (entries.empty() || !LittleFS.remove(filename(entries.front()))) {
        error = "Delivered measurement could not be removed locally; retry is safe."; return false;
      }
      entries.erase(entries.begin());
    }
    error = ""; return true;
  }
 private:
  static String filename(const Identity &item) {
    char name[48]; snprintf(name, sizeof(name), "/telemetry/%010lu-%010lu.json", (unsigned long)item.boot, (unsigned long)item.sequence); return String(name);
  }
  static bool identity(const String &name, Identity &result) {
    unsigned long boot, sequence; char extra;
    if (name.length() != 26 || sscanf(name.c_str(), "%10lu-%10lu.json%c", &boot, &sequence, &extra) != 2) return false;
    result = {uint32_t(boot), uint32_t(sequence)}; return true;
  }
  static uint32_t checksum(const String &value) {
    uint32_t crc = 0xffffffff;
    for (size_t i = 0; i < value.length(); i++) { crc ^= uint8_t(value[i]); for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xedb88320UL & (0UL - (crc & 1))); }
    return ~crc;
  }
  static bool check(JsonDocument &envelope) {
    if (!envelope["reading"].is<JsonObject>() || !envelope["crc"].is<uint32_t>()) return false;
    String payload; serializeJson(envelope["reading"], payload);
    return checksum(payload) == envelope["crc"].as<uint32_t>();
  }
};




// LM393 optical module: digital output on GPIO40.
// Passive 20-notch encoder: one falling edge per notch. RPM is independent of AC power.
#define PIN_ROTATION_INPUT 40
#define ROTATION_PULSES_PER_REVOLUTION 20UL
static volatile uint32_t rotationPulses = 0;
static portMUX_TYPE rotationMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t rotationWindowStarted = 0;
static float measuredRotationRpm = NAN;

void IRAM_ATTR countRotationPulse() {
  portENTER_CRITICAL_ISR(&rotationMux);
  ++rotationPulses;
  portEXIT_CRITICAL_ISR(&rotationMux);
}

void beginMeasurementInputs() {
  pinMode(PIN_ROTATION_INPUT, INPUT_PULLUP);
  rotationWindowStarted = micros();
  attachInterrupt(digitalPinToInterrupt(PIN_ROTATION_INPUT), countRotationPulse, FALLING);
}

void updateRotationMeasurement() {
  const uint32_t captured = micros();
  const uint32_t elapsed = captured - rotationWindowStarted;
  if (elapsed < 1000000UL) return;
  portENTER_CRITICAL(&rotationMux);
  const uint32_t pulses = rotationPulses;
  rotationPulses = 0;
  portEXIT_CRITICAL(&rotationMux);
  rotationWindowStarted = captured;
  measuredRotationRpm = (double(pulses) * 60000000.0) / (ROTATION_PULSES_PER_REVOLUTION * double(elapsed));
}

// BEGIN MOCK BATTERY SOURCE
// Code-only demonstration settings; not real USB detection or a fuel gauge.
// Replace this source when actual battery/charger sensing hardware is available.
// Two parallel 2600 mAh cells form a 1S2P 5200 mAh pack, not a 7.4 V pack.
constexpr uint8_t BATTERY_BLUE_LED_PIN = 6;
constexpr uint8_t BATTERY_RED_LED_PIN = 7;
constexpr uint16_t BATTERY_CAPACITY_MAH = 5200;
constexpr int MOCK_BATTERY_INITIAL_PERCENT = 80;  // Set 0/20/21/100 for boundary checks.
constexpr bool MOCK_BATTERY_USB_PRESENT = true;  // Set false to demonstrate discharging.
constexpr uint32_t MOCK_BATTERY_STEP_MS = 10000UL;  // One percentage point per awake step.
static_assert(MOCK_BATTERY_INITIAL_PERCENT >= 0 && MOCK_BATTERY_INITIAL_PERCENT <= 100, "Mock battery percent must be 0..100.");
static_assert(MOCK_BATTERY_STEP_MS > 0, "Mock battery progression must have a nonzero interval.");
// Retain the demonstration level across scheduled deep sleep; no NVS writes per step.
RTC_DATA_ATTR int mockBatteryPercent = MOCK_BATTERY_INITIAL_PERCENT;
static uint32_t mockBatteryLastStepMs = 0;

float batteryVoltage() {
  // Mock 1S voltage only. Historical telemetry's battery field is always volts.
  return 3.0f + 1.2f * mockBatteryPercent / 100.0f;
}
void updateBatteryLeds() {
  digitalWrite(BATTERY_BLUE_LED_PIN, mockBatteryPercent > 20 ? HIGH : LOW);
  digitalWrite(BATTERY_RED_LED_PIN, mockBatteryPercent <= 20 ? HIGH : LOW);
}
void beginBatteryStatus() {
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)BATTERY_BLUE_LED_PIN);
  gpio_hold_dis((gpio_num_t)BATTERY_RED_LED_PIN);
  mockBatteryPercent = constrain(mockBatteryPercent, 0, 100);
  pinMode(BATTERY_BLUE_LED_PIN, OUTPUT); pinMode(BATTERY_RED_LED_PIN, OUTPUT);
  mockBatteryLastStepMs = millis();
  updateBatteryLeds();
}
void updateBatteryStatus() {
  const uint32_t elapsed = uint32_t(millis() - mockBatteryLastStepMs);
  const uint32_t steps = elapsed / MOCK_BATTERY_STEP_MS;
  if (!steps) return;
  mockBatteryLastStepMs = uint32_t(mockBatteryLastStepMs + steps * MOCK_BATTERY_STEP_MS);
  if (MOCK_BATTERY_USB_PRESENT) mockBatteryPercent += min(steps, uint32_t(100 - mockBatteryPercent));
  else mockBatteryPercent -= min(steps, uint32_t(mockBatteryPercent));
  updateBatteryLeds();
}
void writeBatteryStatus(JsonObject config) {
  config["battery_voltage"] = batteryVoltage();
  config["battery_percent_estimate"] = mockBatteryPercent;
  config["battery_charging"] = MOCK_BATTERY_USB_PRESENT && mockBatteryPercent < 100;
  config["battery_charge_state"] = MOCK_BATTERY_USB_PRESENT ? (mockBatteryPercent >= 100 ? "full" : "charging") : "discharging";
  config["battery_source"] = "mock";
  config["battery_capacity_mah"] = BATTERY_CAPACITY_MAH;
}
void holdBatteryLeds() {
  updateBatteryLeds();
  gpio_hold_en((gpio_num_t)BATTERY_BLUE_LED_PIN);
  gpio_hold_en((gpio_num_t)BATTERY_RED_LED_PIN);
  gpio_deep_sleep_hold_en();
}
// END MOCK BATTERY SOURCE

constexpr uint16_t IR_RX_PIN = 4;  // Receiver OUT.
constexpr uint16_t IR_TX_PIN = 5;  // Transmitter module S/IN.
constexpr bool IR_TX_ENABLED = true;  // Set false while no transmitter is wired.
constexpr bool IR_TX_INVERTED = false;  // Set true for an active-low module.
constexpr int16_t IR_AC_MODEL = -1;  // Protocol-specific model; detected model takes priority.
static_assert(!IR_TX_ENABLED || IR_TX_PIN != IR_RX_PIN, "Receiver and transmitter need separate GPIOs.");
constexpr long UTC_OFFSET_SECONDS = 8 * 3600;
constexpr uint32_t CLOUD_POLL_MS = 2000;
constexpr uint32_t RECHECK_SLEEP_SECONDS = 900;
constexpr char SERVICE_UUID[] = "4fafc201-1fb5-459e-8fcc-c5c9c331914b";
constexpr char INFO_UUID[] = "beb5483e-36e1-4688-b7f5-ea07361b26a8";
constexpr char WIFI_UUID[] = "1c95d5e3-d8f7-413a-bf3d-7a2e5d7be87e";
constexpr char VERSION[] = "cloud-ir-device-2.4-wifi-scan";
constexpr char CAPTURE_UUID[] = "b80301f3-639c-4eaf-bcc0-537759229321";
constexpr char WIFI_SCAN_UUID[] = "9f1c7d2e-4a83-4b1f-9c6e-2d5a8b3f7c41";

constexpr uint16_t IR_CAPTURE_BUFFER = 1024;
constexpr bool IR_DEBUG_RAW = false;  // Set false after diagnosing an undecoded OFF packet.
IRrecv receiver(IR_RX_PIN, IR_CAPTURE_BUFFER, 50, true);
IRac transmitter(IR_TX_PIN, IR_TX_INVERTED);
stdAc::state_t lastAcState;
bool haveLastAcState = false;
decode_results decoded;
struct IrCapturedFrame {
  decode_results packet;
  uint16_t ticks[IR_CAPTURE_BUFFER];
  uint32_t sequence, capturedMs;
  uint64_t epochMs;
};
SemaphoreHandle_t irCaptureMutex = nullptr;
QueueHandle_t irFullQueue = nullptr, irLatestQueue = nullptr;
TaskHandle_t irCaptureTaskHandle = nullptr;
uint32_t publishedCaptureSequence = 0;
void processIrFrame(const IrCapturedFrame &capture);
Preferences prefs;
BLECharacteristic *infoCharacteristic = nullptr;
BLECharacteristic *wifiScanCharacteristic = nullptr;
volatile bool wifiScanRequested = false;
bool wifiScanActive = false;
String wifiScanRequestId;
uint32_t wifiScanStartedAt = 0;
QueueHandle_t provisionQueue;
struct ProvisionMessage { char json[2049]; };
portMUX_TYPE infoMutex = portMUX_INITIALIZER_UNLOCKED;
char infoCache[512] = "{}";
char captureCache[512] = "{\"sequence\":0}";
volatile bool bluetoothConnected = false;
volatile bool advertiseAgain = false;
String deviceId, registryId, ssid, password, projectUrl, publicKey, deviceToken;
String requestId, wifiStatus = "unconfigured", cloudStatus = "unconfigured", lastError;
String latestCapture, latestDecodedCapture, pendingAck, completedCommand, learningId;
String wakeTime, sleepTime;
bool captureDirty = false, saveCloudAfterVerify = false;
uint32_t wifiStarted = 0, lastReconnect = 0, lastCloudPoll = 0, learningDeadline = 0;
uint32_t bootCount = 0, reportSequence = 1, lastReportMs = 0, lastSleepCheckMs = 0;
uint32_t intervalMs = 5000, lastStatusPrint = 0, captureSequence = 0;
TelemetryOutbox telemetryOutbox;
String telemetryUploadError, lastMeasurementAt;
uint32_t missedMeasurements = 0;


WiFiClientSecure cloudTls;
HTTPClient cloudHttp;
String cloudTransportProject;
int8_t immediateObservationSupport = 0;  // Probe once; old cloud installations use the original RPC.
uint32_t observationAttemptMs = 0, observationRetryMs = 0, observationProbeMs = 0;

void closeCloudTransport() {
  cloudHttp.setReuse(false); cloudHttp.end(); cloudTls.stop(); cloudTransportProject = "";
}
int postCloudRpc(const char *rpc, JsonDocument &request, JsonDocument &response) {
  if (WiFi.status() != WL_CONNECTED || !clockReady() || projectUrl.isEmpty() || !validToken(deviceToken)) return -1;
  const String uri = String("/rest/v1/rpc/") + rpc;
  if (cloudTransportProject != projectUrl) {
    closeCloudTransport();
    cloudTls.useBuiltinCACertBundle(); cloudTls.setHandshakeTimeout(5);
    if (!cloudHttp.begin(cloudTls, projectUrl + uri)) return -1;
    cloudTransportProject = projectUrl;
  } else if (!cloudHttp.setURL(uri)) return -1;
  cloudHttp.setReuse(true); cloudHttp.setConnectTimeout(3000); cloudHttp.setTimeout(3000);
  cloudHttp.addHeader("Content-Type", "application/json"); cloudHttp.addHeader("apikey", publicKey);
  if (publicKey.startsWith("eyJ")) cloudHttp.addHeader("Authorization", "Bearer " + publicKey);
  String body; serializeJson(request, body);
  int code = cloudHttp.POST(body);
  String result = code > 0 ? cloudHttp.getString() : "";
  bool parsed = !deserializeJson(response, result);
  if (code <= 0 || !parsed) { closeCloudTransport(); return code <= 0 ? code : -1; }
  return code; // Keep the drained HTTPS connection available for the next request.
}
// A valid full state is sent immediately, independently of the heartbeat/report interval.
bool uploadRemoteObservation() {
  if (!captureDirty || latestDecodedCapture.isEmpty() || immediateObservationSupport < 0 ||
      WiFi.status() != WL_CONNECTED || !clockReady() || projectUrl.isEmpty() || !validToken(deviceToken) ||
      millis() - observationAttemptMs < observationRetryMs) return false;
  observationAttemptMs = millis();
  JsonDocument observation;
  if (deserializeJson(observation, latestDecodedCapture)) return false;
  JsonDocument request, response;
  request["p_device_id"] = deviceId; request["p_token"] = deviceToken;
  request["p_observation"].set(observation.as<JsonVariantConst>());
  int code = postCloudRpc("ecotrack_device_observe", request, response);
  if (code == 404 && String(response["code"] | "") == "PGRST202") {
    immediateObservationSupport = -1; observationProbeMs = millis();
    Serial.println("Install supabase_ir_realtime_migration.sql for compact IR uploads; using the existing cloud exchange.");
    return false;
  }
  if (code != 200 || response["success"] != true) {
    observationRetryMs = min(max(observationRetryMs * 2, 500UL), 30000UL);
    cloudStatus = "error";
    lastError = code == 401 || code == 403 ? "Cloud authentication failed. Reprovision this device." :
      String("IR observation upload failed (HTTP ") + code + ").";
    Serial.println(lastError); return false;
  }
  immediateObservationSupport = 1; observationRetryMs = 0;
  captureDirty = false;
  cloudStatus = "verified"; lastError = ""; registryId = response["node_id"] | "";
  Serial.printf("Remote state uploaded | capture-to-ack %lu ms\n",
    (unsigned long)(millis() - (observation["captured_at_ms"] | millis())));
  return true;
}

bool clockReady() { return time(nullptr) > 1700000000; }
bool validToken(const String &value) {
  if (value.length() != 64) return false;
  for (char c : value) if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
  return true;
}
bool validPublicKey(const String &key) {
  if (key.startsWith("sb_publishable_")) return key.length() < 512;
  int first = key.indexOf('.'), second = key.indexOf('.', first + 1);
  if (first < 0 || second < 0) return false;
  String body = key.substring(first + 1, second);
  body.replace('-', '+'); body.replace('_', '/');
  while (body.length() % 4) body += '=';
  unsigned char buffer[768]; size_t length = 0;
  if (mbedtls_base64_decode(buffer, sizeof(buffer) - 1, &length, (const unsigned char *)body.c_str(), body.length()) != 0) return false;
  buffer[length] = 0;
  JsonDocument document;
  return !deserializeJson(document, buffer) && String(document["role"] | "") == "anon";
}
int clockMinutes(const String &value) {
  if (value.length() != 5 || value[2] != ':' || !isDigit(value[0]) || !isDigit(value[1]) || !isDigit(value[3]) || !isDigit(value[4])) return -1;
  int hour = value.substring(0, 2).toInt(), minute = value.substring(3).toInt();
  return hour < 24 && minute < 60 ? hour * 60 + minute : -1;
}
void updateBleInfo() {
  JsonDocument document;
  document["device_id"] = deviceId; document["cloud_protocol"] = 1;
  if (registryId.length()) document["node_id"] = registryId;
  document["firmware_version"] = VERSION;
  document["wifi_status"] = wifiStatus; document["cloud_status"] = cloudStatus;
  document["request_id"] = requestId;
  document["error"] = lastError.substring(0, 64);
  document["capabilities"]["ir_receiver"] = true;
  document["capabilities"]["ir_transmitter"] = IR_TX_ENABLED;
  document["capabilities"]["ble_ir_monitor"] = true;
  document["capabilities"]["wifi_scan"] = true;
  if (WiFi.status() == WL_CONNECTED) {
    document["ip_address"] = WiFi.localIP().toString();
    document["wifi_ssid"] = WiFi.SSID(); document["rssi"] = WiFi.RSSI();
  }
  String json; serializeJson(document, json);
  if (json.length() > 500) { document.remove("error"); json = ""; serializeJson(document, json); }
  if (json.length() > 500) { document.remove("node_id"); json = ""; serializeJson(document, json); }
  portENTER_CRITICAL(&infoMutex);
  snprintf(infoCache, sizeof(infoCache), "%s", json.c_str());
  portEXIT_CRITICAL(&infoMutex);
}
class InfoCallbacks : public BLECharacteristicCallbacks {
  void onRead(BLECharacteristic *characteristic) override {
    char local[512];
    portENTER_CRITICAL(&infoMutex); memcpy(local, infoCache, sizeof(local)); portEXIT_CRITICAL(&infoMutex);
    characteristic->setValue(String(local));
  }
};
class CaptureCallbacks : public BLECharacteristicCallbacks {
  void onRead(BLECharacteristic *characteristic) override {
    char local[512];
    portENTER_CRITICAL(&infoMutex); memcpy(local, captureCache, sizeof(local)); portEXIT_CRITICAL(&infoMutex);
    characteristic->setValue(String(local));
  }
};
// Nearby Wi-Fi must be scanned by this device: iOS forbids SSID enumeration and
// Android needs extra native scanning, so results stream back as framed notifications.
void notifyScanLine(const String &line) {
  if (!wifiScanCharacteristic || !bluetoothConnected) return;
  wifiScanCharacteristic->setValue(line.c_str());
  wifiScanCharacteristic->notify();
  delay(12);  // Let the client drain one framed notification before the next.
}
void failWifiScan(const char *code) {
  notifyScanLine(String("X|") + wifiScanRequestId + "|" + code);
  wifiScanActive = false;
  wifiScanRequestId = "";
}
class WifiScanCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    String payload = characteristic->getValue();
    JsonDocument request;
    String id;
    if (!deserializeJson(request, payload)) id = String(request["request_id"] | "");
    wifiScanRequestId = id.length() > 0 && id.length() <= 40 ? id : String("scan");
    if (!wifiScanActive) wifiScanRequested = true;
  }
};
// Runs the scan asynchronously so the BLE callback and the IR receiver never block.
void pollWifiScan() {
  if (wifiScanRequested) {
    wifiScanRequested = false;
    if (wifiScanActive) return;
    WiFi.scanDelete();
    if (WiFi.scanNetworks(true, false) == WIFI_SCAN_FAILED) { failWifiScan("SCAN_FAILED"); return; }
    wifiScanActive = true;
    wifiScanStartedAt = millis();
    return;
  }
  if (!wifiScanActive) return;
  const int found = WiFi.scanComplete();
  if (found == WIFI_SCAN_RUNNING) {
    if (millis() - wifiScanStartedAt > 15000) { WiFi.scanDelete(); failWifiScan("TIMEOUT"); }
    return;
  }
  if (found == WIFI_SCAN_FAILED) { failWifiScan("SCAN_FAILED"); return; }
  const String id = wifiScanRequestId;
  wifiScanActive = false;
  wifiScanRequestId = "";
  notifyScanLine("S|" + id + "|" + String(found));
  int sent = 0;
  for (int i = 0; i < found && sent < 16; i++) {
    const String name = WiFi.SSID(i);
    if (name.isEmpty()) continue;  // Hidden networks carry no selectable name.
    notifyScanLine("N|" + String((int)WiFi.RSSI(i)) + "|" +
      String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? 0 : 1) + "|" +
      String((int)WiFi.channel(i)) + "|" + name);
    sent++;
  }
  notifyScanLine("E|" + id);
  WiFi.scanDelete();
}
class ProvisionCallbacks : public BLECharacteristicCallbacks {
  String id, assembled;
  int nextPart = 0, totalParts = 0;
  void onWrite(BLECharacteristic *characteristic) override {
    String packet = characteristic->getValue();
    int one = packet.indexOf(':'), two = packet.indexOf(':', one + 1), three = packet.indexOf(':', two + 1);
    if (one != 36 || two < 0 || three < 0 || packet.length() > 220) return;
    String incomingId = packet.substring(0, one);
    int index = packet.substring(one + 1, two).toInt(), count = packet.substring(two + 1, three).toInt();
    if (count < 1 || count > 13 || index < 0 || index >= count) return;
    if (index == 0) { id = incomingId; assembled = ""; nextPart = 0; totalParts = count; }
    if (id != incomingId || index != nextPart || count != totalParts) return;
    assembled += packet.substring(three + 1); nextPart++;
    if (assembled.length() > 2048) { assembled = ""; return; }
    if (nextPart == totalParts) {
      JsonDocument check;
      if (!deserializeJson(check, assembled) && String(check["request_id"] | "") == id) {
        ProvisionMessage message; snprintf(message.json, sizeof(message.json), "%s", assembled.c_str());
        xQueueOverwrite(provisionQueue, &message);
      }
      assembled = "";
    }
  }
};
class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { bluetoothConnected = true; }
  void onDisconnect(BLEServer *) override { bluetoothConnected = false; advertiseAgain = true; }
};
class SecurityCallbacks : public BLESecurityCallbacks {
  bool onSecurityRequest() override { return true; }
  bool onConfirmPIN(uint32_t) override { return false; }
#if defined(CONFIG_BLUEDROID_ENABLED)
  void onAuthenticationComplete(esp_ble_auth_cmpl_t result) override {
    Serial.println(result.success ? "Bluetooth encrypted pairing completed (no PIN)." : "Bluetooth pairing failed.");
  }
#else
  void onAuthenticationComplete(ble_gap_conn_desc *, int status) override {
    Serial.println(status == 0 ? "Bluetooth encrypted pairing completed (no PIN)." : "Bluetooth pairing failed.");
  }
#endif
};
void beginBluetooth() {
  BLEDevice::init("EcoTrack-" + deviceId); BLEDevice::setMTU(247);
  BLEDevice::setSecurityCallbacks(new SecurityCallbacks());
  // Bonding + LE Secure Connections, without PIN/MITM authentication.
  BLESecurity::setAuthenticationMode(true, false, true);
  BLESecurity::setCapability(ESP_IO_CAP_NONE);
  BLEServer *server = BLEDevice::createServer(); server->setCallbacks(new ServerCallbacks());
  BLEService *service = server->createService(SERVICE_UUID);
  infoCharacteristic = service->createCharacteristic(INFO_UUID, BLECharacteristic::PROPERTY_READ);
  infoCharacteristic->setCallbacks(new InfoCallbacks());
  #if defined(CONFIG_BLUEDROID_ENABLED)
  BLECharacteristic *writer = service->createCharacteristic(WIFI_UUID, BLECharacteristic::PROPERTY_WRITE);
  writer->setAccessPermissions(ESP_GATT_PERM_WRITE_ENC);
#else
  BLECharacteristic *writer = service->createCharacteristic(WIFI_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_ENC);
#endif
  writer->setCallbacks(new ProvisionCallbacks());
  #if defined(CONFIG_BLUEDROID_ENABLED)
  BLECharacteristic *capture = service->createCharacteristic(CAPTURE_UUID, BLECharacteristic::PROPERTY_READ);
  capture->setAccessPermissions(ESP_GATT_PERM_READ_ENC);
  #else
  BLECharacteristic *capture = service->createCharacteristic(CAPTURE_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_READ_ENC);
  #endif
  capture->setCallbacks(new CaptureCallbacks());
  #if defined(CONFIG_BLUEDROID_ENABLED)
  BLECharacteristic *scan = service->createCharacteristic(WIFI_SCAN_UUID,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_NOTIFY);
  scan->setAccessPermissions(ESP_GATT_PERM_READ_ENC | ESP_GATT_PERM_WRITE_ENC);
#else
  BLECharacteristic *scan = service->createCharacteristic(WIFI_SCAN_UUID,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_READ_ENC |
    BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_ENC | BLECharacteristic::PROPERTY_NOTIFY);
  #endif
  scan->setCallbacks(new WifiScanCallbacks());
  wifiScanCharacteristic = scan;
  service->start();
  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID); advertising->setScanResponse(true); advertising->start();
}
void applyConfig(JsonVariantConst config) {
  if (config["interval_seconds"].is<unsigned long>()) {
    unsigned long seconds = config["interval_seconds"];
    if (seconds >= 1 && seconds <= 86400) {
      intervalMs = seconds * 1000UL;
      if (prefs.getULong("interval", 5000) != intervalMs) prefs.putULong("interval", intervalMs);
    }
  }
  String wake = config["wake_time"] | "", sleep = config["sleep_time"] | "";
  if ((wake.isEmpty() && sleep.isEmpty()) || (clockMinutes(wake) >= 0 && clockMinutes(sleep) >= 0)) {
    wakeTime = wake; sleepTime = sleep;
    if (prefs.getString("wake") != wake) prefs.putString("wake", wake);
    if (prefs.getString("sleep") != sleep) prefs.putString("sleep", sleep);
  }
}
void setAck(const String &id, bool success, JsonVariantConst data = JsonVariantConst(), const String &error = "") {
  JsonDocument ack;
  if (!data.isNull()) ack.set(data);
  ack["command_id"] = id; ack["success"] = success;
  if (error.length()) ack["error"] = error;
  pendingAck = ""; serializeJson(ack, pendingAck);
  prefs.putString("ack", pendingAck); completedCommand = id;
  prefs.putString("completed", id);
}
String commonMode(stdAc::opmode_t mode) {
  switch (mode) {
    case stdAc::opmode_t::kCool: return "cool";
    case stdAc::opmode_t::kHeat: return "heat";
    case stdAc::opmode_t::kDry: return "dry";
    case stdAc::opmode_t::kFan: return "fan";
    case stdAc::opmode_t::kAuto: return "auto";
    default: return "";
  }
}
String commonFan(stdAc::fanspeed_t fan) {
  switch (fan) {
    case stdAc::fanspeed_t::kAuto: return "auto";
    case stdAc::fanspeed_t::kMin: return "quiet";
    case stdAc::fanspeed_t::kLow: return "low";
    case stdAc::fanspeed_t::kMedium: return "medium";
    case stdAc::fanspeed_t::kMediumHigh: return "high";
    case stdAc::fanspeed_t::kHigh: return "high";
    case stdAc::fanspeed_t::kMax: return "high"; // Turbo is a separate decoded flag.
    default: return "";
  }
}
decode_type_t transmitterProtocol(String protocol) {
  protocol.trim();
  decode_type_t exact = strToDecodeType(protocol.c_str());
  if (exact != UNKNOWN && IRac::isProtocolSupported(exact)) return exact;
  protocol.toLowerCase();
  if (protocol == "midea_ir" || protocol == "midea") return MIDEA;
  if (protocol == "carrier") return CARRIER_AC64;
  if (protocol == "panasonic") return PANASONIC_AC;
  if (protocol == "mitsubishi") return MITSUBISHI_AC;
  if (protocol == "samsung") return SAMSUNG_AC;
  if (protocol == "haier") return HAIER_AC;
  if (protocol == "hitachi") return HITACHI_AC;
  if (protocol == "fujitsu") return FUJITSU_AC;
  if (protocol == "toshiba") return TOSHIBA_AC;
  if (protocol == "sharp") return SHARP_AC;
  if (protocol == "whirlpool") return WHIRLPOOL_AC;
  // Do not guess an encoder for generic_ac, koppel_ir or other unknown families.
  return exact;
}
bool switchValue(JsonVariantConst value, bool &result) {
  if (value.is<bool>()) { result = value.as<bool>(); return true; }
  String text = value.is<const char *>() ? value.as<String>() : "";
  if (text == "on") { result = true; return true; }
  if (text == "off") { result = false; return true; }
  return false;
}
// BEGIN GENERATED AC CAPABILITIES
const char AC_CAPABILITY_JSON[] PROGMEM = R"ACREG({"aliases":{"MIDEA_IR":"MIDEA","MITSUBISHI":"MITSUBISHI_AC","PANASONIC":"PANASONIC_AC","SAMSUNG":"SAMSUNG_AC","CARRIER":"CARRIER_AC64","HAIER":"HAIER_AC","HITACHI":"HITACHI_AC","FUJITSU":"FUJITSU_AC","TOSHIBA":"TOSHIBA_AC","SHARP":"SHARP_AC","WHIRLPOOL":"WHIRLPOOL_AC"},"protocols":{"TCL112AC":{"protocol":"TCL112AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":true,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":true,"filter":true,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":31,"step":0.5,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1},"fan_decode_aliases":{"1":"quiet","5":"high"},"mode_rules":{"fan":{"temperature_control":false}},"models":{"1":"TAC09CHSD","2":"GZ055BE1"},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","eco","display","filter","swing_vertical","swing_horizontal"]},"DAIKIN":{"protocol":"DAIKIN","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":true,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":false,"filter":false,"clean":true,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":10,"max":32,"step":0.5,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1,"max":5},"fan_decode_aliases":{"1":"quiet","5":"max"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","quiet","eco","clean","swing_vertical","swing_horizontal"]},"DAIKIN2":{"protocol":"DAIKIN2","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":true,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":true,"filter":true,"clean":true,"beep":true,"timer":false,"i_feel":false},"temperature":{"min":10,"max":32,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1,"max":5},"fan_decode_aliases":{"1":"quiet","5":"max"},"mode_rules":{"fan":{"temperature_control":false},"cool":{"min":18}},"models":{},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","quiet","eco","display","filter","clean","beep","sleep","swing_vertical","swing_horizontal"]},"DAIKIN64":{"protocol":"DAIKIN64","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":false,"swing_vertical":true,"swing_horizontal":false,"sleep":true,"display":false,"filter":false,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":30,"step":1,"unit":"C","modes":["cool","heat","dry"]},"modes":["cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1,"max":5},"fan_decode_aliases":{"1":"quiet","5":"max"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"power_toggle":true,"decode_fields":["temp","mode","fan","turbo","quiet","sleep","swing_vertical"]},"DAIKIN216":{"protocol":"DAIKIN216","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":false,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":false,"filter":false,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":10,"max":32,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1,"max":5},"fan_decode_aliases":{"1":"quiet","5":"max"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","quiet","swing_vertical","swing_horizontal"]},"GREE":{"protocol":"GREE","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":false,"eco":true,"swing_vertical":true,"swing_horizontal":true,"sleep":true,"display":true,"filter":false,"clean":true,"beep":false,"timer":false,"i_feel":true},"temperature":{"min":16,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":1,"medium":3,"high":4},"fan_decode_aliases":{"1":"low","2":"medium","5":"high"},"mode_rules":{"fan":{"temperature_control":false},"auto":{"temperature_control":false,"fixed_temp":25},"dry":{"fixed_fan":"low"}},"models":{"1":"YAW1F","2":"YBOFB","3":"YX1FSF"},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","eco","display","clean","sleep","swing_vertical","swing_horizontal","i_feel"]},"MIDEA":{"protocol":"MIDEA","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":true,"swing_vertical":true,"swing_horizontal":false,"sleep":true,"display":true,"filter":false,"clean":true,"beep":false,"timer":false,"i_feel":true},"temperature":{"min":17,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4},"fan_decode_aliases":{"1":"low","5":"high"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"decode_fields":["power","temp","mode","fan","eco","sleep","swing_vertical"]},"PANASONIC_AC":{"protocol":"PANASONIC_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":false,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":false,"filter":true,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1,"max":5},"fan_decode_aliases":{"1":"quiet","5":"max"},"mode_rules":{"fan":{"temperature_control":false}},"models":{"1":"kPanasonicLke","2":"kPanasonicNke","3":"kPanasonicDke","4":"kPanasonicJke","5":"kPanasonicCkp","6":"kPanasonicRkr"},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","quiet","filter","swing_vertical","swing_horizontal"]},"SAMSUNG_AC":{"protocol":"SAMSUNG_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":true,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":true,"filter":true,"clean":true,"beep":true,"timer":false,"i_feel":false},"temperature":{"min":16,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"max":5},"fan_decode_aliases":{"1":"low","5":"max"},"mode_rules":{"fan":{"temperature_control":false},"auto":{"fixed_fan":"auto"}},"models":{},"model_rules":{},"notes":["Sleep requires a duration; boolean sleep is not encoded by this profile."],"decode_fields":["power","temp","mode","fan","turbo","quiet","eco","display","filter","clean","beep","sleep","swing_vertical","swing_horizontal"]},"MITSUBISHI_AC":{"protocol":"MITSUBISHI_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":false,"quiet":true,"eco":false,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":false,"filter":false,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":31,"step":0.5,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1,"max":5},"fan_decode_aliases":{"1":"quiet","5":"max"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"decode_fields":["power","temp","mode","fan","quiet","swing_vertical","swing_horizontal"]},"CARRIER_AC64":{"protocol":"CARRIER_AC64","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":false,"quiet":false,"eco":false,"swing_vertical":true,"swing_horizontal":false,"sleep":true,"display":false,"filter":false,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":30,"step":1,"unit":"C","modes":["cool","heat"]},"modes":["cool","heat","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4},"fan_decode_aliases":{"1":"low","5":"high"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"decode_fields":["power","temp","mode","fan","sleep","swing_vertical"]},"FUJITSU_AC":{"protocol":"FUJITSU_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":false,"quiet":true,"eco":false,"swing_vertical":true,"swing_horizontal":false,"sleep":false,"display":false,"filter":false,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1},"fan_decode_aliases":{"1":"quiet","5":"high"},"mode_rules":{"fan":{"temperature_control":false}},"models":{"1":"ARRAH2E","2":"ARDB1","3":"ARREB1E","4":"ARJW2","5":"ARRY4","6":"ARREW4E"},"model_rules":{"1":{"temperature":{"step":0.25},"features":{"turbo":false,"eco":false,"swing_horizontal":true},"full_state_min_bits":128},"2":{"temperature":{"step":0.25},"features":{"turbo":false,"eco":false,"swing_horizontal":false},"full_state_min_bits":120},"3":{"temperature":{"step":0.25},"features":{"turbo":true,"eco":true,"swing_horizontal":false},"full_state_min_bits":128},"4":{"temperature":{"step":0.25},"features":{"turbo":false,"eco":false,"swing_horizontal":true},"full_state_min_bits":120},"5":{"temperature":{"step":0.25},"features":{"turbo":false,"eco":false,"swing_horizontal":true},"full_state_min_bits":128},"6":{"temperature":{"step":0.5},"features":{"turbo":false,"eco":false,"swing_horizontal":true},"full_state_min_bits":128}},"requires_model":true,"full_state_min_bits":128,"decode_fields":["power","temp","mode","fan","turbo","quiet","eco","filter","clean","swing_vertical","swing_horizontal"]},"HAIER_AC":{"protocol":"HAIER_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":false,"quiet":false,"eco":false,"swing_vertical":true,"swing_horizontal":false,"sleep":true,"display":false,"filter":true,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4},"fan_decode_aliases":{"1":"low","5":"high"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"decode_fields":["temp","mode","fan","filter","sleep","swing_vertical"]},"TOSHIBA_AC":{"protocol":"TOSHIBA_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":false,"eco":true,"swing_vertical":true,"swing_horizontal":false,"sleep":false,"display":false,"filter":true,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":17,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"max":5},"fan_decode_aliases":{"1":"low","5":"max"},"mode_rules":{"fan":{"temperature_control":false}},"models":{"1":"kToshibaGenericRemote_B"},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","eco","filter"]},"SHARP_AC":{"protocol":"SHARP_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":false,"eco":false,"swing_vertical":true,"swing_horizontal":false,"sleep":false,"display":true,"filter":true,"clean":true,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":15,"max":30,"step":1,"unit":"C","modes":["cool","heat"]},"modes":["auto","cool","heat","dry"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"max":5},"fan_decode_aliases":{"1":"low","5":"max"},"mode_rules":{"fan":{"temperature_control":false},"auto":{"temperature_control":false},"dry":{"temperature_control":false}},"models":{"1":"A907","2":"A705","3":"A903"},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","eco","display","filter","clean","swing_vertical"]},"HITACHI_AC":{"protocol":"HITACHI_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":false,"quiet":false,"eco":false,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":false,"filter":false,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":32,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"max":5},"fan_decode_aliases":{"1":"low","5":"max"},"mode_rules":{"fan":{"temperature_control":false}},"models":{},"model_rules":{},"decode_fields":["power","temp","mode","fan","swing_vertical","swing_horizontal"]},"WHIRLPOOL_AC":{"protocol":"WHIRLPOOL_AC","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":false,"eco":false,"swing_vertical":true,"swing_horizontal":false,"sleep":true,"display":true,"filter":false,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":18,"max":30,"step":1,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4},"fan_decode_aliases":{"1":"low","5":"high"},"mode_rules":{"fan":{"temperature_control":false},"auto":{"temperature_control":false,"fixed_fan":"auto"}},"models":{"1":"DG11J13A","2":"DG11J191"},"model_rules":{"1":{"temperature":{"min":18,"max":32}},"2":{"temperature":{"min":16,"max":30}}},"power_toggle":true,"decode_fields":["power","temp","mode","fan","turbo","display","sleep","swing_vertical"]},"TEKNOPOINT":{"protocol":"TEKNOPOINT","source":"IRremoteESP8266 2.9.0","confidence":"library","features":{"power":true,"temperature":true,"turbo":true,"quiet":true,"eco":true,"swing_vertical":true,"swing_horizontal":true,"sleep":false,"display":true,"filter":true,"clean":false,"beep":false,"timer":false,"i_feel":false},"temperature":{"min":16,"max":31,"step":0.5,"unit":"C","modes":["auto","cool","heat","dry"]},"modes":["auto","cool","heat","dry","fan"],"fan_map":{"auto":0,"low":2,"medium":3,"high":4,"quiet":1},"fan_decode_aliases":{"1":"quiet","5":"high"},"mode_rules":{"fan":{"temperature_control":false}},"models":{"1":"TAC09CHSD","2":"GZ055BE1"},"model_rules":{},"decode_fields":["power","temp","mode","fan","turbo","eco","display","filter","swing_vertical","swing_horizontal"]}}})ACREG";
JsonDocument acRegistry;
bool acRegistryReady=false;
void ensureAcRegistry() {
  if(!acRegistryReady)acRegistryReady=!deserializeJson(acRegistry,AC_CAPABILITY_JSON);
}
void mergeAcCaps(JsonObject target,JsonObjectConst change) {
  for(JsonPairConst item:change){
    if(item.value().is<JsonObjectConst>() && target[item.key()].is<JsonObject>())mergeAcCaps(target[item.key()].as<JsonObject>(),item.value().as<JsonObjectConst>());
    else target[item.key()].set(item.value());
  }
}
void resolveAcProfile(const String &protocol,int16_t model,JsonDocument &profile) {
  ensureAcRegistry();profile.set(acRegistry["protocols"][protocol].as<JsonVariantConst>());
  JsonObjectConst change=profile["model_rules"][String(model)].as<JsonObjectConst>();
  if(!change.isNull()){
    JsonDocument copy;copy.set(change);mergeAcCaps(profile.as<JsonObject>(),copy.as<JsonObjectConst>());
  }
}
bool acProfileReady(JsonVariantConst profile,int16_t model) {
  return !profile.isNull() && (!(profile["requires_model"]|false) || !profile["models"][String(model)].isNull());
}
String profileFan(const stdAc::state_t &state) {
  JsonDocument profile;resolveAcProfile(typeToString(state.protocol),state.model,profile);
  String code=String((int)state.fanspeed);
  if(profile["fan_decode_aliases"][code].is<const char *>())return profile["fan_decode_aliases"][code].as<String>();
  for(JsonPairConst item:profile["fan_map"].as<JsonObjectConst>())if(item.value().as<int>()==(int)state.fanspeed)return String(item.key().c_str());
  return ""; // A native value without an audited mapping is not fabricated.
}
bool validateAcProfile(JsonVariantConst payload,decode_type_t type,int16_t model,String &error) {
  JsonDocument profile;resolveAcProfile(typeToString(type),model,profile);
  if(!acProfileReady(profile.as<JsonVariantConst>(),model)){error="Choose an audited exact AC protocol and remote model.";return false;}
  JsonVariantConst state=payload["state"];String mode=state["mode"]|"",fan=state["fan"]|"";
  bool allowed=false;for(JsonVariantConst item:profile["modes"].as<JsonArrayConst>())if(item.as<String>()==mode)allowed=true;
  if(!allowed || profile["fan_map"][fan].isNull()){error="Operating mode or fan is unavailable for this model.";return false;}
  JsonVariantConst rule=profile["mode_rules"][mode],range=profile["temperature"];
  float lo=range["min"]|NAN,hi=range["max"]|NAN,step=range["step"]|NAN,temp=state["temp"].as<float>();
  if(!rule["min"].isNull())lo=fmaxf(lo,rule["min"].as<float>());
  if(!rule["max"].isNull())hi=fminf(hi,rule["max"].as<float>());
  if(!rule["fixed_temp"].isNull())lo=hi=rule["fixed_temp"].as<float>();
  if(!(profile["features"]["temperature"]|false) || !isfinite(temp) || !isfinite(lo) || !isfinite(hi) || !isfinite(step) || step<=0 ||
     temp<lo || temp>hi || fabsf((temp-lo)/step-roundf((temp-lo)/step))>0.001f){error="Temperature is outside this protocol/model range or step.";return false;}
  if(!rule["fixed_fan"].isNull() && fan!=rule["fixed_fan"].as<String>()){error="This mode requires its protocol-specific fan speed.";return false;}
  JsonVariantConst limits=payload["capability_constraints"];
  if(!limits.isNull()){
    if(String(limits["protocol"]|"")!=typeToString(type) || (!limits["model"].isNull() && limits["model"].as<int>()!=model) ||
       !limits["min"].is<float>() || !limits["max"].is<float>() || !limits["step"].is<float>()){
      error="Invalid cloud capability constraints.";return false;
    }
    float a=limits["min"],b=limits["max"],d=limits["step"];
    if(a<lo || b>hi || d<step || temp<a || temp>b || d<=0 || fabsf((temp-a)/d-roundf((temp-a)/d))>0.001f){
      error="Temperature does not match the admin-verified range and steps.";return false;
    }
  }
  for(JsonPairConst item:state.as<JsonObjectConst>()){
    String key=item.key().c_str();if(key=="power"||key=="mode"||key=="temp"||key=="fan")continue;
    String feature=key=="swing"?"swing_vertical":key;
    bool value;if(profile["features"][feature].isNull() || !switchValue(item.value(),value) || (value && !(profile["features"][feature]|false))){
      error="Unsupported AC feature: "+key;return false;
    }
  }
  return true;
}
// END GENERATED AC CAPABILITIES

bool prepareAcState(JsonVariantConst payload, stdAc::state_t &desired, String &error) {
  if (!payload.is<JsonObjectConst>() || !payload["state"].is<JsonObjectConst>()) { error="Full AC state is required.";return false; }
  decode_type_t type=transmitterProtocol(payload["protocol"]|"");
  if(type==UNKNOWN || !IRac::isProtocolSupported(type)){error="Unsupported AC protocol; raw learning remains available.";return false;}
  JsonVariantConst state=payload["state"];bool power;String mode=state["mode"]|"",fan=state["fan"]|"";
  if(!switchValue(state["power"],power)||state["temp"].is<bool>()||(!state["temp"].is<double>()&&!state["temp"].is<long>())){error="Invalid AC power or temperature.";return false;}
  int16_t model=haveLastAcState&&lastAcState.protocol==type?lastAcState.model:IR_AC_MODEL;
  JsonVariantConst selected=payload["resolved_model"].isNull()?payload["model"]:payload["resolved_model"];
  if(!selected.isNull()){
    if(!selected.is<int>()||selected.as<int>() < -1||selected.as<int>()>32767){error="Invalid AC remote model.";return false;}model=selected.as<int>();
  }
  if(!validateAcProfile(payload,type,model,error))return false;
  JsonDocument profile;resolveAcProfile(typeToString(type),model,profile);
  IRac::initState(&desired);if(haveLastAcState&&lastAcState.protocol==type&&lastAcState.model==model)desired=lastAcState;
  desired.protocol=type;desired.model=model;desired.power=power;desired.celsius=true;desired.degrees=state["temp"].as<float>();
  desired.mode=IRac::strToOpmode(mode.c_str());desired.fanspeed=(stdAc::fanspeed_t)profile["fan_map"][fan].as<int>();
  desired.quiet=fan=="quiet";
  for(const char *field:{"swing","swing_vertical","swing_horizontal","turbo","quiet","eco","sleep","display","filter","clean","beep","i_feel"}){
    String feature=String(field)=="swing"?"swing_vertical":field;bool enabled=false;
    if(!state[field].isNull())switchValue(state[field],enabled);
    else if(profile["features"][feature]|false)continue;
    if(!strcmp(field,"swing")||!strcmp(field,"swing_vertical"))desired.swingv=enabled?stdAc::swingv_t::kAuto:stdAc::swingv_t::kOff;
    else if(!strcmp(field,"swing_horizontal"))desired.swingh=enabled?stdAc::swingh_t::kAuto:stdAc::swingh_t::kOff;
    else if(!strcmp(field,"turbo"))desired.turbo=enabled;
    else if(!strcmp(field,"quiet"))desired.quiet=enabled;
    else if(!strcmp(field,"eco"))desired.econo=enabled;
    else if(!strcmp(field,"sleep"))desired.sleep=enabled?0:-1;
    else if(!strcmp(field,"display"))desired.light=enabled;
    else if(!strcmp(field,"filter"))desired.filter=enabled;
    else if(!strcmp(field,"clean"))desired.clean=enabled;
    else if(!strcmp(field,"beep"))desired.beep=enabled;
    else if(!strcmp(field,"i_feel"))desired.iFeel=enabled;
  }
  if((type==TCL112AC||type==TEKNOPOINT)&&desired.turbo){
    // Preserve the TCL encoder's independent Turbo bit, High fan and vertical swing behavior.
    desired.fanspeed=stdAc::fanspeed_t::kMax;desired.swingv=stdAc::swingv_t::kAuto;
  }
  return true;
}
void rememberAcState(const stdAc::state_t &state) {
  lastAcState = state; haveLastAcState = true;
  JsonDocument saved;
  saved["protocol"] = typeToString(state.protocol); saved["model"] = state.model;
  saved["state"]["power"] = state.power ? "on" : "off";
  saved["state"]["temp"] = state.celsius ? state.degrees : (state.degrees - 32.0f) * 5.0f / 9.0f;
  saved["state"]["mode"] = commonMode(state.mode).length() ? commonMode(state.mode) : "auto";
  saved["state"]["fan"] = profileFan(state);
  saved["state"]["swing"] = state.swingv != stdAc::swingv_t::kOff ? "on" : "off";
  saved["state"]["turbo"] = state.turbo ? "on" : "off";
  saved["state"]["eco"] = state.econo ? "on" : "off";
  saved["state"]["sleep"] = state.sleep >= 0 ? "on" : "off";
  String json; serializeJson(saved,json);
  if (prefs.getString("ir-state") != json) prefs.putString("ir-state",json);
}
void transmitAcIntent(const String &id, JsonVariantConst payload) {
  if (!IR_TX_ENABLED) { setAck(id,false,JsonVariantConst(),"IR transmitter is disabled in this sketch."); return; }
  if (String(payload["aircon_id"] | "").isEmpty()) { setAck(id,false,JsonVariantConst(),"AC profile ID is required."); return; }
  stdAc::state_t desired; String error;
  if (!prepareAcState(payload,desired,error)) { setAck(id,false,JsonVariantConst(),error); return; }
  // Serialize receiver access so the capture task cannot decode our own IR transmission.
  if (!irCaptureMutex || xSemaphoreTake(irCaptureMutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
    setAck(id,false,JsonVariantConst(),"IR receiver is busy; retry the command."); return;
  }
  receiver.disableIRIn();
  const stdAc::state_t *previous = haveLastAcState && lastAcState.protocol == desired.protocol ? &lastAcState : nullptr;
  bool sent = transmitter.sendAc(desired,previous);
  digitalWrite(IR_TX_PIN, IR_TX_INVERTED ? HIGH : LOW);
  delay(100); receiver.enableIRIn(); xSemaphoreGive(irCaptureMutex);
  if (!sent) { setAck(id,false,JsonVariantConst(),"This IR protocol could not be transmitted."); return; }
  rememberAcState(desired);
  JsonDocument result;
  result["delivery_status"] = "transmitted";
  result["aircon_id"] = payload["aircon_id"];
  result["protocol"] = typeToString(desired.protocol);
  result["state"].set(payload["state"]);
  // This receipt confirms an IR send attempt, not physical AC operation.
  setAck(id,true,result.as<JsonVariantConst>());
  Serial.printf("IR transmitted: %s | power: %s | %.1f C | mode: %s | fan: %s | GPIO: %u\n",
    typeToString(desired.protocol).c_str(),desired.power ? "on" : "off",desired.degrees,
    commonMode(desired.mode).c_str(),commonFan(desired.fanspeed).c_str(),IR_TX_PIN);
}

void publishCaptureMetadata(JsonVariantConst frame) {
  JsonDocument metadata;
  metadata["sequence"] = frame["sequence"];
  metadata["protocol"] = frame["protocol"];
  metadata["raw_type"] = frame["raw_type"];
  metadata["hex"] = frame["hex"];
  metadata["raw_count"] = frame["raw_count"];
  metadata["captured_at_epoch_ms"] = frame["captured_at_epoch_ms"];
  metadata["frame_kind"] = frame["frame_kind"];
  if (!frame["state"].isNull()) metadata["state"] = frame["state"];
  String value; serializeJson(metadata, value);
  if (value.length() >= sizeof(captureCache)) return;
  portENTER_CRITICAL(&infoMutex);
  const uint32_t sequence = frame["sequence"] | 0U;
  if ((int32_t)(sequence - publishedCaptureSequence) >= 0) {
    snprintf(captureCache, sizeof(captureCache), "%s", value.c_str());
    publishedCaptureSequence = sequence;
  }
  portEXIT_CRITICAL(&infoMutex);
}

bool tclFrame(const decode_results &packet) {
  return packet.decode_type == decode_type_t::TCL112AC || packet.decode_type == decode_type_t::TEKNOPOINT;
}
bool hasFreshPower(const decode_results &packet) {
  // TCL Type 2 changes Quiet only; toCommon(prev) otherwise copies old power/mode/temp.
  return !tclFrame(packet) || (packet.bits == kTcl112AcBits && (packet.state[3] & 0x03) == kTcl112AcNormal);
}
void queueIrFrame(const decode_results &packet, const uint16_t offset, const uint16_t count) {
  static IrCapturedFrame item;
  item.packet = packet; item.packet.rawbuf = nullptr;
  item.packet.rawlen = min((uint16_t)(count + 1), IR_CAPTURE_BUFFER);
  item.ticks[0] = packet.rawbuf[offset - 1];
  for (uint16_t i = 1; i < item.packet.rawlen; i++) item.ticks[i] = packet.rawbuf[offset + i - 1];
  item.sequence = ++captureSequence; item.capturedMs = millis(); item.epochMs = 0;
  if (clockReady()) {
    timeval now; gettimeofday(&now, nullptr);
    item.epochMs = (uint64_t)now.tv_sec * 1000ULL + now.tv_usec / 1000;
  }
  // Keep the latest full AC frame separately so trailing noise cannot evict OFF.
  if (hasACState(packet.decode_type) && hasFreshPower(packet)) xQueueOverwrite(irFullQueue, &item);
  xQueueOverwrite(irLatestQueue, &item);
  // Bluetooth discovery stays responsive while the main task waits for HTTPS.
  JsonDocument metadata;
  metadata["sequence"] = item.sequence; metadata["protocol"] = typeToString(packet.decode_type);
  metadata["raw_type"] = metadata["protocol"]; metadata["hex"] = resultToHexidecimal(&packet);
  metadata["raw_count"] = item.packet.rawlen - 1; metadata["captured_at_epoch_ms"] = item.epochMs;
  metadata["frame_kind"] = tclFrame(packet) && !hasFreshPower(packet) ? "settings_only" : "captured";
  publishCaptureMetadata(metadata.as<JsonVariantConst>());
}
bool decodeFollowingTcl(const decode_results &source, const uint16_t offset, decode_results &result) {
  // The library's protocol-specific decoder is private. Validate a following
  // TCL block with its public timing matchers and the library checksum.
  const uint16_t timings = 2 * kTcl112AcBits + 3;
  if (offset + timings > source.rawlen) return false;
  const uint8_t tolerance = receiver.getTolerance() + kTcl112AcTolerance;
  if (!receiver.matchMark(source.rawbuf[offset], kTcl112AcHdrMark, kTcl112AcHdrMarkTolerance, 0) ||
      !receiver.matchSpace(source.rawbuf[offset + 1], kTcl112AcHdrSpace, tolerance, 0)) return false;
  result = source;
  memset(result.state, 0, sizeof(result.state));
  for (uint16_t bit = 0; bit < kTcl112AcBits; bit++) {
    const uint16_t pos = offset + 2 + bit * 2;
    if (!receiver.matchMark(source.rawbuf[pos], kTcl112AcBitMark, tolerance, 0)) return false;
    if (receiver.matchSpace(source.rawbuf[pos + 1], kTcl112AcOneSpace, tolerance, 0))
      result.state[bit / 8] |= (uint8_t)(1U << (bit % 8));
    else if (!receiver.matchSpace(source.rawbuf[pos + 1], kTcl112AcZeroSpace, tolerance, 0)) return false;
  }
  if (!receiver.matchMark(source.rawbuf[offset + timings - 1], kTcl112AcBitMark, tolerance, 0)) return false;
  if (result.state[0] != 0x23 || result.state[1] != 0xCB || result.state[2] != 0x26 ||
      !IRTcl112Ac::validChecksum(result.state, kTcl112AcStateLength)) return false;
  result.decode_type = decode_type_t::TCL112AC; result.bits = kTcl112AcBits; result.repeat = false;
  return true;
}
void irCaptureTask(void *) {
  decode_results packet;
  for (;;) {
    if (xSemaphoreTake(irCaptureMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
      if (receiver.decode(&packet) && !packet.overflow && !packet.repeat && packet.rawlen >= 4) {
        const bool tcl = tclFrame(packet) && packet.bits == kTcl112AcBits;
        const uint16_t timings = tcl ? 2 * kTcl112AcBits + 3 : packet.rawlen - 1;
        queueIrFrame(packet, kStartOffset, min(timings, (uint16_t)(packet.rawlen - 1)));
        if (tcl) {
          // A saved capture can contain a Quiet frame followed by the normal OFF frame.
          const uint16_t stride = 2 * kTcl112AcBits + 4;
          for (uint16_t offset = kStartOffset + stride; offset + timings <= packet.rawlen; offset += stride) {
            decode_results following = packet;
            if (!decodeFollowingTcl(packet, offset, following)) break;
            queueIrFrame(following, offset, timings);
          }
        }
      }
      // save_buffer=true makes decode() rearm automatically. Do not reset a new frame.
      xSemaphoreGive(irCaptureMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(5) ? pdMS_TO_TICKS(5) : 1);
  }
}
// Advertise controls implemented by the detected decoder/encoder, independently of the UI brand.
void addReceiverAcCapabilities(JsonDocument &frame, const stdAc::state_t &state) {
  JsonDocument profile;resolveAcProfile(typeToString(state.protocol),state.model,profile);
  if(profile.isNull())return;
  JsonObject caps=frame["ac_capabilities"].to<JsonObject>();
  for(JsonPairConst feature:profile["features"].as<JsonObjectConst>())caps[feature.key()]=feature.value();
  caps["swing"]=profile["features"]["swing_vertical"];
  caps["min_temp"]=profile["temperature"]["min"];caps["max_temp"]=profile["temperature"]["max"];caps["temperature_step"]=profile["temperature"]["step"];
  caps["source"]="IRremoteESP8266 2.9.0";caps["confidence"]="library_unverified";
  JsonArray modes=caps["modes"].to<JsonArray>();for(JsonVariantConst mode:profile["modes"].as<JsonArrayConst>())modes.add(mode);
  JsonArray fans=caps["fans"].to<JsonArray>();for(JsonPairConst fan:profile["fan_map"].as<JsonObjectConst>())fans.add(fan.key().c_str());
}
void addDecodedAcState(JsonDocument &frame,const stdAc::state_t &state,const stdAc::state_t *previous) {
  JsonDocument profile;resolveAcProfile(typeToString(state.protocol),state.model,profile);
  if(profile.isNull())return; // Recognized but unaudited decoders retain raw learning only.
  if(state.protocol==TOSHIBA_AC && decoded.bits==56)return; // Swing-only short packet does not contain absolute full settings.
  const auto decodedField=[&profile](const char *key){for(JsonVariantConst field:profile["decode_fields"].as<JsonArrayConst>())if(field.as<String>()==key)return true;return false;};
  JsonObject out=frame["state"].to<JsonObject>();
  if(state.model>0)frame["remote_model"]=state.model;
  const bool shortFujitsu=state.protocol==FUJITSU_AC && decoded.bits<(profile["full_state_min_bits"]|128);
  if(shortFujitsu){
    IRFujitsuAC remote(IR_RX_PIN);remote.setRaw(decoded.state,decoded.bits/8);
    uint8_t command=remote.getCmd();
    if(command==kFujitsuAcCmdTurnOff)out["power"]=false;
    else if(command==kFujitsuAcCmdEcono)out["eco"]=true;
    else if(command==kFujitsuAcCmdPowerful)out["turbo"]=true;
    // Swing toggles and settings copied from a previous short packet are not absolute measurements.
  }else{
    if(decodedField("power") && (!(profile["power_toggle"]|false)||previous))out["power"]=state.power;
    if(decodedField("temp"))out["temp"]=state.celsius?state.degrees:(state.degrees-32.0f)*5.0f/9.0f;
    String mode=commonMode(state.mode),fan=profileFan(state);
    if(mode.length()&&decodedField("mode"))out["mode"]=mode;if(fan.length()&&decodedField("fan"))out["fan"]=fan;
    const auto features=profile["features"];
    if((features["turbo"]|false)&&decodedField("turbo"))out["turbo"]=state.turbo;
    if((features["quiet"]|false)&&decodedField("quiet"))out["quiet"]=state.quiet;
    if((features["swing_vertical"]|false)&&decodedField("swing_vertical")){out["swing"]=state.swingv!=stdAc::swingv_t::kOff;out["swing_vertical"]=out["swing"];}
    if((features["swing_horizontal"]|false)&&decodedField("swing_horizontal"))out["swing_horizontal"]=state.swingh!=stdAc::swingh_t::kOff;
    if((features["eco"]|false)&&decodedField("eco"))out["eco"]=state.econo;
    if((features["sleep"]|false)&&decodedField("sleep"))out["sleep"]=state.sleep>=0;
    if((features["display"]|false)&&decodedField("display"))out["display"]=state.light;
    if((features["filter"]|false)&&decodedField("filter"))out["filter"]=state.filter;
    if((features["clean"]|false)&&decodedField("clean"))out["clean"]=state.clean;
    if((features["beep"]|false)&&decodedField("beep"))out["beep"]=state.beep;
    if((features["i_feel"]|false)&&decodedField("i_feel"))out["i_feel"]=state.iFeel;
  }
  if(!out.size()){frame.remove("state");return;}
  out["source"]="ir_receiver";
  frame["frame_kind"]=!out["power"].isNull()&&!out["temp"].isNull()&&!out["mode"].isNull()&&!out["fan"].isNull()?"full_state":"partial_state";
  if(String(frame["frame_kind"]|"")=="full_state")rememberAcState(state);
  addReceiverAcCapabilities(frame,state);
}
void processIrFrame(const IrCapturedFrame &capture) {
  decoded = capture.packet; decoded.rawbuf = const_cast<uint16_t *>(capture.ticks);
  JsonDocument frame;
  frame["success"] = true; frame["protocol"] = typeToString(decoded.decode_type);
  frame["raw_type"] = frame["protocol"]; frame["hex"] = resultToHexidecimal(&decoded);
  frame["bits"] = decoded.bits; frame["sequence"] = capture.sequence;
  frame["captured_at_ms"] = capture.capturedMs; frame["boot_count"] = bootCount;
  if (capture.epochMs) frame["captured_at_epoch_ms"] = capture.epochMs;
  String raw;
  for (uint16_t i = 1; i < decoded.rawlen; i++) {
    if (i > 1) raw += ',';
    raw += String((uint32_t)decoded.rawbuf[i] * kRawTick);
  }
  frame["raw_data"] = raw; frame["raw_count"] = decoded.rawlen - 1;
  const bool freshPower = hasFreshPower(decoded);
  frame["frame_kind"] = tclFrame(decoded) && !freshPower ? "settings_only" : "undecoded";
  stdAc::state_t acState;
  IRac::initState(&acState);
  const stdAc::state_t *previous = haveLastAcState && lastAcState.protocol == decoded.decode_type ? &lastAcState : nullptr;
  if (freshPower && IRAcUtils::decodeToState(&decoded, &acState, previous)) {
    addDecodedAcState(frame,acState,previous);
    if(!frame["state"].isNull()){
      JsonDocument lastDecoded;lastDecoded.set(frame.as<JsonVariantConst>());lastDecoded.remove("raw_data");
      latestDecodedCapture="";serializeJson(lastDecoded,latestDecodedCapture);
      Serial.printf("Decoded remote state: protocol %s | model %d | power %s | frame %s\n",
        typeToString(acState.protocol).c_str(),acState.model,
        frame["state"]["power"].isNull()?"not present":frame["state"]["power"].as<bool>()?"on":"off",
        String(frame["frame_kind"]|"").c_str());
    }
  } else {
    if (tclFrame(decoded) && !freshPower)
      Serial.println("TCL auxiliary frame: no fresh power/temperature/mode; previous power is not a new reading.");
    if (latestDecodedCapture.length()) {
      JsonDocument lastDecoded;
      if (!deserializeJson(lastDecoded, latestDecodedCapture)) frame["last_decoded"].set(lastDecoded.as<JsonVariantConst>());
    }
  }
  publishCaptureMetadata(frame.as<JsonVariantConst>());
  latestCapture = ""; serializeJson(frame, latestCapture);
  captureDirty = captureDirty || String(frame["frame_kind"] | "") == "full_state" || String(frame["frame_kind"] | "") == "partial_state";
  Serial.printf("Captured IR: %s, %u timings | seq %lu | bits %u | state %s\n",
    typeToString(decoded.decode_type).c_str(), decoded.rawlen - 1,
    (unsigned long)capture.sequence, decoded.bits, String(frame["hex"] | "").c_str());
  if (tclFrame(decoded))
    Serial.printf("TCL frame: type %u | raw power %s | capture age %lu ms\n",
      decoded.state[3] & 0x03, freshPower ? (decoded.state[5] & 0x04 ? "on" : "off") : "not present",
      (unsigned long)(millis() - capture.capturedMs));
  if (IR_DEBUG_RAW && decoded.decode_type == decode_type_t::UNKNOWN)
    Serial.println("IR raw timings (us): " + raw);
  if (learningId.length()) {
    setAck(learningId, true, frame.as<JsonVariantConst>()); learningId = "";
  }
}
void collectIR() {
  static IrCapturedFrame full, latest;
  bool haveFull = false, haveLatest = false;
  // Read both queues atomically with respect to the capture task's paired writes.
  if (xSemaphoreTake(irCaptureMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  haveFull = xQueueReceive(irFullQueue, &full, 0) == pdTRUE;
  haveLatest = xQueueReceive(irLatestQueue, &latest, 0) == pdTRUE;
  xSemaphoreGive(irCaptureMutex);
  if (haveFull) processIrFrame(full);
  if (haveLatest && (!haveFull || latest.sequence != full.sequence)) processIrFrame(latest);
}
void handleCommand(JsonVariantConst command) {
  String id = command["id"] | "", kind = command["kind"] | "";
  if (id.isEmpty() || id == completedCommand || id == learningId) return;
  if (kind == "learn_ir") {
    // Use a frame received after this request was created, even if it arrived during cloud delivery.
    JsonDocument recent;
    uint64_t requestedAt = command["created_at_epoch_ms"] | 0ULL;
    if (requestedAt && !deserializeJson(recent, latestCapture) && (recent["captured_at_epoch_ms"] | 0ULL) >= requestedAt) {
      setAck(id, true, recent.as<JsonVariantConst>());
    } else {
      learningId = id; learningDeadline = millis() + 6000;
      Serial.println("Learning: press the physical remote toward the IR receiver now.");
    }
  }
  else if (kind == "ping") {
    JsonDocument result; result["rssi"] = WiFi.RSSI(); result["ip_address"] = WiFi.localIP().toString();
    result["firmware_version"] = VERSION; setAck(id, true, result.as<JsonVariantConst>());
  } else if (kind == "configure") {
    applyConfig(command["payload"]);
    JsonDocument result; result["interval_ms"] = intervalMs; result["wake_time"] = wakeTime; result["sleep_time"] = sleepTime;
    setAck(id, true, result.as<JsonVariantConst>());
  } else if (kind == "ac_intent") {
    transmitAcIntent(id,command["payload"]);
  } else { setAck(id, false, JsonVariantConst(), "Unsupported cloud command."); }
}
String isoUtc(time_t seconds) {
  tm value; gmtime_r(&seconds, &value); char result[25]; strftime(result, sizeof(result), "%Y-%m-%dT%H:%M:%SZ", &value); return String(result);
}
void captureTelemetryReading() {
  if (millis() - lastReportMs < intervalMs || registryId.isEmpty() || projectUrl.isEmpty()) return;
  lastReportMs = millis();
  if (!clockReady()) { telemetryUploadError = "Measurement time unavailable until the clock synchronizes."; missedMeasurements++; return; }
  updateRotationMeasurement();
  JsonDocument reading;
  reading["report_id"] = deviceId + "-" + String(bootCount) + "-" + String(reportSequence);
  reading["node_id"] = registryId; reading["boot_id"] = deviceId + "-" + String(bootCount);
  reading["sequence"] = reportSequence; reading["observed_at"] = isoUtc(time(nullptr));
  reading["interval_seconds"] = intervalMs / 1000;
  reading["battery"] = batteryVoltage();  // Explicit MOCK 1S voltage; never percent.
  if (WiFi.status() == WL_CONNECTED) reading["rssi"] = WiFi.RSSI(); else reading["rssi"] = nullptr;
  reading["outlet_temperature_c"] = nullptr;  // Temperature sensing is excluded; preserve the nullable transport field.
  if (isfinite(measuredRotationRpm)) reading["rotation_rpm"] = measuredRotationRpm; else reading["rotation_rpm"] = nullptr;
  reading["rotation_quality"] = isfinite(measuredRotationRpm) ? "ok" : "missing";
  if (telemetryOutbox.append(reading, bootCount, reportSequence)) {
    lastMeasurementAt = reading["observed_at"].as<String>(); reportSequence++; telemetryUploadError = "";
  } else missedMeasurements++;
}

bool deliverTelemetryReadings() {
  if (!telemetryOutbox.pending() || !telemetryOutbox.ready || WiFi.status() != WL_CONNECTED || !clockReady()) return false;
  JsonDocument request, response;
  request["p_device_id"] = deviceId; request["p_token"] = deviceToken;
  JsonArray readings = request["p_readings"].to<JsonArray>();
  if (!telemetryOutbox.batch(readings)) return false;
  const int code = postCloudRpc("ecotrack_upload_measurements", request, response);
  if (code != 200 || response["success"] != true || response["node_id"].as<String>() != registryId || !response["acknowledged_ids"].is<JsonArray>()) {
    telemetryUploadError = code == 404 ? "Cloud measurement update required; queued readings retained." : "Measurement delivery not confirmed; queued readings retained.";
    return false;
  }
  if (!telemetryOutbox.acknowledge(JsonArrayConst(readings), response["acknowledged_ids"].as<JsonArrayConst>())) return false;
  telemetryUploadError = ""; return true;
}

bool exchange(const String &sleepingUntil = "") {
  if (WiFi.status() != WL_CONNECTED || !clockReady() || projectUrl.isEmpty() || !validToken(deviceToken)) return false;
  JsonDocument request;
  request["p_device_id"] = deviceId; request["p_token"] = deviceToken;
  JsonObject status = request["p_status"].to<JsonObject>();
  status["firmware_version"] = VERSION; status["wifi_ssid"] = WiFi.SSID();
  status["ip_address"] = WiFi.localIP().toString(); status["rssi"] = WiFi.RSSI();
  status["capabilities"]["ir_receiver"] = true; status["capabilities"]["ir_transmitter"] = IR_TX_ENABLED;
  status["applied_config"]["interval_seconds"] = intervalMs / 1000;
  status["applied_config"]["wake_time"] = wakeTime; status["applied_config"]["sleep_time"] = sleepTime;
  status["applied_config"]["telemetry_pending"] = telemetryOutbox.pending();
  status["applied_config"]["telemetry_capacity"] = TelemetryOutbox::CAPACITY;
  status["applied_config"]["telemetry_error"] = telemetryOutbox.error.length() ? telemetryOutbox.error : telemetryUploadError;
  status["applied_config"]["measurement_clock_ready"] = clockReady();
  status["applied_config"]["last_measurement_at"] = lastMeasurementAt;
  status["applied_config"]["missed_measurements"] = missedMeasurements;
  writeBatteryStatus(status["applied_config"].as<JsonObject>());
  if (sleepingUntil.length()) status["sleeping_until"] = sleepingUntil;
  JsonDocument capture, ack;
  if (captureDirty && immediateObservationSupport < 0 && !deserializeJson(capture, latestCapture)) status["latest_ir"].set(capture.as<JsonVariantConst>());
  if (pendingAck.length() && !deserializeJson(ack, pendingAck)) request["p_ack"].set(ack.as<JsonVariantConst>());
  JsonDocument response;
  int code = postCloudRpc("ecotrack_device_exchange", request, response);
  if (code != 200 || response["success"] != true) {
    cloudStatus = "error";
    lastError = code == 401 || code == 403 ? "Cloud authentication failed. Reprovision this device." : String("Supabase request failed (HTTP ") + code + ").";
    Serial.println(lastError); return false;
  }
  cloudStatus = "verified"; lastError = ""; registryId = response["node_id"] | "";
  if (immediateObservationSupport < 0) captureDirty = false;
  // Measurement delivery is acknowledged independently of heartbeats.
  if (pendingAck.length()) { pendingAck = ""; prefs.remove("ack"); }
  applyConfig(response["config"]);
  if (saveCloudAfterVerify) {
    prefs.putString("url", projectUrl); prefs.putString("public", publicKey); prefs.putString("token", deviceToken);
    prefs.putString("node", registryId); saveCloudAfterVerify = false;
  }
  if (sleepingUntil.isEmpty() && !response["command"].isNull()) handleCommand(response["command"]);
  return true;
}
void processProvisioning() {
  ProvisionMessage message;
  if (!xQueueReceive(provisionQueue, &message, 0)) return;
  JsonDocument document;
  if (deserializeJson(document, message.json)) return;
  requestId = document["request_id"] | ""; lastError = "";
  String newSSID = document["ssid"] | "", newPassword = document["pass"] | "";
  if (String(document["device_id"] | "") != deviceId || newSSID.isEmpty() || newSSID.length() > 32 || newPassword.length() < 8 || newPassword.length() > 63) {
    wifiStatus = "error"; lastError = "Invalid Wi-Fi credentials or device identity."; return;
  }
  if (!document["supabase_url"].isNull()) {
    String url = document["supabase_url"] | "", key = document["supabase_key"] | "", token = document["device_token"] | "";
    if (!url.startsWith("https://") || url.length() > 160 || !validPublicKey(key) || !validToken(token)) {
      cloudStatus = "error"; lastError = "Invalid cloud provisioning settings."; return;
    }
    while (url.endsWith("/")) url.remove(url.length() - 1);
    closeCloudTransport(); immediateObservationSupport = 0; observationRetryMs = 0;
    projectUrl = url; publicKey = key; deviceToken = token;
    cloudStatus = "connecting"; saveCloudAfterVerify = true;
    pendingAck = ""; completedCommand = ""; prefs.remove("ack"); prefs.remove("completed");
  }
  ssid = newSSID; password = newPassword;
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid) { wifiStatus = "connected"; }
  else {
    closeCloudTransport(); WiFi.disconnect(); WiFi.mode(WIFI_STA); WiFi.setSleep(false); WiFi.begin(ssid.c_str(), password.c_str());
    wifiStatus = "connecting"; wifiStarted = millis();
  }
}
void manageWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    if (wifiStatus != "connected") {
      wifiStatus = "connected"; lastError = "";
      configTime(UTC_OFFSET_SECONDS, 0, "pool.ntp.org", "time.google.com");
      Serial.print("ESP32 Wi-Fi IP: "); Serial.println(WiFi.localIP());
    }
    if (prefs.getString("ssid") != ssid) prefs.putString("ssid", ssid);
    if (prefs.getString("pass") != password) prefs.putString("pass", password);
    return;
  }
  if (ssid.isEmpty()) return;
  if (wifiStatus == "connecting" && millis() - wifiStarted >= 30000) { wifiStatus = "error"; lastError = "Wi-Fi connection failed. Check the 2.4 GHz network/password."; }
  if (wifiStatus == "connected") wifiStatus = "connecting";
  if (millis() - lastReconnect >= 30000) {
    lastReconnect = millis(); WiFi.begin(ssid.c_str(), password.c_str()); wifiStarted = millis();
  }
}
uint32_t secondsUntilWake() {
  int wake = clockMinutes(wakeTime), sleep = clockMinutes(sleepTime);
  if (!clockReady() || wake < 0 || sleep < 0 || wake == sleep) return 0;
  time_t now = time(nullptr); tm local; localtime_r(&now, &local);
  int seconds = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
  bool awake = wake < sleep ? seconds >= wake * 60 && seconds < sleep * 60 : seconds >= wake * 60 || seconds < sleep * 60;
  if (awake) return 0;
  return (wake * 60 - seconds + 86400) % 86400;
}
void scheduledSleep() {
  if (millis() < 15000 || bluetoothConnected || learningId.length() || pendingAck.length() || saveCloudAfterVerify) return;
  uint32_t until = secondsUntilWake(); if (!until || millis() - lastSleepCheckMs < CLOUD_POLL_MS) return;
  lastSleepCheckMs = millis();
  uint32_t duration = min(until, RECHECK_SLEEP_SECONDS);
  collectIR(); uploadRemoteObservation();
  if (WiFi.status() == WL_CONNECTED && !exchange(isoUtc(time(nullptr) + duration))) return;
  collectIR();  // Drain any OFF captured while the sleep announcement waited for HTTPS.
  if (captureDirty && WiFi.status() == WL_CONNECTED) return;
  if (!secondsUntilWake() || bluetoothConnected || pendingAck.length()) return;
  if (xSemaphoreTake(irCaptureMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  if (uxQueueMessagesWaiting(irFullQueue) || uxQueueMessagesWaiting(irLatestQueue)) {
    xSemaphoreGive(irCaptureMutex); return;
  }
  vTaskSuspend(irCaptureTaskHandle); receiver.disableIRIn(); xSemaphoreGive(irCaptureMutex);
  Serial.printf("Sleeping %lu seconds; reconnecting to check the cloud schedule on wake.\n", (unsigned long)duration);
  Serial.flush();
  if (IR_TX_ENABLED) {
    digitalWrite(IR_TX_PIN,IR_TX_INVERTED ? HIGH : LOW);
    gpio_hold_en((gpio_num_t)IR_TX_PIN); gpio_deep_sleep_hold_en();
  }
  holdBatteryLeds();  // Board is still powered during scheduled sleep.
  closeCloudTransport(); BLEDevice::deinit(true); WiFi.disconnect(true);
  esp_sleep_enable_timer_wakeup((uint64_t)duration * 1000000ULL); esp_deep_sleep_start();
}
void setup() {
  beginMeasurementInputs();
  beginBatteryStatus();
  Serial.begin(115200); prefs.begin("ecotrack-cloud", false);
  if (IR_TX_ENABLED) {
    gpio_deep_sleep_hold_dis(); gpio_hold_dis((gpio_num_t)IR_TX_PIN);
    pinMode(IR_TX_PIN,OUTPUT); digitalWrite(IR_TX_PIN,IR_TX_INVERTED ? HIGH : LOW);
  }
  JsonDocument previous; String stateError;
  if (!deserializeJson(previous,prefs.getString("ir-state")) && prepareAcState(previous.as<JsonVariantConst>(),lastAcState,stateError)) haveLastAcState = true;
  bootCount = prefs.getUInt("boot", 0) + 1; prefs.putUInt("boot", bootCount);
  telemetryOutbox.begin();
  uint64_t mac = ESP.getEfuseMac(); char hardware[32];
  snprintf(hardware, sizeof(hardware), "esp32s3-%012llx", (unsigned long long)(mac & 0xFFFFFFFFFFFFULL)); deviceId = hardware;
  ssid = prefs.getString("ssid"); password = prefs.getString("pass");
  projectUrl = prefs.getString("url"); publicKey = prefs.getString("public"); deviceToken = prefs.getString("token"); registryId = prefs.getString("node");
  wakeTime = prefs.getString("wake"); sleepTime = prefs.getString("sleep"); intervalMs = prefs.getULong("interval", 5000);
  pendingAck = prefs.getString("ack"); completedCommand = prefs.getString("completed");
  provisionQueue = xQueueCreate(1, sizeof(ProvisionMessage));
  if (!provisionQueue) { Serial.println("Provisioning queue allocation failed."); while (true) delay(1000); }
  Serial.println("EcoTrack cloud IR receiver + transmitter: " + deviceId);
  irCaptureMutex = xSemaphoreCreateMutex();
  irFullQueue = xQueueCreate(1, sizeof(IrCapturedFrame));
  irLatestQueue = xQueueCreate(1, sizeof(IrCapturedFrame));
  if (!irCaptureMutex || !irFullQueue || !irLatestQueue) {
    Serial.println("IR capture allocation failed."); while (true) delay(1000);
  }
  receiver.enableIRIn();
  if (xTaskCreatePinnedToCore(irCaptureTask, "ecotrack-ir", 8192, nullptr, 2, &irCaptureTaskHandle, 1) != pdPASS) {
    Serial.println("IR capture task could not start."); while (true) delay(1000);
  }
  beginBluetooth();
  WiFi.mode(WIFI_STA); WiFi.setSleep(false); configTime(UTC_OFFSET_SECONDS, 0, "pool.ntp.org", "time.google.com");
  if (ssid.length()) { WiFi.begin(ssid.c_str(), password.c_str()); wifiStatus = "connecting"; wifiStarted = millis(); }
  if (projectUrl.length()) cloudStatus = "connecting";
  updateBleInfo();
}
void loop() {
  updateRotationMeasurement();
  updateBatteryStatus();
  processProvisioning(); manageWifi(); pollWifiScan(); collectIR();
  captureTelemetryReading();
  if (advertiseAgain) { advertiseAgain = false; BLEDevice::startAdvertising(); }
  if (learningId.length() && (int32_t)(millis() - learningDeadline) >= 0) { setAck(learningId, false, JsonVariantConst(), "No new IR signal received within six seconds."); learningId = ""; }
  if (immediateObservationSupport < 0 && millis() - observationProbeMs >= 60000) immediateObservationSupport = 0;
  uploadRemoteObservation();
  const bool legacyIrUpload = captureDirty && immediateObservationSupport < 0 &&
    millis() - observationAttemptMs >= observationRetryMs;
  if (legacyIrUpload || millis() - lastCloudPoll >= min(CLOUD_POLL_MS, intervalMs)) {
    lastCloudPoll = millis();
    bool sent = exchange();
    if (sent && learningId.isEmpty()) deliverTelemetryReadings();
    if (legacyIrUpload) {
      observationAttemptMs = millis();
      observationRetryMs = sent ? 0 : min(max(observationRetryMs * 2, 500UL), 30000UL);
    }
  }
  if (millis() - lastStatusPrint >= intervalMs) {
    lastStatusPrint = millis();
    Serial.printf("Wi-Fi: %s | Supabase: %s | IR RX GPIO: %u | IR TX GPIO: %u (%s)\n", wifiStatus.c_str(), cloudStatus.c_str(), IR_RX_PIN, IR_TX_PIN, IR_TX_ENABLED ? "enabled" : "disabled");
  }
  updateBleInfo(); scheduledSleep(); delay(5);
}
