#!/usr/bin/env python3
"""Robot commentator - talks about its environment on its own.

Behaviour:
  * Periodic (every INTERVAL s): speaks the EXACT readings -
    temperature, humidity, pressure, light.
  * On PIR movement (rising edge): immediately reacts like "Who is this?".

Publishes to `robot/say` (spoken by the brain/esp32-01) and to the esp32-01 OLED.
Optional camera: set CAM_URL -> moondream caption woven into the periodic comment.

Run on the RPi:  python3 commentator.py
Env: MQTT_HOST/USER/PASS, DEVICE_ID, SAY_TOPIC, OLED_TOPIC,
     OLLAMA_URL, LLM_MODEL (qwen2.5:1.5b), CAM_URL, VLM_MODEL, INTERVAL (60)
"""
import os
import re
import json
import time
import random
import base64

import requests
import paho.mqtt.client as mqtt

MQTT_HOST = os.environ.get("MQTT_HOST", "192.168.0.183")
MQTT_USER = os.environ.get("MQTT_USER", "wtsn")
MQTT_PASS = os.environ.get("MQTT_PASS", "")
DEVICE_ID = os.environ.get("DEVICE_ID", "esp32-01")
SAY_TOPIC = os.environ.get("SAY_TOPIC", "robot/say")
OLED_TOPIC = os.environ.get("OLED_TOPIC", f"tsn/cmd/{DEVICE_ID}/display")
OLLAMA_URL = os.environ.get("OLLAMA_URL", "http://localhost:11434")
LLM_MODEL = os.environ.get("LLM_MODEL", "qwen2.5:1.5b")
VLM_MODEL = os.environ.get("VLM_MODEL", "moondream")
CAM_URL = os.environ.get("CAM_URL", "")
INTERVAL = float(os.environ.get("INTERVAL", "60"))

SENSORS = {}
MOTION = {"flag": False, "last": 0}

MOTION_LINES = [
    "Who is this? I sense someone moving!",
    "Oh! Movement nearby — who's there?",
    "Hello? I just detected movement. Who is it?",
    "Someone's here! Who is this?",
]


def on_connect(c, u, flags, rc, props=None):
    c.subscribe("tsn/sensors", 0)


def on_message(c, u, msg):
    try:
        d = json.loads(msg.payload.decode("utf-8", "replace"))
    except Exception:
        return
    if d.get("id") != DEVICE_ID:
        return
    for s in d.get("sensors", []):
        sid = s.get("sensor_id")
        if sid is None:
            continue
        val = s.get("value")
        if sid == "pir1":
            cur = 1 if val else 0
            if cur == 1 and SENSORS.get("pir1", 0) == 0:
                MOTION["flag"] = True          # rising edge
            SENSORS["pir1"] = cur
        else:
            SENSORS[sid] = val


def cam_caption():
    if not CAM_URL:
        return ""
    try:
        r = requests.get(CAM_URL, timeout=5)
        r.raise_for_status()
        b64 = base64.b64encode(r.content).decode()
        r = requests.post(f"{OLLAMA_URL}/api/generate", timeout=120, json={
            "model": VLM_MODEL, "prompt": "Describe what you see in one short phrase.",
            "images": [b64], "stream": False})
        return r.json().get("response", "").strip()
    except Exception:
        return ""


def exact_readings():
    parts = []
    if SENSORS.get("temp1") is not None:
        parts.append(f"temperature {SENSORS['temp1']} degrees Celsius")
    if SENSORS.get("hum1") is not None:
        parts.append(f"humidity {SENSORS['hum1']} percent")
    if SENSORS.get("press1") is not None:
        parts.append(f"pressure {SENSORS['press1']} hectopascals")
    if SENSORS.get("light1") is not None:
        parts.append(f"light {SENSORS['light1']} lux")
    return parts


def periodic_comment():
    parts = exact_readings()
    if not parts:
        return "I do not have any sensor readings yet."
    lead = random.choice(["Here are my readings:", "Right now I measure:", "My sensors say:"])
    text = f"{lead} " + ", ".join(parts) + "."
    vision = cam_caption()
    if vision:
        text += f" And I can see: {vision}."
    return text


def motion_comment():
    vision = cam_caption()
    if vision:
        return f"Who is this? I detected movement — I can see {vision}."
    return random.choice(MOTION_LINES)


def two_lines(text, width=16):
    text = text.strip()
    if len(text) <= width:
        return text, ""
    words = text.split()
    l1 = ""
    while words and len((l1 + " " + words[0]).strip()) <= width:
        l1 = (l1 + " " + words.pop(0)).strip()
    return l1[:width], " ".join(words)[:width]


def speak(client, text):
    text = re.sub(r'^["\']|["\']$', "", text).strip()
    if not text:
        return
    print(f"[commentator] {text}")
    client.publish(SAY_TOPIC, text)
    l1, l2 = two_lines(text)
    client.publish(OLED_TOPIC, json.dumps({"line1": l1, "line2": l2}))


def main():
    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    except AttributeError:
        client = mqtt.Client()
    if MQTT_USER:
        client.username_pw_set(MQTT_USER, MQTT_PASS)
    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(MQTT_HOST, 1883, 60)
    client.loop_start()

    print(f"[commentator] up; LLM={LLM_MODEL}, cam={CAM_URL or 'none'}, every {INTERVAL}s")
    time.sleep(3)
    next_periodic = time.time() + INTERVAL
    while True:
        if MOTION["flag"]:
            MOTION["flag"] = False
            speak(client, motion_comment())
            next_periodic = time.time() + INTERVAL   # don't immediately double up
        now = time.time()
        if now >= next_periodic:
            speak(client, periodic_comment())
            next_periodic = now + INTERVAL
        time.sleep(0.5)


if __name__ == "__main__":
    main()
