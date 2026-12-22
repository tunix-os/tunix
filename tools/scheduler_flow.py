# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""H2 affinity-capacity experiment, using exact flow cuts instead of CPU subsets.

This is a host model, not kernel code. Rational arithmetic keeps the comparison
against the independent exhaustive oracle exact; production needs bounded integer
arithmetic, preallocated storage and measured membership-change costs.
"""
from collections import deque
from fractions import Fraction as F


def capacity_cut(demands, masks, cpus):
    """Return max flow and the largest source side of a minimum cut.

    Source -> task has capacity demand; task -> allowed CPU has uncuttable
    capacity; CPU -> sink has capacity one. Residual reachability *to the sink*
    gives the complement of the largest minimum cut, including tight cuts when
    every demand is satisfied. Ordinary source reachability misses those cuts.
    """
    count = len(demands)
    source, sink = count + cpus, count + cpus + 1
    edges = [[] for _ in range(sink + 1)]

    def add(a, b, capacity):
        edges[a].append([b, capacity, len(edges[b])])
        edges[b].append([a, F(0), len(edges[a]) - 1])

    total = sum(demands, F(0))
    infinity = total + cpus + 1
    for task, demand in enumerate(demands):
        add(source, task, demand)
        for cpu in range(cpus):
            if masks[task] & (1 << cpu):
                add(task, count + cpu, infinity)
    for cpu in range(cpus):
        add(count + cpu, sink, F(1))

    flow = F(0)
    while True:
        parent = {source: None}
        pending = deque([source])
        while pending and sink not in parent:
            node = pending.popleft()
            for index, (target, capacity, _) in enumerate(edges[node]):
                if capacity > 0 and target not in parent:
                    parent[target] = (node, index)
                    pending.append(target)
        if sink not in parent:
            break
        amount, node = infinity, sink
        while node != source:
            previous, index = parent[node]
            amount = min(amount, edges[previous][index][1])
            node = previous
        node = sink
        while node != source:
            previous, index = parent[node]
            edge = edges[previous][index]
            edge[1] -= amount
            edges[node][edge[2]][1] += amount
            node = previous
        flow += amount

    reaches_sink = {sink}
    pending = deque([sink])
    while pending:
        node = pending.popleft()
        for previous, _, reverse in edges[node]:
            if edges[previous][reverse][1] > 0 and previous not in reaches_sink:
                reaches_sink.add(previous)
                pending.append(previous)
    tasks = {i for i in range(count) if i not in reaches_sink}
    processors = {i for i in range(cpus) if count + i not in reaches_sink}
    return flow, tasks, processors


def feasible_rates_flow(weights, masks, cpus, statistics=None):
    """Weighted progressive filling through parametric bipartite min cuts.

    Start each level at the first per-thread rate-one cap. An infeasible cut
    supplies a smaller exact level. With decreasing source capacities, largest
    minimum source cuts are nested; each strict refinement removes a vertex.
    At a feasible level, freeze all capped tasks and active tasks in tight cuts.
    This avoids enumerating 2**cpus subsets and performs no floating-point search.
    """
    if not 1 <= cpus <= 64 or len(weights) != len(masks) or len(weights) > 4096:
        raise ValueError('invalid flow dimensions')
    if any(w <= 0 for w in weights) or any(not m or m >> cpus for m in masks):
        raise ValueError('invalid weight/affinity')
    rates = [F(0) for _ in weights]
    active = set(range(len(weights)))
    calls, rounds, refinements = 0, 0, 0
    while active:
        rounds += 1
        delta = min((1 - rates[i]) / weights[i] for i in active)
        previous_cut = None
        for _ in range(len(weights) + cpus + 1):
            demand = [r + delta * weights[i] if i in active else r
                      for i, r in enumerate(rates)]
            flow, tasks, processors = capacity_cut(demand, masks, cpus)
            calls += 1
            moving = tasks & active
            if flow == sum(demand):
                frozen = moving | {i for i in active if demand[i] == 1}
                if not frozen:
                    raise AssertionError('no tight constraint at a filling boundary')
                rates = demand
                active -= frozen
                break
            cut = (frozenset(tasks), frozenset(processors))
            if previous_cut is not None:
                if not (cut[0] <= previous_cut[0] and cut[1] <= previous_cut[1]
                        and cut != previous_cut):
                    raise AssertionError('non-nested parametric cuts')
            if not moving:
                raise AssertionError('previously frozen rates became infeasible')
            smaller = (len(processors) - sum(rates[i] for i in tasks)) / sum(
                weights[i] for i in moving)
            if not 0 <= smaller < delta:
                raise AssertionError('cut did not lower the filling boundary')
            delta, previous_cut = smaller, cut
            refinements += 1
        else:
            raise AssertionError('parametric refinement bound exceeded')
    if statistics is not None:
        statistics.update(flow_calls=calls, filling_rounds=rounds, refinements=refinements)
    return rates
