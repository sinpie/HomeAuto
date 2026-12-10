"""The lobby call's ring sound (INTERCOM_RELAY.md §12.5): one melody for the station and the pads.

A soft, dreamy bell melody (user 2026-12-09: "기분좋고 몽환적인 멜로디", the pads play the same one): a slow D major
pentatonic arpeggio, each note a bell (a few partials, slightly detuned, gentle attack, long decay), with a soft
echo. One cycle: about 3.2 s of melody and its echo, then quiet to 4.2 s; played over and over while it rings.

  py -3 relay/make_ring.py OUT.wav [RATE]     the master (48000 Hz mono 16 bit) for the pads; RATE e.g. 8000
Made only from code (no recording): nothing private in it. relay/make-ringback.sh turns it into ringback.h.
"""
import math, struct, sys, wave

CYCLE = 4.2      # seconds, the length of one ring
NOTES = [        # (start s, frequency Hz, level): D5 F#5 A5 D6, then B5 A5 F#5, a rising and settling phrase
    (0.00, 587.33, 0.9), (0.22, 739.99, 0.8), (0.44, 880.00, 0.8), (0.66, 1174.66, 0.7),
    (1.10, 987.77, 0.75), (1.32, 880.00, 0.7), (1.54, 739.99, 0.8), (1.98, 587.33, 0.6),
]
PARTIALS = [(1.0, 1.0, 1.0), (2.0, 0.35, 1.6), (3.01, 0.12, 2.4), (4.2, 0.05, 3.2)]   # (ratio, level, faster decay)


def render(rate):
    n = int(CYCLE * rate)
    out = [0.0] * n
    for t0, f, lv in NOTES:
        s0 = int(t0 * rate)
        for ratio, pl, dk in PARTIALS:
            for det in (-0.0015, 0.0015):   # two slightly detuned voices: a slow shimmer
                w = 2 * math.pi * f * ratio * (1 + det) / rate
                decay = 2.2 * dk / rate
                for i in range(int(2.2 * rate)):
                    k = s0 + i
                    if k >= n:
                        break
                    a = min(1.0, i / (0.006 * rate))   # 6 ms attack: no click
                    out[k] += 0.5 * lv * pl * a * math.exp(-decay * i) * math.sin(w * i)
    # soft echo: two taps, as in a large quiet room
    for d, g in ((0.27, 0.32), (0.54, 0.14)):
        k = int(d * rate)
        out = [out[i] + (g * out[i - k] if i >= k else 0.0) for i in range(n)]
    # fade the last 0.4 s to silence so the loop joins without a click
    fl = int(0.4 * rate)
    for i in range(fl):
        out[n - fl + i] *= 1 - i / fl
    peak = max(abs(x) for x in out) or 1.0
    return [x / peak * 0.5 for x in out]   # -6 dBFS peak: clear, not harsh after G.723.1


def main():
    path = sys.argv[1]
    rate = int(sys.argv[2]) if len(sys.argv) > 2 else 48000
    s = render(rate)
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(b"".join(struct.pack("<h", int(max(-1, min(1, x)) * 32767)) for x in s))
    print(path, rate, "Hz,", len(s) / rate, "s")


if __name__ == "__main__":
    main()
