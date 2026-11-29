#!/usr/bin/env python3
"""Robot brain - SPEECH OUT (TTS) + LISTEN (STT/LLM reply).

* MQTT `robot/say` text -> TTS WAV -> HTTP-served -> `audio` command to esp32-01.
* HTTP POST `/stt` (WAV from the esp32-01 mic) -> transcribe (faster-whisper) ->
  local LLM (qwen2.5) reply -> published to `robot/say` -> spoken back.

Run on the RPi:
    pip install paho-mqtt requests faster-whisper
    python3 brain.py
Env: MQTT_*, DEVICE_ID, BRAIN_IP, HTTP_PORT, SAY_TOPIC,
     OLLAMA_URL, LLM_MODEL, WHISPER_MODEL (tiny/base/small)
"""
import os
import io
import json
import socket
import shutil
import tempfile
import threading
import subprocess
import http.server
import wave

import requests
import paho.mqtt.client as mqtt

MQTT_HOST = os.environ.get("MQTT_HOST", "192.168.0.183")
MQTT_USER = os.environ.get("MQTT_USER", "wtsn")
MQTT_PASS = os.environ.get("MQTT_PASS", "")
DEVICE_ID = os.environ.get("DEVICE_ID", "esp32-01")
HTTP_PORT = int(os.environ.get("HTTP_PORT", "8080"))
SAY_TOPIC = os.environ.get("SAY_TOPIC", "robot/say")
PIPER_MODEL = os.environ.get("PIPER_MODEL", "")
OLLAMA_URL = os.environ.get("OLLAMA_URL", "http://localhost:11434")
LLM_MODEL = os.environ.get("LLM_MODEL", "qwen2.5:1.5b")
WHISPER_MODEL = os.environ.get("WHISPER_MODEL", "tiny")

AUDIO_DIR = tempfile.mkdtemp(prefix="robot_audio_")
WAV_NAME = "tts.wav"
WAV_PATH = os.path.join(AUDIO_DIR, WAV_NAME)

CLIENT = None          # shared mqtt client (publish is thread-safe)
_WHISPER = None


def local_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((MQTT_HOST, 1883))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


BRAIN_IP = os.environ.get("BRAIN_IP") or local_ip()


def tts(text, out_path):
    if PIPER_MODEL and shutil.which("piper"):
        try:
            subprocess.run(["piper", "--model", PIPER_MODEL, "--output_file", out_path],
                           input=text.encode("utf-8"), check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            return True
        except (OSError, subprocess.CalledProcessError):
            pass
    for exe in ("espeak-ng", "espeak"):
        if shutil.which(exe):
            try:
                subprocess.run([exe, "-w", out_path, text], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                return True
            except (OSError, subprocess.CalledProcessError):
                continue
    return False


def stt(wav_bytes):
    global _WHISPER
    try:
        from faster_whisper import WhisperModel
    except Exception:
        print("[brain] faster-whisper not installed (pip install faster-whisper)")
        return ""
    if _WHISPER is None:
        _WHISPER = WhisperModel(WHISPER_MODEL, device="cpu", compute_type="int8")
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as f:
        f.write(wav_bytes)
        path = f.name
    try:
        segments, _ = _WHISPER.transcribe(path, beam_size=1, vad_filter=True)
        return " ".join(seg.text for seg in segments).strip()
    except Exception as e:
        print(f"[brain] stt error: {e}")
        return ""
    finally:
        try:
            os.unlink(path)
        except OSError:
            pass


def llm_reply(heard):
    try:
        r = requests.post(f"{OLLAMA_URL}/api/generate", timeout=60, json={
            "model": LLM_MODEL,
            "prompt": ("You are a small, friendly home robot. The person just said: "
                       f"\"{heard}\". Reply in ONE short spoken sentence (max 16 words)."),
            "stream": False, "options": {"num_predict": 40, "temperature": 0.7}})
        return r.json().get("response", "").strip()
    except Exception as e:
        print(f"[brain] llm error: {e}")
        return ""


def start_http_server():
    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **kw):
            super().__init__(*a, directory=AUDIO_DIR, **kw)

        def log_message(self, *a):
            pass

        def do_POST(self):
            if self.path.split("?")[0] != "/stt":
                self.send_error(404)
                return
            try:
                n = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                n = 0
            body = self.rfile.read(n) if n > 0 else b""
            try:
                import array
                tail = body[44:44 + ((len(body) - 44) & ~1)]
                a = array.array("h"); a.frombytes(tail)
                peak = max((abs(x) for x in a), default=0)
                print(f"[brain] /stt received {len(body)} bytes peak={peak}")
            except Exception:
                print(f"[brain] /stt received {len(body)} bytes")
            heard = stt(body)
            if heard:
                print(f"[brain] heard: {heard!r}")
                reply = llm_reply(heard)
                if reply and CLIENT:
                    CLIENT.publish(SAY_TOPIC, reply)
                    print(f"[brain] reply -> {reply!r}")
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b"ok")

    httpd = http.server.ThreadingHTTPServer(("", HTTP_PORT), Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()


def on_connect(client, userdata, flags, rc, properties=None):
    print(f"[brain] connected to {MQTT_HOST}:{rc}, subscribing {SAY_TOPIC}")
    client.subscribe(SAY_TOPIC, 0)


def on_message(client, userdata, msg):
    text = msg.payload.decode("utf-8", "replace").strip()
    if not text:
        return
    print(f"[brain] say: {text!r}")
    if not tts(text, WAV_PATH):
        print("[brain] no TTS (install espeak-ng or piper)")
        return
    url = f"http://{BRAIN_IP}:{HTTP_PORT}/{WAV_NAME}"
    client.publish(f"tsn/cmd/{DEVICE_ID}/audio", json.dumps({"url": url}))
    print(f"[brain] -> audio {url}")


def main():
    global CLIENT
    print(f"[brain] HTTP {BRAIN_IP}:{HTTP_PORT} serving {AUDIO_DIR}")
    start_http_server()

    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    except AttributeError:
        client = mqtt.Client()
    if MQTT_USER:
        client.username_pw_set(MQTT_USER, MQTT_PASS)
    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(MQTT_HOST, 1883, 60)
    CLIENT = client
    client.loop_forever()


if __name__ == "__main__":
    main()
