"""Host test wiring e2e_timeout_check.py into the CTest host suite.

Scenario (copied from test/test_e2e_ws_timeout.py:118 `main()`, whose
check()/results harness this file copies): e2e_timeout_check.py:51 `main()`
runs each e2e script against dead local ports and expects FAIL lines plus
the `E2E pass=<n> fail=<n>` summary with no traceback, so a timeout guard
reverted in e.g. test/e2e_http.py:45 `call()` fails it instead of crashing
the run. Registering this file as the `python_e2e_timeout_check` add_test
beside `tesser_tests` (CMakeLists.txt) makes plain `ctest` -- hence
`tk check --quick` and CI's host-tests job -- run it.

Usage:
  python3 test/test_python_e2e_timeout_check.py
"""
import subprocess
import sys

# e2e_timeout_check.CASES, in order: the scripts it drives at dead ports.
SCRIPTS = ('e2e_http.py', 'e2e_nowtp.py', 'e2e_gateway.py', 'e2e_udp.py',
           'e2e_routes.py', 'e2e_ws.py', 'e2e_persist.py')


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    # e2e_timeout_check.py returns 0 only when every script reported FAIL
    # lines plus an `E2E pass=` summary (and a non-zero exit) instead of
    # crashing with a traceback, so its exit code is the guard under test:
    # reverting e2e_http.py:45 `call()` turns that script into a traceback
    # and this case fails.
    proc = subprocess.run(
        [sys.executable, 'test/e2e_timeout_check.py'],
        capture_output=True, text=True, timeout=120)
    out = proc.stdout + proc.stderr
    print(out, end='')
    check('e2e_timeout_check runs in ctest and dead endpoints report instead of crash',
          proc.returncode == 0 and 'Traceback' not in out
          and all(f'PASS {script} dead endpoints report instead of crash' in out
                  for script in SCRIPTS),
          (proc.returncode, out[-400:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
