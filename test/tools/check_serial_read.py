"""Host check for test/tools/serial_read.py's PORT:LABEL parsing.

serial_read.py splits each PORT:LABEL argument at its first colon, so the
bench's by-path ports (/dev/serial/by-path/pci-0000:00:14.0-usb-...) are cut
to /dev/serial/by-path/pci-0000 and every reader thread dies on open (seen in
the first failback HIL two-board run on 2026-12-18). Run with:
  uv run --with pyserial python3 test/tools/check_serial_read.py
Prints "pass=<n> fail=<n>"; exit 0 only when every case passes.
"""
import contextlib
import io
import sys
import types

import serial_read

results = []


def check(name, cond, detail=''):
    results.append(cond)
    print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)


# Scenario: a by-path PORT:LABEL such as
#   /dev/serial/by-path/pci-0000:00:14.0-usb-0:1.2:1.0-port0:devkit
# must split on the LAST colon: the port stays whole (it contains colons of
# its own) and the label is what follows the last one. A first-colon split
# (split(':', 1)) cut the port at "pci-0000", so every reader thread died on
# open (2026-12-18 failback HIL run).
r = serial_read.parse_ports(['/dev/serial/by-path/pci-0000:00:14.0-usb-0:1.2:1.0-port0:devkit'])
check('by-path port keeps its colons',
      r == [['/dev/serial/by-path/pci-0000:00:14.0-usb-0:1.2:1.0-port0', 'devkit']], r)

# Scenario: CP2102-style and native-USB ports (/dev/cu.usbserial-0001) have no
# colon in the path; the card requires the last-colon split to keep them
# working, so a single-colon PORT:LABEL must parse exactly as it did before.
r = serial_read.parse_ports(['/dev/cu.usbserial-0001:v3'])
check('cp2102-style port still parses', r == [['/dev/cu.usbserial-0001', 'v3']], r)

# Scenario: the card's done state is that a by-path port opens WHOLE and its
# lines are labelled. With no board here, run serial_read.main() against a
# fake serial that records the port string it was opened with and feeds canned
# lines: the opened port must be the whole by-path path (the old split(':', 1)
# opened '/dev/serial/by-path/pci-0000') and the printed lines must carry the
# label from the last colon.
opened = []


class FakeSerial:
    """Records the port string it was opened with; feeds canned lines."""

    def __init__(self, port, baudrate, timeout):
        opened.append(port)
        self._buf = b'first line\nsecond line\n'

    def read(self, n):
        out, self._buf = self._buf[:n], self._buf[n:]
        return out

    def close(self):
        pass


out = io.StringIO()
saved, saved_argv = serial_read.serial, sys.argv
sys.argv = ['serial_read.py', '0.3',
            '/dev/serial/by-path/pci-0000:00:14.0-usb-0:1.2:1.0-port0:devkit']
serial_read.serial = types.SimpleNamespace(Serial=FakeSerial)
try:
    with contextlib.redirect_stdout(out):
        serial_read.main()
finally:
    sys.argv, serial_read.serial = saved_argv, saved

text = out.getvalue()
check('by-path port opens whole and labels lines',
      opened == ['/dev/serial/by-path/pci-0000:00:14.0-usb-0:1.2:1.0-port0']
      and '[devkit] first line' in text and '[devkit] second line' in text,
      {'opened': opened, 'out': text})

# Scenario: a bare PORT argument with no colon, e.g. '/dev/cu.usbserial-0001',
# must still be read: parse_ports currently returns a one-element list, so
# threading.Thread(target=run, args=p) dies with "TypeError: run() missing 1
# required positional argument: 'label'", the port is never read, and main()
# still exits 0. The fix defaults the label to the port string itself, so
# lines are labelled '[<port>] ...'. Copied from the by-path main() case above.
opened = []
out = io.StringIO()
saved, saved_argv = serial_read.serial, sys.argv
sys.argv = ['serial_read.py', '0.3', '/dev/cu.usbserial-0001']
serial_read.serial = types.SimpleNamespace(Serial=FakeSerial)
try:
    with contextlib.redirect_stdout(out):
        serial_read.main()
finally:
    sys.argv, serial_read.serial = saved_argv, saved

text = out.getvalue()
check('bare port defaults label to the port',
      opened == ['/dev/cu.usbserial-0001']
      and '[/dev/cu.usbserial-0001] first line' in text
      and '[/dev/cu.usbserial-0001] second line' in text,
      {'opened': opened, 'out': text})

print(f'pass={sum(results)} fail={len(results) - sum(results)}')
sys.exit(0 if all(results) else 1)