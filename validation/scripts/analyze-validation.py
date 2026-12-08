#!/usr/bin/env python3
"""Summarize reset boots and explicit T5 cutoff/recovery CSV observations."""

import argparse
import csv
import json
import re
import sys
from collections import Counter
from pathlib import Path

BOOT_RE = re.compile(r"\bboot reset=([^\s]+)")
T5_COLUMNS = ("step_voltage_v", "timestamp", "dmm_reading_v", "board_current_ma", "device_state")


def count_resets(paths):
    results = []
    for name in paths:
        reasons = Counter()
        with Path(name).open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                match = BOOT_RE.search(line)
                if match:
                    reasons[match.group(1)] += 1
        results.append({"file": str(name), "boot_count": sum(reasons.values()), "reset_reasons": dict(sorted(reasons.items()))})
    return results


def analyze_t5(path):
    with Path(path).open(newline="", encoding="utf-8-sig") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames is None or any(column not in reader.fieldnames for column in T5_COLUMNS):
            raise ValueError("CSV must contain: " + ",".join(T5_COLUMNS))
        rows = list(reader)
    cutoff_states = {"cutoff", "off"}
    recovery_states = {"recovered", "recovery", "on"}
    cutoff_index = next((i for i, row in enumerate(rows) if row["device_state"].strip().casefold() in cutoff_states), None)
    recovery_index = next((i for i, row in enumerate(rows) if cutoff_index is not None and i > cutoff_index and row["device_state"].strip().casefold() in recovery_states), None)
    def point(index):
        if index is None:
            return None
        row = rows[index]
        return {key: row[key] for key in T5_COLUMNS}
    return {"file": str(path), "cutoff": point(cutoff_index), "recovery": point(recovery_index),
            "note": "Transitions are reported only when device_state explicitly labels them."}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)
    resets = subparsers.add_parser("resets", help="count boot banners in one or more serial logs")
    resets.add_argument("logs", nargs="+", type=Path)
    t5 = subparsers.add_parser("t5", help="report explicit cutoff and recovery rows from the T5 CSV")
    t5.add_argument("csv_file", type=Path)
    args = parser.parse_args(argv)
    try:
        result = count_resets(args.logs) if args.command == "resets" else analyze_t5(args.csv_file)
    except (OSError, ValueError, csv.Error) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
