#!/usr/bin/env python3
"""Probe actual history insertions without adding instrumentation to production."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
NVN = ROOT / "graphics/nvn/gfx/nvn"
TEST = ROOT / "android/tests/nvn_first_use_test.c"
INSERT = "static struct s2a_fu_slot *s2a_fu_insert(struct s2a_fu_slot *t, uint64_t k1, uint64_t k2) {"
EPOCH = "static uint64_t g_seen_cache_epoch;"
MUTANTS = (
    ("skip disabled", "if (g_rt_valid && frame == g_rt_frame && e->epoch == g_seen_cache_epoch &&",
     "if (0 && g_rt_valid && frame == g_rt_frame && e->epoch == g_seen_cache_epoch &&",
     "same-frame repeated MRT marks do not probe history"),
    ("storage omitted", "e->serial == serial && e->storage_key == storage_key && e->fmt == fmt",
     "e->serial == serial && e->fmt == fmt", "changed storage is recorded immediately"),
    ("format omitted", "e->serial == serial && e->storage_key == storage_key && e->fmt == fmt",
     "e->serial == serial && e->storage_key == storage_key", "changed format is recorded immediately"),
    ("serial omitted", "e->serial == serial && e->storage_key == storage_key && e->fmt == fmt",
     "e->storage_key == storage_key && e->fmt == fmt", "colliding serial is recorded immediately"),
    ("generation omitted", "e->epoch == g_seen_cache_epoch &&",
     "", "forward frame refreshes both tables"),
    ("full serial cached", "if (s && (!storage_key || m)) *e",
     "if (!storage_key || m) *e", "saturated serial table does not cache a partial mark"),
    ("full storage cached", "if (s && (!storage_key || m)) *e",
     "if (s) *e", "saturated storage table does not cache a partial mark"),
    ("generation wrap not cleared", "        memset(g_seen_cache, 0, sizeof g_seen_cache);",
     "", "epoch wrap invalidates numerically equal old entries"),
)


def replace_once(code, before, after):
    if code.count(before) != 1:
        raise SystemExit(f"mutation anchor missing or repeated: {before}")
    return code.replace(before, after)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitizer", choices=("address", "thread"))
    args = parser.parse_args()
    flags = [os.environ.get("CC", "cc"), "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-pthread", "-I", str(NVN), "-DS2A_TEST_RT_MARK_PROBE", "-DS2A_TEST_RT_MARK_EPOCH"]
    if args.sanitizer:
        flags += ["-fsanitize=" + args.sanitizer, "-fno-omit-frame-pointer"]
    code = (NVN / "nvn_first_use.c").read_text()
    code = replace_once(code, INSERT, "extern void s2a_fu_test_insert(void);\n" +
                        INSERT + "\n    s2a_fu_test_insert();")
    code = replace_once(code, EPOCH, EPOCH + "\nvoid s2a_fu_test_epoch(uint64_t n) { g_seen_cache_epoch = n; }")
    with tempfile.TemporaryDirectory(prefix="fu_rt_mark_") as temp:
        tmp = Path(temp)
        def run(src, expected=None):
            source = tmp / "probe.c"
            binary = tmp / "test"
            source.write_text(src)
            subprocess.run([*flags, TEST, source, "-o", binary], check=True)
            result = subprocess.run([binary], capture_output=True, text=True, timeout=30)
            if expected:
                if result.returncode != 1 or f"FAIL: {expected}" not in result.stdout.splitlines():
                    print(result.stdout + result.stderr, end="")
                    raise SystemExit(f"expected failure missing: {expected}")
            else:
                print(result.stdout + result.stderr, end="", flush=True)
                if result.returncode or "0 failures" not in result.stdout:
                    raise SystemExit("positive case failed")
        run(code)
        if not args.sanitizer:
            print("【负对照开始】", flush=True)
            for name, before, after, expected in MUTANTS:
                run(replace_once(code, before, after), expected)
                print(f"{name}: expected failure: {expected}", flush=True)
            print("【负对照结束】", flush=True)
            print(f"PASS: render-target mark hot path and {len(MUTANTS)} targeted mutations", flush=True)


if __name__ == "__main__":
    main()
