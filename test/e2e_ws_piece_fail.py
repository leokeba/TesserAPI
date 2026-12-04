"""Repro for ws-envelope-end-piece-after-failure (needs the test/hardware board).

A streamed WebSocket reply goes out as a fragmented message, one frame per
piece (DESIGN.md section 10.1). When a piece cannot be sent - lwIP's
SO_SNDTIMEO is 5 s and the client's receive window can stay full longer than
that - nothing must go out on the connection any more and it is closed,
exactly like a chunked HTTP reply's failed piece (section 10.2).

This script fills the client's receive window by pipelining GETs of the
~13 KB /demo/table list on one connection without reading; once the window
is full a streamed piece times out and the connection must end. Before the
fix, the session stayed open with the client waiting for fragments of a
message that never gets its FIN frame.

PASS: the connection ended (reset or clean EOF) within the deadline, with
      evidence that a streamed reply was in flight - at least one complete
      /demo/table reply, or a message cut off mid-stream in the drained bytes
      (the on-the-wire proof that pieces went out and then stopped) - and the
      board did not reboot. The client's 4 KB window can cap delivery below
      one whole 13 KB reply, so the cut-off tail counts as evidence too.
FAIL: no end within the deadline (the pre-fix behaviour), or no streamed
      reply at all (the window never filled; the run does not prove it).

Standard library only.

Usage:
  python3 test/e2e_ws_piece_fail.py <board-ip> [deadline-seconds]
"""
import http.client
import json
import select
import socket
import sys
import time

from e2e_ws import WebSocket

N_PER_ROUND = 32        # requests per round; the window caps it far below
MAX_ROUNDS = 15
ROUND_SEND_TIMEOUT = 8.0
ROUND_WAIT = 2.0
PHASE1_BUDGET = 30.0


def uptime_ms(host):
    try:
        c = http.client.HTTPConnection(host, 80, timeout=10)
        c.request('GET', '/api/system')
        r = c.getresponse()
        return json.loads(r.read()).get('uptimeMs')
    except (OSError, ValueError):
        return None


def frames(buf):
    """The whole WS frames in `buf`, as (opcode, fin, payload).

    Server to client frames are unmasked. Stops at a frame whose declared
    length runs past the end of the buffer: that partial frame is itself
    evidence of a send that failed mid-frame."""
    out = []
    i = 0
    while i + 2 <= len(buf):
        b0, b1 = buf[i], buf[i + 1]
        n = b1 & 0x7F
        off = 2
        if n == 126:
            if i + 4 > len(buf):
                break
            n = int.from_bytes(buf[i + 2:i + 4], 'big')
            off = 4
        elif n == 127:
            if i + 10 > len(buf):
                break
            n = int.from_bytes(buf[i + 2:i + 10], 'big')
            off = 10
        if i + off + n > len(buf):
            break
        out.append((b0 & 0x0F, bool(b0 & 0x80), buf[i + off:i + off + n]))
        i += off + n
    return out


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    host = sys.argv[1]
    deadline = float(sys.argv[2]) if len(sys.argv) > 2 else 60.0

    # Setup: fill the list so a GET /demo/table is a large streamed reply.
    ws = WebSocket(host, timeout=10)
    ws.request('set', '/demo/tableRows', body=300, timeout=15)
    probe = ws.request('get', '/demo/table', timeout=20)
    if probe.get('status') != 'ok' or getattr(ws, 'frames', 0) < 2:
        print(f'setup: /demo/table is not a multi-frame streamed reply '
              f'(status={probe.get("status")}, frames={getattr(ws, "frames", 0)}): aborting')
        return 2
    size = len(json.dumps(probe))
    print(f'setup: GET /demo/table -> {size} B in {ws.frames} frames (streamed path)')
    up_before = uptime_ms(host)

    # Pressure: pipeline large streamed replies on the same connection
    # without reading, until the client's receive window is full.
    ws.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    t_end = time.time() + deadline
    t_p1_end = min(time.time() + PHASE1_BUDGET, t_end - 20.0)
    sent_ids = []
    blast_note = ''
    dead = False
    for round_no in range(1, MAX_ROUNDS + 1):
        if time.time() >= t_p1_end:
            break
        ws.sock.settimeout(ROUND_SEND_TIMEOUT)
        while time.time() < t_p1_end and len(sent_ids) < N_PER_ROUND * round_no:
            rid = ws.next_id
            ws.next_id += 1
            try:
                ws.send(json.dumps({'id': rid, 'op': 'get', 'path': '/demo/table'}))
                sent_ids.append(rid)
            except TimeoutError:
                blast_note = '; the server stopped reading (window full)'
                dead = True
                break
            except OSError as e:
                blast_note = f'; the connection ended mid-blast after {len(sent_ids)} requests ({e!r})'
                dead = True
                break
        if dead:
            break
        time.sleep(min(ROUND_WAIT, max(0.5, t_p1_end - time.time())))
    print(f'phase 1: pipelined {len(sent_ids)} GETs of /demo/table without reading{blast_note}')

    # Drain until the connection ends or the deadline. Both a reset and a
    # clean EOF count: with unread requests still queued on the server side,
    # lwIP answers a close with a reset.
    ws.sock.settimeout(None)
    buf = b''
    t2 = time.time()
    ended_by = ''
    while time.time() < t_end:
        rset, _, _ = select.select([ws.sock], [], [], min(0.5, max(0.05, t_end - time.time())))
        if not rset:
            continue
        try:
            chunk = ws.sock.recv(65536)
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
    ws.sock.close()

    # What the drain brought back, message by message.
    sent_set = set(sent_ids)
    complete = 0
    parts = []
    cut_off = False
    for op, fin, payload in frames(buf):
        if op == 1:
            parts = [payload]
        elif op == 0 and parts:
            parts.append(payload)
        elif op in (8, 9, 10):
            continue
        if fin and parts:
            try:
                msg = json.loads(b''.join(parts))
            except ValueError:
                msg = {}
            if msg.get('id') in sent_set:
                complete += 1
            parts = []
    if parts:
        cut_off = True
    dt = time.time() - t2
    up_after = uptime_ms(host)
    if up_before is not None and up_after is not None and up_after < up_before:
        print(f'FAIL board rebooted during the run (uptime {up_before} -> {up_after} ms): inconclusive')
        return 1
    lost = max(0, len(sent_ids) - complete)
    print(f'phase 2: drained {len(buf)} bytes in {dt:.1f}s, '
          f'{complete} complete replies of {len(sent_ids)} sent'
          + (f', {lost} never completed' if lost else '')
          + f', tail {"cut off mid-message" if cut_off else "whole"}; ended by {ended_by or "deadline"}')
    if up_after is not None and up_before is not None:
        print(f'after: server still answers (uptime {up_before} -> {up_after} ms)')

    if ended_by in ('reset', 'EOF') and (complete >= 1 or cut_off):
        evidence = []
        if complete:
            evidence.append(f'{complete} complete replies')
        if cut_off:
            evidence.append('a message cut off mid-stream')
        print(f'PASS the connection ended after a failed streamed piece '
              f'({ended_by}, ' + ', '.join(evidence) + ')')
        return 0
    if complete == 0 and not cut_off:
        outcome = ('no end within the deadline and no streamed reply arrived: the window never '
                   'filled, so this run does not prove the mechanism')
    else:
        outcome = ('no end within the deadline, yet replies kept arriving: a piece failed but the '
                   'connection was left open (the pre-fix behaviour)')
    print(f'FAIL {outcome} ({dt:.1f}s draining)')
    return 1


if __name__ == '__main__':
    sys.exit(main())
