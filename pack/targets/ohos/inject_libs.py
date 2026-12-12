#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""把 .so 注入 HAP 的 libs/arm64-v8a/（引擎与游戏载体都用它）。

为什么必须进 HAP：
  - 外壳 bridge_ohos.cpp：dlopen("libS2AEngine.so")
  - 载体装载 signed_module.c：dlopen("libs2a_guest_<build_id>.so")
  两者都是**裸 soname**，只能由系统动态链接器从 App 的 native libs 目录解析，
  也就是 HAP 里的 libs/arm64-v8a/。游戏包里的游戏数据（*.patched.bin/.fixups.tsv/
  .gates.tsv）留在包内，代码（载体）进 HAP——这正是 build_signed_modules.py 文档里
  「HAP-signable carriers」的意思。

用法：
  python3 inject_libs.py --hap shell.hap --out shell-signed-input.hap \\
      libS2AEngine.so libs2a_guest_1943....so libs2a_guest_2d36....so libs2a_guest_507f....so

之后用 hap-sign-tool 自签（outputs/ohos/scripts/sign-install.*），再装到手机。
"""
import argparse
import sys
import zipfile


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--hap', required=True, help='输入 HAP（未签名或已签名都可）')
    ap.add_argument('--out', required=True, help='输出 HAP（不能与输入同名）')
    ap.add_argument('libs', nargs='+', help='要注入的 .so 文件（aarch64）')
    args = ap.parse_args()
    if args.out == args.hap:
        raise SystemExit('输出不能覆盖输入；换一个 --out')

    adds = {}
    for path in args.libs:
        data = open(path, 'rb').read()
        if data[:4] != b'\x7fELF' or data[18:20] != b'\xb7\x00':
            raise SystemExit(f'{path} 不是 aarch64 ELF（e_machine 应为 0xB7）')
        name = path.replace('\\', '/').split('/')[-1]
        adds[f'libs/arm64-v8a/{name}'] = data

    with zipfile.ZipFile(args.hap) as zin:
        names = zin.namelist()
        if 'module.json' not in names:
            raise SystemExit('不是 HAP（缺 module.json）：' + args.hap)
        replaced = [n for n in adds if n in names]
        with zipfile.ZipFile(args.out, 'w', zipfile.ZIP_DEFLATED) as zout:
            for item in zin.infolist():
                if item.filename in adds:
                    continue
                zout.writestr(item, zin.read(item.filename))
            for arc, data in adds.items():
                zout.writestr(arc, data)

    with zipfile.ZipFile(args.out) as z:
        for arc in adds:
            print(f'{"替换" if arc in replaced else "新增"} {arc}：{z.getinfo(arc).file_size} B')
        print('HAP 内 native 库：')
        for n in sorted(x for x in z.namelist() if x.startswith('libs/')):
            print(f'  {z.getinfo(n).file_size:>10}  {n}')
    print(f'\n完成：{args.out}')
    print('下一步：用 outputs/ohos/scripts/sign-install.ps1（或 .sh）自签并安装。')


if __name__ == '__main__':
    sys.exit(main())