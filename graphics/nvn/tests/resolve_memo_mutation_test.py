#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""每笔 resolve 的地址换算 / 序号查存储备忘（C 波方案 2）的点变异。

正对照：t_nvn_res 整套绿。每个变异体在 build/ 下的副本里重编 rp_buf_alias.inc 或 rp_res.c：
  别名备忘漏副本、代际、右界或包络发布，序号备忘少比 g_ser_gen，必须命中各自的断言。
源码树不动。

用法：python3 resolve_memo_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

from alias_rcu_sanitizer_test import build as build_alias_rcu

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/resolve-memo-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')

ALIAS = 'graphics/nvn/replay/rp_buf_alias.inc'
BUF = 'graphics/nvn/replay/rp_buf.c'
RES = 'graphics/nvn/replay/rp_res.c'
CORE = [*('graphics/nvn/replay/' + x for x in (
    'rp_exec.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c',
    'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'rp_split.c', 'nvn_unimpl.c')),
    'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
TESTS = ['graphics/nvn/tests/t_nvn_res.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
FLAGS = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-std=c11', '-D_DEFAULT_SOURCE',
         '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include',
                                          'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
LINK = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                      check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
BASE = OUT / 'base'
BASE.mkdir(exist_ok=True)
OBJ = {}


def build_base():
    for x in [*CORE, *TESTS]:
        o = BASE / (Path(x).stem + '.o')
        subprocess.run([CC, *FLAGS, '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        OBJ[x] = str(o)


def run(name, target, code, extra=None, strict=False):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    src = d / Path(target).name
    src.write_text(code, encoding='utf-8')
    if extra:
        for fn, text in extra.items():
            (d / fn).write_text(text, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    subprocess.run([CC, *FLAGS, *(['-w'] if not strict else []), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    parts = [v for k, v in OBJ.items() if k != target]
    subprocess.run([CC, *parts, str(o), *LINK, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), '--resolve-memos'], capture_output=True, text=True, cwd=ROOT, timeout=120)


ALIAS_COND = 'return e->gen == gen && e->pub == pub && addr >= e->lo && addr < e->hi && len <= e->hi - addr;'
BOUNDS_MAX = '    __atomic_store_n(&g_alias_max, alias_count ? aliases[alias_count - 1].hi : 0, __ATOMIC_RELAXED);'
SERIAL_COND = 'if (e->gen == gen && e->serial == serial) { g_serial_memo.hits++; return e->x; }'

MUTANTS = [
    ('别名备忘忽略发布副本', BUF,
     ALIAS_COND, ALIAS_COND.replace('e->pub == pub && ', ''),
     'g_memo_window_probe == 0'),
    ('别名备忘忽略右界长度', BUF,
     ALIAS_COND, ALIAS_COND.replace(' && len <= e->hi - addr', ''),
     'rp_alias_test_resolve(virt + 0x3ff0, 17) == virt + 0x3ff0'),
    ('别名包络漏更新右界', BUF,
     BOUNDS_MAX, '',
     'rp_alias_test_resolve(virt + 0x8010, 4) == phys + 0x8010'),
    ('别名包络读取奇数发布', BUF,
     '    if (seq & 1) return 0;', '',
     'g_memo_envelope_result == phys + 0x8010'),
    ('序号备忘忽略 g_ser_gen', RES,
     SERIAL_COND, 'if (e->serial == serial) { g_serial_memo.hits++; return e->x; }',
     'rp_serial_test_resolve(t.serial) == NULL'),
]


def run_generation_mutation(alias, buf):
    expected = '单独推进代际必须废弃旧区间'
    directory = OUT / 'no-alias-generation'
    directory.mkdir(exist_ok=True)
    assert alias.count(ALIAS_COND) == 1, '别名代际变异锚点不唯一'
    (directory / 'rp_buf.c').write_text(buf, encoding='utf-8')
    (directory / 'rp_buf_alias.inc').write_text(
        alias.replace(ALIAS_COND, ALIAS_COND.replace('e->gen == gen && ', '')), encoding='utf-8')
    inc = [ROOT / 'graphics/nvn' / x for x in ('replay', 'gfx/nvn', 'gfx/nvn/include', 'gfx/tex', 'gfx')]
    exe = directory / 't'
    # 这个变异使用直接包含生产模块的夹具，保持发布指针不动，单独推进代际。
    build_alias_rcu(exe, [directory, *inc], extra_flags=['-Wno-unused-parameter'])
    r = subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=120)
    if r.returncode == 0 or expected not in r.stderr:
        raise SystemExit('别名备忘忽略代际：未命中预期断言\n' + r.stdout + r.stderr)
    print(f'  别名备忘忽略代际：已拦住（红在「{expected}」）', flush=True)


def main():
    base_alias = (ROOT / ALIAS).read_text(encoding='utf-8')
    base_buf = (ROOT / BUF).read_text(encoding='utf-8')
    base_res = (ROOT / RES).read_text(encoding='utf-8')
    build_base()

    pos = run('positive', BUF, base_buf, extra={'rp_buf_alias.inc': base_alias}, strict=True)
    if pos.returncode or '0 项红' not in pos.stdout:
        raise SystemExit('正对照没过\n' + pos.stdout[-3000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_res 绿', flush=True)
    print('【负对照开始】', flush=True)

    for i, (name, target, old, new, want) in enumerate(MUTANTS):
        if target == BUF:
            if base_alias.count(old) != 1:
                raise SystemExit('%s：变异锚点不唯一（%d 处）' % (name, base_alias.count(old)))
            r = run('m%d' % i, BUF, base_buf,
                    extra={'rp_buf_alias.inc': base_alias.replace(old, new)})
        else:
            if base_res.count(old) != 1:
                raise SystemExit('%s：变异锚点不唯一（%d 处）' % (name, base_res.count(old)))
            r = run('m%d' % i, RES, base_res.replace(old, new))
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if r.returncode < 0 and target == RES:
            # 12-10 定因：「序号备忘忽略 g_ser_gen」把已释放的旧存储交回生产路径（贴图释放里按序号再查一次），
            #   Linux 上当场用已释放内存崩（SIGSEGV），到不了期望断言；macOS 同一处侥幸没崩、照常红在期望断言上。
            #   被信号杀死同样是变异体被拦住，照实标出，不当「红在别处」
            print('  %s：已拦住（变异体被信号 %d 杀死：旧存储被交回生产路径后崩溃）' % (name, -r.returncode), flush=True)
            continue
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)

    run_generation_mutation(base_alias, base_buf)
    print('【负对照结束】', flush=True)
    print('PASS: 每笔 resolve 地址 / 序号备忘共 %d 个变异体全部被单测拦住' % (len(MUTANTS) + 1))


main()
