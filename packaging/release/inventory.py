#!/usr/bin/env python3
"""Assemble and verify the exact files handed to both release channels."""

import argparse
import hashlib
import json
import shutil
import sys
from pathlib import Path


def platform_inventory(version):
    artifacts = {}
    for cpu, native, deb, win in [('x86_64', 'x86_64', 'amd64', 'x64'),
                                   ('arm64', 'aarch64', 'arm64', 'arm64')]:
        artifacts[f'cirrus-linux-arch-{cpu}'] = {f'cirrus-{version}-1-{native}.pkg.tar.zst'}
        artifacts[f'cirrus-linux-debian-{cpu}'] = {f'cirrus_{version}_{deb}.deb'}
        artifacts[f'cirrus-linux-fedora-{cpu}'] = {f'cirrus-{version}-1.fc44.{native}.rpm'}
        artifacts[f'cirrus-windows-{cpu}'] = {f'Cirrus-{version}-windows-{win}-setup.exe'}
        artifacts[f'cirrus-macos-{cpu}'] = {f'Cirrus-{version}-macos-{cpu}.dmg'}
    return artifacts


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def files(directory, expected):
    actual = {path.name for path in directory.iterdir()}
    if actual != expected:
        raise SystemExit(f'{directory}: missing={expected - actual}, extra={actual - expected}')
    for name in sorted(expected):
        path = directory / name
        if path.is_symlink() or not path.is_file() or path.stat().st_size == 0:
            raise SystemExit(f'Invalid release asset: {path}')
        yield path


def assemble(artifacts, dist, inventory, source_artifact):
    actual = {path.name for path in artifacts.iterdir()}
    allowed = set(inventory) | ({source_artifact} if source_artifact else set())
    if actual != allowed:
        raise SystemExit(f'Unexpected artifact inventory: missing={allowed - actual}, '
                         f'extra={actual - allowed}')
    dist.mkdir()
    for artifact, names in inventory.items():
        directory = artifacts / artifact
        if directory.is_symlink() or not directory.is_dir():
            raise SystemExit(f'Invalid platform artifact directory: {directory}')
        for path in files(directory, names):
            shutil.copyfile(path, dist / path.name)


def verify_github_assets(dist, hashes, pages):
    if not isinstance(pages, list) or any(not isinstance(page, list) for page in pages):
        raise SystemExit('Invalid GitHub draft asset response')
    seen = set()
    for page in pages:
        for asset in page:
            name = asset.get('name') if isinstance(asset, dict) else None
            if not isinstance(name, str) or name not in hashes or name in seen:
                raise SystemExit(f'Unexpected or duplicate GitHub draft asset: {name!r}')
            if (asset.get('state') != 'uploaded' or
                    type(asset.get('size')) is not int or
                    asset['size'] != (dist / name).stat().st_size or
                    asset.get('digest') != f'sha256:{hashes[name]}'):
                raise SystemExit(f'Invalid GitHub draft asset state, size, or SHA-256: {name}')
            seen.add(name)
    if seen != hashes.keys():
        raise SystemExit(f'Missing GitHub draft assets: {sorted(hashes.keys() - seen)}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('version')
    parser.add_argument('commit')
    parser.add_argument('tag')
    parser.add_argument('dist', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--from-artifacts', type=Path)
    mode.add_argument('--github-assets', action='store_true',
                      help='verify paginated GitHub asset metadata from stdin')
    parser.add_argument('--source-artifact',
                        help='separate library-source artifact, not part of the binary release')
    args = parser.parse_args()
    inventory = platform_inventory(args.version)
    names = set().union(*inventory.values())
    if len(names) != sum(map(len, inventory.values())):
        raise SystemExit('Duplicate release asset name across platform artifacts')
    dist = args.dist
    metadata_path, checksums_path = dist / 'BUILD-METADATA.json', dist / 'SHA256SUMS.txt'
    if args.from_artifacts:
        assemble(args.from_artifacts, dist, inventory, args.source_artifact)
    else:
        list(files(dist, names | {metadata_path.name, checksums_path.name}))
    hashes = {name: digest(dist / name) for name in sorted(names)}
    metadata = {'schema': 1, 'version': args.version, 'tag': args.tag,
                'commit': args.commit, 'sha256': hashes}
    if args.from_artifacts:
        metadata_path.write_text(json.dumps(metadata, indent=2) + '\n', encoding='utf-8')
    elif json.loads(metadata_path.read_text(encoding='utf-8')) != metadata:
        raise SystemExit('Release inventory does not match the selected source and asset digests')
    hashes[metadata_path.name] = digest(metadata_path)
    checksums = ''.join(f'{value}  {name}\n' for name, value in sorted(hashes.items()))
    if args.from_artifacts:
        checksums_path.write_text(checksums, encoding='utf-8')
    elif checksums_path.read_text(encoding='utf-8') != checksums:
        raise SystemExit('SHA256SUMS.txt does not match the exact release assets')
    if args.github_assets:
        hashes[checksums_path.name] = digest(checksums_path)
        verify_github_assets(dist, hashes, json.load(sys.stdin))


if __name__ == '__main__':
    main()
