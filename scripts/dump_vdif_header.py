#!/usr/bin/env python3
"""Print recorded VDIF frame headers as JSON lines."""

import argparse
from dataclasses import asdict
import json
from pathlib import Path

from plot_vdif_spectrum import VDIF_HEADER_BYTES, parse_vdif_header
from observation_paths import add_observation_arguments, observation_directory, observation_files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path, nargs="?")
    add_observation_arguments(parser)
    parser.add_argument("--count", type=int, default=1)
    args = parser.parse_args()
    if args.count < 1:
        parser.error("--count must be positive")
    if (args.file is None) == (args.observation_id is None):
        parser.error("specify either file or --observation-id")
    directory = None
    if args.observation_id is not None:
        directory = observation_directory(parser, args)
        paths = observation_files(parser, directory, "**/*.vdif")
    else:
        paths = [args.file]
    for path in paths:
        try:
            for frame in read_headers(path, args.count):
                if directory is not None:
                    frame["file"] = path.relative_to(directory).as_posix()
                print(json.dumps(frame))
        except (OSError, ValueError) as exc:
            parser.error(f"{path}: {exc}")


def read_headers(path, count):
    with path.open("rb") as stream:
        file_size = path.stat().st_size
        for index in range(count):
            offset = stream.tell()
            raw = stream.read(VDIF_HEADER_BYTES)
            if not raw and index:
                break
            try:
                header = parse_vdif_header(raw)
                if header.legacy or header.frame_bytes < VDIF_HEADER_BYTES:
                    raise ValueError("unsupported VDIF frame layout")
                if offset + header.frame_bytes > file_size:
                    raise ValueError("truncated VDIF frame")
            except ValueError as exc:
                raise ValueError(f"byte {offset}: {exc}") from exc
            yield {"offset_bytes": offset, **asdict(header)}
            stream.seek(offset + header.frame_bytes)


if __name__ == "__main__":
    main()
