#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 3 ]]; then
  echo "Usage: bash $0 STORAGE_ROOT OBSERVATION_ID LABEL=USER@HOST:/scan/path [...]" >&2
  exit 2
fi

storage_root=$1
observation_id=$2
shift 2
if [[ "$storage_root" != /* || ! -d "$storage_root" ||
      ! "$observation_id" =~ ^[a-zA-Z0-9._-]{1,64}$ ||
      "$observation_id" == . || "$observation_id" == .. ]]; then
  echo "Expected an existing absolute storage directory and a valid observation ID" >&2
  exit 2
fi

declare -A source_hosts seen_paths
remote_pattern='^([a-zA-Z0-9_.-]+@)?[a-zA-Z0-9][a-zA-Z0-9_.-]*:/[^/].*$'
for entry in "$@"; do
  label=${entry%%=*}
  source=${entry#*=}
  if [[ "$entry" != *=* || ! "$label" =~ ^[a-zA-Z0-9_-]+$ ||
        ! "$source" =~ $remote_pattern ]]; then
    echo "Invalid source: $entry" >&2
    exit 2
  fi
  host=${source%%:*}
  if [[ ${source_hosts[$label]+exists} && "${source_hosts[$label]}" != "$host" ]]; then
    echo "Source label $label refers to multiple SSH endpoints" >&2
    exit 2
  fi
  source_hosts[$label]=$host
done

# Pull completed scans sequentially to avoid saturating the storage server.
status=0
filters=(--include='*/' --include='*.vdif' --exclude='*' --prune-empty-dirs)
for entry in "$@"; do
  label=${entry%%=*}
  source=${entry#*=}
  source="${source%/}/"
  destination="$storage_root/$observation_id/$label"
  if ! mkdir -p -- "$destination"; then
    status=1
    continue
  fi
  # Ignore timestamps during inventory so a completed retry also counts.
  if ! inventory=$(rsync -rnsI "${filters[@]}" --out-format='%i %n' \
      -- "$source" "$destination/"); then
    echo "Could not inventory source: $label" >&2
    status=1
    continue
  fi
  if ! grep -Eq '^>f' <<< "$inventory"; then
    echo "No VDIF files found: $label" >&2
    status=1
    continue
  fi
  conflict=false
  while IFS= read -r item; do
    [[ "$item" == '>f'* ]] || continue
    relative_path=${item#* }
    key="$label/$relative_path"
    if [[ ${seen_paths[$key]+exists} && "${seen_paths[$key]}" != "$source" ]]; then
      echo "Conflicting VDIF path for $label: $relative_path" >&2
      conflict=true
    fi
  done <<< "$inventory"
  if "$conflict"; then
    status=1
    continue
  fi
  while IFS= read -r item; do
    [[ "$item" == '>f'* ]] || continue
    key="$label/${item#* }"
    seen_paths[$key]=$source
  done <<< "$inventory"
  echo "Transferring $label to $destination"
  if ! rsync -rt -s --partial-dir=.rsync-partial --info=progress2 \
      "${filters[@]}" -- "$source" "$destination/"; then
    echo "Transfer failed: $label" >&2
    status=1
  fi
done
exit "$status"
