#!/usr/bin/env python3
"""Generate images and JSON in plots/ for one observation, using only VDIF volume 0000."""

import argparse
import os
import json
import re
import tempfile
from dataclasses import asdict
from pathlib import Path

from dump_continuum_header import read_metadata as continuum_header
from dump_sdfits_header import read_metadata as spectrum_header
from plot_baseband_result import plot_baseband
from plot_continuum_time import plot_continuum
from plot_spectrum_result import observation_directory, plot_spectrum, render_plots


BAND = (r"(?P<low>-?\d+(?:\.\d+)?)-(?P<high>-?\d+(?:\.\d+)?)MHz_"
        r"(?P<subband>sb(?:[0-2]\d|3[01]))_(?P<beam>[AB])")
VDIF = re.compile(BAND + r"_?(?P<polarization>[XY])_(?:part)?0000")
SPECTRUM = re.compile(BAND + r"_(?P<window>w[0-3])")


def describe(path):
    if path.suffix == ".fits":
        return {"type": 6, "mode": "continuum", "x_unit": "UTC",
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
    else:
        fields.update(type=5, mode="spectrum", polarizations=["XX", "YY"],
                      integration="sum_all_rows", y_unit="a.u.")
    return fields


def sources(directory):
    for path in sorted(directory.rglob("*.vdif")):
        if path.stem.endswith(("_0000", "_part0000")) and path.is_file():
            yield path
    yield from sorted(p for p in directory.rglob("*.sdfits") if p.is_file())
    tp = directory / "tp.fits"
    if tp.is_file():
        yield tp
    else:
        yield from sorted(p for p in directory.glob("continuum_*.fits") if p.is_file())


def write_json(path, data):
    line = json.dumps(data, ensure_ascii=False, allow_nan=False)
    path.write_text(line + "\n", encoding="utf-8")
    return line


def render(task):
    path, output, metadata_path, info, legacy_7mm = task
    if info["type"] == 4:
        header = {"offset_bytes": 0, **asdict(plot_baseband(path, output, legacy_7mm))}
    elif info["type"] == 5:
        header = plot_spectrum(path, None, output, spectrum_header)
    else:
        header = plot_continuum(path, output, continuum_header)
    header["file"] = info["source"]
    write_json(metadata_path, info)
    header_path = metadata_path.with_name(path.name + ".json")
    write_json(header_path, header)
    return {"source": info["source"], "image": info["image"],
            "header_file": f"plots/{header_path.name}"}


def generate(parser, directory, identifier, legacy_7mm=False):
    output = directory / "plots"
    output.mkdir(exist_ok=True)
    # Publish the manifest only after all images and JSON files are in place.
    with tempfile.TemporaryDirectory(dir=output) as staging:
        targets = {}
        for path in sources(directory):
            stem = path.stem
            if stem in targets:
                previous = targets[stem][0]
                name = path.name + ".json" if previous.name == path.name else stem + ".png"
                raise ValueError(f"duplicate {name}: {previous} and {path}")
            image = Path(staging) / f"{stem}.png"
            description = image.with_suffix(".json")
            info = describe(path)
            info.update(observation_id=identifier, source=path.relative_to(directory).as_posix(),
                        image=f"plots/{image.name}")
            targets[stem] = (path, image, description, info, legacy_7mm)
        if not targets:
            raise ValueError(f"no VDIF volume 0000, SDFITS or continuum data in {directory}")
        tasks = targets.values()
        manifest = {
            "observation_id": identifier,
            "results": render_plots(parser, render, tasks),
        }
        index = Path(staging) / "manifest.json"
        line = write_json(index, manifest)
        for path, image, description, _, _ in tasks:
            image.replace(output / image.name)
            description.replace(output / description.name)
            header_file = description.with_name(path.name + ".json")
            header_file.replace(output / header_file.name)
        index.replace(output / index.name)
    return line


def main():
    os.umask(0o022)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--observation-id", required=True)
    parser.add_argument("--storage-root", default="/data")
    parser.add_argument("--legacy-7mm", action="store_true",
                        help="Read previous 7mm VDIF files with two's-complement I,Q and bit-30 padding flags")
    args = parser.parse_args()
    directory = observation_directory(parser, args)
    try:
        print(generate(parser, directory, args.observation_id, args.legacy_7mm))
    except (OSError, ValueError, KeyError, RuntimeError, IndexError, TypeError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
