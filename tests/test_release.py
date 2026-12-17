import unittest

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
