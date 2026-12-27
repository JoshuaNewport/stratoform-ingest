"""Unit tests for the NHC outlook job: the formation chance label is a bare
number (the app adds the %), whatever form the service sends it in.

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
    def build(self, props):
        area = {"type": "Feature", "properties": props,
                "geometry": {"type": "Polygon", "coordinates": [[[-50, 20], [-49, 20], [-49, 21], [-50, 20]]]}}
        captured = {}

        def fake_arcgis(url):
            return [area] if url.endswith("3") else []

        def fake_out(collection):
            captured["fc"] = collection
            return collection

        with mock.patch.object(hazards, "arcgis", fake_arcgis), \
                mock.patch.object(hazards, "_geojson_out", fake_out):
            hazards.build_nhc_outlook()
        return captured["fc"]["features"][0]["properties"]

    def test_percent_sign_from_service(self):
        p = self.build({"basin": "Atlantic", "prob2day": "10%", "risk2day": "Low",
                        "prob7day": "10%", "risk7day": "Low"})
        self.assertEqual(p["_label"], "10")
        self.assertIn("2-day formation chance 10% (Low)", p["_body"])
        self.assertIn("7-day formation chance 10% (Low)", p["_body"])
        self.assertNotIn("%%", json.dumps(p))

    def test_bare_number_from_service(self):
        p = self.build({"basin": "Atlantic", "prob7day": "40", "risk7day": "Medium"})
        self.assertEqual(p["_label"], "40")
        self.assertIn("7-day formation chance 40% (Medium)", p["_body"])
        self.assertEqual(p["_color"], "#ff8c00")


if __name__ == "__main__":
    unittest.main()
