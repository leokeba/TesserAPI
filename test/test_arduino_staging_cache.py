"""Host test: the arduino job caches the core downloads and retries install.

Scenario (copied from test/test_python_e2e_timeout_check.py:23 `main()`,
whose check()/results harness this file copies): TesserAPI's
.github/workflows/ci.yml `arduino` job installs the esp32 core once via
arduino/compile-sketches@v1, with no staging cache and no retry, so a
transient download failure (as in TesserUI CI run 51596297305) fails the
whole job. TesserUI gained both at 1d6400e/9258352 (2026-12-25): an
actions/cache@v4 of ~/.arduino15/staging keyed by matrix.core, then
arduino/setup-arduino-cli@v2 and a run: step retrying
`arduino-cli core update-index` + `arduino-cli core install` up to 3
times before compile-sketches. This case checks TesserAPI's job has the
same steps, in the same order, still on ubuntu-latest.

Usage:
  python3 test/test_arduino_staging_cache.py
"""
import sys

CI_YML = '.github/workflows/ci.yml'


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    with open(CI_YML) as f:
        text = f.read()
    # The arduino job runs from its header to the next top-level job.
    start = text.index('  arduino:\n')
    end = text.index('\n  fuzz-smoke:', start)
    job = text[start:end]

    checkout = job.find('uses: actions/checkout@v5')
    cache = job.find('uses: actions/cache@v4')
    compile = job.find('uses: arduino/compile-sketches@v1')
    check('arduino job caches staging and retries core install before compile-sketches',
          'runs-on: ubuntu-latest' in job
          and checkout < cache < compile
          and 'path: ~/.arduino15/staging' in job
          and 'key: arduino-staging-esp32-${{ matrix.core }}' in job,
          job[:400])

    setup = job.find('uses: arduino/setup-arduino-cli@v2')
    retry = job.find('for attempt in 1 2 3')
    check('arduino job retries core install before compile-sketches',
          cache < setup < retry < compile
          and 'arduino-cli core update-index --additional-urls https://espressif.github.io/arduino-esp32/package_esp32_index.json' in job
          and 'arduino-cli core install esp32:esp32@${{ matrix.core }} --additional-urls https://espressif.github.io/arduino-esp32/package_esp32_index.json' in job
          and 'exit 0' in job and 'sleep $((attempt * 30))' in job and 'exit 1' in job,
          job[:400])

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
