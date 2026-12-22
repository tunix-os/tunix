# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exact-rational scheduler specifications; never imported into the kernel.

LocalEEVDF models a weighted-average virtual clock with delayed sleep accounting.
SharedEEVDF is an experimental multiprocessor extension with a feasible fluid
reference and explicit work-conserving borrowing. Its exponential rate oracle
is deliberately limited to eight CPUs; it is not a production algorithm.
"""
from dataclasses import dataclass, field
from fractions import Fraction as F


@dataclass(eq=False)
class Entity:
    identity: int
    weight: int = 1
    request: F = F(1)
    remaining: F = F(0)
    runtime: F = F(0)
    deadline: F = F(0)
    service: F = F(0)
    state: str = 'detached'
    domain: object = field(default=None, repr=False)

    def __post_init__(self):
        if self.weight <= 0 or self.request <= 0:
            raise ValueError('weight and request must be positive')
        self.request = F(self.request)
        self.remaining = self.request


class LocalEEVDF:
    def __init__(self):
        self.members = []  # Includes runnable/current and delayed blocked entities.
        self.origin = F(0)
        self.time = F(0)

    @property
    def weight(self):
        return sum(t.weight for t in self.members)

    @property
    def virtual_time(self):
        return (sum(t.weight * t.runtime for t in self.members) / self.weight
                if self.members else self.origin)

    def lag(self, task):
        self._member(task)
        return task.weight * (self.virtual_time - task.runtime)

    def _member(self, task):
        if task.domain is not self or task not in self.members:
            raise ValueError('entity is not accounted by this domain')

    def attach(self, task, lag=F(0)):
        if task.domain is not None or task.state != 'detached':
            raise ValueError('entity already owned or asleep')
        if any(t.identity == task.identity for t in self.members):
            raise ValueError('duplicate identity')
        v, weight = self.virtual_time, self.weight
        # Inclusion changes the destination average. Correct for that change to
        # preserve the imported entity's physical service lag exactly. An empty
        # domain normalizes lag to zero: a deliberate local-fairness boundary,
        # not a global debt-conservation claim (see scheduler-model.md).
        task.runtime = v - F(lag) * (weight + task.weight) / (task.weight * weight) if weight else v
        task.deadline = task.runtime + task.remaining / task.weight
        task.domain, task.state = self, 'runnable'
        self.members.append(task)

    def _remove(self, task):
        self.origin = self.virtual_time
        self.members.remove(task)
        task.domain = None

    def detach(self, task):
        self._member(task)
        if task.state != 'runnable':
            raise ValueError('blocked accounting entity cannot migrate')
        lag = self.lag(task)
        self._remove(task)
        task.state = 'detached'
        self._prune()
        return lag

    def _prune(self):
        # At zero lag a sleeping entity can leave accounting without a virtual
        # time jump. If a membership event passed that boundary, discard its
        # positive credit. Removal can expose further releasable sleepers.
        while self.members:
            removable = next((t for t in self.members
                              if t.state == 'delayed' and t.runtime <= self.virtual_time), None)
            if removable is None:
                break
            self._remove(removable)
            removable.state = 'asleep'

    def block(self, task):
        self._member(task)
        if task.state != 'runnable':
            raise ValueError('entity is already blocked')
        task.state = 'delayed'
        self._prune()

    def wake(self, task):
        if task.state == 'delayed':
            self._member(task)
            task.state = 'runnable'  # Keep debt and the unconsumed request.
        elif task.state == 'asleep' and task.domain is None:
            task.state = 'detached'
            self.attach(task)  # No positive credit for time spent asleep.
        else:
            raise ValueError('entity is not asleep')

    def reweight(self, task, weight):
        self._member(task)
        if weight <= 0:
            raise ValueError('invalid weight')
        lag, v = self.lag(task), self.virtual_time
        task.weight = weight
        task.runtime = v - lag / weight
        task.deadline = task.runtime + task.remaining / weight
        self._prune()

    def request_length(self, task, length):
        self._member(task)
        if length <= 0:
            raise ValueError('invalid future request length')
        task.request = F(length)  # The current remaining budget/deadline survives.

    def pick(self):
        self._prune()
        v = self.virtual_time
        eligible = [t for t in self.members if t.state == 'runnable' and t.runtime <= v]
        return min(eligible, key=lambda t: (t.deadline, t.identity), default=None)

    def event_after(self, current):
        """Next needed policy event; None means no periodic fairness timer."""
        self._member(current)
        if current.state != 'runnable':
            raise ValueError('blocked entity cannot execute')
        if len(self.members) == 1:
            return None
        intervals = [current.remaining]
        v = self.virtual_time
        for task in self.members:
            if task.runtime > v and (task.state == 'delayed' or task.deadline < current.deadline):
                intervals.append((task.runtime - v) * self.weight)
        return min(intervals)

    def charge(self, current, duration):
        """Caller selects at policy/external events; interruptions retain budget."""
        self._member(current)
        duration = F(duration)
        if duration < 0 or current.state != 'runnable':
            raise ValueError('invalid execution interval')
        # Account late events as actual service, including crossed request ends.
        # Preserve overshoot into the next request; never renew at "now".
        current.runtime += duration / current.weight
        current.service += duration
        current.remaining -= duration
        if current.remaining <= 0:
            requests = (-current.remaining) // current.request + 1
            current.remaining += requests * current.request
            current.deadline += requests * current.request / current.weight
        self.time += duration
        self._prune()


def feasible_rates(weights, masks, cpus):
    """Weighted max-min rates subject to affinity cuts and one CPU per thread.

    For every CPU subset C, tasks whose entire allowed mask lies in C must
    fit in |C| units of service. Together with per-thread rate <= 1 these are
    the fractional bipartite-assignment constraints. This exhaustive reference
    intentionally trades performance for auditable exactness.
    """
    if not 1 <= cpus <= 8 or len(weights) != len(masks):
        raise ValueError('reference oracle supports 1..8 CPUs and matching inputs')
    if any(w <= 0 for w in weights) or any(not m or m >> cpus for m in masks):
        raise ValueError('invalid weight/affinity')
    rates = [F(0) for _ in weights]
    active = set(range(len(weights)))
    cuts = [(c.bit_count(), [i for i, mask in enumerate(masks) if mask & c == mask])
            for c in range(1, 1 << cpus)]
    while active:
        limits = [(F(1 - rates[i], weights[i]), {i}) for i in active]
        for capacity, members in cuts:
            moving = active.intersection(members)
            if moving:
                slack = capacity - sum(rates[i] for i in members)
                limits.append((slack / sum(weights[i] for i in moving), moving))
        delta = min(bound for bound, _ in limits)
        if delta < 0:
            raise AssertionError('infeasible fluid allocation')
        for i in active:
            rates[i] += delta * weights[i]
        frozen = set().union(*(members for bound, members in limits if bound == delta))
        if not frozen:
            raise AssertionError('water filling did not progress')
        active.difference_update(frozen)
    return rates


def matching(order, masks, cpus, previous=None):
    """Priority-ordered maximum matching, with augmenting paths for affinity.

    Reassigning an already selected task to another allowed CPU retains it in
    the selected set. A greedy first-fit CPU loop can strand pinned tasks.
    """
    previous = previous or {}
    result = {}

    def claim(task, seen):
        preferred = previous.get(task, -1)
        candidates = sorted(range(cpus), key=lambda cpu: cpu != preferred)
        for cpu in candidates:
            if not masks[task] & (1 << cpu) or cpu in seen:
                continue
            seen.add(cpu)
            if cpu not in result or claim(result[cpu], seen):
                result[cpu] = task
                return True
        return False

    for task in order:
        claim(task, set())
    return result


@dataclass(eq=False)
class SharedEntity:
    identity: int
    weight: int
    mask: int
    request: F = F(1)
    remaining: F = F(0)
    rate: F = F(0)
    lag: F = F(0)
    service: F = F(0)
    target: F = F(0)
    forfeited: F = F(0)
    active: bool = True

    def __post_init__(self):
        if self.weight <= 0 or self.request <= 0:
            raise ValueError('invalid shared entity')
        self.request = F(self.request)
        self.remaining = self.request


class SharedEEVDF:
    def __init__(self, cpus, tasks, event_floor=None, rate_allocator=feasible_rates):
        if len({t.identity for t in tasks}) != len(tasks):
            raise ValueError('duplicate shared entity')
        self.cpus, self.tasks, self.time = cpus, tasks, F(0)
        self.rate_allocator = rate_allocator
        self.previous = {}
        self.borrow_decisions = 0
        # A model parameter, not a proposed hardware default. Unboundedly fine
        # eligibility preemptions can form a Zeno sequence under borrowing.
        self.event_floor = F(event_floor) if event_floor is not None else min(
            (t.request for t in tasks), default=F(1)) / 16
        if self.event_floor < 0:
            raise ValueError('negative event floor')
        self.refresh()

    def refresh(self):
        active = [t for t in self.tasks if t.active]
        rates = self.rate_allocator([t.weight for t in active], [t.mask for t in active], self.cpus)
        for t in self.tasks:
            t.rate = F(0)
        for t, rate in zip(active, rates):
            t.rate = rate

    def deadline(self, task):
        # Virtual completion in the feasible fluid reference. For fixed rates,
        # this stays constant through service and changes only on renewal.
        return self.time + (task.remaining - task.lag) / task.rate

    def select(self, borrow=True):
        active = [i for i, t in enumerate(self.tasks) if t.active]
        eligible = sorted((i for i in active if self.tasks[i].lag >= 0),
                          key=lambda i: (self.deadline(self.tasks[i]), self.tasks[i].identity))
        debtors = sorted((i for i in active if self.tasks[i].lag < 0),
                         key=lambda i: (-self.tasks[i].lag / self.tasks[i].rate,
                                        self.deadline(self.tasks[i]), self.tasks[i].identity))
        chosen = matching(eligible + (debtors if borrow else []),
                          [t.mask for t in self.tasks], self.cpus, self.previous)
        return chosen

    def step(self, limit):
        """One natural policy event, with coherent simultaneous accounting."""
        if limit <= self.time:
            raise ValueError('limit must be in the future')
        chosen = self.select()
        if not chosen:
            self.time = F(limit)
            return
        running = set(chosen.values())
        if len(running) != len(chosen):
            raise AssertionError('double execution')
        if any(self.tasks[i].lag < 0 for i in running):
            self.borrow_decisions += 1
        intervals = [F(limit) - self.time] + [self.tasks[i].remaining for i in running]
        eligibility = []
        for i, task in enumerate(self.tasks):
            if task.active and i not in running and task.lag < 0:
                eligibility.append(-task.lag / task.rate)
        if eligibility:
            intervals.append(max(min(eligibility), self.event_floor))
        elapsed = min(intervals)
        if elapsed <= 0:
            raise AssertionError('zero-length policy event')
        for i, task in enumerate(self.tasks):
            if not task.active:
                continue
            task.target += task.rate * elapsed
            task.lag += task.rate * elapsed
            if i in running:
                if not task.mask & (1 << next(cpu for cpu, owner in chosen.items() if owner == i)):
                    raise AssertionError('affinity violation')
                task.lag -= elapsed
                task.service += elapsed
                task.remaining -= elapsed
                if task.remaining == 0:
                    task.remaining = task.request
        self.time += elapsed
        self.previous = {task: cpu for cpu, task in chosen.items()}

    def run(self, until, max_events=100000):
        for _ in range(max_events):
            if self.time >= until:
                return
            self.step(until)
        raise RuntimeError('event budget exhausted')

    def block(self, task):
        if task not in self.tasks or not task.active:
            raise ValueError('entity is not active')
        task.active = False
        task.forfeited += max(task.lag, F(0))
        task.lag = min(task.lag, F(0))  # Forfeit credit, retain service debt.
        self.refresh()

    def wake(self, task):
        if task not in self.tasks or task.active:
            raise ValueError('entity is not blocked')
        task.active = True
        self.refresh()

    def reconfigure(self, task, *, weight=None, mask=None, request=None):
        if task not in self.tasks:
            raise ValueError('unknown shared entity')
        weight = task.weight if weight is None else weight
        mask = task.mask if mask is None else mask
        request = task.request if request is None else F(request)
        if weight <= 0 or not mask or mask >> self.cpus or request <= 0:
            raise ValueError('invalid shared configuration')
        # Preserve physical debt and the unfinished execution request. The
        # next selection uses rates recomputed at this coherent observation.
        task.weight, task.mask, task.request = weight, mask, request
        self.refresh()
