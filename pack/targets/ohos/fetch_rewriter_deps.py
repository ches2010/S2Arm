#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""取改写器钉版依赖（capstone 5.0.7 / lz4 4.4.5 的 sdist）——直连 simple 索引。

`runtime/rewriter/prepare_deps.py` 走 `https://pypi.org/pypi/<name>/<ver>/json`，国内网络
经常 `TimeoutError: read operation timed out`。本脚本改为读 **simple 索引**（默认华为云，
依次回退清华 / 阿里 / 官方），按钉死 sha256 校验 sdist，解开到 --dest，布局与
prepare_deps.py 完全一致（`<dest>/capstone-5.0.7/src`、`<dest>/lz4-4.4.5/lz4libs`）。

之后：
    export S2A_REWRITER_DEPS=<dest>
    python3 pack/targets/ohos/cli.py ...   # cli.py 见到该变量就不再联网

用法：
    python3 pack/targets/ohos/fetch_rewriter_deps.py --dest ~/s2arm-work/rewriter-deps
"""
from pathlib import Path
import argparse
import hashlib
import io
import os
import re
import sys
import tarfile
import urllib.request
from urllib.parse import urljoin

PINS = {
    'capstone': ('5.0.7', '796bdd69b05fa124fc2aa2e74b9a0b3d4c4e7f3e02add5e583cf2f3bca282ede'),
    'lz4': ('4.4.5', '5f0b9e53c1e82e88c10d7c180069363980136b9d7a8306c4dca4f760d60c39f0'),
}
INDEXES = [
    'https://repo.huaweicloud.com/repository/pypi/simple',
    'https://pypi.tuna.tsinghua.edu.cn/simple',
    'https://mirrors.aliyun.com/pypi/simple',
    'https://pypi.org/simple',
]


def fetch(url, timeout=180):
    req = urllib.request.Request(url, headers={'User-Agent': 's2arm-fetch-deps'})
    return urllib.request.urlopen(req, timeout=timeout).read()


def sdist_url(name, version):
    last = None
    for index in INDEXES:
        page = f'{index.rstrip("/")}/{name}/'
        try:
            html = fetch(page).decode('utf-8', 'replace')
            match = re.search(r'href="([^"]*/' + re.escape(name) + r'-' + re.escape(version)
                              + r'\.tar\.gz[^"]*)"', html)
            if match:
                print(f'  索引 {index} 命中', file=sys.stderr)
                return urljoin(page, match.group(1).split('#')[0])
            last = f'{page} 里没有 {name}-{version}.tar.gz'
        except Exception as error:   # 网络错误/超时：换下一个镜像
            last = f'{page}: {type(error).__name__} {error}'
            print(f'  索引跳过：{last}', file=sys.stderr)
    raise SystemExit(f'【红】所有索引都取不到 {name}-{version}：{last}')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--dest', required=True, help='依赖根目录（之后设 S2A_REWRITER_DEPS 指向它）')
    args = ap.parse_args()
    dest = Path(args.dest).expanduser().resolve()
    dest.mkdir(parents=True, exist_ok=True)

    for name, (version, want) in PINS.items():
        extracted = dest / f'{name}-{version}'
        marker = extracted / ('src/CMakeLists.txt' if name == 'capstone' else 'lz4libs/lz4.c')
        if marker.is_file():
            print(f'{name} {version}：已就绪（{extracted}）')
            continue
        url = sdist_url(name, version)
        print(f'{name} {version}：下载 {url}')
        data = fetch(url, timeout=300)
        got = hashlib.sha256(data).hexdigest()
        if got != want:
            raise SystemExit(f'【红】{name} sha256 不符：{got}（期望 {want}）——镜像给了别的文件，换索引或人工核对')
        print(f'  sha256 {got} ✓（{len(data)} B）')
        with tarfile.open(fileobj=io.BytesIO(data)) as tar:
            tops = {Path(m.name).parts[0] for m in tar.getmembers() if m.name}
            if tops != {f'{name}-{version}'}:
                raise SystemExit(f'【红】{name} 打包根不是 {name}-{version}：{sorted(tops)}')
            try:
                tar.extractall(dest, filter='data')
            except TypeError:   # Python < 3.11.4 没有 filter 参数
                tar.extractall(dest)
        if not marker.is_file():
            raise SystemExit(f'【红】{name} 解开后缺 {marker.relative_to(dest)}')

    print(f'\n完成：{dest}')
    print(f'下一步：export S2A_REWRITER_DEPS={dest}  # 然后重跑 cli.py（它见到该变量就不再联网）')


if __name__ == '__main__':
    main()