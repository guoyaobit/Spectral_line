#!/usr/bin/env python3
"""Plot the first recorded frame of each VDIF file in an observation."""

import argparse
import json

from observation_paths import add_observation_arguments, observation_directory, observation_files
from parallel_plots import render_plots
from plot_vdif_spectrum import calculate_spectrum, plot_spectrum


def render_baseband(task):
    path, relative, output = task
    try:
        # Recorder frames contain 4096 complex samples at all supported widths.
        spectrum = calculate_spectrum([path], nfft=4096, max_frames=1)
        output.parent.mkdir(parents=True, exist_ok=True)
        plot_spectrum(spectrum, output, None, "upper", "VDIF first-frame spectrum",
                      power_per_bin=True)
    except (OSError, ValueError) as exc:
        raise ValueError(f"{path}: {exc}") from exc
    return relative.as_posix()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_observation_arguments(parser)
    args = parser.parse_args()
    if args.observation_id is None:
        parser.error("--observation-id is required")
    directory = observation_directory(parser, args)
    tasks = []
    for path in observation_files(parser, directory, "**/*.vdif"):
        relative = path.relative_to(directory)
        output = directory / "baseband_plots" / relative.with_suffix(".png")
        tasks.append((path, output.relative_to(directory), output))
    plots = render_plots(parser, render_baseband, tasks)
    print(json.dumps({"observation_id": args.observation_id, "plots": plots}, ensure_ascii=False))


if __name__ == "__main__":
    main()
