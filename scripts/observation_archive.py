#!/usr/bin/python3
"""Systemd observation markers and STORAGE-side journal collection."""
import argparse
import concurrent.futures
import datetime
import gzip
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

STATE = Path("/var/lib/spectral-line-archive")
LOCAL = Path("/var/log/spectral-line/observations")
COMPRESS_AFTER = 30 * 86400
EXPIRE_AFTER = 365 * 86400
LOCAL_LIMIT = 100 * 1000 ** 3
DATA = Path("/data")
CONFIG = Path("/etc/spectral-line-archive.json")
SCRIPT = "/usr/local/lib/spectral-line/observation_archive.py"
RUN = re.compile(r"[0-9a-f]{32}")
OBS = re.compile(r"[A-Za-z0-9_.-]{1,64}")
TOTAL = re.compile(r"\]\s+Total\s+(\d+)\s+(\d+)\s+([\d.]+|N/A)\s+(\d+)\s+(\d+)\s*$")
CLOSE = re.compile(r"Done\.\s+Wrote (\d+) data rows .*?in (\d+) files .*?status = (\d+)")
LEVEL = re.compile(r"\[(warning|error|critical)\]")


@contextmanager
def atomic(path):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False, mode="w+",
                                     encoding="utf-8", newline="\n") as stream:
        tmp = Path(stream.name)
        try:
            yield stream
            stream.flush()
            # Publish STORAGE results only. Local snapshots and markers stay private.
            if path.parent.name == "logs" and path.parent.parent.parent == DATA:
                os.fchmod(stream.fileno(), 0o644)
            os.fsync(stream.fileno())
            stream.close()
            os.replace(tmp, path)
        finally:
            stream.close()
            if tmp.exists():
                tmp.unlink()


def save(path, obj):
    with atomic(path) as out:
        json.dump(obj, out, indent=2, sort_keys=True)
        out.write("\n")


def valid_obs(obs):
    return isinstance(obs, str) and OBS.fullmatch(obs) and obs not in (".", "..")


def utc():
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def mark(action, role):
    run = os.environ["INVOCATION_ID"]
    if not RUN.fullmatch(run):
        raise ValueError("Invalid invocation ID")
    active = STATE / (run + ".active")
    if action == "start":
        import yaml
        # Keep leading zeros and the configuration in effect at service start.
        with open("config.yaml", encoding="utf-8") as source:
            cfg = yaml.load(source, Loader=yaml.BaseLoader)
        obs = cfg.get("Observation_ID")
        if not valid_obs(obs):
            return
        mode = "recorder" if role == "recorder" else cfg.get("observation_mode", "1")
        save(active, dict(obs=obs, run=run, mode=mode, start=utc()))
    elif active.exists():
        entry = json.loads(active.read_text())
        entry.update(end=utc(), result=os.environ.get("SERVICE_RESULT", "unknown"))
        save(STATE / (run + ".pending"), entry)
        active.unlink()


def command(address, args, **kwargs):
    if address:
        args = ["ssh", "-oBatchMode=yes", "-oStrictHostKeyChecking=yes",
                "-oConnectTimeout=5", "-oServerAliveInterval=10",
                "-oServerAliveCountMax=2", "root@" + address] + args
    return subprocess.run(args, check=True, timeout=kwargs.pop("timeout", 20), **kwargs)


def pending(address):
    data = command(address, ["/usr/bin/python3", SCRIPT, "pending"],
                   stdout=subprocess.PIPE).stdout
    return [json.loads(line) for line in data.splitlines()]


def local_path(item):
    obs, run = item["obs"], item["run"]
    if not valid_obs(obs) or not RUN.fullmatch(run) or LOCAL.is_symlink():
        raise ValueError("Invalid local log path")
    primary = LOCAL / (obs + ".log")
    alternate = LOCAL / (obs + "." + run + ".log")
    for path in (alternate, primary):
        for candidate in (path, path.with_suffix(".log.gz")):
            if candidate.exists() and has_run(candidate, run):
                return candidate
    if primary.exists() or primary.with_suffix(".log.gz").exists():
        if alternate.exists() or alternate.with_suffix(".log.gz").exists():
            raise ValueError("Conflicting local log")
        return alternate
    return primary


def snapshot(item, path, address=None):
    unit = "spectral-line-recorder.service" if item["mode"] == "recorder" else "spectral-line.service"
    with atomic(path) as out:
        out.write("--- {} invocation={} ---\n".format(unit, item["run"]))
        out.flush()
        if item.get("snapshot_ready"):
            args = ["/usr/bin/python3", SCRIPT, "read", item["run"]]
        else:
            args = ["journalctl", "-q", "--no-pager", "-o", "short-iso-precise",
                    "_SYSTEMD_UNIT=" + unit, "_SYSTEMD_INVOCATION_ID=" + item["run"]]
        command(address, args, stdout=out, timeout=600)
        out.seek(0)
        if not any("Observation_ID = " + item["obs"] + " (spectrum obs_id=" in line
                   for line in out):
            raise ValueError("Missing journal marker for " + item["obs"])


def maintain():
    # Only this timer writes local snapshots. Collection may acknowledge a run
    # during export. A pending snapshot is never eligible for deletion.
    now = time.time()
    retained = []
    failed = False
    for marker in STATE.iterdir():
        if marker.suffix not in (".pending", ".archived"):
            continue
        try:
            item = json.loads(marker.read_text())
            if item["run"] != marker.stem:
                raise ValueError("Mismatched invocation")
            path = local_path(item)
            if not path.exists():
                snapshot(item, path)
            if marker.suffix == ".pending":
                continue
            end = datetime.datetime.fromisoformat(item["end"]).timestamp()
            if now - end >= EXPIRE_AFTER:
                path.unlink()
                marker.unlink()
                continue
            if now - end >= COMPRESS_AFTER and path.suffix == ".log":
                subprocess.run(["gzip", "-3", "--", str(path)], check=True)
                path = path.with_suffix(".log.gz")
            retained.append((end, path, marker))
        except Exception as exc:
            if marker.exists():
                print(marker, exc, file=sys.stderr)
                failed = True

    total = sum(p.stat().st_size for p in LOCAL.iterdir()
                if not p.is_symlink() and p.is_file() and p.name.endswith((".log", ".log.gz")))
    for _, path, marker in sorted(retained):
        if total <= LOCAL_LIMIT:
            break
        size = path.stat().st_size
        path.unlink()
        marker.unlink()
        total -= size
    if total > LOCAL_LIMIT:
        print("Local observation logs exceed quota, unconfirmed logs retained", file=sys.stderr)
        failed = True
    return int(failed)


def fetch(host, address, item):
    obs, run = item["obs"], item["run"]
    if not valid_obs(obs) or not RUN.fullmatch(run):
        raise ValueError("Invalid observation marker")
    recorder = address is None
    if item["mode"] not in (("recorder",) if recorder else ("0", "1", "2")):
        raise ValueError("Invalid observation mode")
    directory = DATA / obs / "logs"
    if (DATA / obs).is_symlink() or directory.is_symlink():
        raise ValueError("Refusing symlinked observation or log directory")
    try:
        directory.parent.mkdir()
    except FileExistsError:
        pass
    else:
        directory.parent.chmod(0o755)
    directory.mkdir(exist_ok=True)
    directory.chmod(0o755)
    path = directory / (host + ".log")
    # Never overwrite a previous invocation or an unrelated manual export.
    alternate = directory / (host + "." + run + ".log")
    if alternate.exists() or (path.exists() and not has_run(path, run)):
        path = alternate
    if not path.exists():
        snapshot(item, path, address)
    if not has_run(path, run):
        raise ValueError("Conflicting log file")
    return dict(item, host=host, file=path.name)


def has_run(path, run):
    if path.is_symlink():
        raise ValueError("Refusing symlinked log")
    with (gzip.open(path, "rb") if path.suffix == ".gz" else path.open("rb")) as source:
        return source.readline(256).endswith((" invocation=" + run + " ---\n").encode())


def summarize(obs, entries, expected):
    directory = DATA / obs / "logs"
    target = directory / "summary.json"
    if target.is_symlink():
        raise ValueError("Refusing symlinked summary")
    runs = json.loads(target.read_text())["runs"] if target.exists() else {}
    for entry in entries:
        runs[entry["run"]] = entry
    incomplete = False
    error = warning = False
    lines = []
    with atomic(directory / "errors.log") as errors:
        for entry in sorted(runs.values(), key=lambda x: (x["host"], x["start"])):
            host = entry["host"]
            lines.append("=== {} {} {} ===".format(host, entry["run"], entry["result"]))
            error |= entry["result"] != "success"
            stats = dict(warnings=0, errors=0, files=0, rows=0)
            entry["stats"] = stats
            skip_marker = False
            path = directory / entry["file"]
            if (not re.fullmatch(r"(GPU[0-7]|STORAGE)(\.[a-f0-9]{32})?\.log", entry["file"])
                    or not has_run(path, entry["run"])):
                raise ValueError("Invalid archived log path")
            with path.open(encoding="utf-8", errors="replace") as source:
                for line in source:
                    if line.rstrip().endswith("[info] SKIPPED: no subbands enabled"):
                        skip_marker = True
                    level = LEVEL.search(line)
                    if level:
                        errors.write(host + " " + line)
                        stats["warnings" if level[1] == "warning" else "errors"] += 1
                    total = TOTAL.search(line)
                    close = CLOSE.search(line)
                    if total:
                        stats.update(received=int(total[1]), lost=int(total[2]),
                                     late_duplicate=int(total[4]), queue_full=int(total[5]))
                    if close:
                        stats["rows"] += int(close[1])
                        stats["files"] += int(close[2])
                        error |= int(close[3]) != 0
                    if total or close or "entries overwritten" in line:
                        lines.append(line.rstrip())
                    if "entries overwritten" in line:
                        incomplete = True
            warning |= stats["warnings"] > 0
            error |= stats["errors"] > 0
            entry["skipped"] = (host != "STORAGE" and skip_marker and
                                entry["result"] == "success" and not stats["errors"]
                                and "received" not in stats)
            if entry["skipped"]:
                lines.append(host + " SKIPPED")
            elif host != "STORAGE" and "received" not in stats:
                incomplete = True

    # Only active receivers require a Recorder. Never infer a skip from silence.
    modes = {r["mode"] for r in runs.values() if not r["skipped"] and r["mode"] != "recorder"}
    required = set(expected)
    if modes - {"0"}:
        required.add("STORAGE")
        if any(r["host"] == "STORAGE" and not r["stats"]["files"] for r in runs.values()):
            incomplete = True
    missing = sorted(required - {r["host"] for r in runs.values()})
    if incomplete or missing or len(modes) > 1:
        status = "INCOMPLETE"
    elif error:
        status = "ERROR"
    elif not modes and any(r["skipped"] for r in runs.values()):
        status = "SKIPPED"
    elif not modes:
        status = "INCOMPLETE"
    else:
        status = "WARNING" if warning else "OK"
    with atomic(directory / "summary.txt") as out:
        out.write("Observation_ID = {}\nStatus = {}\nMissing = {}\n".format(
            obs, status, ", ".join(missing) or "-"))
        out.write("\n".join(lines) + "\n")
    save(target, dict(observation_id=obs, status=status, missing=missing,
                      has_errors=error, runs=runs))


def collect_host(host, address):
    # Serialize repeated invocations on one host to protect its primary log.
    entries = []
    failed = False
    for item in pending(address):
        try:
            entries.append(fetch(host, address, item))
        except Exception as exc:
            print(host, item.get("run"), exc, file=sys.stderr)
            failed = True
    return entries, failed


def collect():
    nodes = json.loads(CONFIG.read_text())
    if not nodes or any(not re.fullmatch(r"GPU[0-7]", h) or
                        not re.fullmatch(r"[0-9.]+", ip) for h, ip in nodes.items()):
        raise ValueError("Invalid GPU inventory")
    sources = dict(nodes, STORAGE=None)
    batches = {}
    failed = False
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(sources)) as pool:
        polls = {pool.submit(collect_host, host, ip): host for host, ip in sources.items()}
        for poll in concurrent.futures.as_completed(polls):
            host = polls[poll]
            try:
                records, partial = poll.result()
                failed |= partial
                for entry in records:
                    batches.setdefault(entry["obs"], []).append(entry)
            except Exception as exc:
                print(host, exc, file=sys.stderr)
                failed = True
    for obs, entries in batches.items():
        try:
            summarize(obs, entries, nodes)
            for entry in entries:
                command(sources[entry["host"]], ["/usr/bin/python3", SCRIPT, "ack", entry["run"]])
            print("Archived", obs, len(entries), "runs")
        except Exception as exc:
            print(obs, exc, file=sys.stderr)
            failed = True
    return int(failed)


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=["start", "stop", "pending", "ack", "collect", "maintain", "read"])
    parser.add_argument("value", nargs="?")
    args = parser.parse_args()
    if args.action in ("start", "stop"):
        mark(args.action, args.value)
    elif args.action == "pending":
        for path in sorted(STATE.glob("*.pending")):
            item = json.loads(path.read_text())
            item["snapshot_ready"] = local_path(item).is_file()
            print(json.dumps(item))
    elif args.action == "maintain":
        return maintain()
    elif args.action in ("read", "ack"):
        if not RUN.fullmatch(args.value or ""):
            raise ValueError("Invalid invocation ID")
        marker = STATE / (args.value + ".pending")
        if args.action == "ack":
            marker.replace(marker.with_suffix(".archived"))
        else:
            with local_path(json.loads(marker.read_text())).open("rb") as src:
                src.readline()
                shutil.copyfileobj(src, sys.stdout.buffer, 1024 * 1024)
    else:
        return collect()


if __name__ == "__main__":
    sys.exit(main())
