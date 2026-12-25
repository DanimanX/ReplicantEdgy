#!/usr/bin/env python3
"""
ReplicantEdgy v2.0 - Cyberpunk 1080p Promo Generator (1:1 Behringer Edge Refactor).

Builds the full soundtrack (the plugin's own 68 s 1:1 Edge DSP demo + a
punchy industrial techno bed, pure NumPy - zero SciPy dependency) and renders
a 1920x1080 / 30 fps promotional video using the real panel screenshots and
live audio-reactive waveform / spectrum visualizers.

Usage:
    python3 tools/make_promo.py [--preview] [--audio-only]

Outputs:
    assets/replicantedgy_promo_1080p.mp4
    assets/replicantedgy_poster.png
    build/promo_preview/frame_*.png   (when --preview is passed)
"""

import math
import os
import subprocess
import sys
import wave

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = os.path.join(ROOT, "assets")
PREVIEW_DIR = os.path.join(ROOT, "build", "promo_preview")

W, H = 1920, 1080
FPS = 30
DURATION = 68.0
BPM = 134.0
SAMPLE_RATE = 48000

# Official DanimanX Replicant Cyberpunk Palette
CYAN = (0, 245, 255)
MAGENTA = (255, 16, 128)
MAGENTA_HOT = (255, 165, 212)
NEON_PURPLE = (168, 70, 255)
AMBER = (255, 174, 36)
LIME = (50, 255, 110)
BLUE = (65, 185, 255)
RED_LED = (255, 47, 58)
WHITE = (240, 236, 248)
MUTED = (164, 152, 182)
DARK_BG = (5, 2, 11)

TITLE_FONT_CANDIDATES = [
    "/System/Library/Fonts/Supplemental/DIN Condensed Bold.ttf",
    "/System/Library/Fonts/Avenir Next Condensed.ttc",
    "/usr/share/fonts/TTF/RobotoCondensed-Bold.ttf",
    "/System/Library/Fonts/HelveticaNeue.ttc",
]

MONO_BOLD_CANDIDATES = [
    "/System/Library/Fonts/Menlo.ttc",
    "/Library/Fonts/SourceCodePro-Medium.ttf",
    "/usr/share/fonts/TTF/JetBrainsMonoNerdFontMono-Bold.ttf",
    "/System/Library/Fonts/Courier.ttc",
]

MONO_REG_CANDIDATES = [
    "/Library/Fonts/SourceCodePro-Medium.ttf",
    "/System/Library/Fonts/Menlo.ttc",
    "/usr/share/fonts/TTF/JetBrainsMonoNerdFontMono-Regular.ttf",
    "/System/Library/Fonts/Courier.ttc",
]


def pick_font(candidates):
    for p in candidates:
        if os.path.exists(p):
            return p
    raise RuntimeError(f"No suitable font found in {candidates}")


FONT_TITLE = pick_font(TITLE_FONT_CANDIDATES)
FONT_MONO = pick_font(MONO_BOLD_CANDIDATES)
FONT_MONO_REG = pick_font(MONO_REG_CANDIDATES)

_font_cache = {}


def font(path, size):
    key = (path, size)
    if key not in _font_cache:
        _font_cache[key] = ImageFont.truetype(path, size)
    return _font_cache[key]


# ---------------------------------------------------------------------------
# Pure-NumPy audio DSP helpers (zero SciPy dependency)
# ---------------------------------------------------------------------------
def biquad_filter(x, fc, q, mode="lp", sr=SAMPLE_RATE):
    w0 = 2.0 * math.pi * fc / sr
    alpha = math.sin(w0) / (2.0 * q)
    cw = math.cos(w0)
    if mode == "lp":
        b0 = (1.0 - cw) * 0.5
        b1 = 1.0 - cw
        b2 = (1.0 - cw) * 0.5
    elif mode == "hp":
        b0 = (1.0 + cw) * 0.5
        b1 = -(1.0 + cw)
        b2 = (1.0 + cw) * 0.5
    else:  # bp
        b0 = alpha
        b1 = 0.0
        b2 = -alpha
    a0 = 1.0 + alpha
    b0 /= a0
    b1 /= a0
    b2 /= a0
    a1 = (-2.0 * cw) / a0
    a2 = (1.0 - alpha) / a0

    # Frequency-domain exact IIR application via FFT (instantaneous in NumPy!)
    n = len(x)
    nfft = 1 << (n - 1).bit_length()
    freqs = np.fft.rfftfreq(nfft, d=1.0 / sr)
    z_inv = np.exp(-1j * 2.0 * np.pi * freqs / sr)
    z_inv2 = z_inv * z_inv
    H = (b0 + b1 * z_inv + b2 * z_inv2) / (1.0 + a1 * z_inv + a2 * z_inv2)
    y = np.fft.irfft(np.fft.rfft(x, n=nfft) * H, n=nfft)[:n]
    return y.astype(np.float32)


def load_stem(path, n):
    with wave.open(path, "rb") as w:
        ch = w.getnchannels()
        sw = w.getsampwidth()
        raw = np.frombuffer(w.readframes(w.getnframes()), dtype=np.uint8)

    if sw == 3:
        b = raw.reshape(-1, 3)
        v = (b[:, 0].astype(np.int32)
             | (b[:, 1].astype(np.int32) << 8)
             | (b[:, 2].astype(np.int32) << 16))
        v = np.where(v >= 1 << 23, v - (1 << 24), v).astype(np.float32) / 8388608.0
    elif sw == 2:
        v = raw.view(np.int16).astype(np.float32) / 32768.0
    else:
        v = raw.astype(np.float32) / 127.0 - 1.0

    v = v.reshape(-1, ch)
    if ch == 1:
        v = np.repeat(v, 2, axis=1)
    if len(v) < n:
        v = np.pad(v, ((0, n - len(v)), (0, 0)))
    return v[:n]


def env_ramp(n, points):
    times = np.array([p[0] for p in points], dtype=np.float64)
    gains = np.array([p[1] for p in points], dtype=np.float64)
    t = np.arange(n) / SAMPLE_RATE
    return np.interp(t, times, gains).astype(np.float32)


def make_kick(rng):
    n = int(0.48 * SAMPLE_RATE)
    t = np.arange(n) / SAMPLE_RATE
    f = 46.0 + 175.0 * np.exp(-t * 42.0)
    phase = 2.0 * np.pi * np.cumsum(f) / SAMPLE_RATE
    body = np.sin(phase) * np.exp(-t * 6.8)
    click = rng.standard_normal(n) * np.exp(-t * 140.0) * 0.28
    x = np.tanh((body + click) * 1.9)
    return (x / max(np.abs(x).max(), 1e-9) * 0.92).astype(np.float32)


def make_hat(rng, dur, decay, hp=7400.0):
    n = int(dur * SAMPLE_RATE)
    t = np.arange(n) / SAMPLE_RATE
    noise = biquad_filter(rng.standard_normal(n).astype(np.float32), hp, 0.85, "hp")
    x = noise * np.exp(-t * decay)
    return (x / max(np.abs(x).max(), 1e-9) * 0.78).astype(np.float32)


def make_clap(rng):
    n = int(0.30 * SAMPLE_RATE)
    t = np.arange(n) / SAMPLE_RATE
    noise = biquad_filter(rng.standard_normal(n).astype(np.float32), 1600.0, 1.1, "bp")
    env = np.exp(-t * 13.0)
    for delay, amp in ((0.0, 1.0), (0.011, 0.8), (0.022, 0.55)):
        env += amp * np.exp(-np.maximum(t - delay, 0.0) * 60.0) * (t >= delay)
    x = noise * env
    return (x / max(np.abs(x).max(), 1e-9) * 0.78).astype(np.float32)


def build_audio():
    n = int(DURATION * SAMPLE_RATE)
    t = np.arange(n) / SAMPLE_RATE
    rng = np.random.default_rng(2049)

    stem_path = os.path.join(ASSETS, "replicantedgy_demo.wav")
    if not os.path.exists(stem_path):
        raise SystemExit(
            "Missing assets/replicantedgy_demo.wav — run ./build/render_audio_demo first."
        )

    stem = load_stem(stem_path, n)

    beat = 60.0 / BPM
    first_kick = 6.0

    # Subtle 4-on-the-floor backing pulse during the main showcase (6s .. 60s),
    # letting the real ReplicantEdgy 1:1 DSP stem stay front and center!
    kick = np.zeros(n, dtype=np.float32)
    hit = make_kick(rng)
    k = 0
    while first_kick + k * beat < 60.5:
        pos = int((first_kick + k * beat) * SAMPLE_RATE)
        end = min(pos + len(hit), n)
        kick[pos:end] += hit[: end - pos]
        k += 1

    hats = np.zeros(n, dtype=np.float32)
    hat_closed = make_hat(rng, 0.065, 92.0)
    hat_open = make_hat(rng, 0.18, 22.0, hp=6400.0)
    step = beat / 4.0
    s = 0
    while first_kick + s * step < 60.5:
        at = first_kick + s * step
        if at > 10.0:
            h = hat_open if (s % 4 == 2) else hat_closed
            amp = 0.36 if (s % 4 == 2) else (0.22 if s % 2 else 0.12)
            pos = int(at * SAMPLE_RATE)
            end = min(pos + len(h), n)
            hats[pos:end] += h[: end - pos] * amp
        s += 1

    clap = np.zeros(n, dtype=np.float32)
    clap_hit = make_clap(rng)
    b = 0
    while first_kick + b * beat < 60.0:
        at = first_kick + b * beat
        if b % 4 in (1, 3) and at > 14.0:
            pos = int(at * SAMPLE_RATE)
            end = min(pos + len(clap_hit), n)
            clap[pos:end] += clap_hit[: end - pos] * 0.45
        b += 1

    # Subtle Blade Runner sub-drone for intro & outro.
    pad = np.zeros((n, 2), dtype=np.float32)
    for ch, detune in ((0, 0.9975), (1, 1.0025)):
        p = np.zeros(n, dtype=np.float32)
        for f in (55.0, 82.407, 110.0):
            p += (2.0 * ((f * detune * t) % 1.0) - 1.0).astype(np.float32) * 0.18
        p = biquad_filter(p, 340.0, 0.85, "lp")
        pad[:, ch] = p

    pad_gain = env_ramp(n, [(0, 0.48), (6, 0.12), (56, 0.12), (62, 0.28), (68, 0.0)])

    # Sidechain ducking for glue.
    duck = np.ones(n, dtype=np.float32)
    k = 0
    while first_kick + k * beat < 60.5:
        pos = int((first_kick + k * beat) * SAMPLE_RATE)
        length = int(0.24 * SAMPLE_RATE)
        end = min(pos + length, n)
        e = np.exp(-np.arange(end - pos) / (0.070 * SAMPLE_RATE))
        duck[pos:end] = np.minimum(duck[pos:end], (1.0 - 0.42 * e).astype(np.float32))
        k += 1

    # Transition risers.
    swell = np.zeros(n, dtype=np.float32)
    for start_s, end_s, amp in ((3.2, 6.0, 0.40), (20.0, 22.0, 0.30),
                                (28.0, 30.0, 0.32), (44.0, 46.0, 0.38),
                                (59.0, 61.5, 0.35)):
        a = int(start_s * SAMPLE_RATE)
        b_idx = int(end_s * SAMPLE_RATE)
        seg = b_idx - a
        if seg <= 0:
            continue
        noise = biquad_filter(rng.standard_normal(seg).astype(np.float32), 2800.0, 0.8, "hp")
        swell[a:b_idx] += (noise * (np.arange(seg) / seg) ** 2.1).astype(np.float32) * amp

    # Keep the real ReplicantEdgy DSP stem dominant!
    stem_gain = env_ramp(n, [(0, 0.25), (1.5, 1.0), (61.5, 1.0), (65.5, 0.5), (68.0, 0.0)])

    mix = (stem * stem_gain[:, None] * duck[:, None] * 1.15
           + kick[:, None] * 0.58
           + hats[:, None] * 0.42
           + clap[:, None] * 0.42
           + pad * pad_gain[:, None] * 0.60
           + swell[:, None] * 0.40)

    # Gentle soft limiter -> -1.0 dBFS target
    mix = np.tanh(mix * 1.18) / np.tanh(1.18)
    peak = float(np.abs(mix).max())
    if peak > 0:
        mix *= 0.89 / peak

    fade_in = int(0.35 * SAMPLE_RATE)
    fade_out = int(1.8 * SAMPLE_RATE)
    mix[:fade_in] *= np.linspace(0.0, 1.0, fade_in)[:, None]
    mix[-fade_out:] *= np.linspace(1.0, 0.0, fade_out)[:, None]

    out = os.path.join(ASSETS, "replicantedgy_mix.wav")
    pcm = (np.clip(mix, -1.0, 1.0) * 32767.0).astype(np.int16)

    with wave.open(out, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(SAMPLE_RATE)
        w.writeframes(pcm.tobytes())

    print(f"[audio] wrote {out} ({DURATION:.0f}s @ {BPM:.0f} BPM, peak {np.abs(mix).max():.2f})")
    return out, mix[:, 0]


# ---------------------------------------------------------------------------
# Visual layers & cyberpunk graphics
# ---------------------------------------------------------------------------
def spaced_text(draw, xy, text, fnt, fill, spacing=0.0, anchor="la"):
    widths = [draw.textlength(c, font=fnt) for c in text]
    total = sum(widths) + spacing * max(len(text) - 1, 0)
    x, y = xy
    if anchor[0] == "m":
        x -= total / 2.0
    elif anchor[0] == "r":
        x -= total
    for c, w in zip(text, widths):
        draw.text((x, y), c, font=fnt, fill=fill)
        x += w + spacing
    return total


def spaced_width(draw, text, fnt, spacing=0.0):
    widths = [draw.textlength(c, font=fnt) for c in text]
    return sum(widths) + spacing * max(len(text) - 1, 0)


def make_city():
    rng = np.random.default_rng(7)
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    sky = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sky)
    for i in range(28):
        y = 670 + i * 9
        sd.rectangle([0, y, W, y + 9], fill=(255, 16, 128, max(0, 32 - i)))
    layer = Image.alpha_composite(layer, sky.filter(ImageFilter.GaussianBlur(34)))
    d = ImageDraw.Draw(layer)

    x = -40
    while x < W + 40:
        bw = int(rng.integers(50, 150))
        bh = int(rng.integers(160, 420))
        top = H - 170 - bh
        shade = int(rng.integers(7, 15))
        d.rectangle([x, top, x + bw, H], fill=(shade, shade - 2, shade + 8, 255))
        x += bw + int(rng.integers(6, 24))

    x = -80
    while x < W + 80:
        bw = int(rng.integers(90, 230))
        bh = int(rng.integers(220, 540))
        top = H - 30 - bh
        shade = int(rng.integers(3, 8))
        d.rectangle([x, top, x + bw, H], fill=(shade, shade - 1, shade + 5, 255))
        cols = max(2, bw // 24)
        rows = max(3, bh // 28)
        for c in range(cols):
            for r in range(rows):
                if rng.random() < 0.12:
                    wx = x + 8 + c * 24
                    wy = top + 14 + r * 28
                    if wx + 5 < x + bw and wy + 7 < H:
                        col = MAGENTA if rng.random() < 0.60 else CYAN
                        d.rectangle([wx, wy, wx + 4, wy + 6],
                                    fill=col + (int(rng.integers(22, 95)),))
        x += bw + int(rng.integers(4, 18))
    return layer


def make_fog():
    rng = np.random.default_rng(11)
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for _ in range(18):
        x = int(rng.integers(-200, W + 200))
        y = int(rng.integers(520, 1020))
        rx = int(rng.integers(180, 520))
        ry = int(rng.integers(40, 130))
        col = MAGENTA + (int(rng.integers(6, 18)),) if rng.random() < 0.55 \
            else (0, 200, 255, int(rng.integers(6, 15)))
        d.ellipse([x - rx, y - ry, x + rx, y + ry], fill=col)
    return layer.filter(ImageFilter.GaussianBlur(70))


def make_vignette():
    y, x = np.ogrid[:H, :W]
    r = np.sqrt(((x - W / 2) / (W * 0.62)) ** 2 + ((y - H / 2) / (H * 0.62)) ** 2)
    alpha = np.clip((r - 0.56) * 215, 0, 190).astype(np.uint8)
    arr = np.zeros((H, W, 4), dtype=np.uint8)
    arr[..., 3] = alpha
    return Image.fromarray(arr)


def make_scanlines():
    arr = np.zeros((H, W, 4), dtype=np.uint8)
    arr[::3, :, 3] = 30
    arr[1::3, :, 3] = 10
    return Image.fromarray(arr)


def gradient_background():
    y = np.linspace(0.0, 1.0, H, dtype=np.float32)[:, None]
    top = np.array([15, 5, 24], dtype=np.float32)
    bot = np.array([4, 2, 9], dtype=np.float32)
    grad = (top * (1.0 - y) + bot * y).astype(np.uint8)
    arr = np.repeat(grad[:, None, :], W, axis=1)
    return Image.fromarray(arr)


def draw_rain(img, t, intensity=0.6):
    rng = np.random.default_rng(int(t * 60) + 5)
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for _ in range(int(180 * intensity)):
        x = int(rng.integers(-80, W + 80))
        y = int(rng.integers(0, H))
        length = int(rng.integers(20, 68))
        dx = int(length * 0.16)
        a = int(rng.integers(14, 48))
        col = (175, 160, 210, a) if rng.random() < 0.78 else MAGENTA + (a,)
        d.line([(x, y), (x + dx, y + length)], fill=col, width=1)
    img.alpha_composite(layer)


def draw_audio_hud(frame, t, audio_mono, preset_label, accent=CYAN):
    """Live audio-reactive spectrum & waveform bar along the bottom edge."""
    if audio_mono is None:
        return

    idx = int(t * SAMPLE_RATE)
    win = 1024
    if idx + win >= len(audio_mono):
        return
    chunk = audio_mono[idx: idx + win]

    d = ImageDraw.Draw(frame)
    # Dark HUD footer pill
    d.rectangle([0, H - 72, W, H], fill=(6, 3, 14, 210))
    d.line([(0, H - 72), (W, H - 72)], fill=accent + (140,), width=2)

    # Active preset & 1:1 badge on the left
    d.text((40, H - 48), "LIVE DSP //", font=font(FONT_MONO, 16), fill=MAGENTA + (235,))
    d.text((160, H - 48), preset_label, font=font(FONT_MONO, 16), fill=WHITE + (245,))

    # 28-band FFT spectrum in the middle (ample clearance from left HUD text)
    spec = np.abs(np.fft.rfft(chunk * np.hanning(win)))
    bars = 28
    x0 = 780
    bw = 12
    gap = 5
    for i in range(bars):
        lo = int(2 + (i ** 1.52))
        hi = max(lo + 1, int(2 + ((i + 1) ** 1.52)))
        hi = min(hi, len(spec) - 1)
        mag = float(np.mean(spec[lo:hi])) / 38.0
        h = int(min(44, max(3, mag * 46)))
        bx = x0 + i * (bw + gap)
        col = MAGENTA if i < 9 else (CYAN if i < 20 else NEON_PURPLE)
        d.rectangle([bx, H - 14 - h, bx + bw, H - 14], fill=col + (225,))

    # Mini oscilloscope on the right
    ox, oy, ow, oh = 1320, H - 38, 550, 24
    step_n = max(1, win // 120)
    pts = []
    for i in range(0, win, step_n):
        px = ox + (i / win) * ow
        py = oy - float(np.clip(chunk[i], -1.0, 1.0)) * oh
        pts.append((px, py))
    if len(pts) > 2:
        d.line(pts, fill=CYAN + (235,), width=2)


def draw_ui(frame, src, rect, accent=MAGENTA, scan_t=None):
    x, y, w, h = rect
    shot = src.resize((w, h), Image.LANCZOS)

    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.rectangle([x - 12, y - 12, x + w + 12, y + h + 12], outline=accent + (95,), width=10)
    frame.alpha_composite(glow.filter(ImageFilter.GaussianBlur(22)))

    shadow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    sd = ImageDraw.Draw(shadow)
    sd.rectangle([x + 10, y + 16, x + w + 10, y + h + 16], fill=(0, 0, 0, 180))
    frame.alpha_composite(shadow.filter(ImageFilter.GaussianBlur(16)))

    frame.alpha_composite(shot.convert("RGBA"), (x, y))

    d = ImageDraw.Draw(frame)
    d.rectangle([x - 2, y - 2, x + w + 2, y + h + 2], outline=accent + (225,), width=2)

    tick = 24
    for cx, cy, sx, sy in ((x - 8, y - 8, 1, 1), (x + w + 8, y - 8, -1, 1),
                           (x - 8, y + h + 8, 1, -1), (x + w + 8, y + h + 8, -1, -1)):
        d.line([(cx, cy), (cx + sx * tick, cy)], fill=CYAN + (210,), width=2)
        d.line([(cx, cy), (cx, cy + sy * tick)], fill=CYAN + (210,), width=2)

    if scan_t is not None:
        sy = y + int((scan_t % 1.0) * h)
        sl = Image.new("RGBA", (W, 32), (0, 0, 0, 0))
        sld = ImageDraw.Draw(sl)
        sld.rectangle([x, 14, x + w, 18], fill=accent + (70,))
        frame.alpha_composite(sl.filter(ImageFilter.GaussianBlur(5)), (0, sy - 16))


def caption(frame, x, y, kicker, title, sub=None, colour=MAGENTA):
    d = ImageDraw.Draw(frame)
    d.line([(x, y - 14), (x + 76, y - 14)], fill=colour + (255,), width=3)
    d.text((x, y), kicker, font=font(FONT_MONO, 22), fill=colour + (255,))
    d.text((x, y + 32), title, font=font(FONT_TITLE, 66), fill=WHITE + (255,))
    if sub:
        d.text((x, y + 106), sub, font=font(FONT_MONO_REG, 22), fill=MUTED + (255,))


def big_title(frame, text, y, size=185, colour=MAGENTA, spacing=8.0, glitch=0.0):
    d0 = ImageDraw.Draw(frame)
    fnt = font(FONT_TITLE, size)
    total = spaced_width(d0, text, fnt, spacing)
    x = (W - total) / 2.0

    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    spaced_text(gd, (x, y), text, fnt, colour + (255,), spacing)
    frame.alpha_composite(glow.filter(ImageFilter.GaussianBlur(28)))

    layer_r = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    spaced_text(ImageDraw.Draw(layer_r), (x - 4 - glitch, y), text, fnt,
                (255, 16, 128, 140), spacing)
    frame.alpha_composite(layer_r)

    layer_c = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    spaced_text(ImageDraw.Draw(layer_c), (x + 4 + glitch, y), text, fnt,
                (0, 245, 255, 130), spacing)
    frame.alpha_composite(layer_c)

    spaced_text(ImageDraw.Draw(frame), (x, y), text, fnt, colour + (255,), spacing)


def kick_pulse(t):
    beat = 60.0 / BPM
    if t < 6.0 or t > 60.5:
        return 0.0
    phase = ((t - 6.0) % beat) / beat
    return float(max(0.0, 1.0 - phase * 3.6))


def active_preset_name(t):
    schedule = [
        (0.0,  "EDGE 909 KICK  //  +/-5 OCT VCO EG"),
        (6.0,  "NEON PULSE  //  24dB ZDF LADDER"),
        (14.0, "METALLIC FM SNARE  //  VCO 1 -> VCO 2 FM"),
        (22.0, "PINGED LADDER HP  //  24dB POLE-MIXED SELF-OSC"),
        (30.0, "ACID PROTOCOL  //  TRANSISTOR OVERDRIVE"),
        (38.0, "PATCH LAB  //  5 LIVE NORMALLED CABLES"),
        (46.0, "AUDIO-RATE WAVETABLE  //  1,800 BPM SEQUENCER"),
        (54.0, "FEEDBACK GRID  //  VCA -> EXT AUDIO LOOP"),
        (61.0, "EDGE 909 KICK  //  REPLICANT EDGE v2.0"),
    ]
    label = schedule[0][1]
    for at, name in schedule:
        if t >= at:
            label = name
    return label


# ---------------------------------------------------------------------------
# Scenes (68 seconds total)
# ---------------------------------------------------------------------------
def scene_intro(frame, t):
    d = ImageDraw.Draw(frame)
    d.text((120, 86), "DANIMANX AUDIO DIVISION  //  REPLICANT SERIES",
           font=font(FONT_MONO, 22), fill=CYAN + (235,))
    d.text((W - 430, 86), "BUILD v2.0.0  //  1:1 HARDWARE",
           font=font(FONT_MONO, 22), fill=MAGENTA + (220,))

    lines = [
        (0.3, "> REPLICANT EDGE v2.0 .............. INITIALIZING"),
        (1.0, "> DUAL 10-OCT TRI/SQR VCOs ......... 2x OVERSAMPLED"),
        (1.7, "> VCO 1 -> VCO 2 FM + HARD SYNC .... LOCKED"),
        (2.4, "> 24dB ZDF LADDER (LP / HP) ........ SELF-OSC ARMED"),
        (3.1, "> VCA ATTACK (1ms FAST / 100ms) .... CALIBRATED"),
        (3.8, "> 15x10 NORMALLED PATCH BAY ........ ONLINE"),
        (4.5, "> 10 - 10,000 BPM SEQUENCER ........ SIGNAL ACQUIRED"),
    ]

    y = 250
    for at, line in lines:
        if t < at:
            break
        shown = line[: max(0, int((t - at) * 46) + 1)]
        col = CYAN if "SIGNAL ACQUIRED" in line else MAGENTA
        d.text((150, y), shown, font=font(FONT_MONO_REG, 27), fill=col + (240,))
        y += 56

    if int(t * 2.8) % 2 == 0:
        d.rectangle([150, y + 4, 170, y + 32], fill=CYAN + (230,))

    width = int(min(1.0, t / 5.2) * 760)
    d.line([(150, 218), (150 + width, 218)], fill=MAGENTA + (210,), width=3)


def scene_title(frame, t, local):
    big_title(frame, "REPLICANT EDGE", 280, 188, MAGENTA, 10.0,
              glitch=7.0 if local < 0.35 else 0.0)

    d = ImageDraw.Draw(frame)
    # Version badge pill
    pill = [W / 2 - 270, 498, W / 2 + 270, 546]
    d.rounded_rectangle(pill, radius=8, fill=(20, 6, 36, 230), outline=CYAN + (230,), width=2)
    spaced_text(d, (W / 2, 509), "v2.0  //  1:1 HARDWARE REFACTOR",
                font(FONT_MONO, 21), CYAN + (255,), 2.0, anchor="ma")

    d.line([(620, 585), (1300, 585)], fill=MAGENTA + (190,), width=2)
    spaced_text(d, (W / 2, 616), "BEHRINGER EDGE 1:1 ANALOG PERCUSSION ENGINE",
                font(FONT_MONO, 28), WHITE + (248,), 2.5, anchor="ma")
    d.text((W / 2, 682), "2 TRI/SQR VCOs  ·  1->2 FM & SYNC  ·  24dB ZDF LADDER (LP/HP)  ·  15x10 BAY",
           font=font(FONT_MONO_REG, 22), fill=MAGENTA_HOT + (235,), anchor="ma")
    d.text((W / 2, 736), "VST3   ·   AU   ·   STANDALONE   ·   FREE & OPEN SOURCE (MIT)",
           font=font(FONT_MONO_REG, 21), fill=MUTED + (210,), anchor="ma")


def scene_panel(frame, t, local):
    # Full panel hero shot with room for top caption and bottom audio HUD
    draw_ui(frame, PANEL_MAGENTA, (300, 198, 1320, 784), MAGENTA, scan_t=local * 0.40)
    caption(frame, 80, 32, "01 / 1:1 HARDWARE ARCHITECTURE", "REBUILT FROM THE CIRCUIT UP.",
            "DUAL 10-OCTAVE TRI/SQR VCOs  ·  2x OVERSAMPLED CORE  ·  ZERO-DELAY LADDER")


def scene_patch(frame, t, local):
    # Blow up the newly aligned 15x10 patch bay
    crop = PANEL_MAGENTA.crop((10, 64, 1270, 204))
    rect = (60, 270, 1800, 200)
    draw_ui(frame, crop, rect, CYAN, scan_t=local * 0.85)

    # Animated signal sparks along the 5 patched cables
    scale_x = rect[2] / 1260.0
    scale_y = rect[3] / 140.0
    pairs = [
        (8, 0, 0, 1, MAGENTA),
        (9, 0, 0, 0, CYAN),
        (11, 0, 4, 1, AMBER),
        (7, 0, 1, 1, LIME),
        (11, 1, 6, 1, NEON_PURPLE),
    ]
    d = ImageDraw.Draw(frame)
    for i, (x1, r1, x2, r2, col) in enumerate(pairs):
        ax = rect[0] + ((68 + x1 * 89) - 10) * scale_x
        ay = rect[1] + ((111 if r1 == 0 else 160) - 64) * scale_y
        bx = rect[0] + ((68 + x2 * 89) - 10) * scale_x
        by = rect[1] + ((111 if r2 == 0 else 160) - 64) * scale_y
        phase = (local * 0.85 + i * 0.19) % 1.0
        px = ax + (bx - ax) * phase
        py = ay + (by - ay) * phase + math.sin(phase * math.pi) * 26
        d.ellipse([px - 8, py - 8, px + 8, py + 8], fill=col + (160,))
        d.ellipse([px - 4, py - 4, px + 4, py + 4], fill=WHITE + (245,))

    caption(frame, 80, 42, "02 / 15 x 10 SEMI-MODULAR PATCH BAY", "TRUE NORMALLED SWITCHING JACKS.",
            "PATCHING EXT AUDIO BREAKS INTERNAL NOISE  ·  VCF MOD OVERRIDES NOISE FM")

    cards = [
        ("EXT AUDIO", "Replaces White/Pink noise in the mixer. Feedback (VCA -> EXT) screams safely.", MAGENTA),
        ("VCF MOD", "Breaks internal noise FM; front-panel VCF MOD knob becomes its CV attenuator.", CYAN),
        ("1-2 FM + CV", "Modulate VCO1/2 pitch, FM depth, decay times, VCA gain & clock tempo.", LIME),
    ]
    for i, (head, desc, col) in enumerate(cards):
        cx = 60 + i * 610
        cy = 560
        d.rounded_rectangle([cx, cy, cx + 580, cy + 200], radius=8,
                            fill=(12, 6, 24, 215), outline=col + (170,), width=2)
        d.text((cx + 28, cy + 26), head, font=font(FONT_TITLE, 48), fill=col + (255,))
        # wrap text cleanly in 2 lines
        words = desc.split()
        l1 = " ".join(words[:7])
        l2 = " ".join(words[7:])
        d.text((cx + 28, cy + 96), l1, font=font(FONT_MONO_REG, 19), fill=WHITE + (235,))
        d.text((cx + 28, cy + 128), l2, font=font(FONT_MONO_REG, 19), fill=MUTED + (235,))


def scene_voice(frame, t, local):
    # Zoom into the Voice + Filter + VCA modules (excluding Scope)
    crop = PANEL_MAGENTA.crop((12, 202, 904, 564))
    rect = (60, 235, 1180, 479)
    draw_ui(frame, crop, rect, MAGENTA, scan_t=local * 0.7)

    caption(frame, 80, 36, "03 / ANALOG VOICE & 24dB ZDF LADDER", "PUNCH. BITE. SELF-OSCILLATION.",
            "1:1 BEHRINGER EDGE SIGNAL FLOW  ·  DISCRETE MIXER OVERDRIVE  ·  TRUE LP & HP LADDER")

    d = ImageDraw.Draw(frame)
    bullets = [
        ("VCO 1 -> VCO 2 FM", "Fixed 1:1 direction! Continuous exponential FM & subsample Hard Sync.", CYAN),
        ("24dB ZDF LADDER", "4-pole LP & binomial pole-mixed HP with clean self-oscillation.", MAGENTA),
        ("VCA FAST / SLOW", "Authentic ~1 ms percussive snap vs ~100 ms smooth analog swell.", AMBER),
        ("+/-5 OCTAVE VCO EG", "Massive analog 909-style pitch drops & laser percussion zaps.", LIME),
    ]
    bx = 1280
    for i, (head, sub, col) in enumerate(bullets):
        by = 235 + i * 124
        d.rounded_rectangle([bx, by, bx + 580, by + 106], radius=6,
                            fill=(12, 6, 24, 220), outline=col + (165,), width=2)
        d.text((bx + 20, by + 12), head, font=font(FONT_MONO, 21), fill=col + (255,))
        words = sub.split()
        mid = len(words) // 2 + 1
        d.text((bx + 20, by + 44), " ".join(words[:mid]), font=font(FONT_MONO_REG, 17), fill=WHITE + (235,))
        d.text((bx + 20, by + 70), " ".join(words[mid:]), font=font(FONT_MONO_REG, 17), fill=MUTED + (230,))


def scene_sequencer(frame, t, local):
    crop = PANEL_MAGENTA.crop((12, 564, 1268, 754))
    rect = (60, 280, 1800, 272)
    draw_ui(frame, crop, rect, MAGENTA, scan_t=local * 1.1)

    # Highlight active step & LED tempo
    scale_x = rect[2] / 1256.0
    scale_y = rect[3] / 190.0
    speed = 18.0 if t >= 46.0 else 4.5
    step = int(local * speed) % 8
    sx = rect[0] + (596 + step * 84 + 24 - 12) * scale_x
    sy = rect[1] + (616 - 564) * scale_y
    d = ImageDraw.Draw(frame)
    d.rectangle([sx - 30 * scale_x, sy - 10, sx + 30 * scale_x, sy + 132 * scale_y],
                outline=CYAN + (235,), width=3)

    # Tempo LED highlight
    tx = rect[0] + (26 - 12) * scale_x
    ty = rect[1] + (688 - 564) * scale_y
    d.rectangle([tx - 4, ty - 4, tx + 110 * scale_x + 4, ty + 54 * scale_y + 4],
                outline=RED_LED + (235,), width=3)

    # If in audio-rate section (46s+), overlay glowing 1800 BPM indicator!
    if t >= 46.0:
        d.rounded_rectangle([tx, ty, tx + 110 * scale_x, ty + 54 * scale_y],
                            radius=4, fill=(14, 4, 8, 245), outline=RED_LED + (255,), width=2)
        d.text((tx + 55 * scale_x, ty + 24 * scale_y), "1800",
               font=font(FONT_MONO, 34), fill=RED_LED + (255,), anchor="mm")

    caption(frame, 80, 40, "04 / 8-STEP AUDIO-RATE SEQUENCER", "10 TO 10,000 BPM. ZERO MERCY.",
            "DUAL PITCH & VELOCITY ROWS  ·  AUDIO-RATE WAVETABLE MODE  ·  INT / MIDI / EXT CLOCK")

    notes = [
        ("10 - 10,000 BPM", "Push the sequencer into audio rates for buzzing industrial wavetable timbres.", MAGENTA),
        ("TRUE VELOCITY DYNAMICS", "Per-step velocity drives VCA & VCF EGs all the way down to silent rests.", CYAN),
        ("HOST TRANSPORT SYNC", "Follows your DAW clock out of the box, or patch ADV/CLOCK for modular grooves.", LIME),
    ]
    for i, (head, desc, col) in enumerate(notes):
        cx = 60 + i * 610
        cy = 610
        d.rounded_rectangle([cx, cy, cx + 580, cy + 170], radius=8,
                            fill=(12, 6, 24, 215), outline=col + (165,), width=2)
        d.text((cx + 24, cy + 20), head, font=font(FONT_MONO, 22), fill=col + (255,))
        words = desc.split()
        mid = len(words) // 2 + 1
        d.text((cx + 24, cy + 66), " ".join(words[:mid]), font=font(FONT_MONO_REG, 18), fill=WHITE + (235,))
        d.text((cx + 24, cy + 98), " ".join(words[mid:]), font=font(FONT_MONO_REG, 18), fill=MUTED + (230,))


def scene_skins_presets(frame, t, local):
    draw_ui(frame, PANEL_LIME, (70, 210, 860, 510), LIME)
    draw_ui(frame, PANEL_BLUE, (990, 210, 860, 510), BLUE)

    d = ImageDraw.Draw(frame)
    caption(frame, 70, 32, "05 / 30 FACTORY PATCHES & 3 SKINS", "CYBERPUNK SHELL. ANALOG SOUL.",
            "NEON MAGENTA  ·  TOXIC LIME  ·  CHROME BLUE  ·  50-300% RESIZABLE UI")

    d.text((70, 742), "TOXIC LIME", font=font(FONT_MONO, 24), fill=LIME + (255,))
    d.text((990, 742), "CHROME BLUE", font=font(FONT_MONO, 24), fill=BLUE + (255,))

    # Preset highlights strip
    d.rounded_rectangle([70, 800, 1850, 960], radius=8,
                        fill=(12, 6, 24, 225), outline=MAGENTA + (150,), width=2)
    d.text((100, 822), "30 RECALIBRATED FACTORY PRESETS  //  SAVE · IMPORT · EXPORT (.EDGY)  //  1-CLICK RANDOM MUTATION",
           font=font(FONT_MONO, 21), fill=CYAN + (245,))
    d.text((100, 868), "NEW v2.0 SIGNATURES:   EDGE 909 KICK   ·   METALLIC FM SNARE   ·   PINGED LADDER HP   ·   AUDIO-RATE WAVETABLE",
           font=font(FONT_MONO_REG, 20), fill=WHITE + (235,))
    d.text((100, 910), "PLUS:  NEON PULSE  ·  ACID PROTOCOL  ·  RAZOR WIRE  ·  GHOST WIRE  ·  FEEDBACK GRID  ·  PATCH LAB  + 20 MORE",
           font=font(FONT_MONO_REG, 19), fill=MUTED + (225,))


def scene_specs(frame, t, local):
    caption(frame, 80, 42, "06 / v2.0 1:1 HARDWARE AUDIT", "EVERY CIRCUIT DETAIL VERIFIED.",
            "158 AUTOMATED DSP & UI REGRESSION CHECKS  ·  REAL-TIME SAFE (ZERO ALLOCATIONS)")

    cols = [
        ("DUAL 10-OCT VCOs", "Triangle & Square on BOTH VCO 1 & VCO 2", "PolyBLAMP + PolyBLEP · 2x Oversampled", MAGENTA),
        ("1->2 FM + SYNC", "VCO 1 exponentially modulates VCO 2", "Subsample-accurate Hard Sync + +/-5 Oct EG", CYAN),
        ("24dB ZDF LADDER", "4-Pole LP & Pole-Mixed 24dB/oct HP", "Self-oscillation + discrete mixer overdrive", LIME),
        ("15x10 + 10k BPM", "Normalled EXT AUDIO & VCF MOD jacks", "FAST 1ms / SLOW 100ms VCA · 10-10,000 BPM", AMBER),
    ]
    d = ImageDraw.Draw(frame)
    for i, (head, l1, l2, col) in enumerate(cols):
        x = 80 + (i % 2) * 900
        y = 240 + (i // 2) * 320
        d.rounded_rectangle([x, y, x + 840, y + 260], radius=10,
                            fill=(12, 6, 24, 225), outline=col + (185,), width=2)
        d.text((x + 36, y + 32), head, font=font(FONT_TITLE, 64), fill=col + (255,))
        d.text((x + 36, y + 126), l1, font=font(FONT_MONO, 22), fill=WHITE + (245,))
        d.text((x + 36, y + 168), l2, font=font(FONT_MONO_REG, 20), fill=MUTED + (235,))


def scene_end(frame, t, local):
    d = ImageDraw.Draw(frame)
    cx, cy = W / 2, 220

    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse([cx - 64, cy - 64, cx + 64, cy + 64], outline=MAGENTA + (255,), width=4)
    zig = [(cx - 34, cy + 12), (cx - 14, cy - 20), (cx + 2, cy + 15),
           (cx + 18, cy - 20), (cx + 34, cy + 10)]
    gd.line(zig, fill=CYAN + (255,), width=6)
    frame.alpha_composite(glow.filter(ImageFilter.GaussianBlur(14)))
    d.ellipse([cx - 64, cy - 64, cx + 64, cy + 64], outline=MAGENTA + (240,), width=3)
    d.line(zig, fill=CYAN + (255,), width=5)

    big_title(frame, "REPLICANT EDGE", 320, 166, MAGENTA, 8.0)

    d.line([(660, 520), (1260, 520)], fill=CYAN + (195,), width=2)
    spaced_text(d, (W / 2, 554), "v2.0  //  1:1 BEHRINGER EDGE SYNTHESIZER",
                font(FONT_MONO, 27), CYAN + (250,), 2.5, anchor="ma")
    d.text((W / 2, 622), "VST3   ·   AU   ·   STANDALONE   ·   macOS · Windows · Linux",
           font=font(FONT_MONO_REG, 23), fill=WHITE + (235,), anchor="ma")
    d.text((W / 2, 672), "FREE & OPEN SOURCE (MIT LICENSE)",
           font=font(FONT_MONO, 22), fill=LIME + (240,), anchor="ma")
    d.text((W / 2, 742), "github.com/DanimanX/ReplicantEdgy",
           font=font(FONT_MONO, 28), fill=WHITE + (250,), anchor="ma")
    d.text((W / 2, 804), "DANIMANX STUDIO", font=font(FONT_MONO, 20), fill=MAGENTA + (210,),
           anchor="ma")


# ---------------------------------------------------------------------------
# Composition & encoding
# ---------------------------------------------------------------------------
CITY = FOG = VIGNETTE = SCAN = BG = None
PANEL_MAGENTA = PANEL_LIME = PANEL_BLUE = DRAWER = None


def init_visuals():
    global CITY, FOG, VIGNETTE, SCAN, BG
    global PANEL_MAGENTA, PANEL_LIME, PANEL_BLUE, DRAWER
    CITY = make_city()
    FOG = make_fog()
    VIGNETTE = make_vignette()
    SCAN = make_scanlines()
    BG = gradient_background()
    PANEL_MAGENTA = Image.open(os.path.join(ASSETS, "replicantedgy_ui_magenta.png")).convert("RGB")
    PANEL_LIME = Image.open(os.path.join(ASSETS, "replicantedgy_ui_lime.png")).convert("RGB")
    PANEL_BLUE = Image.open(os.path.join(ASSETS, "replicantedgy_ui_blue.png")).convert("RGB")
    DRAWER = Image.open(os.path.join(ASSETS, "replicantedgy_drawer.png")).convert("RGB")


def render_frame(t, audio_mono=None):
    frame = BG.convert("RGBA").copy()
    frame.alpha_composite(CITY)
    frame.alpha_composite(FOG, (int(28 * math.sin(t * 0.14)), int(10 * math.sin(t * 0.22))))
    draw_rain(frame, t, 0.9 if (t < 6.0 or t > 60.0) else 0.45)

    pulse = kick_pulse(t)
    if pulse > 0.01:
        glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        gd = ImageDraw.Draw(glow)
        gd.ellipse([W / 2 - 520, 80, W / 2 + 520, 680],
                   fill=(255, 16, 128, int(10 + 26 * pulse)))
        frame.alpha_composite(glow.filter(ImageFilter.GaussianBlur(75)))

    show_hud = True
    if t < 5.5:
        scene_intro(frame, t)
        show_hud = False
    elif t < 11.5:
        scene_title(frame, t, t - 5.5)
    elif t < 20.0:
        scene_panel(frame, t, t - 11.5)
    elif t < 29.0:
        scene_patch(frame, t, t - 20.0)
    elif t < 38.0:
        scene_voice(frame, t, t - 29.0)
    elif t < 47.0:
        scene_sequencer(frame, t, t - 38.0)
    elif t < 54.0:
        scene_skins_presets(frame, t, t - 47.0)
    elif t < 61.0:
        scene_specs(frame, t, t - 54.0)
    else:
        scene_end(frame, t, t - 61.0)
        show_hud = False

    if show_hud:
        draw_audio_hud(frame, t, audio_mono, active_preset_name(t))

    frame.alpha_composite(SCAN)
    frame.alpha_composite(VIGNETTE)

    if t < 0.45:
        k = t / 0.45
        arr = (np.array(frame, dtype=np.float32) * k).astype(np.uint8)
        frame = Image.fromarray(arr)
    elif t > DURATION - 1.6:
        k = max(0.0, (DURATION - t) / 1.6)
        arr = (np.array(frame, dtype=np.float32) * k).astype(np.uint8)
        frame = Image.fromarray(arr)

    return frame.convert("RGB")


def main():
    preview_only = "--preview" in sys.argv
    audio_only = "--audio-only" in sys.argv

    mix_wav, audio_mono = build_audio()
    if audio_only:
        return

    init_visuals()

    if preview_only:
        os.makedirs(PREVIEW_DIR, exist_ok=True)
        key_times = [3.5, 8.5, 15.0, 24.0, 33.5, 46.5, 50.5, 57.5, 64.5]
        for idx, t in enumerate(key_times):
            img = render_frame(t, audio_mono)
            out = os.path.join(PREVIEW_DIR, f"frame_{idx:02d}_t{t:04.1f}.png")
            img.save(out)
            print(f"[preview] saved {out}")
        return

    # Save 1080p hero poster frame (from panel showcase with live audio HUD)
    poster_path = os.path.join(ASSETS, "replicantedgy_poster.png")
    poster = render_frame(15.5, audio_mono)
    poster.save(poster_path, optimize=True)
    print(f"[poster] wrote {poster_path}")

    out_mp4 = os.path.join(ASSETS, "replicantedgy_promo_1080p.mp4")
    total_frames = int(DURATION * FPS)

    cmd = [
        "ffmpeg", "-y",
        "-f", "rawvideo", "-vcodec", "rawvideo",
        "-s", f"{W}x{H}", "-pix_fmt", "rgb24", "-r", str(FPS),
        "-i", "-",
        "-i", mix_wav,
        "-c:v", "libx264", "-pix_fmt", "yuv420p",
        "-preset", "medium", "-crf", "18",
        "-movflags", "+faststart",
        "-c:a", "aac", "-b:a", "256k",
        "-shortest",
        out_mp4,
    ]

    print(f"[video] encoding {total_frames} frames -> {out_mp4} ...")
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    try:
        for f in range(total_frames):
            t = f / FPS
            img = render_frame(t, audio_mono)
            proc.stdin.write(img.tobytes())
            if (f + 1) % 150 == 0 or f + 1 == total_frames:
                print(f"[video] {f + 1}/{total_frames} frames ({100.0 * (f + 1) / total_frames:.1f}%)")
    finally:
        proc.stdin.close()
        ret = proc.wait()
        if ret != 0:
            raise SystemExit(f"ffmpeg exited with code {ret}")

    print(f"[SUCCESS] Promo video ready: {out_mp4}")


if __name__ == "__main__":
    main()
