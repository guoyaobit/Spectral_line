#!/usr/bin/env bash
set -euo pipefail
umask 077

usage() {
  echo "Usage: bash ansible/observation-logs.sh OBSERVATION_ID [--summary | --error | --save]"
}

if [[ ${1:-} == --help ]]; then usage; exit 0; fi
if (( $# < 1 || $# > 2 )); then usage >&2; exit 2; fi
obs=$1
if [[ ! $obs =~ ^[a-zA-Z0-9_.-]{1,64}$ || $obs == . || $obs == .. ]]; then
  echo "Invalid Observation_ID" >&2
  exit 2
fi
case ${2:-} in
  '') mode=all ;;
  --summary) mode=summary ;;
  --error) mode=error ;;
  --save) mode=save ;;
  *) usage >&2; exit 2 ;;
esac

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
inventory=${SPECTRAL_LINE_INVENTORY:-"$here/inventory.yml"}
[[ -f $inventory ]] || { echo "Inventory not found: $inventory" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
export SL_LOG_DIR="$work" SL_LOG_ID="$obs" SL_LOG_MODE="$mode"
rc=0
ansible-playbook -i "$inventory" --forks "${SPECTRAL_LINE_FORKS:-10}" \
  "$here/observation-logs.yml" > "$work/report" 2>&1 || rc=$?
shopt -s nullglob
files=("$work"/*.log)
if (( rc || ! ${#files[@]} )); then
  cat "$work/report" >&2
  (( ${#files[@]} )) || { echo "No matching logs for $obs" >&2; exit 1; }
fi

echo "Observation_ID = $obs"
if [[ $mode == save ]]; then
  mkdir -p logs
  dest="logs/$obs"
  mkdir "$dest" || { echo "Cannot create $dest. Existing exports are preserved." >&2; exit 1; }
  if (( rc )); then cp "$work/report" "$dest/query-report.txt"; fi
fi
for file in "${files[@]}"; do
  name=$(basename "$file" .log)
  if [[ $mode == save ]]; then
    cp "$file" "$dest/"
    {
      echo "===== $name ====="
      grep -E '^--- |SKIPPED: no subbands enabled|VDIF RX Statistics|Stream +Received|\] +(Total|[0-9]+) +[0-9]+ +[0-9]+ +([0-9.]+|N/A) +[0-9]+ +[0-9]+|Stream [0-9]+ summary |entries overwritten|Done\. +Wrote|\[(error|critical)\]' "$file" || true
    } >> "$dest/summary.txt"
  else
    echo "===== $name ====="
    cat "$file"
  fi
done
if [[ $mode == save ]]; then echo "Saved to $dest"; fi
exit "$rc"
