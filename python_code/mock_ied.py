#!/usr/bin/env python3
"""Module 1b mock: several merging-unit IEDs that stream current measurements.

What it emulates (from module 1 of the assignment):
  * each IED samples a 60 Hz current at FS = 4800 samples/s (more than the
    required 4800 is not needed for the relay; 80 samples per cycle);
  * it sends a JSON packet over UDP every PERIOD_MS = 10 ms, and also
    immediately when the measurement changes a lot (CHANGE_THRESHOLD);
  * it measures the three phase currents (A, B, C, 120 degrees apart) and
    sends the RMS of each over the last full cycle (a sliding window), which
    is what the 50/51 functions in module 2 expect;
  * many IEDs run at once, each with its own current profile.

Packets look like
    {"id": 3, "ts": 1733300000123456, "rmsA": 12.5, "rmsB": 12.4, "rmsC": 12.6, "seq": 41}.
"ts" is microseconds (epoch-based, so it exceeds 32 bits on purpose). "seq"
is an extra field the relay must ignore, standing in for the fields other
modules (3, 4) may need from module 1.

Used as a library by test_relay.py, or on its own:
    python3 mock_ied.py --ieds 5 --scenario mixed --duration 10
    python3 mock_ied.py --ieds 3 --scenario overload --broadcast
"""

import argparse
import json
import math
import random
import socket
import time
from collections import deque

FS = 4800                   # samples per second
F_SYS = 60.0                # Brazilian grid frequency
PERIOD_MS = 10              # regular send interval
CYCLE = int(round(FS / F_SYS))          # 80 samples = one cycle window
CHECK_EVERY = FS * 25 // 10000          # 12 samples = 2.5 ms between change checks
CHANGE_THRESHOLD = 0.2      # send now if RMS moved more than 20 % (and 1 A)
PHASE_KEYS = ('rmsA', 'rmsB', 'rmsC')
NPHASES = len(PHASE_KEYS)


class Profile:
    """Piecewise-constant RMS current of each phase versus time.

    Profile([(1.0, 5), (0.08, 300), (2.0, 0)]) means 5 A for 1 s, then 300 A
    for 80 ms, then 0 A for 2 s, on all three phases (a balanced load or a
    three-phase fault). A segment value can also be an (A, B, C) tuple:
    (0.08, (300, 5, 5)) is a phase-A-to-ground fault. at() always returns a
    tuple. The last value holds after the end.
    """

    def __init__(self, segments):
        self.segments = []
        t = 0.0
        for dur, rms in segments:
            if isinstance(rms, (int, float)):
                rms = (rms,) * NPHASES
            self.segments.append((t, t + dur, tuple(float(x) for x in rms)))
            t += dur
        self.duration = t

    def at(self, t):
        for start, end, rms in self.segments:
            if start <= t < end:
                return rms
        return self.segments[-1][2]

    def start_of(self, index):
        """Start time (s) of segment `index`."""
        return self.segments[index][0]


class Ied:
    """One IED. `packets()` yields (sim_time_s, packet_dict) in time order.

    waveform=True synthesises the sampled sine wave and computes a sliding
    one-cycle RMS (realistic, a bit slower). waveform=False sends the profile
    value directly, for large stress runs where only the volume matters.
    """

    def __init__(self, ied_id, profile, t0_us, waveform=True, noise=0.0,
                 period_ms=PERIOD_MS, change_send=True, seed=None):
        self.id = ied_id
        self.profile = profile
        self.t0_us = t0_us
        self.waveform = waveform
        self.noise = noise
        self.period_samples = FS * period_ms // 1000
        self.change_send = change_send
        self.rng = random.Random(seed if seed is not None else ied_id)
        self.phase = self.rng.uniform(0, 2 * math.pi)

    def _ts(self, n):
        return self.t0_us + (n * 1_000_000) // FS

    def packets(self, duration=None):
        duration = self.profile.duration if duration is None else duration
        n_total = int(duration * FS)
        seq = 0
        last_sent = None
        windows = [deque() for _ in range(NPHASES)]
        sumsq = [0.0] * NPHASES
        w = 2 * math.pi * F_SYS / FS
        shift = 2 * math.pi / NPHASES               # 120 degrees between phases
        for n in range(n_total + 1):
            t = n / FS
            target = self.profile.at(t)
            rms = [0.0] * NPHASES
            for ph in range(NPHASES):
                if self.waveform:
                    x = math.sqrt(2) * target[ph] * math.sin(w * n + self.phase - ph * shift)
                    if self.noise:
                        x += self.rng.gauss(0, self.noise * max(target[ph], 1.0))
                    windows[ph].append(x * x)
                    sumsq[ph] += x * x
                    if len(windows[ph]) > CYCLE:
                        sumsq[ph] -= windows[ph].popleft()
                    rms[ph] = math.sqrt(max(sumsq[ph], 0.0) / len(windows[ph]))
                else:
                    rms[ph] = target[ph]
                    if self.noise:
                        rms[ph] = max(0.0, rms[ph] + self.rng.gauss(
                            0, self.noise * max(target[ph], 1.0)))
            periodic = n % self.period_samples == 0
            changed = (self.change_send and last_sent is not None
                       and n % CHECK_EVERY == 0
                       and any(abs(r - l) > max(1.0, CHANGE_THRESHOLD * l)
                               for r, l in zip(rms, last_sent)))
            if periodic or changed:
                pkt = {'id': self.id, 'ts': self._ts(n)}
                for key, r in zip(PHASE_KEYS, rms):
                    pkt[key] = round(r, 4)
                pkt['seq'] = seq
                seq += 1
                last_sent = rms
                yield t, pkt


def merge(ieds, duration=None):
    """All IEDs' packets as one list sorted by simulated time."""
    out = []
    for ied in ieds:
        out.extend(ied.packets(duration))
    out.sort(key=lambda tp: (tp[0], tp[1]['id']))
    return out


class Sender:
    """Sends packets to the relay, paced against the wall clock.

    speed=1 is real time; speed=20 plays 20 s of simulation per second.
    max_rate caps the total packets/s so a fast replay does not overflow the
    relay's socket buffer (that would test the kernel, not the relay).
    """

    def __init__(self, host='127.0.0.1', port=5000, broadcast=False):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        if broadcast:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self.addr = (host, port)
        self.sent = 0
        self.stopped = False

    def send_raw(self, data):
        # print('sent packet')
        if isinstance(data, str):
            data = data.encode()
        self.sock.sendto(data, self.addr)
        self.sent += 1

    def send(self, pkt):
        self.send_raw(json.dumps(pkt, separators=(',', ':')))

    def play(self, timed_packets, speed=1.0, max_rate=20000, on_send=None):
        """Send (sim_time, pkt) pairs. on_send(pkt, wall_time) is called after
        each send with the time just before it (for latency measurements)."""
        if not timed_packets:
            return
        min_gap = 1.0 / max_rate if max_rate else 0.0
        start = time.perf_counter()
        sim0 = timed_packets[0][0]
        last = 0.0
        for sim_t, pkt in timed_packets:
            if self.stopped:
                return
            due = start + (sim_t - sim0) / speed
            due = max(due, last + min_gap)
            # sleep() only, no busy-wait: a spinning loop would hold the GIL
            # and delay the listener thread's arrival timestamps. Sleep for
            # any positive wait, or max_rate would not hold.
            wait = due - time.perf_counter()
            if wait > 0:
                time.sleep(wait)
            t = time.perf_counter()
            self.send(pkt)
            last = t
            if on_send:
                on_send(pkt, t)     # time taken *before* sendto

    def stop(self):
        """Make a play() running in another thread return early."""
        self.stopped = True

    def close(self):
        self.stopped = True
        self.sock.close()


SCENARIOS = {
    # name: function(index) -> Profile
    'normal':   lambda i: Profile([(1.0, 5 + i % 3)]),
    'overload': lambda i: Profile([(1.0, 5), (8.0, 20 + 5 * i), (2.0, 5)]),
    'short':    lambda i: Profile([(1.0, 5), (0.08, 300), (1.0, 0)]),
    # single-phase-to-ground fault, on phase A, B or C depending on the IED
    'phase':    lambda i: Profile([(1.0, 5),
                                   (0.08, tuple(300 if p == i % 3 else 5 for p in range(3))),
                                   (1.0, 5)]),
    'mixed':    lambda i: [SCENARIOS['normal'], SCENARIOS['overload'],
                           SCENARIOS['short'], SCENARIOS['phase']][i % 4](i),
}


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ieds', type=int, default=3)
    ap.add_argument('--first-id', type=int, default=1)
    ap.add_argument('--scenario', choices=sorted(SCENARIOS), default='mixed')
    ap.add_argument('--duration', type=float, default=None,
                    help='seconds to simulate (default: the scenario length)')
    ap.add_argument('--speed', type=float, default=1.0,
                    help='simulation seconds per wall second (default 1 = real time)')
    ap.add_argument('--noise', type=float, default=0.01)
    ap.add_argument('--host', default='127.0.0.1')
    ap.add_argument('--port', type=int, default=5000)
    ap.add_argument('--broadcast', action='store_true',
                    help='send to 255.255.255.255 like a real merging unit')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    t0 = time.time_ns() // 1000
    ieds = [Ied(args.first_id + i, SCENARIOS[args.scenario](i), t0, noise=args.noise)
            for i in range(args.ieds)
            if i != 0]
    pkts = merge(ieds, args.duration)
    host = '255.255.255.255' if args.broadcast else args.host
    sender = Sender(host, args.port, broadcast=args.broadcast)
    show = (lambda p, _t: print(json.dumps(p))) if args.verbose else None
    print(f'{len(ieds)} IEDs, {len(pkts)} packets -> {host}:{args.port}')
    sender.play(pkts, speed=args.speed, on_send=show)
    print(f'sent {sender.sent} packets')


if __name__ == '__main__':
    main()
