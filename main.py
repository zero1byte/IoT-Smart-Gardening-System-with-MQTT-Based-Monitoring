import asyncio, json, os, time
from collections import deque
from contextlib import asynccontextmanager
from typing import Any, Optional

import paho.mqtt.client as mqtt
from fastapi import FastAPI, Header, HTTPException, WebSocket, WebSocketDisconnect
from fastapi.middleware.cors import CORSMiddleware
from pydantic import BaseModel

MQTT_HOST = os.getenv("MQTT_HOST", "localhost")
MQTT_PORT = int(os.getenv("MQTT_PORT", "1883"))
MQTT_USER = os.getenv("MQTT_USER", "")
MQTT_PASS = os.getenv("MQTT_PASS", "")
DEFAULT_TOPICS = os.getenv("MQTT_TOPICS", "smartgarden/#").split(",")
API_KEY = os.getenv("API_KEY", "")            # protects publish/subscribe/alert endpoints
# Browsers allowed to call the API (comma separated). Use "*" only on a trusted LAN.
CORS_ORIGINS = os.getenv("CORS_ORIGINS", "*").split(",")

# Smart Garden v3 topics (must match the ESP32 sketch)
P = "smartgarden/"
GARDEN_KEYS = {
    "soil": P + "soil", "soil_state": P + "soilstate", "temperature": P + "temperature",
    "humidity": P + "humidity", "water_level": P + "waterlevel", "tank_status": P + "tankstatus",
    "garden": P + "garden", "alert": P + "buzzer", "device": P + "status",
}
ALERT_CMD_TOPIC = P + "buzzer/cmd"            # ESP32 stops the tank alert on "OFF"

state = {
    "latest": {}, "history": deque(maxlen=2000),
    "topics": set(DEFAULT_TOPICS), "connected": False,
    "started": time.time(), "count": 0,
}
clients: set[WebSocket] = set()
loop: asyncio.AbstractEventLoop = None

def decode(raw: bytes):
    try:
        return json.loads(raw)
    except Exception:
        return raw.decode(errors="replace")

# ---------- MQTT (runs in paho's thread) ----------
mq = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="smartgarden-backend")
if MQTT_USER:
    mq.username_pw_set(MQTT_USER, MQTT_PASS)
mq.reconnect_delay_set(min_delay=1, max_delay=30)

def on_connect(c, u, flags, rc, props):
    state["connected"] = (rc == 0)
    if rc == 0:
        for t in state["topics"]:
            c.subscribe(t)

def on_disconnect(c, u, flags, rc, props):
    state["connected"] = False

def on_message(c, u, msg):
    evt = {"topic": msg.topic, "payload": decode(msg.payload), "ts": time.time()}
    state["latest"][msg.topic] = evt
    state["history"].append(evt)
    state["count"] += 1
    asyncio.run_coroutine_threadsafe(broadcast({"type": "data", **evt}), loop)

mq.on_connect, mq.on_disconnect, mq.on_message = on_connect, on_disconnect, on_message

async def broadcast(msg: dict):
    dead = []
    for ws in list(clients):
        try:
            await ws.send_json(msg)
        except Exception:
            dead.append(ws)
    for ws in dead:
        clients.discard(ws)

@asynccontextmanager
async def lifespan(app: FastAPI):
    global loop
    loop = asyncio.get_running_loop()
    mq.connect_async(MQTT_HOST, MQTT_PORT, 60)
    mq.loop_start()
    yield
    mq.loop_stop()
    mq.disconnect()

app = FastAPI(title="Smart Garden Backend", lifespan=lifespan)
app.add_middleware(CORSMiddleware, allow_origins=CORS_ORIGINS, allow_methods=["*"], allow_headers=["*"])

def check_key(key: Optional[str]):
    if API_KEY and key != API_KEY:
        raise HTTPException(401, "Invalid or missing X-API-Key")

# ---------- REST ----------
@app.get("/health")
def health():
    return {
        "status": "ok" if state["connected"] else "degraded",
        "mqtt_connected": state["connected"],
        "uptime_s": round(time.time() - state["started"]),
        "ws_clients": len(clients),
        "messages_received": state["count"],
        "subscribed_topics": sorted(state["topics"]),
    }

@app.get("/api/garden")
def garden():
    """One summary object for the dashboard / other apps."""
    out = {}
    for key, topic in GARDEN_KEYS.items():
        e = state["latest"].get(topic)
        out[key] = {"value": e["payload"], "ts": e["ts"]} if e else None
    return out

@app.get("/api/latest")
def latest():
    return list(state["latest"].values())

@app.get("/api/history")
def history(topic: Optional[str] = None, limit: int = 100):
    items = [e for e in state["history"] if topic is None or e["topic"] == topic]
    return items[-max(1, min(limit, 1000)):]

@app.post("/api/alert/off")
def alert_off(x_api_key: Optional[str] = Header(None)):
    """Silence the tank-low alert (same as pressing OFF on the MQTT button). Not retained."""
    check_key(x_api_key)
    info = mq.publish(ALERT_CMD_TOPIC, "OFF", qos=0, retain=False)
    if info.rc != mqtt.MQTT_ERR_SUCCESS:
        raise HTTPException(502, f"MQTT publish failed (rc={info.rc})")
    return {"sent": "OFF", "topic": ALERT_CMD_TOPIC}

class PublishReq(BaseModel):
    topic: str
    payload: Any
    qos: int = 0
    retain: bool = False

@app.post("/api/publish")
def publish(req: PublishReq, x_api_key: Optional[str] = Header(None)):
    check_key(x_api_key)
    data = req.payload if isinstance(req.payload, str) else json.dumps(req.payload)
    info = mq.publish(req.topic, data, qos=req.qos, retain=req.retain)
    if info.rc != mqtt.MQTT_ERR_SUCCESS:
        raise HTTPException(502, f"MQTT publish failed (rc={info.rc})")
    return {"published": True, "topic": req.topic}

class TopicReq(BaseModel):
    topic: str

@app.post("/api/subscribe")
def subscribe(req: TopicReq, x_api_key: Optional[str] = Header(None)):
    check_key(x_api_key)
    state["topics"].add(req.topic)
    mq.subscribe(req.topic)
    return {"subscribed": req.topic}

@app.delete("/api/subscribe")
def unsubscribe(topic: str, x_api_key: Optional[str] = Header(None)):
    check_key(x_api_key)
    state["topics"].discard(topic)
    mq.unsubscribe(topic)
    return {"unsubscribed": topic}

# ---------- WebSocket ----------
@app.websocket("/ws")
async def ws_endpoint(ws: WebSocket):
    await ws.accept()
    clients.add(ws)
    await ws.send_json({"type": "snapshot", "items": list(state["latest"].values())})
    try:
        while True:
            await ws.receive_text()   # keeps the connection open; client may send pings
    except WebSocketDisconnect:
        pass
    finally:
        clients.discard(ws)
