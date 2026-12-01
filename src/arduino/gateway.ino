#include <SPI.h>
#include <LoRa.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <Adafruit_SSD1306.h>

#define HOTSPOT 0  // 1 = phone hotspot

#if HOTSPOT
const char* WIFI_SSID  = "...";
const char* WIFI_PASS  = "...";
const char* SERVER_URL = "http://<IP>:5000";
#else
const char* WIFI_SSID  = "...";
const char* WIFI_PASS  = "...";
const char* SERVER_URL = "...";
#endif

// Must match the server
const char* API_KEY    = "...";
const uint16_t TRACKER_ID = 1;

Adafruit_SSD1306 display(128, 64, &Wire, -1);

uint8_t downlink[64];
int downlinkLen = 0;
int packetsReceived = 0;
int lastRssi = 0;
bool serverOk = false;
unsigned long lastPoll = 0;
unsigned long lastDraw = 0;

String toHex(const uint8_t* data, int len) {
  String s;
  char b[3];
  for (int i = 0; i < len; i++) {
    sprintf(b, "%02x", data[i]);
    s += b;
  }
  return s;
}

int fromHex(const String& hex, uint8_t* out, int maxLen) {
  int n = hex.length() / 2;
  if (n > maxLen) return 0;
  for (int i = 0; i < n; i++) {
    out[i] = strtol(hex.substring(2 * i, 2 * i + 2).c_str(), nullptr, 16);
  }
  return n;
}

// Get the command from the server reply
void readDownlink(const String& body) {
  downlinkLen = 0;
  int key = body.indexOf("\"downlink\"");
  if (key < 0) return;
  int i = body.indexOf(':', key) + 1;
  while (body[i] == ' ') i++;
  if (body[i] != '"') return;
  int end = body.indexOf('"', i + 1);
  downlinkLen = fromHex(body.substring(i + 1, end), downlink, sizeof(downlink));
}

// Forward a tracker packet to the server
void postUplink(const uint8_t* data, int len, int rssi) {
  HTTPClient http;
  http.begin(String(SERVER_URL) + "/api/uplink");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Api-Key", API_KEY);
  String json = "{\"raw\":\"" + toHex(data, len) + "\",\"rssi\":" + String(rssi) + "}";
  int code = http.POST(json);
  serverOk = code > 0;
  if (code == 200) readDownlink(http.getString());
  Serial.printf("Forwarded to server: HTTP %d\n", code);
  http.end();
}

// Ask the server for a pending command
void pollServer() {
  HTTPClient http;
  http.begin(String(SERVER_URL) + "/api/downlink?device=" + String(TRACKER_ID));
  http.addHeader("X-Api-Key", API_KEY);
  int code = http.GET();
  Serial.printf("Poll server: HTTP %d\n", code);
  serverOk = code == 200;
  if (code == 200) readDownlink(http.getString());
  http.end();
}

// Send the command to the tracker
void sendDownlink() {
  if (downlinkLen == 0) return;
  delay(150);  // let the tracker switch to receive
  LoRa.beginPacket();
  LoRa.write(downlink, downlinkLen);
  LoRa.endPacket();
  Serial.println("Sent command to tracker");
}

void drawStatus() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("BIKE GATEWAY");
  display.printf("WiFi:   %s\n", WiFi.status() == WL_CONNECTED ? "OK" : "--");
  display.printf("Server: %s\n", serverOk ? "OK" : "--");
  display.printf("Packets: %d\n", packetsReceived);
  display.printf("RSSI: %d dBm\n", lastRssi);
  display.printf("Command: %s\n", downlinkLen > 0 ? "pending" : "none");
  display.display();
}

void setup() {
  Serial.begin(115200);

  // OLED
  Wire.begin(21, 22);
  display.begin(SSD1306_SWITCHCAPVCC, 0x3C);

  // LoRa (same settings as the tracker)
  SPI.begin(5, 19, 27, 18);
  LoRa.setPins(18, 14, 26);
  if (!LoRa.begin(915E6)) {
    Serial.println("LoRa failed");
    while (true) delay(1000);
  }
  LoRa.setSpreadingFactor(9);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.setSyncWord(0x12);
  LoRa.setTxPower(17);
  LoRa.enableCrc();

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED && millis() < 15000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println(WiFi.status() == WL_CONNECTED ? " connected" : " failed");
}

void loop() {
  bool online = WiFi.status() == WL_CONNECTED;

  int size = LoRa.parsePacket();
  if (size > 0) {
    uint8_t packet[64];
    int len = 0;
    while (LoRa.available() && len < 64) packet[len++] = LoRa.read();
    lastRssi = LoRa.packetRssi();

    uint8_t type = packet[1];
    uint16_t device = packet[2] | (packet[3] << 8);
    Serial.printf("LoRa heard: %d bytes, type 0x%02X, device %u, RSSI %d\n", len, type, device, lastRssi);
    // Only forward packets from our tracker
    if (len >= 17 && type < 0x80 && device == TRACKER_ID) {
      packetsReceived++;
      Serial.printf("Packet from tracker, %d bytes, RSSI %d\n", len, lastRssi);
      sendDownlink();
      if (online) postUplink(packet, len, lastRssi);
    }
  }

  // Check for commands every 3 s
  if (online && millis() - lastPoll > 3000) {
    pollServer();
    lastPoll = millis();
  }

  if (millis() - lastDraw > 500) {
    drawStatus();
    lastDraw = millis();
  }
}
