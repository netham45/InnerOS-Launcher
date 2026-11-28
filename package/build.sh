#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
for arg in "$@"; do
    if [[ $arg == --dry-run || $arg == --help || $arg == -h ]]; then
        exec python3 package/build.py "$@"
    fi
done
if [[ ${LKLFB_PS5_BUILD_ENV:-} != 1 ]]; then
    exec bash package/container.sh bash package/build.sh "$@"
fi
exec python3 package/build.py "$@"
