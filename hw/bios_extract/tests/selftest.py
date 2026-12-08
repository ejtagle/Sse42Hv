#!/usr/bin/env python3
"""Self-test for hw/bios_extract: the corrupt-part behaviour, without the ROM.

The ASUS P5G41T-M LX 1101 image that motivated the fix is not redistributable,
so this test runs the built tool against the committed synthetic AMI95 images
from tests/mk_fixture.py and asserts the measured behaviour:

  * a part whose ExpSize is garbage is named and not extracted (no 51 MiB file,
    no mmap of an attacker-sized expansion);
  * a part whose payload is not an LH5 stream is named, and its output file is
    removed instead of being left full of zeros;
  * a chain link that lands in padding, or outside the mapped image, is named
    and stops the chain;
  * the valid LH5 parts still decode byte-for-byte;
  * the process exits non-zero when a part did not extract, so a wrapper
    cannot mistake a partial extraction for success.

It also regenerates the fixtures in memory and fails if the committed files are
not exactly what tests/mk_fixture.py produces.

Usage:
    python3 tests/selftest.py --tool ./bios_extract
    python tests/selftest.py --tool msvc\\bios_extract.exe
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import mk_fixture  # noqa: E402  (lives next to this file)


class Failure(Exception):
    pass


def _read(path):
    with open(path, 'rb') as handle:
        return handle.read()


def check_committed_fixtures():
    """The committed images must be exactly the generator's output."""
    for fixture in mk_fixture.fixtures():
        path = os.path.join(HERE, 'fixtures', fixture['name'])
        if not os.path.isfile(path):
            raise Failure('committed fixture missing: %s' % path)
        if _read(path) != fixture['image']:
            raise Failure('committed fixture is stale or edited: %s '
                          '(run tests/mk_fixture.py)' % path)
        print('ok  %-28s committed image matches the generator'
              % fixture['name'])


def run_fixture(tool, fixture):
    """Run one fixture in a scratch directory and check every expectation."""
    with tempfile.TemporaryDirectory(prefix='bios_extract_selftest_') as tmp:
        with open(os.path.join(tmp, 'fixture.rom'), 'wb') as handle:
            handle.write(fixture['image'])
        process = subprocess.run([tool, 'fixture.rom'], cwd=tmp,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        stdout = process.stdout.decode('utf-8', 'replace')
        stderr = process.stderr.decode('utf-8', 'replace')

        if process.returncode == 0:
            raise Failure('%s: exit status 0 with a failed part; stdout:\n%s'
                          % (fixture['name'], stdout))

        for message in fixture['errors']:
            if message not in stderr:
                raise Failure('%s: expected diagnostic not printed:\n  %s\n'
                              'stderr was:\n%s'
                              % (fixture['name'], message, stderr))

        for name, expected in fixture['extracted'].items():
            path = os.path.join(tmp, name)
            if not os.path.isfile(path):
                raise Failure('%s: valid part %s was not extracted'
                              % (fixture['name'], name))
            if _read(path) != expected:
                raise Failure('%s: %s does not match the encoded payload'
                              % (fixture['name'], name))

        for name in fixture['absent']:
            if os.path.exists(os.path.join(tmp, name)):
                raise Failure('%s: %s was written for a part that failed'
                              % (fixture['name'], name))

        boot = os.path.join(tmp, 'amiboot.rom')
        if not os.path.isfile(boot) or os.path.getsize(boot) != fixture['boot_carve']:
            raise Failure('%s: amiboot.rom carve is missing or wrong size'
                          % fixture['name'])

        print('ok  %-28s exit=%d, %d payload(s) exact, %d diagnostic(s), '
              '%d refused output(s)'
              % (fixture['name'], process.returncode,
                 len(fixture['extracted']), len(fixture['errors']),
                 len(fixture['absent'])))


def default_tool():
    candidates = [
        os.path.join(HERE, '..', 'bios_extract'),
        os.path.join(HERE, '..', 'bios_extract.exe'),
        os.path.join(HERE, '..', 'msvc', 'bios_extract.exe'),
    ]
    for candidate in candidates:
        candidate = os.path.abspath(candidate)
        if os.path.isfile(candidate):
            return candidate
    found = shutil.which('bios_extract')
    if found:
        return found
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tool',
                        help='path to the built bios_extract binary')
    args = parser.parse_args()

    tool = args.tool or os.environ.get('BIOS_EXTRACT') or default_tool()
    if not tool:
        print('error: no bios_extract binary found; pass --tool', file=sys.stderr)
        return 1
    tool = os.path.abspath(tool)
    if not os.path.isfile(tool):
        print('error: %s is not a file' % tool, file=sys.stderr)
        return 1
    print('tool: %s' % tool)

    try:
        check_committed_fixtures()
        for fixture in mk_fixture.fixtures():
            run_fixture(tool, fixture)
    except Failure as error:
        print('\nFAIL: %s' % error, file=sys.stderr)
        return 1

    print('\nbios_extract self-test: PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
