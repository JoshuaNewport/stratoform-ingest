# stratoform-feeds

Keeps the StratoForm client's extra vector map layers (GeoJSON) on disk.
Unlike the other daemons it is Python (GDAL/OGR, numpy, netCDF4, shapely):
the work is reading public feeds and shapefiles into GeoJSON.

Gridded data is not here: MRMS hail, rotation, echo top and QPE grids are
written by stratoform-mrms, and model runs (HRRR, GFS, RRFS, GEFS) by
stratoform-models, both as .RDA
frames like the radar daemons.

```bash
sudo apt install python3-gdal python3-numpy python3-netcdf4 python3-shapely
apps/stratoform-feeds/stratoform-feeds --list           # jobs and intervals
apps/stratoform-feeds/stratoform-feeds                  # run (data root as below)
apps/stratoform-feeds/stratoform-feeds --data-dir /tmp/feeds --once --only sigmet,glm
```

`cmake --install` puts the package in `<prefix>/lib/stratoform-feeds` and the
launcher in `<prefix>/bin`; `deploy/systemd/stratoform-feeds.service` runs it.

## Jobs

| Job | Every | Source |
| --- | --- | --- |
| `sigmet`, `gairmet`, `pirep` | 5 / 10 / 5 min | Aviation Weather Center data API |
| `nhc_outlook` | 15 min | NHC tropical weather outlook (NOAA map services) |
| `rivers` | 15 min | NWPS gauges at action stage or above (NOAA map services) |
| `fire_perims`, `fire_hotspots` | 15 / 30 min | NIFC WFIGS perimeters, NASA FIRMS VIIRS 24 h |
| `glm` | 1 min | GOES-19 / GOES-18 GLM flashes with times and footprint size, one file per UTC hour for the last 24 h (see below; public S3) |
| `cwa`, `fire_zones` | daily (file kept 30 days) | NWS AWIPS shapefiles |

A failed job keeps its last good output and is retried within two minutes.

## Output

Data root, first match wins: `--data-dir`; `$SC_DATA_ROOT/feeds`;
`/srv/stratoform/data/feeds` when writable; `$XDG_DATA_HOME/stratoform-ingest/feeds`.
The directory is claimed with `.owner` = `feeds`, like the other daemons.

```
feeds/
├── latest/<id>.geojson              vector layers (features carry _title, _body, _color, _label)
├── status.json                      last attempt, success and error per job
├── glm/YYYYMMDD_HH0000.json.gz       GLM lightning of one UTC hour, last 24 h
└── cache/                           converted boundary files
```

### GLM lightning

`glm/` is the only copy of the lightning data: the last `SC_FEEDS_GLM_HOURS`
(24) hours, one gzipped JSON file per UTC hour, as columns:

```json
{"hour": "2026-12-17T13:00:00Z", "complete": true, "files": 356, "count": 5120,
 "keys": ["OR_GLM-L2-LCFA_G19_s...nc", ...],
 "t": [1797512400, ...], "lat": [35.123, ...], "lon": [-90.456, ...], "r0": [0.088, ...]}
```

`t` is the flash's file start time (Unix seconds); `r0` is the footprint
radius in zoom-0 map pixels. Flashes east of 105°W come from GOES-19, west of
it from GOES-18. Each run adds the GLM files that appeared since the last one
(`keys` lists those already in) to the hour they belong to; nothing is kept in
memory. An hour is `"complete"` once it holds every file the buckets list. An
hour missing from the window (after a restart) is downloaded, three hours per
run, about 70 MB each; older hours are deleted.

The data server answers `/api/feeds/glm.geojson?since=S&until=U` (Unix
seconds; default the last hour) from these files, and the app asks for the
range its radar loop needs and draws the 15 minutes before each frame.

## Environment

| Variable | Default | Meaning |
| --- | --- | --- |
| `SC_FEEDS_WORKERS` | 4 | Jobs that may run at once (`--workers` wins) |
| `SC_FEEDS_GLM_HOURS` | 24 | Hours of GLM lightning kept in `glm/` |
