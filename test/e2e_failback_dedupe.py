"""End-to-end test of failback dedupe on a real two-route link (docs/DESIGN.md
section 14.3, "Subscriptions follow"), with the test/hardware firmware on both
boards, on the same LAN as this machine and the same ESP-NOW channel.

Usage:
  python3 test/e2e_failback_dedupe.py <ip-A> <ip-B>

The hardware route of remote_change_mid_failback_relayed_once and
remote_event_mid_failback_delivered_once (test/remote_cases.h): those
reproduce the double relay on the fake Net; this one shows it does not reach
a client on a real link, for changes and for events.

Scenario: board A (gateway) mounts board B under /both over UDP and NowTP --
one node with a route each, UDP preferred (as in test/e2e_routes.py). A client
on this machine subscribes to B's lamp and to B's fired-event leaf through A
(/both/<B>/..., the forwarded-subscription pattern of test/e2e_gateway.py) and
counts every notification it gets. B leaves the LAN (/net/udp/enabled false):
A fails over to NowTP and renews its upstream subscriptions there -- B keeps
its old UDP subscriptions beside them (rerouted() sends no Unsubscribe on a
route that is already down). B comes back: its first frames re-online A's
preferred route (markOnline, tens of ms after B's UDP is up) and A reroutes(),
but B keeps its NowTP subscriptions until A's Unsubscribes land. A change or
an event in that window is notified by B on both routes, and the frame that
re-onlines UDP is checked for its own notification after markOnline
(datagram.cpp before remote.cpp), so a gateway taking notifications from the
route in use only can still relay twice.

The burst is fired back-to-back, changes and events interleaved, no reads
between sets: the sets reach B about 45 ms apart from the moment the enable
call returns, so the first ones land across the window whatever its exact
width. Every change must notify the client at most once and every event at
most once; a duplicate is always a failure.

Two things the fake Net does not have, and what this script does about them:
- After the failover, A's upstream renews on NowTP within a second or so;
  until it lands, B holds no route to notify on and a change is lost. The
  host tests quiesce (net.run()) before changing for the same reason, so the
  script probes with changes until one is relayed -- the invariant is asserted
  from the change that is, and the probes are printed.
- The bench's UDP is lossy (AGENTS.md): after the failback A renews on UDP,
  retrying every 2 s, which can take seconds on air, and a mid-window change
  can lose its UDP copy while its NowTP copy is declined after the switch. A
  change that notifies nothing with its set accepted is re-fired with a fresh
  value up to three times and printed as lost -- a link loss, not a dedupe
  failure. B's UDP stats delta around the burst is printed as evidence of
  what the link carried.
"""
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
        body = get(board, '/net/routes/state')
        return body.get(node, {}) if isinstance(body, dict) else {}

    def wait(cond, seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            if cond():
                return True
            time.sleep(0.05)
        return cond()

    def set_on(board, path, value):
        # One set on a board. The boards' HTTP is busy under load and a set
        # can time out: a set that did not land is not a change, so retry once.
        status, _ = board.call('set', path, {}, value)
        if status != 'ok':
            status, _ = board.call('set', path, {}, value)
        return status

    check('A: UDP on', set_on(a, '/net/udp/enabled', True) == 'ok')
    check('B: UDP on', set_on(b, '/net/udp/enabled', True) == 'ok')

    name_b = 'tesser-' + get(b, '/net/mac').replace(':', '')[-4:]
    base = f'/both/{name_b}'
    lamp_path = base + '/lamp'
    event_path = base + '/demo/fired'

    # ---- one node on A, a route per transport -----------------------------
    check('A has B over both routes', wait(lambda: state(a, name_b).get('routes') == 2, 12), state(a, name_b))
    check('A uses UDP to B', wait(lambda: state(a, name_b).get('route') == 'udp', 6), state(a, name_b))

    # ---- a client on A, subscribed through the node ------------------------
    ws = WebSocket(ip_a)
    r = ws.request('sub', lamp_path, timeout=5)
    check('forwarded sub on A', r.get('status') == 'ok', r)
    r = ws.request('sub', event_path, timeout=5)
    check('event sub on A', r.get('status') == 'ok', r)

    value = 10
    ev = 0
    lost = []

    def peek(match, first_s, grace_s):
        n = ws.wait_notification(match, first_s)
        dup = ws.wait_notification(match, grace_s) if n is not None else None
        return n, dup

    def change_match(v):
        return lambda m: (m.get('op') == 'change' and m.get('path') == lamp_path
                          and (m.get('body') or {}).get('brightness') == v)

    def event_match(p):
        return lambda m: m.get('op') == 'event' and m.get('path') == event_path and m.get('body') == p

    def delivered(tag, val, match, re_fire, first_s, grace_s):
        # At most one notification for val; a duplicate is always a failure.
        # Nothing with the set accepted: a delivery gap (see the docstring) --
        # re-fire up to three times with a fresh value (the same value would
        # not be a change) and require that one once.
        orig = val
        n, dup = peek(match, first_s, grace_s)
        if dup is not None:
            check(f'{tag}: no duplicate for {val}', False, (n, dup))
            return
        for _ in range(3):
            if n is not None:
                break
            val, match = re_fire()
            lost.append((orig, val))
            n, dup = peek(match, first_s, grace_s)
            if dup is not None:
                check(f'{tag}: no duplicate for re-fired {val}', False, (n, dup))
                return
        check(f'{tag}: one notification for {val}', n is not None, n)

    def verify_change(tag, v, first_s=3.0, grace_s=0.5):
        def re_fire():
            nonlocal value
            value += 1
            set_on(b, '/lamp/brightness', value)
            return value, change_match(value)
        delivered(tag, v, change_match(v), re_fire, first_s, grace_s)

    def verify_event(tag, p, first_s=3.0, grace_s=0.5):
        def re_fire():
            nonlocal ev
            ev += 1
            p = f'ev-{ev}'
            set_on(b, '/demo/fire', p)
            return p, event_match(p)
        delivered(tag, p, event_match(p), re_fire, first_s, grace_s)

    def fire_burst(n_changes, n_events, tag, first_s, grace_s):
        # Sets and fires on B, back to back, interleaved: about 45 ms apart,
        # nothing read between, so the first ones land across the window.
        nonlocal value, ev
        items = []
        for i in range(max(n_changes, n_events)):
            if i < n_changes:
                value += 1
                items.append(('change', value, set_on(b, '/lamp/brightness', value)))
            if i < n_events:
                ev += 1
                items.append(('event', f'ev-{ev}', set_on(b, '/demo/fire', f'ev-{ev}')))
        for i, (kind, val, status) in enumerate(items):
            if status != 'ok':
                check(f'{tag} {i}: {kind} set accepted', False, status)
            elif kind == 'change':
                verify_change(f'{tag} {i}', val, first_s, grace_s)
            else:
                verify_event(f'{tag} {i}', val, first_s, grace_s)
        return items

    value += 1
    set_on(b, '/lamp/brightness', value)
    verify_change('over UDP', value)

    # ---- B leaves the LAN: A fails over to NowTP ----------------------------
    st = set_on(b, '/net/udp/enabled', False)
    check('B leaves the LAN', st == 'ok', st)
    check('failover to NowTP', wait(lambda: state(a, name_b).get('route') == 'nowtp', 6), state(a, name_b))
    # A's upstream renews on NowTP; until it lands B holds no route to notify
    # on (see the module docstring). Probe until a change is relayed.
    relayed = None
    for _ in range(4):
        value += 1
        set_on(b, '/lamp/brightness', value)
        n, dup = peek(change_match(value), 3.0, 0.3)
        if dup is not None:
            check(f'over NowTP: no duplicate for brightness {value}', False, (n, dup))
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
        st = set_on(b, '/net/udp/enabled', True)
        check('B comes back', st == 'ok', st)
        fire_burst(6, 4, 'mid-failback', first_s=2.0, grace_s=0.3)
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
    set_on(b, '/lamp/brightness', value)
    verify_change('settled', value)
    ws.close()
    if lost:
        print(f'     lost on the link, re-fired (a link loss, not a dedupe failure): {lost}')

    passed = sum(results)
    print(f'E2E pass={passed} fail={len(results) - passed}')
    return 0 if passed == len(results) else 1


if __name__ == '__main__':
    sys.exit(main())