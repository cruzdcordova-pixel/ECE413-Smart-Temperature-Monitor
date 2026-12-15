#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <math.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "AWSSecrets.h"  // Copy your LOCAL populated file. Never submit it.

// ECE 413 dual-node remote-control gateway.
// Based on the dual-node firmware that successfully published both nodes to AWS.
// Uses ONE proven BLE client and alternates between nodes; queued commands are
// delivered to the intended node when its BLE connection becomes available.
const BLEUUID SERVICE_UUID("6E400001-B5A3-F393-E0A9-E50E24DCCA9E");
const BLEUUID TX_UUID("6E400003-B5A3-F393-E0A9-E50E24DCCA9E"); // nRF -> ESP32 notifications
const BLEUUID RX_UUID("6E400002-B5A3-F393-E0A9-E50E24DCCA9E"); // ESP32 -> nRF writes
const uint8_t NODE_COUNT = 2;
const char *NODE_BLE_NAMES[NODE_COUNT] = {"ECE413-NODE01", "ECE413-NODE02"};
const char *NODE_DEVICE_IDS[NODE_COUNT] = {"NODE-001", "NODE-002"};

// Preserve the verified AWS connection, client ID and telemetry topic.
const char *MQTT_CLIENT_ID = "ECE413-ESP32-Gateway";
const char *MQTT_TELEMETRY_TOPIC = "ece413/telemetry";
const char *MQTT_COMMAND_TOPICS[NODE_COUNT] = {
  "ece413/commands/NODE-001", "ece413/commands/NODE-002"
};

const unsigned long BLE_DWELL_MS = 7000;  // Slightly longer dwell: fewer BLE reconnects.
const unsigned long BLE_SCAN_RETRY_MS = 2000;
const unsigned long COMMAND_RETRY_MS = 2500;
const unsigned long COMMAND_EXPIRY_MS = 35000;
const uint8_t MAX_COMMAND_ATTEMPTS = 3;
const uint8_t MAX_QUEUED_PER_NODE = 4;
const unsigned long WIFI_RETRY_MS = 10000;
const unsigned long MQTT_RETRY_MS = 5000;

BLEClient *bleClient = nullptr;
BLERemoteCharacteristic *bleRx = nullptr;
WiFiClientSecure tlsClient;
PubSubClient mqttClient(tlsClient);

enum FrameType : uint8_t { DATA_FRAME, STATE_FRAME, ACK_FRAME };
struct BLEFrame {
  uint8_t nodeIndex;
  FrameType type;
  float temperatureC;
  float humidityPct;
  float onC;
  float offC;
  bool ledOn;
  bool manual;
  uint8_t sequence;
  bool success;
};
QueueHandle_t readingsQueue = nullptr;

struct NodeState {
  float temperatureC = 0.0f;
  float humidityPct = 0.0f;
  bool hasReading = false;
  bool ledOn = false;
  bool hasLed = false;
  bool manual = false;
  bool hasMode = false;
  float onC = 23.5f;
  float offC = 23.0f;
  char lastCommandId[17] = {};
};
NodeState states[NODE_COUNT];

// Each AWS command has a unique 16-hex-digit ID. Never show confirmation to
// the website until the node acknowledges AND reports its actual state.
struct RemoteCommand {
  char id[17] = {};
  char bleBody[24] = {};   // E.g. M,1 or T,25.0,24.5
  uint8_t sequence = 0;
  uint8_t attempts = 0;
  unsigned long queuedAt = 0;
  unsigned long lastAttemptAt = 0;
  bool active = false;
  bool accepted = false;
};
// IMPORTANT: PubSubClient is not thread-safe. ALL Wi-Fi/MQTT operations run in
// networkTask (core 0). BLE scanning, connection switching, and BLE writes run
// in the Arduino loop (core 1). These fixed-size queues are the ONLY bridge.
struct TelemetryPacket { char json[300]; };
struct IncomingCommand { uint8_t node; RemoteCommand cmd; };
QueueHandle_t telemetryQueue = nullptr;
QueueHandle_t cloudCommandQueue = nullptr;

RemoteCommand pending[NODE_COUNT];
RemoteCommand backlogs[NODE_COUNT][MAX_QUEUED_PER_NODE];
uint8_t backlogCounts[NODE_COUNT] = {};
uint8_t nextSequences[NODE_COUNT] = {1, 1};

volatile int activeNodeIndex = -1;
uint8_t nextNodeIndex = 0;
unsigned long connectedAt = 0;
unsigned long bleRetryAt = 0;

int nodeForId(const String &id) {
  for (int i = 0; i < NODE_COUNT; ++i)
    if (id == NODE_DEVICE_IDS[i]) return i;
  return -1;
}

// The AWS Lambda sends predictable, validated JSON. Parse only the fields our
// protocol needs; this avoids adding a new ArduinoJson dependency.
bool findJsonValue(const String &json, const char *key, int &start) {
  String needle = String('"') + key + '"';
  int p = json.indexOf(needle);
  if (p < 0) return false;
  p = json.indexOf(':', p + needle.length());
  if (p < 0) return false;
  ++p;
  while (p < (int)json.length() && (json[p] == ' ' || json[p] == '\t')) ++p;
  start = p;
  return true;
}
bool jsonString(const String &json, const char *key, String &out) {
  int p;
  if (!findJsonValue(json, key, p) || json[p] != '"') return false;
  int q = json.indexOf('"', p + 1);
  if (q < 0) return false;
  out = json.substring(p + 1, q);
  return true;
}
bool jsonBool(const String &json, const char *key, bool &out) {
  int p;
  if (!findJsonValue(json, key, p)) return false;
  if (json.substring(p, p + 4) == "true") { out = true; return true; }
  if (json.substring(p, p + 5) == "false") { out = false; return true; }
  return false;
}
bool jsonNumber(const String &json, const char *key, float &out) {
  int p;
  if (!findJsonValue(json, key, p)) return false;
  char *end = nullptr;
  out = strtof(json.c_str() + p, &end);
  return end != json.c_str() + p && isfinite(out);
}

bool validId(const String &id) {
  if (id.length() != 16) return false;
  for (unsigned i = 0; i < id.length(); ++i)
    if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
  return true;
}
bool duplicateId(uint8_t node, const String &id) {
  if (id == states[node].lastCommandId) return true;
  if (pending[node].active && id == pending[node].id) return true;
  for (uint8_t i = 0; i < backlogCounts[node]; i++)
    if (id == backlogs[node][i].id) return true;
  return false;
}

void loadNextCommand(uint8_t node) {
  if (pending[node].active || backlogCounts[node] == 0) return;
  pending[node] = backlogs[node][0];
  pending[node].active = true;
  pending[node].sequence = nextSequences[node];
  nextSequences[node] = (nextSequences[node] % 99) + 1;
  for (uint8_t i = 1; i < backlogCounts[node]; ++i)
    backlogs[node][i - 1] = backlogs[node][i];
  --backlogCounts[node];
}

// PubSubClient invokes this from mqttClient.loop(), NOT from a BLE callback.
// Do not perform BLE operations here; enqueue valid cloud commands.
void onMqttMessage(char *topic, uint8_t *payload, unsigned int length) {
  if (length == 0 || length > 350) return;
  String data;
  data.reserve(length + 1);
  for (unsigned int i = 0; i < length; ++i) data += (char)payload[i];
  String deviceId, cmdId, action;
  if (!jsonString(data, "deviceId", deviceId) ||
      !jsonString(data, "commandId", cmdId) ||
      !jsonString(data, "action", action) || !validId(cmdId)) return;
  int node = nodeForId(deviceId);
  if (node < 0 || String(topic) != MQTT_COMMAND_TOPICS[node]) return;
  RemoteCommand cmd = {};
  cmd.queuedAt = millis();
  cmdId.toCharArray(cmd.id, sizeof(cmd.id));
  String body;
  if (action == "mode") {
    String mode;
    if (!jsonString(data, "mode", mode) || (mode != "auto" && mode != "manual")) return;
    body = mode == "manual" ? "M,1" : "M,0";
  } else if (action == "led") {
    bool led;
    if (!jsonBool(data, "ledOn", led)) return;
    body = led ? "L,1" : "L,0";
  } else if (action == "thresholds") {
    float onC, offC;
    if (!jsonNumber(data, "onC", onC) || !jsonNumber(data, "offC", offC) ||
        onC < 10 || onC > 40 || offC < 10 || offC > 40 || onC - offC < 0.1f) return;
    body = String("T,") + String(onC, 1) + "," + String(offC, 1);
  } else return;

  if (body.length() >= sizeof(cmd.bleBody) || !cloudCommandQueue) return;
  body.toCharArray(cmd.bleBody, sizeof(cmd.bleBody));

  // Callback runs on the dedicated network task. Do not touch BLE or its
  // pending command arrays here: put the command into a FreeRTOS queue.
  IncomingCommand incoming = {(uint8_t)node, cmd};
  if (xQueueSend(cloudCommandQueue, &incoming, 0) == pdTRUE) {
    Serial.print("MQTT command received for "); Serial.print(deviceId);
    Serial.print(" id="); Serial.println(cmdId);
  } else {
    Serial.println("ERROR: cloud command queue full; command not accepted.");
  }
}

// Called on BLE library task; collect parsed frames for the main loop.
void onReading(BLERemoteCharacteristic *characteristic,
               uint8_t *data, size_t length, bool isNotify) {
  int source = activeNodeIndex;
  if (source < 0 || source >= NODE_COUNT || length == 0 || length >= 32) return;
  char packet[32];
  memcpy(packet, data, length);
  packet[length] = '\0';
  BLEFrame frame = {};
  frame.nodeIndex = (uint8_t)source;

  if (packet[0] == 'S' && packet[1] == ',') {
    char mode = '?'; int led = -1;
    if (sscanf(packet, "S,%c,%d,%f,%f", &mode, &led, &frame.onC, &frame.offC) != 4 ||
        (mode != 'A' && mode != 'M') || (led != 0 && led != 1)) return;
    frame.type = STATE_FRAME;
    frame.manual = (mode == 'M');
    frame.ledOn = (led == 1);
  } else if (packet[0] == 'K' && packet[1] == ',') {
    unsigned seq = 0; int ok = -1;
    if (sscanf(packet, "K,%u,%d", &seq, &ok) != 2 || seq < 1 || seq > 99 ||
        (ok != 0 && ok != 1)) return;
    frame.type = ACK_FRAME;
    frame.sequence = (uint8_t)seq;
    frame.success = (ok == 1);
  } else {
    int led = -1;
    if (sscanf(packet, "%f,%f,%d", &frame.temperatureC,
               &frame.humidityPct, &led) < 2) return;
    frame.type = DATA_FRAME;
    frame.ledOn = led == 1;
    // LED is always present in our two remote node sketches.
  }
  if (readingsQueue) xQueueSend(readingsQueue, &frame, 0);
}

bool connectToNode(BLEAdvertisedDevice &node, uint8_t index) {
  if (!bleClient) bleClient = BLEDevice::createClient();
  if (!bleClient || !bleClient->connect(&node)) return false;
  BLERemoteService *service = bleClient->getService(SERVICE_UUID);
  if (!service) { bleClient->disconnect(); return false; }
  BLERemoteCharacteristic *tx = service->getCharacteristic(TX_UUID);
  bleRx = service->getCharacteristic(RX_UUID);
  if (!tx || !tx->canNotify() || !bleRx ||
      (!bleRx->canWrite() && !bleRx->canWriteNoResponse())) {
    Serial.println("NUS TX/RX characteristic missing.");
    bleClient->disconnect(); bleRx = nullptr; return false;
  }
  activeNodeIndex = (int)index;
  tx->registerForNotify(onReading);
  connectedAt = millis();
  Serial.print("BLE connected to "); Serial.println(NODE_BLE_NAMES[index]);
  return true;
}

void startWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false); // Reduce Wi-Fi latency while BLE is active.
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi");
  unsigned long started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 15000) {
    delay(500); Serial.print('.');
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nWi-Fi connected: "); Serial.println(WiFi.localIP());
    configTime(0, 0, "pool.ntp.org", "time.google.com");
  } else Serial.println("\nWi-Fi not connected; BLE can still work.");
}

void publishReading(uint8_t node) {
  NodeState &s = states[node];
  if (!s.hasReading || !telemetryQueue) return;
  TelemetryPacket outgoing = {};
  const char *mode = s.manual ? "manual" : "auto";
  const char *led = s.ledOn ? "true" : "false";
  if (s.lastCommandId[0]) {
    snprintf(outgoing.json, sizeof(outgoing.json),
      "{\"deviceId\":\"%s\",\"temperatureC\":%.2f,\"humidityPct\":%.2f,\"ledOn\":%s,\"mode\":\"%s\",\"onC\":%.1f,\"offC\":%.1f,\"lastCommandId\":\"%s\"}",
      NODE_DEVICE_IDS[node], s.temperatureC, s.humidityPct, led, mode,
      s.onC, s.offC, s.lastCommandId);
  } else {
    snprintf(outgoing.json, sizeof(outgoing.json),
      "{\"deviceId\":\"%s\",\"temperatureC\":%.2f,\"humidityPct\":%.2f,\"ledOn\":%s,\"mode\":\"%s\",\"onC\":%.1f,\"offC\":%.1f}",
      NODE_DEVICE_IDS[node], s.temperatureC, s.humidityPct, led, mode,
      s.onC, s.offC);
  }
  if (xQueueSend(telemetryQueue, &outgoing, 0) != pdTRUE) {
    // ECE413 does not require outage buffering: discard the oldest reading
    // to keep the latest live state visible after a network interruption.
    TelemetryPacket discarded;
    xQueueReceive(telemetryQueue, &discarded, 0);
    if (xQueueSend(telemetryQueue, &outgoing, 0) != pdTRUE)
      Serial.println("ERROR: telemetry queue full; newest sample dropped.");
  }
}

void receiveCloudCommands() {
  IncomingCommand incoming;
  while (cloudCommandQueue &&
         xQueueReceive(cloudCommandQueue, &incoming, 0) == pdTRUE) {
    uint8_t node = incoming.node;
    if (node >= NODE_COUNT || duplicateId(node, incoming.cmd.id)) continue;
    if (backlogCounts[node] >= MAX_QUEUED_PER_NODE) {
      Serial.print("ERROR: command queue full for ");
      Serial.println(NODE_DEVICE_IDS[node]);
      continue;
    }
    backlogs[node][backlogCounts[node]++] = incoming.cmd;
    loadNextCommand(node);
    Serial.print("AWS command queued for ");
    Serial.print(NODE_DEVICE_IDS[node]);
    Serial.print(" id="); Serial.println(incoming.cmd.id);
  }
}

void handleFrame(const BLEFrame &frame) {
  uint8_t node = frame.nodeIndex;
  NodeState &s = states[node];
  RemoteCommand &cmd = pending[node];
  if (frame.type == DATA_FRAME) {
    s.temperatureC = frame.temperatureC;
    s.humidityPct = frame.humidityPct;
    s.ledOn = frame.ledOn;
    s.hasReading = s.hasLed = true;
    publishReading(node);
  } else if (frame.type == STATE_FRAME) {
    s.manual = frame.manual;
    s.hasMode = true;
    s.ledOn = frame.ledOn;
    s.hasLed = true;
    s.onC = frame.onC;
    s.offC = frame.offC;
    // The node sends K (ack) followed by S (reported physical state).
    if (cmd.active && cmd.accepted) {
      strncpy(s.lastCommandId, cmd.id, sizeof(s.lastCommandId) - 1);
      s.lastCommandId[sizeof(s.lastCommandId) - 1] = '\0';
      Serial.print("Confirmed by node: "); Serial.println(cmd.id);
      cmd = RemoteCommand{};
      loadNextCommand(node);
    }
    publishReading(node);
  } else if (frame.type == ACK_FRAME && cmd.active &&
             cmd.sequence == frame.sequence) {
    if (frame.success) cmd.accepted = true;
    else {
      Serial.print("NODE rejected command: "); Serial.println(cmd.id);
      cmd = RemoteCommand{};
      loadNextCommand(node);
    }
  }
}

void processCommand(uint8_t node) {
  if (node >= NODE_COUNT || !bleClient || !bleClient->isConnected() || !bleRx) return;
  RemoteCommand &cmd = pending[node];
  if (!cmd.active) return;
  if (millis() - cmd.queuedAt > COMMAND_EXPIRY_MS ||
      (cmd.attempts >= MAX_COMMAND_ATTEMPTS &&
       millis() - cmd.lastAttemptAt >= COMMAND_RETRY_MS)) {
    Serial.print("Command timed out: "); Serial.println(cmd.id);
    cmd = RemoteCommand{};
    loadNextCommand(node);
    return;
  }
  if (cmd.accepted || (cmd.attempts > 0 && millis() - cmd.lastAttemptAt < COMMAND_RETRY_MS) ||
      cmd.attempts >= MAX_COMMAND_ATTEMPTS) return;
  char line[40];
  snprintf(line, sizeof(line), "%s,%u\n", cmd.bleBody, (unsigned)cmd.sequence);
  if (strlen(line) > 20) { Serial.println("BLE command too long."); cmd = RemoteCommand{}; return; }
  // nRF NUS RX supports write without response. Keep each command <= 20 bytes.
  bleRx->writeValue((uint8_t *)line, strlen(line), false);
  cmd.lastAttemptAt = millis();
  ++cmd.attempts;
  Serial.print("BLE command -> "); Serial.print(NODE_DEVICE_IDS[node]);
  Serial.print(" : "); Serial.print(line);
}

void scanAndConnect() {
  Serial.print("Scanning for "); Serial.println(NODE_BLE_NAMES[nextNodeIndex]);
  BLEScan *scan = BLEDevice::getScan();
  BLEScanResults *results = scan->start(4, false);
  if (results) {
    for (int pass = 0; pass < NODE_COUNT; pass++) {
      uint8_t wanted = (nextNodeIndex + pass) % NODE_COUNT;
      for (int i = 0; i < results->getCount(); i++) {
        BLEAdvertisedDevice node = results->getDevice(i);
        if (node.haveServiceUUID() && node.isAdvertisingService(SERVICE_UUID) &&
            node.haveName() && node.getName() == NODE_BLE_NAMES[wanted]) {
          Serial.print("Found "); Serial.println(NODE_BLE_NAMES[wanted]);
          if (connectToNode(node, wanted)) { scan->clearResults(); return; }
        }
      }
    }
  }
  scan->clearResults();
  Serial.println("No BLE node connected; retrying.");
}

// On ESP32-S3, the Arduino loop runs on core 1. Core 0 services MQTT even
// when BLEScan::start() / BLEClient::connect() blocks in loop() on core 1.
// Never call mqttClient methods from loop(), BLE callbacks, or other tasks.
void networkTask(void *arg) {
  startWifi();
  unsigned long wifiRetryAt = 0;
  unsigned long mqttRetryAt = 0;
  bool wifiWasConnected = (WiFi.status() == WL_CONNECTED);

  for (;;) {
    bool wifiUp = (WiFi.status() == WL_CONNECTED);
    if (wifiUp != wifiWasConnected) {
      Serial.print("Wi-Fi state changed: ");
      Serial.println(wifiUp ? "CONNECTED" : "DISCONNECTED");
      if (wifiUp) {
        Serial.print("Wi-Fi IP: "); Serial.println(WiFi.localIP());
        configTime(0, 0, "pool.ntp.org", "time.google.com");
      } else {
        // No stale TLS/MQTT session will be trusted across Wi-Fi failure.
        mqttClient.disconnect();
      }
      wifiWasConnected = wifiUp;
    }

    if (!wifiUp) {
      if (millis() - wifiRetryAt >= WIFI_RETRY_MS) {
        wifiRetryAt = millis();
        Serial.println("Retrying Wi-Fi...");
        WiFi.reconnect();
      }
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    if (!mqttClient.connected() && millis() - mqttRetryAt >= MQTT_RETRY_MS) {
      mqttRetryAt = millis();
      if (time(nullptr) < 1700000000) {
        Serial.println("Waiting for NTP clock before AWS TLS...");
        configTime(0, 0, "pool.ntp.org", "time.google.com");
      } else {
        Serial.print("Connecting AWS MQTT... ");
        if (mqttClient.connect(MQTT_CLIENT_ID)) {
          Serial.println("CONNECTED");
          for (uint8_t i = 0; i < NODE_COUNT; i++) {
            if (mqttClient.subscribe(MQTT_COMMAND_TOPICS[i], 1)) {
              Serial.print("Subscribed: "); Serial.println(MQTT_COMMAND_TOPICS[i]);
            } else {
              Serial.print("ERROR: MQTT subscribe failed: ");
              Serial.println(MQTT_COMMAND_TOPICS[i]);
            }
          }
        } else {
          Serial.print("MQTT connect FAILED (state ");
          Serial.print(mqttClient.state()); Serial.println(")");
        }
      }
    }

    if (mqttClient.connected()) {
      if (!mqttClient.loop()) {
        Serial.print("MQTT session lost (state ");
        Serial.print(mqttClient.state()); Serial.println(")");
      } else {
        // Limit batch size so incoming commands are serviced promptly.
        TelemetryPacket outgoing;
        for (uint8_t i = 0; i < 4 &&
             xQueueReceive(telemetryQueue, &outgoing, 0) == pdTRUE; i++) {
          if (mqttClient.publish(MQTT_TELEMETRY_TOPIC, outgoing.json)) {
            Serial.print("AWS published: "); Serial.println(outgoing.json);
          } else {
            Serial.print("AWS publish FAILED (state ");
            Serial.print(mqttClient.state()); Serial.println(")");
            break;
          }
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void setup() {
  Serial.begin(115200); delay(1000);
  Serial.println("ECE413 DUAL REMOTE: BLE on core 1; MQTT on core 0");
  readingsQueue = xQueueCreate(24, sizeof(BLEFrame));
  telemetryQueue = xQueueCreate(20, sizeof(TelemetryPacket));
  cloudCommandQueue = xQueueCreate(10, sizeof(IncomingCommand));
  if (!readingsQueue || !telemetryQueue || !cloudCommandQueue) {
    Serial.println("FATAL: insufficient RAM for queues. No cloud control.");
    return;
  }
  BLEDevice::init("ESP32-S3-receiver");
  BLEDevice::getScan()->setActiveScan(true); // nRF names appear in scan response.
  tlsClient.setCACert(AWS_ROOT_CA);
  tlsClient.setCertificate(AWS_DEVICE_CERT);
  tlsClient.setPrivateKey(AWS_PRIVATE_KEY);
  mqttClient.setServer(AWS_IOT_ENDPOINT, 8883);
  mqttClient.setCallback(onMqttMessage);
  mqttClient.setBufferSize(768);
  mqttClient.setKeepAlive(45);
  mqttClient.setSocketTimeout(5);
  BaseType_t created = xTaskCreatePinnedToCore(
      networkTask, "AWS-MQTT", 12288, nullptr, 2, nullptr, 0);
  if (created != pdPASS) Serial.println("FATAL: cannot start MQTT network task.");
}

void loop() {
  // MQTT runs independently on core 0. Do not use mqttClient in this loop.
  receiveCloudCommands();

  BLEFrame received;
  if (readingsQueue)
    while (xQueueReceive(readingsQueue, &received, 0) == pdTRUE) handleFrame(received);

  for (uint8_t i = 0; i < NODE_COUNT; i++) {
    loadNextCommand(i);
    RemoteCommand &cmd = pending[i];
    if (cmd.active && millis() - cmd.queuedAt > COMMAND_EXPIRY_MS) {
      Serial.print("Expired offline command: "); Serial.println(cmd.id);
      cmd = RemoteCommand{};
    }
  }

  if (bleClient && bleClient->isConnected()) {
    uint8_t connectedNode = (uint8_t)activeNodeIndex;
    if (connectedNode < NODE_COUNT) {
      processCommand(connectedNode);
      uint8_t otherNode = (connectedNode + 1) % NODE_COUNT;
      bool otherWaiting = pending[otherNode].active;
      bool thisWaiting = pending[connectedNode].active;
      bool normalRotation = millis() - connectedAt >= BLE_DWELL_MS;
      bool priorityRotation = otherWaiting && millis() - connectedAt >= 2500;
      if (!thisWaiting && (normalRotation || priorityRotation)) {
        Serial.print("Switching away from "); Serial.println(NODE_DEVICE_IDS[connectedNode]);
        nextNodeIndex = otherNode;
        activeNodeIndex = -1;
        bleRx = nullptr;
        bleClient->disconnect();
        bleRetryAt = millis();
      }
    }
  } else {
    bleRx = nullptr;
    if (activeNodeIndex >= 0) {
      nextNodeIndex = (activeNodeIndex + 1) % NODE_COUNT;
      activeNodeIndex = -1;
      bleRetryAt = millis();
    }
    // Prioritize a node with a waiting cloud command.
    for (uint8_t i = 0; i < NODE_COUNT; i++)
      if (pending[i].active) { nextNodeIndex = i; break; }
    if (millis() - bleRetryAt >= BLE_SCAN_RETRY_MS) {
      bleRetryAt = millis(); scanAndConnect();
    }
  }
  delay(50);
}