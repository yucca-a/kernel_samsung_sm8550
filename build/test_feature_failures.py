#!/usr/bin/env python3
"""Exercise apply_features.sh guardrails and offline patch failure handling."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).with_name('apply_features.sh')
ROOT = SOURCE.resolve().parents[1]
HELPERS = SOURCE.read_text().split('############################################################', 1)[0]

class FeatureFailureTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / 'scripts').mkdir()
        (self.root / 'scripts/check_lkm.py').write_text((ROOT / 'scripts/check_lkm.py').read_text())
        self.env = {**os.environ}

    def run_shell(self, commands):
        return subprocess.run(['bash', '-c', HELPERS + '\n' + commands, str(SOURCE)],
            cwd=self.root, env=self.env, text=True, capture_output=True)

    def test_missing_patch_fails_loudly(self):
        r = self.run_shell('require_patch missing.patch droidspaces_kabi; log "unexpected ok"')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('Missing required patch', r.stderr)
        self.assertNotIn('unexpected ok', r.stdout)

    def test_bad_patch_fails_and_keeps_rej(self):
        (self.root / 'target.txt').write_text('hello\n')
        (self.root / 'bad.patch').write_text('--- a/target.txt\n+++ b/target.txt\n@@ -1 +1 @@\n-mismatch\n+patched\n')
        r = self.run_shell('require_patch bad.patch test_patch')
        self.assertNotEqual(r.returncode, 0)
        self.assertTrue((self.root / 'target.txt.rej').exists())

    def test_retired_mode_rejected(self):
        self.env['MODE'] = 'resukisu'
        r = self.run_shell('log "unexpected"')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('Only lkm is maintained', r.stderr)

    def test_retired_flags_rejected(self):
        self.env['APPLY_SUSFS'] = '1'
        r = self.run_shell('log "unexpected"')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('retired', r.stderr)

    def test_legacy_root_marker_rejected(self):
        (self.root / 'drivers/kernelsu').mkdir(parents=True)
        r = self.run_shell('log "unexpected"')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('Legacy built-in root source', r.stderr)

if __name__ == '__main__':
    unittest.main()
