#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从菜单源码里抽取实际用到的字符，用系统 CJK 字体渲染成 1bpp 点阵，生成 C 头文件。

为什么不用 EDK2 控制台字体：
  控制台字体只有 ASCII（CP437 一类），中文必然显示为乱码或空白。
  因此菜单自绘 UI 自带点阵字库，字库只包含界面真正用到的字符，
  体积可控（不到 50KB），也便于审阅。

用法：
  python3 Scripts/gen_chinese_font.py \
      --sources Platform/Lenovo/tb710fuPkg/Applications/Tb710fuMenu/*.c \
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

FONT_CANDIDATES = [
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJKsc-Regular.otf",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc",
]

# 正文 / 标题两档字号（像素）
BODY_PX = 34
TITLE_PX = 60
THRESHOLD = 110

CJK_RE = re.compile(r'"(?:[^"\\]|\\.)*"')
ASCII_EXTRA = set("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                  "abcdefghijklmnopqrstuvwxyz"
                  " .,:;!?()[]{}<>+-*/%#@&|=_~^$'\"\\")


def pick_font():
    for path in FONT_CANDIDATES:
        if os.path.exists(path):
            return path
    sys.exit("找不到 CJK 字体，请安装 fonts-noto-cjk")


def load_font(path, px):
    """Noto TTC 里第 0 是 JP，第 2 通常是 SC；逐个试，取能画出“切”的索引。"""
    for index in (2, 0, 1, 3):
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
    chars = set()
    for path in files:
        with open(path, "r", encoding="utf-8") as handle:
            text = handle.read()
        # 去掉注释行，避免把说明文字也做进字库
        text = re.sub(r"//[^\n]*", "", text)
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        for literal in CJK_RE.findall(text):
            body = literal[1:-1]
            try:
                body = body.encode("utf-8").decode("unicode_escape").encode("latin-1").decode("utf-8")
            except Exception:
                pass
            for ch in body:
                if ch == "\n" or ch == "\r":
                    continue
                if ord(ch) < 128 and ch not in ASCII_EXTRA:
                    continue
                chars.add(ch)
    chars.add("切")  # 兜底校验字符
    return chars


def render(chars, font, px):
    ascent, descent = font.getmetrics()
    line_height = ascent + descent
    glyphs = []
    blob = bytearray()

    for ch in sorted(chars, key=ord):
        # 用较大的画布渲染，再裁掉空白，保留 bearing
        canvas = Image.new("L", (px * 2, px * 3), 0)
        draw = ImageDraw.Draw(canvas)
        draw.text((px // 2, px // 2), ch, fill=255, font=font)
        bbox = canvas.getbbox()
        if bbox is None:
            continue
        left, top, right, bottom = bbox
        width = right - left
        height = bottom - top
        # 裁到实际墨迹，记录相对基线（基线上方为负）
        glyph_img = canvas.crop(bbox)
        bitmap = bytearray()
        row_bytes = (width + 7) // 8
        pixels = glyph_img.load()
        for y in range(height):
            for xb in range(row_bytes):
                byte = 0
                for bit in range(8):
                    x = xb * 8 + bit
                    if x < width and pixels[x, y] >= THRESHOLD:
                        byte |= 0x80 >> bit
                bitmap.append(byte)

        advance = int(round(font.getlength(ch))) or (width + 2)
        glyphs.append(
            dict(
                cp=ord(ch),
                offset=len(blob),
                width=width,
                height=height,
                advance=advance,
                bearing_x=left - px // 2,
                bearing_y=top - px // 2,
            )
        )
        blob.extend(bitmap)

    return glyphs, bytes(blob), ascent, line_height


def emit(name, glyphs, blob, ascent, line_height, px):
    upper = name.upper()
    out = []
    out.append(f"// 自动生成：请勿手改。源脚本 Scripts/gen_chinese_font.py，字号 {px}px\n")
    out.append(f"#define TB710FU_FONT_{upper}_PX {px}\n")
    out.append(f"#define TB710FU_FONT_{upper}_ASCENT {ascent}\n")
    out.append(f"#define TB710FU_FONT_{upper}_LINE {line_height}\n")
    out.append(f"#define TB710FU_FONT_{upper}_COUNT {len(glyphs)}\n")
    out.append(f"extern const TB710FU_GLYPH gTb710fuFont{name}[];\n")
    out.append(f"extern const UINT8 gTb710fuFont{name}Bitmap[];\n")
    return "\n".join(out)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sources", nargs="+", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

    files = []
    for pattern in args.sources:
        files.extend(glob.glob(pattern))
    if not files:
        sys.exit("没有找到源文件")

    font_path = pick_font()
    chars = extract_chars(files)
    print(f"字体: {font_path}")
    print(f"字符数: {len(chars)}")

    header = []
    header.append('/** @file')
    header.append('  TB710FU 中文点阵字库（自动生成）。')
    header.append('')
    header.append('  生成方式: python3 Scripts/gen_chinese_font.py')
    header.append('  字体: Noto Sans CJK（SIL Open Font License 1.1）')
    header.append('  说明: 仅打包界面实际使用的字符，1bpp 点阵，按码点升序排列。')
    header.append('')
    header.append('  SPDX-License-Identifier: BSD-2-Clause-Patent')
    header.append('**/')
    header.append('')
    header.append('#ifndef TB710FU_FONT_H_')
    header.append('#define TB710FU_FONT_H_')
    header.append('')
    header.append('#include <Uefi.h>')
    header.append('')
    header.append('typedef struct {')
    header.append('  UINT32  Codepoint;')
    header.append('  UINT32  BitmapOffset;   // 位图在 blob 中的字节偏移')
    header.append('  UINT16  Width;')
    header.append('  UINT16  Height;')
    header.append('  UINT16  Advance;')
    header.append('  INT16   BearingX;')
    header.append('  INT16   BearingY;')
    header.append('} TB710FU_GLYPH;')
    header.append('')

    body = render(chars, load_font(font_path, BODY_PX), BODY_PX)
    # 标题档只收标题/短标签用到的字符：这里取字符集里出现于标题串的子集由调用方决定，
    # 为简化直接复用同一字符集（标题字号更大、字形更清晰）。
    title = render(chars, load_font(font_path, TITLE_PX), TITLE_PX)

    header.append(emit("Body", *body, BODY_PX))
    header.append('')
    header.append(emit("Title", *title, TITLE_PX))
    header.append('')

    for name, glyphs, blob, ascent, line in (("Body", *body), ("Title", *title)):
        header.append(f'const TB710FU_GLYPH gTb710fuFont{name}[] = {{')
        for g in glyphs:
            header.append(
                f'  {{ 0x{g["cp"]:04X}, {g["offset"]}u, {g["width"]}u, {g["height"]}u, '
                f'{g["advance"]}u, {g["bearing_x"]}, {g["bearing_y"]} }},'
            )
        header.append('};')
        header.append('')
        header.append(f'const UINT8 gTb710fuFont{name}Bitmap[] = {{')
        for i in range(0, len(blob), 16):
            chunk = ", ".join(f"0x{b:02X}" for b in blob[i:i + 16])
            header.append(f'  {chunk},')
        header.append('};')
        header.append('')

    header.append('#endif // TB710FU_FONT_H_')
    header.append('')

    os.makedirs(os.path.dirname(args.output), exist_ok=True)
    with open(args.output, "w", encoding="utf-8") as handle:
        handle.write("\n".join(header))

    print(f"输出: {args.output}")
    print(f"正文 {len(body[0])} 字 / {len(body[1])} 字节，标题 {len(title[0])} 字 / {len(title[1])} 字节")


if __name__ == "__main__":
    main()
