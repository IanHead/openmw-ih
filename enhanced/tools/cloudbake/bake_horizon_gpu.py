#!/usr/bin/env python3
"""GPU version of bake_horizon.py (WGSL compute through wgpu, Vulkan).

Same model, grid, lighting and output as the NumPy baker, which stays the
reference: the formations, PNG layout and previews are imported from it.
About a hundred times faster, so shapes can be iterated on at the final
resolution. Anvils (FORMATIONS[...]["anvil"] > 0) are not implemented here.

Needs the wgpu Python package (a venv: enhanced/tools/cloudbake/README.md).

Usage: bake_horizon_gpu.py <formation|atlas> <output dir> [--width W]
       [--height H] [--seed N] [--sector DEG] [--preview]
"""

import argparse
import math
import struct
import sys
import time
from pathlib import Path

import numpy as np
import wgpu

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bake_horizon as ref  # noqa: E402

NR, NZ, SUBSTEPS = 256, 144, 4
PROFILES = {"cumulus": 0, "stratus": 1, "tower": 2}
VOLUMES = ["sigma", "front", "back", "up", "down", "plus", "minus", "ambient"]

WGSL = r"""
@group(0) @binding(0) var<storage, read_write> P: array<f32>;
@group(0) @binding(1) var<storage, read_write> WORLEY: array<f32>;
@group(0) @binding(2) var<storage, read_write> SIGMA: array<f32>;
@group(0) @binding(3) var<storage, read_write> FRONT: array<f32>;
@group(0) @binding(4) var<storage, read_write> BACK: array<f32>;
@group(0) @binding(5) var<storage, read_write> UP: array<f32>;
@group(0) @binding(6) var<storage, read_write> DOWN: array<f32>;
@group(0) @binding(7) var<storage, read_write> PLUS: array<f32>;
@group(0) @binding(8) var<storage, read_write> MINUS: array<f32>;
@group(0) @binding(9) var<storage, read_write> AMB: array<f32>;
@group(0) @binding(10) var<storage, read_write> OUT: array<f32>;

// Parameters (see params() in Python).
fn W() -> u32 { return u32(P[0]); }
fn NRv() -> u32 { return u32(P[1]); }
fn NZv() -> u32 { return u32(P[2]); }
fn H() -> u32 { return u32(P[3]); }

fn vid(it: u32, jr: u32, kz: u32) -> u32 { return (it * NRv() + jr) * NZv() + kz; }
fn thread(gid: vec3<u32>) -> u32 { return gid.y * u32(P[30]) + gid.x; }
fn rAt(jr: u32) -> f32 { return P[5] + (P[6] - P[5]) * f32(jr) / f32(NRv() - 1u); }
fn zAt(kz: u32) -> f32 { return P[7] * f32(kz) / f32(NZv() - 1u); }

fn sstep(e0: f32, e1: f32, x: f32) -> f32 {
    var span = e1 - e0;
    if (abs(span) < 1e-6) { span = select(1e-6, -1e-6, span < 0.0); }
    let t = clamp((x - e0) / span, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
fn remap(v: f32, lo: f32, hi: f32) -> f32 { return clamp((v - lo) / max(hi - lo, 1e-4), 0.0, 1.0); }

// bake_horizon.hash3: uniform [0, 1) per lattice point.
fn hash3(ix: i32, iy: i32, iz: i32, seed: u32) -> f32 {
    var h = (bitcast<u32>(ix) * 0x8DA6B343u) ^ (bitcast<u32>(iy) * 0xD8163841u) ^ (bitcast<u32>(iz) * 0xCB1AB31Fu)
        ^ (seed * 0x9E3779B9u);
    h = h ^ (h >> 13u);
    h = h * 0x5BD1E995u;
    h = h ^ (h >> 15u);
    return f32(h & 0xFFFFFFu) / 16777216.0;
}
fn valueNoise(p: vec3<f32>, seed: u32) -> f32 {
    let i = floor(p);
    let f = p - i;
    let u = f * f * (3.0 - 2.0 * f);
    let ii = vec3<i32>(i);
    var out = 0.0;
    for (var dz = 0; dz < 2; dz++) {
        let wz = select(1.0 - u.z, u.z, dz == 1);
        for (var dy = 0; dy < 2; dy++) {
            let wy = select(1.0 - u.y, u.y, dy == 1);
            for (var dx = 0; dx < 2; dx++) {
                let wx = select(1.0 - u.x, u.x, dx == 1);
                out += wx * wy * wz * hash3(ii.x + dx, ii.y + dy, ii.z + dz, seed);
            }
        }
    }
    return out;
}
fn fbm(p0: vec3<f32>, octaves: i32, seed: u32) -> f32 {
    var p = p0;
    var total = 0.0;
    var amplitude = 0.5;
    var norm = 0.0;
    for (var i = 0; i < octaves; i++) {
        total += amplitude * valueNoise(p, seed + 17u * u32(i));
        norm += amplitude;
        p = p * 2.03 + vec3<f32>(3.1, -1.7, 0.9);
        amplitude *= 0.5;
    }
    return total / norm;
}

// bake_horizon.sample_periodic / worley_fbm: textures 0 (billows), 1 (detail).
fn wrapIndex(a: i32, n: i32) -> i32 { return ((a % n) + n) % n; }
fn samplePeriodic(tex: u32, x: f32, y: f32, z: f32) -> f32 {
    let n = 64;
    let base = tex * 262144u;
    let u = (x - floor(x)) * f32(n) - 0.5;
    let v = (y - floor(y)) * f32(n) - 0.5;
    let w = (z - floor(z)) * f32(n) - 0.5;
    let i0 = i32(floor(u));
    let j0 = i32(floor(v));
    let k0 = i32(floor(w));
    let fu = u - f32(i0);
    let fv = v - f32(j0);
    let fw = w - f32(k0);
    var out = 0.0;
    for (var di = 0; di < 2; di++) {
        let a = select(1.0 - fu, fu, di == 1);
        for (var dj = 0; dj < 2; dj++) {
            let b = select(1.0 - fv, fv, dj == 1);
            for (var dk = 0; dk < 2; dk++) {
                let c = select(1.0 - fw, fw, dk == 1);
                let index = (wrapIndex(i0 + di, n) * n + wrapIndex(j0 + dj, n)) * n + wrapIndex(k0 + dk, n);
                out += a * b * c * WORLEY[base + u32(index)];
            }
        }
    }
    return out;
}
fn worleyFbm(tex: u32, x: f32, y: f32, z: f32) -> f32 {
    let s = 1.0 / 8.0;
    return 0.625 * samplePeriodic(tex, x * s, y * s, z * s)
        + 0.25 * samplePeriodic(tex, x * 2.0 * s + 0.3, y * 2.0 * s, z * 2.0 * s)
        + 0.125 * samplePeriodic(tex, x * 4.0 * s, y * 4.0 * s + 0.6, z * 4.0 * s);
}

fn heightProfile(kind: u32, h: f32) -> f32 {
    let base = sstep(0.0, 0.06, h);
    if (kind == 1u) { return base * (1.0 - sstep(0.55, 1.0, h)); }
    if (kind == 2u) { return base * (1.0 - 0.45 * sstep(0.2, 0.8, h)) * (1.0 - sstep(0.85, 1.0, h)); }
    return base * (1.0 - pow(sstep(0.35, 1.0, h), 1.5));
}

@compute @workgroup_size(64)
fn density(@builtin(global_invocation_id) gid: vec3<u32>) {
    let index = thread(gid);
    let total = W() * NRv() * NZv();
    if (index >= total) { return; }
    let kz = index % NZv();
    let jr = (index / NZv()) % NRv();
    let it = index / (NZv() * NRv());
    let seed = u32(P[8]);
    let coverage = P[9]; let scale = P[10]; let cloudBase = P[11]; let thickness = P[12];
    let billow = P[14]; let erosion = P[15]; let detail = P[16]; let fray = P[17];
    let heap = P[18]; let shear = P[19]; let kind = u32(P[20]); let tall = P[21]; let turret = P[22];
    let dome = P[23]; let start = P[24];

    let theta = (f32(it) + 0.5) * P[4];
    let R = rAt(jr);
    let z = zAt(kz);
    let x = R * cos(theta);
    let y = R * sin(theta);
    let above = z - cloudBase;
    if (above < 0.0 || above > thickness * 1.05) { SIGMA[index] = 0.0; return; }

    // column(): wind-sheared coverage, height variation and turrets.
    let xs = x - shear * above;
    let warp = fbm(vec3<f32>(xs / (scale * 0.7), y / (scale * 0.7), 9.0), 2, seed + 51u) - 0.5;
    let cx = (xs + warp * scale * 0.8) / scale;
    let cy = (y - warp * scale * 0.5) / scale;
    let c = fbm(vec3<f32>(cx, cy, 0.0), 4, seed);
    let cover = sstep(1.0 - coverage - 0.05, 1.0 - coverage + 0.3, c);
    let variation = tall + (1.0 - tall) * sstep(0.3, 0.75, fbm(vec3<f32>(cx * 0.6, cy * 0.6, 5.0), 3, seed + 101u));
    let turrets = 1.0 - turret + turret * sstep(0.3, 0.7, fbm(vec3<f32>(xs / 1.6, y / 1.6, 17.0), 2, seed + 131u));
    let broad = sstep(1.0 - coverage - 0.05, 1.0 - coverage + 0.3, fbm(vec3<f32>(cx, cy, 0.0), 2, seed));
    let heightCover = mix(cover, broad, P[31]);
    let top = thickness * pow(heightCover, heap) * variation * turrets;

    let profile = heightProfile(kind, above / max(top, 0.05));
    var shape = remap(cover, (1.0 - profile) * dome, 1.0) * profile;
    shape *= sstep(start, start + 8.0, R);
    let dr = (P[6] - P[5]) / f32(NRv() - 1u);
    let spacing = max(R * P[4], dr);
    let b = worleyFbm(0u, xs / billow, y / billow, z / billow);
    shape = remap(shape, (1.0 - b) * erosion * (1.0 - sstep(0.25, 0.5, spacing / billow)), 1.0);
    let d = worleyFbm(1u, xs / detail, y / detail, z / detail);
    let density = remap(shape, (1.0 - d) * fray * (1.0 - sstep(0.25, 0.5, spacing / detail)), 1.0);
    SIGMA[index] = density * P[13];
}

// Optical depth along distance: one thread per (azimuth, height).
@compute @workgroup_size(64)
fn lightR(@builtin(global_invocation_id) gid: vec3<u32>) {
    let index = thread(gid);
    if (index >= W() * NZv()) { return; }
    let it = index / NZv();
    let kz = index % NZv();
    let dr = (P[6] - P[5]) / f32(NRv() - 1u);
    var sum = 0.0;
    for (var jr = 0u; jr < NRv(); jr++) {
        let s = SIGMA[vid(it, jr, kz)];
        sum += s;
        FRONT[vid(it, jr, kz)] = sum * dr - 0.5 * s * dr;
    }
    sum = 0.0;
    for (var j = 0u; j < NRv(); j++) {
        let jr = NRv() - 1u - j;
        let s = SIGMA[vid(it, jr, kz)];
        sum += s;
        BACK[vid(it, jr, kz)] = sum * dr - 0.5 * s * dr;
    }
}

// Optical depth along height: one thread per (azimuth, distance).
@compute @workgroup_size(64)
fn lightZ(@builtin(global_invocation_id) gid: vec3<u32>) {
    let index = thread(gid);
    if (index >= W() * NRv()) { return; }
    let it = index / NRv();
    let jr = index % NRv();
    let dz = P[7] / f32(NZv() - 1u);
    var sum = 0.0;
    for (var kz = 0u; kz < NZv(); kz++) {
        let s = SIGMA[vid(it, jr, kz)];
        sum += s;
        DOWN[vid(it, jr, kz)] = sum * dz - 0.5 * s * dz;
    }
    sum = 0.0;
    for (var k = 0u; k < NZv(); k++) {
        let kz = NZv() - 1u - k;
        let s = SIGMA[vid(it, jr, kz)];
        sum += s;
        UP[vid(it, jr, kz)] = sum * dz - 0.5 * s * dz;
    }
}

// Sideways: a window of P[27] km along the azimuth, wrapping; one thread
// per (distance, height), sliding sums round the ring.
@compute @workgroup_size(64)
fn lightT(@builtin(global_invocation_id) gid: vec3<u32>) {
    let index = thread(gid);
    if (index >= NRv() * NZv()) { return; }
    let jr = index / NZv();
    let kz = index % NZv();
    let w = i32(W());
    let step = rAt(jr) * P[4];
    let n = max(1, i32(round(P[27] / step)));
    var plus = 0.0;
    var minus = 0.0;
    for (var m = 1; m <= n; m++) {
        plus += SIGMA[vid(u32(wrapIndex(m, w)), jr, kz)];
        minus += SIGMA[vid(u32(wrapIndex(-m, w)), jr, kz)];
    }
    for (var i = 0; i < w; i++) {
        let s = SIGMA[vid(u32(i), jr, kz)];
        PLUS[vid(u32(i), jr, kz)] = plus * step + 0.5 * s * step;
        MINUS[vid(u32(i), jr, kz)] = minus * step + 0.5 * s * step;
        plus += SIGMA[vid(u32(wrapIndex(i + n + 1, w)), jr, kz)] - SIGMA[vid(u32(wrapIndex(i + 1, w)), jr, kz)];
        minus += s - SIGMA[vid(u32(wrapIndex(i - n, w)), jr, kz)];
    }
}

fn scattered(tau: f32) -> f32 {
    return max(max(exp(-tau), 0.3 * exp(-0.25 * tau)), 0.12 * exp(-0.04 * tau));
}

// Optical depths to light (bake_horizon.light_volumes), in place.
@compute @workgroup_size(64)
fn finish(@builtin(global_invocation_id) gid: vec3<u32>) {
    let index = thread(gid);
    if (index >= W() * NRv() * NZv()) { return; }
    let up = UP[index];
    let overhead = 0.3 + 0.7 * exp(-0.08 * up);
    AMB[index] = 0.35 + 0.65 * exp(-0.05 * up);
    UP[index] = scattered(up);
    DOWN[index] = scattered(DOWN[index]);
    FRONT[index] = scattered(FRONT[index]) * overhead;
    BACK[index] = scattered(BACK[index]) * overhead;
    PLUS[index] = scattered(PLUS[index]) * overhead;
    MINUS[index] = scattered(MINUS[index]) * overhead;
}

fn bilinear(vol: u32, it: u32, j0: u32, k0: u32, fj: f32, fk: f32) -> f32 {
    var a: f32; var b: f32; var c: f32; var d: f32;
    let i00 = vid(it, j0, k0); let i01 = vid(it, j0, k0 + 1u);
    let i10 = vid(it, j0 + 1u, k0); let i11 = vid(it, j0 + 1u, k0 + 1u);
    switch vol {
        case 0u: { a = SIGMA[i00]; b = SIGMA[i01]; c = SIGMA[i10]; d = SIGMA[i11]; }
        case 1u: { a = PLUS[i00]; b = PLUS[i01]; c = PLUS[i10]; d = PLUS[i11]; }
        case 2u: { a = MINUS[i00]; b = MINUS[i01]; c = MINUS[i10]; d = MINUS[i11]; }
        case 3u: { a = UP[i00]; b = UP[i01]; c = UP[i10]; d = UP[i11]; }
        case 4u: { a = DOWN[i00]; b = DOWN[i01]; c = DOWN[i10]; d = DOWN[i11]; }
        case 5u: { a = FRONT[i00]; b = FRONT[i01]; c = FRONT[i10]; d = FRONT[i11]; }
        case 6u: { a = BACK[i00]; b = BACK[i01]; c = BACK[i10]; d = BACK[i11]; }
        default: { a = AMB[i00]; b = AMB[i01]; c = AMB[i10]; d = AMB[i11]; }
    }
    let near = a * (1.0 - fk) + b * fk;
    let far = c * (1.0 - fk) + d * fk;
    return near * (1.0 - fj) + far * fj;
}

// bake_horizon.render: one thread per output pixel.
@compute @workgroup_size(64)
fn render(@builtin(global_invocation_id) gid: vec3<u32>) {
    let index = thread(gid);
    if (index >= W() * H()) { return; }
    let it = index / H();
    let row = index % H();
    let elevation = radians(mix(P[26], P[25], f32(row) / f32(H() - 1u)));
    let substeps = u32(P[29]);
    let ns = (NRv() - 1u) * substeps + 1u;
    let ds = (P[6] - P[5]) / f32(ns - 1u);
    let dr = (P[6] - P[5]) / f32(NRv() - 1u);
    let dz = P[7] / f32(NZv() - 1u);
    let path = ds / cos(elevation);
    var transmit = 1.0;
    var total = 0.0;
    var sums: array<f32, 7>;
    for (var c = 0; c < 7; c++) { sums[c] = 0.0; }
    for (var s = 0u; s < ns; s++) {
        let rs = P[5] + ds * f32(s);
        let ri = (rs - P[5]) / dr;
        let j0 = min(u32(floor(ri)), NRv() - 2u);
        let fj = ri - f32(j0);
        let rayZ = rs * tan(elevation) - rs * rs / (2.0 * P[28]);
        var zi = rayZ / dz;
        if (zi < 0.0 || zi > f32(NZv() - 1u)) { continue; }
        zi = clamp(zi, 0.0, f32(NZv() - 1u) - 0.001);
        let k0 = u32(floor(zi));
        let fk = zi - f32(k0);
        let sigma = bilinear(0u, it, j0, k0, fj, fk);
        if (sigma <= 0.0) { continue; }
        let a = 1.0 - exp(-sigma * path);
        let weight = transmit * a;
        transmit *= 1.0 - a;
        total += weight;
        for (var c = 0u; c < 7u; c++) { sums[c] += weight * bilinear(c + 1u, it, j0, k0, fj, fk); }
        if (transmit < 1e-5) { break; }
    }
    let o = index * 8u;
    OUT[o] = total;
    for (var c = 0u; c < 7u; c++) { OUT[o + 1u + c] = sums[c] / max(total, 1e-6); }
}
"""


class Baker:
    def __init__(self):
        adapter = wgpu.gpu.request_adapter_sync(power_preference="high-performance")
        limits = adapter.limits
        wanted = {k: limits[k] for k in ("max-storage-buffer-binding-size", "max-buffer-size",
            "max-storage-buffers-per-shader-stage", "max-compute-workgroups-per-dimension")}
        self.device = adapter.request_device_sync(required_limits=wanted)
        self.max_groups = wanted["max-compute-workgroups-per-dimension"]
        print(f"GPU: {adapter.info['device']}", file=sys.stderr)
        module = self.device.create_shader_module(code=WGSL)
        storage = wgpu.BufferBindingType.storage
        self.layout = self.device.create_bind_group_layout(entries=[{"binding": i,
            "visibility": wgpu.ShaderStage.COMPUTE, "buffer": {"type": storage}} for i in range(11)])
        pipeline_layout = self.device.create_pipeline_layout(bind_group_layouts=[self.layout])
        self.pipelines = {name: self.device.create_compute_pipeline(layout=pipeline_layout,
            compute={"module": module, "entry_point": name}) for name in ("density", "lightR", "lightZ", "lightT",
            "finish", "render")}

    def buffer(self, size=None, data=None):
        usage = wgpu.BufferUsage.STORAGE | wgpu.BufferUsage.COPY_SRC | wgpu.BufferUsage.COPY_DST
        if data is not None:
            return self.device.create_buffer_with_data(data=data, usage=usage)
        return self.device.create_buffer(size=size, usage=usage)

    def bake(self, name, width, height, seed, sector=360.0):
        f = ref.FORMATIONS[name]
        if f["anvil"] > 0.0:
            raise SystemExit("bake_horizon_gpu.py: anvils are not implemented; use bake_horizon.py")
        start = time.time()
        worley = np.concatenate([ref.worley_texture(seed + 401).ravel(), ref.worley_texture(seed + 409).ravel()])
        voxels = width * NR * NZ
        group_x = min(self.max_groups, 65535)

        def dispatch_size(count):
            groups = (count + 63) // 64
            gx = min(groups, group_x)
            return gx, (groups + gx - 1) // gx

        params = np.zeros(32, np.float32)
        params[:9] = [width, NR, NZ, height, math.radians(sector) / width, ref.DISTANCE_MIN, ref.DISTANCE_MAX,
            ref.GRID_HEIGHT_TOP, seed]
        params[9:25] = [f["coverage"], f["scale"], f["base"], f["thickness"], f["extinction"], f["billow"],
            f["erosion"], f["detail"], f["fray"], f["heap"], f["shear"], PROFILES[f["profile"]], f["tall"],
            f["turret"], f["dome"], f.get("near", ref.DISTANCE_MIN)]
        params[25:30] = [ref.ELEVATION_MIN, ref.ELEVATION_MAX, ref.TANGENT_WINDOW, ref.EARTH_RADIUS, SUBSTEPS]
        params[31] = f.get("smooth_top", 0.0)
        param_buffer = self.buffer(data=params.tobytes())
        buffers = [param_buffer, self.buffer(data=worley.astype(np.float32).tobytes())]
        buffers += [self.buffer(size=voxels * 4) for _ in VOLUMES]
        out_buffer = self.buffer(size=width * height * 8 * 4)
        buffers.append(out_buffer)
        group = self.device.create_bind_group(layout=self.layout, entries=[{"binding": i,
            "resource": {"buffer": b, "offset": 0, "size": b.size}} for i, b in enumerate(buffers)])

        for stage, count in (("density", voxels), ("lightR", width * NZ), ("lightZ", width * NR),
                ("lightT", NR * NZ), ("finish", voxels), ("render", width * height)):
            gx, gy = dispatch_size(count)
            params[30] = gx * 64
            self.device.queue.write_buffer(param_buffer, 0, params.tobytes())
            encoder = self.device.create_command_encoder()
            compute = encoder.begin_compute_pass()
            compute.set_pipeline(self.pipelines[stage])
            compute.set_bind_group(0, group)
            compute.dispatch_workgroups(gx, gy, 1)
            compute.end()
            self.device.queue.submit([encoder.finish()])
        result = np.frombuffer(self.device.queue.read_buffer(out_buffer), np.float32).reshape(width, height, 8)
        for b in buffers:
            b.destroy()
        print(f"{name}: {time.time() - start:.1f} s", file=sys.stderr)
        names = ["plus_t", "minus_t", "up", "down", "front", "back", "ambient"]
        return {n: result[:, :, 1 + i].copy() for i, n in enumerate(names)}, result[:, :, 0].copy()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("formation", choices=sorted(ref.FORMATIONS) + ["atlas"])
    parser.add_argument("output", type=Path)
    parser.add_argument("--width", type=int, default=2048)
    parser.add_argument("--height", type=int, default=256)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--sector", type=float, default=360.0)
    parser.add_argument("--preview", action="store_true")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    baker = Baker()
    names = ref.ATLAS if args.formation == "atlas" else [args.formation]
    a_rows, b_rows = [], []
    for name in names:
        out, opacity = baker.bake(name, args.width, args.height, args.seed, args.sector)
        a_rows.append([out["plus_t"], out["minus_t"], out["up"], out["down"]])
        b_rows.append([out["front"], out["back"], opacity, out["ambient"]])
        if args.preview:
            ref.preview(out, opacity, str(args.output / f"horizon_{name}_preview.png"), args.sector)
    stem = args.output / ("horizon_band" if args.formation == "atlas" else f"horizon_{args.formation}")
    ref.to_png([np.concatenate([row[c] for row in a_rows], 1) for c in range(4)], f"{stem}_a.png")
    ref.to_png([np.concatenate([row[c] for row in b_rows], 1) for c in range(4)], f"{stem}_b.png")
    print(stem, file=sys.stderr)


if __name__ == "__main__":
    main()
