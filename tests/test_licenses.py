# SPDX-FileCopyrightText: 2026 the DFM firmware contributors
# SPDX-License-Identifier: Apache-2.0
"""Fault tests for offline legal-notice integrity checks."""

import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
  'check_licenses', ROOT / 'tools/check_licenses.py'
)
CHECK = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CHECK)


class LicenseTests(unittest.TestCase):
  def setUp(self):
    self.directory = tempfile.TemporaryDirectory()
    self.addCleanup(self.directory.cleanup)
    self.root = Path(self.directory.name)
    self.legal = self.root / 'third_party/esp-idf'
    self.legal.mkdir(parents=True)
    self.content = b'Apache License test fixture'
    (self.root / 'LICENSE').write_bytes(self.content)
    (self.root / 'NOTICE').write_text('Project attribution')
    (self.legal / 'LICENSE').write_bytes(self.content)
    (self.root / 'tools').mkdir()
    lock = {'sdk': 'test-version', 'image': 'test@sha256:fixture'}
    (self.root / 'tools/build-env.json').write_text(json.dumps(lock))
    self.inventory = {
      **lock,
      'files': [
        {
          'path': 'third_party/esp-idf/LICENSE',
          'sdk_path': 'LICENSE',
          'sha256': hashlib.sha256(self.content).hexdigest(),
        }
      ],
    }
    self.write_inventory()

  def write_inventory(self):
    (self.legal / 'inventory.json').write_text(json.dumps(self.inventory))

  def test_intact_notices_pass(self):
    self.assertEqual(CHECK.check(self.root), [])

  def test_external_component_source_and_license_hashes_are_enforced(self):
    vendor = self.root / 'components/json'
    vendor.mkdir(parents=True)
    names = ('cJSON.c', 'cJSON.h', 'LICENSE')
    for name in names:
      (vendor / name).write_bytes(b'accepted')
    lock_path = self.root / 'tools/build-env.json'
    lock = json.loads(lock_path.read_text())
    lock['external_components'] = [
      {
        'name': 'cJSON',
        'path': 'components/json',
        'sha256': {n: hashlib.sha256(b'accepted').hexdigest() for n in names},
      }
    ]
    lock_path.write_text(json.dumps(lock))
    self.assertEqual(CHECK.check(self.root), [])
    tool = self.root / 'tools/check_licenses.py'
    tool.write_bytes((ROOT / 'tools/check_licenses.py').read_bytes())
    candidate = {**lock, 'sdk': 'v6.0.4', 'image': 'candidate@sha256:test'}
    lock_path.write_text(json.dumps(candidate))

    def cli_check(*arguments):
      return subprocess.run(
        [sys.executable, str(tool), *arguments],
        capture_output=True,
        text=True,
        check=False,
      )

    result = cli_check('--external-only')
    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    strict = cli_check()
    self.assertNotEqual(strict.returncode, 0)
    self.assertIn('SDK sdk changed', strict.stdout)
    for corrupt in ('source', 'record'):
      if corrupt == 'source':
        (vendor / 'cJSON.c').write_bytes(b'substituted')
      else:
        candidate['external_components'] = []
      lock_path.write_text(json.dumps(candidate))
      result = cli_check('--external-only')
      self.assertNotEqual(result.returncode, 0)
      self.assertIn('External component', result.stdout)
      (vendor / 'cJSON.c').write_bytes(b'accepted')
    lock_path.write_text(json.dumps(lock))
    for name in names:
      with self.subTest(tampered=name):
        (vendor / name).write_bytes(b'substituted')
        self.assertTrue(
          any('External component' in x for x in CHECK.check(self.root))
        )
        (vendor / name).write_bytes(b'accepted')
    record = lock['external_components'][0]
    for records in ([], [record, record], [{**record, 'sha256': {}}]):
      with self.subTest(records=records):
        lock['external_components'] = records
        lock_path.write_text(json.dumps(lock))
        self.assertTrue(
          any('External component' in x for x in CHECK.check(self.root))
        )
    for name in names:
      (vendor / name).unlink()
    vendor.rmdir()
    lock.update(sdk='v6.0.3', external_components=[])
    lock_path.write_text(json.dumps(lock))
    self.inventory['sdk'] = 'v6.0.3'
    self.write_inventory()
    self.assertTrue(
      any('External component' in x for x in CHECK.check(self.root))
    )

  def test_sdk_drift_requires_notice_refresh(self):
    self.inventory['sdk'] = 'different-version'
    self.write_inventory()
    self.assertTrue(any('SDK sdk changed' in x for x in CHECK.check(self.root)))

  def test_tampered_or_unrecorded_notices_fail(self):
    (self.legal / 'LICENSE').write_text('tampered')
    (self.legal / 'unexpected.txt').write_text('not inventoried')
    errors = CHECK.check(self.root)
    self.assertTrue(any('Modified preserved' in x for x in errors))
    self.assertTrue(any('does not match' in x for x in errors))

  def test_path_traversal_is_rejected(self):
    self.inventory['files'][0].update(
      path='third_party/esp-idf/../../../LICENSE',
      sdk_path='../../../LICENSE',
    )
    self.write_inventory()
    self.assertTrue(any('escapes' in x for x in CHECK.check(self.root)))
