#!/usr/bin/env bash
# Apply shared application patches to a checkout, worktree or extracted source archive.
# Distro-specific patches belong to packaging/linux/<distribution>/patches/.
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || { echo '该操作需要通过 GitHub Actions 执行。' >&2; exit 1; }
(( $# == 1 )) || { echo 'usage: apply-patches.sh <source-root>' >&2; exit 2; }
source_root=$(cd "$1" && pwd)
packaging=$(cd "$(dirname "$0")" && pwd)
[[ -f "$source_root/ui/app/main.cpp" && -f "$source_root/CMakeLists.txt" ]]

# Arch extracts its archive inside the packaging checkout. Apply from the enclosing
# Git root with an explicit prefix, or Git would filter out the archive's paths.
if repository=$(git -C "$source_root" rev-parse --show-toplevel 2>/dev/null); then
    prefix=$(git -C "$source_root" rev-parse --show-prefix)
    apply=(git -C "$repository" apply)
    if [[ -n $prefix ]]; then
        apply+=(--directory="${prefix%/}")
    fi
else
    # A standalone archive has no enclosing repository; paths are relative to itself.
    apply=(git -C "$source_root" apply)
fi

patches=("$packaging/patches/0001-cirrus-curve-text.patch")
for patch in "${patches[@]}"; do
    printf 'Applying shared application patch: %s\nGit blob: ' "$patch" >&2
    git hash-object --no-filters "$patch" >&2
    "${apply[@]}" --check --whitespace=error-all "$patch" >&2
    "${apply[@]}" --whitespace=error-all "$patch" >&2
done
