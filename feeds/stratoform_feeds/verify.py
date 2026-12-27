"""Model verification: how well HRRR, GFS, GEFS (mean) and RRFS have done
lately at each METAR site, for the app's Forecast page ("model trust").

The model runs on disk (stratoform-models, <data root>/models) last a few
hours, so this job keeps its own rolling history:

    verify/stations.json             {id: [lat, lon]} of every site seen
    verify/obs/YYYYMMDD.json         observations by UTC date: {id: [[t, tF, mph, wet, pcp], ...]}
    verify/fcst/<MODEL>_YYYYMMDD.npz the day-ahead forecast at every site (waiting for its day to end)
    verify/history/YYYYMMDD.json     one verified day: {"date", "seeded", "models": {MODEL: {id: ROW}}}
    verify/scores.json               the last WINDOW_DAYS days summed per site and model

The forecast verified for day D is the 00z run of D (forecast hours 1-36,
so issued 5-12 hours before the site's local midnight in North America).
Each site's day is its local standard-time calendar day, the offset taken
from its longitude (round(lon / 15) hours). ROW holds:

    [fcst high, fcst low, obs high, obs low,       deg F (null when the day had too few obs)
       (both sides taken at the model's own output steps, each paired with the
        nearest METAR, so 3- and 6-hourly models are not penalised for their step)
     sum |T error|, n T pairs, sum |wind error|, n wind pairs,   deg F, mph
     fcst wet (0/1/null), obs wet (0/1/null)]

"Wet" is 0.01 in. or more: the model's precipitation over the day, against
any precipitation the METARs reported (precip_in or a RA/SN/DZ/PL/GR/GS/UP
weather code). Observations come from the Aviation Weather Center's METAR
cache (keyless), stored every run (every 20 min catches each hourly METAR).

The data server answers /api/feeds/verify.json?lat=&lon= (or ?station=) with
the nearest site's scores; see server feeds.py.

`python3 -m stratoform_feeds.verify seed --data-dir DIR --days N` writes N
synthetic history days marked "seeded": true (for testing the app only).
"""

import gzip
import io
import json
import math
import os
import re
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path

from .common import http_get, iso_now, log, write_atomic, write_json

METAR_CACHE = "https://aviationweather.gov/data/cache/metars.cache.csv.gz"
WINDOW_DAYS = int(os.environ.get("SC_FEEDS_VERIFY_DAYS", "30"))
OBS_KEEP_DAYS = 4
BOX = (15.0, 72.0, -170.0, -50.0)   # lat min, lat max, lon min, lon max: North America
KT_MPH = 1.15078
MIN_OBS_HOURS = 18                   # a day needs this many hours with a temperature
PAIR_SECONDS = 20 * 60               # an observation within this of a forecast hour pairs with it
WET_IN = 0.01

# Products per model (stratoform-models ids) and the hours of each step.
MODELS = {
    "HRRR": {"t": "t2m", "w": "wind10", "q": "qpf01", "step": 1, "digits": 2},
    "RRFS": {"t": "t2m", "w": "wind10", "q": "qpf01", "step": 1, "digits": 3},
    "GFS": {"t": "t2m", "w": "wind10", "q": "qpf06", "step": 3, "digits": 3},
    "GEFS": {"t": "t2m", "w": "wind10", "q": "qpf06", "step": 6, "digits": 3},
}
LAST_HOUR = 36

DIR = None          # set by the daemon: <feeds root>/verify
MODELS_DIR = None   # set by the daemon: <data root>/models (SC_MODELS_DIR overrides)

ROW_LEN = 10
_WET_RE = re.compile(r"(RA|SN|DZ|PL|GR|GS|UP|SG)")


# ------------------------------------------------------------------ helpers

def day_key(dt):
    return dt.strftime("%Y%m%d")


def parse_day(key):
    return datetime.strptime(key, "%Y%m%d").replace(tzinfo=timezone.utc)


def utc_offset_hours(lon):
    """Local standard-time offset from the longitude (US: -5 .. -10)."""
    return int(round(lon / 15.0))


def local_window(day, lon):
    """(start, end) Unix seconds of the site's local calendar day `day` (a UTC
    midnight datetime)."""
    start = day.timestamp() - utc_offset_hours(lon) * 3600
    return start, start + 86400


def is_wet(wx, pcp):
    if pcp is not None and pcp >= WET_IN:
        return True
    for tok in (wx or "").split():
        t = tok.lstrip("+-")
        # In the vicinity, blowing and drifting (snow) are not precipitation here.
        if t.startswith(("VC", "BL", "DR")):
            continue
        if _WET_RE.search(t):
            return True
    return False


def _num(s):
    try:
        v = float(s)
        return v if math.isfinite(v) else None
    except (TypeError, ValueError):
        return None


# ---------------------------------------------------------------- RDA grids

def read_rda(path):
    """A stratoform-models .RDA grid as (meta, 2-D float32 array, NaN = empty)."""
    import numpy as np
    raw = gzip.decompress(Path(path).read_bytes())
    n = int.from_bytes(raw[:4], "little")
    meta = json.loads(raw[4:4 + n])
    nlat, nlon = int(meta["nlat"]), int(meta["nlon"])
    cells = nlat * nlon
    nb = (cells + 7) // 8
    mask = np.unpackbits(np.frombuffer(raw[4 + n:4 + n + nb], dtype=np.uint8))[:cells].astype(bool)
    bits = int(meta.get("b", 8))
    vals = np.frombuffer(raw[4 + n + nb:], dtype=np.uint16 if bits == 16 else np.uint8)
    qmax = 65535.0 if bits == 16 else 255.0
    out = np.full(cells, np.nan, dtype=np.float32)
    k = int(mask.sum())
    v = vals[:k].astype(np.float32)
    out[mask] = float(meta["qmin"]) + v / qmax * (float(meta["qmax"]) - float(meta["qmin"]))
    return meta, out.reshape(nlat, nlon)


def sample(meta, grid, lats, lons):
    """Nearest cell at each site (NaN outside the grid)."""
    import numpy as np
    d = float(meta["lat_spacing"]) or 1.0
    e = float(meta["lon_spacing"]) or 1.0
    rows = np.rint((float(meta["lat_max"]) - lats) / d).astype(int)
    lon = np.where(lons < float(meta["lon_min"]), lons + 360.0, lons)
    cols = np.rint((lon - float(meta["lon_min"])) / e).astype(int)
    ok = (rows >= 0) & (rows < grid.shape[0]) & (cols >= 0) & (cols < grid.shape[1])
    out = np.full(len(lats), np.nan, dtype=np.float32)
    out[ok] = grid[rows[ok], cols[ok]]
    return out


# ------------------------------------------------------------- observations

def parse_metar_csv(text):
    """Rows of the AWC METAR cache inside BOX: (id, t, lat, lon, tF, mph, wet, pcp)."""
    import csv
    lines = text.splitlines()
    head = next((i for i, l in enumerate(lines[:10]) if l.startswith("raw_text")), None)
    if head is None:
        return []
    cols = lines[head].split(",")
    ix = {name: cols.index(name) for name in ("station_id", "observation_time", "latitude", "longitude",
                                              "temp_c", "wind_speed_kt", "wx_string", "precip_in")
          if name in cols}
    out = []
    for f in csv.reader(lines[head + 1:]):
        try:
            sid = f[ix["station_id"]]
            la, lo = float(f[ix["latitude"]]), float(f[ix["longitude"]])
            t = datetime.fromisoformat(f[ix["observation_time"]].replace("Z", "+00:00")).timestamp()
        except (KeyError, IndexError, ValueError):
            continue
        if not (BOX[0] <= la <= BOX[1] and BOX[2] <= lo <= BOX[3]):
            continue
        tc = _num(f[ix["temp_c"]]) if "temp_c" in ix and ix["temp_c"] < len(f) else None
        kt = _num(f[ix["wind_speed_kt"]]) if "wind_speed_kt" in ix and ix["wind_speed_kt"] < len(f) else None
        wx = f[ix["wx_string"]] if "wx_string" in ix and ix["wx_string"] < len(f) else ""
        pcp = _num(f[ix["precip_in"]]) if "precip_in" in ix and ix["precip_in"] < len(f) else None
        out.append((sid, int(t), la, lo,
                    None if tc is None else round(tc * 1.8 + 32.0, 1),
                    None if kt is None else round(kt * KT_MPH, 1),
                    1 if is_wet(wx, pcp) else 0, pcp))
    return out


def _load_json(path, default):
    try:
        return json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return default


def store_obs(rows, base):
    """Adds observation rows to obs/<UTC date>.json (deduplicated by time)."""
    stations = _load_json(base / "stations.json", {})
    by_day = {}
    for sid, t, la, lo, tf, mph, wet, pcp in rows:
        stations[sid] = [round(la, 4), round(lo, 4)]
        by_day.setdefault(day_key(datetime.fromtimestamp(t, timezone.utc)), []).append((sid, [t, tf, mph, wet, pcp]))
    added = 0
    for key, items in by_day.items():
        path = base / "obs" / f"{key}.json"
        doc = _load_json(path, {})
        for sid, row in items:
            lst = doc.setdefault(sid, [])
            if any(r[0] == row[0] for r in lst):
                continue
            lst.append(row)
            added += 1
        write_json(path, doc)
    write_json(base / "stations.json", stations)
    return added


def obs_between(base, start, end, cache):
    """{id: rows} with start <= t < end (rows from the UTC days that overlap)."""
    out = {}
    d = datetime.fromtimestamp(start, timezone.utc).replace(hour=0, minute=0, second=0)
    while d.timestamp() < end:
        key = day_key(d)
        if key not in cache:
            cache[key] = _load_json(base / "obs" / f"{key}.json", {})
        for sid, rows in cache[key].items():
            for r in rows:
                if start <= r[0] < end:
                    out.setdefault(sid, []).append(r)
        d += timedelta(days=1)
    return out


# ---------------------------------------------------------------- forecasts

def run_hours(model_dir, product, run):
    d = model_dir / product / run
    hours = []
    for f in d.glob("f*.RDA"):
        try:
            hours.append(int(f.stem[1:]))
        except ValueError:
            pass
    return sorted(hours)


def capture(model, run, stations, base, models_dir):
    """Samples one 00z run at every site: T (deg F), wind (mph) and precip per
    step, for valid hours 1..LAST_HOUR. Returns the npz path, or None when the
    run is not complete yet."""
    import numpy as np
    spec = MODELS[model]
    mdir = models_dir / model
    have = run_hours(mdir, spec["t"], run)
    if not have or have[-1] < LAST_HOUR:
        return None
    # The models daemon writes an hour's products one after another, and a
    # capture is final: wait until wind and precipitation reach the last
    # hour too, not just temperature.
    for prod in (spec["w"], spec["q"]):
        h = run_hours(mdir, prod, run)
        if not h or h[-1] < LAST_HOUR:
            return None
    ids = sorted(stations)
    lats = np.array([stations[s][0] for s in ids], dtype=np.float64)
    lons = np.array([stations[s][1] for s in ids], dtype=np.float64)
    cycle = datetime.strptime(run, "%Y%m%d_%H%M%S").replace(tzinfo=timezone.utc).timestamp()
    hours = [h for h in have if 1 <= h <= LAST_HOUR]
    T = np.full((len(ids), len(hours)), np.nan, dtype=np.float32)
    W = np.full_like(T, np.nan)
    Q = np.full_like(T, np.nan)
    for k, h in enumerate(hours):
        name = f"f{h:0{spec['digits']}d}.RDA"
        for arr, prod, scale in ((T, spec["t"], 1.0), (W, spec["w"], KT_MPH), (Q, spec["q"], 1.0)):
            p = mdir / prod / run / name
            if not p.exists():
                continue
            try:
                meta, g = read_rda(p)
            except (OSError, ValueError, EOFError) as e:
                log.debug("verify: %s unreadable: %s", p, e)
                continue
            arr[:, k] = sample(meta, g, lats, lons) * scale
    # Precipitation steps: hourly models keep every hour; 6-hourly totals only
    # sit on 6-hour marks (the GFS 3 h frames in between carry none).
    if spec["q"] == "qpf06":
        for k, h in enumerate(hours):
            if h % 6:
                Q[:, k] = np.nan
    out = base / "fcst" / f"{model}_{run[:8]}.npz"
    out.parent.mkdir(parents=True, exist_ok=True)
    buf = io.BytesIO()
    np.savez_compressed(buf, ids=np.array(ids), lats=lats, lons=lons,
                        valid=np.array([cycle + h * 3600 for h in hours]), T=T, W=W, Q=Q,
                        qhours=np.array([6 if spec["q"] == "qpf06" else 1]), run=np.array([run]))
    write_atomic(out, buf.getvalue())
    return out


# ------------------------------------------------------------------ scoring

def verify_site(valid, T, W, Q, qhours, obs, start, end):
    """One site's ROW for one day, or None. valid: forecast valid times; T, W,
    Q: forecast series; obs: [[t, tF, mph, wet, pcp], ...]."""
    fin = lambda v: v is not None and not (isinstance(v, float) and math.isnan(v))
    # Temperature and wind at the hours in [start, end); precipitation over
    # the steps that end in (start, end].
    steps = [k for k, t in enumerate(valid) if start <= t < end]
    qsteps = [k for k, t in enumerate(valid) if start < t <= end]
    if not steps:
        return None
    temps = [o for o in obs if fin(o[1])]
    hours = {int(o[0] // 3600) for o in temps}
    full_day = len(hours) >= MIN_OBS_HOURS
    row = [None] * ROW_LEN
    t_abs = t_n = w_abs = w_n = 0
    pairs_t = []   # (forecast, observed) temperature at each step with both
    for k in steps:
        best = None
        for o in obs:
            dt = abs(o[0] - valid[k])
            if dt <= PAIR_SECONDS and (best is None or dt < abs(best[0] - valid[k])):
                best = o
        if best is None:
            continue
        if fin(best[1]) and fin(float(T[k])):
            t_abs += abs(float(T[k]) - best[1]); t_n += 1
            pairs_t.append((float(T[k]), best[1]))
        if fin(best[2]) and fin(float(W[k])):
            w_abs += abs(float(W[k]) - best[2]); w_n += 1
    # High and low on both sides at the model's own output times (hourly for
    # HRRR/RRFS, 3-hourly GFS, 6-hourly GEFS): a coarse model's few steps miss
    # the extremes, and comparing them with every hourly METAR would score
    # the step length rather than the forecast. Needs most steps paired.
    if full_day and len(pairs_t) >= max(2, 0.75 * len(steps)):
        row[0] = round(max(f for f, _ in pairs_t), 1)
        row[1] = round(min(f for f, _ in pairs_t), 1)
        row[2] = max(o for _, o in pairs_t)
        row[3] = min(o for _, o in pairs_t)
    row[4], row[5], row[6], row[7] = round(t_abs, 1), t_n, round(w_abs, 1), w_n
    if full_day:
        # Precipitation steps that end inside the day (a 6 h step ending in
        # its first hours mostly falls the evening before: those count only
        # from 3 h in).
        qs = [float(Q[k]) for k in qsteps if fin(float(Q[k])) and valid[k] - start >= min(qhours, 6) * 1800]
        if qs:
            row[8] = 1 if sum(qs) >= WET_IN else 0
            row[9] = 1 if any(o[3] for o in obs) or sum(o[4] or 0 for o in obs) >= WET_IN else 0
    if row[0] is None and t_n == 0 and w_n == 0:
        return None
    return row


def verify_day(day, base, obs_cache):
    """Verifies every captured forecast for `day`; writes history/<day>.json
    and removes the forecasts. Returns the number of sites scored."""
    import numpy as np
    key = day_key(day)
    files = sorted((base / "fcst").glob(f"*_{key}.npz"))
    if not files:
        return 0
    hist_path = base / "history" / f"{key}.json"
    hist = _load_json(hist_path, {"date": day.strftime("%Y-%m-%d"), "seeded": False, "models": {}})
    first = day.timestamp() - 12 * 3600
    allobs = obs_between(base, first, day.timestamp() + 36 * 3600 + 3600, obs_cache)
    scored = 0
    for f in files:
        model = f.name.split("_")[0]
        z = np.load(f)
        ids, lons = z["ids"], z["lons"]
        valid = [float(v) for v in z["valid"]]
        qh = int(z["qhours"][0])
        rows = {}
        for i, sid in enumerate(ids):
            sid = str(sid)
            start, end = local_window(day, float(lons[i]))
            obs = [o for o in allobs.get(sid, []) if start <= o[0] < end]
            if not obs:
                continue
            row = verify_site(valid, z["T"][i], z["W"][i], z["Q"][i], qh, obs, start, end)
            if row:
                rows[sid] = row
        hist["models"][model] = rows
        scored += len(rows)
        f.unlink()
    write_json(hist_path, hist)
    return scored


def _blank():
    return {"days": 0, "hi2": 0, "lo2": 0, "hiAbs": 0.0, "loAbs": 0.0, "tAbs": 0.0, "tN": 0,
            "wAbs": 0.0, "wN": 0, "pDays": 0, "pHits": 0, "wetDays": 0, "wetHits": 0, "dryFalse": 0,
            "recentDays": 0, "recentHi2": 0, "seeded": 0}


def score(histories, recent=7):
    """Sums history days (newest last) into per-site, per-model scores."""
    stations = {}
    dates = [h["date"] for h in histories]
    recent_dates = set(dates[-recent:])
    for h in histories:
        for model, rows in h.get("models", {}).items():
            for sid, r in rows.items():
                s = stations.setdefault(sid, {}).setdefault(model, _blank())
                if h.get("seeded"):
                    s["seeded"] += 1
                if r[0] is not None and r[2] is not None:
                    s["days"] += 1
                    eh, el = abs(r[0] - r[2]), abs(r[1] - r[3])
                    s["hiAbs"] += eh; s["loAbs"] += el
                    s["hi2"] += eh <= 2.0; s["lo2"] += el <= 2.0
                    if h["date"] in recent_dates:
                        s["recentDays"] += 1; s["recentHi2"] += eh <= 2.0
                s["tAbs"] += r[4] or 0; s["tN"] += r[5] or 0
                s["wAbs"] += r[6] or 0; s["wN"] += r[7] or 0
                if r[8] is not None and r[9] is not None:
                    s["pDays"] += 1
                    s["pHits"] += r[8] == r[9]
                    if r[9]:
                        s["wetDays"] += 1; s["wetHits"] += r[8] == 1
                    elif r[8]:
                        s["dryFalse"] += 1
    out = {}
    for sid, models in stations.items():
        out[sid] = {}
        for model, s in models.items():
            m = {"days": s["days"], "hiWithin2": s["hi2"], "loWithin2": s["lo2"],
                 "hiMae": round(s["hiAbs"] / s["days"], 2) if s["days"] else None,
                 "loMae": round(s["loAbs"] / s["days"], 2) if s["days"] else None,
                 "tempMae": round(s["tAbs"] / s["tN"], 2) if s["tN"] else None, "tempN": s["tN"],
                 "windMae": round(s["wAbs"] / s["wN"], 2) if s["wN"] else None, "windN": s["wN"],
                 "precipDays": s["pDays"], "precipHits": s["pHits"],
                 "wetDays": s["wetDays"], "wetHits": s["wetHits"], "falseWet": s["dryFalse"],
                 "recentDays": s["recentDays"], "recentHiWithin2": s["recentHi2"]}
            if s["seeded"]:
                m["seededDays"] = s["seeded"]
            out[sid][model] = m
    return out


def write_scores(base, now=None):
    now = now or datetime.now(timezone.utc)
    cutoff = day_key(now - timedelta(days=WINDOW_DAYS))
    hist = []
    for p in sorted((base / "history").glob("*.json")):
        if p.stem < cutoff:
            p.unlink()
            continue
        h = _load_json(p, None)
        if h:
            hist.append(h)
    stations = _load_json(base / "stations.json", {})
    per = score(hist)
    doc = {"generated": iso_now(), "window": WINDOW_DAYS,
           "daysBack": len(hist),
           "firstDay": hist[0]["date"] if hist else None,
           "lastDay": hist[-1]["date"] if hist else None,
           "seededDays": sum(1 for h in hist if h.get("seeded")),
           "lead": "00z run of the day, forecast hours 1-36",
           "stations": {sid: {"lat": stations.get(sid, [None, None])[0], "lon": stations.get(sid, [None, None])[1],
                              "models": m} for sid, m in per.items() if sid in stations}}
    write_json(base / "scores.json", doc)
    return doc


# ----------------------------------------------------------------- the job

def _models_dir():
    env = os.environ.get("SC_MODELS_DIR", "").strip()
    if env:
        return Path(env)
    if MODELS_DIR is not None:
        return Path(MODELS_DIR)
    return Path(DIR).parent.parent / "models"


def run(now=None):
    base = Path(DIR)
    base.mkdir(parents=True, exist_ok=True)
    now = now or datetime.now(timezone.utc)
    # 1. Observations.
    raw = http_get(METAR_CACHE, timeout=60)
    text = gzip.decompress(raw).decode("utf-8", "replace") if raw[:2] == b"\x1f\x8b" else raw.decode("utf-8", "replace")
    added = store_obs(parse_metar_csv(text), base)
    stations = _load_json(base / "stations.json", {})
    # 2. Day-ahead forecasts: each model's 00z run of a day not yet verified.
    models_dir = _models_dir()
    captured = []
    for model in MODELS:
        tdir = models_dir / model / MODELS[model]["t"]
        if not tdir.is_dir():
            continue
        for rdir in sorted(tdir.iterdir()):
            run_id = rdir.name
            if not re.fullmatch(r"\d{8}_000000", run_id):
                continue
            key = run_id[:8]
            if (base / "fcst" / f"{model}_{key}.npz").exists():
                continue
            hist = _load_json(base / "history" / f"{key}.json", {})
            if model in hist.get("models", {}):
                continue
            if capture(model, run_id, stations, base, models_dir):
                captured.append(f"{model} {key}")
    # 3. Days whose every site's local day is over (D+1 12z) plus an hour.
    obs_cache = {}
    verified = []
    for f in sorted((base / "fcst").glob("*.npz")):
        key = f.stem.split("_")[1]
        day = parse_day(key)
        if now.timestamp() >= day.timestamp() + 37 * 3600 and key not in verified:
            if verify_day(day, base, obs_cache):
                verified.append(key)
    # 4. Old observations and forecasts that never got verified.
    cutoff = day_key(now - timedelta(days=OBS_KEEP_DAYS))
    for p in list((base / "obs").glob("*.json")) + list((base / "fcst").glob("*.npz")):
        if p.stem.split("_")[-1] < cutoff:
            p.unlink()
    doc = write_scores(base, now)
    return (f"{added} obs, captured {', '.join(captured) or 'none'}, verified {', '.join(verified) or 'none'}, "
            f"{len(doc['stations'])} sites, {doc['daysBack']} days")


JOBS = [("verify", 1200, run)]


# ------------------------------------------------------------- test seeding

# Typical day-ahead errors (deg F high/low and hourly; mph wind; precip hit
# rate), loosely from published verification: used only to make seeded days.
_SEED_SKILL = {"HRRR": (1.8, 2.3, 0.85), "RRFS": (2.3, 2.6, 0.82), "GFS": (2.9, 3.4, 0.80), "GEFS": (2.6, 3.0, 0.81)}


def seed(base, days, now=None, sites=None):
    """Writes `days` synthetic history days ending yesterday, marked seeded.
    Only for exercising the app: the numbers are made up."""
    import random
    now = now or datetime.now(timezone.utc)
    stations = _load_json(base / "stations.json", {})
    ids = sites or sorted(stations)
    rnd = random.Random(42)
    for back in range(days, 0, -1):
        day = (now - timedelta(days=back)).replace(hour=0, minute=0, second=0, microsecond=0)
        key = day_key(day)
        path = base / "history" / f"{key}.json"
        if path.exists() and not _load_json(path, {}).get("seeded"):
            continue
        doc = {"date": day.strftime("%Y-%m-%d"), "seeded": True, "models": {}}
        for model, (sd_t, sd_w, hit) in _SEED_SKILL.items():
            rows = {}
            for sid in ids:
                r2 = random.Random(f"{sid}{key}")
                ohi = round(r2.uniform(10, 60), 1)
                olo = round(ohi - r2.uniform(8, 22), 1)
                wet = 1 if r2.random() < 0.3 else 0
                fwet = wet if rnd.random() < hit else 1 - wet
                n = 24 if MODELS[model]["step"] == 1 else 24 // MODELS[model]["step"]
                rows[sid] = [round(ohi + rnd.gauss(0.3, sd_t), 1), round(olo + rnd.gauss(-0.3, sd_t), 1), ohi, olo,
                             round(abs(rnd.gauss(sd_t, 0.4)) * n, 1), n,
                             round(abs(rnd.gauss(sd_w, 0.5)) * n, 1), n, fwet, wet]
            doc["models"][model] = rows
        write_json(path, doc)
    return write_scores(base, now)


def main(argv=None):
    import argparse
    import logging
    ap = argparse.ArgumentParser(prog="stratoform_feeds.verify")
    ap.add_argument("action", choices=("run", "seed", "score"))
    ap.add_argument("--data-dir", required=True, help="the feeds root (verify/ is made inside)")
    ap.add_argument("--models-dir", help="stratoform-models directory (default <data-dir>/../models)")
    ap.add_argument("--days", type=int, default=14, help="seed: synthetic days to write")
    ap.add_argument("--sites", help="seed: comma-separated station ids (default all known)")
    args = ap.parse_args(argv)
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    global DIR, MODELS_DIR
    DIR = Path(args.data_dir) / "verify"
    MODELS_DIR = Path(args.models_dir) if args.models_dir else Path(args.data_dir).parent / "models"
    if args.action == "run":
        print(run())
    elif args.action == "seed":
        doc = seed(Path(DIR), args.days, sites=args.sites.split(",") if args.sites else None)
        print(f"seeded: {doc['daysBack']} days, {len(doc['stations'])} sites")
    else:
        doc = write_scores(Path(DIR))
        print(f"{doc['daysBack']} days, {len(doc['stations'])} sites")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
