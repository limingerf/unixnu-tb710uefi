#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从菜单与驱动源码里抽取实际用到的字符，渲染成 4bpp（16 级抗锯齿灰度）点阵，生成 C 头文件。

支持 Linux Noto Sans CJK 与 Windows 微软雅黑（msyh/msyhbd），提供三档字号：
  - Small (30px, Regular) : 状态副标题、顶部遥测、底部提示
  - Body  (48px, Bold)    : 卡片标题、信息行、按钮文字
  - Title (68px, Bold)    : 顶部品牌标题、弹窗主标题

用法：
  python3 Scripts/gen_chinese_font.py \
      --sources Platform/Lenovo/tb710fuPkg/Applications/Tb710fuMenu/*.c \
                Platform/Lenovo/tb710fuPkg/Drivers/Tb710fuTouchDxe/Tb710fuTouchDxe.c \
                Platform/Lenovo/tb710fuPkg/Library/Tb710fuBootSlotLib/Tb710fuBootSlotLib.c \
      --output  Platform/Lenovo/tb710fuPkg/Include/Tb710fuFont.h
"""

import argparse
import glob
import os
import re
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("需要 Pillow：pip install pillow")

REGULAR_FONT_CANDIDATES = [
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJKsc-Regular.otf",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "C:/Windows/Fonts/msyh.ttc",
    "C:/Windows/Fonts/Deng.ttf",
    "C:/Windows/Fonts/simhei.ttf",
]

BOLD_FONT_CANDIDATES = [
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJKsc-Bold.otf",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Bold.ttc",
    "C:/Windows/Fonts/msyhbd.ttc",
    "C:/Windows/Fonts/Dengb.ttf",
    "C:/Windows/Fonts/msyh.ttc",
    "C:/Windows/Fonts/simhei.ttf",
]

SMALL_PX = 30
BODY_PX = 48
TITLE_PX = 68

STR_RE = re.compile(r'"(?:[^"\\]|\\.)*"')
ASCII_EXTRA = set(
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    " .,:;!?()[]{}<>+-*/%#@&|=_~^$'\"\\·—…"
)


def pick_font(candidates):
    for path in candidates:
        if os.path.exists(path):
            return path
    sys.exit("找不到 CJK 字体，请安装 fonts-noto-cjk 或在 Windows 上使用微软雅黑")


def load_font(path, px):
    """Noto TTC 里第 2 通常是 SC，微软雅黑 msyh.ttc 第 0 是正常字形。"""
    indices = (0, 1) if path.lower().endswith(("msyh.ttc", "msyhbd.ttc")) else (2, 0, 1, 3)
    for index in indices:
        try:
            font = ImageFont.truetype(path, px, index=index)
        except Exception:
            continue
        try:
            mask = font.getmask("切")
            if mask.getbbox() is not None:
                return font
        except Exception:
            continue
    return ImageFont.truetype(path, px)


def extract_chars(files):
    chars = set(ASCII_EXTRA)
    for path in files:
        with open(path, "r", encoding="utf-8") as handle:
            text = handle.read()
        text = re.sub(r"//[^\n]*", "", text)
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        for literal in STR_RE.findall(text):
            body = literal[1:-1]
            # 简单处理常见转义，保留原始 UTF-8 中文
            body = body.replace("\\n", "").replace("\\r", "").replace("\\t", "").replace('\\"', '"').replace("\\\\", "\\")
            for ch in body:
                if ch in ("\n", "\r", "\t"):
                    continue
                if ord(ch) < 32:
                    continue
                chars.add(ch)
    for extra in "切就绪不可用未知已待检测固件失败未接通槽位重启关机取消确认返回系统安卓设备信息串口诊断":
        chars.add(extra)
    return chars


def render_4bpp(chars, font, px):
    ascent, descent = font.getmetrics()
    line_height = ascent + descent
    glyphs = []
    blob = bytearray()
    origin_x = px // 2
    origin_y = px // 2

    for ch in sorted(chars, key=ord):
        canvas = Image.new("L", (px * 2, px * 3), 0)
        draw = ImageDraw.Draw(canvas)
        draw.text((origin_x, origin_y), ch, fill=255, font=font)
        bbox = canvas.getbbox()
        if bbox is None:
            continue
        left, top, right, bottom = bbox
        width = right - left
        height = bottom - top
        glyph_img = canvas.crop(bbox)
        pixels = glyph_img.load()

        # 4bpp 打包：每字节 2 个像素，高 4 位为偶数 x，低 4 位为奇数 x
        row_bytes = (width + 1) // 2
        bitmap = bytearray(row_bytes * height)
        for y in range(height):
            row_off = y * row_bytes
            for x in range(width):
                val = pixels[x, y]
                q = (val * 15 + 127) // 255
                if (x & 1) == 0:
                    bitmap[row_off + (x >> 1)] |= (q << 4)
                else:
                    bitmap[row_off + (x >> 1)] |= q

        advance = int(round(font.getlength(ch))) or (width + 2)
        glyphs.append(
            dict(
                cp=ord(ch),
                offset=len(blob),
                width=width,
                height=height,
                advance=advance,
                bearing_x=left - origin_x,
                bearing_y=top - origin_y,
            )
        )
        blob.extend(bitmap)

    return glyphs, bytes(blob), ascent, line_height


def emit_decl(name, glyphs, blob, ascent, line_height, px):
    upper = name.upper()
    return "\n".join(
        [
            f"// 自动生成：请勿手改。源脚本 Scripts/gen_chinese_font.py，字号 {px}px (4bpp AA)",
            f"#define TB710FU_FONT_{upper}_PX {px}",
            f"#define TB710FU_FONT_{upper}_ASCENT {ascent}",
            f"#define TB710FU_FONT_{upper}_LINE {line_height}",
            f"#define TB710FU_FONT_{upper}_COUNT {len(glyphs)}",
            f"extern const TB710FU_GLYPH gTb710fuFont{name}[];",
            f"extern const UINT8 gTb710fuFont{name}Bitmap[];",
        ]
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sources", nargs="+", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

    files = []
    for pattern in args.sources:
        matched = glob.glob(pattern)
        if matched:
            files.extend(matched)
        elif os.path.exists(pattern):
            files.append(pattern)
    if not files:
        sys.exit("没有找到源文件")

    regular_path = pick_font(REGULAR_FONT_CANDIDATES)
    bold_path = pick_font(BOLD_FONT_CANDIDATES)
    chars = extract_chars(files)
    print(f"常规字体: {regular_path}")
    print(f"粗体字体: {bold_path}")
    print(f"字符数: {len(chars)}")

    small = render_4bpp(chars, load_font(regular_path, SMALL_PX), SMALL_PX)
    body = render_4bpp(chars, load_font(bold_path, BODY_PX), BODY_PX)
    # Title (68px) 仅用于顶部品牌与弹窗主标题，收录 ASCII + 界面常用大标题字符即可，显著缩小字库体积
    title_chars = set(ASCII_EXTRA) | set("切换至安卓槽位重设进入关闭设备系统与硬件信息联想小新多系统引导确认提示")
    title_chars &= chars
    title = render_4bpp(title_chars, load_font(bold_path, TITLE_PX), TITLE_PX)

    header = [
        "/** @file",
        "  TB710FU 中文 4bpp 抗锯齿点阵字库（自动生成）。",
        "",
        "  生成方式: python3 Scripts/gen_chinese_font.py",
        "  说明: 仅打包界面实际使用的字符，4bpp（16 级灰度）抗锯齿点阵，按码点升序排列。",
        "",
        "  SPDX-License-Identifier: BSD-2-Clause-Patent",
        "**/",
        "",
        "#ifndef TB710FU_FONT_H_",
        "#define TB710FU_FONT_H_",
        "",
        "#ifndef TB710FU_HOST_PREVIEW",
        "#include <Uefi.h>",
        "#endif",
        "",
        "#define TB710FU_FONT_BPP 4",
        "",
        "typedef struct {",
        "  UINT32  Codepoint;",
        "  UINT32  BitmapOffset;   // 位图在 blob 中的字节偏移（4bpp，每行 (Width+1)/2 字节）",
        "  UINT16  Width;",
        "  UINT16  Height;",
        "  UINT16  Advance;",
        "  INT16   BearingX;",
        "  INT16   BearingY;",
        "} TB710FU_GLYPH;",
        "",
        emit_decl("Small", *small, SMALL_PX),
        "",
        emit_decl("Body", *body, BODY_PX),
        "",
        emit_decl("Title", *title, TITLE_PX),
        "",
    ]

    for name, glyphs, blob, ascent, line in (("Small", *small), ("Body", *body), ("Title", *title)):
        header.append(f"const TB710FU_GLYPH gTb710fuFont{name}[] = {{")
        for g in glyphs:
            header.append(
                f'  {{ 0x{g["cp"]:04X}, {g["offset"]}u, {g["width"]}u, {g["height"]}u, '
                f'{g["advance"]}u, {g["bearing_x"]}, {g["bearing_y"]} }},'
            )
        header.append("};")
        header.append("")
        header.append(f"const UINT8 gTb710fuFont{name}Bitmap[] = {{")
        for i in range(0, len(blob), 16):
            chunk = ", ".join(f"0x{b:02X}" for b in blob[i : i + 16])
            header.append(f"  {chunk},")
        header.append("};")
        header.append("")

    header.append("#endif // TB710FU_FONT_H_")
    header.append("")

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "w", encoding="utf-8") as handle:
        handle.write("\n".join(header))

    print(f"输出: {args.output}")
    print(
        f"Small {len(small[0])} 字 / {len(small[1])} B, "
        f"Body {len(body[0])} 字 / {len(body[1])} B, "
        f"Title {len(title[0])} 字 / {len(title[1])} B"
    )


if __name__ == "__main__":
    main()
