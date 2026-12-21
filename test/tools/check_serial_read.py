"""Host check for test/tools/serial_read.py's PORT:LABEL parsing.

serial_read.py splits each PORT:LABEL argument at its first colon, so the
bench's by-path ports (/dev/serial/by-path/pci-0000:00:14.0-usb-...) are cut
to /dev/serial/by-path/pci-0000 and every reader thread dies on open (seen in
the first failback HIL two-board run on 2026-12-18). Run with:
  uv run --with pyserial python3 test/tools/check_serial_read.py
Prints "pass=<n> fail=<n>"; exit 0 only when every case passes.
"""
import sys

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

print(f'pass={sum(results)} fail={len(results) - sum(results)}')
sys.exit(0 if all(results) else 1)