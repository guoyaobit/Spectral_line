#!/usr/bin/env python3
"""Render one observation into plots/ and publish manifest.json last."""

import argparse
import json
import re
import tempfile
from pathlib import Path

from plot_baseband_result import render_baseband
from plot_continuum_time import plot_continuum
from plot_spectrum_result import observation_directory, plot_spectrum, render_plots


BAND = (r"(?P<low>-?\d+(?:\.\d+)?)-(?P<high>-?\d+(?:\.\d+)?)MHz_"
        r"(?P<subband>sb(?:[0-2]\d|3[01]))_(?P<beam>[AB])")
VDIF = re.compile(BAND + r"_?(?P<polarization>[XY])_(?:part)?0000")
SPECTRUM = re.compile(BAND + r"_(?P<window>w[0-3])")


def describe(path):
    if path.suffix == ".fits":
        return "tp", {"type": 6, "mode": "continuum", "x_unit": "UTC",
                      "y_unit": "instrument units"}
    baseband = path.suffix == ".vdif"
    match = (VDIF if baseband else SPECTRUM).fullmatch(path.stem)
    if not match:
        raise ValueError(f"unrecognized result filename: {path}")
    fields = match.groupdict()
    low, high = fields.pop("low"), fields.pop("high")
    fields.update(start_mhz=float(low), end_mhz=float(high), x_unit="MHz")
    if baseband:
        fields.update(type=4, mode="baseband", volume="0000", frame_index=0,
                      frequency_reference="baseband center", y_unit="dBFS")
        stem = (f"{low}-{high}MHz_{fields['subband']}_{fields['beam']}_"
                f"{fields['polarization']}_0000")
    else:
        fields.update(type=5, mode="spectrum", polarizations=["XX", "YY"],
                      integration="sum_all_rows", y_unit="a.u.")
        stem = path.stem
    return stem, fields


def sources(directory):
    for path in sorted(directory.rglob("*.vdif")):
        if path.is_file() and path.stem.endswith(("_0000", "_part0000")):
            yield path
    yield from sorted(p for p in directory.rglob("*.sdfits") if p.is_file())
    tp = directory / "tp.fits"
    if tp.is_file():
        yield tp
    else:
        legacy = sorted(p for p in directory.glob("continuum_*.fits") if p.is_file())
        if len(legacy) > 1:
            raise ValueError("multiple legacy continuum files would produce tp.png")
        yield from legacy


def render(task):
    path, output, info = task
    if info["type"] == 4:
        render_baseband((path, Path(info["image"]), output))
    elif info["type"] == 5:
        plot_spectrum(path, None, output)
    else:
        plot_continuum(path, output)
    output.with_suffix(".json").write_text(
        json.dumps(info, ensure_ascii=False, allow_nan=False) + "\n", encoding="utf-8")
    return info["image"]


def generate(parser, directory, identifier):
    targets = {}
    for path in sources(directory):
        stem, info = describe(path)
        if stem in targets:
            raise ValueError(f"duplicate {stem}.png: {targets[stem][0]} and {path}")
        info.update(observation_id=identifier, source=path.relative_to(directory).as_posix(),
                    image=f"plots/{stem}.png")
        targets[stem] = (path, info)
    if not targets:
        raise ValueError(f"no VDIF volume 0000, SDFITS or continuum data in {directory}")

    output = directory / "plots"
    output.mkdir(exist_ok=True)
    # Keep the previous results intact if any worker fails to render.
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        stage = Path(tmp)
        tasks = [(path, stage / (stem + ".png"), info)
                 for stem, (path, info) in targets.items()]
        images = render_plots(parser, render, tasks)
        manifest = {"observation_id": identifier, "plots": images,
                    "metadata": [f"plots/{stem}.json" for stem in targets]}
        line = json.dumps(manifest, ensure_ascii=False)
        index = stage / "manifest.json"
        index.write_text(line + "\n", encoding="utf-8")
        for stem in targets:
            for suffix in (".png", ".json"):
                name = stem + suffix
                (stage / name).replace(output / name)
        index.replace(output / index.name)
    return line


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--observation-id", required=True)
    parser.add_argument("--storage-root", default="/data")
    args = parser.parse_args()
    directory = observation_directory(parser, args)
    try:
        print(generate(parser, directory, args.observation_id))
    except (OSError, ValueError, KeyError, RuntimeError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
