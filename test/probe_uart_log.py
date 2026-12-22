#!/usr/bin/env python3
"""Board probe: 50 whole-tree serial reads while a task logs every 100 ms.

Scenario (docs/DESIGN.md, "When the UART is also the console"): the
test firmware's probe_logger task emits one ESP_LOGW line every 100 ms
on the console UART while a serial client reads. Each request is
{"id":N,"op":"get","path":"/","view":"schema"}; each reply must parse
as one JSON line starting at the first '{'. Log lines on the console
must never land inside a reply. Opens the port (resets the board),
waits for SERVING, sends the request 50 times, and checks each reply.
Usage: probe_uart_log.py PORT
"""
import json
import sys

import serial


def read_until(s, needle, timeout=30.0):
    import time

    buf = b""
    deadline = time.monotonic() + timeout
    while needle not in buf:
        chunk = s.read(max(1, s.in_waiting))
        if chunk:
            buf += chunk
        elif time.monotonic() > deadline:
            raise TimeoutError(f"no {needle!r} in {buf[:200]!r}")
        else:
            time.sleep(0.05)
    return buf


def read_reply(s, timeout=15.0):
    """One reply: discard log lines before the first '{', then read to
    the newline ending the reply (trailing log lines are left)."""
    import time

    deadline = time.monotonic() + timeout
    buf = b""
    while b"{" not in buf:
        chunk = s.read(max(1, s.in_waiting))
        if chunk:
            buf += chunk
        elif time.monotonic() > deadline:
            raise TimeoutError(f"no reply start in {buf[:200]!r}")
        else:
            time.sleep(0.05)
    buf = buf[buf.index(b"{"):]
    while b"\n" not in buf:
        chunk = s.read(max(1, s.in_waiting))
        if chunk:
            buf += chunk
        elif time.monotonic() > deadline:
            raise TimeoutError(f"no reply end in {buf[:200]!r}")
        else:
            time.sleep(0.05)
    return buf[: buf.index(b"\n")]


def main():
    port = sys.argv[1]
    s = serial.Serial(port, 115200, timeout=0.1)
    try:
        # Opening resets these devkits; wait for SERVING, then a bare
        # newline to clear boot noise, as e2e_serial.py does.
        read_until(s, b"SERVING")
        s.write(b"\n")
        ok = fail = 0
        for i in range(50):
            s.write(json.dumps({"id": i, "op": "get", "path": "/", "view": "schema"}).encode() + b"\n")
            try:
                buf = read_reply(s)
            except TimeoutError as exc:
                fail += 1
                print(f"FAIL id={i}: timeout: {exc}")
                continue
            try:
                doc = json.loads(buf.decode())
                assert doc.get("status") == "ok" and doc.get("id") == i, doc
                ok += 1
            except Exception as exc:  # noqa: BLE001 - count and report
                fail += 1
                print(f"FAIL id={i}: {exc} :: {buf[:120]!r}")
        print(f"RESULT ok={ok} fail={fail}")
        return 0 if fail == 0 else 1
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
