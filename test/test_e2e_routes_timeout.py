"""Host test for e2e_routes.py against a board that dies mid-run.

Scenario (copied from test/test_run_files_timeout.py): setup in the e2e
scripts already guards bare HTTP, but a TimeoutError on a routes/stream
set or on the forwarded GET used to raise out of main() before the
`E2E pass=<n> fail=<n>` summary. The fake board below answers setup and
state polls, then raises TimeoutError on the first stream set and on the
forwarded GET, as a board going quiet mid-run would.

Usage:
  python3 test/test_e2e_routes_timeout.py
"""
import contextlib
import io
import json
import sys

import conformance
import e2e_routes

MAC_A = '02:00:00:00:00:0a'
MAC_B = '02:00:00:00:00:0b'
NAME_A = 'tesser-' + MAC_A.replace(':', '')[-4:]
NAME_B = 'tesser-' + MAC_B.replace(':', '')[-4:]
raised = []  # (op, path) the fake board died on, in order


class FakeHttp:
    def __init__(self, base, timeout=10):
        self.base = base

    def call(self, op, path, query, body):
        if path == '/net/mac':
            return 'ok', MAC_A if ':1' in self.base else MAC_B
        if path == '/net/routes/state':
            # As the board answers it: a JSON string holding the state
            # object (describeRoutes' value returns std::string), not the
            # object itself -- e2e_routes.state() must decode it.
            state = {'routes': 2, 'route': 'udp', 'merged': 1, 'failed': 0, 'online': True}
            return 'ok', json.dumps({NAME_A: state, NAME_B: state})
        if path == '/net/routes/stream':
            raised.append(('set', path))
            raise TimeoutError('stream set timed out')
        if path in ('/demo/seq', '/demo/seqBackwards'):
            return 'ok', 0
        if path == '/net/udp/stats':
            return 'ok', {'sent': 1, 'failed': 0, 'retransmits': 0}
        return 'ok', True

    def raw(self, method, path, query=None, body=conformance.ABSENT, headers=None):
        if path.startswith('/both/'):
            raised.append(('raw', path))
            raise TimeoutError('forwarded get timed out')
        if path == '/both':
            return 200, json.dumps({'children': {NAME_B: {'route': 'udp/wifi', 'id': MAC_B}}}).encode(), {}, 0.0
        return 200, b'{}', {}, 0.0


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    saved = (conformance.Http, e2e_routes.Http, sys.argv)
    conformance.Http = FakeHttp
    e2e_routes.Http = FakeHttp
    sys.argv = ['e2e_routes.py', '127.0.0.1:1', '127.0.0.1:2']
    out, escaped, code = io.StringIO(), None, None
    try:
        with contextlib.redirect_stdout(out):
            code = e2e_routes.main()
    except SystemExit as e:
        code = e.code
    except Exception as e:  # noqa: BLE001 - escaping is the failure under test
        escaped = e
    finally:
        (conformance.Http, e2e_routes.Http, sys.argv) = saved

    check('e2e_routes timeout: stream timeout becomes a FAIL check',
          escaped is None and code == 1 and 'E2E pass=' in out.getvalue()
          and 'FAIL stream accepted' in out.getvalue()
          and 'FAIL a forwarded get over NowTP' in out.getvalue()
          and ('set', '/net/routes/stream') in raised and any(op == 'raw' for op, _ in raised),
          (escaped, code, raised, out.getvalue()[-400:]))
    # The state polls read the string form: a board answering it must pass
    # the state-dependent checks, not report {} for every node.
    check('e2e_routes state: string-form state passes the state checks',
          'PASS A has B over both routes' in out.getvalue()
          and 'PASS B has A over both routes' in out.getvalue()
          and 'PASS A uses UDP to B' in out.getvalue(),
          out.getvalue()[-400:])

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
