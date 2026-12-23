"""Host test for run_bssid_pin_hil.py's case 3 (the four suites back to back).

Scenario (copied from test/test_e2e_udp_timeout.py, which fakes the boards
and drives a suite's main() to see whether a dead board fails a check or
aborts the run): case 3 runs e2e_nowtp, e2e_gateway, e2e_udp and
e2e_routes with no board reset in between. e2e_udp's relayed HTTP file
upload (test/e2e_udp.py:191-193) is where board A went quiet in
hil-pin-run3.log, within seconds, and e2e_routes then got no E2E summary.
The case-3 loop (test/run_bssid_pin_hil.py) checked only each script's
summary, so a wedged A (reboot, heap floor, Wi-Fi drop, HTTP-task stall)
was indistinguishable from a suite that merely failed: nothing asked A
whether it still answers, or what its minHeap was, between suites.

The case must reach: the first three suites pass, A is probed for
liveness and /system/minHeap (test/hardware/main/main.cpp:179-181; the
nightly firmware's name for the same quantity is /sys/status/minHeap)
before e2e_routes runs, and the probe's result is reported -- a dead A
fails that check instead of surfacing only as a missing routes summary.
The probe goes over the serial console (tk get --serial, as
board_channel), so it still answers when HTTP does not; a None there
means a reboot or a hang, not a lost packet.

Usage:
  python3 test/test_run_bssid_pin_backtoback.py
"""
import contextlib
import io
import os
import sys
import tempfile

import run_bssid_pin_hil

IPS = {'gledopto-c': '192.168.10.10', 'gledopto-d': '192.168.10.11'}
HEAPS = [30000, 29000, 28000, 27000, 26000]  # before, then after each suite


def fake_run(calls, heaps):
    """A Run.run replacement: boots, flashes and suites succeed, and
    /system/minHeap answers with the next heap in `heaps`."""
    heap_iter = iter(heaps)

    def run(self, cmd, timeout=None):
        calls.append(tuple(cmd))
        if cmd[:2] == ['tk', 'monitor']:
            return 0, (f"WIFI connected ip={IPS[cmd[2]]}\n"
                       f"WIFI joined bssid={run_bssid_pin_hil.PINNED_BSSID} channel=4\n"
                       f"SERVING err=0\n")
        if cmd[:2] == ['tk', 'get'] and cmd[3] == '/net/channel':
            return 0, '4\n'
        if cmd[:2] == ['tk', 'get'] and cmd[3] == '/system/minHeap':
            heap = next(heap_iter)
            return 0, 'no answer\n' if heap is None else f'{heap}\n'
        if cmd[:2] == ['board', 'flash']:
            return 0, 'flashed\n'
        if cmd[0] == 'python3':
            return 0, 'E2E pass=10 fail=0\n'
        raise AssertionError(f'unexpected command: {cmd!r}')

    return run


def drive(heaps):
    """Run main() with --skip-build against the fake Run.run; (code, calls, out)."""
    with tempfile.TemporaryDirectory() as tmp:
        build_dir = os.path.join(tmp, run_bssid_pin_hil.BUILD_DIR_NAME)
        os.makedirs(build_dir)
        open(os.path.join(build_dir, 'flash_args'), 'w').close()
        calls = []
        saved = (run_bssid_pin_hil.Run.run, run_bssid_pin_hil.TASK,
                 run_bssid_pin_hil.HIL_BUILDS, run_bssid_pin_hil.nightly_builds,
                 sys.argv)
        run_bssid_pin_hil.Run.run = fake_run(calls, heaps)
        run_bssid_pin_hil.TASK = tmp
        run_bssid_pin_hil.HIL_BUILDS = tmp
        run_bssid_pin_hil.nightly_builds = lambda: {
            'gledopto-c': 'classic-gledopto', 'gledopto-d': 'classic-gledopto'}
        sys.argv = ['run_bssid_pin_hil.py', '--skip-build', 'gledopto-c', 'gledopto-d']
        out, code = io.StringIO(), None
        try:
            with contextlib.redirect_stdout(out):
                code = run_bssid_pin_hil.main()
        finally:
            (run_bssid_pin_hil.Run.run, run_bssid_pin_hil.TASK,
             run_bssid_pin_hil.HIL_BUILDS, run_bssid_pin_hil.nightly_builds,
             sys.argv) = saved
        return code, calls, out.getvalue()


def kinds(calls):
    out = []
    for cmd in calls:
        if cmd[0] == 'python3':
            out.append(os.path.basename(cmd[1]))
        elif cmd[:2] == ('tk', 'get') and len(cmd) > 3 and cmd[3] == '/system/minHeap':
            out.append('probe')
    return out


def main():
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    code, calls, out = drive(HEAPS)
    check('pinned back-to-back: A still answers HTTP after udp file upload, before routes',
          code == 0 and kinds(calls) == ['probe', 'e2e_nowtp.py', 'probe', 'e2e_gateway.py',
                                         'probe', 'e2e_udp.py', 'probe', 'e2e_routes.py', 'probe']
          and 'minHeap after e2e_udp.py = 27000' in out,
          (code, kinds(calls), out[-600:]))

    # A wedges on e2e_udp (its file upload, as in hil-pin-run3.log): the
    # post-udp probe gets no answer. The run must fail at that boundary
    # and not spend the routes suite against a dead board.
    code, calls, out = drive([30000, 29000, 28000, None])
    check('pinned back-to-back: A dead after udp stops case 3 before routes',
          code == 1 and kinds(calls) == ['probe', 'e2e_nowtp.py', 'probe', 'e2e_gateway.py',
                                         'probe', 'e2e_udp.py', 'probe']
          and 'FAIL gledopto-c: still answers after e2e_udp.py' in out,
          (code, kinds(calls), out[-600:]))

    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
