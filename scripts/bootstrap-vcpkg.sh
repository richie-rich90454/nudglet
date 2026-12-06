#!/usr/bin/env bash

set -euo pipefail

repository_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
vcpkg_root="$repository_root/.tools/vcpkg"
baseline="d7174ea7ca8398c3aa270ce7d8e48470913fd71b"

if [[ ! -d "$vcpkg_root/.git" ]]; then
    if [[ -e "$vcpkg_root" ]]; then
        printf 'The local vcpkg path exists but is not a Git checkout: %s\n' "$vcpkg_root" >&2
        exit 1
    fi
    git clone --depth 1 --filter=blob:none --no-checkout https://github.com/microsoft/vcpkg.git "$vcpkg_root"
fi

git -C "$vcpkg_root" fetch --depth 1 origin "$baseline"
git -C "$vcpkg_root" checkout --detach "$baseline"
"$vcpkg_root/bootstrap-vcpkg.sh" -disableMetrics

printf 'Repository-local vcpkg is ready at %s\n' "$vcpkg_root"
