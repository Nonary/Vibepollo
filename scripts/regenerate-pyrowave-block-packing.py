#!/usr/bin/env python3
"""Refresh one of the vendored PyroWave encoder shaders.

Block packing uses glslangValidator and spirv-opt. Wavelet quantization and
rate analysis use glslc. All programs require spirv-val on PATH.
All other SPIR-V programs and every reflection byte are preserved; only their
bank offsets move. Descriptor bindings, push constants and specialization
constants remain unchanged. Full slangmosh regeneration is also supported.
Use --shaders PATH to update a host's vendored bank without replacing its other
programs with the client's variants.
"""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parent.parent
    default_shaders = root / "pyrowave/pyrowave/shaders"
    if not default_shaders.is_dir():
        default_shaders = root / "third-party/pyrowave/pyrowave/shaders"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shaders", type=Path, default=default_shaders)
    parser.add_argument("--program", choices=("block_packing", "wavelet_quant", "analyze_rate_control"), default="block_packing")
    args = parser.parse_args()
    shaders = args.shaders.resolve()
    program = args.program
    header = shaders / "slangmosh.hpp"
    text = header.read_text()
    bank_match = re.search(r"static const uint32_t spirv_bank\[\] =\s*\{(.*?)\n\};", text, re.S)
    if not bank_match:
        raise RuntimeError("Unrecognized slangmosh bank format")
    words = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)", bank_match[1])]
    program_pattern = rf"this->{program} = device\.request_program\(spirv_bank \+ (\d+), (\d+), &layout\);"
    entries = list(re.finditer(program_pattern, text))
    if len(entries) != 1:
        raise RuntimeError(f"Expected exactly one {program} shader")
    entry = entries[0]
    begin, byte_size = int(entry[1]), int(entry[2])
    if byte_size % 4 or begin < 0 or begin + byte_size // 4 > len(words):
        raise RuntimeError(f"Invalid {program} bank range")
    end = begin + byte_size // 4
    if words[begin] != 0x07230203:
        raise RuntimeError(f"{program} bank range is not SPIR-V")
    with tempfile.TemporaryDirectory(prefix="pyrowave-shader-") as directory:
        binary = Path(directory) / f"{program}.spv"
        source = shaders / f"{program}.comp"
        if program != "block_packing":
            subprocess.run(["glslc", "-O", "--target-env=vulkan1.1", f"-I{shaders}",
                            str(source), "-o", str(binary)], check=True)
        else:
            unoptimized = Path(directory) / "block-packing-unoptimized.spv"
            subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.1", "-g0",
                            f"-I{shaders}", str(source), "-o", str(unoptimized)], check=True)
            # glslang -Os currently folds the tail's uint8_t(0) to OpConstant uchar
            # without Int8 capability, which is illegal with storage8 alone. These
            # passes inline and remove local temporaries while retaining the valid
            # 32-bit-zero-to-8-bit-storage conversion and existing feature contract.
            # Some glslang builds without integrated SPIRV-Tools leave debug metadata
            # even with -g0. Strip it explicitly before assigning final IDs so those
            # builds produce the same embedded program as optimizer-enabled glslang.
            subprocess.run(["spirv-opt", "--target-env=vulkan1.1",
                            "--inline-entry-points-exhaustive", "--eliminate-dead-functions",
                            "--eliminate-local-single-block", "--eliminate-local-single-store",
                            "--eliminate-dead-code-aggressive", "--scalar-replacement=0",
                            "--ssa-rewrite", "--combine-access-chains",
                            "--eliminate-dead-code-aggressive", "--strip-debug", "--compact-ids",
                            str(unoptimized), "-o", str(binary)], check=True)
        subprocess.run(["spirv-val", "--target-env", "vulkan1.1", str(binary)], check=True)
        data = binary.read_bytes()
    shader_words = struct.unpack(f"<{len(data) // 4}I", data)
    # Preserve the eight-word row alignment of every later embedded program.
    # Unreferenced zero words after this program avoid rewriting the entire
    # remaining bank merely because this shader's word count changed.
    alignment_words = ((end - begin) - len(shader_words)) % 8
    word_delta = len(shader_words) + alignment_words - (end - begin)
    words[begin:end] = [*shader_words, *([0] * alignment_words)]

    # Rewrite every later program/shader pointer, including variant aliases.
    replacements = []
    offset_pattern = r"spirv_bank \+ (\d+), (\d+)"
    for pointer in re.finditer(offset_pattern, text):
        offset, size = int(pointer[1]), int(pointer[2])
        if pointer.start() >= entry.start() and pointer.end() <= entry.end():
            replacements.append((pointer.start(), pointer.end(), f"spirv_bank + {begin}, {len(data)}"))
        elif offset >= end:
            replacements.append((pointer.start(), pointer.end(), f"spirv_bank + {offset + word_delta}, {size}"))
        elif offset < end and offset + size // 4 > begin:
            raise RuntimeError(f"Another shader overlaps the {program} bank range")
    rows = "\n" + "\n".join(
        "\t" + ", ".join(f"0x{x:08x}u" for x in words[i:i + 8]) + ","
        for i in range(0, len(words), 8))
    replacements.append((bank_match.start(1), bank_match.end(1), rows))
    for start, stop, replacement in sorted(replacements, reverse=True):
        text = text[:start] + replacement + text[stop:]
    header.write_text(text)


if __name__ == "__main__":
    main()
