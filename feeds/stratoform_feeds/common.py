"""Shared helpers: HTTP, time formatting, GeoJSON building, atomic file output."""

import json
import logging
import os
import re
import threading
import time
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

UA = "StratoForm-feeds"

log = logging.getLogger("feeds")


def http_get(url, timeout=40, data=None, attempts=3):
    """GET with a couple of retries for dropped connections (NOMADS and the
    NOAA map services cut large transfers now and then). HTTP errors are not
    retried."""
    import http.client
    req = urllib.request.Request(url, headers={"User-Agent": UA,
                                               "Accept-Encoding": "identity"})
    for attempt in range(attempts):
        try:
            with urllib.request.urlopen(req, timeout=timeout, data=data) as resp:
                return resp.read()
        except urllib.error.HTTPError:
            raise
        except (http.client.IncompleteRead, ConnectionError, TimeoutError,
                urllib.error.URLError) as e:
            if attempt == attempts - 1:
                raise
            # Dropped connections are routine (S3 and NOMADS reset busy
            # transfers); only a final failure is worth a log line.
            log.debug("retrying %s after %s", url.split("?")[0], e)
            time.sleep(1.5 * (attempt + 1))


def http_json(url, timeout=40):
    raw = http_get(url, timeout)
    return json.loads(raw) if raw.strip() else None


def iso_now():
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def fmt_utc(dt):
    if dt is None:
        return ""
    dt = dt.astimezone(timezone.utc)
    if dt.year != datetime.now(timezone.utc).year:
        return dt.strftime("%d %b %Y %H:%MZ")
    return dt.strftime("%d %b %H:%MZ")


def parse_iso(s):
    if not s:
        return None
    try:
        return datetime.fromisoformat(str(s).replace("Z", "+00:00"))
    except ValueError:
        return None


def from_epoch_ms(ms):
    try:
        return datetime.fromtimestamp(float(ms) / 1000.0, tz=timezone.utc)
    except (TypeError, ValueError, OverflowError):
        return None


def fc(features):
    return {"type": "FeatureCollection", "features": features,
            "generated": iso_now()}


def feature(geom, **props):
    return {"type": "Feature", "geometry": geom, "properties": props}


BLANK = "\x00"  # keeps an empty line in lines()


def lines(*parts):
    return "\n".join(p for p in parts if p).replace(BLANK, "")


def round_coords(obj, nd=4):
    if isinstance(obj, list):
        if obj and isinstance(obj[0], (int, float)):
            return [round(v, nd) for v in obj]
        return [round_coords(o, nd) for o in obj]
    return obj


def round_geom(geom, nd=4):
    if not geom:
        return geom
    g = dict(geom)
    if "coordinates" in g:
        g["coordinates"] = round_coords(g["coordinates"], nd)
    return g


def _geojson_out(collection):
    return {"geojson": json.dumps(collection, separators=(",", ":")).encode()}


def _partial_out(collection):
    """Like _geojson_out; a collection with a "partial" note (some of its
    sources failed) also carries the note to status.json as a warning."""
    out = _geojson_out(collection)
    if collection.get("partial"):
        out["warning"] = collection["partial"]
    return out


# ---------------------------------------------------------------- file output

def write_atomic(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    # Unique per thread: two jobs finishing together must not share a tmp file.
    tmp = path.with_name(f".{path.name}.{os.getpid()}.{threading.get_ident()}.tmp")
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def write_json(path, obj):
    write_atomic(path, json.dumps(obj, separators=(",", ":")).encode())



# The app reads "generated" from the last 400 bytes of a feed response (like
# validText), so it has to stay near the end of the file.
GENERATED_TAIL = 400
_GEN_RE = re.compile(rb'"generated"\s*:\s*"[^"]*"')


def stamp_generated(body, when=None):
    """Returns the GeoJSON bytes with a top-level "generated" in its last
    GENERATED_TAIL bytes. `when` (ISO string) replaces the stamp; without it an
    existing stamp in the tail is kept and a missing one is set to now."""
    tail_start = max(0, len(body) - GENERATED_TAIL)
    tail = body[tail_start:]
    matches = list(_GEN_RE.finditer(tail))
    if matches:
        if when is None:
            return body
        m = matches[-1]
        return (body[:tail_start + m.start()] + b'"generated":"' + when.encode() + b'"' +
                body[tail_start + m.end():])
    # Not in the tail: move (or add) it to the end of the collection.
    col = json.loads(body)
    old = col.pop("generated", None)
    col["generated"] = when or old or iso_now()
    return json.dumps(col, separators=(",", ":")).encode()


def read_generated(body):
    """The "generated" stamp from the tail of a GeoJSON body, or None."""
    m = list(_GEN_RE.finditer(body[-GENERATED_TAIL:]))
    if not m:
        return None
    return m[-1].group(0).split(b":", 1)[1].strip().strip(b'"').decode()
