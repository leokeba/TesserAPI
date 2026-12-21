"""Host check for the committed size budgets and check_size_budget.sh.

The budgets live in examples/idf/http_api/size-budget.json, one entry per
pinned ESP-IDF branch and target of the CI matrix. Each entry is the app
image's size (tesser_http_api.bin, the "binary size" line of the build log)
from the CI run of b5852da; the check fails when an image is more than
slack_bytes (1024) over its budget. Each case below reads its entry from
the committed json and runs check_size_budget.sh against a synthetic
tesser_http_api.bin of that size, then one byte past the slack, so a filled
entry is proved to watch growth from the last known-good link instead of
passing with the unfilled-entry note. Run with:
  python3 test/tools/check_size_budget.py [FILTER]
Prints "pass=<n> fail=<n>"; exit 0 only when every selected case passes.
"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'test' / 'tools' / 'check_size_budget.sh'
BUDGET = ROOT / 'examples' / 'idf' / 'http_api' / 'size-budget.json'
SLACK = 1024

results = []


def check(name, cond, detail=''):
    results.append(cond)
    print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)


def run_check(cell, size):
    """Run check_size_budget.sh for cell against a synthetic bin of size."""
    idf, target = cell.split('/')
    with tempfile.TemporaryDirectory() as td:
        build = Path(td) / 'build'
        build.mkdir()
        (build / 'tesser_http_api.bin').write_bytes(b'\0' * size)
        return subprocess.run(['bash', str(SCRIPT), str(build), str(BUDGET), idf, target],
                              capture_output=True, text=True)


def case(cell):
    with open(BUDGET) as f:
        entry = json.load(f)['images'].get(cell)
    if not isinstance(entry, int):
        check(cell, False, f'entry is {entry!r}, not a byte count')
        return
    r = run_check(cell, entry)
    check(cell + ' filled entry passes at its own size',
          r.returncode == 0 and
          f'ok: the {cell} image is {entry} bytes, budget {entry} + {SLACK} slack, {SLACK} B to spare'
          in r.stdout, (r.returncode, r.stdout, r.stderr))
    r = run_check(cell, entry + SLACK + 1)
    check(cell + ' fails one byte past the slack',
          r.returncode == 1 and 'more than' in r.stderr, (r.returncode, r.stdout, r.stderr))


# Scenario: the release-v5.1/esp32 entry, filled from b5852da's esp-idf job
# "Build HTTP example" log (hex "binary size" converted to decimal), must be
# a non-null byte count and check_size_budget.sh must print the ok line for
# an image of that size -- i.e. the budget watches growth from the last
# known-good link instead of passing with the unfilled-entry note.
case('release-v5.1/esp32')

# Scenario: the release-v5.1/esp32c3 entry, once filled from b5852da's esp-idf
# job "Build HTTP example" log (hex "binary size" converted to decimal), must
# be a non-null byte count and check_size_budget.sh must print the ok line for
# an image of that size.
case('release-v5.1/esp32c3')

# Scenario: the release-v5.4/esp32 entry, once filled from b5852da's esp-idf
# job "Build HTTP example" log (hex "binary size" converted to decimal), must
# be a non-null byte count and check_size_budget.sh must print the ok line for
# an image of that size.
case('release-v5.4/esp32')

# Scenario: the release-v5.4/esp32c3 entry, once filled from b5852da's esp-idf
# job "Build HTTP example" log (hex "binary size" converted to decimal), must
# be a non-null byte count and check_size_budget.sh must print the ok line for
# an image of that size.
case('release-v5.4/esp32c3')

# Scenario: the release-v5.5/esp32 entry, once filled from b5852da's esp-idf
# job "Build HTTP example" log (hex "binary size" converted to decimal), must
# be a non-null byte count and check_size_budget.sh must print the ok line for
# an image of that size.
case('release-v5.5/esp32')

# Scenario: the release-v5.5/esp32c3 entry, once filled from b5852da's esp-idf
# job "Build HTTP example" log (hex "binary size" converted to decimal), must
# be a non-null byte count and check_size_budget.sh must print the ok line for
# an image of that size.
case('release-v5.5/esp32c3')

print(f'pass={sum(results)} fail={len(results) - sum(results)}')
sys.exit(0 if results and all(results) else 1)
