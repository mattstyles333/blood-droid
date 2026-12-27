"""Draws docs/logo.svg (banner) and docs/logo-icon.svg (square mark).

Plain shapes only: no text elements, fonts, gradients or references, so both
files render the same everywhere. Usage: python3 docs/logo/make.py
"""
from math import cos, radians, sin
from pathlib import Path

DOCS = Path(__file__).resolve().parent.parent
CARD, BORDER = '#0d1117', '#2b3545'
RED, WHITE, BLUE, INK, SLATE = '#e63946', '#eef2f7', '#3b82f6', '#f8fafc', '#64748b'

# Wordmark metrics. Every letter is a centre line drawn with the same stroke.
STROKE = 9.5
HALF = STROKE / 2
RADIUS = 11.5                      # bowl centre-line radius
ASCENDER, BASELINE = 36, 84        # outer edges of b, l, d
XTOP = BASELINE - 2 * RADIUS - STROKE
TOP, BOTTOM = ASCENDER + HALF, BASELINE - HALF
MIDDLE = BOTTOM - RADIUS           # bowl centre


def num(value):
    return f'{value:.2f}'.rstrip('0').rstrip('.')


def line(x1, y1, x2, y2):
    return f'M{num(x1)} {num(y1)}L{num(x2)} {num(y2)}'


def bowl(cx):
    r = num(RADIUS)
    left, right, y = num(cx - RADIUS), num(cx + RADIUS), num(MIDDLE)
    return f'M{left} {y}A{r} {r} 0 1 1 {right} {y}A{r} {r} 0 1 1 {left} {y}Z'


def glyph(char, x):
    """Returns (path data, outer width) for a letter whose left edge is x."""
    stem = x + HALF
    round_width = 2 * RADIUS + STROKE
    if char == 'o':
        return bowl(stem + RADIUS), round_width
    if char == 'b':
        return line(stem, TOP, stem, MIDDLE) + bowl(stem + RADIUS), round_width
    if char == 'd':
        right = stem + 2 * RADIUS
        return bowl(stem + RADIUS) + line(right, TOP, right, MIDDLE), round_width
    if char == 'l':
        return line(stem, TOP, stem, BOTTOM), STROKE
    if char == 'i':
        dot = line(stem, TOP, stem, TOP)   # a round cap draws the dot
        return dot + line(stem, XTOP + HALF, stem, BOTTOM), STROKE
    if char == 'r':
        angle = radians(50)     # where the shoulder stops
        cx = stem + RADIUS
        end_x, end_y = cx + RADIUS * sin(angle), MIDDLE - RADIUS * cos(angle)
        r = num(RADIUS)
        arm = (f'M{num(stem)} {num(MIDDLE)}A{r} {r} 0 0 1 {num(end_x)} {num(end_y)}')
        return line(stem, XTOP + HALF, stem, BOTTOM) + arm, end_x + HALF - x
    if char == '-':
        y = BASELINE - (BASELINE - XTOP) / 2
        return line(stem, y, stem + 7, y), 7 + STROKE
    raise ValueError(char)


# Space after each letter, tuned by eye: round pairs sit closer than stems.
WORD = [('b', 4.5, INK), ('l', 5.5, INK), ('o', 3, INK), ('o', 3, INK), ('d', 6, INK),
        ('-', 6, SLATE), ('d', 6.5, RED), ('r', 2.5, RED), ('o', 5, RED), ('i', 6.5, RED),
        ('d', 0, RED)]


def wordmark(x):
    """Returns the stroked paths, one per colour, and the right edge."""
    paths = {}
    for char, space, colour in WORD:
        data, width = glyph(char, x)
        paths[colour] = paths.get(colour, '') + data
        x += width + space
    body = '\n'.join(
        f'<path fill="none" stroke="{colour}" stroke-width="{num(STROKE)}" '
        f'stroke-linecap="round" stroke-linejoin="round" d="{data}"/>'
        for colour, data in paths.items())
    return body, x


# The mark, in a 128 x 128 box: a droid head on stacked layers inside a container.
MARK = f'''<rect x="15" y="15" width="98" height="98" rx="23" fill="none" stroke="{BLUE}" stroke-width="6"/>
<path fill="none" stroke="{RED}" stroke-width="6" stroke-linecap="round" d="M48 45L39 32M80 45L89 32"/>
<path fill="{RED}" d="M34 70A30 30 0 0 1 94 70Z"/>
<circle cx="51" cy="56.5" r="5" fill="{INK}"/>
<circle cx="77" cy="56.5" r="5" fill="{INK}"/>
<rect x="34" y="76" width="60" height="9" rx="4.5" fill="{WHITE}"/>
<rect x="34" y="90" width="60" height="9" rx="4.5" fill="{RED}"/>'''


def svg(name, width, height, radius, body):
    (DOCS / name).write_text(
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" '
        f'width="{width}" height="{height}" role="img" aria-label="blood-droid">\n'
        f'<rect x="1" y="1" width="{width - 2}" height="{height - 2}" rx="{radius}" '
        f'fill="{CARD}" stroke="{BORDER}" stroke-width="2"/>\n'
        f'{body}\n</svg>\n', encoding='utf-8', newline='\n')


def main():
    letters, right = wordmark(120)
    width = round(right + 19)
    emblem = f'<g transform="translate(14 12) scale(0.75)">\n{MARK}\n</g>'
    svg('logo.svg', width, 120, 22, f'{emblem}\n{letters}')
    svg('logo-icon.svg', 128, 128, 28, MARK)


if __name__ == '__main__':
    main()
