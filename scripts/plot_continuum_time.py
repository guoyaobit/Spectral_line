#!/usr/bin/env python3
"""Plot Recorder CONTINUUM FITS data against UTC time."""

import argparse

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
from astropy.io import fits
from astropy.time import Time
from observation_paths import add_observation_arguments, observation_directory, observation_files


def main():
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
        output_png = directory / "continuum.png"
    else:
        if args.fits_file is None or args.output_png is None:
            parser.error("specify FITS and PNG paths or --observation-id")
        fits_file, output_png = args.fits_file, args.output_png
    with fits.open(fits_file) as hdus:
        rows = hdus["CONTINUUM"].data
        mjd = np.asarray(rows["TIME"])
        power = np.asarray(rows["DATA"])
        valid = np.isfinite(mjd) & np.isfinite(power)
        if not valid.any():
            parser.error("CONTINUUM table contains no finite samples")
        fig, ax = plt.subplots(figsize=(10, 4))
        times = Time(mjd[valid], format="mjd", scale="utc").plot_date
        ax.plot(times, power[valid], ".")
        ax.xaxis_date()
        ax.set(xlabel="Integration start (UTC)", ylabel="Accumulated total power (instrument units)")
        fig.autofmt_xdate()
        fig.savefig(output_png, dpi=150, bbox_inches="tight")
        plt.close(fig)


if __name__ == "__main__":
    main()
