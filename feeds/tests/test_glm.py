"""Unit tests for when a GLM hour file is final (glm._completion).

Run from the repo root:  python3 -m unittest discover -s feeds/tests
"""
import sys
import unittest
from datetime import timedelta
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from stratoform_feeds import glm  # noqa: E402


def keys(sat, n):
    return [("bucket", f"OR_GLM-L2-LCFA_{sat}_s2026361{i:07d}_e0_c0.nc", None) for i in range(n)]


class CompletionTests(unittest.TestCase):
    def test_both_full(self):
        listed = keys("G19", 180) + keys("G18", 180)
        done, sats, short = glm._completion(listed, [w[1] for w in listed], timedelta(minutes=6))
        self.assertTrue(done)
        self.assertEqual(sats, {"G19": 180, "G18": 180})
        self.assertEqual(short, [])

    def test_not_before_five_minutes(self):
        listed = keys("G19", 180) + keys("G18", 180)
        self.assertFalse(glm._completion(listed, [w[1] for w in listed], timedelta(minutes=2))[0])

    def test_one_satellite_missing_stays_open(self):
        # GOES-West bucket lists nothing (outage or late delivery): not final.
        listed = keys("G19", 180)
        done, _, short = glm._completion(listed, [w[1] for w in listed], timedelta(minutes=30))
        self.assertFalse(done)
        self.assertEqual(short, ["G18"])

    def test_one_satellite_partial_stays_open(self):
        listed = keys("G19", 180) + keys("G18", 90)
        self.assertFalse(glm._completion(listed, [w[1] for w in listed], timedelta(hours=1))[0])

    def test_gives_up_after_outage_and_says_so(self):
        listed = keys("G19", 180)
        done, sats, short = glm._completion(listed, [w[1] for w in listed], timedelta(hours=3, minutes=1))
        self.assertTrue(done)
        self.assertEqual(sats["G18"], 0)
        self.assertEqual(short, ["G18"])

    def test_missing_downloads_hold_hour_open(self):
        listed = keys("G19", 180) + keys("G18", 180)
        have = [w[1] for w in listed][:-5]
        self.assertFalse(glm._completion(listed, have, timedelta(minutes=30))[0])
        # ... until the give-up time, with 95 % in.
        self.assertTrue(glm._completion(listed, have, timedelta(hours=4))[0])

    def test_nothing_listed(self):
        self.assertFalse(glm._completion([], [], timedelta(hours=5))[0])


if __name__ == "__main__":
    unittest.main()
