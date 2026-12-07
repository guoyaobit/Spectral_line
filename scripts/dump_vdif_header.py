#!/usr/bin/env python3
"""Print recorded VDIF frame headers as JSON lines."""

import argparse
from dataclasses import asdict
import json
from pathlib import Path

from plot_vdif_spectrum import VDIF_HEADER_BYTES, parse_vdif_header


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("--count", type=int, default=1)
    args = parser.parse_args()
    if args.count < 1:
        parser.error("--count must be positive")
    with args.file.open("rb") as stream:
        file_size = args.file.stat().st_size
        for index in range(args.count):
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
                parser.error(f"byte {offset}: {exc}")
            print(json.dumps({"offset_bytes": offset, **asdict(header)}))
            stream.seek(offset + header.frame_bytes)


if __name__ == "__main__":
    main()
