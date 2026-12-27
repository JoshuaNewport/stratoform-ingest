"""NOAA SWPC space weather for the app's aurora layer and the Forecast tab's
aurora section, kept on disk so the app never calls SWPC itself.

Everything lives in <data root>/swpc/:

    ovation_latest.json        OVATION aurora forecast, as SWPC publishes it
    ovation/YYYYMMDD_HHMM.bin.gz
                               one file per distinct OVATION forecast time,
                               last SC_FEEDS_SWPC_HOURS (default 6) hours:
                               gzip of 16-byte header (forecast ms, observation
                               ms; int64 little-endian) + 360*181 bytes of
                               chance (0..100), row = latitude -90..90, column
                               = longitude 0..359 east
    kp_forecast.json           planetary Kp, observed + 3-day forecast
    rtsw_wind.json             real-time solar wind plasma, last ~2 h
    rtsw_mag.json              real-time interplanetary field, last ~2 h

The data server (feeds.py) serves these as /api/feeds/swpc/... and builds the
OVATION history (ovation_history.bin) from the per-frame files.

Jobs: swpc_ovation every 5 min, swpc_rtsw every 2 min, swpc_kp every 30 min.
"""

import gzip
import json
import os
import struct
from datetime import datetime, timedelta, timezone

from .common import http_get, write_atomic, parse_iso

BASE = "https://services.swpc.noaa.gov"
HOURS = float(os.environ.get("SC_FEEDS_SWPC_HOURS", "6"))
RTSW_HOURS = float(os.environ.get("SC_FEEDS_SWPC_RTSW_HOURS", "2"))
W, H = 360, 181
DIR = None   # set by the daemon: <data root>/swpc


def _iso(s):
    t = parse_iso(s)
    if t is not None and t.tzinfo is None:
        t = t.replace(tzinfo=timezone.utc)
    return t


def _ms(t):
    return int(t.timestamp() * 1000)


def build_ovation():
    raw = http_get(f"{BASE}/json/ovation_aurora_latest.json", timeout=60)
    doc = json.loads(raw)
    coords = doc.get("coordinates") or []
    fc = _iso(doc.get("Forecast Time"))
    obs = _iso(doc.get("Observation Time")) or fc
    if not coords or fc is None:
        raise ValueError("OVATION file without coordinates or forecast time")
    write_atomic(DIR / "ovation_latest.json", raw)

    cells = bytearray(W * H)
    for pt in coords:
        if len(pt) < 3:
            continue
        x = int(round(pt[0])) % W
        y = int(round(pt[1] + 90))
        if 0 <= y < H:
            cells[y * W + x] = max(0, min(100, int(pt[2])))
    hist = DIR / "ovation"
    hist.mkdir(parents=True, exist_ok=True)
    path = hist / f"{fc:%Y%m%d_%H%M}.bin.gz"
    added = not path.exists()
    if added:
        write_atomic(path, gzip.compress(struct.pack("<qq", _ms(fc), _ms(obs)) + bytes(cells), 6, mtime=0))

    cutoff = datetime.now(timezone.utc) - timedelta(hours=HOURS)
    removed = 0
    for p in hist.glob("*.bin.gz"):
        try:
            t = datetime.strptime(p.name[:13], "%Y%m%d_%H%M").replace(tzinfo=timezone.utc)
        except ValueError:
            t = None
        if t is None or t < cutoff:
            p.unlink(missing_ok=True)
            removed += 1
    kept = len(list(hist.glob("*.bin.gz")))
    return (f"forecast {fc:%H:%MZ}{' (new)' if added else ''}; {kept} frame(s) kept"
            + (f", removed {removed}" if removed else ""))


def _trim_rtsw(rows):
    """Rows newer than RTSW_HOURS before the newest one, order kept
    (SWPC lists newest first)."""
    times = [_iso(r.get("time_tag")) for r in rows]
    valid = [t for t in times if t is not None]
    if not valid:
        return rows
    cut = max(valid) - timedelta(hours=RTSW_HOURS)
    return [r for r, t in zip(rows, times) if t is not None and t >= cut]


def build_rtsw():
    out = []
    for name, dest in (("rtsw_wind_1m", "rtsw_wind.json"), ("rtsw_mag_1m", "rtsw_mag.json")):
        rows = json.loads(http_get(f"{BASE}/json/rtsw/{name}.json", timeout=60))
        if not isinstance(rows, list):
            raise ValueError(f"{name}: unexpected format")
        rows = _trim_rtsw(rows)
        write_atomic(DIR / dest, json.dumps(rows, separators=(",", ":")).encode())
        out.append(f"{dest} {len(rows)} rows")
    return ", ".join(out)


def build_kp():
    raw = http_get(f"{BASE}/products/noaa-planetary-k-index-forecast.json", timeout=40)
    rows = json.loads(raw)
    if not isinstance(rows, list) or not rows:
        raise ValueError("Kp forecast: unexpected format")
    write_atomic(DIR / "kp_forecast.json", raw)
    return f"{len(rows)} rows"


JOBS = [
    ("swpc_ovation", 300, build_ovation),
    ("swpc_rtsw", 120, build_rtsw),
    ("swpc_kp", 1800, build_kp),
]
