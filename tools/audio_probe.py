"""Summarize one BD_AUDIO_PROBE=1 run. All intervals use the same steady clock."""
import argparse
from bisect import bisect_right
from collections import defaultdict
from pathlib import Path
import re
from statistics import median


def differences(values):
    return [b - a for a, b in zip(values, values[1:])]


def timing(values):
    if not values:
        return "-"
    ordered = sorted(values)
    return "/".join(f"{us / 1000:.2f}" for us in
                    (median(ordered), ordered[int(.99 * len(ordered))], ordered[-1]))


def summarize(log):
    tracks = defaultdict(list)
    events = defaultdict(list)
    alsa = bool(re.search(r"SDL_AUDIODRIVER=alsa\b", log))
    for line in log.splitlines():
        if "[BD-AP] " not in line:
            continue
        kind, *fields = line.split("[BD-AP] ", 1)[1].split()
        if kind in ("decode", "out"):
            t, instance, track, pts, value = fields
            tracks[track, instance, kind].append((int(t), int(pts), int(value)))
        else:
            events[kind].append(tuple(map(int, fields)))
    if len(events["device"]) != 1 or not events["queue"] or not events["mix"]:
        raise ValueError("Expected a single audio device and complete BD-AP mix/queue logs")
    _, rate, channels, block = events["device"][0]
    scale = rate * channels * 2 / 1000
    start = min((rows[0][0] for rows in tracks.values()), default=events["mix"][0][0])
    end = max((rows[-1][0] for rows in tracks.values()), default=events["mix"][-1][0])
    yield f"{rate} Hz x {channels}, SDL block={block}, audio interval={(end-start)/1e6:.3f}s"
    yield "Timings in ms (median/p99/max), event times relative to first codec event"
    for (track, instance, kind), rows in sorted(tracks.items()):
        times, pts, values = zip(*rows)
        gaps = differences(times)
        slow = [f"{(t-start)/1e6:.3f}" for t, gap in zip(times[1:], gaps) if gap > 75000]
        line = (f"track={track} codec={instance} {kind} n={len(rows)} "
                f"gap={timing(gaps)} over75={len(slow)} at={','.join(slow[:10])}")
        if kind == "decode":
            line += f" cost={timing(values)}"
        else:
            # The output format is signed 16-bit PCM. For this check the
            # source and device must have the same sample rate and channels.
            initial_zero = int(pts[:2] == (0, 0))
            jumps = sum(abs(d - n * 1000 / scale) > 2
                        for d, n in zip(differences(pts[initial_zero:]), values[initial_zero:]))
            line += f" pts_breaks={jumps} initial_duplicate_zero={initial_zero} (assuming device format)"
        yield line
    mixes = [r for r in events["mix"] if start <= r[0] <= end]
    queues = [r for r in events["queue"] if start <= r[0] <= end]
    if mixes:
        yield (f"FMOD n={len(mixes)} cost={timing([r[1] for r in mixes])} "
               f"gap={timing(differences([r[0] for r in mixes]))}")
    if queues:
        empty = [r[1] == 0 for r in queues]
        runs = sum(v and not prev for v, prev in zip(empty, [False] + empty))
        yield (f"SDL target={queues[0][2]/scale:.1f}ms "
               f"min={min(r[1] for r in queues)/scale:.2f}ms "
               f"empty_runs={runs} empty_polls={sum(empty)} "
               f"ring_dropped={queues[-1][4]-queues[0][4]}")
    underruns = len(re.findall(r"snd_pcm_recover.*underrun occurred", log, re.I))
    yield (f"whole log: SDL errors={log.count('SDL_QueueAudio failed')} "
           f"ALSA logged underruns={underruns if alsa or underruns else 'n/a'}")


def alsa_summary(log, status):
    """For a single PCM substream. Trigger time is monotonic on TrimUI 1.0.6."""
    last = max(map(int, re.findall(r"\[BD-AP\] mix (\d+)", log)))
    snapshots = re.findall(r"state:\s*(\w+)\s+owner_pid\s*:\s*(\d+)\s+"
                           r"trigger_time:\s*([\d.]+)", status)
    running = {(owner, trigger) for state, owner, trigger in snapshots if state == "RUNNING"}
    xrun = {(owner, trigger) for state, owner, trigger in snapshots if state == "XRUN"}
    offsets = sorted(1000 * float(trigger) - last / 1000 for _, trigger in xrun)
    return (f"ALSA snapshots={len(snapshots)} distinct RUNNING triggers={len(running)} "
            f"XRUN triggers={len(xrun)} relative to last mix (ms)={[round(v, 2) for v in offsets]}")


def pcm_summary(log, pcm, track=None, until=None):
    """Count full digital-silence FMOD blocks strictly inside a single take."""
    rows = [line.split("[BD-AP] ", 1)[1].split()
            for line in log.splitlines() if "[BD-AP] " in line]
    device, = [row for row in rows if row[0] == "device"]
    rate, channels = map(int, device[2:4])
    mixes = [(int(row[1]), int(row[3])) for row in rows if row[0] == "mix"]
    if sum(n for _, n in mixes) != len(pcm):
        raise ValueError("Incomplete FMOD recording or mismatched log")
    packets = [(int(row[1]), int(row[4])) for row in rows
               if row[0] == "out" and (track is None or int(row[3]) == track)]
    if not packets:
        raise ValueError("No matching decoded output")
    delivered, pts = zip(*packets)
    end = delivered[-1]
    if until is not None:
        if track is None or any(d < 0 for d in differences(pts)):
            raise ValueError("A PTS cutoff needs a single continuous track")
        end = next((t for t, p in packets if p >= until * 1e6), None)
        if end is None:
            raise ValueError("The recording did not reach the requested PTS")
    offset = 0
    silent = []
    for t, n in mixes:
        if delivered[0] <= t <= end:
            silent.append((t, n, not any(pcm[offset:offset+n])))
        offset += n
    active = [i for i, (_, _, blank) in enumerate(silent) if not blank]
    if not active:
        return "No nonzero PCM in the audio interval"
    blocks = silent[active[0]:active[-1]+1]
    spans = []
    recent = 0
    duration = 0
    for t, n, blank in blocks:
        if blank:
            duration += n
        elif duration:
            spans.append(duration)
            recent += t - delivered[bisect_right(delivered, t) - 1] <= 50000
            duration = 0
    scale = rate * channels * 2
    return (f"Output window={(end-delivered[0])/1e6:.3f}s. "
            f"Between first/last nonzero FMOD blocks: {len(blocks)} blocks, "
            f"digital silence={sum(spans)/scale:.3f}s runs={len(spans)} "
            f"longest={max(spans, default=0)*1000/scale:.2f}ms "
            f"resumed within 50ms of delivery={recent}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, nargs="+")
    parser.add_argument("--pcm", action="store_true", help="also read fmod.pcm beside each log")
    parser.add_argument("--alsa", action="store_true", help="also read status.txt from TrimUI")
    parser.add_argument("--track", type=int, help="use this track to bound the PCM analysis")
    parser.add_argument("--until", type=float, help="end PCM analysis at this track PTS in seconds")
    args = parser.parse_args()
    for path in args.log:
        print(path)
        log = path.read_text(encoding="utf-8", errors="replace")
        print(*summarize(log), sep="\n")
        if args.alsa:
            print(alsa_summary(log, path.with_name("status.txt").read_text()))
        if args.pcm:
            print(pcm_summary(log, path.with_name("fmod.pcm").read_bytes(), args.track, args.until))
