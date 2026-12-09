#!/usr/bin/env python3
"""Mocks for the modules that consume the relay's output (UDP 8080).

  * module 3 (monitor): shows every protection event and the trip state of
    each IED, the way the supervisory screen would;
  * module 6 (actuator): watches one IED and "opens its breaker" on the
    first trip start, reporting the delay since the event's packet arrived.

Both bind with SO_REUSEADDR, so several of them (and the real modules) can
run on one machine at the same time and all receive the broadcast.

    python3 mock_listener.py                 # monitor
    python3 mock_listener.py --actuator 3    # actuator for IED 3
"""

import argparse
import json
import socket
import threading
import time


class EventListener:
    """Collects relay events in a background thread.

    events: list of (wall_time, dict), in arrival order, one entry per event.
    wall_time comes from time.perf_counter(), the same clock Sender.play
    reports send times on.

    The relay sends each event several times with the same seq ("retx" 0, 1,
    ...). Only the first copy to arrive goes into `events` and reaches
    on_event; `copies` keeps every datagram, duplicates included. The key is
    (mcu_id, seq, function, event, ts), not seq alone: seq restarts at 0 when
    the relay respawns an IED's worker.
    """

    def __init__(self, port=8080, host=''):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.sock.bind((host, port))
        self.sock.settimeout(0.1)
        self.events = []
        self.copies = []
        self.garbage = []
        self._seen = set()
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def _run(self):
        while not self._stop.is_set():
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            now = time.perf_counter()
            try:
                ev = json.loads(data)
            except ValueError:
                with self._lock:
                    self.garbage.append(data)
                continue
            key = (ev.get('mcu_id'), ev.get('seq'), ev.get('function'),
                   ev.get('event'), ev.get('ts'))
            with self._lock:
                self.copies.append((now, ev))
                dup = key in self._seen
                if not dup:
                    self._seen.add(key)
                    self.events.append((now, ev))
            if not dup:
                self.on_event(now, ev)

    def on_event(self, wall_time, ev):
        """Override in a subclass to react to each event as it arrives."""

    def snapshot(self):
        with self._lock:
            return list(self.events)

    def all_copies(self):
        with self._lock:
            return list(self.copies)

    def by_ied(self):
        """{mcu_id: [(function, event, ts, phases), ...]} in arrival order.
        phases is the event's function's tripped phases, e.g. "AB"."""
        out = {}
        for _t, ev in self.snapshot():
            phases = ev.get(f"phases{ev['function']}")
            out.setdefault(ev['mcu_id'], []).append(
                (ev['function'], ev['event'], ev['ts'], phases))
        return out

    def wait_for(self, pred, timeout=2.0):
        """Wait until some event satisfies pred(ev); return (time, ev) or None."""
        end = time.perf_counter() + timeout
        while time.perf_counter() < end:
            for t, ev in self.snapshot():
                if pred(ev):
                    return t, ev
            time.sleep(0.005)
        return None

    def wait_quiet(self, quiet=0.3, timeout=5.0):
        """Wait until no new event has arrived for `quiet` seconds."""
        end = time.perf_counter() + timeout
        n = -1
        while time.perf_counter() < end:
            m = len(self.snapshot())
            if m == n:
                return
            n = m
            time.sleep(quiet)

    def close(self):
        self._stop.set()
        self._thread.join(1.0)
        self.sock.close()


class Monitor(EventListener):
    """Module 3 stand-in: prints events and keeps the trip state per IED."""

    def __init__(self, port=8080, quiet=False):
        self.state = {}
        self.last_ts = {}
        self.quiet = quiet
        super().__init__(port)

    def on_event(self, wall_time, ev):
        st = self.state.setdefault(ev['mcu_id'], {50: False, 51: False})
        # A copy of an older event can arrive after a newer one (the relay
        # repeats each event for ~15 ms). Apply only events newer than the
        # last one applied; ts, unlike seq, survives a worker respawn.
        last = self.last_ts.setdefault(ev['mcu_id'], {50: None, 51: None})
        f = ev['function']
        if last[f] is not None and ev['ts'] < last[f]:
            return
        last[f] = ev['ts']
        st[f] = ev['event'] == 'start'
        if not self.quiet:
            tripped = [f"{f}({ev.get(f'phases{f}', '')})" for f, on in st.items() if on]
            currents = '/'.join(f"{ev.get(k, 0):.1f}" for k in ('rmsA', 'rmsB', 'rmsC'))
            print(f"[monitor] IED {ev['mcu_id']:>3}  {ev['function']} {ev['event']:<5} "
                  f"ts={ev['ts']}  IA/IB/IC={currents} A  "
                  f"now tripped: {', '.join(tripped) or 'none'}", flush=True)


class Actuator(EventListener):
    """Module 6 stand-in: one breaker, opened by the first trip of its IED.

    It never closes the breaker on an "end" event: after a protection trip,
    reclosing is a separate decision (ANSI 79), not the relay's to make.
    """

    def __init__(self, ied_id, port=8080, quiet=False):
        self.ied_id = ied_id
        self.opened_at = None
        self.open_event = None
        self.quiet = quiet
        super().__init__(port)

    def on_event(self, wall_time, ev):
        if ev.get('mcu_id') != self.ied_id or self.opened_at is not None:
            return
        if ev.get('trip'):
            self.opened_at = wall_time
            self.open_event = ev
            if not self.quiet:
                print(f"[actuator {self.ied_id}] OPEN breaker "
                      f"(function {ev['function']}, ts={ev['ts']})", flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', type=int, default=8080)
    ap.add_argument('--actuator', type=int, metavar='IED',
                    help='act as module 6 for this IED instead of a monitor')
    args = ap.parse_args()
    lst = Actuator(args.actuator, args.port) if args.actuator is not None else Monitor(args.port)
    print(f'listening on UDP {args.port}, Ctrl-C to stop')
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        pass
    finally:
        lst.close()


if __name__ == '__main__':
    main()
