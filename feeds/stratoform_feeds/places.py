"""Place and ZIP code index for the app's place search.

Sources, all US Census Bureau, public domain, no key:
  - Gazetteer files: incorporated places and census-designated places, and
    ZIP Code Tabulation Areas (ZCTAs), with internal points and land areas.
    Published once a year; the newest year is used.
  - The 2020 ZCTA-to-place relationship file: how much land each ZCTA
    shares with each place.

The job checks daily and refetches every 30 days, then writes

    <root>/places/index.json

which the data server searches (/api/feeds/places.json?q=). It lives outside
cache/ so the daemon's sweep never removes it: if a refresh fails, the last
index keeps answering, and its "year" and "built" say how old it is.

Index layout (compact rows, JSON):
    {"source": url, "year": 2025, "zipSource": url, "zipYear": 2025,
     "relSource": url or null, "built": iso,
     "places": [[name, state, lat, lon, kind, area_sqmi, incorporated], ...],
     "zips":   [[zip, lat, lon, area_sqmi, place, state, km], ...]}

A ZIP's place is the one it shares the most land with (km 0), or, for a ZIP
outside every place, the nearest one (km = distance to that place's edge).

A place's point is the Gazetteer internal point, which lies inside the
place's boundary but not always near its centre: San Francisco's boundary
takes in the Farallon Islands and its point is in the ocean. Where the point
is far from the land-weighted centre of the place's own ZIPs, that centre is
used instead.

There is no population in these files; the server ranks incorporated places
before census-designated ones, then by land area.
"""

import io
import json
import math
import os
import re
import time
import zipfile
from datetime import datetime, timezone

from .common import http_get, iso_now, log

DIR = None  # <root>/places, set by the daemon
REFRESH_DAYS = 30
BASE = "https://www2.census.gov/geo/docs/maps-data/data/gazetteer/{y}_Gazetteer/{y}_Gaz_{kind}_national.zip"
REL_URL = "https://www2.census.gov/geo/docs/maps-data/data/rel2020/zcta520/tab20_zcta520_place20_natl.txt"

# Name suffixes the Gazetteer appends to place names (by LSAD code, plus the
# consolidated governments listed under "00"). Longest first.
_SUFFIXES = sorted([
    "city and borough", "metropolitan government", "unified government",
    "consolidated government", "metro government", "urban county",
    "municipality", "corporation", "zona urbana", "comunidad",
    "borough", "village", "city", "town", "CDP",
], key=len, reverse=True)
_SUFFIX_RE = re.compile(r"\s+(" + "|".join(re.escape(s) for s in _SUFFIXES) + r")$")
_KIND = {"CDP": "community", "comunidad": "community", "zona urbana": "community",
         "village": "village", "town": "town", "borough": "borough"}
# FUNCSTAT: A active government, F fictitious (consolidated city balance),
# B, I, N partly or not functioning, S statistical (CDP).
_INCORPORATED = {"A", "B", "F", "I", "N"}
SQMI_KM2 = 2.589988


def clean_name(raw):
    """"Denver city" -> ("Denver", "city"); drops " (balance)". A name with
    no known suffix comes back with kind "place"."""
    name = raw.replace(" (balance)", "").strip()
    m = _SUFFIX_RE.search(name)
    if not m:
        return name, "place"
    base = name[:m.start()].strip()
    return (base or name), _KIND.get(m.group(1), "city")


def _rows(text):
    lines = [ln for ln in text.lstrip("\ufeff").splitlines() if ln.strip()]
    sep = "|" if "|" in lines[0] else "\t"
    head = [h.strip() for h in lines[0].split(sep)]
    for ln in lines[1:]:
        parts = [p.strip() for p in ln.split(sep)]
        if len(parts) >= len(head):
            yield dict(zip(head, parts))


def _zip_text(raw_zip):
    with zipfile.ZipFile(io.BytesIO(raw_zip)) as z:
        txt = next(n for n in z.namelist() if n.lower().endswith(".txt"))
        return z.read(txt).decode("utf-8", "replace")


def parse_places(text):
    """Gazetteer place file -> (rows, GEOIDs in the same order)."""
    out, geoids = [], []
    for r in _rows(text):
        try:
            lat, lon = float(r["INTPTLAT"]), float(r["INTPTLONG"])
            area = float(r.get("ALAND_SQMI") or 0)
        except (KeyError, ValueError):
            continue
        name, kind = clean_name(r.get("NAME", ""))
        if not name:
            continue
        inc = 1 if r.get("FUNCSTAT") in _INCORPORATED else 0
        if kind == "place":
            kind = "city" if inc else "community"
        out.append([name, r.get("USPS", ""), round(lat, 4), round(lon, 4), kind, round(area, 3), inc])
        geoids.append(r.get("GEOID", ""))
    return out, geoids


def parse_zcta(text):
    """Gazetteer ZCTA file -> {zip: (lat, lon, area_sqmi)}."""
    out = {}
    for r in _rows(text):
        try:
            out[r["GEOID"]] = (float(r["INTPTLAT"]), float(r["INTPTLONG"]), float(r.get("ALAND_SQMI") or 0))
        except (KeyError, ValueError):
            continue
    return out


def parse_rel(text):
    """ZCTA-to-place relationship file -> {zip: [(place GEOID, shared land m2,
    ZCTA land m2), ...]}. Rows for land outside any ZCTA are skipped."""
    out = {}
    for r in _rows(text):
        z, p = r.get("GEOID_ZCTA5_20", ""), r.get("GEOID_PLACE_20", "")
        if not z or not p:
            continue
        try:
            part, zland = float(r.get("AREALAND_PART") or 0), float(r.get("AREALAND_ZCTA5_20") or 0)
        except ValueError:
            continue
        if part > 0:
            out.setdefault(z, []).append((p, part, zland))
    return out


def _km(lat1, lon1, lat2, lon2):
    p1, p2 = math.radians(lat1), math.radians(lat2)
    a = (math.sin((p2 - p1) / 2) ** 2 +
         math.cos(p1) * math.cos(p2) * math.sin(math.radians(lon2 - lon1) / 2) ** 2)
    return 6371.0 * 2 * math.asin(min(1.0, math.sqrt(a)))


def _radius_km(area_sqmi):
    """Radius of a circle with the place's land area."""
    return math.sqrt(max(0.0, area_sqmi) * SQMI_KM2 / math.pi)


def recentre(places, geoids, zcta, rel):
    """Moves a place's point to the land-weighted centre of the ZIPs that
    mostly lie in it, when its Gazetteer point is far from that centre
    (more than half its equivalent radius, and at least 3 km). Returns the
    number of places moved."""
    by_geoid = {g: i for i, g in enumerate(geoids)}
    acc = {}
    for z, parts in rel.items():
        if z not in zcta:
            continue
        zlat, zlon, _ = zcta[z]
        for g, part, zland in parts:
            i = by_geoid.get(g)
            # Only ZIPs mostly inside the place: a big rural ZIP that clips a
            # town would pull the town's centre out into the country.
            if i is None or zland <= 0 or part / zland < 0.5:
                continue
            a = acc.setdefault(i, [0.0, 0.0, 0.0])
            a[0] += zlat * part
            a[1] += zlon * part
            a[2] += part
    moved = 0
    for i, (sl, so, w) in acc.items():
        p = places[i]
        clat, clon = sl / w, so / w
        if _km(p[2], p[3], clat, clon) > max(3.0, 0.5 * _radius_km(p[5])):
            p[2], p[3] = round(clat, 4), round(clon, 4)
            moved += 1
    return moved


def zip_rows(zcta, places, geoids, rel):
    """ZIP rows with their place: the one sharing the most land, else the
    nearest by distance to its edge (a circle of its land area) within 40 km.
    The ZCTA file has no state, so the place gives it."""
    by_geoid = {g: i for i, g in enumerate(geoids)}
    grid = {}
    for p in places:
        grid.setdefault((int(math.floor(p[2])), int(math.floor(p[3]))), []).append(p)
    out = []
    for z in sorted(zcta):
        lat, lon, area = zcta[z]
        best, best_d = None, None
        parts = [(part, by_geoid[g]) for g, part, _ in rel.get(z, ()) if g in by_geoid]
        if parts:
            best, best_d = places[max(parts)[1]], 0.0
        else:
            ci, cj = int(math.floor(lat)), int(math.floor(lon))
            limit = 40.0
            for di in (-1, 0, 1):
                for dj in (-1, 0, 1):
                    for p in grid.get((ci + di, cj + dj), ()):
                        d = max(0.0, _km(lat, lon, p[2], p[3]) - _radius_km(p[5]))
                        if not p[6]:
                            d += 3.0   # a town a little farther away reads better than a CDP
                        if d < limit:
                            best, best_d, limit = p, d, d
        out.append([z, round(lat, 4), round(lon, 4), round(area, 3),
                    best[0] if best else "", best[1] if best else "",
                    round(best_d, 1) if best else None])
    return out


def _fetch_newest(kind, now=None):
    """Newest published year of one Gazetteer file: (year, url, bytes)."""
    year = (now or datetime.now(timezone.utc)).year
    errors = []
    for y in (year, year - 1, year - 2):
        url = BASE.format(y=y, kind=kind)
        try:
            return y, url, http_get(url, timeout=120, attempts=1)
        except Exception as e:  # noqa: BLE001 - a missing year is a 404
            errors.append(f"{y}: {e}")
    raise RuntimeError(f"no Census Gazetteer {kind} file: " + "; ".join(errors))


def build_index(place_text, zcta_text, rel_text):
    places, geoids = parse_places(place_text)
    zcta = parse_zcta(zcta_text)
    rel = parse_rel(rel_text) if rel_text else {}
    moved = recentre(places, geoids, zcta, rel) if rel else 0
    zips = zip_rows(zcta, places, geoids, rel)
    return places, zips, moved


def build(now=None):
    year, url, raw_places = _fetch_newest("place", now)
    zyear, zurl, raw_zips = _fetch_newest("zcta", now)
    warning, rel_text = None, None
    try:
        rel_text = http_get(REL_URL, timeout=180, attempts=2).decode("utf-8", "replace")
    except Exception as e:  # noqa: BLE001
        warning = f"ZIP-to-place file unavailable, ZIP labels are approximate: {e}"
    places, zips, moved = build_index(_zip_text(raw_places), _zip_text(raw_zips), rel_text)
    if len(places) < 10000 or len(zips) < 10000:
        raise RuntimeError(f"Gazetteer looks incomplete: {len(places)} places, {len(zips)} ZIPs")
    index = {"source": url, "year": year, "zipSource": zurl, "zipYear": zyear,
             "relSource": REL_URL if rel_text else None, "built": iso_now(),
             "places": places, "zips": zips}
    return index, moved, warning


def run():
    path = DIR / "index.json"
    DIR.mkdir(parents=True, exist_ok=True)
    if path.exists() and time.time() - path.stat().st_mtime < REFRESH_DAYS * 86400:
        return "index is current"
    index, moved, warning = build()
    body = json.dumps(index, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    tmp = path.with_suffix(".tmp")
    tmp.write_bytes(body)
    os.replace(tmp, path)
    summary = (f"{len(index['places'])} places ({index['year']}, {moved} recentred), "
               f"{len(index['zips'])} ZIPs ({index['zipYear']}), {len(body) / 1e6:.1f} MB")
    log.info("places: %s", summary)
    # The daemon records a warning on a success that lacks one of its sources.
    return {"warning": warning} if warning else summary


# Checked daily; the files are refetched every 30 days. A failed fetch is
# retried after 6 hours (Census servers, not a tight loop).
JOBS = [("places", 86400, run, 6 * 3600)]
