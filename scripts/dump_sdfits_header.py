#!/usr/bin/env python3
"""Write one .sdfits.json per file and print one JSON line per file."""

import argparse
import os
import re
from pathlib import Path
import json
import tempfile
import math

from astropy.io import fits


def observation_directory(parser, args):
    identifier = args.observation_id
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", identifier) or identifier in (".", ".."):
        parser.error("invalid observation ID")
    directory = Path(args.storage_root) / identifier
    if not directory.is_dir():
        parser.error(f"observation directory not found: {directory}")
    return directory


def add_observation_arguments(parser):
    parser.add_argument("--observation-id", help="Observation_ID used as the directory name")
    parser.add_argument("--storage-root", default="/data")


def observation_files(parser, directory, pattern):
    paths = sorted(path for path in directory.glob(pattern) if path.is_file())
    if not paths:
        parser.error(f"no files matching {pattern} in {directory}")
    seen = {}
    for path in paths:
        if path.name in seen:
            parser.error(f"duplicate {path.name}.json: {seen[path.name]} and {path}")
        seen[path.name] = path
    return paths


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


def read_metadata(hdus, row=0):
    table = hdus["SINGLE DISH"]
    count = table.header["NAXIS2"]
    if not 0 <= row < max(count, 1):
        raise ValueError(f"invalid row {row} for a table with {count} rows")
    metadata = None
    if count:
        metadata = {
            name: json_value(table.data[name][row])
            for name in table.columns.names
            if name.upper() != "DATA"
        }
    return {
        "primary_header": header_values(hdus[0].header),
        "table_header": header_values(table.header),
        "row_count": count,
        "row_index": row if count else None,
        "row_metadata": metadata,
    }


def export_header(path, directory, data):
    data["file"] = path.relative_to(directory).as_posix() if directory else path.name
    folder = (directory or path.parent) / "plots"
    folder.mkdir(exist_ok=True)
    output = folder / (path.name + ".json")
    line = json.dumps(data, ensure_ascii=False, allow_nan=False)
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=folder,
                                     delete=False) as stream:
        tmp = Path(stream.name)
        try:
            stream.write(line + "\n")
            stream.close()
            tmp.chmod(0o644)
            tmp.replace(output)
        finally:
            if tmp.exists():
                tmp.unlink()
    print(line)


def main():
    os.umask(0o022)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fits_file", nargs="?")
    add_observation_arguments(parser)
    parser.add_argument("--row", type=int, default=0, help="Zero-based integration row")
    args = parser.parse_args()
    if (args.fits_file is None) == (args.observation_id is None):
        parser.error("specify either fits_file or --observation-id")
    directory = None
    if args.observation_id is not None:
        directory = observation_directory(parser, args)
        paths = observation_files(parser, directory, "**/*.sdfits")
    else:
        paths = [Path(args.fits_file)]
    for path in paths:
        try:
            with fits.open(path, memmap=True) as hdus:
                export_header(path, directory, read_metadata(hdus, args.row))
        except (OSError, ValueError, KeyError, IndexError, TypeError) as exc:
            parser.error(f"{path}: {exc}")


if __name__ == "__main__":
    main()
