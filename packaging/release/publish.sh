#!/usr/bin/env bash
# Publish the cross-platform GitHub Release and pass its Arch assets to cpkg.
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || { echo '该操作需要通过 GitHub Actions 执行。' >&2; exit 1; }
root=$(cd "$(dirname "$0")/../.." && pwd)
mode=${1:?missing pinned cpkg checkout or --lookup}
: "${GH_REPO:?}" "${GH_TOKEN:?}" "${VERSION:?}" "${SOURCE_COMMIT:?}" "${TAG:?}"
cd "$root"

assert_tag() {
    git fetch --no-tags origin "refs/tags/$TAG"
    [[ $(git rev-parse 'FETCH_HEAD^{commit}') == "$SOURCE_COMMIT" ]] || {
        echo '::error::Release tag points to a different source commit'
        exit 1
    }
}

verify_files() {
    python3 packaging/release/inventory.py "$VERSION" "$SOURCE_COMMIT" "$TAG" "$1"
}

# A draft is durable, unlike Actions artifacts. Once complete it is the only
# authoritative copy for recovery, including after the Actions payload expires.
releases=$(gh api "repos/$GH_REPO/releases?per_page=100" --paginate --slurp)
release=$(jq -ce --arg tag "$TAG" '
    [.[][] | select(.tag_name == $tag)] |
    if length > 1 then error("Multiple releases for the tag") else .[0] // {} end
' <<<"$releases")
if [[ $mode == --lookup ]]; then
    jq -r 'has("id")' <<<"$release"
    exit 0
fi
repository=$mode
if [[ $release == '{}' ]]; then
    verify_files dist
    remote_tag=$(git ls-remote --refs origin "refs/tags/$TAG")
    if [[ -z $remote_tag ]]; then
        # Create the exact ref, without an update/force mode. A competing creation
        # fails this step instead of letting --target silently adopt a different SHA.
        gh api --method POST "repos/$GH_REPO/git/refs" \
            -f "ref=refs/tags/$TAG" -f "sha=$SOURCE_COMMIT" --silent
    fi
    assert_tag
    notes=$(mktemp)
    trap 'rm -f "$notes"' EXIT
    awk 'found {print} /^## / {found=1}' resources/CHANGELOG.md > "$notes"
    gh release create "$TAG" --verify-tag --draft \
        --title "Cirrus $VERSION" --notes-file "$notes" dist/*
    bundle=dist
else
    assert_tag
    bundle=$(mktemp -d)
    trap 'rm -rf "$bundle"' EXIT
    gh release download "$TAG" --pattern '*' --dir "$bundle"
    verify_files "$bundle"
    if [[ $(jq -r .draft <<<"$release") == false ]]; then
        echo 'Release is already public with the verified assets for this source.'
        exit 0
    fi
fi

# Verify the uploaded draft by its API asset inventory and SHA-256 before
# publishing OCI. Existing drafts are never silently replaced by rebuilt bytes.
id=$(gh release view "$TAG" --json databaseId --jq '.databaseId')
assets=$(gh api "repos/$GH_REPO/releases/$id/assets?per_page=100" --paginate --slurp)
jq -er '[.[][] | {name, digest, state, size}] | sort_by(.name) |
    if all(.[]; .state == "uploaded" and .size > 0 and
        (.digest | strings | test("^sha256:[0-9a-f]{64}$")))
    then .[] | "\(.digest | ltrimstr(\"sha256:\"))  \(.name)"
    else error("Invalid or incomplete GitHub draft assets") end' <<<"$assets" |
    LC_ALL=C sort -k2 | diff -u <(cd "$bundle" && LC_ALL=C sha256sum -- *) -

assert_tag
# Same exact, now durable assets are used for cpkg and GitHub.
GITHUB_TOKEN="$GH_TOKEN" bash packaging/linux/arch/cpkg/publish.sh "$repository" "$bundle" true
assert_tag
gh release edit "$TAG" --draft=false
assert_tag
