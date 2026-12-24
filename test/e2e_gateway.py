"""Two-board gateway test: board A mounts board B's tree as /peer and serves
it over HTTP and WebSocket, forwarding over ESP-NOW (test/hardware firmware
on both, same Wi-Fi network).

Usage:
  python3 test/e2e_gateway.py <ip-A> <ip-B>

Runs the conformance vectors through A's /peer prefix, then checks error
paths, the mirror, change notifications and events relayed to a WebSocket
client on A, B's discovery mount under /peers, subscriptions forwarded
through it, and file transfers relayed to B. Prints "E2E pass=<n> fail=<n>".
"""
import base64
import json
import os
import statistics
import sys
import time
import urllib.error

import conformance
from conformance import ABSENT, Http
from e2e_ws import DeadSocket, WebSocket


class Prefixed:
    """A transport whose paths all live under a prefix."""

    def __init__(self, transport, prefix):
        self.t = transport
        self.prefix = prefix

    def call(self, op, path, query, body):
        return self.t.call(op, self.prefix + path, query, body)


def main():
    ip_a, ip_b = sys.argv[1], sys.argv[2]
    a, b = Http(f'http://{ip_a}/api', timeout=15), Http(f'http://{ip_b}/api')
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
        except (OSError, urllib.error.URLError) as e:
            check(f'setup: {name}', False, repr(e))
            return None

    def raw(method, path, query=None, body=ABSENT, headers=None):
        # As in e2e_http.py: a dead board must fail this check, not abort
        # the run. The sentinel (got=None) short-circuits every
        # `got == ... and json.loads(data)` guard; data carries the error.
        try:
            return a.raw(method, path, query, body, headers)
        except (OSError, urllib.error.URLError) as e:
            return None, repr(e).encode(), {}, 0.0

    def connect(host):
        # A refused connection must fail the checks that use it, not
        # abort the run: DeadSocket answers every request with the
        # error sentinel (e2e_ws.WebSocket.request is guarded too).
        try:
            return WebSocket(host)
        except OSError as e:
            check('WebSocket connect', False, repr(e))
            return DeadSocket()

    mac_b = setup('B /net/mac', lambda: b.call('get', '/net/mac', {}, ABSENT)[1])
    if mac_b is None:
        summary()
    mounted = setup('mount B as /peer',
                    lambda: a.call('set', '/net/mount', {}, {'mac': mac_b, 'mirror': True, 'interval': 100}))
    if mounted is None:
        summary()
    status, body = mounted
    check('mount B as /peer', status == 'ok' or (body or {}).get('message') == 'already mounted', (status, body))

    # Mounting changed A's schema: A re-advertises its new hash on its own,
    # and B sees it in A's discovery metadata.
    mac_a = setup('A /net/mac', lambda: a.call('get', '/net/mac', {}, ABSENT)[1])
    hash_a = setup('A schema hash', lambda: json.loads(
        a.raw('GET', '/', {'view': 'hash'}, ABSENT, {'Authorization': 'Bearer test-token'})[1]))
    if mac_a is None or hash_a is None:
        summary()
    seen = None
    for _ in range(30):  # 1 s debounce, then the next announcement
        peers = setup('B /net/peers', lambda: b.call('get', '/net/peers', {}, ABSENT)[1])
        if peers is None:
            summary()
        peers = peers or []
        seen = next((p.get('tesser', {}).get('schema') for p in peers if p['mac'] == mac_a), None)
        if seen == hash_a:
            break
        time.sleep(0.5)
    check('A re-advertised after the mount', seen == hash_a, (seen, hash_a))

    conformance.run(Prefixed(a, '/peer'), 'gateway', check)

    # Error paths come back under the gateway's path.
    code, data, _, _ = raw('GET', '/peer/nope/x')
    check('remote 404 mapped', code == 404 and json.loads(data)['path'] == '/peer/nope', (code, data))
    code, data, _, _ = raw('PUT', '/peer/lamp/brightness', None, 999)
    check('remote 422 mapped', code == 422 and json.loads(data)['path'] == '/peer/lamp/brightness', (code, data))

    # Writes through the gateway land on B.
    a.call('set', '/peer/lamp/label', {}, 'gw')
    check('write lands on B', b.call('get', '/lamp/label', {}, ABSENT) == ('ok', 'gw'))
    a.call('set', '/peer/lamp/label', {}, 'desk')

    # The schema shows a mirrored remote node; its own schema is B's.
    _, schema = a.call('get', '/', {'view': 'schema', 'depth': 1}, ABSENT)
    stub = dict(schema['children']['peer'])
    advertised = stub.pop('schema', '')
    stub.pop('protocol', None)  # once B advertised (docs/DESIGN.md section 10.1.2)
    # The device's MAC once B announced itself (docs/DESIGN.md section 14.1).
    device_b = mac_b.replace(':', '')
    check('schema: remote', stub in ({'type': 'remote', 'mirror': True},
                                     {'type': 'remote', 'mirror': True, 'id': device_b}) and len(advertised) == 8,
          schema)
    _, remote_schema = a.call('get', '/peer/lamp/brightness', {'view': 'schema'}, ABSENT)
    check('schema: forwarded', remote_schema.get('max') == 255, remote_schema)

    # The mirror: B's state appears in A's own tree.
    b.call('set', '/lamp/brightness', {}, 33)
    time.sleep(0.6)
    _, top = a.call('get', '/', {'keys': 'peer'}, ABSENT)
    check('mirror in parent read', (top.get('peer') or {}).get('lamp', {}).get('brightness') == 33, top)

    # Subscribers on A get B's changes and events.
    ws = connect(ip_a)
    r = ws.request('sub', '/', keys='peer', interval=0)
    check('sub on gateway', r['status'] == 'ok', r)
    t0 = time.time()
    b.call('set', '/lamp/brightness', {}, 77)
    n = ws.wait_notification(lambda m: m.get('op') == 'change', 3)
    latency = (time.time() - t0) * 1000
    check('change relayed', n is not None and n['body']['peer']['lamp']['brightness'] == 77, n)
    print(f'     B write -> WebSocket on A: {latency:.0f} ms (B HTTP call included)')
    b.call('set', '/demo/fire', {}, 'ping')
    n = ws.wait_notification(lambda m: m.get('op') == 'event', 3)
    check('event relayed', n == {'op': 'event', 'path': '/peer/demo/fired', 'body': 'ping'}, n)
    ws.close()
    b.call('set', '/lamp/brightness', {}, 128)

    # Discovery: A mounted B under /peers, named after its NowTP name.
    name_b = 'tesser-' + mac_b.replace(':', '')[-4:]
    stub, peers = None, None
    for _ in range(20):
        _, peers = a.call('get', '/peers', {'view': 'schema', 'depth': 1}, ABSENT)
        stub = (peers.get('children') or {}).get(name_b)
        if stub:
            break
        time.sleep(0.5)
    check('B discovered under /peers',
          stub == {'type': 'remote', 'schema': advertised, 'id': device_b, 'protocol': 2}, peers)
    base = f'/peers/{name_b}'
    check('read through discovered B', a.call('get', base + '/lamp/label', {}, ABSENT) == ('ok', 'desk'))

    # Forwarded subscriptions: two WebSocket clients on A share one upstream
    # subscription to B, each with its own filter.
    ws1, ws2 = connect(ip_a), connect(ip_a)
    t0 = time.time()
    r1 = ws1.request('sub', base + '/lamp', keys='brightness', timeout=5)
    first_ms = (time.time() - t0) * 1000
    check('forwarded sub snapshot', r1.get('status') == 'ok' and r1.get('body') == {'brightness': 128}, r1)
    t0 = time.time()
    r2 = ws2.request('sub', base + '/lamp')
    shared_ms = (time.time() - t0) * 1000
    check('shared sub snapshot', r2.get('status') == 'ok' and r2['body'].get('label') == 'desk', r2)
    print(f'     forwarded sub: first {first_ms:.0f} ms (upstream), second {shared_ms:.0f} ms (from the copy)')
    b.call('set', '/lamp/brightness', {}, 55)
    n1 = ws1.wait_notification(lambda m: m.get('op') == 'change', 3)
    n2 = ws2.wait_notification(lambda m: m.get('op') == 'change', 3)
    check('forwarded change, filtered', n1 == {'op': 'change', 'path': base + '/lamp', 'body': {'brightness': 55}}, n1)
    check('forwarded change, shared', n2 == {'op': 'change', 'path': base + '/lamp', 'body': {'brightness': 55}}, n2)
    b.call('set', '/lamp/label', {}, 'fwd')
    n1 = ws1.wait_notification(lambda m: m.get('op') == 'change', 1)
    n2 = ws2.wait_notification(lambda m: m.get('op') == 'change', 3)
    check('keys filter applied', n1 is None, n1)
    check('other keys still relayed', n2 is not None and n2['body'] == {'label': 'fwd'}, n2)
    r = ws1.request('unsub', base + '/lamp')
    check('forwarded unsub', r.get('status') == 'ok' and r.get('body') == 1, r)
    ws1.close()
    ws2.close()
    b.call('set', '/lamp/label', {}, 'desk')
    b.call('set', '/lamp/brightness', {}, 128)

    # File transfers below a remote node are relayed to it: envelopes over
    # WebSocket on A, each reply deferred until B's comes...
    ws = connect(ip_a)
    relayed = conformance.envelope_sender(lambda op, path, **kw: ws.request(op, base + path, timeout=15, **kw))
    conformance.run_files(relayed, 'relayed ws files', check, size=20000)
    # ...and raw bytes over HTTP, which first asks B whether the path is a file.
    token = {'Authorization': 'Bearer test-token'}
    blob = os.urandom(30000)
    t0 = time.time()
    code, data, _, _ = raw('PUT', base + '/files/blob', None, blob, token)
    up = conformance.kbytes_per_s(len(blob), t0)
    check(f'relayed HTTP upload ({up:.1f} KB/s)', code == 200 and json.loads(data) == {'bytes': len(blob)},
          (code, data[:200]))
    t0 = time.time()
    code, data, headers, _ = raw('GET', base + '/files/blob', None, ABSENT, token)
    down = conformance.kbytes_per_s(len(blob), t0)
    check(f'relayed HTTP download ({down:.1f} KB/s)', code == 200 and data == blob and
          headers.get('Content-Length') == str(len(blob)), (code, len(data), headers))
    code, data, _, _ = raw('GET', base + '/files/file', {'filename': 'cal.json'}, ABSENT, token)
    check('relayed HTTP download with ?filename=', code == 200 and data == b'{"k":1}', (code, data))
    code, data, _, _ = raw('PUT', base + '/files/blob', None, os.urandom(40000), token)
    check('relayed refusal mapped', code == 413 and json.loads(data)['path'] == base + '/files/blob', (code, data))
    code, data, _, _ = raw('PUT', base + '/lamp/label', None, 'relay')
    check('not a file: forwarded as a set', code == 200 and b.call('get', '/lamp/label', {}, ABSENT) == ('ok', 'relay'),
          (code, data))
    # One transfer per remote node: B keeps one per client, and A is one.
    r = ws.request('upload', base + '/files/blob', size=4, timeout=15)
    check('relay holds B', r.get('status') == 'ok' and r['body'].get('received') == 0, r)
    code, data, _, _ = raw('GET', '/peer/files/blob', None, ABSENT, token)
    check('another transfer to B is busy', code == 200 and json.loads(data).get('message') ==
          'another transfer to this node is in progress', (code, data))
    check('reads of B go on', a.call('get', base + '/lamp/label', {}, ABSENT) == ('ok', 'relay'))
    r = ws.request('upload', base + '/files/blob', offset=0, data=base64.b64encode(b'abcd').decode(), timeout=15)
    check('the end frees B', r.get('status') == 'ok' and r.get('body') == {'bytes': 4}, r)
    ws.close()
    b.call('set', '/lamp/label', {}, 'desk')

    # Forwarded GET latency, end to end over HTTP + ESP-NOW.
    times = [raw('GET', '/peer/lamp')[3] for _ in range(10)]
    check('gateway GET latency probe', all(times), times)
    if all(times):
        print(f'     GET /peer/lamp via gateway: median {statistics.median(times):.0f} ms (B asked first if it is a file)')
    times = [raw('GET', '/peer/lamp', {'view': 'schema'})[3] for _ in range(10)]
    check('gateway schema latency probe', all(times), times)
    if all(times):
        print(f'     GET /peer/lamp?view=schema via gateway: median {statistics.median(times):.0f} ms (one round trip)')

    summary()


if __name__ == '__main__':
    main()
