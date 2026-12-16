"""End-to-end test of failback dedupe on a real two-route link (docs/DESIGN.md
section 14.3, "Subscriptions follow"), with the test/hardware firmware on both
boards, on the same LAN as this machine and the same ESP-NOW channel.

Usage:
  python3 test/e2e_failback_dedupe.py <ip-A> <ip-B>

The hardware route of remote_change_mid_failback_relayed_once (test/
remote_cases.h) and remote_event_mid_failback_delivered_once: those reproduce
the double relay on the fake Net; this one shows it does not reach a client on
a real link.

Scenario: board A (gateway) mounts board B under /both over UDP and NowTP --
one node with a route each, UDP preferred (as in test/e2e_routes.py). A client
on this machine subscribes to B's lamp through A (/both/<B>/lamp, the
forwarded-subscription pattern of test/e2e_gateway.py) and counts every
notification it gets. B leaves the LAN (/net/udp/enabled false): A fails over
to NowTP and renews its upstream subscription there -- B keeps its old UDP
subscription beside it (rerouted() sends no Unsubscribe on a route that is
already down). B comes back: its first frames re-online A's preferred route
(markOnline, tens of ms after B's UDP is up) and A reroutes(), but B keeps its
NowTP subscription until A's Unsubscribe lands. A change in that window is
notified by B on both routes, and the frame that re-onlines UDP is checked for
its own notification after markOnline (datagram.cpp before remote.cpp), so a
gateway taking notifications from the route in use only can still relay the
change twice.

Two things the fake Net does not have, and what this script does about them:
- After the failover, A's upstream renews on NowTP within a second or so;
  until it lands, B holds no route to notify on and a change is lost. The
  host tests quiesce (net.run()) before changing for the same reason, so the
  script probes with changes until one is relayed -- the invariant is asserted
  from the change that is, and the probes are printed.
- The bench's UDP is lossy (AGENTS.md): after the failback A renews its
  upstream on UDP, retrying every 2 s, which can take seconds on air, and a
  mid-window change can lose its UDP copy while its NowTP copy is declined
  after the switch. A change that notifies nothing with its set accepted is
  re-fired with a fresh value up to three times and printed as lost -- a
  link loss, not a dedupe failure; a duplicate is always a failure.

The burst is fired back-to-back, no reads between sets: the sets reach B
about 45 ms apart from the moment the enable call returns, so the first ones
land across the window whatever its exact width. Every change must notify the
client at most once, and the re-fired ones exactly once; B's UDP stats delta
around the burst is printed as evidence of what the link carried.
"""
import json
import sys
import threading
import time

from conformance import ABSENT, Http
from e2e_ws import WebSocket


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    ip_a, ip_b = sys.argv[1], sys.argv[2]
    a, b = Http(f'http://{ip_a}/api'), Http(f'http://{ip_b}/api')
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    get = lambda board, path: board.call('get', path, {}, ABSENT)[1]  # noqa: E731

    def state(board, node):
        return json.loads(get(board, '/net/routes/state')).get(node, {})

    def wait(cond, seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            if cond():
                return True
            time.sleep(0.05)
        return cond()

    for board in (a, b):
        board.call('set', '/net/udp/enabled', {}, True)
    name_b = 'tesser-' + get(b, '/net/mac').replace(':', '')[-4:]
    base = f'/both/{name_b}'

    # ---- one node on A, a route per transport -----------------------------
    check('A has B over both routes', wait(lambda: state(a, name_b).get('routes') == 2, 12), state(a, name_b))
    check('A uses UDP to B', wait(lambda: state(a, name_b).get('route') == 'udp', 6), state(a, name_b))

    # ---- a client on A, subscribed to B's lamp through the node ------------
    ws = WebSocket(ip_a)
    r = ws.request('sub', base + '/lamp', timeout=5)
    check('forwarded sub on A', r.get('status') == 'ok', r)

    value = 10
    lost = []

    def set_lamp(v):
        # One set on B. The boards' HTTP is busy under load and a set can
        # time out: a set that did not land is not a change, so retry once.
        status, _ = b.call('set', '/lamp/brightness', {}, v)
        if status != 'ok':
            status, _ = b.call('set', '/lamp/brightness', {}, v)
        return status

    def peek(v, first_s, grace_s):
        pred = lambda m: (m.get('op') == 'change' and m.get('path') == base + '/lamp'  # noqa: E731
                          and (m.get('body') or {}).get('brightness') == v)
        n = ws.wait_notification(pred, first_s)
        dup = ws.wait_notification(pred, grace_s) if n is not None else None
        return n, dup

    def verify(tag, v, first_s=3.0, grace_s=0.5):
        # At most one notification for v; a duplicate is always a failure. A
        # change that notifies nothing with its set accepted fell in a
        # delivery gap: after the failback A renews its upstream on UDP and
        # the renewals retry every 2 s, which on the bench's lossy UDP takes
        # seconds (AGENTS.md) -- the host tests quiesce past this. Re-fire up
        # to three times with a fresh value (the same value would not be a
        # change) and require that one once.
        nonlocal value
        n, dup = peek(v, first_s, grace_s)
        if dup is not None:
            check(f'{tag}: no duplicate for brightness {v}', False, (n, dup))
            return
        got = v
        for _ in range(3):
            if n is not None:
                break
            value += 1
            set_lamp(value)
            lost.append((v, value))
            got = value
            n, dup = peek(value, first_s, grace_s)
            if dup is not None:
                check(f'{tag}: no duplicate for re-fired brightness {value}', False, (n, dup))
                return
        check(f'{tag}: one notification for brightness {got}', n is not None, n)

    def fire(count, tag, first_s=3.0, grace_s=0.5):
        # Sets on B, back to back: about 45 ms apart, nothing read between.
        nonlocal value
        vals = []
        for _ in range(count):
            value += 1
            vals.append((value, set_lamp(value)))
        for i, (v, status) in enumerate(vals):
            if status != 'ok':
                check(f'{tag} {i}: set accepted', False, status)
                continue
            verify(f'{tag} {i}', v, first_s, grace_s)
        return vals

    value += 1
    set_lamp(value)
    verify('over UDP', value)

    # ---- B leaves the LAN: A fails over to NowTP ----------------------------
    b.call('set', '/net/udp/enabled', {}, False)
    check('failover to NowTP', wait(lambda: state(a, name_b).get('route') == 'nowtp', 6), state(a, name_b))
    # A's upstream renews on NowTP; until it lands B holds no route to notify
    # on (see the module docstring). Probe until a change is relayed.
    relayed = None
    for _ in range(4):
        value += 1
        set_lamp(value)
        n, dup = peek(value, 3.0, 0.3)
        if dup is not None:
            check(f'over NowTP: one notification for brightness {value}', False, (n, dup))
            relayed = value
            break
        if n is not None:
            relayed = value
            break
        print(f'     probe {value}: not relayed, the upstream is renewing on NowTP')
    check('over NowTP: a change relayed', relayed is not None, relayed)

    # ---- B comes back: a burst across the switch ----------------------------
    udp0 = get(b, '/net/udp/stats')
    timeline = []
    stop = threading.Event()
    t_start = time.time()

    def poller():
        while not stop.is_set():
            timeline.append((time.time(), state(a, name_b).get('route')))
            time.sleep(0.05)

    th = threading.Thread(target=poller)
    th.start()
    try:
        b.call('set', '/net/udp/enabled', {}, True)
        fire(6, 'mid-failback', first_s=2.0, grace_s=0.3)
    finally:
        stop.set()
        th.join()
    flip = next((t for t, r in timeline if r == 'udp'), None)
    udp1 = get(b, '/net/udp/stats')
    delta = {k: udp1.get(k, 0) - udp0.get(k, 0) for k in ('sent', 'retransmits', 'failed', 'dropped')}
    print(f"     A's route across the burst: "
          f"{' -> '.join(dict.fromkeys(r for _, r in timeline))}; switch seen at "
          f"+{flip - t_start:.2f}s; B's UDP delta: {delta}")
    check('failback to UDP', wait(lambda: state(a, name_b).get('route') == 'udp', 8), state(a, name_b))

    value += 1
    set_lamp(value)
    verify('settled', value)
    ws.close()
    if lost:
        print(f'     lost on the link, re-fired (a link loss, not a dedupe failure): {lost}')

    passed = sum(results)
    print(f'E2E pass={passed} fail={len(results) - passed}')
    return 0 if passed == len(results) else 1


if __name__ == '__main__':
    sys.exit(main())