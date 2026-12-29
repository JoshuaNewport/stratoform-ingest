"""Unit tests for the place and ZIP index (places job): name cleanup, ZIP
labels from the relationship file and the nearest-place fallback, and
recentring a place whose Gazetteer point is far from its own ZIPs.

Run from the repo root:  python3 -m unittest discover -s feeds/tests
"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from stratoform_feeds import places as pl  # noqa: E402

PLACE_HEAD = "USPS|GEOID|GEOIDFQ|ANSICODE|NAME|LSAD|FUNCSTAT|ALAND|AWATER|ALAND_SQMI|AWATER_SQMI|INTPTLAT|INTPTLONG"
# San Francisco's Gazetteer point is out by the Farallon Islands (real value).
PLACES = "\n".join([
    PLACE_HEAD,
    "CA|0667000|x|x|San Francisco city|25|A|121485|0|46.685|0|37.727239|-123.032229",
    "CA|0617918|x|x|Daly City city|25|A|19813|0|7.65|0|37.701698|-122.465028",
    "TN|4752006|x|x|Nashville-Davidson metropolitan government (balance)|00|F|1|0|475.61|0|36.171800|-86.785000",
    "HI|1571550|x|x|Urban Honolulu CDP|57|S|1|0|60.622|0|21.324300|-157.847600",
    "NV|3209700|x|x|Carson City|00|A|1|0|144.534|0|39.153100|-119.747400",
    "CA|0680000|x|x|Truckee town|43|A|1|0|32.331|0|39.350500|-120.193900",
])
ZCTA_HEAD = "GEOID|GEOIDFQ|ALAND|AWATER|ALAND_SQMI|AWATER_SQMI|INTPTLAT|INTPTLONG"
ZCTAS = "\n".join([
    ZCTA_HEAD,
    "94103|x|1|0|1.374|0|37.773|-122.4113",
    "94110|x|1|0|2.0|0|37.7487|-122.4152",
    "94014|x|1|0|4.0|0|37.6997|-122.4521",
    "96161|x|1|0|262.6|0|39.3477|-120.2247",
    "96162|x|1|0|1.0|0|39.40|-120.20",        # not in the relationship file
])
REL_HEAD = ("OID_ZCTA5_20|GEOID_ZCTA5_20|NAMELSAD_ZCTA5_20|AREALAND_ZCTA5_20|AREAWATER_ZCTA5_20|MTFCC_ZCTA5_20|"
            "CLASSFP_ZCTA5_20|FUNCSTAT_ZCTA5_20|OID_PLACE_20|GEOID_PLACE_20|NAMELSAD_PLACE_20|AREALAND_PLACE_20|"
            "AREAWATER_PLACE_20|MTFCC_PLACE_20|CLASSFP_PLACE_20|FUNCSTAT_PLACE_20|AREALAND_PART|AREAWATER_PART")
REL = "\n".join([
    "\ufeff" + REL_HEAD,
    "1|94103|ZCTA5 94103|3558325|0|G6350|B5|S|2|0667000|San Francisco city|1|1|G4110|C1|A|3558325|0",
    "1|94110|ZCTA5 94110|5000000|0|G6350|B5|S|2|0667000|San Francisco city|1|1|G4110|C1|A|5000000|0",
    # 94014 is mostly Daly City, a little of it San Francisco.
    "1|94014|ZCTA5 94014|10000000|0|G6350|B5|S|2|0617918|Daly City city|1|1|G4110|C1|A|8000000|0",
    "1|94014|ZCTA5 94014|10000000|0|G6350|B5|S|2|0667000|San Francisco city|1|1|G4110|C1|A|2000000|0",
    "1|96161|ZCTA5 96161|680000000|0|G6350|B5|S|2|0680000|Truckee town|1|1|G4110|C1|A|80000000|0",
    # Land outside any ZCTA.
    "||||||||2|0680000|Truckee town|1|1|G4110|C1|A|5|0",
])


class CleanName(unittest.TestCase):
    def test_suffixes(self):
        self.assertEqual(pl.clean_name("Denver city"), ("Denver", "city"))
        self.assertEqual(pl.clean_name("Truckee town"), ("Truckee", "town"))
        self.assertEqual(pl.clean_name("Urban Honolulu CDP"), ("Urban Honolulu", "community"))
        self.assertEqual(pl.clean_name("Juneau city and borough"), ("Juneau", "city"))
        self.assertEqual(pl.clean_name("Nashville-Davidson metropolitan government (balance)"),
                         ("Nashville-Davidson", "city"))
        self.assertEqual(pl.clean_name("Aguada zona urbana"), ("Aguada", "community"))

    def test_no_suffix(self):
        self.assertEqual(pl.clean_name("Carson City"), ("Carson City", "place"))

    def test_parse_places(self):
        rows, geoids = pl.parse_places(PLACES)
        self.assertEqual(len(rows), 6)
        byname = {r[0]: r for r in rows}
        self.assertEqual(byname["Carson City"][4], "city")            # incorporated, no suffix
        self.assertEqual(byname["Urban Honolulu"][4:], ["community", 60.622, 0])
        self.assertEqual(byname["Nashville-Davidson"][6], 1)          # FUNCSTAT F counts as incorporated
        self.assertEqual(geoids[0], "0667000")

    def test_tab_separated(self):
        rows, _ = pl.parse_places(PLACES.replace("|", "\t"))
        self.assertEqual(len(rows), 6)


class Index(unittest.TestCase):
    def setUp(self):
        self.places, self.zips, self.moved = pl.build_index(PLACES, ZCTAS, REL)
        self.zipmap = {z[0]: z for z in self.zips}

    def test_zip_takes_the_place_with_most_land(self):
        self.assertEqual(self.zipmap["94103"][4:], ["San Francisco", "CA", 0.0])
        self.assertEqual(self.zipmap["94014"][4:6], ["Daly City", "CA"])
        self.assertEqual(self.zipmap["96161"][4:6], ["Truckee", "CA"])

    def test_zip_outside_places_uses_nearest(self):
        z = self.zipmap["96162"]
        self.assertEqual(z[4:6], ["Truckee", "CA"])
        self.assertGreaterEqual(z[6], 0.0)

    def test_san_francisco_is_recentred_on_land(self):
        sf = next(p for p in self.places if p[0] == "San Francisco")
        self.assertGreater(sf[3], -122.6)      # was -123.03, in the ocean
        self.assertLess(abs(sf[2] - 37.76), 0.05)
        self.assertGreaterEqual(self.moved, 1)

    def test_partly_covered_zip_does_not_move_a_place(self):
        # 94014 is only 20% San Francisco, so it is not part of SF's centre;
        # Daly City's point is near its ZIP and stays.
        dc = next(p for p in self.places if p[0] == "Daly City")
        self.assertEqual(dc[2:4], [37.7017, -122.465])

    def test_without_relationship_file(self):
        places, zips, moved = pl.build_index(PLACES, ZCTAS, None)
        self.assertEqual(moved, 0)
        self.assertEqual(len(zips), 5)
        self.assertTrue(all(z[4] for z in zips))


if __name__ == "__main__":
    unittest.main()
