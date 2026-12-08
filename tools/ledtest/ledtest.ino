// Temporary LED wiring test for the ESP8266. Re-upload Setup8266.ino afterwards.
const int PINS[] = {4, 5, 14};                    // D2, D1, D5
const char* NAMES[] = {"RED (D2)", "GREEN (D1)", "BLUE (D5)"};

void allPins(int level) { for (int p : PINS) digitalWrite(p, level); }

void setup() {
  Serial.begin(115200);
  pinMode(12, OUTPUT); digitalWrite(12, LOW);     // buzzer off
  for (int p : PINS) pinMode(p, OUTPUT);
}

void loop() {
  for (int i = 0; i < 3; i++) {                   // each colour alone, HIGH = on
    allPins(LOW); digitalWrite(PINS[i], HIGH);
    Serial.println(NAMES[i]);
    delay(3000);
  }
  Serial.println("ALL OFF"); allPins(LOW); delay(3000);
  Serial.println("ALL HIGH"); allPins(HIGH); delay(3000);
}
