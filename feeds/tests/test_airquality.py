"""Unit tests for the UV and current-AQI jobs: failed requests fail the job,
and no forecast outlives the local day it is for.

Run from the repo root:  python3 -m unittest discover -s feeds/tests
"""
import io
import json
import sys
import urllib.error
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from stratoform_feeds import airquality as aq  # noqa: E402


def uv_hours(local_day, off):
    """Envirofacts-style hours 6 AM-8 PM local for a city at UTC`off`."""
    out = []
    for h in range(6, 21):
        local = datetime.fromisoformat(f"{local_day}T{h:02d}:00")
        t = int((local - timedelta(hours=off)).replace(tzinfo=timezone.utc).timestamp())
        out.append({"t": t, "local": local.strftime("%Y-%m-%dT%H:00"), "uv": 3.0 if 11 <= h <= 14 else 1.0})
    return out


class UvIsToday(unittest.TestCase):
    def test_evening_of_the_same_day(self):
        hours = uv_hours("2026-12-26", -6)
        now = datetime(2026, 12, 27, 3, 30, tzinfo=timezone.utc)   # 21:30 CST on the 26th
        self.assertTrue(aq._uv_is_today(hours, now))

    def test_after_local_midnight(self):
        hours = uv_hours("2026-12-26", -6)
        now = datetime(2026, 12, 27, 6, 30, tzinfo=timezone.utc)   # 00:30 CST on the 27th
        self.assertFalse(aq._uv_is_today(hours, now))

    def test_other_zone(self):
        hours = uv_hours("2026-12-26", -10)                       # Honolulu
        now = datetime(2026, 12, 27, 6, 30, tzinfo=timezone.utc)   # 20:30 HST on the 26th
        self.assertTrue(aq._uv_is_today(hours, now))

    def test_no_offset_uses_grace(self):
        hours = [{"t": None, "local": "2026-12-26T12:00", "uv": 2.0}]
        self.assertFalse(aq._uv_is_today(hours, datetime(2026, 12, 26, 18, tzinfo=timezone.utc)))


class BuildUv(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.patches = [mock.patch.object(aq, "CACHE_DIR", Path(self.tmp.name)),
                        mock.patch.object(aq, "UV_PAUSE", 0.0)]
        for p in self.patches:
            p.start()

    def tearDown(self):
        for p in self.patches:
            p.stop()
        self.tmp.cleanup()

    def cands(self, n):
        return {f"City{i}|KS": {"names": [f"City{i}"], "state": "KS", "lat": 38.0, "lon": -97.0 - i * 0.1,
                                "off": -6} for i in range(n)}

    def test_failing_requests_fail_the_job(self):
        # Yesterday's forecasts are cached; today every request fails.
        now = datetime.now(timezone.utc)
        yday = (now - timedelta(hours=6) - timedelta(days=1)).date().isoformat()
        cache = {k: {"name": k.split("|")[0], "hours": uv_hours(yday, -6), "lat": 38.0, "lon": -97.0}
                 for k in self.cands(8)}
        (Path(self.tmp.name) / "uv_cities.json").write_text(json.dumps(cache))
        with mock.patch.object(aq, "_uv_candidates", lambda now: self.cands(8)), \
                mock.patch.object(aq, "_uv_city", lambda *a: None):
            with self.assertRaisesRegex(RuntimeError, "8 of 8 Envirofacts UV requests failed"):
                aq.build_uv()

    def test_stale_cache_is_not_published(self):
        now = datetime.now(timezone.utc)
        local_today = (now - timedelta(hours=6)).date()
        old = (local_today - timedelta(days=1)).isoformat()
        cands = self.cands(3)
        keys = sorted(cands)
        # City0 is fresh; City1 and City2 still hold yesterday's forecast and
        # are not re-asked this run (rate limit).
        cache = {keys[0]: {"name": "City0", "hours": uv_hours(local_today.isoformat(), -6), "lat": 38.0, "lon": -97.0},
                 keys[1]: {"name": "City1", "hours": uv_hours(old, -6), "lat": 38.0, "lon": -97.1},
                 keys[2]: {"name": "City2", "hours": uv_hours(old, -6), "lat": 38.0, "lon": -97.2}}
        (Path(self.tmp.name) / "uv_cities.json").write_text(json.dumps(cache))

        def limited(*a):
            raise aq.RateLimited()

        with mock.patch.object(aq, "_uv_candidates", lambda now: cands), mock.patch.object(aq, "_uv_city", limited):
            out = aq.build_uv()
        feats = json.loads(out["geojson"])["features"]
        self.assertEqual([f["properties"]["city"] for f in feats], ["City0"])
        self.assertEqual(feats[0]["properties"]["day"], local_today.isoformat())

    def test_only_stale_cache_fails(self):
        now = datetime.now(timezone.utc)
        old = ((now - timedelta(hours=6)).date() - timedelta(days=1)).isoformat()
        cache = {"City0|KS": {"name": "City0", "hours": uv_hours(old, -6), "lat": 38.0, "lon": -97.0}}
        (Path(self.tmp.name) / "uv_cities.json").write_text(json.dumps(cache))
        with mock.patch.object(aq, "_uv_candidates", lambda now: {}):
            with self.assertRaisesRegex(RuntimeError, "no UV forecast"):
                aq.build_uv()

    def test_some_failures_still_publish(self):
        now = datetime.now(timezone.utc)
        today = (now - timedelta(hours=6)).date().isoformat()
        calls = []

        def city(name, state, off):
            calls.append(name)
            return None if len(calls) % 4 == 0 else uv_hours(today, -6)

        with mock.patch.object(aq, "_uv_candidates", lambda now: self.cands(8)), mock.patch.object(aq, "_uv_city", city):
            out = aq.build_uv()
        self.assertEqual(len(json.loads(out["geojson"])["features"]), 6)


def http_error(code, body=b'{"error": "not found"}'):
    def raiser(url, timeout=40, **_):
        raise urllib.error.HTTPError(url, code, "x", {}, io.BytesIO(body))
    return raiser


UNKNOWN_CITY_500 = b'{"error": "\'NoneType\' object has no attribute \'get\'"}'


class UvCity(unittest.TestCase):
    def test_404_is_not_posted(self):
        with mock.patch.object(aq, "http_get", http_error(404)):
            self.assertIs(aq._uv_city("Denver", "CO", -7), aq.NOT_POSTED)

    def test_server_error_is_failure(self):
        with mock.patch.object(aq, "http_get", http_error(503)):
            self.assertIsNone(aq._uv_city("Denver", "CO", -7))

    def test_unknown_city_500_is_unknown(self):
        # Envirofacts answers a name it has no rows for with this 500.
        with mock.patch.object(aq, "http_get", http_error(500, UNKNOWN_CITY_500)):
            self.assertEqual(aq._uv_city("Adirondacks", "NY", -5), [])

    def test_other_500s_are_failures(self):
        for body in (b'{"error": "database unavailable"}', b"<html>Internal Server Error</html>", b""):
            with self.subTest(body=body), mock.patch.object(aq, "http_get", http_error(500, body)):
                self.assertIsNone(aq._uv_city("Denver", "CO", -7))
        with mock.patch.object(aq, "http_get", http_error(503, UNKNOWN_CITY_500)):
            self.assertIsNone(aq._uv_city("Denver", "CO", -7))


class BuildUvUnknownNames(unittest.TestCase):
    setUp, tearDown, cands = BuildUv.setUp, BuildUv.tearDown, BuildUv.cands

    def test_unknown_names_do_not_fail_a_run_with_a_fresh_cache(self):
        # Every known city already has today's forecast; only names Envirofacts
        # does not know are left to ask. The run publishes and marks them unknown.
        now = datetime.now(timezone.utc)
        today = (now - timedelta(hours=6)).date().isoformat()
        cands = self.cands(8)
        keys = sorted(cands)
        cache = {k: {"name": f"City{i}", "hours": uv_hours(today, -6), "lat": 38.0, "lon": -97.0}
                 for i, k in enumerate(keys[:2])}
        (Path(self.tmp.name) / "uv_cities.json").write_text(json.dumps(cache))
        with mock.patch.object(aq, "_uv_candidates", lambda now: cands), \
                mock.patch.object(aq, "http_get", http_error(500, UNKNOWN_CITY_500)):
            out = aq.build_uv()
        self.assertEqual(len(json.loads(out["geojson"])["features"]), 2)
        saved = json.loads((Path(self.tmp.name) / "uv_cities.json").read_text())
        self.assertTrue(all("unknownUntil" in saved[k] for k in keys[2:]))


class BuildUvNotPosted(unittest.TestCase):
    setUp, tearDown, cands = BuildUv.setUp, BuildUv.tearDown, BuildUv.cands

    def test_404s_do_not_fail_the_job_or_mark_unknown(self):
        # Overnight Envirofacts answers 404 for every city: not an outage.
        now = datetime.now(timezone.utc)
        today = (now - timedelta(hours=6)).date().isoformat()
        cands = self.cands(8)
        cache = {sorted(cands)[0]: {"name": "City0", "hours": uv_hours(today, -6), "lat": 38.0, "lon": -97.0}}
        (Path(self.tmp.name) / "uv_cities.json").write_text(json.dumps(cache))
        with mock.patch.object(aq, "_uv_candidates", lambda now: cands), \
                mock.patch.object(aq, "_uv_city", lambda *a: aq.NOT_POSTED):
            out = aq.build_uv()
        self.assertEqual(len(json.loads(out["geojson"])["features"]), 1)
        saved = json.loads((Path(self.tmp.name) / "uv_cities.json").read_text())
        self.assertFalse(any("unknownUntil" in v for v in saved.values()))


class AqiNow(unittest.TestCase):
    def test_gives_up_after_three_hours(self):
        urls = []

        def missing(url, timeout=40, **_):
            urls.append(url)
            raise OSError("HTTP Error 404: Not Found")

        with mock.patch.object(aq, "http_get", missing):
            with self.assertRaisesRegex(RuntimeError, "last 3 hours"):
                aq.build_aqi_now()
        self.assertEqual(len(urls), 3)


if __name__ == "__main__":
    unittest.main()
