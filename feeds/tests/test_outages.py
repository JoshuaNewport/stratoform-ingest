"""Unit tests for the power_outages job: county matching, source times,
coverage scope, failed and stale sources.

Fixtures in fixtures/outages/ are real replies recorded on 2026-12-28 around
14:47 UTC; counties.json is the Census 2024 county list for the states the
sources cover (geometry replaced by a point).

Run from the repo root:  python3 -m unittest discover -s feeds/tests
"""
import json
import sys
import tempfile
import unittest
from datetime import datetime, timezone
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from stratoform_feeds import outages as o  # noqa: E402
from stratoform_feeds.common import read_generated  # noqa: E402

FIX = Path(__file__).resolve().parent / "fixtures" / "outages"
NOW = datetime(2026, 12, 28, 15, 0, tzinfo=timezone.utc)
MEMA_MODIFIED = datetime(2026, 12, 28, 14, 45, 6, tzinfo=timezone.utc)


def load(name):
    return json.loads((FIX / name).read_text())


COUNTIES = o.Counties(load("counties.json"))


def as_geojson(name):
    """ArcGIS f=json fixture as the f=geojson features hazards.arcgis returns."""
    return [{"type": "Feature", "properties": f["attributes"], "geometry": None}
            for f in load(name)["features"]]


class FakeSources:
    """Answers the job's requests from the fixtures; `down` names sources that fail."""

    def __init__(self, down=()):
        self.down = set(down)

    def _check(self, sid):
        if sid in self.down:
            raise OSError(f"{sid} unreachable")

    def arcgis(self, url, **_params):
        if url == o.CALOES:
            self._check("caloes")
            return as_geojson("caloes_county.json")
        if url == o.DUKE:
            self._check("duke")
            return as_geojson("duke_county.json")
        raise AssertionError(url)

    def http_json(self, url, timeout=40):
        if url.startswith(o.CALOES + "?f=json"):
            self._check("caloes")
            return load("caloes_layer.json")
        if url.startswith(o.DUKE + "?f=json"):
            self._check("duke")
            return load("duke_layer.json")
        if url.startswith(o.MARYLAND):
            self._check("maryland")
            rows = load("maryland_county.json")
            if "max%28dt_stamp%29" in url:
                return [{"m": rows[0]["dt_stamp"]}]
            return rows
        raise AssertionError(url)

    def get_with_modified(self, url, timeout=30):
        self._check("mema")
        return (FIX / "mema.csv").read_bytes(), MEMA_MODIFIED


class JobCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        for p in (mock.patch.object(o, "CACHE_DIR", Path(self.tmp.name)),
                  mock.patch.object(o, "load_counties", lambda now=None: COUNTIES)):
            p.start()
            self.addCleanup(p.stop)

    def run_job(self, down=(), now=NOW):
        fake = FakeSources(down)
        with mock.patch.object(o, "arcgis", fake.arcgis), \
             mock.patch.object(o, "http_json", fake.http_json), \
             mock.patch.object(o, "_get_with_modified", fake.get_with_modified):
            out = o.build_power_outages(now)
        return out, json.loads(out["geojson"])


class CountyNames(unittest.TestCase):
    def test_baltimore_county_and_city_differ(self):
        self.assertEqual(COUNTIES.find("MD", "Baltimore"), "24005")
        self.assertEqual(COUNTIES.find("MD", "Baltimore City"), "24510")

    def test_punctuation_and_case(self):
        self.assertEqual(COUNTIES.find("MD", "St. Mary's"), "24037")
        self.assertEqual(COUNTIES.find("MD", "ST MARYS"), "24037")
        self.assertEqual(COUNTIES.find("FL", "DE SOTO"), COUNTIES.find("FL", "DeSoto"))
        self.assertIsNotNone(COUNTIES.find("FL", "DeSoto"))
        self.assertEqual(COUNTIES.find("NC", "MC DOWELL"), COUNTIES.find("NC", "McDowell"))

    def test_full_state_names(self):
        self.assertEqual(COUNTIES.find("NORTH CAROLINA", "WAKE"), "37183")
        self.assertEqual(COUNTIES.find("South Carolina", "Greenville"), "45045")

    def test_unknown(self):
        self.assertIsNone(COUNTIES.find("MD", "Atlantis"))
        self.assertIsNone(COUNTIES.find("ZZ", "Wake"))

    def test_every_recorded_county_matches(self):
        for f in load("caloes_county.json")["features"]:
            self.assertIsNotNone(COUNTIES.find("CA", f["attributes"]["NAME"]))
        for f in load("duke_county.json")["features"]:
            a = f["attributes"]
            self.assertIsNotNone(COUNTIES.find(a["STATE_NAME"], a["COUNTY_NAME"]), a)
        for r in load("maryland_county.json"):
            self.assertIsNotNone(COUNTIES.find("MD", r["area"]))


class Times(unittest.TestCase):
    def test_eastern_standard_and_daylight(self):
        self.assertEqual(o.iso(o.eastern("2026/12/28 09:40 am", "%Y/%m/%d %I:%M %p")),
                         "2026-12-28T14:40:00Z")
        self.assertEqual(o.iso(o.eastern("2026/07/04 12:05 pm", "%Y/%m/%d %I:%M %p")),
                         "2026-07-04T16:05:00Z")
        self.assertEqual(o.iso(o.eastern("2026-12-28T09:46:10", "%Y-%m-%dT%H:%M:%S")),
                         "2026-12-28T14:46:10Z")

    def test_eastern_across_dst_change(self):
        # 2026-03-08: 01:59 EST, then 03:00 EDT.
        self.assertEqual(o.iso(o.eastern("2026/03/08 01:59 am", "%Y/%m/%d %I:%M %p")),
                         "2026-03-08T06:59:00Z")
        self.assertEqual(o.iso(o.eastern("2026/03/08 03:00 am", "%Y/%m/%d %I:%M %p")),
                         "2026-03-08T07:00:00Z")
        # 2026-11-01: 01:30 happens twice; the first (EDT) is taken.
        self.assertEqual(o.iso(o.eastern("2026/11/01 01:30 am", "%Y/%m/%d %I:%M %p")),
                         "2026-11-01T05:30:00Z")

    def test_duke_etr_is_utc(self):
        self.assertEqual(o.duke_etr("2026-12-28 15:00:00"), "2026-12-28T15:00:00Z")
        self.assertIsNone(o.duke_etr(None))
        self.assertIsNone(o.duke_etr("soon"))


class Mema(unittest.TestCase):
    def test_counties_and_zeros(self):
        res = o.parse_mema((FIX / "mema.csv").read_text(), MEMA_MODIFIED, COUNTIES)
        self.assertEqual(len(res["rows"]), 14)          # every Massachusetts county
        self.assertEqual(res["unmatched"], [])
        by = {r["geoid"]: r for r in res["rows"]}
        self.assertEqual(sum(r["out"] for r in res["rows"]), 523)
        # Hampshire County (25015) has no rows: zero, at the file's time.
        self.assertEqual(by["25015"]["out"], 0)
        self.assertEqual(by["25015"]["asOf"], "2026-12-28T14:45:06Z")
        self.assertEqual(res["asOf"], "2026-12-28T14:40:00Z")   # oldest row

    def test_changed_columns_fail(self):
        with self.assertRaises(RuntimeError):
            o.parse_mema("Town,Customers\nBOSTON,5\n", MEMA_MODIFIED, COUNTIES)

    def test_unknown_county_reported(self):
        text = ("Town,County,MEMA Region,Utility,Total Customers,Without Power,"
                "Percent Without Power,Notes,Last Updated\n"
                "NOWHERE,ATLANTIS,1,National Grid,10,5,50.0,\"\",2026/12/28 09:40 am\n")
        res = o.parse_mema(text, MEMA_MODIFIED, COUNTIES)
        self.assertEqual(res["unmatched"], ["ATLANTIS, MA (NOWHERE)"])
        self.assertEqual(sum(r["out"] for r in res["rows"]), 0)


def row(geoid, out, served=None, as_of="2026-12-28T14:45:00Z"):
    return {"geoid": geoid, "out": out, "served": served, "asOf": as_of, "etr": None}


class Merge(unittest.TestCase):
    def test_complete_source_replaces_partial(self):
        res = {"maryland": {"rows": [row("24005", 100, 1000)]},
               "duke": {"rows": [row("24005", 40, 400)]}}
        [f] = o.merge(COUNTIES, res, NOW)
        p = f["properties"]
        self.assertEqual((p["customersOut"], p["customersServed"], p["source"]), (100, 1000, "maryland"))

    def test_partial_sources_add_up(self):
        res = {"caloes": {"rows": [row("06037", 10)]},
               "duke": {"rows": [row("06037", 5, 50)]}}
        [f] = o.merge(COUNTIES, res, NOW)
        p = f["properties"]
        self.assertEqual(p["customersOut"], 15)
        self.assertIsNone(p["customersServed"])    # Cal OES gives no served count
        self.assertIn("Duke Energy", p["credit"])
        self.assertIn("Cal OES", p["credit"])

    def test_stale_row(self):
        [f] = o.merge(COUNTIES, {"duke": {"rows": [row("37183", 3, 300, "2026-12-28T13:30:00Z")]}}, NOW)
        self.assertTrue(f["properties"]["stale"])
        self.assertIn("Delayed", f["properties"]["_body"])

    def test_colors(self):
        self.assertEqual(o.out_color(0), "#6b7785")
        self.assertEqual(o.out_color(99), "#ffe27a")
        self.assertEqual(o.out_color(100), "#ffb347")
        self.assertEqual(o.out_color(10 ** 6), "#a3122a")


class Polling(unittest.TestCase):
    def test_every_30_minutes_and_no_quick_retry(self):
        [(fid, interval, _fn, retry)] = o.JOBS
        self.assertEqual((fid, interval, retry), ("power_outages", 1800, 1800))


class Job(JobCase):
    def test_all_sources(self):
        out, col = self.run_job()
        self.assertNotIn("partial", col)
        self.assertNotIn("warning", out)
        feats = col["features"]
        by_src = {}
        for f in feats:
            by_src.setdefault(f["properties"]["source"], []).append(f["properties"])
        self.assertEqual(len(by_src["caloes"]), 58)
        self.assertEqual(len(by_src["maryland"]), 24)
        self.assertEqual(len(by_src["mema"]), 14)
        self.assertEqual(len(by_src["duke"]), 324)
        self.assertEqual(sum(p["customersOut"] for p in by_src["maryland"]), 27972)
        for p in by_src["duke"]:
            self.assertEqual(p["credit"], "Duke Energy")
            self.assertEqual(p["scope"], "Duke Energy customers only")
        self.assertTrue(all(not p["stale"] for p in sum(by_src.values(), [])))
        self.assertEqual(col["credits"], ["State of Maryland", "Cal OES",
                                          "Massachusetts Emergency Management Agency", "Duke Energy"])
        self.assertIn("does not mean no outages", col["coverage"])
        self.assertTrue(all(col["sources"][s]["ok"] for s in o.SOURCE_ORDER))
        self.assertIsNotNone(read_generated(out["geojson"]))

    def test_failed_source_keeps_last_good(self):
        self.run_job()
        out, col = self.run_job(down={"duke"})
        duke = [f for f in col["features"] if f["properties"]["source"] == "duke"]
        self.assertEqual(len(duke), 324)
        self.assertFalse(col["sources"]["duke"]["ok"])
        self.assertTrue(col["sources"]["duke"]["lastGood"])
        self.assertIn("Duke Energy failed", col["partial"])
        self.assertEqual(out["warning"], col["partial"])

    def test_failed_source_without_history_is_left_out(self):
        out, col = self.run_job(down={"mema"})
        self.assertFalse(any(f["properties"]["source"] == "mema" for f in col["features"]))
        self.assertIn("no earlier data", col["partial"])
        self.assertNotIn("Massachusetts Emergency Management Agency", col["credits"])

    def test_old_data_marked_stale(self):
        later = datetime(2026, 12, 28, 16, 30, tzinfo=timezone.utc)
        out, col = self.run_job(now=later)
        self.assertTrue(all(f["properties"]["stale"] for f in col["features"]))
        self.assertIn("data is from", col["partial"])

    def test_every_source_down_fails(self):
        with self.assertRaises(RuntimeError):
            self.run_job(down=set(o.SOURCE_ORDER))

    def test_too_few_counties_fails_source(self):
        fake = FakeSources()
        short = as_geojson("duke_county.json")[:10]
        with mock.patch.object(o, "arcgis", lambda url, **k: short if url == o.DUKE else fake.arcgis(url)), \
             mock.patch.object(o, "http_json", fake.http_json), \
             mock.patch.object(o, "_get_with_modified", fake.get_with_modified):
            col = json.loads(o.build_power_outages(NOW)["geojson"])
        self.assertFalse(col["sources"]["duke"]["ok"])
        self.assertIn("only 10 counties", col["sources"]["duke"]["error"])


if __name__ == "__main__":
    unittest.main()
