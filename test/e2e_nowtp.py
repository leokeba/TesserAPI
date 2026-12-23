"""Two-board end-to-end test of the NowTP transport (test/hardware firmware on
both boards, same Wi-Fi network so they share a channel).

Usage:
  python3 test/e2e_nowtp.py http://<ip-A>/api http://<ip-B>/api

Board A relays requests to board B over ESP-NOW through its /net/remote
action; board B's HTTP API is used to check the effects independently. Runs
the conformance vectors in both directions. Prints "E2E pass=<n> fail=<n>".
"""
import json
import statistics
import sys
import time
import urllib.error

import conformance
from conformance import Http, NowtpRelay


def main():
    a, b = Http(sys.argv[1]), Http(sys.argv[2])
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    def summary():
        print(f'E2E pass={sum(results)} fail={len(results) - sum(results)}')
        sys.exit(0 if all(results) else 1)

    def setup(name, fn):
        # Setup calls are bare HTTP: a transient timeout must fail this
        # check and reach the summary, not abort the run with a traceback
        # (conformance.run() already guards its vectors the same way).
        # URLError is an OSError, as are socket.timeout/TimeoutError.
        try:
            return fn()
        except (OSError, urllib.error.URLError) as e:
            check(f'setup: {name}', False, repr(e))
            return None

    def call(transport, op, path, query, body):
        # As in e2e_http.py: a dead board must fail this check, not abort
        # the run. The ('error', None) sentinel fails the checks that
        # unpack it; callers must not index the body unchecked.
        try:
            return transport.call(op, path, query, body)
        except (OSError, json.JSONDecodeError, RuntimeError):
            # RuntimeError is NowtpRelay's non-ok relay status; a dead board
            # or a failed relay fails this check, not the whole run.
            return 'error', None

    mac_a = setup('A /net/mac', lambda: a.call('get', '/net/mac', {}, conformance.ABSENT)[1])
    mac_b = setup('B /net/mac', lambda: b.call('get', '/net/mac', {}, conformance.ABSENT)[1])
    if mac_a is None or mac_b is None:
        summary()
    print(f'     A={mac_a} B={mac_b}')
    peers = setup('A /net/peers', lambda: a.call('get', '/net/peers', {}, conformance.ABSENT)[1])
    if peers is None:
        summary()
    check('A discovered B', any(p['mac'] == mac_b for p in peers), peers)

    # B advertises its port and schema hash in discovery metadata.
    # view=hash is the schema hash the node advertises, for a client with full
    # access (the test firmware has Admin-only nodes, which others don't see).
    hash_b = setup('B schema hash', lambda: json.loads(
        b.raw('GET', '/', {'view': 'hash'}, conformance.ABSENT,
              {'Authorization': 'Bearer test-token'})[1]))
    if hash_b is None:
        summary()
    entry = None
    for _ in range(30):  # announcements repeat; give a fresh one time to arrive
        peers = setup('A /net/peers', lambda: a.call('get', '/net/peers', {}, conformance.ABSENT)[1])
        if peers is None:
            summary()
        entry = next((p for p in peers if p['mac'] == mac_b), None)
        if entry and entry.get('tesser', {}).get('schema') == hash_b:
            break
        time.sleep(0.5)
    check('B advertises its schema hash', entry and entry.get('tesser') == {'port': 84, 'schema': hash_b},
          (entry, hash_b))

    a_to_b = NowtpRelay(a, mac_b)
    b_to_a = NowtpRelay(b, mac_a)
    conformance.run(a_to_b, 'nowtp A->B', check)
    conformance.run(b_to_a, 'nowtp B->A', check)
    conformance.run_files(a_to_b.envelope, 'nowtp A->B files', check)

    # Effects are real: a write over ESP-NOW shows up in B's own HTTP API.
    call(a_to_b, 'set', '/lamp/label', {}, 'radio')
    check('write visible on B', call(b, 'get', '/lamp/label', {}, conformance.ABSENT) == ('ok', 'radio'))
    call(a_to_b, 'set', '/lamp/label', {}, 'desk')

    # A response spanning many ESP-NOW frames.
    status, schema = call(a_to_b, 'get', '/', {'view': 'schema'}, conformance.ABSENT)
    size = len(json.dumps(schema, separators=(',', ':'))) if isinstance(schema, dict) else 0
    check(f'fragmented response ({size} bytes)', status == 'ok' and size > 1000 and
          schema['children']['net']['children']['remote']['type'] == 'action', (status, size))

    # Unknown peer: the call fails as soon as NowTP reports the delivery
    # failed (reason send_failed, DESIGN.md §10.3), else when it times out.
    _, reply = call(a, 'set', '/net/remote', {}, {'mac': '02:00:00:00:00:01', 'op': 'get', 'path': '/',
                                                 'timeoutMs': 600})
    early = ((reply or {}).get('body') or {}).get('reason') == 'send_failed'
    check('unknown peer fails', bool(reply) and reply.get('status') == 'timeout' and
          (early or 550 <= reply.get('ms', 0)) and reply.get('ms', 0) <= 900,
          reply)

    # Latency as measured on board A (request out, response in).
    times = []
    for _ in range(20):
        _, reply = call(a, 'set', '/net/remote', {}, {'mac': mac_b, 'op': 'get', 'path': '/lamp'})
        times.append((reply or {}).get('ms', 0))
    check('20 round trips ok', len(times) == 20 and all(times))
    if all(times):
        print(f'     NowTP round trip A->B->A: median {statistics.median(times)} ms, max {max(times)} ms')

    # Subscriptions over NowTP: A subscribes to B; writes on B (over HTTP)
    # reach A as change notifications, events too.
    def notifications():
        return call(a, 'get', '/net/notifications', {}, conformance.ABSENT)[1] or {'count': 0}

    def wait_count(n, timeout=3):
        end = time.time() + timeout
        while time.time() < end:
            got = notifications()
            if got['count'] >= n:
                return got
            time.sleep(0.05)
        return notifications()

    subs_b = call(b, 'get', '/system/subscriptions', {}, conformance.ABSENT)[1] or 0
    start = notifications()['count']
    status, snap = call(a_to_b, 'sub', '/lamp', {'keys': 'brightness'}, conformance.ABSENT)
    check('sub over NowTP', status == 'ok' and snap == {'brightness': 128}, (status, snap))
    check('B holds the subscription',
          call(b, 'get', '/system/subscriptions', {}, conformance.ABSENT)[1] == subs_b + 1)
    t0 = time.time()
    call(b, 'set', '/lamp/brightness', {}, 66)
    got = wait_count(start + 1)
    latency = (time.time() - t0) * 1000
    check('change reaches A', (got or {}).get('last') == {'op': 'change', 'path': '/lamp', 'body': {'brightness': 66}}, got)
    print(f'     B write (HTTP) -> notification on A: {latency:.0f} ms, including both HTTP calls')
    call(b, 'set', '/lamp/brightness', {}, 128)
    wait_count(start + 2)
    status, removed = call(a_to_b, 'unsub', '/lamp', {}, conformance.ABSENT)
    check('unsub over NowTP', status == 'ok' and removed == 1, (status, removed))

    call(a_to_b, 'sub', '/demo', {'keys': 'fired'}, conformance.ABSENT)
    before = notifications()['count']
    call(b, 'set', '/demo/fire', {}, 'hello')
    got = wait_count(before + 1)
    check('event reaches A', (got or {}).get('last') == {'op': 'event', 'path': '/demo/fired', 'body': 'hello'}, got)
    call(a_to_b, 'unsub', '/demo', {}, conformance.ABSENT)
    check('B back to its subscriptions',
          call(b, 'get', '/system/subscriptions', {}, conformance.ABSENT)[1] == subs_b)

    # B trusts no NowTP peer: writes to /secure are refused, reads are fine.
    status, body = call(a_to_b, 'set', '/secure/secret', {}, 9)
    check('untrusted peer -> unauthorized', status == 'unauthorized', (status, body))
    status, body = call(a_to_b, 'get', '/secure/secret', {}, conformance.ABSENT)
    check('untrusted peer can read', status == 'ok', (status, body))

    stats = call(b, 'get', '/net/endpoint', {}, conformance.ABSENT)[1] or {}
    print(f'     B endpoint: {stats}')
    check('B dropped nothing', stats.get('dropped') == 0, stats)

    summary()


if __name__ == '__main__':
    main()
