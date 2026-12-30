# Ports, environment variables and data roots

## Ports

| Daemon | Port | Default bind | Flags |
| --- | --- | --- | --- |
| `stratoform-l2` admin API | 13480 | `127.0.0.1` | `--port`, `--admin-bind`, `--no-http` |
| `stratoform-l3` admin API | 13481 | `127.0.0.1` | `--port`, `--admin-bind`, `--no-http` |
| `stratoform-mrms` | none | - | - |
| `stratoform-models` | none | - | - |
| `stratoform-feeds` | none | - | - |

The admin APIs can change station lists and configuration, so they are only
reachable from the host unless `--admin-bind 0.0.0.0` (or another address) is
given. Before the merge both bound `0.0.0.0`.

Binding to `127.0.0.1` does not stop a web page open in a browser on the same
host from sending requests, so the admin APIs also refuse cross-origin
browser requests: no CORS headers are sent, `POST`/`DELETE` carrying a
foreign `Origin` header get `403`, and `POST` must use
`Content-Type: application/json` (`415` otherwise). A browser-based admin
console needs its origin listed in `SC_ADMIN_CORS_ORIGINS`.

## Data roots

| Daemon | Directory | `.owner` | Override |
| --- | --- | --- | --- |
| `stratoform-l2` | `$SC_DATA_ROOT/l2` | `l2` | `--data-dir` |
| `stratoform-l3` | `$SC_DATA_ROOT/l3` | `l3` | `--data-dir` |
| `stratoform-mrms` | `$SC_DATA_ROOT/mrms` | `mrms` | `--data-dir` |
| `stratoform-models` | `$SC_DATA_ROOT/models` | `models` | `--data-dir` |
| `stratoform-feeds` | `$SC_DATA_ROOT/feeds` | `feeds` | `--data-dir` |

| Variable | Default | Meaning |
| --- | --- | --- |
| `SC_DATA_ROOT` | `/srv/stratoform/data` | Parent of the directories above |

How the parent is chosen, first match wins:

1. `--data-dir` on the command line (that daemon's own directory).
2. `$SC_DATA_ROOT`, if set. Used as given; if it cannot be created the
   daemon exits with an error instead of falling back.
3. `/srv/stratoform/data`, if this user can write it or create it.
4. `$XDG_DATA_HOME/stratoform-ingest`, by default `~/.local/share/stratoform-ingest`.

Each daemon logs the directory it picked and why at startup. The systemd
units set `SC_DATA_ROOT=/srv/stratoform/data` explicitly, so services never
fall back to a home directory.

A daemon refuses to start when its directory's `.owner` names another
daemon, when the directory is inside another daemon's directory, or when it
contains another daemon's directory up to two levels down.
`stratoform-l3` reads (never writes) the MRMS directory, set with
`--mrms-data-dir` (default `$SC_DATA_ROOT/mrms`).

Files kept inside each root: `index.db` (SQLite frame index), the
`STATION/PRODUCT/TIMESTAMP/*.RDA` tree, and for Level II `config.json` and
`state.json`. Level III keeps `level3_config.json` in its working directory.

## Environment variables

Every variable has a family prefix. The pre-merge name in the last column is
still read when the new one is unset, with a one-time deprecation warning on
stderr.

### All daemons

| Variable | Meaning |
| --- | --- |
| `SC_MAX_FRAME_AGE_HOURS` | Frames older than this many hours are deleted (default 24; 0 = count limit only). Per daemon: `max_frame_age_hours` in the Level II / III config, `--max-age-hours` for MRMS. See [RUNNING.md](./RUNNING.md#how-long-data-is-kept). |
| `SC_ADMIN_CORS_ORIGINS` | L2 / L3 admin API: comma-separated browser origins allowed to call it cross-origin, exact match (e.g. `http://localhost:8080`). Unset by default: no page on another origin can use the API. A page loaded from `file://` (such as an Electron console) usually sends `Origin: null`, the same value sandboxed iframes on any site send, so listing `null` re-opens the API to every web page. |

### Level II (`stratoform-l2`)

| Variable | Meaning | Deprecated name |
| --- | --- | --- |
| `SC_L2_MONITORED_STATIONS` | Comma-separated station IDs, or `ALL` / `*` (default `KTLX,KCRP,KEWX`) | `NEXRAD_MONITORED_STATIONS` |
| `SC_L2_SOURCE` | `chunks` (default: real-time chunks bucket, archive as backstop) or `archive` (`--source` wins) | |
| `SC_L2_CPU_THREADS` | Volumes decoded/encoded at once (default min(4, cores); `--cpu-threads` wins) | |
| `SC_L2_DECOMPRESS_THREADS` | bzip2 threads per archive volume (default 1; `--decompress-threads` wins) | |
| `SC_L2_GZIP_LEVEL` | gzip level of frame files, 1-9 (default 4; `--gzip-level` wins) | |
| `SC_L2_THREADS` | Archive volumes fetched at once (`--threads` wins) | `NEXRAD_THREADS` |
| `SC_L2_BUFFER_COUNT` | Pre-allocated buffers (`--buffer-count` wins) | `NEXRAD_BUFFER_COUNT` |
| `SC_L2_BUFFER_SIZE_MB` | Buffer size in MB (`--buffer-size` wins) | `NEXRAD_BUFFER_SIZE_MB` |
| `SC_L2_DISCOVERY_THREADS` | S3 listing/download threads (default 16; network waits only, no CPU slot) | `NEXRAD_DISCOVERY_THREADS` |

`stratoform-l2` also defaults `AWS_METADATA_SERVICE_TIMEOUT=1` and
`AWS_METADATA_SERVICE_NUM_ATTEMPTS=1` (unless already set) so SDK start-up is
fast off EC2.

### Level III (`stratoform-l3`)

| Variable | Meaning | Deprecated name |
| --- | --- | --- |
| `SC_L3_MONITORED_STATIONS` | Comma-separated station IDs | `NEXRAD_MONITORED_STATIONS` |
| `SC_L3_SQS_QUEUE_URL` | Use SQS push discovery from this queue instead of S3 listing | `NEXRAD_SQS_QUEUE_URL` |
| `SC_L3_AWS_REGION` | Region of the SQS queue (default `us-east-1`) | `NEXRAD_AWS_REGION` |
| `SC_L3_SINGLE_SITE_PRECIP_TYPE` | `0` disables single-site precipitation type | `MRMS_SINGLE_SITE_PRECIP_TYPE` |
| `SC_L3_STATION_STALE_MINUTES` | Minutes without any frame before a station is reported as not delivering (log line, `stale_stations` in `/api/metrics`; default 30) | |
| `SC_L3_SAVE_RAW_LEVEL3` | Directory to copy raw digital storm-total products into (debugging; written outside the data root) | `SAVE_RAW_LEVEL3` |

SQS mode uses the standard AWS credential chain (`AWS_ACCESS_KEY_ID`, ...).

### MRMS (`stratoform-mrms`)

None are needed in normal operation. Each is `SC_` plus its deprecated
`MRMS_` name. The precipitation-type thresholds and weights are fixed in
`mrms/src/MrmsProcessor.cpp`.

| Variable | Meaning |
| --- | --- |
| `SC_MRMS_NCEP_ONLY` | Read MRMS and HRRR from NCEP/NOMADS HTTPS only, skipping the `noaa-mrms-pds` / `noaa-hrrr-bdp-pds` S3 buckets |
| `SC_MRMS_STALE_MINUTES` | Age (default 10) past which the newest reflectivity / PrecipFlag key on S3 counts as stalled: the daemon logs an error and tries NCEP, using whichever is newer |
| `SC_MRMS_SKIP_HRRR` | Skip all HRRR fetching (precipitation type then uses MRMS and METARs only) |
| `SC_MRMS_SKIP_METAR` | Skip METAR votes and fact-checks |
| `SC_MRMS_SKIP_OBS_PASS` | Diagnostics only: turn off the METAR ground-truth and observation-corrected wet-bulb pass, for A/B comparison |
| `SC_MRMS_DEBUG_POINTS` | Diagnostics only: `label:lat,lon;...` logs every precipitation-type source and the result at those points each cycle |

### Models (`stratoform-models`)

| Variable | Meaning |
| --- | --- |
| `SC_MODELS_NOMADS_ONLY` | Read the models from NOMADS only, skipping the `noaa-hrrr-bdp-pds`, `noaa-gfs-bdp-pds`, `noaa-rrfs-ops-pds` and `noaa-gefs-pds` S3 buckets (same as `--nomads-only`) |
| `SC_MODELS_LIST` | Models stratoform-models processes: names from `stratoform-models --list-models`, `core` (default: `hrrr,gfs,rrfs,gefs,nbm`) or `all`; same as `--models` |

### Feeds (`stratoform-feeds`)

| Variable | Meaning |
| --- | --- |
| `SC_FEEDS_WORKERS` | Jobs that may run at once (default 4; `--workers` wins) |
| `SC_FEEDS_GLM_HOURS` | Hours of GLM lightning kept in `glm/` (default 24) |
| `SC_FEEDS_SWPC_HOURS` | Hours of OVATION aurora forecasts kept in `swpc/ovation/` (default 6) |
| `SC_FEEDS_SWPC_RTSW_HOURS` | Hours of real-time solar wind kept in `swpc/rtsw_*.json` (default 2) |
