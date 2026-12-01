"""Generate v1.7 6-screen OLED 3x2 composite mockup faithfully matching src/oled.cpp."""

from __future__ import annotations

import math
import pathlib
from PIL import Image, ImageDraw, ImageFont

OUT_PATH = pathlib.Path(__file__).resolve().parent / "oled-merge-v1.7.png"
FONT_REG = "C:/Windows/Fonts/msyh.ttc"
FONT_BOLD = "C:/Windows/Fonts/msyhbd.ttc"

# Authentic OLED dark bezel aesthetic on clean white report canvas
CANVAS_BG = (255, 255, 255)
BEZEL_BG = (30, 41, 59)
BEZEL_EDGE = (71, 85, 105)
OLED_BG = (8, 12, 18)
OLED_FG = (224, 244, 255)   # Crisp white/ice-blue OLED phosphor glow
CAPTION_INK = (15, 23, 42)
CAPTION_SUB = (71, 85, 105)

S = 4  # 128x64 logical OLED pixel -> 512x256 panel (exact 4x coordinates matching src/oled.cpp)


def font(px: int, bold: bool = False) -> ImageFont.FreeTypeFont:
    return ImageFont.truetype(FONT_BOLD if bold else FONT_REG, px)


def make_oled_panel() -> tuple[Image.Image, ImageDraw.ImageDraw]:
    im = Image.new("RGB", (128 * S, 64 * S), OLED_BG)
    return im, ImageDraw.Draw(im)


def px_rect(d: ImageDraw.ImageDraw, x: int, y: int, w: int, h: int, fill=OLED_FG) -> None:
    d.rectangle([x * S, y * S, (x + w) * S - 1, (y + h) * S - 1], fill=fill)


def px_frame(d: ImageDraw.ImageDraw, x: int, y: int, w: int, h: int, color=OLED_FG) -> None:
    px_rect(d, x, y, w, 1, color)
    px_rect(d, x, y + h - 1, w, 1, color)
    px_rect(d, x, y, 1, h, color)
    px_rect(d, x + w - 1, y, 1, h, color)


def px_hline(d: ImageDraw.ImageDraw, x: int, y: int, w: int, color=OLED_FG) -> None:
    px_rect(d, x, y, w, 1, color)


def px_vline(d: ImageDraw.ImageDraw, x: int, y: int, h: int, color=OLED_FG) -> None:
    px_rect(d, x, y, 1, h, color)


def px_dot(d: ImageDraw.ImageDraw, x: int, y: int, color=OLED_FG) -> None:
    px_rect(d, x, y, 1, 1, color)


def draw_utf8(
    d: ImageDraw.ImageDraw, x: float, baseline_y: float, txt: str, fnt: ImageFont.FreeTypeFont, color=OLED_FG
) -> None:
    # U8g2 draws relative to baseline; anchor="ls" aligns baseline cleanly in Pillow!
    d.text((x * S, baseline_y * S), txt, font=fnt, fill=color, anchor="ls")


def utf8_width(d: ImageDraw.ImageDraw, txt: str, fnt: ImageFont.FreeTypeFont) -> float:
    box = d.textbbox((0, 0), txt, font=fnt)
    return (box[2] - box[0]) / S


def draw_wifi_icon(d: ImageDraw.ImageDraw, x: int, y: int) -> None:
    """Exact 9x6 pixel pattern from src/oled.cpp drawWifiIcon()."""
    px_hline(d, x + 2, y, 5)
    px_dot(d, x + 1, y + 1)
    px_dot(d, x + 7, y + 1)
    px_dot(d, x, y + 2)
    px_dot(d, x + 8, y + 2)
    px_hline(d, x + 3, y + 2, 3)
    px_dot(d, x + 2, y + 3)
    px_dot(d, x + 6, y + 3)
    px_dot(d, x + 4, y + 5)


def draw_tab_bar(
    d: ImageDraw.ImageDraw, f12: ImageFont.FreeTypeFont, active_page: int, ind: str = "", running: bool = False, wifi: bool = True
) -> None:
    tabs = ["频闪仪", "LED", "教室"]
    x = 4.0
    for i, t in enumerate(tabs):
        w = utf8_width(d, t, f12)
        if i == active_page:
            px_rect(d, int(round(x - 2)), 0, int(round(w + 4)), 12, OLED_FG)
            draw_utf8(d, x, 10, t, f12, OLED_BG)
        else:
            draw_utf8(d, x, 10, t, f12, OLED_FG)
        x += w + 5.0

    rx = 124.0
    if ind:
        iw = utf8_width(d, ind, f12)
        draw_utf8(d, rx - iw, 10, ind, f12, OLED_FG)
        rx -= iw + 2.0
    if running and rx >= 100:
        d.ellipse([(rx - 4) * S, 4 * S, rx * S, 8 * S], fill=OLED_FG)
        rx -= 7.0
    if wifi and rx - 9 >= 95:
        draw_wifi_icon(d, int(round(rx - 9)), 3)

    px_hline(d, 2, 12, 124)


def draw_room_map(d: ImageDraw.ImageDraw, f12: ImageFont.FreeTypeFont, done_map: dict[int, tuple[str, bool]], nx: int) -> None:
    """Exact geometry of drawRoomMap() in src/oled.cpp:408-452."""
    px_frame(d, 4, 26, 72, 38)
    px_rect(d, 28, 25, 24, 3)  # blackboard / podium bar

    px_xs = [30, 8, 54, 8, 54]
    px_ys = [39, 28, 28, 50, 50]
    px_ws = [20, 18, 18, 18, 18]
    ph = 11

    for i in range(5):
        pt = i + 1
        x, y, w = px_xs[i], px_ys[i], px_ws[i]
        if pt in done_map:
            ch, ok = done_map[pt]
            cw = utf8_width(d, ch, f12)
            if not ok:
                px_rect(d, x, y, w, ph, OLED_FG)
                draw_utf8(d, x + (w - cw) / 2, y + ph - 1, ch, f12, OLED_BG)
            else:
                px_frame(d, x, y, w, ph, OLED_FG)
                draw_utf8(d, x + (w - cw) / 2, y + ph - 1, ch, f12, OLED_FG)
        elif pt == nx:
            px_frame(d, x, y, w, ph, OLED_FG)
            px_frame(d, x + 2, y + 2, w - 4, ph - 4, OLED_FG)
        else:
            cx, cy = (x + w / 2) * S, (y + ph / 2) * S
            r = 3 * S
            d.ellipse([cx - r, cy - r, cx + r, cy + r], outline=OLED_FG, width=S)


def build_screens() -> list[tuple[str, Image.Image]]:
    f12 = font(10 * S, False)
    f12b = font(10 * S, True)
    f16b = font(14 * S, True)

    screens: list[tuple[str, Image.Image]] = []

    # (a) Screen 1: 频闪仪 · 指标摘要 (已照度标定显示 ~503lx, WiFi + 1/2)
    im, d = make_oled_panel()
    draw_tab_bar(d, f12, 0, ind="1/2", wifi=True)
    zone = "合规 PASS"
    tw = utf8_width(d, zone, f16b)
    bw = min(124, int(round(tw + 16)))
    px_frame(d, (128 - bw) // 2, 14, bw, 16)
    draw_utf8(d, (128 - tw) / 2, 28, zone, f16b)
    px_vline(d, 63, 33, 30)
    draw_utf8(d, 4, 41, "m 1.8%", f12)
    draw_utf8(d, 67, 41, "Fq 100.0Hz", f12)
    draw_utf8(d, 4, 52, "Pst 0.2", f12)
    draw_utf8(d, 67, 52, "SVM 0.05", f12)
    draw_utf8(d, 4, 63, "~503lx", f12b)
    draw_utf8(d, 67, 63, "FI 0.01", f12)
    screens.append(("(a) 频闪仪 · 摘要 (已标定 ~lx)", im))

    # (b) Screen 2: 频闪仪 · 极简波形预览 (2/2)
    im, d = make_oled_panel()
    draw_tab_bar(d, f12, 0, ind="2/2", wifi=True)
    z2 = "合规"
    zw = utf8_width(d, z2, f12)
    px_frame(d, 3, 14, int(round(zw + 4)), 11)
    draw_utf8(d, 5, 23, z2, f12)
    draw_utf8(d, zw + 10, 23, "m85.2%", f12)
    fq = "100.0Hz"
    draw_utf8(d, 125 - utf8_width(d, fq, f12), 23, fq, f12)
    # Waveform viewport x=3..124, y=25..51
    px_frame(d, 3, 25, 122, 27)
    for x in range(4, 124, 4):
        px_hline(d, x, 38, 2)
    # 100 Hz square/ripple wave across 96ms (~9.6 cycles)
    prev_hi = True
    for col in range(120):
        phase = (col * 9.6 / 120.0) % 1.0
        hi = phase < 0.5
        if hi != prev_hi:
            px_vline(d, 4 + col, 28, 21)
        else:
            px_vline(d, 4 + col, 28 if hi else 46, 3)
        prev_hi = hi
    draw_utf8(d, 3, 63, "Pst0.2 S4.75", f12)
    wstr = "96ms"
    draw_utf8(d, 125 - utf8_width(d, wstr, f12), 63, wstr, f12)
    screens.append(("(b) 频闪仪 · 极简波形预览 (2/2)", im))

    # (c) Screen 3: LED 控制页 (100Hz 反白输出, 500Hz 预选光标)
    im, d = make_oled_panel()
    draw_tab_bar(d, f12, 1, wifi=True)
    modes = ["常灭", "常亮", "50 Hz", "100 Hz", "500 Hz", "1 kHz", "5 kHz"]
    cur, sel = 3, 4
    for i, m in enumerate(modes):
        col, row = i // 4, i % 4
        x = 10 + col * 62
        y = 24 + row * 12
        w = int(round(utf8_width(d, m, f12)))
        if i == cur:
            px_rect(d, x - 2, y - 10, w + 4, 11, OLED_FG)
            draw_utf8(d, x, y, m, f12, OLED_BG)
        else:
            draw_utf8(d, x, y, m, f12, OLED_FG)
        if i == sel:
            px_rect(d, x - 5, y - 10, 2, 11, OLED_FG)
            if i != cur:
                px_frame(d, x - 2, y - 10, w + 4, 11, OLED_FG)
    hint = "上下选 OK用"
    draw_utf8(d, 125 - utf8_width(d, hint, f12), 62, hint, f12)
    screens.append(("(c) LED 标准闪烁源自校验页", im))

    # (d) Screen 4: 教室 5 点巡检进行中平面图 (A302 2/5, 待测 RF 右前)
    im, d = make_oled_panel()
    draw_tab_bar(d, f12, 2, wifi=True)
    draw_utf8(d, 3, 23, "A302 2/5", f12)
    nxt = "待:RF 右前"
    draw_utf8(d, 125 - utf8_width(d, nxt, f12), 23, nxt, f12)
    draw_room_map(d, f12, {1: ("合", True), 2: ("合", True)}, nx=3)
    draw_utf8(d, 79, 36, "下:RF", f12)
    dn = "30s"
    dw = int(round(utf8_width(d, dn, f12)))
    px_rect(d, 79, 39, dw + 6, 12, OLED_FG)
    draw_utf8(d, 82, 49, dn, f12, OLED_BG)
    draw_utf8(d, 79, 61, "OK:测", f12)
    screens.append(("(d) 教室 5 点巡检平面图", im))

    # (e) Screen 5: 教室测量运行中 (顶栏 ● 运行点 + 进度条 + ~503lx 实时监控)
    im, d = make_oled_panel()
    draw_tab_bar(d, f12, 2, running=True, wifi=True)
    draw_utf8(d, 3, 23, "A302-RF", f12)
    rem = "余18s"
    draw_utf8(d, 125 - utf8_width(d, rem, f12), 23, rem, f12)
    px_frame(d, 3, 27, 122, 8)
    px_rect(d, 3, 27, 50, 8, OLED_FG)
    draw_utf8(d, 3, 48, "12/29 窗", f12)
    rt = "实时:合规"
    draw_utf8(d, 125 - utf8_width(d, rt, f12), 48, rt, f12)
    draw_utf8(d, 3, 62, "~503lx P0.2 S0.05", f12)
    screens.append(("(e) 测量运行中实时监控", im))

    # (f) Screen 6: 5/5 巡检结果汇总页 (全屏)
    im, d = make_oled_panel()
    draw_utf8(d, 3, 10, "巡检 A302 5/5", f12)
    ret = "键返回"
    draw_utf8(d, 125 - utf8_width(d, ret, f12), 10, ret, f12)
    px_hline(d, 2, 12, 124)
    px_rect(d, 4, 14, 120, 20, OLED_FG)
    vt = "B 教室局部风险"
    vw = utf8_width(d, vt, f16b)
    draw_utf8(d, 64 - vw / 2, 29, vt, f16b, OLED_BG)
    pts = [("C", "合", True), ("LF", "合", True), ("RF", "超", False), ("LB", "合", True), ("RB", "合", True)]
    for i, (code, st, ok) in enumerate(pts):
        x = 3 + i * 25
        cw = utf8_width(d, code, f12)
        sw = utf8_width(d, st, f12)
        if not ok:
            px_rect(d, x, 37, 23, 26, OLED_FG)
            draw_utf8(d, x + 11.5 - cw / 2, 49, code, f12, OLED_BG)
            draw_utf8(d, x + 11.5 - sw / 2, 61, st, f12, OLED_BG)
        else:
            px_frame(d, x, 37, 23, 26, OLED_FG)
            draw_utf8(d, x + 11.5 - cw / 2, 49, code, f12, OLED_FG)
            draw_utf8(d, x + 11.5 - sw / 2, 61, st, f12, OLED_FG)
    screens.append(("(f) 5/5 巡检结果汇总页", im))

    return screens


def main() -> None:
    screens = build_screens()
    pw, ph = 512, 256
    pad_x, pad_y = 56, 48
    gap_x, gap_y = 56, 92
    bezel = 12
    top_hdr = 74
    bot_ftr = 78

    W = pad_x * 2 + 3 * pw + 2 * gap_x
    H = top_hdr + 2 * ph + gap_y + bot_ftr
    canvas = Image.new("RGB", (W, H), CANVAS_BG)
    cd = ImageDraw.Draw(canvas)

    f_title = font(28, True)
    f_sub = font(18, False)
    f_cap = font(21, True)

    t_main = "LightSense (v1.7) 本地 1.54\" OLED 交互界面总览（128×64 实码像素复刻）"
    t_sub = "支持三页签切换、已标定参考照度 (~xxxlx)、实时波形预览、LED 自校验与 5 点教室巡检闭环"
    w_main = cd.textbbox((0, 0), t_main, font=f_title)[2]
    w_sub = cd.textbbox((0, 0), t_sub, font=f_sub)[2]
    cd.text(((W - w_main) / 2, 14), t_main, font=f_title, fill=CAPTION_INK)
    cd.text(((W - w_sub) / 2, 50), t_sub, font=f_sub, fill=CAPTION_SUB)

    for idx, (cap, im) in enumerate(screens):
        r, c = idx // 3, idx % 3
        x = pad_x + c * (pw + gap_x)
        y = top_hdr + 22 + r * (ph + gap_y)
        cd.rounded_rectangle(
            [x - bezel, y - bezel, x + pw + bezel, y + ph + bezel],
            radius=16,
            fill=BEZEL_BG,
            outline=BEZEL_EDGE,
            width=3,
        )
        canvas.paste(im, (x, y))
        cw = cd.textbbox((0, 0), cap, font=f_cap)[2]
        cd.text((x + (pw - cw) / 2, y + ph + bezel + 12), cap, font=f_cap, fill=CAPTION_INK)

    canvas.save(str(OUT_PATH), format="PNG", dpi=(300, 300))
    print(f"Generated: {OUT_PATH} size={canvas.size} bytes={OUT_PATH.stat().st_size}")


if __name__ == "__main__":
    main()
