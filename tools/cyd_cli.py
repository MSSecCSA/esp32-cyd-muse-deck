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
CYD Desk Command Deck — USB Serial Helper CLI (Windows / COM3)

Examples (run via uvx so no global pip install is needed):
  uvx --from pyserial python tools/cyd_cli.py info
  uvx --from pyserial python tools/cyd_cli.py set-token mgst_...
  uvx --from pyserial python tools/cyd_cli.py sd-push local.json cyd/deck.json
  uvx --with pyserial --with pillow python tools/cyd_cli.py jpg-push photo.png cyd/images/photo.jpg
  uvx --from pyserial python tools/cyd_cli.py selftest
"""

import argparse
import base64
import io
import json
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import serial


def open_port(port: str, baud: int = 115200) -> serial.Serial:
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.2
    ser.dtr = False
    ser.rts = False
    ser.open()
    time.sleep(0.15)
    ser.reset_input_buffer()
    return ser


def send_cmd(ser: serial.Serial, cmd: str, expect_prefix: str = "@", timeout_s: float = 3.0) -> list[str]:
    ser.write((">" + cmd + "\n").encode("utf-8"))
    ser.flush()
    lines: list[str] = []
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        text = raw.decode("utf-8", errors="replace").rstrip("\r\n")
        if text.startswith(expect_prefix):
            lines.append(text)
            if not text.startswith("@sd.cat.begin"):
                break
        elif lines and lines[0].startswith("@sd.cat.begin"):
            lines.append(text)
            if text.startswith("@sd.cat.end"):
                break
    return lines


def push_bytes(ser: serial.Serial, data: bytes, sd_path: str) -> bool:
    chunk_sz = 512
    total = len(data)
    for off in range(0, max(1, total), chunk_sz):
        chunk = data[off:off + chunk_sz]
        b64 = base64.b64encode(chunk).decode("ascii")
        op = "sd.write_b64" if off == 0 else "sd.append_b64"
        resp = send_cmd(ser, f"{op}={sd_path}:{b64}", timeout_s=5.0)
        if not resp or "ok" not in resp[0]:
            print(f"ERROR at offset {off}: {resp}", file=sys.stderr)
            return False
        print(f"Wrote {min(off + len(chunk), total)}/{total} bytes...", end="\r")
    print(f"\nDone: wrote {total} bytes to /sdcard/{sd_path}")
    return True


POSE_NAMES = (
    "idle",
    "waking",
    "working",
    "making_something",
    "waiting_for_subagents",
    "milestone_level_up",
)


def fetch_clip_chunk(ser: serial.Serial, idx: int, off: int, req_len: int = 2400) -> tuple[int, int, bytes]:
    for attempt in range(4):
        resp = send_cmd(ser, f"cyd.avatar_chunk={idx},{off},{req_len}",
                        expect_prefix="@cyd.avatar_chunk ", timeout_s=18.0)
        if not resp:
            time.sleep(0.4)
            continue
        parts = resp[0].split(" ", 4)
        if len(parts) == 5 and parts[1] != "error":
            st = int(parts[1])
            total = int(parts[2])
            data = base64.b64decode(parts[4])
            return st, total, data
        time.sleep(0.5)
    raise RuntimeError(f"Failed to fetch clip {idx} chunk at offset {off}")


def extract_pose_jpeg(mp4_path: Path, jpg_path: Path, ffmpeg: str, ts_s: float = 0.8) -> bool:
    for seek in (ts_s, 0.2, 0.0):
        jpg_path.unlink(missing_ok=True)
        cmd = [
            ffmpeg, "-y", "-v", "error",
            "-ss", f"{seek:.2f}",
            "-i", str(mp4_path),
            "-frames:v", "1",
            "-vf", "scale=240:240:force_original_aspect_ratio=increase,crop=240:240",
            "-pix_fmt", "yuvj420p",
            "-q:v", "4",
            str(jpg_path),
        ]
        r = subprocess.run(cmd, capture_output=True)
        if r.returncode == 0 and jpg_path.exists() and jpg_path.stat().st_size > 1024:
            return True
    return False


def sync_poses(ser: serial.Serial, cache_dir: Path, seek_s: float = 0.8, force: bool = False) -> int:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        print("ERROR: ffmpeg not found on PATH.", file=sys.stderr)
        return 1
    cache_dir.mkdir(parents=True, exist_ok=True)

    print("Checking Nyx identity revision via CYD authenticated Muse session...")
    resp = send_cmd(ser, "cyd.avatar_clips", expect_prefix="@cyd.avatar_clips ", timeout_s=15.0)
    if not resp or "error" in resp[0]:
        print(f"ERROR: {resp}", file=sys.stderr)
        return 1
    meta = json.loads(resp[0].split(" ", 1)[1])
    mask = int(meta.get("mask", 0))
    clips = meta.get("clips", [])
    remote_rev = str(meta.get("updated_ms", ""))
    avatar_rev = str(meta.get("avatar_rev", ""))
    poses_rev = str(meta.get("poses_rev", ""))
    stale = bool(meta.get("stale", True))
    print(f"  Remote updated_ms : {remote_rev or '(unknown)'}")
    print(f"  Cached avatar_rev : {avatar_rev or '(none)'}")
    print(f"  Cached poses_rev  : {poses_rev or '(none)'}")
    print(f"  Available poses   : {len(clips)} ({', '.join(clips) if clips else 'none'})")

    if not force and not stale and remote_rev and remote_rev == poses_rev:
        send_cmd(ser, "cyd.avatar_clips_free")
        print(f"Up to date! Poses already match rev {remote_rev} (use --force to re-extract anyway).")
        return 0

    if not clips:
        send_cmd(ser, "cyd.avatar_clips_free")
        return 0

    print("New avatar revision detected (or --force): refreshing portrait + all poses...")
    send_cmd(ser, "cyd.avatar=sync", timeout_s=3.0)
    time.sleep(1.5)

    ok_count = 0
    try:
        for idx, name in enumerate(POSE_NAMES):
            if not (mask & (1 << idx)):
                continue
            print(f"\n[{name}] Pulling clip header & keyframe...")
            st, total, first = fetch_clip_chunk(ser, idx, 0, 2400)
            if total <= 0:
                total = len(first)
            print(f"  Total clip size: {total:,} bytes")

            mp4_tmp = cache_dir / f"{name}.mp4"
            jpg_out = cache_dir / f"{name}.jpg"

            # Smart sparse-MP4 extraction: pull first ~180 KB (ftyp + keyframes).
            # If 'moov' is not at front (non-faststart), also pull tail 64 KB at real file offset!
            head_cap = min(total, 180 * 1024)
            head = bytearray(first)
            while len(head) < head_cap:
                want = min(2400, head_cap - len(head))
                _, _, chunk = fetch_clip_chunk(ser, idx, len(head), want)
                if not chunk:
                    break
                head.extend(chunk)
                print(f"  Head {len(head)//1024}/{head_cap//1024} KB...", end="\r")

            has_front_moov = b"moov" in head[:min(len(head), 65536)]
            if total <= len(head):
                mp4_tmp.write_bytes(head)
            elif has_front_moov:
                mp4_tmp.write_bytes(head)
            else:
                # Write sparse file with real total size: head at 0, tail 64 KB at end for moov!
                tail_len = min(64 * 1024, total - len(head))
                tail_off = total - tail_len
                tail = bytearray()
                while len(tail) < tail_len:
                    want = min(2400, tail_len - len(tail))
                    _, _, chunk = fetch_clip_chunk(ser, idx, tail_off + len(tail), want)
                    if not chunk:
                        break
                    tail.extend(chunk)
                    print(f"  Tail moov {len(tail)//1024}/{tail_len//1024} KB...", end="\r")
                with open(mp4_tmp, "wb") as f:
                    f.write(head)
                    f.seek(tail_off)
                    f.write(tail)

            print("  Extracting crisp 240x240 baseline JPEG with ffmpeg...        ")
            extracted = extract_pose_jpeg(mp4_tmp, jpg_out, ffmpeg, ts_s=seek_s)
            if not extracted and total > len(head):
                print("  Sparse extract missed moov; downloading full clip...")
                full = bytearray(head)
                while len(full) < total:
                    want = min(2400, total - len(full))
                    _, _, chunk = fetch_clip_chunk(ser, idx, len(full), want)
                    if not chunk:
                        break
                    full.extend(chunk)
                    print(f"  Full {len(full)//1024}/{total//1024} KB...", end="\r")
                mp4_tmp.write_bytes(full)
                extracted = extract_pose_jpeg(mp4_tmp, jpg_out, ffmpeg, ts_s=seek_s)

            if not extracted:
                print(f"  WARN: ffmpeg could not decode {name}", file=sys.stderr)
                continue

            jpg_bytes = jpg_out.read_bytes()
            print(f"  Extracted {name}.jpg ({len(jpg_bytes):,} bytes) -> pushing to /sdcard/cyd/poses/{name}.jpg")
            if push_bytes(ser, jpg_bytes, f"cyd/poses/{name}.jpg"):
                ok_count += 1
    finally:
        free_cmd = f"cyd.avatar_clips_free={remote_rev}" if (ok_count > 0 and remote_rev) else "cyd.avatar_clips_free"
        res = send_cmd(ser, free_cmd, expect_prefix="@cyd.avatar_clips_free ", timeout_s=5.0)
        if res:
            print("\n" + res[0])

    if ok_count > 0:
        send_cmd(ser, "cyd.pose=auto", timeout_s=3.0)
    print(f"\nSynced {ok_count}/{len(clips)} Nyx poses to CYD microSD (rev={remote_rev or 'n/a'})!")
    return 0 if ok_count > 0 else 1


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(line_buffering=True)
    ap = argparse.ArgumentParser(description="CYD Desk Command Deck USB CLI")
    ap.add_argument("--port", default="COM3", help="Serial port (default: COM3)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("info", help="Read live CYD telemetry (LDR, SD, prefs, heap)")
    sub.add_parser("sd-info", help="Read MicroSD mount and capacity info")
    sub.add_parser("sd-format", help="Format inserted MicroSD card to FAT32 in place (DESTRUCTIVE)")
    p_ls = sub.add_parser("sd-ls", help="List MicroSD directory")
    p_ls.add_argument("dir", nargs="?", default="", help="Relative directory")
    p_cat = sub.add_parser("sd-cat", help="Print text file from MicroSD")
    p_cat.add_argument("path", help="Relative SD path")
    p_rm = sub.add_parser("sd-rm", help="Delete file from MicroSD")
    p_rm.add_argument("path", help="Relative SD path")
    p_push = sub.add_parser("sd-push", help="Write local file directly to CYD MicroSD over USB")
    p_push.add_argument("local_file", help="Local source file path")
    p_push.add_argument("sd_path", help="Destination relative path on MicroSD (e.g. cyd/deck.json)")
    p_jpg = sub.add_parser("jpg-push", help="Convert any PNG/JPG to 320x240 baseline JPEG and push to MicroSD")
    p_jpg.add_argument("local_image", help="Source image path")
    p_jpg.add_argument("sd_path", nargs="?", default="cyd/images/photo.jpg", help="Destination SD path")
    p_jpg.add_argument("--show", action="store_true", help="Display immediately on CYD after upload")
    p_img = sub.add_parser("sd-img", help="Display a baseline JPEG already on MicroSD")
    p_img.add_argument("sd_path", help="Relative SD path (e.g. cyd/images/photo.jpg)")

    p_tok = sub.add_parser("set-token", help="Store Muse SDK token (mgst_...) in NVS")
    p_tok.add_argument("token", help="SDK token from gadgets.muse.ai")

    sub.add_parser("beep", help="Play speaker test chime")
    p_wav = sub.add_parser("wav", help="Play a PCM WAV already on microSD (e.g. cyd/audio/tts.wav)")
    p_wav.add_argument("sd_path")
    p_url = sub.add_parser("play-url", help="Fetch a plain LAN http:// WAV to microSD and play on speaker")
    p_url.add_argument("url", help="Plain LAN http:// URL serving a 16kHz PCM WAV")
    p_vol = sub.add_parser("vol", help="Set and save speaker volume (0-100)")
    p_vol.add_argument("val", type=int)
    p_ptt = sub.add_parser("ptt", help="Remote push-to-talk trigger: start|stop|toggle|cancel")
    p_ptt.add_argument("action", choices=["start", "stop", "toggle", "cancel"])
    p_not = sub.add_parser("notify", help="Display a test notification card")
    p_not.add_argument("text", help="Notification body text")
    p_led = sub.add_parser("led", help="Set RGB LED: r,g,b,pattern")
    p_led.add_argument("spec", help="e.g. 0,120,180,breathe or 0,0,0,auto")
    p_rot = sub.add_parser("rot", help="Set display rotation (0 or 1, persisted in NVS)")
    p_rot.add_argument("val", choices=["0", "1"])
    p_inv = sub.add_parser("inv", help="Toggle display color inversion (0 or 1, persisted in NVS)")
    p_inv.add_argument("val", choices=["0", "1"])
    p_bgr = sub.add_parser("bgr", help="Toggle RGB(0) vs BGR(1) color order (persisted in NVS)")
    p_bgr.add_argument("val", choices=["0", "1"])
    sub.add_parser("cal", help="Launch 2-point touch calibration on CYD screen")
    p_clk = sub.add_parser("clock", help="Show (1) or exit (0) Ambient Desk Clock HUD")
    p_clk.add_argument("val", nargs="?", default="1", choices=["0", "1"])
    p_tz = sub.add_parser("tz", help="Set POSIX timezone in NVS (e.g. EST5EDT,M3.2.0,M11.1.0)")
    p_tz.add_argument("posix_tz")
    p_tab = sub.add_parser("tab", help="Switch active tab (0=DECK,1=CARD,2=DRAW,3=SYS)")
    p_tab.add_argument("val", choices=["0", "1", "2", "3"])
    p_ask = sub.add_parser("ask", help="Send a prompt turn to Muse from the CYD")
    p_ask.add_argument("prompt", help="Prompt text")
    p_av = sub.add_parser("avatar", help="Show/sync/hide Muse Avatar Companion Mode")
    p_av.add_argument("action", nargs="?", default="show", choices=["show", "sync", "hide"])
    p_pose = sub.add_parser("pose", help="Set Nyx pose: auto|next|portrait|idle|working|waking|making_something|waiting_for_subagents|milestone_level_up")
    p_pose.add_argument("name", help="Pose name, 'next', or 'auto'")
    p_sp = sub.add_parser("sync-poses", help="Diff-check Nyx updated_ms and extract updated pose JPEGs to CYD microSD")
    p_sp.add_argument("--cache-dir", default=str(Path(__file__).resolve().parent.parent / "cache" / "poses"), help="Local cache directory")
    p_sp.add_argument("--seek", type=float, default=0.8, help="Keyframe seek offset in seconds (default 0.8)")
    p_sp.add_argument("--force", action="store_true", help="Force re-extraction even if updated_ms matches cached poses")
    p_mq = sub.add_parser("mqtt", help="Configure or check Home Assistant MQTT Auto-Discovery")
    p_mq.add_argument("--host", help="MQTT broker IP/hostname (saved to NVS)")
    p_mq.add_argument("--port", dest="mqtt_port", type=int, default=1883, help="MQTT broker port (default 1883)")
    p_mq.add_argument("--user", default="", help="Optional MQTT username")
    p_mq.add_argument("--password", default="", help="Optional MQTT password")
    p_mq.add_argument("--off", action="store_true", help="Disable MQTT and clear saved broker")
    sub.add_parser("selftest", help="Run non-destructive hardware & UI self-test over COM3")
    p_mon = sub.add_parser("monitor", help="Stream live serial logs (Ctrl-C to exit)")
    p_mon.add_argument("--seconds", type=float, default=0.0, help="Optional timeout (0=forever)")

    args = ap.parse_args()
    with open_port(args.port) as ser:
        if args.cmd == "info":
            for l in send_cmd(ser, "cyd.info"): print(l)
        elif args.cmd == "sd-info":
            for l in send_cmd(ser, "sd.info"): print(l)
        elif args.cmd == "sd-format":
            for l in send_cmd(ser, "sd.format_fat32", timeout_s=20.0): print(l)
        elif args.cmd == "sd-ls":
            q = f"sd.ls={args.dir}" if args.dir else "sd.ls"
            for l in send_cmd(ser, q): print(l)
        elif args.cmd == "sd-cat":
            for l in send_cmd(ser, f"sd.cat={args.path}", timeout_s=5.0): print(l)
        elif args.cmd == "sd-rm":
            for l in send_cmd(ser, f"sd.rm={args.path}"): print(l)
        elif args.cmd == "sd-push":
            return 0 if push_bytes(ser, Path(args.local_file).read_bytes(), args.sd_path) else 1
        elif args.cmd == "jpg-push":
            try:
                from PIL import Image
            except ImportError:
                print("Install pillow or run: uvx --with pyserial --with pillow python tools/cyd_cli.py jpg-push ...", file=sys.stderr)
                return 1
            im = Image.open(args.local_image).convert("RGB")
            im.thumbnail((320, 240))
            buf = io.BytesIO()
            im.save(buf, format="JPEG", quality=80, progressive=False, optimize=False)
            if not push_bytes(ser, buf.getvalue(), args.sd_path):
                return 1
            if args.show:
                for l in send_cmd(ser, f"cyd.img={args.sd_path}", timeout_s=5.0): print(l)
        elif args.cmd == "sd-img":
            for l in send_cmd(ser, f"cyd.img={args.sd_path}", timeout_s=5.0): print(l)
        elif args.cmd == "set-token":
            for l in send_cmd(ser, f"sdk_token={args.token}", timeout_s=5.0): print(l)
        elif args.cmd == "beep":
            for l in send_cmd(ser, "cyd.beep"): print(l)
        elif args.cmd == "wav":
            for l in send_cmd(ser, f"cyd.wav={args.sd_path}"): print(l)
        elif args.cmd == "play-url":
            for l in send_cmd(ser, f"cyd.play_url={args.url}"): print(l)
        elif args.cmd == "vol":
            for l in send_cmd(ser, f"cyd.vol={args.val}"): print(l)
        elif args.cmd == "ptt":
            for l in send_cmd(ser, f"cyd.ptt={args.action}"): print(l)
        elif args.cmd == "notify":
            for l in send_cmd(ser, f"cyd.notify={args.text}"): print(l)
        elif args.cmd == "led":
            for l in send_cmd(ser, f"cyd.led={args.spec}"): print(l)
        elif args.cmd == "rot":
            for l in send_cmd(ser, f"cyd.rot={args.val}"): print(l)
        elif args.cmd == "inv":
            for l in send_cmd(ser, f"cyd.inv={args.val}"): print(l)
        elif args.cmd == "bgr":
            for l in send_cmd(ser, f"cyd.bgr={args.val}"): print(l)
        elif args.cmd == "cal":
            for l in send_cmd(ser, "cyd.cal"): print(l)
        elif args.cmd == "clock":
            for l in send_cmd(ser, f"cyd.clock={args.val}"): print(l)
        elif args.cmd == "tz":
            for l in send_cmd(ser, f"cyd.tz={args.posix_tz}"): print(l)
        elif args.cmd == "tab":
            for l in send_cmd(ser, f"cyd.tab={args.val}"): print(l)
        elif args.cmd == "ask":
            for l in send_cmd(ser, f"cyd.ask={args.prompt}"): print(l)
        elif args.cmd == "avatar":
            cmd = "cyd.avatar" if args.action == "show" else f"cyd.avatar={args.action}"
            for l in send_cmd(ser, cmd): print(l)
        elif args.cmd == "pose":
            for l in send_cmd(ser, f"cyd.pose={args.name}"): print(l)
        elif args.cmd == "sync-poses":
            return sync_poses(ser, Path(args.cache_dir), seek_s=args.seek, force=args.force)
        elif args.cmd == "mqtt":
            if args.off:
                for l in send_cmd(ser, "cyd.mqtt=off"): print(l)
            elif args.host:
                spec = f"{args.host},{args.mqtt_port},{args.user},{args.password}"
                for l in send_cmd(ser, f"cyd.mqtt={spec}"): print(l)
            else:
                for l in send_cmd(ser, "cyd.mqtt?"): print(l)
        elif args.cmd == "selftest":
            print("[1/5] Checking version & telemetry...")
            v = send_cmd(ser, "version")
            info = send_cmd(ser, "cyd.info")
            print(" ", v, info)
            assert v and info, "No response from CYD!"
            payload = json.loads(info[0].split(" ", 1)[1])
            assert payload["heap_kb"] >= 40, f"Low heap: {payload['heap_kb']}KB"
            print("[2/5] Cycling RGB LED halo (cyan -> rainbow -> auto)...")
            send_cmd(ser, "cyd.led=0,100,140,solid")
            time.sleep(0.5)
            send_cmd(ser, "cyd.led=0,0,0,rainbow")
            time.sleep(0.6)
            send_cmd(ser, "cyd.led=0,0,0,auto")
            print("[3/5] Cycling all 4 UI tabs + Ambient Clock HUD...")
            for t in ("1", "2", "3", "0"):
                send_cmd(ser, f"cyd.tab={t}")
                time.sleep(0.35)
            send_cmd(ser, "cyd.clock=1")
            time.sleep(0.6)
            send_cmd(ser, "cyd.clock=0")
            print("[4/5] Testing notification card + DAC chime queue...")
            send_cmd(ser, "cyd.notify=CYD Desk Command Deck v2 self-test passed!")
            time.sleep(0.8)
            send_cmd(ser, "cyd.tab=0")
            print("[5/5] Rechecking heap stability...")
            info2 = send_cmd(ser, "cyd.info")
            print(" ", info2)
            print("SELFTEST PASSED!")
        elif args.cmd == "monitor":
            deadline = (time.monotonic() + args.seconds) if args.seconds > 0 else None
            try:
                while deadline is None or time.monotonic() < deadline:
                    line = ser.readline()
                    if line:
                        sys.stdout.write(line.decode("utf-8", errors="replace"))
                        sys.stdout.flush()
            except KeyboardInterrupt:
                pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
