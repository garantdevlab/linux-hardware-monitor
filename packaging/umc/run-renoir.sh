#!/bin/bash
set -euo pipefail

cd -- "$(dirname -- "$0")"
sha256sum --strict -c SHA256SUMS
module=lhm_umc_renoir_probe.ko
module_sha=$(awk -v file="$module" '$2 == file { print $1 }' SHA256SUMS)
collector_sha=$(awk '$2 == "collect.py" { print $1 }' SHA256SUMS)
if [[ -z "${LHM_DEBUG_OUTPUT_DIR:-}" ]]; then
    documents=$(xdg-user-dir DOCUMENTS)
    LHM_DEBUG_OUTPUT_DIR="$documents/Linux Hardware Monitor"
fi
[[ "$LHM_DEBUG_OUTPUT_DIR" = /* ]] || { printf 'Set an absolute LHM_DEBUG_OUTPUT_DIR.\n' >&2; exit 2; }
mkdir -p -- "$LHM_DEBUG_OUTPUT_DIR"
log=$(mktemp --suffix=.log "$LHM_DEBUG_OUTPUT_DIR/lhm-renoir-umc-$(date +%Y%m%d-%H%M%S)-XXXXXX")
printf 'Журнал прогона в %s\n' "$log"
bash ./run-verified.sh "$PWD/$module" "$module_sha" "$PWD/collect.py" "$collector_sha" --renoir 2>&1 | tee -- "$log"
