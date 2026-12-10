#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_res.c graphics/nvn/tests/t_pin_lockfree.c
# 取视图窗口不拿锁（nvk_pin_lockfree）：两线程（取视图 + 嵌套窗口 / 注销重登记）开 / 关两档都不提前放（ASan / TSan）、不漏放（收尾待放 = 0）；负对照
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"; tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT; cd "$repo"
python3 - "$repo" "$tmp" <<'PY'
import os, re, subprocess, sys
repo, D = sys.argv[1:]; os.chdir(repo); cc = os.environ.get('CC', 'cc')
def die(s): print('【红】' + s); sys.exit(1)
mk = open('runtime/tests/mk/nvn_replay.mk').read()
core = re.search(r'^NVN_REPLAY_CORE := (.*?)\n(?=[^ \t])', mk, re.M | re.S)[1].replace('\\\n', ' ').replace('$(NVN_REPLAY_DIR)', 'graphics/nvn/replay').split()
weak = subprocess.check_output([sys.executable, 'tools/weak_link_decl.py', 'flags', 'replay'], text=True).split() if sys.platform == 'darwin' else []
I = ['-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay', '-Igraphics/nvn/tests']
F = ['-O1', '-g', '-w', '-DS2A_TEST_TS_ALLOC', '-DS2A_TEST_SEL_MEMO', '-std=c11', '-D_DEFAULT_SOURCE']   # 不开 TREG_SCRUB：走生产里的扩容（旧表留到收局）
def build(srcs, out, san=None):
    subprocess.run([cc, *F, *(['-fsanitize=' + san] if san else []), *I, *srcs, 'graphics/nvn/tests/t_pin_lockfree.c', 'graphics/nvn/tests/nvn_clear_view_unused.c', *weak, '-lm', '-lpthread', '-o', out], check=True)
def run(b, tries=1):
    for _ in range(tries):
        r = subprocess.run([b], capture_output=True, text=True, timeout=300)
        if r.returncode: return False, r.stdout + r.stderr[-400:]
    return True, r.stdout
for san in (None, 'thread', 'address,undefined'):
    b = D + '/t_' + (san or 'plain').replace(',', '_'); build(core, b, san)
    ok, out = run(b)
    if not ok: die('无锁读用例（%s）：%s' % (san or '不带消毒器', out[-500:]))
    print('%s：%s' % (san or '不带消毒器', ' / '.join(l for l in out.splitlines() if l.startswith('档'))), flush=True)
print('【负对照开始】', flush=True)
src = open('graphics/nvn/replay/rp_res.c').read()
M = [('提前放：内层收就放', '        if (d != 1) goto own;\n        __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);\n        if (!__atomic_load_n(&g_pin_pend, __ATOMIC_SEQ_CST)) goto own;\n        pthread_mutex_lock(&g_rmu);\n        if (!PIN_DEPTH()) pin_drain_locked(tl, ra);',
      '        if (d == 1) __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);\n        if (!__atomic_load_n(&g_pin_pend, __ATOMIC_SEQ_CST)) goto own;\n        pthread_mutex_lock(&g_rmu);\n        pin_drain_locked(tl, ra);', 'address', 1),
     ('提前放：无锁进窗口不加深度', '        if (__atomic_fetch_add(&g_pin_depth, 1, __ATOMIC_SEQ_CST) == 0) __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);\n        // 之后取视图',
      '        __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);\n        // 之后取视图', 'address', 1),
     ('漏放：无锁出窗口不放', '        if (!__atomic_load_n(&g_pin_pend, __ATOMIC_SEQ_CST)) goto own;\n', '        goto own;\n', None, 1),
     ('漏放：挂登记视图不记待放数', 'g_pinned_registered_views = r->owned; __atomic_add_fetch(&g_pin_pend, 1, __ATOMIC_SEQ_CST); }', 'g_pinned_registered_views = r->owned; }', None, 1)]
for name, a, b, san, tries in M:
    if src.count(a) != 1: die('负对照锚点失效：' + name)
    open(D + '/rp_res.c', 'w').write(src.replace(a, b))
    build([D + '/rp_res.c' if x.endswith('/rp_res.c') else x for x in core], D + '/m', san)
    ok, _ = run(D + '/m', tries)
    if ok: die('负对照没变红：' + name)
print('负对照 %d 个都红' % len(M)); print('【负对照结束】')
PY
echo 'pin_lockfree_test 全过'
