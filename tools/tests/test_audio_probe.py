"""Run with python -m unittest discover -s tools/tests -p test_audio_probe.py."""
import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from audio_probe import alsa_summary, pcm_summary, summarize


class AudioProbeTest(unittest.TestCase):
    def test_separate_tracks_and_underruns(self):
        log = """SDL_AUDIODRIVER=alsa
[BD-AP] device 1 48000 2 1024
[BD-AP] queue 2 0 14400 0 0
[BD-AP] decode 1000 0xa 1 0 40
[BD-AP] out 1010 0xa 1 0 4096
[BD-AP] out 1020 0xb 2 0 4096
[BD-AP] mix 1200 123 4096 0
[BD-AP] queue 1250 0 14400 0 0
[BD-AP] queue 1270 0 14400 0 0
[BD-AP] queue 1280 14400 14400 0 0
[BD-AP] out 21000 0xb 2 21333 4096
[BD-AP] out 82000 0xa 1 42667 4096
ALSA lib pcm.c:8449:(snd_pcm_recover) underrun occurred"""
        rows = list(summarize(log))
        first = next(s for s in rows if "track=1 codec=0xa out" in s)
        second = next(s for s in rows if "track=2 codec=0xb out" in s)
        self.assertIn("over75=1", first)
        self.assertIn("pts_breaks=1", first)
        self.assertIn("pts_breaks=0", second)
        self.assertIn("empty_runs=1 empty_polls=2", rows[-2])
        self.assertIn("underruns=1", rows[-1])

    def test_missing_probe(self):
        with self.assertRaises(ValueError):
            list(summarize("no probe"))

    def test_alsa_repeated_snapshot_and_exit(self):
        running = "state: RUNNING\nowner_pid   : 42\ntrigger_time: 2.000000000\n"
        status = running * 2 + "state: XRUN\nowner_pid   : 42\ntrigger_time: 4.052000000\n"
        line = alsa_summary("[BD-AP] mix 4000000 120 4096 0", status)
        self.assertIn("distinct RUNNING triggers=1 XRUN triggers=1", line)
        self.assertIn("[52.0]", line)

    def test_silent_blocks_exclude_start_and_end(self):
        log = """[BD-AP] device 10 1000 1 1
[BD-AP] queue 11 0 150 0 0
[BD-AP] out 12 0x1 1 0 2
[BD-AP] mix 13 1 2 0
[BD-AP] mix 14 1 2 0
[BD-AP] mix 15 1 2 0
[BD-AP] mix 16 1 2 0
[BD-AP] mix 17 1 2 0
[BD-AP] out 18 0x1 1 0 2
[BD-AP] out 19 0x1 1 1000 2"""
        self.assertIn("pts_breaks=0 initial_duplicate_zero=1", list(summarize(log))[2])
        pcm = bytes([0, 0, 2, 2, 0, 0, 3, 3, 0, 0])
        self.assertIn("digital silence=0.001s runs=1", pcm_summary(log, pcm))
        self.assertIn("delivery=1", pcm_summary(log, pcm, 1, .001))
        with self.assertRaises(ValueError):
            pcm_summary(log, pcm, 1, 50)
        with self.assertRaises(ValueError):
            pcm_summary(log, pcm[:-1])

    def test_artificial_silence_repeat_skip(self):
        try:
            import numpy as np
            from audio_match import delivery, matches
        except ImportError:
            self.skipTest("waveform test needs numpy and scipy")
        ref = np.random.default_rng(42).normal(0, .1, 8000)
        mix = np.r_[ref[:1600], np.zeros(800), ref[1600:4000],
                    ref[3600:4000], ref[4000:5600], ref[6400:]]
        shifts = {round(t, 1): offset for t, offset, _ in matches(ref, mix)}
        self.assertEqual([shifts[t] for t in [0., .2, .5, .8]], [0, 100, 150, 50])
        self.assertNotIn(.7, shifts)
        self.assertFalse(list(matches(ref, np.zeros_like(ref))))
        log = """[BD-AP] mix 100 1 4096 0
[BD-AP] out 110 0x1 2 100000 4096
[BD-AP] mix 120 1 4096 0"""
        pts, sample = delivery(log, 2)
        self.assertEqual(pts[0], 800)
        self.assertAlmostEqual(sample[0], 4096 / 24)
