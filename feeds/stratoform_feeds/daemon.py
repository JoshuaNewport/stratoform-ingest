"""stratoform-feeds: keeps the extra map layers on disk.

Each job runs on its own interval in a small thread pool and writes its
outputs atomically under the data root, which the data server reads:

    <root>/latest/<id>.geojson          vector layers
    <root>/status.json                  last attempt / success / failure per job
    <root>/cache/                       slow-changing inputs (boundaries)
    <root>/glm/YYYYMMDD_HH0000.json.gz  GLM lightning, one file per UTC hour, last 24 h
    <root>/swpc/                        NOAA SWPC aurora / Kp / solar wind (swpc.py)
    <root>/verify/                      model verification at METAR sites (verify.py)
    <root>/places/index.json            place and ZIP index for place search (places.py)

The data root is chosen like the other ingest daemons (docs/PORTS_AND_ENV.md):
--data-dir, else $SC_DATA_ROOT/feeds, else /srv/stratoform/data/feeds when
writable, else $XDG_DATA_HOME/stratoform-ingest/feeds. It is marked with a
.owner file holding "feeds".
"""

import argparse
import json
import logging
import os
import shutil
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from pathlib import Path

from . import aviation, boundaries, glm, hazards, swpc, verify, airquality, smoke, outages, places
from .common import iso_now, read_generated, stamp_generated, write_atomic

log = logging.getLogger("feeds")

OWNER = "feeds"
OTHER_OWNERS = ("l2", "l3", "mrms", "models")
RETRY_AFTER = 120  # seconds before a failed job runs again, unless the job sets its own


def _writable(path):
    try:
        path.mkdir(parents=True, exist_ok=True)
        probe = path / ".write_test"
        probe.write_text("")
        probe.unlink()
        return True
    except OSError:
        return False


def resolve_root(arg):
    if arg:
        return Path(arg).expanduser(), "--data-dir"
    env = os.environ.get("SC_DATA_ROOT", "").strip()
    if env:
        return Path(env) / OWNER, "SC_DATA_ROOT"
    srv = Path("/srv/stratoform/data")
    if _writable(srv):
        return srv / OWNER, "/srv/stratoform/data is writable"
    xdg = os.environ.get("XDG_DATA_HOME", "").strip()
    base = Path(xdg) if xdg else Path.home() / ".local" / "share"
    return base / "stratoform-ingest" / OWNER, "XDG fallback"


def claim_root(root):
    """Refuses a directory another daemon owns, or one inside/around one."""
    root.mkdir(parents=True, exist_ok=True)
    owner_file = root / ".owner"
    if owner_file.exists():
        owner = owner_file.read_text().strip()
        if owner != OWNER:
            sys.exit(f"stratoform-feeds: {root} belongs to '{owner}', refusing to start")
    for parent in root.resolve().parents:
        o = parent / ".owner"
        if o.exists() and o.read_text().strip() in OTHER_OWNERS:
            sys.exit(f"stratoform-feeds: {root} is inside {parent} ({o.read_text().strip()}), refusing to start")
    for sub in list(root.glob("*/.owner")) + list(root.glob("*/*/.owner")):
        if sub.read_text().strip() in OTHER_OWNERS:
            sys.exit(f"stratoform-feeds: {root} contains another daemon's directory {sub.parent}")
    owner_file.write_text(OWNER + "\n")


class Runner:
    def __init__(self, root, workers):
        self.root = root
        self.latest = root / "latest"
        self.latest.mkdir(parents=True, exist_ok=True)
        # Kept across restarts, so a job that failed before a restart (and its
        # last success) is still visible until it runs again.
        self.status = self._load_status()
        self.status_lock = threading.Lock()
        self.pool = ThreadPoolExecutor(max_workers=workers, thread_name_prefix="feed")
        self.jobs = []      # [fid, interval, fn, next_due, running]
        # A JOBS entry may add a fourth item: seconds to wait before retrying
        # a failed run (default: the interval, at most RETRY_AFTER). Sources
        # that ask to be polled rarely set it to their interval.
        self.retry = {}
        for module in (aviation, hazards, glm, boundaries, swpc, verify, smoke, airquality, outages, places):
            for fid, interval, fn, *rest in module.JOBS:
                self.jobs.append([fid, interval, fn, 0.0, False])
                if rest:
                    self.retry[fid] = rest[0]

    def _load_status(self):
        try:
            data = json.loads((self.root / "status.json").read_text())
            return data if isinstance(data, dict) else {}
        except (OSError, ValueError):
            return {}

    def _record(self, fid, ok, detail, seconds, warning=None, generated=None):
        now = iso_now()
        with self.status_lock:
            st = self.status.setdefault(fid, {})
            st["lastAttempt"] = now
            st["seconds"] = round(seconds, 1)
            if ok:
                st["lastSuccess"] = now
                st.pop("error", None)
                st.pop("failures", None)
                if generated:
                    st["generated"] = generated
                # A success that is missing some of its sources.
                if warning:
                    st["warning"] = str(warning)[:300]
                else:
                    st.pop("warning", None)
            else:
                # The job's last output stays on disk with its old "generated".
                st["error"] = str(detail)[:300]
                st["lastFailure"] = now
                st["failures"] = st.get("failures", 0) + 1
            # Serialize and write under the lock: other threads mutate the
            # per-job dicts, and two writers must not interleave.
            body = json.dumps(self.status, separators=(",", ":")).encode()
            write_atomic(self.root / "status.json", body)

    def _write(self, fid, out):
        """Writes the job's GeoJSON with a "generated" stamp in its tail (the
        app reads it to show the layer's age). Returns the stamp."""
        if "geojson" not in out:
            return None
        body = stamp_generated(out["geojson"], out.get("generated"))
        write_atomic(self.latest / f"{fid}.geojson", body)
        return read_generated(body)

    def _run(self, job):
        fid, _interval, fn = job[0], job[1], job[2]
        t0 = time.time()
        try:
            out = fn()
            warning, generated = None, None
            if isinstance(out, dict):
                generated = self._write(fid, out)
                warning = out.get("warning")
            self._record(fid, True, out if isinstance(out, str) else "", time.time() - t0, warning,
                         generated)
            log.info("%s done in %.1fs%s", fid, time.time() - t0,
                     f" ({out})" if isinstance(out, str) else "")
            if warning:
                log.warning("%s partial: %s", fid, warning)
        except Exception as e:  # noqa: BLE001 - upstream failures vary widely
            log.warning("%s failed after %.1fs: %s", fid, time.time() - t0, e)
            self._record(fid, False, e, time.time() - t0)
            # Retry sooner than the full interval, but not in a tight loop.
            job[3] = time.time() + self.retry.get(fid, min(job[1], RETRY_AFTER))
        finally:
            job[4] = False

    def sweep(self):
        """Delete what no job writes any more, so the root only holds what
        the app can use: files in latest/ that are not a current layer
        (raster PNG/JSON/NPY and HRRR runs of older versions), the old
        models/ tree, cache files past their 30 days, and temp files left by
        an interrupted write."""
        ids = {j[0] for j in self.jobs}
        now = time.time()
        removed, freed = 0, 0

        def drop(path):
            nonlocal removed, freed
            try:
                if path.is_dir() and not path.is_symlink():
                    freed += sum(f.stat().st_size for f in path.rglob("*") if f.is_file())
                    shutil.rmtree(path)
                else:
                    freed += path.stat().st_size
                    path.unlink()
                removed += 1
            except OSError as e:
                log.warning("sweep: could not remove %s: %s", path, e)

        for f in self.latest.iterdir():
            stale_tmp = f.name.endswith(".tmp") and now - f.stat().st_mtime > 3600
            if stale_tmp or (not f.name.endswith(".tmp") and
                             not (f.suffix == ".geojson" and f.stem in ids)):
                drop(f)
        if (self.root / "models").exists():
            drop(self.root / "models")
        cache = self.root / "cache"
        if cache.is_dir():
            for f in cache.iterdir():
                if f.is_file() and now - f.stat().st_mtime > 31 * 86400:
                    drop(f)
        with self.status_lock:
            for fid in [k for k in self.status if k not in ids]:
                del self.status[fid]
        if removed:
            log.info("sweep: removed %d stale file(s), %.0f MB", removed, freed / 1e6)

    def loop(self, only=None, once=False):
        if only:
            # A job id, or its group ("swpc" runs swpc_ovation, swpc_rtsw, swpc_kp).
            self.jobs = [j for j in self.jobs if j[0] in only or j[0].split("_")[0] in only]
        else:
            self.sweep()   # with --only the other layers' files are not stale
        futures = []
        next_sweep = time.time() + 3600
        while True:
            now = time.time()
            if not only and now >= next_sweep:
                self.sweep()
                next_sweep = now + 3600
            for job in self.jobs:
                if not job[4] and now >= job[3]:
                    job[4] = True
                    job[3] = now + job[1]
                    future = self.pool.submit(self._run, job)
                    if once:
                        futures.append(future)
            if once:
                for f in futures:
                    f.result()
                return
            time.sleep(2)


def main(argv=None):
    ap = argparse.ArgumentParser(prog="stratoform-feeds", description=__doc__.split("\n")[0])
    ap.add_argument("--data-dir", help="directory to write (default: see docs/PORTS_AND_ENV.md)")
    ap.add_argument("--workers", type=int, default=int(os.environ.get("SC_FEEDS_WORKERS", "4")),
                    help="jobs that may run at once (default 4)")
    ap.add_argument("--only", help="comma-separated job ids to run (testing)")
    ap.add_argument("--once", action="store_true", help="run each job once and exit")
    ap.add_argument("--list", action="store_true", help="list the jobs and exit")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args(argv)

    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")
    if args.list:
        for module in (aviation, hazards, glm, boundaries, swpc, verify, smoke, airquality, outages, places):
            for fid, interval, _fn, *_retry in module.JOBS:
                print(f"{fid:20s} every {interval}s")
        return 0

    root, why = resolve_root(args.data_dir)
    claim_root(root)
    log.info("data root %s (%s)", root, why)
    boundaries.CACHE_DIR = root / "cache"
    airquality.CACHE_DIR = root / "cache"
    outages.CACHE_DIR = root / "cache"
    glm.DIR = root / "glm"
    glm.LATEST = root / "latest"
    swpc.DIR = root / "swpc"
    swpc.DIR.mkdir(parents=True, exist_ok=True)
    verify.DIR = root / "verify"
    places.DIR = root / "places"
    only = set(args.only.split(",")) if args.only else None
    Runner(root, max(1, args.workers)).loop(only, args.once)
    return 0
