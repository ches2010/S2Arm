#!/usr/bin/env python3
"""取视图沿用（rp_res.c nvk_view_reuse：备忘只认自己依赖的号 / 序号 / 存储三格代号）的负对照。
正对照四档（备忘关 / 备忘开 / 沿用 / 沿用并逐次比对）整套必须绿；每个变异体把一组作废拿掉，沿用那两档必须红在 t_view_reuse，
备忘关与备忘开不沿用两档必须仍绿（变异只影响沿用）。序号格与存储格互为兜底：单拿掉一个是等价的，两个都拿掉必红。
用法：python3 view_reuse_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/view-reuse-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
RES = 'graphics/nvn/replay/rp_res.c'

# （名字，要拿掉的作废函数，红在哪条）
mutations = [
    ('号格不动', ['rev_id']),
    ('序号格与存储格都不动', ['rev_ser', 'rev_uid']),
    ('全表格不动', ['rev_all']),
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
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / Path(target).name; src.write_text(code, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    subprocess.run([CC, *(v for k, v in objs.items() if k != target), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180, env={**os.environ, **(env or {})})


TIERS = [{'T_VIEW_MEMO': '0', 'T_VIEW_REUSE': '0'}, {'T_VIEW_MEMO': '1', 'T_VIEW_REUSE': '0'}, {'T_VIEW_MEMO': '1', 'T_VIEW_REUSE': '1'}, {'T_VIEW_MEMO': '1', 'T_VIEW_REUSE': '2'}]
# 两路（nvk_view_memo_ways=2）：备忘开、沿用 0 / 1 / 2 三档整套照跑必须绿；两路的变异体在「备忘开、沿用 0、两路」这档必须红
WAYS = [{'T_VIEW_MEMO': '1', 'T_VIEW_REUSE': '0', 'T_VIEW_WAYS': '2'}, {'T_VIEW_MEMO': '1', 'T_VIEW_REUSE': '1', 'T_VIEW_WAYS': '2'}, {'T_VIEW_MEMO': '1', 'T_VIEW_REUSE': '2', 'T_VIEW_WAYS': '2'}]
WAY_MUT = [
    ('第二格从不认', 'if (e2 && !VM_KEY(e) && VM_KEY(e2))', 'if (0 && e2 && !VM_KEY(e) && VM_KEY(e2))'),
    ('没命中总占第一格', '    if (e2 && !VM_KEY(e)) e = !e->ok ? e : !e2->ok ? e2 : e->ru ? e2 : e;', '    (void)0;'),
    ('命中不记最近用过', 'if (e2) { e->ru = 1; e2->ru = 0; if (e != &tl->vm[vh])', 'if (e2) { if (e != &tl->vm[vh])'),
    ('换掉最近用过的那格', 'e->ru ? e2 : e;', 'e->ru ? e : e2;'),
]


def main():
    for x in srcs:
        objs[x] = obj(x)
    base = (ROOT / RES).read_text(encoding='utf-8')
    for t in TIERS:
        pos = run('positive', RES, base, t)
        if pos.returncode:
            red_exit('正对照没过 %s' % t, pos)
    for t in WAYS:
        pos = run('positive_w', RES, base, t)
        if pos.returncode:
            red_exit('两路正对照没过 %s' % t, pos)
    print('正对照：四档 + 两路三档全绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, fns) in enumerate(mutations):
        code = base
        for f in fns:
            head_ = 'static void %s(' % f
            assert code.count(head_) == 1, (name, '变异锚点', f)
            k = code.index('{', code.index(head_)) + 1
            code = code[:k] + ' if (1) return;' + code[k:]
        for n, t in enumerate(TIERS):
            r = run('m%d_%d' % (i, n), RES, code, t)
            if n < 2 and r.returncode:
                raise SystemExit('%s：不沿用的档也红了 %s' % (name, t))
            if n >= 2 and r.returncode == 0:
                raise SystemExit('%s：变异体居然通过了 %s' % (name, t))
        print('  %s：已拦住' % name, flush=True)
    for i, (name, a, b) in enumerate(WAY_MUT):
        assert base.count(a) == 1, (name, '两路变异锚点')
        r = run('w%d' % i, RES, base.replace(a, b), WAYS[0])
        if r.returncode == 0:
            raise SystemExit('%s：两路变异体居然通过了' % name)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print("PASS: 取视图沿用 %d 组 + 两路 %d 组变异体全部被单测拦住" % (len(mutations), len(WAY_MUT)))


main()
