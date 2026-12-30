# stratoform-models

Writes NWP model runs as `.RDA` grid frames, the same files, index and layout
rules as the radar and MRMS daemons. Eighteen models are built in; each runs in
its own thread so a long GFS or GEFS run never holds up the hourly HRRR.

By default the daemon runs the **core** set: HRRR, GFS, RRFS, GEFS and the
National Blend (NBM, CONUS), which the app's Forecast page is built on. The rest
are asked for by name with `--models` or `SC_MODELS_LIST`; `--list-models`
prints them all.

| Name | Station | Model | Hours | Source |
| --- | --- | --- | --- | --- |
| `hrrr` * | `HRRR` | High-Resolution Rapid Refresh, CONUS 3 km | 18 h hourly, 48 h at 00/06/12/18z | AWS, NOMADS |
| `gfs` * | `GFS` | Global Forecast System, 0.25° | 384 h | AWS, NOMADS |
| `rrfs` * | `RRFS` | Rapid Refresh Forecast System, CONUS 3 km | 18 h hourly, 60 h at 00/06/12/18z | AWS, NOMADS |
| `gefs` * | `GEFS` | GEFS mean and spread, global | 240 h | AWS, NOMADS |
| `nbm` * | `NBM` | National Blend of Models, CONUS 2.5 km | 264 h | AWS, NOMADS |
| `nbmak`, `nbmhi`, `nbmpr` | `NBMAK`, `NBMHI`, `NBMPR` | National Blend for Alaska 3 km, Hawaii 2.5 km, Puerto Rico 1.25 km | 264 h | AWS, NOMADS |
| `rap` | `RAP` | Rapid Refresh, 13 km, the 03/09/15/21z runs | 51 h | AWS, NOMADS |
| `hrrrak`, `rrfsak` | `HRRRAK`, `RRFSAK` | HRRR and RRFS for Alaska, 3 km | 48 h, 60 h | AWS, NOMADS |
| `refs` | `REFS` | RRFS ensemble mean, CONUS 3 km | 60 h | AWS, NOMADS |
| `ifs` | `IFS` | ECMWF IFS, global 0.25° | 360 h (06/18z 144 h) | ECMWF open data |
| `aifs` | `AIFS` | ECMWF AIFS (machine learning), global 0.25° | 360 h | ECMWF open data |
| `aigfs` | `AIGFS` | NOAA AIGFS (machine learning), global 0.25° | 384 h | AWS |
| `gdps`, `rdps`, `hrdps` | `GDPS`, `RDPS`, `HRDPS` | Environment Canada: global 15 km, North America 10 km, Canada and the northern US 2.5 km | 240 h, 84 h, 48 h | MSC Datamart |

\* core. All sources are public and need no key. ECMWF's open data is licensed
CC BY 4.0: anything that shows it must credit ECMWF (the app does, in the
model's description). Environment Canada's data carries its own open licence,
which also asks for credit.

NAM is not offered: it has been retired. Models published only on NOMADS are
left out, because NOMADS limits how fast one address may read.

For every forecast hour of the newest runs it reads the `.idx` inventory,
downloads only the GRIB2 messages it needs by byte range (AWS
`noaa-hrrr-bdp-pds` / `noaa-gfs-bdp-pds` / `noaa-rrfs-ops-pds` /
`noaa-gefs-pds`, NOMADS as fallback), decodes them in memory with ecCodes,
maps them onto a regular latitude/longitude grid and writes one Cartesian
frame per product (16-bit for CAPE, CIN, helicity, precipitation and its rate,
smoke, lightning, snow depth, pressure and
the like, 8-bit otherwise). HRRR and RRFS: their Lambert conformal grids
reprojected (bilinear, 0.04°) over CONUS. GFS: its own 0.25° points over the
whole globe (1440x721 cells). GEFS: its 0.25° (and, for the levels only there, 0.5°)
points. No GRIB is kept on disk.

A product whose field a model's files do not carry is never listed: the
daemon would look for it again in every hour on every pass. Two products of
one model may not share an id (the id names the frame's folder); the daemon
refuses to start if they do.

```bash
build/release/bin/stratoform-models --once --models hrrr --max-fh 3 --keep-runs 1 --data-dir /tmp/models
build/release/bin/stratoform-models --once --models gfs --gfs-max-fh 12 --data-dir /tmp/models
build/release/bin/stratoform-models --once --models rrfs --data-dir /tmp/models
```

## Options

```
--data-dir DIR        Output directory (default $SC_DATA_ROOT/models)
--once                One pass, then exit
--models LIST         Names from the table above, "core" (default) or "all"
                      (or SC_MODELS_LIST); an unknown name is an error
--list-models         Print every model and exit
--interval N          Seconds between passes (default 180)
--max-fh N            Last forecast hour (default 48: hourly runs stop at 18,
                      the 00/06/12/18z runs go to 48; 18 or less skips the 48 h runs)
--keep-runs N         Newest runs kept (default 3), plus the newest 00/06/12/18z run
--grid-step DEG       HRRR output grid step (default 0.04)
--gfs-max-fh N        Last GFS forecast hour (default 384)
--gfs-step N          Hours between GFS frames, 3 or 6 (default 3)
--threads N           Parallel byte-range downloads (default 8)
--parallel N          Forecast hours worked on at once, over all models (default 4)
--limit-fh N          No model goes past this forecast hour (testing)
--nomads-only         Skip the AWS buckets (or SC_MODELS_NOMADS_ONLY=1)
--products LIST       Only these product ids, e.g. snow06,frzr06 (testing)
```

A pass works newest run first and fills in any hour a kept run lacks; an hour
that is not published yet ends that run for the pass. Then it brings the newest
00/06/12/18z run out to F48. That run is kept beside the newest hourly runs, and
the 00/06/12/18z run before it stays until the new one has all 49 hours, so a
48-hour forecast is always on disk. One hour of all products took 80-100 s
in testing, nearly all of it download.

GFS (runs at 00/06/12/18z, out about 3.5-5 h later): a pass works on the
newest run and, until it has every hour, the one before it. Frames every 3 h
F000-F384 by default (129 frames; 65 with `--gfs-step 6`). The newest run is
kept, plus the previous one until the newest is complete. GFS passes run at
least every 10 minutes. Keep `"hourStep": 6` on the GFS model in the app's
`models.json` whatever the step: the app reads it to pick 6-hour precipitation
(`qpf06`; GFS has no `qpf01`) for the point card. The app counts a run's
expected frames from the hours `/api/index` lists, so either step is reported
complete only when the run has every hour.

## Layout

```
models/
├── .owner                             "models"
├── index.db                           frames table, as l3/ and mrms/
├── HRRR/<product>/<run>/fFF.RDA       run = YYYYMMDD_HH0000 (UTC)
├── GFS/<product>/<run>/fFFF.RDA
├── RRFS/<product>/<run>/fFFF.RDA
├── GEFS/<product>/<run>/fFFF.RDA
└── NBM, RAP, IFS, ...                 one per model, station names as above
```

Index rows: `station` = the station name (`HRRR`, `GFS`, `NBM`, ...), `product_name` = product id,
`timestamp` = run time, `filename` = `fFF.RDA` (GFS, RRFS, GEFS `fFFF.RDA`). The frame's own `t` is the valid time. The data
server answers `/api/index?station=HRRR&product=<id>` and serves
`/radar/HRRR/<product>/<run>/fFF.RDA` like any radar frame. The data server has to
look for each of these stations under `models/`: it should accept any station
that has a directory there, not a fixed list of names.

## HRRR products

Values are stored in display units; `qmin`/`qmax` in the frame metadata give
the scale. Empty cells are outside the model domain (or no echo, for `refc`).

Products with an hourly maximum or an accumulation have no F00.

| Product | Code | Field | Unit |
| --- | --- | --- | --- |
| `sbcape`, `mlcape`, `mucape` | 3001-3003 | CAPE surface, 90-0 mb, 255-0 mb | J/kg |
| `cape03` | 3015 | CAPE 0-3000 m | J/kg |
| `sbcin`, `mlcin` | 3014, 3004 | CIN surface, 90-0 mb, as a positive number | J/kg |
| `lftx` | 3017 | lifted index 500-1000 mb | °C |
| `lcl` | 3016 | LCL height minus ground height | m AGL |
| `shear01`, `shear06` | 3018, 3005 | 0-1 / 0-6 km bulk wind difference (VUCSH, VVCSH) | kt |
| `srh01`, `srh03` | 3006, 3007 | 0-1 / 0-3 km storm-relative helicity | m²/s² |
| `stp` | 3019 | fixed-layer significant tornado parameter (SPC), from surface CAPE, CIN, LCL, 0-1 km SRH, 0-6 km shear | - |
| `uh25`, `uh03` | 3020, 3021 | hourly max updraft helicity 2-5 / 0-3 km (MXUPHL) | m²/s² |
| `updraft` | 3023 | hourly max updraft (MAXUVV 100-1000 mb) | m/s |
| `hail` | 3022 | hourly max hail size in the column (HAIL) | in |
| `ltng` | 3024 | lightning threat (LTNG) | flashes/km²/5 min |
| `t2m`, `td2m` | 3008, 3009 | 2 m temperature and dew point | °F |
| `rh2m` | 3027 | 2 m relative humidity | % |
| `wind10` | 3025 | 10 m wind speed | kt |
| `gust` | 3010 | surface wind gust | kt |
| `mslp` | 3026 | sea level pressure (MSLMA) | mb |
| `h500` | 3031 | 500 mb height | dam |
| `wind250`, `wind500`, `wind850` | 3033, 3032, 3035 | wind speed at 250 / 500 / 850 mb | kt |
| `t850` | 3034 | 850 mb temperature | °C |
| `refc` | 3011 | composite reflectivity, 0 dBZ and up | dBZ |
| `refd1km` | 3040 | reflectivity 1 km AGL, 0 dBZ and up | dBZ |
| `maxref` | 3042 | hourly max reflectivity 1 km AGL | dBZ |
| `retop` | 3041 | echo top | kft |
| `qpf01` | 3012 | last hour's precipitation (APCP) | in |
| `qpftot` | 3036 | precipitation since the run started (APCP) | in |
| `pwat` | 3030 | precipitable water | in |
| `ptype` | 3039 | precipitation type: 1 rain, 2 snow, 3 sleet, 4 freezing rain (most hazardous of CRAIN, CSNOW, CICEP, CFRZR) | category |
| `snowtot` | 3037 | snowfall since the run started (ASNOW) | in |
| `frzrtot` | 3038 | freezing rain since the run started (FRZR) | in |
| `cloud` | 3029 | total cloud cover | % |
| `vis` | 3028 | surface visibility | mi |
| `irsat`, `wvsat` | 3043, 3045 | simulated GOES brightness temperature, 10.7 µm IR (SBT124) / 6.7 µm water vapor (SBT123) | °C |
| `smoke` | 3013 | near-surface smoke (MASSDEN 8 m) | µg/m³ |
| `smokecol` | 3044 | vertically integrated smoke (COLMD) | mg/m² |
| `mucin` | 3046 | CIN 255-0 mb, as a positive number | J/kg |
| `bestli` | 3047 | best (4-layer) lifted index 180-0 mb | °C |
| `lfc` | 3048 | level of free convection minus ground height | m AGL |
| `el` | 3049 | equilibrium level | kft MSL |
| `lapse75` | 3050 | 700-500 mb lapse rate | °C/km |
| `stmotion` | 3051 | Bunkers right-mover storm motion speed (USTM/VSTM 0-6 km) | kt |
| `vil` | 3052 | vertically integrated liquid | kg/m² |
| `downdraft` | 3053 | hourly max downdraft (MAXDVV 100-1000 mb), as a positive speed | m/s |
| `vort01` | 3054 | hourly max 0-1 km relative vorticity | 10⁻³/s |
| `feelslike` | 3055 | apparent temperature: NWS wind chill (≤50 °F, >3 mph) / heat index (≥80 °F) from 2 m T, RH, 10 m wind | °F |
| `windmax10` | 3056 | hourly max 10 m wind | kt |
| `wind80` | 3057 | 80 m wind speed | kt |
| `hpbl` | 3058 | boundary layer height | m |
| `tskin` | 3059 | skin (surface) temperature | °F |
| `h700`, `h850` | 3060, 3061 | 700 / 850 mb height | dam |
| `wind300`, `wind700`, `wind925` | 3062-3064 | wind speed at 300 / 700 / 925 mb | kt |
| `t500`, `t700`, `t925` | 3065-3067 | temperature at 500 / 700 / 925 mb | °C |
| `td850`, `td700` | 3068, 3069 | dew point at 850 / 700 mb | °C |
| `vv700` | 3070 | 700 mb vertical velocity (DZDT), up positive | cm/s |
| `frzlvl` | 3071 | freezing level (HGT 0C isotherm) | kft MSL |
| `prate` | 3072 | precipitation rate | in/h |
| `snow01` | 3073 | last hour's new snow water equivalent at 10:1 | in |
| `snod` | 3074 | snow depth | in |
| `cpofp` | 3075 | percent of precipitation frozen | % |
| `lcdc`, `mcdc`, `hcdc` | 3076-3078 | low / mid / high cloud cover | % |
| `ceiling` | 3079 | cloud ceiling (60 = none) | kft AGL |
| `cloudbase`, `cloudtop` | 3080, 3081 | cloud base / top | kft MSL |
| `aod` | 3082 | aerosol optical thickness (AOTK) | - |

## GFS products

Same ids, units and meaning as the HRRR products of the same name; codes
3101-3148. Accumulations, maxima, minima and averages cover the last 6 hours,
have no F000 and are written only on 6-hour marks: with the default 3-hour step the
files in between (F003, F009, ...) hold 3-hour buckets ("6-9 hour max fcst"),
which are not used.

`sbcape`, `mlcape`, `mucape`, `sbcin`, `mlcin`, `lftx`, `bestli` (4LFTX
surface), `srh03`, `shear500` (10 m to 500 mb bulk wind difference, kt; the
GFS has no 0-6 km shear field), `lapse75`, `stmotion`, `t2m`, `td2m`, `rh2m`,
`feelslike` (the GFS's own APTMP), `tmax`, `tmin` (6-hour max / min 2 m
temperature, °F), `wind10`, `gust`, `mslp` (PRMSL), `hpbl`, `h500`, `h700`,
`h850`, `wind250`, `wind500`, `wind700`, `wind850`, `t500`, `t700`, `t850`,
`rh700` (%), `vort500` (500 mb absolute vorticity, 10⁻⁵/s), `frzlvl`, `refc`,
`qpf06` (6-hour precipitation, in), `qpftot`, `pwat`, `prate`, `ptype`, `snod`,
`cpofp`, `cloud`, `lcdc`, `mcdc`, `hcdc`, `vis`, `ceiling`.

The GFS files have no snowfall or ice accumulation, so two are derived:
`snow06` (3190: the last 6 hours' APCP times the share of those hours CSNOW
held, the "ave" CSNOW field, at 10:1, in) and `frzr06` (3191: the same with
CFRZR, inches of liquid, the most ice that could accrue). Like `qpf06` they are
only written on 6-hour marks (at F003 the files carry 0-3 h amounts).

Pressure levels (for soundings and cross sections): `t`, `rh`, `wind`, `wdir`
at 1000-10 mb as `pgrb2.0p25` carries them. It has no dewpoint aloft (the app
derives it from RH), none of the 875/825/775/725/225/175/125 mb levels, and no
wind at 10 mb: `wind10`/`wdir10` are always the 10 m wind.

## RRFS products

Operational RRFS, CONUS 3 km, hourly runs; the 00/06/12/18z runs go to 60 h,
the others to 18 h. Frames every hour (`fFFF.RDA`), the newest two runs kept.
Each hour reads two files from `noaa-rrfs-ops-pds`:
`rrfs.tHHz.prslev.3km.fFFF.conus.grib2` for the pressure levels and
`rrfs.tHHz.2dfld.3km.fFFF.conus.grib2` for every surface and column field
(`prslev` holds no surface fields). Codes 4001-4015 and 4100 up; same ids and
units as HRRR:

`refc`, `t2m`, `td2m`, `rh2m`, `wind10`, `wdir10`, `gust`, `mslp` (MSLET; RRFS
has no MSLMA), `sbcape`, `mlcape`, `sbcin`, `pwat`, `qpf01`, `ptype`, `cloud`,
`snowtot` (4016, ASNOW since the run started, in; RRFS has no FRZR total),
and `t`, `td`, `rh`, `wind`, `wdir` at every level 1000-100 mb.

## GEFS products

The GEFS ensemble mean (`geavg`) and spread (`gespr`, the 31 members'
standard deviation), runs at 00/06/12/18z, frames every 6 h to 240 h, the
newest two runs kept. Fields come from the 0.25° `pgrb2s` files, then the 0.5°
`pgrb2a` files for the levels the first lack. Codes 5001 up:

`t2m`, `td2m`, `rh2m`, `wind10`, `wdir10`, `gust`, `mslp` (PRMSL), `sbcape`,
`pwat`, `qpf06`, `snow06` and `frzr06` (5012, 5013: as the GFS ones, from the
mean APCP and the mean CSNOW / CFRZR share, so an approximation of the members'
mean), `cloud` (total cloud cover averaged over the last 6 hours, the
only form GEFS has; no F000), `t` and `rh` at 1000/925/850/700/500/250/200/100
mb, `wind` and `wdir` also at 400/300 mb.

Spread (codes 5300-5305, in the mean's units): `t2m_spread`, `td2m_spread`,
`gust_spread`, `mslp_spread`, `qpf06_spread`, `t850_spread`.

## National Blend products

The NBM is the National Weather Service's mix of dozens of models, corrected
against observations. Runs at 00/06/12/18z are kept: hourly frames to 48 h,
3-hourly to 192 h, 6-hourly to 264 h. Codes 6001 up. The Hawaii and Puerto Rico
files have no winter fields.

| Product | Field | Unit |
| --- | --- | --- |
| `t2m`, `td2m`, `rh2m`, `feelslike` | as HRRR | °F, % |
| `tmax`, `tmin` | daytime high (12 h ending 00z), nighttime low (12 h ending 12z) | °F |
| `tmax_spread`, `tmin_spread` | their standard deviation over the blend's members | °F |
| `wind10`, `wdir10`, `gust`, `cloud`, `ceiling`, `vis`, `sbcape` | as HRRR | |
| `qpf01`, `qpf06` | precipitation in the last 1 h / 6 h | in |
| `pop01`, `pop06`, `pop12` | chance of 0.01 in or more in the last 1 / 6 / 12 h | % |
| `tstm06` | chance of thunder in the last 6 h | % |
| `snow01`, `snow06` | snowfall in the last 1 h / 6 h | in |
| `snow06_p10`, `snow06_p90` | 10th and 90th percentile of the 6 h snowfall | in |
| `ice01`, `ice06` | flat ice accretion in the last 1 h / 6 h | in |
| `rainprob`, `snowprob`, `sleetprob`, `frzrprob` | chance of that type falling at the valid time. They are absolute (they add up to the chance of anything falling), not shares | % |
| `ptype` | the likeliest type, where the four chances add up to 20% or more | category |

## Other models

The same ids and units as above wherever the model has the field; each model's
exact list is in `models/src/ModelSuite.cpp`. Codes 6201-6699. Notes:

- `rh2m` is worked out from temperature and dew point where the files lack it
  (RRFS ensemble, AIGFS, ECMWF).
- `snow06` is 10:1 from the snow's water content for ECMWF and Environment
  Canada, and the model's own snowfall elsewhere.
- `qpf06` and `snow06` for ECMWF are differences of the run totals 6 h apart.
- Winds on Lambert, polar stereographic and rotated grids are turned from the
  model's grid to true north before the direction is written.
- The Environment Canada files are one field per file, without an inventory; a
  field missing 12 h after the run is taken as not produced.

## Disk and time

HRRR: about 70 MB per forecast hour for all products: ~2.3 GB for three F00-F18
runs and ~2 GB for a F00-F48 run, so 4-6 GB in all (more while a new 48 h run
comes in beside the previous one). Each hour downloads about 50 MB of GRIB
byte ranges.

GFS: the global grid makes it the largest model on disk. Measured on
2026-12-27 with the defaults (global 0.25° grid, 3-hour step, 138 products):
about 7.4 GB and 17,600 files per F000-F384 run, about 57 MB per frame hour
for all products. Two runs are on disk while a new one comes in, so plan for
about 15 GB. `--gfs-step 6` halves this (65 frames, about 3.7 GB per run);
`--gfs-max-fh` shortens the run. A frame took about 40 s to download and write
in testing.

NBM CONUS: about 0.8 GB per run (106 frame hours). A full run took about 16
minutes alone with the defaults. Alaska is about 0.4 GB, Hawaii 25 MB and
Puerto Rico 10 MB. Running `--models all` multiplies both download and disk:
start with the models you want and watch the disk before adding more.
