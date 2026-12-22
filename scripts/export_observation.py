#!/usr/bin/env python3
"""Generate plots/ and json/ for one observation, using only VDIF volume 0000."""

import argparse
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
    path, output, metadata_path, info = task
    if info["type"] == 4:
        header = {"offset_bytes": 0, **asdict(plot_baseband(path, output))}
    elif info["type"] == 5:
        header = plot_spectrum(path, None, output, spectrum_header)
    else:
        header = plot_continuum(path, output, continuum_header)
    header["file"] = info["source"]
    write_json(metadata_path, info)
    header_path = metadata_path.with_name(path.name + ".json")
    write_json(header_path, header)
    return {"source": info["source"], "image": info["image"],
            "header_file": f"json/{header_path.name}"}


def generate(parser, directory, identifier):
    output = directory / "plots"
    metadata_dir = directory / "json"
    output.mkdir(exist_ok=True)
    metadata_dir.mkdir(exist_ok=True)
    # Stage each file on its destination filesystem and publish the manifest last.
    with tempfile.TemporaryDirectory(dir=output) as images, \
            tempfile.TemporaryDirectory(dir=metadata_dir) as metadata:
        targets = {}
        for path in sources(directory):
            stem = path.stem
            if stem in targets:
                previous = targets[stem][0]
                name = path.name + ".json" if previous.name == path.name else stem + ".png"
                raise ValueError(f"duplicate {name}: {previous} and {path}")
            image = Path(images) / f"{stem}.png"
            description = Path(metadata) / f"{stem}.json"
            info = describe(path)
            info.update(observation_id=identifier, source=path.relative_to(directory).as_posix(),
                        image=f"plots/{image.name}")
            targets[stem] = (path, image, description, info)
        if not targets:
            raise ValueError(f"no VDIF volume 0000, SDFITS or continuum data in {directory}")
        tasks = targets.values()
        manifest = {
            "observation_id": identifier,
            "results": render_plots(parser, render, tasks),
        }
        index = Path(metadata) / "manifest.json"
        line = write_json(index, manifest)
        for path, image, description, _ in tasks:
            image.replace(output / image.name)
            description.replace(metadata_dir / description.name)
            header_file = description.with_name(path.name + ".json")
            header_file.replace(metadata_dir / header_file.name)
        index.replace(metadata_dir / index.name)
    return line


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--observation-id", required=True)
    parser.add_argument("--storage-root", default="/data")
    args = parser.parse_args()
    directory = observation_directory(parser, args)
    try:
        print(generate(parser, directory, args.observation_id))
    except (OSError, ValueError, KeyError, RuntimeError, IndexError, TypeError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
