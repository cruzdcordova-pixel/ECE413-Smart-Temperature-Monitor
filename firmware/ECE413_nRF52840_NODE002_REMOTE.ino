#include <Adafruit_TinyUSB.h>
#include <Wire.h>
#include <bluefruit.h>
#include <math.h>
#include <stdlib.h>

// ECE 413 final project - NODE-002: SHT31 + automatic/manual LED + BLE.
// Built from our verified LED_AUTO firmware; no pin or LED-polarity changes.
const uint8_t SHT31_ADDRESS = 0x44;
const uint8_t VCC_CONTROL_PIN = 25;  // P0.13: switched SHT31 sensor power
const uint8_t SDA_PIN = 11;          // P0.06, labeled 006
const uint8_t SCL_PIN = 12;          // P0.08, labeled 008
const uint32_t LED_MASK = (1UL << 15);  // Physical P0.15 onboard red LED
const bool LED_ACTIVE_LOW = false;      // Confirmed working on both boards

// Defaults are restored at each power-on; website can change them while running.
float ledOnAtC = 23.5f;
float ledOffAtC = 23.0f;
bool sensorLedOn = false;
bool manualMode = false;
bool haveTemperature = false;
float lastTemperatureC = 0.0f;
BLEUart bleuart;  // Nordic UART Service: ESP32 uses its existing TX/RX UUIDs.

const unsigned long READING_INTERVAL_MS = 2000;
unsigned long lastReadingAt = 0;
char commandBuffer[40] = {};
uint8_t commandLength = 0;

void setLed(bool on) {
  sensorLedOn = on;
  if (on == LED_ACTIVE_LOW) NRF_P0->OUTCLR = LED_MASK;
  else NRF_P0->OUTSET = LED_MASK;
}

void applyAutomaticRule(float temperatureC) {
  if (manualMode) return;
  if (temperatureC >= ledOnAtC) setLed(true);
  else if (temperatureC <= ledOffAtC) setLed(false);
}

uint8_t calculateCRC(const uint8_t *data) {
  uint8_t crc = 0xFF;
  for (uint8_t i = 0; i < 2; i++) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; bit++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

bool readSHT31(float &temperatureC, float &humidity) {
  Wire.beginTransmission(SHT31_ADDRESS);
  Wire.write(0x24);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;
  delay(20);
  if (Wire.requestFrom(SHT31_ADDRESS, (size_t)6) != 6) return false;
  uint8_t data[6];
  for (uint8_t i = 0; i < 6; i++) data[i] = Wire.read();
  if (calculateCRC(data) != data[2] || calculateCRC(data + 3) != data[5]) return false;
  const uint16_t rawTemperature = ((uint16_t)data[0] << 8) | data[1];
  const uint16_t rawHumidity = ((uint16_t)data[3] << 8) | data[4];
  temperatureC = -45.0f + 175.0f * rawTemperature / 65535.0f;
  humidity = 100.0f * rawHumidity / 65535.0f;
  return true;
}

// BLE NUS notifications stay under the default 20-byte ATT payload size.
// Keep the original 3-field sensor CSV compatible with the verified gateway.
// Additional state packet: S,A|M,LED,ON_C,OFF_C (e.g. S,M,1,23.5,23.0).
void sendStatus() {
  if (!Bluefruit.connected() || !bleuart.notifyEnabled()) return;
  String packet = String("S,") + (manualMode ? "M," : "A,") +
                  (sensorLedOn ? "1," : "0,") +
                  String(ledOnAtC, 1) + "," + String(ledOffAtC, 1);
  if (packet.length() <= 20)
    bleuart.write((const uint8_t *)packet.c_str(), packet.length());
}

// Acknowledgement for one command sequence number: K,seq,1 (or K,seq,0).
// Gateway correlates the sequence with the AWS command ID.
void acknowledge(uint8_t sequence, bool accepted) {
  if (!Bluefruit.connected() || !bleuart.notifyEnabled()) return;
  String packet = String("K,") + String(sequence) + "," + (accepted ? "1" : "0");
  bleuart.write((const uint8_t *)packet.c_str(), packet.length());
  if (accepted) sendStatus();
}

// Simple comma-split parser; command formats:
// M,1,seq => manual; M,0,seq => automatic
// L,1,seq or L,0,seq => manual LED ON/OFF
// T,25.0,24.5,seq => automatic ON and OFF thresholds in degrees C.
uint8_t splitFields(const String &line, String fields[], uint8_t maxFields) {
  uint8_t count = 0;
  int start = 0;
  for (int i = 0; i <= (int)line.length(); i++) {
    if (i == (int)line.length() || line[i] == ',') {
      if (count >= maxFields) return 0;
      fields[count++] = line.substring(start, i);
      start = i + 1;
    }
  }
  return count;
}

bool validSequence(const String &text, uint8_t &sequence) {
  if (text.length() == 0 || text.length() > 2) return false;
  for (unsigned i = 0; i < text.length(); i++)
    if (text[i] < '0' || text[i] > '9') return false;
  int value = text.toInt();
  if (value < 1 || value > 99) return false;
  sequence = (uint8_t)value;
  return true;
}

bool parseTemperature(const String &text, float &out) {
  if (text.length() == 0 || text.length() > 5) return false;
  char *end = nullptr;
  out = strtof(text.c_str(), &end);
  return end != text.c_str() && *end == '\0' && isfinite(out) &&
         out >= 10.0f && out <= 40.0f;
}

void handleCommand(const String &line) {
  String fields[4];
  uint8_t count = splitFields(line, fields, 4);
  uint8_t sequence = 0;
  bool accepted = false;

  if (count == 3 && validSequence(fields[2], sequence)) {
    if (fields[0] == "M" && (fields[1] == "0" || fields[1] == "1")) {
      manualMode = fields[1] == "1";
      if (!manualMode && haveTemperature) applyAutomaticRule(lastTemperatureC);
      accepted = true;
    } else if (fields[0] == "L" && manualMode &&
               (fields[1] == "0" || fields[1] == "1")) {
      setLed(fields[1] == "1");
      accepted = true;
    }
  } else if (count == 4 && fields[0] == "T" &&
             validSequence(fields[3], sequence)) {
    float newOnC, newOffC;
    if (parseTemperature(fields[1], newOnC) &&
        parseTemperature(fields[2], newOffC) && newOnC - newOffC >= 0.1f) {
      ledOnAtC = newOnC;
      ledOffAtC = newOffC;
      if (!manualMode && haveTemperature) applyAutomaticRule(lastTemperatureC);
      accepted = true;
    }
  }

  if (sequence != 0) acknowledge(sequence, accepted);
  Serial.print("NODE-002 command: ");
  Serial.print(line);
  Serial.println(accepted ? " -> applied" : " -> rejected");
}

void pollBLECommands() {
  while (bleuart.available()) {
    char c = (char)bleuart.read();
    if (c == '\n' || c == '\r') {
      if (commandLength > 0) {
        commandBuffer[commandLength] = '\0';
        handleCommand(String(commandBuffer));
        commandLength = 0;
      }
    } else if (commandLength < sizeof(commandBuffer) - 1) {
      commandBuffer[commandLength++] = c;
    } else {
      // Oversized/invalid frame: discard it, never run truncated commands.
      commandLength = 0;
    }
  }
}

void setup() {
  Serial.begin(115200);
  NRF_P0->DIRSET = LED_MASK;
  setLed(false);

  // Same three-flash startup LED test as the verified NODE-001 sketch.
  for (int i = 0; i < 3; i++) {
    setLed(true); delay(1000);
    setLed(false); delay(1000);
  }

  pinMode(VCC_CONTROL_PIN, OUTPUT);
  digitalWrite(VCC_CONTROL_PIN, HIGH);
  delay(100);
  Wire.setPins(SDA_PIN, SCL_PIN);
  Wire.begin();

  Bluefruit.begin();
  Bluefruit.setName("ECE413-NODE02");
  bleuart.begin();
  Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
  Bluefruit.Advertising.addService(bleuart);
  Bluefruit.ScanResponse.addName();
  Bluefruit.Advertising.restartOnDisconnect(true);
  Bluefruit.Advertising.start(0);
  Serial.println("NODE-002 sensor + BLE + remote LED control started");
}

void loop() {
  // Run frequently: remote LED commands do not wait for the 2-second sensor cycle.
  pollBLECommands();
  if (millis() - lastReadingAt >= READING_INTERVAL_MS) {
    lastReadingAt = millis();
    float temperatureC, humidity;
    if (readSHT31(temperatureC, humidity)) {
      haveTemperature = true;
      lastTemperatureC = temperatureC;
      applyAutomaticRule(temperatureC);

      Serial.print("NODE-002 | Temperature: ");
      Serial.print(temperatureC, 2);
      Serial.print(" C | Humidity: ");
      Serial.print(humidity, 2);
      Serial.print(" % | LED: ");
      Serial.print(sensorLedOn ? "ON" : "OFF");
      Serial.println(manualMode ? " | Mode: manual" : " | Mode: auto");

      if (Bluefruit.connected() && bleuart.notifyEnabled()) {
        String packet = String(temperatureC, 2) + "," +
                        String(humidity, 2) + "," + String(sensorLedOn ? 1 : 0);
        bleuart.write((const uint8_t *)packet.c_str(), packet.length());
        sendStatus();
      }
    } else {
      Serial.println("NODE-002: SHT31 read failed. Check power and I2C wiring.");
    }
  }
  delay(10);
}
