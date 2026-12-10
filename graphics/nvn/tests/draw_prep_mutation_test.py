#!/usr/bin/env python3
"""Run the real draw path with observations of prepared slot state."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from rp_rec_mutation_test import CORE, FLAGS, REPO, WEAK

DRAW = "graphics/nvn/replay/rp_draw.c"
PROBE = """
unsigned test_draw_prep_indirect_clears(void) { return test_indirect_clears; }
unsigned test_draw_prep_uboa_count(void) {
    unsigned count = 0;
    for (int st = 0; st < RP_PROG_STAGES; st++)
        for (int i = 0; i < RP_PROG_ENT_MAX; i++) count += g_uboa_ok[st][i] != 0;
    return count;
}
int test_draw_prep_overflow_slots(void) {
    return (g_sb_ok[0][64] ? 1 : 0) | (g_ub_ok[1][64] && g_ub_pq[1][64] == 2 ? 2 : 0);
}
"""
MUTANTS = (
    ("unconditional clear", "if (g_uboa_dirty) { memset(g_uboa_ok",
     "if (1) { memset(g_uboa_ok", 1, "empty-no-indirect-clear"),
    ("stale indirect slots", "if (g_uboa_dirty) { memset(g_uboa_ok",
     "if (0 && g_uboa_dirty) { memset(g_uboa_ok", 1, "empty-preparation"),
    ("last CBUF omitted", "if (uover) {", "if (0 && uover) {", 1, "prepare-overflow-tail"),
    ("last SBUFP omitted", "if (over) { for", "if (0 && over) { for", 1, "prepare-overflow-tail"),
    ("no re-scan on fallback", "              if (np) { g_prog = np; rp_pso_dirty = 1; goto draw_rebind; }\n              if (unb == RP_DECL_NUMERIC_MISMATCH)",
     "              if (np) { g_prog = np; rp_pso_dirty = 1; goto afbc_draw_rebind; }\n              if (unb == RP_DECL_NUMERIC_MISMATCH)", 1, "prepare-after-rebind"),
    ("no GPU ownership on image write", "if (has_img_write) for (int st", "if (0 && has_img_write) for (int st",
     1, "image-write-after-rebind"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--baseline")
    args = parser.parse_args()
    flags = [os.environ.get("CC", "cc"), *FLAGS, "-Werror"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    source = (subprocess.check_output(["git", "show", f"{args.baseline}:{DRAW}"], cwd=REPO, text=True)
              if args.baseline else (REPO / DRAW).read_text())
    with tempfile.TemporaryDirectory(prefix="draw_prep_") as temp:
        work = Path(temp)
        files = ["graphics/nvn/tests/draw_prep_fixture.c", "graphics/nvn/tests/nvn_clear_view_unused.c",
                 *(p for p in CORE if p != DRAW)]
        objects = []
        for name in files:
            obj = work / (Path(name).stem + ".o")
            subprocess.run([*flags, "-c", name, "-o", obj], cwd=REPO, check=True)
            objects.append(obj)

        def run(code, want=None):
            path, exe = work / "rp_draw.c", work / "fixture"
            clear = "memset(g_uboa_ok, 0, sizeof g_uboa_ok);"
            assert code.count(clear) == 1
            code = code.replace(clear, "test_indirect_clears++; " + clear)
            path.write_text("static unsigned test_indirect_clears;\n" + code + PROBE)
            subprocess.run([*flags, path, *objects, *WEAK, "-pthread", "-lm", "-o", exe], cwd=REPO, check=True)
            result = subprocess.run([exe], cwd=REPO, text=True, capture_output=True, timeout=60)
            if want:
                print(result.stdout + result.stderr, end="")
                if result.returncode != 1 or f"RED {want}" not in result.stdout.splitlines():
                    raise SystemExit(f"mutation did not hit {want}")
            else:
                print(result.stdout + result.stderr, end="", flush=True)
                if result.returncode or "✓ t_draw_prep" not in result.stdout:
                    raise SystemExit("draw preparation fixture failed")

        if args.baseline:
            print("【负对照开始】", flush=True)
            run(source, "empty-no-indirect-clear")
            print("【负对照结束】", flush=True)
            return
        run(source)
        if not args.sanitize:
            print("【负对照开始】", flush=True)
            for name, before, after, count, want in MUTANTS:
                assert source.count(before) == count, (name, source.count(before))
                run(source.replace(before, after), want)
                print(f"{name}: expected failure {want}", flush=True)
            print("【负对照结束】", flush=True)


if __name__ == "__main__":
    main()
