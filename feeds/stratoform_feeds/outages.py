"""Electric power outages by county, from the keyless sources whose terms allow
public reuse (stratoform-ingest#121):

    caloes    Cal OES statewide power outages, county layer     California
    maryland  State of Maryland open data, power outages by county  Maryland
    mema      Massachusetts Emergency Management Agency outage CSV  Massachusetts
    duke      Duke Energy distribution outages, county layer    Duke's service area

Third-party aggregates of scraped utility outage maps (MassOutage,
PowerOutageTracker and the like) are deliberately not used: most of the
utilities behind them grant no reuse. DOE/ORNL ODIN would be the national
source but was frozen at 2026-12-08 when this was written.

Each source covers only some customers, and the output says which: a county's
"scope" names whose customers its count includes, and the collection's
"coverage" note says that a county missing from the file has no source, which
is not the same as no outages. Duke Energy's terms are "Public, please cite
Duke Energy. Data not for resale."; every Duke feature carries that credit and
the layer must not be put behind a paid tier.

Counties are joined to Census cartographic boundaries (cb_<year>_us_county_20m,
keyless, cached in <data root>/cache/ for 90 days) by state and county name.
A source that fails keeps its last good counties, with their original time, and
a source older than STALE_AFTER is marked stale; both are named in the
collection's "partial" note. The job fails only when every source fails.
"""

import csv
import io
import json
import os
import re
import time
import urllib.request
import zipfile
from datetime import datetime, timedelta, timezone
from email.utils import parsedate_to_datetime
from pathlib import Path
from urllib.parse import urlencode
from zoneinfo import ZoneInfo

from .common import (UA, fc, feature, fmt_utc, from_epoch_ms, http_get, http_json, lines,
                     log, round_geom, _partial_out)
from .hazards import arcgis

CACHE_DIR = None  # set by the daemon

EASTERN = ZoneInfo("America/New_York")
STALE_AFTER = timedelta(minutes=60)
COUNTIES_MAX_AGE = 90 * 86400

CENSUS_COUNTIES = "https://www2.census.gov/geo/tiger/GENZ{year}/shp/cb_{year}_us_county_20m.zip"

CALOES = ("https://services.arcgis.com/BLN4oKB0N1YSgvY8/arcgis/rest/services/"
          "Power_Outages_(View)/FeatureServer/2")
MARYLAND = "https://opendata.maryland.gov/resource/uxq4-6wxf.json"
MEMA = "http://mema.mapsonline.net/power_outage_public.csv"
DUKE = ("https://services3.arcgis.com/oX5r75R7mapdoI2F/arcgis/rest/services/"
        "Duke_Energy_Distribution_Outages_Public/FeatureServer/1")

# What each source's count covers. A "complete" source counts every customer
# in its counties; the others count only the utilities named in "scope".
SOURCES = {
    "caloes": {"credit": "Cal OES", "complete": False,
               "scope": "PG&E, SCE, SDG&E and SMUD customers only"},
    "maryland": {"credit": "State of Maryland", "complete": True,
                 "scope": "All Maryland electric utilities"},
    "mema": {"credit": "Massachusetts Emergency Management Agency", "complete": False,
             "scope": "Eversource, National Grid and Unitil customers only "
                      "(no municipal light plants)"},
    "duke": {"credit": "Duke Energy", "complete": False,
             "scope": "Duke Energy customers only"},
}
SOURCE_ORDER = ("maryland", "caloes", "mema", "duke")

COVERAGE_NOTE = ("Counties not in this layer have no outage source, which does not mean "
                 "no outages. Counts come from utilities and state agencies, cover only "
                 "the customers named in each county's scope, and may be incomplete or "
                 "delayed. Check your utility for your own address.")

# Customers out -> fill colour.
OUT_COLORS = ((0, "#6b7785"), (99, "#ffe27a"), (999, "#ffb347"), (9999, "#ff7a33"),
              (49999, "#e8402a"), (None, "#a3122a"))


def out_color(n):
    for top, color in OUT_COLORS:
        if top is None or n <= top:
            return color
    return OUT_COLORS[-1][1]


# ---------------------------------------------------------------- counties

def name_key(name):
    """Letters only, "saint" as "st": "St. Mary's" / "ST MARYS", "DeSoto" /
    "De Soto" and "McDowell" / "Mc Dowell" match."""
    s = str(name or "").lower().replace("&", "and")
    s = re.sub(r"\bsaint\b", "st", s)
    return re.sub(r"[^a-z]", "", s)


class Counties:
    """County geometry and FIPS by state and name."""

    def __init__(self, records):
        self.by_geoid = {r["geoid"]: r for r in records}
        self.states = {}        # full name key or USPS -> USPS
        self._full = {}         # (USPS, key of NAMELSAD) -> geoid
        names = {}              # (USPS, key of NAME) -> [geoid]
        for r in records:
            st = r["state"]
            self.states[st.lower()] = st
            self.states[name_key(r["stateName"])] = st
            self._full[(st, name_key(r["lsad"]))] = r["geoid"]
            names.setdefault((st, name_key(r["name"])), []).append(r["geoid"])
        # A bare name is used only where it is unique in the state: Maryland
        # has both Baltimore County and Baltimore city.
        self._name = {k: v[0] for k, v in names.items() if len(v) == 1}

    def state(self, value):
        return self.states.get(str(value or "").strip().lower()) or self.states.get(name_key(value))

    def find(self, state, name):
        st = self.state(state)
        if not st:
            return None
        k = name_key(name)
        return (self._full.get((st, k)) or self._full.get((st, k + "county")) or
                self._name.get((st, k)))

    def in_state(self, state):
        st = self.state(state)
        return [g for g, r in self.by_geoid.items() if r["state"] == st]


def _census_records(raw):
    from osgeo import gdal, ogr
    gdal.UseExceptions()
    vsi = "/vsimem/outage_counties.zip"
    gdal.FileFromMemBuffer(vsi, raw)
    try:
        with zipfile.ZipFile(io.BytesIO(raw)) as z:
            shp = next(n for n in z.namelist() if n.lower().endswith(".shp"))
        src = ogr.Open(f"/vsizip/{vsi}/{shp}")
        out = []
        for f in src.GetLayer(0):
            g = f.GetGeometryRef()
            if g is None:
                continue
            g = g.SimplifyPreserveTopology(0.002)
            out.append({"geoid": f.GetField("GEOID"), "state": f.GetField("STUSPS"),
                        "stateName": f.GetField("STATE_NAME"), "name": f.GetField("NAME"),
                        "lsad": f.GetField("NAMELSAD"),
                        "geometry": round_geom(json.loads(g.ExportToJson()), 3)})
        src = None
    finally:
        gdal.Unlink(vsi)
    if len(out) < 3000:
        raise RuntimeError(f"Census county file has only {len(out)} counties")
    return out


def load_counties(now=None):
    """Census counties, converted once and kept for COUNTIES_MAX_AGE. Tries the
    last three vintages, newest first; an old cache beats no counties."""
    path = Path(CACHE_DIR or ".") / "outage_counties.json"
    if path.exists() and time.time() - path.stat().st_mtime < COUNTIES_MAX_AGE:
        return Counties(json.loads(path.read_text()))
    year = (now or datetime.now(timezone.utc)).year
    err = None
    for y in (year - 1, year - 2, year - 3):
        try:
            records = _census_records(http_get(CENSUS_COUNTIES.format(year=y), timeout=120))
        except Exception as e:  # noqa: BLE001
            err = e
            continue
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(".tmp")
        tmp.write_text(json.dumps(records, separators=(",", ":")))
        os.replace(tmp, path)
        return Counties(records)
    if path.exists():
        log.warning("power_outages: Census counties not refreshed (%s), using the old cache", err)
        return Counties(json.loads(path.read_text()))
    raise RuntimeError(f"no Census county boundaries: {err}")


# ---------------------------------------------------------------- sources
#
# Each fetcher returns {"asOf": ISO UTC, "rows": [...], "unmatched": [...]}
# where a row is {"geoid", "out", "served" (or None), "asOf", "etr" (or None)}.

def iso(dt):
    return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ") if dt else None


def eastern(text, fmt):
    """A local Eastern wall-clock time (no offset in the source) as UTC."""
    return datetime.strptime(text.strip(), fmt).replace(tzinfo=EASTERN).astimezone(timezone.utc)


def _int(v):
    try:
        return int(float(v))
    except (TypeError, ValueError):
        return None


def _layer_edit_time(layer_url):
    info = http_json(layer_url + "?f=json", timeout=30) or {}
    if info.get("error"):
        raise RuntimeError(f"{layer_url}: {info['error'].get('message')}")
    ms = (info.get("editingInfo") or {}).get("dataLastEditDate")
    if not ms:
        raise RuntimeError(f"{layer_url}: no dataLastEditDate")
    return from_epoch_ms(ms)


def _row(counties, unmatched, state, name, out, served=None, as_of=None, etr=None):
    geoid = counties.find(state, name)
    if geoid is None:
        unmatched.append(f"{name}, {state}")
        return None
    if out is None:
        raise RuntimeError(f"no customer count for {name}, {state}")
    return {"geoid": geoid, "out": out, "served": served, "asOf": as_of, "etr": etr}


def fetch_caloes(counties):
    as_of = iso(_layer_edit_time(CALOES))
    feats = arcgis(CALOES, outFields="NAME,Number_Impacted_Customers", returnGeometry="false")
    rows, unmatched = [], []
    for f in feats:
        p = f.get("properties") or {}
        r = _row(counties, unmatched, "CA", p.get("NAME"), _int(p.get("Number_Impacted_Customers")),
                 as_of=as_of)
        if r:
            rows.append(r)
    if len(rows) < 50:
        raise RuntimeError(f"Cal OES returned {len(rows)} of California's 58 counties")
    return {"asOf": as_of, "rows": rows, "unmatched": unmatched}


def fetch_maryland(counties):
    newest = http_json(MARYLAND + "?" + urlencode({"$select": "max(dt_stamp) as m"}), timeout=30)
    stamp = newest and newest[0].get("m")
    if not stamp:
        raise RuntimeError("Maryland outage data has no dt_stamp")
    data = http_json(MARYLAND + "?" + urlencode({"$where": f"dt_stamp='{stamp}'", "$limit": 100}),
                     timeout=30) or []
    # dt_stamp is Eastern wall-clock time (no offset): 09:46 when the dataset
    # was updated at 14:46 UTC in December.
    as_of = iso(eastern(stamp[:19], "%Y-%m-%dT%H:%M:%S"))
    rows, unmatched = [], []
    for rec in data:
        r = _row(counties, unmatched, "MD", rec.get("area"), _int(rec.get("outages")),
                 served=_int(rec.get("customers")), as_of=as_of)
        if r:
            rows.append(r)
    if len(rows) < 20:
        raise RuntimeError(f"Maryland returned {len(rows)} of 24 counties at {stamp}")
    return {"asOf": as_of, "rows": rows, "unmatched": unmatched}


def _get_with_modified(url, timeout=30):
    req = urllib.request.Request(url, headers={"User-Agent": UA, "Accept-Encoding": "identity"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        modified = resp.headers.get("Last-Modified")
        return resp.read(), (parsedate_to_datetime(modified) if modified else None)


def parse_mema(text, file_time, counties):
    """MEMA lists only towns with customers out; a Massachusetts county with
    no rows has none out among the listed utilities. "Last Updated" is Eastern
    wall-clock time such as "2026/12/28 09:40 am"."""
    reader = csv.DictReader(io.StringIO(text))
    need = {"Town", "County", "Utility", "Without Power", "Last Updated"}
    if not reader.fieldnames or not need <= set(reader.fieldnames):
        raise RuntimeError(f"MEMA CSV columns changed: {reader.fieldnames}")
    file_as_of = iso(file_time) if file_time else None
    per = {}        # geoid -> [out, oldest row time]
    unmatched = []
    for rec in reader:
        geoid = counties.find("MA", rec["County"])
        if geoid is None:
            unmatched.append(f"{rec['County']}, MA ({rec['Town']})")
            continue
        out = _int(rec["Without Power"])
        if out is None:
            raise RuntimeError(f"MEMA row without a count: {rec}")
        when = iso(eastern(rec["Last Updated"], "%Y/%m/%d %I:%M %p"))
        slot = per.setdefault(geoid, [0, when])
        slot[0] += out
        slot[1] = min(slot[1], when)
    row_times = [v[1] for v in per.values()]
    # The file's own time, unless a listed utility has not reported since.
    as_of = min(row_times + ([file_as_of] if file_as_of else [])) if (row_times or file_as_of) else None
    if as_of is None:
        raise RuntimeError("MEMA CSV has no rows and no Last-Modified time")
    rows = []
    for geoid in counties.in_state("MA"):
        out, when = per.get(geoid, (0, file_as_of or as_of))
        rows.append({"geoid": geoid, "out": out, "served": None, "asOf": when, "etr": None})
    return {"asOf": as_of, "rows": rows, "unmatched": unmatched}


def fetch_mema(counties):
    raw, modified = _get_with_modified(MEMA)
    return parse_mema(raw.decode("utf-8-sig", "replace"), modified, counties)


def duke_etr(text):
    """Duke's ETR strings ("2026-12-28 15:00:00") carry no zone. They read as
    UTC: as Eastern time, START_TIME on the same layer would be in the future."""
    if not text:
        return None
    try:
        return iso(datetime.strptime(str(text).strip()[:19], "%Y-%m-%d %H:%M:%S")
                   .replace(tzinfo=timezone.utc))
    except ValueError:
        return None


def fetch_duke(counties):
    as_of = iso(_layer_edit_time(DUKE))
    feats = arcgis(DUKE, outFields="COUNTY_NAME,STATE_NAME,CUSTOMER_SERVED,CUSTOMER_OUT,ETR",
                   returnGeometry="false")
    rows, unmatched = [], []
    for f in feats:
        p = f.get("properties") or {}
        r = _row(counties, unmatched, p.get("STATE_NAME"), p.get("COUNTY_NAME"),
                 _int(p.get("CUSTOMER_OUT")), served=_int(p.get("CUSTOMER_SERVED")),
                 as_of=as_of, etr=duke_etr(p.get("ETR")))
        if r:
            rows.append(r)
    if len(rows) < 200:
        raise RuntimeError(f"Duke Energy returned only {len(rows)} counties")
    return {"asOf": as_of, "rows": rows, "unmatched": unmatched}


FETCHERS = {"caloes": fetch_caloes, "maryland": fetch_maryland, "mema": fetch_mema,
            "duke": fetch_duke}


# ---------------------------------------------------------------- last good

def _last_good_path(sid):
    return Path(CACHE_DIR or ".") / f"outages_{sid}.json"


def save_last_good(sid, result):
    path = _last_good_path(sid)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(result, separators=(",", ":")))
    os.replace(tmp, path)


def load_last_good(sid):
    try:
        return json.loads(_last_good_path(sid).read_text())
    except (OSError, ValueError):
        return None


# ---------------------------------------------------------------- merge

def _parse(ts):
    return datetime.fromisoformat(ts.replace("Z", "+00:00")) if ts else None


def merge(counties, results, now):
    """results: sid -> fetch result (fresh or last good) or None. One feature
    per county: a complete source replaces partial ones in its counties;
    partial sources in the same county count different utilities and add up."""
    by_county = {}
    for sid in SOURCE_ORDER:
        res = results.get(sid)
        if not res:
            continue
        for row in res["rows"]:
            by_county.setdefault(row["geoid"], []).append((sid, row))

    feats = []
    for geoid, entries in sorted(by_county.items()):
        complete = [e for e in entries if SOURCES[e[0]]["complete"]]
        if complete:
            entries = complete[:1]
        sids = [sid for sid, _ in entries]
        out = sum(r["out"] for _, r in entries)
        served = (sum(r["served"] for _, r in entries)
                  if all(r["served"] is not None for _, r in entries) else None)
        as_of = min(r["asOf"] for _, r in entries)
        stale = now - _parse(as_of) > STALE_AFTER
        etrs = [r["etr"] for _, r in entries if r.get("etr")]
        pct = round(100.0 * out / served, 2) if served else None
        county = counties.by_geoid[geoid]
        credit = " and ".join(SOURCES[s]["credit"] for s in sids)
        scope = "; ".join(SOURCES[s]["scope"] for s in sids)
        title = f"{county['lsad']}, {county['state']}"
        body = lines(
            f"{out:,} customers without power" + (f" ({pct:g}%)" if pct is not None else ""),
            f"of {served:,} customers served" if served else "",
            scope,
            f"Estimated restoration (Duke Energy): {fmt_utc(_parse(max(etrs)))}" if etrs else "",
            f"Delayed: last updated {fmt_utc(_parse(as_of))}" if stale else f"As of {fmt_utc(_parse(as_of))}",
            f"Source: {credit}",
        )
        feats.append(feature(
            county["geometry"], _title=title, _body=body, _color=out_color(out),
            fips=geoid, state=county["state"], county=county["lsad"],
            customersOut=out, customersServed=served, percentOut=pct,
            source="+".join(sids), credit=credit, scope=scope, asOf=as_of, stale=stale,
            etr=max(etrs) if etrs else None))
    return feats


# ---------------------------------------------------------------- job

def build_power_outages(now=None):
    now = now or datetime.now(timezone.utc)
    counties = load_counties(now)
    results, status, problems = {}, {}, []
    for sid in SOURCE_ORDER:
        try:
            res = FETCHERS[sid](counties)
            save_last_good(sid, res)
            status[sid] = {"ok": True, "asOf": res["asOf"], "counties": len(res["rows"])}
        except Exception as e:  # noqa: BLE001
            log.warning("power_outages: %s failed: %s", sid, e)
            res = load_last_good(sid)
            status[sid] = {"ok": False, "error": str(e)[:200]}
            if res:
                status[sid].update(asOf=res["asOf"], counties=len(res["rows"]), lastGood=True)
                problems.append(f"{SOURCES[sid]['credit']} failed; showing its data from "
                                f"{fmt_utc(_parse(res['asOf']))}")
            else:
                problems.append(f"{SOURCES[sid]['credit']} failed and has no earlier data")
        if res:
            results[sid] = res
            if res.get("unmatched"):
                status[sid]["unmatched"] = res["unmatched"][:20]
                problems.append(f"{SOURCES[sid]['credit']}: {len(res['unmatched'])} counties "
                                f"not matched ({', '.join(res['unmatched'][:3])})")
            if status[sid]["ok"] and now - _parse(res["asOf"]) > STALE_AFTER:
                problems.append(f"{SOURCES[sid]['credit']} data is from "
                                f"{fmt_utc(_parse(res['asOf']))}")
    if not any(s["ok"] for s in status.values()):
        raise RuntimeError("every outage source failed: " +
                           "; ".join(f"{k}: {v.get('error')}" for k, v in status.items()))

    feats = merge(counties, results, now)
    col = fc(feats)
    col["coverage"] = COVERAGE_NOTE
    col["sources"] = {sid: dict(status[sid], credit=SOURCES[sid]["credit"],
                                scope=SOURCES[sid]["scope"]) for sid in SOURCE_ORDER}
    col["credits"] = [SOURCES[sid]["credit"] for sid in SOURCE_ORDER if sid in results]
    col["terms"] = {"duke": "Public, please cite Duke Energy. Data not for resale."}
    if problems:
        col["partial"] = "; ".join(problems)
    # "generated" has to stay in the last bytes of the file (common.stamp_generated).
    col["generated"] = col.pop("generated")
    return _partial_out(col)


# Every 30 minutes, and a failed run waits as long before trying again: the
# sources are public services run by states and a utility, and refresh every
# 15-30 minutes themselves, so polling more often gains little.
POLL_SECONDS = 1800

JOBS = [
    ("power_outages", POLL_SECONDS, build_power_outages, POLL_SECONDS),
]
