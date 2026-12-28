#!/usr/bin/env python3
"""打包 assets 分区镜像（与 app/apps/utils/assets/assets_partition.{h,cpp} 配套）。

格式（全部小端、4 字节成员、无对齐填充）:
  [16B 表头: magic 'ASTB' | version=1 | count | reserved]
  [count × 40B 条目: name[32] (0 填充) | offset | size]   offset 相对镜像起始
  [资产数据，起始位置 4 字节对齐]

资产来源:
  font_zh_30 — managed_components/78__xiaozhi-fonts/cbin/font_puhui_common_30_4.bin
               (2.5MB 全量中文; 2026-12-28 起由内嵌 app 镜像改放这里, 固件
               factory 分区当时已用 93%。⚠️ 本资产进 res 后刷机必须连 res 一起刷,
               否则中文全部回落默认拉丁字体; 见 app/apps/utils/cbin_fonts.h)
  font_zh_24 — app/assets/fonts/font_puhui_common_24_4.bin (tools/gen_cbin_font.py 自产)
  font_zh_20 — managed_components/78__xiaozhi-fonts/cbin/font_puhui_common_20_4.bin

已移除: home_bg (1.76MB 主页壁纸, 2026-10 起设备侧零引用, 2026-12-28 清出为
         font_zh_30 腾位置; 桌面模拟器仍直接链接 app/assets/images/home_bg.c)

用法: python3 tools/pack_assets.py [输出.img]   （默认 build/assets.img）
"""
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # platforms/tab5

MAGIC = 0x42545341  # 'ASTB'
VERSION = 1
NAME_LEN = 32
ENTRY_SIZE = 40




def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "assets.img")

    # 30px 全量中文: 原内嵌在 app 镜像 (xiaozhi_core EMBED_FILES), 挪到 res
    font30 = open(
        os.path.join(ROOT, "managed_components/78__xiaozhi-fonts/cbin/"
                      "font_puhui_common_30_4.bin"), "rb").read()

    font20 = open(
        os.path.join(ROOT, "managed_components/78__xiaozhi-fonts/cbin/"
                      "font_puhui_common_20_4.bin"), "rb").read()
    # 24px 中间号: 自产 (gen_cbin_font.py 从 puhei-common.ttf 生成, 存仓库)
    font24 = open(
        os.path.join(ROOT, "../../app/assets/fonts/"
                      "font_puhui_common_24_4.bin"), "rb").read()

    # 注: app_ssh 终端 CJK 用 font_zh_24(cbin), 自产 GB2312 点阵方案已弃
    # (gen_cjk_font.py 留档; 若复活须解决资产间 4 字节对齐)

    pinyin_tbl = open(
        os.path.join(ROOT, "../../app/assets/fonts/pinyin_tbl.bin"), "rb").read()

    # GBK→Unicode u16 表 (gen_gbk_tbl.py 生成; 邮件直连 GBK/GB2312 解码用,
    # mail_mime.cpp gbk_index() 与其索引公式严格一致)
    gbk_tbl = open(
        os.path.join(ROOT, "../../app/assets/fonts/gbk_tbl.bin"), "rb").read()
    if len(gbk_tbl) % 4 != 0:                  # 资产间 4 字节对齐铁律
        gbk_tbl += b"\x00" * (4 - len(gbk_tbl) % 4)

    assets = [("font_zh_30", font30), ("font_zh_20", font20), ("font_zh_24", font24),
              ("pinyin_tbl", pinyin_tbl), ("gbk_tbl", gbk_tbl)]

    PART_SIZE = 0x580000   # partitions.csv: res 5.5M @0x910000

    header_size = 16 + ENTRY_SIZE * len(assets)
    off = (header_size + 3) & ~3  # 数据区 4 字节对齐
    entries, blob = [], bytearray(b"\xff" * off)  # 空洞填 0xff（flash 擦除态）
    for name, data in assets:
        entries.append((name.encode(), off, len(data)))
        blob += data
        off += len(data)
        # 资产间 4 字节对齐 (2026-11-22 硬保障: mmap 后 u16 表按指针直读,
        # 非对齐资产曾致自产点阵方案翻车; pad 进 off/blob 双侧)
        pad = (-off) % 4
        if pad:
            blob += b"\x00" * pad
            off += pad

    if off > PART_SIZE:
        raise RuntimeError(f"assets image {off} bytes exceeds res partition {PART_SIZE}")

    img = bytearray()
    img += struct.pack("<IIII", MAGIC, VERSION, len(assets), 0)
    for name, eoff, esize in entries:
        nb = name[: NAME_LEN - 1].ljust(NAME_LEN, b"\0")
        img += struct.pack("<32sII", nb, eoff, esize)
    assert len(img) == header_size
    img += blob[header_size:]

    os.makedirs(os.path.dirname(out), exist_ok=True)
    open(out, "wb").write(img)
    for name, eoff, esize in entries:
        print(f"{name.decode():<12} off=0x{eoff:06x} size={esize} ({esize/1024:.0f} KB)")
    print(f"total image: {len(img)} bytes ({len(img)/1024/1024:.2f} MB) -> {out}")


if __name__ == "__main__":
    main()
