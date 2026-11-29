# SPDX-FileCopyrightText: 2026 the DFM firmware contributors
# SPDX-License-Identifier: Apache-2.0
"""Security regressions for publication and provisioning."""

import contextlib
import gzip
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


def module(name):
  spec = importlib.util.spec_from_file_location(
    name, ROOT / 'tools' / (name + '.py')
  )
  result = importlib.util.module_from_spec(spec)
  spec.loader.exec_module(result)
  return result


class SecurityRegressionTests(unittest.TestCase):
  def test_private_index_blob_cannot_hide_behind_clean_worktree(self):
    check = module('check_public')
    oid = 'a' * 40
    marker = ('-----BEGIN ' + 'PRIVATE KEY-----').encode()

    def git(*args):
      if args == ('ls-files', '--stage', '-z'):
        return ('100644 ' + oid + ' 0\tsource.txt\0').encode()
      if args == ('cat-file', 'blob', oid):
        return marker
      return b''

    with patch.object(check, 'git', side_effect=git):
      with patch.object(Path, 'exists', return_value=False):
        with patch.object(sys, 'argv', ['check_public.py']):
          with contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(SystemExit) as error:
              check.main()
    self.assertEqual(error.exception.code, 1)

  def test_nvs_worker_cannot_see_signing_key(self):
    provision = module('provision')
    with tempfile.TemporaryDirectory() as temporary:
      root = Path(temporary)
      (root / 'signing.key').write_text('synthetic test sentinel')
      (root / 'provision.csv').write_text('synthetic CSV')

      def run(args):
        mounted = Path(args[args.index('-v') + 1].split(':')[0])
        self.assertNotEqual(mounted, root)
        self.assertEqual({p.name for p in mounted.iterdir()}, {'provision.csv'})
        (mounted / 'provision.nvs.bin').write_bytes(b'x' * provision.SIZE)
        return b''

      with patch.object(provision, 'run', side_effect=run):
        provision.generate_nvs(root)
      self.assertEqual(
        (root / 'provision.nvs.bin').stat().st_size, provision.SIZE
      )
      self.assertEqual(
        (root / 'signing.key').read_text(), 'synthetic test sentinel'
      )
      self.assertEqual(len(list(root.glob('nvs-*'))), 0)

  def test_nvs_worker_symlink_output_is_rejected(self):
    provision = module('provision')
    with tempfile.TemporaryDirectory() as temporary:
      root = Path(temporary)
      (root / 'provision.csv').write_text('synthetic CSV')
      target = root / 'not-an-nvs'
      target.write_bytes(b'x' * provision.SIZE)

      def run(args):
        mounted = Path(args[args.index('-v') + 1].split(':')[0])
        (mounted / 'provision.nvs.bin').symlink_to(target)
        return b''

      with patch.object(provision, 'run', side_effect=run):
        with self.assertRaises(ValueError):
          provision.generate_nvs(root)
      self.assertFalse((root / 'provision.nvs.bin').exists())

  def test_stale_coverage_cannot_pass_without_current_execution(self):
    with tempfile.TemporaryDirectory() as temporary:
      root = Path(temporary)
      for name in ('tools', 'main', 'artifacts/coverage'):
        (root / name).mkdir(parents=True)
      (root / 'main/example.c').write_text('int example(void){return 0;}')
      script = root / 'tools/coverage_report.py'
      script.write_bytes((ROOT / 'tools/coverage_report.py').read_bytes())
      entries = []
      for name in ('main/example.c', 'components/dfm_core/dfm_core.c'):
        entries.append(
          {
            'file': str(root / name),
            'lines': [{'line_number': 1, 'count': 1}],
            'functions': [{'name': 'example', 'execution_count': 1}],
          }
        )
      stale = root / 'artifacts/coverage/old.gcov.json.gz'
      stale.write_bytes(gzip.compress(json.dumps({'files': entries}).encode()))
      result = subprocess.run(
        [sys.executable, '-B', str(script)], capture_output=True, text=True
      )
      self.assertNotEqual(result.returncode, 0)
      self.assertIn('Untested production C modules', result.stderr)
      self.assertFalse(stale.exists())

  def test_update_checker_reads_later_pages(self):
    checker = module('check_updates')
    pages = [[{'tag_name': 'v6.0.0'}] * 100, [{'tag_name': 'v5.5.2'}]]
    with patch.object(
      checker.urllib.request,
      'urlopen',
      side_effect=[io.BytesIO(json.dumps(page).encode()) for page in pages],
    ):
      releases = checker.release_pages()
    self.assertEqual(releases[-1]['tag_name'], 'v5.5.2')
