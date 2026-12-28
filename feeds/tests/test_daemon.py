"""Unit tests for the daemon's output bookkeeping: the "generated" stamp the
app reads from the tail of every feed file, status.json on failure, and
status.json writes from many worker threads at once.

Run from the repo root:  python3 -m unittest discover -s feeds/tests
"""
import json
import sys
import tempfile
import time
import threading
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from stratoform_feeds import common, daemon  # noqa: E402
from stratoform_feeds.common import GENERATED_TAIL, read_generated, stamp_generated  # noqa: E402


def collection(n, **extra):
    col = common.fc([common.feature({"type": "Point", "coordinates": [i, i]}, _title=f"f{i}")
                     for i in range(n)])
    col.update(extra)
    return json.dumps(col, separators=(",", ":")).encode()


class StampTests(unittest.TestCase):
    def test_existing_stamp_kept(self):
        body = collection(50)
        self.assertIs(stamp_generated(body), body)
        self.assertEqual(read_generated(body), json.loads(body)["generated"])

    def test_restamp_in_place(self):
        body = collection(50, source="https://example.invalid/x.zip")
        out = stamp_generated(body, "2030-01-02T03:04:05Z")
        doc = json.loads(out)
        self.assertEqual(doc["generated"], "2030-01-02T03:04:05Z")
        self.assertEqual(doc["source"], "https://example.invalid/x.zip")
        self.assertEqual(len(doc["features"]), 50)
        self.assertEqual(read_generated(out), "2030-01-02T03:04:05Z")

    def test_missing_stamp_added_at_end(self):
        body = json.dumps({"type": "FeatureCollection", "features": []}).encode()
        out = stamp_generated(body)
        self.assertIsNotNone(read_generated(out))

    def test_stamp_far_from_end_is_moved_into_tail(self):
        # Something long after "generated" pushes it out of the tail the app reads.
        body = collection(5, partial="x" * (GENERATED_TAIL * 2))
        self.assertIsNone(read_generated(body))
        gen = json.loads(body)["generated"]
        out = stamp_generated(body)
        self.assertEqual(read_generated(out), gen)
        self.assertEqual(json.loads(out)["partial"], "x" * (GENERATED_TAIL * 2))


class RunnerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def runner(self, jobs):
        r = daemon.Runner(self.root, 2)
        r.jobs = [[fid, 60, fn, 0.0, False] for fid, fn in jobs]
        return r

    def status(self):
        return json.loads((self.root / "status.json").read_text())

    def test_failure_keeps_output_and_its_stamp(self):
        state = {"fail": False}

        def job():
            if state["fail"]:
                raise RuntimeError("upstream down")
            return {"geojson": collection(3)}

        r = self.runner([("sigmet", job)])
        r._run(r.jobs[0])
        path = self.root / "latest" / "sigmet.geojson"
        first = path.read_bytes()
        gen = read_generated(first)
        self.assertEqual(self.status()["sigmet"]["generated"], gen)

        state["fail"] = True
        r._run(r.jobs[0])
        r._run(r.jobs[0])
        self.assertEqual(path.read_bytes(), first)
        st = self.status()["sigmet"]
        self.assertEqual(st["error"], "upstream down")
        self.assertEqual(st["failures"], 2)
        self.assertIn("lastFailure", st)
        self.assertEqual(st["generated"], gen)

        state["fail"] = False
        r._run(r.jobs[0])
        st = self.status()["sigmet"]
        self.assertNotIn("error", st)
        self.assertNotIn("failures", st)

    def test_failed_job_retry_delay(self):
        def boom():
            raise RuntimeError("upstream down")
        r = self.runner([("sigmet", boom), ("power_outages", boom)])
        r.retry = {"power_outages": 1800}
        t0 = time.time()
        r._run(r.jobs[0])
        r._run(r.jobs[1])
        self.assertAlmostEqual(r.jobs[0][3] - t0, 60, delta=5)     # min(interval, RETRY_AFTER)
        self.assertAlmostEqual(r.jobs[1][3] - t0, 1800, delta=5)   # the job's own delay

    def test_jobs_with_retry_delay_load(self):
        r = daemon.Runner(self.root, 1)
        self.assertEqual(r.retry.get("power_outages"), 1800)
        self.assertIn("power_outages", [j[0] for j in r.jobs])

    def test_job_supplied_stamp(self):
        r = self.runner([("cwa", lambda: {"geojson": collection(2), "generated": "2031-05-06T07:08:09Z"})])
        r._run(r.jobs[0])
        self.assertEqual(read_generated((self.root / "latest" / "cwa.geojson").read_bytes()),
                         "2031-05-06T07:08:09Z")

    def test_status_survives_restart(self):
        r = self.runner([("pirep", lambda: (_ for _ in ()).throw(RuntimeError("boom")))])
        r._run(r.jobs[0])
        r2 = daemon.Runner(self.root, 1)
        self.assertEqual(r2.status["pirep"]["error"], "boom")

    def test_concurrent_records(self):
        r = self.runner([])
        errors = []

        def worker(k):
            try:
                for i in range(100):
                    r._record(f"job{k}_{i % 7}", i % 3 != 0, "err", 0.1, None, None)
            except Exception as e:  # noqa: BLE001
                errors.append(e)

        threads = [threading.Thread(target=worker, args=(k,)) for k in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])
        self.assertEqual(len(self.status()), 8 * 7)
        self.assertEqual(list(self.root.glob(".status.json.*")), [])


if __name__ == "__main__":
    unittest.main()
