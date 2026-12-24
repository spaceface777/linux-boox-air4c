#!/usr/bin/env python3
# Makes extension/dots.bin, 96x96 thresholds for the dots in colours.js. This is blue
# noise (Ulichney's void-and-cluster), which has no lines. But every pixel of the panel
# has a red, blue or green filter: (x + y) % 3 in portrait. Dots that are only even over
# all pixels clump within a colour, so dots under the same colour keep extra distance.
import numpy as np

N = 96
d = (np.arange(N) + N // 2) % N - N // 2
near = d[:, None] ** 2 + d ** 2
crowd = np.exp(-near / 4.5) + 2 * np.exp(-near / 8) * ((d[:, None] + d) % 3 == 0)


def put(dots, crowded, i, sign):
    dots[i] = sign > 0
    crowded += sign * np.roll(crowd, divmod(i, N), (0, 1))


def fullest(dots, crowded):
    return np.where(dots, crowded.flat, -1).argmax()


def emptiest(dots, crowded):
    return np.where(dots, np.inf, crowded.flat).argmin()


# Start with a few random dots, and move them until they are even.
dots, crowded = np.zeros(N * N, bool), np.zeros((N, N))
for i in np.random.default_rng(1).choice(N * N, N * N // 10, False):
    put(dots, crowded, i, 1)
while True:
    old = fullest(dots, crowded)
    put(dots, crowded, old, -1)
    new = emptiest(dots, crowded)
    put(dots, crowded, new, 1)
    if new == old:
        break

# The order in which dots disappear from there, and in which they fill the rest
order = np.zeros(N * N, int)
first = dots.sum()
less = dots.copy(), crowded.copy()
for rank in reversed(range(first)):
    i = fullest(*less)
    put(*less, i, -1)
    order[i] = rank
for rank in range(first, N * N):
    i = emptiest(dots, crowded)
    put(dots, crowded, i, 1)
    order[i] = rank
(order * 256 // N ** 2).astype(np.uint8).tofile('extension/dots.bin')
