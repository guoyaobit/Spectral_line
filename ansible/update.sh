#!/usr/bin/env bash
set -euo pipefail

here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
inventory="${SPECTRAL_LINE_INVENTORY:-$here/inventory.yml}"
scope="${1:-all}"

usage() {
  echo "Usage: bash ansible/update.sh [all|compute|monitor|storage|recorder|tools]"
  echo "Use local sources. Updated receivers and Recorder stay stopped."
  echo "monitor restarts only the monitor. tools does not stop Recorder."
}

if (( $# > 1 )); then usage >&2; exit 2; fi
args=()
case "$scope" in
  all) ;;
  compute)  args+=(--skip-tags storage) ;;
  monitor)  args+=(--tags monitor) ;;
  storage)  args+=(--tags storage) ;;
  recorder) args+=(--tags recorder) ;;
  tools)    args+=(--tags storage_tools) ;;
  -h|--help) usage; exit 0 ;;
  *) usage >&2; exit 2 ;;
esac

if [[ ! -f "$inventory" ]]; then
  echo "Inventory not found: $inventory" >&2
  exit 1
fi

exec ansible-playbook -i "$inventory" "$here/deploy.yml" \
  --forks "${SPECTRAL_LINE_FORKS:-10}" -e spectral_line_update_only=true "${args[@]}"
