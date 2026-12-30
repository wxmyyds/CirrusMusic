# Pinned versions of what the packages bundle (packaging/README.md). Sourced by the
# build scripts and the workflows; bump a version together with its SHA-256.
QT_VERSION=6.11.2
FFMPEG_VERSION=9.0.2
FFMPEG_SHA256=8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e
FFMPEG_URL="https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz"
QTKEYCHAIN_VERSION=0.17.0
QTKEYCHAIN_SHA256=3b85c3929034b0a99da777130c34d99f006fcd3a9d56564159399a33fee0e504
QTKEYCHAIN_URL="https://github.com/frankosterfeld/qtkeychain/archive/refs/tags/$QTKEYCHAIN_VERSION.tar.gz"

# CI and standalone DMG builds share these tools. They are not bundled with Cirrus.
CCACHE_VERSION=4.14.4
CCACHE_DARWIN_SHA256=de1429cbcd37d761c5b01153aa99f6f7df7b9a6796d0bd6661bea72782954c72
CCACHE_DARWIN_URL="https://github.com/ccache/ccache/releases/download/v$CCACHE_VERSION/ccache-$CCACHE_VERSION-darwin.tar.gz"

# fetch <url> <sha256> <file>: download and check.
fetch() {
    curl -fsSL --retry 3 -o "$3" "$1"
    if [[ $(uname -s) == Darwin ]]; then
        # Native macOS has shasum; installing GNU coreutils can build OpenSSL from source.
        printf '%s  %s\n' "$2" "$3" | /usr/bin/shasum -a 256 -c -
    else
        printf '%s  %s\n' "$2" "$3" | sha256sum -c --quiet -
    fi
}
