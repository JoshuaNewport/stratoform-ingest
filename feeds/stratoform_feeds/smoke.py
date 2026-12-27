"""Fire and smoke: NIFC WFIGS incident points, NOAA HMS satellite fire
detections and NOAA HMS smoke plumes (light / medium / heavy).

Gridded smoke (HRRR near-surface and vertically integrated smoke) is not here:
stratoform-models writes it as the HRRR products `smoke` and `smokecol`.
"""

import xml.etree.ElementTree as ET
from datetime import datetime, timedelta, timezone

from .common import *  # noqa: F401,F403
from .common import _geojson_out, _partial_out, log
from .hazards import arcgis

WFIGS_POINTS = ("https://services3.arcgis.com/T4QMspbfLg3qTGWY/arcgis/rest/services/"
                "WFIGS_Incident_Locations_Current/FeatureServer/0/query")
HMS = "https://satepsanone.nesdis.noaa.gov/pub/FIRE/web/HMS/"


# ------------------------------------------------------------ WFIGS incidents

def _num(v):
    return float(v) if isinstance(v, (int, float)) else None


def build_fire_incidents():
    """Current wildfire and prescribed-fire incidents (points), newest
    IRWIN record per incident, with size, containment and update time."""
    flist = arcgis(WFIGS_POINTS,
                   where="FireOutDateTime IS NULL",
                   outFields="IncidentName,IncidentSize,PercentContained,IncidentTypeCategory,"
                             "FireDiscoveryDateTime,ModifiedOnDateTime_dt,POOState,POOCounty,"
                             "FireCause,TotalIncidentPersonnel,UniqueFireIdentifier,"
                             "ContainmentDateTime,IncidentManagementOrganization")
    feats = []
    for f in flist:
        g = f.get("geometry")
        if not g or g.get("type") != "Point":
            continue
        p = f.get("properties", {})
        name = (p.get("IncidentName") or "Unnamed").strip().title()
        for pre in ("Rx - ", "Rx-", "Rx "):
            if name.startswith(pre):
                name = name[len(pre):].strip()
        rx = p.get("IncidentTypeCategory") == "RX"
        acres = _num(p.get("IncidentSize"))
        cont = _num(p.get("PercentContained"))
        updated = from_epoch_ms(p.get("ModifiedOnDateTime_dt"))
        found = from_epoch_ms(p.get("FireDiscoveryDateTime"))
        crew = p.get("TotalIncidentPersonnel")
        state = str(p.get("POOState") or "").replace("US-", "")
        where = ", ".join(x for x in (p.get("POOCounty") and f"{p['POOCounty']} County", state) if x)
        body = lines(
            f"{acres:,.0f} acres" if acres is not None and acres >= 1 else
            (f"{acres:.1f} acres" if acres is not None else "Size not reported"),
            f"{cont:.0f}% contained" if cont is not None else "Containment not reported",
            where,
            f"Discovered {fmt_utc(found)}" if found else "",
            f"Updated {fmt_utc(updated)}" if updated else "",
            f"Personnel {crew}" if crew else "",
            f"Cause: {p.get('FireCause')}" if p.get("FireCause") else "",
            "Prescribed burn" if rx else "",
            f"Incident {p.get('UniqueFireIdentifier')}" if p.get("UniqueFireIdentifier") else "",
            "Source: NIFC WFIGS (IRWIN)",
        )
        a = acres or 0.0
        size = 0 if a < 100 else (1 if a < 1000 else (2 if a < 10000 else 3))
        feats.append(feature(round_geom(g, 4),
                             _title=name if name.lower().endswith((" fire", " complex", " burn", " rx")) else
                             f"{name} {'Rx burn' if rx else 'Fire'}",
                             _body=body, _color="#9aa3ad" if rx else "#ff5a1f",
                             _label=name if a >= 100 else "",
                             acres=round(a, 1), contained=cont if cont is not None else -1.0,
                             size=size, rx=1 if rx else 0,
                             updated=int(updated.timestamp()) if updated else 0))
    # Biggest on top.
    feats.sort(key=lambda x: x["properties"]["acres"])
    return _geojson_out(fc(feats))


# ------------------------------------------------------------ HMS fire points

HMS_CELL = 0.03     # degrees: detections closer than this merge into one hotspot
# UTC hour by which today's HMS fire file should be on the server. Before it a
# missing file is normal (yesterday's still covers the last 24 h); after it the
# layer would thin out over the day, so a missing file fails the job.
HMS_TODAY_DUE_HOUR = 8


def _hms_day_url(kind, day):
    if kind == "fire":
        return f"{HMS}Fire_Points/Text/{day:%Y/%m}/hms_fire{day:%Y%m%d}.txt"
    return f"{HMS}Smoke_Polygons/KML/{day:%Y/%m}/hms_smoke{day:%Y%m%d}.kml"


def build_hms_fire():
    """HMS fire detections of the last 24 hours (all GOES and polar
    satellites, analyst quality controlled). Repeat detections of one spot
    (GOES scans every 5-10 minutes) merge into one hotspot per 0.03° cell."""
    now = datetime.now(timezone.utc)
    missing = None
    cells = {}
    ok = 0
    for back in (1, 0):
        day = (now - timedelta(days=back)).date()
        try:
            text = http_get(_hms_day_url("fire", day), timeout=90).decode("utf-8", "replace")
        except Exception as e:  # noqa: BLE001 - today's file may not exist yet
            if back == 0 and now.hour >= HMS_TODAY_DUE_HOUR:
                raise RuntimeError(f"today's HMS fire file ({day}) unavailable at {now:%H}Z: {e}") from e
            if back == 0:
                log.info("HMS fire %s: %s (not due before %02dZ)", day, e, HMS_TODAY_DUE_HOUR)
            else:
                log.warning("HMS fire %s: %s", day, e)
                missing = f"yesterday's HMS file ({day}) unavailable"
            continue
        ok += 1
        for row in text.splitlines()[1:]:
            c = [x.strip() for x in row.split(",")]
            if len(c) < 8:
                continue
            try:
                lon, lat = float(c[0]), float(c[1])
                t = datetime.strptime(c[2] + c[3].zfill(4), "%Y%j%H%M").replace(tzinfo=timezone.utc)
                frp = float(c[7]) if c[7] not in ("", "-999.000") else 0.0
            except ValueError:
                continue
            age = (now - t).total_seconds() / 3600.0
            if age > 24 or age < -1:
                continue
            key = (round(lon / HMS_CELL), round(lat / HMS_CELL))
            cell = cells.get(key)
            if cell is None:
                cell = cells[key] = {"lon": 0.0, "lat": 0.0, "n": 0, "frp": 0.0,
                                     "first": t, "last": t, "sats": set()}
            cell["lon"] += lon
            cell["lat"] += lat
            cell["n"] += 1
            cell["frp"] = max(cell["frp"], frp)
            cell["first"] = min(cell["first"], t)
            cell["last"] = max(cell["last"], t)
            cell["sats"].add(c[4])
    if ok == 0:
        raise RuntimeError("no HMS fire file could be read")
    feats = []
    for cell in cells.values():
        n = cell["n"]
        age = round(max(0.0, (now - cell["last"]).total_seconds() / 3600.0), 1)
        sats = ", ".join(sorted(cell["sats"]))
        feats.append(feature(
            {"type": "Point", "coordinates": [round(cell["lon"] / n, 3), round(cell["lat"] / n, 3)]},
            _title="HMS fire detection",
            _body=lines(f"Last seen {fmt_utc(cell['last'])} ({age:g} h ago)",
                        f"First seen {fmt_utc(cell['first'])}" if n > 1 else "",
                        f"{n} detection{'s' if n != 1 else ''} · {sats}",
                        f"Peak fire radiative power {cell['frp']:.1f} MW" if cell["frp"] > 0 else "",
                        "Source: NOAA Hazard Mapping System"),
            _color="#ff3b1f", n=n, frp=round(cell["frp"], 1), age=age))
    feats.sort(key=lambda f: -f["properties"]["age"])
    out = fc(feats)
    if missing:
        out["partial"] = missing
    return _partial_out(out)


# ------------------------------------------------------------ HMS smoke plumes

KML_NS = {"k": "http://www.opengis.net/kml/2.2"}
DENSITY = {"light": (1, "#d6d0c4"), "medium": (2, "#b08f6a"), "heavy": (3, "#7a4f35")}


def _ring(el):
    pts = []
    for tok in (el.text or "").split():
        xy = tok.split(",")
        if len(xy) >= 2:
            try:
                pts.append([round(float(xy[0]), 3), round(float(xy[1]), 3)])
            except ValueError:
                pass
    if len(pts) >= 3 and pts[0] != pts[-1]:
        pts.append(pts[0])
    return pts if len(pts) >= 4 else None


def _hms_time(s):
    # "2026355 1300UTC"
    try:
        return datetime.strptime(s.strip().replace("UTC", ""), "%Y%j %H%M").replace(tzinfo=timezone.utc)
    except ValueError:
        return None


def _parse_smoke(kml, day):
    root = ET.fromstring(kml)
    out = []
    for pm in root.iter("{%s}Placemark" % KML_NS["k"]):
        desc = pm.findtext("k:description", default="", namespaces=KML_NS)
        info = {}
        for part in desc.replace("<br>", "\n").replace("</div>", "\n").split("\n"):
            part = part.split(">")[-1]
            if ":" in part:
                k, v = part.split(":", 1)
                info[k.strip().lower()] = v.strip()
        dens = info.get("density", "").lower()
        rank, color = DENSITY.get(dens, (1, DENSITY["light"][1]))
        start, end = _hms_time(info.get("start time", "")), _hms_time(info.get("end time", ""))
        for poly in pm.iter("{%s}Polygon" % KML_NS["k"]):
            outer = poly.find("k:outerBoundaryIs/k:LinearRing/k:coordinates", KML_NS)
            ring = _ring(outer) if outer is not None else None
            if not ring:
                continue
            rings = [ring]
            for inner in poly.findall("k:innerBoundaryIs/k:LinearRing/k:coordinates", KML_NS):
                r = _ring(inner)
                if r:
                    rings.append(r)
            when = ""
            if start and end:
                when = f"{start:%H%M}-{end:%H%MZ} {start:%d %b}"
            out.append(feature({"type": "Polygon", "coordinates": rings},
                               _title=f"{dens.capitalize() or 'Light'} smoke (HMS)",
                               _body=lines(f"Analysed smoke, {when}" if when else f"Analysis of {day:%d %b}",
                                           f"Satellite {info.get('satellite')}" if info.get("satellite") else "",
                                           "Smoke aloft: it may or may not reach the ground.",
                                           "Source: NOAA Hazard Mapping System"),
                               _color=color, density=rank,
                               end=int(end.timestamp()) if end else 0))
    return out


def build_hms_smoke():
    """Today's HMS smoke analysis; until analysts have drawn any plume for
    today (early in the UTC day), yesterday's."""
    now = datetime.now(timezone.utc)
    last_err = None
    for back in (0, 1):
        day = (now - timedelta(days=back)).date()
        try:
            kml = http_get(_hms_day_url("smoke", day), timeout=90)
        except Exception as e:  # noqa: BLE001
            last_err = e
            continue
        feats = _parse_smoke(kml, day)
        if feats or back == 1:
            feats.sort(key=lambda f: (f["properties"]["density"], f["properties"]["end"]))
            out = fc(feats)
            out["analysisDate"] = day.isoformat()
            return _geojson_out(out)
    raise RuntimeError(f"no HMS smoke file could be read: {last_err}")


JOBS = [
    ("fire_incidents", 900, build_fire_incidents),
    ("hms_fire", 1800, build_hms_fire),
    ("hms_smoke", 1800, build_hms_smoke),
]
