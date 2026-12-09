#!/usr/bin/env python3
"""Integration tests: the real relay binary between mocks of its neighbours.

    module 1b (mock_ied.py)  --UDP 5000-->  relay  --UDP 8080 broadcast-->  module 3 (Monitor)
                                                                           module 6 (Actuator)

Each test starts a fresh relay process, plays one scenario and checks the
events that come out. Three kinds of check are used:
  * an oracle: relay_model.py runs the same algorithm on the same packets,
    and the relay must produce the same events (function, start/end, ts);
  * the standard itself: 51 trip times are compared with the closed-form IEC
    curve, so the model and the relay can't both be wrong the same way;
  * the relay's own counters, from the STATS line it logs at shutdown.

Run with `make itest` (or `make itest-quick` to skip the real-time tests), or:
    python3 python_code/test_relay.py --binary binaries/relay_itest.exe [-v] [-k name]
"""

import argparse
import dataclasses
import json
import os
import re
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from mock_ied import Ied, Profile, Sender, merge, PERIOD_MS          # noqa: E402
from mock_listener import EventListener, Monitor, Actuator           # noqa: E402
import relay_model as rm                                             # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
BINARY = os.path.join(HERE, '..', 'binaries', 'relay_itest.exe')
WRAPPER = []        # e.g. ['setarch', 'x86_64', '-R'] for TSan builds
QUICK = False
LISTEN_PORT = 5000
EVENT_PORT = 8080
# Broadcast the mocks use. Loopback broadcast reaches every local listener
# but never leaves the machine, so the tests don't put traffic on the LAN.
LOCAL_BCAST = '127.255.255.255'
# Copies sent after each event's original (EVENT_RETX_COUNT in common.h).
RETX_COUNT = 4

def meas(ied_id, ts, a, b=None, c=None):
    """A measurement packet; b and c default to a (balanced)."""
    return {'id': ied_id, 'ts': ts, 'rmsA': a,
            'rmsB': a if b is None else b, 'rmsC': a if c is None else c}


SPEED = 20          # accelerated tests: simulated seconds per wall second
TS_TOL = PERIOD_MS * rm.TS_PER_MS      # in ts units (us)
MS = rm.TS_PER_MS                       # ts units per millisecond


def slow(test):
    """Real-time tests: skipped with --quick (checked at run time, since
    --quick is parsed after this module is imported)."""
    def wrapper(self, *a, **kw):
        if QUICK:
            self.skipTest('slow (real-time); run without --quick')
        return test(self, *a, **kw)
    wrapper.__name__, wrapper.__doc__ = test.__name__, test.__doc__
    return wrapper


def port_in_use(port):
    """True if some socket is bound to UDP `port` (another relay running?)."""
    hexport = f':{port:04X}'
    for path in ('/proc/net/udp', '/proc/net/udp6'):
        try:
            with open(path) as f:
                next(f)
                for line in f:
                    if line.split()[1].endswith(hexport):
                        return True
        except OSError:
            pass
    return False


class RelayProcess:
    """The relay under test, with stderr captured to a temp file."""

    def __init__(self, binary, args=()):
        self.binary = binary
        self.args = list(args)
        self.log = tempfile.NamedTemporaryFile(prefix='relay_', suffix='.log', delete=False)
        self.proc = None
        self.returncode = None

    def start(self, timeout=3.0):
        self.proc = subprocess.Popen(WRAPPER + [self.binary] + self.args, stdout=subprocess.DEVNULL,
                                     stderr=self.log)
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if 'Listening on UDP port' in self.read_log():
                return self
            if self.proc.poll() is not None:
                break
            time.sleep(0.01)
        self.stop()
        raise RuntimeError('relay did not start:\n' + self.read_log())

    def read_log(self):
        with open(self.log.name, errors='replace') as f:
            return f.read()

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def stop(self, timeout=5.0):
        """SIGTERM, wait, and return the parsed STATS line (or {})."""
        if self.proc is None:
            return {}
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
                self.returncode = 'hung'
                return {}
        self.returncode = self.proc.returncode
        m = re.search(r'STATS (.*)', self.read_log())
        if not m:
            return {}
        return {k: int(v) for k, v in (kv.split('=') for kv in m.group(1).split())}

    def cleanup(self):
        self.log.close()
        os.unlink(self.log.name)


class RelayTestCase(unittest.TestCase):
    """Fresh relay + one event listener + one unicast sender per test.
    With AUTOSTART = False the test starts the relay itself (start_relay),
    e.g. to pass it a config file."""

    AUTOSTART = True

    def setUp(self):
        self.relay = None
        self.t0 = time.time_ns() // 1000     # us, like module 1
        self._stats = None
        if self.AUTOSTART:
            self.start_relay()

    def start_relay(self, *args):
        self.relay = RelayProcess(BINARY, args).start()
        self.events = EventListener(EVENT_PORT)
        self.sender = Sender('127.0.0.1', LISTEN_PORT)

    def tearDown(self):
        if self.relay is None:
            return
        self.sender.close()
        self.events.close()
        if self._stats is None:
            self.stop_relay()
        log = self.relay.read_log()
        self.relay.cleanup()
        if self.relay.returncode != 0:
            self.fail(f'relay exit status {self.relay.returncode}; log tail:\n{log[-2000:]}')
        # Sanitizer builds (make tsan/asan) report here without failing the exit.
        if 'Sanitizer' in log or 'runtime error:' in log:
            self.fail('sanitizer report in relay log:\n' + log[-4000:])

    def stop_relay(self):
        self._stats = self.relay.stop()
        return self._stats

    # ---- helpers -------------------------------------------------------

    def ied(self, ied_id, segments, **kw):
        return Ied(ied_id, Profile(segments), self.t0, **kw)

    def play(self, timed, speed=SPEED, **kw):
        self.sender.play(timed, speed=speed, **kw)
        self.events.wait_quiet()

    def assert_matches_model(self, packets, params=rm.DEFAULT):
        """The relay's events equal the reference model's, per IED. params
        is one rm.Params for every IED, or a dict {ied_id: rm.Params}."""
        if isinstance(params, dict):
            expected = {}
            for ied_id in {p['id'] for p in packets}:
                expected.update(rm.expected_events(
                    [p for p in packets if p['id'] == ied_id], params[ied_id]))
        else:
            expected = rm.expected_events(packets, params)
        got = self.events.by_ied()
        self.assertEqual(sorted(got), sorted(expected),
                         'IEDs with events differ from the model')
        for ied_id, exp in expected.items():
            evs = got[ied_id]
            self.assertEqual([e[:2] for e in evs], [e[:2] for e in exp],
                             f'IED {ied_id}: event sequence differs')
            # The tripped phases may differ only where the ts does (a packet
            # or two of RMS-window skew), so compare them where ts agrees.
            for (f, e, ts, ph), (_, _, ets, eph) in zip(evs, exp):
                if ts == ets:
                    self.assertEqual(ph, eph, f'IED {ied_id}: {f} {e} at ts {ts}: '
                                              f'phases {ph!r}, model {eph!r}')
                self.assertLessEqual(abs(ts - ets), TS_TOL,
                                     f'IED {ied_id}: {f} {e} at ts {ts}, model {ets}')

    def ms_after(self, ts, sim_sec):
        """Milliseconds from simulated second `sim_sec` to timestamp `ts`."""
        return (ts - self.t0 - sim_sec * rm.TS_PER_SEC) / MS

    def first(self, ied_id, function, event='start'):
        return self.first_event(ied_id, function, event)[2]

    def first_event(self, ied_id, function, event='start'):
        """(function, event, ts, phases) of the first matching event."""
        for ev in self.events.by_ied().get(ied_id, []):
            if ev[0] == function and ev[1] == event:
                return ev
        self.fail(f'IED {ied_id}: no {function} {event} event; got '
                  f'{self.events.by_ied().get(ied_id)}')

    def stats_ok(self, stats, sent):
        """Every packet reached the relay and none was lost inside it."""
        self.assertEqual(stats.get('rx'), sent, f'relay received {stats} of {sent}')
        self.assertEqual(stats.get('queue_drops'), 0, stats)
        self.assertEqual(stats.get('rejected'), 0, stats)


# =========================================================================
# Protection behaviour (accelerated time: the relay only sees packet ts)
# =========================================================================

class TestProtection(RelayTestCase):

    def test_normal_load_produces_no_events(self):
        ieds = [self.ied(i, [(3.0, 1 + i)], noise=0.02) for i in range(1, 9)]  # < 10 A pickup
        timed = merge(ieds)
        self.play(timed)
        stats = self.stop_relay()
        self.assertEqual(self.events.snapshot(), [])
        self.stats_ok(stats, len(timed))
        self.assertEqual(stats['parse_err'], 0)

    def test_short_circuit_trips_50_only_on_the_faulted_ied(self):
        ieds = [self.ied(i, [(2.0, 5)], noise=0.01) for i in (1, 2, 3, 5, 6)]
        ieds.append(self.ied(4, [(1.0, 5), (0.08, 300), (1.0, 0)]))
        timed = merge(ieds)
        self.play(timed)
        self.assertEqual(sorted(self.events.by_ied()), [4], 'only IED 4 may trip')
        self.assertEqual([e[:2] for e in self.events.by_ied()[4]],
                         [(50, 'start'), (50, 'end')])
        # Module 1 sends at once on a large change, so detection must not
        # wait for the next 10 ms period.
        delay = self.ms_after(self.first(4, 50), 1.0)
        self.assertTrue(0 <= delay <= 5, f'50 detected {delay} ms after the fault')
        self.assert_matches_model([p for _, p in timed])

    def test_51_trip_times_follow_the_iec_curve(self):
        multiples = {11: 1.5, 12: 2.0, 13: 3.0, 14: 4.0}    # 40 A < 50 pickup
        ieds = []
        for ied_id, m in multiples.items():
            t = rm.iec_trip_time(m)
            ieds.append(self.ied(ied_id, [(1.0, 5), (t + 0.5, m * 10), (1.0, 5)]))
        timed = merge(ieds)
        self.play(timed)
        for ied_id, m in multiples.items():
            expected = rm.iec_trip_time(m) * 1000
            got = self.ms_after(self.first(ied_id, 51), 1.0)
            tol = max(40, 0.01 * expected)      # one-cycle RMS window + one period
            with self.subTest(ied=ied_id, m=m):
                self.assertLess(abs(got - expected), tol,
                                f'm={m}: tripped after {got} ms, IEC says {expected:.0f} ms')
                self.first(ied_id, 51, 'end')    # requirement d: end of event
                self.assertNotIn(50, [e[0] for e in self.events.by_ied()[ied_id]])
        self.assert_matches_model([p for _, p in timed])

    def test_51_remembers_a_recent_overload(self):
        # IED 21 rests long enough (10 s at m=0.5, full reset takes 9 s);
        # IED 22 rests 1 s and must trip early in the second overload.
        a = self.ied(21, [(3.0, 20), (10.0, 5), (3.0, 20), (0.5, 5)])
        b = self.ied(22, [(3.0, 20), (1.0, 5), (3.0, 20), (0.5, 5)])
        timed = merge([a, b])
        self.play(timed)
        self.assertNotIn(21, self.events.by_ied(), 'IED 21 should have fully reset')
        t_trip, t_reset = rm.iec_trip_time(2.0), rm.iec_reset_time(0.5)
        acc = 3.0 / t_trip - 1.0 / t_reset
        expected = (1.0 - acc) * t_trip * 1000
        got = self.ms_after(self.first(22, 51), 4.0)
        self.assertLess(abs(got - expected), 60,
                        f'tripped {got} ms into the 2nd overload, expected {expected:.0f}')
        self.assert_matches_model([p for _, p in timed])

    def test_gap_longer_than_dt_lim_holds_51(self):
        # A gap over DT_LIM is lost data: not integrated, but the 51 state is
        # held (it used to be reset, which sent a false "end" mid-fault).
        # IED 31: 3 s at m=2, a 3 s gap, more m=2: trips 5 s of *data* in.
        # IED 32: trips, then a 3 s gap while still faulted: no "end" until
        # the current really drops.
        t_trip = rm.iec_trip_time(2.0)
        def with_gap(ied_id, before, gap, after):
            ied = self.ied(ied_id, [(before, 20), (gap, 20), (after, 20), (0.5, 5)])
            return [(t, p) for t, p in ied.packets()
                    if not before < t < before + gap]
        timed = sorted(with_gap(31, 3.0, 3.0, 3.0) + with_gap(32, 6.0, 3.0, 2.0),
                       key=lambda tp: (tp[0], tp[1]['id']))
        self.play(timed)
        got = self.ms_after(self.first(31, 51), 6.0 + t_trip - 3.0)
        self.assertLess(abs(got), 60, f'IED 31 tripped {got} ms off the held-accumulator time')
        self.assertEqual([e[:2] for e in self.events.by_ied()[32]],
                         [(51, 'start'), (51, 'end')])
        self.assertGreater(self.ms_after(self.first(32, 51, 'end'), 11.0), 0,
                           'IED 32: 51 ended during the gap, not when the current dropped')
        self.assert_matches_model([p for _, p in timed])
        stats = self.stop_relay()
        self.assertEqual(stats['ts_gaps'], 2, stats)
        self.assertRegex(self.relay.read_log(), r'\[worker 31\] No data for 3\.0\d* s')

    def test_mcu_restart_is_detected_and_state_held(self):
        # The MCU reboots: its clock starts again at ~0.43 s (module 1's first
        # packet after boot), far behind the last ts. Before, every later
        # packet was dropped as old until the new clock caught up.
        # IED 33 restarts at 3 s of m=2 and must trip 2 s after the restart
        # (accumulator held). IED 34 restarts while tripped: no "end".
        t_trip = rm.iec_trip_time(2.0)
        boot = 430_000
        def restarted(ied_id, before, after):
            # waveform=False: a fresh sliding RMS window would start empty
            # after the reboot; module 1 only sends once its window is full.
            a = self.ied(ied_id, [(before, 20)], waveform=False)
            b = Ied(ied_id, Profile([(after, 20), (0.5, 5)]), boot, waveform=False)
            return list(a.packets()) + [(before + 0.001 + t, p) for t, p in b.packets()]
        timed = sorted(restarted(33, 3.0, 3.0) + restarted(34, 6.0, 2.0),
                       key=lambda tp: (tp[0], tp[1]['id']))
        self.play(timed)
        start33 = self.first(33, 51)
        self.assertLess(start33, self.t0, 'IED 33 must trip on the new timeline')
        # The first RESTART_CONFIRM - 1 packets after the reboot are dropped.
        got_ms = (start33 - boot) / MS - (t_trip - 3.0) * 1000
        self.assertLess(abs(got_ms - (rm.RESTART_CONFIRM - 1) * PERIOD_MS), 60, got_ms)
        self.assertEqual([e[:2] for e in self.events.by_ied()[34]],
                         [(51, 'start'), (51, 'end')])
        self.assertLess(self.first(34, 51, 'end'), self.t0, 'IED 34: 51 ended at the restart')
        self.assert_matches_model([p for _, p in timed])
        stats = self.stop_relay()
        self.assertEqual(stats['restarts'], 2, stats)
        self.assertEqual(stats['old'], 2 * (rm.RESTART_CONFIRM - 1), stats)
        self.assertRegex(self.relay.read_log(), r'\[worker 33\] ts went back .*MCU restarted')

    def test_50_hysteresis_prevents_chatter(self):
        # Current flickering around the 50 A pickup: one start, one end.
        flicker = [(0.02, 51 if i % 2 == 0 else 49) for i in range(50)]
        ied = self.ied(41, [(0.5, 5)] + flicker + [(0.2, 40), (0.5, 5)])
        timed = merge([ied])
        self.play(timed)
        self.assertEqual([e[:2] for e in self.events.by_ied()[41]],
                         [(50, 'start'), (50, 'end')])
        self.assert_matches_model([p for _, p in timed])

    # ---- three-phase behaviour ------------------------------------------

    def test_single_phase_fault_names_the_faulted_phase(self):
        faults = {51: (300, 5, 5), 52: (5, 300, 5), 53: (5, 5, 300), 54: (300, 300, 5)}
        ieds = [self.ied(i, [(0.5, 5), (0.08, f), (0.5, 5)]) for i, f in faults.items()]
        timed = merge(ieds)
        self.play(timed)
        want = {51: 'A', 52: 'B', 53: 'C', 54: 'AB'}
        for ied_id, phases in want.items():
            with self.subTest(ied=ied_id):
                self.assertEqual([e[:2] for e in self.events.by_ied()[ied_id]],
                                 [(50, 'start'), (50, 'end')])
                self.assertEqual(self.first_event(ied_id, 50)[3], phases)
                self.assertEqual(self.first_event(ied_id, 50, 'end')[3], '')
        # The event carries every phase current; "current" is the largest.
        for _t, ev in self.events.snapshot():
            if ev['event'] == 'start':
                phs = [ev['rmsA'], ev['rmsB'], ev['rmsC']]
                self.assertEqual(ev['current'], max(phs), ev)
                self.assertGreaterEqual(ev['current'], rm.DEFAULT.pickup50, ev)
        self.assert_matches_model([p for _, p in timed])

    def test_50_dropout_is_per_phase(self):
        # Phase A trips at 60 A. Phase B sits at 48 A the whole time: under
        # the 50 A pickup, above the 47.5 A dropout. B never picked up, so it
        # must not hold the trip once A clears.
        pre, ts = [], self.t0
        for k in range(40):
            a = 60.0 if 10 <= k < 20 else 5.0
            pre.append(meas(61, ts + 10 * k * MS, a, 48.0, 5.0))
        for p in pre:
            self.sender.send(p)
            time.sleep(0.0005)
        self.events.wait_quiet()
        self.assertEqual([e[:2] + e[3:] for e in self.events.by_ied()[61]],
                         [(50, 'start', 'A'), (50, 'end', '')])
        self.assertEqual(self.first(61, 50, 'end'), self.t0 + 200 * MS)
        self.assert_matches_model(pre)

    def test_51_accumulates_each_phase_separately(self):
        # IED 71: phase A then phase B, each at m=2 for 60 % of the trip time.
        # Separate accumulators: no trip (one shared accumulator would trip).
        # IED 72: phases A and C together at m=2 until well past the trip
        # time: 51 trips on "AC".
        t = rm.iec_trip_time(2.0)
        a = self.ied(71, [(0.5, 5), (0.6 * t, (20, 5, 5)), (0.6 * t, (5, 20, 5)), (0.5, 5)])
        b = self.ied(72, [(0.5, 5), (t + 0.5, (20, 5, 20)), (0.5, 5)])
        timed = merge([a, b])
        self.play(timed)
        self.assertNotIn(71, self.events.by_ied())
        self.assertEqual(self.first_event(72, 51)[3], 'AC')
        got = self.ms_after(self.first(72, 51), 0.5)
        self.assertLess(abs(got - t * 1000), 60)
        self.assert_matches_model([p for _, p in timed])

    def test_many_ieds_in_parallel_are_independent(self):
        ieds = []
        for i in range(30):
            ied_id = 100 + i
            kind = i % 3
            if kind == 0:
                seg = [(8.0, 4 + i % 5)]
            elif kind == 1:
                seg = [(1.0, 5), (6.0, 20 + 5 * (i % 4)), (1.0, 5)]
            else:
                seg = [(1.0 + 0.1 * i, 5), (0.05, 200 + 10 * i), (6.0, 2)]
            ieds.append(Ied(ied_id, Profile(seg), self.t0, waveform=False, noise=0.01))
        timed = merge(ieds)
        self.play(timed)
        stats = self.stop_relay()
        self.stats_ok(stats, len(timed))
        self.assert_matches_model([p for _, p in timed])
        tripped = {i for i, evs in self.events.by_ied().items() if evs}
        self.assertEqual(tripped, {100 + i for i in range(30) if i % 3})


# =========================================================================
# Robustness: bad input, ordering, limits, shutdown
# =========================================================================

class TestRobustness(RelayTestCase):

    BAD = [
        b'',
        b'not json',
        b'\xff\xfe\x00binary',
        b'[1, 2, 3]',
        b'null',
        b'{"id": 1}',                                         # missing fields
        b'{"id": 1, "ts": 5}',
        b'{"ts": 5, "rmsA": 3, "rmsB": 3, "rmsC": 3}',
        b'{"id": 1, "ts": 5, "rmsA": 3, "rmsB": 3}',          # a phase missing
        b'{"id": 1, "ts": 5, "rmsB": 3, "rmsC": 3}',
        b'{"id": 1, "ts": 5, "current": 3}',                  # old single-phase format
        b'{"id": "1", "ts": 5, "rmsA": 3, "rmsB": 3, "rmsC": 3}',   # wrong types
        b'{"id": 1, "ts": "5", "rmsA": 3, "rmsB": 3, "rmsC": 3}',
        b'{"id": 1, "ts": 5, "rmsA": 3, "rmsB": "3", "rmsC": 3}',
        b'{"id": 1.5, "ts": 5, "rmsA": 3, "rmsB": 3, "rmsC": 3}',   # not integers
        b'{"id": 1, "ts": 5.5, "rmsA": 3, "rmsB": 3, "rmsC": 3}',
        b'{"id": 1, "ts": 5, "rmsA": 3, "rmsB": 3, "rmsC": NaN}',
        b'{"id": 1, "ts": 5, "rmsA": 1e400, "rmsB": 3, "rmsC": 3}', # infinite
        b'{"id": 1, "ts": 1e300, "rmsA": 3, "rmsB": 3, "rmsC": 3}', # ts too large
        b'{"id": 99999999999, "ts": 5, "rmsA": 3, "rmsB": 3, "rmsC": 3}',  # id > int32
        b'{"id": 1, "ts": 5, "rmsA": 3, "rmsB": 3, "rmsC": 3',      # truncated
        b'{"id": 1, "ts": 5, "rmsA": 3, "rmsB": 3, "rmsC": ' + b'1' * 3000 + b'}',  # > recv buffer
        # Traffic from the other modules that may share the network:
        b'{"type": "filter_report", "events_total": 12, "per_ied": {"3": 4}}',
        b'{"type": "cep_alarm", "root_cause": "feeder", "count": 1834}',
    ]

    def test_bad_and_foreign_packets_are_counted_and_ignored(self):
        for payload in self.BAD:
            self.sender.send_raw(payload)
        # A valid packet with extra fields, then a real fault: still protected.
        ied = self.ied(7, [(0.5, 5), (0.05, 400), (0.5, 0)])
        timed = merge([ied])
        for _, p in timed:
            p.update({'ia': p['rmsA'], 'freq': 60.0, 'unit': 'A'})
        self.play(timed)
        self.assertTrue(self.relay.alive())
        stats = self.stop_relay()
        self.assertEqual(stats['parse_err'], len(self.BAD), stats)
        self.assertEqual([e[:2] for e in self.events.by_ied()[7]],
                         [(50, 'start'), (50, 'end')])
        self.assertEqual(self.events.garbage, [])

    def test_each_event_is_repeated_with_the_same_seq(self):
        ied = self.ied(81, [(0.5, 5), (0.08, 300), (0.5, 5)])
        self.play(merge([ied]))
        self.assertEqual([e[:2] for e in self.events.by_ied()[81]],
                         [(50, 'start'), (50, 'end')])
        by_seq = {}
        for t, ev in self.events.all_copies():
            by_seq.setdefault(ev['seq'], []).append((t, ev))
        self.assertEqual(len(by_seq), 2, 'start and end must have distinct seq')
        for seq, copies in by_seq.items():
            with self.subTest(seq=seq):
                self.assertEqual(sorted(ev['retx'] for _, ev in copies),
                                 list(range(RETX_COUNT + 1)))
                strip = [{k: v for k, v in ev.items() if k != 'retx'} for _, ev in copies]
                self.assertTrue(all(d == strip[0] for d in strip), strip)
                # Spaced out (1, 3, 7, 15 ms after the original), but all
                # gone well within the 10 ms + margin a consumer can wait.
                ts = sorted(t for t, _ in copies)
                self.assertGreater(ts[-1] - ts[0], 0.005, 'copies were not spaced out')
                self.assertLess(ts[-1] - ts[0], 0.2)

    def test_timing_is_logged(self):
        ied = self.ied(82, [(0.5, 5), (0.08, 300), (0.5, 5)])
        timed = merge([ied])
        self.play(timed)
        self.stop_relay()
        log = self.relay.read_log()
        # Every line starts with the wall-clock time.
        self.assertRegex(log, r'(?m)^\d\d:\d\d:\d\d\.\d{3} \[pcap\] Listening')
        sent = re.findall(r'\[worker 82\] Sent \((\d+) us after receipt\)', log)
        self.assertEqual(len(sent), 2, log[-2000:])
        m = re.search(r'\[worker 82\] TIMING total \S+ pkts=(\d+) proc_us p50=(\d+) '
                      r'p99=(\d+) max=(\d+) \| events=(\d+) event_us p50=\d+ p99=\d+ '
                      r'max=(\d+) \| ts_step_ms max=([\d.]+) \| gaps=0 restarts=0', log)
        self.assertIsNotNone(m, log[-2000:])
        pkts, p50, p99, pmax, events, emax = map(int, m.groups()[:6])
        self.assertEqual(pkts, len(timed))
        self.assertEqual(events, 2)
        self.assertLessEqual(p50, p99)
        self.assertLessEqual(p99, pmax)
        self.assertEqual(emax, max(map(int, sent)))
        self.assertLess(emax, 50_000)
        # The mock sends a packet every PERIOD_MS, plus one on each change.
        self.assertLessEqual(float(m.group(7)), PERIOD_MS + 0.01)

    def test_malformed_packets_are_counted_but_logged_once_a_second(self):
        bad = b'{"id": 1, "ts": 5, "rmsA": null, "rmsB": null, "rmsC": null}'
        for _ in range(200):
            self.sender.send_raw(bad)
        time.sleep(0.3)
        stats = self.stop_relay()
        self.assertEqual(stats['parse_err'], 200, stats)
        lines = re.findall(r'Rejected malformed packet', self.relay.read_log())
        self.assertLessEqual(len(lines), 2)

    def test_duplicates_and_stale_packets_are_dropped(self):
        ied = self.ied(8, [(2.0, 5)])
        clean = [p for _, p in ied.packets()]
        stream, stale = [], 0
        for i, p in enumerate(clean):
            stream.append(p)
            stream.append(dict(p))                       # duplicate
            if i >= 5 and i % 20 == 0:
                # A late packet carrying an old fault reading must not trip.
                stream.append(dict(clean[i - 5], rmsA=900.0, rmsB=900.0, rmsC=900.0))
                stale += 1
        for p in stream:
            self.sender.send(p)
            time.sleep(0.0002)
        self.events.wait_quiet()
        stats = self.stop_relay()
        self.assertEqual(self.events.snapshot(), [])
        self.assertEqual(stats['old'], len(clean) + stale, stats)

    def test_worker_limit_rejects_new_ieds_but_keeps_protecting(self):
        maxworkers = 128
        ids = list(range(1000, 1000 + maxworkers + 2))
        for k in range(3):
            for ied_id in ids:
                self.sender.send(meas(ied_id, self.t0 + 10 * k * MS, 5.0))
            time.sleep(0.05)
        # An IED that got a worker still trips.
        self.sender.send(meas(1000, self.t0 + 100 * MS, 5.0, 500.0, 5.0))
        self.assertIsNotNone(self.events.wait_for(lambda e: e['mcu_id'] == 1000))
        stats = self.stop_relay()
        self.assertEqual(stats['rejected'], 2 * 3, stats)
        self.assertNotIn(ids[-1], self.events.by_ied())

    def test_clean_shutdown_while_receiving(self):
        ieds = [Ied(200 + i, Profile([(10.0, 5)]), self.t0, waveform=False)
                for i in range(20)]
        timed = merge(ieds)
        th = threading.Thread(target=self.sender.play, args=(timed,),
                              kwargs={'speed': 1.0}, daemon=True)
        th.start()
        time.sleep(1.0)
        t = time.monotonic()
        stats = self.stop_relay()
        took = time.monotonic() - t
        self.sender.stop()
        th.join(2.0)
        self.assertEqual(self.relay.returncode, 0)
        self.assertLess(took, 2.0, f'shutdown took {took:.2f} s')
        self.assertGreater(stats.get('rx', 0), 0)


# =========================================================================
# Config file (utils/source/config.c): per-MCU params, strict validation
# =========================================================================

class TestConfig(RelayTestCase):
    """Each test starts the relay with its own config file, feeds every IED
    the same current and checks each IED against the model with the params
    the file should have given it. 60 A tells the params apart: it trips 50
    at the built-in 50 A pickup but not at 70 A; 51 trips about 1.3 s in at
    pickup51 20 A / tms 0.2, 2.1 s in at the built-in 10 A / 0.5, and not
    within the 3 s at pickup51 40 A."""

    AUTOSTART = False
    PROFILE = [(0.5, 5), (3.0, 60), (0.5, 5)]

    def write_config(self, content):
        """Path of a temp file holding content (a dict, or raw text)."""
        f = tempfile.NamedTemporaryFile('w', prefix='relay_cfg_', suffix='.json',
                                        delete=False)
        with f:
            f.write(content if isinstance(content, str) else json.dumps(content))
        self.addCleanup(os.unlink, f.name)
        return f.name

    def run_ieds(self, ids, params):
        timed = merge([self.ied(i, self.PROFILE) for i in ids])
        self.play(timed)
        self.assert_matches_model([p for _, p in timed], params)

    def assert_logged(self, pattern):
        self.assertRegex(self.relay.read_log(), pattern)

    def test_entries_override_file_defaults_and_bad_entries_are_ignored(self):
        cfg = {
            'default50': {'pickup50': 70},
            'default51': {'pickup51': 20, 'tms': 0.2},
            'mcus': [
                {'id': 1},                                    # file defaults
                {'id': 2, 'pickup50': 100, 'pickup51': 40},   # no events
                {'id': 8, 'pickup50': 30, 'k': 0.28},         # 50 trips
                # Each would trip 50 at 30 A if it were applied.
                {'id': 3, 'pickup50': 30, 'dropout50': 1.5},  # out of range
                {'id': 4, 'pickup50': 30, 'k_rest': 1},       # unknown key
                {'id': 5, 'pickup50': 30},                    # duplicate id
                {'id': 5, 'pickup50': 35},
                {'id': 6, 'pickup50': 30, 'tms': '0.1'},      # not a number
                {'pickup50': 30},                             # no id
            ],
        }
        self.start_relay(self.write_config(cfg))
        file_default = dataclasses.replace(rm.DEFAULT, pickup50=70, pickup51=20, tms=0.2)
        params = {i: file_default for i in range(1, 9)}       # 7 has no entry
        params[2] = dataclasses.replace(file_default, pickup50=100, pickup51=40)
        params[8] = dataclasses.replace(file_default, pickup50=30, k=0.28)
        self.run_ieds(range(1, 9), params)
        self.assertNotIn(2, self.events.by_ied())
        self.assertEqual(self.first_event(8, 50)[:2], (50, 'start'))
        for ied_id in (3, 4, 5, 6):
            self.assert_logged(rf'\[config\][^\n]*id {ied_id}\b[^\n]*ignored')
        self.assert_logged(r'\[config\] loaded .*: 3 MCUs configured, 6 entries rejected')

    def test_invalid_default_block_keeps_the_built_in_values(self):
        cfg = {'default50': {'pickup50': 0}, 'default51': {'pickup51': 20, 'tms': 0.2}}
        self.start_relay(self.write_config(cfg))
        # 50 from the built-in defaults (trips at 60 A), 51 from the file.
        self.run_ieds([1], dataclasses.replace(rm.DEFAULT, pickup51=20, tms=0.2))
        self.first(1, 50)
        self.assert_logged(r'\[config\] default50 ignored')

    def test_broken_file_uses_the_built_in_defaults(self):
        self.start_relay(self.write_config('{"mcus": [ {"id": 1, "pickup50": 70}'))
        self.run_ieds([1, 2], rm.DEFAULT)
        self.assert_logged(r'\[config\] .* is not a JSON object')

    def test_field_names_come_from_the_config(self):
        cfg = {'fields': {'id': 'dev', 'ts': ['time.us', 'ts_us'],
                          'phases': [['ia', 'win.A'], 'ib', 'ic']}}
        self.start_relay(self.write_config(cfg))
        timed = merge([self.ied(i, self.PROFILE) for i in (1, 2)])
        for k, (_, p) in enumerate(timed):
            q = {'dev': p['id'], 'ib': p['rmsB'], 'ic': p['rmsC'], 'other': 1}
            # Alternate between the first and the second path of ts and A.
            if k % 2:
                q.update({'time': {'us': p['ts']}, 'ia': p['rmsA']})
            else:
                q.update({'ts_us': p['ts'], 'win': {'A': p['rmsA'], 'B': 0}})
            self.sender.send(q)
            time.sleep(0.0002)
        self.events.wait_quiet()
        self.assert_matches_model([p for _, p in timed])
        self.first(1, 50)
        # The default names are no longer read; a present null is not skipped.
        self.sender.send(meas(1, self.t0, 5.0))
        self.sender.send({'dev': 1, 'ts': self.t0, 'ia': None, 'win': {'A': 5},
                          'ib': 5, 'ic': 5})
        time.sleep(0.3)             # let the relay read them before SIGTERM
        stats = self.stop_relay()
        self.assertEqual(stats['rx'], len(timed) + 2, stats)
        self.assertEqual(stats['parse_err'], 2, stats)
        self.assert_logged(r'\[config\] fields: id=dev ts=time\.us\|ts_us A=ia\|win\.A B=ib C=ic')

    def test_invalid_fields_block_keeps_the_built_in_names(self):
        for fields, why in [({'id': 'dev', 'phases': ['a', 'b']}, 'list of 3'),
                            ({'idd': 'dev'}, 'unknown key'),
                            ({'ts': 'a..b'}, 'bad path'),
                            ({'ts': ['a', 'b', 'c', 'd', 'e']}, '1 to 4 paths')]:
            with self.subTest(fields=fields):
                self.start_relay(self.write_config({'fields': fields}))
                self.run_ieds([1], rm.DEFAULT)
                self.assert_logged(r'\[config\] fields: [^\n]*' + re.escape(why))
                self.assert_logged(r'\[config\] fields ignored')
                self.assert_logged(r'\[config\] fields: id=id ts=ts A=rmsA B=rmsB C=rmsC')
                self.tearDown()
                self.relay, self._stats = None, None

    def test_missing_file_uses_the_built_in_defaults(self):
        self.start_relay(os.path.join(tempfile.gettempdir(), 'no_such_relay_config.json'))
        self.run_ieds([1, 2], rm.DEFAULT)
        self.assert_logged(r'\[config\] cannot read')


# =========================================================================
# System level: the relay among the other modules, in real time
# =========================================================================

class TestSystem(RelayTestCase):

    def test_broadcast_measurements_and_several_consumers(self):
        """Module 1 broadcasts; module 4 listens on the same port as the relay;
        modules 3 and 6 both receive the trip."""
        module4 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        module4.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        module4.bind(('', LISTEN_PORT))
        module4.settimeout(0.2)
        monitor = Monitor(EVENT_PORT, quiet=True)
        actuator = Actuator(9, EVENT_PORT, quiet=True)
        bsender = Sender(LOCAL_BCAST, LISTEN_PORT, broadcast=True)
        try:
            ied = self.ied(9, [(0.5, 5), (0.1, 250), (0.5, 0)])
            timed = merge([ied])
            bsender.play(timed, speed=1.0)
            self.events.wait_quiet()
            seen = 0
            try:
                while True:
                    json.loads(module4.recv(4096))
                    seen += 1
            except socket.timeout:
                pass
            self.assertEqual(seen, len(timed), 'module 4 must get every measurement too')
            self.assertEqual(monitor.state.get(9), {50: False, 51: False})
            self.assertIsNotNone(actuator.opened_at, 'module 6 never opened')
            self.assertEqual(actuator.open_event['function'], 50)
            self.assert_matches_model([p for _, p in timed])
        finally:
            bsender.close()
            actuator.close()
            monitor.close()
            module4.close()

    def _latency_run(self, ieds, faulted):
        """Play in real time; return trip-start latencies in ms."""
        sent_at = {}

        def on_send(pkt, t):
            sent_at[(pkt['id'], pkt['ts'])] = t

        timed = merge(ieds)
        self.sender.play(timed, speed=1.0, on_send=on_send)
        self.events.wait_quiet()
        lat = []
        for t_rx, ev in self.events.snapshot():
            if ev['event'] == 'start':
                lat.append((t_rx - sent_at[(ev['mcu_id'], ev['ts'])]) * 1000)
        self.assertEqual({e['mcu_id'] for _, e in self.events.snapshot()}, set(faulted))
        return timed, lat

    @slow
    def test_trip_latency_in_real_time(self):
        """Measurement in -> event out must leave module 6 most of its 10 ms."""
        pulses = []
        for _ in range(10):
            pulses += [(0.45, 5), (0.05, 300)]
        ieds = [self.ied(i, [(5.5, 5 + i)], noise=0.01) for i in (1, 2, 3)]
        ieds.append(self.ied(4, pulses + [(0.5, 5)]))
        timed, lat = self._latency_run(ieds, [4])
        self.assertEqual(len(lat), 10)
        report(f'trip latency, 4 IEDs: median {statistics.median(lat):.3f} ms, '
               f'max {max(lat):.3f} ms')
        self.assertLess(max(lat), 5.0)
        self.assert_matches_model([p for _, p in timed])

    @slow
    def test_stress_100_ieds_in_real_time(self):
        """100 IEDs x 100 packets/s = 10 000 packets/s for 5 s."""
        ieds, faulted = [], []
        for i in range(100):
            if i % 10 == 3:
                seg = [(1.0 + 0.3 * (i // 10), 5), (0.05, 300), (5.0, 5)]
                faulted.append(300 + i)
            else:
                seg = [(5.0, 3 + i % 6)]
            ieds.append(Ied(300 + i, Profile(seg), self.t0, waveform=False, noise=0.01))
        timed, lat = self._latency_run(ieds, faulted)
        stats = self.stop_relay()
        lat.sort()
        p99 = lat[int(0.99 * (len(lat) - 1))]
        report(f'stress: {len(timed)} packets, {len(lat)} trips, latency median '
               f'{statistics.median(lat):.3f} ms, p99 {p99:.3f} ms, max {lat[-1]:.3f} ms')
        self.stats_ok(stats, len(timed))
        self.assertLess(p99, 10.0)
        self.assert_matches_model([p for _, p in timed])


REPORT = []


def report(line):
    REPORT.append(line)


def main():
    global BINARY, QUICK, WRAPPER
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument('--binary', default=BINARY)
    ap.add_argument('--quick', action='store_true')
    ap.add_argument('--wrapper', default='',
                    help='command to run the relay under, e.g. "setarch x86_64 -R"')
    args, rest = ap.parse_known_args()
    BINARY, QUICK = os.path.abspath(args.binary), args.quick
    WRAPPER = args.wrapper.split()
    if not os.access(BINARY, os.X_OK):
        sys.exit(f'relay binary not found: {BINARY} (run `make itest`)')
    if port_in_use(LISTEN_PORT):
        sys.exit(f'UDP {LISTEN_PORT} is already bound: stop the running relay first')
    sys.setswitchinterval(0.0005)   # listener thread timestamps stay accurate
    prog = unittest.main(argv=[sys.argv[0]] + rest, exit=False)
    for line in REPORT:
        print(line)
    sys.exit(0 if prog.result.wasSuccessful() else 1)


if __name__ == '__main__':
    main()
