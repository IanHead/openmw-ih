#!/usr/bin/env python3
"""getmodel.py <directory>: downloads the speech model and its voices and packs them for the engine.

Leaves out the part that copies voices, and stores the large tables as half floats: 170 MB become about 75.
"""
import array, hashlib, io, json, os, struct, sys, urllib.request, zipfile

REPO = "https://huggingface.co/kyutai/pocket-tts-without-voice-cloning/resolve"
NAME = "languages/english_18m_refl_2026-10"
MODEL, TOKENS = (
    "a7056f505a4a8ca72d8b5fb1440071d6f1a35739",
    "08ffc58775e62aad9409511b9591c9af626270f3",
)
# The voices, made with Pocket TTS from recordings that may be passed on: CC BY 4.0 or CC0, see CREDITS.md.
VOICES = "https://github.com/IanHead/openmw-ih/releases/download/ih-2026.12.28/openmw-ih-voices.zip"
VOICES_SHA256 = "f7a4a200908553e601d3a543a2faef9efa25cf044ccef733afcb14d0a9344cbe"
UNUSED = ("mimi.encoder.", "mimi.encoder_transformer.", "mimi.downsample.", "flow_lm.speaker_proj_weight")

# The model's config.json: Pocket TTS's english_18m_refl_2026-10.yaml in the terms of the library that runs it.
CONFIG = {
    "flow_lm": {
        "d_model": 512, "num_heads": 8, "num_layers": 8, "dim_feedforward": 512, "max_period": 10000.0,
        "n_bins": 4000, "lut_dim": 512, "flow_dim": 192, "flow_depth": 4, "ldim": 32, "flow_type": "drifting",
        "z_dim": 64, "attn_dim": None, "num_kv_heads": None, "lut_rank": None,
    },
    "mimi": {
        "channels": 1, "sample_rate": 24000, "frame_rate": 12.5, "dimension": 128, "quantizer_dimension": 32,
        "quantizer_output_dimension": 128, "n_filters": 32, "n_residual_layers": 1, "ratios": [6, 5, 4],
        "kernel_size": 3, "last_kernel_size": 3, "residual_kernel_size": 3, "dilation_base": 2, "compress": 2,
        "transformer_d_model": 128, "transformer_num_heads": 4, "transformer_num_layers": 12,
        "transformer_layer_scale": 0.01, "transformer_context": 49, "transformer_max_period": 10000.0,
        "transformer_dim_feedforward": 384, "downsample_channel_wise": False, "inner_dim": 32,
    },
    "lsd_decode_steps": 1, "eos_threshold": -1.0, "model_id": None,
    "prefix_sinks": {"speaker_wavs": {}}, "cfg_null_audio_empty": True,
}


def get(revision, path):
    print(path, flush=True)
    with urllib.request.urlopen(f"{REPO}/{revision}/{NAME}/{path}") as reply:
        return reply.read()


def tensors(data):
    size = struct.unpack("<Q", data[:8])[0]
    for name, info in json.loads(data[8 : 8 + size]).items():
        if name != "__metadata__":
            begin, end = info["data_offsets"]
            yield name, info["dtype"], info["shape"], data[8 + size + begin : 8 + size + end]


def halves(data):
    values = array.array("f", data)
    if sys.byteorder == "big":
        values.byteswap()
    return struct.pack(f"<{len(values)}e", *values)


def pack_model(data):
    header, blob, at = {}, [], 0
    for name, dtype, shape, raw in tensors(data):
        if name.startswith(UNUSED):
            continue
        if dtype == "F32" and len(shape) > 1 and len(raw) > 4096:
            dtype, raw = "F16", halves(raw)
        header[name] = {"dtype": dtype, "shape": shape, "data_offsets": [at, at + len(raw)]}
        blob.append(raw)
        at += len(raw)
    head = json.dumps(header, separators=(",", ":")).encode()
    head += b" " * (-len(head) % 8)
    return struct.pack("<Q", len(head)) + head + b"".join(blob)


def pack_voice(data):
    parts = {name: (dtype, shape, raw) for name, dtype, shape, raw in tensors(data)}
    layers = sum(name.endswith("/cache") for name in parts)
    out = []
    for layer in range(layers):
        prefix = f"transformer.layers.{layer}.self_attn/"
        dtype, (two, batch, capacity, heads, width), raw = parts[prefix + "cache"]
        used = struct.unpack("<q", parts[prefix + "offset"][2][:8])[0]
        assert two == 2 and batch == 1 and used <= capacity and dtype in ("F32", "F16"), (dtype, used, capacity)
        plane = len(raw) // 2
        for start in (0, plane):
            part = raw[start : start + plane // capacity * used]
            out.append(halves(part) if dtype == "F32" else part)
    return struct.pack("<4I", layers, used, heads, width) + b"".join(out)


def varint(data, at):
    value = shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 127) << shift
        shift += 7
        if byte < 128:
            return value, at


def fields(data):
    at = 0
    while at < len(data):
        tag, at = varint(data, at)
        kind = tag & 7
        if kind == 0:
            value, at = varint(data, at)
        else:
            size, at = (8, at) if kind == 1 else (4, at) if kind == 5 else varint(data, at)
            value = data[at : at + size]
            at += size
        yield tag >> 3, value


def pack_tokens(data):
    lines = []
    for field, value in fields(data):
        if field == 1:
            piece = dict(fields(value))
            normal = piece.get(3, 1) == 1
            lines.append(f"{struct.unpack('<f', piece[2])[0] if normal else '-'}\t{piece[1].decode()}\n")
    return "".join(lines).encode()


def main():
    target = sys.argv[1]
    os.makedirs(os.path.join(target, "voices"), exist_ok=True)

    def write(name, data):
        with open(os.path.join(target, name), "wb") as file:
            file.write(data)

    write("config.json", json.dumps(CONFIG, indent=1).encode())
    write("tokens.txt", pack_tokens(get(TOKENS, "tokenizer.model")))
    write("model.safetensors", pack_model(get(MODEL, "model.safetensors")))
    print(VOICES, flush=True)
    with urllib.request.urlopen(VOICES) as reply:
        voices = reply.read()
    if hashlib.sha256(voices).hexdigest() != VOICES_SHA256:
        sys.exit("The voices are not the expected ones")
    with zipfile.ZipFile(io.BytesIO(voices)) as archive:
        for name in archive.namelist():
            write(f"voices/{os.path.basename(name)}", archive.read(name))


main()
