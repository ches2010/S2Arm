#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Test the production fast table with host shader stubs and temporary source fault controls."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import host_link

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "android/core-link"))
import link_symbols

REL = Path("android/native/gfx_plat/nvk_shader.c")
PROBES = r"""
unsigned test_last_bucket_bytes(void) { return sizeof g_last_tab->e[0]; }
unsigned test_last_bucket_scans(void) { return test_last_scans; }
int test_last_aligned(void) {
    return g_last_tab && !((uintptr_t)g_last_tab & 63) && !((uintptr_t)g_last_tab->e & 63);
}
void test_last_retire(const struct rp_prog *p) { lib_entry_retire(p); }
const struct rp_prog *test_last_failed(void) { return &g_prog_failed_mark; }
"""
CURRENT = r"""
uint64_t test_last_bad_gen(void) {
    return atomic_load_explicit(&g_lib_bad_gen, memory_order_acquire);
}
const struct rp_prog *test_last_find(uint64_t key, uint64_t session, uint64_t generation) {
    return last_find(key, session, generation, test_last_bad_gen());
}
void test_last_put(uint64_t key, uint64_t session, uint64_t generation, uint64_t bad_gen, const struct rp_prog *p) {
    last_put(key, session, generation, bad_gen, p);
}
"""
BASELINE = r"""
uint64_t test_last_bad_gen(void) { return 0; }
const struct rp_prog *test_last_find(uint64_t key, uint64_t session, uint64_t generation) {
    const struct last_ent *e = last_find(key, session, generation);
    return e ? e->prog : NULL;
}
void test_last_put(uint64_t key, uint64_t session, uint64_t generation, uint64_t bad_gen, const struct rp_prog *p) {
    (void)bad_gen;
    last_put(key, session, generation, p);
}
"""


def replace(source, old, new):
    if source.count(old) != 1:
        raise SystemExit(f"test anchor count {source.count(old)}: {old}")
    return source.replace(old, new)


def instrument(source, baseline):
    bucket = "    struct last_ent *b = " + ("g_last_tab" if baseline else "t") + "->e["
    source = replace(source, bucket, "    test_last_scans++;\n" + bucket)
    if not baseline:
        for slow in ("    int rc = resolve_slow(q, out, &pc, stages, nst, group);",
                     "    int rc = resolve_compute_slow(out, &pc);"):
            source = replace(source, slow, "    test_last_before_slow();\n" + slow)
    return ("static unsigned test_last_scans;\nvoid test_last_before_slow(void);\n" + source
            + PROBES + (BASELINE if baseline else CURRENT))


def show(result):
    print(result.stdout, end="", flush=True)
    print(result.stderr, end="", file=sys.stderr, flush=True)


def expect_red(result, want):
    if result.returncode != 1 or f"FAIL: {want}" not in result.stderr:
        show(result)
        raise SystemExit(f"expected assertion: {want}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT / REL)
    parser.add_argument("--baseline", action="store_true")
    parser.add_argument("--sanitize", choices=["address,undefined", "thread"])
    parser.add_argument("--no-mutations", action="store_true")
    args = parser.parse_args()

    ndk = link_symbols.find_ndk()
    if ndk is None:
        raise SystemExit("requires NDK 29.0.14206865")
    tag = "darwin-x86_64" if sys.platform == "darwin" else "linux-x86_64"
    sysinc = ndk / "toolchains/llvm/prebuilt" / tag / "sysroot/usr/include"
    if not (sysinc / "vulkan/vulkan.h").is_file():
        raise SystemExit("NDK Vulkan headers missing")

    native = ROOT / "android/native"
    gfx = ROOT / "graphics/nvn"
    inc = (ROOT / "runtime/include", native, native / "nvn", native / "direct", gfx,
           gfx / "replay", gfx / "gfx/nvn", gfx / "gfx/nvn/include", ROOT / "android/tests/vkhost", native / "gfx_plat")
    libs = [gfx / "replay/nvn_unimpl.c", gfx / "replay/rp_state.c", native / "nvn/nvn_vk_compute_request.c",
            native / "nvn/nvn_vk_prog_warm.c", ROOT / "runtime/src/direct_host.c", ROOT / "runtime/src/s2a_sha256.c"]
    libs += [native / "direct" / name for name in ("source_store.c", "control.c", "input_identity.c",
                                                   "texture_facts.c", "json.c", "compile_request.c")]
    strip = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
    flags = [os.environ.get("CC", "cc"), "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-parameter", "-ffunction-sections", "-fdata-sections", "-pthread"]
    if sys.platform != "darwin":
        flags += ["-D_GNU_SOURCE"]
    if args.sanitize:
        flags += [f"-fsanitize={args.sanitize}", "-fno-sanitize-recover=all"]
    source = args.source.read_text()
    out = ROOT / "build/nvk-shader-last-tab-test"
    out.mkdir(parents=True, exist_ok=True)
    tempfile.tempdir = str(out)
    with tempfile.TemporaryDirectory() as d:
        tmp = Path(d)
        include = tmp / "include"
        include.mkdir()
        for name in ("vulkan", "vk_video"):
            (include / name).symlink_to(sysinc / name)
        flags += ["-I" + str(p) for p in (include, *inc)]

        def build(src):
            c, exe = tmp / "nvk_shader.c", tmp / "test"
            c.write_text(instrument(src, args.baseline))
            files = (ROOT / "android/tests/nvk_shader_last_tab_test.c", c, *libs)
            host_link.run(flags + [str(p) for p in files] + [strip, "-lm", "-o", str(exe)],
                          check=True, cwd=str(ROOT), timeout=150)
            return exe

        def run(exe, *test_args):
            return subprocess.run([str(exe), *test_args], cwd=ROOT, capture_output=True, text=True, timeout=90)

        exe = build(source)
        if args.baseline:
            result = run(exe, "--baseline")
            expect_red(result, "one_aligned_cache_line")
            expect_red(result, "mru_skips_bucket")
            print("【负对照开始】", flush=True)
            show(result)
            print("【负对照结束】")
            return
        for test_args in ((), ("--check",)):
            result = run(exe, *test_args)
            show(result)
            if result.returncode:
                raise SystemExit(result.returncode)
        if args.sanitize or args.no_mutations:
            return

        print("【负对照开始】", flush=True)
        for old, new, want in [
            ("    atomic_fetch_add_explicit(&g_lib_bad_gen, 1, memory_order_release);", "",
             "retire_advances_generation"),
            ("    if (atomic_load_explicit(&g_lib_bad_gen, memory_order_acquire) != bad_gen0) return;", "",
             "mid_slow_gen_discards_graphics_put"),
            ("    t->hot_prog = NULL;", "", "session_clears_hot"),
            ("    memset(t->e, 0, sizeof t->e);", "", "session_clears_buckets"),
            ("        if (bad) return;", "        (void)bad;", "retired_program_cannot_be_reinserted"),
        ]:
            result = run(build(replace(source, old, new)))
            expect_red(result, want)
            print(f"变异命中 {want}", flush=True)
        print("【负对照结束】")


if __name__ == "__main__":
    main()
