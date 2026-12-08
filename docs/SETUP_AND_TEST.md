# MedMinder: setup, wiring, database and test plan

Status: web app tested against the real database with a simulated ESP32. Both sketches were flashed and tested end to end on real boards on 27-28 November 2026.

## 1. Files
- `firmware/ESP32/ESP32.ino` - main controller (Firebase, IR, temperature, ESP-NOW)
- `firmware/ESP8266/ESP8266.ino` - RGB LED and buzzer (ESP-NOW only)

## 2. Arduino IDE
Boards Manager URLs (File > Preferences, comma separated):
```
https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json,https://arduino.esp8266.com/stable/package_esp8266com_index.json
```
Install **esp32 by Espressif** and **esp8266 by ESP8266 Community**.
Library Manager (ESP32 only): **OneWire**, **DallasTemperature**.
Boards: "ESP32 Dev Module" and "NodeMCU 1.0 (ESP-12E Module)" (or your actual ESP8266 board).

## 3. Wiring
| Board | Part | Pin |
|---|---|---|
| ESP32 | IR 1 Red OUT (all four: VCC 3V3, GND) | GPIO 32 |
| ESP32 | IR 2 Green OUT | GPIO 33 |
| ESP32 | IR 3 Blue OUT | GPIO 25 |
| ESP32 | IR 4 Yellow OUT | GPIO 27 |
| ESP32 | DS18B20 data (HW-506) | GPIO 4 |
| ESP8266 | Buzzer | GPIO 12 (D6) |
| ESP8266 | RGB red | GPIO 4 (D2) |
| ESP8266 | RGB green | GPIO 5 (D1) |
| ESP8266 | RGB blue | GPIO 14 (D5) |

Check on the real parts:
- Power the IR module from 3V3 so its output never exceeds 3.3 V.
- A bare DS18B20 needs a 4.7 k pull-up from data to 3V3 (many modules already have one).
- HW-479 is assumed **common cathode** ("-" to GND). If colours are inverted, set `RGB_COMMON_ANODE = true`. Use series resistors if the module has none.
- Buzzer assumed active, high = on, small current. A bigger one needs a transistor.

Update 28 Nov: four compartments with fixed colours (red, green, blue, yellow). Only the dose's compartment sensor
can mark it taken; another compartment shows `wrong_compartment` and the alert continues. Extra database fields:
`esp/sensor/slots/s1..s4`, `esp/sensor/wrongSlot`. Purple/white mentioned below are no longer offered.

## 4. Configure and flash
1. Flash the **ESP8266** first: set `WIFI_SSID` (name only). Open Serial Monitor (115200) and copy its MAC.
2. In **ESP32.ino** compare that MAC with `receiverMac` (a zero placeholder in this repo) and correct it if different.
3. Set `WIFI_SSID` and `WIFI_PASS`, then flash the ESP32.
4. **Wi-Fi channel:** automatic. The ESP32 uses the access point's channel; the ESP8266 scans for that Wi-Fi name and moves to the same channel (it rescans after 15 s of silence). The network must be 2.4 GHz.

## 5. Database (`/d/<family code>/`)
| Path | Written by | Read by |
|---|---|---|
| `alarms/{id}` (medicine, slot, time, **color**) | app | app |
| `command` (id, medicine, slot, time, **color**, sentAt, state) | app | ESP32, app |
| `command/state` | ESP32 | app |
| `log/{commandId}` | app; ESP32 writes `state` | app |
| `esp/lastSeen` | ESP32 (every 30 s) | app |
| `esp/sensor/` commandId, irDetected, medicineTaken, temperature, lastEvent, updatedAt | ESP32 | app |

- `color`: red, green, blue, yellow, purple, white. Older alarms without it use the slot order.
- `state`: sent, received, taken, missed. `lastEvent`: idle, object_detected, medicine_taken, missed.
- `esp/sensor/commandId` is one addition beyond the brief: it stops an old sensor reading from showing "Interacting" on a new dose.
- ESP32 updates are partial PATCH requests; nothing else is overwritten. No database rule change is needed.

## 6. Test plan
| # | Do | Expect |
|---|---|---|
| 1 | Power both boards | App shows ESP32 online; ESP32 serial shows "ESP8266 ACK" |
| 2 | Add an alarm 2 minutes ahead, pick Purple, keep app open | At that time: purple LED, beep 0.2 s every 2 s, app "Reminder active" |
| 3 | Repeat with each colour using Send now | Matching colour |
| 4 | Move an object into IR range | Buzzer stops, LED stays on, app "Interacting" |
| 5 | Keep it in range 10 s | Still on and silent, not "Taken" |
| 6 | Remove it | LED off, app and History "Taken" |
| 7 | Send now, do nothing 60 s | All off, "Missed" |
| 8 | Object already in range when alarm starts | Remove and reach in again to complete |
| 9 | Unplug ESP8266 during an alert, plug back in | Alert state returns within a few seconds (allow ~15 s if channel is rescanned) |
| 10 | Turn hotspot off and on | ESP32 reconnects; queued updates are sent |
| 11 | Reset ESP32 during an alert | LED/buzzer reset, then the dose resumes if still recent |
| 12 | Warm the DS18B20 by hand | Temperature rises in the app within about 30 s; unplugged shows a dash |

## 7. Limits
- Prototype only, not a medical device. IR shows removal of an object, not that medicine was swallowed.
- Alarms fire only while the web app is open.
- `client.setInsecure()` skips TLS certificate checks. Prototype only.
- ESP-NOW messages are unencrypted.
- Anyone with the family code can read and write that family's data.
- The old BOOT-button acknowledgement was removed so it cannot override the IR sequence.
- Dose age is judged from the phone's clock; keep it set automatically.
