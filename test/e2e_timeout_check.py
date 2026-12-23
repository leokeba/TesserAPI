"""Dead-endpoint checks: an e2e script must report, not crash.

Scenario (copied from conformance.py:58-65 `run()`, which catches per-vector
exceptions, reports a FAIL and continues): the e2e scripts' own setup calls
are bare HTTP, so a transient URLError/timeout there aborted the whole run
with a traceback instead of failing the check and reaching the
`E2E pass=<n> fail=<n>` summary. Each case runs one script against closed
local ports and expects FAIL lines plus that summary, with no traceback.

Usage:
  python3 test/e2e_timeout_check.py [script-basename ...]
"""
import subprocess
import sys

DEAD_A = 'http://127.0.0.1:1/api'
DEAD_B = 'http://127.0.0.1:2/api'

CASES = [
    # Scenario: e2e_http.py's direct calls go through raw()/call() wrappers
    # that return a sentinel on OSError/URLError, and its stream and
    # raw-socket blocks are guarded, so against a dead board each check
    # fails and the E2E pass= summary prints instead of a traceback.
    ('e2e_http.py', [DEAD_A]),
    ('e2e_nowtp.py', [DEAD_A, DEAD_B]),
    ('e2e_gateway.py', ['127.0.0.1:1', '127.0.0.1:2']),
    ('e2e_udp.py', ['127.0.0.1:1', '127.0.0.1:2']),
    ('e2e_routes.py', ['127.0.0.1:1', '127.0.0.1:2']),
    ('e2e_ws.py', ['127.0.0.1:1']),
    ('e2e_persist.py', ['http://127.0.0.1:1/api', '/dev/null']),
]


def run_case(script, args):
    # e2e_persist.py imports pyserial at module level; system python3
    # has no packages, so run it through uv as AGENTS.md prescribes.
    # 'python3' bare, so uv runs its own venv's interpreter, not sys.executable.
    cmd = ['uv', 'run', '--with', 'pyserial', 'python3'] if script == 'e2e_persist.py' else [sys.executable]
    proc = subprocess.run(
        [*cmd, f'test/{script}', *args],
        capture_output=True, text=True, timeout=120)
    out = proc.stdout + proc.stderr
    print(out, end='')
    ok = ('Traceback' not in out and 'FAIL ' in out and 'E2E pass=' in out
          and proc.returncode != 0)
    print(('PASS ' if ok else 'FAIL ') + f'{script} dead endpoints report instead of crash'
          + ('' if ok else f': rc={proc.returncode}'))
    return ok


def main():
    only = sys.argv[1:]
    ok = True
    for script, args in CASES:
        if only and script not in only:
            continue
        ok = run_case(script, args) and ok
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
