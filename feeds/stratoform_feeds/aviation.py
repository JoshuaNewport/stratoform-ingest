"""Aviation Weather Center hazards: SIGMETs, G-AIRMETs, PIREPs."""

from urllib.parse import urlencode

from .common import *  # noqa: F401,F403
from .common import _geojson_out, log

AWC = "https://aviationweather.gov/api/data/"

SIGMET_COLORS = {
    "CONVECTIVE": "#ff3030", "TURB": "#ff9a00", "ICE": "#3aa0ff", "IFR": "#b05cff",
    "MTN OBSCN": "#c08a50", "ASH": "#9a9a9a", "TS": "#ff3030",
}
GAIRMET_COLORS = {
    "TURB-HI": "#ff9a00", "TURB-LO": "#ffc04d", "LLWS": "#ff5ab4", "SFC_WND": "#e0d030",
    "ICE": "#3aa0ff", "FZLVL": "#7ad4ff", "M_FZLVL": "#7ad4ff", "IFR": "#b05cff",
    "MT_OBSC": "#c08a50",
}


def _alt(v):
    if v in (None, "", "SFC"):
        return "SFC" if v == "SFC" else ""
    try:
        n = int(v)
        return f"FL{n // 100:03d}" if n >= 18000 else f"{n:,} ft"
    except (TypeError, ValueError):
        s = str(v)
        return f"FL{s}" if s.isdigit() and len(s) == 3 else s


def build_sigmet():
    feats = []
    data = http_json(AWC + "airsigmet?format=geojson") or {"features": []}
    for f in data.get("features", []):
        p = f.get("properties", {})
        hz = (p.get("hazard") or "").upper()
        kind = p.get("airSigmetType") or "SIGMET"
        color = SIGMET_COLORS.get(hz, "#ffd000")
        lo = _alt(p.get("altitudeLow1"))
        hi = _alt(p.get("altitudeHi1"))
        title = f"{'Convective SIGMET' if hz == 'CONVECTIVE' else kind} {p.get('seriesId') or p.get('alphaChar') or ''} · {hz}".strip()
        body = lines(
            f"Valid {fmt_utc(parse_iso(p.get('validTimeFrom')))} to {fmt_utc(parse_iso(p.get('validTimeTo')))}",
            f"Altitude {lo or 'SFC'} to {hi}" if hi else "",
            f"Moving {p.get('movementDir')}° at {p.get('movementSpd')} kt" if p.get("movementSpd") else "",
            BLANK,
            (p.get("rawAirSigmet") or "").strip(),
        )
        props = {"_title": title, "_body": body, "_color": color, "_label": f"{hz}", "hazard": hz}
        valid_to = parse_iso(p.get("validTimeTo"))
        if valid_to is not None:
            # Lets the app drop a SIGMET past its end even when this file is old.
            props["validTo"] = int(valid_to.timestamp())
        feats.append(feature(round_geom(f.get("geometry")), **props))
    return _geojson_out(fc(feats))


def build_gairmet():
    feats = []
    data = http_json(AWC + "gairmet?format=geojson") or {"features": []}
    for f in data.get("features", []):
        p = f.get("properties", {})
        hz = (p.get("hazard") or "").upper()
        color = GAIRMET_COLORS.get(hz, "#ffd000")
        top, base = p.get("top"), p.get("base")
        def hft(v):  # G-AIRMET levels are hundreds of feet, or SFC / FZL
            if v in (None, ""):
                return ""
            s = str(v)
            return _alt(int(s) * 100) if s.isdigit() else ("freezing level" if s == "FZL" else s)
        rng = f"{hft(base) or 'SFC'} to {hft(top)}" if (top or base) else ""
        body = lines(
            f"{p.get('product', '')} · forecast hour {p.get('forecast', '')}",
            f"Valid {fmt_utc(parse_iso(p.get('validTime')))}",
            f"Severity {p.get('severity')}" if p.get("severity") else "",
            f"Altitude {rng}" if rng else "",
            f"Due to {p.get('dueTo')}" if p.get("dueTo") else "",
        )
        geom = f.get("geometry") or {}
        feats.append(feature(round_geom(geom), _title=f"G-AIRMET {hz.replace('_', ' ')}",
                             _body=body, _color=color, _label=hz.replace("_", " "),
                             hazard=hz, isLine=geom.get("type") == "LineString"))
    return _geojson_out(fc(feats))


PIREP_TB = {"NEG": 0, "SMTH": 0, "LGT": 1, "SMTH-LGT": 1, "LGT-MOD": 2, "MOD": 3,
            "MOD-SEV": 4, "SEV": 5, "SEV-EXTM": 6, "EXTM": 6}
PIREP_IC = {"NEG": 0, "NEGclr": 0, "TRC": 1, "TRC-LGT": 1, "LGT": 1, "LGT-MOD": 2,
            "MOD": 3, "MOD-SEV": 4, "SEV": 5, "HVY": 5}
# Index sev + 1: unknown, none/smooth, light, light-mod, mod, mod-sev, sev, extreme.
PIREP_COLORS = ["#9aa4b2", "#8fd0ff", "#2fc84b", "#d6e43c", "#ffb000", "#ff6a00", "#ff1a1a", "#ff3ad8"]


def build_pirep():
    seen = set()
    feats = []
    # The API returns at most 400 reports per call, so ask per quadrant.
    for bbox in ("15,-140,38,-95", "38,-140,60,-95", "15,-95,38,-50", "38,-95,60,-50"):
        data = http_json(AWC + "pirep?" + urlencode({"format": "geojson", "age": 2, "bbox": bbox})) or {}
        for f in data.get("features", []):
            p = f.get("properties", {})
            raw = p.get("rawOb", "")
            if raw in seen:
                continue
            seen.add(raw)
            tb = PIREP_TB.get(str(p.get("tbInt1", "")).upper(), -1)
            ic = PIREP_IC.get(str(p.get("icgInt1", "")), -1)
            sev = max(tb, ic)
            kind = "ice" if ic > tb and ic >= 0 else ("turb" if tb >= 0 else "other")
            fl = p.get("fltlvl")
            parts = []
            if p.get("tbInt1"):
                parts.append(f"Turbulence {p.get('tbInt1')} {p.get('tbType1') or ''} {p.get('tbFreq1') or ''}".strip())
            if p.get("icgInt1"):
                parts.append(f"Icing {p.get('icgInt1')} {p.get('icgType1') or ''}".strip())
            body = lines(
                f"{fmt_utc(parse_iso(p.get('obsTime')))} · {p.get('aircraft') or p.get('acType') or ''}",
                f"Flight level {int(fl):03d}" if isinstance(fl, (int, float)) else "",
                *parts,
                f"Temperature {p.get('temp')}°C" if p.get("temp") is not None else "",
                f"Wind {p.get('wdir')}° at {p.get('wspd')} kt" if p.get("wspd") else "",
                BLANK, raw)
            title = ("Urgent PIREP" if "UUA" in raw[:12] or p.get("airepType") == "Urgent PIREP" else "PIREP")
            feats.append(feature(round_geom(f.get("geometry")), _title=title, _body=body,
                                 _color=PIREP_COLORS[sev + 1] if sev >= 0 else PIREP_COLORS[0],
                                 _label=(f"{int(fl):03d}" if isinstance(fl, (int, float)) else ""),
                                 kind=kind, sev=sev, urgent=title.startswith("Urgent")))
    return _geojson_out(fc(feats))


JOBS = [
    ("sigmet", 300, build_sigmet),
    ("gairmet", 600, build_gairmet),
    ("pirep", 300, build_pirep),
]
