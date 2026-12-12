"""Bounded abstract frame-budget model; not native arena execution."""
from itertools import product


def main():
    cases = admitted = denied = 0
    for cap, depth_cap in product(range(1, 17), range(1, 5)):
        for depth, used, request in product(range(depth_cap + 1), range(cap + 1), range(cap + 3)):
            if (depth == 0) != (used == 0) or used < depth:
                continue
            actual = request != 0 and depth != depth_cap and request <= cap - used
            expected = request > 0 and depth + 1 <= depth_cap and used + request <= cap
            assert actual == expected
            if actual:
                assert depth + 1 <= depth_cap and 0 < used + request <= cap
                admitted += 1
            else:
                denied += 1
            cases += 1
    print(f'cases={cases} admitted={admitted} denied={denied}')


if __name__ == '__main__':
    main()
