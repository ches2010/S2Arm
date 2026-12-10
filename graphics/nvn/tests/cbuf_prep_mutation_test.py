#!/usr/bin/env python3
"""图形阶段常量缓冲「GPU 待写回」必须在开通道前解析（rp_draw.c 准备阶段前置，#2100）的点变异：
守住开通道前的镜像解析及复用无待写回结论的边界。每个变异体都必须红在指定断言上。
每个变异体在 build/ 下的副本里重编 rp_draw.c 再链接，源码树不动。

用法：python3 cbuf_prep_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/cbuf-prep-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DRAW = 'graphics/nvn/replay/rp_draw.c'
SAME = 'graphics/nvn/replay/rp_draw_same.inc'

PREP = 'if (rp_buf_resolve(c, ub->addr, len, &mb, &mo)) { g_ub_buf[st][i] = mb; g_ub_off[st][i] = mo; g_ub_ok[st][i] = 1; }'
# 图形阶段「只用准备阶段给的镜像、不在通道内现场解析」的限定（#2380 起在 cbuf_mirror 里；带上下一行注释，这行在文件里不唯一）
GUARD = '''    if (st < RP_PROG_STAGES) {
        // Resolving again inside a graphics pass could end it via rp_xfer_cmd.'''
HOLD = '''                    if (!ub->addr || !ub->size) continue;
                    const nvn_gpu_caps *cp = caps_cached();
                    if (cp->max_ubo_range && ub->size > cp->max_ubo_range) continue;
                    if (!rp_buf_gpu_pending(ub->addr, ub->size)) continue;   // 没有 GPU 待写回：照旧暂存，不需要镜像'''

mutations = [
    ('撤掉准备阶段的预解析（回到修前：发绑定时才发现待写回）', [(PREP, 'if (0 && rp_buf_resolve(c, ub->addr, len, &mb, &mo)) { g_ub_buf[st][i] = mb; g_ub_off[st][i] = mo; g_ub_ok[st][i] = 1; }')],
     'uniform_gpu_pending_unprepared") == 0'),   # 撤掉预解析后：主场景这一笔走「不解析 + 记账」兜底
    ('准备阶段解析不出来时又允许在通道内现场解析（去掉「只许计算阶段」的限定）',
     [(PREP, 'if (0 && rp_buf_resolve(c, ub->addr, len, &mb, &mo)) { g_ub_buf[st][i] = mb; g_ub_off[st][i] = mo; g_ub_ok[st][i] = 1; }'),
      (GUARD, '''    if (0) {
        // Resolving again inside a graphics pass could end it via rp_xfer_cmd.''')],   # 去掉限定：图形阶段没准备也落到 rp_buf_resolve 现场解析
     'uniform_gpu_pending_unprepared") == 1'),   # 去掉限定后：兜底场景会在通道内解析，记账没了
]
reuse_mutations = [
    ('强制第二次查询',
     'if (prepared && cbuf_prepared_clear(st, entry)) return CBUF_STAGED;',
     'if (0 && prepared && cbuf_prepared_clear(st, entry)) return CBUF_STAGED;', 'RED CBUF-clear-repeat'),
    ('把准备时仍有待写回的结果当成最终结果',
     'if (!rp_buf_gpu_pending(ub->addr, len)) return CBUF_STAGED;',
     'if (!(prepared && (unsigned)st < RP_PROG_STAGES && entry < RP_PROG_ENT_MAX && g_ub_pq[st][entry] == 2) && '
     '!rp_buf_gpu_pending(ub->addr, len)) return CBUF_STAGED;', 'RED CBUF-land'),
    ('不核新增写回的代号', 'prep->ep == rp_buf_epoch() && ', '', 'RED CBUF-write-after-prepare'),
    ('不核池表代号',
     ' && rp_pool_mirror_epoch && prep->pool == rp_pool_mirror_epoch(NULL, 0)', '', 'RED CBUF-pool-after-prepare'),
    ('把没查过的槽当成无待写回', 'g_ub_pq[st][entry] != 1', 'g_ub_pq[st][entry] == 2', 'RED CBUF-unknown'),
    ('有活跃别名就放弃复用', ' && cbuf_alias_unchanged();', ' && !rp_buf_has_aliases() && cbuf_alias_unchanged();', 'RED CBUF-alias-steady'),
    ('不核同笔绑定的别名发布序号', ' && cbuf_alias_unchanged();', ';', 'RED CBUF-alias-after-prepare'),
    ('没有本笔图形准备也读准备表',
     'if (prepared && cbuf_prepared_clear(st, entry)) return CBUF_STAGED;',
     'if (cbuf_prepared_clear(st, entry)) return CBUF_STAGED;', 'RED CBUF-without-graphics-prepare'),
]
same_mutations = [
    ('发布完成才作废，发布中的旧序号仍可用',
     'g_ub_alias_seq == rp_buf_alias_seq()', 'g_ub_alias_seq == (rp_buf_alias_seq() & ~UINT64_C(1))',
     'RED CBUF-alias-publishing'),
    ('跨笔准备不核别名发布', '          : s == SM_UB && !cbuf_alias_unchanged() ? SMW_MAP\n',
     '', 'RED CBUF-alias-same-list'),
]

others = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_exec.c','rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_CBUF_PQ',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = []


def run(name, code, arg=None, same=None):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / 'rp_draw.c'; src.write_text(code, encoding='utf-8')
    if same is not None:
        (d / 'rp_draw_same.inc').write_text(same, encoding='utf-8')
    o = d / 'rp_draw.o'
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    subprocess.run([CC, *objs, str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    arg = arg or str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')
    return subprocess.run([str(exe), arg], capture_output=True, text=True, cwd=ROOT, timeout=180)


def main():
    for x in others:
        o = OUT / ('obj_%s.o' % Path(x).stem)
        subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        objs.append(str(o))
    base = (ROOT / DRAW).read_text(encoding='utf-8')
    pos = run('positive', base)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：', [l for l in pos.stdout.splitlines() if '项检查' in l][-1:], flush=True)
    for i, (name, edits, want) in enumerate(mutations):
        code = base
        for old, new in edits:
            assert code.count(old) == 1, (name, '变异锚点', old[:60])
            code = code.replace(old, new)
        r = run('m%d' % i, code)
        out = r.stdout + r.stderr
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in out:
            reds = [l for l in out.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:6])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('PASS: 图形阶段常量缓冲准备前置共 %d 个变异体全部被单测拦住' % len(mutations))

    mode = '--cbuf-pending-reuse'
    positive = run('reuse-positive', base, mode)
    if positive.returncode:
        red_exit('待写回复用正对照没过', positive)
    print(positive.stdout.strip(), flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, old, new, want) in enumerate(reuse_mutations):
        assert base.count(old) == 1, (name, '变异锚点')
        r = run(f'reuse-m{i}', base.replace(old, new), mode)
        if r.returncode != 1 or want not in r.stdout.splitlines():
            red_exit(f'{name}：没有命中 {want}', r)
        print(f'  {name}：已拦住（红在 {want}）', flush=True)
    same = (ROOT / SAME).read_text(encoding='utf-8')
    for i, (name, old, new, want) in enumerate(same_mutations):
        assert same.count(old) == 1, (name, '变异锚点')
        r = run(f'alias-m{i}', base, mode, same=same.replace(old, new))
        if r.returncode != 1 or want not in r.stdout.splitlines():
            red_exit(f'{name}：没有命中 {want}', r)
        print(f'  {name}：已拦住（红在 {want}）', flush=True)
    print('【负对照结束】', flush=True)
    print(f'PASS: 常量缓冲待写回复用共 {len(reuse_mutations) + len(same_mutations)} 个变异体被指定断言拦住')


main()
