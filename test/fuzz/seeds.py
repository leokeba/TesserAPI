#!/usr/bin/env python3
"""Seed corpora for the fuzz harnesses, from the host tests' fixtures.

    python3 test/fuzz/seeds.py <out-dir>

writes <out-dir>/{json,request,transfer,http,udp}/ from the string literals in
test/*.h (adjacent literals joined, C escapes undone), plus a few
multi-envelope transfers the tests build at run time, and the UDP link's
record streams (binary: datagrams from the fake peers, the clock moving).
"""
import hashlib
import json
import pathlib
import re
import sys

TEST = pathlib.Path(__file__).resolve().parent.parent
LITERAL = re.compile(r'"((?:\\.|[^"\\\n])*)"')
ESCAPES = {"n": "\n", "r": "\r", "t": "\t", "0": "\0", "\\": "\\", '"': '"', "'": "'"}


def unescape(s):
    out, i = [], 0
    while i < len(s):
        c = s[i]
        if c == "\\" and i + 1 < len(s):
            n = s[i + 1]
            if n == "x":
                m = re.match(r"[0-9a-fA-F]{1,2}", s[i + 2:])
                out.append(chr(int(m.group(0), 16)))
                i += 2 + len(m.group(0))
                continue
            out.append(ESCAPES.get(n, n))
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def literals(text):
    """Each string literal, adjacent ones ("a" "b", across lines) joined."""
    current, end = None, -1
    for m in LITERAL.finditer(text):
        if current is not None and text[end:m.start()].strip() == "":
            current += unescape(m.group(1))
        else:
            if current is not None:
                yield current
            current = unescape(m.group(1))
        end = m.end()
    if current is not None:
        yield current


def is_json(s):
    try:
        json.loads(s)
        return True
    except ValueError:
        return False


def udp_records(*records):
    return b"".join(records)


def udp_dgram(addr, payload, type=0, flags=0, index=0, count=1, chunk=1400, length=None, nonce=0x11223344,
              msg_id=1):
    """One record: a datagram from fake peer `addr` (the link's 20-byte header,
    little-endian fields, then the payload)."""
    length = len(payload) if length is None else length
    head = bytes([0x54, (1 << 4) | type, flags, index])
    head += nonce.to_bytes(4, "little")
    head += msg_id.to_bytes(4, "little")
    head += bytes([count, 0])
    head += chunk.to_bytes(2, "little")
    head += length.to_bytes(4, "little")
    assert len(head) == 20
    return b"\x00" + bytes([addr]) + len(payload).to_bytes(2, "little") + payload


def udp_side(addr, payload, nonce=0x99):
    """One record: a side datagram (0x55, the version, the sender's nonce)."""
    return udp_dgram(addr, b"\x55\x10" + nonce.to_bytes(4, "little") + payload)


def udp_advance(ms):
    return b"\x01" + ms.to_bytes(2, "little")


def main():
    out = pathlib.Path(sys.argv[1])
    sets = {k: set() for k in ("json", "request", "transfer", "http")}
    for header in sorted(TEST.glob("*.h")):
        for s in literals(header.read_text(encoding="utf-8")):
            if is_json(s):
                sets["json"].add("\x00" + s)  # first byte: nesting 0 → the harness's lowest
                sets["json"].add("\x0a" + s)
            if '"op"' in s:
                kind = "transfer" if re.search(r'"op":"(upload|download)', s) else "request"
                sets[kind].add(s)
            elif s.startswith("/"):
                sets["request"].add(json.dumps({"op": "get", "path": s}))
                sets["request"].add(json.dumps({"op": "set", "path": s, "body": 1}))
            if "%" in s or "://" in s or "filename" in s:
                sets["http"].add(s)
    upload = '{{"id":{i},"op":"upload","path":"/sys/firmware","offset":{o},"data":"{d}"{x}}}'
    sets["transfer"].add("\n".join([
        upload.format(i=1, o=0, d="AAECAw==", x=',"size":8,"filename":"a.bin"'),
        upload.format(i=2, o=4, d="BAUGBw==", x=""),
    ]))
    sets["transfer"].add("\n".join([
        upload.format(i=1, o=0, d="e30=", x=',"size":2'),
    ]).replace("/sys/firmware", "/sys/config"))
    sets["transfer"].add('{"id":1,"op":"download","path":"/sys/coredump","length":3,"crc32":true}\n'
                         '{"id":2,"op":"download","path":"/sys/coredump","offset":3}')
    sets["request"].add('{"op":"auth","token":"user"}\n{"op":"set@user","path":"/lamps/*/on","body":true}')
    sets["request"].add('{"op":"get","path":"/nets/home","depth":1,"keys":"ssid"}')
    sets["http"].update(["a%20b+c%zz%4", "fw%C3%A9.bin\0dev.local:8080\0http://DEV.local:8080",
                         "x\0[fe80::1]:80\0http://[fe80::1]"])
    # UDP link records (test/fuzz/fuzz_udp.cpp): the header's wire format is
    # udp_link.cpp's; the envelopes are the tests' string literals' shape.
    get1 = '{"id":1,"op":"get","path":"/lamp"}'
    set1 = '{"id":2,"op":"set","path":"/lamp/on","body":true}'
    frag = get1  # split below into fragments
    udp = {
        udp_records(udp_dgram(0, get1.encode(), flags=1), udp_advance(100), b"\x02"),
        udp_records(udp_dgram(1, set1.encode(), flags=1), udp_advance(50), b"\x02", b"\x03"),
        # a timed set ("at"), and one applied by broadcast (no acknowledgement)
        udp_records(udp_dgram(2, '{"id":3,"op":"set","path":"/lamp/on","body":true,"at":123456789}'
                                 .encode(), flags=1)),
        udp_records(udp_dgram(3, set1.replace("true", "false").encode(), flags=4)),
        # one message in three fragments: 16, 16 and the rest
        udp_records(udp_dgram(0, frag[:16].encode(), flags=1, index=0, count=3, chunk=16, length=len(frag)),
                    udp_dgram(0, frag[16:32].encode(), flags=1, index=1, count=3, chunk=16, length=len(frag)),
                    udp_dgram(0, frag[32:].encode(), flags=3, index=2, count=3, chunk=16, length=len(frag)),
                    udp_advance(100)),
        # acknowledgements: complete, partial (the 8-byte mask), rejected
        udp_records(udp_dgram(0, b"", type=1, msg_id=7),
                    udp_dgram(0, (0x5).to_bytes(8, "little"), type=1, index=1, msg_id=8),
                    udp_dgram(0, b"", type=1, index=2, msg_id=9)),
        # advertisements: one naming a peer, one a query for them, one a goodbye
        udp_records(udp_dgram(0, b'{"name":"peer","schema":"deadbeef","id":"aabbccddeeff","v":1,"max":16384}',
                              type=2),
                    udp_dgram(1, b"", type=2, flags=1),
                    udp_dgram(2, b"", type=2, flags=2)),
        # an advertisement, then a request to the mounted peer's path: it goes
        # out as a call to the peer, and the peer's answer comes back
        udp_records(udp_dgram(0, b'{"name":"peer","schema":"deadbeef","id":"aabbccddeeff","v":1,"max":16384}',
                              type=2),
                    b"\x02",
                    udp_dgram(1, '{"id":4,"op":"get","path":"/peer"}'.encode(), flags=1),
                    udp_advance(100), b"\x02"),
        # the side channel: a datagram, one from this session's nonce (looped
        # back, dropped), one too short to carry a header
        udp_records(udp_side(1, b"\x01\x02\x03\x04"),
                    udp_side(2, b"ping", nonce=0x20261207),
                    udp_dgram(3, b"\x55\x10\x01")),
        # a session: several peers, ids out of order, the clock moving
        udp_records(udp_dgram(0, get1.encode(), flags=1, msg_id=1),
                    udp_advance(50),
                    udp_dgram(1, set1.encode(), flags=1, msg_id=2),
                    udp_dgram(0, get1.replace('"id":1', '"id":9').encode(), flags=1, msg_id=3),
                    udp_advance(100),
                    udp_dgram(2, frag.encode(), flags=1, count=2, chunk=24, length=len(frag), index=0),
                    udp_dgram(2, frag[24:].encode(), flags=3, count=2, chunk=24, length=len(frag), index=1),
                    udp_dgram(3, set1.encode(), flags=5, msg_id=4),
                    b"\x02", udp_advance(200), b"\x02", b"\x03"),
        # a session that restarts mid-way (a new nonce, the peers gone), and
        # a side datagram after it
        udp_records(udp_dgram(0, get1.encode(), flags=1, msg_id=1),
                    b"\x04",
                    udp_dgram(1, set1.encode(), flags=1, msg_id=2),
                    udp_side(0, b"\x07"),
                    udp_advance(50), b"\x02"),
        # the node's own side datagrams: one that goes, one too long to send
        udp_records(b"\x05" + bytes([2]) + (5).to_bytes(2, "little") + b"clock",
                    udp_advance(10),
                    b"\x05" + bytes([3]) + (2000).to_bytes(2, "little") + b"x" * 2000),
        # malformed: too short, an unknown type, no fragments, too many, no chunk
        udp_records(udp_dgram(0, b"short"),
                    udp_dgram(1, b"", type=3),
                    udp_dgram(2, b"x", count=0),
                    udp_dgram(3, b"x", count=65),
                    udp_dgram(0, b"x", count=2, chunk=0, length=2, index=0),
                    b""),
    }
    sets["udp"] = udp
    for kind, seeds in sets.items():
        d = out / kind
        d.mkdir(parents=True, exist_ok=True)
        for s in seeds:
            b = s if isinstance(s, bytes) else s.encode("utf-8", "surrogatepass")
            (d / hashlib.sha1(b).hexdigest()).write_bytes(b)
        print(f"{kind}: {len(seeds)} seeds")


if __name__ == "__main__":
    main()
