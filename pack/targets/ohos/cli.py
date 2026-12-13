#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""OHOS 游戏包一条命令：改写（S2A_TARGET=ohos）→ 签名载体 → 出 tar。

上游 `ohos/tools/emu/README.md` 早就引用了本文件（pack/targets/ohos/cli.py），这里是补齐那个断点。
输入是**已解包的产物根**（exefs/ + romfs/）：解包本身沿用你出安卓/iOS 包时的同一套
`pack/nx_unpack/` 流程，本脚本不碰 dump、不碰密钥。

管线：
  1. runtime/rewriter 的钉版依赖（Capstone 5.0.7 / LZ4 4.4.5）→ 编 C 改写器（pack/rewriter.py c-path）
  2. 宽屏候选扫描（graphics/widen/scan/wide_scan.py，可 --no-widen 跳过）
  3. exefs 的 main / sdk / subsdk[0-9] 逐模块改写，S2A_TARGET=ohos（fixups 头 = TARGET ohos / ohos-sp-safe-v1）
  4. ohos/build_signed_modules.py 出已签名载体（libs2a_guest_<build_id>.so）
  5. pack/targets/ohos/package.py 组包出未压缩 tar

已核对的上游事实（2026-12-12，fork main）：
  - rewriter.c 6174-6177 行：S2A_TARGET 认 apple/ios/macos/android/**ohos**；ohos 走 musl 线程槽
    （TP + 探测的签名 TSDOFF 取 pthread key 表 − 8）、跳转表 stride 7、多写 KEY_TSDOFF_IDX、不加 LOAD_BIAS。
  - ohos/build_signed_modules.py 校验 TARGET=ohos 且 REWRITE_ABI=ohos-sp-safe-v1，产出 manifest 里
    deviceExecutionVerified 恒为 False：**这条线从未在真机上验过**。
本脚本只做最小闭环；上游 stage_rewrite.sh 里的社区补丁（cpatch）、nroexe/nro 映射、fps 表、
addr_need 播种等高级环节没有搬进来。
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys

REPO = Path(__file__).resolve().parents[3]
MODULE_RE = re.compile(r'^(main|sdk|subsdk\d)$')
KEY_RE = re.compile(r'^[a-z0-9][a-z0-9-]{0,63}$')
TITLE_RE = re.compile(r'^[0-9A-Fa-f]{16}$')


def die(msg):
    print(f'【红】{msg}', file=sys.stderr)
    sys.exit(2)


def step(msg):
    print(f'\n== {msg}')


def run(argv, cwd=None, env=None, capture=False):
    printable = ' '.join(str(x) for x in argv)
    print(f'  $ {printable}' if not capture else f'  $ {printable}')
    result = subprocess.run([str(x) for x in argv], cwd=cwd, env=env,
                            capture_output=capture, text=capture)
    if capture and result.returncode != 0:
        tail = (result.stderr or result.stdout or '')[-3000:]
        die(f'命令失败（rc={result.returncode}）：{printable}\n{tail}')
    return result


def horizon_rank(name):
    """Horizon 装载序：main → subsdk0..N → sdk。

    引擎按此顺序装载模块并校验名单（打乱顺序会直接 abort：
    「装载：模块名单不是 Horizon 序」）。文件名按字母序排会得到
    main, sdk, subsdk0 —— sdk 在 subsdk 之前，正是真机上炸掉的那一种。
    """
    if name == 'main':
        return (0, 0)
    if name == 'sdk':
        return (2, 0)
    m = re.match(r'^subsdk(\d+)$', name)
    return (1, int(m.group(1)) if m else 999)


def module_names(root):
    exefs = root / 'exefs'
    if not (exefs / 'main').is_file():
        die(f'{exefs} 里没有 main（不是解包产物根？）')
    if not (exefs / 'main.npdm').is_file():
        die(f'{exefs} 里没有 main.npdm（程序号从它取；缺了出不了包）')
    names = sorted((p.name for p in exefs.iterdir() if p.is_file() and MODULE_RE.match(p.name)),
                   key=horizon_rank)
    if 'main' not in names:
        die('exefs 里没有 main 模块')
    return names


def read_title_id(root):
    # 程序号取 exefs/main.npdm 的 ACI0（与 stage_rewrite.sh 同一口径）
    data = (root / 'exefs' / 'main.npdm').read_bytes()
    import struct
    head = struct.unpack_from('<I', data, 0x70)[0]
    if data[head:head + 4] != b'ACI0':
        die('main.npdm 的 ACI0 头不符，取不到程序号')
    return '%016X' % struct.unpack_from('<Q', data, head + 0x10)[0]


def find_native_root(base):
    """在给定路径或其子目录里找 native SDK（含 llvm/bin/clang 与 llvm/bin/ld.lld）。

    兼容两种布局：公开 SDK 的 <sdk>/26.0.0/native，以及 DevEco/命令行工具里
    <sdk>/default/openharmony/native 这类多层嵌套。同一树里 openharmony 与 hms 都有时优先 openharmony。
    """
    base = Path(base)
    if (base / 'llvm/bin/clang').is_file() and (base / 'llvm/bin/ld.lld').is_file():
        return base.resolve()
    if not base.is_dir():
        return None
    found = []
    root_depth = len(base.parts)
    for dirpath, dirnames, _ in os.walk(base):
        depth = len(Path(dirpath).parts) - root_depth
        if depth > 6:
            dirnames[:] = []
            continue
        if 'llvm' in dirnames and Path(dirpath).name == 'native':
            cand = Path(dirpath)
            if (cand / 'llvm/bin/clang').is_file() and (cand / 'llvm/bin/ld.lld').is_file():
                found.append(cand)
    if not found:
        return None
    for c in found:
        if 'openharmony' in c.parts:
            return c.resolve()
    return found[0].resolve()


def resolve_sdk(explicit):
    candidates = []
    if explicit:
        candidates.append(Path(explicit))
    if os.environ.get('OHOS_SDK'):
        candidates.append(Path(os.environ['OHOS_SDK']))
    candidates.append(Path.home() / '.cache/s2arm-ohos-emu/sdk/26.0.0/native')
    for c in candidates:
        found = find_native_root(c)
        if found:
            return found
    die('找不到 OHOS native SDK（需 llvm/bin/clang 与 llvm/bin/ld.lld）：用 --native-sdk 指到 SDK 根或 native 目录')


def ensure_rewriter(work, dry):
    step('改写器（runtime/rewriter，钉版 Capstone/LZ4）')
    deps_env = os.environ.get('S2A_REWRITER_DEPS')
    probe = shutil.which('python3') or sys.executable
    if not deps_env:
        for cand in (REPO / 'build/rewriter-deps', Path.home() / '.s2arm/run/s2arm/deps/rewriter-deps'):
            if (cand / 'capstone-5.0.7/src/CMakeLists.txt').is_file() and (cand / 'lz4-4.4.5/lz4libs/lz4.c').is_file():
                deps_env = str(cand)
                break
    if not deps_env:
        target = work / 'rewriter-deps'
        print(f'  固定依赖不在默认位置，下载到 {target}（PyPI 钉版 sdist，双 sha256）')
        if not dry:
            run([probe, REPO / 'runtime/rewriter/prepare_deps.py', target], capture=True)
        deps_env = str(target)
    env = dict(os.environ, S2A_REWRITER_DEPS=str(deps_env))
    if not dry:
        print('  编译/定位 C 改写器（首次会编 Capstone+LZ4，约 2–5 分钟；这期间无输出属正常）', flush=True)
        out = run([probe, REPO / 'pack/rewriter.py', 'c-path'], env=env, capture=True)
        binary = out.stdout.strip().splitlines()[-1]
        if not Path(binary).is_file():
            die(f'pack/rewriter.py c-path 没给出可用二进制：{binary}')
        print(f'  改写器 {binary}', flush=True)
        return Path(binary), env
    return Path("<build/rewriter-cli/*/s2a-rewrite>"), env


def widen_scan(root, work, rewriter_env, dry, skip):
    out = work / 'widen_sites.tsv'
    if skip:
        print('  跳过宽屏扫描（--no-widen）：改写器第 4 参不传，宽屏不加')
        return None
    script = REPO / 'graphics/widen/scan/wide_scan.py'
    if not script.is_file():
        print(f'  {script} 不存在，跳过宽屏扫描')
        return None
    if not dry:
        r = subprocess.run([sys.executable, str(script), str(root / 'exefs'), '--tsv', str(out)],
                           capture_output=True, text=True)
        (work / 'widen_scan.log').write_text((r.stdout or '') + (r.stderr or ''), encoding='utf-8')
        if r.returncode != 0:
            print(f'  【黄】宽屏扫描失败（rc={r.returncode}），不带宽屏表继续')
            return None
    return out if (dry or out.is_file()) else None


def rewrite_modules(root, work, binary, rewriter_env, modules, widen_tsv, dry):
    step('逐模块改写（S2A_TARGET=ohos）')
    env = dict(rewriter_env)
    env['S2A_TARGET'] = 'ohos'
    env.setdefault('S2A_REWRITE_SPIN', '1')   # 与 stage_rewrite.sh 缺省一致
    gaps = []
    for m in modules:
        nso = root / 'exefs' / m
        argv = [binary, nso, work, m] + ([widen_tsv] if widen_tsv else [])
        if dry:
            print(f'  $ S2A_TARGET=ohos {" ".join(str(x) for x in argv)}')
            continue
        print(f'  {m}: 改写中…（{nso.stat().st_size} B，几十秒到两分钟）', flush=True)
        r = subprocess.run([str(x) for x in argv], env=env, capture_output=True, text=True)
        (work / f'{m}.rewrite.log').write_text((r.stdout or '') + (r.stderr or ''), encoding='utf-8')
        patched = work / f'{m}.patched.bin'
        if r.returncode == 3 and patched.is_file():
            gaps.append(m)   # 有缺口、产物照出：同 stage_rewrite.sh 降级继续
            print(f'  【黄】{m}：改写报缺口（rc=3），产物照出，降级继续（{work / (m + ".rewrite.log")}）')
        elif r.returncode != 0:
            die(f'{m} 改写失败（rc={r.returncode}），日志 {work / (m + ".rewrite.log")}')
        missing = [p for p in (f'{m}.patched.bin', f'{m}.fixups.tsv', f'{m}.gates.tsv') if not (work / p).is_file()]
        if missing:
            die(f'{m} 改写缺产物：{missing}')
        print(f'  {m}: patched {(work / (m + ".patched.bin")).stat().st_size} B')
    return gaps


def check_fixups_target(work, modules):
    # 载体生成器只认 TARGET=ohos / REWRITE_ABI=ohos-sp-safe-v1；先在这里说清楚
    for m in modules:
        fix = work / f'{m}.fixups.tsv'
        if not fix.is_file():
            continue
        head = fix.read_text(encoding='utf-8').splitlines()[:6]
        target = next((l.split('\t')[1] for l in head if l.startswith('# TARGET\t')), None)
        abi = next((l.split('\t')[1] for l in head if l.startswith('# REWRITE_ABI\t')), None)
        if target != 'ohos':
            die(f'{m}.fixups.tsv 的 TARGET 不是 ohos（实际 {target}）：改写器没吃 S2A_TARGET=ohos？')
        if abi not in ('ohos-sp-safe-v1', 'ohos-below-sp-v1'):
            die(f'{m}.fixups.tsv 的 REWRITE_ABI 不认识：{abi}')


def build_carriers(work, sdk, modules, dry):
    step('生成已签名模块载体（ohos/build_signed_modules.py）')
    carriers = work / 'carriers'
    if not dry and carriers.exists():
        # 生成器对每个模块用 exist_ok=False 建目录，重跑时必须先清掉上一轮产物
        print(f'  清掉上一轮载体目录 {carriers}', flush=True)
        shutil.rmtree(carriers)
    argv = [sys.executable, REPO / 'ohos/build_signed_modules.py',
            '--input', work, '--output', carriers, '--native-sdk', sdk, '--modules', *modules]
    if dry:
        print(f'  $ {" ".join(str(x) for x in argv)}')
        return carriers
    run(argv, capture=True)
    for m in modules:
        found = sorted((carriers / m).glob('libs2a_guest_*.so')) if (carriers / m).is_dir() else []
        if not found:
            die(f'模块 {m} 没有产出载体（{carriers / m}）')
        print(f'  {m}: {found[0].name}（{found[0].stat().st_size} B）')
    return carriers


def link_or_copy(src, dst):
    # 同一文件系统用硬链接省盘（云笔记本盘小、游戏大）；跨盘回退复制
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def assemble(root, work, key, title, version, module_dir, modules, aspect, patch, icon, carriers, dry):
    step('组装包根（ready.json / s2arm-import.json / game / 模块目录）')
    pack_root = work / 'pack-root'
    if not dry:
        if pack_root.exists():
            shutil.rmtree(pack_root)
        (pack_root / 'game').mkdir(parents=True)
        # 解包器（pack/nx_unpack）两种资源形态都收：romfs/ 散文件，或 romfs.std 标准镜像。
        # 宿主把 game 当 RomFS 根；封面固定 game/icon.jpg（解包器把 icon.jpg 放在产物根）。
        romfs = root / 'romfs'
        image = root / 'romfs.std'
        if romfs.is_dir():
            for p in romfs.rglob('*'):
                target = pack_root / 'game' / p.relative_to(romfs)
                if p.is_dir():
                    target.mkdir(parents=True, exist_ok=True)
                else:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    link_or_copy(p, target)
            print(f'  资源：romfs/ 散文件 → game/')
        elif image.is_file():
            link_or_copy(image, pack_root / 'game' / 'romfs.std')
            print(f'  资源：romfs.std 镜像 → game/romfs.std（{image.stat().st_size} B）')
        else:
            die('产物根里既没有 romfs/ 也没有 romfs.std：解包没出资源？')
        cover = icon or next((c for c in (root / 'icon.jpg', root / 'romfs' / 'icon.jpg',
                                          pack_root / 'game' / 'icon.jpg') if c.is_file()), None)
        if not cover:
            die('封面 icon.jpg 找不到：用 --icon 指定，或让解包产物根自带 icon.jpg')
        target_cover = pack_root / 'game' / 'icon.jpg'
        if Path(cover).resolve() != target_cover.resolve():
            link_or_copy(Path(cover), target_cover)
        # 模块目录：宿主 s2a_module_map(dir, name) 按扁平名字读
        # <dir>/<name>.patched.bin + <dir>/<name>.fixups.tsv，同前缀找 <name>.gates.tsv。
        # 载体 .so 由 signed_module.c 以裸 soname dlopen，必须进 HAP 的 libs/arm64-v8a/；
        # 这里同时留一份在 hap-libs/ 供注入，包内也放一份（不生效也不碍事）。
        mod_root = pack_root / module_dir
        mod_root.mkdir(parents=True, exist_ok=True)
        hap_libs = work / 'hap-libs'
        if hap_libs.exists():
            shutil.rmtree(hap_libs)
        hap_libs.mkdir(parents=True)
        for m in modules:
            for suffix in ('.patched.bin', '.fixups.tsv', '.gates.tsv'):
                src = work / f'{m}{suffix}'
                if not src.is_file():
                    die(f'缺 {src}：改写没出这个文件，装载器会读不到')
                link_or_copy(src, mod_root / src.name)
            found = sorted((carriers / m).glob('libs2a_guest_*.so')) if (carriers / m).is_dir() else []
            if not found:
                die(f'模块 {m} 没找到载体 .so（{carriers / m}）')
            for so in found:
                link_or_copy(so, mod_root / so.name)
                link_or_copy(so, hap_libs / so.name)
        print(f'  模块目录 {module_dir}/：{len(modules)} 组 *.patched.bin/*.fixups.tsv/*.gates.tsv + 载体 .so')
        print(f'  HAP 载体（要注入 libs/arm64-v8a/）：{hap_libs}（{len(list(hap_libs.glob("*.so")))} 个）')

        # 直连图形描述符：外壳 checkGame 硬性要求 <module_dir>/graphics.v1.json 存在，
        # 否则禁用「开始游戏」并提示「没有直连图形库」。消费端 C1 测试明确接受空库
        # （files: [] + profiles: []），所以这里给一个 schema 合法的空库描述符：
        # 外壳放行、引擎按需编译 shader。真正的预编译库要 direct_library.py 从设备抓取的
        # shader 结果构建（上游流程，鸿蒙侧未接）。
        def sha_file(path: Path) -> str:
            h = hashlib.sha256()
            h.update(path.read_bytes())
            return h.hexdigest()

        rows = []
        for m in modules:
            for suffix in ('.patched.bin', '.fixups.tsv', '.gates.tsv'):
                f = mod_root / f'{m}{suffix}'
                rows.append(f'{m}{suffix}\t{sha_file(f)}')
        module_set = hashlib.sha256('\n'.join(sorted(rows)).encode()).hexdigest()
        romfs_img = pack_root / 'game' / 'romfs.std'
        if romfs_img.is_file():
            content_root = sha_file(romfs_img)
        else:
            game_rows = sorted(f'{p.relative_to(pack_root / "game").as_posix()}\t{sha_file(p)}'
                               for p in (pack_root / 'game').rglob('*') if p.is_file())
            content_root = hashlib.sha256('\n'.join(game_rows).encode()).hexdigest()
        descriptor = {
            'schema': 's2a-graphics-v1',
            'titleId': title,
            'gameContentRoot': 'sha256-' + content_root,
            'moduleSetDigest': 'sha256-' + module_set,
            'frontend': 'nvn',
            'backend': 'vulkan-direct',
            'directABI': 1,
            'translatorClosure': 's2a-dc1-' + '0' * 64,
            'sourceParserVersion': 1,
            'profiles': [],
            'files': [],
            'runtimeCompilerABI': 's2a-direct-compile-v1',
        }
        (mod_root / 'graphics.v1.json').write_text(json.dumps(descriptor, indent=2), encoding='utf-8')
        print(f'  graphics.v1.json：空库描述符（无预编译 shader，引擎按需编译；真库需 direct_library.py 抓取）')

        # GPU 驱动模块名单：引擎直连装载时会 open 这个文件，打不开直接 FATAL
        # （「出包每款必写，缺了 / 打不开不能当没有驱动模块照装」）。它的作用是列出
        # 客体自带的 GPU 驱动模块名——那些模块不装载、由直连图形层代答。本包的游戏
        # exefs 里没有驱动模块，所以写空表（0 行 = 没有驱动模块），但文件必须在。
        (mod_root / 'gpu_drivers.tsv').write_text('', encoding='utf-8')
        print('  gpu_drivers.tsv：0 行（本包无客体 GPU 驱动模块；文件在，引擎才肯继续）')
    ready = {
        'titleId': title,
        'version': version,
        'modules': modules,
        'moduleDirectory': module_dir,
    }
    if aspect:
        ready['presentationAspect'] = aspect
    if patch:
        kind, _, value = patch.partition('=')
        ready['patches'] = [{'kind': kind, 'fps': int(value)}] if kind == 'fps' else [{'kind': kind}]
    if not dry:
        (pack_root / 'ready.json').write_text(json.dumps(ready, ensure_ascii=False, indent=2), encoding='utf-8')
        (pack_root / 's2arm-import.json').write_text(json.dumps({'key': key}), encoding='utf-8')
    print('  ready.json:', json.dumps(ready, ensure_ascii=False))
    return pack_root


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--root', required=True, type=Path, help='解包产物根（含 exefs/ 与 romfs/）')
    ap.add_argument('--icon', type=Path, help='封面 jpg（缺省用 romfs 里的 icon.jpg）')
    ap.add_argument('--key', required=True, help='导入 key（^[a-z0-9][a-z0-9-]{0,63}$）')
    ap.add_argument('--title-id', help='16 位 hex；缺省从 exefs/main.npdm 的 ACI0 读')
    ap.add_argument('--version', required=True, help='版本号（进 contentVersion）')
    ap.add_argument('--module-dir', default='ohos', help='包内模块目录名（缺省 ohos）')
    ap.add_argument('--modules', help='逗号分隔模块名；缺省按 exefs 里的 main/sdk/subsdk*（main 置首）')
    ap.add_argument('--aspect', help='宽屏比例，如 53:33；不写=原比例')
    ap.add_argument('--patch', help='kind=value，如 fps=60')
    ap.add_argument('--native-sdk', type=Path, help='OHOS native SDK（默认 $OHOS_SDK 或模拟器缓存）')
    ap.add_argument('--out', type=Path, default=Path('out'), help='输出目录')
    ap.add_argument('--split-bytes', type=int, help='分卷大小（如 1073741824）')
    ap.add_argument('--work', type=Path, help='中间目录（缺省 out/.work-<key>）')
    ap.add_argument('--no-widen', action='store_true', help='跳过宽屏扫描')
    ap.add_argument('--dry-run', action='store_true', help='只打印将要执行的命令，不做改动')
    args = ap.parse_args()

    root = args.root.resolve()
    if not (root / 'exefs').is_dir():
        die(f'{root} 里没有 exefs/（不是解包产物根）')
    if not KEY_RE.match(args.key):
        die(f'key 不合法：{args.key}')
    title = args.title_id.upper() if args.title_id else read_title_id(root)
    if not TITLE_RE.match(title):
        die(f'titleId 不是 16 位 hex：{title}')
    if args.modules:
        modules = [m.strip() for m in args.modules.split(',') if m.strip()]
    else:
        modules = module_names(root)
    if modules[0] != 'main':
        die('modules[0] 必须是 main')
    work = (args.work or (args.out / f'.work-{args.key}')).resolve()
    work.mkdir(parents=True, exist_ok=True)
    args.out.mkdir(parents=True, exist_ok=True)
    sdk = resolve_sdk(args.native_sdk) if not args.dry_run else Path(args.native_sdk or '<sdk>')

    print(f'根       {root}')
    print(f'titleId  {title}')
    print(f'模块     {",".join(modules)}')
    print(f'工作目录 {work}')

    binary, rewriter_env = ensure_rewriter(work, args.dry_run)
    widen_tsv = widen_scan(root, work, rewriter_env, args.dry_run, args.no_widen)
    gaps = rewrite_modules(root, work, binary, rewriter_env, modules, widen_tsv, args.dry_run)
    if not args.dry_run:
        check_fixups_target(work, modules)
    carriers = build_carriers(work, sdk, modules, args.dry_run)
    pack_root = assemble(root, work, args.key, title, args.version, args.module_dir,
                         modules, args.aspect, args.patch, args.icon, carriers, args.dry_run)

    step('出包（未压缩 tar）')
    argv = [sys.executable, Path(__file__).with_name('package.py'),
            '--game', pack_root / 'game', '--modules-dir', pack_root / args.module_dir,
            '--key', args.key, '--title-id', title, '--version', args.version,
            '--module-dir', args.module_dir, '--module-names', ','.join(modules),
            '--out', args.out]
    if args.aspect:
        argv += ['--aspect', args.aspect]
    if args.patch:
        argv += ['--patch', args.patch]
    if args.split_bytes:
        argv += ['--split-bytes', str(args.split_bytes)]
    if args.dry_run:
        print(f'  $ {" ".join(str(x) for x in argv)}')
        return
    run(argv)
    tar = args.out / f'{args.key}.tar'
    files = sorted(args.out.glob(f'{args.key}.tar*'))
    for f in files:
        digest = hashlib.sha256(f.read_bytes()).hexdigest()
        print(f'  {f.name}  {f.stat().st_size} B  sha256 {digest}')
    if gaps:
        print(f'\n【黄】以下模块改写有缺口、照出包（同上游 rc=3 降级口径）：{",".join(gaps)}')
    print('\n完成。手机上：游戏库 → 导入游戏 → 选中 tar（分卷一次选全）。')
    print('注意：这条 ohos 出包线从未在真机上验过（build_signed_modules 的 deviceExecutionVerified=false）；'
          '首次导入后启动若报模块错误，先看 states/<titleId>/debug-env.txt 与 hilog。')


if __name__ == '__main__':
    main()