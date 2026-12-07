#!/usr/bin/env python3
"""Print Recorder SDFITS headers and one integration's metadata as JSON."""

import argparse
import json
import math

from astropy.io import fits
from observation_paths import add_observation_arguments, observation_directory, observation_files


def json_value(value):
    if hasattr(value, "tolist"):
        value = value.tolist()
    if isinstance(value, (list, tuple)):
        return [json_value(item) for item in value]
    if isinstance(value, float) and not math.isfinite(value):
        return None
    if isinstance(value, bytes):
        return value.decode("ascii", errors="replace").rstrip()
    if value is None or isinstance(value, (bool, int, float, str)):
        return value
    return str(value)


def header_values(header):
    return {
        card.keyword: json_value(card.value)
        for card in header.cards
        if card.keyword not in ("", "COMMENT", "HISTORY")
    }


def read_metadata(parser, path, row):
    try:
        with fits.open(path, memmap=True) as hdus:
            table = hdus["SINGLE DISH"]
            count = table.header["NAXIS2"]
            if not 0 <= row < max(count, 1):
                parser.error(f"{path}: invalid row {row} for a table with {count} rows")
            metadata = None
            if count:
                metadata = {
                    name: json_value(table.data[name][row])
                    for name in table.columns.names
                    if name.upper() != "DATA"
                }
            result = {
                "primary_header": header_values(hdus[0].header),
                "table_header": header_values(table.header),
                "row_count": count,
                "row_index": row if count else None,
                "row_metadata": metadata,
            }
    except (OSError, ValueError, KeyError) as exc:
        parser.error(f"{path}: {exc}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fits_file", nargs="?")
    add_observation_arguments(parser)
    parser.add_argument("--row", type=int, default=0, help="Zero-based integration row")
    args = parser.parse_args()
    if (args.fits_file is None) == (args.observation_id is None):
        parser.error("specify either fits_file or --observation-id")
    if args.observation_id is not None:
        directory = observation_directory(parser, args)
        result = {
            "observation_id": args.observation_id,
            "files": [
                {"file": path.relative_to(directory).as_posix(), **read_metadata(parser, path, args.row)}
                for path in observation_files(parser, directory, "**/*.sdfits")
            ],
        }
    else:
        result = read_metadata(parser, args.fits_file, args.row)
    print(json.dumps(result, ensure_ascii=False, allow_nan=False))


if __name__ == "__main__":
    main()
