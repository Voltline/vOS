#!/usr/bin/env python3
"""Generate short, deterministic 44.1 kHz 16-bit stereo PCM interface sounds for vOS."""

import argparse
import math
import os
import random
import struct
import wave

RATE = 44100


def write_wav(path: str, samples: list[float]) -> None:
    """Write mono normalized samples (-1..1) as 16-bit stereo WAV."""
    frames = bytearray()
    for s in samples:
        clamped = max(-1.0, min(1.0, s))
        v = int(round(clamped * 32767.0))
        frames += struct.pack("<hh", v, v)
    with wave.open(path, "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(RATE)
        wf.writeframes(bytes(frames))


def gen_alert() -> list[float]:
    """Soft glass chime: C6 + G6, ~180 ms."""
    n = int(RATE * 0.18)
    attack = int(RATE * 0.008)
    out = []
    for i in range(n):
        t = i / RATE
        env = math.sin(0.5 * math.pi * i / attack) if i < attack else math.exp(-16.0 * (t - 0.008))
        s = 0.30 * math.sin(2.0 * math.pi * 1046.5 * t) + 0.15 * math.sin(2.0 * math.pi * 1568.0 * t)
        out.append(s * env)
    return out


def gen_login() -> list[float]:
    """Warm ascending C-major chime: C5, E5, G5, C6, ~420 ms."""
    n = int(RATE * 0.42)
    notes = [
        (0.00, 523.25, 0.20),
        (0.06, 659.25, 0.18),
        (0.12, 783.99, 0.18),
        (0.18, 1046.50, 0.22),
    ]
    out = []
    for i in range(n):
        t = i / RATE
        s = 0.0
        for start, freq, amp in notes:
            dt = t - start
            if dt < 0.0:
                continue
            env = (dt / 0.008) if dt < 0.008 else math.exp(-9.0 * (dt - 0.008))
            s += amp * env * math.sin(2.0 * math.pi * freq * dt)
        out.append(max(-0.45, min(0.45, s)))
    return out


def gen_pop() -> list[float]:
    """Soft UI pop: pitch-swept sine 520 -> 280 Hz, ~60 ms."""
    n = int(RATE * 0.06)
    phase = 0.0
    out = []
    for i in range(n):
        u = i / max(1, n - 1)
        freq = 520.0 - 240.0 * u
        phase += 2.0 * math.pi * freq / RATE
        env = math.sin(math.pi * min(1.0, u / 0.15)) if u < 0.15 else math.exp(-6.0 * (u - 0.15))
        out.append(0.35 * env * math.sin(phase))
    return out


def gen_trash() -> list[float]:
    """Short soft rustle plus damped low thud, ~200 ms."""
    rng = random.Random(20261227)
    n = int(RATE * 0.20)
    lp = 0.0
    out = []
    for i in range(n):
        t = i / RATE
        noise = rng.uniform(-1.0, 1.0)
        lp = 0.72 * lp + 0.28 * noise
        rustle_env = math.sin(math.pi * min(1.0, t / 0.02)) if t < 0.02 else math.exp(-15.0 * (t - 0.02))
        thud_env = math.exp(-26.0 * t)
        s = 0.22 * lp * rustle_env + 0.20 * math.sin(2.0 * math.pi * 130.0 * t) * thud_env
        out.append(s)
    return out


def gen_screenshot() -> list[float]:
    """Crisp two-click mechanical shutter transient, ~100 ms."""
    rng = random.Random(20261228)
    n = int(RATE * 0.10)
    out = []
    for i in range(n):
        t = i / RATE
        s = 0.0
        for click_t in (0.004, 0.042):
            dt = t - click_t
            if 0.0 <= dt < 0.018:
                env = math.exp(-220.0 * dt)
                s += 0.32 * env * (rng.uniform(-1.0, 1.0) * 0.6 + math.sin(2.0 * math.pi * 1900.0 * dt) * 0.4)
        out.append(s)
    return out


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate vOS interface WAV sounds.")
    parser.add_argument("-o", "--out", required=True, help="Output directory")
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)
    sounds = {
        "alert.wav": gen_alert(),
        "login.wav": gen_login(),
        "pop.wav": gen_pop(),
        "trash.wav": gen_trash(),
        "screenshot.wav": gen_screenshot(),
    }
    for name, samples in sounds.items():
        write_wav(os.path.join(args.out, name), samples)


if __name__ == "__main__":
    main()
