#!/usr/bin/env bash
set -euo pipefail

case "${1:-}" in
    --help|-h) echo "Usage: bash deploy_local.sh [--skip-deps]"; exit 0 ;;
    --skip-deps|'') ;;
    *) echo "Usage: bash deploy_local.sh [--skip-deps]" >&2; exit 2 ;;
esac
if (( $# > 1 )); then echo "Too many arguments" >&2; exit 2; fi

config="$PWD/config.yaml"
if [[ ! -f $config || ! -r $config || ! -s $config ]]; then
    echo "Missing, unreadable or empty configuration: $config" >&2
    exit 1
fi
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
root=/opt/Spectral_line
unit=spectral-line.service
binary=7mm
monitor=spectral-line-monitor.service
export PATH="/usr/local/cuda/bin:$PATH"
admin=()
if (( EUID != 0 )); then admin=(sudo); fi

if [[ ${1:-} != --skip-deps ]]; then
    "${admin[@]}" apt-get update
    extra=()
    if ! pkg-config --exists libdpdk 2>/dev/null; then
        extra+=(libdpdk-dev)
    fi
    if ! command -v nvcc >/dev/null; then
        if apt-cache show cuda-toolkit >/dev/null 2>&1; then
            extra+=(cuda-toolkit)
        elif apt-cache show nvidia-cuda-toolkit >/dev/null 2>&1; then
            extra+=(nvidia-cuda-toolkit)
        else
            echo "No CUDA toolkit in configured APT sources. Enable a compatible CUDA repository and rerun." >&2
            exit 1
        fi
    fi
    "${admin[@]}" apt-get install -y --no-install-recommends --no-remove build-essential meson ninja-build pkg-config \
        libcfitsio-dev libspdlog-dev libfmt-dev libyaml-cpp-dev libzmq3-dev \
        libnuma-dev libpcap-dev libelf-dev python3-pyelftools rsync python3-venv "${extra[@]}"
fi
nvcc --version
nvcc --list-gpu-code | grep -Fx sm_86 >/dev/null || {
    echo "This build needs a CUDA toolkit supporting sm_86." >&2
    exit 1
}
pkg-config --print-errors --exists libdpdk

stage=$(mktemp -d /var/tmp/spectral-line.XXXXXXXX)
trap 'rm -rf -- "$stage"' EXIT
meson setup "$stage" "$PWD" --buildtype=release
ninja -C "$stage"
meson test -C "$stage" --print-errorlogs
test -x "$stage/$binary"
test -r vegas_SDFITS_template.txt
test -r "systemd/$unit"
test -r "systemd/$monitor"
test -r monitor/plot_monitor.py
test -r monitor/requirements.txt

# Render only the local unit. The Ansible service account is not required.
uid=$(id -u)
gid=$(id -g)
if (( EUID == 0 )) && [[ -n ${SUDO_USER:-} ]]; then
    uid=$(id -u -- "$SUDO_USER")
    gid=$(id -g -- "$SUDO_USER")
fi
sed -e "s/^User=spectral-line$/User=$uid/" \
    -e "s/^Group=spectral-line$/Group=$gid/" \
    -e "s/-o spectral-line -g spectral-line/-o $uid -g $gid/" \
    "systemd/$monitor" > "$stage/$monitor"

state=$(systemctl show --property=LoadState --value "$unit")
case "$state" in
    loaded|not-found) ;;
    *) echo "Cannot deploy $unit with LoadState=$state" >&2; exit 1 ;;
esac

"${admin[@]}" install -d -m 0755 "$root" "$root/build" "$root/monitor"
if [[ ${1:-} != --skip-deps ]]; then
    "${admin[@]}" python3 -m venv "$root/.venv"
    "${admin[@]}" "$root/.venv/bin/python" -m pip install -r monitor/requirements.txt
fi
"$root/.venv/bin/python" monitor/plot_monitor.py --help >/dev/null
if [[ $state == loaded ]]; then
    "${admin[@]}" systemctl stop "$unit"
fi
echo "Using $config"
if ! "${admin[@]}" cmp -s "$config" "$root/config.yaml"; then
    "${admin[@]}" install -T --backup=numbered -m 0640 "$config" "$root/config.yaml"
fi
"${admin[@]}" install -m 0755 "$stage/$binary" "$root/build/$binary"
"${admin[@]}" install -m 0640 vegas_SDFITS_template.txt "$root/vegas_SDFITS_template.txt"
"${admin[@]}" install -m 0644 "systemd/$unit" "/etc/systemd/system/$unit"
"${admin[@]}" install -m 0644 monitor/plot_monitor.py monitor/requirements.txt "$root/monitor/"
"${admin[@]}" install -m 0644 "$stage/$monitor" "/etc/systemd/system/$monitor"
"${admin[@]}" systemctl daemon-reload
"${admin[@]}" systemctl enable "$monitor"
"${admin[@]}" systemctl restart "$monitor"
"${admin[@]}" systemctl is-active "$monitor"
echo "Check $root/config.yaml and data mounts before starting."
echo "sudo systemctl start $unit"
