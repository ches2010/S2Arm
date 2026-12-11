#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""运行生产程序快照的宿主夹具（无需 GPU），包括守卫页碰撞对照。"""
import argparse
import os
from pathlib import Path
import resource
import signal
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
NVN = HERE.parent / "gfx/nvn"


def extract(source):
    def between(first, last):
        start = source.index(first)
        return source[start:source.index(last, start)]

    return (
        between("typedef struct { uint8_t key[6][8];", "static pthread_mutex_t g_pk_mu")
        + between("// 按序号的程序快照表", "// 源捕获诊断")
        + "#endif\n"
        + between("static void prog_source_pin(", "void s2a_source_log_line")
        + "#endif\n"
    )


def run(source, sanitize=None, baseline=False):
    with tempfile.TemporaryDirectory(prefix="t-nvn-prog-snap-") as tmp:
        temp = Path(tmp)
        (temp / "prog_snap_source.inc").write_text(extract(source))
        exe = temp / "test"
        flags = ["-DPSNAP_BASELINE"] if baseline else []
        if sanitize:
            flags += [f"-fsanitize={sanitize}", "-fno-sanitize-recover=all"]
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-O1", "-g", "-pthread",
             "-D__OHOS__", *flags, f"-I{temp}", f"-I{NVN}", f"-I{NVN / 'include'}",
             str(HERE / "t_nvn_prog_snap.c"), "-o", str(exe)],
            check=True,
        )
        return subprocess.run([exe], capture_output=True, text=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=NVN / "hle_nvn.c")
    parser.add_argument("--baseline", action="store_true")
    parser.add_argument("--sanitize", choices=["thread", "address,undefined"])
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    source = args.source.read_text()
    result = run(source, args.sanitize, args.baseline)
    if args.baseline:
        print("【负对照开始】")
        if (result.returncode not in (-signal.SIGBUS, -signal.SIGSEGV)
                or "collision: wrong entry protected" not in result.stderr):
            raise SystemExit(f"修前未在故意碰撞时命中守卫页\n{result.stdout}{result.stderr}")
        print("修前故意碰撞命中守卫页")
        print("【负对照结束】")
        return
    if result.returncode:
        raise SystemExit(result.stdout + result.stderr)
    print(result.stdout, end="")
    if not args.sanitize:
        negatives(source)


def negatives(source):
    mutations = [
        ("碰撞仍追错条目", "slot->serial == serial", "e->snap.serial == serial",
         "collision: wrong entry protected", (-signal.SIGBUS, -signal.SIGSEGV)),
        ("首份键另外分配", "atomic_init(&e->ks, &e->ks_init);",
         "prog_keys_t *first = malloc(sizeof *first); *first = nk; atomic_init(&e->ks, first);",
         "first == &e->ks_init && !g_ps_keys", (1,)),
        ("补键未提交新版本", "&version->keys, memory_order_release",
         "&e->ks_init, memory_order_release", "second != first && second->ok == 3", (1,)),
        ("退休标记未保留", "e->pins = &g_ps_pins_released;",
         "e->pins = NULL;", "unpins == 2 && e->pins == &g_ps_pins_released", (1,)),
    ]
    print("【负对照开始】", flush=True)
    for name, old, new, expected, rc in mutations:
        if source.count(old) != 1:
            raise SystemExit(f"{name}：变异锚点必须唯一（{old}）")
        result = run(source.replace(old, new))
        if result.returncode not in rc or expected not in result.stderr:
            raise SystemExit(f"{name} 未命中「{expected}」\n{result.stdout}{result.stderr}")
        print(f"{name}：命中「{expected}」", flush=True)
    print("【负对照结束】")


if __name__ == "__main__":
    main()
