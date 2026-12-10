# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Check the production VS remapper with SPIRV-Tools and optional local LibPack corpora."""

import argparse
import collections
import concurrent.futures
import ctypes
import json
import mmap
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / 'android/tests/vk/shaders/libpack_vsdepth_remap.vert.spvasm'
GLSL_IMPORT = struct.unpack('<4I', b'GLSL.std.450\0'.ljust(16, b'\0'))


def instructions(words):
    at = 5
    while at < len(words):
        count, opcode = words[at] >> 16, words[at] & 0xffff
        assert 0 < count <= len(words) - at, f'invalid instruction at word {at}'
        yield opcode, tuple(words[at + 1:at + count])
        at += count


def words(blob):
    return struct.unpack(f'<{len(blob) // 4}I', blob)


def check_delta(original, changed, reduced):
    """Removing the expected additions must reproduce every original instruction in order."""
    before, after = words(original), words(changed)
    assert before[:3] == after[:3] and before[4] == after[4]
    assert before[3] < after[3] <= 0x3fffff
    original_ops = list(instructions(before))
    existing_glsl = [a[0] for op, a in original_ops if op == 11 and a[1:] == GLSL_IMPORT]
    assert len(existing_glsl) <= 1
    added_import = not existing_glsl
    glsl = before[3] if added_import else existing_glsl[0]
    patch = iter(instructions(after))
    current = next(patch, None)
    entry = function = exits = 0
    added_types = set()
    literals = {}
    decorations = []
    arithmetic = []
    for old in original_ops:
        op, operands = old
        if op == 14 and added_import:
            assert current == (11, (glsl, *GLSL_IMPORT)), 'expected one new GLSL import before OpMemoryModel'
            current = next(patch, None)
        if op == 15:
            entry = operands[1]
        if op == 54:
            function = operands[1]
        if op == 43:
            literals[operands[1]] = operands[2]
        while current != old:
            assert current is not None, 'original instructions were removed or reordered'
            new_op, a = current
            if not function or op == 54:
                assert new_op in (21, 32, 43, 71), f'unexpected global opcode {new_op}'
                if new_op == 43:
                    literals[a[1]] = a[2]
                elif new_op == 71:
                    assert a[1:] == (42,), 'unexpected new decoration'
                    decorations.append(a[0])
                else:
                    assert new_op not in added_types, 'duplicate new type'
                    added_types.add(new_op)
                current = next(patch, None)
            else:
                assert op == 253 and function == entry, 'extra instructions outside entry return'
                seq = [current] + [next(patch, None) for _ in range(6)]
                assert all(seq) and tuple(opcode for opcode, _ in seq) == (65, 65, 61, 61, 133, 12, 62)
                zp, wp, z, w, mul, fma, store = (args for _, args in seq)
                assert zp[2:4] == wp[2:4] and literals[zp[3]] == 0
                assert literals[zp[4]] == 2 and literals[wp[4]] == 3
                assert z[2] == zp[1] and w[2] == wp[1]
                assert mul[2] == w[1] and literals[mul[3]] == 0x3f000000
                assert fma[2:] == (glsl, 50, z[1], mul[3], mul[1]) and store == (zp[1], fma[1])
                arithmetic.extend((mul[1], fma[1]))
                current = next(patch, None)
                exits += 1
        if op == 56:
            function = 0
        current = next(patch, None)
    assert current is None and 0 < exits <= 64, 'missing entry return patch'
    assert decorations == ([] if reduced else arithmetic), 'precision decorations differ'
    return exits, added_import


def make_remapper(temp):
    source = temp / 'remap.c'
    source.write_text('''
#include <stdlib.h>
#include "spirv_vs_depth.h"
const char *patch(const uint32_t *spv, size_t bytes, int reduced, uint32_t **out, size_t *out_bytes) {
    return s2a_spirv_vs_depth(spv, bytes, reduced, out, out_bytes);
}
void release(void *p) { free(p); }
''')
    lib = temp / 'remap.so'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-O2', '-shared', '-fPIC', '-I', ROOT / 'android/native/direct',
                    source, '-o', lib], check=True)
    dll = ctypes.CDLL(str(lib))
    dll.patch.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int,
                          ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_size_t)]
    dll.patch.restype = ctypes.c_char_p
    dll.release.argtypes = [ctypes.c_void_p]
    dll.release.restype = None

    def remap(original, reduced=False):
        output, size = ctypes.c_void_p(), ctypes.c_size_t()
        refusal = dll.patch(original, len(original), reduced, ctypes.byref(output), ctypes.byref(size))
        if refusal:
            assert not output and size.value == 0
            return refusal.decode(), None
        try:
            return None, ctypes.string_at(output, size.value)
        finally:
            dll.release(output)
    return remap


def validate(blob):
    subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', '-'], input=blob, check=True)


def fixture_check(remap, temp):
    binary = temp / 'fixture.spv'
    subprocess.run(['spirv-as', '--target-env', 'vulkan1.1', FIXTURE, '-o', binary], check=True)
    raw = binary.read_bytes()
    original_text = FIXTURE.read_text()
    no_glsl_text = '\n'.join(line for line in original_text.splitlines() if 'OpExtInstImport' not in line)
    memory_model = next(line for line in no_glsl_text.splitlines() if 'OpMemoryModel' in line)
    other_import = ('               OpExtension "SPV_KHR_non_semantic_info"\n'
                    '      %debug = OpExtInstImport "NonSemantic.Shader.DebugInfo.100"')

    def assemble(name, text):
        source = temp / f'{name}.spvasm'
        target = temp / f'{name}.spv'
        source.write_text(text)
        subprocess.run(['spirv-as', '--target-env', 'vulkan1.1', source, '-o', target], check=True)
        return target.read_bytes()

    fixtures = (
        ('no-glsl', assemble('no-glsl', no_glsl_text), True),
        ('existing-glsl', raw, False),
        ('other-import', assemble('other-import', no_glsl_text.replace(memory_model, other_import + '\n' + memory_model)), True),
    )
    for name, blob, added_import in fixtures:
        validate(blob)
        for reduced in (False, True):
            reason, patched = remap(blob, reduced)
            assert reason is None, f'{name} reduced={reduced}: expected remap, got {reason}'
            assert check_delta(blob, patched, reduced) == (2, added_import)
            validate(patched)

    entry = next(line for line in no_glsl_text.splitlines() if 'OpEntryPoint' in line)
    rejected = (
        ('duplicate-glsl', original_text.replace(memory_model,
         '       %duplicate = OpExtInstImport "GLSL.std.450"\n' + memory_model), 'vsdepth_glsl_import'),
        ('missing-memory-model', no_glsl_text.replace(memory_model, ''), 'vsdepth_memory_model'),
        ('duplicate-memory-model', no_glsl_text.replace(memory_model, memory_model + '\n' + memory_model), 'vsdepth_memory_model'),
        ('late-memory-model', no_glsl_text.replace(memory_model, '').replace(entry, entry + '\n' + memory_model), 'vsdepth_memory_model'),
        ('early-memory-model', no_glsl_text.replace(memory_model, memory_model + '\n' + other_import), 'vsdepth_memory_model'),
    )
    for name, text, reason in rejected:
        blob = assemble(name, text)
        for reduced in (False, True):
            assert remap(blob, reduced) == (reason, None), name

    # Two six-ID epilogues, four declarations, and one import.
    limited = list(words(fixtures[0][1]))
    for reduced in (False, True):
        limited[3] = 0x3fffff - 17
        reason, patched = remap(struct.pack(f'<{len(limited)}I', *limited), reduced)
        assert reason is None and words(patched)[3] == 0x3fffff
        limited[3] += 1
        assert remap(struct.pack(f'<{len(limited)}I', *limited), reduced) == ('vsdepth_id_limit', None)
    print('PASS synthetic VS: 6 Vulkan 1.1 rewrites, 2 bound-edge rewrites and 12 refusals', flush=True)


def original_epilogue(blob):
    """Spot the straight-line half/Fma/store idiom at an original Position.z write."""
    module = list(instructions(words(blob)))
    blocks = {a[0] for op, a in module if op == 72 and a[1:] == (0, 11, 0)}
    output_ptrs = {a[0] for op, a in module if op == 32 and a[1] == 3 and a[2] in blocks}
    output_vars = {a[1] for op, a in module if op == 59 and a[0] in output_ptrs}
    constants = {a[1]: a[2] for op, a in module if op == 43 and len(a) == 3}
    glsl = {a[0] for op, a in module if op == 11 and a[1:] == GLSL_IMPORT}
    fmas = {a[1] for op, a in module if op == 12 and len(a) == 7 and a[2] in glsl
            and a[3] == 50 and constants.get(a[5]) == 0x3f000000}
    z_ptrs = {a[1] for op, a in module if op in (65, 66) and len(a) == 5 and a[2] in output_vars
              and constants.get(a[3]) == 0 and constants.get(a[4]) == 2}
    return any(op == 62 and a[0] in z_ptrs and a[1] in fmas for op, a in module)


def corpus_check(remap, label, directory, expected, workers, reduced):
    index = (directory / 'lib.idx').read_bytes()
    records, shards = struct.unpack_from('<II', index, 12)
    assert index[:8] == b'S2ALIB\0\0' and len(index) == 48 + shards * 16 + records * 24
    mappings = []
    try:
        for i in range(shards):
            with (directory / f'lib.{i:03d}.pak').open('rb') as f:
                mappings.append(mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ))
        stage = {}
        spirv = {}
        for key, kind, low, high, size, offset in struct.iter_unpack('<QBBHIQ', index[48 + shards * 16:]):
            shard = low | (high << 8)
            assert offset + size <= len(mappings[shard])
            if kind == 1:
                stage[key] = json.loads(mappings[shard][offset:offset + size])['stage']
            if kind == 52:
                spirv[key] = (shard, offset, size)
        unique = dict.fromkeys(spirv[k] for k in spirv if stage[k] == 'vs')
        assert len(unique) == expected, f'{label}: expected {expected}, found {len(unique)}'

        def check(item):
            i, (shard, offset, size) = item
            original = mappings[shard][offset:offset + size]
            sampled = i % max(1, expected // 64) == 0
            if sampled:
                assert not original_epilogue(original), f'{label} module {i}: original has remap idiom'
            reason, patched = remap(original, reduced)
            assert reason is None, f'{label} module {i}: {reason}'
            try:
                exits, added_import = check_delta(original, patched, reduced)
                validate(patched)
            except (AssertionError, subprocess.CalledProcessError) as exc:
                raise AssertionError(f'{label} module {i}: {exc}') from exc
            return 'inserted_glsl' if added_import else 'existing_glsl', sampled, exits

        counts = collections.Counter()
        sampled = exits = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            for i, (reason, sample, count) in enumerate(pool.map(check, enumerate(unique)), start=1):
                counts[reason] += 1
                sampled += sample
                exits += count
                if i % 2000 == 0:
                    print(f'{label} progress {i}/{expected}', flush=True)
        print(f'{label} modules={expected} patched_returns={exits} original_samples={sampled} '
              f'histogram={dict(counts)}', flush=True)
    finally:
        for m in mappings:
            m.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--libpack', action='append', nargs=3, metavar=('LABEL', 'EXPECTED', 'DIR'), default=[])
    parser.add_argument('--workers', type=int, default=4)
    parser.add_argument('--reduced-precision', action='store_true', help='validate this precision mode in the corpus')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='s2a-vsdepth-') as name:
        temp = Path(name)
        remap = make_remapper(temp)
        fixture_check(remap, temp)
        for label, expected, directory in args.libpack:
            corpus_check(remap, label, Path(directory), int(expected), args.workers, args.reduced_precision)
        if args.libpack:
            print(f'VS_DEPTH_CORPUS_OK modules={sum(int(expected) for _, expected, _ in args.libpack)}',
                  flush=True)


if __name__ == '__main__':
    main()
