#!/usr/bin/env python3
"""Plot the first recorded frame of each VDIF volume 0000 in an observation.

Current files use offset-binary I,Q. Use --legacy-7mm for two's-complement
I,Q and plot_old_vdif_spectrum.py for older payload-only Q,I recordings.
"""

import argparse
import re
from pathlib import Path
import os
import sys
from concurrent.futures import ProcessPoolExecutor
import dataclasses
import struct
import matplotlib
import numpy as np

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import json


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
    return paths


def render_plots(parser, render, tasks):
    available = (len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity")
                 else os.cpu_count() or 1)
    try:
        workers = min(available, len(tasks))
        if sys.platform == "win32":
            workers = min(workers, 61)
        if workers <= 1:
            return [render(task) for task in tasks]
        with ProcessPoolExecutor(max_workers=workers) as pool:
            return list(pool.map(render, tasks))
    except (OSError, ValueError, KeyError, RuntimeError) as exc:
        parser.error(str(exc))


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


def _decode_fields(values: np.ndarray, bits: int, legacy_7mm: bool) -> np.ndarray:
    midpoint = 1 << (bits - 1)
    if legacy_7mm:
        values = values ^ midpoint
    return values.astype(np.float32) - midpoint


def decode_complex_payload(payload: bytes, bits_per_sample: int,
                           legacy_7mm: bool = False) -> np.ndarray:
    """Decode packed I,Q components into complex64 samples."""
    packed = np.frombuffer(payload, dtype=np.uint8)
    if bits_per_sample == 8:
        if packed.size % 2:
            raise ValueError("8-bit complex payload has an odd byte count")
        components = _decode_fields(packed, 8, legacy_7mm).reshape(-1, 2)
        return (components[:, 0] + 1j * components[:, 1]).astype(np.complex64)

    if bits_per_sample == 4:
        i_values = _decode_fields(packed & 0x0F, 4, legacy_7mm)
        q_values = _decode_fields(packed >> 4, 4, legacy_7mm)
        return (i_values + 1j * q_values).astype(np.complex64)

    if bits_per_sample == 2:
        fields = np.empty(packed.size * 4, dtype=np.uint8)
        fields[0::4] = packed & 0x03
        fields[1::4] = (packed >> 2) & 0x03
        fields[2::4] = (packed >> 4) & 0x03
        fields[3::4] = packed >> 6
        components = _decode_fields(fields, 2, legacy_7mm).reshape(-1, 2)
        return (components[:, 0] + 1j * components[:, 1]).astype(np.complex64)

    raise ValueError(
        f"unsupported VDIF component width {bits_per_sample}; expected 8, 4, or 2"
    )


def plot_baseband(path, output, legacy_7mm=False):
    try:
        with path.open("rb") as stream:
            header = parse_vdif_header(stream.read(VDIF_HEADER_BYTES), legacy_7mm)
            bits = header.bits_per_sample
            if header.invalid or header.legacy or not header.complex_data or header.log2_channels:
                raise ValueError("expected a valid complex single-channel VDIF first frame")
            if bits not in (2, 4, 8):
                raise ValueError(f"unsupported component width: {bits}")
            payload_bytes = 4096 * bits // 4
            if header.frame_bytes != VDIF_HEADER_BYTES + payload_bytes:
                raise ValueError("expected a frame with 4096 complex samples")
            payload = stream.read(payload_bytes)
            if len(payload) != payload_bytes:
                raise ValueError("truncated first frame")
        samples = decode_complex_payload(payload, bits, legacy_7mm) / (1 << (bits - 1))
        window = np.hanning(4096).astype(np.float32)
        fft = np.fft.fftshift(np.fft.fft(samples * window))
        psd = np.abs(fft) ** 2 / (256e6 * np.sum(window * window))
        power_dbfs = 10 * np.log10(np.maximum(psd, np.finfo(float).tiny))
        power_dbfs += 10 * np.log10(256e6 / 4096)
        frequency = np.fft.fftshift(np.fft.fftfreq(4096, 1 / 256e6)) / 1e6
        output.parent.mkdir(parents=True, exist_ok=True)
        fig, ax = plt.subplots(figsize=(12, 6), constrained_layout=True)
        try:
            ax.plot(frequency, power_dbfs, linewidth=0.75)
            ax.set(xlabel="Frequency (MHz)", ylabel="Power (dBFS)",
                   title="VDIF first-frame spectrum")
            ax.ticklabel_format(axis="x", style="plain", useOffset=False)
            ax.set_axisbelow(True)
            ax.grid(True, which="major", axis="both", color="0.85", linewidth=0.7)
            ax.text(0.01, 0.02, f"{bits}-bit  thread {header.thread_id}",
                    transform=ax.transAxes, fontsize=9)
            fig.savefig(output, dpi=180)
        finally:
            plt.close(fig)
    except (OSError, ValueError) as exc:
        raise ValueError(f"{path}: {exc}") from exc
    return header


def render_baseband(task):
    path, relative, output, legacy_7mm = task
    plot_baseband(path, output, legacy_7mm)
    return relative.as_posix()


def main():
    os.umask(0o022)
    parser = argparse.ArgumentParser(description=__doc__)
    add_observation_arguments(parser)
    parser.add_argument("--legacy-7mm", action="store_true",
                        help="Read previous 7mm VDIF files with two's-complement I,Q and bit-30 padding flags")
    args = parser.parse_args()
    if args.observation_id is None:
        parser.error("--observation-id is required")
    directory = observation_directory(parser, args)
    target = directory if os.access(directory, os.W_OK) else directory / "plots"
    tasks = []
    for path in observation_files(parser, directory, "**/*.vdif"):
        if not path.stem.endswith(("_0000", "_part0000")):
            continue
        relative = path.relative_to(directory)
        output = target / "baseband_plots" / relative.with_suffix(".png")
        tasks.append((path, output.relative_to(directory), output, args.legacy_7mm))
    if not tasks:
        parser.error(f"no VDIF volume 0000 in {directory}")
    plots = render_plots(parser, render_baseband, tasks)
    print(json.dumps({"observation_id": args.observation_id, "plots": plots}, ensure_ascii=False))


if __name__ == "__main__":
    main()
