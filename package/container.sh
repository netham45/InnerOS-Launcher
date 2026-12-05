#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
# shellcheck source=package/source-cache.sh
source "$root/package/source-cache.sh"
archives="$root/build/ps5-sources"
prefetch_cross() { fetch_pinned "$archives/$2" "$3" "$4"; }
for_cross_sources prefetch_cross
scratch="$root/build/tmp"
mkdir -p "$scratch"
export TMPDIR="$scratch" TMP="$scratch" TEMP="$scratch" BUILDAH_TMPDIR="$scratch"
readarray -t settings < <(python3 - <<'PY'
from pathlib import Path
import hashlib, json
lock = Path('configs/env.lock.json')
config = json.loads(lock.read_bytes())
for key in ('image', 'base_image', 'llvm_version'):
    print(config[key])
print(hashlib.sha256(lock.read_bytes() + Path('configs/Containerfile').read_bytes()).hexdigest())
sdk = json.loads(Path('configs/sdk.lock.json').read_bytes())
for key in ('name', 'tag', 'url', 'sha256'):
    print(sdk[key])
for key in ('archive', 'url', 'sha256'):
    print(config['llvm_archive_key'][key])
PY
)
[[ ${#settings[@]} == 11 ]]
image=${settings[0]}
label="org.inneros.launcher.environment"
if [[ $(podman image inspect "$image" --format '{{index .Labels "org.inneros.launcher.environment"}}' 2>/dev/null || true) != "${settings[3]}" ]]; then
    fetch_pinned "$archives/${settings[8]}" "${settings[9]}" "${settings[10]}"
    install -d -m 1777 "$scratch/image-build"
    podman build --network=host --volume "$scratch/image-build:/tmp" --build-arg "BASE_IMAGE=${settings[1]}" \
        --volume "$archives:/sources:ro" --build-arg "LLVM_KEY_FILE=${settings[8]}" \
        --build-arg "LLVM_VERSION=${settings[2]}" --label "$label=${settings[3]}" --tag "$image" -f configs/Containerfile configs
fi

sdk=$(realpath -m "${PS5_PAYLOAD_SDK:-$root/build/sdk}")
(
    flock 9
    marker=$sdk/.inneros-sdk-sha256
    if [[ ! -f $marker && -f $sdk/.ps5wl-sdk-sha256 ]]; then marker=$sdk/.ps5wl-sdk-sha256; fi
    if [[ -d $sdk ]]; then
        [[ -x $sdk/bin/prospero-clang && -f $marker && $(<"$marker") == "${settings[7]}" ]] || {
            echo "Unrecognized PS5 SDK at $sdk" >&2; exit 1;
        }
    else
        [[ $sdk == "$root/build/sdk" ]] || { echo 'Specified SDK directory does not exist' >&2; exit 1; }
        stage=$(mktemp -d "$root/build/sdk.new.XXXXXX")
        trap 'rm -rf -- "$stage"' EXIT
        archive="$archives/${settings[4]}-${settings[5]}.zip"
        fetch_pinned "$archive" "${settings[6]}" "${settings[7]}"
        unzip -q "$archive" -d "$stage"
        [[ -x $stage/${settings[4]}/bin/prospero-clang ]]
        printf '%s\n' "${settings[7]}" > "$stage/${settings[4]}/.inneros-sdk-sha256"
        mv -- "$stage/${settings[4]}" "$sdk"
    fi
) 9>build/sdk.lock

exec podman run --rm --network=host --userns=keep-id --user "$(id -u):$(id -g)" \
    --volume "$root:$root:rw" --volume "$sdk:$sdk:ro" --volume "$scratch:/tmp" --workdir "$root" \
    --env TMPDIR --env TMP --env TEMP \
    --env "PS5_PAYLOAD_SDK=$sdk" --env "PS5_BUILD_JOBS=${PS5_BUILD_JOBS:-4}" \
    --env INNEROS_KERNEL_TOKEN \
    "$image" "$@"
