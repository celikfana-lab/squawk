#!/usr/bin/env python3
"""Generate a Morse-code training audio file (48 kHz mono WAV)."""
import sys, wave
import numpy as np

MORSE = {
    'A': '.-', 'B': '-...', 'C': '-.-.', 'D': '-..', 'E': '.', 'F': '..-.',
    'G': '--.', 'H': '....', 'I': '..', 'J': '.---', 'K': '-.-', 'L': '.-..',
    'M': '--', 'N': '-.', 'O': '---', 'P': '.--.', 'Q': '--.-', 'R': '.-.',
    'S': '...', 'T': '-', 'U': '..-', 'V': '...-', 'W': '.--', 'X': '-..-',
    'Y': '-.--', 'Z': '--..', '0': '-----', '1': '.----', '2': '..---',
    '3': '...--', '4': '....-', '5': '.....', '6': '-....', '7': '--...',
    '8': '---..', '9': '----.',
}

SR = 48000
UNIT = 0.09          # 90 ms
TONE_HZ = 750.0
AMP = 0.55


def tone(dur):
    n = int(SR * dur)
    t = np.arange(n) / SR
    # short raised-cosine edges to avoid clicks
    env = np.ones(n)
    e = min(int(SR * 0.006), n // 2)
    if e > 0:
        env[:e] = 0.5 - 0.5 * np.cos(np.pi * np.arange(e) / e)
        env[-e:] = env[:e][::-1]
    return AMP * env * np.sin(2 * np.pi * TONE_HZ * t)


def silence(dur):
    return np.zeros(int(SR * dur))


def main():
    if len(sys.argv) < 2:
        print("usage: gen_morse.py out.wav [text]")
        sys.exit(1)
    out = sys.argv[1]
    text = (sys.argv[2] if len(sys.argv) > 2 else "SOS SQUAWK").upper()

    parts = [silence(0.4)]
    for ch in text:
        if ch == ' ':
            parts.append(silence(7 * UNIT))
            continue
        code = MORSE.get(ch)
        if not code:
            continue
        for i, sym in enumerate(code):
            parts.append(tone(1 * UNIT if sym == '.' else 3 * UNIT))
            if i + 1 < len(code):
                parts.append(silence(1 * UNIT))
        parts.append(silence(3 * UNIT))
    parts.append(silence(1.0))

    x = np.concatenate(parts)
    pcm = (np.clip(x, -1, 1) * 32767).astype('<i2')
    with wave.open(out, 'wb') as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(SR)
        w.writeframes(pcm.tobytes())
    print(f"wrote {out}: text={text!r} duration={len(x)/SR:.2f}s")


if __name__ == '__main__':
    main()
