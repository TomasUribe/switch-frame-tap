"""Boundaries, missing timestamps and legacy traces. No device needed."""
import io
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from sft_trace import BASE, WIRE, read_trace, summarize


def row(seq, t, phase=0, age=20000, batch=0):
    return [phase, int(phase in (2, 3)), seq, 1920, 1080, 0, 50, age, -1,
            t, t+1000, t+1100, t+2000, t+2010, t+2020, t+2500,
            0, 0, 0, 0, 0, 1, 60 if batch else 50, 4, batch]


def read(rows, extra=True):
    names = BASE + WIRE if extra else BASE
    text = ",".join(names) + "\n"
    text += "".join(",".join(map(str, r[:len(names)])) + "\n" for r in rows)
    return list(read_trace(io.StringIO(text)))


class TraceTest(unittest.TestCase):
    def test_boundaries(self):
        r = read([row(0, -2500), row(1, 5000, 1), row(3, 55000, 1), row(4, 200000, 2),
                  row(5, 301000, 2, batch=1), row(6, 400000, 3), row(7, 570000, 4),
                  row(0, 790000, 4), row(1, 800000, 5)])
        report = summarize(r)
        self.assertEqual((report["excluded"], report["resets"]), (2, 1))
        a, b = report["groups"]
        self.assertEqual((a["intervals"], a["over50"], a["seq_missing"]), (1, 0, 1))
        self.assertEqual((b["intervals"], b["over100"], b["combined"], b["with_audio"]), (1, 1, 1, 3))
        self.assertEqual(b["age_after_long"]["p99_ms"], 20)
        self.assertEqual(len(summarize(r, by_phase=True)["groups"]), 4)

    def test_unknown_age_and_long_tail(self):
        r = read([row(0, -2500), row(1, 550000, age=-1)], extra=False)
        a, = summarize(r)["groups"]
        self.assertNotIn("combined", a)
        self.assertEqual(a["over500"], 1)
        self.assertEqual(a["display"]["max_ms"], 552.5)
        self.assertIsNone(a["age_after_long"])
        self.assertEqual(a["pc"]["n"], 2)
        self.assertEqual(a["age_plus_pc"]["n"], 1)
        self.assertEqual(a["age_plus_pc"]["p50_ms"], 22.5)
        self.assertIsNone(a["selected_estimate"])

    def test_twenty_fps_and_growth(self):
        # The selected frames are 50 ms apart. Only the final 40 ms
        # increase in age adds over two refresh periods to the gap.
        data = read([row(0, 0), row(1, 51000, age=21000), row(2, 141000, age=61000),
                     row(5, 241000), row(6, 245000, age=55000)])
        a, = summarize(data)["groups"]
        self.assertEqual(a["over50"], 3)
        self.assertEqual(a["selected_estimate"]["n"], 2)
        self.assertEqual(a["selected_estimate"]["max_ms"], 50)
        self.assertEqual(a["extra_gap"]["max_ms"], 40)
        self.assertEqual(a["extra_over_two_60hz"], 1)
        self.assertEqual(a["display_fps"], 16.327)

    def test_reject_incomplete_or_reordered_data(self):
        bad = row(0, 0)
        bad[10] = 2000
        for values in (bad, row(1, 0)[:-1], row(1, 5, batch=2)):
            with self.assertRaises(ValueError):
                read([values])
        with self.assertRaises(ValueError):
            summarize([])


if __name__ == "__main__":
    unittest.main()
