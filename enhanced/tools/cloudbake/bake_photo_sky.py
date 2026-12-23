#!/usr/bin/env python3
"""Turn whole-sky photographs into the physical sky's cloud layers.

bake_photo_sky.py <directory of .hdr files> <directory of photographs> <output directory> [layer,...]

With layers named (as in LAYERS, or "storms" for the photographs), only those
are made again, in the textures already there.

Input: equirectangular Radiance HDRs from Poly Haven (CC0), named as in LAYERS,
and photographs of storm clouds named as in STORMS (see CREDITS.md).
Each picture is separated into cloud opacity and cloud light: the clear sky is
fitted as a smooth function of elevation and angle to the photo's sun, blueness
between that sky and grey gives the opacity, and the cloud's brightness is
divided by its smooth dependence on the photo's sun, leaving the light and dark
of the cloud itself. The game's sun lights it again (skyclouds.glsl).

Output: photo_sky_a.png and photo_sky_b.png, the hemisphere seen from below as
a disc: the zenith in the centre, the horizon on the inscribed circle, radius
proportional to the angle from the zenith.
  a: cumulus shade, cumulus opacity, broken shade, broken opacity
  b: overcast shade, storm shade, cirrus opacity, heavy broken cloud shade
cloud_sprites.png: single clouds seen from the side, COLUMNS x ROWS cells with
the base of each cloud at the bottom: fair-weather shade and opacity (r, g),
storm shade and opacity (b, a).
Shades are stored divided by SHADE_RANGE.

The pictures are worked on by the GPU (gpu.py; needs the Python packages wgpu,
numpy, scipy and pillow). Unpacking the files, fitting the few numbers that
describe each clear sky, and tracing the outlines of single clouds stay on the
CPU.
"""
import multiprocessing
import os
import sys
import time
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor

import numpy as np
from PIL import Image
from scipy import ndimage

from gpu import Gpu

SIZE = 3072
SHADE_RANGE = 2.2  # skyclouds.glsl CLOUD_SHADE_RANGE
GPU = None  # set by main
LUM = np.array([0.2126, 0.7152, 0.0722], np.float32)
LAYERS = {
    "cumulus": ("kloofendal_48d_partly_cloudy_puresky", "cloud"),
    "broken": ("sunflowers_puresky", "haze"),
    "overcast": ("mud_road_puresky", "overcast"),
    "storm": ("overcast_soil_puresky", "overcast"),
    "cirrus": ("furry_clouds", "cirrus"),
    "heavy": ("quarry_cloudy", "overcast"),
}
# Ground at the bottom of a picture (degrees): the sky above it is stretched
# down to the horizon.
GROUND = {"cirrus": 14.5, "heavy": 13.0}
COLUMNS, ROWS = 4, 2
CELL = (1024, 512)
# Single clouds: cell, layer, centre (turns, degrees up), size (degrees), the
# opacity that joins its parts, whether the layer keeps it. Those lifted out
# drift as sprites instead; without a cell a cloud is only removed.
CLOUDS = [
    (0, "cumulus", 0.225, 29.0, 44, 22, 0.25, False),
    (1, "cumulus", 0.401, 28.5, 38, 24, 0.25, False),
    (2, "cumulus", 0.483, 18.5, 20, 13, 0.25, False),
    (6, "cumulus", 0.547, 19.0, 20, 10, 0.25, False),
    (None, "cumulus", 0.547, 23.0, 20, 19, 0.25, False),
    (None, "cumulus", 0.631, 25.0, 36, 19, 0.25, False),
    (3, "cumulus", 0.828, 21.0, 52, 20, 0.25, False),
    (4, "cumulus", 0.980, 23.5, 20, 13, 0.25, False),
    (5, "broken", 0.250, 36.5, 34, 26, 0.35, True),
    (7, "broken", 0.881, 20.0, 34, 16, 0.45, True),
]
# Storm photographs: file, crop (fractions: left, top, right, bottom), kind.
# "cloud" is cut from its sky, "bright" also from sky darker than itself;
# "shelf" is kept whole with soft edges.
STORMS = [
    ("034", (0.0, 0.0, 1.0, 0.80), "cloud"),
    ("037", (0.0, 0.0, 1.0, 0.82), "cloud"),
    ("043", (0.0, 0.05, 1.0, 0.76), "cloud"),
    ("087", (0.0, 0.0, 1.0, 0.76), "bright"),
    ("093", (0.0, 0.10, 1.0, 0.82), "bright"),
    ("015", (0.0, 0.05, 1.0, 0.56), "shelf"),
    ("000", (0.05, 0.10, 0.95, 0.58), "shelf"),
    ("017", (0.18, 0.06, 1.0, 0.68), "shelf"),
]


def load(path):
    """The upper half of a run-length encoded Radiance picture, as RGBE."""
    data = open(path, "rb").read()
    start = data.index(b"\n\n") + 2
    end = data.index(b"\n", start)
    words = data[start:end].split()
    height, width = int(words[1]), int(words[3])
    raw = np.frombuffer(data, np.uint8)
    at = end + 1
    rows = np.empty((height // 2, 4, width), np.uint8)
    for y in range(height // 2):
        assert data[at] == 2 and data[at + 1] == 2, "expected run-length encoding"
        at += 4
        for channel in range(4):
            x = 0
            row = rows[y, channel]
            while x < width:
                count = data[at]
                at += 1
                if count > 128:
                    row[x : x + count - 128] = data[at]
                    x += count - 128
                    at += 1
                else:
                    row[x : x + count] = raw[at : at + count]
                    x += count
                    at += count
    return np.ascontiguousarray(np.moveaxis(rows, 1, 2))



def smoothstep(a, b, x):
    t = np.clip((x - a) / (b - a), 0, 1)
    return t * t * (3 - 2 * t)


def solve(X, Y, weight, damping=1e-3):
    A = (X * weight[:, None]).T @ X
    A += damping * np.trace(A) / len(A) * np.eye(len(A))
    return np.linalg.solve(A, (X * weight[:, None]).T @ Y)


def sky_basis(z, g):
    m = 1 / (np.maximum(z, 0) + 0.12)
    c = np.cos(g)
    return np.stack([np.ones_like(z), z, z * z, m, m * m, g, g * g, np.exp(-3 * g), np.exp(-12 * g), c * z, g * m], -1)


def light_basis(z, g):
    return np.stack([np.ones_like(g), g, g * g, np.exp(-3 * g), np.exp(-10 * g), z, z * z], -1)


# WGSL: the height (sine) and angle to the photograph's sun (k[0..2]) of a pixel.
DIRECTION = """
    let elevation = PI / 2.0 * (1.0 - (f32(y) + 0.5) / f32(H));
    let azimuth = (f32(x) + 0.5) / f32(W) * 2.0 * PI;
    let z = sin(elevation);
    let c = dot(vec3f(cos(elevation) * cos(azimuth), cos(elevation) * sin(azimuth), z), vec3f(k[0], k[1], k[2]));
    let g = acos(clamp(c, -1.0, 1.0));
"""


def unpack(rgbe, name):
    """The photograph's light, with the ground taken away."""
    ground = GROUND.get(name, 0)
    # Cirrus: paint over a lamp post with the sky beside it.
    post = 1 if name == "cirrus" else 0
    return GPU.run(
        f"""fn light(row: i32, column: i32) -> vec3f {{
            let word = bitcast<u32>(p[clamp(row, 0, H - 1) * W + column % W]);
            let e = word >> 24u;
            if (e == 0u) {{ return vec3f(0.0); }}
            return vec3f(vec3u(word & 255u, (word >> 8u) & 255u, (word >> 16u) & 255u)) * exp2(f32(e) - 136.0);
        }}
        fn sky(row: f32, column: i32) -> vec3f {{
            return mix(light(i32(row), column), light(i32(row) + 1, column), fract(row));
        }}
        ---
        let degrees = 90.0 * (1.0 - (f32(y) + 0.5) / f32(H));
        let above = degrees + {float(ground)} * (1.0 - smoothstep_(0.0, 45.0, degrees));
        let row = clamp((1.0 - above / 90.0) * f32(H) - 0.5, 0.0, f32(H) - 1.001);
        var value = sky(row, x);
        let half = 0.012 * f32(W);
        let off = abs(f32(x) - 0.863 * f32(W)) / half;
        if ({post} == 1 && off < 1.0 && degrees < 14.0) {{
            value = mix(value, sky(row, x + i32(2.0 * half)), min(cos(off * PI) + 1.0, 1.0));
        }}
        out[3 * i] = value.x; out[3 * i + 1] = value.y; out[3 * i + 2] = value.z;""",
        {"p": GPU.upload(rgbe)},
        rgbe.shape[:2],
        [("out", 3)],
    )


def sparse(picture, step=4):
    """Every step-th pixel both ways, to measure and fit."""
    n = picture.channels
    small = GPU.run(
        f"for (var c = 0; c < {n}; c++) {{ out[{n} * i + c] = p[{n} * (y * {step} * p_w + x * {step}) + c]; }}",
        {"p": picture},
        (picture.height // step, picture.width // step),
        [("out", n)],
    )
    return GPU.read(small)


def separate(picture, kind):
    """(shade, opacity) in the picture's own layout, on the GPU."""
    height, width = size = picture.height, picture.width
    scale = width / 2048
    radius = max(1, int(2 * scale))
    luminance = GPU.run(
        "out[i] = dot(vec3f(p[3 * i], p[3 * i + 1], p[3 * i + 2]), vec3f(0.2126, 0.7152, 0.0722));", {"p": picture}, size
    )
    capped = GPU.run("out[i] = min(p[i], 1000.0);", {"p": luminance}, size)
    bright = GPU.read(GPU.shrink(GPU.soften(capped, 2 * radius), 4))
    y, x = np.unravel_index(bright.argmax(), bright.shape)
    elevation = np.pi / 2 * (1 - (y + 0.5) / bright.shape[0])
    azimuth = (x + 0.5) / bright.shape[1] * 2 * np.pi
    sun = [np.cos(elevation) * np.cos(azimuth), np.cos(elevation) * np.sin(azimuth), np.sin(elevation)]
    # Where the sparse pixels look.
    step = 4
    e = np.pi / 2 * (1 - (np.arange(height // step) * step + 0.5) / height)[:, None]
    a = ((np.arange(width // step) * step + 0.5) / width * 2 * np.pi)[None]
    z = np.broadcast_to(np.sin(e), (height // step, width // step))
    g = np.arccos(np.clip(np.cos(e) * np.cos(a) * sun[0] + np.cos(e) * np.sin(a) * sun[1] + z * sun[2], -1, 1))
    if kind == "overcast":
        opacity = GPU.run("out[i] = 1.0;", {}, size)
        light = luminance
    else:
        few = sparse(picture, step)
        blueness = few[..., 2] / np.maximum(few[..., 0], 1e-5)
        band = np.minimum((z * 12).astype(int), 11)
        clear = np.zeros(z.shape, bool)
        floor = 0.55 * np.quantile(blueness, 0.97)
        for n in range(12):
            inside = band == n
            clear |= inside & (blueness > max(0.8 * np.quantile(blueness[inside], 0.985), floor, 1.45))
        clear &= g > 0.08
        X = sky_basis(z[clear], g[clear]).astype(np.float64)
        Y = np.log(np.maximum(few[clear], 1e-5)).astype(np.float64)
        weight = np.ones(len(X))
        for _ in range(6):
            C = solve(X, Y, weight)
            weight = 1 / (1 + (np.abs(Y - X @ C).max(1) / 0.08) ** 2)
        # The clear sky behind the clouds, as sky_basis.
        behind = (
            DIRECTION
            + """
            let m = 1.0 / (max(z, 0.0) + 0.12);
            let terms = array<f32, 11>(1.0, z, z * z, m, m * m, g, g * g, exp(-3.0 * g), exp(-12.0 * g), cos(g) * z, g * m);
            var sum = vec3f(0.0);
            for (var n = 0; n < 11; n++) { sum += terms[n] * vec3f(k[3 + 3 * n], k[4 + 3 * n], k[5 + 3 * n]); }
            let sky = exp(sum);
            """
        )
        constants = [*sun, *C.ravel()]
        if kind == "cirrus":
            # An additive veil over the picture's lower envelope.
            ratio = GPU.run(
                behind + "out[i] = p[i] / dot(sky, vec3f(0.2126, 0.7152, 0.0722));", {"p": luminance}, size, constants=constants
            )
            wide = GPU.soften(ratio, 40 * scale)
            low = GPU.run("out[i] = min(p[i], q[i]);", {"p": ratio, "q": wide}, size)
            envelope = GPU.soften(low, 50 * scale)
            veil = GPU.run("out[i] = max(p[i] / max(q[i] * 0.95, 1e-3) - 1.0, 0.0);", {"p": ratio, "q": envelope}, size)
            full = np.quantile(sparse(veil, step)[(np.degrees(e) > 15) & (g > 0.3)], 0.985)
            # (Not the sun of the photograph.)
            opacity = GPU.run(
                DIRECTION + "out[i] = clamp(p[i] / k[3], 0.0, 1.0) * smoothstep_(0.12, 0.35, g);",
                {"p": veil},
                size,
                constants=[*sun, full],
            )
            return GPU.run("out[i] = 1.0;", {}, size), opacity
        # Clouds in hazy air have no clear edge to find: fade in proportion.
        clearness = "min(t * 1.08, 1.0)" if kind == "haze" else "smoothstep_(0.05, 0.92, t)"
        # A first guess: how grey it is. It finds the clouds, but bright cloud
        # outshines the blue behind it long before it hides it.
        parts = GPU.run(
            behind
            + f"""
            let here = vec3f(p[3 * i], p[3 * i + 1], p[3 * i + 2]);
            let blue = log(max(sky.z / sky.x, 1.67)); let grey = log(1.32);
            let t = clamp((log(here.z / max(here.x, 1e-5)) - grey) / (blue - grey), 0.0, 1.0);
            clearness[i] = {clearness};
            let solid = smoothstep_(0.93, 1.0, 1.0 - t) * dot(here, vec3f(0.2126, 0.7152, 0.0722));
            red[i] = solid * here.x / max(here.x + here.z, 1e-5);
            blues[i] = solid * here.z / max(here.x + here.z, 1e-5);""",
            {"p": picture},
            size,
            ("clearness", "red", "blues"),
            constants,
        )
        # The colour of the solid cloud nearby.
        near = {}
        for n, sigma in enumerate((3, 10, 40)):
            near[f"r{n}"] = GPU.soften(parts[1], radius * sigma)
            near[f"b{n}"] = GPU.soften(parts[2], radius * sigma)
        if kind == "cloud":
            # Inside a fair-weather cloud there is no sky: its shadows are blue.
            whole = GPU.run("out[i] = 1.0 - p[i];", {"p": parts[0]}, size)
            depth = GPU.depth(GPU.soften(whole, radius / 2), 0.5, 4 * radius + 1)
            rim = GPU.run("out[i] = 1.0 - smoothstep_(k[0], k[1], d[i]);", {"d": depth}, size, constants=[radius, 4 * radius])
        else:
            rim = GPU.run("out[i] = 1.0;", {}, size)
        # Then the light is that cloud's and the sky's, added up: the share of
        # the sky follows from the two colours.
        opacity, light = GPU.run(
            behind
            + """
            let here = vec3f(p[3 * i], p[3 * i + 1], p[3 * i + 2]);
            let r = r0[i] + r1[i] * 0.02 + r2[i] * 0.0004; let b = b0[i] + b1[i] * 0.02 + b2[i] * 0.0004;
            let known = smoothstep_(1e-7, 1e-5, r + b);
            let grey = min(b / max(r, 1e-9), 0.9 * sky.z / sky.x);
            let share = clamp((here.z - grey * here.x) / max(sky.z - grey * sky.x, 1e-5), 0.0, 1.0);
            let clear = mix(guess[i], max(guess[i], share), known) * rim[i];
            opacity[i] = 1.0 - clear;
            light[i] = max(dot(here - clear * sky, vec3f(0.2126, 0.7152, 0.0722)), 0.0);""",
            {"p": picture, "guess": parts[0], "rim": rim, **near},
            size,
            ("opacity", "light"),
            constants,
        )
    # Thin edges take the light of the cloud beside them.
    weighted, square = GPU.run(
        "a[i] = light[i] * opacity[i]; b[i] = opacity[i] * opacity[i];",
        {"light": light, "opacity": opacity},
        size,
        ("a", "b"),
    )
    core = GPU.run(
        """out[i] = select((a[i] + 1e-4) / (b[i] + 1e-4), light[i] / max(opacity[i], 0.05), opacity[i] > 0.6);""",
        {"a": GPU.soften(weighted, radius), "b": GPU.soften(square, radius), "light": light, "opacity": opacity},
        size,
    )
    chosen = (sparse(opacity, step) > 0.6) & (g > 0.12)
    C = solve(
        light_basis(z[chosen], g[chosen]).astype(np.float64),
        np.log(sparse(core, step)[chosen] + 1e-4)[:, None].astype(np.float64),
        np.ones(chosen.sum()),
        1e-2,
    )
    shade = GPU.run(
        DIRECTION
        + """let base = exp(k[3] + k[4] * g + k[5] * g * g + k[6] * exp(-3.0 * g) + k[7] * exp(-10.0 * g) + k[8] * z
            + k[9] * z * z);
        out[i] = core[i] / base;""",
        {"core": core},
        size,
        constants=[*sun, *C.ravel()],
    )
    return finish(shade, opacity, kind, radius)


def finish(shade, opacity, kind, radius, wrap=True):
    """Repair the edges (on the GPU)."""
    size = opacity.height, opacity.width
    if kind == "cloud":
        # The middle of a fair-weather cloud is solid: its shadows are as blue
        # as the sky.
        depth = GPU.depth(GPU.soften(opacity, radius / 2, wrap), 0.3, 6 * radius + 1)
        opacity = GPU.run(
            "out[i] = max(p[i], smoothstep_(k[0], k[1], d[i]));",
            {"p": opacity, "d": depth},
            size,
            constants=[1.5 * radius, 6 * radius],
        )
    if kind != "overcast":
        # The colour of a thin edge is mostly sky: take its shade from the
        # cloud it belongs to.
        inside, total = GPU.run(
            "inside[i] = p[i] * smoothstep_(0.97, 0.999, s[i]); total[i] = inside[i] * shade[i];",
            {"p": opacity, "s": GPU.soften(opacity, radius * 2, wrap), "shade": shade},
            size,
            ("inside", "total"),
        )
        reach = {}
        for n, sigma in enumerate((1.5, 4, 12)):
            reach[f"t{n}"] = GPU.soften(total, radius * sigma / 1.5, wrap)
            reach[f"w{n}"] = GPU.soften(inside, radius * sigma / 1.5, wrap)
        near = GPU.run(
            """let a = 1.0 / pow(1.5, 4.0); let b = 1.0 / 256.0; let c = 1.0 / 20736.0;
            out[i] = (total[i] * 1e4 + t0[i] * a + t1[i] * b + t2[i] * c + 1e-5)
                / (inside[i] * 1e4 + w0[i] * a + w1[i] * b + w2[i] * c + 1e-5);""",
            {"total": total, "inside": inside, **reach},
            size,
        )
        # Edges come out too dark (a grey rim) or, where next to nothing is
        # left after taking the sky away, too bright. Lift and cap them only,
        # so that the cloud keeps its own detail.
        shade = GPU.run(
            """let band = 1.0 - smoothstep_(0.9, 0.9995, s[i]);
            let lifted = mix(shade[i], max(shade[i], near[i] * 0.92), band);
            out[i] = mix(lifted, min(lifted, near[i] * 1.1), 1.0 - smoothstep_(0.5, 0.95, p[i]));""",
            {"s": GPU.soften(opacity, radius * 2.5, wrap), "shade": shade, "near": near, "p": opacity},
            size,
        )
    return GPU.run(f"out[i] = clamp(p[i], 0.12, {SHADE_RANGE});", {"p": shade}, size), opacity


def blurred(image, sigma):
    return GPU.read(GPU.soften(GPU.upload(image), sigma, wrap=False))


def sample(image, y, x):
    return ndimage.map_coordinates(image, [y, x], order=1, mode="grid-wrap").astype(np.float32)


def cut(shade, opacity, turn, up, wide, high, joined):
    """One cloud of a layer, straightened, and its mask in the layer."""
    h, w = opacity.shape
    scale = w / 360
    y0 = int((90 - up - high / 2) * scale)
    rows = np.arange(max(y0, 0), min(int((90 - up + high / 2) * scale), h))
    # Near the zenith a degree of azimuth is short.
    half = int(wide / 2 * scale)
    columns = (int(turn * w) + np.arange(-half, half)) % w
    window = opacity[np.ix_(rows, columns)]
    labels, _ = ndimage.label(window > joined)
    sizes = np.bincount(labels.ravel())
    sizes[0] = 0
    inner = labels[len(rows) // 6 : -len(rows) // 6, half // 3 : -half // 3]
    centre = np.bincount(inner.ravel(), minlength=len(sizes))
    centre[0] = 0
    keep = labels == centre.argmax()
    keep = ndimage.binary_fill_holes(keep)
    grown = ndimage.binary_dilation(keep, iterations=int(0.5 * scale))
    others = (labels > 0) & ~keep
    big = np.isin(labels, np.flatnonzero(sizes > 0.02 * sizes.max()))
    grown &= ~ndimage.binary_dilation(others & big, iterations=2)
    mask = np.clip(blurred(grown.astype(np.float32), 0.12 * scale) * 1.4 - 0.2, 0, 1)
    # Clouds that run on past the window end softly.
    edge = smoothstep(0, 0.10, np.minimum(np.arange(2 * half), np.arange(2 * half)[::-1]) / (2 * half))
    rise = np.arange(len(rows)) / len(rows)
    mask *= edge[None] * smoothstep(0, 0.12, np.minimum(rise, 1 - rise))[:, None]
    layer = np.zeros((h, w), np.float32)
    layer[np.ix_(rows, columns)] = mask
    ys, xs = np.nonzero(keep & (mask > 0.3))
    top, bottom, left, right = ys.min(), ys.max(), xs.min(), xs.max()
    middle = np.radians((((columns[0] + (left + right) / 2) / w) % 1) * 360)
    base = np.radians(90 - (rows[0] + bottom) / scale)
    crest = np.radians(90 - (rows[0] + top) / scale)
    # Project onto an upright plane through the cloud.
    span = np.radians((right - left) / scale) * 1.1
    u = np.linspace(-np.tan(min(span / 2, 1.1)), np.tan(min(span / 2, 1.1)), CELL[0] * 2)
    aspect = CELL[1] / CELL[0]
    height = (u[-1] - u[0]) * aspect
    v0 = np.tan(base) - 0.04 * height
    v1 = np.tan(crest) * 1.03 + 0.04 * height
    if v1 - v0 > height:  # Tall clouds set the scale.
        u *= (v1 - v0) / height
        height = v1 - v0
    v = np.linspace(v0 + height, v0, CELL[1] * 2)
    U, V = np.meshgrid(u, v)
    azimuth = middle + np.arctan(U)
    elevation = np.arctan2(V, np.sqrt(1 + U * U))
    y = np.clip((1 - elevation / (np.pi / 2)) * h - 0.5, 0, h - 1)
    x = azimuth / (2 * np.pi) * w - 0.5
    inside = (elevation > 0.01).astype(np.float32)
    return sample(shade, y, x), sample(opacity * layer, y, x) * inside, layer


def halve(image):
    h, w = image.shape
    return image.reshape(h // 2, 2, w // 2, 2).mean((1, 3))


def storm(path, crop, kind):
    """A photograph of one storm cloud: (shade, opacity) in a cell."""
    picture = Image.open(path).convert("RGB")
    w, h = picture.size
    picture = picture.crop((int(crop[0] * w), int(crop[1] * h), int(crop[2] * w), int(crop[3] * h)))
    w, h = picture.size
    if w > 2400:
        picture = picture.resize((2400, h * 2400 // w), Image.LANCZOS)
    srgb = np.asarray(picture).astype(np.float32) / 255
    linear = np.where(srgb < 0.04045, srgb / 12.92, ((srgb + 0.055) / 1.055) ** 2.4).astype(np.float32)
    h, w, _ = linear.shape
    luminance = linear @ LUM
    if kind != "shelf":
        y, x = np.meshgrid(np.linspace(0, 1, h, dtype=np.float32), np.linspace(-1, 1, w, dtype=np.float32), indexing="ij")
        blueness = (linear[..., 2] + 0.002) / (linear[..., 0] + 0.002)
        floor = max(np.quantile(blueness, 0.97) * 0.62, 1.7)
        at = np.flatnonzero(blueness > floor)
        at = at[:: max(1, len(at) // 60000)]
        basis = lambda y, x: np.stack([np.ones_like(y), y, y * y, x, x * x, x * y], -1)
        C = solve(
            basis(y.ravel()[at], x.ravel()[at]).astype(np.float64),
            np.log(np.maximum(linear.reshape(-1, 3)[at], 1e-3)).astype(np.float64),
            np.ones(len(at)),
            1e-2,
        )
        sky = np.exp(basis(y, x) @ C).astype(np.float32)
        grey = np.log(1.45)
        blue = np.log(np.maximum((sky[..., 2] + 0.002) / (sky[..., 0] + 0.002), 1.8))
        t = np.clip((np.log(blueness) - grey) / (blue - grey), 0, 1)
        opacity = 1 - smoothstep(0.05, 0.65, t)
        # Darker than the sky behind it: cloud or its rain, whatever its colour.
        dark = 1 - smoothstep(0.55, 0.85, luminance / (sky @ LUM))
        opacity = np.maximum(opacity, dark * (1 - smoothstep(0.35, 0.6, t)))
        light = np.maximum((linear - (1 - opacity)[..., None] * sky) @ LUM, 0)
        body = np.quantile(light[opacity > 0.9], 0.7)
        # Inside a storm cloud nothing is thin: its shadows are as blue as the sky.
        solid = ndimage.binary_closing(ndimage.binary_opening(opacity > 0.45), iterations=3)
        inner = smoothstep(0.55, 0.98, blurred(ndimage.binary_fill_holes(solid).astype(np.float32), 4.5))
        full = np.minimum(opacity, np.clip(light / body * 1.6 / 1.05, 0, 1)) * (1 - inner) + inner
        repaired = finish(GPU.upload(light / np.maximum(opacity, 0.1) / body), GPU.upload(full), "storm", 3, wrap=False)
        shade, opacity = map(GPU.read, repaired)
        if kind == "bright":
            opacity = opacity * smoothstep(0.32, 0.5, blurred(luminance / body, 2))
        labels, _ = ndimage.label(opacity > 0.3)
        sizes = np.bincount(labels.ravel())
        sizes[0] = 0
        keep = ndimage.binary_dilation(np.isin(labels, np.flatnonzero(sizes > 0.02 * h * w)), iterations=12)
        opacity = opacity * blurred(keep.astype(np.float32), 4)
        # Trim the outline, where a dark line of mixed sky and cloud remains.
        # (A frame of cloud: the picture's own border is no outline.)
        framed = GPU.upload(np.pad((opacity > 0.5).astype(np.float32), 48, mode="edge"))
        # Whiskers go with it: they are thinner than the blur is wide.
        whole = GPU.soften(framed, 9, wrap=False)
        depth = GPU.read(GPU.depth(whole, 0.6, 24))[48:-48, 48:-48]
        opacity = opacity * smoothstep(4, 20, depth)
        # A cloud taller than its picture fades out upwards.
        soft = (0.20, 0.45 if opacity[: h // 50].mean() > 0.05 else 0.02, 0.18)
    else:
        shade = np.clip(luminance / np.quantile(luminance, 0.7), 0.12, SHADE_RANGE)
        # Around the shelf the bright sky is not part of it.
        y, x = np.meshgrid(np.linspace(-1, 1, h), np.linspace(-1, 1, w), indexing="ij")
        outside = smoothstep(0.35, 0.85, np.hypot(x, y * 1.05))
        bright = smoothstep(0.75, 1.25, blurred(shade, w / 200))
        opacity = (1 - outside * bright).astype(np.float32)
        soft = (0.22, 0.30, 0.22)
    # Bases dissolve into rain and haze; sides and top end softly.
    down = np.linspace(0, 1, h)[:, None]
    along = np.linspace(0, 1, w)[None]
    wobble = blurred(np.random.default_rng(7).standard_normal((h, w), np.float32), w / 40)
    wobble = (wobble / wobble.std() * 0.05).astype(np.float32)
    opacity = opacity * smoothstep(0, soft[0], np.minimum(along, 1 - along) + wobble * (along * (1 - along) * 4))
    opacity = opacity * smoothstep(0, soft[1], down + wobble * np.minimum(down * 5, 1)) * smoothstep(0, soft[2], 1 - down + wobble * (1 - down))
    # Into the cell, standing on its base.
    size = (CELL[0], CELL[1])
    scale = min(size[0] / w, size[1] / h)
    new = (max(1, int(w * scale)), max(1, int(h * scale)))
    left = (size[0] - new[0]) // 2
    out = []
    for image, fill in ((shade, 1.0), (opacity, 0.0)):
        cell = np.full((size[1], size[0]), fill, np.float32)
        small = np.asarray(Image.fromarray(image.astype(np.float32)).resize(new, Image.LANCZOS))
        cell[size[1] - new[1] :, left : left + new[0]] = small
        out.append(cell)
    return np.clip(out[0], 0.12, SHADE_RANGE), np.clip(out[1], 0, 1)


def disc(picture, factor=1.0):
    """The hemisphere seen from below, in bytes; four samples a pixel."""
    return GPU.run(
        f"""fn at(u: f32, v: f32) -> f32 {{
            // Beyond the horizon circle: the horizon, for the filter's sake.
            let row = clamp(min(length(vec2f(u, v)), 1.0) * f32(p_h) - 0.5, 0.0, f32(p_h) - 1.001);
            let column = fract(atan2(v, u) / (2.0 * PI) + 1.0) * f32(p_w) - 0.5;
            let r = i32(row) * p_w; let f = vec2f(fract(column), fract(row));
            let a = (i32(floor(column)) + p_w) % p_w; let b = (a + 1) % p_w;
            return mix(mix(p[r + a], p[r + b], f.x), mix(p[r + p_w + a], p[r + p_w + b], f.x), f.y);
        }}
        ---
        var sum = 0.0;
        for (var n = 0; n < 4; n++) {{
            sum += at((f32(2 * x + (n & 1)) + 0.5) / f32(W) - 1.0, (f32(2 * y + (n >> 1)) + 0.5) / f32(H) - 1.0);
        }}
        out[i] = sum * 0.25 * {factor};""",
        {"p": picture},
        (SIZE, SIZE),
    )


# Where each result goes: texture, channel.
PLACES = {
    "cumulus": (("a", 0), ("a", 1)),
    "broken": (("a", 2), ("a", 3)),
    "overcast": (("b", 0), None),
    "storm": (("b", 1), None),
    "cirrus": (None, ("b", 2)),
    "heavy": (("b", 3), None),
}


def bake_layer(rgbe, name):
    """A layer's maps and the sprites cut from it, ready to store."""
    shade, opacity = separate(unpack(rgbe, name), LAYERS[name][1])
    sprites = []
    if any(layer == name for _, layer, *_ in CLOUDS):
        shades, opacities = GPU.read(shade), GPU.read(opacity)
        removed = np.ones_like(opacities)
        # A sprite brings no haze of its own.
        own = smoothstep(0.2, 0.85, opacities) if name == "broken" else opacities
        for index, layer, turn, up, wide, high, joined, stays in CLOUDS:
            if layer != name:
                continue
            cloud_shade, cloud, mask = cut(shades, own, turn, up, wide, high, joined)
            if index is not None:
                sprites.append((index, 0, halve(cloud_shade), halve(cloud)))
            if not stays:
                removed = np.minimum(removed, 1 - mask)
        opacity = GPU.upload(opacities * removed)
    return name, GPU.read(disc(shade, 1 / SHADE_RANGE)), GPU.read(disc(opacity)), sprites


def bake_storm(photographs, index):
    name, crop, kind = STORMS[index]
    return index, 2, *storm(f"{photographs}/{name}.img", crop, kind)


def main():
    global GPU
    GPU = Gpu()
    print("baking on", GPU.name)
    started = time.time()
    source, photographs, target = sys.argv[1:4]
    wanted = sys.argv[4].split(",") if len(sys.argv) > 4 else [*LAYERS, "storms"]
    files = {name: f"{target}/{file}.png" for name, file in FILES.items()}
    sizes = {"a": (SIZE, SIZE), "b": (SIZE, SIZE), "sprites": (COLUMNS * CELL[0], ROWS * CELL[1])}
    if len(sys.argv) > 4:
        images = {name: np.array(Image.open(file)) for name, file in files.items()}
    else:
        images = {name: np.zeros((*size[::-1], 4), np.uint8) for name, size in sizes.items()}
        images["sprites"][..., (0, 2)] = to_bytes(1 / SHADE_RANGE)

    def place(index, first, shade, opacity):
        row, column = divmod(index, COLUMNS)
        # An empty border keeps neighbours apart in the smaller mip levels.
        border = np.zeros(CELL[::-1], np.float32)
        border[8:-8, 8:-8] = 1
        part = images["sprites"][row * CELL[1] : (row + 1) * CELL[1], column * CELL[0] : (column + 1) * CELL[0]]
        part[..., first] = to_bytes(shade / SHADE_RANGE)
        part[..., first + 1] = to_bytes(opacity * ndimage.uniform_filter(border, 9))

    layers = [name for name in wanted if name in LAYERS]
    with ProcessPoolExecutor(min(6, os.cpu_count() or 1), multiprocessing.get_context("spawn")) as pool:
        pictures = pool.map(load, [f"{source}/{LAYERS[name][0]}.hdr" for name in layers])
        for name, rgbe in zip(layers, pictures):
            name, shade, opacity, sprites = bake_layer(rgbe, name)
            for result, spot in zip((shade, opacity), PLACES[name]):
                if spot:
                    images[spot[0]][..., spot[1]] = to_bytes(result)
            for sprite in sprites:
                place(*sprite)
            print(f"{name}: cover {opacity.mean():.2f}, {time.time() - started:.1f} s", flush=True)
    if "storms" in wanted:
        for index in range(len(STORMS)):
            place(*bake_storm(photographs, index))
        print(f"storms: {time.time() - started:.1f} s", flush=True)
    with ThreadPoolExecutor() as pool:
        for name, image in images.items():
            pool.submit(Image.fromarray(image, "RGBA").save, files[name])
    print(f"saved: {time.time() - started:.1f} s")


FILES = {"a": "photo_sky_a", "b": "photo_sky_b", "sprites": "cloud_sprites"}


def to_bytes(image):
    return (np.clip(image, 0, 1) * 255 + 0.5).astype(np.uint8)


if __name__ == "__main__":
    main()
