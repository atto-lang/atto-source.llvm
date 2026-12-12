"""Exhaustive bounded model: three independent owners, two payload pools.
Each owner attempts one reservation. Allocation and release are trusted,
synchronous callbacks; completion, not invocation, removes physical backing.
This is an abstract state exploration, not a native refinement proof.
"""
from collections import deque
from itertools import product

# Each slot is (phase, charged, live mask). Phases:
# 0 idle, 1 reserved, 2 first allocation live, 3 both live,
# 4 first release in flight (both live), 5 second live,
# 6 second release in flight, 7 drained, 8 terminal,
# 9 first-only rollback, 10 rollback release in flight.
INITIAL = ((0, False, 0),) * 3
LIVE = (0, 0, 1, 3, 3, 2, 2, 0, 0, 1, 1)


def explore(cap, req, mutant=None):
    def used(s):
        return tuple(sum(req[i][p] for i, (_, charged, _) in enumerate(s) if charged) for p in range(2))

    def invariant(s):
        u = used(s)
        return (all(0 <= u[p] <= cap[p] for p in range(2))
                and all(mask == LIVE[phase] and charged == (phase not in (0, 8))
                        for phase, charged, mask in s)
                and all(sum(req[i][p] for i, (_, _, mask) in enumerate(s) if mask & (1 << p)) <= u[p]
                        for p in range(2)))

    def successors(s, i):
        phase, charged, mask = s[i]
        if phase == 0:
            u = used(s)
            if all(u[p] + req[i][p] <= cap[p] for p in range(2) if mutant != 'omit-second-capacity' or p == 0):
                yield (1, True, 0)
        elif phase == 1:
            yield (2, True, 1)  # first succeeds
            yield (7, True, 0)  # first fails
        elif phase == 2:
            yield (3, True, 3)  # second succeeds
            yield (9, True, 1)  # second fails
        elif phase == 3:
            yield (4, mutant != 'early-refund', 3)
        elif phase == 4:
            yield (5, True, 2)
        elif phase == 5:
            yield (7, True, 2) if mutant == 'skip-second-release' else (6, True, 2)
        elif phase == 6:
            yield (7, True, 0)
        elif phase == 9:
            yield (10, mutant != 'early-refund', 1)
        elif phase == 10:
            yield (7, True, 0)
        elif phase == 7:
            yield (8, False, 0)

    seen = {INITIAL}
    todo = deque([INITIAL])
    edges = terminals = 0
    while todo:
        s = todo.popleft()
        assert invariant(s)
        outgoing = 0
        for i in range(3):
            for n in successors(s, i):
                q = s[:i] + (n,) + s[i+1:]
                edges += 1
                outgoing += 1
                if not invariant(q):
                    return False, len(seen), edges, terminals
                if q not in seen:
                    seen.add(q)
                    todo.append(q)
        if not outgoing:
            # Blocked idle requests may remain, but no charged work may be stuck.
            if any(charged or mask for _, charged, mask in s):
                return False, len(seen), edges, terminals
            terminals += 1
    return True, len(seen), edges, terminals


def main():
    configs = states = edges = terminals = 0
    requests = tuple(product((1, 2), repeat=2))
    for cap in product(range(1, 4), repeat=2):
        for req in product(requests, repeat=3):
            ok, s, e, t = explore(cap, req)
            assert ok, (cap, req)
            configs += 1
            states += s
            edges += e
            terminals += t
    for mutant in ('omit-second-capacity', 'early-refund', 'skip-second-release'):
        assert not explore((3, 3), ((1, 2), (1, 2), (1, 2)), mutant)[0], mutant
        print('THREE_OWNER_MUTANT_DETECTED', mutant)
    print(f'THREE_OWNER_RECLAIM_PASS configs={configs} states={states} transitions={edges} terminals={terminals} mutants=3')


if __name__ == '__main__':
    main()
