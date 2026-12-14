// ========================================
// Board: ESP32 S2 Mini
// ========================================

#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <time.h>
#include <string.h>

void handleMqttMessage(char* topic, byte* payload, unsigned int length);

// Konfigurasi jaringan dan identitas mesin
const char* WIFI_SSID = "";
const char* WIFI_PASSWORD = "";
char deviceId[33] = "MESIN-01";
char deviceName[51] = "Mesin";

// Konfigurasi MQTT mengikuti mesin_4.2.0.ino
const char* MQTT_HOST = "192.168.3.6";
const uint16_t MQTT_PORT = 1883;
const char* MQTT_USER = "esp8266";
const char* MQTT_PASSWORD = "esp8266-mqtt";
char mqttPublishTopic[64];
char mqttResponseTopic[64];
const char* MQTT_BROADCAST_TOPIC = "sensor/broadcast";
unsigned long mqttReconnectAt = 0;
unsigned long lastPublishedCycle = 0;
Preferences wifiPreferences;
String configuredSsid;
String configuredWifiPassword;
WebServer configServer(80);
DNSServer configDns;
bool configPortalActive = false;
String configPortalSsid;
bool hasSavedWifiCredentials = false;
bool wifiRetryAfterPortal = false;
unsigned long configPortalStartedAt = 0;
unsigned long wifiRetryStartedAt = 0;
const unsigned long CONFIG_PORTAL_TIMEOUT_MS = 120000;
const unsigned long WIFI_RETRY_TIMEOUT_MS = 15000;
const char* CYCLE_QUEUE_PATH = "/cycles.csv";
const uint8_t CYCLE_BATCH_SIZE = 5;
const unsigned long CYCLE_RETRY_INTERVAL_MS = 30000;
const unsigned long HEARTBEAT_INTERVAL_MS = 30000;
bool cycleStorageReady = false;
bool cycleBatchAwaitingAck = false;
bool timeSyncStarted = false;
bool ntpSynchronized = false;
unsigned long lastTimeSyncAttempt = 0;
const unsigned long NTP_RETRY_INTERVAL_MS = 15000;
unsigned long lastHeartbeatAt = 0;
const unsigned long ANDON_RETRY_INTERVAL_MS = 30000;
unsigned long lastHandledCycle = 0;
unsigned long cycleBatchId = 0;
unsigned long nextCyclePublishAt = 0;
uint64_t cycleAckOffset = 0;
uint64_t cycleBatchEndOffset = 0;
int8_t andonInFlightIndex = -1;

void startConfigPortal();
void handleConfigPage();
void handleConfigSave();
void maintainTimeSync();
void loadPendingAndonEvents();
void flushPendingAndonEvents();

WiFiClient mqttNetworkClient;
PubSubClient mqttClient(mqttNetworkClient);

#define PIN_CLAMP  1
#define PIN_INJECT 2
#define PIN_ANDON_LEADER 37
#define PIN_ANDON_QC 38
#define PIN_ANDON_MAINTENANCE 39
#define PIN_ANDON_TOOL 40
#define ANDON_DEBOUNCE_MS 3000

#define SENSOR_ACTIVE LOW

// Variabel pembacaan sensor
bool previousInjectState = HIGH;
bool hasPreviousInject = false;

// Variabel perhitungan waktu
unsigned long previousInjectTime = 0;
int cycleTime = 0;

struct AndonInput {
  uint8_t pin;
  const char* action;
  bool stableState;
  bool lastRawState;
  unsigned long rawChangedAt;
  bool pending;
  bool pendingButton;
  uint32_t pendingTime;
  unsigned long lastPublishAttempt;
};

AndonInput andonInputs[] = {
  {PIN_ANDON_LEADER, "AL", LOW, LOW, 0, false, false, 0, 0},
  {PIN_ANDON_QC, "AQ", LOW, LOW, 0, false, false, 0, 0},
  {PIN_ANDON_MAINTENANCE, "AM", LOW, LOW, 0, false, false, 0, 0},
  {PIN_ANDON_TOOL, "AT", LOW, LOW, 0, false, false, 0, 0}
};

// ========================================
// SETUP
// ========================================
void setup() {
  Serial.begin(115200);
  delay(1000);
  pinMode(PIN_CLAMP, INPUT_PULLUP);
  pinMode(PIN_INJECT, INPUT_PULLUP);
  for (AndonInput& input : andonInputs) {
    pinMode(input.pin, INPUT);
    input.stableState = digitalRead(input.pin);
    input.lastRawState = input.stableState;
  }
  pinMode(15, OUTPUT);

  Serial.println();
  digitalWrite(15, LOW);

  wifiPreferences.begin("wifi-config", false);

  bool filesystemWasInitialized = wifiPreferences.getBool("fsReady", false);
  cycleStorageReady = LittleFS.begin(false);
  if (!cycleStorageReady && !filesystemWasInitialized) {
    Serial.println("[FS] Format LittleFS pertama kali...");
    cycleStorageReady = LittleFS.format() && LittleFS.begin(false);
  }
  if (cycleStorageReady) {
    wifiPreferences.putBool("fsReady", true);
    Serial.println("[FS] LittleFS siap");
  } else {
    Serial.println("[FS] Gagal membuka LittleFS; data siklus tidak dapat disimpan");
  }

  configuredSsid = wifiPreferences.getString("ssid", WIFI_SSID);
  configuredWifiPassword = wifiPreferences.getString("password", WIFI_PASSWORD);
  hasSavedWifiCredentials = configuredSsid.length() > 0;
  String storedDeviceId = wifiPreferences.getString("deviceId", deviceId);
  storedDeviceId.trim();
  if (storedDeviceId.length() > 0 && storedDeviceId.length() < sizeof(deviceId)) {
    storedDeviceId.toCharArray(deviceId, sizeof(deviceId));
  }
  String storedDeviceName = wifiPreferences.getString("deviceName", deviceName);
  storedDeviceName.trim();
  if (storedDeviceName.length() > 0 && storedDeviceName.length() < sizeof(deviceName)) {
    storedDeviceName.toCharArray(deviceName, sizeof(deviceName));
  }
  cycleAckOffset = wifiPreferences.getULong64("cycleAck", 0);
  if (!LittleFS.exists(CYCLE_QUEUE_PATH) && cycleAckOffset > 0) {
    cycleAckOffset = 0;
    wifiPreferences.putULong64("cycleAck", 0);
  }
  loadPendingAndonEvents();

  snprintf(mqttPublishTopic, sizeof(mqttPublishTopic), "sensor/injection/%s/request", deviceId);
  snprintf(mqttResponseTopic, sizeof(mqttResponseTopic), "sensor/injection/%s/response", deviceId);
  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setBufferSize(1536);
  mqttClient.setCallback(handleMqttMessage);

  if (configuredSsid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(configuredSsid.c_str(), configuredWifiPassword.c_str());
    Serial.print("[WiFi] Menghubungkan ke ");
    Serial.println(configuredSsid);

    unsigned long connectStartedAt = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - connectStartedAt < 15000) {
      delay(250);
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WiFi] Terhubung, IP: ");
    Serial.println(WiFi.localIP());
    maintainTimeSync();
  } else {
    startConfigPortal();
  }
}

// ========================================
// WIFI CONFIG PORTAL
// ========================================
void startConfigPortal() {
  configPortalActive = true;
  configPortalStartedAt = millis();
  WiFi.mode(WIFI_AP_STA);
  char macSuffix[7];
  snprintf(macSuffix, sizeof(macSuffix), "%06X", static_cast<uint32_t>(ESP.getEfuseMac()) & 0xFFFFFF);
  configPortalSsid = "ESP-";
  configPortalSsid += macSuffix;
  WiFi.softAP(configPortalSsid.c_str());
  configDns.start(53, "*", WiFi.softAPIP());

  configServer.on("/", HTTP_GET, handleConfigPage);
  configServer.on("/save", HTTP_POST, handleConfigSave);
  configServer.onNotFound(handleConfigPage);
  configServer.begin();

  Serial.println("[WiFi] Portal konfigurasi aktif");
  Serial.print("[WiFi] Sambungkan ke access point terbuka: ");
  Serial.println(configPortalSsid);
  Serial.print("[WiFi] Buka http://");
  Serial.println(WiFi.softAPIP());
}

void processWifiPortalTimeout() {
  if (configPortalActive && hasSavedWifiCredentials &&
      millis() - configPortalStartedAt >= CONFIG_PORTAL_TIMEOUT_MS) {
    Serial.println("[WiFi] Portal timeout, mencoba ulang WiFi tersimpan...");
    configDns.stop();
    configServer.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.begin(configuredSsid.c_str(), configuredWifiPassword.c_str());
    configPortalActive = false;
    wifiRetryAfterPortal = true;
    wifiRetryStartedAt = millis();
  }

  if (wifiRetryAfterPortal) {
    if (WiFi.status() == WL_CONNECTED) {
      Serial.print("[WiFi] Berhasil tersambung kembali, IP: ");
      Serial.println(WiFi.localIP());
      wifiRetryAfterPortal = false;
      maintainTimeSync();
    } else if (millis() - wifiRetryStartedAt >= WIFI_RETRY_TIMEOUT_MS) {
      Serial.println("[WiFi] WiFi masih gagal, membuka portal konfigurasi kembali...");
      wifiRetryAfterPortal = false;
      startConfigPortal();
    }
  }
}

void handleConfigPage() {
  static const char page[] = R"HTML(
<!doctype html><html lang="id"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Konfigurasi WiFi Mesin</title>
<style>body{font:16px Arial,sans-serif;max-width:420px;margin:40px auto;padding:0 18px;color:#222}input,button{box-sizing:border-box;width:100%;padding:12px;margin:8px 0}button{background:#1769aa;color:white;border:0;border-radius:4px}</style>
<h2>Konfigurasi WiFi Mesin</h2><form method="post" action="/save">
<label>Nama WiFi (SSID)<input name="ssid" maxlength="32" required></label>
<label>Password WiFi<input name="password" type="password" maxlength="63"></label>
<br><hr><br>
<label>ID Mesin<input name="deviceId" maxlength="32" required></label>
<label>Device Name<input name="deviceName" maxlength="50" required></label>
<button type="submit">Simpan dan sambungkan</button></form></html>
)HTML";
  configServer.send(200, "text/html; charset=utf-8", page);
}

void handleConfigSave() {
  String ssid = configServer.arg("ssid");
  String password = configServer.arg("password");
  String newDeviceId = configServer.arg("deviceId");
  String newDeviceName = configServer.arg("deviceName");
  ssid.trim();
  newDeviceId.trim();
  newDeviceName.trim();
  if (ssid.length() == 0 || ssid.length() > 32 || password.length() > 63 ||
      newDeviceId.length() == 0 || newDeviceId.length() >= sizeof(deviceId) ||
      newDeviceName.length() == 0 || newDeviceName.length() >= sizeof(deviceName)) {
    configServer.send(400, "text/plain; charset=utf-8", "Nama, ID mesin, SSID, atau password tidak valid.");
    return;
  }

  wifiPreferences.putString("ssid", ssid);
  wifiPreferences.putString("password", password);
  wifiPreferences.putString("deviceId", newDeviceId);
  wifiPreferences.putString("deviceName", newDeviceName);
  configServer.send(200, "text/html; charset=utf-8",
                    "<html><body><h2>Konfigurasi tersimpan</h2><p>Board akan restart dan menyambung ke WiFi.</p></body></html>");
  Serial.println("[WiFi] Konfigurasi tersimpan, restart...");
  delay(800);
  ESP.restart();
}

// ========================================
// MQTT
// ========================================
bool publishStatus(const char* value) {
  if (!mqttClient.connected()) return false;

  StaticJsonDocument<192> doc;
  doc["action"] = "status";
  doc["id"] = deviceId;
  doc["name"] = deviceName;
  doc["value"] = value;
  doc["time"] = static_cast<uint32_t>(time(nullptr));
  doc["version"] = "1.0.0";
  doc["ssid"] = WiFi.SSID();

  char payload[192];
  serializeJson(doc, payload, sizeof(payload));
  bool published = mqttClient.publish(mqttPublishTopic, payload, true);
  if (published) {
    Serial.print("[MQTT] Status: ");
    Serial.println(payload);
  }
  return published;
}

void publishHeartbeat() {
  if (!mqttClient.connected() || !ntpSynchronized ||
      millis() - lastHeartbeatAt < HEARTBEAT_INTERVAL_MS) return;

  lastHeartbeatAt = millis();
  publishStatus("idle");
}

void loadPendingAndonEvents() {
  for (AndonInput& input : andonInputs) {
    char key[16];
    snprintf(key, sizeof(key), "%s_pending", input.action);
    input.pending = wifiPreferences.getBool(key, false);
    snprintf(key, sizeof(key), "%s_button", input.action);
    input.pendingButton = wifiPreferences.getBool(key, false);
    snprintf(key, sizeof(key), "%s_time", input.action);
    input.pendingTime = wifiPreferences.getUInt(key, 0);
  }
}

void savePendingAndonEvent(AndonInput& input, bool buttonValue) {
  time_t now = time(nullptr);
  if (now < 1700000000) return;

  input.pending = true;
  input.pendingButton = buttonValue;
  input.pendingTime = static_cast<uint32_t>(now);
  input.lastPublishAttempt = 0;

  char key[16];
  snprintf(key, sizeof(key), "%s_button", input.action);
  wifiPreferences.putBool(key, input.pendingButton);
  snprintf(key, sizeof(key), "%s_time", input.action);
  wifiPreferences.putUInt(key, input.pendingTime);
  snprintf(key, sizeof(key), "%s_pending", input.action);
  wifiPreferences.putBool(key, true);

  Serial.print("[ANDON] Status terakhir disimpan: ");
  Serial.println(input.action);
}

void clearPendingAndonEvent(AndonInput& input) {
  input.pending = false;
  char key[16];
  snprintf(key, sizeof(key), "%s_pending", input.action);
  wifiPreferences.putBool(key, false);
}

void flushPendingAndonEvents() {
  if (!ntpSynchronized || !mqttClient.connected() || cycleBatchAwaitingAck) return;

  if (andonInFlightIndex >= 0) {
    AndonInput& inFlight = andonInputs[andonInFlightIndex];
    if (inFlight.pending && millis() - inFlight.lastPublishAttempt < ANDON_RETRY_INTERVAL_MS) return;
    andonInFlightIndex = -1;
  }

  for (size_t i = 0; i < sizeof(andonInputs) / sizeof(andonInputs[0]); i++) {
    AndonInput& input = andonInputs[i];
    if (!input.pending) continue;
    if (input.lastPublishAttempt != 0 &&
        millis() - input.lastPublishAttempt < ANDON_RETRY_INTERVAL_MS) return;
    input.lastPublishAttempt = millis();

    StaticJsonDocument<256> doc;
    doc["action"] = input.action;
    doc["id"] = deviceId;
    doc["button"] = input.pendingButton ? 1 : 0;
    doc["ip"] = WiFi.localIP().toString();
    doc["time"] = input.pendingTime;

    char payload[256];
    size_t payloadLength = serializeJson(doc, payload, sizeof(payload));
    if (payloadLength > 0 && mqttClient.publish(mqttPublishTopic, payload)) {
      andonInFlightIndex = static_cast<int8_t>(i);
      Serial.print("[ANDON] Terkirim, menunggu konfirmasi: ");
      Serial.println(payload);
    } else {
      Serial.print("[ANDON] Gagal publish, tetap di antrean: ");
      Serial.println(input.action);
    }
    return;
  }
}

void handleMqttMessage(char* topic, byte* payload, unsigned int length) {
  StaticJsonDocument<256> doc;
  DeserializationError error = deserializeJson(doc, payload, length);
  if (error) {
    Serial.print("[MQTT] JSON tidak valid: ");
    Serial.println(error.c_str());
    return;
  }

  const char* action = doc["action"] | "";
  if (strcmp(action, "status") == 0) {
    uint32_t responseId = doc["id"] | 0;
    const char* value = doc["value"] | "";
    bool success = strcmp(value, "success") == 0;

    if (cycleBatchAwaitingAck && responseId == cycleBatchId) {
      if (success) {
        cycleAckOffset = cycleBatchEndOffset;
        wifiPreferences.putULong64("cycleAck", cycleAckOffset);
        cycleBatchAwaitingAck = false;
        Serial.println("[MQTT] Batch siklus dikonfirmasi");
        File queueFile = LittleFS.open(CYCLE_QUEUE_PATH, "r");
        if (queueFile && cycleAckOffset >= queueFile.size()) {
          queueFile.close();
          LittleFS.remove(CYCLE_QUEUE_PATH);
          cycleAckOffset = 0;
          wifiPreferences.putULong64("cycleAck", 0);
        } else if (queueFile) {
          queueFile.close();
        }
      } else {
        cycleBatchAwaitingAck = false;
        nextCyclePublishAt = millis() + 5000;
        Serial.println("[MQTT] Batch siklus ditolak; akan dicoba ulang");
      }
    }

    if (andonInFlightIndex >= 0) {
      AndonInput& input = andonInputs[andonInFlightIndex];
      if (input.pending && input.pendingTime == responseId) {
        if (success) {
          clearPendingAndonEvent(input);
          Serial.print("[MQTT] Andon dikonfirmasi: ");
          Serial.println(input.action);
          andonInFlightIndex = -1;
        } else {
          input.lastPublishAttempt = millis() - ANDON_RETRY_INTERVAL_MS;
          andonInFlightIndex = -1;
        }
      }
    }
    return;
  }

  if (strcmp(action, "power") == 0) {
    const char* value = doc["value"] | "";
    if (strcmp(value, "restart") == 0) {
      publishStatus("restarting");
      delay(300);
      ESP.restart();
    } else if (strcmp(value, "reset") == 0) {
      publishStatus("resetting");
      wifiPreferences.remove("ssid");
      wifiPreferences.remove("password");
      delay(300);
      ESP.restart();
    }
    return;
  }

  if (strcmp(action, "wifi") == 0) {
    JsonObjectConst wifi = doc["value"].as<JsonObjectConst>();
    const char* ssid = wifi["ssid"] | "";
    const char* password = wifi["password"] | "";
    if (ssid[0] == '\0') {
      Serial.println("[MQTT] Konfigurasi WiFi tidak valid");
      return;
    }

    wifiPreferences.putString("ssid", ssid);
    wifiPreferences.putString("password", password);
    Serial.println("[MQTT] Konfigurasi WiFi disimpan, restart...");
    delay(300);
    ESP.restart();
  }
}

void maintainMqttConnection() {
  if (WiFi.status() != WL_CONNECTED || mqttClient.connected()) return;
  if (millis() - mqttReconnectAt < 5000) return;
  mqttReconnectAt = millis();

  Serial.println("[MQTT] Reconnecting...");
  if (mqttClient.connect(deviceId, MQTT_USER, MQTT_PASSWORD,
                         mqttPublishTopic, 1, true, "{\"action\":\"status\",\"value\":\"offline\"}")) {
    Serial.println("[MQTT] Connected");
    mqttClient.subscribe(mqttResponseTopic);
    mqttClient.subscribe(MQTT_BROADCAST_TOPIC);
    if (ntpSynchronized) {
      lastHeartbeatAt = millis();
      publishStatus("idle");
    }
  } else {
    Serial.print("[MQTT] Failed, rc=");
    Serial.println(mqttClient.state());
  }
}

void maintainTimeSync() {
  if (WiFi.status() != WL_CONNECTED) return;

  time_t now = time(nullptr);
  if (now >= 1700000000) {
    if (!ntpSynchronized) Serial.println("[NTP] Waktu berhasil tersinkron");
    ntpSynchronized = true;
    return;
  }

  ntpSynchronized = false;
  if (!timeSyncStarted || millis() - lastTimeSyncAttempt >= NTP_RETRY_INTERVAL_MS) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    timeSyncStarted = true;
    lastTimeSyncAttempt = millis();
    Serial.println("[NTP] Belum sinkron, mencoba lagi...");
  }
}

bool saveCycleRecord(int cycletime, uint32_t recordTime) {
  if (!cycleStorageReady) return false;
  File queueFile = LittleFS.open(CYCLE_QUEUE_PATH, "a");
  if (!queueFile) {
    Serial.println("[FS] Gagal membuka antrean siklus");
    return false;
  }

  size_t written = queueFile.printf("%d,%lu\n", cycletime, static_cast<unsigned long>(recordTime));
  queueFile.flush();
  queueFile.close();
  if (written > 0) {
    Serial.println("[FS] Siklus disimpan ke antrean");
    return true;
  } else {
    Serial.println("[FS] Gagal menyimpan siklus");
    return false;
  }
}

void queueCurrentCycle() {
  if (cycleTime <= 0 || previousInjectTime == 0 || lastHandledCycle == previousInjectTime) return;
  time_t now = time(nullptr);
  if (now < 1700000000) return;
  if (saveCycleRecord(cycleTime, static_cast<uint32_t>(now))) {
    lastHandledCycle = previousInjectTime;
  }
}

void publishCycleQueue() {
  if (!ntpSynchronized || !cycleStorageReady || !mqttClient.connected() ||
      cycleBatchAwaitingAck || andonInFlightIndex >= 0 ||
      static_cast<int32_t>(millis() - nextCyclePublishAt) < 0) return;

  File queueFile = LittleFS.open(CYCLE_QUEUE_PATH, "r");
  if (!queueFile) return;

  uint64_t fileSize = queueFile.size();
  if (cycleAckOffset >= fileSize) {
    queueFile.close();
    if (fileSize > 0 || cycleAckOffset > 0) {
      LittleFS.remove(CYCLE_QUEUE_PATH);
      cycleAckOffset = 0;
      wifiPreferences.putULong64("cycleAck", 0);
    }
    return;
  }
  if (!queueFile.seek(cycleAckOffset)) {
    queueFile.close();
    Serial.println("[FS] Gagal membaca offset antrean siklus");
    return;
  }

  StaticJsonDocument<1536> doc;
  doc["action"] = "shoot-file";
  doc["id"] = deviceId;
  time_t now = time(nullptr);
  doc["time"] = now >= 1700000000 ? static_cast<uint32_t>(now) : 0;
  JsonArray data = doc.createNestedArray("data");
  uint64_t batchEndOffset = cycleAckOffset;
  char line[48];
  uint8_t recordsAdded = 0;

  while (queueFile.available() && recordsAdded < CYCLE_BATCH_SIZE) {
    size_t length = queueFile.readBytesUntil('\n', line, sizeof(line) - 1);
    line[length] = '\0';
    batchEndOffset = queueFile.position();
    if (length == 0) continue;

    char* comma = strchr(line, ',');
    if (!comma) continue;
    *comma = '\0';
    int cycletime = atoi(line);
    uint32_t recordTime = strtoul(comma + 1, nullptr, 10);
    if (cycletime <= 0) continue;

    JsonObject record = data.createNestedObject();
    record["id"] = deviceId;
    record["cycletime"] = cycletime;
    record["ip"] = WiFi.localIP().toString();
    record["time"] = recordTime;
    recordsAdded++;
  }
  queueFile.close();

  if (recordsAdded == 0) return;
  cycleBatchId = doc["time"].as<uint32_t>();
  cycleBatchEndOffset = batchEndOffset;
  char payload[1536];
  size_t payloadLength = serializeJson(doc, payload, sizeof(payload));
  if (payloadLength == 0 || doc.overflowed()) {
    Serial.println("[MQTT] Batch siklus terlalu besar untuk dikirim");
    nextCyclePublishAt = millis() + CYCLE_RETRY_INTERVAL_MS;
    return;
  }

  if (mqttClient.publish(mqttPublishTopic, payload)) {
    cycleBatchAwaitingAck = true;
    nextCyclePublishAt = millis() + CYCLE_RETRY_INTERVAL_MS;
    Serial.print("[MQTT] Batch siklus dikirim, menunggu konfirmasi: ");
    Serial.println(cycleBatchId);
  } else {
    nextCyclePublishAt = millis() + CYCLE_RETRY_INTERVAL_MS;
    Serial.println("[MQTT] Gagal mengirim batch siklus; data tetap di antrean");
  }
}

void publishAndonEvent(AndonInput& input, bool active) {
  savePendingAndonEvent(input, active);
}

void readAndonInputs() {
  for (AndonInput& input : andonInputs) {
    bool rawState = digitalRead(input.pin);
    if (rawState != input.lastRawState) {
      input.lastRawState = rawState;
      input.rawChangedAt = millis();
    }

    if (rawState != input.stableState &&
        millis() - input.rawChangedAt >= ANDON_DEBOUNCE_MS) {
      input.stableState = rawState;
      publishAndonEvent(input, input.stableState == HIGH);
    }
  }
}

// ========================================
// READ MACHINE SIGNAL
// ========================================
void readMachineSignal() {

  // Baca input sensor
  bool clampState = digitalRead(PIN_CLAMP);
  bool injectState = digitalRead(PIN_INJECT);

  // Deteksi Inject rising/falling transition
  bool injectTriggered =
    (previousInjectState == HIGH &&
     injectState == LOW);

  if (injectTriggered) {

    // Validasi Clamp
    if (clampState == SENSOR_ACTIVE) {

      unsigned long currentTime = millis();

      Serial.println("Inject DETECTED - Clamp ACTIVE");

      if (hasPreviousInject) {

        unsigned long elapsedTime =
          currentTime - previousInjectTime;

        cycleTime = elapsedTime / 1000;

        Serial.print("Cycle Time: ");
        Serial.print(cycleTime);
        Serial.println(" seconds");

      } else {

        Serial.println("First valid Inject - Waiting next cycle");

        hasPreviousInject = true;
      }

      // Simpan waktu Inject valid
      previousInjectTime = currentTime;

    } else {

      Serial.println("Inject IGNORED - Clamp NOT ACTIVE");
    }
  }

  // Simpan status Inject sebelumnya
  previousInjectState = injectState;
}

// ========================================
// MAIN LOOP
// ========================================
void loop() {

  processWifiPortalTimeout();

  maintainTimeSync();

  if (configPortalActive) {
    configDns.processNextRequest();
    configServer.handleClient();
  }

  maintainMqttConnection();
  mqttClient.loop();
  publishHeartbeat();
  digitalWrite(15, (WiFi.status() == WL_CONNECTED && mqttClient.connected()) ? HIGH : LOW);

  if (ntpSynchronized) {
    readMachineSignal();
    readAndonInputs();
    queueCurrentCycle();
    flushPendingAndonEvents();
  }
  if (cycleBatchAwaitingAck && static_cast<int32_t>(millis() - nextCyclePublishAt) >= 0) {
    cycleBatchAwaitingAck = false;
    Serial.println("[MQTT] Konfirmasi timeout; kirim ulang batch siklus");
  }
  if (mqttClient.connected() && !cycleBatchAwaitingAck &&
      static_cast<int32_t>(millis() - nextCyclePublishAt) >= 0) {
    publishCycleQueue();
  }

}
