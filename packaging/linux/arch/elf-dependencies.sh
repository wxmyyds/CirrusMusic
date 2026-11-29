#!/usr/bin/env bash
# Shared by the makepkg package() step and the audit of the final archive.
set -euo pipefail
export LC_ALL=C

binary=${1:?missing Cirrus ELF path}
header=$(readelf -hW "$binary")
[[ $header == *ELF64* ]]
needed=$(readelf -dW "$binary")
versions=$(readelf -VW "$binary")

# Both Arch and Arch Linux ARM ffmpeg advertise the classic makepkg
# libname.so=SONAME-suffix-ELF-class provides, not necessarily lib:SONAME.
deps=()
for component in avformat avcodec avutil swresample; do
    soname=$(awk -F '[][]' -v prefix="lib$component.so." \
        '/\(NEEDED\)/ && index($2, prefix) == 1 {print $2}' <<< "$needed")
    suffix=${soname#"lib$component.so."}
    if [[ ! $suffix =~ ^[0-9]+([.][0-9]+)*$ ]] ||
        [[ $(pacman -Qoq -- "$(realpath -e "/usr/lib/$soname")") != ffmpeg ]]; then
        printf 'Expected one system FFmpeg SONAME for %s (found %s)\n' "$component" "$soname" >&2
        exit 1
    fi
    deps+=("lib$component.so=$suffix-64")
done

# A Qt_6_PRIVATE_API symbol version alone cannot distinguish incompatible Qt
# releases. Use each actual provider's exact epoch/pkgver, omitting pkgrel
# (an Arch packaging revision). This also works for non-Wayland private imports.
private_qt=$(awk '/Version needs section/ {needs = 1}
    needs && /File:/ {for (i = 1; i < NF; i++) if ($i == "File:") soname = $(i+1)}
    needs && /Name: Qt_[0-9.]+_PRIVATE_API / {print soname}' <<< "$versions" | sort -u)
if ! grep -Fxq 'libQt6WaylandClient.so.6' <<< "$private_qt"; then
    printf '%s\n' 'Expected the native Arch build to link Qt Wayland private APIs.' >&2
    exit 1
fi
while IFS= read -r soname; do
    [[ $soname =~ ^libQt6[[:alnum:]_]+[.]so[.]6$ ]]
    owner=$(pacman -Qoq -- "$(realpath -e "/usr/lib/$soname")")
    [[ $owner =~ ^qt6-[a-z0-9-]+$ ]]
    installed=$(pacman -Q -- "$owner")
    version=${installed#"$owner "}
    [[ $version == *-* ]]
    deps+=("$owner=${version%-*}")
done <<< "$private_qt"

# Check libalpm can satisfy the exact constraints before writing the package.
if ! missing=$(pacman -T -- "${deps[@]}"); then
    printf 'Unsatisfied native ABI dependencies:\n%s\n' "$missing" >&2
    exit 1
fi
printf '%s\n' "${deps[@]}" | sort -u
