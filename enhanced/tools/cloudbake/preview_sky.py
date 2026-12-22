#!/usr/bin/env python3
"""Pictures of the physical sky's clouds without the game, drawn on the GPU.

    preview_sky.py <directory of baked textures> <output directory> [sky,...]

Runs the game's own cloud shaders (files/shaders/vulkan/skyclouds.glsl,
skyrays.glsl and vaiofog.glsl) through wgpu. Only the clear sky behind the clouds is a stand-in
for the game's atmosphere tables, and the clouds' placement repeats placeClouds
in framedriver.cpp. Needs glslangValidator, and the Python packages wgpu, numpy and pillow.
"""
import math
import pathlib
import subprocess
import sys
import tempfile
import time

import numpy as np
import wgpu
from PIL import Image

SHADERS = pathlib.Path(__file__).resolve().parents[3] / "files/shaders/vulkan"
WIDTH, HEIGHT = 1720, 720
FIELD_OF_VIEW = 85
MAX_SPRITES = 24
# Deck amounts (cumulus, broken, overcast, storm), cirrus, drifting clouds,
# towers, overcast dimming, rays, fog adjustment, cloud tint: as the weathers.
SKIES = {
    "clear": ((0, 0, 0, 0), 1.0, 0.4, 0.0, 0.0, 1.0, 0.6, (0.81, 0.89, 1.0)),
    "cumulus": ((1, 0, 0, 0), 0.7, 1.0, 0.0, 0.0, 1.0, 0.9, (0.9, 0.94, 1.0)),
    "broken": ((0, 1, 0, 0), 0.7, 1.0, 0.0, 0.0, 1.0, 0.9, (0.9, 0.94, 1.0)),
    "overcast": ((0, 0, 1, 0), 0.0, 0.0, 0.0, 0.45, 0.0, 1.15, (0.75, 0.77, 0.8)),
    "rain": ((0, 0, 0, 1), 0.0, 0.0, 0.8, 0.55, 0.25, 2.5, (0.41, 0.45, 0.5)),
    "storm": ((0, 0, 0, 1), 0.0, 0.0, 1.0, 0.75, 0.45, 2.7, (0.36, 0.38, 0.42)),
}
TIMES = {"noon": 50, "low-sun": 13, "sunset": 2, "night": -25}
VIEWS = {"towards-sun": 0.30, "away-from-sun": 2.8}
SUN_AZIMUTH = 0.6

VERTEX = """#version 450
#extension GL_GOOGLE_include_directive : require
layout(location = 0) out vec2 position;
void main() {
    position = vec2(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0);
    gl_Position = vec4(position, 0.0, 1.0);
}
"""

COMMON = """layout(set = 0, binding = 0) uniform Frame {
    vec4 forward; vec4 right; vec4 upward;
    vec4 skySun; vec4 skyMoons; vec4 skyFloor; vec4 skyExtra;
    vec4 skyClouds; vec4 skyClouds2; vec4 skyCloudMotion; vec4 skyCloudTint; vec4 skyCloudSun;
    vec4 skySprites[48]; vec4 skySpriteBounds[24];
} pointShadows;
layout(set = 0, binding = 1) uniform texture2D skyCloudMapA;
layout(set = 0, binding = 2) uniform texture2D skyCloudMapB;
layout(set = 0, binding = 3) uniform texture2D skyCloudSprites;
layout(set = 0, binding = 4) uniform sampler cloudSampler;
const float SKY_PI = 3.14159265358979323846;
const float SKY_PI_2 = 6.28318530717958647692;
const float SKY_INV_PI = 0.31830988618379067154;
float skyHenyeyGreenstein(float cosTheta, float g) {
    float denom = 1.0 + g * g - 2.0 * g * cosTheta;
    return (1.0 - g * g) / (4.0 * SKY_PI * denom * sqrt(denom));
}
"""

RAYS = """#version 450
#extension GL_GOOGLE_include_directive : require
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 5, rgba16f) uniform writeonly image2D skyRayTable;
@@COMMON@@#include "skyrays.glsl"
void main() {
    ivec2 texel = ivec2(gl_GlobalInvocationID.xy);
    if (texel.x < SKY_RAY_TABLE.x && texel.y <= SKY_RAY_TABLE.y)
        imageStore(skyRayTable, texel, vec4(texel.y < SKY_RAY_TABLE.y ? skyRayOpenness(texel) : 0.0));
}
"""

FRAGMENT = """#version 450
#extension GL_GOOGLE_include_directive : require
layout(location = 0) in vec2 position;
layout(location = 0) out vec4 color;
@@COMMON@@layout(set = 0, binding = 5) uniform texture2D skyRays;
vec3 skyHorizonDirection(vec3 direction) { return normalize(direction); }
// Stand-in for the atmosphere tables.
vec3 physicalSkyBackground(vec3 direction, float horizonZ) {
    vec3 sun = normalize(pointShadows.skySun.xyz);
    float z = max(horizonZ, 0.0), c = dot(direction, sun);
    float low = clamp(1.0 - sun.z * 3.0, 0.0, 1.0), day = smoothstep(-0.15, 0.15, sun.z);
    vec3 zenith = vec3(0.10, 0.22, 0.50) * (0.02 + 0.98 * day) * (1.0 - 0.45 * low);
    vec3 horizon = mix(vec3(0.42, 0.56, 0.72), vec3(0.85, 0.42, 0.20), low) * (0.03 + 0.97 * day);
    horizon *= 1.0 - 0.5 * low * (0.5 - 0.5 * clamp(c, -1.0, 1.0));
    vec3 warm = mix(vec3(1.0, 0.97, 0.9), vec3(1.0, 0.45, 0.16), low);
    vec3 linear = mix(zenith, horizon, exp(-5.0 * z)) + warm * (skyHenyeyGreenstein(c, 0.8) * 0.25 * day);
    return pow(1.0 - exp(-1.3 * linear), vec3(1.0 / 2.2));
}
vec3 physicalSkyZenith() { return physicalSkyBackground(vec3(0.0, 0.0, 1.0), 1.0); }
#include "skyclouds.glsl"
void main() {
    vec3 direction = normalize(pointShadows.forward.xyz + position.x * pointShadows.right.xyz
        + position.y * pointShadows.upward.xyz);
    vec3 above = physicalSkyAboveHorizon(direction);
    vec3 sky = skyOvercast(physicalSkyBackground(above, above.z), above);
    if (dot(above, normalize(pointShadows.skySun.xyz)) > 0.99996)
        sky = vec3(1.1, 1.05, 1.0);
    vec3 hazeColor = physicalSkyHaze(above);
    float haze = vaioFogAmount(above, 0.0, 0.0, true);
    CloudLight light = cloudLight(above);
    CloudLayers clouds = physicalSkyClouds(above, light, hazeColor, haze);
    vec4 result = physicalSkyResult(clouds, light, above, mix(sky, hazeColor, haze), hazeColor);
    if (direction.z < 0.0)
        result.rgb *= 0.35;
    color = vec4(clamp(result.rgb, 0.0, 1.0), 1.0);
}
"""


def compile_stage(source, stage):
    """The shader as SPIR-V. WebGPU keeps textures and samplers apart."""
    with tempfile.TemporaryDirectory() as folder:
        folder = pathlib.Path(folder)
        for name in ("skyclouds.glsl", "skyrays.glsl", "vaiofog.glsl"):
            text = (SHADERS / name).read_text()
            text = text.replace("sampler2D map", "texture2D map")
            for texture in ("skyCloudMapA", "skyCloudMapB", "skyCloudSprites", "skyRays", "map"):
                text = text.replace(f"textureLod({texture},", f"textureLod(sampler2D({texture}, cloudSampler),")
            (folder / name).write_text(text)
        (folder / f"main.{stage}").write_text(source.replace("@@COMMON@@", COMMON))
        subprocess.run(
            ["glslangValidator", "-V", "-Os", f"-I{folder}", folder / f"main.{stage}", "-o", folder / "out.spv"],
            check=True,
            stdout=sys.stderr,
        )
        return (folder / "out.spv").read_bytes()


def random(seed):
    """As in placeClouds (framedriver.cpp)."""
    mask = 0xFFFFFFFF
    seed = ((seed ^ 61 ^ (seed >> 16)) * 9) & mask
    seed = ((seed ^ (seed >> 4)) * 0x27D4EB2D) & mask
    return ((seed ^ (seed >> 15)) & 0xFFFF) / 65535


def smooth(a, b, x):
    t = min(max((x - a) / (b - a), 0), 1)
    return t * t * (3 - 2 * t)


def place_sprites(drifting, towers, hours, sun, turn):
    """placeClouds in framedriver.cpp."""
    field, sprites = 21, []

    def passing(index, amount, cell, base, width, speed, fade):
        seed = index * 16 + 1
        x = (random(seed) + hours * speed * 0.6 / field) % 1 * field - field / 2
        y = (random(seed + 1) + hours * speed * 0.8 / field) % 1 * field - field / 2
        distance = math.hypot(x, y)
        opacity = amount * smooth(field / 2, field / 2 - 2.5, distance) if distance < field / 2 else 0
        opacity *= smooth(0.45, 0.9, distance / (base + 0.25 * width)) * fade
        sprites.append((x, y, base, width, cell, 1 if random(seed + 2) < 0.5 else -1, opacity))

    for i in range(14):
        amount = min(max(drifting * 14 - i, 0), 1)
        passing(i, amount, i % 8, 1.05 + 0.3 * random(i * 16 + 5), 2.1 + 1.7 * random(i * 16 + 6), 2.6, 1)
    if towers:
        for at, distance, width, cell in (
            (0.05, 27, 30, 8), (0.17, 28, 17, 12), (0.375, 28, 30, 10),
            (0.56, 28, 32, 9), (0.73, 28, 34, 11), (0.86, 25, 34, 13),
        ):  # fmt: skip
            a = (at + turn) * 2 * math.pi
            mirror = -1 if cell in (9, 10) else 1
            sprites.append((distance * math.cos(a), distance * math.sin(a), -0.3, width, cell, mirror, 0.92 * towers))
        for i in range(4):
            passing(40 + i, towers, 15, 0.8, 5, 5, 0.7)
    sprites = sorted((s for s in sprites if s[6] > 0.004), key=lambda s: -(s[0] ** 2 + s[1] ** 2 + s[2] ** 2))
    out = np.zeros((3 * MAX_SPRITES, 4), np.float32)
    sprites = sprites[-MAX_SPRITES:]
    for i, (x, y, base, width, cell, mirror, opacity) in enumerate(sprites):
        d = np.array([x, y, base + 0.25 * width])
        length = np.linalg.norm(d)
        angle = math.acos(min(max(float(d @ sun) / length, -1), 1))
        out[2 * i] = x, y, base, width
        out[2 * i + 1] = cell, mirror, opacity, angle - math.atan(0.55 * width / length) < 0.42
        facing = np.array([x, y, base + 0.2 * width])
        right = np.array([y, -x, 0]) / math.hypot(x, y)
        middle = np.array([x, y, base]) + np.cross(right, facing / np.linalg.norm(facing)) * 0.25 * width
        length = np.linalg.norm(middle)
        sine = 0.57 * width / length
        out[2 * MAX_SPRITES + i] = *(middle / length), math.sqrt(1 - sine * sine) if sine < 1 else -1
    return out, len(sprites)


def main():
    textures, target = map(pathlib.Path, sys.argv[1:3])
    chosen = sys.argv[3].split(",") if len(sys.argv) > 3 else list(SKIES)
    target.mkdir(parents=True, exist_ok=True)
    adapter = wgpu.gpu.request_adapter_sync(power_preference="high-performance")
    if adapter.info["adapter_type"] == "CPU":
        sys.exit("No GPU: refusing to draw in software")
    print("drawing on", adapter.info["device"])
    device = adapter.request_device_sync(required_limits={"max-texture-dimension-2d": 8192})

    def upload(name):
        level = np.asarray(Image.open(textures / name))
        height, width, _ = level.shape
        levels = int(math.log2(min(width, height))) - 1
        usage = wgpu.TextureUsage.TEXTURE_BINDING | wgpu.TextureUsage.COPY_DST
        texture = device.create_texture(
            size=(width, height, 1), mip_level_count=levels, format="rgba8unorm", usage=usage
        )
        for mip in range(levels):
            h, w, _ = level.shape
            device.queue.write_texture(
                {"texture": texture, "mip_level": mip}, np.ascontiguousarray(level), {"bytes_per_row": w * 4}, (w, h, 1)
            )
            small = level[: h // 2 * 2, : w // 2 * 2].reshape(h // 2, 2, w // 2, 2, 4)
            level = (small.sum((1, 3), dtype=np.uint16) // 4).astype(np.uint8)
        return texture.create_view()

    frame = device.create_buffer(
        size=16 * (12 + 3 * MAX_SPRITES), usage=wgpu.BufferUsage.UNIFORM | wgpu.BufferUsage.COPY_DST
    )
    sampler = device.create_sampler(min_filter="linear", mag_filter="linear", mipmap_filter="linear", address_mode_u="repeat")
    output = device.create_texture(
        size=(WIDTH, HEIGHT, 1),
        format="rgba8unorm",
        usage=wgpu.TextureUsage.RENDER_ATTACHMENT | wgpu.TextureUsage.COPY_SRC,
    )
    pipeline = device.create_render_pipeline(
        layout="auto",
        vertex={"module": device.create_shader_module(code=compile_stage(VERTEX, "vert")), "entry_point": "main"},
        fragment={
            "module": device.create_shader_module(code=compile_stage(FRAGMENT, "frag")),
            "entry_point": "main",
            "targets": [{"format": "rgba8unorm"}],
        },
        primitive={"topology": "triangle-list"},
    )
    maps = [upload(name) for name in ("photo_sky_a.png", "photo_sky_b.png", "cloud_sprites.png")]
    # SKY_RAY_TABLE in skyrays.glsl, and a row for the zenith (unused here).
    table = device.create_texture(
        size=(256, 33, 1),
        format="rgba16float",
        usage=wgpu.TextureUsage.STORAGE_BINDING | wgpu.TextureUsage.TEXTURE_BINDING,
    ).create_view()
    shared = [{"binding": 0, "resource": {"buffer": frame}}]
    shared += [{"binding": i + 1, "resource": view} for i, view in enumerate(maps)]
    shared += [{"binding": 4, "resource": sampler}]
    group = device.create_bind_group(
        layout=pipeline.get_bind_group_layout(0),
        entries=shared + [{"binding": 5, "resource": table}],
    )
    rays_pipeline = device.create_compute_pipeline(
        layout="auto",
        compute={"module": device.create_shader_module(code=compile_stage(RAYS, "comp")), "entry_point": "main"},
    )
    rays_group = device.create_bind_group(
        layout=rays_pipeline.get_bind_group_layout(0), entries=shared + [{"binding": 5, "resource": table}]
    )
    started, count = time.time(), 0
    rows = []
    for name in chosen:
        decks, cirrus, drifting, towers, dim, rays, fog, tint = SKIES[name]
        row = []
        for when, height in TIMES.items():
            e = math.radians(height)
            sun = np.array([math.cos(e) * math.cos(SUN_AZIMUTH), math.cos(e) * math.sin(SUN_AZIMUTH), math.sin(e)])
            low = min(max(1 - sun[2] * 3, 0), 1)
            day = smooth(-0.2, 0.1, sun[2])
            sunlight = np.array([1, 0.98, 0.93]) * (1 - low) + np.array([0.95, 0.62, 0.40]) * low
            tinted = (np.array(tint) * (1 - 0.25 * low)) * (0.10 + 0.90 * day)
            hours = 12.0
            turn = hours / 24
            sprites, number = place_sprites(drifting, towers, hours, sun, turn)
            for view, offset in VIEWS.items():
                a, b = SUN_AZIMUTH + offset, math.radians(21)
                forward = np.array([math.cos(b) * math.cos(a), math.cos(b) * math.sin(a), math.sin(b)])
                right = np.array([math.sin(a), -math.cos(a), 0])
                half = math.tan(math.radians(FIELD_OF_VIEW / 2))
                up = np.cross(right, forward) * half * HEIGHT / WIDTH
                data = np.zeros((12 + 3 * MAX_SPRITES, 4), np.float32)
                data[0, :3], data[1, :3], data[2, :3] = forward, right * half, up
                data[3] = *sun, 0.06
                data[4] = 0.5, 1.0, 400, 0.5  # both moons up
                data[5] = 0.015, 0.03, 0.045, 0
                data[6] = 0, fog, 1.1, 300
                data[7] = decks
                data[8] = 0, cirrus, number, dim
                data[9] = turn, hours / 15 % 1, hours * 1.5 % 1, rays
                data[10, :3] = np.minimum(tinted + 0.13, 1)
                data[11, :3] = sunlight
                data[12:] = sprites
                device.queue.write_buffer(frame, 0, data.tobytes())
                encoder = device.create_command_encoder()
                work = encoder.begin_compute_pass()
                work.set_pipeline(rays_pipeline)
                work.set_bind_group(0, rays_group)
                work.dispatch_workgroups(32, 5)
                work.end()
                draw = encoder.begin_render_pass(
                    color_attachments=[{"view": output.create_view(), "load_op": "clear", "store_op": "store"}]
                )
                draw.set_pipeline(pipeline)
                draw.set_bind_group(0, group)
                draw.draw(3)
                draw.end()
                device.queue.submit([encoder.finish()])
                pixels = device.queue.read_texture({"texture": output}, {"bytes_per_row": WIDTH * 4}, (WIDTH, HEIGHT, 1))
                image = Image.fromarray(np.frombuffer(pixels, np.uint8).reshape(HEIGHT, WIDTH, 4)[..., :3])
                image.save(target / f"{name}_{when}_{view}.png", compress_level=3)
                row.append(image.resize((WIDTH // 4, HEIGHT // 4), Image.LANCZOS))
                count += 1
        rows.append(row)
    overview = Image.new("RGB", (WIDTH, len(rows) * 2 * (HEIGHT // 4 + 2)))
    for y, row in enumerate(rows):
        for i, image in enumerate(row):
            overview.paste(image, (i // 2 * (WIDTH // 4), (2 * y + i % 2) * (HEIGHT // 4 + 2)))
    overview.save(target / "overview.png")
    print(f"{count} pictures in {time.time() - started:.1f} s")


if __name__ == "__main__":
    main()
