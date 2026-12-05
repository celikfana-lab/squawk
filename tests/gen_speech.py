#!/usr/bin/env python3
"""Synthesize a pseudo-speech WAV (48 kHz mono) for end-to-end testing.
Not real speech, but voiced/formant-like enough that Opus behaves realistically."""
import sys, wave
import numpy as np

SR = 48000
DUR = float(sys.argv[2]) if len(sys.argv) > 2 else 4.0
out = sys.argv[1]

t = np.arange(int(SR * DUR)) / SR
rng = np.random.default_rng(1234)

# syllable envelope (roughly 2.5 syllables/s, never fully silent)
env = 0.25 + 0.75 * np.abs(np.sin(2 * np.pi * 2.5 * t)) ** 1.5

# f0 with declination + vibrato + jitter
f0 = 125 - 25 * (t / DUR) + 12 * np.sin(2 * np.pi * 0.6 * t) + 4 * np.sin(2 * np.pi * 5.5 * t)

phase = 2 * np.pi * np.cumsum(f0) / SR

# crude formant emphasis on a harmonic series
formants = [(650, 90), (1150, 110), (2600, 160), (3400, 220)]
sig = np.zeros_like(t)
for h in range(1, 45):
    f = h * (f0.mean())
    amp = 1.0 / h
    for F, B in formants:
        amp += 0.9 / h * np.exp(-0.5 * ((f - F) / B) ** 2)
    sig += amp * np.sin(h * phase)

# consonant-ish noise, only where the envelope is rising
noise = rng.standard_normal(len(t)) * 0.03
sig = env * (sig + noise)

sig /= max(1e-9, np.max(np.abs(sig)))
pcm = (sig * 0.8 * 32767).astype('<i2')
with wave.open(out, 'wb') as w:
    w.setnchannels(1)
    w.setsampwidth(2)
    w.setframerate(SR)
    w.writeframes(pcm.tobytes())
print(f"wrote {out}: {DUR:.2f}s {SR}Hz mono")
