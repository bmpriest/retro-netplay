#!/usr/bin/env python3
"""Exit 0 if a screenshot shows a horizontal split screen, 1 if not.

    split-screen.py SHOT.png

A two-player split (Mario Kart 64 VS, for one) draws a dark divider across the
middle of the screen with the game on both sides of it. A one-player screen has
picture there, and a black loading screen is dark above and below too, so it
does not count. Prints what it measured.
"""
import sys

from PIL import Image

DARK = 15     # divider rows: mean brightness at most this
LIT = 20      # rows away from the divider: at least this (not a black screen)
SPAN = 12     # look this many rows either side of the middle
MIN_RUN = 3   # consecutive dark rows that make a divider


def row_means(image, rows):
    width = image.width
    return {y: sum(image.getpixel((x, y)) for x in range(0, width, 4)) / len(range(0, width, 4))
            for y in rows}


def main():
    image = Image.open(sys.argv[1]).convert("L")
    middle = image.height // 2
    means = row_means(image, range(middle - SPAN, middle + SPAN + 1))
    run = best = 0
    for y in range(middle - SPAN, middle + SPAN + 1):
        run = run + 1 if means[y] <= DARK else 0
        best = max(best, run)
    above, below = means[middle - SPAN], means[middle + SPAN]
    split = best >= MIN_RUN and above >= LIT and below >= LIT
    print(f"{'split' if split else 'no split'}: dark run {best} rows at mid-screen, "
          f"brightness above {above:.0f}, below {below:.0f}")
    return 0 if split else 1


if __name__ == "__main__":
    sys.exit(main())
