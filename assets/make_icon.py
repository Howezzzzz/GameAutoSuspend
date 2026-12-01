# -*- coding: utf-8 -*-
"""
GameAutoSuspend 图标生成器
输出：logo.ico（多尺寸）、logo.png（256 预览）、logo_small.png（32 预览）
设计：Win11 Fluent 蓝色渐变圆角方形 + 游戏手柄剪影 + 镂空暂停符号
"""
import struct, io, os
from PIL import Image, ImageDraw, ImageFilter

OUT = os.path.dirname(os.path.abspath(__file__))

# ---- Fluent 配色 ----
def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))

C_TOP = (103, 210, 255)     # 浅蓝（左上）
C_MID = (36, 138, 235)      # 中蓝
C_BOT = (10, 87, 199)       # 深蓝（右下）
WHITE = (255, 255, 255, 255)


def draw_icon(size, detail=True):
    """绘制指定尺寸的图标，返回 RGBA Image。4x 超采样抗锯齿。"""
    S = size * 4
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)

    # --- 背景：对角线渐变 + 圆角方形 ---
    grad = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    gd = ImageDraw.Draw(grad)
    for y in range(S):
        t = y / (S - 1)
        # 分段插值：上->中->下
        if t < 0.5:
            c = lerp(C_TOP, C_MID, t / 0.5)
        else:
            c = lerp(C_MID, C_BOT, (t - 0.5) / 0.5)
        gd.line([(0, y), (S, y)], fill=(c[0], c[1], c[2], 255))
    # 圆角遮罩
    mask = Image.new('L', (S, S), 0)
    md = ImageDraw.Draw(mask)
    radius = int(S * 0.22)
    md.rounded_rectangle([0, 0, S - 1, S - 1], radius=radius, fill=255)
    img.paste(grad, (0, 0), mask)

    # --- 游戏手柄剪影（白色） ---
    if detail:
        # 手柄主体：圆角矩形
        bx0, by0, bx1, by1 = S * 0.20, S * 0.30, S * 0.80, S * 0.68
        br = S * 0.14
        d.rounded_rectangle([bx0, by0, bx1, by1], radius=br, fill=WHITE)
        # 左右握把（圆形）
        gr = S * 0.13
        d.ellipse([S * 0.13, S * 0.52, S * 0.13 + gr * 2, S * 0.52 + gr * 2], fill=WHITE)
        d.ellipse([S * 0.87 - gr * 2, S * 0.52, S * 0.87, S * 0.52 + gr * 2], fill=WHITE)
    else:
        # 小尺寸：不画手柄（16-32px 下会糊成一团），只保留粗暂停符号，辨识度最高
        pass

    # --- 暂停符号 ---
    pw = S * (0.085 if detail else 0.155)         # 竖条宽度
    ph = S * (0.30 if detail else 0.52)           # 竖条高度
    gap = S * (0.10 if detail else 0.16)          # 两竖条间距
    cy = S * (0.49 if detail else 0.50)
    x0 = S / 2 - gap / 2 - pw
    x1 = S / 2 + gap / 2
    y0, y1 = cy - ph / 2, cy + ph / 2
    if detail:
        # 大尺寸：在手柄上镂空，透出背景渐变
        for cx in (x0, x1):
            patch = grad.crop((int(cx), int(y0), int(cx + pw), int(y1)))
            pmask = Image.new('L', (patch.width, patch.height), 0)
            pmd = ImageDraw.Draw(pmask)
            pmd.rounded_rectangle([0, 0, patch.width - 1, patch.height - 1],
                                  radius=int(pw * 0.45), fill=255)
            img.paste(patch, (int(cx), int(y0)), pmask)
    else:
        # 小尺寸：白色实心暂停符号，干净醒目
        for cx in (x0, x1):
            d.rounded_rectangle([cx, y0, cx + pw, y1],
                                radius=int(pw * 0.45), fill=WHITE)

    # 缩小到目标尺寸
    out = img.resize((size, size), Image.LANCZOS)
    return out


def bmp_dib(img):
    """把 RGBA 图像编码为 ICO 用的 DIB（BITMAPINFOHEADER + BGRA 自下而上 + AND 掩码）"""
    w, h = img.size
    px = img.load()
    xor = b''
    for y in range(h - 1, -1, -1):
        row = b''
        for x in range(w):
            r, g, b, a = px[x, y]
            row += struct.pack('<BBBB', b, g, r, a)
        xor += row
    stride = ((w + 31) // 32) * 4
    andm = b'\x00' * (stride * h)
    bih = struct.pack('<IiiHHIIiiII', 40, w, h * 2, 1, 32, 0,
                      len(xor) + len(andm), 0, 0, 0, 0)
    return bih + xor + andm


def png_bytes(img):
    buf = io.BytesIO()
    img.save(buf, format='PNG')
    return buf.getvalue()


def make_ico(images, path):
    """手动写 ICO 文件，小尺寸用 BMP、256 用 PNG，兼容性最好。"""
    entries = []
    blobs = []
    offset = 6 + 16 * len(images)
    for im in images:
        s = im.size[0]
        if s >= 256:
            blob = png_bytes(im)
        else:
            blob = bmp_dib(im)
        entries.append(struct.pack('<BBBBHHII',
                                   s if s < 256 else 0,
                                   s if s < 256 else 0,
                                   0, 0, 1, 32, len(blob), offset))
        blobs.append(blob)
        offset += len(blob)
    header = struct.pack('<HHH', 0, 1, len(images))
    with open(path, 'wb') as f:
        f.write(header)
        for e in entries:
            f.write(e)
        for b in blobs:
            f.write(b)


if __name__ == '__main__':
    sizes = [16, 24, 32, 48, 64, 128, 256]
    images = []
    for s in sizes:
        images.append(draw_icon(s, detail=(s >= 48)))
        print(f'  绘制 {s}x{s} 完成')

    ico_path = os.path.join(OUT, 'logo.ico')
    make_ico(images, ico_path)
    print(f'已生成 {ico_path}  ({os.path.getsize(ico_path)} 字节)')

    # 256 预览图
    images[-1].save(os.path.join(OUT, 'logo.png'))
    # 32 小尺寸预览
    images[2].resize((256, 256), Image.NEAREST).save(os.path.join(OUT, 'logo_small.png'))
    print('预览图已生成：logo.png / logo_small.png')
