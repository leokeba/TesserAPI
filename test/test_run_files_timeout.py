"""Host test for conformance.run_files() against a link that dies mid-run.

Scenario (copied from conformance.py:58-67 `run()`, which catches each
vector's exception, reports a FAIL and continues): setup in the e2e scripts
already guards bare HTTP, but a timeout on a file-transfer envelope used to
raise out of run_files() and abort the whole run before the
`E2E pass=<n> fail=<n>` summary. The fake send below raises TimeoutError on
the first upload envelope, as a board going quiet mid-run would.

Usage:
  python3 test/test_run_files_timeout.py
"""
import sys

import conformance


def main():
    results = []
    reports = []

    def report(name, ok, detail=''):
        # run_files' own report(): recorded, not counted as a test result.
        reports.append((name, bool(ok), detail))
        print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else ': ' + str(detail)), flush=True)

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    def send(fields):
        raise TimeoutError('upload timed out')

    escaped = None
    try:
        conformance.run_files(send, 'run_files timeout', report, size=100)
    except Exception as e:  # noqa: BLE001 - escaping is the failure under test
        escaped = e

    check('run_files timeout: upload timeout becomes a FAIL check',
          escaped is None and len(reports) == 1 and reports[0][0].startswith('run_files timeout')
          and reports[0][1] is False and 'TimeoutError' in reports[0][2],
          (escaped, reports))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
