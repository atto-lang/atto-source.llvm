"""Bounded repeated allocation cycles, two slots and two pools.
Callbacks are synchronous and trusted. Receipt identities are abstract values.
This is not a proof of the implementation or of scheduler fairness.
"""
from collections import deque
from itertools import product

# phase: idle, reserved, first live, both live, release first pending,
# second live, release second pending, drained, rollback first pending.
MASK = (0, 0, 1, 3, 3, 2, 2, 0, 1)


def explore(cap, limit, mutant=''):
    init = ((1, 0, 0, 0),) * 2
    requests = ((1, 1), (1, 2), (2, 1))

    def used(s):
        return tuple(sum(x[2+p] for x in s) for p in range(2))

    def invariant(s):
        u = used(s)
        return (all(0 <= u[p] <= cap[p] for p in range(2))
                and all(1 <= g <= limit and (phase == 0 or g < limit)
                        and ((a, b) == (0, 0) if phase == 0 else (a, b) in requests)
                        for g, phase, a, b in s)
                and all(sum(x[2+p] for x in s if MASK[x[1]] & (1 << p)) <= u[p]
                        for p in range(2)))

    def steps(s):
        u = used(s)
        for a, b in requests:
            free = next((i for i, (g, phase, _, _) in enumerate(s)
                         if phase == 0 and (g < limit or mutant == 'reuse-retired')), None)
            if free is not None and u[0]+a <= cap[0] and u[1]+b <= cap[1]:
                g = s[free][0]
                yield free, (g, 1, a, b), 'reserve'
        for i, (g, phase, a, b) in enumerate(s):
            # Allocation and physical release transition only the selected slot.
            for target in {1: (2, 7), 2: (3, 8), 3: (4,), 4: (5,),
                           5: (6,), 6: (7,), 8: (7,)}.get(phase, ()):
                yield i, (g, target, a, b), 'callback'
            # All issued generations and one foreign identity are tested.
            for token in range(1, g+1):
                for owner in (False, True):
                    accepted = (owner and phase == 7 and token == g)
                    if mutant == 'stale-refund':
                        accepted = owner and phase == 7
                    elif mutant == 'early-refund':
                        accepted = owner and phase != 0 and token == g
                    elif mutant == 'foreign-refund':
                        accepted = phase == 7 and token == g
                    if accepted:
                        ng = g if mutant == 'lost-generation' else g+1
                        yield i, (ng, 0, 0, 0), ('refund', owner, token)
                    else:
                        yield i, s[i], ('denied', owner, token)

    seen = {init}; todo = deque([init]); edges = denied = refunds = 0
    while todo:
        s = todo.popleft()
        for i, x, op in steps(s):
            q = s[:i] + (x,) + s[i+1:]
            edges += 1
            if not invariant(q):
                return None
            if isinstance(op, tuple):
                kind, owner, token = op
                old = s[i]
                expected = owner and old[1] == 7 and token == old[0]
                if (kind == 'refund') != expected:
                    return None
                if kind == 'refund':
                    if x != (old[0]+1, 0, 0, 0):
                        return None
                    refunds += 1
                else:
                    if q != s:
                        return None
                    denied += 1
            if q not in seen:
                seen.add(q); todo.append(q)
    assert any(all(x[0] == limit for x in s) for s in seen)
    return len(seen), edges, denied, refunds


def main():
    total = [0]*4; configs = 0
    for cap in product((2, 3, 4), repeat=2):
        for limit in (2, 3, 4):
            result = explore(cap, limit)
            assert result is not None, (cap, limit)
            total = [a+b for a,b in zip(total,result)]; configs += 1
    for mutant in ('reuse-retired','stale-refund','early-refund','foreign-refund','lost-generation'):
        assert explore((3, 3), 3, mutant) is None, mutant
        print('REPEATED_RECLAIM_MUTANT_DETECTED', mutant)
    print('REPEATED_RECLAIM_PASS configs=%d states=%d transitions=%d denied=%d refunds=%d mutants=5' % (configs,*total))


if __name__ == '__main__':
    main()
