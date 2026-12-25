"""Two-board end-to-end test of the UDP transport (test/hardware firmware on
both boards, on the same LAN as this machine).

Usage:
  python3 test/e2e_udp.py <ip-A> <ip-B> [broadcast address, default a.b.c.255]

Talks to both boards over UDP directly (test/udp_client.py) and through
their HTTP APIs: discovery, the conformance vectors and file transfers over
UDP, subscriptions, tokens and the peer level, broadcast writes, a gateway
forwarding over UDP, and switching the transport off and on at run time.
Prints "E2E pass=<n> fail=<n>".
"""
import json
import os
import statistics
import sys
import time
import urllib.error

import conformance
from conformance import ABSENT, Http
from udp_client import PORT, Transport, UdpClient

TOKEN = {'Authorization': 'Bearer test-token'}


def main():
    ip_a, ip_b = sys.argv[1], sys.argv[2]
    bcast = sys.argv[3] if len(sys.argv) > 3 else ip_a.rsplit('.', 1)[0] + '.255'
    a, b = Http(f'http://{ip_a}/api'), Http(f'http://{ip_b}/api')
    A, B = (ip_a, PORT), (ip_b, PORT)
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)
        return bool(cond)

    def summary():
        passed = sum(results)
        print(f'E2E pass={passed} fail={len(results) - passed}')
        sys.exit(0 if passed == len(results) else 1)

    def setup(name, fn):
        # As in e2e_nowtp.py: a transient timeout on a setup call must fail
        # this check and reach the summary, not abort with a traceback.
        # URLError is an OSError, as are socket.timeout/TimeoutError.
        try:
            return fn()
        except (OSError, urllib.error.URLError) as e:
            check(f'setup: {name}', False, repr(e))
            return None

    def call(board, op, path, query, body):
        # As in e2e_http.py: a dead board must fail this check, not abort
        # the run. The ('error', None) sentinel fails the checks that
        # unpack it; callers must not index the body unchecked.
        try:
            return board.call(op, path, query, body)
        except (OSError, json.JSONDecodeError, RuntimeError):
            # RuntimeError is defensive, for symmetry with e2e_nowtp.py:
            # call() only ever wraps Http boards here (the UDP Transport
            # goes through conformance.run/run_files, already guarded),
            # and Http.call() raises none today. Catch it anyway, so a
            # future transport or Http change fails this check instead
            # of aborting the run before the summary.
            return 'error', None

    def raw(board, method, path, query=None, body=ABSENT, headers=None):
        # As in e2e_http.py: the got=None sentinel short-circuits
        # `got == ... and json.loads(data)` guards.
        try:
            return board.raw(method, path, query, body, headers)
        except (OSError, json.JSONDecodeError) as e:
            return None, repr(e).encode(), {}, 0.0

    def get(board, path):
        status, body = call(board, 'get', path, {}, ABSENT)
        return body if status == 'ok' else None

    def udp_disable_then_wake():
        # Scenario: switch B's UDP off (UdpTransport::end() runs, its worker
        # task goes away, and the endpoint's onQueued hook must be cleared),
        # churn the heap so the freed worker TCB is reused, then fire the
        # endpoint's wake() directly through the /net/udp wake action. On a
        # build where end() leaves the hook installed, wake() calls
        # xTaskNotifyGive on the freed TCB; that is harmless while the chunk
        # sits free, but once another allocation reuses it the notify write
        # lands in live memory (crash/hang, or a corrupted allocation). On
        # the fixed branch wake() is a no-op and B still answers.
        #
        # Churn: each enable/disable cycle creates and deletes the worker
        # and receive tasks, freeing their TCB chunks. The blob below is
        # kept in RAM, so it still holds a reused chunk when wake() fires.
        # A 96-byte blob fits the freed TCB chunk (its notify value sits
        # at offset 92, the notify state just past the blob at 96, still
        # taskNOTIFICATION_RECEIVED from end()'s notify): when the blob
        # reuses the worker's TCB, each wake() increments byte 92 instead
        # of waking a task, and re-reading the blob catches the write.
        # Which free block the blob reuses varies with heap history, so
        # repeat the disable -> blob -> wake cycle: on the reverted build
        # one of them lands on the dead worker's TCB. On the fixed branch
        # every wake() is a no-op and every blob comes back untouched.
        blob = b'\x01' * 96
        for cycle in range(10):
            setup(f'udp_disable_then_wake: churn cycle {cycle} on',
                  lambda: b.call('set', '/net/udp/enabled', {}, True))
            time.sleep(0.3)
            setup(f'udp_disable_then_wake: churn cycle {cycle} off',
                  lambda: b.call('set', '/net/udp/enabled', {}, False))
            time.sleep(0.5)
            code, data, _, _ = raw(b, 'PUT', '/files/blob', None, blob,
                                   {'Content-Type': 'application/octet-stream'})
            if not check('udp_disable_then_wake: churn blob stored',
                         code == 200 and json.loads(data) == {'bytes': len(blob)}, (code, data[:80])):
                break
            # The wake() itself is the trigger: on the reverted build the
            # stale hook notifies the dead worker through the reused TCB.
            wakes = [call(b, 'set', '/net/udp/wake', {}, {}) for _ in range(3)]
            if not check('udp_disable_then_wake: wake() answers on a stopped endpoint',
                         all(status == 'ok' and woken is True for status, woken in wakes), wakes):
                break
            code, data, _, _ = raw(b, 'GET', '/files/blob')
            if not check('udp_disable_then_wake: churn blob untouched by wake()',
                         code == 200 and data == blob, (code, len(data) if data else data)):
                break
        check('udp_disable_then_wake: still off after the churn cycles',
              get(b, '/net/udp/enabled') is False)
        setup('udp_disable_then_wake: B /net/udp/enabled on',
              lambda: b.call('set', '/net/udp/enabled', {}, True))
        time.sleep(0.3)
        check('udp_disable_then_wake: UDP back on and answering',
              get(b, '/net/udp/enabled') is True)
    for board in (a, b):
        if setup(f'{board.base}: /net/udp/enabled',
                 lambda board=board: board.call('set', '/net/udp/enabled', {}, True)) is None:
            summary()
        if setup(f'{board.base}: /net/udp/peerAccess',
                 lambda board=board: board.call('set', '/net/udp/peerAccess', {}, 'public')) is None:
            summary()
    if os.environ.get('E2E_UDP_ONLY') == 'wake':
        udp_disable_then_wake()
        summary()
    client = UdpClient()

    # ---- discovery ------------------------------------------------------
    client.query((bcast, PORT))
    deadline = time.time() + 3
    while time.time() < deadline and not (A in client.adverts and B in client.adverts):
        client.pump(0.1)
    for label, board, addr in (('A', a, A), ('B', b, B)):
        ad = client.adverts.get(addr)
        mac = setup(f'{label} /net/mac', lambda board=board: get(board, '/net/mac').replace(':', ''))
        hash_ = setup(f'{label} schema hash', lambda board=board: json.loads(
            board.raw('GET', '/', {'view': 'hash'}, ABSENT, TOKEN)[1]))
        if mac is None or hash_ is None:
            summary()
        check(f'{label} answers a query with its advertisement',
              ad and ad.get('id') == mac and ad.get('name') == 'tesser-' + mac[-4:] and ad.get('schema') == hash_,
              (ad, mac, hash_))
    mac_a = setup('A /net/mac', lambda: get(a, '/net/mac').replace(':', ''))
    mac_b = setup('B /net/mac', lambda: get(b, '/net/mac').replace(':', ''))
    lan_a = setup('A /lan schema', lambda: json.loads(
        a.raw('GET', '/lan', {'view': 'schema', 'depth': 1})[1])['children'])
    lan_b = setup('B /lan schema', lambda: json.loads(
        b.raw('GET', '/lan', {'view': 'schema', 'depth': 1})[1])['children'])
    if mac_a is None or mac_b is None or lan_a is None or lan_b is None:
        summary()
    name_a, name_b = 'tesser-' + mac_a[-4:], 'tesser-' + mac_b[-4:]
    check('A mounted B under /lan', name_b in lan_a and lan_a[name_b].get('online', True), lan_a)
    check('B mounted A under /lan', name_a in lan_b and lan_b[name_a].get('online', True), lan_b)

    # ---- requests -------------------------------------------------------
    conformance.run(Transport(client, A), 'udp A', check)
    conformance.run(Transport(client, B), 'udp B', check)
    conformance.run_files(Transport(client, A).envelope, 'udp A files', check, size=20000)
    # A reply of many datagrams: the whole schema, as HTTP gives it.
    r = client.request(A, 'get', '/', view='schema')
    code, data, _, _ = raw(a, 'GET', '/', {'view': 'schema'})
    http_schema = json.loads(data) if code == 200 else {}
    size = len(json.dumps(http_schema))
    check(f'schema over UDP ({size} bytes) equals HTTP\'s', r and r['status'] == 'ok' and r['body'] == http_schema,
          r and r['status'])
    times = []
    for _ in range(30):
        t0 = time.time()
        r = client.request(A, 'get', '/lamp/on')
        times.append((time.time() - t0) * 1000)
    check(f'GET over UDP: median {statistics.median(times):.1f} ms, max {max(times):.1f} ms',
          r and r['status'] == 'ok')

    # ---- subscriptions --------------------------------------------------
    r = client.request(B, 'sub', '/lamp', keys='brightness')
    check('subscribe over UDP', r and r['status'] == 'ok' and r['body'] == {'brightness': 128}, r)
    call(b, 'set', '/lamp/brightness', {}, 99)
    note = client.take(lambda addr, e: addr == B and e.get('op') == 'change')
    check('change notification over UDP', note == {'op': 'change', 'path': '/lamp', 'body': {'brightness': 99}}, note)
    r = client.request(B, 'unsub', '/lamp')
    check('unsubscribe', r and r['status'] == 'ok' and r['body'] == 1, r)
    call(b, 'set', '/lamp/brightness', {}, 128)

    # ---- access ---------------------------------------------------------
    secret = get(a, '/secure/secret')
    r = client.request(A, 'set', '/secure/secret', body=secret)
    check('a public peer can\'t write /secure', r and r['status'] == 'unauthorized', r)
    r = client.request(A, 'auth', token='test-token')
    check('auth with the token: admin', r and r['body'] == {'access': 'admin'}, r)
    r = client.request(A, 'set', '/secure/secret', body=secret)
    check('an admin peer writes /secure', r and r['status'] == 'ok', r)
    r = client.request(A, 'auth', token='')
    check('signing out: public', r and r['body'] == {'access': 'public'}, r)
    call(a, 'set', '/net/udp/peerAccess', {}, 'user')
    r = client.request(A, 'set', '/secure/secret', body=secret)
    check('peerAccess user: authenticated without a token', r and r['status'] == 'ok', r)
    call(a, 'set', '/net/udp/peerAccess', {}, 'public')

    # ---- broadcast writes -----------------------------------------------
    client.messages.clear()
    # Three copies: broadcasts from this machine to the AP are lost in bursts.
    client.send((bcast, PORT), {'op': 'set', 'path': '/lamp/label', 'body': 'bcast'}, broadcast=True, copies=3)
    end = time.time() + 0.5
    while time.time() < end:
        client.pump(end - time.time())
    # Of the two boards: any other TesserAPI node on the LAN gets it too.
    replies = [e for addr, e in client.messages if 'status' in e and addr in (A, B)]
    check('a broadcast set from this machine reaches both boards',
          get(a, '/lamp/label') == 'bcast' and get(b, '/lamp/label') == 'bcast',
          (get(a, '/lamp/label'), get(b, '/lamp/label')))
    check('nobody answers it', not replies, replies)
    status, r = call(a, 'set', '/net/udp/broadcast', {}, {'path': '/lamp/label', 'value': 'fromA'})
    time.sleep(0.3)
    check('A\'s broadcast set lands on B, not on A',
          status == 'ok' and get(b, '/lamp/label') == 'fromA' and get(a, '/lamp/label') == 'bcast',
          (status, r, get(a, '/lamp/label'), get(b, '/lamp/label')))
    status, r = call(a, 'set', '/net/udp/broadcast', {}, {'path': '/lamp/label', 'value': 'desk', 'to': bcast,
                                                         'replies': True})
    boards = (f'{ip_a}:{PORT}', f'{ip_b}:{PORT}')
    ours = [x for x in r if x.get('from') in boards] if isinstance(r, list) else r
    check('replies collected from a directed broadcast',
          status == 'ok' and ours == [{'from': f'{ip_b}:{PORT}', 'status': 'ok'}], (status, r))
    call(a, 'set', '/lamp/label', {}, 'desk')
    check('labels restored', get(a, '/lamp/label') == 'desk' and get(b, '/lamp/label') == 'desk')

    # ---- gateway --------------------------------------------------------
    via = Http(f'http://{ip_a}/api/lan/{name_b}')
    conformance.run(via, 'gateway A->B over UDP', check)
    remote, direct = [], []
    for _ in range(15):
        remote.append(raw(via, 'GET', '/lamp/on')[3])
        direct.append(raw(a, 'GET', '/lamp/on')[3])
    check(f'GET through the gateway: median {statistics.median(remote):.0f} ms '
          f'(A itself {statistics.median(direct):.0f} ms)', True)
    blob = os.urandom(30000)
    t0 = time.time()
    code, data, _, _ = raw(via, 'PUT', '/files/blob', None, blob, TOKEN)
    up = conformance.kbytes_per_s(len(blob), t0)
    check(f'relayed HTTP upload over UDP ({up:.1f} KB/s)', code == 200 and json.loads(data) == {'bytes': len(blob)},
          (code, data))
    t0 = time.time()
    code, data, _, _ = raw(via, 'GET', '/files/blob', None, ABSENT, TOKEN)
    down = conformance.kbytes_per_s(len(blob), t0)
    check(f'relayed HTTP download over UDP ({down:.1f} KB/s)', code == 200 and data == blob, (code, len(data)))

    # ---- on and off at run time ------------------------------------------
    def online_on_a():
        code, data, _, _ = raw(a, 'GET', '/lan', {'view': 'schema', 'depth': 1, 'keys': name_b})
        if code != 200:
            return False
        return json.loads(data)['children'][name_b].get('online', True)

    setup('teardown: B /net/udp/enabled off', lambda: b.call('set', '/net/udp/enabled', {}, False))
    time.sleep(0.5)
    check('B switched off: offline on A at once (goodbye)', not online_on_a() and get(b, '/net/udp/enabled') is False)
    setup('teardown: B /net/udp/enabled on', lambda: b.call('set', '/net/udp/enabled', {}, True))
    time.sleep(0.5)
    check('B switched on: online on A again', online_on_a())
    # Switched off by a request over UDP itself; its reply may not get out.
    client.request(B, 'set', '/net/udp/enabled', timeout=1.5, body=False)
    time.sleep(0.3)
    check('switched off over UDP', get(b, '/net/udp/enabled') is False)
    setup('teardown: B /net/udp/enabled on again', lambda: b.call('set', '/net/udp/enabled', {}, True))
    r = client.request(B, 'get', '/lamp/on')
    check('back on: answers over UDP', r and r['status'] == 'ok', r)
    udp_disable_then_wake()
    stats_a, stats_b = get(a, '/net/udp/stats'), get(b, '/net/udp/stats')
    print(f'     A {stats_a}\n     B {stats_b}')
    client.close()

    summary()


if __name__ == '__main__':
    main()
