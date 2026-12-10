#!/usr/bin/env python3
"""回放状态快路的负对照。各变异必须让 t_rp_state 红在对应标记。
用法：python3 graphics/nvn/tests/tex1_fast_mutation_test.py
源码树不动，每个变异体在临时目录重编。
"""
import pathlib
import subprocess
import sys
import tempfile
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / 'tools'))
import cc_cache  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parents[3]
CORE = ['graphics/nvn/replay/' + x for x in (
    'rp_exec.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c',
    'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'rp_split.c', 'nvn_unimpl.c')]
CORE += ['graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
TEST = ['graphics/nvn/tests/t_rp_state.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
FLAGS = ['-O1', '-g', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_RP_STATE_TEST',
         '-Wall', '-Wextra', '-Wno-unused-parameter',
         '-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay']
WEAK = subprocess.run([sys.executable, str(REPO / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                      check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

MUTANTS = [
    ('TEX1 快路不写目标槽',
     'S->tex[stage][slot] = h; ARGS(stage); VERL(tex[stage]);',
     'ARGS(stage); VERL(tex[stage]);',
     'RED S3-tex1'),
    ('TEX1 快路不升分离槽代号',
     'if (slot >= NVN_SEPTEX_SLOT0) LIVE(rp_tex_sep_gen[stage]++);',
     '',
     'RED S4-sep'),
    ('带 AT 的槽不读游戏内存',
     'const uint64_t h = bind_tex1_handle(b1);',
     'p_bind_tex1 plain = *b1; plain.slot &= ~BIND_TEX1_AT; const uint64_t h = bind_tex1_handle(&plain);',
     'RED S5-at'),
    ('推演写回录制里的延后句柄',
     'if (!live) {\n        tmp.stage',
     'if (!live) {\n        memcpy((uint64_t *)b->h, tmp.h, sizeof *h * (size_t)b->n);\n        tmp.stage',
     'RED S6-defer-record'),
    ('单槽 VBUF 忽略长度变更',
     'if (d->address != b->addr || d->size != b->size)',
     'if (d->address != b->addr)',
     'RED S7-vbuf-size'),
    ('推演缓存 UBO 脏位策略',
     'if (live) ubo_dirty_split = enabled;',
     'ubo_dirty_split = enabled;',
     'RED S8-live-ubo-policy'),
]


def build(state_src, out):
    srcs = [str(state_src) if p == 'graphics/nvn/replay/rp_state.c' else p for p in CORE]
    cmd = ['cc', *FLAGS, '-w', '-o', str(out), *TEST, *srcs, *WEAK, '-lm', '-lpthread']
    return cc_cache.run(cmd, cwd=REPO, capture_output=True, text=True)


def main() -> int:
    base = (REPO / 'graphics/nvn/replay/rp_state.c').read_text(encoding='utf-8')
    with tempfile.TemporaryDirectory(prefix='tex1_fast_mut_') as td:
        work = pathlib.Path(td)
        r = build(REPO / 'graphics/nvn/replay/rp_state.c', work / 't_base')
        if r.returncode:
            print('本体编译失败', r.stderr[-400:]); return 1
        r = subprocess.run([str(work / 't_base')], capture_output=True, text=True, cwd=REPO)
        if r.returncode or '0 项红' not in r.stdout:
            print('本体未全绿：', r.stdout.strip()[-300:]); return 1
        print('正对照：t_rp_state 绿', flush=True)
        print('【负对照开始】', flush=True)
        for i, (why, old, new, want) in enumerate(MUTANTS):
            if base.count(old) != 1:
                print('锚点不唯一：%s（%d）' % (why, base.count(old))); return 1
            src = work / ('rp_state_mut%d.c' % i); src.write_text(base.replace(old, new), encoding='utf-8')
            r = build(src, work / ('t_mut%d' % i))
            if r.returncode:
                print('%s：变异体编译失败（不算红）' % why); return 1
            r = subprocess.run([str(work / ('t_mut%d' % i))], capture_output=True, text=True, cwd=REPO)
            if r.returncode == 0 or want not in r.stdout:
                print('%s：期望 %s，实得 rc=%s 输出 %s' % (why, want, r.returncode, r.stdout.strip()[-200:])); return 1
            print('  %s：已拦住（红在 %s）' % (why, want), flush=True)
        print('【负对照结束】', flush=True)
    print('PASS: 回放状态快路共 %d 个变异体全部被单测拦住' % len(MUTANTS))
    return 0


if __name__ == '__main__':
    sys.exit(main())
