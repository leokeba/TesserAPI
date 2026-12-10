"""Repro for ws-change-frame-misframed (needs a board running TesserAPI).

Scenario: a WebSocket client subscribes to the device's whole tree while an
HTTP load changes /led/brightness a few times a second, for `duration`
seconds -- the run that measured 2 misframed frames per 240 s on devkit-2
on 2026-12-09 (1155 change + 25 event frames, websocket-client, two large
whole-tree change frames ~1-2 KB). A frame is misframed when its declared
length runs into the next frame's header: the payload ends mid-JSON and the
bytes that follow contain a complete next frame (e.g.
..."network":{"wifi":{"status":{"rssi":-56 then \x81n{"op":"change",...),
so the client desynchronises and must reconnect (TesserUI reconnects on
close, which may explain unattributed UI hiccups).

The subscription carries an interval, so changes merge into whole-tree
patches the size of the ones that misframed (~4 frames/s, the original
run's rate), and every STALL_EVERY seconds the client stops reading for
STALL_FOR seconds with a small receive window: that stands in for the
Wi-Fi congestion the original run had -- the board's send buffer fills
mid-frame, and a frame writer that takes a short write for success leaves
the frame truncated on the wire.

Every frame is parsed strictly by its declared length. A notification is
misframed when its reassembled text message does not parse as JSON (the
payload ended mid-JSON), when the connection ends before a declared payload
arrives, or when the stream no longer presents a valid frame header where
one must start. An incident ends the connection: the client reconnects,
resubscribes and keeps counting, as the websocket-client user had to.

PASS: 0 misframed frames over the whole run.
FAIL: any misframed frame (the pre-fix behaviour).
A run that saw no change frames at all proves nothing: it aborts (exit 2).

Standard library only.

Usage:
  python3 test/e2e_ws_misframe.py <board-ip> [duration-seconds] [writes-per-second]
"""
import http.client
import json
import socket
import struct
import sys
import threading
import time

from e2e_ws import WebSocket

CASE = 'ws_change_frames_stay_framed_under_load'
API = '/api'
OP_CONT, OP_TEXT, OP_CLOSE, OP_PING, OP_PONG = 0, 1, 8, 9, 10
SUB_INTERVAL_MS = 250  # merge changes into whole-tree patches, ~4 frames/s
RCV_BUF = 4096         # a small receive buffer ...
WINDOW_CLAMP = 1460    # ... and a one-segment advertised window, so a stall
                       # really closes the window (Linux autotunes SO_RCVBUF
                       # open otherwise) and the board's send buffer fills
STALL_FIRST = 10.0     # first pressure episode, seconds into the run
STALL_EVERY = 30.0     # then every this many seconds
STALL_FOR = 12.0       # and for this long: past the 5 s send timeout, so a
                       # frame in flight when the buffer fills times out
                       # mid-payload (the pre-fix partial write)


class Misframed(Exception):
    """The stream no longer presents whole, well-formed frames."""


class Closed(Exception):
    """The board ended the connection without a misframed frame."""


def frame_header(buf, i):
    """The frame at buf[i:]: (end, opcode, fin, payload_len, header_len), or
    None when more bytes are needed, or Misframed when buf[i:] cannot start
    a server frame (a mask bit, reserved bits, or an opcode above pong's):
    in a misframed stream the next header lands inside the previous frame's
    payload."""
    if i + 2 > len(buf):
        return None
    b0, b1 = buf[i], buf[i + 1]
    if b0 & 0x70 or b1 & 0x80 or (b0 & 0x0F) > OP_PONG:
        raise Misframed(f'byte {i:#x}: {bytes(buf[i:i + 6]).hex()} is not a server frame header')
    n = b1 & 0x7F
    off = 2
    if n == 126:
        if i + 4 > len(buf):
            return None
        n = struct.unpack_from('>H', buf, i + 2)[0]
        off = 4
    elif n == 127:
        if i + 10 > len(buf):
            return None
        n = struct.unpack_from('>Q', buf, i + 2)[0]
        off = 10
    return i + off + n, b0 & 0x0F, bool(b0 & 0x80), n, off


def load(host, rate, stop, stats):
    """The load: POST /led/brightness a cycling value every 1/rate seconds,
    as TesserUI's writes do, so whole-tree change frames keep going out."""
    conn = None
    v = 0
    period = 1.0 / rate
    while not stop.is_set():
        t0 = time.time()
        v = (v + 7) % 256  # gcd(7, 256) is 1: every value differs from the last
        try:
            if conn is None:
                conn = http.client.HTTPConnection(host, 80, timeout=5)
            conn.request('POST', API + '/led/brightness', json.dumps(v),
                         {'Content-Type': 'application/json'})
            r = conn.getresponse()
            r.read()
            if r.status == 200:
                stats['writes'] += 1
            else:
                stats['write_errors'] += 1
        except OSError:
            stats['write_errors'] += 1
            if conn is not None:
                try:
                    conn.close()
                except OSError:
                    pass
            conn = None
        stop.wait(max(0.0, period - (time.time() - t0)))


def run_once(host, deadline, stats):
    """One connection: subscribe to the whole tree, read strictly until the
    deadline, with periodic reading stalls. Raises Misframed or Closed on an
    incident."""
    ws = WebSocket(host, timeout=10)
    ws.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RCV_BUF)
    ws.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_WINDOW_CLAMP, WINDOW_CLAMP)
    stats['connections'] += 1
    r = ws.request('sub', '/', timeout=10, interval=SUB_INTERVAL_MS)
    if r.get('status') != 'ok':
        ws.close()
        raise RuntimeError(f'sub / refused: {r}')
    buf = ws.buf
    ws.sock.settimeout(1.0)
    pos = 0
    parts = None  # fragments of the message being reassembled
    start = 0
    t0 = time.time()
    wait_since = None  # when the current incomplete frame's header was first seen
    next_stall = time.time() + STALL_FIRST
    while True:
        now = time.time()
        if now >= deadline:
            ws.close()
            return
        if now >= next_stall:
            # Pressure: stop reading while the board keeps sending. The small
            # window fills, the board's send buffer fills mid-frame, and a
            # frame in flight times out with bytes left unwritten.
            until = min(STALL_FOR, max(0.0, deadline - now))
            print(f'[{time.strftime("%H:%M:%S")}] stall: not reading for {until:.0f}s '
                  f'(connection age {now - t0:.0f}s)', flush=True)
            time.sleep(until)
            next_stall += STALL_EVERY
            continue
        h = frame_header(buf, pos)
        if h is None or h[0] > len(buf):
            # The header is not whole yet, or the declared payload has not
            # all arrived: wait for bytes. A frame that never completes by
            # the deadline is an incident like any other.
            if h is not None and wait_since is None:
                wait_since = time.time()
            try:
                chunk = ws.sock.recv(4096)
            except (socket.timeout, TimeoutError):
                if h is not None and time.time() >= deadline:
                    got = len(buf) - pos - h[4]
                    raise Misframed(f'frame at {pos:#x} declares {h[3]} bytes; '
                                    f'{got} of them arrived before the run ended '
                                    f'(header seen {wait_since - t0:.1f}s in, now {time.time() - t0:.1f}s in)')
                continue
            except OSError:
                if h is not None:
                    got = len(buf) - pos - h[4]
                    raise Misframed(f'frame at {pos:#x} declares {h[3]} bytes; the connection '
                                    f'ended with {got} of them (header seen {wait_since - t0:.1f}s in)') from None
                raise Closed('the board closed the connection mid-frame') from None
            if not chunk:
                if h is not None:
                    got = len(buf) - pos - h[4]
                    raise Misframed(f'frame at {pos:#x} declares {h[3]} bytes; the connection '
                                    f'ended with {got} of them (header seen {wait_since - t0:.1f}s in)')
                raise Closed('the board closed the connection between frames')
            buf += chunk
            continue
        end, op, fin, n, hlen = h
        wait_since = None
        payload = bytes(buf[pos + hlen:end])
        header = bytes(buf[pos:pos + hlen])
        pos = end
        stats['frames'] += 1
        stats['bytes'] += len(header) + n
        if n > stats['max_frame']:
            stats['max_frame'] = n
        if n >= 1024:
            stats['big'] += 1
        if op in (OP_TEXT, OP_CONT):
            if op == OP_TEXT:
                parts, start = [payload], pos - hlen
            elif parts is None:
                raise Misframed(f'CONTINUE frame at {pos - hlen:#x} with no message start')
            else:
                parts.append(payload)
            if fin:
                data = b''.join(parts)
                parts = None
                try:
                    msg = json.loads(data)
                except ValueError:
                    raise Misframed(f'text message at {start:#x} ({len(data)} B, header '
                                    f'{header.hex()}) is not JSON: ends {data[-48:]!r}; '
                                    f'next bytes {bytes(buf[pos:pos + 24])!r}') from None
                if msg.get('op') == 'change':
                    stats['changes'] += 1
                elif msg.get('op') == 'event':
                    stats['events'] += 1
                else:
                    stats['other'] += 1
        elif op == OP_CLOSE:
            ws.close()
            raise Closed('the board sent a close frame')
        # ping/pong: ignored
        if pos >= len(buf):
            buf, pos = b'', 0
        elif pos > 65536:
            buf, pos = buf[pos:], 0


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    host = sys.argv[1]
    duration = float(sys.argv[2]) if len(sys.argv) > 2 else 240.0
    rate = float(sys.argv[3]) if len(sys.argv) > 3 else 5.0
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)),
              flush=True)

    stats = {'connections': 0, 'frames': 0, 'bytes': 0, 'changes': 0, 'events': 0,
             'other': 0, 'writes': 0, 'write_errors': 0, 'drops': 0,
             'max_frame': 0, 'big': 0}
    incidents = []
    stop = threading.Event()
    worker = threading.Thread(target=load, args=(host, rate, stop, stats), daemon=True)
    worker.start()
    deadline = time.time() + duration
    while time.time() < deadline:
        print(f'[{time.strftime("%H:%M:%S")}] connecting, {deadline - time.time():.0f}s of run left',
              flush=True)
        try:
            run_once(host, deadline, stats)
            break
        except Misframed as e:
            incidents.append(str(e))
            print(f'misframed: {e}', flush=True)
        except Closed as e:
            stats['drops'] += 1
            print(f'dropped: {e}', flush=True)
        except RuntimeError as e:
            print(f'aborting: {e}', flush=True)
            break
    stop.set()
    worker.join(timeout=5)
    print(f"connections={stats['connections']} frames={stats['frames']} bytes={stats['bytes']} "
          f"changes={stats['changes']} events={stats['events']} other={stats['other']} "
          f"writes={stats['writes']} write_errors={stats['write_errors']} "
          f"max_frame={stats['max_frame']} big={stats['big']} "
          f"misframed={len(incidents)} drops={stats['drops']}", flush=True)
    if stats['changes'] == 0:
        print('no change frames arrived: the run does not exercise the scenario', flush=True)
        return 2
    check(CASE, not incidents, f'{len(incidents)} misframed frame(s): ' + ' | '.join(incidents))
    print(f'E2E pass={sum(results)} fail={len(results) - sum(results)}')
    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
