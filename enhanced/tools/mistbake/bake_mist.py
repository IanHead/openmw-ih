#!/usr/bin/env python3
"""Bake the tileable billows of the Vulkan renderer's mist (files/shaders/vulkan/mist.glsl).

    bake_mist.py <out.png> [preview.png]

R: how thick the mist is, evenly spread from 0 to 1. G: the same, finer and wispier.
B, A: slope of the thickness along +u and +v, 0.5 flat. Needs numpy and Pillow.
"""
import sys

import numpy as np
from PIL import Image

SIZE = 512


def noise(rng, x, y, period):
    """Periodic gradient noise at x, y (in tiles) with `period` cells per tile."""
    angle = rng.uniform(0, 2 * np.pi, (period, period))
    gx, gy = np.cos(angle), np.sin(angle)
    x, y = x * period, y * period
    x0, y0 = np.floor(x).astype(int), np.floor(y).astype(int)
    fx, fy = x - x0, y - y0

    def corner(i, j):
        a, b = (x0 + i) % period, (y0 + j) % period
        return gx[b, a] * (fx - i) + gy[b, a] * (fy - j)

    u = fx**3 * (fx * (fx * 6 - 15) + 10)
    v = fy**3 * (fy * (fy * 6 - 15) + 10)
    top = corner(0, 0) * (1 - u) + corner(1, 0) * u
    return (top * (1 - v) + (corner(0, 1) * (1 - u) + corner(1, 1) * u) * v) * 1.5


def even(image):
    """Replace each value by its rank, 0 to 1, eased so that the ends stay soft."""
    rank = np.empty(image.size)
    rank[np.argsort(image, axis=None)] = np.linspace(0, 1, image.size)
    return rank.reshape(image.shape)


def billows(rng, periods, warp, gain):
    axis = (np.arange(SIZE) + 0.5) / SIZE
    x, y = np.meshgrid(axis, axis)
    for period, amount in warp:
        x, y = x + amount * noise(rng, x, y, period), y + amount * noise(rng, x, y, period)
    total, amplitude = np.zeros((SIZE, SIZE)), 1.0
    for i, period in enumerate(periods):
        n = noise(rng, x, y, period)
        # Rounded heads with creases between them, over a smooth base.
        total += amplitude * (n if i == 0 else 1.6 * np.abs(n))
        amplitude *= gain
    return even(total)


def main():
    rng = np.random.default_rng(431)
    thick = billows(rng, (3, 5, 11, 23, 47), ((3, 0.035), (7, 0.008)), 0.5)
    fine = billows(rng, (5, 13, 29, 61, 101), ((4, 0.035), (9, 0.012)), 0.62)
    f = np.fft.fftfreq(SIZE)
    kernel = np.exp(-2 * (np.pi * 2.5) ** 2 * (f[:, None] ** 2 + f[None, :] ** 2))
    smooth = np.fft.ifft2(np.fft.fft2(thick) * kernel).real
    # v runs up the picture, rows down it.
    slope_u = np.roll(smooth, -1, 1) - np.roll(smooth, 1, 1)
    slope_v = -(np.roll(smooth, -1, 0) - np.roll(smooth, 1, 0))
    scale = 3 * np.sqrt((slope_u**2 + slope_v**2).mean() / 2)
    out = np.stack([thick, fine, 0.5 + 0.5 * slope_u / scale, 0.5 + 0.5 * slope_v / scale], -1)
    out = np.round(np.clip(out, 0, 1) * 255).astype(np.uint8)
    Image.fromarray(out).save(sys.argv[1], optimize=True)
    if len(sys.argv) > 2:
        Image.fromarray(np.concatenate([out[..., 0], out[..., 1], out[..., 2]], 1)).save(sys.argv[2])


main()
