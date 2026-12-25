#!/usr/bin/env python3
"""Plot accumulated XX and YY power per Recorder SDFITS file."""

import argparse
import re
import os
import sys
from concurrent.futures import ProcessPoolExecutor
import json
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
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


def plot_spectrum(path, row, output, header_reader=None):
    with fits.open(path, memmap=True) as hdus:
        table = hdus["SINGLE DISH"]
        nchan, nsub, npol = (int(table.header[key]) for key in ("NCHAN", "NSUBBAND", "NPOL"))
        if nchan < 1 or nsub != 1 or npol < 2:
            raise ValueError("expected positive channel count and one subband with XX and YY products")
        count = len(table.data)
        if count == 0:
            raise ValueError("no integration rows")
        if row is not None and not 0 <= row < count:
            raise ValueError(f"integration row {row} is out of range")
        indices = range(count) if row is None else (row,)
        record = table.data[indices[0]]
        reference_pixel = float(record["CRPIX3"])
        reference_hz = float(record["CRVAL3"])
        step_hz = float(record["CDELT3"])
        if not np.all(np.isfinite([reference_pixel, reference_hz, step_hz])) or step_hz == 0:
            raise ValueError("invalid frequency coordinates")
        for key, reference in (("CRPIX3", reference_pixel), ("CRVAL3", reference_hz),
                               ("CDELT3", step_hz)):
            if row is None and np.any(table.data[key] != reference):
                raise ValueError(f"{key} changes between integration rows")
        power = np.zeros((nchan, 2), dtype=np.float64)
        # Sum contiguous rows in batches and bound temporary array size.
        values = table.data["DATA"]
        rows_per_batch = max(1, (8 * 1024 * 1024) // (nchan * npol * values.itemsize))
        first, end = indices[0], indices[-1] + 1
        for start in range(first, end, rows_per_batch):
            batch = values[start:min(start + rows_per_batch, end)]
            products = np.asarray(batch).reshape(len(batch), nchan, npol)
            power += products[:, :, :2].sum(axis=0, dtype=np.float64)
        frequency_mhz = (reference_hz + (np.arange(nchan) + 1 - reference_pixel) * step_hz) / 1e6

        output.parent.mkdir(parents=True, exist_ok=True)
        fig, ax = plt.subplots(figsize=(10, 4))
        try:
            ax.plot(frequency_mhz, power[:, 0], label="XX")
            ax.plot(frequency_mhz, power[:, 1], label="YY")
            ax.ticklabel_format(axis="x", style="plain", useOffset=False)
            ax.set(
                xlabel="Frequency (MHz)",
                ylabel="Power (a.u.)",
            )
            ax.set_axisbelow(True)
            ax.grid(True, which="major", axis="both", color="0.85", linewidth=0.7)
            ax.legend()
            fig.savefig(output, dpi=150, bbox_inches="tight")
        finally:
            plt.close(fig)
        if header_reader:
            return header_reader(hdus)


def render_spectrum(task):
    path, relative, row, output = task
    try:
        plot_spectrum(path, row, output)
    except (OSError, ValueError, KeyError, RuntimeError) as exc:
        raise ValueError(f"{path}: {exc}") from exc
    return relative.as_posix()


def main():
    os.umask(0o022)
    parser = argparse.ArgumentParser(description=__doc__)
    add_observation_arguments(parser)
    parser.add_argument("--row", type=int, help="Plot one zero-based row instead of summing all rows")
    args = parser.parse_args()
    if args.observation_id is None:
        parser.error("--observation-id is required")
    directory = observation_directory(parser, args)
    target = Path("spectrum_plots")
    if not os.access(directory, os.W_OK):
        target = Path("plots") / target
    tasks = []
    for path in observation_files(parser, directory, "**/*.sdfits"):
        relative = path.relative_to(directory)
        relative_output = relative.with_suffix(".png")
        if args.row is not None:
            relative_output = Path(f"row{args.row}") / relative_output
        relative_output = target / relative_output
        tasks.append((path, relative_output, args.row, directory / relative_output))
    plots = render_plots(parser, render_spectrum, tasks)
    print(json.dumps({"observation_id": args.observation_id, "plots": plots}, ensure_ascii=False))


if __name__ == "__main__":
    main()
