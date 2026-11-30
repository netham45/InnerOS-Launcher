#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
mkdir -p build
readarray -t settings < <(python3 - <<'PY'
from pathlib import Path
import hashlib, json
lock = Path('configs/env.lock.json')
config = json.loads(lock.read_bytes())
for key in ('image', 'base_image', 'archive_date', 'llvm_version'):
    print(config[key])
print(hashlib.sha256(lock.read_bytes() + Path('configs/Containerfile').read_bytes()).hexdigest())
sdk = json.loads(Path('configs/sdk.lock.json').read_bytes())
for key in ('name', 'tag', 'url', 'sha256'):
    print(sdk[key])
PY
)
[[ ${#settings[@]} == 9 ]]
image=${settings[0]}
label="org.lklfb.ps5.environment"
[[ $(podman image inspect "$image" --format '{{index .Labels "org.lklfb.ps5.environment"}}' 2>/dev/null || true) == "${settings[4]}" ]] ||
    podman build --network=host --build-arg "BASE_IMAGE=${settings[1]}" --build-arg "ARCHIVE_DATE=${settings[2]}" \
        --build-arg "LLVM_VERSION=${settings[3]}" --label "$label=${settings[4]}" --tag "$image" -f configs/Containerfile configs

sdk=$(realpath -m "${PS5_PAYLOAD_SDK:-$root/build/sdk}")
(
    flock 9
    marker=$sdk/.inneros-sdk-sha256
    if [[ ! -f $marker && -f $sdk/.ps5wl-sdk-sha256 ]]; then marker=$sdk/.ps5wl-sdk-sha256; fi
    if [[ -d $sdk ]]; then
        [[ -x $sdk/bin/prospero-clang && -f $marker && $(<"$marker") == "${settings[8]}" ]] || {
            echo "Unrecognized PS5 SDK at $sdk" >&2; exit 1;
        }
    else
        [[ $sdk == "$root/build/sdk" ]] || { echo 'Specified SDK directory does not exist' >&2; exit 1; }
        stage=$(mktemp -d "$root/build/sdk.new.XXXXXX")
        trap 'rm -rf -- "$stage"' EXIT
        curl --fail --show-error --silent --location --proto '=https' --proto-redir '=https' \
            "${settings[7]}" -o "$stage/sdk.zip"
        printf '%s  %s\n' "${settings[8]}" "$stage/sdk.zip" | sha256sum --check --status
        unzip -q "$stage/sdk.zip" -d "$stage"
        [[ -x $stage/${settings[5]}/bin/prospero-clang ]]
        printf '%s\n' "${settings[8]}" > "$stage/${settings[5]}/.inneros-sdk-sha256"
        mv -- "$stage/${settings[5]}" "$sdk"
    fi
) 9>build/sdk.lock

if [[ ${INNEROS_PODMAN_SINGLE_UID:-0} == 1 ]]; then
    # With no subordinate IDs, root in the container maps to the calling user.
    user_args=(--user 0:0)
else
    user_args=(--userns=keep-id --user "$(id -u):$(id -g)")
fi
exec podman run --rm --network=host "${user_args[@]}" \
    --volume "$root:$root:rw" --volume "$sdk:$sdk:ro" --workdir "$root" \
    --env "PS5_PAYLOAD_SDK=$sdk" --env "PS5_BUILD_JOBS=${PS5_BUILD_JOBS:-4}" \
    --env INNEROS_KERNEL_TOKEN \
    "$image" "$@"
