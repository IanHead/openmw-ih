#!/usr/bin/env python3
"""Turn the heights erode.cpp makes into the relief for distant land. See there for how to run it.

R, G: slope along +u and +v, 0.5 flat, full scale at SLOPE_RANGE standard deviations.
B: how exposed a place is, from the bottom of a gully (0) to a crest (1).
Needs numpy and Pillow.
"""
import sys

import numpy as np
from PIL import Image

SIZE = 1024
SLOPE_RANGE = 2.6


def blur(image, sigma):
    f = np.fft.fftfreq(SIZE)
    kernel = np.exp(-2 * (np.pi * sigma) ** 2 * (f[:, None] ** 2 + f[None, :] ** 2))
    return np.fft.ifft2(np.fft.fft2(image) * kernel).real


def main():
    height = np.fromfile(sys.argv[1], np.float32).reshape(SIZE, SIZE).astype(float)
    # Loose ground fills the valley floors.
    low = np.percentile(height, 12)
    height = low * np.logaddexp(0, (height / low - 1) * 3) / 3
    height = blur(height, 0.6)
    # v runs up the picture, rows down it.
    slope_u = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) / 2
    slope_v = -(np.roll(height, -1, 0) - np.roll(height, 1, 0)) / 2
    scale = SLOPE_RANGE * np.sqrt((slope_u**2 + slope_v**2).mean() / 2)
    exposed = 0
    for s in (5, 16, 50):
        band = blur(height, 0.7) - blur(height, s)
        exposed = exposed + band / band.std()
    exposed = 0.5 + exposed / (4.5 * exposed.std())
    out = np.stack([0.5 + 0.5 * slope_u / scale, 0.5 + 0.5 * slope_v / scale, exposed], -1)
    out = np.round(np.clip(out, 0, 1) * 255).astype(np.uint8)
    Image.fromarray(out).save(sys.argv[2], optimize=True)
    if len(sys.argv) > 3:
        n = np.stack([-slope_u / scale * 1.8, -slope_v / scale * 1.8, np.ones_like(height)], -1)
        n /= np.linalg.norm(n, axis=-1, keepdims=True)
        light = np.clip(n @ np.array([-0.6, 0.5, 0.62]), 0, 1)
        grey = np.tile((light * 255).astype(np.uint8), (1, 2))
        colour = np.round((n * 0.5 + 0.5) * 255).astype(np.uint8)
        Image.fromarray(np.concatenate([np.repeat(grey[..., None], 3, -1), colour], 1)).save(sys.argv[3])


main()
