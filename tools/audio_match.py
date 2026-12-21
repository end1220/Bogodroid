"""Locate shifts of active speech in a 48 kHz stereo S16 FMOD capture.

Pass a matching 48 kHz stereo S16 reference from the isolated voice track.
Requires numpy and scipy. A weak match alone is not proof of a dropout.
"""
import argparse
from pathlib import Path
import re

import numpy as np
from scipy.signal import correlate, resample_poly


def mono(path):
    pcm = np.fromfile(path, dtype="<i2").reshape(-1, 2).mean(axis=1)
    return resample_poly(pcm / 32768, 1, 6)


def locate(signal, ref):
    """Return the best sample offset and normalized correlation."""
    if len(signal) < len(ref):
        return 0, 0.
    ref = ref - ref.mean()
    energy = np.r_[0., np.cumsum(signal * signal)]
    power = energy[len(ref):] - energy[:-len(ref)]
    corr = correlate(signal, ref, mode="valid", method="fft")
    # Reject windows below one S16 level. FFT roundoff over digital silence
    # can otherwise produce a large spurious score after normalization.
    valid = power > len(ref) / 32768**2
    corr[~valid] = 0
    corr[valid] /= np.sqrt(np.maximum(power[valid] * np.dot(ref, ref), 1e-18))
    best = int(np.argmax(corr))
    return best, float(corr[best])


def delivery(log, track):
    """Approximate FMOD sample position of each decoded packet in one take."""
    mixes = np.array(re.findall(r"\[BD-AP\] mix (\d+) \d+ (\d+)", log), dtype=np.int64)
    out = np.array(re.findall(rf"\[BD-AP\] out (\d+) \S+ {track} (-?\d+)", log),
                   dtype=np.int64)
    if not len(mixes) or not len(out) or np.any(np.diff(out[:, 1]) < 0):
        raise ValueError("Expected one continuous take and the requested output track")
    samples = np.r_[0, np.cumsum(mixes[:, 1])] / 24  # 4 bytes/frame, 6:1 resampling
    return out[:, 1] / 125, samples[np.searchsorted(mixes[:, 0], out[:, 0])]


def matches(source, capture, anchors=None):
    # Track a continuous take. Do not match a similar syllable elsewhere
    # in the movie. A seek or a gap over one second requires a new take.
    size = 800
    delay = None
    for start in range(0, len(source)-size+1, size):
        ref = source[start:start+size]
        if np.mean(ref * ref) < 1e-4:
            continue
        lo, hi = 0, len(capture)
        if anchors is not None:
            if start > anchors[0][-1]:
                break
            center = int(np.interp(start, *anchors))
            lo = max(0, center - 1600)
            hi = min(hi, center + 4800 + size)
        elif delay is not None:
            lo = max(0, start + delay - 8000)
            hi = min(hi, start + delay + 8000 + size)
        pos, score = locate(capture[lo:hi], ref)
        pos += lo
        if score >= .80:
            delay = pos - start
            yield start / 8000, (pos - start) / 8, score


def analyze(source, capture, anchors=None):
    blocks = capture[:len(capture)//800*800].reshape(-1, 800)
    results = list(matches(source, capture, anchors))
    print(f"Reliable active-window matches: {len(results)}")
    if not results:
        return
    first = results[0]
    print(f"First source={first[0]:.2f}s delay={first[1]:.2f}ms")
    events = 0
    for a, b in zip(results, results[1:]):
        if b[0] - a[0] > 1:
            continue
        delta = b[1] - a[1]
        if abs(delta) >= 5:
            events += 1
            print(f"source {a[0]:.2f}-{b[0]:.2f}s shift={delta:+.2f}ms "
                  f"delay={b[1]:.2f}ms scores={a[2]:.2f},{b[2]:.2f}")
    print(f"Shifts >=5ms: {events}, last source={results[-1][0]:.2f}s")
    print(f"Full-capture silent 100ms blocks (including startup): "
          f"{sum(np.max(abs(blocks), axis=1)<1e-5)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("pcm", type=Path, nargs="+")
    parser.add_argument("--track", type=int, help="anchor to the track's delivery times in adjacent log.txt")
    args = parser.parse_args()
    ref = mono(args.reference)
    for path in args.pcm:
        print(path)
        anchors = None
        if args.track is not None:
            anchors = delivery(path.with_name("log.txt").read_text(encoding="utf-8", errors="replace"),
                               args.track)
        analyze(ref, mono(path), anchors)
