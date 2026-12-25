#!/usr/bin/env python3
"""Make one completed STORAGE observation readable without changing raw owners."""

import argparse
import os
from pathlib import Path
import pwd
import re
import stat


def repair(directory, manager):
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError("Expected a real observation directory")
    plots = directory / "plots"
    if plots.is_symlink():
        raise ValueError("Refusing symlinked plots directory")
    plots.mkdir(exist_ok=True)

    def fail(error):
        raise error

    for root, dirs, files, fd in os.fwalk(directory, onerror=fail):
        parts = Path(root).relative_to(directory).parts
        if not parts:
            dirs[:] = [name for name in dirs if name in
                       ("plots", "logs", "baseband_plots", "spectrum_plots")
                       or re.fullmatch(r"GPU[0-7]", name)]
        else:
            dirs[:] = [name for name in dirs if not name.startswith(".")]
        display = parts and parts[0] in ("plots", "baseband_plots", "spectrum_plots")
        if display:
            os.fchown(fd, manager.pw_uid, manager.pw_gid)
        os.fchmod(fd, 0o755)
        for name in files:
            if name.startswith("."):
                continue
            if display:
                allowed = name.endswith((".json", ".png", ".jpg"))
            elif parts and parts[0] == "logs":
                allowed = name in ("summary.json", "summary.txt", "errors.log") or re.fullmatch(
                    r"(GPU[0-7]|STORAGE)(\.[a-f0-9]{32})?\.log", name)
            else:
                allowed = name.endswith((".vdif", ".sdfits", ".fits", ".png"))
            if not allowed:
                continue
            info = os.stat(name, dir_fd=fd, follow_symlinks=False)
            if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                continue
            handle = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=fd)
            try:
                if not os.path.samestat(info, os.fstat(handle)):
                    raise ValueError("File changed during permission repair")
                if display or name.endswith(".png"):
                    os.fchown(handle, manager.pw_uid, manager.pw_gid)
                os.fchmod(handle, 0o644)
            finally:
                os.close(handle)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--observation-id", required=True)
    parser.add_argument("--storage-root", type=Path, default=Path("/data"))
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", args.observation_id) or args.observation_id in (".", ".."):
        parser.error("Invalid observation ID")
    try:
        repair(args.storage_root / args.observation_id, pwd.getpwnam("manager"))
    except (OSError, ValueError, KeyError) as exc:
        parser.error(str(exc))
