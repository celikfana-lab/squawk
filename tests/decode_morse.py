#!/usr/bin/env python3
"""Best-effort Morse decoder for a 48 kHz mono WAV (16-bit PCM or float32)."""
import sys
import numpy as np


def read_wav(path):
    data = open(path, 'rb').read()
    assert data[:4] == b'RIFF' and data[8:12] == b'WAVE', "not a RIFF/WAVE file"
    pos, fmt, payload = 12, None, None
    while pos + 8 <= len(data):
        cid = data[pos:pos + 4]
        size = int.from_bytes(data[pos + 4:pos + 8], 'little')
        body = data[pos + 8:pos + 8 + size]
        if cid == b'fmt ':
            fmt = body
        elif cid == b'data':
            payload = body
        pos += 8 + size + (size & 1)
    tag = int.from_bytes(fmt[0:2], 'little')
    ch = int.from_bytes(fmt[2:4], 'little')
    if tag == 3:
        x = np.frombuffer(payload, dtype='<f4').astype(np.float64)
    else:
        x = np.frombuffer(payload, dtype='<i2').astype(np.float64) / 32768.0
    if ch > 1:
        x = x.reshape(-1, ch).mean(axis=1)
    return x, int.from_bytes(fmt[24:28], 'little') if len(fmt) >= 28 else 48000


MORSE_REV = {
    '.-': 'A', '-...': 'B', '-.-.': 'C', '-..': 'D', '.': 'E', '..-.': 'F',
    '--.': 'G', '....': 'H', '..': 'I', '.---': 'J', '-.-': 'K', '.-..': 'L',
    '--': 'M', '-.': 'N', '---': 'O', '.--.': 'P', '--.-': 'Q', '.-.': 'R',
    '...': 'S', '-': 'T', '..-': 'U', '...-': 'V', '.--': 'W', '-..-': 'X',
    '-.--': 'Y', '--..': 'Z', '-----': '0', '.----': '1', '..---': '2',
    '...--': '3', '....-': '4', '.....': '5', '-....': '6', '--...': '7',
    '---..': '8', '----.': '9',
}


def decode(path, unit_hint=None):
    x, sr = read_wav(path)
    win = max(1, int(sr * 0.005))
    env = np.sqrt(np.convolve(x * x, np.ones(win) / win, mode='same'))
    peak = env.max()
    if peak < 1e-4:
        return "", 0.0
    thr = max(0.08 * peak, 0.004)

    on = env > thr
    # run-length encode
    runs = []
    i = 0
    while i < len(on):
        j = i
        while j < len(on) and on[j] == on[i]:
            j += 1
        runs.append((bool(on[i]), (j - i) / sr))
        i = j

    # unit = shortest gap (intra-character) or shortest mark
    gaps = [d for v, d in runs if not v and d > 0.015]
    marks = [d for v, d in runs if v and d > 0.015]
    if not marks:
        return "", 0.0
    unit = unit_hint if unit_hint else (min(gaps) if gaps else min(marks))

    out = []
    letter = ''
    for v, d in runs:
        if v:
            letter += '.' if d < 2.0 * unit else '-'
        else:
            if d >= 5.5 * unit and letter:
                out.append(MORSE_REV.get(letter, '?'))
                out.append(' ')
                letter = ''
            elif d >= 2.0 * unit and letter:
                out.append(MORSE_REV.get(letter, '?'))
                letter = ''
    if letter:
        out.append(MORSE_REV.get(letter, '?'))
    return ''.join(out).strip(), unit


if __name__ == '__main__':
    hint = float(sys.argv[2]) if len(sys.argv) > 2 else None
    text, unit = decode(sys.argv[1], hint)
    print(f"unit={unit*1000:.0f}ms decoded={text!r}")
