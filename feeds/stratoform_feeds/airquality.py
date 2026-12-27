"""Air quality and sun: AirNow monitor AQI (hourly), AirNow reporting-area
AQI forecasts, and the EPA/NOAA hourly UV index forecast (EPA Envirofacts)
for the AirNow reporting-area cities.

All three are keyless public files. AirNow's files carry their own
disclaimer: the numbers are preliminary and not checked; the app says so.
"""

import csv
import io
import json
import urllib.error
from datetime import date, datetime, timedelta, timezone
from urllib.parse import quote

from .common import *  # noqa: F401,F403
from .common import _geojson_out, log

AIRNOW = "https://files.airnowtech.org/airnow/"
ENVIROFACTS_UV = "https://data.epa.gov/efservice/getEnvirofactsUVHOURLY/CITY/{city}/STATE/{state}/JSON"

# EPA AQI categories: upper bound, name, colour.
AQI_CATS = [(50, "Good", "#00e400"), (100, "Moderate", "#ffff00"),
            (150, "Unhealthy for sensitive groups", "#ff7e00"), (200, "Unhealthy", "#ff0000"),
            (300, "Very unhealthy", "#8f3f97"), (10 ** 6, "Hazardous", "#7e0023")]
CAT_BY_NAME = {"good": 1, "moderate": 2, "unhealthy for sensitive groups": 3, "usg": 3,
               "unhealthy": 4, "very unhealthy": 5, "hazardous": 6}
POLLUTANT = {"OZONE": "Ozone", "PM25": "PM2.5", "PM2.5": "PM2.5", "PM10": "PM10", "NO2": "NO2",
             "CO": "CO", "SO2": "SO2"}

US_STATES = set("AL AK AZ AR CA CO CT DE DC FL GA HI ID IL IN IA KS KY LA ME MD MA MI MN MS MO MT NE NV "
                "NH NJ NM NY NC ND OH OK OR PA RI SC SD TN TX UT VT VA WA WV WI WY PR".split())
TZ_HOURS = {"EST": -5, "EDT": -4, "CST": -6, "CDT": -5, "MST": -7, "MDT": -6, "PST": -8, "PDT": -7,
            "AKST": -9, "AKDT": -8, "HST": -10, "AST": -4, "ADT": -3}


def aqi_cat(aqi):
    """1-6 category, name, colour for an AQI value."""
    for i, (hi, name, color) in enumerate(AQI_CATS):
        if aqi <= hi:
            return i + 1, name, color
    return 6, AQI_CATS[-1][1], AQI_CATS[-1][2]


def cat_info(n):
    n = max(1, min(6, int(n)))
    return AQI_CATS[n - 1][1], AQI_CATS[n - 1][2]


def _int(s):
    try:
        v = float(s)
    except (TypeError, ValueError):
        return None
    return int(round(v)) if v >= 0 else None


# ------------------------------------------------------------ AQI at monitors

AQI_NOW_MAX_BACK = 3

def build_aqi_now():
    """The newest complete hour of AirNow HourlyAQObs: every active monitor
    with an AQI, overall AQI = the highest of its pollutants."""
    now = datetime.now(timezone.utc)
    text, hour = None, None
    # AirNow posts an hour's file 30-90 minutes after it ends. Older than
    # AQI_NOW_MAX_BACK hours is no longer "current": fail the job (the last
    # file stays, its "generated" stops advancing, status.json shows why).
    for back in range(1, AQI_NOW_MAX_BACK + 1):
        h = now - timedelta(hours=back)
        url = f"{AIRNOW}{h:%Y}/{h:%Y%m%d}/HourlyAQObs_{h:%Y%m%d%H}.dat"
        try:
            raw = http_get(url, timeout=60, attempts=2)
        except Exception as e:  # noqa: BLE001 - not published yet
            log.debug("AirNow %s: %s", url, e)
            continue
        if raw.count(b"\n") > 500:
            text, hour = raw.decode("utf-8", "replace"), h.replace(minute=0, second=0, microsecond=0)
            break
    if text is None:
        raise RuntimeError(f"no AirNow HourlyAQObs file in the last {AQI_NOW_MAX_BACK} hours")
    feats = []
    for r in csv.DictReader(io.StringIO(text)):
        if r.get("Status") and r["Status"] != "Active":
            continue
        vals = {k: _int(r.get(k + "_AQI")) for k in ("OZONE", "PM25", "PM10", "NO2")}
        vals = {k: v for k, v in vals.items() if v is not None}
        if not vals:
            continue
        try:
            lat, lon = float(r["Latitude"]), float(r["Longitude"])
        except (KeyError, ValueError):
            continue
        if lat == 0 and lon == 0:
            continue
        main = max(vals, key=vals.get)
        aqi = vals[main]
        cat, name, color = aqi_cat(aqi)
        try:
            t = datetime.strptime(r["ValidDate"] + " " + r["ValidTime"], "%m/%d/%Y %H:%M").replace(tzinfo=timezone.utc)
        except (KeyError, ValueError):
            t = hour
        parts = " · ".join(f"{POLLUTANT[k]} {v}" for k, v in sorted(vals.items(), key=lambda kv: -kv[1]))
        area = (r.get("ReportingArea_PipeDelimited") or "").split("|")[0]
        site = (r.get("SiteName") or "Monitor").strip()
        feats.append(feature({"type": "Point", "coordinates": [round(lon, 4), round(lat, 4)]},
                             _title=f"AQI {aqi} · {name}",
                             _body=lines(f"{site}" + (f" ({area})" if area and area != site else ""),
                                         f"Main pollutant {POLLUTANT[main]}",
                                         f"By pollutant: {parts}" if len(vals) > 1 else "",
                                         f"Observed {fmt_utc(t)} (hourly AQI)",
                                         "Preliminary data, not verified",
                                         f"Source: AirNow · {r.get('DataSource') or ''}".rstrip(" ·")),
                             _color=color, _label=str(aqi), aqi=aqi, cat=cat, main=POLLUTANT[main],
                             t=int(t.timestamp()), site=site))
    feats.sort(key=lambda f: f["properties"]["aqi"])
    out = fc(feats)
    out["hour"] = hour.strftime("%Y-%m-%dT%H:%M:%SZ")
    return _geojson_out(out)


# ------------------------------------------------------------ reporting areas

def _reporting_rows():
    text = http_get(AIRNOW + "today/reportingarea.dat", timeout=90).decode("utf-8", "replace")
    for row in csv.reader(io.StringIO(text), delimiter="|"):
        if len(row) < 14:
            continue
        try:
            lat, lon = float(row[9]), float(row[10])
        except ValueError:
            continue
        yield {"issue": row[0], "valid": row[1], "time": row[2], "tz": row[3].strip(),
               "type": row[5], "primary": row[6] == "Y", "area": row[7].strip(), "state": row[8].strip(),
               "lat": lat, "lon": lon, "param": row[11].strip(), "aqi": _int(row[12]),
               "cat": row[13].strip(), "action": row[14].strip().lower() == "yes" if len(row) > 14 else False,
               "discussion": row[15].strip() if len(row) > 15 else "",
               "agency": row[16].strip() if len(row) > 16 else ""}


def _mdy(s):
    try:
        return datetime.strptime(s, "%m/%d/%y").date()
    except ValueError:
        return None


def build_aqi_forecast():
    """AirNow reporting-area forecasts: one point per area with each day's
    forecast category (and AQI when the forecaster gave a number), coloured
    by the first day forecast for (today, local)."""
    areas = {}
    for r in _reporting_rows():
        if r["type"] != "F":
            continue
        d = _mdy(r["valid"])
        if d is None:
            continue
        key = (r["area"], r["state"])
        a = areas.setdefault(key, {"lat": r["lat"], "lon": r["lon"], "tz": r["tz"], "days": {},
                                   "agency": r["agency"], "discussion": r["discussion"]})
        cat = CAT_BY_NAME.get(r["cat"].lower())
        if cat is None and r["aqi"] is not None:
            cat = aqi_cat(r["aqi"])[0]
        if cat is None:
            continue
        day = a["days"].setdefault(d, {"cat": 0, "aqi": None, "param": "", "action": False})
        rank = (cat, r["aqi"] or -1)
        if rank > (day["cat"], day["aqi"] or -1):
            day.update(cat=cat, aqi=r["aqi"], param=POLLUTANT.get(r["param"].upper(), r["param"]))
        day["action"] = day["action"] or r["action"]
    now = datetime.now(timezone.utc)
    feats = []
    for (area, state), a in areas.items():
        off = TZ_HOURS.get(a["tz"], -6)
        today = (now + timedelta(hours=off)).date()
        days = sorted(d for d in a["days"] if d >= today)
        if not days:
            continue
        out_days = []
        for d in days[:4]:
            x = a["days"][d]
            name, color = cat_info(x["cat"])
            out_days.append({"date": d.isoformat(), "cat": x["cat"], "name": name, "color": color,
                             "aqi": x["aqi"], "param": x["param"], "action": x["action"]})
        first = out_days[0]
        def line(x):
            dd = date.fromisoformat(x["date"])
            label = "Today" if dd == today else ("Tomorrow" if dd == today + timedelta(days=1) else f"{dd:%a %d %b}")
            return (f"{label}: {x['name']}" + (f" (AQI {x['aqi']})" if x["aqi"] is not None else "") +
                    (f", {x['param']}" if x["param"] else "") + (" · Action day" if x["action"] else ""))
        feats.append(feature({"type": "Point", "coordinates": [round(a["lon"], 4), round(a["lat"], 4)]},
                             _title=f"AQI forecast · {area}, {state}",
                             _body=lines(*[line(x) for x in out_days],
                                         f"Forecast by {a['agency']}" if a["agency"] else "",
                                         "Source: AirNow reporting-area forecasts"),
                             _color=first["color"], _label=area, cat=first["cat"],
                             area=area, state=state, days=out_days))
    feats.sort(key=lambda f: f["properties"]["cat"])
    return _geojson_out(fc(feats))


# ------------------------------------------------------------ UV index
#
# Envirofacts is a shared API with a rate limit and answers one city per
# request, so the job asks slowly (one request a second, one thread), at most
# UV_PER_RUN cities a run, and only for cities whose forecast is not yet for
# their local today. The city cache survives restarts in cache/uv_cities.json.

CACHE_DIR = None
UV_PER_RUN = 400
UV_PAUSE = 1.0
# A run whose requests mostly fail (Envirofacts down) fails the job, once it
# has asked at least this many.
UV_MIN_ASKED_TO_JUDGE = 5


class RateLimited(Exception):
    pass


class _NotPosted:
    """Envirofacts answered 404 "could not be found": no hourly forecast for
    that name right now (between the end of one day's forecast and the next,
    or a name it does not know). Not a failure of the service."""

    def __bool__(self):
        return False


NOT_POSTED = _NotPosted()


UV_SUFFIXES = (" metro area", " metropolitan area", " metro", " area", " region")
UV_SKIP = ("county", "counties", "region", "national", "central", "north", "south", "east", "west",
           "coast", "vly", "valley", "waters", "nation", "mountain", "plains", "border", "islands",
           "upper", "lower", "statewide", "lake", "basin", "desert", "peninsula", "forest")


def _uv_names(area):
    """Envirofacts city names to try for an AirNow reporting area, or []."""
    a = area.strip()
    full = a
    for suf in UV_SUFFIXES:
        if a.lower().endswith(suf):
            a = a[: -len(suf)].strip()
            break
    names = [full, a]
    for sep in ("-", " and ", "/", ","):
        if sep in a:
            names.append(a.split(sep)[0].strip())
    return [n for n in dict.fromkeys(names)
            if len(n) > 2 and not any(w in n.lower() for w in UV_SKIP)]


def _is_unknown_city_error(e):
    """True for the answer Envirofacts gives a city name it has no forecast
    rows for: HTTP 500 with {"error": "'NoneType' object has no attribute
    'get'"}. It used to send the same body with a 200. Any other 5xx, or a 500
    with a different body, is still an outage and counts as a failure."""
    if e.code != 500:
        return False
    try:
        body = json.loads(e.read(4096) or b"")
    except (ValueError, OSError):
        return False
    return isinstance(body, dict) and "NoneType" in str(body.get("error", ""))


def _uv_city(city, state, off):
    """Hourly forecast rows for one city: list, [] if Envirofacts does not know
    the name, NOT_POSTED on a 404, None on failure. Raises RateLimited."""
    url = ENVIROFACTS_UV.format(city=quote(city, safe=""), state=quote(state, safe=""))
    try:
        raw = http_get(url, timeout=40, attempts=2)
    except urllib.error.HTTPError as e:
        log.debug("uv %s, %s: %s", city, state, e)
        if e.code == 404:
            return NOT_POSTED
        if _is_unknown_city_error(e):
            return []
        return None
    except Exception as e:  # noqa: BLE001
        log.debug("uv %s, %s: %s", city, state, e)
        return None
    if raw.lstrip()[:1] not in (b"[", b"{"):
        if b"Rate limit" in raw:
            raise RateLimited()
        return None
    try:
        rows = json.loads(raw)
    except ValueError:
        return None
    if isinstance(rows, dict) and rows.get("error"):
        return []        # Envirofacts fails for some city names; treat as unknown
    if not isinstance(rows, list):
        return None
    hours = []
    for r in rows:
        try:
            local = datetime.strptime(r["DATE_TIME"], "%b/%d/%Y %I %p")
            uv = float(r["UV_VALUE"])
        except (KeyError, ValueError, TypeError):
            continue
        t = int((local - timedelta(hours=off)).replace(tzinfo=timezone.utc).timestamp()) if off is not None else None
        hours.append({"t": t, "local": local.strftime("%Y-%m-%dT%H:00"), "uv": uv})
    return hours


UV_COLORS = [(2, "#4eb400"), (5, "#f7e400"), (7, "#f88700"), (10, "#d8001d"), (99, "#998cff")]
UV_WORDS = [(2, "Low"), (5, "Moderate"), (7, "High"), (10, "Very high"), (99, "Extreme")]


def uv_color(v):
    return next(c for hi, c in UV_COLORS if v <= hi)


def uv_word(v):
    return next(w for hi, w in UV_WORDS if v <= hi)


def _uv_cache_path():
    return (CACHE_DIR / "uv_cities.json") if CACHE_DIR else None


def _load_uv_cache():
    p = _uv_cache_path()
    try:
        return json.loads(p.read_text()) if p and p.exists() else {}
    except (OSError, ValueError):
        return {}


def _save_uv_cache(cache):
    p = _uv_cache_path()
    if p:
        write_json(p, cache)


def _us_dst(now):
    """US daylight saving time in effect (second Sunday of March to first
    Sunday of November, 2 am local; close enough for an hour label)."""
    y = now.year
    mar = datetime(y, 3, 8 + (6 - datetime(y, 3, 8).weekday()) % 7, 8, tzinfo=timezone.utc)
    nov = datetime(y, 11, 1 + (6 - datetime(y, 11, 1).weekday()) % 7, 6, tzinfo=timezone.utc)
    return mar <= now < nov


def _uv_candidates(now):
    """Cities to ask for: AirNow reporting areas, then the principal city of
    every metro area (CBSA) with an active AirNow monitor (e.g. Minneapolis
    for "Twin Cities"). key -> {names, state, lat, lon, off}"""
    out = {}
    for r in _reporting_rows():
        key = f"{r['area']}|{r['state']}"
        if r["state"] in US_STATES and key not in out and r["tz"] in TZ_HOURS:
            out[key] = {"names": _uv_names(r["area"]), "state": r["state"], "lat": r["lat"],
                        "lon": r["lon"], "off": TZ_HOURS[r["tz"]]}
    try:
        text = http_get(AIRNOW + "today/Monitoring_Site_Locations_V2.dat", timeout=120).decode("utf-8", "replace")
    except Exception as e:  # noqa: BLE001 - reporting areas alone still work
        log.warning("uv: monitoring site list failed: %s", e)
        return out
    dst = _us_dst(now)
    metros = {}
    for r in csv.DictReader(io.StringIO(text), delimiter="|"):
        name = (r.get("CBSA_Name") or "").strip()
        if not name or r.get("Status") != "Active" or ", " not in name:
            continue
        city, states = name.rsplit(", ", 1)
        city = city.split("-")[0].split("/")[0].strip()
        state = states.split("-")[0].strip()
        if state not in US_STATES:
            continue
        try:
            lat, lon, off = float(r["Latitude"]), float(r["Longitude"]), float(r["GMTOffset"])
        except (KeyError, ValueError):
            continue
        m = metros.setdefault(f"{city}|{state}", {"lat": 0.0, "lon": 0.0, "n": 0, "off": off})
        m["lat"] += lat
        m["lon"] += lon
        m["n"] += 1
    known = {tuple(k.split("|")) for k in out}
    for key, m in metros.items():
        city, state = key.split("|")
        if (city, state) in known:
            continue
        off = m["off"] + (1 if dst and state not in ("AZ", "HI", "PR") else 0)
        out["metro:" + key] = {"names": [city], "state": state, "lat": m["lat"] / m["n"],
                               "lon": m["lon"] / m["n"], "off": off}
    return out


def _uv_is_today(hours, now, grace_hours=3):
    """True when a city's forecast is for its local today. The local offset
    comes from the first hour's UTC and local times; without it, the last
    forecast hour must be within `grace_hours` of now."""
    first = hours[0]
    day = first.get("local", "")[:10]
    if first.get("t") is not None:
        try:
            local = datetime.fromisoformat(first["local"])
        except ValueError:
            return False
        off = local - datetime.fromtimestamp(first["t"], timezone.utc).replace(tzinfo=None)
        return day == (now.replace(tzinfo=None) + off).date().isoformat()
    last = hours[-1].get("t")
    return last is not None and last >= now.timestamp() - grace_hours * 3600


def build_uv():
    """Hourly UV index forecast (NOAA CPC / EPA, via EPA Envirofacts) for the
    US cities in _uv_candidates whose name Envirofacts knows."""
    import time
    now = datetime.now(timezone.utc)
    cands = _uv_candidates(now)
    cache = _load_uv_cache()      # key -> {name, hours, lat, lon} or {unknownUntil}
    asked, failures, limited = 0, 0, False
    for key, c in sorted(cands.items()):
        ent = cache.get(key, {})
        today = (now + timedelta(hours=c["off"])).date().isoformat()
        if ent.get("hours") and ent["hours"][0]["local"][:10] >= today:
            continue
        if ent.get("unknownUntil", "") > now.isoformat():
            continue
        if limited or asked >= UV_PER_RUN:
            continue
        names = [ent["name"]] if ent.get("name") else c["names"]
        got, failed = None, False
        for name in names:
            try:
                time.sleep(UV_PAUSE)
                asked += 1
                hours = _uv_city(name, c["state"], c["off"])
            except RateLimited:
                log.info("uv: Envirofacts rate limit after %d requests, the rest next run", asked)
                limited = True
                break
            if hours:
                got = (name, hours)
                break
            if hours is None:
                failures += 1
            # No answer either way: ask again next run, don't mark unknown.
            failed = failed or hours is None or hours is NOT_POSTED
        if limited:
            continue
        if got:
            cache[key] = {"name": got[0], "hours": got[1], "lat": c["lat"], "lon": c["lon"]}
        elif not ent.get("hours") and not failed:
            # Not a city Envirofacts knows by that name: ask again in 3 days.
            cache[key] = {"unknownUntil": (now + timedelta(days=3)).isoformat()}
    _save_uv_cache(cache)
    if asked >= UV_MIN_ASKED_TO_JUDGE and failures * 2 > asked:
        raise RuntimeError(f"{failures} of {asked} Envirofacts UV requests failed")

    feats = []
    for key, ent in cache.items():
        hours = ent.get("hours")
        if not hours:
            continue
        state = key.split("|", 1)[1]
        # Only a forecast for the city's local today: the app labels it
        # "today", and a city not re-asked yet (rate limit, Envirofacts down)
        # drops out at its midnight rather than show yesterday's.
        if not _uv_is_today(hours, now):
            continue
        mx = max(h["uv"] for h in hours)
        peak = [h for h in hours if h["uv"] == mx]
        day = hours[0]["local"][:10]
        span = datetime.fromisoformat(peak[0]["local"]).strftime("%-I %p")
        if len(peak) > 1:
            span += " to " + (datetime.fromisoformat(peak[-1]["local"]) + timedelta(hours=1)).strftime("%-I %p")
        feats.append(feature({"type": "Point", "coordinates": [round(ent["lon"], 4), round(ent["lat"], 4)]},
                             _title=f"UV index {mx:g} · {uv_word(mx)}",
                             _body=lines(f"{ent['name']}, {state}, {datetime.fromisoformat(day):%a %d %b}",
                                         f"Highest {span} local" if mx > 0 else "",
                                         "Forecast for solar noon sky conditions",
                                         "Source: NOAA/EPA UV index forecast (EPA Envirofacts)"),
                             _color=uv_color(mx), _label=f"{mx:g}", uvmax=mx, city=ent["name"],
                             state=state, day=day, hours=hours))
    if not feats:
        raise RuntimeError("no UV forecast yet (Envirofacts unreachable or rate limited)")
    log.info("uv: %d cities (%d requests this run%s)", len(feats), asked, ", rate limited" if limited else "")
    return _geojson_out(fc(feats))


JOBS = [
    ("aqi_now", 1200, build_aqi_now),
    ("aqi_forecast", 3600, build_aqi_forecast),
    ("uv", 1800, build_uv),
]
