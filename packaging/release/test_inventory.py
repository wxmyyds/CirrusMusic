"""Regression coverage for verifying the metadata returned after draft upload."""

import copy
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from inventory import platform_inventory


class GitHubDraftInventoryTest(unittest.TestCase):
    def run_inventory(self, *args, pages=None):
        result = subprocess.run(
            [sys.executable, '-B', str(Path(__file__).with_name('inventory.py')),
             '0.5.0', 'a' * 40, 'v0.5.0', str(self.dist), *args],
            input=None if pages is None else json.dumps(pages),
            capture_output=True, text=True, check=False,
        )
        return result

    def setUp(self):
        temporary = self.enterContext(tempfile.TemporaryDirectory())
        artifacts = Path(temporary) / 'artifacts'
        self.dist = Path(temporary) / 'dist'
        for group, names in platform_inventory('0.5.0').items():
            directory = artifacts / group
            directory.mkdir(parents=True)
            for name in names:
                (directory / name).write_bytes(name.encode())
        result = self.run_inventory('--from-artifacts', str(artifacts))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assets = []
        for path in sorted(self.dist.iterdir(), reverse=True):
            data = path.read_bytes()
            self.assets.append({'name': path.name, 'state': 'uploaded', 'size': len(data),
                                'digest': 'sha256:' + hashlib.sha256(data).hexdigest()})

    def test_accepts_complete_paginated_metadata_in_any_order(self):
        result = self.run_inventory('--github-assets', pages=[self.assets[4:], self.assets[:4]])
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_separates_the_library_source_artifact_from_the_binary_release(self):
        artifacts = Path(self.dist).parent / 'artifacts'
        source = artifacts / 'cirrus-library-sources'
        source.mkdir()
        (source / 'Cirrus-0.5.0-library-sources.tar.xz').write_bytes(b'x')
        # A fresh output directory must not receive the source archive unless declared.
        shutil.rmtree(self.dist)
        result = self.run_inventory('--from-artifacts', str(artifacts))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Unexpected artifact inventory', result.stderr)
        result = self.run_inventory('--from-artifacts', str(artifacts), '--source-artifact',
                                    'cirrus-library-sources')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn('Cirrus-0.5.0-library-sources.tar.xz',
                         {path.name for path in self.dist.iterdir()})

    def test_requires_both_native_macos_artifacts_before_release(self):
        artifacts = self.dist.parent / 'artifacts'
        shutil.rmtree(self.dist)
        for arch in ('arm64', 'x86_64'):
            with self.subTest(arch=arch):
                # The other Mac may already have uploaded its DMG when this job fails.
                name = f'cirrus-macos-{arch}'
                missing = artifacts / name
                self.assertTrue((missing / f'Cirrus-0.5.0-macos-{arch}.dmg').is_file())
                saved = missing.rename(artifacts.parent / name)
                try:
                    result = self.run_inventory('--from-artifacts', str(artifacts))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(f"missing={{'{name}'}}", result.stderr)
                    self.assertFalse(self.dist.exists())
                finally:
                    saved.rename(missing)

    def test_rejects_missing_extra_and_duplicate_assets(self):
        extra = {**self.assets[0], 'name': 'unexpected.zip'}
        for pages, message in [([self.assets[1:]], 'Missing GitHub draft assets'),
                               ([self.assets, [extra]], 'Unexpected or duplicate'),
                               ([self.assets, self.assets[:1]], 'Unexpected or duplicate')]:
            with self.subTest(message=message, pages=len(pages)):
                result = self.run_inventory('--github-assets', pages=pages)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)

    def test_requires_exact_digest_and_size_of_each_completed_upload(self):
        for field, value in [('digest', None), ('digest', 'sha256:' + '0' * 64),
                             ('state', 'starter'), ('size', 0), ('size', 999)]:
            with self.subTest(field=field, value=value):
                assets = copy.deepcopy(self.assets)
                # Include SHA256SUMS.txt itself, which is not in the local checksum list.
                asset = next(a for a in assets if a['name'] == 'SHA256SUMS.txt')
                asset[field] = value
                result = self.run_inventory('--github-assets', pages=[assets])
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('Invalid GitHub draft asset state, size, or SHA-256: SHA256SUMS.txt',
                              result.stderr)
