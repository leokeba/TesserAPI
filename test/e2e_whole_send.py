"""Repro for http-whole-reply-partial-send (needs the test/hardware board).

A whole (Content-Length) reply that cannot be sent must close the connection,
exactly like a chunked one does (DESIGN.md section 10.2). This script fills
the client's receive window by pipelining many small GETs on one keep-alive
connection without reading the replies; once the window is full the server's
blocking send() times out (SO_SNDTIMEO = 5 s, HTTPD_DEFAULT_CONFIG) and the
first failed whole reply must close the connection.

Phase 1: pipeline requests in rounds without reading, until the request
         budget or the time budget runs out. A round ends when a send stalls
         (the server stopped reading because it is blocked sending replies);
         the pause between rounds lets the server work through what it has.
Phase 2: stop sending and drain until the connection ends or the deadline.

PASS: the connection ended (reset or clean EOF) within the deadline and the
      board did not reboot. A reset is the expected post-fix signature:
      lwIP resets a close that leaves unread pipelined requests in its
      receive buffer, so the client sees ECONNRESET rather than a FIN.
FAIL: no end within the deadline (the pre-fix behaviour: the failed send is
      ignored and the session lingers; esp_http_server's select loop has no
      idle timeout, so even a healthy keep-alive connection stays open).
      If every drained byte forms complete replies, the window never filled
      and the run does not prove the mechanism (the script says so).

--refuse trips refuse() instead of the normal whole-reply path: it pipelines
          requests whose Host the firmware's strict mode rejects (rebind.invalid),
          so each is answered by http::refuse() with a 421 whole reply. The
          test firmware must have strict mode on (test/hardware enables it for
          this); the script first confirms a bad Host draws a 421, then floods
          exactly as above. This is the reproduction for
          http-refuse-ignores-send: before the fix a failed 421 send left the
          session open, after it the connection ends.

Standard library only.

Usage:
  python3 test/e2e_whole_send.py [--refuse] http://<board-ip>/api [deadline-seconds]
"""
import http.client
import json
import select
import socket
import sys
import time
import urllib.parse

N_REQUESTS = 30000      # request budget; the server's receive buffer caps each
                        # round far below this, it is headroom for big windows
PHASE1_BUDGET = 120.0   # seconds allowed to establish the pressure
ROUND_SEND_TIMEOUT = 8.0
ROUND_WAIT = 12.0


def uptime_ms(host, port):
    try:
        c = http.client.HTTPConnection(host, port, timeout=10)
        c.request('GET', '/system')
        r = c.getresponse()
        return json.loads(r.read()).get('uptimeMs')
    except (OSError, ValueError):
        return None


def parse_replies(buf):
    """Split the drained byte stream into whole replies.

    Returns (complete, corrupt) where complete is the number of full replies
    parsed from the start and corrupt says whether the stream then breaks:
    a reply that starts but never completes, or bytes that are not a reply
    at all. A failed whole send leaves such a tail (or a gap), so corrupt is
    the on-the-wire evidence that a send actually failed."""
    complete = 0
    i = 0
    while True:
        start = buf.find(b'HTTP/1.1 ', i)
        if start < 0:
            break
        endhdr = buf.find(b'\r\n\r\n', start)
        if endhdr < 0:
            return complete, True
        length = None
        for line in buf[start:endhdr].split(b'\r\n')[1:]:
            key, _, value = line.partition(b':')
            if key.strip().lower() == b'content-length':
                length = int(value)
        body_end = endhdr + 4 + (length or 0)
        if body_end > len(buf):
            return complete, True
        complete += 1
        i = body_end
    # No more status line: the tail is corrupt only if it is not empty.
    return complete, buf[i:] != b''


def main():
    argv = sys.argv[1:]
    refuse = '--refuse' in argv
    argv = [a for a in argv if a != '--refuse']
    if not argv:
        print(__doc__)
        return 2
    base = argv[0].rstrip('/')
    deadline = float(argv[1]) if len(argv) > 1 else 300.0
    p = urllib.parse.urlparse(base)
    host, port = p.hostname, p.port or 80
    path = (p.path.rstrip('/') + '/system/heap') or '/system/heap'

    # Sanity: the endpoint must answer with a small whole (Content-Length)
    # reply; a chunked one would exercise the other path.
    conn = http.client.HTTPConnection(host, port, timeout=10)
    conn.request('GET', path)
    r = conn.getresponse()
    body = r.read()
    if r.status != 200 or 'chunked' in r.getheader('Transfer-Encoding', ''):
        print(f'setup: {path} is not a small whole reply (status={r.status}): aborting')
        return 2
    length = int(r.getheader('Content-Length', len(body)))
    if length >= 2048:
        print(f'setup: {path} replies with {length} bytes (>= 2048, chunked path): aborting')
        return 2
    print(f'setup: {path} -> {r.status}, Content-Length={length} (whole path)')
    up_before = uptime_ms(host, port)

    # --refuse pipelines requests whose Host the firmware's strict mode
    # rejects, so each is answered by refuse() (421): the whole reply whose
    # failed send this script's mechanism must close. Confirm first that
    # refuse() is reachable, or the run would prove nothing. The host the
    # test firmware's allowHost turns down is rebind.invalid (network.cpp).
    host_hdr = host
    if refuse:
        probe = f'GET {path} HTTP/1.1\r\nHost: rebind.invalid\r\nConnection: close\r\n\r\n'.encode()
        ps = socket.create_connection((host, port), timeout=10)
        ps.sendall(probe)
        head = ps.recv(256)
        ps.close()
        if not head.startswith(b'HTTP/1.1 421'):
            print(f'setup: Host: rebind.invalid did not draw a 421 (got {head[:40]!r}): refuse() unreachable, aborting')
            return 2
        print('setup: Host: rebind.invalid -> 421 (refuse() reachable)')
        host_hdr = 'rebind.invalid'

    req = f'GET {path} HTTP/1.1\r\nHost: {host_hdr}\r\nConnection: keep-alive\r\n\r\n'.encode()
    s = socket.create_connection((host, port), timeout=10)
    # Best-effort cap on the receive buffer; the kernel may autotune it up to
    # a few MB, which only means more pipelined requests are needed.
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)

    t_end = time.time() + deadline
    t_p1_end = min(time.time() + PHASE1_BUDGET, t_end - 30.0)
    sent = 0
    blast_note = ''
    round_no = 0
    dead = True
    while sent < N_REQUESTS and time.time() < t_p1_end:
        round_no += 1
        s.settimeout(ROUND_SEND_TIMEOUT)
        while time.time() < t_p1_end:
            try:
                s.send(req)
                sent += 1
                dead = False
                if sent >= N_REQUESTS:
                    break
            except TimeoutError:
                blast_note = '; the server stopped reading (window full)'
                break
            except OSError as e:
                # The connection is gone (post-fix: the reset of a failed send).
                blast_note = f'; the connection ended mid-blast at request {sent + 1} ({e!r})'
                dead = True
                break
        if dead or sent >= N_REQUESTS or time.time() >= t_p1_end:
            break
        time.sleep(min(ROUND_WAIT, max(0.5, t_p1_end - time.time())))
    print(f'phase 1: pipelined {sent} requests in {round_no} round(s) without reading{blast_note}')

    # Phase 2: drain until the connection ends or the deadline. Both a reset
    # and a clean EOF count: with unread requests still queued on the server
    # side, lwIP answers a close with a reset.
    s.settimeout(None)
    buf = b''
    t2 = time.time()
    outcome = None
    ended_by = ''
    while time.time() < t_end:
        rset, _, _ = select.select([s], [], [], min(0.5, max(0.05, t_end - time.time())))
        if not rset:
            continue
        try:
            chunk = s.recv(65536)
        except ConnectionResetError:
            ended_by = 'reset'
            break
        except OSError as e:
            print(f'drain error: {e!r}')
            ended_by = 'error'
            break
        if not chunk:
            ended_by = 'EOF'
            break
        buf += chunk
    s.close()

    complete, corrupt = parse_replies(buf)
    dt = time.time() - t2
    up_after = uptime_ms(host, port)
    if up_before is not None and up_after is not None and up_after < up_before:
        print(f'FAIL board rebooted during the run (uptime {up_before} -> {up_after} ms): inconclusive')
        return 1
    # A reply whose send timed out with no room left in the socket buffer is
    # lost entirely, leaving a gap the byte stream alone cannot show: fewer
    # complete replies than requests sent. (Only meaningful when the run did
    # not end early: by the deadline every sent request has been answered.)
    lost = max(0, sent - complete - 10)
    print(f'phase 2: drained {len(buf)} bytes in {dt:.1f}s, '
          f'{complete} complete replies of {sent} sent'
          + (f', {lost} lost' if lost else '')
          + f', stream {"corrupt" if corrupt else "intact"}; ended by {ended_by or "deadline"}')
    if up_after is not None and up_before is not None:
        print(f'after: server still answers (uptime {up_before} -> {up_after} ms)')

    if ended_by in ('reset', 'EOF'):
        print(f'PASS the connection ended after a failed whole reply ({ended_by}, drained {len(buf)} bytes in {dt:.1f}s)')
        return 0
    if corrupt or lost:
        outcome = 'no end within the deadline, and replies were cut off or lost (a send failed but the connection was left open)'
    else:
        outcome = ('no end within the deadline, but every sent reply arrived complete: '
                   'the window never filled, so this run does not prove the mechanism')
    print(f'FAIL {outcome} ({dt:.1f}s draining)')
    return 1


if __name__ == '__main__':
    sys.exit(main())
