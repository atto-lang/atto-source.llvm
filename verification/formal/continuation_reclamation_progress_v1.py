#!/usr/bin/env python3
"""Conditional finite reclamation progress, not scheduling fairness or native refinement."""
from collections import deque, defaultdict
from continuation_lifetime_v1 import State, transitions, reclaimed, check, require

RELEASE = {'destroy_owner', 'retire', 'drop_alias'}


def rank(s):
    return int(s.owner) + len(s.executing) + sum(s.aliases)


def verify():
    initial = State()
    seen = {initial}
    todo = deque([initial])
    reverse = defaultdict(set)
    release_edges = 0
    while todo:
        s = todo.popleft()
        check(s)
        require((rank(s) == 0) == reclaimed(s), ('terminal', s))
        for op, t in transitions(s):
            require(rank(t) >= rank(s) - 1, ('rank jump', op, s, t))
            if op in RELEASE:
                require(rank(t) == rank(s) - 1, ('release', op, s, t))
                reverse[t].add(s)
                release_edges += 1
            if t not in seen:
                seen.add(t)
                todo.append(t)
    distance = {s: 0 for s in seen if reclaimed(s)}
    todo = deque(distance)
    while todo:
        t = todo.popleft()
        for s in reverse[t]:
            if s not in distance:
                distance[s] = distance[t] + 1
                todo.append(s)
    require(set(distance) == seen, 'unreclaimable reachable state')
    require(all(distance[s] == rank(s) for s in seen), 'release path length mismatch')
    require(any(not s.owner and s.executing for s in seen), 'missing execution control')
    require(any(not s.owner and not s.executing and any(s.aliases) for s in seen), 'missing weak-only control')
    print(f'CONTINUATION_RECLAMATION_PROGRESS_PASS states={len(seen)} release_edges={release_edges} max_releases={max(distance.values())}')


if __name__ == '__main__':
    verify()
