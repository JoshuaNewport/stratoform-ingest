"""Unit tests for the fire jobs' handling of partial upstream data:
ArcGIS paging (hazards.arcgis), HMS fire days and FIRMS satellites.

Run from the repo root:  python3 -m unittest discover -s feeds/tests
"""
import json
import sys
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock
from urllib.parse import parse_qs, urlparse

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from stratoform_feeds import hazards, smoke  # noqa: E402


def point(i):
    return {"type": "Feature", "id": i, "geometry": {"type": "Point", "coordinates": [-100.0, 40.0]},
            "properties": {"IncidentName": f"Fire {i}", "IncidentSize": 10.0}}


class FakeArcgis:
    """An ArcGIS layer of `total` features answering at most `cap` per reply."""

    def __init__(self, total, cap, pages=True, flag_in_properties=True):
        self.total, self.cap, self.pages, self.props = total, cap, pages, flag_in_properties
        self.calls = []

    def __call__(self, url, timeout=40):
        q = {k: v[0] for k, v in parse_qs(urlparse(url).query).items()}
        self.calls.append(q)
        off = int(q.get("resultOffset", 0)) if self.pages else 0
        n = min(self.cap, int(q.get("resultRecordCount", self.cap)))
        feats = [point(i) for i in range(off, min(off + n, self.total))]
        out = {"type": "FeatureCollection", "features": feats}
        if off + len(feats) < self.total:
            if self.props:
                out["properties"] = {"exceededTransferLimit": True}
            else:
                out["exceededTransferLimit"] = True
        return out


class ArcgisPaging(unittest.TestCase):
    def test_single_page(self):
        fake = FakeArcgis(total=175, cap=2000)
        with mock.patch.object(hazards, "http_json", fake):
            feats = hazards.arcgis("https://x/FeatureServer/0/query", where="1=1")
        self.assertEqual(len(feats), 175)
        self.assertEqual(len(fake.calls), 1)

    def test_pages_past_the_record_cap(self):
        fake = FakeArcgis(total=4500, cap=2000)
        with mock.patch.object(hazards, "http_json", fake):
            feats = hazards.arcgis("https://x/FeatureServer/0/query")
        self.assertEqual(len(feats), 4500)
        self.assertEqual(sorted(f["id"] for f in feats), list(range(4500)))
        self.assertEqual([c.get("resultOffset") for c in fake.calls], [None, "2000", "4000"])

    def test_top_level_flag(self):
        fake = FakeArcgis(total=2500, cap=2000, flag_in_properties=False)
        with mock.patch.object(hazards, "http_json", fake):
            self.assertEqual(len(hazards.arcgis("https://x/FeatureServer/0")), 2500)

    def test_service_that_ignores_offset_raises(self):
        fake = FakeArcgis(total=4500, cap=2000, pages=False)
        with mock.patch.object(hazards, "http_json", fake):
            with self.assertRaisesRegex(RuntimeError, "does not page"):
                hazards.arcgis("https://x/FeatureServer/0/query")

    def test_service_without_ids_that_ignores_offset_raises(self):
        fake = FakeArcgis(total=4500, cap=2000, pages=False)
        plain = lambda url, timeout=40: {**(r := fake(url, timeout)),  # noqa: E731
                                         "features": [{k: v for k, v in f.items() if k != "id"}
                                                      for f in r["features"]]}
        with mock.patch.object(hazards, "http_json", plain):
            with self.assertRaisesRegex(RuntimeError, "does not page"):
                hazards.arcgis("https://x/MapServer/0/query")

    def test_too_many_pages_raises(self):
        fake = FakeArcgis(total=10 ** 6, cap=10)
        with mock.patch.object(hazards, "http_json", fake):
            with self.assertRaisesRegex(RuntimeError, "more than"):
                hazards.arcgis("https://x/FeatureServer/0/query")

    def test_fire_incidents_gets_every_incident(self):
        fake = FakeArcgis(total=2600, cap=2000)
        with mock.patch.object(hazards, "http_json", fake):
            out = smoke.build_fire_incidents()
        self.assertEqual(len(json.loads(out["geojson"])["features"]), 2600)
        self.assertNotIn("resultRecordCount", fake.calls[0])


def hms_text(times, lon=-100.0):
    rows = ["Lon, Lat, YearDay, Time, Satellite, Method, Ecosystem, FRP"]
    for i, t in enumerate(times):
        rows.append(f"{lon - i * 0.1:.3f}, 40.000, {t:%Y%j}, {t:%H%M}, GOES-EAST, FDC, 0, 12.000")
    return "\n".join(rows).encode()


class FrozenNow(datetime):
    now_value = None

    @classmethod
    def now(cls, tz=None):
        return cls.now_value


class HmsFire(unittest.TestCase):
    def run_at(self, now, have_today=True, have_yesterday=True):
        FrozenNow.now_value = now
        today, yday = now.date(), (now - timedelta(days=1)).date()

        def fake_get(url, timeout=40, **_):
            if f"hms_fire{today:%Y%m%d}" in url:
                if not have_today:
                    raise OSError("HTTP Error 404: Not Found")
                return hms_text([now - timedelta(hours=1)])
            if f"hms_fire{yday:%Y%m%d}" in url:
                if not have_yesterday:
                    raise OSError("HTTP Error 404: Not Found")
                return hms_text([now - timedelta(hours=10)], lon=-110.0)
            raise AssertionError(url)

        with mock.patch.object(smoke, "datetime", FrozenNow), mock.patch.object(smoke, "http_get", fake_get):
            return smoke.build_hms_fire()

    def test_both_days(self):
        out = self.run_at(datetime(2026, 12, 26, 15, tzinfo=timezone.utc))
        self.assertEqual(len(json.loads(out["geojson"])["features"]), 2)
        self.assertNotIn("warning", out)

    def test_today_missing_early_is_normal(self):
        out = self.run_at(datetime(2026, 12, 26, 2, tzinfo=timezone.utc), have_today=False)
        self.assertEqual(len(json.loads(out["geojson"])["features"]), 1)
        self.assertNotIn("warning", out)

    def test_today_missing_later_fails(self):
        with self.assertRaisesRegex(RuntimeError, "today's HMS fire file"):
            self.run_at(datetime(2026, 12, 26, 15, tzinfo=timezone.utc), have_today=False)

    def test_yesterday_missing_is_partial(self):
        out = self.run_at(datetime(2026, 12, 26, 15, tzinfo=timezone.utc), have_yesterday=False)
        coll = json.loads(out["geojson"])
        self.assertIn("yesterday", coll["partial"])
        self.assertEqual(out["warning"], coll["partial"])


class FirmsSatellites(unittest.TestCase):
    def test_missing_satellite_is_flagged(self):
        now = datetime.now(timezone.utc) - timedelta(hours=1)
        csv_text = ("latitude,longitude,acq_date,acq_time,frp,confidence,daynight\n"
                    f"40.0,-100.0,{now:%Y-%m-%d},{now:%H%M},5.0,n,D\n").encode()

        def fake_get(url, timeout=40, **_):
            if "suomi-npp" in url:
                raise OSError("HTTP Error 503")
            return csv_text

        with mock.patch.object(hazards, "http_get", fake_get):
            out = hazards.build_hotspots()
        coll = json.loads(out["geojson"])
        self.assertEqual(len(coll["features"]), 2)
        self.assertEqual(coll["partial"], "S-NPP VIIRS unavailable")
        self.assertEqual(out["warning"], coll["partial"])

    def test_all_satellites_ok(self):
        with mock.patch.object(hazards, "http_get", lambda *a, **k: b"latitude,longitude,acq_date,acq_time\n"):
            out = hazards.build_hotspots()
        self.assertNotIn("partial", json.loads(out["geojson"]))
        self.assertNotIn("warning", out)


if __name__ == "__main__":
    unittest.main()
