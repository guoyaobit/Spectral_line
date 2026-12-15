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
  read -r -p "Remove verified files and empty source directories? [Y/n]: " cleanup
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
      set -- "$@" "GPU$gpu=${BASEBAND_SSH_USER:-root}@192.168.101.$((20 + gpu)):${root%/}/$default_observation_id"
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

scan_dir="$storage_root/$observation_id"
mkdir -p -- "$scan_dir"
exec 9<"$scan_dir"
if ! flock -n 9; then
  echo "Cannot lock observation directory: $scan_dir" >&2
  exit 1
fi

work_dir=$(mktemp -d)
declare -a workers=() sources=() destinations=() manifests=()
cleanup() {
  if (( ${#workers[@]} )); then
    kill "${workers[@]}" 2>/dev/null || true
    wait || true
  fi
  rm -rf -- "$work_dir"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# Only transfer and remove files included in the initial inventory.
filters=(--include='*/' --include='*.vdif' --exclude='*')
declare -a directory_hosts=()
for entry in "$@"; do
  label=${entry%%=*}
  source=${entry#*=}
  source="${source%/}/"
  destination="$scan_dir/$label"
  inventory=$(LC_ALL=C rsync -rnsI --rsync-path='env LC_ALL=C rsync' \
      "${filters[@]}" --out-format='%i %l %n' -- "$source" "$work_dir/inventory/" \
      2>"$work_dir/inventory.err") || {
    rc=$?
    # Code 23 also covers permission and I/O failures. Only skip ENOENT
    # for the requested source directory, never a missing nested file.
    source_dir=${source#*:}
    if [[ $rc == 23 ]] && grep -Fq -- \
        "change_dir \"${source_dir%/}\" failed: No such file or directory (2)" \
        "$work_dir/inventory.err"; then
      echo "$label: source directory missing; skipping $source"
      continue
    fi
    cat "$work_dir/inventory.err" >&2
    echo "Could not inventory source: $source" >&2
    exit 1
  }
  cat "$work_dir/inventory.err" >&2
  source_dir=${source#*:}
  directory_list="$work_dir/dirs-${#directory_hosts[@]}"
  directory_hosts+=("${source%%:*}")
  printf '%s\0' "${source_dir%/}" > "$directory_list"
  count=0
  base=${#manifests[@]}
  while IFS= read -r item; do
    [[ "$item" == '>f'* || "$item" == 'cd'* ]] || continue
    fields=${item#* }
    size=${fields%% *}
    relative_path=${fields#* }
    [[ "$relative_path" != ./ ]] || continue
    # Reject escaped names instead of interpreting rsync display escapes as paths.
    if [[ "$relative_path" == *\\* || "$relative_path" == /* ||
          "/$relative_path/" == */../* ]]; then
      echo "Unsupported VDIF path: $relative_path" >&2
      exit 1
    fi
    if [[ "$item" == 'cd'* ]]; then
      mkdir -p -- "$destination/$relative_path"
      printf '%s\0' "$source_dir${relative_path%/}" >> "$directory_list"
      continue
    fi
    [[ "$relative_path" == *.vdif ]] || exit 1
    if [[ "$size" == 0 && -s "$destination/$relative_path" ]]; then
      echo "Refusing to replace nonempty file with empty source: $destination/$relative_path" >&2
      exit 1
    fi
    key="$label/$relative_path"
    if [[ ${seen_paths[$key]+exists} ]]; then
      echo "Conflicting VDIF path for $label: $relative_path" >&2
      exit 1
    fi
    seen_paths[$key]=1
    lane=$((base + count % 2))
    if (( count < 2 )); then
      manifests+=("$work_dir/$lane")
      sources+=("$source")
      destinations+=("$destination")
    fi
    printf '%s\0' "$relative_path" >> "${manifests[lane]}"
    count=$((count + 1))
  done <<< "$inventory"
  if (( count > 0 )); then
    mkdir -p -- "$destination"
  fi
  echo "$label: $count VDIF files from $source"
done
if (( ${#directory_hosts[@]} == 0 )); then
  echo "No source directories found for observation $observation_id" >&2
  exit 1
fi

wait_for_workers() {
  local pid failed=0
  for pid in "${workers[@]}"; do
    if ! wait "$pid"; then
      failed=1
    fi
  done
  workers=()
  return "$failed"
}

transfer_files() {
  local i label
  local -a options=()
  if "$remove_source"; then
    # Compare existing files by content before allowing rsync to unlink them.
    options=(--checksum --remove-source-files)
  fi
  for i in "${!manifests[@]}"; do
    label=${destinations[i]##*/}
    echo "Transfer $label: ${sources[i]} -> ${destinations[i]}"
    rsync -ts --from0 --files-from="${manifests[i]}" \
      --partial-dir=.rsync-partial --out-format="Transfer $label: %n %b bytes" \
      "${options[@]}" -- "${sources[i]}" "${destinations[i]}/" &
    workers+=("$!")
    if (( ${#workers[@]} == 12 )); then
      wait_for_workers || return 1
    fi
  done
  wait_for_workers
}

if ! transfer_files; then
  echo "Transfer incomplete; check remaining files and retry" >&2
  exit 1
fi
if "$remove_source"; then
  # Send only inventoried paths, children first. rmdir leaves other files intact.
  read -r -a remote_shell <<< "${RSYNC_RSH:-ssh}"
  for i in "${!directory_hosts[@]}"; do
    LC_ALL=C sort -zru "$work_dir/dirs-$i" |
      "${remote_shell[@]}" "${directory_hosts[i]}" \
        'xargs -0 -r rmdir --ignore-fail-on-non-empty --'
  done
fi
echo "Collection complete: $scan_dir"
