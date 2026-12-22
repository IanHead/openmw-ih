#!/usr/bin/env python3
"""Bake the tileable caustics of the Vulkan renderer (files/shaders/vulkan/caustics.glsl).

    bake_caustics.py <out.png> [preview.png]

Sunlight sent through a wavy surface that repeats, and gathered on the bed below. Red, green
and blue are refracted a little differently. Stored: sqrt(light / RANGE), with a mean light of 1.
Prints the mean of the darker of two layers, which caustics.glsl divides by. Needs numpy, Pillow.
"""
import sys

import numpy as np
from PIL import Image

SIZE = 512
RAYS = 3072
RANGE = 9.0
DISPERSION = (0.955, 1.0, 1.05)


def main():
    rng = np.random.default_rng(77)
    axis = (np.arange(RAYS) + 0.5) / RAYS
    dx, dy, bend = (np.zeros((RAYS, RAYS)) for _ in range(3))
    for _ in range(46):
        # Whole waves per tile, in every direction; long ones are higher.
        length = 2.5 * 2 ** rng.uniform(0, 1.9)
        angle = rng.uniform(0, 2 * np.pi)
        kx, ky = np.round(length * np.cos(angle)), np.round(length * np.sin(angle))
        k = 2 * np.pi * np.hypot(kx, ky)
        if k == 0:
            continue
        phase = 2 * np.pi * (kx * axis[None, :] + ky * axis[:, None]) + rng.uniform(0, 2 * np.pi)
        height = k**-1.7 * rng.uniform(0.6, 1.4)
        slope, curve = np.cos(phase) * height, np.sin(phase) * height
        dx += slope * 2 * np.pi * kx
        dy += slope * 2 * np.pi * ky
        bend += curve * k * k
    # Deep enough for most crests to have come to a focus.
    depth = 0.95 / bend.std()
    layers = []
    for scale in DISPERSION:
        x = ((axis[None, :] - depth * scale * dx) % 1.0) * SIZE - 0.5
        y = ((axis[:, None] - depth * scale * dy) % 1.0) * SIZE - 0.5
        x0, y0 = np.floor(x).astype(int), np.floor(y).astype(int)
        fx, fy = x - x0, y - y0
        light = np.zeros(SIZE * SIZE)
        for i, wx in ((0, 1 - fx), (1, fx)):
            for j, wy in ((0, 1 - fy), (1, fy)):
                at = ((y0 + j) % SIZE) * SIZE + (x0 + i) % SIZE
                light += np.bincount(at.ravel(), (wx * wy).ravel(), SIZE * SIZE)
        light = light.reshape(SIZE, SIZE) / (RAYS / SIZE) ** 2
        # The sun is not a point.
        f = np.fft.fftfreq(SIZE)
        kernel = np.exp(-2 * (np.pi * 0.9) ** 2 * (f[:, None] ** 2 + f[None, :] ** 2))
        layers.append(np.maximum(np.fft.ifft2(np.fft.fft2(light) * kernel).real, 0))
    light = np.stack(layers, -1)
    stored = np.sqrt(np.clip(light / RANGE, 0, 1))
    Image.fromarray(np.round(stored * 255).astype(np.uint8)).save(sys.argv[1], optimize=True)
    seen = stored**2 * RANGE
    other = np.roll(np.rot90(seen), (131, 57), (0, 1))
    both = np.minimum(seen, other)
    print("mean", seen.mean(), "of two", both.mean(), "peak", light.max())
    if len(sys.argv) > 2:
        pair = np.concatenate([seen, both * 1.8], 1)
        Image.fromarray((np.clip(pair * 0.3, 0, 1) ** (1 / 2.2) * 255).astype(np.uint8)).save(sys.argv[2])


main()
