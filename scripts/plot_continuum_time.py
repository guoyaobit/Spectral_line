#!/usr/bin/env python3
"""Plot Recorder CONTINUUM FITS data against UTC time."""

import argparse
import os
import json
import re
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
from astropy.io import fits
from astropy.time import Time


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


def plot_continuum(fits_file, output_png, header_reader=None):
    with fits.open(fits_file) as hdus:
        rows = hdus["CONTINUUM"].data
        mjd = np.asarray(rows["TIME"])
        power = np.asarray(rows["DATA"])
        valid = np.isfinite(mjd) & np.isfinite(power)
        if not valid.any():
            raise ValueError("CONTINUUM table contains no finite samples")
        fig, ax = plt.subplots(figsize=(10, 4))
        times = Time(mjd[valid], format="mjd", scale="utc").plot_date
        ax.plot(times, power[valid], ".")
        ax.xaxis_date()
        ax.set(xlabel="Integration start (UTC)", ylabel="Accumulated total power (instrument units)")
        fig.autofmt_xdate()
        fig.savefig(output_png, dpi=150, bbox_inches="tight")
        plt.close(fig)
        if header_reader:
            return header_reader(hdus)


def main():
    os.umask(0o022)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fits_file", nargs="?")
    parser.add_argument("output_png", nargs="?")
    add_observation_arguments(parser)
    args = parser.parse_args()
    if args.observation_id is not None:
        if args.fits_file is not None:
            parser.error("file paths cannot be combined with --observation-id")
        directory = observation_directory(parser, args)
        fits_file = directory / "tp.fits"
        if not fits_file.is_file():
            candidates = observation_files(parser, directory, "continuum_*.fits")
            if len(candidates) != 1:
                parser.error("multiple legacy continuum FITS files; specify a FITS path")
            fits_file = candidates[0]
        output_png = fits_file.with_suffix(".png")
        if not os.access(directory, os.W_OK):
            output_png = directory / "plots" / "continuum_plots" / output_png.name
            output_png.parent.mkdir(parents=True, exist_ok=True)
    else:
        if args.fits_file is None or args.output_png is None:
            parser.error("specify FITS and PNG paths or --observation-id")
        fits_file, output_png = args.fits_file, args.output_png
    try:
        plot_continuum(fits_file, output_png)
    except ValueError as exc:
        parser.error(str(exc))
    plot_path = (output_png.relative_to(directory).as_posix()
                 if args.observation_id is not None else Path(output_png).as_posix())
    print(json.dumps({"observation_id": args.observation_id, "plots": [plot_path]}, ensure_ascii=False))


if __name__ == "__main__":
    main()
