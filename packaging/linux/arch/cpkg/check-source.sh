#!/usr/bin/env bash
# Lock the external publisher before building. The install catalog lists published packages only.
set -euo pipefail
repository=${1:?missing arch-cloud-pkgs checkout}
if [[ ! -f $repository/.github/scripts/publish-oci-package.sh ]]; then
    echo '::error::Selected arch-cloud-pkgs source has no OCI publisher' >&2
    exit 1
fi
bash -n "$repository/.github/scripts/publish-oci-package.sh"
git -C "$repository" rev-parse --verify HEAD
