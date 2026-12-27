"""Unit tests for stratoform_feeds.verify (model verification scoring).

Run from feeds/:  python3 -m unittest discover -s tests   (or pytest tests)
"""
import gzip
import json
import math
import sys
import tempfile
import unittest
from datetime import datetime, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import numpy as np  # noqa: E402

from stratoform_feeds import verify  # noqa: E402

DAY = datetime(2026, 12, 20, tzinfo=timezone.utc)


def write_rda(path, values, lat_max, lon_min, step, qmin, qmax, bits=16):
    """A grid in the stratoform-models .RDA layout (as RdaWriter writes it)."""
    nlat, nlon = values.shape
    flat = values.ravel()
    mask = ~np.isnan(flat)
    if bits == 16:
        raw = np.clip(np.rint((flat[mask] - qmin) / (qmax - qmin) * 65535), 256, 65535).astype("<u2")
    else:
        raw = np.clip(np.rint((flat[mask] - qmin) / (qmax - qmin) * 255), 2, 255).astype(np.uint8)
    meta = json.dumps({"s": "TEST", "p": "t2m", "t": "x", "f": "g", "b": bits, "nlat": nlat, "nlon": nlon,
                       "lat_max": lat_max, "lat_min": lat_max - (nlat - 1) * step, "lon_min": lon_min,
                       "lon_max": lon_min + (nlon - 1) * step, "lat_spacing": step, "lon_spacing": step,
                       "qmin": qmin, "qmax": qmax}).encode()
    body = len(meta).to_bytes(4, "little") + meta + np.packbits(mask).tobytes() + raw.tobytes()
    Path(path).write_bytes(gzip.compress(body))


class Helpers(unittest.TestCase):
    def test_offset_and_window(self):
        self.assertEqual(verify.utc_offset_hours(-100.0), -7)
        self.assertEqual(verify.utc_offset_hours(-74.0), -5)
        start, end = verify.local_window(DAY, -100.0)
        self.assertEqual(start, DAY.timestamp() + 7 * 3600)
        self.assertEqual(end - start, 86400)

    def test_wet_codes(self):
        self.assertTrue(verify.is_wet("-SN", None))
        self.assertTrue(verify.is_wet("+TSRA BR", None))
        self.assertTrue(verify.is_wet("FZDZ", None))
        self.assertFalse(verify.is_wet("BR", None))
        self.assertFalse(verify.is_wet("VCSH", None))
        self.assertFalse(verify.is_wet("BLSN", None))
        self.assertFalse(verify.is_wet("", 0.0))
        self.assertTrue(verify.is_wet("", 0.02))

    def test_parse_metar_csv(self):
        text = ("raw_text,station_id,observation_time,latitude,longitude,temp_c,dewpoint_c,wind_speed_kt,wx_string,precip_in\n"
                "\"KDDC ...\",KDDC,2026-12-20T18:52:00.000Z,37.76,-99.97,10,0,10,-RA,0.02\n"
                "\"EGLL ...\",EGLL,2026-12-20T18:50:00.000Z,51.47,-0.45,8,5,12,,\n")
        rows = verify.parse_metar_csv(text)
        self.assertEqual(len(rows), 1)          # London is outside North America
        sid, t, la, lo, tf, mph, wet, pcp = rows[0]
        self.assertEqual(sid, "KDDC")
        self.assertAlmostEqual(tf, 50.0)
        self.assertAlmostEqual(mph, 11.5, places=1)
        self.assertEqual(wet, 1)


class Rda(unittest.TestCase):
    def test_round_trip_and_sample(self):
        g = np.array([[10.0, 20.0, np.nan], [30.0, 40.0, 50.0]], dtype=np.float32)
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "f01.RDA"
            write_rda(p, g, lat_max=40.0, lon_min=-101.0, step=1.0, qmin=-80.0, qmax=140.0)
            meta, out = verify.read_rda(p)
            self.assertEqual(out.shape, (2, 3))
            self.assertTrue(math.isnan(out[0, 2]))
            self.assertAlmostEqual(float(out[1, 1]), 40.0, delta=0.01)
            v = verify.sample(meta, out, np.array([39.1, 40.0, 10.0]), np.array([-100.1, -101.0, -100.0]))
            self.assertAlmostEqual(float(v[0]), 40.0, delta=0.01)
            self.assertAlmostEqual(float(v[1]), 10.0, delta=0.01)
            self.assertTrue(math.isnan(v[2]))        # outside the grid


def hourly(start, n, value):
    return [[start + h * 3600, value(h), 10.0, 0, None] for h in range(n)]


class SiteScoring(unittest.TestCase):
    def setUp(self):
        self.start, self.end = verify.local_window(DAY, -100.0)
        # Forecast valid every hour from DAY 01z to DAY+1 12z (hours 1..36).
        self.valid = [DAY.timestamp() + h * 3600 for h in range(1, 37)]

    def series(self, fn):
        return np.array([fn(t) for t in self.valid], dtype=np.float32)

    def test_perfect_forecast(self):
        temp = lambda t: 40.0 + 10.0 * math.sin((t - self.start) / 86400 * 2 * math.pi)
        obs = [[t, temp(t), 12.0, 0, None] for t in self.valid if self.start <= t < self.end]
        row = verify.verify_site(self.valid, self.series(temp), self.series(lambda t: 12.0),
                                 self.series(lambda t: 0.0), 1, obs, self.start, self.end)
        fhi, flo, ohi, olo, t_abs, t_n, w_abs, w_n, fwet, owet = row
        self.assertAlmostEqual(fhi, ohi, delta=0.1)
        self.assertAlmostEqual(flo, olo, delta=0.1)
        self.assertEqual(t_abs, 0)
        self.assertEqual(t_n, 24)
        self.assertEqual(w_abs, 0)
        self.assertEqual((fwet, owet), (0, 0))

    def test_errors_and_precip_miss(self):
        obs = hourly(self.start, 24, lambda h: 30.0)
        obs[5][3] = 1    # it snowed one hour
        row = verify.verify_site(self.valid, self.series(lambda t: 33.0), self.series(lambda t: 15.0 * 1.0),
                                 self.series(lambda t: 0.0), 1, obs, self.start, self.end)
        self.assertEqual(row[0] - row[2], 3.0)
        self.assertAlmostEqual(row[4] / row[5], 3.0)
        self.assertAlmostEqual(row[6] / row[7], 5.0)
        self.assertEqual((row[8], row[9]), (0, 1))

    def test_short_day_has_no_high_low(self):
        obs = hourly(self.start, 10, lambda h: 30.0)
        row = verify.verify_site(self.valid, self.series(lambda t: 31.0), self.series(lambda t: 10.0),
                                 self.series(lambda t: 0.1), 1, obs, self.start, self.end)
        self.assertIsNone(row[0])
        self.assertIsNone(row[8])     # no precip verdict on a partial day
        self.assertEqual(row[5], 10)  # the hours it has still count

    def test_six_hour_precip_steps(self):
        obs = hourly(self.start, 24, lambda h: 50.0)
        # 6-hourly totals only on 6 h marks (others NaN), 0.2 in. at DAY 18z.
        q = self.series(lambda t: (0.2 if (t - DAY.timestamp()) == 18 * 3600 else 0.0)
                        if (t - DAY.timestamp()) % (6 * 3600) == 0 else float("nan"))
        row = verify.verify_site(self.valid, self.series(lambda t: 50.0), self.series(lambda t: 10.0),
                                 q, 6, obs, self.start, self.end)
        self.assertEqual((row[8], row[9]), (1, 0))

    def test_coarse_steps_not_biased(self):
        # A 6-hourly model that is exact at its own steps: the true peak falls
        # between steps, so comparing with every hourly METAR would call it a
        # cold high. Both sides are taken at the model's steps.
        temp = lambda t: 40.0 + 10.0 * math.sin((t - self.start) / 86400 * 2 * math.pi - math.pi / 6)  # peak 3 h after a step
        valid6 = [DAY.timestamp() + h * 3600 for h in range(6, 37, 6)]
        obs = [[t, temp(t), 10.0, 0, None] for t in range(int(self.start), int(self.end), 3600)]
        T = np.array([temp(t) for t in valid6], dtype=np.float32)
        W = np.full_like(T, 10.0)
        row = verify.verify_site(valid6, T, W, np.zeros_like(T), 6, obs, self.start, self.end)
        self.assertAlmostEqual(row[0], row[2], delta=0.1)
        self.assertAlmostEqual(row[1], row[3], delta=0.1)
        self.assertLess(row[2], max(o[1] for o in obs) - 0.5)   # the real peak was between steps

    def test_too_few_paired_steps_no_high_low(self):
        obs = hourly(self.start, 24, lambda h: 30.0)
        T = self.series(lambda t: 31.0)
        steps = [k for k, t in enumerate(self.valid) if self.start <= t < self.end]
        for k in steps[:12]:
            T[k] = np.nan   # half the day's forecast steps missing
        row = verify.verify_site(self.valid, T, self.series(lambda t: 10.0),
                                 self.series(lambda t: 0.0), 1, obs, self.start, self.end)
        self.assertIsNone(row[0])
        self.assertEqual(row[5], 12)


class Aggregation(unittest.TestCase):
    def test_score_sums_days(self):
        hist = []
        for d in range(7):
            hist.append({"date": f"2026-12-{10 + d:02d}", "seeded": False, "models": {
                "HRRR": {"KDDC": [41.0 if d < 5 else 46.0, 20.0, 40.0, 21.0, 24.0, 24, 48.0, 24, 1, 1 if d < 6 else 0]},
                "GFS": {"KDDC": [44.0, 25.0, 40.0, 21.0, 72.0, 8, 40.0, 8, 0, 1 if d < 6 else 0]}}})
        s = verify.score(hist)["KDDC"]
        h, g = s["HRRR"], s["GFS"]
        self.assertEqual(h["days"], 7)
        self.assertEqual(h["hiWithin2"], 5)
        self.assertEqual(h["loWithin2"], 7)
        self.assertAlmostEqual(h["tempMae"], 1.0)
        self.assertAlmostEqual(h["windMae"], 2.0)
        self.assertEqual((h["precipDays"], h["precipHits"], h["wetDays"], h["wetHits"], h["falseWet"]), (7, 6, 6, 6, 1))
        self.assertEqual(g["hiWithin2"], 0)
        self.assertAlmostEqual(g["hiMae"], 4.0)
        self.assertAlmostEqual(g["tempMae"], 9.0)
        self.assertEqual(g["precipHits"], 1)
        self.assertEqual(h["recentDays"], 7)
        self.assertNotIn("seededDays", h)

    def test_end_to_end_day(self):
        with tempfile.TemporaryDirectory() as d:
            base = Path(d) / "verify"
            models = Path(d) / "models"
            (base).mkdir(parents=True)
            verify.write_json(base / "stations.json", {"KDDC": [37.76, -99.97]})
            run = DAY.strftime("%Y%m%d") + "_000000"
            grid = np.full((3, 3), 35.0, dtype=np.float32)
            for prod, val, q in (("t2m", 35.0, (-80.0, 140.0)), ("wind10", 10.0, (0.0, 200.0)), ("qpf01", 0.0, (0.0, 12.0))):
                (models / "HRRR" / prod / run).mkdir(parents=True)
                for h in range(1, 37):
                    write_rda(models / "HRRR" / prod / run / f"f{h:02d}.RDA", np.full_like(grid, val),
                              lat_max=38.5, lon_min=-101.0, step=1.0, qmin=q[0], qmax=q[1])
            # t2m has reached f36 but wind10 has not yet: not captured.
            f36 = models / "HRRR" / "wind10" / run / "f36.RDA"
            held = f36.read_bytes()
            f36.unlink()
            self.assertIsNone(verify.capture("HRRR", run, {"KDDC": [37.76, -99.97]}, base, models))
            f36.write_bytes(held)
            self.assertIsNotNone(verify.capture("HRRR", run, {"KDDC": [37.76, -99.97]}, base, models))
            start, _ = verify.local_window(DAY, -99.97)
            obs = {"KDDC": [[start + h * 3600 + 120, 33.0, 11.5, 0, None] for h in range(24)]}
            for key in {verify.day_key(datetime.fromtimestamp(o[0], timezone.utc)) for o in obs["KDDC"]}:
                verify.write_json(base / "obs" / f"{key}.json",
                                  {"KDDC": [o for o in obs["KDDC"]
                                            if verify.day_key(datetime.fromtimestamp(o[0], timezone.utc)) == key]})
            self.assertEqual(verify.verify_day(DAY, base, {}), 1)
            self.assertFalse(list((base / "fcst").glob("*.npz")))
            doc = verify.write_scores(base, now=DAY)
            m = doc["stations"]["KDDC"]["models"]["HRRR"]
            self.assertEqual(doc["daysBack"], 1)
            self.assertEqual(m["days"], 1)
            self.assertAlmostEqual(m["hiMae"], 2.0, delta=0.05)
            self.assertAlmostEqual(m["tempMae"], 2.0, delta=0.05)
            self.assertAlmostEqual(m["windMae"], 10.0 * verify.KT_MPH - 11.5, delta=0.1)

    def test_seed_is_marked(self):
        with tempfile.TemporaryDirectory() as d:
            base = Path(d)
            verify.write_json(base / "stations.json", {"KDDC": [37.76, -99.97], "KDEN": [39.85, -104.66]})
            doc = verify.seed(base, 5, now=DAY)
            self.assertEqual(doc["daysBack"], 5)
            self.assertEqual(doc["seededDays"], 5)
            self.assertEqual(doc["stations"]["KDDC"]["models"]["HRRR"]["seededDays"], 5)


if __name__ == "__main__":
    unittest.main()
