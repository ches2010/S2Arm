#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_res.c graphics/nvn/replay/rp_res.h graphics/nvn/replay/rp_exec.c graphics/nvn/replay/rp_exec.h graphics/nvn/tests/t_nvn_replay.c runtime/tests/mk/nvn_replay.mk
# GPU 写进「CPU 可见」贴图的内容落回游戏内存（rp_res.c gland_*：GPU 写只记一项；有重叠上传时推迟、提交末尾（rp_exec.c sub_commit_body → rp_tex_gland_flush）暂存，
#   经 rp_exec.c rp_sub_defer 回调认做完，再取时落回；主动落回 nvk_gland_eager：没人读的项也在提交末尾主动暂存、做完当场落，每项每 30 帧最多一次；
#   落回改了字节就唤醒整池数组快照里读这段的 CPU 贴图（gland_wake））。
# 回放核整套（含 t_tex_gpu_land、t_tex_gpu_land_eager、t_tex_gpu_land_pool_wake）普通（同 nvn_replay.mk 的 -Werror）+ ASan/UBSan 0 红；
#   负对照三十一个（显式写不标作废 / GPU 再写不清作废位图 / 有作废块的项 GPU 再写仍直接返回 / 推迟时存储传过也整笔不画 / 没传过的被推迟不同步落回 / 本次提交里刚写的也同步落回 / 同步落回放锁期间登记被改仍用旧快照 / 登记被改时静默跳过 / 不登记 / 不比块哈希 / 不要求按 CPU 内容传过 / 各级偏移紧排不对齐 / 不按块线性排布 / GPU 再写不回到未落回 / 平时每帧都暂存 /
#   读时不暂存不推迟 / 重新暂存不复用缓冲 / 暂存后又被写就作废 / 只有首传才等 / 满上限不当场落 / 读的是写入者自己的存储也不等 / 不主动落回 /
#   主动落回不限频 / 主动暂存了但做完不当场落 / 存储放掉时不接管 / 落回后不唤醒整池快照 / 按需落回缺省关 / 主动落回缺省关 / 提交末尾不暂存 / 提交做完不跑回调 / 回调一律按失败）各自必须红，红行逐个打出来。
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"; tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT; cd "$repo"
python3 - "$repo" "$tmp" <<'PY'
import os, re, subprocess, sys
repo, D = sys.argv[1:]; os.chdir(repo); cc = os.environ.get('CC', 'cc')
def die(s): print('【红】' + s); sys.exit(1)
mk = open('runtime/tests/mk/nvn_replay.mk', encoding='utf-8').read()
core = re.search(r'^NVN_REPLAY_CORE := (.*?)\n(?=[^ \t])', mk, re.M | re.S)[1].replace('\\\n', ' ').replace('$(NVN_REPLAY_DIR)', 'graphics/nvn/replay').split()
weak = subprocess.check_output([sys.executable, 'tools/weak_link_decl.py', 'flags', 'replay'], text=True).split() if sys.platform == 'darwin' else []
INC = ['-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay']
F = ['-O1', '-g', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO', '-std=c11', '-D_DEFAULT_SOURCE', *INC]   # 宏同 nvn_replay.mk
srcs = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c', *core]
def objs(tag, extra=(), werr=True):   # 每个源各编一份 .o（负对照只重编被改的那份）
    out = []
    for s in srcs:
        o = '%s/%s_%s.o' % (D, tag, os.path.basename(s).replace('.', '_'))
        subprocess.run([cc, *F, *(['-Wall', '-Wextra', '-Werror'] if werr else ['-w']), *extra, '-c', s, '-o', o], check=True)
        out.append(o)
    return out
def link(out, os_, extra=()): subprocess.run([cc, *extra, *os_, *weak, '-lm', '-o', out], check=True)
def run(b, env=None):
    r = subprocess.run([b, 'docs/直连_Vulkan回放接线表.tsv'], capture_output=True, text=True, errors='replace', env=env, timeout=600)
    L = [l for l in r.stdout.splitlines() if 't_nvn_replay：' in l]
    return r, (L[-1] if L else '')
tsrc = open('graphics/nvn/tests/t_nvn_replay.c', encoding='utf-8').read()
for case in ('t_tex_gpu_land', 't_tex_gpu_land_eager', 't_tex_gpu_land_pool_wake'):
    if 'static void %s(void)' % case not in tsrc or '    %s();\n' % case not in tsrc: die('用例不在或没被 main 调：' + case)
base = objs('rt'); link(D + '/rt', base); r, last = run(D + '/rt')
if r.returncode or '，0 项红' not in last: die('回放核整套：' + last + r.stdout[-300:])
wake = [l for l in r.stdout.splitlines() if l.startswith('gland pool wake:')]
if wake != ['gland pool wake: patched=1 again=0 expected=1/0']: die('整池唤醒读数：%r' % wake)
print('回放核整套（含 t_tex_gpu_land / t_tex_gpu_land_eager / t_tex_gpu_land_pool_wake）：' + last + '；' + wake[0], flush=True)
san = ['-fsanitize=address,undefined', '-fno-sanitize-address-use-after-scope']
link(D + '/asan', objs('asan', san), san)
r, last = run(D + '/asan', dict(os.environ, ASAN_OPTIONS='detect_leaks=0:detect_stack_use_after_scope=0'))
if r.returncode or '，0 项红' not in last or 'runtime error' in r.stderr: die('ASan / UBSan：' + last + r.stderr[-600:])
print('ASan / UBSan：' + last, flush=True)
RES, EXEC = 'graphics/nvn/replay/rp_res.c', 'graphics/nvn/replay/rp_exec.c'
MUT = [('不登记', RES, 'gland_note(t, x, !x->gpu_written);', '(void)0;'),
       ('不比块哈希：CPU 之后改过也覆盖', RES, '        if (gland_hash(s->t.mem + o, n) != s->pg[i]) { kept++; continue; }', ''),
       ('不要求按 CPU 内容传过', RES, 'if (!x->ever_uploaded || !gland_on()', 'if (!gland_on()'),
       ('各级偏移紧排不对齐', RES, 's->bytes = (s->bytes + s->pitch[lv] * hh + 15) & ~(uint64_t)15;', 's->bytes += s->pitch[lv] * hh;'),
       ('不按块线性排布', RES, 'nvn_swizzle(&s->t.d, lv, 0, src + s->off[lv], (size_t)s->pitch[lv], img);', 'memcpy(img + s->off[lv], src + s->off[lv], (size_t)s->pitch[lv]);'),
       ('GPU 再写不回到未落回', RES, '        s->want = 0; gland_set(s, GL_CAND); return;', '        return;'),
       ('平时每帧都暂存', RES, '        if ((!s->want && !eager) || s->st != GL_CAND) { i++; continue; }', '        if (s->st != GL_CAND) { i++; continue; }'),
       ('读时不暂存不推迟', RES, '        if (s->st == GL_CAND) { if (!s->want && !s->want_frame && w_) s->want_frame = rp_frame() + 1; s->want = 1; wait |= w_; if (!w_) s->asap = 1; }', '        if (s->st == GL_CAND) continue;'),
       ('重新暂存不复用缓冲', RES, '        s->want = 0; gland_set(s, GL_CAND); return;', '        if (s->buf) nvn_gpu_buf_release(s->buf, NULL, NULL); s->buf = NULL; s->want = 0; gland_set(s, GL_CAND); return;'),
       ('暂存后又被写就作废（读的一直等）', RES, '        if (s->st == GL_STAGING || s->st == GL_READY) { s->again = 1; return; }', '        if (s->st == GL_STAGING) { s->buf = NULL; s->seq = ++g_gst_seq; }'),
       ('只有首传才等（传过的先传 0）', RES, 'gland_pull(t, x, x->gl_defer < GLAND_DEFER_MAX)', 'gland_pull(t, x, !x->ever_uploaded && x->gl_defer < GLAND_DEFER_MAX)'),
       ('满上限不当场落', RES, 'if (g_gst[i].asap) { g_gst[i].asap = 0; gland_land(&g_gst[i]); }', ''),
       ('显式写不作废待落回项', RES, '    if (!inferred) gland_explicit(t);', ''),
       ('读的是写入者自己的存储也不等', RES, '        const int w_ = may_wait || s->x == x;', '        const int w_ = may_wait;'),
       ('不主动落回（只在有人要读时暂存）', RES, '        const int eager = eager_on && !s->want && s->st == GL_CAND && frame >= s->eager_next;', '        const int eager = 0;'),
       ('主动落回不限频', RES, '        if (eager) { s->asap = 1; s->eager_next = frame + GLAND_EAGER_FRAMES; g_gland_eager++; }', '        if (eager) { s->asap = 1; g_gland_eager++; }'),
       ('主动暂存了但做完不当场落', RES, '        if (eager) { s->asap = 1; s->eager_next = frame + GLAND_EAGER_FRAMES; g_gland_eager++; }', '        if (eager) { s->eager_next = frame + GLAND_EAGER_FRAMES; g_gland_eager++; }'),
       ('存储放掉时不接管', RES, '    if (s->st == GL_CAND && x->g) { s->own = x->g; x->g = NULL; s->want = 1; g_gland_takeover++; }', '    if (s->st == GL_CAND && x->g) { }'),
       ('GPU 再写不清作废位图', RES, '        memset(s->inv, 0, (size_t)(s->npg + 63) / 64 * sizeof *s->inv); s->ninv = 0;', ''),   # 同步自 S2Harmony
       ('有作废块的项 GPU 再写仍直接返回（镜像不看作废块）', RES, 's->x->gl = st == GL_CAND && !s->ninv ? GL_CAND : GL_STAGING;', 's->x->gl = st == GL_CAND ? GL_CAND : GL_STAGING;'),   # 同步自 S2Harmony
       ('推迟时存储传过也整笔不画（改前：返回空，调用方按 texture_slot_unresolved 跳笔）', RES, 'if (ur == -2) { x->check_dirty = 1; x->up_sub = up_sub0; if (!x->uploaded && !x->ever_uploaded) return deferred_first_use(t, c, plain); }', 'if (ur == -2) { x->check_dirty = 1; x->up_sub = up_sub0; return deferred_first_use(t, c, plain); }'),   # 同步自 S2Harmony
       ('没传过的存储被推迟不同步落回（改前：照旧推迟、首用整笔 / 整个通道丢）', RES, '    if (!g_rtls.gland_in_sync && gland_sync(t)) {', '    if (0) {'),   # 同步自 S2Harmony
       ('本次提交里刚写的也同步落回（拷贝排在写之前，落回旧内容）', RES, '        if (s->wsub > cur) { g_gland_sync_fail++; return 0; }   // 本次提交里写的', ''),   # 同步自 S2Harmony
       ('同步落回放锁期间登记被改仍用放锁前的快照（旧贴图的视图记进新登记）', RES, 'if (!r || !r->ok || r->t.serial != t.serial || r->has_v != has_v || (has_v && memcmp(&r->v, &v, sizeof v))) {', 'if (0) {'),   # 同步自 S2Harmony
       ('登记被改时静默跳过（不计未接、不打原因）', RES, 'if (nvn_unimpl("gpu", "treg_changed_during_resolve", NULL) <= 8) {', 'if (0) {'),   # 同步自 S2Harmony
       ('落回后不唤醒整池快照', RES, '    if (wrote) gland_wake(s);', '    (void)gland_wake;'),
       ('按需落回缺省关', RES, 'nvn_plat_flag("nvk_tex_gpu_land", NVK_TEX_GPU_LAND_DEFAULT)', 'nvn_plat_flag("nvk_tex_gpu_land", 0)'),
       ('主动落回缺省关', RES, 'nvn_plat_flag("nvk_gland_eager", 1)', 'nvn_plat_flag("nvk_gland_eager", 0)'),
       ('提交末尾不暂存', EXEC, '    rp_tex_gland_flush(g_cmd);', ''),   # 合并后 g_sub 留到暂存之后，这一行单独一句
       ('提交做完不跑回调', EXEC, '    for (int i = 0; i < s->ncb; i++) s->cb[i].fn(s->cb[i].arg, s->cb_ok);', ''),
       ('回调一律按失败', EXEC, '    s->cb_ok = !backend_failed;', '    s->cb_ok = 0;')]
print('【负对照开始】', flush=True)
for name, f, a, b in MUT:
    src = open(f, encoding='utf-8').read()
    if src.count(a) != 1: die('负对照锚点变了：' + name)
    m = D + '/neg_' + os.path.basename(f); open(m, 'w', encoding='utf-8').write(src.replace(a, b))
    o = D + '/neg.o'; subprocess.run([cc, *F, '-w', '-c', m, '-o', o], check=True)
    i = srcs.index(f); link(D + '/neg', base[:i] + [o] + base[i + 1:]); r, last = run(D + '/neg')
    if '，0 项红' in last and not r.returncode: die('负对照没红：' + name)
    red = [l for l in r.stdout.splitlines() if l.startswith('【红】')]
    print('负对照红：' + name + '（' + last + '）首条红行：' + (red[0] if red else '退出码 %d' % r.returncode), flush=True)
print('【负对照结束】', flush=True)
print('tex_gpu_land: GREEN')
PY
