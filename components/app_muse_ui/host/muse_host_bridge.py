#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""macOS host bridge for ESP-Mosaico Meta Muse PC simulator.

Supports:
  --voice           Record from macOS mic (ffmpeg/avfoundation), call Meta Muse API
                    if MODEL_API_KEY/META_API_KEY is set (else confirm mic level in
                    demo mode), and speak the reply through headphones via `say`.
  --text PROMPT     Send PROMPT to Meta Muse API (or distinct demo reply) and speak it.
  --clear           Clear rolling host conversation history and stop `say`.

Prints a single line to stdout:
  OK|<prompt>|<reply>
  ERR|<prompt>|<error_message>
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import urllib.error
import urllib.request
import wave
from pathlib import Path

HISTORY_PATH = Path("/tmp/muse_sim_history.json")
VOICE_WAV_PATH = Path("/tmp/muse_sim_voice.wav")
DEFAULT_BASE_URL = "https://api.meta.ai/v1"
DEFAULT_MODEL = "muse-spark-1.3"
TRANSCRIBE_MODEL = "muse-voice-transcribe-1.0"
SYSTEM_PROMPT = (
    "You are Muse by Meta, running as a compact pocket assistant on an ESP-Mosaico "
    "480x480 screen. Answer clearly and warmly in 1 to 3 short sentences without markdown."
)


def sanitize(text: str) -> str:
    return " ".join((text or "").replace("|", "/").replace("\r", " ").replace("\n", " ").split())


def emit(ok: bool, prompt: str, reply: str) -> None:
    prefix = "OK" if ok else "ERR"
    print(f"{prefix}|{sanitize(prompt)[:110]}|{sanitize(reply)[:340]}", flush=True)


def play_sound(path: str) -> None:
    if os.path.exists(path) and shutil.which("afplay"):
        subprocess.run(["afplay", path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)


def speak_async(text: str) -> None:
    if not text or not shutil.which("say"):
        return
    subprocess.run(["pkill", "-x", "say"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
    subprocess.Popen(
        ["say", text],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )


def get_api_config() -> tuple[str, str, str]:
    key = (os.environ.get("MODEL_API_KEY") or os.environ.get("META_API_KEY") or "").strip()
    model = (os.environ.get("MUSE_MODEL") or DEFAULT_MODEL).strip()
    base_url = (os.environ.get("MUSE_BASE_URL") or DEFAULT_BASE_URL).strip().rstrip("/")
    return key, model, base_url


def load_history() -> list[dict[str, str]]:
    if not HISTORY_PATH.exists():
        return []
    try:
        data = json.loads(HISTORY_PATH.read_text(encoding="utf-8"))
        if isinstance(data, list):
            return data[-8:]
    except Exception:
        pass
    return []


def save_history(history: list[dict[str, str]]) -> None:
    try:
        HISTORY_PATH.write_text(json.dumps(history[-8:]), encoding="utf-8")
    except Exception:
        pass


def call_muse_chat(api_key: str, model: str, base_url: str, prompt: str) -> tuple[bool, str]:
    history = load_history()
    messages = [{"role": "system", "content": SYSTEM_PROMPT}, *history, {"role": "user", "content": prompt}]
    payload = json.dumps({
        "model": model,
        "reasoning_effort": "low",
        "max_tokens": 1024,
        "messages": messages,
    }).encode("utf-8")
    req = urllib.request.Request(
        f"{base_url}/chat/completions",
        data=payload,
        method="POST",
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": "application/json",
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=25) as resp:
            body = json.loads(resp.read().decode("utf-8", errors="replace"))
        msg = body["choices"][0]["message"]
        reply = (msg.get("content") or "").strip()
        if not reply:
            return False, "Muse returned an empty reply. Please try again."
        history.append({"role": "user", "content": prompt})
        history.append({"role": "assistant", "content": reply})
        save_history(history)
        return True, reply
    except urllib.error.HTTPError as exc:
        return False, f"Meta Muse API returned HTTP {exc.code}. Check MODEL_API_KEY and model."
    except Exception as exc:
        return False, f"Network error calling Meta Muse API: {exc}"


def transcribe_wav(api_key: str, base_url: str, wav_path: Path) -> tuple[bool, str]:
    curl_bin = shutil.which("curl")
    if not curl_bin:
        return False, "curl not found for voice upload."
    req_json = json.dumps({
        "model": TRANSCRIBE_MODEL,
        "audioEncoding": "WAV",
        "mode": "PUSH_TO_TALK",
    })
    proc = subprocess.run(
        [
            curl_bin,
            "-sS",
            "-m",
            "20",
            "-w",
            "\n%{http_code}",
            "-X",
            "POST",
            f"{base_url}/asr/transcribe",
            "-H",
            f"Authorization: Bearer {api_key}",
            "-H",
            "Accept: application/json",
            "-F",
            f"request={req_json};type=application/json",
            "-F",
            f"audio=@{wav_path};type=audio/wav",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return False, "Voice upload failed. Check internet connection."
    raw = proc.stdout.rstrip("\r\n")
    body_str, _, status_str = raw.rpartition("\n")
    http_status = int(status_str) if status_str.isdigit() else 0
    try:
        data = json.loads(body_str) if body_str.strip() else {}
    except Exception:
        return False, f"Voice API returned HTTP {http_status or 'error'}."

    if http_status == 402:
        return False, "Meta Model API requires billing setup at dev.meta.ai/billing."
    if http_status >= 400:
        err = data.get("error", {}).get("message") if isinstance(data.get("error"), dict) else None
        return False, err or f"Voice API returned HTTP {http_status}."

    # Support top-level text/transcript or nested results/turns list.
    text = (data.get("text") or data.get("transcript") or "").strip()
    if not text and isinstance(data.get("results"), list) and data["results"]:
        first = data["results"][0]
        if isinstance(first, dict):
            text = (first.get("transcript") or first.get("text") or "").strip()
    if not text and isinstance(data.get("turns"), list) and data["turns"]:
        parts = [t.get("transcript", "").strip() for t in data["turns"] if isinstance(t, dict)]
        text = " ".join(p for p in parts if p).strip()
    if text:
        return True, text
    return False, "No speech detected in recording."


def record_mic_wav(duration_sec: float = 3.5) -> tuple[bool, int, str]:
    ffmpeg_bin = shutil.which("ffmpeg") or "/opt/homebrew/bin/ffmpeg"
    if not os.path.exists(ffmpeg_bin):
        return False, 0, "ffmpeg not found. Install ffmpeg to capture macOS mic audio."

    device = os.environ.get("MUSE_AUDIO_DEVICE", ":0")
    play_sound("/System/Library/Sounds/Pop.aiff")
    proc = subprocess.run(
        [
            ffmpeg_bin,
            "-y",
            "-loglevel",
            "error",
            "-f",
            "avfoundation",
            "-i",
            device,
            "-t",
            f"{duration_sec:.1f}",
            "-ar",
            "16000",
            "-ac",
            "1",
            "-af",
            "highpass=f=80,volume=12dB",
            str(VOICE_WAV_PATH),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    play_sound("/System/Library/Sounds/Tink.aiff")

    if proc.returncode != 0 or not VOICE_WAV_PATH.exists():
        err_msg = sanitize(proc.stderr) or "macOS microphone capture failed."
        return False, 0, f"Mic error: {err_msg}"

    try:
        with wave.open(str(VOICE_WAV_PATH), "rb") as wf:
            frames = wf.readframes(wf.getnframes())
            n_samples = len(frames) // 2
            if n_samples > 0:
                samples = struct.unpack(f"<{n_samples}h", frames[: n_samples * 2])
                rms = math.sqrt(sum(s * s for s in samples) / n_samples)
                peak = max(abs(min(samples)), abs(max(samples)))
            else:
                rms = 0.0
                peak = 0
        if rms <= 1.0:
            level_pct = 0
        else:
            dbfs = 20.0 * math.log10(rms / 32768.0)
            level_pct = max(1, min(100, int((dbfs + 55.0) * (100.0 / 49.0))))
        if peak < 25:
            level_pct = 0
        return True, level_pct, ""
    except Exception as exc:
        return False, 0, f"Could not read recorded WAV: {exc}"


def demo_reply_for_text(prompt: str) -> str:
    low = prompt.lower()
    if "focus" in low:
        return (
            "Pick one high-impact task before opening chat. Work 25 minutes "
            "uninterrupted, then take a 5-minute reset."
        )
    if "esp32" in low:
        return (
            "Build a desk focus orb on ESP-Mosaico that dims the AMOLED during deep "
            "work and pulses blue when it is break time."
        )
    if "science" in low:
        return (
            "Neutron stars can spin over 700 times per second, and a single teaspoon "
            "of their matter weighs about a billion tons."
        )
    return (
        "Muse Spark is ready in simulator mode. Export MODEL_API_KEY before launching "
        "the simulator for live Meta Model API replies."
    )


def handle_text(prompt: str) -> None:
    api_key, model, base_url = get_api_config()
    if api_key:
        ok, reply = call_muse_chat(api_key, model, base_url, prompt)
    else:
        ok, reply = True, demo_reply_for_text(prompt)
    if ok:
        speak_async(reply)
    emit(ok, prompt, reply)


def handle_voice() -> None:
    rec_ok, level_pct, rec_err = record_mic_wav(duration_sec=3.5)
    if not rec_ok:
        emit(False, "Voice", rec_err)
        return

    api_key, model, base_url = get_api_config()
    if not api_key:
        if level_pct < 2:
            reply = (
                "Recorded 3.5s from your headset mic, but audio was nearly silent. "
                "Check macOS Microphone permission and headset mute, then set MODEL_API_KEY."
            )
        else:
            reply = (
                f"Heard your headset mic (3.5s, level {level_pct}%). Export MODEL_API_KEY "
                "and restart the simulator to send live voice to Meta Muse!"
            )
        speak_async(reply)
        emit(True, "Voice (Mic Demo)", reply)
        return

    tr_ok, transcript = transcribe_wav(api_key, base_url, VOICE_WAV_PATH)
    if not tr_ok:
        emit(False, "Voice", transcript)
        return

    ok, reply = call_muse_chat(api_key, model, base_url, transcript)
    if ok:
        speak_async(reply)
    emit(ok, transcript, reply)


def handle_clear() -> None:
    if HISTORY_PATH.exists():
        HISTORY_PATH.unlink(missing_ok=True)
    subprocess.run(["pkill", "-x", "say"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)


def main() -> int:
    parser = argparse.ArgumentParser()
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--voice", action="store_true")
    group.add_argument("--text", type=str)
    group.add_argument("--clear", action="store_true")
    args = parser.parse_args()

    if args.clear:
        handle_clear()
        return 0
    if args.voice:
        handle_voice()
        return 0
    handle_text(args.text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
