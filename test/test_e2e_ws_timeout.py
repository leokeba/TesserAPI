"""Host test for e2e_ws.py against a WebSocket that dies mid-run.

Scenario (copied from test/test_run_files_timeout.py): setup in the e2e
scripts already guards bare HTTP, but a TimeoutError on a WebSocket
request after setup used to raise out of main() before the
`E2E pass=<n> fail=<n>` summary. The fake socket below answers setup,
then raises TimeoutError on the first upload request, as a board going
quiet mid-run would. time is faked so the 36 s idle-expiry sleep is a
no-op.

Usage:
  python3 test/test_e2e_ws_timeout.py
"""
import contextlib
import io
import json
import sys
import time as real_time

import conformance
import e2e_ws

raised = []  # (op, path) the fake socket died on, in order


class FakeWebSocket(e2e_ws.WebSocket):
    """Real WebSocket.request, but send()/message() are faked: the first
    upload send raises TimeoutError, so request()'s guard is exercised."""

    def __init__(self, host, path='/ws', port=80, timeout=5, headers=None):
        self.notifications = []
        self.frames = 1
        self.next_id = 1
        self._secure_calls = 0
        self._pending = None
        self._notif_idx = 0

    def send(self, text):
        req = json.loads(text)
        self._pending = req
        if req['op'] == 'upload' and 'size' in req and not raised:
            raised.append((req['op'], req['path']))
            raise TimeoutError('ws upload timed out')

    def message(self, timeout=3):
        req = self._pending or {}
        op, path, kw = req.get('op'), req.get('path'), {k: v for k, v in req.items()
                                                        if k not in ('id', 'op', 'path')}
        if op == 'upload' and kw.get('size') == 4096:
            body = {'received': 64, 'chunk': 64}
        elif op == 'upload':
            body = {'bytes': 5}
        elif op == 'sub' and path == '/lamp' and 'keys' in kw:
            body = {'on': False, 'brightness': 128}
        elif op == 'sub':
            body = 1
        elif op == 'unsub':
            body = 1
        elif op == 'set' and path == '/secure/secret':
            self._secure_calls += 1
            if self._secure_calls <= 2:
                return {'id': req.get('id'), 'status': 'unauthorized', 'body': None}
            body = kw.get('body')
        elif op == 'get' and path == '/demo/table':
            self.frames = 2
            body = [{'id': i, 'name': f'row{i}', 'gain': 0.5} for i in range(300)]
        else:
            body = True
        return {'id': req.get('id'), 'status': 'ok', 'body': body}

    def wait_notification(self, pred, timeout=3):
        # Cycle through distinct notifications so successive waits see
        # different values (the watch() case compares counters).
        cands = [{'op': 'change', 'path': '/lamp', 'body': {'brightness': 77}},
                 {'op': 'change', 'path': '/lamp', 'body': {'on': True, 'brightness': 128}},
                 {'op': 'change', 'path': '/demo', 'body': {'counter': 1}},
                 {'op': 'change', 'path': '/demo', 'body': {'counter': 2}},
                 {'op': 'change', 'path': '/demo', 'body': {'counter': 3}},
                 {'op': 'change', 'path': '/demo/ticks', 'body': 5},
                 {'op': 'event', 'path': '/demo/fired', 'body': {'n': 1}},
                 {'op': 'change', 'path': '/lamp/brightness', 'body': 5}]
        for i in range(len(cands)):
            j = (self._notif_idx + i) % len(cands)
            if pred(cands[j]):
                self._notif_idx = j + 1
                return cands[j]
        return None

    def close(self):
        pass


class FakeHttp:
    def __init__(self, base, timeout=10):
        self.base = base

    def call(self, op, path, query, body):
        if path == '/system/subscriptions':
            return 'ok', 0
        if path == '/secure/secret':
            return 'ok', 4
        return 'ok', True

    def raw(self, method, path, query=None, body=conformance.ABSENT, headers=None):
        return 200, b'{}', {}, 0.0


class FakeTime:
    @staticmethod
    def time():
        return real_time.time()

    @staticmethod
    def sleep(_seconds):
        pass


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    saved = (conformance.Http, e2e_ws.Http, e2e_ws.WebSocket, e2e_ws.time,
             conformance.run, conformance.run_files, sys.argv)
    conformance.Http = FakeHttp
    e2e_ws.Http = FakeHttp
    e2e_ws.WebSocket = FakeWebSocket
    e2e_ws.time = FakeTime
    conformance.run = lambda *a, **kw: None
    conformance.run_files = lambda *a, **kw: None
    sys.argv = ['e2e_ws.py', '127.0.0.1:1']
    out, escaped, code = io.StringIO(), None, None
    try:
        with contextlib.redirect_stdout(out):
            e2e_ws.main()
    except SystemExit as e:
        code = e.code
    except Exception as e:  # noqa: BLE001 - escaping is the failure under test
        escaped = e
    finally:
        (conformance.Http, e2e_ws.Http, e2e_ws.WebSocket, e2e_ws.time,
         conformance.run, conformance.run_files, sys.argv) = saved

    check('e2e_ws timeout: ws upload timeout becomes a FAIL check',
          escaped is None and code == 1 and 'E2E pass=' in out.getvalue()
          and 'FAIL ws upload open' in out.getvalue()
          and ('upload', '/files/blob') in raised,
          (escaped, code, raised, out.getvalue()[-400:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
