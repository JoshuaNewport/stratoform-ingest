# Running the daemons and tools

| Binary | Role |
| --- | --- |
| `stratoform-l2` | Level II daemon: reads `unidata-nexrad-level2-chunks` as the radar sends it (archive bucket `unidata-nexrad-level2` as backstop), writes tilt and volumetric `.RDA` |
| `stratoform-l3` | Level III daemon: polls `unidata-nexrad-level3` (S3 listing or SQS), writes `.RDA` |
| `stratoform-mrms` | MRMS daemon: reads MRMS GRIB2 from `noaa-mrms-pds` (+ HRRR/METAR for precip type), writes the `MRMS` pseudo-station |
| `stratoform-models` | Model daemon: reads HRRR, GFS, RRFS and GEFS fields by byte range from the NOAA Open Data buckets (NOMADS fallback), writes the `HRRR`, `GFS`, `RRFS` and `GEFS` pseudo-stations, one `.RDA` per product, run and forecast hour |
| `stratoform-feeds` | Extra vector map layers (Python), see [feeds/README.md](./feeds/README.md) |
| `l2-convert` | Convert one Level II volume to `.RDA` (same writer as `stratoform-l2`) |
| `l2-bench` | Time each stage of the Level II pipeline on one volume (nothing written) |
| `l3-convert` | Convert Level III files to `.RDA` under an output directory |

After a build all of them are in `build/<preset>/bin/`, for example
`build/release/bin/stratoform-l2`; after `cmake --install` they are in
`<prefix>/bin/`.

Configuration priority for every daemon: command line, then environment,
then built-in defaults. Ports, environment variables and data roots are
listed in [PORTS_AND_ENV.md](./PORTS_AND_ENV.md).

## Data directories

Each daemon owns one directory and nothing else:

| Daemon | Default directory | Override |
| --- | --- | --- |
| `stratoform-l2` | `$SC_DATA_ROOT/l2` | `--data-dir` |
| `stratoform-l3` | `$SC_DATA_ROOT/l3` | `--data-dir` |
| `stratoform-mrms` | `$SC_DATA_ROOT/mrms` | `--data-dir` |
| `stratoform-models` | `$SC_DATA_ROOT/models` | `--data-dir` |
| `stratoform-feeds` | `$SC_DATA_ROOT/feeds` | `--data-dir` |

Without `SC_DATA_ROOT` the root is `/srv/stratoform/data` when you can
write it, otherwise `~/.local/share/stratoform-ingest`; the startup log says which
one and why (full order in [PORTS_AND_ENV.md](./PORTS_AND_ENV.md#data-roots)).
To run as yourself against a specific folder:

```bash
SC_DATA_ROOT=~/stratoform-data build/release/bin/stratoform-l3
```

A client or file server that reads the frames must point at the family
directory: files now sit under `<root>/l2/`, `<root>/l3/` or
`<root>/mrms/` instead of directly under one shared data folder.

On start a daemon writes
`.owner` (containing `l2`, `l3` or `mrms`) into its directory and exits with
an error if the directory is owned by another daemon, lies inside another
daemon's directory, or contains one (searched two levels deep). Cleanup only
ever walks the daemon's own directory.

## How long data is kept

The app never reads more than 90 frames of one product tilt (the data
server's `MAX_INDEX_LIMIT`), and its loops cover hours. So every daemon keeps,
per station, product and tilt, the **newest 90 frames and nothing older than
24 hours** (`sci/core/Retention.h`), and deletes the rest from disk and from
its `index.db`.

The count is per tilt, not per timestamp folder. A WSR-88D writes every tilt
of a volume under one timestamp, so the two match there. A TDWR in hazardous
mode writes each tilt under its own scan time (the lowest tilt every minute),
so a per-folder count would leave each tilt a fraction of the 90.

| Daemon | Count | Age | Also removed |
| --- | --- | --- | --- |
| `stratoform-l2` | `max_frames_per_station` (default 30, at most 90) | `max_frame_age_hours` | empty product and station folders |
| `stratoform-l3` | `max_frames_per_station` per tilt (default 90, at most 90) | `max_frame_age_hours` | frame folders the index no longer lists, e.g. stations no longer monitored |
| `stratoform-mrms` | `--max-frames` (default 90), fewer for slow products | `--max-age-hours` | frame folders the index no longer lists |
| `stratoform-models` | HRRR: `--keep-runs` (default 3 runs) plus the newest 00/06/12/18z 48 h run; GFS, RRFS, GEFS: the newest run(s), plus the one before until the newest is complete | - | run folders outside the kept runs, temp files over an hour old |
| `stratoform-feeds` | one file per layer; GLM one file per UTC hour | boundary cache 31 days, GLM 24 h | files of layers that no longer exist (hourly sweep) |

The age limit defaults to `SC_MAX_FRAME_AGE_HOURS` (24 when unset; 0 keeps
the count limit only). A frame's age is read from its timestamp folder name,
so frames of a slow product (hourly rainfall) or of a station that stopped
reporting do not stay for days.

`stratoform-l3` also *reads* the MRMS directory (`--mrms-data-dir`, default
`$SC_DATA_ROOT/mrms`) for the full-domain precipitation-type grid used by
single-site precipitation type. Before the merge MRMS and Level III shared
one directory and one `index.db`; consumers that read MRMS frames must now
look in the MRMS directory.

## stratoform-l2

```
--no-http             Disable the admin API
--port N              Admin API port (default 13480)
--admin-bind ADDR     Admin API bind address (default 127.0.0.1)
--catchup             Fetch historical frames on startup
--no-individual-tilts Do not write per-tilt files
--no-volumetric       Do not write volumetric files
--source S            chunks (default) or archive, see below
--cpu-threads N       Volumes decoded/encoded at once (default min(4, cores))
--decompress-threads N  bzip2 threads per archive volume (default 1)
--gzip-level N        gzip level of frame files, 1-9 (default 4)
--threads N           Archive volumes fetched at once
--data-dir PATH       Data directory (default $SC_DATA_ROOT/l2)
--buffer-count N      Pre-allocated buffers
--buffer-size N       Buffer size in MB
```

Sources:

- `chunks` (default): each station's current volume is read from
  `unidata-nexrad-level2-chunks` chunk by chunk (one bzip2 record every
  4-20 s). Each tilt is written as soon as its sweep is complete, about 30 s
  after the sweep starts; the volumetric frame follows the end-of-volume
  chunk within seconds. A volume that cannot be read whole (a missing or bad
  chunk, or no chunk for 15 minutes) is logged and given up, and the archive
  bucket backstop reprocesses it once its archive file is three minutes old.
  A tilt is never written from a partial sweep. When a later sweep of the
  same tilt (a SAILS repeat with more gates) replaces it, the tilt is
  written again at the end of the volume, so the files always match what the
  archive path writes for the same volume.
- `archive`: whole volumes from `unidata-nexrad-level2`, which appear only
  when the scan is over (4-11 minutes after it starts).

CPU budget: at most `--cpu-threads` volumes are decoded or encoded at once;
listing and downloading do not hold a slot (they run on
`SC_L2_DISCOVERY_THREADS` threads, default 16). One volume costs about 2-5 CPU
seconds with all six moments (Xeon Gold 6150 core; 3.7 s average over 27
volumes from 7 sites, 3.4-4.9 s for 9-16 MB storm volumes), most of it gzip,
bzip2 and velocity dealiasing. `l2-bench <file>` times each stage on one
volume.

Memory: in chunks mode a station's volume in flight holds its packed tilt
grids (a few MB to ~30 MB in heavy rain) and the gates of the sweep being
read; the admin API's `/api/metrics` shows `chunks.<station>.memory_bytes`,
latency to the first tilt and to the volume, and CPU seconds per volume.

## stratoform-l3

```
--no-http             Disable the admin API
--port N              Admin API port (default 13481)
--admin-bind ADDR     Admin API bind address (default 127.0.0.1)
--threads N           Worker threads
--data-dir PATH       Data directory (default $SC_DATA_ROOT/l3)
--mrms-data-dir PATH  MRMS directory to read (default $SC_DATA_ROOT/mrms)
--bits 8|16           Storage bit depth (default 8)
--verbose             Detailed logging
```

`level3_config.json` is read from and written to the working directory
(see `deploy/level3_config.example.json`). It is created with the current
settings when missing.

- Command-line flags and environment variables win over the file:
  `--threads`, `--bits`, `SC_L3_MONITORED_STATIONS`, `SC_L3_SQS_QUEUE_URL`,
  `SC_L3_AWS_REGION` and `SC_MAX_FRAME_AGE_HOURS`. Each file value they
  replace is logged at startup ("... ignored: set from the command line or
  environment"), and they are never written to the file. Changing one of
  them through the admin API makes the new value live and saves it.
- A file that is not valid JSON, or has a value of the wrong type (such as
  `"scan_interval_seconds": "10"`), stops the daemon with an error naming the
  problem; the file is left unchanged.
- The file is saved atomically (temporary file, then rename).

## stratoform-mrms

```
--data-dir PATH       Data directory (default $SC_DATA_ROOT/mrms)
--once                One fetch/process cycle, then exit
--interval N          Seconds between cycles (default 120)
--validate            Read back each RDA file and report coverage
--max-frames N        Frames kept per product (default 90)
--max-age-hours N     Frames older than this are deleted (default 24)
--grid-step-deg DEG   Cartesian grid spacing (default 0.02)
--polar               Polar output instead of Cartesian
--no-hrrr             No HRRR (precipitation type from MRMS and METARs only)
```

Run `stratoform-mrms --help` for the polar geometry options.

Besides reflectivity and precipitation type it writes these MRMS grids as
16-bit Cartesian frames (0.02°, the native cells' maximum), each kept for its
own number of frames:

| Product | MRMS field | Unit |
| --- | --- | --- |
| `mrms_mesh`, `mrms_mesh_60`, `mrms_mesh_1440` | MESH, 60 min and 24 h maximum | in |
| `mrms_rot_low_60`, `mrms_rot_mid_60`, `mrms_rot_low_1440` | 0-2 km / 3-6 km rotation tracks | 10⁻³ s⁻¹ |
| `mrms_etop18`, `mrms_etop50` | 18 / 50 dBZ echo tops | kft |
| `mrms_qpe_01h`, `mrms_qpe_24h`, `mrms_qpe_72h` | radar-only 1 h, multi-sensor 24 h / 72 h QPE | in |

## stratoform-models

See [models/README.md](./models/README.md).

## Tools

```bash
l2-convert <level2_file> [--out DIR] [--station ID] [--timestamp T] [--products a,b]
           [--threads N] [--gzip-level N]
l2-bench <level2_file> [--products a,b] [--repeat N] [--3d] [--levels]
l3-convert <input_dir_or_file> <output_dir> [--bits 8|16]
```

## AWS credentials

The Level II and Level III buckets are public and read anonymously. SQS mode
(`stratoform-l3`) uses the standard AWS credential chain
(`AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY`, instance profile, ...).
