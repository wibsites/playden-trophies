#!/usr/bin/env python3
"""
Generate a crisp, PS5-inspired harmonic trophy unlock chime as a standard
48 kHz 16-bit stereo PCM WAV file using only the Python standard library.

The output is suitable both for embedding into playden-trophies.elf and for
installing into gbe_fork's steam_settings/sounds/overlay_achievement_notification.wav.
"""

import argparse
import math
import os
import struct
import wave


SAMPLE_RATE = 48000
DURATION_SEC = 1.35
NUM_CHANNELS = 2


def render_bell_partial(t: float, onset: float, freq: float, decay: float, amp: float) -> float:
    dt = t - onset
    if dt < 0.0:
        return 0.0
    # Smooth 4 ms attack prevents any click/pop while preserving crystalline strike
    attack = min(1.0, dt / 0.004)
    env = attack * math.exp(-dt * decay)
    # Slight shimmer pitch warmth via fundamental + 2nd + 3rd harmonic bell ratios
    val = (
        0.72 * math.sin(2.0 * math.pi * freq * dt)
        + 0.20 * math.sin(2.0 * math.pi * (freq * 2.0) * dt) * math.exp(-dt * 2.2)
        + 0.08 * math.sin(2.0 * math.pi * (freq * 3.005) * dt) * math.exp(-dt * 3.5)
    )
    return amp * env * val


def generate_trophy_wav(output_path: str) -> None:
    total_samples = int(SAMPLE_RATE * DURATION_SEC)

    # Crystalline ascending triad chime (B5 -> F#6 -> B6 + soft D#6 shimmer)
    # Stereo panning offsets give subtle spaciousness matching PS5 UI audio.
    notes = [
        # (onset_sec, freq_hz, decay_rate, amp_left, amp_right)
        (0.000, 987.77, 5.2, 0.36, 0.30),   # B5
        (0.000, 493.88, 6.0, 0.14, 0.14),   # B4 warm body
        (0.075, 1479.98, 4.4, 0.34, 0.40),  # F#6
        (0.145, 1975.53, 3.3, 0.42, 0.46),  # B6 sparkling peak
        (0.160, 1244.51, 3.8, 0.18, 0.22),  # D#6 bright major third halo
        (0.210, 2959.96, 4.8, 0.10, 0.12),  # F#7 airy glass overtone
    ]

    left_buf = [0.0] * total_samples
    right_buf = [0.0] * total_samples
    peak = 0.0

    for i in range(total_samples):
        t = i / SAMPLE_RATE
        # Master fade-out during the final 80 ms so the tail reaches exact zero
        tail_env = 1.0
        if t > DURATION_SEC - 0.08:
            tail_env = max(0.0, (DURATION_SEC - t) / 0.08)

        l_val = 0.0
        r_val = 0.0
        for onset, freq, decay, amp_l, amp_r in notes:
            if t >= onset:
                sample = render_bell_partial(t, onset, freq, decay, 1.0)
                l_val += sample * amp_l
                r_val += sample * amp_r

        l_val *= tail_env
        r_val *= tail_env
        left_buf[i] = l_val
        right_buf[i] = r_val
        p = max(abs(l_val), abs(r_val))
        if p > peak:
            peak = p

    # Normalize cleanly to -1.5 dBFS (~0.84)
    scale = (0.84 / peak) if peak > 1e-9 else 1.0

    os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
    frames = bytearray(total_samples * 4)
    pack_into = struct.pack_into
    for i in range(total_samples):
        li = max(-32767, min(32767, int(round(left_buf[i] * scale * 32767.0))))
        ri = max(-32767, min(32767, int(round(right_buf[i] * scale * 32767.0))))
        pack_into("<hh", frames, i * 4, li, ri)

    with wave.open(output_path, "wb") as wf:
        wf.setnchannels(NUM_CHANNELS)
        wf.setsampwidth(2)
        wf.setframerate(SAMPLE_RATE)
        wf.writeframes(frames)


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate PS5-style trophy.wav chime.")
    parser.add_argument(
        "-o", "--output", default="assets/trophy.wav", help="Output WAV path"
    )
    args = parser.parse_args()
    generate_trophy_wav(args.output)
    size = os.path.getsize(args.output)
    print(f"Generated {args.output} ({size} bytes, {SAMPLE_RATE} Hz 16-bit stereo)")


if __name__ == "__main__":
    main()
