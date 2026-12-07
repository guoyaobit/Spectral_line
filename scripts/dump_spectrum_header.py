#!/usr/bin/env python3
"""Print Recorder SDFITS headers and one integration's metadata as JSON."""

import argparse
import json
import math

from astropy.io import fits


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fits_file")
    parser.add_argument("--row", type=int, default=0, help="Zero-based integration row")
    args = parser.parse_args()
    try:
        with fits.open(args.fits_file, memmap=True) as hdus:
            table = hdus["SINGLE DISH"]
            count = table.header["NAXIS2"]
            if not 0 <= args.row < max(count, 1):
                parser.error(f"invalid row {args.row} for a table with {count} rows")
            metadata = None
            if count:
                metadata = {
                    name: json_value(table.data[name][args.row])
                    for name in table.columns.names
                    if name.upper() != "DATA"
                }
            result = {
                "primary_header": header_values(hdus[0].header),
                "table_header": header_values(table.header),
                "row_count": count,
                "row_index": args.row if count else None,
                "row_metadata": metadata,
            }
    except (OSError, ValueError, KeyError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, ensure_ascii=False, allow_nan=False))


if __name__ == "__main__":
    main()
