#!/usr/bin/env python3
"""Plot Recorder CONTINUUM FITS data against UTC time."""

import argparse

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
from astropy.io import fits
from astropy.time import Time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fits_file")
    parser.add_argument("output_png")
    args = parser.parse_args()
    with fits.open(args.fits_file) as hdus:
        rows = hdus["CONTINUUM"].data
        mjd, power, state = (np.asarray(rows[key]) for key in ("TIME", "DATA", "CAL_ON"))
        valid = np.isfinite(mjd) & np.isfinite(power)
        if not valid.any():
            parser.error("CONTINUUM table contains no finite samples")
        fig, ax = plt.subplots(figsize=(10, 4))
        for value in np.unique(state[valid]):
            indices = np.flatnonzero(valid & (state == value))
            indices = indices[np.argsort(mjd[indices])]
            times = Time(mjd[indices], format="mjd", scale="utc").plot_date
            label = {0: "CAL OFF", 1: "CAL ON"}.get(value, f"CAL {value}")
            ax.plot(times, power[indices], ".", label=label)
        ax.xaxis_date()
        ax.set(xlabel="Integration start (UTC)", ylabel="Accumulated total power (instrument units)")
        ax.legend()
        fig.autofmt_xdate()
        fig.savefig(args.output_png, dpi=150, bbox_inches="tight")
        plt.close(fig)


if __name__ == "__main__":
    main()
