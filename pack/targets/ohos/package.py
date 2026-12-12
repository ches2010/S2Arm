#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""鸿蒙交付包（未压缩 tar / 可分卷）出包器。

契约见 docs/OHOS-PACK-SPEC.md（反推自 TarImport.ets / Index.ets / host_ohos.c）。
本文件只做三件事：校验输入 → 写 tar → 回读自检。不猜、不补、不"尽力而为"：
任何一条不满足就报错退出，绝不产出手机装不上的包。

用法::

    python package.py --game <资源树> --modules <模块目录> --key dark2 \\
        --title-id 01006F8002326000 --version 1.0.0 \\
        --module-dir ohos --modules main,nvn \\
        --out out/ [--split-bytes 4GiB] [--dry-run]

    python package.py --verify out/dark2.tar

分卷：写完后按 --split-bytes 切成 <name>.tar.001/.002…（读取端按文件名排序拼接）。
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import re
import sys
import tarfile
import tempfile
from pathlib import Path

KEY_RE = re.compile(r'^[a-z0-9][a-z0-9-]{0,63}$')
TITLE_RE = re.compile(r'^[0-9A-Fa-f]{16}$')
DIR_RE = re.compile(r'^[a-z][a-z0-9-]*$')
MODULE_RE = re.compile(r'^[a-z][a-z0-9-]*$')
ASPECT_RE = re.compile(r'^[0-9]{1,5}:[0-9]{1,5}$')
ACCENT_RE = re.compile(r'^#[0-9A-Fa-f]{6}$')

READY_MAX = 65536          # Index.ets: ready.json > 64 KiB 视为无效包
MODULE_NAME_MAX = 15       # host_ohos.c: g_modules[16][16]
MODULE_COUNT_MAX = 16
BLOCK = 512


class Bad(Exception):
    pass


def _check_arcname(name: str) -> str:
    """读取端 safe()：相对、无 ..、无反斜杠、无空段。"""
    if name.startswith('/') or '\\' in name:
        raise Bad(f'非法路径：{name}')
    parts = [p for p in name.split('/') if p not in ('', '.')]
    if not parts or any(p == '..' for p in parts):
        raise Bad(f'非法路径：{name}')
    return '/'.join(parts)


def build_ready(args) -> dict:
    modules = [m.strip() for m in args.modules.split(',') if m.strip()]
    if not modules:
        raise Bad('--modules 不能为空；第 0 项必须是 main')
    if modules[0] != 'main':
        raise Bad(f'modules[0] 必须是 main，收到 {modules[0]!r}')
    if len(modules) > MODULE_COUNT_MAX:
        raise Bad(f'modules 最多 {MODULE_COUNT_MAX} 项，收到 {len(modules)}')
    for m in modules:
        if not MODULE_RE.match(m):
            raise Bad(f'模块名不合法（^[a-z][a-z0-9-]*$）：{m!r}')
        if len(m) > MODULE_NAME_MAX:
            raise Bad(f'模块名超过 {MODULE_NAME_MAX} 字符：{m!r}')
    if len(set(modules)) != len(modules):
        raise Bad(f'modules 有重复：{modules}')

    if not TITLE_RE.match(args.title_id):
        raise Bad(f'titleId 必须是 16 位十六进制：{args.title_id!r}')
    if not KEY_RE.match(args.key):
        raise Bad(f'key 不合法（^[a-z0-9][a-z0-9-]{{0,63}}$）：{args.key!r}')
    if not args.version.strip():
        raise Bad('--version 不能为空（进 contentVersion，用于升级判定）')
    if not DIR_RE.match(args.module_dir):
        raise Bad(f'moduleDirectory 不合法（^[a-z][a-z0-9-]*$）：{args.module_dir!r}')

    relevant = {
        'name': args.name or None,
        'displayName': args.display_name or None,
        'titleId': args.title_id.upper(),
        'version': args.version.strip(),
        'modules': modules,
        'moduleDirectory': args.module_dir,
    }
    if args.aspect:
        if not ASPECT_RE.match(args.aspect):
            raise Bad(f'presentationAspect 不合法（w:h）：{args.aspect!r}')
        relevant['presentationAspect'] = args.aspect
    if args.accent:
        if not ACCENT_RE.match(args.accent):
            raise Bad(f'accent 必须是 #RRGGBB：{args.accent!r}')
        relevant['accent'] = args.accent
    patches = []
    for item in args.patch or []:
        kind, _, value = item.partition('=')
        kind, value = kind.strip(), value.strip()
        if not kind or not value:
            raise Bad(f'--patch 需要 kind=value，收到 {item!r}')
        patch = {'kind': kind}
        if kind == 'fps':
            patch['fps'] = int(value)
        elif kind == 'aspect':
            patch['aspect'] = value
        else:
            patch['value'] = value
        patches.append(patch)
    if patches:
        relevant['patches'] = patches
    return {k: v for k, v in relevant.items() if v is not None}


def check_tree(game: Path, modules_dir: Path, module_dir_name: str, modules: list[str]) -> None:
    if not game.is_dir():
        raise Bad(f'--game 不是目录：{game}')
    icon = game / 'icon.jpg'
    if not icon.is_file():
        raise Bad(f'缺少封面 {icon}（外壳按 game/icon.jpg 取封面，没有会显示空白）')
    if icon.stat().st_size == 0:
        raise Bad(f'封面是空文件：{icon}')
    if not modules_dir.is_dir():
        raise Bad(f'--modules 不是目录：{modules_dir}')
    missing = [m for m in modules if not any(modules_dir.glob(m + '.*')) and not (modules_dir / m).exists()]
    if missing:
        raise Bad(f'{module_dir_name}/ 下找不到这些模块：{missing}')
    # 防止误把整个工作目录打进去
    for p in (game, modules_dir):
        resolved = p.resolve()
        if resolved == Path(resolved.anchor):
            raise Bad(f'拒绝打包根目录：{resolved}')


def _add_bytes(tar: tarfile.TarFile, name: str, data: bytes) -> None:
    info = tarfile.TarInfo(_check_arcname(name))
    info.size = len(data)
    info.mtime = int(os.environ.get('SOURCE_DATE_EPOCH', '0') or 0)
    info.mode = 0o644
    info.uid = info.gid = 0
    info.uname = info.gname = ''
    tar.addfile(info, io.BytesIO(data))


def _add_tree(tar: tarfile.TarFile, root: Path, arc_prefix: str) -> int:
    count = 0
    for path in sorted(root.rglob('*')):
        rel = path.relative_to(root).as_posix()
        arc = _check_arcname(f'{arc_prefix}/{rel}')
        if path.is_symlink():
            raise Bad(f'包内不允许链接：{path}')
        if path.is_dir():
            info = tarfile.TarInfo(arc)
            info.type = tarfile.DIRTYPE
            info.mode = 0o755
            info.mtime = int(os.environ.get('SOURCE_DATE_EPOCH', '0') or 0)
            info.uid = info.gid = 0
            info.uname = info.gname = ''
            tar.addfile(info)
            continue
        if not path.is_file():
            raise Bad(f'包内只允许普通文件与目录：{path}')
        info = tar.gettarinfo(str(path), arc)
        info.uid = info.gid = 0
        info.uname = info.gname = ''
        info.mode = 0o644
        with path.open('rb') as fh:
            tar.addfile(info, fh)
        count += 1
    return count


def write_tar(args, ready: dict, out_dir: Path) -> list[Path]:
    game = Path(args.game).expanduser()
    modules_dir = Path(args.modules_dir).expanduser()
    out_dir.mkdir(parents=True, exist_ok=True)
    target = out_dir / (args.key + '.tar')

    ready_bytes = json.dumps(ready, ensure_ascii=False, indent=2).encode('utf-8')
    if len(ready_bytes) > READY_MAX:
        raise Bad(f'ready.json 有 {len(ready_bytes)} 字节，超过 {READY_MAX} 上限')
    import_bytes = json.dumps({'key': args.key}, ensure_ascii=False).encode('utf-8')

    with tempfile.NamedTemporaryFile(prefix='s2a-ohos-', suffix='.tar', dir=str(out_dir), delete=False) as tmp:
        tmp_path = Path(tmp.name)
    written = 0
    try:
        with tarfile.open(tmp_path, mode='w', format=tarfile.PAX_FORMAT) as tar:
            _add_bytes(tar, 'ready.json', ready_bytes)
            _add_bytes(tar, 's2arm-import.json', import_bytes)
            written += _add_tree(tar, game, 'game')
            written += _add_tree(tar, modules_dir, args.module_dir)
        checked = verify(tmp_path)   # 分卷前先整体回读，避免拿半个包自欺
        if args.split_bytes:
            parts = _split(tmp_path, target, args.split_bytes)
            tmp_path.unlink()
            return parts, checked
        os.replace(tmp_path, target)
        return [target], checked
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def _split(src: Path, target: Path, chunk: int) -> list[Path]:
    if chunk < 1024 * 1024:
        raise Bad('--split-bytes 至少 1 MiB')
    parts: list[Path] = []
    with src.open('rb') as fh:
        index = 1
        while True:
            data = fh.read(chunk)
            if not data:
                break
            part = target.with_name(f'{target.name}.{index:03d}')
            part.write_bytes(data)
            parts.append(part)
            index += 1
    if not parts:
        raise Bad('空包：源数据为 0 字节')
    return parts


def verify(path: Path) -> dict:
    """按读取端的规则回读一遍。返回摘要；任何一条不满足直接抛 Bad。"""
    problems: list[str] = []
    ready = None
    key = None
    files = 0
    total = 0
    has_game = False
    with tarfile.open(path, mode='r:') as tar:
        for info in tar:
            name = info.name
            try:
                _check_arcname(name)
            except Bad as error:
                problems.append(str(error))
                continue
            if info.issym() or info.islnk():
                problems.append(f'链接条目：{name}')
                continue
            if not (info.isfile() or info.isdir()):
                problems.append(f'非法条目类型：{name}')
                continue
            if info.isfile():
                files += 1
                total += info.size
            if name == 'ready.json' and info.isfile():
                if info.size > READY_MAX:
                    problems.append(f'ready.json 超过 {READY_MAX} 字节')
                ready = json.loads(tar.extractfile(info).read().decode('utf-8'))
            elif name == 's2arm-import.json' and info.isfile():
                key = json.loads(tar.extractfile(info).read().decode('utf-8')).get('key')
            elif name.startswith('game/'):
                has_game = True
        names = set(tar.getnames())
    if ready is None:
        problems.append('缺 ready.json（手机上会报 package_not_s2arm）')
    if not isinstance(key, str) or not KEY_RE.match(key or ''):
        problems.append(f's2arm-import.json 的 key 不合法：{key!r}')
    if not has_game:
        problems.append('缺 game/ 资源树')
    if 'game/icon.jpg' not in names:
        problems.append('缺 game/icon.jpg')
    # 外壳 checkGame 硬性要求 <moduleDirectory>/graphics.v1.json（直连图形描述符），缺了会禁用开始
    if isinstance(ready, dict):
        _md = ready.get('moduleDirectory') or 'ohos'
        if f'{_md}/graphics.v1.json' not in names:
            problems.append(f'缺 {_md}/graphics.v1.json（外壳会报「没有直连图形库」）')
    if isinstance(ready, dict):
        if not TITLE_RE.match(str(ready.get('titleId', ''))):
            problems.append(f'ready.json.titleId 不合法：{ready.get("titleId")!r}')
        modules = ready.get('modules')
        if not isinstance(modules, list) or not modules or modules[0] != 'main':
            problems.append('ready.json.modules 缺失或第 0 项不是 main')
        module_dir = ready.get('moduleDirectory') or 'ohos'
        if not DIR_RE.match(str(module_dir)):
            problems.append(f'moduleDirectory 不合法：{module_dir!r}')
        elif isinstance(modules, list):
            # 宿主 s2a_module_map(dir, name) 按扁平文件名读：<dir>/<name>.patched.bin 与
            # <dir>/<name>.fixups.tsv，同前缀再找 <name>.gates.tsv（signed_module.c 用它校验闸口）。
            need = []
            for m in modules:
                for suffix in ('.patched.bin', '.fixups.tsv', '.gates.tsv'):
                    if f'{module_dir}/{m}{suffix}' not in names:
                        need.append(f'{module_dir}/{m}{suffix}')
            if need:
                problems.append('包里缺模块文件（宿主按扁平名读，不是子目录）：' + '、'.join(need))
        aspect = ready.get('presentationAspect')
        if aspect is not None and not ASPECT_RE.match(str(aspect)):
            problems.append(f'presentationAspect 不合法：{aspect!r}')
    if problems:
        raise Bad('回读自检未通过：\n  - ' + '\n  - '.join(problems))
    return {'key': key, 'files': files, 'bytes': total, 'ready': ready}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description='S2Arm 鸿蒙交付包（未压缩 tar）出包器')
    parser.add_argument('--game', type=Path, help='资源树目录（将作为 game/）')
    parser.add_argument('--modules-dir', type=Path, help='模块目录（已签名载体）')
    parser.add_argument('--key', help='导入 key，^[a-z0-9][a-z0-9-]{0,63}$')
    parser.add_argument('--title-id', help='16 位十六进制程序号')
    parser.add_argument('--version', help='版本号（进 contentVersion）')
    parser.add_argument('--name', default='')
    parser.add_argument('--display-name', default='')
    parser.add_argument('--module-dir', default='ohos', help='模块目录名，缺省 ohos')
    parser.add_argument('--module-names', dest='modules', help='逗号分隔，第 0 项 main')
    parser.add_argument('--aspect', default='', help='宽屏比例，如 53:33；不写=原比例')
    parser.add_argument('--accent', default='')
    parser.add_argument('--patch', action='append', help='kind=value，如 fps=60')
    parser.add_argument('--out', type=Path, default=Path('out'))
    parser.add_argument('--split-bytes', type=int, default=0)
    parser.add_argument('--dry-run', action='store_true')
    parser.add_argument('--verify', type=Path)
    args = parser.parse_args(argv)

    try:
        if args.verify:
            summary = verify(args.verify)
            print(json.dumps(summary, ensure_ascii=False, indent=2))
            return 0
        for required in ('game', 'modules_dir', 'modules', 'key', 'title_id', 'version'):
            if not getattr(args, required):
                raise Bad(f'缺参数 --{required.replace("_", "-")}')
        ready = build_ready(args)
        check_tree(Path(args.game).expanduser(), Path(args.modules_dir).expanduser(),
                   args.module_dir, ready['modules'])
        if args.dry_run:
            print('[dry-run] ready.json:')
            print(json.dumps(ready, ensure_ascii=False, indent=2))
            print(f'[dry-run] 将打包 game={args.game} + {args.module_dir}={args.modules_dir}')
            return 0
        parts, checked = write_tar(args, ready, args.out.expanduser())
        summary = {'parts': [], 'ready': ready}
        for part in parts:
            digest = hashlib.sha256()
            with part.open('rb') as fh:
                for block in iter(lambda: fh.read(8 << 20), b''):
                    digest.update(block)
            summary['parts'].append({'name': part.name, 'bytes': part.stat().st_size,
                                     'sha256': digest.hexdigest()})
        summary['self_check'] = checked
        manifest = parts[0].with_name(parts[0].name.split('.tar')[0] + '.manifest.json')
        manifest.write_text(json.dumps(summary, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
        print(json.dumps(summary, ensure_ascii=False, indent=2))
        print(f'写入 {manifest}')
        return 0
    except Bad as error:
        print(f'错误：{error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
