"""Host test for e2e_gateway.py's raw HTTP paths against a board that dies.

Scenario (copied from test/test_run_files_timeout.py): setup in the e2e
scripts already guards bare HTTP, but a TimeoutError on a raw transfer or
on the perf probe at the end of e2e_gateway.py used to raise out of main()
before the `E2E pass=<n> fail=<n>` summary. The fake board below answers
setup, then raises TimeoutError on the first raw file transfer and on the
perf-probe GETs, as a board going quiet mid-run would.

Usage:
  python3 test/test_e2e_gateway_timeout.py
"""
import contextlib
import io
import sys

import conformance
import e2e_gateway

MAC_A = '02:00:00:00:00:0a'
MAC_B = '02:00:00:00:00:0b'
NAME_B = 'tesser-' + MAC_B.replace(':', '')[-4:]
DEVICE_B = MAC_B.replace(':', '')
raised = []  # (method, path) the fake board died on, in order
connect_raised = []  # hosts whose first WebSocket connect failed


class FakeHttp:
    """Answers setup plausibly; dies on raw transfers and perf probes."""

    def __init__(self, base, timeout=10):
        self.base = base

    def call(self, op, path, query, body):
        if path == '/net/mac':
            return 'ok', MAC_B if self.base.endswith('2') else MAC_A
        if path == '/net/peers':
            return 'ok', [{'mac': MAC_A, 'tesser': {'schema': 'deadbeef'}}]
        if path == '/peers' and query.get('view') == 'schema':
            return 'ok', {'children': {NAME_B: {'type': 'remote', 'schema': 'deadbeef',
                                                'id': DEVICE_B, 'protocol': 2}}}
        if path == '/' and query.get('view') == 'schema':
            return 'ok', {'children': {'peer': {'type': 'remote', 'mirror': True,
                                                 'schema': 'deadbeef', 'id': DEVICE_B}}}
        if path == '/peer/lamp/brightness' and query.get('view') == 'schema':
            return 'ok', {'max': 255}
        if path == '/' and query.get('keys') == 'peer':
            return 'ok', {'peer': {'lamp': {'brightness': 33}}}
        return 'ok', {'brightness': 128, 'label': 'desk'}

    def raw(self, method, path, query=None, body=conformance.ABSENT, headers=None):
        if path.endswith('/files/blob') and method == 'PUT':
            raised.append(('PUT', path))
            raise TimeoutError('raw transfer timed out')
        if path == '/peer/lamp':
            raised.append(('GET', path))
            raise TimeoutError('perf probe timed out')
        if 'view' in (query or {}) and query['view'] == 'hash':
            return 200, b'"deadbeef"', {}, 0.0
        if path == '/peer/nope/x':
            return 404, b'{"path": "/peer/nope"}', {}, 0.0
        if path == '/peer/lamp/brightness':
            return 422, b'{"path": "/peer/lamp/brightness"}', {}, 0.0
        if path == '/peer/files/blob':
            return 200, b'{"message": "another transfer to this node is in progress"}', {}, 0.0
        return 200, b'{}', {}, 0.0


class FakeWebSocket:
    def __init__(self, host):
        if not connect_raised:
            connect_raised.append(host)
            raise ConnectionError('connect failed')

    def request(self, op, path, **kw):
        return {'status': 'ok', 'body': {'brightness': 128, 'label': 'desk',
                                         'received': 0, 'bytes': 4}}

    def wait_notification(self, pred, timeout=3):
        return None

    def close(self):
        pass


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    saved = (conformance.Http, e2e_gateway.Http, e2e_gateway.WebSocket, conformance.run,
             conformance.run_files, sys.argv)
    conformance.Http = FakeHttp
    e2e_gateway.Http = FakeHttp
    e2e_gateway.WebSocket = FakeWebSocket
    conformance.run = lambda *a, **kw: None
    conformance.run_files = lambda *a, **kw: None
    sys.argv = ['e2e_gateway.py', '127.0.0.1:1', '127.0.0.1:2']
    out, escaped, code = io.StringIO(), None, None
    try:
        with contextlib.redirect_stdout(out):
            e2e_gateway.main()
    except SystemExit as e:
        code = e.code
    except Exception as e:  # noqa: BLE001 - escaping is the failure under test
        escaped = e
    finally:
        (conformance.Http, e2e_gateway.Http, e2e_gateway.WebSocket, conformance.run,
         conformance.run_files, sys.argv) = saved

    check('e2e_gateway raw timeout: transfer timeout becomes a FAIL check',
          escaped is None and code == 1 and 'E2E pass=' in out.getvalue()
          and 'FAIL relayed HTTP upload' in out.getvalue()
          and 'FAIL gateway GET latency probe' in out.getvalue()
          and 'FAIL sub on gateway' in out.getvalue() and bool(connect_raised)
          and any(m == 'PUT' for m, _ in raised) and any(m == 'GET' for m, _ in raised),
          (escaped, code, raised, out.getvalue()[-400:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
