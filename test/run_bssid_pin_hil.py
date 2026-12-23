"""Repeatable two-board HIL run of the BSSID pin (card test-hardware-bssid-pin).

test/hardware's connectWifi() (main/network.cpp:49) joins whichever same-SSID
access point is strongest where the board sits. On this bench the boards land
on different ones: devkit-2 on 44:d1:fa:9d:d4:b1 (channel 7), both gledoptos
on 44:d1:fa:9d:d4:69 (channel 4, four resets never flipped them). ESP-NOW
needs one channel, so the two-board suites (e2e_nowtp, e2e_gateway, e2e_udp,
e2e_routes) fail or silently lose their pair unless the boards happen to
agree -- 2026-12-18's pair run needed gledopto-c + gledopto-d instead of the
intended pair (run-failback-20261218-072409). TesserKIT's Network pins a
BSSID for exactly this (hil's "bssid", 44:d1:fa:9d:d7:f3).

The pin: a compile-time define TEST_WIFI_BSSID, read by connectWifi() the way
TEST_WIFI_SSID is, setting wifi_config_t.sta.bssid_set/bssid before
esp_wifi_set_config (network.cpp:56-60), so every board of a pair joins the
one access point and stays on its channel. The joined bssid+channel is
printf'd at boot: the wifi:connected INFO line already carries it, but the
test firmware drops the log level to WARN at SERVING, so a run cannot see it
later (boot_info() below catches the INFO line only while it boots). Out of
range, the join fails and the boot says so -- no silent roaming. Without the
define nothing changes: the board roams as today and still logs its channel
(/net/channel, the NOWTP boot line).

Scenario (the cases of this run, one commit each):
  1. build:   tk build hardware --example test/hardware with
              -D TEST_WIFI_BSSID=<PINNED_BSSID> (a cache option of the
              example's CMakeLists.txt, the way HW_TEST_FILTER is; the
              empty default leaves the board roaming, as always)
  2. flash:   board flash gledopto-c <build>, board flash gledopto-d <build>
              (MAC-checked, 115200 on these CH340 boards)
  3. boot:    each board's console, reset, to "SERVING" (main.cpp prints it);
              case 1: both boots name the pinned bssid and channel, visible
              at the test firmware's WARN level; case 2: /net/channel of the
              two boards is equal -- one access point, one channel, which
              ESP-NOW needs
  4. run:     test/e2e_nowtp.py http://<ipA>/api http://<ipB>/api, then
              test/e2e_gateway.py <ipA> <ipB>, then test/e2e_udp.py <ipA>
              <ipB>, then test/e2e_routes.py <ipA> <ipB>, with no board
              reset in between (case 3: the suites pass). e2e_udp's
              gateway-forwarding cases relay over NowTP and e2e_routes
              fails a stream over from UDP to NowTP, so both need the
              same channel the pin provides, like the other two suites.
  5. restore: board flash <name> $HIL_BUILDS/build-<build> for whatever
              build `board list` names, in a finally: a failed run still puts
              the nightly firmware back

Done: both boards' boot logs name 44:d1:fa:9d:d4:69 (channel 4) with
/net/channel equal, the four e2e summaries read "E2E pass=N fail=0" with
no resets, and a build without the define still roams and logs its
channel. Caveat: on this bench the access points hold or lose UDP
broadcasts, so an e2e_udp failure on lost broadcasts is a known bench
limitation, not a pin failure -- report it as such, do not add retries.

Usage: python3 test/run_bssid_pin_hil.py [--skip-build] [A B]
(default A gledopto-c, B gledopto-d -- the pair that stays on one AP).
Takes about twenty minutes: a build, two flashes, two consoles, two suites,
two restores; --skip-build reuses the build directory.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.realpath(__file__))
REPO = os.path.dirname(HERE)
TASK = os.path.dirname(REPO)


def hil_builds():
    """Where the nightly firmware builds are: $HIL_BUILDS, else
    $NIGHTLY_HOME/work/hil, else <work>/hil beside a task checkout's tasks
    directory."""
    explicit = os.environ.get('HIL_BUILDS')
    if explicit:
        return explicit
    home = os.environ.get('NIGHTLY_HOME')
    if home:
        return os.path.join(home, 'work', 'hil')
    # A task checkout is <work>/tasks/<task>/<repo>; the builds sit beside
    # tasks, at <work>/hil.
    tasks = os.path.dirname(TASK)
    if os.path.basename(tasks) == 'tasks':
        return os.path.join(os.path.dirname(tasks), 'hil')
    return os.path.join(TASK, 'hil')


HIL_BUILDS = hil_builds()
DEFAULT_BOARDS = ('gledopto-c', 'gledopto-d')  # the pair that stays on one access point
PINNED_BSSID = '44:d1:fa:9d:d4:69'  # the bench AP both gledoptos join (channel 4)
BUILD_DIR_NAME = 'build-hardware-bssid-esp32'
SCRIPTS = ('test/e2e_nowtp.py', 'test/e2e_gateway.py', 'test/e2e_udp.py',
           'test/e2e_routes.py')  # case 3; the pin's point


class Run:
    """The run's checks and log: every command's output, timestamped, in
    <task>/run-bssid-pin-<timestamp>-<A>-<B>.log. Checks print PASS/FAIL and a
    count, like the e2e scripts."""

    def __init__(self, a, b):
        self.results = []
        self.path = os.path.join(TASK, f'run-bssid-pin-{time.strftime("%Y%m%d-%H%M%S")}-{a}-{b}.log')
        self.note(f'run_bssid_pin_hil: A={a} B={b} pin={PINNED_BSSID}')

    def note(self, text=''):
        line = f'{time.strftime("%H:%M:%S")} {text}' if text else ''
        print(line, flush=True)
        with open(self.path, 'a') as f:
            f.write(line + '\n')

    def check(self, name, cond, detail=''):
        self.results.append(bool(cond))
        self.note(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)))

    def run(self, cmd, timeout=None):
        """cmd with its output in the log and on the console; (exit, output)."""
        self.note('$ ' + ' '.join(cmd))
        try:
            p = subprocess.run(cmd, cwd=REPO, capture_output=True, text=True, timeout=timeout)
            out, rc = (p.stdout or '') + (p.stderr or ''), p.returncode
        except subprocess.TimeoutExpired:
            self.note('  -> timed out')
            return None, ''
        for ln in out.splitlines():
            self.note('  ' + ln)
        self.note(f'  -> {rc}')
        return rc, out


def nightly_builds():
    """{board: build} from `board list` (~/nightly/config.json): the build
    each board runs nightly, which is what the run restores afterwards."""
    p = subprocess.run(['board', 'list'], capture_output=True, text=True, timeout=30)
    builds = {}
    for line in p.stdout.splitlines():
        f = line.split()
        if len(f) > 2 and 'build' in f:
            i = f.index('build')
            if i + 1 < len(f):
                builds[f[0]] = f[i + 1]
    return builds


def boot_info(run, name, seconds=90):
    """Reset the board and read its console: SERVING, its Wi-Fi address
    (test/hardware's "WIFI connected ip="), and the access point and channel
    it joined -- the pin build's "WIFI joined bssid=... channel=..." printf
    (a printf, so visible at the test firmware's WARN level), else the ESP
    log's "wifi:connected ... bssid =" INFO line while the level is still
    INFO. Or Nones."""
    _rc, out = run.run(['tk', 'monitor', name, '--reset', '--seconds', str(seconds)],
                       timeout=seconds + 60)
    ip = bssid = channel = None
    for m in re.finditer(r'WIFI connected ip=(\S+)', out):
        ip = m.group(1)  # the last one: a reconnect renews it
    for m in re.finditer(r'WIFI joined bssid=([0-9a-f:]+) channel=(\d+)', out):
        bssid, channel = m.group(1), int(m.group(2))
    for m in re.finditer(r'wifi:connected.*channel (\d+).*bssid = ([0-9a-f:]+)', out):
        if bssid is None:
            bssid, channel = m.group(2), int(m.group(1))
    return 'SERVING' in out, ip, bssid, channel


def _board_int(run, name, path):
    """An int node from the board's console (tk get --serial: the console
    is Admin, answers in seconds, no token, nothing over Wi-Fi -- so a
    board whose HTTP is wedged, or whose Wi-Fi dropped, still answers
    here unless it has rebooted or hung). tk get prints it as JSON, bare
    or under "value"; None when it does not answer."""
    _rc, out = run.run(['tk', 'get', name, path, '--serial'], timeout=120)
    try:
        value = json.loads(out.strip())
    except ValueError:
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, dict) and isinstance(value.get('value'), int):
        return value['value']
    return None


def board_channel(run, name):
    """/net/channel (a uint8) from the board's console; see _board_int."""
    return _board_int(run, name, '/net/channel')


def board_min_heap(run, name):
    """/system/minHeap: the lowest free heap the board has ever seen, a
    historical floor -- peak pressure, not a leak verdict (a current heap
    that does not recover between suites is the leak signal; see
    board_heap). The test firmware mounts this under "system"
    (test/hardware/main/main.cpp:182-183); the nightly firmware calls
    the same quantity /sys/status/minHeap. None when it does not answer."""
    return _board_int(run, name, '/system/minHeap')


def board_heap(run, name):
    """/system/heap: the current free heap (test/hardware/main/main.cpp:182,
    heap_caps_get_free_size; nightly: /sys/status/heap). Logged at the
    same boundaries as board_min_heap so a heap that does not recover
    between suites -- while minHeap only ever falls -- shows up as a
    leak signal for the next card. Diagnostic only: a None here with
    minHeap answering does not stop the run. See _board_int."""
    return _board_int(run, name, '/system/heap')


def finish(run):
    passed = sum(run.results)
    run.note(f'RUN pass={passed} fail={len(run.results) - passed}; log {run.path}')
    return 0 if passed == len(run.results) else 1


def main():
    ap = argparse.ArgumentParser(description='Build, flash and test two boards on the pinned '
                                             'access point, then restore their nightly firmware.')
    ap.add_argument('boards', nargs='*', metavar='NAME',
                    help=f'the two board names, A B (default {" ".join(DEFAULT_BOARDS)})')
    ap.add_argument('--skip-build', action='store_true',
                    help='reuse the build directory instead of rebuilding')
    args = ap.parse_args()
    if len(args.boards) not in (0, 2):
        ap.error('give no board names or exactly two: A B')
    a_name, b_name = args.boards or DEFAULT_BOARDS

    run = Run(a_name, b_name)
    build_dir = os.path.join(TASK, BUILD_DIR_NAME)
    touched = False  # a board flashed with the test firmware? then both get their nightly back
    try:
        if args.skip_build:
            ready = os.path.exists(os.path.join(build_dir, 'flash_args'))
            run.check('build reused with --skip-build', ready,
                      f'{build_dir} has no flash_args: run once without --skip-build first')
        else:
            rc, _ = run.run(['tk', 'build', 'hardware', '--example', os.path.join(REPO, 'test', 'hardware'),
                             '-D', 'TEST_WIFI_BSSID=' + PINNED_BSSID, '--dir', build_dir], timeout=2400)
            run.check('build: test/hardware firmware', rc == 0 and os.path.exists(os.path.join(build_dir, 'flash_args')),
                      f'exit {rc}')
        if not all(run.results):
            run.note('no firmware: the boards were not touched')
            return finish(run)

        for name in (a_name, b_name):
            rc, _ = run.run(['board', 'flash', name, build_dir], timeout=1200)
            run.check(f'{name}: flashed test/hardware (MAC-checked)', rc == 0)
            touched = True
        if not all(run.results):
            run.note('a board did not take the test firmware: restoring')
            return finish(run)

        # One boot each, no reset rounds: the pin makes the access point a
        # build-time fact (the failback runner's wait_boards reset loop is
        # this card's reason to exist).
        ups = {}
        for name in (a_name, b_name):
            serving, ip, bssid, channel = boot_info(run, name)
            run.note(f'  {name}: serving={serving} ip={ip} bssid={bssid} channel={channel}')
            ups[name] = (serving, ip, bssid, channel)

        # Case 1: both boards SERVING, each boot log naming the pinned access
        # point (the pin build printf's the joined bssid+channel at the test
        # firmware's WARN level; an out-of-range pin fails the join and the
        # boot says so instead of roaming).
        run.check(f'{a_name} and {b_name}: SERVING on the pinned BSSID {PINNED_BSSID}',
                  all(v[0] and v[2] == PINNED_BSSID for v in ups.values()),
                  f'serving={[(n, ups[n][0]) for n in ups]} joined={[(n, ups[n][2], ups[n][3]) for n in ups]}')
        if not all(run.results):
            return finish(run)

        # Case 2: one access point, one channel -- /net/channel of the two
        # boards is equal, read back from the API while they are up (the card's
        # done bar: ESP-NOW needs the pair on a single channel; the pin makes it
        # a build-time fact, this checks the fact the board reports).
        channels = {name: board_channel(run, name) for name in (a_name, b_name)}
        run.check(f'{a_name} and {b_name}: same channel (/net/channel equal)',
                  channels[a_name] is not None and channels[a_name] == channels[b_name],
                  f'channels={channels}')
        if not all(run.results):
            return finish(run)

        # Case 3: the e2e suites, no board reset in between -- the pin's
        # point. ESP-NOW between the pair only works on one channel, and these
        # are the suites that relay over it: e2e_nowtp runs the conformance
        # vectors both directions through A's /net/remote, e2e_gateway serves
        # B's tree over HTTP and WebSocket, e2e_udp's gateway-forwarding
        # cases relay over NowTP, and e2e_routes fails a stream over from
        # UDP to NowTP. e2e_nowtp takes two URLs
        # http://<ip>/api, the others two bare IPs; each prints "E2E pass=N
        # fail=M" and exits 0 only on fail=0 (the failback runner's loop and
        # timeout; tk get above did not reset the boards -- tk opens the port
        # without resetting).
        ips = {name: ups[name][1] for name in (a_name, b_name)}
        run.check(f'{a_name} and {b_name}: both boards have an address',
                  all(ips.values()), f'ips={ips}')
        if not all(run.results):
            return finish(run)
        # Probe A before the first suite and after each one: the suites
        # run back to back with no reset, so a board that wedges on a
        # suite (hil-pin-run3.log: A stopped answering HTTP within
        # seconds of e2e_udp's file upload) must show up as a minHeap
        # probe at a known suite boundary, not only as the next suite's
        # missing summary -- which a Wi-Fi drop would also produce. The
        # serial probe still answers when HTTP does not, and a None
        # there means a reboot or a hang, not a lost packet. Probe the
        # current heap (/system/heap) at the same boundaries and log
        # both: minHeap is a floor that only falls, so only a current
        # heap that does not recover between suites is a leak signal.
        # The heap probe follows the minHeap one and is skipped when
        # minHeap did not answer -- no point waiting out its timeout
        # against a dead board.
        min_heap = board_min_heap(run, a_name)
        run.check(f'{a_name}: minHeap before case 3 ({min_heap})', min_heap is not None,
                  'no /system/minHeap answer before the suites')
        heap = board_heap(run, a_name) if min_heap is not None else None
        run.note(f'  {a_name}: heap before case 3 = {heap} (minHeap {min_heap})')
        for script in SCRIPTS:
            if script.endswith('e2e_nowtp.py'):
                args = [f'http://{ips[a_name]}/api', f'http://{ips[b_name]}/api']
            else:
                args = [ips[a_name], ips[b_name]]
            rc, out = run.run(['python3', script] + args, timeout=1200)
            m = re.search(r'E2E pass=(\d+) fail=(\d+)', out)
            run.check(f'{os.path.basename(script)}: every check passed',
                      bool(m) and m.group(2) == '0',
                      m.group(0) if m else f'no E2E summary (exit {rc})')
            heap_after = board_min_heap(run, a_name)
            heap_now = board_heap(run, a_name) if heap_after is not None else None
            run.note(f'  {a_name}: minHeap after {os.path.basename(script)} = {heap_after} '
                     f'(before case 3: {min_heap}); heap after {os.path.basename(script)} = {heap_now} '
                     f'(before case 3: {heap})')
            run.check(f'{a_name}: still answers after {os.path.basename(script)} '
                      f'(minHeap {heap_after})', heap_after is not None,
                      f'no /system/minHeap answer after {os.path.basename(script)}: '
                      f'A wedged or rebooted on this suite')
            if heap_after is None:
                # A is dead (reboot or hang, per the serial probe above):
                # the next suite would only spend its timeout against a
                # board that is not there. The finally still restores
                # both boards' nightly firmware.
                break
            min_heap, heap = heap_after, heap_now
    finally:
        if touched:
            builds = nightly_builds()
            for name in (a_name, b_name):
                build = builds.get(name)
                if not build:
                    run.check(f'{name}: nightly firmware restored', False, 'board list names no build for it')
                    continue
                rc, _ = run.run(['board', 'flash', name, os.path.join(HIL_BUILDS, f'build-{build}')], timeout=1200)
                run.check(f'{name}: nightly firmware restored (build-{build})', rc == 0)
    return finish(run)


if __name__ == '__main__':
    sys.exit(main())