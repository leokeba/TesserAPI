"""Host test wiring test_e2e_ws_timeout.py into the CTest host suite.

Scenario (copied from test/test_e2e_ws_timeout.py:118 `main()`, whose
check()/results harness this file copies): the fake WebSocket in
test_e2e_ws_timeout.py:26 raises TimeoutError on the first upload, and
e2e_ws.main() must turn that into a FAIL check plus the `E2E pass=`
summary instead of raising. Registering this file as the
`python_timeout_e2e_ws` add_test beside `tesser_tests` (CMakeLists.txt)
makes plain `ctest` -- hence `tk check --quick` and CI's host-tests job
-- run it.

Usage:
  python3 test/test_python_timeout_e2e_ws.py
"""
import subprocess
import sys


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    # test_e2e_ws_timeout.py returns 0 only when e2e_ws.main() turns the
    # fake socket's TimeoutError into a FAIL check plus the summary, so
    # its exit code is the guard under test.
    proc = subprocess.run(
        [sys.executable, 'test/test_e2e_ws_timeout.py'],
        capture_output=True, text=True, timeout=60)
    out = proc.stdout + proc.stderr
    print(out, end='')
    check('e2e_ws timeout runs in ctest and ws upload timeout becomes a FAIL check',
          proc.returncode == 0
          and 'PASS e2e_ws timeout: ws upload timeout becomes a FAIL check' in out,
          (proc.returncode, out[-400:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
