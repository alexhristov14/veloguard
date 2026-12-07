import hashlib
import hmac
import json
import os
import struct
import threading
import time
from functools import wraps
from pathlib import Path

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from flask import Flask, Response, jsonify, request, send_file


def required_env(name):
    value = os.environ.get(name)
    if not value:
        raise SystemExit(f"Set the {name} environment variable")
    return value


try:
    HMAC_KEY = bytes.fromhex(required_env("HMAC_KEY"))
except ValueError:
    raise SystemExit("HMAC_KEY must be hex, e.g. 00112233445566778899aabbccddeeff")
try:
    ENC_KEY = bytes.fromhex(required_env("ENC_KEY"))  # AES key, separate from HMAC_KEY
except ValueError:
    raise SystemExit("ENC_KEY must be hex (32 characters)")
if len(ENC_KEY) != 16:
    raise SystemExit("ENC_KEY must be 16 bytes (32 hex characters)")
GATEWAY_API_KEY = required_env("GATEWAY_API_KEY")
DASHBOARD_USER = os.environ.get("DASHBOARD_USER", "admin")
DASHBOARD_PASSWORD = required_env("DASHBOARD_PASSWORD")

STATE_FILE = Path(__file__).with_name("state.json")
DASHBOARD_FILE = Path(__file__).with_name("dashboard.html")

# Theft rules
ALERTS_FOR_THEFT = 3  # alerts needed
ALERT_WINDOW_S = 60  # within this time
RSSI_DROP_DB = 20  # signal drop after motion
RECENT_MOTION_S = 120  # motion still counts for this long
OFFLINE_AFTER_S = 90  # silence before offline warning
LOW_BATTERY_MV = 3400
MAX_EVENTS = 50
MAX_ROUTE_POINTS = 500

# Packet: ver | type | device | counter | len | payload (AES-CTR) | hmac
# Encrypt-then-MAC: the HMAC covers the header + encrypted payload
HEADER = struct.Struct("<BBHIB")
PAYLOAD = struct.Struct("<BHiiBI")  # state, battery, lat, lon, sats, ack
MAC_LEN = 8
SIM_SATS = 255  # simulated position

MESSAGES = {0x01: "HEARTBEAT", 0x02: "ALERT", 0x03: "POSITION", 0x04: "STATE"}
COMMANDS = {
    "arm": 0x81,
    "disarm": 0x82,
    "set_distance": 0x83,
    "stolen_mode": 0x84,
    "normal_mode": 0x85,
}
STATES = {0: "DISARMED", 1: "ARMED", 2: "ALERT", 3: "STOLEN"}
LOCKED_STATES = ("ARMED", "ALERT", "STOLEN")

app = Flask(__name__)
lock = threading.Lock()
tracker = {
    "last_up": 0,
    "last_down": 0,
    "queue": [],
    "state": None,
    "position": None,
    "battery_mv": None,
    "last_seen": None,
    "rssi": None,
    "route": [],
    "events": [],
    "stolen": False,
    "offline": False,
    "alert_times": [],
    "parked_rssi": None,
    "low_battery_warned": False,
    "lock_distance": None,
}


# Replay counters
def load_counters():
    saved = {}
    try:
        saved = json.loads(STATE_FILE.read_text())
    except (FileNotFoundError, ValueError):
        pass
    tracker["last_up"] = saved.get("last_up", 0)
    # Time-based so it never goes backwards
    time_based = (int(time.time()) - 1_700_000_000) * 10
    tracker["last_down"] = max(saved.get("last_down", 0), time_based)


def save_counters():
    STATE_FILE.write_text(
        json.dumps({"last_up": tracker["last_up"], "last_down": tracker["last_down"]})
    )


# Packets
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


# AES-128-CTR, same call encrypts and decrypts.
# Nonce = direction (0 up, 1 down) | device | counter | 9 zero bytes
def aes_ctr(direction, device, counter, data):
    nonce = struct.pack("<BHI", direction, device, counter) + bytes(9)
    cipher = Cipher(algorithms.AES(ENC_KEY), modes.CTR(nonce)).encryptor()
    return cipher.update(data) + cipher.finalize()


def build(msg_type, device, counter, payload=b""):
    payload = aes_ctr(1, device, counter, payload)  # encrypt, then sign
    body = HEADER.pack(1, msg_type, device, counter, len(payload)) + payload
    return body + sign(body)


def next_downlink():
    return tracker["queue"][0]["raw"] if tracker["queue"] else None


# Commands that a new command replaces in the queue
REPLACES = {
    "arm": {"arm", "disarm"},
    "disarm": {"arm", "disarm", "stolen_mode", "normal_mode"},
    "stolen_mode": {"stolen_mode", "normal_mode", "disarm"},
    "normal_mode": {"normal_mode", "stolen_mode"},
    "set_distance": {"set_distance"},
}


def queue_command(name, payload=b"", device=1):
    tracker["queue"] = [c for c in tracker["queue"] if c["name"] not in REPLACES[name]]
    tracker["last_down"] += 1
    save_counters()
    raw = build(COMMANDS[name], device, tracker["last_down"], payload)
    tracker["queue"].append(
        {"counter": tracker["last_down"], "name": name, "raw": raw.hex()}
    )


# Events and theft detection
def add_event(level, text):
    tracker["events"].insert(0, {"t": time.time(), "level": level, "text": text})
    del tracker["events"][MAX_EVENTS:]
    print(f"[{level.upper()}] {text}")
    if level == "alert":
        notify_owner(text)


def notify_owner(text):
    # TODO: send a real notification
    print(f"*** OWNER NOTIFICATION: {text} ***")


def mark_stolen(reason, by_owner=False):
    if tracker["stolen"]:
        return
    tracker["stolen"] = True
    tracker["route"] = []
    if by_owner:
        add_event("alert", "Stolen mode turned on by the owner")
    else:
        add_event("alert", f"Bike declared STOLEN: {reason}")
        queue_command("stolen_mode")


def clear_theft(text):
    if tracker["stolen"] or tracker["alert_times"]:
        add_event("info", text)
    tracker.update(stolen=False, alert_times=[])


def check_offline(now):
    t = tracker
    if (
        t["last_seen"]
        and not t["offline"]
        and t["state"] in LOCKED_STATES
        and now - t["last_seen"] > OFFLINE_AFTER_S
    ):
        t["offline"] = True
        add_event(
            "alert",
            f"Tracker silent for {int(now - t['last_seen'])} s while locked "
            "(battery removed, out of range, or gateway down)",
        )


def decide(msg_type, now):
    t = tracker
    state = t["state"]

    if t["offline"]:
        t["offline"] = False
        add_event("info", "Tracker is back online")

    battery = t["battery_mv"]
    if battery and battery > 2500:  # ignore unmeasured battery
        if battery < LOW_BATTERY_MV and not t["low_battery_warned"]:
            t["low_battery_warned"] = True
            add_event("warning", f"Low battery: {battery / 1000:.2f} V")
        elif battery > LOW_BATTERY_MV + 100:
            t["low_battery_warned"] = False

    # Ignore old state while a command is pending
    pending = [c["name"] for c in t["queue"]]

    if state == "DISARMED":
        if "stolen_mode" not in pending:
            clear_theft("Owner disarmed the tracker, theft cleared")
            t["parked_rssi"] = None
        return

    if state == "STOLEN":
        if "disarm" not in pending and "normal_mode" not in pending:
            mark_stolen("", by_owner=True)
        return

    if t["parked_rssi"] is None and t["rssi"] is not None:
        t["parked_rssi"] = t["rssi"]
        add_event("info", f"Bike locked (gateway signal {t['rssi']} dBm)")

    if t["stolen"]:
        return

    if msg_type == 0x02:
        t["alert_times"] = [x for x in t["alert_times"] if now - x < ALERT_WINDOW_S] + [
            now
        ]
        count = len(t["alert_times"])
        add_event(
            "warning", f"Motion while locked ({count} in the last {ALERT_WINDOW_S} s)"
        )
        if count >= ALERTS_FOR_THEFT:
            mark_stolen(f"{count} motion alerts within {ALERT_WINDOW_S} s")
            return

    moved_recently = t["alert_times"] and now - t["alert_times"][-1] < RECENT_MOTION_S
    if (
        moved_recently
        and t["parked_rssi"] is not None
        and t["rssi"] is not None
        and t["rssi"] <= t["parked_rssi"] - RSSI_DROP_DB
    ):
        mark_stolen(
            f"signal dropped from {t['parked_rssi']} to {t['rssi']} dBm after motion "
            "(bike moving away from where it was parked)"
        )


# Auth
def gateway_ok():
    return same(request.headers.get("X-Api-Key"), GATEWAY_API_KEY)


def same(given, expected):
    return hmac.compare_digest((given or "").encode(), expected.encode())


def require_login(view):
    @wraps(view)
    def wrapper(*args, **kwargs):
        auth = request.authorization
        if not auth or not (
            same(auth.username, DASHBOARD_USER)
            and same(auth.password, DASHBOARD_PASSWORD)
        ):
            return Response(
                "Login required",
                401,
                {"WWW-Authenticate": 'Basic realm="Bike tracker"'},
            )
        return view(*args, **kwargs)

    return wrapper


# Gateway endpoints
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
    with lock:
        if counter <= tracker["last_up"]:
            return jsonify(error="replay"), 409
        now = time.time()
        tracker["last_up"] = counter
        save_counters()
        tracker["last_seen"] = now
        tracker["rssi"] = body.get("rssi")

        payload = aes_ctr(
            0, device, counter, payload
        )  # decrypt after HMAC + replay check
        if len(payload) == PAYLOAD.size:
            state, battery, lat, lon, sats, ack = PAYLOAD.unpack(payload)
            tracker["state"] = STATES.get(state)
            tracker["battery_mv"] = battery
            tracker["queue"] = [c for c in tracker["queue"] if c["counter"] > ack]
            if sats > 0:
                tracker["position"] = {
                    "lat": lat / 1e6,
                    "lon": lon / 1e6,
                    "simulated": sats == SIM_SATS,
                    "satellites": None if sats == SIM_SATS else sats,
                    "t": now,
                }

        decide(msg_type, now)

        pos = tracker["position"]
        if pos and (tracker["stolen"] or tracker["state"] == "STOLEN"):
            tracker["route"].append(pos)
            del tracker["route"][:-MAX_ROUTE_POINTS]

        where = ""
        if pos:
            where = f", pos {pos['lat']:.6f},{pos['lon']:.6f}" + (
                " (simulated)" if pos["simulated"] else ""
            )
        print(
            f"{MESSAGES.get(msg_type, msg_type)} from {device}, counter {counter}, "
            f"state {tracker['state']}, rssi {tracker['rssi']}{where}"
        )
        return jsonify(ok=True, downlink=next_downlink())


@app.get("/api/downlink")
def downlink():
    if not gateway_ok():
        return jsonify(error="unauthorized"), 401
    with lock:
        check_offline(time.time())
        return jsonify(downlink=next_downlink())


# Dashboard endpoints
@app.get("/")
@require_login
def dashboard():
    return send_file(DASHBOARD_FILE)


@app.post("/api/command")
@require_login
def command():
    body = request.get_json(silent=True) or {}
    name = body.get("command")
    if name not in COMMANDS:
        return jsonify(error="unknown command"), 400

    payload = b""
    if name == "set_distance":
        try:
            metres = int(body.get("value", 5))
        except (TypeError, ValueError):
            return jsonify(error="value must be a number"), 400
        if not 1 <= metres <= 50:
            return jsonify(error="distance must be 1-50 m"), 400
        payload = bytes([metres])

    with lock:
        queue_command(name, payload, int(body.get("device", 1)))
        if name == "set_distance":
            tracker["lock_distance"] = metres
        if name in ("disarm", "normal_mode"):
            clear_theft(f"Owner sent {name}, theft cleared")
        if name == "stolen_mode":
            mark_stolen("", by_owner=True)
        add_event(
            "info",
            f"Command queued: {name}"
            + (f" {metres} m" if name == "set_distance" else ""),
        )
        return jsonify(ok=True, queued=len(tracker["queue"]))


@app.get("/api/status")
@require_login
def status():
    with lock:
        now = time.time()
        check_offline(now)
        t = tracker
        return jsonify(
            state=t["state"],
            stolen=t["stolen"],
            offline=t["offline"],
            position=t["position"],
            route=t["route"],
            battery_mv=t["battery_mv"],
            rssi=t["rssi"],
            parked_rssi=t["parked_rssi"],
            last_seen=t["last_seen"],
            server_time=now,
            lock_distance=t["lock_distance"],
            pending_commands=[c["name"] for c in t["queue"]],
            events=t["events"],
        )


load_counters()

if __name__ == "__main__":
    app.run(host="0.0.0.0", port=5000)
