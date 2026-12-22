# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Executable accounting contracts and counterexamples; not timing benchmarks."""
from fractions import Fraction as F
import itertools
import hashlib
import json
from pathlib import Path
import random
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent/'tools'))
from scheduler_model import Entity, LocalEEVDF, SharedEntity, SharedEEVDF, feasible_rates, matching

QUEUE_ORACLE = None
ACCOUNT_ORACLE = None
POLICY_ORACLE = None
REPORT = None
RESULTS = {'kind': 'exact-rational model; not hardware performance', 'local': [], 'shared': []}
if '--queue-oracle' in sys.argv:
    index = sys.argv.index('--queue-oracle')
    QUEUE_ORACLE = sys.argv[index + 1]
    del sys.argv[index:index + 2]
if '--report' in sys.argv:
    index = sys.argv.index('--report')
    REPORT = Path(sys.argv[index + 1])
    del sys.argv[index:index + 2]
if '--account-oracle' in sys.argv:
    index = sys.argv.index('--account-oracle')
    ACCOUNT_ORACLE = sys.argv[index + 1]
    del sys.argv[index:index + 2]
if '--policy-oracle' in sys.argv:
    index = sys.argv.index('--policy-oracle')
    POLICY_ORACLE = sys.argv[index + 1]
    del sys.argv[index:index + 2]


def run_local(queue, until):
    for _ in range(100000):
        if queue.time >= until:
            return
        current = queue.pick()
        if current is None:
            raise AssertionError('runnable work lost')
        event = queue.event_after(current)
        queue.charge(current, min(until - queue.time, event) if event is not None else until - queue.time)
    raise AssertionError('local event budget exhausted')


def exhaustive_cardinality(masks, cpus):
    # Independent tiny assignment oracle, not the augmenting-path algorithm.
    def visit(task, occupied):
        if task == len(masks):
            return occupied.bit_count()
        best = visit(task + 1, occupied)
        for cpu in range(cpus):
            bit = 1 << cpu
            if masks[task] & bit and not occupied & bit:
                best = max(best, visit(task + 1, occupied | bit))
        return best
    return visit(0, 0)


class LocalTests(unittest.TestCase):
    def test_weighted_service_and_request_independence(self):
        for requests in ((1, 1, 1), (F(1, 4), 1, 3)):
            queue = LocalEEVDF()
            tasks = [Entity(i + 1, w, request) for i, (w, request) in enumerate(zip((1, 2, 7), requests))]
            for t in tasks:
                queue.attach(t)
            run_local(queue, 1000)
            self.assertEqual(sum(t.service for t in tasks), 1000)
            for t in tasks:
                self.assertLessEqual(abs(t.service - 100 * t.weight), max(requests))
                self.assertEqual(t.deadline - t.runtime, t.remaining / t.weight)
            RESULTS['local'].append(dict(weights=[t.weight for t in tasks], requests=requests,
                                          time=queue.time, service=[t.service for t in tasks]))

    def test_sleep_cannot_clear_negative_lag_or_refresh_request(self):
        queue = LocalEEVDF()
        a, b = Entity(1, request=4), Entity(2, request=4)
        queue.attach(a)
        queue.attach(b)
        queue.charge(a, 1)
        debt, deadline, remaining = queue.lag(a), a.deadline, a.remaining
        self.assertEqual(debt, -F(1, 2))
        for _ in range(100):
            queue.block(a)
            self.assertEqual(a.state, 'delayed')
            queue.wake(a)
            self.assertEqual((queue.lag(a), a.deadline, a.remaining), (debt, deadline, remaining))
        queue.block(a)
        queue.charge(b, 1)
        self.assertEqual(a.state, 'asleep')
        queue.wake(a)
        self.assertEqual(queue.lag(a), 0)
        self.assertEqual(a.remaining, remaining)

    def test_positive_sleep_credit_is_forfeited(self):
        queue = LocalEEVDF()
        a, b = Entity(1), Entity(2)
        queue.attach(a)
        queue.attach(b)
        queue.charge(a, F(1, 4))
        self.assertGreater(queue.lag(b), 0)
        queue.block(b)
        queue.wake(b)
        self.assertEqual(queue.lag(b), 0)

    def test_reweight_preserves_physical_lag_and_virtual_clock(self):
        queue = LocalEEVDF()
        a, b = Entity(1, request=3), Entity(2, request=3)
        queue.attach(a)
        queue.attach(b)
        queue.charge(a, F(5, 4))
        before = queue.virtual_time, queue.lag(a), queue.lag(b), a.remaining
        queue.reweight(a, 13)
        self.assertEqual((queue.virtual_time, queue.lag(a), queue.lag(b), a.remaining), before)
        self.assertEqual(a.deadline - a.runtime, a.remaining / 13)

    def test_busy_migration_corrects_for_inclusion(self):
        source, destination = LocalEEVDF(), LocalEEVDF()
        a, b, c = Entity(1, request=3), Entity(2), Entity(3, weight=7)
        source.attach(a)
        source.attach(b)
        source.charge(a, 1)
        destination.attach(c)
        destination.charge(c, 12345)
        lag, remaining = source.lag(a), a.remaining
        destination.attach(a, source.detach(a))
        self.assertEqual(destination.lag(a), lag)
        self.assertEqual(a.remaining, remaining)
        self.assertEqual(a.deadline - a.runtime, remaining / a.weight)

    def test_empty_migration_is_an_explicit_local_fairness_boundary(self):
        # A weighted mean of one member equals that member's runtime, so it
        # cannot represent nonzero imported lag. Never claim debt conservation
        # for this case or confuse local queue fairness with global entitlement.
        source, destination = LocalEEVDF(), LocalEEVDF()
        a, b = Entity(1, request=3), Entity(2)
        source.attach(a)
        source.attach(b)
        source.charge(a, 1)
        lag, remaining = source.detach(a), a.remaining
        self.assertLess(lag, 0)
        destination.attach(a, lag)
        self.assertEqual(destination.lag(a), 0)
        self.assertEqual(a.remaining, remaining)

    def test_idle_delayed_release_and_tickless_sole_runner(self):
        queue = LocalEEVDF()
        a, b = Entity(1, request=3), Entity(2)
        queue.attach(a)
        self.assertIsNone(queue.event_after(a))
        queue.charge(a, F(1000001, 2))
        self.assertEqual(a.deadline - a.runtime, a.remaining)
        queue.attach(b)
        self.assertIsNotNone(queue.event_after(a))
        queue.block(a)
        queue.block(b)
        self.assertIsNone(queue.pick())
        self.assertFalse(queue.members)
        queue.wake(a)
        self.assertIsNone(queue.event_after(a))

    def test_eligibility_event_before_request_expiry(self):
        queue = LocalEEVDF()
        a, b = Entity(1, request=10), Entity(2)
        queue.attach(a)
        queue.attach(b)
        queue.charge(b, 2)
        self.assertIs(queue.pick(), a)
        self.assertEqual(queue.event_after(a), 2)
        queue.charge(a, 2)
        self.assertIs(queue.pick(), b)

    def test_split_accounting_and_new_entity_neutrality(self):
        queues = [LocalEEVDF(), LocalEEVDF()]
        for q in queues:
            q.attach(Entity(1, weight=7, request=3))
            q.attach(Entity(2))
        queues[0].charge(queues[0].members[0], F(7, 3))
        for _ in range(7):
            queues[1].charge(queues[1].members[0], F(1, 3))
        for a, b in zip(queues[0].members, queues[1].members):
            self.assertEqual((a.runtime, a.deadline, a.remaining), (b.runtime, b.deadline, b.remaining))
        q = queues[0]
        old = [(q.lag(t), t.remaining) for t in q.members]
        newcomer = Entity(3)
        q.attach(newcomer)
        self.assertEqual(q.lag(newcomer), 0)
        self.assertEqual([(q.lag(t), t.remaining) for t in q.members[:-1]], old)

    def test_request_change_waits_for_renewal_and_overshoot_is_charged(self):
        queue = LocalEEVDF()
        task = Entity(1, weight=3, request=4)
        queue.attach(task)
        queue.charge(task, 1)
        before = task.remaining, task.deadline
        queue.request_length(task, 1)
        self.assertEqual((task.remaining, task.deadline), before)
        queue.charge(task, F(15, 4))  # Finish the old request and charge overshoot.
        self.assertEqual(task.remaining, F(1, 4))
        self.assertEqual(task.deadline - task.runtime, task.remaining / task.weight)

    def test_rational_snapshots_against_kernel_queue(self):
        if not QUEUE_ORACLE:
            self.skipTest('provide --queue-oracle to compare the kernel index')
        rng = random.Random(0x29d4ee)
        queue = LocalEEVDF()
        tasks = [Entity(i + 1, weight=i + 1, request=F(i + 1, 3)) for i in range(8)]
        for task in tasks:
            queue.attach(task)
        commands, expected = [], []
        for _ in range(1200):
            chosen = queue.pick()
            v = queue.virtual_time
            runnable = [t for t in tasks if t.state == 'runnable']
            coordinates = sorted({v, *(t.runtime for t in runnable)})
            deadlines = sorted({t.deadline for t in runnable})
            commands.append(f'{len(runnable)} {coordinates.index(v)}')
            commands.extend(f'{t.identity} {deadlines.index(t.deadline)} {coordinates.index(t.runtime)}'
                            for t in runnable)
            expected.append(chosen.identity if chosen else 0)
            if chosen:
                queue.charge(chosen, min(chosen.remaining, F(rng.randrange(1, 9), 7)))
            task = rng.choice(tasks)
            if task.state == 'runnable' and rng.randrange(3) == 0:
                queue.block(task)
            elif task.state in ('delayed', 'asleep'):
                queue.wake(task)
            elif task.state == 'runnable' and rng.randrange(7) == 0:
                queue.reweight(task, rng.randrange(1, 17))
        process = subprocess.run([QUEUE_ORACLE, '--oracle'], input='\n'.join(commands)+'\n',
                                 capture_output=True, text=True, check=True)
        self.assertEqual(list(map(int, process.stdout.split())), expected)


class IntegerTests(unittest.TestCase):
    def test_combined_policy_against_rational_lifecycle(self):
        if not POLICY_ORACLE:
            self.skipTest('provide --policy-oracle to compare combined policy')
        # Equal unit weights make every coordinate in this two-task case
        # exactly representable. Compare decisions/debt without a tolerance.
        rng = random.Random(0x67eefd)
        queue = LocalEEVDF()
        tasks = [Entity(1, 1, 1000), Entity(2, 1, 2000)]
        for task in tasks:
            queue.attach(task)
        current, now, commands, expected = None, 0, [], []
        for step in range(2000):
            elapsed = rng.randrange(2000)
            now += elapsed
            if current is not None:
                queue.charge(current, elapsed)
            chosen = queue.pick()
            commands.append(f'observe {now}')
            expected.append(f'pick {chosen.identity if chosen else 0}')
            for task in tasks:
                state = 2 if task is current else {'runnable': 1, 'delayed': 3, 'asleep': 4}[task.state]
                lag = queue.lag(task) if task.domain else F(0)
                self.assertEqual((lag * 65536).denominator, 1)
                expected.append(f'{task.identity} {state} {int(lag * 65536)} {task.remaining}')
            if step % 13 == 0:
                commands.append('rebase')
            if current is not None and rng.randrange(3):
                blocked = rng.randrange(2)
                commands.append(f'stop {blocked}')
                if blocked:
                    queue.block(current)
                current = None
            elif current is None:
                commands.append('begin')
                current = queue.pick()
            task = rng.choice(tasks)
            if task.state in ('delayed', 'asleep') and rng.randrange(2):
                commands.append(f'wake {task.identity - 1}')
                queue.wake(task)
        process = subprocess.run([POLICY_ORACLE, '--oracle'], input='\n'.join(commands)+'\n',
                                 capture_output=True, text=True, check=True)
        self.assertEqual(process.stdout.splitlines(), expected)
        RESULTS['combined_policy'] = dict(seed=0x67eefd, snapshots=2000, exact_match=True)

    def run_snapshots(self, commands):
        if not ACCOUNT_ORACLE:
            self.skipTest('provide --account-oracle to compare integer accounting')
        process = subprocess.run([ACCOUNT_ORACLE, '--oracle'], input='\n'.join(commands)+'\n',
                                 capture_output=True, text=True, check=True)
        snapshots, rows = [], {}
        for line in process.stdout.splitlines():
            if line == 'end':
                snapshots.append(rows)
                rows = {}
            else:
                fields = list(map(int, line.split()))
                rows[fields[0]] = fields[1:]
        self.assertFalse(rows)
        return snapshots

    def test_integer_service_against_exact_long_trace(self):
        rng = random.Random(0x40eefd)
        weights = [1, 3, 7, 1024, 1027, 65521, 65536, 88761, 102400]
        queue, commands, expected = LocalEEVDF(), [], []
        tasks = [Entity(i, weight, 1000 + 37*i) for i, weight in enumerate(weights)]
        scale = 65536
        for t in tasks:
            queue.attach(t)
            commands += [f'init {t.identity} {t.weight} {t.request}', f'attach {t.identity} 0 0']
        for step in range(1500):
            task = rng.choice(tasks)
            elapsed = rng.randrange(1, 100000)
            queue.charge(task, elapsed)
            commands.append(f'charge {task.identity} {elapsed}')
            if step % 17 == 0:
                request = rng.randrange(1, 10000)
                queue.request_length(task, request)
                commands.append(f'request {task.identity} {request}')
            if step % 31 == 0:
                commands.append('rebase 0')
            commands.append('snapshot')
            v = queue.virtual_time
            expected.append([(t.runtime - v, t.deadline - v, t.remaining, queue.lag(t))
                             for t in tasks])
        snapshots = self.run_snapshots(commands)
        self.assertEqual(len(snapshots), len(expected))
        peak_error = F(0)
        for rows, exact in zip(snapshots, expected):
            total = sum(row[5] for row in rows.values())
            integer_mean = F(sum(row[1] * row[5] for row in rows.values()), total)
            for i, (runtime, deadline, remaining, lag) in enumerate(exact):
                _, v, d, remainder, r, w, actual_lag, mean, eligible, event = rows[i]
                self.assertEqual(r, remaining)
                self.assertTrue(0 <= remainder < w)
                self.assertEqual(mean, integer_mean // 1)
                self.assertLess(abs((v - integer_mean) / scale - runtime), F(1, scale))
                self.assertLess(abs((d - integer_mean) / scale - deadline), F(2, scale))
                error = abs(F(actual_lag, scale) - lag)
                peak_error = max(peak_error, error)
                self.assertLess(error, F(w + 1, scale))
                self.assertEqual(bool(eligible), v <= integer_mean)
                if eligible:
                    self.assertEqual(event, 0)
                else:
                    fluid_crossing = (v - integer_mean) * total / scale
                    self.assertGreaterEqual(event, fluid_crossing)
                    self.assertLess(event - fluid_crossing, 1 + F(max(weights) - 1, scale))
                    # Every possible current entity must actually advance the
                    # integer average across this boundary at the derived event.
                    for current in rows.values():
                        cw, cr = current[5], current[3]
                        advance = cw * ((event * scale + cr) // cw)
                        self.assertGreaterEqual(integer_mean + F(advance, total), v)
        RESULTS['integer_trace'] = dict(seed=0x40eefd, snapshots=len(snapshots),
                                       peak_physical_lag_error_ns=peak_error)

    def test_integer_reweight_and_import_against_rational_contract(self):
        rng = random.Random(19293)
        commands, expected = [], []
        scale = 65536
        for _ in range(200):
            queue = LocalEEVDF()
            tasks = [Entity(i, rng.randrange(1, 65537), 10000) for i in range(3)]
            for task in tasks:
                queue.attach(task)
                commands += [f'init {task.identity} {task.weight} 10000',
                             f'attach {task.identity} 0 0']
            elapsed = rng.randrange(1, 10000)
            queue.charge(tasks[0], elapsed)
            commands.append(f'charge 0 {elapsed}')
            weight = rng.randrange(1, 65537)
            queue.reweight(tasks[0], weight)
            commands += [f'weight 0 {weight}', 'snapshot']
            expected.append([(queue.lag(t), t.remaining) for t in tasks])
            for task in tasks:
                commands.append(f'remove {task.identity}')

            # Fresh destination with a busy peer and an explicitly transported
            # physical lag. Use the exact inclusion formula from the reference.
            peer, incoming = Entity(0, rng.randrange(1, 65537)), Entity(1, weight, 10000)
            destination = LocalEEVDF()
            destination.attach(peer)
            lag = rng.randrange(-10000000, 10000000)
            destination.attach(incoming, F(lag, scale))
            commands += [f'init 0 {peer.weight} 1', 'attach 0 1 0',
                         f'init 1 {weight} 10000', f'attach 1 1 {lag}', 'snapshot',
                         'remove 0', 'remove 1']
            expected.append([(destination.lag(t), t.remaining) for t in (peer, incoming)])
        snapshots = self.run_snapshots(commands)
        self.assertEqual(len(snapshots), len(expected))
        for rows, exact in zip(snapshots, expected):
            for i, (lag, remaining) in enumerate(exact):
                self.assertEqual(rows[i][4], remaining)
                self.assertLess(abs(F(rows[i][6], scale) - lag), 3)


class SharedTests(unittest.TestCase):
    def test_capacity_capped_and_affinity_feasible_rates(self):
        self.assertEqual(feasible_rates([100, 1], [3, 3], 2), [1, 1])
        self.assertEqual(feasible_rates([100, 1, 1], [3, 3, 3], 2), [1, F(1, 2), F(1, 2)])
        self.assertEqual(feasible_rates([1, 1, 100], [1, 1, 2], 2), [F(1, 2), F(1, 2), 1])
        self.assertEqual(feasible_rates([1, 3, 100], [1, 1, 2], 2), [F(1, 4), F(3, 4), 1])
        self.assertEqual(feasible_rates([1], [7], 3), [1])
        with self.assertRaises(ValueError):
            feasible_rates([1], [1], 9)

    def test_exhaustive_affinity_capacity_and_matching(self):
        for masks in itertools.product(range(1, 8), repeat=3):
            rates = feasible_rates([1, 2, 5], masks, 3)
            capacity = exhaustive_cardinality(masks, 3)
            self.assertEqual(sum(rates), capacity)
            self.assertEqual(len(matching([0, 1, 2], masks, 3)), capacity)
            for subset in range(1, 8):
                members = [i for i in range(3) if subset & (1 << i)]
                union = 0
                for i in members:
                    union |= masks[i]
                self.assertLessEqual(sum(rates[i] for i in members), union.bit_count())
            self.assertTrue(all(0 < rate <= 1 for rate in rates))

    def test_augmenting_path_avoids_affinity_head_trap(self):
        self.assertEqual(matching([0, 1], [3, 1], 2), {0: 1, 1: 0})

    def test_eligible_only_can_strand_a_cpu(self):
        model = SharedEEVDF(2, [SharedEntity(i, 1, 3) for i in range(3)])
        model.step(1)
        self.assertEqual(len(model.select(borrow=False)), 1)
        self.assertEqual(len(model.select()), 2)
        self.assertEqual([t.lag for t in model.tasks], [-F(1, 3), -F(1, 3), F(2, 3)])

    def test_unprotected_eligibility_events_can_form_a_zeno_sequence(self):
        model = SharedEEVDF(2, [SharedEntity(i, 1, 3) for i in range(3)], event_floor=0)
        for _ in range(100):
            model.step(10)
        self.assertLess(model.time, 3)
        self.assertGreater(model.time.denominator.bit_length(), 80)
        protected = SharedEEVDF(2, [SharedEntity(i, 1, 3) for i in range(3)])
        protected.run(10, max_events=400)
        self.assertEqual(protected.time, 10)

    def test_weighted_shares_and_bounded_error_in_fixed_cases(self):
        scenarios = [(2, [100, 1, 1], [3, 3, 3]), (2, [1, 1, 1], [3, 3, 3]),
                     (2, [1, 3, 100], [1, 1, 2]), (3, [1, 2, 3, 7], [3, 6, 7, 1])]
        for cpus, weights, masks in scenarios:
            model = SharedEEVDF(cpus, [SharedEntity(i, w, mask)
                                      for i, (w, mask) in enumerate(zip(weights, masks))])
            peak = F(0)
            for _ in range(10000):
                if model.time >= 200:
                    break
                model.step(200)
                for task in model.tasks:
                    self.assertEqual(task.lag, task.target - task.service)
                    self.assertLessEqual(task.service, model.time)
                    peak = max(peak, abs(task.lag))
                self.assertEqual(sum(t.lag for t in model.tasks), 0)
            self.assertEqual(model.time, 200, 'bounded event progress')
            self.assertLessEqual(peak, 3, (cpus, weights, masks, peak))
            self.assertEqual(sum(t.service for t in model.tasks), 200 * sum(t.rate for t in model.tasks))
            RESULTS['shared'].append(dict(cpus=cpus, weights=weights, masks=masks,
                                           rates=[t.rate for t in model.tasks], time=model.time,
                                           service=[t.service for t in model.tasks],
                                           peak_lag=peak, borrow_decisions=model.borrow_decisions))

    def test_seeded_mixed_requests_and_affinities(self):
        rng = random.Random(934751)
        worst = F(0)
        for _ in range(40):
            cpus = rng.randrange(1, 5)
            count = rng.randrange(cpus, cpus + 5)
            tasks = [SharedEntity(i, rng.randrange(1, 20), rng.randrange(1, 1 << cpus),
                                  request=F(rng.randrange(1, 9), 4)) for i in range(count)]
            model = SharedEEVDF(cpus, tasks)
            peak = F(0)
            for _ in range(10000):
                if model.time >= 100:
                    break
                model.step(100)
                peak = max(peak, *(abs(t.lag) for t in tasks))
            self.assertEqual(model.time, 100)
            self.assertLessEqual(peak, 2 * max(t.request for t in tasks))
            self.assertEqual(sum(t.service for t in tasks), 100 * sum(t.rate for t in tasks))
            worst = max(worst, peak)
        RESULTS['seeded_trials'] = dict(seed=934751, cases=40, worst_peak_lag=worst)

    def test_membership_weight_affinity_and_request_transitions(self):
        tasks = [SharedEntity(i, 1, 3, request=2) for i in range(3)]
        model = SharedEEVDF(2, tasks)
        model.step(F(1, 4))
        task = tasks[0]
        lag, remaining = task.lag, task.remaining
        model.reconfigure(task, weight=20, mask=1, request=F(1, 2))
        self.assertEqual((task.lag, task.remaining), (lag, remaining))
        model.block(task)
        model.run(10)
        self.assertEqual(task.lag, lag)
        model.wake(task)
        model.run(50)
        for t in tasks:
            self.assertEqual(t.lag, t.target - t.service - t.forfeited)
        self.assertLessEqual(abs(task.lag), 2)

    def test_sleep_preserves_debt_and_unfinished_request(self):
        model = SharedEEVDF(1, [SharedEntity(1, 1, 1), SharedEntity(2, 1, 1)])
        model.step(F(1, 4))
        task = model.tasks[0]
        lag, remaining = task.lag, task.remaining
        self.assertLess(lag, 0)
        for _ in range(100):
            model.block(task)
            model.wake(task)
            self.assertEqual((task.lag, task.remaining), (lag, remaining))
        model.run(100)
        for task in model.tasks:
            self.assertEqual(task.lag, task.target - task.service - task.forfeited)


if __name__ == '__main__':
    result = unittest.main(exit=False).result
    if REPORT:
        root = Path(__file__).resolve().parent.parent
        paths = ['tools/scheduler_model.py', 'tests/scheduler_model_test.py',
                 'kernel/include/kernel/fair_queue.hpp', 'kernel/proc/fair_queue.cpp',
                 'tests/fair_queue_test.cpp', 'kernel/include/kernel/fair_account.hpp',
                 'kernel/proc/fair_account.cpp', 'tests/fair_account_test.cpp']
        paths += ['kernel/include/kernel/fair_policy.hpp', 'kernel/proc/fair_policy.cpp',
                  'tests/fair_policy_test.cpp']
        RESULTS.update(passed=result.wasSuccessful(), tests=result.testsRun,
                       kernel_queue_compared=QUEUE_ORACLE is not None,
                       kernel_account_compared=ACCOUNT_ORACLE is not None,
                       kernel_policy_compared=POLICY_ORACLE is not None,
                       source_sha256={p: hashlib.sha256((root/p).read_bytes()).hexdigest() for p in paths})
        REPORT.parent.mkdir(parents=True, exist_ok=True)
        REPORT.write_text(json.dumps(RESULTS, indent=2, default=str)+'\n')
    sys.exit(not result.wasSuccessful())
