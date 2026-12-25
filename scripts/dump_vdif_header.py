#!/usr/bin/env python3
"""Write one .vdif.json per volume and print one JSON line per file.

Frame stepping includes the 32-byte header in the length from Word 2.
Historical payload-only lengths would place the next read 32 bytes early.
"""

import argparse
import os
import re
import dataclasses
import struct
from dataclasses import asdict
import json
import tempfile
from pathlib import Path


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


VDIF_HEADER_BYTES = 32


@dataclasses.dataclass(frozen=True)
class VdifHeader:
    invalid: bool
    legacy: bool
    seconds_from_epoch: int
    reference_epoch: int
    frame_number: int
    version: int
    log2_channels: int
    frame_bytes: int
    station_id: int
    thread_id: int
    bits_per_sample: int
    complex_data: bool
    edv: int


def parse_vdif_header(data: bytes, legacy_7mm: bool = False) -> VdifHeader:
    if len(data) != VDIF_HEADER_BYTES:
        raise ValueError(
            f"VDIF header is {len(data)} bytes, expected {VDIF_HEADER_BYTES}"
        )
    words = struct.unpack("<8I", data)
    return VdifHeader(
        # Older 7mm writers marked padded 32-byte frames with bit 30.
        invalid=bool(words[0] & (0xc0000000 if legacy_7mm else 0x80000000)),
        legacy=not legacy_7mm and bool(words[0] & 0x40000000),
        seconds_from_epoch=words[0] & 0x3FFFFFFF,
        reference_epoch=(words[1] >> 24) & 0x3F,
        frame_number=words[1] & 0x00FFFFFF,
        version=(words[2] >> 29) & 0x7,
        log2_channels=(words[2] >> 24) & 0x1F,
        frame_bytes=(words[2] & 0x00FFFFFF) * 8,
        station_id=words[3] & 0xFFFF,
        thread_id=(words[3] >> 16) & 0x03FF,
        bits_per_sample=((words[3] >> 26) & 0x1F) + 1,
        complex_data=bool((words[3] >> 31) & 1),
        edv=(words[4] >> 24) & 0xFF,
    )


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
    parser.add_argument("file", type=Path, nargs="?")
    add_observation_arguments(parser)
    parser.add_argument("--count", type=int, default=1)
    parser.add_argument("--all-parts", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--legacy-7mm", action="store_true",
                        help="Read previous 7mm VDIF files with two's-complement I,Q and bit-30 padding flags")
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
            frames = read_headers(path, args.count, args.legacy_7mm)
            data = next(frames) if args.count == 1 else {"frames": list(frames)}
            export_header(path, directory, data)
        except (OSError, ValueError) as exc:
            parser.error(f"{path}: {exc}")


def read_headers(path, count, legacy_7mm=False):
    with path.open("rb") as stream:
        file_size = path.stat().st_size
        for index in range(count):
            offset = stream.tell()
            raw = stream.read(VDIF_HEADER_BYTES)
            if not raw and index:
                break
            try:
                header = parse_vdif_header(raw, legacy_7mm)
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
