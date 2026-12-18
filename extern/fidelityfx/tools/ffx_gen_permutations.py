#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# Build-time generator of FidelityFX SDK v1.1.4 Vulkan shader permutation headers for OpenMW.
#
# Replaces the Windows-only FidelityFX_SC.exe for the GLSL path. Adapted from ffx_sc_native.py in
# FidelityFX-SDK-Linux (https://github.com/ychwch/FidelityFX-SDK-Linux, MIT, commit 2c90b7f): the SPIR-V
# reflection rules (including "a storage buffer whose block has a NonWritable member is an SRV", the rule
# SPIRV-Reflect applies inside FidelityFX_SC.exe) and the generated header layout come from there.
# Changes for OpenMW: deterministic output, #pragma once, permutations deduplicated by their preprocessed
# source before compiling (glslangValidator -E), wave64 / 16-bit header sets emitted as aliases where the
# SPIR-V would be identical or the table is never selected, --alias to map option values onto other
# permutations without compiling them, and a summary of the SPIR-V capabilities used.
#
# For one pass shader this writes, into --output:
#   <name>_permutations.h, <name>_wave64_permutations.h, <name>_16bit_permutations.h,
#   <name>_wave64_16bit_permutations.h, and one <name>[_16bit]_<md5>.h per unique SPIR-V blob.
#
# Wave64: for GLSL the SDK compiles the wave32 and wave64 sets with identical arguments (the wave size is a
# pipeline-creation property, VkPipelineShaderStageRequiredSubgroupSizeCreateInfo), so the SPIR-V is identical
# and the wave64 header just aliases the wave32 tables.
#
# 16-bit: --fp16 compile builds the FFX_HALF=1 set; --fp16 alias makes the 16-bit names refer to the FFX_HALF=0
# tables. Use alias only for passes whose blob accessor never reads the 16-bit tables.

import argparse
import hashlib
import itertools
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

# --------------------------------------------------------------------------------------------------
# SPIR-V reflection (after ffx_sc_native.py)
# --------------------------------------------------------------------------------------------------

OP_CAPABILITY = 17
OP_EXTENSION = 10
OP_ENTRY_POINT = 15
OP_NAME = 5
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLER = 26
OP_TYPE_SAMPLED_IMAGE = 27
OP_TYPE_ARRAY = 28
OP_TYPE_RUNTIME_ARRAY = 29
OP_TYPE_STRUCT = 30
OP_TYPE_POINTER = 32
OP_CONSTANT = 43
OP_SPEC_CONSTANT = 50
OP_VARIABLE = 59
OP_DECORATE = 71
OP_MEMBER_DECORATE = 72
OP_TYPE_ACCELERATION_STRUCTURE = 5341

DECORATION_NON_WRITABLE = 24
DECORATION_BINDING = 33
DECORATION_DESCRIPTOR_SET = 34

STORAGE_UNIFORM_CONSTANT = 0
STORAGE_UNIFORM = 2
STORAGE_STORAGE_BUFFER = 12

CAPABILITY_NAMES = {
    0: "Matrix", 1: "Shader", 9: "Float16", 10: "Float64", 11: "Int64", 12: "Int64Atomics", 22: "Int16",
    25: "ImageGatherExtended", 39: "Int8", 43: "Sampled1D", 44: "Image1D", 46: "SampledBuffer", 47: "ImageBuffer",
    49: "StorageImageExtendedFormats", 50: "ImageQuery", 51: "DerivativeControl", 55: "StorageImageReadWithoutFormat",
    56: "StorageImageWriteWithoutFormat", 61: "GroupNonUniform", 62: "GroupNonUniformVote",
    63: "GroupNonUniformArithmetic", 64: "GroupNonUniformBallot", 65: "GroupNonUniformShuffle",
    66: "GroupNonUniformShuffleRelative", 67: "GroupNonUniformClustered", 68: "GroupNonUniformQuad",
    4433: "StorageBuffer16BitAccess", 4434: "UniformAndStorageBuffer16BitAccess", 4435: "StoragePushConstant16",
    4436: "StorageInputOutput16", 5301: "ShaderNonUniform",
}

RESOURCE_KINDS = [
    # key, tag used in symbol names, PermutationInfo field prefix
    ("cbv", "CBV", "constantBuffer", "numConstantBuffers"),
    ("srv_tex", "TextureSRV", "srvTexture", "numSRVTextures"),
    ("uav_tex", "TextureUAV", "uavTexture", "numUAVTextures"),
    ("srv_buf", "BufferSRV", "srvBuffer", "numSRVBuffers"),
    ("uav_buf", "BufferUAV", "uavBuffer", "numUAVBuffers"),
    ("sampler", "Sampler", "sampler", "numSamplers"),
    ("rt_as", "RTAccelerationStructure", "rtAccelerationStructure", "numRTAccelerationStructures"),
]


def _spirv_string(words, start):
    data = b"".join(struct.pack("<I", w) for w in words[start:])
    return data.split(b"\x00", 1)[0].decode("utf-8", errors="replace")


def reflect_spirv(blob):
    """Return (resources dict, capability names, entry point names)."""
    words = struct.unpack_from("<%dI" % (len(blob) // 4), blob)
    if not words or words[0] != 0x07230203:
        raise ValueError("bad SPIR-V magic")

    names, decorations, variables, pointers, types, constants = {}, {}, {}, {}, {}, {}
    non_writable_member_structs = set()
    capabilities, entry_points = [], []

    pos = 5
    while pos < len(words):
        opcode = words[pos] & 0xFFFF
        count = words[pos] >> 16
        if count == 0:
            break
        ops = words[pos + 1: pos + count]
        if opcode == OP_CAPABILITY:
            capabilities.append(CAPABILITY_NAMES.get(ops[0], "Capability%d" % ops[0]))
        elif opcode == OP_ENTRY_POINT and len(ops) >= 3:
            entry_points.append(_spirv_string(ops, 2))
        elif opcode == OP_NAME and len(ops) >= 2:
            s = _spirv_string(ops, 1)
            if s:
                names[ops[0]] = s
        elif opcode == OP_DECORATE and len(ops) >= 2:
            decorations.setdefault(ops[0], {})[ops[1]] = ops[2] if len(ops) >= 3 else None
        elif opcode == OP_MEMBER_DECORATE and len(ops) >= 3:
            if ops[2] == DECORATION_NON_WRITABLE:
                non_writable_member_structs.add(ops[0])
        elif opcode == OP_VARIABLE and len(ops) >= 3:
            variables[ops[1]] = (ops[0], ops[2])
        elif opcode == OP_TYPE_POINTER and len(ops) >= 3:
            pointers[ops[0]] = (ops[1], ops[2])
        elif opcode == OP_TYPE_IMAGE and len(ops) >= 7:
            types[ops[0]] = ("image", ops[6])
        elif opcode == OP_TYPE_SAMPLED_IMAGE and len(ops) >= 2:
            types[ops[0]] = ("sampled_image",)
        elif opcode == OP_TYPE_SAMPLER:
            types[ops[0]] = ("sampler",)
        elif opcode == OP_TYPE_STRUCT:
            types[ops[0]] = ("struct",)
        elif opcode == OP_TYPE_ARRAY and len(ops) >= 3:
            types[ops[0]] = ("array", ops[1], ops[2])
        elif opcode == OP_TYPE_RUNTIME_ARRAY and len(ops) >= 2:
            types[ops[0]] = ("runtime_array", ops[1])
        elif opcode == OP_TYPE_ACCELERATION_STRUCTURE:
            types[ops[0]] = ("accel",)
        elif opcode in (OP_CONSTANT, OP_SPEC_CONSTANT) and len(ops) >= 3:
            constants[ops[1]] = ops[2]
        pos += count

    def classify(type_id):
        info = types.get(type_id)
        if info is None:
            return "unknown"
        if info[0] == "image":
            return "storage_image" if info[1] == 2 else "sampled_image"
        if info[0] in ("array", "runtime_array"):
            return classify(info[1])
        return info[0]

    res = {k[0]: [] for k in RESOURCE_KINDS}
    for var_id, (ptr_type, storage) in variables.items():
        decos = decorations.get(var_id, {})
        if DECORATION_BINDING not in decos or ptr_type not in pointers:
            continue
        binding = decos[DECORATION_BINDING]
        dset = decos.get(DECORATION_DESCRIPTOR_SET, 0) or 0
        name = names.get(var_id, "")
        pointee = pointers[ptr_type][1]
        count, element = 1, pointee
        info = types.get(pointee)
        if info and info[0] == "array":
            count, element = constants.get(info[2], 1), info[1]
        elif info and info[0] == "runtime_array":
            count, element = 1, info[1]
        kind = classify(element)
        entry = (name, binding, max(count, 1), dset)
        if kind == "accel":
            res["rt_as"].append(entry)
        elif kind == "sampler":
            res["sampler"].append(entry)
        elif kind == "sampled_image":
            res["srv_tex"].append(entry)
        elif kind == "storage_image":
            res["uav_tex"].append(entry)
        elif storage == STORAGE_UNIFORM:
            res["cbv"].append(entry)
        elif storage == STORAGE_STORAGE_BUFFER:
            nonwritable = DECORATION_NON_WRITABLE in decos or element in non_writable_member_structs
            res["srv_buf" if nonwritable else "uav_buf"].append(entry)
    for k in res:
        res[k].sort(key=lambda e: (e[3], e[1], e[0]))
    return res, sorted(set(capabilities)), entry_points


# --------------------------------------------------------------------------------------------------
# Compilation
# --------------------------------------------------------------------------------------------------

def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        sys.stderr.write("command failed: %s\n%s%s" % (" ".join(cmd), p.stdout.decode(errors="replace"),
                                                         p.stderr.decode(errors="replace")))
        raise SystemExit(1)
    return p.stdout


class Generator:
    def __init__(self, args):
        self.args = args
        self.base_cmd = [args.glslang, "--target-env", args.target_env, "-S", "comp"]
        self.defines = ["-D" + d for d in args.define]
        self.includes = ["-I" + i for i in args.include]

    def preprocess(self, defines):
        # glslangValidator refuses -E together with --target-env/-V, so define the macros SPIR-V compilation
        # predefines; that keeps #ifdef VULKAN / GL_SPIRV branches distinct in the preprocessed text.
        cmd = [self.args.glslang, "-S", "comp", "-E", "-DVULKAN=100", "-DGL_SPIRV=100"]
        return run(cmd + self.defines + defines + self.includes + [self.args.shader])

    def compile(self, defines, tmpdir, tag):
        out = os.path.join(tmpdir, tag + ".spv")
        cmd = self.base_cmd + ["-V"] + (["-Os"] if self.args.optimize else []) + self.defines + defines + \
            self.includes + ["-o", out, self.args.shader]
        run(cmd)
        with open(out, "rb") as f:
            return f.read()

    def build_set(self, half, pool, tmpdir):
        """Compile one header set. Returns (keys -> blob index, unique blobs list)."""
        opts = self.args.perm
        aliases = self.args.alias_map
        combos = list(itertools.product(*[range(len(v)) for _, v in opts]))
        keyof = lambda combo: sum(vi << bit for bit, vi in enumerate(combo))  # 1 bit per binary option

        # Resolve --alias: a combo whose option value is aliased maps onto the combo with the target value.
        def canonical(combo):
            c = list(combo)
            for i, (name, values) in enumerate(opts):
                v = values[c[i]]
                if (name, v) in aliases:
                    c[i] = values.index(aliases[(name, v)])
            return tuple(c)

        real = sorted(set(canonical(c) for c in combos))
        defines_of = lambda c: ["-D%s=%s" % (opts[i][0], opts[i][1][vi]) for i, vi in enumerate(c)] + \
            ["-DFFX_HALF=%d" % half]

        # 1) Deduplicate by preprocessed source: identical preprocessed text compiles to identical SPIR-V.
        pre = dict(zip(real, pool.map(lambda c: hashlib.sha256(self.preprocess(defines_of(c))).hexdigest(), real)))
        groups = {}
        for c in real:
            groups.setdefault(pre[c], c)
        reps = sorted(set(groups.values()))
        # 2) Compile each distinct source once, then deduplicate by SPIR-V md5 (as FidelityFX_SC does).
        blobs = dict(zip(reps, pool.map(lambda c: self.compile(defines_of(c), tmpdir,
                                                               "h%d_%d" % (half, keyof(c))), reps)))
        unique, md5_index, key_to_index = [], {}, {}
        for c in reps:
            md5 = hashlib.md5(blobs[c]).hexdigest()
            if md5 not in md5_index:
                md5_index[md5] = len(unique)
                unique.append((md5, blobs[c]))
        for c in combos:
            key_to_index[keyof(c)] = md5_index[hashlib.md5(blobs[groups[pre[canonical(c)]]]).hexdigest()]
        stats = (len(combos), len(real), len(reps), len(unique))
        return key_to_index, unique, stats

    def write_blob_header(self, set_name, md5, blob):
        perm = "%s_%s" % (set_name, md5)
        res, caps, entries = reflect_spirv(blob)
        if entries != ["main"]:
            raise SystemExit("%s: unexpected SPIR-V entry points %s (the VK backend uses \"main\")" % (perm, entries))
        lines = ["// %s.h. Generated by OpenMW extern/fidelityfx/tools/ffx_gen_permutations.py." % perm,
                 "// SPIR-V capabilities: %s" % " ".join(caps), "#pragma once", ""]
        for key, tag, _, _ in RESOURCE_KINDS:
            items = res[key]
            if not items:
                continue
            lines.append("static const char* g_%s_%sResourceNames[] = { %s };" % (perm, tag, ", ".join('"%s"' % i[0] for i in items)))
            for idx, suffix in ((1, "Bindings"), (2, "Counts"), (3, "Sets")):
                lines.append("static const uint32_t g_%s_%sResource%s[] = { %s };" % (perm, tag, suffix, ", ".join(str(i[idx]) for i in items)))
            lines.append("")
        lines.append("static const uint32_t g_%s_size = %d;" % (perm, len(blob)))
        lines.append("static const unsigned char g_%s_data[] = {" % perm)
        for i in range(0, len(blob), 24):
            lines.append("    " + ",".join("0x%02x" % b for b in blob[i:i + 24]) + ",")
        lines.append("};")
        lines.append("")
        self.write(os.path.join(self.args.output, perm + ".h"), "\n".join(lines))
        return res, caps

    def write_set_header(self, set_name, key_to_index, unique):
        opts = self.args.perm
        lines = ["// %s_permutations.h. Generated by OpenMW extern/fidelityfx/tools/ffx_gen_permutations.py." % set_name,
                 "#pragma once", "#include <stdint.h>", ""]
        infos = []
        for md5, blob in unique:
            lines.append('#include "%s_%s.h"' % (set_name, md5))
            infos.append(self.write_blob_header(set_name, md5, blob))
        lines.append("")
        lines.append("typedef union %s_PermutationKey {" % set_name)
        lines.append("    struct {")
        for name, values in opts:
            lines.append("        uint32_t %s : 1;" % name)
        if not opts:
            lines.append("        uint32_t FFX_UNUSED_PERMUTATION_BIT : 1;")
        lines.append("    };")
        lines.append("    uint32_t index;")
        lines.append("} %s_PermutationKey;" % set_name)
        lines.append("")
        lines.append("typedef struct %s_PermutationInfo {" % set_name)
        lines.append("    const uint32_t       blobSize;")
        lines.append("    const unsigned char* blobData;")
        for _, _, prefix, count_field in RESOURCE_KINDS:
            lines.append("    const uint32_t  %s;" % count_field)
            lines.append("    const char**    %sNames;" % prefix)
            lines.append("    const uint32_t* %sBindings;" % prefix)
            lines.append("    const uint32_t* %sCounts;" % prefix)
            lines.append("    const uint32_t* %sSpaces;" % prefix)
        lines.append("} %s_PermutationInfo;" % set_name)
        lines.append("")
        size = 1 << len(opts)
        lines.append("static const uint32_t g_%s_IndirectionTable[] = { %s };" % (
            set_name, ", ".join(str(key_to_index[k]) for k in range(size))))
        lines.append("")
        lines.append("static const %s_PermutationInfo g_%s_PermutationInfo[] = {" % (set_name, set_name))
        for (md5, _), (res, _) in zip(unique, infos):
            perm = "%s_%s" % (set_name, md5)
            fields = ["g_%s_size" % perm, "g_%s_data" % perm]
            for key, tag, _, _ in RESOURCE_KINDS:
                if res[key]:
                    fields += [str(len(res[key]))] + ["g_%s_%sResource%s" % (perm, tag, s) for s in ("Names", "Bindings", "Counts", "Sets")]
                else:
                    fields += ["0", "0", "0", "0", "0"]
            lines.append("    { %s }," % ", ".join(fields))
        lines.append("};")
        lines.append("")
        self.write(os.path.join(self.args.output, set_name + "_permutations.h"), "\n".join(lines))
        caps = sorted(set(c for _, cs in infos for c in cs))
        return caps

    def write_alias_header(self, alias_name, target_name, why):
        lines = ["// %s_permutations.h. Generated by OpenMW extern/fidelityfx/tools/ffx_gen_permutations.py." % alias_name,
                 "// Alias of %s: %s" % (target_name, why),
                 "#pragma once",
                 '#include "%s_permutations.h"' % target_name,
                 "typedef %s_PermutationKey %s_PermutationKey;" % (target_name, alias_name),
                 "typedef %s_PermutationInfo %s_PermutationInfo;" % (target_name, alias_name),
                 "#define g_%s_IndirectionTable g_%s_IndirectionTable" % (alias_name, target_name),
                 "#define g_%s_PermutationInfo g_%s_PermutationInfo" % (alias_name, target_name), ""]
        self.write(os.path.join(self.args.output, alias_name + "_permutations.h"), "\n".join(lines))

    @staticmethod
    def write(path, text):
        # Only touch files whose content changed, so incremental builds stay incremental.
        try:
            with open(path, "r", encoding="utf-8") as f:
                if f.read() == text:
                    return
        except OSError:
            pass
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        os.replace(tmp, path)

    def run(self):
        a = self.args
        os.makedirs(a.output, exist_ok=True)
        report = []
        with tempfile.TemporaryDirectory(prefix=a.name + "_", dir=a.output) as tmpdir, \
                ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
            halves = [0, 1] if a.fp16 == "compile" else [0]
            for half in halves:
                set_name = a.name + ("_16bit" if half else "")
                key_to_index, unique, stats = self.build_set(half, pool, tmpdir)
                caps = self.write_set_header(set_name, key_to_index, unique)
                report.append("%s: %d keys, %d after aliases, %d distinct sources, %d blobs; caps: %s"
                              % (set_name, *stats, " ".join(caps)))
        self.write_alias_header(a.name + "_wave64", a.name, "GLSL wave64 SPIR-V is identical; wave size is set at pipeline creation")
        if a.fp16 == "compile":
            self.write_alias_header(a.name + "_wave64_16bit", a.name + "_16bit",
                                    "GLSL wave64 SPIR-V is identical; wave size is set at pipeline creation")
        else:
            why = "the blob accessor never selects the 16-bit table of this pass"
            self.write_alias_header(a.name + "_16bit", a.name, why)
            self.write_alias_header(a.name + "_wave64_16bit", a.name, why)
        if a.verbose:
            print("\n".join(report))


def parse_args(argv):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--glslang", required=True, help="path to glslangValidator")
    p.add_argument("--shader", required=True)
    p.add_argument("--name", required=True, help="base symbol name, e.g. ffx_fsr3upscaler_accumulate_pass")
    p.add_argument("--output", required=True)
    p.add_argument("--target-env", default="vulkan1.2")
    p.add_argument("--no-optimize", dest="optimize", action="store_false", help="do not pass -Os")
    p.add_argument("-D", dest="define", action="append", default=[], help="fixed define NAME=VALUE")
    p.add_argument("-I", dest="include", action="append", default=[])
    p.add_argument("--perm", action="append", default=[], help="binary permutation option NAME=v0,v1 (in key bit order)")
    p.add_argument("--alias", action="append", default=[], help="NAME=from:to, use the blob of value 'to' for value 'from'")
    p.add_argument("--fp16", choices=["compile", "alias"], default="compile")
    p.add_argument("--jobs", type=int, default=1)
    p.add_argument("--verbose", action="store_true")
    a = p.parse_args(argv)
    perms = []
    for spec in a.perm:
        name, values = spec.split("=", 1)
        values = values.split(",")
        if len(values) != 2:
            p.error("only binary permutation options are supported: %s" % spec)
        perms.append((name, values))
    a.perm = perms
    a.alias_map = {}
    for spec in a.alias:
        name, ft = spec.split("=", 1)
        f, t = ft.split(":", 1)
        a.alias_map[(name, f)] = t
    return a


if __name__ == "__main__":
    Generator(parse_args(sys.argv[1:])).run()
