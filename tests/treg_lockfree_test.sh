#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_res.c graphics/nvn/tests/t_treg_lockfree.c
# 贴图登记表无锁读（nvk_treg_lockfree）：单线程开 / 关两档逐字节相同；两线程写读不撕裂、扩容不读到已释放的表；读到一半确定性插入写方动作（S2A_TEST_TREG_MIDREAD）；TSan、ASan / UBSan 各一遍；负对照各跑一次必红（靠确定性插入，不靠两线程碰时机）
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"; tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT; cd "$repo"
python3 - "$repo" "$tmp" "${1:-}" <<'PY'
import os, re, subprocess, sys
repo, D, mode = sys.argv[1:]; os.chdir(repo); cc = os.environ.get('CC', 'cc')
def die(s): print('【红】' + s); sys.exit(1)
mk = open('runtime/tests/mk/nvn_replay.mk').read()
core = re.search(r'^NVN_REPLAY_CORE := (.*?)\n(?=[^ \t])', mk, re.M | re.S)[1].replace('\\\n', ' ').replace('$(NVN_REPLAY_DIR)', 'graphics/nvn/replay').split()
weak = subprocess.check_output([sys.executable, 'tools/weak_link_decl.py', 'flags', 'replay'], text=True).split() if sys.platform == 'darwin' else []
I = ['-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay', '-Igraphics/nvn/tests']
F = ['-O1', '-g', '-w', '-DS2A_TEST_TS_ALLOC', '-DS2A_TEST_SEL_MEMO', '-DS2A_TEST_TREG_MIDREAD', '-std=c11', '-D_DEFAULT_SOURCE']   # 不开 TREG_SCRUB：走生产里的扩容（旧表留到收局）
def build(srcs, out, san=None):
    subprocess.run([cc, *F, *(['-fsanitize=' + san] if san else []), *I, *srcs, 'graphics/nvn/tests/t_treg_lockfree.c', 'graphics/nvn/tests/nvn_clear_view_unused.c', *weak, '-lm', '-lpthread', '-o', out], check=True)
def run(b, tries=1, args=()):
    for _ in range(tries):
        r = subprocess.run([b, *args], capture_output=True, text=True, timeout=300)
        if r.returncode: return False, r.stdout + r.stderr
    return True, r.stdout
src = open('graphics/nvn/replay/rp_res.c').read()
if mode == '--fence-only':
    fence = '    __atomic_thread_fence(__ATOMIC_ACQUIRE);   // 整组事实读完再确认同一代'
    if src.count(fence) != 1: die('摘要 ACQUIRE 栅栏锚点不唯一')
    for name, code in [('原版', src), ('无末尾 ACQUIRE', src.replace(fence, ''))]:
        path = D + '/rp_res.c'
        open(path, 'w').write(code)
        ir = subprocess.check_output(
            [cc, *F, *I, '-fno-inline', '-S', '-emit-llvm', path, '-o', '-'], text=True)
        body = re.search(r'^define .*@treg_fact_lockfree\([^\n]*\{\n(.*?)^}', ir, re.M | re.S)
        if not body: die('未找到 treg_fact_lockfree 的 LLVM IR')
        has_order = re.search(r'call .*@treg_fact_hash.*?fence acquire.*?load atomic [^\n]*@g_treg_seq monotonic',
                              body[1], re.S)
        if bool(has_order) != (name == '原版'): die(name + ' 的摘要内存序判据不符')
    print('PASS: 摘要读完经 ACQUIRE 再验序号；撤栅栏的 LLVM IR 负对照已拦住')
    sys.exit(0)
if mode: die('未知档位 ' + mode)
for san in (None, 'thread', 'address,undefined'):
    b = D + '/t_' + (san or 'plain').replace(',', '_'); build(core, b, san)
    ok, out = run(b)
    if not ok: die('无锁读用例（%s）：%s' % (san or '不带消毒器', out[-500:]))
    print('%s：%s' % (san or '不带消毒器', '；'.join(l for l in out.splitlines() if any(label in l for label in ('两线程', '插入（', '摘要逐位', '指针与容量')))), flush=True)
print('【负对照开始】', flush=True)
M = [('读方不核序号', '    if (__atomic_load_n(&g_treg_seq, __ATOMIC_RELAXED) != s1) return 0;\n', '', None, 1),
     ('写方登记不推序号', '    treg_w_begin(); treg_put(r, t, v); treg_w_end();', '    treg_put(r, t, v);', None, 1),
     ('扩容立刻放旧表', '                      g_treg_old[g_ntreg_old++] = g_treg; }', '                      free(g_treg); }', 'address', 1),
     ('开关开着也不走无锁读', '    if (treg_lockfree_enabled()) {\n        if (treg_snap_lockfree', '    if (0) {\n        if (treg_snap_lockfree', None, 1)]
for name, a, b, san, tries in M:
    if src.count(a) != 1: die('负对照锚点失效：' + name)
    open(D + '/rp_res.c', 'w').write(src.replace(a, b))
    build([D + '/rp_res.c' if x.endswith('/rp_res.c') else x for x in core], D + '/m', san)
    ok, _ = run(D + '/m', tries)
    if ok: die('负对照没变红：' + name)
fact_mutants = (
     ('摘要不核最终序号',
      '    if (__atomic_load_n(&g_treg_seq, __ATOMIC_RELAXED) != seq) return 0;', '',
      r'摘要插入（同号重登记）：快路 1，插入点 1，锁内重读 0'),
     ('摘要不查登记有效位',
      'if (r && __atomic_load_n(&r->ok, __ATOMIC_RELAXED)) {', 'if (r) {',
      r'摘要插入（注销范围）：快路 1，插入点 1，锁内重读 1，逐位相同 0'),
)
for name, old, new, expected in fact_mutants:
    if src.count(old) != 1: die('负对照锚点失效：' + name)
    open(D + '/rp_res.c', 'w').write(src.replace(old, new))
    build([D + '/rp_res.c' if x.endswith('/rp_res.c') else x for x in core], D + '/m-fact')
    ok, out = run(D + '/m-fact')
    if ok or expected not in out: die(name + ' 未命中意图断言：\n' + out)
    print(name + '：命中「' + expected + '」', flush=True)
pair = '    return __atomic_load_n(&g_treg_seq, __ATOMIC_RELAXED) == seq;'
if src.count(pair) != 1: die('换表负对照锚点不唯一')
open(D + '/rp_res.c', 'w').write(src.replace(pair, '    return 1;'))
build([D + '/rp_res.c' if x.endswith('/rp_res.c') else x for x in core], D + '/m-table', 'address')
ok, out = run(D + '/m-table', args=['--fact-table-pair-only'])
if ok or not ('索引旧表 1' in out or ('AddressSanitizer:' in out and 'treg_fact_hash' in out)):
    die('旧指针错配新容量未被拦住：\n' + out)
print('旧指针错配新容量：已命中索引旧表断言或 ASan 定向检测', flush=True)
print('负对照 %d 个都红' % (len(M) + len(fact_mutants) + 1)); print('【负对照结束】')
PY
echo 'treg_lockfree_test 全过'
