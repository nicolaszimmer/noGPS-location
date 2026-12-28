# SPDX-License-Identifier: AGPL-3.0-or-later
"""What cells say of their neighbours: other cells on their carrier (SIB4), the operator's other LTE carriers (SIB5).

SIB1 comes at a fixed place of every second frame, these messages do not: SIB1 only has their timetable, a window of up to 40 ms
every 80 ms to 5 s, and in which subframes of its window a message is sent, the cell does not tell. So every recording is aimed at
one subframe of a window, each time another one. The frame's number, counted by the cell, says when a window comes; the first
recordings have it (in the MIB), and with them the time on this computer's clock."""

import time
from dataclasses import dataclass, field

from . import driver

FRAME = 0.01                    # s
COUNTED = 1024                  # frames; then the cell's count begins anew
LEAD = 0.0005                   # a recording of 2 ms begins this long before the subframe: spare time on both sides
MARGIN = 0.003                  # this much time to get ready
AWAKE = 0.008                   # so long before a recording the connection to the chip is woken up; it stays awake for 20 ms
BUSY = 0.035                    # so long the chip is, with one recording
PASSES = 3                      # as often every subframe of a window is tried, if the time allows
# 36.211 table 4.2-2: only in the "D" ones cells send all the time
TDD = ("DSUUUDSUUU", "DSUUDDSUUD", "DSUDDDSUDD", "DSUUUDDDDD", "DSUUDDDDDD", "DSUDDDDDDD", "DSUUUDSUUD")
WANTED = {4, 5}                 # SIB


class Clock:
    """When the cell's frames begin, on this computer's clock. What passes between a request and the recording's begin is in it."""

    def __init__(self, seen: list[tuple[float, float, int]]):
        """seen: when a recording was requested (s), where a frame begins in it (us), and that frame's number."""
        cycle = COUNTED * FRAME
        zeros = [(t + us * 1e-6 - number * FRAME) % cycle for t, us, number in seen]

        def off(a, b):
            return (a - b + cycle / 2) % cycle - cycle / 2
        # The one most others agree with, then the middle of those
        near = max(([off(z, o) for z in zeros if abs(off(z, o)) < FRAME / 2] + [o] for o in zeros), key=len, default=[0])
        apart = sorted(near[:-1])
        self.agree = len(apart)
        self.spread = max(map(abs, apart), default=0)
        self.zero = near[-1] + (apart[len(apart) // 2] if apart else 0)

    def next(self, after: float, period: int, frame: int, ms: float) -> float:
        """The first time after a given one that is so many ms after the begin of a frame whose number is `frame` modulo `period`."""
        first = self.zero + frame * FRAME + ms * 1e-3
        every = period * FRAME
        return first + -(-(after - first) // every) * every


def places(first: int, window: int, uplink: int) -> list[int]:
    """The subframes of a window that can have its message. first: the subframe, counted from an even frame, the window begins with."""
    out = []
    for k in range(window):
        frame, subframe = divmod(first + k, 10)
        if subframe == 5 and frame % 2 == 0:
            continue            # SIB1's own
        if uplink >= 0 and TDD[uplink][subframe] != "D":
            continue
        out.append(k)
    return out


@dataclass
class Message:
    """One entry of a cell's timetable, the recordings aimed at it and what it said."""
    cell: dict                  # lte_sib1's line
    number: int
    clock: Clock
    snapshots: list[bytes] = field(default_factory=list)
    started: list[float] = field(default_factory=list)      # ms after the window's begin
    zeros: list[float] = field(default_factory=list)        # the clock each was planned with
    passes: int = 0
    checked: int = 0            # so many recordings the decoder has seen
    said: dict | None = None

    def __post_init__(self):
        entry = self.cell["messages"][self.number]
        self.period, self.sibs, self.window = entry["frames"], entry["sibs"], self.cell["window_ms"]
        self.first = self.number * self.window              # 36.331 5.2.3
        self.all = places(self.first, self.window, self.cell["uplink"])
        self.left = list(self.all)

    def next(self, after: float) -> tuple[float, int]:
        """When to record next, and for which subframe of the window."""
        return min((self.clock.next(after, self.period, self.first // 10, self.first % 10 + k - LEAD * 1e3), k) for k in self.left)

    def took(self, k: int, planned: float, requested: float, snapshot: bytes) -> None:
        self.left.remove(k)
        self.snapshots.append(snapshot)
        self.zeros.append(self.clock.zero)
        self.started.append(round(k - LEAD * 1e3 + (requested - planned) * 1e3, 4))

    def read(self, said: dict) -> None:
        """The decoder's answer. Without the message: once more, at first where a control message was heard."""
        self.passes += 1
        # The clocks drift apart, and requests take longer or shorter: what came too late was planned with a clock that ran ahead
        # so much. The cell's other messages share the clock, so it is set, not moved.
        new = sorted((zero - late * 1e-3, late) for zero, late in list(zip(self.zeros, said["late_ms"]))[self.checked:] if late is not None)
        if new:
            self.clock.zero, usual = new[len(new) // 2]
            self.started = [round(s + (usual if late is None and i >= self.checked else late or 0), 4)
                            for i, (s, late) in enumerate(zip(self.started, said["late_ms"]))]
        self.checked = len(self.snapshots)
        if "sibs" in said:
            self.said = said
        elif self.passes < PASSES:
            control = sorted(set(said["control"]) & set(self.all))
            # What counts is where the recordings were, not where they should have been
            self.left = control * 4 if control else [k for k in self.all if k not in said["whole"]] or list(self.all)


def wanted(cells: list[dict], requested: list[float]) -> list[Message]:
    """The messages worth recording. cells: lte_sib1's lines; requested: when each recording was."""
    out = []
    for c in cells:
        clock = Clock([(requested[snap], us, number) for snap, us, number in c.get("frames", [])])
        if clock.agree >= 2:
            out += [Message(c, i, clock) for i, m in enumerate(c["messages"]) if WANTED & set(m["sibs"])]
    return [m for m in out if m.left]


def record(snapshot, awake, messages: list[Message], decode, until: float) -> None:
    """Record what the messages need, always what comes next, and hand each to the decoder when all its places had their turn."""
    failed = 0
    while True:
        for m in messages:
            if m.said is None and m.snapshots and not m.left and m.passes < PASSES:
                m.read(decode(m))
        todo = [m for m in messages if m.said is None and m.left]
        if not todo:
            return
        soon = time.monotonic() + MARGIN
        coming = [(*m.next(soon), m) for m in todo]
        first = min(at for at, _, _ in coming)
        if first > until:
            break
        # Windows often follow each other, and a recording with its transfer takes 30 ms: then the one with fewer has its turn
        at, k, m = min((c for c in coming if c[0] < first + BUSY), key=lambda c: (len(c[2].snapshots), c[0]))
        try:
            if at - time.monotonic() > AWAKE:   # else it still is
                time.sleep(at - time.monotonic() - AWAKE)
                awake()
            time.sleep(max(0, at - time.monotonic() - 0.002))
            while (now := time.monotonic()) < at:   # sleep() is not exact enough
                pass
            m.took(k, at, now, snapshot())
        except driver.DriverError:
            failed += 1
            if failed > 5:
                raise
    for m in messages:          # the time is over
        if m.said is None and len(m.snapshots) and m.left != m.all and m.passes < PASSES:
            m.read(decode(m))
