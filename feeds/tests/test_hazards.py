"""Unit tests for the NHC outlook job: the formation chance label is a bare
number (the app adds the %), whatever form the service sends it in; the
structured fields; and the GTWO text attached to each area.

Run from the repo root:  python3 -m unittest discover -s feeds/tests
"""
import json
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from stratoform_feeds import hazards  # noqa: E402


class PercentNumber(unittest.TestCase):
    def test_forms(self):
        self.assertEqual(hazards._percent_number("10%"), "10")
        self.assertEqual(hazards._percent_number(" 10 % "), "10")
        self.assertEqual(hazards._percent_number("10"), "10")
        self.assertEqual(hazards._percent_number(10), "10")
        self.assertEqual(hazards._percent_number(12.5), "12.5")
        self.assertEqual(hazards._percent_number("0%"), "0")

    def test_no_number(self):
        for v in (None, "", "%", "n/a"):
            self.assertEqual(hazards._percent_number(v), "")


class NhcOutlook(unittest.TestCase):
    def build(self, props, gtwo=None, gtwo_error=None):
        """Run the job on one area; returns (area properties, collection)."""
        area = {"type": "Feature", "properties": props,
                "geometry": {"type": "Polygon", "coordinates": [[[-50, 20], [-49, 20], [-49, 21], [-50, 20]]]}}
        captured = {}

        def fake_arcgis(url):
            return [area] if url.endswith("/3") else []

        def fake_out(collection):
            captured["fc"] = collection
            return collection

        def fake_gtwo(basin):
            if gtwo_error:
                raise gtwo_error
            return gtwo or []

        with mock.patch.object(hazards, "arcgis", fake_arcgis), \
                mock.patch.object(hazards, "fetch_gtwo", fake_gtwo), \
                mock.patch.object(hazards, "_partial_out", fake_out):
            hazards.build_nhc_outlook()
        return captured["fc"]["features"][0]["properties"], captured["fc"]

    def test_percent_sign_from_service(self):
        p, _ = self.build({"basin": "Atlantic", "prob2day": "10%", "risk2day": "Low",
                           "prob7day": "10%", "risk7day": "Low"})
        self.assertEqual(p["_label"], "10")
        self.assertIn("2-day formation chance 10% (Low)", p["_body"])
        self.assertIn("7-day formation chance 10% (Low)", p["_body"])
        self.assertNotIn("%%", json.dumps(p))

    def test_bare_number_from_service(self):
        p, _ = self.build({"basin": "Atlantic", "prob7day": "40", "risk7day": "Medium"})
        self.assertEqual(p["_label"], "40")
        self.assertIn("7-day formation chance 40% (Medium)", p["_body"])
        self.assertEqual(p["_color"], "#ff8c00")
        self.assertEqual(p["prob7day"], 40)
        self.assertNotIn("prob2day", p)
        self.assertNotIn("risk2day", p)

    def test_structured_fields(self):
        p, _ = self.build({"basin": "Atlantic", "prob2day": "10%", "risk2day": "Low",
                           "prob7day": "30%", "risk7day": "Low", "idp_filedate": "1798387405000"})
        self.assertEqual(p["basin"], "Atlantic")
        self.assertEqual(p["prob2day"], 10)
        self.assertEqual(p["prob7day"], 30)
        self.assertEqual(p["risk2day"], "Low")
        self.assertEqual(p["risk7day"], "Low")
        self.assertEqual(p["issued"], "2026-12-27T16:03:25Z")

    def test_gtwo_text_attached_by_position(self):
        near = {"kind": "area", "centre": (-49.6, 20.4),
                "data": {"Disturbance": "1", "Discussion": AL95_TEXT}}
        far = {"kind": "area", "centre": (-30.0, 10.0),
               "data": {"Disturbance": "2", "Discussion": "2. Elsewhere: text."}}
        p, out = self.build({"basin": "Atlantic", "prob7day": "10%", "risk7day": "Low"},
                            gtwo=[far, near])
        self.assertEqual(p["disturbance"], "1")
        self.assertEqual(p["system"], "Central Subtropical Atlantic")
        self.assertEqual(p["invest"], "AL95")
        self.assertTrue(p["summary"].startswith("A gale-force non-tropical low"))
        self.assertNotIn("Formation chance", p["summary"])
        self.assertIn("Formation chance through 7 days...low...10 percent.", p["discussion"])
        self.assertEqual(p["next_outlook"], "11 AM EST (1600 UTC) Monday")
        self.assertNotIn("partial", out)

    def test_gtwo_too_far_is_not_attached(self):
        far = {"kind": "area", "centre": (-30.0, 10.0),
               "data": {"Disturbance": "2", "Discussion": AL95_TEXT}}
        p, _ = self.build({"basin": "Atlantic", "prob7day": "10%"}, gtwo=[far])
        for key in ("disturbance", "system", "invest", "summary", "discussion"):
            self.assertNotIn(key, p)

    def test_gtwo_failure_keeps_outlook_and_flags_partial(self):
        p, out = self.build({"basin": "Atlantic", "prob7day": "10%", "risk7day": "Low"},
                            gtwo_error=OSError("timed out"))
        self.assertEqual(p["prob7day"], 10)
        self.assertNotIn("discussion", p)
        self.assertEqual(out["partial"], "NHC outlook text unavailable for Atlantic")


AL95_TEXT = (
    "1. Central Subtropical Atlantic (AL95): A gale-force non-tropical low pressure system is "
    "currently located  more than 1000 miles to the northeast of the northern Leeward  Islands. "
    "The next Special Tropical Weather  Outlook will be issued by 11 AM EST (1600 UTC) Monday. "
    "\n Formation chance through 48 hours...low...10 percent. "
    "\n Formation chance through 7 days...low...10 percent. ")


class SplitDiscussion(unittest.TestCase):
    def test_al95(self):
        name, invest, summary, full, nxt = hazards.split_discussion(AL95_TEXT)
        self.assertEqual(name, "Central Subtropical Atlantic")
        self.assertEqual(invest, "AL95")
        self.assertIn("more than 1000 miles to the northeast of the northern Leeward Islands.", summary)
        self.assertNotIn("Formation chance", summary)
        self.assertEqual(full.count("\n"), 2)
        self.assertEqual(nxt, "11 AM EST (1600 UTC) Monday")

    def test_no_heading_no_invest(self):
        name, invest, summary, _, nxt = hazards.split_discussion("Showers are disorganized.")
        self.assertEqual((name, invest, nxt), ("", "", ""))
        self.assertEqual(summary, "Showers are disorganized.")

    def test_heading_without_invest(self):
        name, invest, _, _, _ = hazards.split_discussion("2. Southwestern Caribbean Sea: A broad low.")
        self.assertEqual((name, invest), ("Southwestern Caribbean Sea", ""))

    def test_empty(self):
        self.assertEqual(hazards.split_discussion(None), ("", "", "", "", ""))


GTWO_KML = b"""<?xml version="1.0" encoding="UTF-8"?>
<kml xmlns="http://www.opengis.net/kml/2.2"><Document><Folder>
<Placemark><name>Area 1</name>
<ExtendedData><Data name="Disturbance"><value>1</value></Data>
<Data name="Discussion"><value>1. Somewhere (AL95): Text.</value></Data></ExtendedData>
<Polygon><outerBoundaryIs><LinearRing><coordinates>-50,20,0 -48,20,0 -48,22,0 -50,22,0</coordinates></LinearRing></outerBoundaryIs></Polygon>
</Placemark>
<Placemark><name>X</name><ExtendedData><Data name="Disturbance"><value>1</value></Data></ExtendedData>
<Point><coordinates>-49.5,21.2,0</coordinates></Point></Placemark>
<Placemark><name>Caption only</name><Point><coordinates>-40,30,0</coordinates></Point></Placemark>
</Folder></Document></kml>"""


class ParseGtwo(unittest.TestCase):
    def test_placemarks(self):
        marks = hazards.parse_gtwo_kml(GTWO_KML)
        self.assertEqual([m["kind"] for m in marks], ["area", "point"])
        self.assertEqual(marks[0]["data"]["Disturbance"], "1")
        self.assertAlmostEqual(marks[0]["centre"][0], -49.0)
        self.assertAlmostEqual(marks[0]["centre"][1], 21.0)
        self.assertEqual(marks[1]["centre"], (-49.5, 21.2))


if __name__ == "__main__":
    unittest.main()
