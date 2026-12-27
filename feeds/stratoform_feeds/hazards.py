"""NHC tropical outlook, NWPS river gauges in flood, NIFC fire perimeters and
NASA FIRMS satellite fire detections."""

import csv
import io
import json
from datetime import datetime, timezone
from urllib.parse import urlencode

from .common import *  # noqa: F401,F403
from .common import _geojson_out, _partial_out, log

NHC_MS = "https://mapservices.weather.noaa.gov/tropical/rest/services/tropical/NHC_tropical_weather/MapServer/"
RIV_MS = "https://mapservices.weather.noaa.gov/eventdriven/rest/services/water/riv_gauges/MapServer/0/query"
WFIGS = ("https://services3.arcgis.com/T4QMspbfLg3qTGWY/arcgis/rest/services/"
         "WFIGS_Interagency_Perimeters_Current/FeatureServer/0/query")


ARCGIS_MAX_PAGES = 50


def _exceeded(data):
    """ArcGIS flags a reply cut at the service's record limit; GeoJSON
    replies put the flag in "properties", JSON ones at the top."""
    props = data.get("properties")
    return bool(data.get("exceededTransferLimit") or
                (isinstance(props, dict) and props.get("exceededTransferLimit")))


def _feature_key(f):
    fid = f.get("id")
    return ("id", fid) if fid is not None else ("json", json.dumps(f, sort_keys=True))


def arcgis(url, **params):
    """Every feature an ArcGIS query matches. A service answers at most its
    maxRecordCount (2000 for the WFIGS layers) and sets exceededTransferLimit
    when it cut the reply; the rest is asked for page by page with
    resultOffset. A service that ignores resultOffset, or a result past
    ARCGIS_MAX_PAGES pages, raises rather than return a truncated list."""
    q = {"where": "1=1", "outFields": "*", "f": "geojson"}
    q.update(params)
    base = url + ("" if url.endswith("query") else "/query")
    start = int(q.get("resultOffset", 0))
    feats, seen = [], set()
    for _page in range(ARCGIS_MAX_PAGES):
        data = http_json(base + "?" + urlencode(q), timeout=60)
        if not data or "features" not in data:
            raise RuntimeError(f"bad ArcGIS reply from {url}")
        got = data["features"]
        # A service that ignores resultOffset sends the first page again.
        keys = {_feature_key(f) for f in got}
        if got and keys <= seen:
            raise RuntimeError(f"ArcGIS reply from {url} truncated at {len(feats)} features "
                               "and the service does not page")
        seen |= keys
        feats.extend(got)
        if not _exceeded(data):
            return feats
        if not got:
            raise RuntimeError(f"ArcGIS reply from {url} truncated at {len(feats)} features")
        q["resultOffset"] = start + len(feats)
    raise RuntimeError(f"ArcGIS query of {url} has more than {ARCGIS_MAX_PAGES} pages "
                       f"({len(feats)} features so far)")


RISK_COLORS = {"low": "#ffd400", "medium": "#ff8c00", "high": "#ff1e1e"}


def _percent_number(value):
    """NHC formation chance as a bare number string: "10%", 10 and " 10 % " -> "10".

    The service has sent both "10" and "10%"; the app's label adds the % itself.
    Returns "" when there is no number.
    """
    text = str(value if value is not None else "").strip().rstrip("%").strip()
    try:
        number = float(text)
    except ValueError:
        return ""
    return f"{number:g}"


def build_nhc_outlook():
    feats = []
    for layer, kind in ((3, "area"), (398, "motion"), (2, "point")):
        for f in arcgis(NHC_MS + str(layer)):
            p = f.get("properties", {})
            risk = str(p.get("risk7day") or p.get("risk2day") or "").lower()
            color = RISK_COLORS.get(risk, "#ffd400")
            prob2 = _percent_number(p.get("prob2day"))
            prob7 = _percent_number(p.get("prob7day"))
            body = lines(
                f"Basin {p.get('basin', '')}",
                f"2-day formation chance {prob2}% ({p.get('risk2day', '')})" if prob2 else "",
                f"7-day formation chance {prob7}% ({p.get('risk7day', '')})" if prob7 else "",
                f"Issued {fmt_utc(from_epoch_ms(p.get('idp_filedate')))}" if p.get("idp_filedate") else "",
            )
            feats.append(feature(round_geom(f.get("geometry")), kind=kind,
                                 _title="NHC tropical weather outlook", _body=body, _color=color,
                                 _label=prob7))
    return _geojson_out(fc(feats))


GAUGE_COLORS = {"action": "#ffe600", "minor": "#ff9900", "moderate": "#ff0000", "major": "#cc33ff"}
GAUGE_RANK = {"action": 1, "minor": 2, "moderate": 3, "major": 4}


def build_rivers():
    feats = []
    flist = arcgis(RIV_MS, where="status IN ('action','minor','moderate','major')",
                   outFields="gaugelid,status,location,waterbody,state,obstime,observed,units,"
                             "action,flood,moderate,major,url,wfo")
    for f in flist:
        p = f.get("properties", {})
        st = (p.get("status") or "").lower()
        u = p.get("units") or "ft"
        stages = ", ".join(f"{k} {p.get(k)}" for k in ("action", "flood", "moderate", "major")
                           if p.get(k) not in (None, "", "-999"))
        body = lines(
            f"{p.get('waterbody', '')} · {p.get('location', '')}, {p.get('state', '')}",
            f"Observed {p.get('observed')} {u} at {p.get('obstime')} UTC",
            f"Status: {'Action stage' if st == 'action' else st.capitalize() + ' flooding'}",
            f"Stages ({u}): {stages}" if stages else "",
            f"WFO {str(p.get('wfo', '')).upper()}",
            p.get("url", ""),
        )
        feats.append(feature(round_geom(f.get("geometry")), _title=f"River gauge {p.get('gaugelid', '')}",
                             _body=body, _color=GAUGE_COLORS.get(st, "#ffe600"),
                             _label=p.get("gaugelid", ""), rank=GAUGE_RANK.get(st, 0)))
    feats.sort(key=lambda f: f["properties"]["rank"])
    return _geojson_out(fc(feats))


def build_fire_perims():
    feats = []
    flist = arcgis(WFIGS, outFields="poly_IncidentName,attr_IncidentSize,poly_GISAcres,attr_PercentContained,"
                                    "poly_DateCurrent,attr_FireDiscoveryDateTime,attr_IncidentTypeCategory,"
                                    "attr_POOState,attr_FireCause",
                   geometryPrecision=4, maxAllowableOffset=0.001)
    for f in flist:
        p = f.get("properties", {})
        acres = p.get("attr_IncidentSize") or p.get("poly_GISAcres")
        cont = p.get("attr_PercentContained")
        name = (p.get("poly_IncidentName") or "Fire").strip()
        rx = p.get("attr_IncidentTypeCategory") == "RX"
        body = lines(
            f"{acres:,.0f} acres" if isinstance(acres, (int, float)) else "",
            f"{cont:.0f}% contained" if isinstance(cont, (int, float)) else "Containment not reported",
            f"Discovered {fmt_utc(from_epoch_ms(p.get('attr_FireDiscoveryDateTime')))}" if p.get("attr_FireDiscoveryDateTime") else "",
            f"Perimeter updated {fmt_utc(from_epoch_ms(p.get('poly_DateCurrent')))}" if p.get("poly_DateCurrent") else "",
            f"Cause: {p.get('attr_FireCause')}" if p.get("attr_FireCause") else "",
            f"State: {str(p.get('attr_POOState') or '').replace('US-', '')}" if p.get("attr_POOState") else "",
            "Prescribed burn" if rx else "",
            "Source: NIFC WFIGS",
        )
        feats.append(feature(f.get("geometry"), _title=f"{name} {'Rx burn' if rx else 'Fire'}",
                             _body=body, _color="#ff5a1f", _label=name,
                             contained=float(cont) if isinstance(cont, (int, float)) else -1.0))
    return _geojson_out(fc(feats))


FIRMS = "https://firms.modaps.eosdis.nasa.gov/data/active_fire/"
FIRMS_FILES = (
    ("noaa-20-viirs-c2/csv/J1_VIIRS_C2_USA_contiguous_and_Hawaii_24h.csv", "NOAA-20 VIIRS"),
    ("noaa-21-viirs-c2/csv/J2_VIIRS_C2_USA_contiguous_and_Hawaii_24h.csv", "NOAA-21 VIIRS"),
    ("suomi-npp-viirs-c2/csv/SUOMI_VIIRS_C2_USA_contiguous_and_Hawaii_24h.csv", "S-NPP VIIRS"),
)


def build_hotspots():
    feats = []
    now = datetime.now(timezone.utc)
    ok = 0
    missing = []
    for path, sat in FIRMS_FILES:
        try:
            text = http_get(FIRMS + path, timeout=60).decode("utf-8", "replace")
        except Exception as e:  # noqa: BLE001
            log.warning("FIRMS %s failed: %s", sat, e)
            missing.append(sat)
            continue
        ok += 1
        for r in csv.DictReader(io.StringIO(text)):
            try:
                lat, lon = float(r["latitude"]), float(r["longitude"])
                t = datetime.strptime(r["acq_date"] + r["acq_time"].zfill(4), "%Y-%m-%d%H%M").replace(tzinfo=timezone.utc)
            except (KeyError, ValueError):
                continue
            frp = float(r.get("frp") or 0)
            conf = {"l": "low", "n": "nominal", "h": "high"}.get(str(r.get("confidence", "")).lower(), r.get("confidence", ""))
            age_h = round((now - t).total_seconds() / 3600.0, 1)
            if age_h > 48:
                continue
            feats.append(feature({"type": "Point", "coordinates": [round(lon, 4), round(lat, 4)]},
                                 _title="Satellite fire detection",
                                 _body=lines(f"{sat} · {fmt_utc(t)} ({age_h:g} h ago)",
                                             f"Fire radiative power {frp:.1f} MW",
                                             f"Confidence {conf}",
                                             f"Day/night: {'day' if r.get('daynight') == 'D' else 'night'}",
                                             "Source: NASA FIRMS"),
                                 _color="#ff3b1f", frp=frp, age=age_h))
    if ok == 0:
        raise RuntimeError("no FIRMS file could be read")
    out = fc(feats)
    if missing:
        # Fewer satellites mean fewer passes and missed fires: say so in the
        # layer and in status.json rather than look complete.
        out["partial"] = f"{', '.join(missing)} unavailable"
    return _partial_out(out)


JOBS = [
    ("nhc_outlook", 900, build_nhc_outlook),
    ("rivers", 900, build_rivers),
    ("fire_perims", 900, build_fire_perims),
    ("fire_hotspots", 1800, build_hotspots),
]
