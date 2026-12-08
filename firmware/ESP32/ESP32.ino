// MedMinder - ESP32 main controller (board: "ESP32 Dev Module")
//
// Firebase <-> ESP32 (this sketch) <-- ESP-NOW --> ESP8266 (ESP8266.ino)
// Reads: 4 IR sensors, one per compartment (LOW = object present), DS18B20 (GPIO 4).
//        Compartment 1 Red = GPIO 32, 2 Green = 33, 3 Blue = 25, 4 Yellow = 27.
// Only the sensor of the dose's compartment can mark it taken.
// Libraries (Library Manager): "OneWire" and "DallasTemperature".
//
// Dose logic:  new command -> ALERT (LED + buzzer)
//              IR clear -> present  : INTERACTING (buzzer off, LED stays on)
//              IR present -> clear  : TAKEN (all off)
//              timeout before that  : MISSED (all off)
//
// Networking runs in its own task, so slow HTTPS calls never delay the IR sensor or ESP-NOW.

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include <esp_random.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <time.h>

// ---------- EDIT THESE ----------
const char* WIFI_SSID   = "YOUR_WIFI_NAME";       // 2.4 GHz only
const char* WIFI_PASS   = "YOUR_WIFI_PASSWORD";   // do not share a copy with this filled in
const char* FAMILY_CODE = "your-family-code";    // same as the app
// MAC of the ESP8266 (it prints this on its Serial Monitor at boot - verify it!)
uint8_t receiverMac[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
const unsigned long ALERT_TIMEOUT_MS = 60000;     // demo: 1 min. Real use e.g. 600000
// --------------------------------

const char* DB = "https://YOUR-PROJECT-default-rtdb.firebaseio.com";
const int SLOTS = 4;
const int IR_PINS[SLOTS] = {32, 33, 25, 27};      // compartments 1..4
const int TEMP_PIN = 4, LED_PIN = 2;
const unsigned long POLL_MS = 2000, HEARTBEAT_MS = 30000;
const unsigned long IR_DEBOUNCE_MS = 60;
const unsigned long RETRY_MS = 300;               // resend until the ESP8266 ACKs
const unsigned long SYNC_MS = 3000;               // keep re-sending the current state (survives reboots)

// ---------- Shared ESP-NOW protocol (keep identical in ESP8266.ino) ----------
const uint16_t MED_MAGIC = 0x4D44;
enum MsgType : uint8_t { MSG_IDLE = 0, MSG_ALERT_START, MSG_OBJECT_DETECTED, MSG_MEDICINE_TAKEN, MSG_ALERT_CANCEL, MSG_ACK };
struct __attribute__((packed)) MedMsg {
  uint16_t magic;
  uint8_t  type;          // MsgType
  uint32_t bootId;        // random per ESP32 boot
  uint32_t seq;           // new number for every new state; ACK echoes it
  char     cmdId[40];
  uint8_t  r, g, b;
  uint8_t  irDetected;
  uint8_t  medicineTaken;
  float    temperature;   // NAN if unknown
};

// ---------- Messages between the two tasks ----------
struct Command { char id[40]; char state[12]; char color[10]; int slot; long long sentAt; };
struct Event   { char cmdId[40]; char cmdState[10]; char lastEvent[20]; uint8_t mask; int8_t taken; int8_t wrongSlot; };
enum Phase : uint8_t { IDLE, ALERT, INTERACT };

QueueHandle_t cmdQueue, eventQueue;
volatile float temperatureC = NAN;
volatile uint32_t ackedSeq = 0;

OneWire oneWire(TEMP_PIN);
DallasTemperature tempSensor(&oneWire);

Phase phase = IDLE;
char activeId[40] = "";
char handledId[40] = "";
unsigned long alertStart = 0;
bool irPresent[SLOTS], irRaw[SLOTS];
unsigned long irChangedAt[SLOTS];
volatile uint8_t irMask = 0;   // bit i set = object in compartment i+1
int activeSlot = 0;            // compartment index (0..3) of the current dose
MedMsg outMsg;
uint32_t bootId, seqNo = 0;
unsigned long lastSend = 0;

// ================= ESP-NOW =================
void handleAck(const uint8_t* data, int len) {
  if (len != sizeof(MedMsg)) return;
  MedMsg m; memcpy(&m, data, sizeof(m));
  if (m.magic == MED_MAGIC && m.type == MSG_ACK && m.bootId == bootId) ackedSeq = m.seq;
}
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onReceive(const esp_now_recv_info_t* info, const uint8_t* data, int len) { handleAck(data, len); }
#else
void onReceive(const uint8_t* mac, const uint8_t* data, int len) { handleAck(data, len); }
#endif

void transmit() {
  outMsg.irDetected = irPresent[activeSlot];
  outMsg.temperature = temperatureC;
  esp_now_send(receiverMac, (uint8_t*)&outMsg, sizeof(outMsg));
  lastSend = millis();
}

// A new state for the ESP8266. It is retried until acknowledged.
void setRemoteState(MsgType type, uint8_t r, uint8_t g, uint8_t b) {
  outMsg.magic = MED_MAGIC; outMsg.type = type; outMsg.bootId = bootId; outMsg.seq = ++seqNo;
  strlcpy(outMsg.cmdId, activeId, sizeof(outMsg.cmdId));
  outMsg.r = r; outMsg.g = g; outMsg.b = b;
  outMsg.medicineTaken = (type == MSG_MEDICINE_TAKEN);
  transmit();
}

void serviceEspNow() {
  // The ESP8266 must be on the same channel as the access point.
  static int peerChannel = -1;
  if (WiFi.status() == WL_CONNECTED && WiFi.channel() != peerChannel) {
    peerChannel = WiFi.channel();
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, receiverMac, 6);
    peer.channel = peerChannel; peer.ifidx = WIFI_IF_STA; peer.encrypt = false;
    if (esp_now_is_peer_exist(receiverMac)) esp_now_mod_peer(&peer); else esp_now_add_peer(&peer);
    Serial.printf("ESP-NOW on Wi-Fi channel %d\n", peerChannel);
  }
  unsigned long wait = (ackedSeq == outMsg.seq) ? SYNC_MS : RETRY_MS;
  if (peerChannel > 0 && millis() - lastSend >= wait) transmit();

  static uint32_t reported = 0;
  if (ackedSeq == outMsg.seq && reported != ackedSeq) { reported = ackedSeq; Serial.printf("ESP8266 ACK #%u\n", reported); }
}

// ================= Dose logic (main loop) =================
void colourToRgb(const char* name, int slot, uint8_t& r, uint8_t& g, uint8_t& b) {
  static const char* bySlot[] = {"red", "green", "blue", "yellow"};
  String c = name;
  if (!c.length()) c = bySlot[(slot >= 1 && slot <= SLOTS) ? slot - 1 : 0];   // alarms saved without colour
  r = g = b = 0;
  if      (c == "green")  g = 255;
  else if (c == "blue")   b = 255;
  else if (c == "yellow") { r = 255; g = 150; }
  else if (c == "purple") { r = 160; b = 255; }
  else if (c == "white")  { r = g = b = 255; }
  else r = 255;
}

void postEvent(const char* cmdId, const char* cmdState, const char* lastEvent, int taken, int wrongSlot = 0) {
  Event e = {};
  strlcpy(e.cmdId, cmdId, sizeof(e.cmdId));
  strlcpy(e.cmdState, cmdState, sizeof(e.cmdState));
  strlcpy(e.lastEvent, lastEvent, sizeof(e.lastEvent));
  e.mask = irMask; e.taken = taken; e.wrongSlot = wrongSlot;
  if (xQueueSend(eventQueue, &e, 0) != pdTRUE) Serial.println("Event queue full - update dropped");
}

void finishDose(const char* result, const char* lastEvent, MsgType msg) {
  bool taken = strcmp(result, "taken") == 0;
  postEvent(activeId, result, lastEvent, taken);
  setRemoteState(msg, 0, 0, 0);
  strlcpy(handledId, activeId, sizeof(handledId));
  phase = IDLE;
  digitalWrite(LED_PIN, LOW);
  Serial.printf("Dose %s: %s\n", activeId, result);
}

void handleCommand(const Command& c) {
  bool open = strcmp(c.state, "sent") == 0 || strcmp(c.state, "received") == 0;

  if (phase != IDLE && strcmp(c.id, activeId) == 0) {
    if (!open) {   // closed from elsewhere (e.g. edited in the console)
      setRemoteState(MSG_ALERT_CANCEL, 0, 0, 0);
      strlcpy(handledId, activeId, sizeof(handledId));
      phase = IDLE; digitalWrite(LED_PIN, LOW);
    }
    return;
  }
  if (!open || strcmp(c.id, handledId) == 0) return;

  // Never ring for an old command (e.g. left over from yesterday, or after a reboot).
  long long ageMs = (long long)time(nullptr) * 1000LL - c.sentAt;
  if (ageMs > (long long)ALERT_TIMEOUT_MS + 60000LL) {
    postEvent(c.id, "missed", "missed", 0);
    strlcpy(handledId, c.id, sizeof(handledId));
    return;
  }
  if (phase != IDLE) postEvent(activeId, "missed", "missed", 0);  // replaced by a newer dose

  strlcpy(activeId, c.id, sizeof(activeId));
  phase = ALERT; alertStart = millis();
  activeSlot = (c.slot >= 1 && c.slot <= SLOTS) ? c.slot - 1 : 0;
  digitalWrite(LED_PIN, HIGH);
  uint8_t r, g, b; colourToRgb(c.color, c.slot, r, g, b);
  setRemoteState(MSG_ALERT_START, r, g, b);
  postEvent(activeId, "received", "idle", 0);
  Serial.printf("NEW DOSE %s compartment=%d colour=%s\n", activeId, activeSlot + 1, c.color);
  if (irPresent[activeSlot]) Serial.println("Note: object already in this compartment's range - remove it, then reach in again.");
}

// 0 if no other compartment is occupied, else its number (1..4).
int otherOccupied() {
  for (int i = 0; i < SLOTS; i++) if (i != activeSlot && irPresent[i]) return i + 1;
  return 0;
}

void onIrChange(int i) {
  bool present = irPresent[i];
  Serial.printf("IR %d: %s\n", i + 1, present ? "object detected" : "clear");

  if (i == activeSlot && phase == ALERT && present) {
    phase = INTERACT;
    postEvent(activeId, "", "object_detected", 0);
    setRemoteState(MSG_OBJECT_DETECTED, outMsg.r, outMsg.g, outMsg.b);   // LED stays on
  } else if (i == activeSlot && phase == INTERACT && !present) {
    finishDose("taken", "medicine_taken", MSG_MEDICINE_TAKEN);
  } else if (i != activeSlot && phase == ALERT) {
    // Wrong compartment: keep alerting, tell the app.
    int wrong = otherOccupied();
    if (wrong) Serial.printf("WRONG compartment %d, expected %d\n", wrong, activeSlot + 1);
    postEvent(activeId, "", wrong ? "wrong_compartment" : "idle", 0, wrong);
  }
  // Any other change is sent by the network task from irMask.
}

void readIr() {
  for (int i = 0; i < SLOTS; i++) {
    bool raw = digitalRead(IR_PINS[i]) == LOW;     // LOW = object present
    if (raw != irRaw[i]) { irRaw[i] = raw; irChangedAt[i] = millis(); }
    if (raw == irPresent[i] || millis() - irChangedAt[i] < IR_DEBOUNCE_MS) continue;
    irPresent[i] = raw;
    if (raw) irMask |= (1 << i); else irMask &= ~(1 << i);
    onIrChange(i);
  }
}

void readTemperature() {
  static unsigned long requestedAt = 0;
  static bool waiting = false;
  if (!waiting && (requestedAt == 0 || millis() - requestedAt > 10000)) {
    tempSensor.requestTemperatures(); requestedAt = millis(); waiting = true;
  } else if (waiting && millis() - requestedAt > 800) {
    float t = tempSensor.getTempCByIndex(0);
    temperatureC = (t == DEVICE_DISCONNECTED_C || t == 85.0f || t < -55 || t > 125) ? NAN : t;
    waiting = false;
  }
}

// ================= Network task (Firebase) =================
WiFiClientSecure client;
HTTPClient http;          // reused, so the TLS connection stays open

String url(const String& path) { return String(DB) + "/d/" + FAMILY_CODE + path + ".json"; }

// Value of a flat key, e.g. "state":"sent" -> sent
String pick(const String& json, const String& key) {
  int i = json.indexOf("\"" + key + "\":");
  if (i < 0) return "";
  i += key.length() + 3;
  if (json[i] == '"') { int j = json.indexOf('"', i + 1); return json.substring(i + 1, j); }
  int j = i; while (j < (int)json.length() && json[j] != ',' && json[j] != '}') j++;
  return json.substring(i, j);
}

bool httpRequest(const char* method, const String& u, const String& body, String* response) {
  http.setReuse(true);
  http.setTimeout(5000);
  if (!http.begin(client, u)) return false;
  http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, body);
  if (code == 200 && response) *response = http.getString();
  if (code != 200) Serial.printf("%s failed: %d\n", method, code);
  http.end();
  return code == 200;
}

String slotsJson(uint8_t mask) {
  String s = "{";
  for (int i = 0; i < SLOTS; i++) {
    if (i) s += ",";
    s += "\"s" + String(i + 1) + "\":" + ((mask >> i) & 1 ? "true" : "false");
  }
  return s + "}";
}

String sensorFields(uint8_t mask) {
  return "\"esp/sensor/slots\":" + slotsJson(mask) +
         ",\"esp/sensor/irDetected\":" + (mask ? "true" : "false") +
         ",\"esp/sensor/updatedAt\":" + String((unsigned long)time(nullptr));
}

// One atomic multi-path PATCH: only the listed fields change, nothing else is overwritten.
bool sendEvent(const Event& e) {
  String body = "{" + sensorFields(e.mask);
  auto add = [&](const String& k, const String& v) { body += ",\"" + k + "\":" + v; };
  auto quoted = [](const char* s) { return String("\"") + s + "\""; };

  if (strlen(e.cmdState)) {
    String current;
    if (!httpRequest("GET", url("/command/id"), "", &current)) return false;
    // Do not overwrite a newer command with the result of an older one.
    if (current == quoted(e.cmdId)) add("command/state", quoted(e.cmdState));
    add(String("log/") + e.cmdId + "/state", quoted(e.cmdState));
  }
  add("esp/sensor/commandId", quoted(e.cmdId));
  add("esp/sensor/lastEvent", quoted(e.lastEvent));
  add("esp/sensor/wrongSlot", String(e.wrongSlot));
  if (e.taken >= 0) add("esp/sensor/medicineTaken", e.taken ? "true" : "false");
  body += "}";
  return httpRequest("PATCH", url(""), body, nullptr);
}

bool sendSensors(uint8_t mask) {
  return httpRequest("PATCH", url(""), "{" + sensorFields(mask) + "}", nullptr);
}

bool sendHeartbeat(uint8_t mask) {
  float t = temperatureC;
  String body = "{" + sensorFields(mask) +
                ",\"esp/lastSeen\":" + String((unsigned long)time(nullptr)) +
                ",\"esp/sensor/temperature\":" + (isnan(t) ? String("null") : String(t, 1)) + "}";
  return httpRequest("PATCH", url(""), body, nullptr);
}

void networkTask(void*) {
  client.setInsecure();   // WARNING: no TLS certificate check. Prototype only.
  unsigned long lastPoll = 0, lastBeat = 0, lastReconnect = 0;
  uint8_t sentMask = 0xFF;                         // forces a first upload
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(50));
    if (WiFi.status() != WL_CONNECTED) {
      if (millis() - lastReconnect > 10000) {
        lastReconnect = millis();
        Serial.println("Wi-Fi: reconnecting...");
        WiFi.disconnect(); WiFi.begin(WIFI_SSID, WIFI_PASS);
      }
      continue;
    }
    if (time(nullptr) < 100000) continue;          // wait for internet time

    // Send ONE queued update per pass, in order (kept until it succeeds, max 30 tries),
    // then still do the heartbeat and polling, so a busy sensor cannot block new alarms.
    Event e; static int tries = 0; static unsigned long retryAt = 0;
    if (millis() >= retryAt && xQueuePeek(eventQueue, &e, 0) == pdTRUE) {
      bool sent = sendEvent(e);
      if (sent) sentMask = e.mask;
      if (sent || ++tries >= 30) { xQueueReceive(eventQueue, &e, 0); tries = 0; }
      else retryAt = millis() + 1000;
    }
    // Sensor changes that are not dose events: send the latest picture only.
    uint8_t mask = irMask;
    if (mask != sentMask && uxQueueMessagesWaiting(eventQueue) == 0 && sendSensors(mask)) sentMask = mask;
    if (millis() - lastBeat > HEARTBEAT_MS || lastBeat == 0) { lastBeat = millis(); sendHeartbeat(irMask); }
    if (millis() - lastPoll > POLL_MS) {
      lastPoll = millis();
      String json;
      if (httpRequest("GET", url("/command"), "", &json) && json != "null") {
        Command c = {};
        strlcpy(c.id, pick(json, "id").c_str(), sizeof(c.id));
        strlcpy(c.state, pick(json, "state").c_str(), sizeof(c.state));
        strlcpy(c.color, pick(json, "color").c_str(), sizeof(c.color));
        c.slot = pick(json, "slot").toInt();
        c.sentAt = atoll(pick(json, "sentAt").c_str());
        if (strlen(c.id)) xQueueOverwrite(cmdQueue, &c);
      }
    }
  }
}

// ================= Setup / loop =================
void setup() {
  Serial.begin(115200);
  // Pull-up: an unconnected sensor reads "clear" instead of floating.
  for (int i = 0; i < SLOTS; i++) pinMode(IR_PINS[i], INPUT_PULLUP);
  pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, LOW);
  delay(50);
  for (int i = 0; i < SLOTS; i++) {
    irRaw[i] = irPresent[i] = digitalRead(IR_PINS[i]) == LOW;
    if (irPresent[i]) irMask |= (1 << i);
  }

  tempSensor.begin();
  tempSensor.setWaitForConversion(false);          // non-blocking readings

  cmdQueue = xQueueCreate(1, sizeof(Command));
  eventQueue = xQueueCreate(16, sizeof(Event));
  bootId = esp_random();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setSleep(false);                            // needed for reliable ESP-NOW reception
  configTime(19800, 0, "pool.ntp.org", "time.google.com");

  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed, restarting"); delay(2000); ESP.restart(); }
  esp_now_register_recv_cb(onReceive);
  setRemoteState(MSG_IDLE, 0, 0, 0);

  Serial.print("ESP32 MAC: "); Serial.println(WiFi.macAddress());
  xTaskCreatePinnedToCore(networkTask, "net", 12288, nullptr, 1, nullptr, 0);
}

void loop() {
  Command c;
  if (xQueueReceive(cmdQueue, &c, 0) == pdTRUE) handleCommand(c);
  readIr();
  if (phase != IDLE && millis() - alertStart > ALERT_TIMEOUT_MS) finishDose("missed", "missed", MSG_ALERT_CANCEL);
  readTemperature();
  serviceEspNow();
  delay(5);
}
