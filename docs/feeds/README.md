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
| `fire_incidents` | 15 min | NIFC WFIGS incident points (IRWIN): name, acres, % contained, updated time |
| `hms_fire`, `hms_smoke` | 30 / 30 min | NOAA OSPO Hazard Mapping System: fire detections of the last 24 h (merged per 0.03° cell), smoke plumes light/medium/heavy (today's, else yesterday's) |
| `aqi_now` | 20 min | AirNow `HourlyAQObs` (newest hour, at most 3 h back, else the job fails): AQI per monitor, highest pollutant |
| `aqi_forecast` | 60 min | AirNow `reportingarea.dat`: forecast category / AQI per reporting area and day |
| `uv` | 30 min (each city once a day) | EPA Envirofacts hourly UV index forecast (NOAA CPC / EPA) for the US AirNow reporting-area cities; one request a second, rate limit respected, cache in `cache/uv_cities.json`. A city is published only while its forecast is for its local today; the job fails when most of a run's requests fail |
| `glm` | 1 min | GOES-19 / GOES-18 GLM flashes with times and footprint size, one file per UTC hour for the last 24 h (see below; public S3) |
| `swpc_ovation`, `swpc_rtsw`, `swpc_kp` | 5 / 2 / 30 min | NOAA SWPC: OVATION aurora forecast (+ history of every forecast time, last 6 h), real-time solar wind and IMF (last 2 h), planetary Kp forecast (see below). `--only swpc` runs all three |
| `cwa`, `fire_zones` | daily (file kept 30 days) | NWS AWIPS shapefiles |
| `verify` | 20 min | Model verification for the app's "model trust": AWC METAR cache (aviationweather.gov, keyless) against the stratoform-models runs on disk (see below) |
| `power_outages` | 15 min | Customers without power by county from Cal OES, State of Maryland, MEMA and Duke Energy (see below) |
| `places` | daily check, rebuilt every 30 days | US Census Bureau Gazetteer places and ZIP codes for place search (see below) |

A failed job keeps its last good output and is retried within two minutes
(`power_outages` waits its full 15 minutes, see below).
Every `latest/<id>.geojson` carries a top-level `"generated"` (UTC) within its
last 400 bytes, the time the job last built or confirmed it; the app reads it to
show each layer's age. A failed job does not touch the file, so `generated`
stops advancing while `status.json` shows `error`, `lastFailure` and the count of
consecutive `failures` (and `generated` of the file on disk). `status.json` is
kept across restarts. Boundary layers (`cwa`, `fire_zones`) are restamped on
each daily run that confirms the cached file. SIGMET features carry `validTo`
(Unix seconds).
A job that succeeds with some of its sources missing (`fire_hotspots` with a
FIRMS satellite down, `hms_fire` without yesterday's file) says so in a
`"partial"` note on the collection and a `warning` in `status.json`. `hms_fire`
fails once today's HMS file is still missing at 08Z. ArcGIS queries (WFIGS,
NWPS, NHC) page past the services' record limit (2000 for WFIGS) and fail
rather than return a truncated list.

Gridded smoke is not here: stratoform-models writes HRRR `smoke` (near-surface
MASSDEN) and `smokecol` (COLMD) as .RDA. The data server answers
`/api/feeds/airsun.json?lat=&lon=` from `aqi_now`, `aqi_forecast` and `uv`
(nearest monitor within 60 km, forecast area and UV city within 150 km) for
the app's Forecast tab.

Upstream URLs:

- `https://services3.arcgis.com/T4QMspbfLg3qTGWY/arcgis/rest/services/WFIGS_Incident_Locations_Current/FeatureServer/0/query`
- `https://satepsanone.nesdis.noaa.gov/pub/FIRE/web/HMS/Fire_Points/Text/YYYY/MM/hms_fireYYYYMMDD.txt`
- `https://satepsanone.nesdis.noaa.gov/pub/FIRE/web/HMS/Smoke_Polygons/KML/YYYY/MM/hms_smokeYYYYMMDD.kml`
- `https://files.airnowtech.org/airnow/YYYY/YYYYMMDD/HourlyAQObs_YYYYMMDDHH.dat`
- `https://files.airnowtech.org/airnow/today/reportingarea.dat`
- `https://data.epa.gov/efservice/getEnvirofactsUVHOURLY/CITY/<city>/STATE/<st>/JSON`

## Output

Data root, first match wins: `--data-dir`; `$SC_DATA_ROOT/feeds`;
`/srv/stratoform/data/feeds` when writable; `$XDG_DATA_HOME/stratoform-ingest/feeds`.
The directory is claimed with `.owner` = `feeds`, like the other daemons.

```
feeds/
├── latest/<id>.geojson              vector layers (features carry _title, _body, _color, _label)
├── status.json                      last attempt, success, failure and output stamp per job
├── glm/YYYYMMDD_HH0000.json.gz       GLM lightning of one UTC hour, last 24 h
├── swpc/                            NOAA SWPC space weather (aurora, Kp, solar wind)
├── places/index.json                place and ZIP code index for place search
└── cache/                           converted boundary files, outage counties and last good outage sources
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
memory. An hour is `"complete"` once each satellite has listed nearly a full hour (170
of its 180 files) and every listed file is in; a lagging GOES-West bucket keeps
the hour open. Three hours after the hour it is final with what the buckets
hold, `"sats"` gives the files per satellite and `"short"` names one that fell
short (also logged). An
hour missing from the window (after a restart) is downloaded, three hours per
run, about 70 MB each; older hours are deleted.

The data server answers `/api/feeds/glm.geojson?since=S&until=U` (Unix
seconds; default the last hour) from these files, and the app asks for the
range its radar loop needs and draws the 15 minutes before each frame.

### SWPC space weather

The app's aurora map layer, its point details and the Forecast tab's aurora
section read these through the data server; the app never calls SWPC.

```
swpc/
├── ovation_latest.json              OVATION forecast as SWPC publishes it (~0.9 MB)
├── ovation/YYYYMMDD_HHMM.bin.gz     one per distinct forecast time, last SC_FEEDS_SWPC_HOURS:
│                                    gzip of int64 LE forecast ms, int64 LE observation ms,
│                                    then 360*181 bytes of chance 0..100
│                                    (row = latitude -90..90, column = longitude 0..359 E)
├── kp_forecast.json                 noaa-planetary-k-index-forecast.json as published
├── rtsw_wind.json                   rtsw_wind_1m.json trimmed to the last 2 h, newest first
└── rtsw_mag.json                    rtsw_mag_1m.json trimmed to the last 2 h, newest first
```

Data server routes: `/api/feeds/swpc/ovation_latest.json`,
`/api/feeds/swpc/ovation_history.bin?hours=4&since=MS`,
`/api/feeds/swpc/kp_forecast.json`, `/api/feeds/swpc/rtsw_wind.json`,
`/api/feeds/swpc/rtsw_mag.json`. The history keeps building only while the
daemon runs; after a fresh start it holds just the newest frame.

### Power outages (`power_outages`)

`latest/power_outages.geojson`: one polygon per county that has a source, from
these keyless sources whose terms allow public reuse:

| Source | Covers | Count includes | Terms |
| --- | --- | --- | --- |
| Cal OES `Power_Outages_(View)` FeatureServer, layer 2 | California, 58 counties | PG&E, SCE, SDG&E and SMUD customers | Public use |
| Maryland open data `uxq4-6wxf` (newest `dt_stamp`) | Maryland, 23 counties and Baltimore City | All Maryland electric utilities | Public domain |
| MEMA `power_outage_public.csv` | Massachusetts, 14 counties | Eversource, National Grid and Unitil customers; no municipal light plants | State publication |
| Duke Energy `Duke_Energy_Distribution_Outages_Public` FeatureServer, layer 1 | Duke's counties in NC, SC, FL, IN, OH, KY, TN, GA (about 324) | Duke Energy customers | "Public, please cite Duke Energy. Data not for resale." |

Feature properties: `fips`, `state`, `county`, `customersOut`,
`customersServed` and `percentOut` (null where the source gives no customer
total: Cal OES, MEMA), `source`, `credit`, `scope` (whose customers the count
includes), `asOf` (the source's own data time, UTC), `stale`, `etr` (Duke only),
plus `_title` / `_body` / `_color` (colour by customers out). The collection
carries `coverage` (a county not in the file has no source, which is not the
same as no outages), `sources` (per source: `ok`, `asOf`, `counties`, `error`,
`lastGood`, `unmatched`), `credits` and `terms`.

- Counties come from the Census cartographic boundary file
  `cb_<year>_us_county_20m.zip` (last three vintages tried), cached as
  `cache/outage_counties.json` for 90 days, and are joined by state and name
  (letters only, so "St. Mary's" and "ST MARYS" match; Maryland's "Baltimore"
  is Baltimore County and "Baltimore City" the city). Names that do not match
  are listed under `unmatched` and in the `partial` note.
- Maryland's `dt_stamp` and MEMA's `Last Updated` are Eastern wall-clock
  times with no offset and are converted to UTC. Duke's `ETR` strings have no
  zone either and are taken as UTC: as Eastern time, `START_TIME` on the same
  service would be in the future (checked 2026-12-28). Cal OES and Duke `asOf`
  is the layer's `editingInfo.dataLastEditDate`.
- MEMA lists only towns with customers out; a Massachusetts county with no
  rows is zero for the listed utilities, at the file's `Last-Modified` time.
- A county is covered by one feature. A source that counts every customer
  (Maryland) replaces partial sources in its counties; partial sources count
  different utilities and add up. No two sources overlap today.
- Polled once every 15 minutes, and a failed run waits 15 minutes too (no
  two-minute retry): seven requests per run across the four sources,
  plus the Census file once every 90 days.
- A source whose data is more than 60 minutes old when the job runs is marked
  `stale` and named in `partial`. The sources refresh every 15-30 minutes, so
  fresh data is at most about 30 minutes old at fetch time; between runs it
  ages up to 15 minutes more, so the app should judge age from `asOf` and not
  rely on `stale` alone. A
  failed source keeps its last good counties (`cache/outages_<source>.json`)
  with their original `asOf`; one with no earlier data is left out, so its
  counties show as having no source. A source that returns far fewer counties
  than it covers fails. The job fails only when every source fails.
- Duke Energy must be credited wherever its data is shown, and the layer must
  not be put behind a paid tier.

Not used: DOE/ORNL ODIN (the national source, but frozen at 2026-12-08 when
this was written), FEMA's EAGLE-I service (needs a token), poweroutage.us
(paid), and aggregates of scraped utility outage maps such as MassOutage
(most of their utilities grant no reuse). VTOutages (all Vermont utilities)
waits on its operator and terms.

## Place search (`places`)

`places/index.json` backs the app's place and ZIP code search, served by
`/api/feeds/places.json?q=&limit=` in the server's `feeds.py`. It is built
from three keyless US Census Bureau files on `www2.census.gov`: the newest
Gazetteer places and ZCTA files (this year's, else the year before, else two
years back) and the 2020 ZCTA-to-place relationship file. The job checks
daily and rebuilds when the index is 30 days old; it lives outside `cache/`
so the 31-day cache sweep never removes it.

- Places are incorporated places and census-designated places (CDPs) in the
  50 states, DC and Puerto Rico; names lose their type suffix ("Boise City
  city" becomes "Boise City", kind `city`). There is no population figure,
  so the server ranks matches by incorporated first, then land area.
- Each place's point is the Census internal point. Where that point is far
  from the place's land (San Francisco's is on the Farallon Islands), it is
  moved to the land-weighted centre of the ZIP codes that lie mostly inside
  the place.
- ZIP codes are Census ZCTAs (ZIP Code Tabulation Areas), which approximate
  postal ZIP codes: PO-box-only and single-building ZIP codes have no ZCTA
  and are not found. A ZCTA is labelled with the place it shares the most
  land with, else the nearest place within 40 km ("near ..."). If the
  relationship file cannot be fetched, the job still builds the index with
  nearest-place labels and reports a warning.
- The job fails, keeping the old index, when either Gazetteer file is
  missing or has fewer than 10000 rows.

## Environment

| Variable | Default | Meaning |
| --- | --- | --- |
| `SC_FEEDS_WORKERS` | 4 | Jobs that may run at once (`--workers` wins) |
| `SC_FEEDS_GLM_HOURS` | 24 | Hours of GLM lightning kept in `glm/` |
| `SC_FEEDS_SWPC_HOURS` | 6 | Hours of OVATION forecasts kept in `swpc/ovation/` |
| `SC_FEEDS_SWPC_RTSW_HOURS` | 2 | Hours of real-time solar wind kept in `swpc/rtsw_*.json` |

## Model verification (`verify`)

`<root>/verify/`. The model runs on disk last a few hours, so the job keeps
its own history. Every run it stores the latest METAR of each North American
site (`obs/YYYYMMDD.json`, 4 days), samples each model's 00z run of the day
(HRRR, RRFS, GFS, GEFS mean: `t2m`, `wind10`, `qpf01`/`qpf06`, forecast hours
1-36) at every site once the run is complete (`fcst/<MODEL>_YYYYMMDD.npz`),
and once every site's local day is over (D+1 13z) scores it into
`history/YYYYMMDD.json`: forecast and observed high and low, hourly
temperature and wind errors, and precipitation yes/no. `scores.json` sums the
last 30 days (`SC_FEEDS_VERIFY_DAYS`) per site and model and says how many
days it has (`daysBack`). The models directory is `<data root>/models`, or
`SC_MODELS_DIR`. About 0.6 MB of history per day for ~3200 sites.

The data server answers `/api/feeds/verify.json?lat=&lon=` (the nearest site
within 75 km) or `?station=ID`.

```bash
python3 -m stratoform_feeds.verify run   --data-dir <feeds root>          # one pass
python3 -m stratoform_feeds.verify seed  --data-dir <feeds root> --days 14 # synthetic days marked "seeded" (testing only)
python3 -m unittest discover -s feeds/tests                                # unit tests
```
