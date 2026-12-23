"""End-to-end test of WebSocket and subscriptions against test/hardware firmware.

Usage:
  python3 test/e2e_ws.py <board-ip>

Runs the conformance vectors over WebSocket, then subscriptions: change
notifications (from HTTP writes, watch() sampling and explicit changed()),
events, filters, intervals, unsubscribe and cleanup on disconnect. Standard
library only. Prints "E2E pass=<n> fail=<n>".
"""
import base64
import json
import os
import socket
import struct
import sys
import time

import conformance
from conformance import ABSENT, Http


class WebSocket:
    """Just enough RFC 6455 for text frames."""

    def __init__(self, host, path='/ws', port=80, timeout=5, headers=None):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        extra = ''.join(f'{k}: {v}\r\n' for k, v in (headers or {}).items())
        self.sock.sendall((f'GET {path} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\n'
                           f'Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n'
                           f'Sec-WebSocket-Version: 13\r\n{extra}\r\n').encode())
        head = b''
        while b'\r\n\r\n' not in head:
            chunk = self.sock.recv(1024)
            if not chunk:
                raise ConnectionError('handshake failed')
            head += chunk
        if b' 101 ' not in head.split(b'\r\n')[0]:
            raise ConnectionError(head.decode(errors='replace'))
        self.buf = head.split(b'\r\n\r\n', 1)[1]
        self.next_id = 1
        self.notifications = []

    def send(self, text):
        data = text.encode()
        mask = os.urandom(4)
        header = bytes([0x81])
        n = len(data)
        if n < 126:
            header += bytes([0x80 | n])
        elif n < 65536:
            header += bytes([0x80 | 126]) + struct.pack('>H', n)
        else:
            header += bytes([0x80 | 127]) + struct.pack('>Q', n)
        self.sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError('closed')
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv(self, timeout=3):
        self.sock.settimeout(timeout)
        b0, b1 = self._read(2)
        n = b1 & 0x7f
        if n == 126:
            n = struct.unpack('>H', self._read(2))[0]
        elif n == 127:
            n = struct.unpack('>Q', self._read(8))[0]
        payload = self._read(n)
        return b0 & 0x0f, bool(b0 & 0x80), payload

    def message(self, timeout=3):
        """The next text message, reassembled from its fragments; the number
        of frames it took is left in self.frames."""
        end = time.time() + timeout
        parts = None
        while time.time() < end:
            op, fin, payload = self.recv(max(0.05, end - time.time()))
            if op == 1:
                parts = [payload]
            elif op == 0 and parts is not None:
                parts.append(payload)
            else:
                continue
            if fin:
                self.frames = len(parts)
                return json.loads(b''.join(parts))
        raise TimeoutError

    def request(self, op, path, timeout=3, **kw):
        rid = self.next_id
        self.next_id += 1
        # A timeout or dropped connection must fail the caller's check,
        # not abort the run (conformance.run already guards its vectors
        # the same way). TimeoutError and ConnectionError are OSError
        # subclasses; the sentinel body keeps r.get('body', {}) safe.
        try:
            self.send(json.dumps({'id': rid, 'op': op, 'path': path, **kw}))
            end = time.time() + timeout
            while time.time() < end:
                msg = self.message(end - time.time())
                if msg.get('id') == rid:
                    return msg
                self.notifications.append(msg)
            raise TimeoutError(f'no reply to {op} {path}')
        except (OSError, json.JSONDecodeError):
            return {'id': rid, 'status': 'error', 'body': {}}

    def wait_notification(self, pred, timeout=3):
        for i, m in enumerate(self.notifications):
            if pred(m):
                return self.notifications.pop(i)
        end = time.time() + timeout
        while time.time() < end:
            try:
                msg = self.message(end - time.time())
            except OSError:  # TimeoutError, socket.timeout, ConnectionError
                break
            if pred(msg):
                return msg
            self.notifications.append(msg)
        return None

    def call(self, op, path, query, body):
        kw = dict(query)
        if body is not ABSENT:
            kw['body'] = body
        r = self.request(op, path, **kw)
        return r['status'], r.get('body')

    def close(self):
        try:
            self.sock.sendall(bytes([0x88, 0x80]) + os.urandom(4))
        except OSError:
            pass
        self.sock.close()


class DeadSocket:
    """Stand-in for a connection that failed: every request fails as a
    check (the error sentinel from WebSocket.request), nothing raises."""

    def __init__(self):
        self.notifications = []
        self.frames = 0

    def request(self, op, path, timeout=3, **kw):
        return {'status': 'error', 'body': {}}

    def wait_notification(self, pred, timeout=3):
        return None

    def close(self):
        pass


def main():
    host = sys.argv[1]
    http = Http(f'http://{host}/api')
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    def summary():
        print(f'E2E pass={sum(results)} fail={len(results) - sum(results)}')
        sys.exit(0 if all(results) else 1)

    def setup(name, fn):
        # As in e2e_nowtp.py: a transient timeout on a setup call must fail
        # this check and reach the summary, not abort with a traceback.
        # URLError is an OSError, as are socket.timeout/TimeoutError.
        try:
            return fn()
        except (OSError, json.JSONDecodeError) as e:
            check(f'setup: {name}', False, repr(e))
            return None

    def call(op, path, query, body):
        # As in e2e_http.py: a dead board must fail this check, not abort
        # the run. The ('error', None) sentinel fails the checks that
        # unpack it.
        try:
            return http.call(op, path, query, body)
        except (OSError, json.JSONDecodeError):
            return 'error', None

    def raw(method, path, query=None, body=ABSENT, headers=None):
        # As in e2e_http.py: the got=None sentinel short-circuits
        # `got == ... and json.loads(data)` guards.
        try:
            return http.raw(method, path, query, body, headers)
        except (OSError, json.JSONDecodeError) as e:
            return None, repr(e).encode(), {}, 0.0

    def connect(*args, **kw):
        # A refused connection must fail the checks that use it, not
        # abort the run: DeadSocket answers every request with the
        # error sentinel.
        try:
            return WebSocket(*args, **kw)
        except OSError as e:
            check('WebSocket connect', False, repr(e))
            return DeadSocket()

    def subs():
        return call('get', '/system/subscriptions', {}, ABSENT)[1]

    base_subs = setup('/system/subscriptions', subs)
    ws = setup('WebSocket connect', lambda: connect(host))
    if base_subs is None or ws is None:
        summary()
    conformance.run(ws, 'ws', check)
    conformance.run_files(conformance.envelope_sender(ws.request), 'ws files', check, size=20000)

    # A closed connection's upload is aborted at once: the path is free.
    c = connect(host)
    r = c.request('upload', '/files/blob', size=100)
    check('ws upload open', r.get('status') == 'ok', r)
    code, data, _, _ = raw('PUT', '/files/blob', None, b'x')
    check('busy while open', code == 503, (code, data))
    c.close()
    time.sleep(0.5)
    code, data, _, _ = raw('PUT', '/files/blob', None, b'x')
    check('free once closed', code == 200, (code, data))

    # An upload over a WebSocket connection that goes quiet without closing
    # (a browser tab dies mid-upload) must expire on its own once idle for
    # transferIdleMs: the keep-alive pump expires the session (the sink is
    # dropped without finish(), so the device is no longer Updating and the
    # path is free), and the quiet client's next chunk answers
    # timeout/idle. Copied from the closed-connection case above: open an
    # upload larger than one chunk with its first chunk included, stop
    # sending without closing, then observe over HTTP that the path frees
    # itself and a second upload opens.
    idle = connect(host)
    r = idle.request('upload', '/files/blob', size=4096,
                     data=base64.b64encode(b'x' * 64).decode())
    check('ws idle upload open', r.get('status') == 'ok' and r.get('body', {}).get('received') == 64, r)
    code, data, _, _ = raw('PUT', '/files/blob', None, b'x')
    check('idle upload busy', code == 503, (code, data))
    # Go quiet without closing: no chunk, no claim on the path by anyone
    # else (a new claim would take the transfer over even without the
    # pump, so it would not prove the pump expired it). transferIdleMs
    # (30 s) and keepAliveMs (15 s, pumped every 5 s) are defaults: the
    # firmware sets neither and neither is settable over the wire.
    time.sleep(36)  # transferIdleMs + one keep-alive period (5 s) + margin
    # The first client's next chunk, before any other claim: the pump
    # must have expired the session, so this answers timeout/idle
    # (without it, the chunk is accepted and the upload goes on).
    r = idle.request('upload', '/files/blob', offset=64,
                     data=base64.b64encode(b'y' * 64).decode(), timeout=10)
    check('ws idle upload expires on its own', r.get('status') == 'timeout' and
          r.get('body', {}).get('reason') == 'idle', r)
    # The path is free: a second upload opens and completes. (No node
    # exposes "Updating" over the wire in this firmware; the timeout/idle
    # above plus the free path are the observable proof the sink was
    # dropped without finish().)
    second = connect(host)
    r = second.request('upload', '/files/blob', size=5,
                       data=base64.b64encode(b'hello').decode())
    check('path free after idle expiry', r.get('status') == 'ok' and r.get('body') == {'bytes': 5}, r)
    second.close()
    idle.close()

    # Change notifications for writes made over another transport.
    r = ws.request('sub', '/lamp', keys='on,brightness')
    check('sub snapshot', r['status'] == 'ok' and r['body'] == {'on': False, 'brightness': 128}, r)
    check('subscription registered', subs() == base_subs + 1)
    call('set', '/lamp/brightness', {}, 77)
    n = ws.wait_notification(lambda m: m.get('op') == 'change')
    check('change from HTTP write', n == {'op': 'change', 'path': '/lamp', 'body': {'brightness': 77}}, n)
    call('set', '/lamp/label', {}, 'zz')  # filtered out by keys
    call('set', '/lamp', {}, {'on': True, 'brightness': 128, 'label': 'desk'})
    n = ws.wait_notification(lambda m: m.get('op') == 'change')
    check('patch notification, filtered', n and n['body'] == {'on': True, 'brightness': 128}, n)
    r = ws.request('unsub', '/lamp')
    check('unsub', r['body'] == 1, r)
    call('set', '/lamp/on', {}, False)
    check('nothing after unsub', ws.wait_notification(lambda m: m.get('op') == 'change', 0.5) is None)

    # watch(): the counter changes without anyone calling changed().
    call('set', '/demo/running', {}, True)
    r = ws.request('sub', '/demo', keys='counter', interval=300)
    n1 = ws.wait_notification(lambda m: m.get('op') == 'change')
    n2 = ws.wait_notification(lambda m: m.get('op') == 'change')
    t0 = time.time()
    n3 = ws.wait_notification(lambda m: m.get('op') == 'change')
    gap = time.time() - t0
    ok = n1 and n2 and n3 and n2['body']['counter'] > n1['body']['counter']
    check('watch() notifications', ok, (n1, n2, n3))
    check(f'interval respected ({gap * 1000:.0f} ms)', 0.2 <= gap <= 0.6, gap)
    ws.request('unsub', '/demo')

    # changed(): ticks are reported explicitly once per second.
    r = ws.request('sub', '/demo/ticks')
    n = ws.wait_notification(lambda m: m.get('path') == '/demo/ticks', 2.5)
    check('explicit changed()', n and isinstance(n['body'], int) and n['body'] > r['body'], (r, n))
    ws.request('unsub', '/demo/ticks')
    call('set', '/demo/running', {}, False)
    ws.notifications.clear()

    # Events, with and without "events": false.
    ws.request('sub', '/demo', keys='fired', events=True)
    call('set', '/demo/fire', {}, {'n': 1})
    n = ws.wait_notification(lambda m: m.get('op') == 'event')
    check('event', n == {'op': 'event', 'path': '/demo/fired', 'body': {'n': 1}}, n)
    ws.request('unsub', '/demo')
    ws.request('sub', '/demo', events=False)
    call('set', '/demo/fire', {}, 2)
    check('events: false', ws.wait_notification(lambda m: m.get('op') == 'event', 0.5) is None)

    # Subscriptions die with the connection.
    check('subscriptions while connected', subs() == base_subs + 1, subs())
    ws.close()
    time.sleep(0.5)
    check('dropped on disconnect', subs() == base_subs, subs())

    # Several clients at once.
    clients = [connect(host) for _ in range(3)]
    for c in clients:
        c.request('sub', '/lamp/brightness')
    call('set', '/lamp/brightness', {}, 5)
    got = [c.wait_notification(lambda m: m.get('op') == 'change') for c in clients]
    check('3 clients notified', all(g and g['body'] == 5 for g in got), got)
    call('set', '/lamp/brightness', {}, 128)
    for c in clients:
        c.close()
    time.sleep(0.5)
    check('all dropped', subs() == base_subs, subs())

    # Access control: the handshake's token authenticates the connection.
    def secure_write(c, v):
        r = c.request('set', '/secure/secret', body=v)
        c.close()
        return r
    r = secure_write(connect(host), 1)
    check('ws write without token -> unauthorized', r.get('status') == 'unauthorized', r)
    r = secure_write(connect(host, '/ws?token=wrong'), 2)
    check('ws wrong token -> unauthorized', r.get('status') == 'unauthorized', r)
    r = secure_write(connect(host, '/ws?token=test-token'), 3)
    check('ws ?token= -> ok', r.get('status') == 'ok' and r.get('body') == 3, r)
    r = secure_write(connect(host, headers={'Authorization': 'Bearer test-token'}), 4)
    check('ws bearer token -> ok', r.get('status') == 'ok' and r.get('body') == 4, r)
    check('ws reads stay open', call('get', '/secure/secret', {}, ABSENT) == ('ok', 4))
    time.sleep(0.5)

    # A reply larger than maxResponse (8 KB) streams as a fragmented message.
    call('set', '/demo/tableRows', {}, 300)
    c = connect(host)
    r = c.request('get', '/demo/table', timeout=10)
    rows = r.get('body') or []
    check(f'large reply streamed ({c.frames} frames)', r.get('status') == 'ok' and len(rows) == 300 and
          rows[299] == {'id': 299, 'name': 'row299', 'gain': 0.5} and c.frames > 1, (r.get('status'), c.frames))
    r = c.request('get', '/lamp/on')
    check('next reply after a streamed one', r.get('status') == 'ok' and c.frames == 1, r)
    c.close()
    call('set', '/demo/tableRows', {}, 0)

    # Plain HTTP can't subscribe.
    code, data, _, _ = raw('GET', '/lamp')
    summary()


if __name__ == '__main__':
    main()
