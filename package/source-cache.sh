#!/usr/bin/env bash
# The SHA-256 in the checked-in pin is authoritative, even for restored caches.
fetch_pinned() (
    local archive=$1 url=$2 sha=$3 part status mirror
    mirror="https://github.com/netham45/InnerOS-Launcher/releases/download/deps-cache/${archive##*/}"
    if [[ ! -f $archive ]]; then
        mkdir -p -- "$(dirname -- "$archive")" || return
        part=$(mktemp "$archive.part.XXXXXX") || return
        trap 'rm -f -- "$part"' EXIT
        local -a args=(--fail --silent --show-error --location --proto '=https' --proto-redir '=https'
                       --connect-timeout 20 --max-time 120 --output "$part")
        if ! status=$(curl "${args[@]}" --write-out '%{http_code}' "$mirror"); then
            [[ $status == 404 ]] || return 1
            printf 'No mirror asset for %s; fetching %s\n' "${archive##*/}" "$url" >&2
            curl "${args[@]}" "$url" || return
        fi
    fi
    if ! printf '%s  %s\n' "$sha" "${part:-$archive}" | sha256sum --check --status; then
        printf 'SHA256 mismatch: %s (expected %s)\n' "$archive" "$sha" >&2
        return 1
    fi
    if [[ -n ${part:-} ]]; then mv -f -- "$part" "$archive"; fi
)

for_cross_sources() {
    local visit=$1 name archive url sha
    while read -r name archive url sha; do
        [[ -n $name && $name != \#* ]] || continue
        "$visit" "$name" "$archive" "$url" "$sha" || return
    done < "$root/configs/deps.lock"
}
