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
CYD Desk Live Audio Announcer — Hourly Time, Live Weather & "Surprise Me" Bites

Streams spoken updates directly over LAN HTTP to the CYD Desk Command Deck's
zero-SD real-time speaker hook (`>cyd.play_url=http://...`), plus shows a
matching status notification card on the 320x240 display.

Rotating "Surprise Me" hourly segments (zero API keys, offline fallbacks):
  0. Wikipedia On This Day in History
  1. Dad Joke (icanhazdadjoke.com)
  2. Live Humans in Space / ISS Crew (open-notify.org)
  3. Random Fun Fact (uselessfacts.jsph.pl)
  4. Maker / Tech / Cyber Trivia
  5. Quote of the Hour (zenquotes.io)
  6. Desk Stretch / Hydration Micro-Nudge + Science Nugget

Usage:
  # Speak an immediate surprise update (time + 41007 weather + rotating segment)
  uv run --with pyserial --with edge-tts python tools/cyd_announcer.py --now --zip 41007

  # Run from Task Scheduler (respects 8 AM - 9 PM active hours cleanly)
  uv run --with pyserial --with edge-tts python tools/cyd_announcer.py --now --respect-hours --zip 41007
"""
from __future__ import annotations

import argparse
import datetime as dt
import http.server
import json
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
    "Hot water can sometimes freeze faster than cold water, a quirk known as the Mpemba effect.",
    "A single bolt of lightning heats the air around it to roughly five times hotter than the surface of the sun.",
]

FALLBACK_JOKES = [
    "Why do programmers prefer dark mode? Because light attracts bugs.",
    "Why did the microcontroller go to therapy? Too many unresolved interrupts.",
    "A SQL query walks into a bar, approaches two tables, and asks: mind if I join you?",
    "Why do Java developers wear glasses? Because they don't C sharp.",
    "There are only ten kinds of people in the world: those who understand binary, and those who don't.",
]

MAKER_CYBER_TRIVIA = [
    "The first computer bug was a real moth found trapped in a Harvard Mark Two relay in 1947.",
    "The ESP32 chip sitting on your desk runs over one hundred times faster than the Apollo 11 guidance computer.",
    "The very first webcam was invented at Cambridge University in 1991 just so researchers could check if the coffee pot was empty.",
    "The Noise protocol securing your Muse connection uses Curve 25519 and ChaCha20 Poly1305, the same modern crypto family used by WireGuard.",
    "Wi-Fi runs at 2.4 gigahertz because that band was originally reserved for industrial, scientific, and medical gear like microwave ovens.",
    "Ethernet was originally called Alto Aloha Network when Bob Metcalfe sketched it at Xerox PARC in 1973.",
    "GPS satellites have to adjust their clocks for Einstein's relativity every day, or navigation would drift by about six miles daily.",
    "A single standard SD card today can hold more data than every computer on Earth combined in 1965.",
]

WELLNESS_NUDGES = [
    "Quick desk check: drop your shoulders, unclench your jaw, and take a sip of water.",
    "Twenty twenty twenty check: look at something twenty feet away for twenty seconds to give your eyes a breather.",
    "Hydration ping: grab a sip of water and roll your wrists out before diving back in.",
    "Posture check: sit tall, stretch your neck side to side, and take one slow deep breath.",
]


def http_get_json(url: str, timeout: float = 6.0, extra_headers: dict[str, str] | None = None) -> dict | list | None:
    try:
        hdrs = {"User-Agent": "CYD-Desk-Command-Deck/1.0", "Accept": "application/json"}
        if extra_headers:
            hdrs.update(extra_headers)
        req = urllib.request.Request(url, headers=hdrs)
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8", errors="replace"))
    except Exception:
        return None


def resolve_zip(zip_code: str) -> tuple[float, float, str]:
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


def clean_speech_text(s: str) -> str:
    return (
        " ".join(s.split())
        .replace("\u2019", "'").replace("\u2018", "'")
        .replace("\u201c", '"').replace("\u201d", '"')
        .replace("\u2014", ", ").replace("\u2013", " to ")
    )


def fetch_fun_fact() -> str:
    d = http_get_json("https://uselessfacts.jsph.pl/api/v2/facts/random?language=en")
    if isinstance(d, dict) and d.get("text"):
        txt = clean_speech_text(str(d["text"]))
        if len(txt) <= 200:
            return f"Quick fun fact: {txt}"
    return f"Quick fun fact: {random.choice(FALLBACK_FACTS)}"


def fetch_dad_joke() -> str:
    d = http_get_json("https://icanhazdadjoke.com/")
    if isinstance(d, dict) and d.get("joke"):
        txt = clean_speech_text(str(d["joke"]))
        if len(txt) <= 190:
            return f"Here is a quick dad joke: {txt}"
    return f"Here is a quick dad joke: {random.choice(FALLBACK_JOKES)}"


def fetch_space_update() -> str:
    d = http_get_json("http://api.open-notify.org/astros.json", timeout=5.0)
    if isinstance(d, dict) and d.get("number") and isinstance(d.get("people"), list):
        num = int(d["number"])
        people = [p for p in d["people"] if p.get("name") and p.get("craft")]
        if people:
            sample = random.choice(people)
            return (
                f"Space check: there are currently {num} humans orbiting Earth right now, "
                f"including {sample['name']} aboard the {sample['craft']}."
            )
    return "Space check: the International Space Station is circling Earth at seventeen thousand five hundred miles per hour right now."


def fetch_on_this_day(now: dt.datetime) -> str:
    url = f"https://en.wikipedia.org/api/rest_v1/feed/onthisday/selected/{now.month:02d}/{now.day:02d}"
    d = http_get_json(url)
    if isinstance(d, dict) and d.get("selected"):
        candidates = [e for e in d["selected"] if e.get("year") and e.get("text") and len(e["text"]) <= 175]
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
        if len(q) <= 165:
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


def time_greeting(now: dt.datetime) -> str:
    if now.hour == 8:
        return "Good morning Ben!"
    if now.hour == 12:
        return "Happy noon!"
    if now.hour == 21:
        return "Winding down the evening."
    if now.hour < 12:
        return "Good morning."
    if now.hour < 17:
        return "Good afternoon."
    return "Good evening."


def pick_surprise_segment(now: dt.datetime) -> tuple[str, str]:
    """Rotates cleanly across 7 engaging categories using day-of-year + hour."""
    slot = (now.timetuple().tm_yday + now.hour) % 7
    if slot == 0:
        return ("HISTORY", fetch_on_this_day(now))
    if slot == 1:
        return ("DAD JOKE", fetch_dad_joke())
    if slot == 2:
        return ("SPACE", fetch_space_update())
    if slot == 3:
        return ("FUN FACT", fetch_fun_fact())
    if slot == 4:
        return ("TECH TRIVIA", f"Tech trivia: {random.choice(MAKER_CYBER_TRIVIA)}")
    if slot == 5:
        return ("QUOTE", fetch_quote())
    return ("DESK BREAK", random.choice(WELLNESS_NUDGES))


def build_announcement(zip_code: str, mode: str) -> tuple[str, str, str]:
    """Returns (spoken_text, card_title, card_body)."""
    now = dt.datetime.now()
    spoken_time = format_spoken_time(now)
    clock_str = now.strftime("%I:%M %p").lstrip("0")
    weather = fetch_weather(zip_code)

    parts: list[str] = []
    if mode in ("hourly", "time"):
        parts.append(f"{time_greeting(now)} It is {spoken_time}.")

    if weather and mode in ("hourly", "weather"):
        w_line = f"In {weather['place']}, it's {weather['temp_f']} degrees with {weather['cond']}."
        if abs(weather["feels_f"] - weather["temp_f"]) >= 4:
            w_line += f" Feels like {weather['feels_f']}."
        # Include full daily high/low in morning/noon/evening or explicit weather mode
        if (mode == "weather" or now.hour in (8, 12, 17, 21)) and weather["high_f"] is not None:
            w_line += f" Today's high is {weather['high_f']}, low {weather['low_f']}."
        if weather["rain_pct"] is not None and weather["rain_pct"] >= 30:
            w_line += f" Precipitation chance is {weather['rain_pct']} percent."
        parts.append(w_line)

    tag = "UPDATE"
    if mode == "fact":
        tag, seg = "FUN FACT", fetch_fun_fact()
        parts.append(seg)
    elif mode == "joke":
        tag, seg = "DAD JOKE", fetch_dad_joke()
        parts.append(seg)
    elif mode == "space":
        tag, seg = "SPACE", fetch_space_update()
        parts.append(seg)
    elif mode == "history":
        tag, seg = "HISTORY", fetch_on_this_day(now)
        parts.append(seg)
    elif mode == "quote":
        tag, seg = "QUOTE", fetch_quote()
        parts.append(seg)
    elif mode == "hourly":
        tag, seg = pick_surprise_segment(now)
        parts.append(seg)

    spoken = " ".join(parts)
    if weather:
        title = f"{clock_str} | {weather['temp_f']}F | {tag}"
        body = f"{weather['cond'].title()} ({zip_code}) | Hi {weather['high_f']}F Lo {weather['low_f']}F | Wind {weather['wind_mph']}mph"
    else:
        title = f"{clock_str} | {tag}"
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

        class EphemeralHTTPServer(http.server.ThreadingHTTPServer):
            allow_reuse_address = False
            daemon_threads = True

        httpd = EphemeralHTTPServer(("0.0.0.0", http_port), LiveWavHandler)
        actual_port = httpd.server_address[1]

        def _serve() -> None:
            try:
                httpd.serve_forever(poll_interval=0.2)
            except (OSError, ValueError):
                pass

        srv_thread = threading.Thread(target=_serve, daemon=True)
        srv_thread.start()

        url = f"http://{lan_ip}:{actual_port}/announce.wav"
        print(f"[LAN] Streaming live at {url}")

        try:
            import cyd_cli
            with cyd_cli.open_port(port or "COM3") as ser:
                if show_card:
                    cyd_cli.send_cmd(ser, f"cyd.notify={card_title} - {card_body}", timeout_s=2.0)
                resp = cyd_cli.send_cmd(ser, f"cyd.play_url={url}", timeout_s=3.0)
                print("[CYD]", resp[0] if resp else "(no ack)")
                if not stream_started.wait(timeout=12.0):
                    print("WARN: CYD did not connect to LAN HTTP stream within 12s", file=sys.stderr)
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

    ap = argparse.ArgumentParser(description="CYD Desk Live Audio Announcer (Time, Weather & Surprise Me)")
    ap.add_argument("--zip", default="41007", help="US ZIP code for live weather (default: 41007)")
    ap.add_argument("--port", default="COM3", help="CYD USB serial port (default: COM3)")
    ap.add_argument("--cyd-ip", default="192.168.50.128", help="CYD LAN IP (used to pick host NIC)")
    ap.add_argument("--http-port", type=int, default=0, help="Temporary LAN HTTP port (default: 0 = auto free ephemeral port)")
    ap.add_argument("--voice", default="en-US-AvaNeural", help="TTS voice (default: en-US-AvaNeural)")
    ap.add_argument("--rate", default="-7%", help="edge-tts speaking rate (default: -7%%)")
    ap.add_argument("--kokoro-url", default=None, help="Optional Kokoro OpenAI-compatible /v1/audio/speech URL")
    ap.add_argument("--mode", choices=["hourly", "weather", "time", "fact", "joke", "space", "history", "quote"], default="hourly")
    ap.add_argument("--no-card", action="store_true", help="Speak only without switching screen to notification card")
    ap.add_argument("--now", action="store_true", help="Speak one update immediately and exit")
    ap.add_argument("--respect-hours", action="store_true", help="Exit quietly without speaking if outside start-hour..end-hour")
    ap.add_argument("--daemon", action="store_true", help="Run continuously and speak on the top of each active hour")
    ap.add_argument("--start-hour", type=int, default=8, help="Active hours start (24h, default: 8 = 8 AM)")
    ap.add_argument("--end-hour", type=int, default=21, help="Active hours end (24h, default: 21 = 9 PM)")
    args = ap.parse_args()

    sys.path.insert(0, str(Path(__file__).resolve().parent))

    if args.now or not args.daemon:
        now = dt.datetime.now()
        if args.respect_hours and not (args.start_hour <= now.hour <= args.end_hour):
            print(f"[QUIET] Skipping announcement at {now.strftime('%H:%M')} (active {args.start_hour:02d}:00-{args.end_hour:02d}:00).")
            return 0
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
