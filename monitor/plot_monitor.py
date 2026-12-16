#!/usr/bin/env python3
"""Continuously render diagnostics for all /dev/shm monitor streams."""

import argparse
from concurrent.futures import ProcessPoolExecutor, as_completed
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import time

import matplotlib

matplotlib.use("Agg")

import matplotlib.pyplot as plt
import numpy as np
from PIL import Image


try:
    THUMBNAIL_RESAMPLE = Image.Resampling.LANCZOS
except AttributeError:
    # Pillow before 9.1 exposes resampling filters directly on Image.
    try:
        THUMBNAIL_RESAMPLE = Image.LANCZOS
    except AttributeError:
        THUMBNAIL_RESAMPLE = Image.ANTIALIAS


MONITOR_DIR = Path("/dev/shm")
OUTPUT_DIR = MONITOR_DIR / "monitor_plots"
STREAM_PATTERN = "server_*_stream_*.bin"
HEADER_SIZE = 32
PAYLOAD_SIZE = 8192
SAMPLE_RATE = 256e6
POLL_INTERVAL_SECONDS = 1.0
DEFAULT_RENDER_INTERVAL_SECONDS = 2.0
HIGH_SIZE = (12, 4.5)
HIGH_DPI = 180
THUMBNAIL_PIXELS = (320, 120)
MAX_STREAMS = 16
DEFAULT_WORKERS = min(4, os.cpu_count() or 1)
IMAGE_KINDS = (
    ("adc", 1),
    ("histogram", 2),
    ("fft", 3),
)
HIGH_JPEG_QUALITY = 92
LOW_JPEG_QUALITY = 80
STREAM_NAME_RE = re.compile(r"^server_(\d+)_stream_(\d+)\.bin$")
STREAMS_PER_SUBBAND = 4
SUBBANDS_PER_SERVER = 4


def parse_args():
    parser = argparse.ArgumentParser(
        description="Continuously render all /dev/shm spectral monitor streams."
    )
    parser.add_argument(
        "--once",
        action="store_true",
        help="render the current stream snapshots once and exit",
    )
    return parser.parse_args()


def configured_workers():
    raw_value = os.environ.get("MONITOR_PLOT_WORKERS", str(DEFAULT_WORKERS))
    try:
        workers = int(raw_value)
    except ValueError as error:
        raise ValueError("MONITOR_PLOT_WORKERS must be an integer") from error
    if workers <= 0:
        raise ValueError("MONITOR_PLOT_WORKERS must be greater than zero")
    return min(workers, MAX_STREAMS)


def configured_render_interval():
    raw_value = os.environ.get(
        "MONITOR_PLOT_INTERVAL_SECONDS",
        str(DEFAULT_RENDER_INTERVAL_SECONDS),
    )
    try:
        interval = float(raw_value)
    except ValueError as error:
        raise ValueError(
            "MONITOR_PLOT_INTERVAL_SECONDS must be a number"
        ) from error
    if interval <= 0:
        raise ValueError(
            "MONITOR_PLOT_INTERVAL_SECONDS must be greater than zero"
        )
    return interval


def read_monitor_snapshot(filename, retries=5, retry_delay=0.01):
    expected_size = HEADER_SIZE + PAYLOAD_SIZE
    if filename.stat().st_size < expected_size:
        raise RuntimeError(
            "file is too short: expected at least %d bytes" % expected_size
        )

    snapshot = None
    for _attempt in range(retries):
        first = filename.read_bytes()[:expected_size]
        time.sleep(retry_delay)
        second = filename.read_bytes()[:expected_size]
        if len(first) == expected_size and first == second:
            snapshot = second
            break

    if snapshot is None:
        raise RuntimeError("frame changed while being read")
    if not any(snapshot[:HEADER_SIZE]):
        raise RuntimeError("stream has not received its first frame")

    digest = hashlib.blake2b(snapshot, digest_size=16).digest()
    return snapshot, digest


def decode_adc(snapshot):
    payload = snapshot[HEADER_SIZE:HEADER_SIZE + PAYLOAD_SIZE]
    adc = np.frombuffer(payload, dtype=np.uint8).astype(np.float32) - 128.0
    #adc = float(adc)-128
    return adc[1::2], adc[0::2]


def temporary_path(destination):
    return destination.with_name(
        ".%s.%d.tmp" % (destination.name, os.getpid())
    )


def decode_stream_identity(filename):
    match = STREAM_NAME_RE.fullmatch(filename.name)
    if match is None:
        raise ValueError("invalid monitor stream filename: %s" % filename.name)

    server_id = int(match.group(1))
    stream_id = int(match.group(2))
    if not 0 <= server_id <= 7:
        raise ValueError("server ID must be between 0 and 7: %s" % filename.name)
    if not 0 <= stream_id <= 15:
        raise ValueError("stream ID must be between 0 and 15: %s" % filename.name)

    return {
        # Monitor output uses one-based subband numbers: GPU0 starts at 1 and
        # GPU7 ends at 32. The processing protocol remains zero-based.
        # Four monitor streams represent A/B and X/Y for one subband.
        "subband": (
            server_id * SUBBANDS_PER_SERVER
            + stream_id // STREAMS_PER_SUBBAND
            + 1
        ),
        "beam": "A" if (stream_id // 2) % 2 == 0 else "B",
        "polarization": "X" if stream_id % 2 == 0 else "Y",
    }


def plot_title(identity, kind):
    return "Subband %d · Beam %s · Pol %s · %s" % (
        identity["subband"],
        identity["beam"],
        identity["polarization"],
        kind,
    )


def image_filename(identity, type_id, quality):
    if not 1 <= identity["subband"] <= 32:
        raise ValueError("subband ID must be between 1 and 32")
    if identity["beam"] not in ("A", "B"):
        raise ValueError("beam must be A or B")
    if identity["polarization"] not in ("X", "Y"):
        raise ValueError("polarization must be X or Y")
    if type_id not in (1, 2, 3):
        raise ValueError("image type must be 1, 2, or 3")
    if quality not in ("hq", "lq"):
        raise ValueError("image quality must be hq or lq")
    return "%d_%s_%s_%d_%s.jpg" % (
        identity["subband"],
        identity["beam"],
        identity["polarization"],
        type_id,
        quality,
    )


def save_versions(figure, output_dir, identity, type_id):
    output_dir.mkdir(parents=True, exist_ok=True)

    high_path = output_dir / image_filename(identity, type_id, "hq")
    thumbnail_path = output_dir / image_filename(identity, type_id, "lq")
    high_temporary = temporary_path(high_path)
    thumbnail_temporary = temporary_path(thumbnail_path)

    try:
        figure.savefig(
            high_temporary,
            format="jpeg",
            dpi=HIGH_DPI,
            bbox_inches="tight",
            facecolor="white",
            pil_kwargs={"quality": HIGH_JPEG_QUALITY},
        )
        with Image.open(high_temporary) as image:
            image.thumbnail(THUMBNAIL_PIXELS, THUMBNAIL_RESAMPLE)
            image.save(
                thumbnail_temporary,
                format="JPEG",
                quality=LOW_JPEG_QUALITY,
            )

        # Each file is always complete when it becomes visible to readers.
        high_temporary.replace(high_path)
        thumbnail_temporary.replace(thumbnail_path)
    finally:
        high_temporary.unlink(missing_ok=True)
        thumbnail_temporary.unlink(missing_ok=True)

    return high_path, thumbnail_path


I_COLOR = "#1264a3"
Q_COLOR = "#c45109"


def diagnostic_axes(identity, title, left, right, colors=(I_COLOR, Q_COLOR)):
    figure, axes = plt.subplots(figsize=HIGH_SIZE)
    figure.subplots_adjust(left=0.085, right=0.975, bottom=0.14, top=0.81)
    figure.suptitle(plot_title(identity, title), fontsize=14, weight="bold")
    for x, label, color in zip((0.27, 0.74), (left, right), colors):
        figure.text(x, 0.87, label, ha="center", color=color, fontsize=11)
    axes.set_axisbelow(True)
    axes.grid(alpha=0.25)
    return figure, axes


def render_adc(real, imag, output_dir, identity):
    def summary(name, samples):
        return "%s   Mean %+.2f    RMS %.2f    |Peak| %.0f" % (
            name, samples.mean(), np.sqrt(np.mean(samples ** 2)),
            np.max(np.abs(samples))
        )

    time_us = np.arange(real.size) / SAMPLE_RATE * 1e6
    figure, axes = diagnostic_axes(
        identity, "ADC Waveform", summary("I", real), summary("Q", imag)
    )
    try:
        axes.plot(time_us, real, linewidth=0.6, color=I_COLOR, alpha=0.8)
        axes.plot(time_us, imag, linewidth=0.6, color=Q_COLOR, alpha=0.7)
        axes.set_xlabel("Time (µs)")
        axes.set_ylabel("ADC counts")
        axes.set_xlim(0, real.size / SAMPLE_RATE * 1e6)
        axes.set_yticks([-128, -96, -64, -32, 0, 32, 64, 96, 127])
        axes.set_ylim(-128, 127)
        return save_versions(figure, output_dir, identity, 1)
    finally:
        plt.close(figure)


def render_fft(real, imag, output_dir, identity):
    # Unit-amplitude complex tone at a bin centre is 0 dBFS. Keep DC visible.
    signal = (real + 1j * imag) / 128.0
    spectrum = np.fft.fftshift(np.fft.fft(signal)) / signal.size
    power = np.abs(spectrum) ** 2
    power_db = 10.0 * np.log10(np.maximum(power, 1e-15))
    frequency_mhz = (
        np.fft.fftshift(np.fft.fftfreq(signal.size, d=1.0 / SAMPLE_RATE)) / 1e6
    )
    total = float(np.sum(power))
    if total > 0:
        peak = int(np.argmax(power))
        level = "Total power  %.2f dBFS" % (10.0 * np.log10(total))
        peak_label = "Peak  %.2f dBFS/bin at %+.4f MHz" % (
            power_db[peak], frequency_mhz[peak]
        )
    else:
        level, peak_label = "All samples zero", "No spectral peak"
    figure, axes = diagnostic_axes(
        identity, "FFT Spectrum", level, peak_label, (I_COLOR, I_COLOR)
    )
    try:
        axes.plot(frequency_mhz, power_db, linewidth=0.65, color=I_COLOR)
        axes.set_xlabel("Frequency offset (MHz)")
        axes.set_ylabel("Power (dBFS/bin)")
        half_band = SAMPLE_RATE / 2e6
        axes.set_xticks(np.linspace(-half_band, half_band, 9))
        axes.set_xlim(-half_band, half_band)
        axes.set_ylim(-110, 5)
        return save_versions(figure, output_dir, identity, 3)
    finally:
        plt.close(figure)


def render_histogram(real, imag, output_dir, identity):
    def distribution(name, samples):
        counts = np.bincount(samples.astype(np.int16) + 128, minlength=256)
        probability = counts * (100.0 / samples.size)
        # Rail occupancy includes valid extrema as well as clipped samples.
        label = "%s   Mean %+.2f    Std %.2f    Rails %.3f%%" % (
            name, samples.mean(), samples.std(), probability[0] + probability[-1]
        )
        return probability, label

    i_prob, i_label = distribution("I", real)
    q_prob, q_label = distribution("Q", imag)
    figure, axes = diagnostic_axes(identity, "ADC Distribution", i_label, q_label)
    try:
        edges = np.arange(-128.5, 128.5)
        for probability, color in ((i_prob, I_COLOR), (q_prob, Q_COLOR)):
            heights = np.append(probability, probability[-1])
            axes.fill_between(edges, heights, step="post", alpha=0.2, color=color)
            axes.step(edges, heights, where="post", linewidth=1, color=color)
        axes.set_xlabel("ADC counts")
        axes.set_ylabel("Probability (%)")
        axes.set_xticks([-128, -96, -64, -32, 0, 32, 64, 96, 127])
        axes.set_xlim(edges[0], edges[-1])
        axes.set_ylim(bottom=0)
        return save_versions(figure, output_dir, identity, 2)
    finally:
        plt.close(figure)


def render_stream(identity, snapshot, output_dir):
    real, imag = decode_adc(snapshot)
    
    saved = []
    saved.extend(render_adc(real, imag, output_dir, identity))
    saved.extend(render_histogram(real, imag, output_dir, identity))
    saved.extend(render_fft(real, imag, output_dir, identity))
    return saved


def manifest_entry(filename, digest, identity):
    images = {}
    for kind, type_id in IMAGE_KINDS:
        images[kind] = {
            "type_id": type_id,
            "thumbnail": image_filename(identity, type_id, "lq"),
            "high_resolution": image_filename(identity, type_id, "hq"),
        }
    return {
        "name": filename.stem,
        "source": filename.name,
        "subband": identity["subband"],
        "beam": identity["beam"],
        "polarization": identity["polarization"],
        "revision": digest.hex(),
        "updated_at": datetime.now(timezone.utc).isoformat(),
        "images": images,
    }


def remove_legacy_images():
    removed = 0
    for path in OUTPUT_DIR.glob("server_*_stream_*.png"):
        try:
            path.unlink(missing_ok=True)
            removed += 1
        except OSError as error:
            print(
                "Cannot remove legacy monitor image %s: %s" % (path, error),
                flush=True,
            )

    for directory_name in ("high_resolution", "thumbnails"):
        directory = OUTPUT_DIR / directory_name
        if not directory.is_dir():
            continue
        for pattern in ("*.png", "*.jpg"):
            for path in directory.glob(pattern):
                try:
                    path.unlink(missing_ok=True)
                    removed += 1
                except OSError as error:
                    print(
                        "Cannot remove legacy monitor image %s: %s"
                        % (path, error),
                        flush=True,
                    )
        try:
            directory.rmdir()
        except OSError:
            pass
    if removed:
        print("Removed %d legacy monitor image(s)." % removed, flush=True)


def publish_manifest(entries, render_interval):
    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    manifest = {
        "version": str(time.time_ns()),
        "generated_at": datetime.now(timezone.utc).isoformat(),
        "poll_interval_ms": int(POLL_INTERVAL_SECONDS * 1000),
        "render_interval_ms": int(render_interval * 1000),
        "streams": [entries[name] for name in sorted(entries)],
    }
    destination = OUTPUT_DIR / "manifest.json"
    temporary = temporary_path(destination)
    try:
        temporary.write_text(
            json.dumps(manifest, ensure_ascii=False, separators=(",", ":")),
            encoding="utf-8",
        )
        temporary.replace(destination)
        remove_legacy_images()
    finally:
        temporary.unlink(missing_ok=True)


def collect_updates(previous_digests, reported_errors, next_checks,
                    now, render_interval):
    updates = []
    stream_files = sorted(
        path for path in MONITOR_DIR.glob(STREAM_PATTERN) if path.is_file()
    )
    for filename in stream_files:
        if now < next_checks.get(filename, 0.0):
            continue
        next_checks[filename] = now + render_interval
        try:
            identity = decode_stream_identity(filename)
            snapshot, digest = read_monitor_snapshot(filename)
            if previous_digests.get(filename) != digest:
                updates.append((filename, snapshot, digest, identity))
            reported_errors.pop(filename, None)
        except (OSError, RuntimeError, ValueError) as error:
            message = str(error)
            if reported_errors.get(filename) != message:
                print("Skipped %s: %s" % (filename, message), flush=True)
                reported_errors[filename] = message
    return stream_files, updates


def run_monitor(render_once):
    digests = {}
    manifest_entries = {}
    reported_errors = {}
    next_checks = {}
    workers = configured_workers()
    render_interval = configured_render_interval()
    print(
        "Monitoring %s with %d rendering process(es), %.1f s refresh."
        % (MONITOR_DIR, workers, render_interval),
        flush=True,
    )

    with ProcessPoolExecutor(max_workers=workers) as executor:
        while True:
            cycle_started = time.monotonic()
            stream_files, updates = collect_updates(
                digests,
                reported_errors,
                next_checks,
                cycle_started,
                render_interval,
            )
            active_files = set(stream_files)
            removed = [path for path in digests if path not in active_files]
            for filename in removed:
                digests.pop(filename, None)
                manifest_entries.pop(filename.stem, None)
                next_checks.pop(filename, None)

            futures = {
                executor.submit(
                    render_stream, identity, snapshot, OUTPUT_DIR
                ): (filename, digest, identity)
                for filename, snapshot, digest, identity in updates
            }

            rendered = 0
            cycle_succeeded = True
            completed = []
            for future in as_completed(futures):
                filename, digest, identity = futures[future]
                try:
                    future.result()
                    completed.append((filename, digest, identity))
                    rendered += 1
                except Exception as error:
                    cycle_succeeded = False
                    print("Failed %s: %s" % (filename, error), flush=True)

            if cycle_succeeded:
                for filename, digest, identity in completed:
                    digests[filename] = digest
                    manifest_entries[filename.stem] = manifest_entry(
                        filename, digest, identity
                    )

            if cycle_succeeded and (
                rendered or removed or not (OUTPUT_DIR / "manifest.json").exists()
            ):
                publish_manifest(manifest_entries, render_interval)

            if render_once:
                if not stream_files:
                    raise RuntimeError(
                        "No monitor files matching %s in %s"
                        % (STREAM_PATTERN, MONITOR_DIR)
                    )
                if not cycle_succeeded or rendered == 0:
                    raise RuntimeError("One or more diagnostic renders failed")
                return

            elapsed = time.monotonic() - cycle_started
            time.sleep(max(0.0, POLL_INTERVAL_SECONDS - elapsed))


def main():
    args = parse_args()
    try:
        run_monitor(args.once)
    except KeyboardInterrupt:
        print("Monitoring stopped.", flush=True)


if __name__ == "__main__":
    main()
