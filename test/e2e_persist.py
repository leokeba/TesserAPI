"""Persistence across a reboot, against test/hardware firmware.

Usage:
  uv run --with pyserial python test/e2e_persist.py http://<board-ip>/api <serial-port>

Writes /settings/name over HTTP, waits for the debounced save, resets the
board through the serial port's RTS line, and reads the value back.
Prints "E2E pass=<n> fail=<n>".
"""
import random
import sys
import time
import urllib.error

from conformance import ABSENT, Http


def main():
    h = Http(sys.argv[1], timeout=3)
    port = sys.argv[2]
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    def summary():
        print(f'E2E pass={sum(results)} fail={len(results) - sum(results)}')
        sys.exit(0 if all(results) else 1)

    def setup(name, fn):
        # As in e2e_nowtp.py: a transient timeout on a setup call must fail
        # this check and reach the summary, not abort with a traceback.
        # URLError is an OSError, as are socket.timeout/TimeoutError.
        try:
            return fn()
        except (OSError, urllib.error.URLError) as e:
            check(f'setup: {name}', False, repr(e))
            return None

    boots = setup('/settings/boots', lambda: h.call('get', '/settings/boots', {}, ABSENT)[1])
    if boots is None:
        summary()
    name = f'n{random.randint(0, 99999)}'
    written = setup('write', lambda: h.call('set', '/settings/name', {}, name))
    if written is None:
        summary()
    check('write', written == ('ok', name))
    read_only = setup('boots is read-only', lambda: h.call('set', '/settings/boots', {}, 0))
    if read_only is None:
        summary()
    check('boots is read-only', read_only[0] == 'read_only')
    time.sleep(1.5)  # 500 ms debounce + poll period

    # Imported here: the dead-endpoint check runs this script to its HTTP
    # failures and must not need pyserial for that.
    import serial

    s = serial.Serial(port, 115200)
    s.dtr = False
    s.rts = True
    time.sleep(0.1)
    s.rts = False
    s.close()

    # HTTP comes up before the firmware's api.load(): until then /settings
    # answers with its defaults. The counter moving says the load is done.
    end = time.time() + 30
    got = None
    while time.time() < end:
        try:
            got = h.call('get', '/settings', {}, ABSENT)
            if got[0] == 'ok' and got[1]['boots'] > boots:
                break
        except OSError:
            pass
        time.sleep(0.5)
    check('back after reboot', got is not None, got)
    if got:
        status, settings = got
        check('name survived the reboot', settings['name'] == name, settings)
        check('boot counter advanced', settings['boots'] > boots, (boots, settings))

    summary()


if __name__ == '__main__':
    main()
