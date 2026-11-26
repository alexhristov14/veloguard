import hashlib
import hmac
import struct
import time

from flask import Flask, jsonify, request

HMAC_KEY = bytes.fromhex("00112233445566778899aabbccddeeff")
GATEWAY_API_KEY = "awimbawe"

HEADER = struct.Struct("<BBHIB")
PAYLOAD = struct.Struct("<BHiiBI")
MAC_LEN = 8

MESSAGES = {0x01: "HEARTBEAT", 0x02: "ALERT", 0x03: "POSITION", 0x04: "STATE"}
COMMANDS = {
    "arm": 0x81,
    "disarm": 0x82,
    "set_distance": 0x83,
    "stolen_mode": 0x84,
    "normal_mode": 0x85,
}
STATES = {0: "DISARMED", 1: "ARMED", 2: "ALERT", 3: "STOLEN"}

app = Flask(__name__)
tracker = {
    "last_up": 0,
    "last_down": 0,
    "queue": [],
    "state": None,
    "position": None,
    "battery_mv": None,
    "last_seen": None,
    "rssi": None,
}


def sign(data):
    return hmac.new(HMAC_KEY, data, hashlib.sha256).digest()[:MAC_LEN]


def parse(raw):
    if len(raw) < HEADER.size + MAC_LEN:
        return None
    version, msg_type, device, counter, length = HEADER.unpack_from(raw)
    if version != 1 or len(raw) != HEADER.size + length + MAC_LEN:
        return None
    if not hmac.compare_digest(sign(raw[:-MAC_LEN]), raw[-MAC_LEN:]):
        return None
    return msg_type, device, counter, raw[HEADER.size : -MAC_LEN]


def build(msg_type, device, counter, payload=b""):
    body = HEADER.pack(1, msg_type, device, counter, len(payload)) + payload
    return body + sign(body)


def next_downlink():
    return tracker["queue"][0]["raw"] if tracker["queue"] else None


def gateway_ok():
    return hmac.compare_digest(request.headers.get("X-Api-Key", ""), GATEWAY_API_KEY)


@app.post("/api/uplink")
def uplink():
    if not gateway_ok():
        return jsonify(error="unauthorized"), 401
    body = request.get_json(silent=True) or {}
    try:
        packet = parse(bytes.fromhex(body.get("raw", "")))
    except ValueError:
        packet = None
    if packet is None:
        return jsonify(error="bad packet"), 400

    msg_type, device, counter, payload = packet
    if counter <= tracker["last_up"]:
        return jsonify(error="replay"), 409
    tracker["last_up"] = counter
    tracker["last_seen"] = time.time()
    tracker["rssi"] = body.get("rssi")

    if len(payload) == PAYLOAD.size:
        state, battery, lat, lon, sats, ack = PAYLOAD.unpack(payload)
        tracker["state"] = STATES.get(state)
        tracker["battery_mv"] = battery
        if sats > 0:
            tracker["position"] = {"lat": lat / 1e6, "lon": lon / 1e6}
        tracker["queue"] = [c for c in tracker["queue"] if c["counter"] > ack]

    print(
        f"{MESSAGES.get(msg_type, msg_type)} from {device}, counter {counter}, "
        f"state {tracker['state']}, rssi {tracker['rssi']}"
    )
    return jsonify(ok=True, downlink=next_downlink())


@app.get("/api/downlink")
def downlink():
    if not gateway_ok():
        return jsonify(error="unauthorized"), 401
    return jsonify(downlink=next_downlink())


@app.post("/api/command")
def command():
    body = request.get_json(silent=True) or {}
    name = body.get("command")
    if name not in COMMANDS:
        return jsonify(error="unknown command"), 400
    payload = bytes([int(body.get("value", 8))]) if name == "set_distance" else b""
    tracker["last_down"] += 1
    raw = build(
        COMMANDS[name], int(body.get("device", 1)), tracker["last_down"], payload
    )
    tracker["queue"].append({"counter": tracker["last_down"], "raw": raw.hex()})
    return jsonify(ok=True, queued=len(tracker["queue"]))


@app.get("/api/status")
def status():
    return jsonify(
        {k: v for k, v in tracker.items() if k != "queue"}
        | {"pending_commands": len(tracker["queue"])}
    )


if __name__ == "__main__":
    app.run(host="0.0.0.0", port=5000)
