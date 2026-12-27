#!/usr/bin/env python3
"""Score the MRMS precipitation-type consensus against held-out METARs.

Run stratoform-mrms with SC_MRMS_METAR_HOLDOUT=N (N >= 2). Every station whose
id hashes to 0 mod N is then left out of the consensus entirely, and each
full-domain grid directory gets a holdout.csv: the held-out station's present
weather beside the class the grid has at (and near) its location. This script
pools those files, keeps each METAR once (from the grid closest to its
observation time), and reports:

  detection  how often a station reporting precipitation has any class within
             3 grid cells (about 6 km), and so is scored for type at all
  type       a confusion matrix of observed vs. nearest grid class, with
             accuracy, per-class POD / FAR / CSI and the Heidke skill score

Only stations that never fed the grid are scored, so the numbers measure the
classifier, not its ability to repeat its own inputs.

  precip_type_scorecard.py ~/.local/share/stratoform-ingest/mrms
  precip_type_scorecard.py DATA_DIR --json > score.json
"""

import argparse
import csv
import json
import pathlib
import sys

CLASSES = {2: "rain", 3: "snow", 4: "sleet", 5: "fzra"}


def grid_dirs(data_dir: pathlib.Path):
    for candidate in (data_dir / "MRMS" / "mrms" / "precipitation_type_full",
                      data_dir / "mrms" / "precipitation_type_full",
                      data_dir / "precipitation_type_full",
                      data_dir):
        if candidate.is_dir() and any(candidate.glob("*/holdout.csv")):
            return sorted(p.parent for p in candidate.glob("*/holdout.csv"))
    return []


def load(data_dir: pathlib.Path):
    """One row per (station, observation time): the one with the smallest age."""
    best = {}
    for directory in grid_dirs(data_dir):
        with open(directory / "holdout.csv", newline="") as handle:
            for row in csv.DictReader(handle):
                try:
                    record = {
                        "station": row["station"],
                        "observed_time": row["observed_time"],
                        "lat": float(row["lat"]),
                        "lon": float(row["lon"]),
                        "age_s": int(row["age_s"]),
                        "observed": int(row["observed"]),
                        "at_cell": int(row["at_cell"]),
                        "nearest": int(row["nearest"]),
                        "grid": directory.name,
                    }
                except (KeyError, ValueError):
                    continue
                if record["observed"] not in CLASSES:
                    continue
                key = (record["station"], record["observed_time"])
                if key not in best or record["age_s"] < best[key]["age_s"]:
                    best[key] = record
    return list(best.values())


def score(records):
    detected = [r for r in records if r["nearest"] in CLASSES]
    matrix = {o: {p: 0 for p in CLASSES} for o in CLASSES}
    for r in detected:
        matrix[r["observed"]][r["nearest"]] += 1

    total = len(detected)
    hits = sum(matrix[c][c] for c in CLASSES)
    per_class = {}
    for c, name in CLASSES.items():
        observed = sum(matrix[c].values())
        predicted = sum(matrix[o][c] for o in CLASSES)
        hit = matrix[c][c]
        per_class[name] = {
            "observed": observed,
            "predicted": predicted,
            "pod": hit / observed if observed else None,
            "far": 1 - hit / predicted if predicted else None,
            "csi": hit / (observed + predicted - hit) if observed + predicted - hit else None,
        }
    # Heidke skill: accuracy relative to what random guessing with the same
    # class frequencies would score. 1 is perfect, 0 no better than chance.
    expected = sum(
        sum(matrix[c].values()) * sum(matrix[o][c] for o in CLASSES)
        for c in CLASSES) / total ** 2 if total else 0
    accuracy = hits / total if total else None
    heidke = ((accuracy - expected) / (1 - expected)
              if total and expected < 1 else None)
    return {
        "reports": len(records),
        "stations": len({r["station"] for r in records}),
        "grids": len({r["grid"] for r in records}),
        "detected": total,
        "detection_rate": total / len(records) if records else None,
        "accuracy": accuracy,
        "heidke": heidke,
        "per_class": per_class,
        "confusion": {CLASSES[o]: {CLASSES[p]: n for p, n in row.items()}
                      for o, row in matrix.items()},
        "misses": sorted(
            ({k: r[k] for k in ("station", "observed_time", "lat", "lon")} |
             {"observed": CLASSES[r["observed"]], "predicted": CLASSES[r["nearest"]]}
             for r in detected if r["nearest"] != r["observed"]),
            key=lambda m: (m["observed"], m["station"])),
    }


def fmt(value, pct=True):
    if value is None:
        return "  -  "
    return f"{value * 100:5.1f}%" if pct else f"{value:5.2f}"


def print_report(result):
    print(f"Held-out METARs reporting precipitation: {result['reports']} "
          f"({result['stations']} stations, {result['grids']} grids)")
    print(f"Typed within 6 km: {result['detected']} ({fmt(result['detection_rate']).strip()})")
    if not result["detected"]:
        return
    print(f"Type accuracy: {fmt(result['accuracy']).strip()}   "
          f"Heidke skill: {fmt(result['heidke'], pct=False).strip()}")
    print()
    names = list(CLASSES.values())
    print("observed \\ grid " + "".join(f"{n:>7}" for n in names))
    for o in names:
        print(f"{o:<16}" + "".join(f"{result['confusion'][o][p]:>7}" for p in names))
    print()
    print(f"{'class':<8}{'obs':>6}{'pred':>6}{'POD':>8}{'FAR':>8}{'CSI':>8}")
    for name, c in result["per_class"].items():
        print(f"{name:<8}{c['observed']:>6}{c['predicted']:>6}"
              f"{fmt(c['pod']):>8}{fmt(c['far']):>8}{fmt(c['csi']):>8}")
    if result["misses"]:
        print("\nWrong type:")
        for m in result["misses"]:
            print(f"  {m['station']:<6} {m['observed_time'][:16]}  "
                  f"{m['lat']:7.2f} {m['lon']:8.2f}  observed {m['observed']:<6} grid {m['predicted']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("data_dir", type=pathlib.Path,
                        help="MRMS data dir (or its precipitation_type_full dir)")
    parser.add_argument("--json", action="store_true", help="print JSON")
    args = parser.parse_args()
    records = load(args.data_dir.expanduser())
    if not records:
        print("No holdout.csv rows found. Run stratoform-mrms with "
              "SC_MRMS_METAR_HOLDOUT=N first.", file=sys.stderr)
        return 1
    result = score(records)
    if args.json:
        json.dump(result, sys.stdout, indent=2)
        print()
    else:
        print_report(result)
    return 0


if __name__ == "__main__":
    sys.exit(main())
