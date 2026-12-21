#!/usr/bin/env python3
"""Storm cell map for the Vulkan physical sky's storm layer (skyclouds.glsl).

A tileable top-down map of thunderstorm cells. skyclouds.glsl repeats it every
STORM_TILE_KM along the cloud deck and builds the towers from it in storm
weather:
  R  tower top, as a share of the storm layer's height
  G  core density (how solid the tower is; low at its edges)
  B  anvil coverage: tall cells spread out downwind near the top
  A  unused (1)
Procedural (periodic value noise), no third-party content; deterministic for a
seed.

Usage: bake_storm_map.py <output.png> [--size N] [--seed N] [--preview P]
"""

import argparse

import numpy as np
from PIL import Image

TILE_KM = 40.0  # must match STORM_TILE_KM in skyclouds.glsl


def hash2(ix, iy, seed):
    h = (ix.astype(np.uint32) * np.uint32(0x8DA6B343)) ^ (iy.astype(np.uint32) * np.uint32(0xD8163841)) \
        ^ np.uint32(seed * 0x9E3779B9 & 0xFFFFFFFF)
    h ^= h >> np.uint32(13)
    h *= np.uint32(0x5BD1E995)
    h ^= h >> np.uint32(15)
    return (h & np.uint32(0xFFFFFF)).astype(np.float32) / np.float32(0x1000000)


def periodic_noise(u, v, period, seed):
    """Value noise on [0, 1)^2 with `period` cells, tiling exactly."""
    x, y = u * period, v * period
    ix, iy = np.floor(x).astype(np.int64), np.floor(y).astype(np.int64)
    fx, fy = x - ix, y - iy
    sx, sy = fx * fx * (3 - 2 * fx), fy * fy * (3 - 2 * fy)

    def corner(dx, dy):
        return hash2((ix + dx) % period, (iy + dy) % period, seed)

    return (corner(0, 0) * (1 - sx) + corner(1, 0) * sx) * (1 - sy) + (corner(0, 1) * (1 - sx) + corner(1, 1) * sx) * sy


def periodic_fbm(u, v, period, octaves, seed):
    total, amplitude, norm = 0.0, 0.5, 0.0
    for i in range(octaves):
        total = total + amplitude * periodic_noise(u, v, period * 2 ** i, seed + 17 * i)
        norm += amplitude
        amplitude *= 0.5
    return total / norm


def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3 - 2 * t)


def periodic_blur(field, sigma_px):
    """Gaussian blur that wraps (the map tiles)."""
    n = field.shape[0]
    k = np.fft.fftfreq(n)
    gauss = np.exp(-2 * (np.pi * sigma_px) ** 2 * (k[:, None] ** 2 + k[None, :] ** 2))
    return np.real(np.fft.ifft2(np.fft.fft2(field) * gauss))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("output")
    parser.add_argument("--size", type=int, default=1024)
    parser.add_argument("--seed", type=int, default=7)
    parser.add_argument("--preview")
    args = parser.parse_args()
    n = args.size
    g = (np.arange(n) + 0.5) / n
    u, v = np.meshgrid(g, g, indexing="xy")
    km = TILE_KM / n

    # Storm cells: a few broad cores (8 cells across the tile, ~5 km apart),
    # warped so they are not round, with smaller convective turrets on top.
    warp = periodic_fbm(u, v, 4, 2, args.seed + 3) - 0.5
    cells = periodic_fbm(u + warp * 0.08, v - warp * 0.06, 8, 4, args.seed)
    core = smoothstep(0.52, 0.78, cells)
    turrets = periodic_fbm(u, v, 32, 3, args.seed + 11)
    # Taller in the middle of a cell; turrets break up the top.
    top = np.power(core, 0.6) * (0.7 + 0.3 * smoothstep(0.35, 0.7, turrets))
    density = smoothstep(0.0, 0.6, core) * (0.75 + 0.25 * turrets)

    # Anvils: where a cell is tall, a wide sheet spread downwind (+x, the
    # deck's wind axis) and blurred into a flat fan.
    tall = smoothstep(0.55, 0.8, top)
    shift = int(round(6.0 / km))  # 6 km downwind
    spread = np.roll(periodic_blur(tall, 4.0 / km), shift, axis=1)
    spread = np.maximum(spread, periodic_blur(tall, 2.0 / km))
    anvil = smoothstep(0.08, 0.3, spread) * (0.6 + 0.4 * periodic_fbm(u, v, 16, 3, args.seed + 23))

    rgba = np.stack([top, density, anvil, np.ones_like(top)], -1)
    Image.fromarray((np.clip(rgba, 0, 1) * 255 + 0.5).astype(np.uint8), "RGBA").save(args.output)
    if args.preview:
        Image.fromarray((np.clip(rgba[..., :3], 0, 1) * 255).astype(np.uint8), "RGB").save(args.preview)
    print(f"{args.output}: {n}x{n}, {TILE_KM:g} km tile, cells cover {np.mean(core > 0.1):.0%}")


if __name__ == "__main__":
    main()
