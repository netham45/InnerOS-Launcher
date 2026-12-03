#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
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
PY
)
[[ ${#settings[@]} == 8 ]]
image=${settings[0]}
label="org.inneros.launcher.environment"
if [[ $(podman image inspect "$image" --format '{{index .Labels "org.inneros.launcher.environment"}}' 2>/dev/null || true) != "${settings[3]}" ]]; then
    install -d -m 1777 "$scratch/image-build"
    podman build --network=host --volume "$scratch/image-build:/tmp" --build-arg "BASE_IMAGE=${settings[1]}" \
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
        curl --fail --show-error --silent --location --proto '=https' --proto-redir '=https' \
            "${settings[6]}" -o "$stage/sdk.zip"
        printf '%s  %s\n' "${settings[7]}" "$stage/sdk.zip" | sha256sum --check --status
        unzip -q "$stage/sdk.zip" -d "$stage"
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
