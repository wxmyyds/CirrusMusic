#!/usr/bin/env bash
# Fail before builds if the selected publisher or required Cirrus catalog entry is missing.
set -euo pipefail
repository=${1:?missing arch-cloud-pkgs checkout}
if [[ ! -f $repository/.github/scripts/publish-oci-package.sh ]]; then
    echo '::error::Selected arch-cloud-pkgs source has no OCI publisher' >&2
    exit 1
fi
if ! jq -e 'any(.packages[]; .name == "cirrus")' "$repository/cpkg/packages.json" >/dev/null; then
    echo '::error::Selected arch-cloud-pkgs source has no Cirrus catalog entry' >&2
    exit 1
fi
git -C "$repository" rev-parse --verify HEAD
