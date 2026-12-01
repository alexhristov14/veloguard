#include <Wire.h>
#include <ESP32Servo.h>
#include <BLEDevice.h>
#include <Adafruit_SSD1306.h>
#include <math.h>
#include <SPI.h>
#include <LoRa.h>
#include <Preferences.h>
#include "mbedtls/md.h"
#include <TinyGPSPlus.h>

#define SDA_PIN   21
#define SCL_PIN   22
#define INT1_PIN  34
#define SERVO_PIN 13
#define BUZZER_PIN 25   // active buzzer
#define ACCEL     0x19

#define UNLOCKED_ANGLE 0
#define LOCKED_ANGLE   90
#define IGNORE_AFTER_MOVE_MS 1000

// Key fob settings
#define FOB_NAME      "BIKE-FOB"
#define FOB_UUID      "b1ce"   // service UUID the fob advertises
#define SCAN_SECONDS  1
#define NO_SIGNAL     -100   // RSSI when fob not found
#define RSSI_AT_1M    -60    // RSSI at 1 m (calibrate)
#define PATH_LOSS_N   2.5    // 2 = open space, 3+ = obstacles
#define AVG_SAMPLES   5      // scans to average
#define AWAY_SCANS    3      // far readings in a row to lock
#define STILL_MS      3000   // still time before locking

// GPS settings
#define GPS_RX_PIN   17     // to GPS TX
#define GPS_TX_PIN   23     // to GPS RX (unused)
#define SIMULATE_GPS true   // fake position when no fix
#define SIM_SATS     255    // marks a simulated position
#define PARKED_LAT   45.497200   // simulated parking spot
#define PARKED_LON  -73.578800

// LoRa settings
#define LORA_SCK   5
#define LORA_MISO  19
#define LORA_MOSI  27
#define LORA_SS    18
#define LORA_RST   14
#define LORA_DIO0  26
#define DEVICE_ID  1
#define HEARTBEAT_MS        30000   // normal heartbeat
#define STOLEN_HEARTBEAT_MS 10000   // heartbeat when stolen
#define RX_WINDOW_MS        2000    // listen time after sending
#define MANUAL_HOLD_MS      60000   // pause auto lock after a remote command

const uint8_t HMAC_KEY[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                              0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

enum : uint8_t {
  MSG_HEARTBEAT = 0x01, MSG_ALERT = 0x02, MSG_STATE = 0x04,
  CMD_ARM = 0x81, CMD_DISARM = 0x82, CMD_SET_DISTANCE = 0x83,
  CMD_STOLEN_MODE = 0x84, CMD_NORMAL_MODE = 0x85,
};

float armDistanceM    = 5.0;  // lock beyond this
float disarmDistanceM = 2.0;  // unlock within this

Servo lock;
TwoWire oledBus = TwoWire(1);          // OLED on pins 4/15
Adafruit_SSD1306* display = nullptr;
volatile unsigned long alertUntil = 0;
BLEScan* scanner;
bool armed = false;
unsigned long lastMotion = 0;
unsigned long lastServoMove = 0;
volatile bool motionFlag = false;
volatile unsigned long motionTime = 0;

int scanRssi = NO_SIGNAL;
int samples[AVG_SAMPLES];
int sampleIndex = 0;
int awayCount = 0;

Preferences prefs;
TinyGPSPlus gps;
int simStep = 0;   // simulated route step
bool loraOk = false;
volatile bool stolenMode = false;
bool sendStateSoon = false;
uint32_t upCounter = 0;
uint32_t lastDownCounter = 0;
unsigned long lastSend = 0;
unsigned long lastAlertSent = 0;
unsigned long manualUntil = 0;

volatile unsigned long chirpStart = 0;
volatile uint8_t chirpBeeps = 0;

// Accelerometer
void writeReg(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(ACCEL);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

uint8_t readReg(uint8_t reg) {
  Wire.beginTransmission(ACCEL);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom(ACCEL, 1);
  return Wire.read();
}

void setupAccelerometer() {
  writeReg(0x20, 0x47);  // 50 Hz, all axes
  writeReg(0x21, 0x01);  // ignore gravity
  writeReg(0x22, 0x40);  // motion on INT1
  writeReg(0x23, 0x00);  // +-2 g
  writeReg(0x32, 0x06);  // sensitivity (~100 mg)
  writeReg(0x33, 0x00);  // no minimum duration
  writeReg(0x30, 0x2A);  // trigger on any axis
  readReg(0x26);         // reset filter
}

// Motion interrupt
void IRAM_ATTR onMotion() {
  motionTime = millis();
  motionFlag = true;
}

// Key fob
class FobFinder : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice device) override {
    bool nameMatch = device.haveName() && device.getName() == FOB_NAME;
    bool uuidMatch = device.haveServiceUUID() && device.isAdvertisingService(BLEUUID(FOB_UUID));
    if ((nameMatch || uuidMatch) && device.getRSSI() > scanRssi) {
      scanRssi = device.getRSSI();
    }
  }
};

void addSample(int rssi) {
  samples[sampleIndex] = rssi;
  sampleIndex = (sampleIndex + 1) % AVG_SAMPLES;
}

float averageRssi() {
  float sum = 0;
  for (int i = 0; i < AVG_SAMPLES; i++) sum += samples[i];
  return sum / AVG_SAMPLES;
}

// RSSI to distance in metres
float rssiToDistance(float rssi) {
  return pow(10.0, (RSSI_AT_1M - rssi) / (10.0 * PATH_LOSS_N));
}

// OLED (on pins 21/22 or 4/15)
bool oledAt(TwoWire& bus) {
  bus.beginTransmission(0x3C);
  return bus.endTransmission() == 0;
}

void setupOled() {
  if (oledAt(Wire)) {
    display = new Adafruit_SSD1306(128, 64, &Wire, -1);
  } else {
    pinMode(16, OUTPUT);
    digitalWrite(16, LOW);
    delay(20);
    digitalWrite(16, HIGH);
    oledBus.begin(4, 15);
    if (oledAt(oledBus)) display = new Adafruit_SSD1306(128, 64, &oledBus, -1);
  }
  if (display && display->begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    display->setTextColor(SSD1306_WHITE);
  } else {
    display = nullptr;
    Serial.println("No OLED found, continuing without it");
  }
}

void showStatus(int rssi, float distance, bool moving) {
  if (!display) return;
  display->clearDisplay();

  display->setTextSize(2);
  display->setCursor(0, 0);
  if (millis() < alertUntil) display->println("ALERT!");
  else if (stolenMode) display->println("STOLEN");
  else display->println(armed ? "LOCKED" : "UNLOCKED");

  display->setTextSize(1);
  display->setCursor(0, 24);
  if (rssi == NO_SIGNAL) display->println("Owner: not found");
  else display->printf("Owner: ~%.1f m\n", distance);
  display->printf("RSSI:  %d dBm\n", rssi);
  const char* gpsLabel = (gps.location.isValid() && gps.location.age() < 10000) ? "fix"
                       : SIMULATE_GPS ? "SIM" : "none";
  display->printf("Lock >%.0fm  GPS:%s\n", armDistanceM, gpsLabel);
  if (!loraOk) display->println("LoRa: FAILED");
  else display->printf("LoRa: sent %lus ago\n", (millis() - lastSend) / 1000);
  if (moving) display->println("Bike is moving");
  display->display();
}

// Buzzer (own task so it never blocks)
// alert: fast beeps, stolen: slow beeps, lock: 1 chirp, unlock: 2 chirps
void chirp(uint8_t beeps) {
  chirpStart = millis();
  chirpBeeps = beeps;
}

void buzzerTask(void*) {
  for (;;) {
    unsigned long now = millis();
    bool on = false;
    if (now < alertUntil) {
      on = (now / 200) % 2 == 0;
    } else if (stolenMode) {
      on = (now % 1000) < 500;
    } else if (chirpBeeps > 0) {
      unsigned long t = now - chirpStart;
      if (t < chirpBeeps * 200UL) on = (t % 200) < 100;
      else chirpBeeps = 0;
    }
    digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// Lock
void moveServo(bool lockIt) {
  lock.write(lockIt ? LOCKED_ANGLE : UNLOCKED_ANGLE);
  lastServoMove = millis();
}

void arm() {
  armed = true;
  awayCount = 0;
  moveServo(true);
  chirp(1);
  sendStateSoon = true;
  Serial.println(">>> LOCKED (armed)");
}

void disarm() {
  armed = false;
  awayCount = 0;
  moveServo(false);
  chirp(2);
  sendStateSoon = true;
  Serial.println(">>> UNLOCKED (disarmed)");
}

// LoRa
// Packet: ver | type | device | counter | len | payload | hmac
// Payload: state, battery, lat, lon, sats, ack
void computeMac(const uint8_t* data, size_t len, uint8_t out[8]) {
  uint8_t full[32];
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                  HMAC_KEY, sizeof(HMAC_KEY), data, len, full);
  memcpy(out, full, 8);
}

uint8_t trackerState() {
  if (stolenMode) return 3;
  if (millis() < alertUntil) return 2;
  return armed ? 1 : 0;
}

void applyCommand(uint8_t type, const uint8_t* payload, uint8_t len) {
  switch (type) {
    case CMD_ARM:
      Serial.println("[cmd] ARM");
      manualUntil = millis() + MANUAL_HOLD_MS;
      if (!armed) arm();
      break;
    case CMD_DISARM:
      Serial.println("[cmd] DISARM");
      manualUntil = millis() + MANUAL_HOLD_MS;
      stolenMode = false;
      if (armed) disarm();
      break;
    case CMD_SET_DISTANCE:
      if (len >= 1 && payload[0] > 0) {
        armDistanceM = payload[0];
        disarmDistanceM = armDistanceM * 0.6;
        Serial.printf("[cmd] lock distance = %.0f m\n", armDistanceM);
      }
      break;
    case CMD_STOLEN_MODE:
      Serial.println("[cmd] STOLEN MODE");
      stolenMode = true;
      break;
    case CMD_NORMAL_MODE:
      Serial.println("[cmd] NORMAL MODE");
      stolenMode = false;
      break;
  }
  sendStateSoon = true;   // confirm to server
}

void listenForCommand() {
  unsigned long start = millis();
  while (millis() - start < RX_WINDOW_MS) {
    int size = LoRa.parsePacket();
    if (size <= 0) continue;

    uint8_t p[64];
    int n = 0;
    while (LoRa.available() && n < 64) p[n++] = LoRa.read();

    if (n < 17 || p[0] != 1 || p[1] < 0x80) continue;  // not a command
    if ((p[2] | (p[3] << 8)) != DEVICE_ID) continue;   // not for us
    if (n != 9 + p[8] + 8) continue;                    // bad length

    uint8_t mac[8];
    computeMac(p, n - 8, mac);
    // Constant-time compare
    uint8_t diff = 0;
    for (int i = 0; i < 8; i++) diff |= mac[i] ^ p[n - 8 + i];
    if (diff != 0) {
      Serial.println("[lora] rejected command: bad HMAC");
      continue;
    }
    uint32_t counter;
    memcpy(&counter, p + 4, 4);
    if (counter <= lastDownCounter) continue;  // replay
    lastDownCounter = counter;
    prefs.putUInt("down", lastDownCounter);

    applyCommand(p[1], p + 9, p[8]);
    return;
  }
}

// Real GPS fix, or a simulated one (sats: count, SIM_SATS, or 0 = none)
void currentPosition(int32_t& latE6, int32_t& lonE6, uint8_t& sats) {
  if (gps.location.isValid() && gps.location.age() < 10000) {
    latE6 = gps.location.lat() * 1e6;
    lonE6 = gps.location.lng() * 1e6;
    sats = 1;
    if (gps.satellites.isValid() && gps.satellites.value() > 1) sats = gps.satellites.value();
    if (sats == SIM_SATS) sats = SIM_SATS - 1;
    return;
  }
  if (!SIMULATE_GPS) {
    latE6 = lonE6 = 0;
    sats = 0;
    return;
  }
  double lat = PARKED_LAT, lon = PARKED_LON;
  if (stolenMode) {
    if (simStep < 60) simStep++;  // ~20 m per message
    lat += simStep * 0.00018;
    lon -= simStep * 0.00022 + 0.00006 * sin(simStep * 0.7);
  } else {
    simStep = 0;
  }
  latE6 = lat * 1e6;
  lonE6 = lon * 1e6;
  sats = SIM_SATS;
}

void sendUplink(uint8_t type) {
  if (!loraOk) return;

  upCounter++;
  prefs.putUInt("up", upCounter);  // survives reboots

  uint8_t p[33];
  p[0] = 1;
  p[1] = type;
  p[2] = DEVICE_ID & 0xFF;
  p[3] = DEVICE_ID >> 8;
  memcpy(p + 4, &upCounter, 4);
  p[8] = 16;

  uint8_t* pl = p + 9;
  pl[0] = trackerState();
  uint16_t batteryMv = analogReadMilliVolts(35) * 2;
  memcpy(pl + 1, &batteryMv, 2);
  int32_t latE6, lonE6;
  uint8_t sats;
  currentPosition(latE6, lonE6, sats);
  memcpy(pl + 3, &latE6, 4);
  memcpy(pl + 7, &lonE6, 4);
  pl[11] = sats;
  memcpy(pl + 12, &lastDownCounter, 4);

  computeMac(p, 25, p + 25);

  LoRa.beginPacket();
  LoRa.write(p, sizeof(p));
  LoRa.endPacket();
  lastSend = millis();
  Serial.printf("[lora] sent type 0x%02X, counter %lu, pos %.6f,%.6f%s\n", type,
                (unsigned long)upCounter, latE6 / 1e6, lonE6 / 1e6,
                sats == SIM_SATS ? " (simulated)" : "");

  listenForCommand();
}

void setupLora() {
  prefs.begin("tracker", false);
  upCounter = prefs.getUInt("up", 0);
  lastDownCounter = prefs.getUInt("down", 0);

  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_SS);
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  loraOk = LoRa.begin(915E6);
  if (!loraOk) {
    Serial.println("LoRa init failed, running without it");
    return;
  }
  LoRa.setSpreadingFactor(9);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.setSyncWord(0x12);
  LoRa.setTxPower(17);
  LoRa.enableCrc();
  Serial.printf("LoRa ready (counters: up %lu, down %lu)\n",
                (unsigned long)upCounter, (unsigned long)lastDownCounter);
  sendStateSoon = true;
}

void setup() {
  Serial.begin(115200);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  xTaskCreate(buzzerTask, "buzzer", 2048, nullptr, 1, nullptr);
  Wire.begin(SDA_PIN, SCL_PIN);
  pinMode(INT1_PIN, INPUT);
  setupAccelerometer();
  attachInterrupt(digitalPinToInterrupt(INT1_PIN), onMotion, RISING);
  setupOled();
  setupLora();
  Serial2.setRxBufferSize(2048);  // buffer GPS during BLE scans
  Serial2.begin(9600, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

  lock.setPeriodHertz(50);
  lock.attach(SERVO_PIN, 1000, 2000);
  moveServo(false);

  BLEDevice::init("");
  scanner = BLEDevice::getScan();
  scanner->setAdvertisedDeviceCallbacks(new FobFinder(), true);
  scanner->setActiveScan(false);
  scanner->setInterval(100);
  scanner->setWindow(99);

  // Assume the owner starts nearby
  for (int i = 0; i < AVG_SAMPLES; i++) samples[i] = RSSI_AT_1M;
  Serial.println("Tracker ready. Walk away with the fob to lock.");
}

void loop() {
  // 1. Scan for the fob
  scanRssi = NO_SIGNAL;
  scanner->start(SCAN_SECONDS, false);
  scanner->clearResults();
  addSample(scanRssi);

  while (Serial2.available()) gps.encode(Serial2.read());

  float avg = averageRssi();
  float distance = rssiToDistance(avg);
  bool fobHereNow = scanRssi != NO_SIGNAL && rssiToDistance(scanRssi) < disarmDistanceM;

  // 2. Motion (ignore servo shake)
  if (motionFlag) {
    motionFlag = false;
    if (motionTime - lastServoMove > IGNORE_AFTER_MOVE_MS) {
      lastMotion = motionTime;
      if (armed && !fobHereNow) {
        Serial.println("!!! ALERT: bike moved while locked, owner not nearby");
        alertUntil = millis() + 5000;  // beep for 5 s
        if (millis() - lastAlertSent > 10000) {  // max 1 alert per 10 s
          lastAlertSent = millis();
          sendUplink(MSG_ALERT);
        }
      }
    }
  }
  bool still = millis() - lastMotion > STILL_MS;

  // 3. Auto lock / unlock
  bool manual = millis() < manualUntil;
  if (manual) {
    // remote command, don't change
  } else if (!armed) {
    awayCount = (distance > armDistanceM) ? awayCount + 1 : 0;
    if (awayCount >= AWAY_SCANS && still) arm();
  } else if (distance < disarmDistanceM) {
    disarm();
  }

  Serial.printf("RSSI now %4d  avg %6.1f  ~%5.1f m  %s%s\n",
                scanRssi, avg, distance,
                armed ? "LOCKED" : "unlocked",
                still ? "" : "  (moving)");
  showStatus(scanRssi, distance, !still);

  // 4. Report to the server
  unsigned long interval = stolenMode ? STOLEN_HEARTBEAT_MS : HEARTBEAT_MS;
  if (sendStateSoon) {
    sendStateSoon = false;
    sendUplink(MSG_STATE);
  } else if (millis() - lastSend > interval) {
    sendUplink(MSG_HEARTBEAT);
  }
}
