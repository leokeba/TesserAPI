"""Host test for e2e_udp.py's call() wrapper against an Http that dies.

Scenario (copied from test/test_e2e_udp_timeout.py): the fake board
answers setup and the UDP-side checks, but FakeHttp.call() raises
RuntimeError on a `get /lamp/label` routed through e2e_udp.call() (the
`get()` helper). As with e2e_nowtp.py's call(), that must fail the
affected check and reach the `E2E pass=<n> fail=<n>` summary, not raise
out of main() before the summary. e2e_udp.call() currently catches only
(OSError, json.JSONDecodeError); conformance.Http.call() raises neither
RuntimeError today, so this is defensive, for symmetry with
e2e_nowtp.py:44-51 (whose transports do raise it).

Usage:
  python3 test/test_e2e_udp_call_runtimeerror.py
"""
import contextlib
import io
import json
import sys

import conformance
import e2e_udp

MAC_A = '02:00:00:00:00:0a'
MAC_B = '02:00:00:00:00:0b'
NAME_A = 'tesser-' + MAC_A.replace(':', '')[-4:]
NAME_B = 'tesser-' + MAC_B.replace(':', '')[-4:]
raised = []  # (op, path) the fake board died on, in order


class FakeHttp:
    def __init__(self, base, timeout=10):
        self.base = base

    def call(self, op, path, query, body):
        if op == 'get' and path == '/lamp/label':
            raised.append((op, path))
            raise RuntimeError('fake Http died on /lamp/label')
        if path == '/net/mac':
            return 'ok', MAC_A if ':1' in self.base else MAC_B
        if path == '/secure/secret':
            return 'ok', 42
        return 'ok', True

    def raw(self, method, path, query=None, body=conformance.ABSENT, headers=None):
        if 'view' in (query or {}) and query['view'] == 'hash':
            return 200, b'"deadbeef"', {}, 0.0
        if path == '/lan' and (query or {}).get('view') == 'schema':
            other = NAME_B if ':1' in self.base else NAME_A
            return 200, json.dumps({'children': {other: {'online': True}}}).encode(), {}, 0.0
        if path == '/lan':
            return 200, json.dumps({'children': {NAME_B: {'online': True}}}).encode(), {}, 0.0
        return 200, b'{}', {}, 1.0


class FakeUdpClient:
    def __init__(self):
        self.adverts = {(ip, e2e_udp.PORT): {'id': MAC_A.replace(':', ''), 'name': NAME_A, 'schema': 'deadbeef'}
                        for ip in ('127.0.0.1:1', '127.0.0.1:2')}
        self.messages = []

    def query(self, addr):
        pass

    def pump(self, timeout):
        pass

    def send(self, addr, fields, broadcast=False, copies=1):
        pass

    def take(self, pred):
        return {'op': 'change', 'path': '/lamp', 'body': {'brightness': 99}}

    def request(self, addr, op, path=None, timeout=5.0, **fields):
        if op == 'sub':
            return {'status': 'ok', 'body': {'brightness': 128}}
        return {'status': 'ok', 'body': {'access': 'admin'}}

    def close(self):
        pass


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    saved = (conformance.Http, e2e_udp.Http, e2e_udp.UdpClient, conformance.run,
             conformance.run_files, sys.argv)
    conformance.Http = FakeHttp
    e2e_udp.Http = FakeHttp
    e2e_udp.UdpClient = FakeUdpClient
    conformance.run = lambda *a, **kw: None
    conformance.run_files = lambda *a, **kw: None
    sys.argv = ['e2e_udp.py', '127.0.0.1:1', '127.0.0.1:2']
    out, escaped, code = io.StringIO(), None, None
    try:
        with contextlib.redirect_stdout(out):
            e2e_udp.main()
    except SystemExit as e:
        code = e.code
    except Exception as e:  # noqa: BLE001 - escaping is the failure under test
        escaped = e
    finally:
        (conformance.Http, e2e_udp.Http, e2e_udp.UdpClient, conformance.run,
         conformance.run_files, sys.argv) = saved

    # call() catching RuntimeError returns ('error', None), so get()
    # yields None and the broadcast-label check FAILs instead of the
    # RuntimeError escaping out of main() before the summary.
    check('e2e_udp call RuntimeError: Http RuntimeError becomes a FAIL check',
          escaped is None and code == 1 and 'E2E pass=' in out.getvalue()
          and 'FAIL a broadcast set from this machine reaches both boards' in out.getvalue()
          and ('get', '/lamp/label') in raised,
          (escaped, code, raised, out.getvalue()[-400:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
