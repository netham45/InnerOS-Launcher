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
print(hashlib.sha256(b''.join(Path(path).read_bytes() for path in (
    'configs/env.lock.json', 'configs/Containerfile', 'configs/apt-packages.sh',
    'configs/packages.sh', 'package/container.sh'))).hexdigest())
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
apt_base="${image}:apt-plan"
apt_plan=${INNEROS_CI_APT_PLAN:-}
identity=${settings[3]}${apt_plan:+-$apt_plan}
fetch_pinned "$archives/${settings[8]}" "${settings[9]}" "${settings[10]}"
archive="$archives/${settings[4]}-${settings[5]}.zip"
fetch_pinned "$archive" "${settings[6]}" "${settings[7]}"
if [[ ${1:-} == --sources ]]; then exit 0; fi
if [[ ${1:-} == --apt-plan || $(podman image inspect "$image" --format '{{index .Labels "org.inneros.launcher.environment"}}' 2>/dev/null || true) != "$identity" ]]; then
    if [[ ${INNEROS_CI_IMAGE_HIT:-0} == 1 ]]; then
        echo 'Restored Launcher image has the wrong recipe identity' >&2
        exit 1
    fi
    install -d -m 1777 "$scratch/image-build"
    build=(--network=host --volume "$scratch/image-build:/tmp"
        --build-arg "BASE_IMAGE=${settings[1]}" --volume "$archives:/sources:ro"
        --build-arg "LLVM_KEY_FILE=${settings[8]}" --build-arg "LLVM_VERSION=${settings[2]}"
        -f configs/Containerfile)
    if [[ ${1:-} == --apt-plan ]]; then
        podman build "${build[@]}" --no-cache --target apt-plan --tag "$apt_base" configs >&2
        podman run --rm "$apt_base" sha256sum /etc/inneros-launcher-apt-plan | cut -d' ' -f1
        exit
    fi
    if [[ -n $apt_plan ]]; then build+=(--build-arg "APT_BASE=localhost/$apt_base"); fi
    podman build "${build[@]}" --squash-all --label "$label=$identity" --tag "$image" configs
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
        # The archive was checked against the pinned checksum above.
        unzip -q "$archive" -d "$stage"
        [[ -x $stage/${settings[4]}/bin/prospero-clang ]]
        printf '%s\n' "${settings[7]}" > "$stage/${settings[4]}/.inneros-sdk-sha256"
        mv -- "$stage/${settings[4]}" "$sdk"
    fi
) 9>build/sdk.lock

if [[ ${1:-} == --build ]]; then
    if [[ -n "$apt_plan" ]]; then
        actual=$(podman run --rm "$image" sha256sum /etc/inneros-launcher-apt-plan | cut -d' ' -f1)
        [[ "$actual" == "$apt_plan" ]] || { echo 'Launcher image apt identity mismatch' >&2; exit 1; }
    fi
    printf 'LAUNCHER_BUILD_IMAGE id=%s apt=%s\n' "$(podman image inspect "$image" --format '{{.Id}}')" "$apt_plan"
    exit
fi
extra=()
if [[ ${INNEROS_CI_CCACHE:-0} == 1 ]]; then
    dir="$root/build/ccache/ps5-cross"
    mkdir -p "$dir"
    extra+=(--volume "$dir:$dir" --env "CCACHE_DIR=$dir" --env CCACHE_COMPILERCHECK=content
        --env CCACHE_MAXSIZE=130M --env INNEROS_CI_CCACHE)
fi

exec podman run --rm --network=host --userns=keep-id --user "$(id -u):$(id -g)" \
    --volume "$root:$root:rw" --volume "$sdk:$sdk:ro" --volume "$scratch:/tmp" --workdir "$root" \
    --env TMPDIR --env TMP --env TEMP \
    --env "PS5_PAYLOAD_SDK=$sdk" --env "PS5_BUILD_JOBS=${PS5_BUILD_JOBS:-4}" \
    --env INNEROS_KERNEL_TOKEN --env INNEROS_CI_CROSS_READY "${extra[@]}" \
    "$image" "$@"
