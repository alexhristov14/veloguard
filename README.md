# SOEN422 - Final Project - VeloGuard
## By Alexander Hristov

The bike tracker locks itself when the owner walks away and detects anyone moving the bike. It sounds an alarm and reports to a cloud dashboard over LoRa of all activities, whether it felt movement or when is the last time the owner was near. The owner's phone is the key: the bike only stays unlocked as long as the owner is x meters away, where x is 5 meters by default but it is adjustable by the owner over the dashboard.


#### System design, created with the help of Claude
```
 Phone (BLE fob)                                         Browser
      |  BLE signal strength                               |  HTTP + login
      v                                                    v
 +-----------+   LoRa 915 MHz    +-----------+  Wi-Fi/HTTP  +-------------+
 |  Tracker  | <---------------> |  Gateway  | <----------> |   Server    |
 | (on bike) |  signed+encrypted |  (relay)  |   API key    | (AWS/Flask) |
 +-----------+                   +-----------+              +-------------+
```

### Devices
1. Tracker

The tracker does all the work on the bike:
- Automatic lock (BLE): it scans for the owner's phone and estimates the distance from the signal strength (RSSI). It averages 5 readings and uses log-distance model to estimate how far away the phone is.
  - It locks when the phone is further than 5m (current default, 3 readings in a row) and the bike has been still for 3s
  - It unlocks when the phone is closer than 2m. The two thresholds are different so it doesn't keep switching back and forth

- Motion detection: the LSM303 accelerometer raising and INT1 (interrupt) on any movement. If the bike moves while locked and the owner is not nearby, the tracker raises and alert
- Servo lock: an HS-422 servo turns in 90deg to lock and 0deg to unlock (for the prototype)
- Buzzer:
  - fast beeping during an alert
  - slow alarm during stolen mode
  - 1 chirp when it locks and 2 when it unlocks

- OLED display: lock state, owner's estimated distance, RSSI, the lock distance, GPS and LoRa status
- GPS (NEO-6M): sends the real position when it has a fix. Without a fix, it sends a simulated position
- LoRa reporting:
  - a heartbeat every 30s (every 10 in stolen mode)
  - an immediate message when the state changes or there's an alert
  - after each message, it listens 2s for a command from the server

- Powered by an 18650 Li-ion cell

2. Gateway

The gateway is the bridge between the tracker and the server. The reason is that LoRa signals can go through large ranges in the kilometers and when it receives signals, it speaks to the cloud through WiFi:
- It receives LoRa packets from the tracker and forwards them with an HTTP POST. It adds the packet's signal strength and an X-Api-Key header
- It polls the server for pending commands (such as lock, unlock, change to stolen mode...) and transmits them back to the tracker through LoRa
- Holds no keys, it only reads the plain header (type, device ID, counter) to route packets. It can't read, forge or change the contents.
- OLED shows wifi status, server status, number of packets and last RSSI

3. Phone
The owner's phone advertises over BLE as a virtual peripheral, using the LightBlue app. It uses the name BIKE-FOB and service UUID B1CE. The tracker only needs to hear it; no pairing is required

4. Server
The server is the brain of the system:
- It verifies every packet (HMAC), rejects replays (counter), and decrypts the payload (AES)
- Theft decision. The bike is declared stolen when:
  - there are 3 motion alerts within 60 s, or
  - the gateway's signal drops by 20 dB or more after motion, which means the bike is moving away

  It also warns when the tracker goes silent for 90 s while locked, and when the battery drops below 3.4 V

- Command queue: arm, disarm, set the lock distance, stolen mode and normal mode. Commands are signed and encrypted, and stay queued until the tracker acknowledges them
- It records the route while the bike is stolen, and keeps an event log
- It saves its counters in state.json, so a restart never reuses a counter

5. Dashboard
The dashboard requires a login (HTTP Basic). It refreshes every 3 s and shows:
- the state (unlocked, locked, alert or stolen)
- the battery level and signal strength
- a map with the bike's position and its route while stolen (simulated positions are tagged SIMULATED)
- the event log
- buttons to send commands

---
LoRa packet layout:
```
```| ver(1) | type(1) | device(2) | counter(4) | len(1) | payload (AES-CTR) | HMAC(8) |```
```
