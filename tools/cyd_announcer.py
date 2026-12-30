#!/usr/bin/env python3
# Copyright (c) 2026 Ben Moore (MSSecCSA)
# Built on Meta's Muse Gadget SDK (https://github.com/facebookincubator/muse-gadget-sdk).
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""
CYD Desk Live Audio Announcer — Hourly Time, Live Weather & Fun Bites

Streams spoken updates directly over LAN HTTP to the CYD Desk Command Deck's
zero-SD real-time speaker hook (`>cyd.play_url=http://...` or MQTT `audio/set`),
plus shows a matching status notification card on the 320x240 display.

Features:
  - Top-of-the-hour time announcement
  - Live current temp, feels-like, conditions & daily high/low via Open-Meteo (free, no key)
  - Rotating interesting bites: Wikipedia On-This-Day in History, Random Fun Facts, Quotes
  - Dialed-in de-essed vocal EQ for the Waveshare 2030 cavity speaker via ffmpeg
  - Supports free edge-tts (default: en-US-AvaNeural @ -7% rate) OR a local Kokoro OpenAI-compat URL
  - Quiet-hours guard (default active: 08:00 - 21:00)

Usage:
  # Speak an immediate full update (time + 41007 weather + fun bite)
  uv run --with pyserial --with edge-tts python tools/cyd_announcer.py --now

  # Run continuously, announcing on the top of every hour during active hours
  uv run --with pyserial --with edge-tts python tools/cyd_announcer.py --daemon

  # Use a local Kokoro TTS server (OpenAI-compatible /v1/audio/speech)
  uv run --with pyserial python tools/cyd_announcer.py --now --kokoro-url http://192.168.50.217:8880/v1/audio/speech --voice af_heart
"""
from __future__ import annotations

import argparse
import datetime as dt
import http.server
import json
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from pathlib import Path

# Waveshare 2030 cavity speaker de-essed presence EQ (tuned on real hardware)
SPEAKER_EQ_FILTER = (
    "highpass=f=240,"
    "equalizer=f=950:t=q:w=1.1:g=-5,"
    "equalizer=f=1800:t=q:w=1.4:g=-2,"
    "equalizer=f=3200:t=q:w=1.2:g=5.5,"
    "deesser=i=0.45:m=0.5:f=0.5:s=o,"
    "equalizer=f=6000:t=q:w=1.5:g=-3,"
    "lowpass=f=6200,"
    "acompressor=threshold=-16dB:ratio=3:attack=5:release=60:makeup=3.5,"
    "alimiter=limit=0.88"
)

WMO_CODES = {
    0: "clear skies",
    1: "mostly clear skies",
    2: "partly cloudy skies",
    3: "overcast skies",
    45: "fog",
    48: "freezing fog",
    51: "light drizzle",
    53: "drizzle",
    55: "heavy drizzle",
    56: "freezing drizzle",
    57: "heavy freezing drizzle",
    61: "light rain",
    63: "rain",
    65: "heavy rain",
    66: "freezing rain",
    67: "heavy freezing rain",
    71: "light snow",
    73: "snow",
    75: "heavy snow",
    77: "snow grains",
    80: "light rain showers",
    81: "rain showers",
    82: "heavy rain showers",
    85: "light snow showers",
    86: "heavy snow showers",
    95: "thunderstorms",
    96: "thunderstorms with hail",
    99: "severe thunderstorms with hail",
}

FALLBACK_FACTS = [
    "Octopuses have three hearts, nine brains, and blue copper-based blood.",
    "Honey never spoils; archaeologists have found edible pots of honey over three thousand years old.",
    "A day on Venus is longer than a year on Venus.",
    "Bananas are berries, while strawberries technically are not.",
    "The first computer bug was an actual moth found inside a Harvard Mark Two relay in 1947.",
    "The ESP32 chip on your desk runs faster than the guidance computers of the Apollo missions by over one hundred times.",
]


def http_get_json(url: str, timeout: float = 6.0) -> dict | list | None:
    try:
        req = urllib.request.Request(url, headers={"User-Agent": "CYD-Desk-Command-Deck/1.0"})
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8", errors="replace"))
    except Exception:
        return None


def resolve_zip(zip_code: str) -> tuple[float, float, str]:
    # Fast built-in default for 41007 (California, KY) + live lookup for any other US ZIP
    if zip_code == "41007":
        return (38.9181, -84.2627, "California, Kentucky")
    data = http_get_json(f"https://api.zippopotam.us/us/{urllib.parse.quote(zip_code)}")
    if isinstance(data, dict) and data.get("places"):
        p = data["places"][0]
        return (
            float(p["latitude"]),
            float(p["longitude"]),
            f"{p.get('place name', zip_code)}, {p.get('state', '')}".strip(", "),
        )
    return (38.9181, -84.2627, f"ZIP {zip_code}")


def fetch_weather(zip_code: str) -> dict | None:
    lat, lon, place = resolve_zip(zip_code)
    url = (
        f"https://api.open-meteo.com/v1/forecast?"
        f"latitude={lat:.4f}&longitude={lon:.4f}"
        f"&current=temperature_2m,apparent_temperature,weather_code,wind_speed_10m,relative_humidity_2m"
        f"&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max"
        f"&temperature_unit=fahrenheit&wind_speed_unit=mph&timezone=auto&forecast_days=1"
    )
    data = http_get_json(url)
    if not isinstance(data, dict) or "current" not in data:
        return None
    cur = data["current"]
    daily = data.get("daily", {})
    code = int(cur.get("weather_code", 0))
    return {
        "place": place,
        "zip": zip_code,
        "temp_f": round(float(cur.get("temperature_2m", 0))),
        "feels_f": round(float(cur.get("apparent_temperature", 0))),
        "wind_mph": round(float(cur.get("wind_speed_10m", 0))),
        "humidity": round(float(cur.get("relative_humidity_2m", 0))),
        "cond": WMO_CODES.get(code, "fair conditions"),
        "high_f": round(float(daily["temperature_2m_max"][0])) if daily.get("temperature_2m_max") else None,
        "low_f": round(float(daily["temperature_2m_min"][0])) if daily.get("temperature_2m_min") else None,
        "rain_pct": round(float(daily["precipitation_probability_max"][0])) if daily.get("precipitation_probability_max") else None,
    }


def fetch_fun_fact() -> str:
    d = http_get_json("https://uselessfacts.jsph.pl/api/v2/facts/random?language=en")
    if isinstance(d, dict) and d.get("text"):
        txt = " ".join(str(d["text"]).split())
        if len(txt) <= 210:
            return f"Quick fun fact: {txt}"
    return f"Quick fun fact: {random.choice(FALLBACK_FACTS)}"


def fetch_on_this_day(now: dt.datetime) -> str:
    url = f"https://en.wikipedia.org/api/rest_v1/feed/onthisday/selected/{now.month:02d}/{now.day:02d}"
    d = http_get_json(url)
    if isinstance(d, dict) and d.get("selected"):
        candidates = [e for e in d["selected"] if e.get("year") and e.get("text") and len(e["text"]) <= 180]
        if candidates:
            pick = random.choice(candidates)
            txt = " ".join(str(pick["text"]).split())
            return f"On this day in {pick['year']}: {txt}"
    return fetch_fun_fact()


def fetch_quote() -> str:
    d = http_get_json("https://zenquotes.io/api/random")
    if isinstance(d, list) and d and isinstance(d[0], dict) and d[0].get("q"):
        q = " ".join(str(d[0]["q"]).split())
        a = str(d[0].get("a", "")).strip()
        if len(q) <= 170:
            return f"Thought for the hour, from {a}: {q}" if a else f"Thought for the hour: {q}"
    return fetch_fun_fact()


def format_spoken_time(now: dt.datetime) -> str:
    hour12 = now.hour % 12 or 12
    ampm = "A M" if now.hour < 12 else "P M"
    if now.minute == 0:
        return f"{hour12} o'clock {ampm}"
    if now.minute < 10:
        return f"{hour12} oh {now.minute} {ampm}"
    return f"{hour12} {now.minute} {ampm}"


def build_announcement(zip_code: str, mode: str) -> tuple[str, str, str]:
    """Returns (spoken_text, card_title, card_body)."""
    now = dt.datetime.now()
    spoken_time = format_spoken_time(now)
    clock_str = now.strftime("%I:%M %p").lstrip("0")
    weather = fetch_weather(zip_code)

    parts: list[str] = []
    if mode in ("hourly", "time"):
        parts.append(f"It is {spoken_time}.")

    if weather and mode in ("hourly", "weather"):
        w_line = f"In {weather['place']}, it's currently {weather['temp_f']} degrees with {weather['cond']}."
        if abs(weather["feels_f"] - weather["temp_f"]) >= 4:
            w_line += f" Feels like {weather['feels_f']}."
        if weather["high_f"] is not None and weather["low_f"] is not None:
            w_line += f" Today's high is {weather['high_f']}, with a low of {weather['low_f']}."
        if weather["rain_pct"] is not None and weather["rain_pct"] >= 30:
            w_line += f" There is a {weather['rain_pct']} percent chance of precipitation."
        parts.append(w_line)

    # Rotate fun/interesting segments cleanly by hour (or explicit mode)
    if mode == "fact":
        parts.append(fetch_fun_fact())
    elif mode == "history":
        parts.append(fetch_on_this_day(now))
    elif mode == "quote":
        parts.append(fetch_quote())
    elif mode == "hourly":
        slot = now.hour % 3
        if slot == 0:
            parts.append(fetch_on_this_day(now))
        elif slot == 1:
            parts.append(fetch_fun_fact())
        else:
            parts.append(fetch_quote())

    spoken = " ".join(parts)
    if weather:
        title = f"{clock_str} | {weather['temp_f']}F ({zip_code})"
        body = f"{weather['cond'].title()} | Hi {weather['high_f']}F Lo {weather['low_f']}F | Wind {weather['wind_mph']} mph"
    else:
        title = f"DESK UPDATE {clock_str}"
        body = spoken[:120]
    return spoken, title, body


def get_lan_ip(target_ip: str) -> str:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((target_ip, 80))
        return s.getsockname()[0]
    finally:
        s.close()


def synthesize_raw_audio(text: str, out_media: Path, voice: str, rate: str, kokoro_url: str | None) -> None:
    if kokoro_url:
        payload = json.dumps({
            "model": "kokoro",
            "input": text,
            "voice": voice,
            "response_format": "wav",
            "speed": 0.93,
        }).encode("utf-8")
        req = urllib.request.Request(
            kokoro_url,
            data=payload,
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=20.0) as r:
            out_media.write_bytes(r.read())
        return

    # Use edge-tts (installed in current uv env or via python -m edge_tts)
    cmd = [
        sys.executable, "-m", "edge_tts",
        "--voice", voice,
        f"--rate={rate}",
        "--text", text,
        "--write-media", str(out_media),
    ]
    subprocess.run(cmd, check=True)


def stream_to_cyd(
    spoken_text: str,
    card_title: str,
    card_body: str,
    *,
    cyd_ip: str,
    port: str | None,
    voice: str,
    rate: str,
    kokoro_url: str | None,
    http_port: int,
    show_card: bool,
) -> bool:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        print("ERROR: ffmpeg not found on PATH.", file=sys.stderr)
        return False

    with tempfile.TemporaryDirectory(prefix="cyd_tts_") as td:
        raw_media = Path(td) / ("tts.wav" if kokoro_url else "tts.mp3")
        print(f"[TTS] Synthesizing ({'Kokoro' if kokoro_url else voice}): {spoken_text}")
        synthesize_raw_audio(spoken_text, raw_media, voice, rate, kokoro_url)

        lan_ip = get_lan_ip(cyd_ip)
        stream_done = threading.Event()
        stream_started = threading.Event()

        class LiveWavHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                stream_started.set()
                self.send_response(200)
                self.send_header("Content-Type", "audio/wav")
                self.send_header("Connection", "close")
                self.end_headers()
                cmd = [
                    ffmpeg, "-v", "error", "-i", str(raw_media),
                    "-ac", "1", "-ar", "16000",
                    "-af", SPEAKER_EQ_FILTER,
                    "-f", "wav", "-c:a", "pcm_u8", "pipe:1",
                ]
                proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
                try:
                    while True:
                        chunk = proc.stdout.read(2048)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    pass
                finally:
                    proc.wait()
                    stream_done.set()

        httpd = http.server.HTTPServer(("0.0.0.0", http_port), LiveWavHandler)
        srv_thread = threading.Thread(target=httpd.serve_forever, daemon=True)
        srv_thread.start()

        url = f"http://{lan_ip}:{http_port}/announce.wav"
        print(f"[LAN] Streaming live at {url}")

        try:
            import cyd_cli  # local sibling in tools/
            with cyd_cli.open_port(port or "COM3") as ser:
                if show_card:
                    cyd_cli.send_cmd(ser, f"cyd.notify={card_title} - {card_body}", timeout_s=2.0)
                resp = cyd_cli.send_cmd(ser, f"cyd.play_url={url}", timeout_s=3.0)
                print("[CYD]", resp[0] if resp else "(no ack)")
                if not stream_started.wait(timeout=8.0):
                    print("WARN: CYD did not connect to LAN HTTP stream within 8s", file=sys.stderr)
                    return False
                stream_done.wait(timeout=45.0)
                print("[LAN] Stream completed cleanly!")
                return True
        finally:
            httpd.shutdown()
            httpd.server_close()


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(line_buffering=True)

    ap = argparse.ArgumentParser(description="CYD Desk Live Audio Announcer (Time, Weather & Trivia)")
    ap.add_argument("--zip", default="41007", help="US ZIP code for live weather (default: 41007)")
    ap.add_argument("--port", default="COM3", help="CYD USB serial port (default: COM3)")
    ap.add_argument("--cyd-ip", default="192.168.50.128", help="CYD LAN IP (used to pick host NIC)")
    ap.add_argument("--http-port", type=int, default=18770, help="Temporary LAN HTTP port (default: 18770)")
    ap.add_argument("--voice", default="en-US-AvaNeural", help="TTS voice (default: en-US-AvaNeural)")
    ap.add_argument("--rate", default="-7%", help="edge-tts speaking rate (default: -7%%)")
    ap.add_argument("--kokoro-url", default=None, help="Optional Kokoro OpenAI-compatible /v1/audio/speech URL")
    ap.add_argument("--mode", choices=["hourly", "weather", "time", "fact", "history", "quote"], default="hourly")
    ap.add_argument("--no-card", action="store_true", help="Speak only without switching screen to notification card")
    ap.add_argument("--now", action="store_true", help="Speak one update immediately and exit")
    ap.add_argument("--daemon", action="store_true", help="Run continuously and speak on the top of each active hour")
    ap.add_argument("--start-hour", type=int, default=8, help="Active hours start (24h, default: 8 = 8 AM)")
    ap.add_argument("--end-hour", type=int, default=21, help="Active hours end (24h, default: 21 = 9 PM)")
    args = ap.parse_args()

    # Ensure sibling tools/cyd_cli.py is importable
    sys.path.insert(0, str(Path(__file__).resolve().parent))

    if args.now or not args.daemon:
        spoken, title, body = build_announcement(args.zip, args.mode)
        ok = stream_to_cyd(
            spoken, title, body,
            cyd_ip=args.cyd_ip,
            port=args.port,
            voice=args.voice,
            rate=args.rate,
            kokoro_url=args.kokoro_url,
            http_port=args.http_port,
            show_card=not args.no_card,
        )
        return 0 if ok else 1

    print(f"CYD Hourly Announcer running (ZIP={args.zip}, active {args.start_hour:02d}:00-{args.end_hour:02d}:00)...")
    last_hour = -1
    while True:
        now = dt.datetime.now()
        if args.start_hour <= now.hour <= args.end_hour and now.minute == 0 and now.hour != last_hour:
            last_hour = now.hour
            try:
                spoken, title, body = build_announcement(args.zip, "hourly")
                stream_to_cyd(
                    spoken, title, body,
                    cyd_ip=args.cyd_ip,
                    port=args.port,
                    voice=args.voice,
                    rate=args.rate,
                    kokoro_url=args.kokoro_url,
                    http_port=args.http_port,
                    show_card=not args.no_card,
                )
            except Exception as e:
                print(f"[ERR] Hourly announcement failed: {e}", file=sys.stderr)
        time.sleep(10)


if __name__ == "__main__":
    raise SystemExit(main())
