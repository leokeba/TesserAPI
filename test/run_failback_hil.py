"""Repeatable two-board HIL run of the failback-dedupe test (card
failback-dedupe-hil-regression). test/e2e_failback_dedupe.py verifies the
dedupe fix on real hardware but is run by hand: it needs this repo's
test/hardware firmware on two boards, and the nightly boards run TesserKIT
firmware, so the nightly suite cannot reach it. This runner makes the manual
run one command (a script beside the e2e scripts: TesserAPI has no hil.py).

Scenario (case: "full run from a clean state"), the flow of TesserKIT's
test/hil.py build/flash/wait_up, with this repo's firmware and the bench's
`board` tool (MAC-checked flashing):
  1. build:   tk build hardware --example test/hardware, into
              <task>/build-hardware-esp32 (build dirs stay under the task dir)
  2. flash:   board flash devkit-2 <build>    (A, the gateway; MAC-checked)
              board flash gledopto-c <build>  (B, the board whose UDP toggles;
              MAC-checked)
  3. wait:    each board's console, reset, to "SERVING" (test/hardware's
              main.cpp prints it when the API is up), take each IP from
              "WIFI connected ip=" (network.cpp): the bench Wi-Fi hands out
              DHCP, so nothing here is hardcoded. A board joins one access
              point of the bench SSID at boot by signal strength (AGENTS.md):
              across APs the boards' unicast is lost and ESP-NOW, which needs
              one channel, never links, so the boards are reset and read
              round by round, both of them, until they come up on one access
              point (up to eight rounds)
  4. run:     test/e2e_routes.py <ip-A> <ip-B>, then
              test/e2e_failback_dedupe.py <ip-A> <ip-B>
  5. save:    every command's output in <task>/run-failback-<timestamp>-<A>-<B>.log
  6. restore: board flash devkit-2 <nightly builds>/build-classic
              board flash gledopto-c <nightly builds>/build-classic-gledopto
              in a finally, for whatever build `board list` names: a failed
              run still puts the nightly firmware back (the nightly builds
              are $HIL_BUILDS, or $NIGHTLY_HOME/work/hil)
Done: the run ends with e2e_failback_dedupe's "E2E pass=23 fail=0" (its
current pass count) and the boards back on their build's firmware.

Usage:
  python3 test/run_failback_hil.py [--skip-build] [A B]   (default A devkit-2, B gledopto-c)
Takes about twenty minutes: a build, two flashes, the two suites, two restores;
--skip-build reuses the build directory for the second and later runs.
"""
import argparse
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
DEFAULT_BOARDS = ('devkit-2', 'gledopto-c')  # A = the gateway, B = the board whose UDP toggles
BUILD_DIR_NAME = 'build-hardware-esp32'
SCRIPTS = ('test/e2e_routes.py', 'test/e2e_failback_dedupe.py')


class Run:
    """The run's checks and log: every command's output, timestamped, in
    <task>/run-failback-<timestamp>-<A>-<B>.log. Checks print PASS/FAIL and a
    count, like the e2e scripts."""

    def __init__(self, a, b):
        self.results = []
        self.path = os.path.join(TASK, f'run-failback-{time.strftime("%Y%m%d-%H%M%S")}-{a}-{b}.log')
        self.note(f'run_failback_hil: A={a} B={b}')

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


def boot_info(run, name, seconds=45):
    """Reset the board and read its console: SERVING, its Wi-Fi address
    (test/hardware's "WIFI connected ip=") and the access point it joined
    (the ESP log's "bssid ="), or Nones."""
    _rc, out = run.run(['tk', 'monitor', name, '--reset', '--seconds', str(seconds)],
                       timeout=seconds + 60)
    ip = bssid = None
    for m in re.finditer(r'WIFI connected ip=(\S+)', out):
        ip = m.group(1)  # the last one: a reconnect renews it
    for m in re.finditer(r'bssid = ([0-9a-f:]+)', out):
        bssid = m.group(1)
    return 'SERVING' in out, ip, bssid


def wait_boards(run, names, rounds=8, seconds=50):
    """Every board SERVING with an address, both on one access point. The
    bench SSID has several APs (AGENTS.md) and a board joins one at boot by
    signal strength: across APs the boards' unicast is lost in both
    directions and ESP-NOW, which needs one channel, never links -- the
    first run of this script died that way (run-failback-20261218-072409).
    Boards that are not on one access point are reset and read again, both
    of them round by round, until they share one; which one they share does
    not matter, the suites only need the boards to reach each other. A
    board whose boot log has no bssid cannot be checked and is taken as it
    is. {name: ip}, or None when they never share an access point."""
    for rnd in range(1, rounds + 1):
        ups = {}
        for name in names:
            for attempt in range(1, 3):
                serving, ip, bssid = boot_info(run, name, seconds)
                run.note(f'  {name} round {rnd} boot {attempt}: serving={serving} ip={ip} bssid={bssid}')
                if serving and ip:
                    ups[name] = (ip, bssid)
                    break
        if len(ups) == len(names):
            bssids = {b for _ip, b in ups.values() if b is not None}
            if len(bssids) <= 1:
                if any(b is None for _ip, b in ups.values()):
                    run.note("  a board's boot log has no bssid: its access point cannot be checked")
                return {name: ups[name][0] for name in names}
        run.note(f'  round {rnd}: not one access point '
                 f'({", ".join(f"{n} {ups[n][1]}" for n in names if n in ups)}): resetting both')
    run.note(f'  the boards never shared an access point in {rounds} rounds')
    return None


def finish(run):
    passed = sum(run.results)
    run.note(f'RUN pass={passed} fail={len(run.results) - passed}; log {run.path}')
    return 0 if passed == len(run.results) else 1


def main():
    ap = argparse.ArgumentParser(description='Build, flash and test two boards, then restore '
                                             'their nightly firmware.')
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
                             '--dir', build_dir], timeout=2400)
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

        ips = wait_boards(run, (a_name, b_name))
        run.check(f'{a_name} and {b_name}: SERVING on one access point', ips is not None,
                  'a board never came up beside the other on the same AP; see the boot notes')
        if not all(run.results):
            return finish(run)

        for script in SCRIPTS:
            rc, out = run.run(['python3', script, ips[a_name], ips[b_name]], timeout=1200)
            m = re.search(r'E2E pass=(\d+) fail=(\d+)', out)
            run.check(f'{os.path.basename(script)}: every check passed', bool(m) and m.group(2) == '0',
                      m.group(0) if m else f'no E2E summary (exit {rc})')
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
