import hashlib
import json
from pathlib import Path
import tempfile
import unittest
import zipfile

from scripts.package import DEFAULT_DATAPACK, RELEASE_README_NAME, RELEASE_README_TEXT, wrap_release_bundle
from scripts.release_notes import section, version_number


class ReleaseNotesTests(unittest.TestCase):
    def test_extracts_only_requested_version(self):
        doc = ('## [Unreleased]\r\nfuture\r\n## [0.3.0-rc.1] - 2026-12-17\r\n候选\r\n'
               '## [0.3.0]\r\n\r\n### 变更\r\n\r\n- 修复\r\n## [0.2.0]\r\nold')
        self.assertEqual(section(doc, 'v0.3.0'), '### 变更\n\n- 修复')
        self.assertEqual(section(doc, '0.3.0-rc.1'), '候选')
        self.assertEqual(section(doc, '0.2.0'), 'old')

    def test_code_fences_do_not_split_a_release(self):
        body = '```md\n## [0.3.0]\n```\nend'
        self.assertEqual(section('## v0.3.0\n' + body, '0.3.0'), body)

    def test_rejects_empty_missing_and_duplicate(self):
        for doc in ['## [0.3.0-rc.1]\nx', '## [0.3.0]\n<!-- TODO -->', '## [0.3.0]\na\n## 0.3.0\nb']:
            with self.subTest(doc=doc), self.assertRaises(ValueError):
                section(doc, '0.3.0')

    def test_version_cannot_inject_metadata_or_paths(self):
        for value in ('../0.3.0', '0.3.0\ntag=v1', '0.3.0;echo', 'v'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                version_number(value)

    def test_wrap_release_bundle_contains_launcher_datapack_and_readme(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            inner = root / 'inner.zip'
            with zipfile.ZipFile(inner, 'w') as z:
                z.writestr('FrostCompose.exe', b'dummy')
            dp = root / 'bf1-5161504-3.0.1.fcdatapack'
            dp.write_bytes(b'datapack-bytes')
            out = root / 'Frost Compose_0.3.0.zip'
            wrap_release_bundle(inner, 'Frost-Compose-Launcher.zip', dp, out)
            with zipfile.ZipFile(out) as z:
                self.assertEqual(
                    set(z.namelist()),
                    {'Frost-Compose-Launcher.zip', dp.name, RELEASE_README_NAME},
                )
                self.assertEqual(z.read(RELEASE_README_NAME).decode('utf-8'), RELEASE_README_TEXT)

    def test_tracked_datapack_matches_official_catalog_when_present(self):
        if not DEFAULT_DATAPACK.is_file():
            self.skipTest('tracked datapack not present in this checkout')
        catalog = json.loads((DEFAULT_DATAPACK.parents[1] / 'official_datapack_releases.json').read_text(encoding='utf-8'))
        actual_sha = hashlib.sha256(DEFAULT_DATAPACK.read_bytes()).hexdigest()
        self.assertTrue(any(entry.get('archive_sha256') == actual_sha for entry in catalog))
