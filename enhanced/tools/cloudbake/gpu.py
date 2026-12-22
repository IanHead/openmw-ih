"""Pictures of floats on the GPU: per-pixel kernels in WGSL, and wide blurs."""
import math

import numpy as np
import wgpu

HELPERS = """
const PI = 3.14159265358979;
fn smoothstep_(a: f32, b: f32, x: f32) -> f32 {
    let t = clamp((x - a) / (b - a), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
"""


class Picture:
    """A buffer of height x width x channels floats."""

    def __init__(self, buffer, height, width, channels=1):
        self.buffer, self.height, self.width, self.channels = buffer, height, width, channels


class Gpu:
    def __init__(self):
        adapter = wgpu.gpu.request_adapter_sync(power_preference="high-performance")
        if adapter.info["adapter_type"] == "CPU":
            raise SystemExit("No GPU: refusing to bake in software")
        self.name = adapter.info["device"]
        size = 1 << 30
        self.device = adapter.request_device_sync(
            required_limits={
                "max-storage-buffer-binding-size": size,
                "max-buffer-size": size,
                "max-storage-buffers-per-shader-stage": 12,
            }
        )
        self.pipelines = {}

    def upload(self, array):
        """float32 (height, width[, channels]); uint8 x 4 is packed in one word."""
        array = np.ascontiguousarray(array)
        height, width = array.shape[:2]
        channels = 1 if array.dtype == np.uint8 or array.ndim == 2 else array.shape[2]
        if array.dtype != np.uint8:
            array = array.astype(np.float32, copy=False)
        usage = wgpu.BufferUsage.STORAGE | wgpu.BufferUsage.COPY_SRC | wgpu.BufferUsage.COPY_DST
        buffer = self.device.create_buffer(size=array.nbytes, usage=usage)
        self.device.queue.write_buffer(buffer, 0, array)
        return Picture(buffer, height, width, channels)

    def read(self, picture):
        data = np.frombuffer(self.device.queue.read_buffer(picture.buffer), np.float32)
        shape = (picture.height, picture.width) + ((picture.channels,) if picture.channels > 1 else ())
        return data.reshape(shape)

    def run(self, code, inputs, size, outputs=("out",), constants=()):
        """Run code once per pixel (x, y; index i) of a size (height, width) picture.

        inputs: name to Picture (read as name[i]; name_w and name_h are its
        size). outputs: names, or (name, channels). constants: floats k[0]...
        Returns a Picture, or a list of them for several outputs.
        """
        height, width = size
        outputs = [(o, 1) if isinstance(o, str) else o for o in outputs]
        lines = [HELPERS, f"const W = {width}; const H = {height};"]
        for n, (name, picture) in enumerate(inputs.items()):
            lines.append(f"const {name}_w = {picture.width}; const {name}_h = {picture.height};")
            lines.append(f"@group(0) @binding({n}) var<storage, read> {name}: array<f32>;")
        for n, (name, _) in enumerate(outputs):
            lines.append(f"@group(0) @binding({len(inputs) + n}) var<storage, read_write> {name}: array<f32>;")
        constants = np.asarray(constants, np.float32).ravel()
        if len(constants):
            lines.append(f"@group(0) @binding({len(inputs) + len(outputs)}) var<storage, read> k: array<f32>;")
        # Functions go before the marker, the pixel's own code after it.
        functions, _, body = code.rpartition("---")
        lines.append(functions)
        lines.append(
            "@compute @workgroup_size(8, 8) fn main(@builtin(global_invocation_id) id: vec3<u32>) {\n"
            "let x = i32(id.x); let y = i32(id.y); if (x >= W || y >= H) { return; } let i = y * W + x;\n" + body + "\n}"
        )
        source = "\n".join(lines)
        pipeline = self.pipelines.get(source)
        if pipeline is None:
            module = self.device.create_shader_module(code=source)
            pipeline = self.device.create_compute_pipeline(layout="auto", compute={"module": module, "entry_point": "main"})
            self.pipelines[source] = pipeline
        usage = wgpu.BufferUsage.STORAGE | wgpu.BufferUsage.COPY_SRC
        results = [
            Picture(self.device.create_buffer(size=4 * height * width * channels, usage=usage), height, width, channels)
            for _, channels in outputs
        ]
        buffers = [p.buffer for p in inputs.values()] + [p.buffer for p in results]
        if len(constants):
            buffers.append(self.device.create_buffer_with_data(data=constants, usage=wgpu.BufferUsage.STORAGE))
        group = self.device.create_bind_group(
            layout=pipeline.get_bind_group_layout(0),
            entries=[{"binding": n, "resource": {"buffer": buffer}} for n, buffer in enumerate(buffers)],
        )
        encoder = self.device.create_command_encoder()
        work = encoder.begin_compute_pass()
        work.set_pipeline(pipeline)
        work.set_bind_group(0, group)
        work.dispatch_workgroups((width + 7) // 8, (height + 7) // 8)
        work.end()
        self.device.queue.submit([encoder.finish()])
        return results[0] if len(results) == 1 else results

    def shrink(self, picture, factor):
        return self.run(
            f"""var sum = 0.0;
            for (var b = 0; b < {factor}; b++) {{ for (var a = 0; a < {factor}; a++) {{
                sum += p[(y * {factor} + b) * p_w + x * {factor} + a]; }} }}
            out[i] = sum / {factor * factor}.0;""",
            {"p": picture},
            (picture.height // factor, picture.width // factor),
        )

    def enlarge(self, picture, factor, wrap):
        across = "(v + p_w) % p_w" if wrap else "clamp(v, 0, p_w - 1)"
        return self.run(
            f"""fn column(v: i32) -> i32 {{ return {across}; }}
            ---
            let at = (vec2f(f32(x), f32(y)) + 0.5) / {factor}.0 - 0.5;
            let c = vec2i(floor(at)); let f = at - floor(at);
            let y0 = clamp(c.y, 0, p_h - 1) * p_w; let y1 = clamp(c.y + 1, 0, p_h - 1) * p_w;
            out[i] = mix(mix(p[y0 + column(c.x)], p[y0 + column(c.x + 1)], f.x),
                mix(p[y1 + column(c.x)], p[y1 + column(c.x + 1)], f.x), f.y);""",
            {"p": picture},
            (picture.height * factor, picture.width * factor),
        )

    def soften(self, picture, sigma, wrap=True):
        """Gaussian blur; wrap: across the left and right edges."""
        if sigma > 12 and picture.height % 4 == 0 and picture.width % 4 == 0:
            # A wide blur looks the same from a quarter of the size.
            return self.enlarge(self.soften(self.shrink(picture, 4), sigma / 4, wrap), 4, wrap)
        radius = max(1, math.ceil(4 * sigma))
        weights = np.exp(-0.5 * (np.arange(radius + 1) / max(sigma, 1e-3)) ** 2)
        weights /= weights[0] + 2 * weights[1:].sum()
        across = "(v + 4 * W) % W" if wrap else "clamp(v, 0, W - 1)"
        for place in (f"y * W + (({across.replace('v', '(x + d)')}))", "clamp(y + d, 0, H - 1) * W + x"):
            picture = self.run(
                f"""var sum = 0.0;
                for (var d = -{radius}; d <= {radius}; d++) {{ sum += p[{place}] * k[abs(d)]; }}
                out[i] = sum;""",
                {"p": picture},
                (picture.height, picture.width),
                constants=weights,
            )
        return picture

    def depth(self, picture, threshold, reach):
        """How far each pixel over the threshold is from one that is not, up to reach."""
        columns = self.run(
            f"""var d = 0; loop {{
                if (d >= {reach}) {{ break; }}
                let a = max(y - d, 0) * W + x; let b = min(y + d, H - 1) * W + x;
                if (min(p[a], p[b]) <= {threshold}) {{ break; }} d++; }}
            out[i] = f32(d);""",
            {"p": picture},
            (picture.height, picture.width),
        )
        return self.run(
            f"""var best = {float(reach * reach)};
            for (var d = -{reach}; d <= {reach}; d++) {{
                let v = p[y * W + clamp(x + d, 0, W - 1)]; best = min(best, v * v + f32(d * d)); }}
            out[i] = sqrt(best);""",
            {"p": columns},
            (picture.height, picture.width),
        )
