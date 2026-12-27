"""NWS county warning areas and fire weather zones from the AWIPS shapefiles.
Converted once and kept for 30 days in <data root>/cache/."""

import io
import json
import os
import re
import time
import zipfile
from pathlib import Path

CACHE_DIR = Path(".")  # set by the daemon

from .common import *  # noqa: F401,F403
from .common import _geojson_out, log

AWIPS_PAGES = {
    "cwa": ("https://www.weather.gov/gis/CWABounds", r"w_\d{2}[a-z]{2}\d{2}\.zip"),
    "fire_zones": ("https://www.weather.gov/gis/FireZones", r"fz\d{2}[a-z]{2}\d{2}\.zip"),
}
AWIPS_BASE = "https://www.weather.gov/source/gis/Shapefiles/WSOM/"
_DATE_RE = re.compile(r"(\d{2})([a-z]{2})(\d{2})")
_MONTHS = {m: i for i, m in enumerate(["ja", "fe", "mr", "ap", "my", "jn", "jl", "au", "se", "oc", "no", "de"], 1)}


def _newest_zip(kind):
    page, pat = AWIPS_PAGES[kind]
    html = http_get(page, timeout=30).decode("utf-8", "replace")
    names = set(re.findall(pat, html))
    if not names:
        raise RuntimeError(f"no {kind} shapefile link on {page}")

    def key(n):
        m = _DATE_RE.search(n)
        return (int(m.group(3)), _MONTHS.get(m.group(2), 0), int(m.group(1)))
    return max(names, key=key)


def _boundaries(kind):
    """Converted once, then kept on disk for 30 days."""
    from osgeo import gdal, ogr
    gdal.UseExceptions()
    out_path = CACHE_DIR / f"{kind}.geojson"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    if out_path.exists() and time.time() - out_path.stat().st_mtime < 30 * 86400:
        return out_path.read_bytes()
    zname = _newest_zip(kind)
    raw = http_get(AWIPS_BASE + zname, timeout=120)
    vsi = f"/vsimem/{kind}.zip"
    gdal.FileFromMemBuffer(vsi, raw)
    try:
        with zipfile.ZipFile(io.BytesIO(raw)) as z:
            shp = next(n for n in z.namelist() if n.lower().endswith(".shp"))
        src = ogr.Open(f"/vsizip/{vsi}/{shp}")
        layer = src.GetLayer(0)
        try:
            from shapely import wkb as swkb
        except ImportError:
            swkb = None
        feats = []
        for f in layer:
            g = f.GetGeometryRef()
            if g is None:
                continue
            g = g.SimplifyPreserveTopology(0.004)
            props = {k: f.GetField(k) for k in (f.keys())}
            if kind == "cwa":
                wfo = props.get("WFO") or props.get("CWA") or ""
                title = f"NWS {props.get('CITYSTATE') or props.get('CITY') or ''} ({wfo})"
                body = lines(f"County warning area {props.get('CWA', '')}",
                             f"Region {props.get('REGION', '')}" if props.get("REGION") else "")
                label = wfo
            else:
                sz = props.get("STATE_ZONE") or f"{props.get('STATE', '')}Z{props.get('ZONE', '')}"
                title = f"Fire weather zone {sz}"
                body = lines(props.get("NAME") or "", f"Office {props.get('CWA', '')}")
                label = sz
            feats.append(feature(round_geom(json.loads(g.ExportToJson()), 3),
                                 _title=title, _body=body, _color="#c8d0da"))
            if swkb is not None:
                try:
                    pt = swkb.loads(bytes(g.ExportToWkb())).representative_point()
                    feats.append(feature({"type": "Point", "coordinates": [round(pt.x, 3), round(pt.y, 3)]},
                                         _label=label, labelOnly=True))
                except Exception:  # noqa: BLE001
                    pass
        src = None
    finally:
        gdal.Unlink(vsi)
    col = fc(feats)
    col["source"] = AWIPS_BASE + zname
    body = json.dumps(col, separators=(",", ":")).encode()
    tmp = out_path.with_suffix(".tmp")
    tmp.write_bytes(body)
    os.replace(tmp, out_path)
    return body


def _job(kind):
    # The cached file is rechecked every run (and refetched past 30 days), so
    # the layer is current as of this run: stamp it with the run time. If the
    # job fails, the stamp stops advancing and the app shows the layer's age.
    return {"geojson": _boundaries(kind), "generated": iso_now()}


JOBS = [
    ("cwa", 86400, lambda: _job("cwa")),
    ("fire_zones", 86400, lambda: _job("fire_zones")),
]
