#!/usr/bin/env bash
# Publish or replace the separate bundled-library source release.
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || { echo '该操作需要通过 GitHub Actions 执行。' >&2; exit 1; }
: "${GH_REPO:?}" "${GH_TOKEN:?}" "${VERSION:?}" "${SOURCE_COMMIT:?}" "${TAG:?}"
source_tag="$TAG-sources"
name="Cirrus-$VERSION-library-sources.tar.xz"
directory=${SOURCE_ARTIFACT_DIR:?missing source artifact directory}
asset="$directory/$name"

releases=$(gh api "repos/$GH_REPO/releases?per_page=100" --paginate --slurp)
release=$(jq -ce --arg tag "$source_tag" '
    [.[][] | select(.tag_name == $tag)] |
    if length > 1 then error("Multiple source releases for the tag") else .[0] // {} end
' <<<"$releases")

verify_asset() {
    local expected_digest=${1:-} expected_size=${2:-}
    gh api "repos/$GH_REPO/releases/tags/$source_tag" |
        python3 -c '
import json, sys
release = json.load(sys.stdin)
assets = release.get("assets")
if not isinstance(assets, list) or len(assets) != 1:
    raise SystemExit("The source release must contain exactly one asset")
asset = assets[0]
if asset.get("name") != sys.argv[1] or asset.get("state") != "uploaded":
    raise SystemExit("The source release asset is missing or incomplete")
if type(asset.get("size")) is not int or asset["size"] <= 0:
    raise SystemExit("The source release asset is empty")
if len(sys.argv) > 3 and sys.argv[2] and sys.argv[3]:
    if asset["size"] != int(sys.argv[3]) or asset.get("digest") != sys.argv[2]:
        raise SystemExit("The source release asset size or SHA-256 differs from the archive")
' "$name" "$expected_digest" "$expected_size"
}

if ! tag_sha=$(gh api "repos/$GH_REPO/git/ref/tags/$source_tag" --jq .object.sha 2>/dev/null); then
    tag_sha=''
fi
if [[ -n $tag_sha && $tag_sha != "$SOURCE_COMMIT" ]]; then
    echo "::error::Source release tag $source_tag does not point to the selected source commit" >&2
    exit 1
fi
if [[ ! -e $asset ]]; then
    [[ $release != '{}' ]] || {
        echo "::error::No source artifact and no existing $source_tag release" >&2
        exit 1
    }
    verify_asset
    echo "Source release $source_tag already contains $name; keeping its contents."
    exit 0
fi
[[ ! -L $asset && -f $asset && -s $asset ]] || { echo "::error::Invalid source archive: $asset" >&2; exit 1; }
digest="sha256:$(sha256sum < "$asset" | awk '{print $1}')"
size=$(wc -c < "$asset" | tr -d '[:space:]')

body=$(mktemp)
trap 'rm -f "$body"' EXIT
cat > "$body" <<EOF
Bundled third-party library sources for Cirrus $VERSION.

Source: \`$SOURCE_COMMIT\`

Archive: \`$name\` (SHA-256 \`${digest#sha256:}\`)

This is a separate, replaceable source archive for the bundled LGPL libraries
(FFmpeg, QtKeychain). It is not an application package and is not used by the
in-app update check. The archive may be replaced in place without changing the
binary release or its OCI image.
EOF

if [[ $release == '{}' ]]; then
    gh release create "$source_tag" --target "$SOURCE_COMMIT" --prerelease --latest=false \
        --title "Cirrus $VERSION library sources" --notes-file "$body" "$asset"
else
    id=$(jq -r .id <<<"$release")
    # Hide the release while replacing its only asset, so a failed replacement is
    # never exposed as a public release with missing or mixed contents.
    if [[ $(jq -r .draft <<<"$release") == false ]]; then
        gh release edit "$source_tag" --draft
    fi
    while IFS= read -r asset_id; do
        [[ -n $asset_id ]] && gh api --method DELETE "repos/$GH_REPO/releases/assets/$asset_id" --silent
    done < <(jq -r '.assets[]?.id' <<<"$release")
    gh release upload "$source_tag" "$asset"
    gh release edit "$source_tag" --title "Cirrus $VERSION library sources" \
        --notes-file "$body" --prerelease --latest=false --draft=false
fi

assert_tag() {
    local sha
    sha=$(gh api "repos/$GH_REPO/git/ref/tags/$source_tag" --jq .object.sha)
    [[ $sha == "$SOURCE_COMMIT" ]] || {
        echo "::error::Source release tag does not point to the selected source commit" >&2
        exit 1
    }
}
assert_tag
verify_asset "$digest" "$size"
echo "Published $name as $source_tag (SHA-256 ${digest#sha256:})"
