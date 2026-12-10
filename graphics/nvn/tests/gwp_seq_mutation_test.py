#!/usr/bin/env python3
"""缓冲池第一段无锁快照（rp_buf.c nvk_gwp_seq：持锁发布 [起点, 长度] 表、读者按序号无锁读）的负对照。
正对照两档（关 / 开）整套必须绿；每个变异体改坏一处，开那档必须红（t_gwp_seq / t_gpu_pending_pools），关那档必须仍绿；常开的别名表发布变异在两档均须红。
用法：python3 gwp_seq_mutation_test.py
仅跑并发与序号断言：python3 gwp_seq_mutation_test.py --concurrent-only
用 Clang 跑 TSan 和内存序控制：CC=clang python3 gwp_seq_mutation_test.py --concurrent-only --tsan
用 Clang 跑 ASan/UBSan：CC=clang python3 gwp_seq_mutation_test.py --concurrent-only --asan
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/gwp-seq-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
RES = 'graphics/nvn/replay/rp_buf.c'
ALIAS = 'graphics/nvn/replay/rp_buf_alias.inc'

mutations = [
    ('登记后不发布', RES, 'g_act[g_nact++] = s; s->act = g_nact;\n    actr_pub();', 'g_act[g_nact++] = s; s->act = g_nact;'),
    ('表满时截断而不标一律相交', RES, 'g_nact > ACTR_N ? -1 : g_nact', 'g_nact > ACTR_N ? ACTR_N : g_nact'),
    ('开关开着也不走快照', RES, 'if (!enabled) return -1;', 'return -1;'),
    ('改映射后不发布别名副本', ALIAS, '    alias_pub();\n', ''),
]
envelope_mutations = [
    ('丢包络拒绝', 'if (addr <= max_last && (addr >= min_lo || min_lo - addr < len)) {',
     'if (1 || (addr <= max_last && (addr >= min_lo || min_lo - addr < len))) {', '包络左界接触不扫区间'),
    ('丢尾界饱和', 'const uint64_t last = tail > UINT64_MAX - r.lo ? UINT64_MAX : r.lo + tail;',
     'const uint64_t last = r.lo + tail;', '溢出包络须包含最大地址'),
    ('跳过排序', 'while (j && ranges[j - 1].lo > r.lo)', 'while (0 && j && ranges[j - 1].lo > r.lo)', '请求跨过包络左界'),
    ('不在更远的起点早停', 'if (addr < r.lo) { any = r.lo - addr < len; break; }',
     'if (addr < r.lo) { if (r.lo - addr < len) { any = 1; break; } continue; }', '包络内部空洞在有序起点早停'),
    ('尾界漏最后一个字节', 'addr <= max_last', 'addr < max_last', '包络包含末字节'),
]
srcs = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
        *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_draw.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


def run(name, target, code, env=None):
    # target 是 rp_buf.c 本身，或它包含的 rp_buf_alias.inc（改后的 .inc 放在同目录，#include "…" 先找源文件所在目录）
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    (d / Path(target).name).write_text(code, encoding='utf-8')
    if target != RES:
        (d / Path(RES).name).write_text((ROOT / RES).read_text(encoding='utf-8'), encoding='utf-8')
    src = d / Path(RES).name
    o = d / (Path(RES).stem + '.o')
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    subprocess.run([CC, *(v for k, v in objs.items() if k != RES), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180, env={**os.environ, **(env or {})})


TIERS = [{'T_GWP': '0'}, {'T_GWP': '1'}]


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise SystemExit('并发变异锚点不唯一：' + old)
    return source.replace(old, new)


def run_concurrent(source, name, sanitizer=None):
    exe = OUT / name
    san_flags = ['-fsanitize=' + sanitizer, '-fno-sanitize-recover=all'] if sanitizer else []
    strip = ['-Wl,-dead_strip', '-Wl,-exported_symbol,_main'] if sys.platform == 'darwin' else ['-Wl,--gc-sections']
    subprocess.run([CC, *flags, *san_flags, '-Werror', '-pthread', '-ffunction-sections', '-fdata-sections',
                    '-Iruntime/include', f'-DGWP_TEST_SOURCE="{source}"', 'graphics/nvn/tests/t_gwp_seq_concurrent.c',
                    'graphics/nvn/gfx/nvn/nvn_dirty.c', *strip, *link, '-o', str(exe)], check=True, cwd=ROOT)
    env = {**os.environ, 'TSAN_OPTIONS': 'halt_on_error=1:exitcode=66'} if sanitizer == 'thread' else None
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, env=env, timeout=60)


def fence_protocol(source):
    # 看编译后的 C11 原子操作。普通宿主交错与 TSan 均不能保证触发弱序反例。
    llvm = subprocess.check_output([CC, *flags, '-Iruntime/include', '-fno-inline', '-S', '-emit-llvm',
                                    str(source), '-o', '-'], cwd=ROOT, text=True)
    required = {
        'actr_pub': (
            r'store atomic [^\n]*@g_actr monotonic', r'fence release\b',
            r'store atomic [^\n]*getelementptr[^\n]*@g_actr[^\n]* monotonic', r'store atomic [^\n]*@g_actr release',
        ),
        'actr_any': (
            r'load atomic [^\n]*@g_actr acquire', r'load atomic [^\n]*getelementptr[^\n]*@g_actr[^\n]* monotonic',
            r'fence acquire\b', r'load atomic [^\n]*@g_actr monotonic',
        ),
    }
    failures = []
    for symbol, ops in required.items():
        body = re.search(r'^define [^\n]*@' + symbol + r'\([^\n]*\{\n(.*?)^}', llvm, re.M | re.S)
        if not body:
            raise SystemExit('LLVM IR 缺少被测函数：' + symbol)
        if not re.search(r'.*?'.join(ops), body[1], re.S):
            failures.append(symbol)
    return failures


def concurrent_checks(sanitizer):
    source = ROOT / RES
    original = source.read_text()
    concurrent = run_concurrent(source, 'concurrent-' + sanitizer if sanitizer else 'concurrent', sanitizer)
    if concurrent.returncode or 'WARNING: ThreadSanitizer' in concurrent.stderr:
        raise SystemExit(concurrent.stdout + concurrent.stderr)
    print(concurrent.stdout.strip(), flush=True)
    if sanitizer == 'thread' and fence_protocol(source):
        raise SystemExit('发布端与读取端的 LLVM IR 内存序不符')

    print('【负对照开始】', flush=True)
    odd = OUT / 'odd.c'
    odd.write_text(replace_once(original, '    if (q & 1) return -1;\n', ''))
    result = run_concurrent(odd, 'odd')
    if result.returncode == 0 or '奇数快照必须回退' not in result.stderr:
        raise SystemExit('撤掉奇数检查未命中预期断言\n' + result.stdout + result.stderr)
    print('撤掉奇数检查：命中「奇数快照必须回退」', flush=True)
    for i, (name, old, new, want) in enumerate(envelope_mutations):
        mutant = OUT / f'envelope-m{i}.c'
        mutant.write_text(replace_once(original, old, new))
        result = run_concurrent(mutant, f'envelope-m{i}')
        if result.returncode == 0 or want not in result.stderr:
            red_exit(f'{name}：未命中 {want}', result)
        print(f'{name}：命中「{want}」', flush=True)
    if sanitizer == 'thread':
        for symbol, order in [('actr_pub', 'RELEASE'), ('actr_any', 'ACQUIRE')]:
            mutant = OUT / f'no-fence-{order.lower()}.c'
            mutant.write_text(replace_once(original, f'    __atomic_thread_fence(__ATOMIC_{order});\n', ''))
            if fence_protocol(mutant) != [symbol]:
                raise SystemExit(f'撤掉 {order} 栅栏未命中 {symbol} 的 LLVM IR 检查')
            print(f'撤掉 {order} 栅栏：LLVM IR 检查拒绝 {symbol}', flush=True)
    print('【负对照结束】', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--concurrent-only', action='store_true')
    san = parser.add_mutually_exclusive_group()
    san.add_argument('--tsan', action='store_const', const='thread', dest='sanitizer', help='用 Clang TSan 并核对 LLVM IR 内存序')
    san.add_argument('--asan', action='store_const', const='address,undefined', dest='sanitizer', help='用 Clang ASan/UBSan')
    args = parser.parse_args()
    concurrent_checks(args.sanitizer)
    if args.concurrent_only:
        return
    for x in srcs:
        objs[x] = obj(x)
    src = {t: (ROOT / t).read_text(encoding='utf-8') for t in (RES, ALIAS)}
    for t in TIERS:
        pos = run('positive', RES, src[RES], t)
        if pos.returncode:
            red_exit('正对照没过 %s' % t, pos)
    print('正对照：两档全绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, tgt, old, new) in enumerate(mutations):
        assert src[tgt].count(old) == 1, (name, '变异锚点')
        runs = [[run('m%d_%d' % (i, n), tgt, src[tgt].replace(old, new), t) for _ in range(3)] for n, t in enumerate(TIERS)]
        reds = [[x.returncode for x in row] for row in runs]   # 各跑 3 次：红得不稳不算拦住
        if tgt == ALIAS:
            if not all(reds[0]):
                raise SystemExit(name + '：常开的别名表变异在关 GWP 档未拦住')
        elif any(reds[0]):
            red_exit(name + '：关那档也红了', next(x for x in runs[0] if x.returncode))
        if not all(reds[1]):
            raise SystemExit(name + '：变异体居然通过了')
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print("PASS: 缓冲池无锁快照 + 别名表无锁读共 %d 个变异体全部被单测拦住" % len(mutations))


main()
