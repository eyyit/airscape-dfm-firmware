# SPDX-FileCopyrightText: 2026 the DFM firmware contributors
# SPDX-License-Identifier: Apache-2.0
"""Read-only SDK release checker. Never changes a lock, builds or deploys."""

import json
from pathlib import Path
import urllib.request


def stable_versions(releases: list[dict]) -> list[str]:
  return [
    release['tag_name']
    for release in releases
    if not release.get('prerelease') and not release.get('draft')
  ]


def release_pages() -> list[dict]:
  releases = []
  base = 'https://api.github.com/repos/espressif/esp-idf/releases'
  for page in range(1, 21):
    with urllib.request.urlopen(
      base + f'?per_page=100&page={page}', timeout=20
    ) as response:
      raw = response.read(8 * 1024**2 + 1)
    if len(raw) > 8 * 1024**2:
      raise ValueError('Release response exceeds size limit')
    batch = json.loads(raw)
    if (
      not isinstance(batch, list)
      or len(batch) > 100
      or any(not isinstance(item, dict) for item in batch)
    ):
      raise ValueError('Invalid release response')
    releases.extend(batch)
    if len(batch) < 100:
      return releases
  raise ValueError('Release pagination exceeds supported limit')


def check(lock_path: Path = Path('tools/build-env.json')) -> dict:
  lock = json.loads(lock_path.read_text())
  versions = stable_versions(release_pages())
  series = '.'.join(lock['sdk'].split('.')[:2]) + '.'
  return {
    'pinned': lock['sdk'],
    'same_series': [v for v in versions if v.startswith(series)],
    'recent_stable': versions[:8],
    'mutated': False,
    'deployed': False,
  }


def main() -> None:
  print(json.dumps(check(), indent=2))


if __name__ == '__main__':
  main()
