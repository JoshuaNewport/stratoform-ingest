"""GOES-East/West GLM lightning flashes (public S3 buckets), kept on disk for
the last 24 hours.

Everything lives in <data root>/glm/, one gzipped JSON file per UTC hour:

    glm/YYYYMMDD_HH0000.json.gz
    {"hour": "2026-12-17T13:00:00Z", "complete": true, "files": 356, "count": 5120,
     "keys": [...GLM files already in it...],
     "t": [...], "lat": [...], "lon": [...], "r0": [...]}

Each flash has its time ("t", Unix seconds: the start of its 20 s GLM file),
position, and the radius of a circle as large as its footprint, in map
pixels at zoom 0 ("r0"; 512 px world), for the app's "real flash size"
option. Flashes east of 105 W come from GOES-East, west of it from GOES-West.

Every run adds the GLM files that appeared since the last run to the hour
they belong to; nothing is held in memory between runs. An hour is
"complete" once both satellites listed nearly a full hour (170 of 180 files
each) and it has every listed file; after 3 hours it is final with what the
buckets hold, and "short" names a satellite that fell short. Hours of the last
SC_FEEDS_GLM_HOURS (default 24) that are missing or incomplete, e.g. after a
restart, are downloaded a few at a time; older files are deleted. The data
server reads these files (/api/feeds/glm.geojson?since=&until=) and the app
picks the time window it shows.
"""

import gzip
import json
import os
import re
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone

from .common import *  # noqa: F401,F403
from .common import log

GLM_SATS = (("noaa-goes19", "G19"), ("noaa-goes18", "G18"))
GLM_HOURS = int(os.environ.get("SC_FEEDS_GLM_HOURS", "24"))
GLM_BACKFILL_PER_RUN = 3   # past hours downloaded per run
GLM_SPLIT_LON = -105.0     # east of this from GOES-East, west from GOES-West
# Each satellite writes a GLM file every 20 s: 180 an hour. An hour is final
# only once each satellite has listed nearly all of them, or after
# GLM_GIVE_UP_AFTER (a real outage), and then it says which one fell short.
GLM_FILES_PER_SAT = 170
GLM_GIVE_UP_AFTER = timedelta(hours=3)
DIR = None                 # set by the daemon: <data root>/glm
LATEST = None              # set by the daemon: <data root>/latest
_NC_LOCK = threading.Lock()


def _hour_keys(bucket, h):
    """(bucket, key, start) of every GLM file that starts in UTC hour h."""
    keys = []
    prefix = f"GLM-L2-LCFA/{h:%Y}/{h:%j}/{h:%H}/"
    raw = http_get(f"https://{bucket}.s3.amazonaws.com/?list-type=2&prefix={prefix}",
                   timeout=20).decode()
    for k in re.findall(r"<Key>([^<]+)</Key>", raw):
        m = re.search(r"_s(\d{4})(\d{3})(\d{2})(\d{2})(\d{2})", k)
        if not m:
            continue
        start = datetime(int(m.group(1)), 1, 1, tzinfo=timezone.utc) + timedelta(
            days=int(m.group(2)) - 1, hours=int(m.group(3)),
            minutes=int(m.group(4)), seconds=int(m.group(5)))
        keys.append((bucket, k, start))
    return keys


def _glm_load(item):
    """One GLM file -> (key, start, lon, lat, r0) of its flashes on the map."""
    import netCDF4
    bucket, key, start = item
    raw = http_get(f"https://{bucket}.s3.amazonaws.com/{key}", timeout=30)
    # HDF5 (under netCDF4) is not thread-safe: download in parallel, parse
    # one file at a time. Opened from a temporary file because an in-memory
    # open makes HDF5 print a page of diagnostics for every file.
    import tempfile
    tmpdir = "/dev/shm" if os.path.isdir("/dev/shm") else None
    with tempfile.NamedTemporaryFile(suffix=".nc", dir=tmpdir) as tmp:
        tmp.write(raw)
        tmp.flush()
        with _NC_LOCK, netCDF4.Dataset(tmp.name) as d:
            return (key, start) + _flashes(key, d)


def _flashes(key, d):
    import numpy as np

    def arr(name):
        a = d[name][:]
        return a.filled(float("nan")) if hasattr(a, "filled") else a
    ok = d["flash_quality_flag"][:] == 0
    lat, lon, area = arr("flash_lat")[ok], arr("flash_lon")[ok], arr("flash_area")[ok]  # area m^2
    east = "_G19_" in key
    sel = (lat > 15) & (lat < 60) & (lon > -140) & (lon < -50)
    sel &= (lon >= GLM_SPLIT_LON) if east else (lon < GLM_SPLIT_LON)
    la, lo, ar = lat[sel], lon[sel], area[sel]
    ar = np.where(np.isfinite(ar) & (ar > 0), ar, 6.4e7)
    r0 = (ar / np.pi) ** 0.5 / (78271.517 * np.maximum(0.2, np.cos(np.radians(la))))
    return lo, la, r0


# --------------------------------------------------------------- hour files

def _path(h):
    return DIR / f"{h:%Y%m%d_%H}0000.json.gz"


def _empty(h):
    return {"hour": f"{h:%Y-%m-%dT%H}:00:00Z", "complete": False, "files": 0, "count": 0,
            "keys": [], "t": [], "lat": [], "lon": [], "r0": []}


def _read(h):
    try:
        with gzip.open(_path(h)) as f:
            doc = json.load(f)
        if isinstance(doc.get("keys"), list):
            return doc
    except (OSError, ValueError):
        pass
    return _empty(h)


def _is_complete(h):
    """From the first bytes only ("complete" is the second key)."""
    try:
        with gzip.open(_path(h)) as f:
            return b'"complete":true' in f.read(120)
    except OSError:
        return False


def _write(h, doc):
    doc["files"] = len(doc["keys"])
    doc["count"] = len(doc["t"])
    body = json.dumps(doc, separators=(",", ":")).encode()
    write_atomic(_path(h), gzip.compress(body, 6))


def _update_hour(h, now, pool):
    """Adds the hour's GLM files not in its file yet. Returns (new files, new
    flashes, complete)."""
    if _is_complete(h):
        return 0, 0, True
    doc = _read(h)
    listed = []
    for bucket, _sat in GLM_SATS:
        listed.extend(_hour_keys(bucket, h))
    have = set(doc["keys"])
    missing = [w for w in listed if w[1] not in have]
    added = flashes = 0
    for res in pool.map(lambda w: _safe(_glm_load, w), missing):
        if not res:
            continue
        key, start, lo, la, r0 = res
        ts = int(start.timestamp())
        doc["keys"].append(key)
        doc["t"] += [ts] * len(lo)
        doc["lon"] += [round(float(x), 3) for x in lo]
        doc["lat"] += [round(float(x), 3) for x in la]
        doc["r0"] += [float(f"{x:.4g}") for x in r0]
        added += 1
        flashes += len(lo)
        if added % 60 == 0:  # keep progress on a slow link
            _write(h, doc)
    # GLM files arrive about a minute late: an hour is final five minutes
    # after it ends, once it has every listed file. A file that keeps failing
    # does not hold an old hour open forever.
    ended = now - (h + timedelta(hours=1))
    doc["complete"], doc["sats"], short = _completion(listed, doc["keys"], ended)
    if short and doc["complete"]:
        doc["short"] = short
        log.warning("glm %s:00Z final with few files from %s (%s)", f"{h:%Y-%m-%d %H}",
                    ", ".join(short), doc["sats"])
    else:
        doc.pop("short", None)
    if added or doc["complete"] or not _path(h).exists():
        _write(h, doc)
    return added, flashes, doc["complete"]


def _completion(listed, keys, ended):
    """(complete, files per satellite, satellites short of GLM_FILES_PER_SAT).

    GLM files arrive about a minute late, and one satellite's bucket can lag
    or stop: an hour is final five minutes after it ends only when each
    satellite listed nearly a full hour and every listed file is in. After
    GLM_GIVE_UP_AFTER it is final with what the buckets hold (a file that
    keeps failing or a satellite outage does not hold an old hour open)."""
    have = set(keys)
    sats = {sat: sum(1 for k in have if f"_{sat}_" in k) for _bucket, sat in GLM_SATS}
    short = [sat for sat, n in sats.items() if n < GLM_FILES_PER_SAT]
    have_n = len(have)
    if not listed or ended < timedelta(minutes=5):
        return False, sats, short
    listed_sats = {sat: sum(1 for w in listed if f"_{sat}_" in w[1]) for _bucket, sat in GLM_SATS}
    full = all(n >= GLM_FILES_PER_SAT for n in listed_sats.values())
    complete = (full and have_n >= len(listed)) or (
        ended > GLM_GIVE_UP_AFTER and have_n >= 0.95 * len(listed))
    return complete, sats, short


def build_glm():
    if DIR is None:
        raise RuntimeError("no glm directory set")
    DIR.mkdir(parents=True, exist_ok=True)
    if LATEST is not None:  # the single-file layer of older versions
        (LATEST / "glm.geojson").unlink(missing_ok=True)
    now = datetime.now(timezone.utc)
    this_hour = now.replace(minute=0, second=0, microsecond=0)
    oldest = this_hour - timedelta(hours=GLM_HOURS - 1)

    removed = 0
    for p in DIR.glob("*.json.gz"):
        try:
            h = datetime.strptime(p.name[:15], "%Y%m%d_%H%M%S").replace(tzinfo=timezone.utc)
        except ValueError:
            h = None
        if h is None or h < oldest:
            p.unlink(missing_ok=True)
            removed += 1

    files = flashes = 0
    backfilled = []
    with ThreadPoolExecutor(max_workers=6) as pool:
        # The hour in progress and the one before it (its last files arrive
        # after the hour ends) every run ...
        for h in (this_hour, this_hour - timedelta(hours=1)):
            f, n, _ = _update_hour(h, now, pool)
            files += f
            flashes += n
        # ... then older hours that are missing or incomplete, newest first.
        budget = GLM_BACKFILL_PER_RUN
        h = this_hour - timedelta(hours=2)
        while h >= oldest and budget > 0:
            f, n, _ = _update_hour(h, now, pool)
            if f:
                budget -= 1
                backfilled.append(f"{h:%H}z")
            files += f
            flashes += n
            h -= timedelta(hours=1)
    return (f"{files} new file(s), {flashes} flash(es)"
            + (f"; backfilled {', '.join(backfilled)}" if backfilled else "")
            + (f"; removed {removed} old hour(s)" if removed else ""))


def _safe(fn, arg):
    try:
        return fn(arg)
    except Exception as e:  # noqa: BLE001
        log.warning("%s failed: %s", fn.__name__, e)
        return None


JOBS = [("glm", 60, build_glm)]
