// MedMinder - ESP8266 alert controller (ESP8266.ino) (board: "NodeMCU 1.0 (ESP-12E Module)" or your 8266 board)
//
// Receives alert states from the ESP32 over ESP-NOW, drives the HW-479 RGB LED and the buzzer,
// and sends an application-level ACK back. No Firebase and no Wi-Fi password needed.
// No extra libraries needed.

#include <ESP8266WiFi.h>
#include <espnow.h>
extern "C" {
#include <user_interface.h>
}

// ---------- EDIT THESE ----------
// Only the NAME of the Wi-Fi the ESP32 uses, to find its channel. This board never joins it.
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const bool RGB_COMMON_ANODE = false;   // HW-479 is normally common cathode ("-" pin to GND). Verify!
const bool BUZZER_ACTIVE_HIGH = true;  // set false if the buzzer sounds when it should be silent
// --------------------------------

const int BUZZER_PIN = 12;   // D6
const int RED_PIN = 4;       // D2
const int GREEN_PIN = 5;     // D1
const int BLUE_PIN = 14;     // D5
const unsigned long BEEP_ON_MS = 200, BEEP_OFF_MS = 1800;
const unsigned long LINK_LOST_MS = 15000;   // no message: search for the channel again
const unsigned long FAILSAFE_MS = 30000;    // no message: switch outputs off

// ---------- Shared ESP-NOW protocol (keep identical in ESP32.ino) ----------
const uint16_t MED_MAGIC = 0x4D44;
enum MsgType : uint8_t { MSG_IDLE = 0, MSG_ALERT_START, MSG_OBJECT_DETECTED, MSG_MEDICINE_TAKEN, MSG_ALERT_CANCEL, MSG_ACK };
struct __attribute__((packed)) MedMsg {
  uint16_t magic;
  uint8_t  type;
  uint32_t bootId;
  uint32_t seq;
  char     cmdId[40];
  uint8_t  r, g, b;
  uint8_t  irDetected;
  uint8_t  medicineTaken;
  float    temperature;
};

MedMsg inbox;
uint8_t senderMac[6];
volatile bool hasMessage = false;
uint32_t lastBootId = 0, lastSeq = 0;
unsigned long lastHeard = 0, beepStart = 0;
bool buzzing = false;
bool scanning = false;

void setRgb(uint8_t r, uint8_t g, uint8_t b) {
  analogWrite(RED_PIN,   RGB_COMMON_ANODE ? 255 - r : r);
  analogWrite(GREEN_PIN, RGB_COMMON_ANODE ? 255 - g : g);
  analogWrite(BLUE_PIN,  RGB_COMMON_ANODE ? 255 - b : b);
}

void buzzer(bool on) { digitalWrite(BUZZER_PIN, (on == BUZZER_ACTIVE_HIGH) ? HIGH : LOW); }

// Keep the callback short: copy the data and handle it in loop().
void onReceive(uint8_t* mac, uint8_t* data, uint8_t len) {
  if (len != sizeof(MedMsg) || hasMessage) return;    // a skipped message is simply re-sent
  MedMsg m; memcpy(&m, data, sizeof(m));
  if (m.magic != MED_MAGIC || m.type == MSG_ACK) return;
  inbox = m; memcpy(senderMac, mac, 6);
  hasMessage = true;
}

void sendAck(const MedMsg& m) {
  if (!esp_now_is_peer_exist(senderMac))
    esp_now_add_peer(senderMac, ESP_NOW_ROLE_SLAVE, wifi_get_channel(), NULL, 0);
  else
    esp_now_set_peer_channel(senderMac, wifi_get_channel());
  MedMsg ack = m;
  ack.type = MSG_ACK;
  // Reply by broadcast: unicast replies from this board failed on the real hardware (tested).
  // The ESP32 accepts an ACK only if bootId and seq match its own.
  static uint8_t everyone[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  if (!esp_now_is_peer_exist(everyone)) esp_now_add_peer(everyone, ESP_NOW_ROLE_SLAVE, wifi_get_channel(), NULL, 0);
  else esp_now_set_peer_channel(everyone, wifi_get_channel());
  int rc = esp_now_send(everyone, (uint8_t*)&ack, sizeof(ack));
}

void apply(const MedMsg& m) {
  switch (m.type) {
    case MSG_ALERT_START:
      setRgb(m.r, m.g, m.b);
      buzzing = true; beepStart = millis();
      break;
    case MSG_OBJECT_DETECTED:     // buzzer off, LED stays on
      setRgb(m.r, m.g, m.b);
      buzzing = false; buzzer(false);
      break;
    default:                      // IDLE, MEDICINE_TAKEN, ALERT_CANCEL
      buzzing = false; buzzer(false);
      setRgb(0, 0, 0);
  }
  Serial.printf("State %u for '%.39s' (#%u)\n", m.type, m.cmdId, m.seq);
}

void setChannel(int ch) {
  wifi_promiscuous_enable(1);
  wifi_set_channel(ch);
  wifi_promiscuous_enable(0);
  Serial.printf("Listening on channel %d\n", ch);
}

// Non-blocking search for the access point, to follow its channel.
void followChannel() {
  static unsigned long lastScan = 0;
  if (!scanning) {
    bool lost = lastHeard == 0 || millis() - lastHeard > LINK_LOST_MS;
    if (lost && (lastScan == 0 || millis() - lastScan > 10000)) {
      lastScan = millis(); scanning = true;
      WiFi.scanNetworks(true);
    }
    return;
  }
  int n = WiFi.scanComplete();
  if (n < 0) { if (n == WIFI_SCAN_FAILED) scanning = false; return; }
  int found = 0;
  for (int i = 0; i < n; i++) if (WiFi.SSID(i) == WIFI_SSID) { found = WiFi.channel(i); break; }
  WiFi.scanDelete();
  scanning = false;
  if (found) setChannel(found);
  else Serial.println("Wi-Fi name not found. Check WIFI_SSID and that it is 2.4 GHz.");
}

void setup() {
  // Safe outputs first
  pinMode(BUZZER_PIN, OUTPUT); buzzer(false);
  pinMode(RED_PIN, OUTPUT); pinMode(GREEN_PIN, OUTPUT); pinMode(BLUE_PIN, OUTPUT);
  analogWriteRange(255);
  setRgb(0, 0, 0);

  Serial.begin(115200);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  Serial.println();
  Serial.print("ESP8266 MAC (put this in ESP32.ino receiverMac): ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() != 0) { Serial.println("ESP-NOW init failed, restarting"); delay(2000); ESP.restart(); }
  esp_now_set_self_role(ESP_NOW_ROLE_CONTROLLER);     // sends on the station interface; still receives
  esp_now_register_recv_cb(onReceive);
}

void loop() {
  if (hasMessage) {
    MedMsg m = inbox;
    hasMessage = false;
    lastHeard = millis();
    sendAck(m);                                       // ACK every copy, in case an ACK was lost
    if (m.bootId != lastBootId || m.seq != lastSeq) {  // act on a state only once
      lastBootId = m.bootId; lastSeq = m.seq;
      apply(m);
    }
  }

  if (lastHeard && millis() - lastHeard > FAILSAFE_MS && (lastSeq != 0)) {
    buzzing = false; buzzer(false); setRgb(0, 0, 0);
    lastSeq = 0;                                      // re-apply when the ESP32 is heard again
  }

  if (buzzing) buzzer((millis() - beepStart) % (BEEP_ON_MS + BEEP_OFF_MS) < BEEP_ON_MS);

  followChannel();
  delay(5);
}
