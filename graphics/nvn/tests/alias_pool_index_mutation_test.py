#!/usr/bin/env python3
"""用回放宿主夹具拦住共用贴图索引的整表回退和收局残留。"""
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools"))
import cc_cache  # noqa: E402

RESOURCE = "graphics/nvn/replay/rp_res.c"


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"变异锚点应恰有一处：{old}")
    return source.replace(old, new)


def scan_all(source):
    source = replace_once(
        source,
        """    for (const struct rp_tex *y = nvn_hm_get(&g_alias_pools, &a->pool); y; y = y->alias_next) {
#ifdef S2A_TEST_ALIAS_POOL
        g_alias_overwrite_scan_slots++;
#endif
""",
        """    for (uint32_t i = 0; i < g_alias.cap; i++) {
        const struct rp_tex *y = nvn_hm_val_at(&g_alias, i);
#ifdef S2A_TEST_ALIAS_POOL
        g_alias_overwrite_scan_slots++;
#endif
        if (!y || y->alias.pool != a->pool) continue;
""",
    )
    source = replace_once(
        source,
        """    for (struct rp_tex *x = nvn_hm_get(&g_alias_pools, &nk->pool); x; x = x->alias_next) {
        scanned++;
""",
        """    for (uint32_t i = 0; i < g_alias.cap; i++) {
        struct rp_tex *x = nvn_hm_val_at(&g_alias, i);
        scanned++;
        if (!x || x->alias.pool != nk->pool) continue;
""",
    )
    return replace_once(
        source,
        """    for (struct rp_tex *x = nvn_hm_get(&g_alias_pools, &pk), *next; x; x = next) {
        next = x->alias_next;
#ifdef S2A_TEST_ALIAS_POOL
        g_alias_drop_scan_slots++;
#endif
        alias_remove(x);
        if (x->users <= 0) tex_free(x);
    }
""",
        """    for (uint32_t i = 0; i < g_alias.cap;) {
        struct rp_tex *x = nvn_hm_val_at(&g_alias, i++);
#ifdef S2A_TEST_ALIAS_POOL
        g_alias_drop_scan_slots++;
#endif
        if (!x || x->alias.pool != pk) continue;
        alias_remove(x);
        if (x->users <= 0) tex_free(x);
        i = 0;
    }
""",
    )


def main(compiler):
    if compiler.count(RESOURCE) != 1:
        raise ValueError("编译参数应恰含一处 rp_res.c")
    source = pathlib.Path(RESOURCE).read_text(encoding="utf-8")
    scan_checks = {
        "foreign_scans <= ALIASES",
        "takeover_scans <= ALIASES + 2",
        "foreign_overwrites == ALIASES",
        "drop_scans == ALIASES + 1",
    }
    cases = (
        ("全表扫描", scan_all(source), scan_checks,
         scan_checks | {"takeover_overwrites > 0 && takeover_overwrites <= ALIASES + 1"}),
        ("收局保留池索引", replace_once(source, "&g_alias, &g_alias_pools, &g_cpu_ser", "&g_alias, &g_cpu_ser"),
         {"rp_test_alias_pool_count() == 0"}, {"rp_test_alias_pool_count() == 0"}),
    )
    with tempfile.TemporaryDirectory(prefix="alias-pool-index-") as directory:
        work = pathlib.Path(directory)
        for i, (name, mutant, required, allowed) in enumerate(cases):
            src = work / f"rp_res_{i}.c"
            exe = work / f"alias_pool_{i}"
            src.write_text(mutant, encoding="utf-8")
            command = [str(src) if arg == RESOURCE else arg for arg in compiler]
            cc_cache.run([*command, "-o", str(exe)], check=True, timeout=120)
            result = subprocess.run([str(exe), "--alias-pool-index"], stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, timeout=15)
            failures = {line.split("  ", 1)[1] for line in result.stdout.splitlines()
                        if line.startswith("【红】") and "  " in line}
            if result.returncode != 1 or not required <= failures <= allowed:
                print(result.stdout, end="")
                raise RuntimeError(f"{name}：退出码或失败断言与预期不符")
            print(f"【负对照开始】{name}")
            print(result.stdout, end="")
            print("【负对照结束】")
    print(f"PASS: 共用贴图索引 {len(cases)} 个变异在指定断言失败")


if __name__ == "__main__":
    if len(sys.argv) < 3 or sys.argv[1] != "--":
        sys.exit("用法：alias_pool_index_mutation_test.py -- <回放宿主单测编译命令（不含 -o）>")
    main(sys.argv[2:])
