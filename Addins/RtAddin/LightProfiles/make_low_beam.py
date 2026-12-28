"""Writes low_beam.ies, the low beam of a car for driving on the right.

It isn't a measured lamp. The shape follows the European low beam: the light ends just below the horizon on the driver's side, so it
doesn't blind oncoming cars, and the edge rises at 15 degrees on the other side.

usage: python make_low_beam.py [file]
"""

import math
import os
import sys

# angles are in degrees. horizontal ones are to the right, vertical ones are up
PEAK_CANDELA = 20000        # the light db scales the brightest direction to its own intensity, so this only sets the precision

EDGE_ANGLE = -0.57          # where the light ends on the left. 1 cm lower per meter
EDGE_SLOPE = 15.0           # how steep the edge rises on the right
EDGE_MAX_ANGLE = 1.5        # where it stops rising
EDGE_FADE = (-0.15, 0.15)   # the light fades in between these two distances below the edge

NEAR_ANGLE = 1.5            # further down than this, the road is closer and needs less light
NEAR_FALLOFF = 1.5          # exponent, how fast it gets darker there
RAISED_WIDTH = 2.2          # the part above EDGE_ANGLE on the right gets darker over about this angle
SIDE_WIDTH = 28.0           # same to both sides
LIGHT_ABOVE = 0.015         # light above the edge, relative to the peak. real lamps have some too, it lights up signs.
                            # with more of it, pale walls get so bright that the edge is hard to see


def make_steps(start, end, step):
    return [round(start + i * step, 2) for i in range(round((end - start) / step) + 1)]


def make_angles(steps, others):
    """All of the steps, and the other angles on both sides."""
    return sorted(set(steps + others + [-angle for angle in others]))


# close together where the edge is
HORIZONTAL = make_angles(make_steps(-8, 0, 0.5) + make_steps(0, 8, 0.25), [9, 10, 12, 14, 17, 20, 25, 30, 35, 40, 50, 60, 75, 90])
VERTICAL = make_angles(make_steps(-4, 4, 0.2) + make_steps(-1, 2, 0.05), [4.5, 5, 6, 7, 8, 10, 12, 15, 20, 25, 30, 40, 50, 70, 90])


def smoothstep(start, end, x):
    t = min(max((x - start) / (end - start), 0.0), 1.0)
    return t * t * (3.0 - 2.0 * t)


def get_brightness(horizontal, vertical):
    """Relative to the peak."""
    edge = min(EDGE_ANGLE + max(horizontal, 0.0) * math.tan(math.radians(EDGE_SLOPE)), EDGE_MAX_ANGLE)
    below_edge = smoothstep(*EDGE_FADE, edge - vertical)
    near = (NEAR_ANGLE / max(-vertical, NEAR_ANGLE)) ** NEAR_FALLOFF
    raised = math.exp(-(max(vertical - EDGE_ANGLE, 0.0) / RAISED_WIDTH) ** 2)
    side = math.exp(-(horizontal / SIDE_WIDTH) ** 2)
    return max(below_edge * near * raised, LIGHT_ABOVE) * side


def get_lines():
    yield 'IESNA:LM-63-2002'
    yield '[TEST] none, this is not a measured lamp'
    yield '[MANUFAC] RtAddin'
    yield '[LUMINAIRE] low beam for driving on the right'
    yield (f'[MORE] the edge is {-EDGE_ANGLE:g} degrees below the horizon on the left, '
           f'and goes up at {EDGE_SLOPE:g} degrees on the right')
    yield 'TILT=NONE'
    # lamps, lumens (-1: only candela), multiplier, number of angles, type A, meters, width, length and height of the lamp
    yield f'1 -1 1 {len(VERTICAL)} {len(HORIZONTAL)} 3 2 0.15 0.15 0'
    # ballast factor, unused, watts
    yield '1 1 0'

    def split(texts):
        for i in range(0, len(texts), 16):
            yield ' '.join(texts[i:i + 16])

    yield from split([f'{angle:g}' for angle in VERTICAL])
    yield from split([f'{angle:g}' for angle in HORIZONTAL])
    for horizontal in HORIZONTAL:
        yield from split([f'{get_brightness(horizontal, vertical) * PEAK_CANDELA:.0f}' for vertical in VERTICAL])


if __name__ == '__main__':
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), 'low_beam.ies')
    with open(path, 'w', newline='\r\n') as file:
        file.write('\n'.join(get_lines()) + '\n')
