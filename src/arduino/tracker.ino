#include <Wire.h>
#include <ESP32Servo.h>
#include <BLEDevice.h>
#include <Adafruit_SSD1306.h>
#include <math.h>
#include <SPI.h>
#include <LoRa.h>
#include <Preferences.h>
#include "mbedtls/md.h"

#define SDA_PIN   21
#define SCL_PIN   22
#define INT1_PIN  34
#define SERVO_PIN 13
#define ACCEL     0x19

#define UNLOCKED_ANGLE 0
#define LOCKED_ANGLE   90
#define IGNORE_AFTER_MOVE_MS 1000

// ---- Key fob / RSSI settings ----
#define FOB_NAME      "BIKE-FOB"
#define FOB_UUID      "b1ce"   // phone advertises this service UUID
#define SCAN_SECONDS  1
#define NO_SIGNAL     -100   // RSSI used when the fob isn't heard in a scan
#define RSSI_AT_1M    -60    // calibrate: average RSSI with the fob 1 m away
#define PATH_LOSS_N   2.5    // 2 = open space, 3+ = walls/people in the way
#define AVG_SAMPLES   5      // scans averaged together
#define AWAY_SCANS    3      // consecutive "far" averages needed to lock
#define STILL_MS      3000   // bike must be still this long before locking

// ---- LoRa settings ----
#define LORA_SCK   5
#define LORA_MISO  19
#define LORA_MOSI  27
#define LORA_SS    18
#define LORA_RST   14
#define LORA_DIO0  26
#define DEVICE_ID  1
#define HEARTBEAT_MS        30000   // normal "still alive" message
#define STOLEN_HEARTBEAT_MS 10000   // faster updates in stolen mode
#define RX_WINDOW_MS        2000    // listen for a command after each send
#define MANUAL_HOLD_MS      60000   // after a remote arm/disarm, pause the automatic logic

const uint8_t HMAC_KEY[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                              0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

enum : uint8_t {
  MSG_HEARTBEAT = 0x01, MSG_ALERT = 0x02, MSG_STATE = 0x04,
  CMD_ARM = 0x81, CMD_DISARM = 0x82, CMD_SET_DISTANCE = 0x83,
  CMD_STOLEN_MODE = 0x84, CMD_NORMAL_MODE = 0x85,
};

float armDistanceM    = 5.0;  // lock when the owner is farther than this
float disarmDistanceM = 2.0;  // unlock when the owner is closer than this

Servo lock;
TwoWire oledBus = TwoWire(1);          // second I2C bus, used if the OLED is on 4/15
Adafruit_SSD1306* display = nullptr;
unsigned long alertUntil = 0;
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
bool loraOk = false;
bool stolenMode = false;
bool sendStateSoon = false;
uint32_t upCounter = 0;
uint32_t lastDownCounter = 0;
unsigned long lastSend = 0;
unsigned long lastAlertSent = 0;
unsigned long manualUntil = 0;

// ---------------------------------------------------------------------------
// Accelerometer
// ---------------------------------------------------------------------------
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
  writeReg(0x20, 0x47);  // 50 Hz, X/Y/Z on
  writeReg(0x21, 0x01);  // high-pass filter on interrupt 1 (ignore gravity)
  writeReg(0x22, 0x40);  // motion interrupt -> INT1 pin
  writeReg(0x23, 0x00);  // +-2 g
  writeReg(0x32, 0x06);  // threshold ~100 mg (raise to make it less sensitive)
  writeReg(0x33, 0x00);  // no minimum duration
  writeReg(0x30, 0x2A);  // trigger on X, Y or Z high
  readReg(0x26);         // reset the high-pass filter
}

// Runs the moment INT1 goes high, even while the BLE scan is busy.
void IRAM_ATTR onMotion() {
  motionTime = millis();
  motionFlag = true;
}

// ---------------------------------------------------------------------------
// Key fob detection
// ---------------------------------------------------------------------------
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

// Log-distance path loss model: RSSI drops by 10*n dB for every 10x distance.
float rssiToDistance(float rssi) {
  return pow(10.0, (RSSI_AT_1M - rssi) / (10.0 * PATH_LOSS_N));
}

// ---------------------------------------------------------------------------
// OLED (your boards have it on 21/22 or on 4/15, so try both)
// ---------------------------------------------------------------------------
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
  display->printf("Lock at > %.0f m\n", armDistanceM);
  if (!loraOk) display->println("LoRa: FAILED");
  else display->printf("LoRa: sent %lus ago\n", (millis() - lastSend) / 1000);
  if (moving) display->println("Bike is moving");
  display->display();
}

// ---------------------------------------------------------------------------
// Lock
// ---------------------------------------------------------------------------
void moveServo(bool lockIt) {
  lock.write(lockIt ? LOCKED_ANGLE : UNLOCKED_ANGLE);
  lastServoMove = millis();
}

void arm() {
  armed = true;
  awayCount = 0;
  moveServo(true);
  sendStateSoon = true;
  Serial.println(">>> LOCKED (armed)");
}

void disarm() {
  armed = false;
  awayCount = 0;
  moveServo(false);
  sendStateSoon = true;
  Serial.println(">>> UNLOCKED (disarmed)");
}

// ---------------------------------------------------------------------------
// LoRa: signed packets to the gateway, commands back
// Packet: | ver | type | device(2) | counter(4) | len | payload | HMAC(8) |
// Payload (16 bytes): state, battery mV(2), lat(4), lon(4), sats, last command ack(4)
// ---------------------------------------------------------------------------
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
  sendStateSoon = true;   // the next uplink tells the server we got it
}

void listenForCommand() {
  unsigned long start = millis();
  while (millis() - start < RX_WINDOW_MS) {
    int size = LoRa.parsePacket();
    if (size <= 0) continue;

    uint8_t p[64];
    int n = 0;
    while (LoRa.available() && n < 64) p[n++] = LoRa.read();

    if (n < 17 || p[0] != 1 || p[1] < 0x80) continue;           // not a command
    if ((p[2] | (p[3] << 8)) != DEVICE_ID) continue;            // not for us
    if (n != 9 + p[8] + 8) continue;                             // bad length

    uint8_t mac[8];
    computeMac(p, n - 8, mac);
    if (memcmp(mac, p + n - 8, 8) != 0) {
      Serial.println("[lora] rejected command: bad HMAC");
      continue;
    }
    uint32_t counter;
    memcpy(&counter, p + 4, 4);
    if (counter <= lastDownCounter) continue;                    // already applied / replay
    lastDownCounter = counter;
    prefs.putUInt("down", lastDownCounter);

    applyCommand(p[1], p + 9, p[8]);
    return;
  }
}

void sendUplink(uint8_t type) {
  if (!loraOk) return;

  upCounter++;
  prefs.putUInt("up", upCounter);   // never reuse a counter, even after a reset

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
  memset(pl + 3, 0, 9);              // no GPS yet: lat, lon, sats = 0
  memcpy(pl + 12, &lastDownCounter, 4);

  computeMac(p, 25, p + 25);

  LoRa.beginPacket();
  LoRa.write(p, sizeof(p));
  LoRa.endPacket();
  lastSend = millis();
  Serial.printf("[lora] sent type 0x%02X, counter %lu\n", type, (unsigned long)upCounter);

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
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  Wire.begin(SDA_PIN, SCL_PIN);
  pinMode(INT1_PIN, INPUT);
  setupAccelerometer();
  attachInterrupt(digitalPinToInterrupt(INT1_PIN), onMotion, RISING);
  setupOled();
  setupLora();

  lock.setPeriodHertz(50);
  lock.attach(SERVO_PIN, 1000, 2000);
  moveServo(false);

  BLEDevice::init("");
  scanner = BLEDevice::getScan();
  scanner->setAdvertisedDeviceCallbacks(new FobFinder(), true);
  scanner->setActiveScan(false);
  scanner->setInterval(100);
  scanner->setWindow(99);

  // Start as if the owner is right next to the bike.
  for (int i = 0; i < AVG_SAMPLES; i++) samples[i] = RSSI_AT_1M;
  Serial.println("Tracker ready. Walk away with the fob to lock.");
}

void loop() {
  // 1. Listen for the fob for SCAN_SECONDS and keep its strongest RSSI.
  scanRssi = NO_SIGNAL;
  scanner->start(SCAN_SECONDS, false);
  scanner->clearResults();
  addSample(scanRssi);

  float avg = averageRssi();
  float distance = rssiToDistance(avg);
  bool fobHereNow = scanRssi != NO_SIGNAL && rssiToDistance(scanRssi) < disarmDistanceM;

  // 2. Handle motion (ignore the shake caused by the servo itself).
  if (motionFlag) {
    motionFlag = false;
    if (motionTime - lastServoMove > IGNORE_AFTER_MOVE_MS) {
      lastMotion = motionTime;
      if (armed && !fobHereNow) {
        Serial.println("!!! ALERT: bike moved while locked, owner not nearby");
        alertUntil = millis() + 5000;
        if (millis() - lastAlertSent > 10000) {   // at most one alert every 10 s
          lastAlertSent = millis();
          sendUplink(MSG_ALERT);
        }
      }
    }
  }
  bool still = millis() - lastMotion > STILL_MS;

  // 3. Arm / disarm with hysteresis (paused for a while after a remote command).
  bool manual = millis() < manualUntil;
  if (manual) {
    // the dashboard decided; leave the lock as it is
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

  // 4. Report to the server.
  unsigned long interval = stolenMode ? STOLEN_HEARTBEAT_MS : HEARTBEAT_MS;
  if (sendStateSoon) {
    sendStateSoon = false;
    sendUplink(MSG_STATE);
  } else if (millis() - lastSend > interval) {
    sendUplink(MSG_HEARTBEAT);
  }
}
