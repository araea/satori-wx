#!/data/data/com.termux/files/usr/bin/bash
# Host-independent WX checks. Runtime kernel probes are kept separate from the source tree.
set -euo pipefail
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
R=${SATORI_WX_ROOT:-$SCRIPT_DIR}
python3 "$R/contracts/satori-link/v1/validate.py" --all-repos
python3 "$R/contracts/satori-link/v1/smoke.py" >/dev/null
if [[ "${SATORI_WX_SKIP_BUILD:-0}" != 1 ]]; then
    "$R/build.sh"
fi
echo "satori-wx smoke and build checks passed"
