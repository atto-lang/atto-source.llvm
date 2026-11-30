#!/usr/bin/env python3
"""Finite ownership protocol model; not a C++ or scheduler refinement proof."""
from collections import deque
from dataclasses import dataclass, replace

CAP, MAX_ID, MAX_GEN, MAX_ALIASES = 2, 4, 3, 2

@dataclass(frozen=True)
class State:
    owner: bool = True
    closed: bool = False
    generation: int = 1
    next_id: int = 1
    pending: tuple = ()
    executing: tuple = ()
    aliases: tuple = (0,) * MAX_ID


def live(s):
    return s.owner or bool(s.executing)


def reclaimed(s):
    return not live(s) and not any(s.aliases)


def change(s, identity, delta):
    a = list(s.aliases)
    a[identity - 1] += delta
    return tuple(a)


def transitions(s):
    if s.owner and not s.closed:
        if len(s.pending) + len(s.executing) < CAP and s.next_id < MAX_ID:
            t = (s.next_id, s.generation)
            yield 'register', replace(s, next_id=s.next_id + 1,
                pending=(*s.pending, t), aliases=change(s, t[0], 1))
        if not s.executing and s.generation < MAX_GEN:
            yield 'advance', replace(s, generation=s.generation + 1, pending=())
        yield 'close', replace(s, closed=True, pending=())
    if s.owner:
        yield 'destroy_owner', replace(s, owner=False, closed=True, pending=())
    for t in s.pending:
        if s.aliases[t[0] - 1]:
            left = tuple(x for x in s.pending if x != t)
            yield 'cancel', replace(s, pending=left)
            if s.owner and not s.closed:
                yield 'claim', replace(s, pending=left, executing=(*s.executing, t))
    for t in s.executing:
        yield 'retire', replace(s, executing=tuple(x for x in s.executing if x != t))
    for i, n in enumerate(s.aliases, 1):
        if n:
            yield 'drop_alias', replace(s, aliases=change(s, i, -1))
            if n < MAX_ALIASES:
                yield 'copy_alias', replace(s, aliases=change(s, i, 1))


def require(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def check(s):
    require(1 <= s.generation <= MAX_GEN and 1 <= s.next_id <= MAX_ID, s)
    require(len(s.pending) + len(s.executing) <= CAP, s)
    tickets = (*s.pending, *s.executing)
    require(len({i for i, _ in tickets}) == len(tickets), s)
    require(all(0 < i < s.next_id and g == s.generation for i, g in tickets), s)
    require(all(0 <= n <= MAX_ALIASES and (not n or i < s.next_id)
                for i, n in enumerate(s.aliases, 1)), s)
    require(not s.closed or not s.pending, s)
    require(s.owner or s.closed, s)
    require(not reclaimed(s) or not tickets, s)


def explore():
    initial = State()
    seen = {initial}
    todo = deque([initial])
    edges = 0
    retained = weak_only = fully_reclaimed = 0
    mutations = set()
    while todo:
        s = todo.popleft()
        check(s)
        retained += not s.owner and bool(s.executing)
        weak_only += not live(s) and any(s.aliases)
        fully_reclaimed += reclaimed(s)
        # Deliberately wrong predicates must disagree on reachable states.
        if not s.owner and s.executing:
            mutations.add('destroy_with_live_execution')
        if not live(s) and any(s.aliases):
            mutations.add('free_with_weak_alias')
        if len(s.pending) < CAP and len(s.pending) + len(s.executing) == CAP:
            mutations.add('ignore_executing_capacity')
        if s.closed and s.owner and not s.executing:
            mutations.add('advance_closed_owner')
        for op, t in transitions(s):
            check(t)
            require(t.next_id >= s.next_id and t.generation >= s.generation, (op,s,t))
            require(not s.closed or t.closed, (op,s,t))
            require(not reclaimed(s) or reclaimed(t), (op,s,t))
            require(op != 'advance' or not s.executing, (op,s,t))
            require(op != 'retire' or len(t.executing) == len(s.executing)-1, (op,s,t))
            require(op != 'claim' or len(t.pending)+len(t.executing) == len(s.pending)+len(s.executing), (op,s,t))
            if op not in ('claim','retire'):
                require(t.executing == s.executing, (op,s,t))
            edges += 1
            if t not in seen:
                seen.add(t)
                todo.append(t)
    require(retained and weak_only and fully_reclaimed and len(mutations)==4, mutations)
    print(f'CONTINUATION_LIFETIME_MODEL_PASS states={len(seen)} edges={edges} retained={retained} weak_only={weak_only} reclaimed={fully_reclaimed} mutation_controls={len(mutations)}')


if __name__ == '__main__':
    explore()
