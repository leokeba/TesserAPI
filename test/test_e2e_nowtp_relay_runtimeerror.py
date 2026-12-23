"""Host test for e2e_nowtp.py against a relay that reports failure.

Scenario: the fake board answers setup, then answers A's /net/remote
action with a non-ok outer status for relayed calls to B, so
conformance.NowtpRelay.call() raises RuntimeError('relay failed: ...').
As with the timeout in test/test_e2e_nowtp_timeout.py, that must fail
the affected checks and reach the `E2E pass=<n> fail=<n>` summary, not
raise out of main() before the summary.

Usage:
  python3 test/test_e2e_nowtp_relay_runtimeerror.py
"""
import contextlib
import io
import json
import sys

import conformance
import e2e_nowtp

MAC_A = '02:00:00:00:00:0a'
MAC_B = '02:00:00:00:00:0b'
raised = []  # (op, path) the fake board died on, in order


class FakeHttp:
    def __init__(self, base, timeout=10):
        self.base = base

    def call(self, op, path, query, body):
        if path == '/net/mac':
            return 'ok', MAC_A if ':1' in self.base else MAC_B
        if path == '/net/peers':
            return 'ok', [{'mac': MAC_B, 'tesser': {'port': 84, 'schema': 'deadbeef'}}]
        if path == '/net/notifications':
            return 'ok', {'count': 0, 'last': None}
        if path == '/system/subscriptions':
            return 'ok', 0
        if path == '/net/endpoint':
            return 'ok', {'dropped': 0}
        if path == '/lamp/label' and ':2' in self.base:
            raised.append((op, path))
            raise TimeoutError('read of B timed out')
        if path == '/net/remote':
            mac, rop, rpath = body['mac'], body['op'], body['path']
            if mac == '02:00:00:00:00:01':
                return 'ok', {'status': 'timeout', 'body': {'reason': 'send_failed'}, 'ms': 600}
            # A relayed call to B: the relay reports failure, so
            # NowtpRelay.call() raises RuntimeError.
            raised.append((rop, rpath))
            return 'timeout', {'status': 'timeout', 'body': {'reason': 'relay failed'}, 'ms': 600}
        return 'ok', None

    def raw(self, method, path, query=None, body=conformance.ABSENT, headers=None):
        if 'view' in (query or {}) and query['view'] == 'hash':
            return 200, json.dumps('deadbeef').encode(), {}, 0.0
        return 200, b'{}', {}, 0.0


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    saved = (conformance.Http, e2e_nowtp.Http, conformance.run, conformance.run_files, sys.argv)
    conformance.Http = FakeHttp
    e2e_nowtp.Http = FakeHttp
    conformance.run = lambda *a, **kw: None
    conformance.run_files = lambda *a, **kw: None
    sys.argv = ['e2e_nowtp.py', 'http://127.0.0.1:1/api', 'http://127.0.0.1:2/api']
    out, escaped, code = io.StringIO(), None, None
    try:
        with contextlib.redirect_stdout(out):
            e2e_nowtp.main()
    except SystemExit as e:
        code = e.code
    except Exception as e:  # noqa: BLE001 - escaping is the failure under test
        escaped = e
    finally:
        (conformance.Http, e2e_nowtp.Http, conformance.run, conformance.run_files, sys.argv) = saved

    check('e2e_nowtp relay RuntimeError: non-ok relay becomes a FAIL check',
          escaped is None and code == 1 and 'E2E pass=' in out.getvalue()
          and 'FAIL write visible on B' in out.getvalue()
          and 'FAIL fragmented response' in out.getvalue()
          and ('set', '/lamp/label') in raised,
          (escaped, code, raised, out.getvalue()[-400:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
