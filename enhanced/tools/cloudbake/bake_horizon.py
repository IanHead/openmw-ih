#!/usr/bin/env python3
"""Offline baker for the physical sky's horizon cloud band (skyclouds.glsl).

Renders a 360 degree panorama of distant clouds seen from the ground, for
elevations a little below the horizon up to the top of the band, with a
small volumetric ray marcher. Formations are parameter sets (FORMATIONS);
a bake is deterministic for a formation and seed, so strips can be re-baked
at higher quality later.

The clouds live on a grid in cylindrical coordinates around the viewer
(azimuth, distance, height). That makes the panorama seamless (it is a real
circle of world space) and makes the lighting cheap: the band is lit at run
time from six baked directions in each column's own frame ("6-way
lightmaps"): sideways along increasing / decreasing azimuth (+t, -t), from
above / below (+z, -z), from the viewer's side / from behind the cloud
(front, back). Transmittance towards five of them is a cumulative sum along a
grid axis.

Output, two RGBA PNGs of width x height (column 0 at azimuth 0, the +x axis
of the cloud mesh frame, azimuth increasing with the column; row 0 at the top
of the band):
  <name>_a.png  R +t, G -t, B +z (light from above), A -z (light from below)
  <name>_b.png  R front (light from the viewer's side), G back,
                B opacity, A sky visibility (ambient)
Light values are the light reaching the visible part of the cloud along each
direction (multiple scattering approximated as in skyclouds.glsl), averaged
over the cloud the view ray passes, not premultiplied by opacity.

Usage: bake_horizon.py <formation> <output dir> [--width W] [--height H]
       [--seed N] [--preview]
"""

import argparse
import math
import sys
from pathlib import Path

import numpy as np
from PIL import Image

EARTH_RADIUS = 6371.0  # km, as skyclouds.glsl

# Formations. Heights in km above the viewer, distances in km.
#   coverage: share of the sky with cloud; scale: km per coverage noise cell
#   base, thickness: cloud base and tallest cloud; extinction: per km
#   billow: km per Worley cell of the large billows; erosion: how deep they
#     cut; detail: km per cell of the small billows; fray: how deep those cut
#   heap: exponent turning coverage into height (low = tall towers)
#   shear: km of sideways drift per km of height (leaning towers)
#   profile: height profile (see height_profile); anvil: anvil spread (0 none)
#   tall: lowest share of the full height a cloud reaches; turret: how deep
#     the turrets of large clouds dip; dome: how much only the core of a
#     cloud reaches its top (1 domes, low: straight-sided towers)
#   smooth_top: 1 takes cloud heights from a smoother coverage (broad storm
#     cells rather than spires on every small peak)
#   near: km where the formation starts (tall towers further out, so they fit
#     under the top of the band)
FORMATIONS = {
    "cumulus": dict(coverage=0.5, scale=6.0, base=1.4, thickness=3.0, extinction=22.0,
        billow=1.0, erosion=0.6, detail=0.3, fray=0.35, heap=0.7, shear=0.08, profile="cumulus", anvil=0.0, tall=0.45, turret=0.45, dome=1.0),
    "stratocumulus": dict(coverage=0.62, scale=4.0, base=1.0, thickness=0.9, extinction=16.0,
        billow=0.9, erosion=0.5, detail=0.28, fray=0.3, heap=1.2, shear=0.3, profile="stratus", anvil=0.0, tall=0.5, turret=0.3, dome=1.0),
    "cumulonimbus": dict(coverage=0.4, scale=13.0, base=1.0, thickness=8.0, extinction=26.0,
        billow=2.2, erosion=0.55, detail=0.55, fray=0.35, heap=0.5, shear=0.35, profile="tower", anvil=0.0, tall=0.8, turret=0.08, dome=0.85, near=32.0, smooth_top=1.0),
    "overcast": dict(coverage=0.9, scale=6.0, base=0.8, thickness=1.3, extinction=12.0,
        billow=1.5, erosion=0.35, detail=0.45, fray=0.25, heap=1.5, shear=0.2, profile="stratus", anvil=0.0, tall=0.6, turret=0.25, dome=1.0),
}

WORLEY_CELLS = 8  # feature cells per period of the Worley texture
WORLEY_RES = 64  # samples per period


def worley_texture(seed):
    """Periodic 3D Worley noise, inverted (1 at feature points): billows."""
    n, cells = WORLEY_RES, WORLEY_CELLS
    g = (np.arange(n) + 0.5) / n * cells
    X, Y, Z = np.meshgrid(g, g, g, indexing="ij")
    ix, iy, iz = np.floor(X).astype(np.int64), np.floor(Y).astype(np.int64), np.floor(Z).astype(np.int64)
    best = np.full(X.shape, 9.0, np.float32)
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1):
            for dz in (-1, 0, 1):
                cx, cy, cz = ix + dx, iy + dy, iz + dz
                # Wrap the cell index so the texture tiles.
                wx, wy, wz = cx % cells, cy % cells, cz % cells
                px = cx + hash3(wx, wy, wz, seed)
                py = cy + hash3(wx, wy, wz, seed + 1)
                pz = cz + hash3(wx, wy, wz, seed + 2)
                d = np.sqrt((X - px) ** 2 + (Y - py) ** 2 + (Z - pz) ** 2)
                best = np.minimum(best, d)
    return np.clip(1.0 - best, 0.0, 1.0).astype(np.float32)


def sample_periodic(tex, x, y, z):
    """Trilinear sample of a periodic cube; coordinates in periods."""
    n = tex.shape[0]
    u, v, w = (x % 1.0) * n - 0.5, (y % 1.0) * n - 0.5, (z % 1.0) * n - 0.5
    i0, j0, k0 = np.floor(u).astype(np.int64), np.floor(v).astype(np.int64), np.floor(w).astype(np.int64)
    fu, fv, fw = (u - i0).astype(np.float32), (v - j0).astype(np.float32), (w - k0).astype(np.float32)
    out = 0.0
    for di in (0, 1):
        a = fu if di else 1 - fu
        for dj in (0, 1):
            b = fv if dj else 1 - fv
            for dk in (0, 1):
                c = fw if dk else 1 - fw
                out = out + a * b * c * tex[(i0 + di) % n, (j0 + dj) % n, (k0 + dk) % n]
    return out


def worley_fbm(tex, x, y, z):
    """Three octaves of the billows; x, y, z in Worley cells."""
    s = 1.0 / WORLEY_CELLS
    return 0.625 * sample_periodic(tex, x * s, y * s, z * s) + 0.25 * sample_periodic(tex, x * 2 * s + 0.3,
        y * 2 * s, z * 2 * s) + 0.125 * sample_periodic(tex, x * 4 * s, y * 4 * s + 0.6, z * 4 * s)


def remap(v, lo, hi):
    return np.clip((v - lo) / np.maximum(hi - lo, 1e-4), 0.0, 1.0)


def height_profile(kind, h):
    """Share of the column's coverage that is cloud at height fraction h (0 base, 1 top)."""
    base = smoothstep(0.0, 0.06, h)
    if kind == "stratus":
        # Flat sheet with a soft, rolling top.
        return base * (1.0 - smoothstep(0.55, 1.0, h))
    if kind == "tower":
        # Narrows with height; the anvil adds its own spread near the top.
        return base * (1.0 - 0.45 * smoothstep(0.2, 0.8, h)) * (1.0 - smoothstep(0.85, 1.0, h))
    # Cumulus: full low down, rounded towards the top.
    return base * (1.0 - smoothstep(0.35, 1.0, h) ** 1.5)

# The band: elevations (degrees) and distances (km) it covers. Nearer and
# higher clouds are the deck's.
ELEVATION_MIN = -1.0
ELEVATION_MAX = 20.0
DISTANCE_MIN = 18.0
DISTANCE_MAX = 90.0
GRID_HEIGHT_TOP = 9.0
TANGENT_WINDOW = 8.0  # km: how far sideways light is attenuated


def hash3(ix, iy, iz, seed):
    """Uniform [0, 1) per integer lattice point."""
    h = (ix.astype(np.uint32) * np.uint32(0x8DA6B343)) ^ (iy.astype(np.uint32) * np.uint32(0xD8163841)) \
        ^ (iz.astype(np.uint32) * np.uint32(0xCB1AB31F)) ^ np.uint32(seed * 0x9E3779B9 & 0xFFFFFFFF)
    h ^= h >> np.uint32(13)
    h *= np.uint32(0x5BD1E995)
    h ^= h >> np.uint32(15)
    return (h & np.uint32(0xFFFFFF)).astype(np.float32) / np.float32(0x1000000)


def value_noise3(x, y, z, seed):
    ix, iy, iz = np.floor(x), np.floor(y), np.floor(z)
    fx, fy, fz = x - ix, y - iy, z - iz
    ix, iy, iz = ix.astype(np.int64), iy.astype(np.int64), iz.astype(np.int64)
    ux, uy, uz = fx * fx * (3 - 2 * fx), fy * fy * (3 - 2 * fy), fz * fz * (3 - 2 * fz)
    out = 0.0
    for dz in (0, 1):
        wz = uz if dz else 1 - uz
        for dy in (0, 1):
            wy = uy if dy else 1 - uy
            for dx in (0, 1):
                wx = ux if dx else 1 - ux
                out = out + wx * wy * wz * hash3(ix + dx, iy + dy, iz + dz, seed)
    return out


def fbm3(x, y, z, octaves, seed):
    total, amplitude, norm = 0.0, 0.5, 0.0
    for i in range(octaves):
        total = total + amplitude * value_noise3(x, y, z, seed + 17 * i)
        norm += amplitude
        x, y, z = x * 2.03 + 3.1, y * 2.03 - 1.7, z * 2.03 + 0.9
        amplitude *= 0.5
    return total / norm


def smoothstep(e0, e1, x):
    # Edges may coincide (an anvil over a column with no tower): a step.
    span = np.asarray(e1 - e0, dtype=np.float32)
    span = np.where(np.abs(span) < 1e-6, np.where(span < 0, -1e-6, 1e-6), span)
    t = np.clip((x - e0) / span, 0.0, 1.0)
    return t * t * (3 - 2 * t)


def density_grid(f, theta, r, z, seed):
    """Cloud density (0..1) on the (azimuth, distance, height) grid."""
    T, R = np.meshgrid(theta, r, indexing="ij")
    x, y = R * np.cos(T), R * np.sin(T)
    zero = np.zeros_like(x)
    billows = worley_texture(seed + 401)
    detail = worley_texture(seed + 409)
    start = f.get("near", DISTANCE_MIN)
    near = smoothstep(start, start + 8.0, R)
    # Grid spacing here (km): noise finer than about twice this aliases into
    # stripes along the columns and rings, so it fades out.
    spacing = np.maximum(R * (theta[1] - theta[0] if len(theta) > 1 else 0.0), r[1] - r[0])
    def column(above):
        """Coverage and cloud top of each column at a height above the base,
        along the wind-sheared column; cx, cy are the coverage coordinates."""
        # Wind shear: higher parts drift downwind (+x), so towers lean.
        xs = x - f["shear"] * above
        # A light domain warp keeps the patches from being round blobs.
        warp = fbm3(xs / (f["scale"] * 0.7), y / (f["scale"] * 0.7), zero + 9.0, 2, seed + 51) - 0.5
        cx, cy = (xs + warp * f["scale"] * 0.8) / f["scale"], (y - warp * f["scale"] * 0.5) / f["scale"]
        c = fbm3(cx, cy, zero, 4, seed)
        # A wide ramp: cloud cores are deep, their edges shallow.
        cover = smoothstep(1.0 - f["coverage"] - 0.05, 1.0 - f["coverage"] + 0.3, c)
        # A few tall towers among many small clouds: broad height variation.
        variation = f["tall"] + (1.0 - f["tall"]) * smoothstep(0.3, 0.75, fbm3(cx * 0.6, cy * 0.6, zero + 5.0, 3, seed + 101))
        # Turrets: large clouds are clusters of separate towers, not loaves.
        turrets = 1.0 - f["turret"] + f["turret"] * smoothstep(0.3, 0.7, fbm3(xs / 1.6, y / 1.6, zero + 17.0, 2, seed + 131))
        height_cover = cover
        if f.get("smooth_top", 0.0) > 0.0:
            smooth = smoothstep(1.0 - f["coverage"] - 0.05, 1.0 - f["coverage"] + 0.3, fbm3(cx, cy, zero, 2, seed))
            height_cover = cover + (smooth - cover) * f["smooth_top"]
        top = f["thickness"] * np.power(height_cover, f["heap"]) * variation * turrets
        return xs, cx, cy, cover, top

    anvil_top = None
    if f["anvil"] > 0.0:
        # The anvil spreads from the real tops of the towers that reach anvil
        # height: their top map at that height, widened a few cells (km
        # wide). Gating it on a guessed height left flat shelves on stalks.
        _, acx, acy, _, top_at = column(f["thickness"] * 0.8)
        # Spread the tallest top far and nearly flat, so a storm's anvil is one
        # sheet at one height (a short, decaying spread stacked it in terraces).
        dilated = top_at.copy()
        for _ in range(3):
            grown = dilated.copy()
            for dt in (-3, -2, -1, 1, 2, 3):
                grown = np.maximum(grown, np.roll(dilated, dt, axis=0) * 0.995)
            for dr_ in (-2, -1, 1, 2):
                shifted = np.roll(dilated, dr_, axis=1)
                if dr_ > 0:
                    shifted[:, :dr_] = 0.0
                else:
                    shifted[:, dr_:] = 0.0
                grown = np.maximum(grown, shifted * 0.995)
            dilated = grown
        wide = smoothstep(0.3, 0.6, fbm3(acx * 0.45, acy * 0.45, zero + 13.0, 3, seed + 7))
        anvil_top = (dilated, wide)

    out = np.empty((len(theta), len(r), len(z)), np.float32)
    for k, zk in enumerate(z):
        above = zk - f["base"]
        if above < 0.0 or above > f["thickness"] * 1.05:
            out[:, :, k] = 0.0
            continue
        xs, cx, cy, cover, top = column(above)
        # Only the core of a cloud reaches up the height profile, so clouds
        # narrow into domes as they rise instead of standing as walls.
        profile = height_profile(f["profile"], above / np.maximum(top, 0.05))
        shape = remap(cover, (1.0 - profile) * f["dome"], 1.0) * profile
        if anvil_top is not None:
            # A flat, thinner sheet over the top 20% of the towers' reach,
            # only where a tower climbs to anvil height (about half the formation).
            reach, wide = anvil_top
            band = smoothstep(reach * 0.8, reach * 0.88, above) * (1.0 - smoothstep(reach * 0.96, reach * 1.03, above))
            # (Storm tops reach at most ~0.8 of the formation; 2-3% of columns pass 0.6.)
            tall_enough = smoothstep(0.45, 0.6, reach / f["thickness"])
            anvil = f["anvil"] * tall_enough * (0.7 + 0.3 * wide) * band
            shape = np.maximum(shape, anvil)
        else:
            anvil = 0.0
        shape *= near
        # Large billows cut the shape, most where it is thin (its edges)...
        b = worley_fbm(billows, xs / f["billow"], y / f["billow"], np.full_like(x, zk / f["billow"]))
        resolved = 1.0 - smoothstep(0.25, 0.5, spacing / f["billow"])
        # (Billows cut the anvil's flat sheet less: it is smoother.)
        shape = remap(shape, (1.0 - b) * f["erosion"] * resolved * (1.0 - 0.4 * anvil), 1.0)
        # ...then small billows fray what is left: cauliflower edges.
        d = worley_fbm(detail, xs / f["detail"], y / f["detail"], np.full_like(x, zk / f["detail"]))
        resolved = 1.0 - smoothstep(0.25, 0.5, spacing / f["detail"])
        out[:, :, k] = remap(shape, (1.0 - d) * f["fray"] * resolved, 1.0)
    return out


def scattered(tau):
    """Light after an optical depth, with the multiple-scattering octave of skyclouds.glsl."""
    # Two weaker, longer octaves stand in for light scattered many times;
    # the deepest keeps the inside of thick towers from going black.
    return np.maximum(np.maximum(np.exp(-tau), 0.3 * np.exp(-0.25 * tau)), 0.12 * np.exp(-0.04 * tau))


def light_volumes(sigma, theta, r, z):
    """Light reaching each voxel from the six column-frame directions."""
    dr, dz, dtheta = r[1] - r[0], z[1] - z[0], theta[1] - theta[0]

    def towards_end(s, axis, step):
        # Optical depth from the voxel's centre to the far end of the axis.
        c = np.flip(np.cumsum(np.flip(s, axis), axis), axis) * step
        return c - 0.5 * s * step

    def towards_start(s, axis, step):
        return np.cumsum(s, axis) * step - 0.5 * s * step

    lights = {
        "back": towards_end(sigma, 1, dr),  # light from beyond the cloud
        "front": towards_start(sigma, 1, dr),  # light from the viewer's side
        "up": towards_end(sigma, 2, dz),  # light from above
        "down": towards_start(sigma, 2, dz),
    }
    # Sideways: a window of TANGENT_WINDOW km along the azimuth, wrapping.
    plus = np.empty_like(sigma)
    minus = np.empty_like(sigma)
    for j, rj in enumerate(r):
        step = rj * dtheta
        n = max(1, int(round(TANGENT_WINDOW / step)))
        ring = sigma[:, j, :]
        padded = np.concatenate([ring, ring[:n + 1]], 0)
        c = np.concatenate([np.zeros((1, ring.shape[1]), ring.dtype), np.cumsum(padded, 0)], 0)
        w = len(theta)
        plus[:, j, :] = (c[n + 1:n + 1 + w] - c[1:w + 1]) * step + 0.5 * ring * step
        padded = np.concatenate([ring[-(n + 1):], ring], 0)
        c = np.concatenate([np.zeros((1, ring.shape[1]), ring.dtype), np.cumsum(padded, 0)], 0)
        minus[:, j, :] = (c[n + 1:n + 1 + w] - c[1:w + 1]) * step + 0.5 * ring * step
    lights["plus_t"] = plus
    lights["minus_t"] = minus
    # Ambient: how open the voxel is to the sky above, softened.
    lights["ambient"] = 0.35 + 0.65 * np.exp(-0.05 * lights["up"])
    out = {k: (v if k == "ambient" else scattered(v)).astype(np.float32) for k, v in lights.items()}
    # Cloud bases are grey: most light reaching them has come down through
    # the cloud above. A thin base layer let sideways light straight through
    # and drew bright undersides; dim the sideways and front/back light by
    # the cloud overhead (tops keep theirs).
    overhead = (0.3 + 0.7 * np.exp(-0.08 * lights["up"])).astype(np.float32)
    for k in ("plus_t", "minus_t", "front", "back"):
        out[k] *= overhead
    return out


def render(sigma, lights, theta, r, z, height):
    """March each column's view rays outward; returns per-pixel light averages and opacity."""
    elevation = np.radians(np.linspace(ELEVATION_MAX, ELEVATION_MIN, height))
    dz = z[1] - z[0]
    # SUBSTEPS samples per grid cell along the ray, interpolated in distance
    # and height: one opaque step per cell snapped surfaces to the grid.
    substeps = 4
    samples = np.linspace(r[0], r[-1], (len(r) - 1) * substeps + 1)
    dr = samples[1] - samples[0]
    ri = (samples - r[0]) / (r[1] - r[0])
    j0 = np.minimum(np.floor(ri).astype(np.int64), len(r) - 2)
    fj = (ri - j0).astype(np.float32)[None, :]
    # Height of each ray at each distance, on a curved earth.
    ray_z = samples[None, :] * np.tan(elevation)[:, None] - samples[None, :] ** 2 / (2 * EARTH_RADIUS)
    zi = (ray_z - z[0]) / dz
    valid = ((zi >= 0) & (zi <= len(z) - 1)).astype(np.float32)
    zi = np.clip(zi, 0, len(z) - 1.001)
    k0 = np.floor(zi).astype(np.int64)
    fk = (zi - k0).astype(np.float32)
    path = (dr / np.cos(elevation)).astype(np.float32)[:, None]
    names = ["plus_t", "minus_t", "up", "down", "front", "back", "ambient"]
    out = {n: np.zeros((len(theta), height), np.float32) for n in names}
    opacity = np.zeros((len(theta), height), np.float32)
    jj = np.broadcast_to(j0[None, :], k0.shape)
    for i in range(len(theta)):

        def sample(volume):
            s = volume[i]
            near = s[jj, k0] * (1 - fk) + s[jj, k0 + 1] * fk
            far = s[jj + 1, k0] * (1 - fk) + s[jj + 1, k0 + 1] * fk
            return (near * (1 - fj) + far * fj) * valid

        a = 1.0 - np.exp(-sample(sigma) * path)  # (height, distance)
        transmit = np.cumprod(1.0 - a, axis=1)
        before = np.concatenate([np.ones((height, 1), np.float32), transmit[:, :-1]], 1)
        weight = before * a
        total = weight.sum(1)
        opacity[i] = total
        for n in names:
            out[n][i] = (weight * sample(lights[n])).sum(1) / np.maximum(total, 1e-6)
    return out, opacity


def to_png(channels, path):
    rgba = np.stack(channels, -1).transpose(1, 0, 2)  # rows = elevation
    Image.fromarray((np.clip(rgba, 0, 1) * 255 + 0.5).astype(np.uint8), "RGBA").save(path)


def preview_image(out, opacity, sector, sun_azimuth, sun_elevation):
    """The band lit by the sun over a plain sky gradient, as the run time would (no phase function)."""
    w, h = opacity.shape
    theta = (np.arange(w) + 0.5) / w * np.radians(sector)
    sun = np.array([math.cos(sun_elevation) * math.cos(sun_azimuth), math.cos(sun_elevation) * math.sin(sun_azimuth),
        math.sin(sun_elevation)])
    radial = np.stack([np.cos(theta), np.sin(theta)], -1)
    tangent = np.stack([-np.sin(theta), np.cos(theta)], -1)
    s_t = tangent @ sun[:2]
    s_r = radial @ sun[:2]  # > 0: sun beyond the cloud
    s_z = sun[2]
    light = (np.maximum(s_t, 0) ** 2)[:, None] * out["plus_t"] + (np.maximum(-s_t, 0) ** 2)[:, None] * out["minus_t"] \
        + (np.maximum(s_r, 0) ** 2)[:, None] * out["back"] + (np.maximum(-s_r, 0) ** 2)[:, None] * out["front"] \
        + max(s_z, 0) ** 2 * out["up"] + max(-s_z, 0) ** 2 * out["down"]
    sunlight = np.array([1.0, 0.86, 0.7])
    skylight = np.array([0.45, 0.55, 0.75])
    cloud = light[..., None] * sunlight * 0.9 + out["ambient"][..., None] * skylight * 0.6
    rows = np.linspace(1.0, 0.0, h)[None, :, None]
    sky = np.array([0.75, 0.82, 0.9]) * (1 - rows) + np.array([0.35, 0.5, 0.8]) * rows
    image = sky * (1 - opacity[..., None]) + np.clip(cloud, 0, 1) * opacity[..., None]
    return np.clip(image.transpose(1, 0, 2), 0, 1)


def preview(out, opacity, path, sector=360.0):
    """Low afternoon sun above, high sun below."""
    images = [preview_image(out, opacity, sector, 0.6, 0.12), preview_image(out, opacity, sector, 2.0, 0.9)]
    Image.fromarray((np.concatenate(images, 0) * 255).astype(np.uint8), "RGB").save(path)


# Atlas order: row i of horizon_band_{a,b}.png is ATLAS[i]. skyclouds.glsl
# and the frame driver's weather table index these rows.
ATLAS = ["cumulus", "stratocumulus", "cumulonimbus", "overcast"]


def bake(name, width, height, seed, sector=360.0):
    f = FORMATIONS[name]
    # A sector below 360 degrees is for quick previews only (its sideways
    # light wraps round the sector edges).
    theta = (np.arange(width) + 0.5) / width * np.radians(sector)
    nr = 256
    r = np.linspace(DISTANCE_MIN, DISTANCE_MAX, nr)
    nz = 144
    z = np.linspace(0.0, GRID_HEIGHT_TOP, nz)
    print(f"{name}: density {width}x{nr}x{nz} ...", file=sys.stderr)
    density = density_grid(f, theta, r, z, seed)
    sigma = density * np.float32(f["extinction"])
    del density
    print(f"{name}: light ...", file=sys.stderr)
    lights = light_volumes(sigma, theta, r, z)
    print(f"{name}: render ...", file=sys.stderr)
    return render(sigma, lights, theta, r, z, height)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("formation", choices=sorted(FORMATIONS) + ["atlas"],
        help="one formation, or 'atlas' for every formation in ATLAS order")
    parser.add_argument("output", type=Path)
    parser.add_argument("--width", type=int, default=1024)
    parser.add_argument("--height", type=int, default=128)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--preview", action="store_true")
    parser.add_argument("--sector", type=float, default=360.0, help="degrees; below 360 for quick previews")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    names = ATLAS if args.formation == "atlas" else [args.formation]
    a_rows, b_rows = [], []
    for name in names:
        # Each formation's result is cached, so an interrupted atlas bake
        # resumes. Delete the .npz files after changing the model.
        cache = args.output / f"horizon_{name}_{args.width}x{args.height}_s{args.seed}_{args.sector:g}.npz"
        if cache.exists():
            data = np.load(cache)
            out = {k: data[k] for k in data.files if k != "opacity"}
            opacity = data["opacity"]
        else:
            out, opacity = bake(name, args.width, args.height, args.seed, args.sector)
            np.savez(cache, opacity=opacity, **out)
        a_rows.append([out["plus_t"], out["minus_t"], out["up"], out["down"]])
        b_rows.append([out["front"], out["back"], opacity, out["ambient"]])
        if args.preview:
            preview(out, opacity, str(args.output / f"horizon_{name}_preview.png"), args.sector)
    stem = args.output / ("horizon_band" if args.formation == "atlas" else f"horizon_{args.formation}")
    # Strips stack along the elevation axis (axis 1 before to_png transposes).
    to_png([np.concatenate([row[c] for row in a_rows], 1) for c in range(4)], f"{stem}_a.png")
    to_png([np.concatenate([row[c] for row in b_rows], 1) for c in range(4)], f"{stem}_b.png")
    print(stem, file=sys.stderr)


if __name__ == "__main__":
    main()
