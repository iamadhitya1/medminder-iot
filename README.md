# MedMinder: IoT medicine reminder and monitoring system

A team college IoT project for elderly people who are alone at home. A web app schedules a dose, a
four-compartment box senses which compartment is used, a light and buzzer give the reminder, and the
family can see whether the dose was taken.

This is a prototype, not a medical device. An IR sensor shows that an object was removed, not that
medicine was swallowed.

```
Web app (PWA) <-> Firebase Realtime Database <-> ESP32 (sensors) --ESP-NOW--> ESP8266 (light, buzzer)
```

| Folder | Contents |
|---|---|
| `app/` | Web app, Firebase hosting config and database rules |
| `firmware/` | Arduino sketches for both boards |
| `docs/` | Wiring, database layout, test plan |
| `tools/` | LED test sketch |

## Parts
ESP32 DevKit (ESP-WROOM-32), ESP8266 NodeMCU, 4 IR obstacle sensors, DS18B20 temperature module,
HW-479 RGB LED, active buzzer, jumper wires, USB cables. Wiring is in
[docs/SETUP_AND_TEST.md](docs/SETUP_AND_TEST.md).

## Set up on a new laptop

### 1. Try the app without hardware
Needs Node.js. Open http://localhost:3000 after running:

```powershell
npx serve app
```

### 2. Firebase
1. Create a project at https://console.firebase.google.com and add a Realtime Database and a web app.
2. Paste the web config into `app/config.js` and put the project id in `app/.firebaserc`.
3. Choose a long, hard-to-guess family code. **Anyone who knows the database address and the code can
   read and change that data**, so never commit either of them.
4. From the `app` folder, sign in and deploy:

```powershell
npx firebase-tools@13 login
```

```powershell
npx firebase-tools@13 deploy --only "database,hosting"
```

### 3. Boards
1. Install the Arduino IDE from https://www.arduino.cc/en/software
2. Install the CP210x USB driver from Silicon Labs if a board does not show up as a COM port.
3. Add these Boards Manager URLs, then install both board packages:
   - `https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json`
   - `https://arduino.esp8266.com/stable/package_esp8266com_index.json`
4. Install the libraries **OneWire** and **DallasTemperature**.
5. Tested with esp32 core 4.0.0, esp8266 core 3.1.2 and DallasTemperature 4.0.6.
6. Fill in `WIFI_SSID`, `WIFI_PASS`, `FAMILY_CODE`, `DB` and `receiverMac` in the sketches. The
   network must be 2.4 GHz. Do not commit the filled-in values.
7. Flash the ESP8266 first and copy the MAC address it prints, then flash the ESP32.

## Licence
All rights reserved. See [LICENSE](LICENSE).
