"""Stub check: an e2e script against dead endpoints must report, not crash.

Scenario (copied from conformance.py:58-65 `run()`, which catches per-vector
exceptions, reports a FAIL and continues): e2e_nowtp.py's setup calls at
test/e2e_nowtp.py:28-29 (`a.call('get', '/net/mac', ...)` and the `b.call`
beside it) are bare, so a transient URLError/timeout there aborts the whole
run with a traceback instead of failing the check and reaching the
`E2E pass=<n> fail=<n>` summary. This runs the script against closed local
ports and expects FAIL lines plus that summary, with no traceback.

Usage:
  python3 test/e2e_timeout_check.py
"""
import subprocess
import sys


def main():
    proc = subprocess.run(
        [sys.executable, 'test/e2e_nowtp.py',
         'http://127.0.0.1:1/api', 'http://127.0.0.1:2/api'],
        capture_output=True, text=True, timeout=60)
    out = proc.stdout + proc.stderr
    print(out, end='')
    ok = ('Traceback' not in out and 'FAIL ' in out and 'E2E pass=' in out
          and proc.returncode != 0)
    print(('PASS ' if ok else 'FAIL ') + 'dead endpoints report instead of crash'
          + ('' if ok else f': rc={proc.returncode}'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
