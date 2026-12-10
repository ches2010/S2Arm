#!/usr/bin/env python3
"""Exercise the backend's pipeline table in a process without a Vulkan driver."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PATH = "android/native/nvn/backend_vulkan.c"
MUTANTS = (
    ("load limit", "g_pipe_cnt > g_pipe_ht_n / 2", "g_pipe_cnt > g_pipe_ht_n", "grow at half occupancy"),
    ("probe stops after mismatched hash", "if (slot->hash != ph) continue;", "if (slot->hash != ph) break;",
     "probe wraps past both collisions"),
    ("hash alone identifies a pipe", "if (same_pipe_desc(&slot->p->key, d))", "if (1)", "probe wraps past both collisions"),
    ("full table used at capacity", "g_pipe_cnt >= g_pipe_ht_n ||", "g_pipe_cnt > g_pipe_ht_n ||", "full table uses complete list"),
    ("recovery drops unindexed pipes", "if (previous > g_pipe_ht_n)", "if (0)", "recovery restores every graphics pipe"),
    ("reset leaves the pipe count", "    g_pipe_cnt = 0;", "    (void)g_pipe_cnt;", "reset clears slots and count"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline")
    parser.add_argument("--tsan", action="store_true")
    args = parser.parse_args()
    headers = subprocess.check_output([
        "bash", "-c", '. android/tools/ndk_toolchain.sh; ndk=$(s2a_ndk_resolve) && '
        'tag=$(s2a_ndk_prebuilt_tag "$ndk") && printf "%s" "$ndk/toolchains/llvm/prebuilt/$tag/sysroot/usr/include"'],
        cwd=ROOT, text=True)
    dirs = ("android/tests/vkhost", "android/tests/hostvk", "android/native/nvn",
            "android/native/direct", "android/native", "graphics/nvn/gfx/nvn",
            "graphics/nvn/gfx/nvn/include", "graphics/nvn/gfx/tex", "graphics/nvn/replay", "runtime/include")
    flags = [os.environ.get("CC", "cc"), "-std=c11", "-O1", "-g", "-pthread", "-ffunction-sections",
             "-fdata-sections", "-DS2A_ANDROID_VK_BACKEND_NVN_VK=1",
             *("-I" + str(ROOT / p) for p in dirs), "-idirafter", headers,
             "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"]
    if args.tsan:
        flags += ["-fsanitize=thread", "-fno-omit-frame-pointer"]
    code = (subprocess.check_output(["git", "show", f"{args.baseline}:{PATH}"], cwd=ROOT, text=True)
            if args.baseline else (ROOT / PATH).read_text())
    if sys.platform == "darwin":
        # The compiled but discarded queue code uses Linux-only pthread APIs.
        # Declarations suffice; retaining a caller would still fail to link.
        header = "#include <pthread.h>"
        assert code.count(header) == 1
        code = code.replace(header, header + """
#include <time.h>
typedef pthread_mutex_t pthread_spinlock_t;
extern int pthread_spin_init(pthread_spinlock_t *, int);
extern int pthread_spin_lock(pthread_spinlock_t *);
extern int pthread_spin_unlock(pthread_spinlock_t *);
extern int pthread_condattr_setclock(pthread_condattr_t *, clockid_t);
extern int pthread_getcpuclockid(pthread_t, clockid_t *);
""")
    if args.baseline:
        code += "\nstatic void pipe_ht_drop(void) { free(g_pipe_ht); g_pipe_ht = NULL; g_pipe_ht_n = g_pipe_cnt = 0; }\n"
    fixture = Path(__file__).with_name("pipe_ht_fixture.inc").read_text()
    with tempfile.TemporaryDirectory(prefix="nvk_pipe_ht_") as temp:
        tmp = Path(temp)

        def run(source, want=None):
            c_file = tmp / "pipe_ht.c"
            binary = tmp / "fixture"
            c_file.write_text(source + "\n" + fixture)
            subprocess.run([*flags, c_file, "-o", binary], cwd=ROOT, check=True)
            result = subprocess.run([binary], text=True, capture_output=True, timeout=30, cwd=ROOT)
            if want:
                if result.returncode != 1 or f"FAIL: {want}" not in result.stdout.splitlines():
                    print(result.stdout + result.stderr, end="")
                    raise SystemExit("expected assertion missing: " + want)
                print(f"expected failure: {want}", flush=True)
            else:
                print(result.stdout + result.stderr, end="", flush=True)
                if result.returncode or "0 failures" not in result.stdout:
                    raise SystemExit("pipe table fixture failed")

        if args.baseline:
            run(code, "grow at half occupancy")
            return
        run(code)
        if not args.tsan:
            print("【负对照开始】", flush=True)
            for name, before, after, want in MUTANTS:
                assert code.count(before) == 1, name
                run(code.replace(before, after), want)
            print("【负对照结束】", flush=True)
            print(f"PASS: pipe hash table and {len(MUTANTS)} targeted mutations", flush=True)


if __name__ == "__main__":
    main()
