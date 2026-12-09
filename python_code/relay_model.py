"""Reference model of the relay's protection logic (utils/source/functions.c).

The integration tests feed the same packet stream to this model and to the
real relay, then compare the events. Keep the constants and the arithmetic in
step with functions.h / functions.c: a change there must be mirrored here.

It also gives the closed-form IEC trip time, so the tests can check the model
itself against the standard curve and not only the C code against the model.
"""

from dataclasses import dataclass, field

EPS = 1e-6
PHASES = ('A', 'B', 'C')
PHASE_KEYS = ('rmsA', 'rmsB', 'rmsC')   # packet fields, in phase order
TIMESTAMP_TO_SEC = 1e-6     # timestamps are microseconds (module 1's unit)
TS_PER_SEC = 1_000_000
TS_PER_MS = 1000
DT_LIM = 2_000_000          # us; longer gaps are not integrated (51 held)
RESTART_BACKSTEP = 100_000  # us; ts this far back ...
RESTART_CONFIRM = 3         # ... in this many packets in a row = MCU restart


@dataclass
class Params:
    pickup50: float = 50.0
    dropout50: float = 0.95
    pickup51: float = 10.0
    tms: float = 0.5
    k: float = 0.14         # IEC 60255 standard inverse
    alpha: float = 0.02
    k_reset: float = 13.5


DEFAULT = Params()


def iec_trip_time(m, p=DEFAULT):
    """Seconds to trip at a constant multiple m of the 51 pickup."""
    if m <= 1.0:
        return float('inf')
    return p.k * p.tms / (m ** p.alpha - 1.0)


def iec_reset_time(m, p=DEFAULT):
    """Seconds for a full accumulator to drain at a constant m < 1."""
    return p.k_reset * p.tms / (1.0 - m * m)


@dataclass
class _Phase:
    acc: float = 0.0
    t50: bool = False
    t51: bool = False


@dataclass
class _State:
    phases: list = field(default_factory=lambda: [_Phase() for _ in PHASES])
    last_ts: int = 0
    initialized: bool = False
    back_count: int = 0
    back_last_ts: int = 0

    @property
    def t50(self):
        return any(ph.t50 for ph in self.phases)

    @property
    def t51(self):
        return any(ph.t51 for ph in self.phases)

    def phase_str(self, function):
        attr = 't50' if function == 50 else 't51'
        return ''.join(n for n, ph in zip(PHASES, self.phases) if getattr(ph, attr))


@dataclass
class RelayModel:
    """Per-IED state machine; mirrors worker_loop + evaluate_overcurrent_protection.

    Each phase has its own 50 hysteresis and 51 accumulator; a function is
    tripped when any phase is, and events are the edges of that.
    """
    params: Params = field(default_factory=Params)
    states: dict = field(default_factory=dict)

    def _f50(self, rms, was):
        p = self.params
        if rms >= p.pickup50:
            return True
        ratio = p.dropout50 if 0.0 < p.dropout50 <= 1.0 else 1.0
        return was and rms >= ratio * p.pickup50

    def _f51(self, rms, dt_sec, ph):
        p = self.params
        if p.pickup51 <= 0.0:
            ph.acc = 0.0
            return False
        m = rms / p.pickup51
        if m - 1.0 <= EPS:
            if p.k_reset > 0.0 and ph.acc > 0.0:
                denom = max(1.0 - m * m, EPS)
                ph.acc -= dt_sec / (p.k_reset * p.tms / denom)
                ph.acc = max(ph.acc, 0.0)
            else:
                ph.acc = 0.0
            return False
        ph.acc += dt_sec / (p.k * p.tms / (m ** p.alpha - 1.0))
        if ph.acc >= 1.0 - EPS:
            ph.acc = 1.0
            return True
        return False

    @staticmethod
    def _classify(st, ts):
        """classify_ts: 'next', 'stale' or 'restart' (last_ts re-anchored)."""
        if not st.initialized or ts > st.last_ts:
            st.back_count = 0
            return 'next'
        if st.last_ts - ts <= RESTART_BACKSTEP:
            return 'stale'
        if st.back_count > 0 and ts > st.back_last_ts:
            st.back_count += 1
        else:
            st.back_count = 1
        st.back_last_ts = ts
        if st.back_count < RESTART_CONFIRM:
            return 'stale'
        st.back_count = 0
        st.last_ts = ts
        return 'restart'

    def feed(self, mcu_id, ts, rms):
        """Process one packet; rms is (A, B, C). Returns a list of
        (function, event, ts, phases) edges, phases being e.g. "AB"."""
        st = self.states.setdefault(mcu_id, _State())
        if self._classify(st, ts) == 'stale':
            return []                       # older or duplicate: dropped
        was50, was51 = st.t50, st.t51
        for ph, x in zip(st.phases, rms):
            ph.t50 = self._f50(x, ph.t50)
        if not st.initialized:
            st.last_ts, st.initialized = ts, True
        else:
            dt = ts - st.last_ts
            st.last_ts = ts
            # A gap or a restart: the time is unknown, so nothing is
            # integrated, but the sample is still evaluated (state held).
            dt_sec = dt * TIMESTAMP_TO_SEC if 0 < dt <= DT_LIM else 0.0
            for ph, x in zip(st.phases, rms):
                ph.t51 = self._f51(x, dt_sec, ph)
        out = []
        if st.t50 != was50:
            out.append((50, 'start' if st.t50 else 'end', ts, st.phase_str(50)))
        if st.t51 != was51:
            out.append((51, 'start' if st.t51 else 'end', ts, st.phase_str(51)))
        return out


def phase_currents(pkt):
    return tuple(pkt[k] for k in PHASE_KEYS)


def expected_events(packets, params=DEFAULT):
    """{mcu_id: [(function, event, ts, phases), ...]} for a list of packet
    dicts, in the order the relay would receive them."""
    model = RelayModel(params)
    out = {}
    for p in packets:
        for ev in model.feed(p['id'], p['ts'], phase_currents(p)):
            out.setdefault(p['id'], []).append(ev)
    return out
