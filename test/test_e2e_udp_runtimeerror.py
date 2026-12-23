"""Host test for e2e_udp.py against a board that never replies over UDP.

Scenario (copied from test/test_e2e_udp_timeout.py): the fake board
answers HTTP setup, but FakeUdpClient.request() returns None (no reply),
so udp_client.Transport.envelope() raises RuntimeError('no reply').
That must fail the file-transfer check and reach the
`E2E pass=<n> fail=<n>` summary, not raise out of conformance.run_files()
and abort the run before the summary. run_files is left real here, so
the RuntimeError comes from the real Transport.envelope().

Usage:
  python3 test/test_e2e_udp_runtimeerror.py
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
no_reply = []  # (op, path) the fake client never answered, in order


class FakeHttp:
    def __init__(self, base, timeout=10):
        self.base = base

    def call(self, op, path, query, body):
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
        # No reply at all, as a board that has gone quiet over UDP.
        no_reply.append((op, path))
        return None

    def close(self):
        pass


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    saved = (conformance.Http, e2e_udp.Http, e2e_udp.UdpClient, conformance.run, sys.argv)
    conformance.Http = FakeHttp
    e2e_udp.Http = FakeHttp
    e2e_udp.UdpClient = FakeUdpClient
    conformance.run = lambda *a, **kw: None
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
        (conformance.Http, e2e_udp.Http, e2e_udp.UdpClient, conformance.run, sys.argv) = saved

    check('e2e_udp no-reply RuntimeError: missing UDP reply becomes a FAIL check',
          escaped is None and code == 1 and 'E2E pass=' in out.getvalue()
          and 'FAIL udp A files: transfer interrupted' in out.getvalue()
          and ('upload', '/files/blob') in no_reply,
          (escaped, code, no_reply, out.getvalue()[-400:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
