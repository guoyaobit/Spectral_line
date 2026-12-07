#!/usr/bin/env bash
set -euo pipefail

remove_source=true
default_observation_id=
source_roots=(/data)
if [[ $# -eq 0 ]]; then
  if [[ ! -t 0 ]]; then
    echo "Interactive mode requires a terminal; use arguments for unattended runs" >&2
    exit 2
  fi
  read -r -p "Observation ID: " default_observation_id
  if [[ ! "$default_observation_id" =~ ^[a-zA-Z0-9._-]{1,64}$ || "$default_observation_id" == . || "$default_observation_id" == .. ]]; then
    echo "Invalid observation ID" >&2
    exit 2
  fi
  read -r -p "Source root directories [/data] (space-separated): " roots
  read -r -a source_roots <<< "${roots:-/data}"
  if [[ ${#source_roots[@]} -eq 0 ]]; then
    source_roots=(/data)
  fi
  read -r -p "Remove verified source files after collection? [Y/n]: " cleanup
  case "$cleanup" in
    ""|y|Y) ;;
    n|N) remove_source=false ;;
    *) echo "Expected y or n" >&2; exit 2 ;;
  esac
fi
if [[ ${1:-} == --keep-source ]]; then
  remove_source=false
  shift
elif [[ ${1:-} == --remove-source ]]; then
  shift
fi
if [[ ${1:-} == --observation-id ]]; then
  if [[ $# -ne 2 || -z "$2" ]]; then
    echo "Usage: bash $0 [--keep-source] --observation-id OBSERVATION_ID" >&2
    exit 2
  fi
  default_observation_id=$2
  export RSYNC_RSH="${RSYNC_RSH:-ssh -o BatchMode=yes -b 192.168.101.11}"
fi
if [[ -n "$default_observation_id" ]]; then
  export RSYNC_RSH="${RSYNC_RSH:-ssh -b 192.168.101.11}"
  set -- /data "$default_observation_id"
  for (( gpu = 0; gpu < 6; ++gpu )); do
    for root in "${source_roots[@]}"; do
      if [[ "$root" != /* || "$root" == / ]]; then
        echo "Expected a source root such as /data or /data1" >&2
        exit 2
      fi
      set -- "$@" "GPU$gpu=${BASEBAND_SSH_USER:-manager}@192.168.101.$((20 + gpu)):${root%/}/$default_observation_id"
    done
  done
fi
if [[ $# -lt 3 ]]; then
  echo "Usage: bash $0 [--keep-source] STORAGE_ROOT OBSERVATION_ID LABEL=USER@HOST:/scan/path [...]" >&2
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

if "$remove_source" && [[ $status -eq 0 ]]; then
  for entry in "$@"; do
    label=${entry%%=*}
    source=${entry#*=}
    source="${source%/}/"
    destination="$storage_root/$observation_id/$label"
    echo "Verifying $label and removing transferred source files: $source"
    # Rsync removes each regular source file only after receiver confirmation.
    # Compare contents in this pass rather than trusting size and timestamp.
    if ! rsync -rtc -s --remove-source-files --partial-dir=.rsync-partial \
        "${filters[@]}" -- "$source" "$destination/"; then
      echo "Source cleanup incomplete: $source" >&2
      exit 1
    fi
  done
fi
exit "$status"
