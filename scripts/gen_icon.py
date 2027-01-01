#!/usr/bin/env python3
"""
Generate a crisp 512x512 RGBA PNG Media Tab icon (assets/icon0.png) for
Playden Trophies using only the Python standard library (zero Pillow dependency).

Aesthetic: Sony PS5 deep midnight-blue glass tile with sapphire rim aura,
metallic gold trophy chalice, curved handles, layered pedestal, and star gleam.
"""

import argparse
import math
import os
import struct
import zlib


WIDTH = 512
HEIGHT = 512


def clamp01(v: float) -> float:
    return 0.0 if v < 0.0 else (1.0 if v > 1.0 else v)


def smoothstep(edge0: float, edge1: float, x: float) -> float:
    t = clamp01((x - edge0) / (edge1 - edge0))
    return t * t * (3.0 - 2.0 * t)


def mix(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def sd_rounded_box(px: float, py: float, bx: float, by: float, r: float) -> float:
    qx = abs(px) - bx + r
    qy = abs(py) - by + r
    mx = max(qx, 0.0)
    my = max(qy, 0.0)
    return math.hypot(mx, my) + min(max(qx, qy), 0.0) - r


def sd_ring(px: float, py: float, cx: float, cy: float, rx: float, ry: float, thickness: float) -> float:
    dx = (px - cx) / rx
    dy = (py - cy) / ry
    d = math.hypot(dx, dy) - 1.0
    return abs(d) * min(rx, ry) - thickness


def trophy_sdf(x: float, y: float) -> float:
    """Signed distance to the Playden Trophies chalice silhouette in normalized [-1, 1] coords."""
    # 1. Cup body: tapered smooth chalice from y = -0.52 (rim) down to y = 0.14 (cup base)
    cup_d = 1e9
    if -0.56 <= y <= 0.22:
        t = clamp01((y + 0.52) / 0.66)
        # Wide rim tapering gently into rounded bowl
        half_w = 0.34 - 0.06 * t - 0.14 * (t * t * t)
        if y > 0.04:
            bowl_t = clamp01((y - 0.04) / 0.11)
            half_w *= math.sqrt(max(0.0, 1.0 - bowl_t * bowl_t))
        dx = abs(x) - half_w
        dy_top = -0.52 - y
        dy_bot = y - 0.15
        cup_d = max(dx, dy_top, dy_bot)

    # Rim lip
    rim_d = sd_rounded_box(x, y + 0.515, 0.375, 0.032, 0.024)

    # 2. Curved trophy handles (left and right)
    hx = abs(x)
    h_d = sd_ring(hx, y, 0.31, -0.26, 0.17, 0.20, 0.034)
    # Clip inner part of handle ring so it merges cleanly with cup sides
    h_clip = max(h_d, 0.22 - hx)

    # 3. Stem + decorative collar ring
    stem_d = sd_rounded_box(x, y - 0.27, 0.055, 0.145, 0.018)
    collar_d = sd_rounded_box(x, y - 0.165, 0.115, 0.030, 0.020)

    # 4. Two-tier pedestal base
    base_top = sd_rounded_box(x, y - 0.435, 0.215, 0.046, 0.022)
    base_bot = sd_rounded_box(x, y - 0.525, 0.295, 0.055, 0.024)

    return min(cup_d, rim_d, h_clip, stem_d, collar_d, base_top, base_bot)


def png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(chunk_type + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def generate_icon(output_path: str) -> None:
    raw = bytearray()
    inv_half = 2.0 / WIDTH

    for py in range(HEIGHT):
        raw.append(0)  # PNG filter type 0 (None)
        ny = (py + 0.5) * inv_half - 1.0
        for px in range(WIDTH):
            nx = (px + 0.5) * inv_half - 1.0

            # Radial distance from center & slightly elevated light center
            r_center = math.hypot(nx, ny)
            r_light = math.hypot(nx + 0.12, ny + 0.25)

            # PS5 dark glass midnight-sapphire backdrop
            bg_glow = math.exp(-r_light * r_light * 1.45)
            vignette = smoothstep(1.38, 0.25, r_center)
            r = mix(7.0, 26.0, bg_glow) * (0.65 + 0.35 * vignette)
            g = mix(14.0, 62.0, bg_glow) * (0.65 + 0.35 * vignette)
            b = mix(30.0, 138.0, bg_glow) * (0.65 + 0.35 * vignette)

            # Subtle PS5 sapphire halo aura behind the trophy
            aura = math.exp(-r_center * r_center * 3.8)
            r += 18.0 * aura
            g += 62.0 * aura
            b += 130.0 * aura

            # Sleek glass emblem ring
            ring_dist = abs(r_center - 0.78)
            ring_alpha = smoothstep(0.018, 0.0, ring_dist) * 0.42
            ring_hi = 0.65 + 0.35 * clamp01((-nx - ny + 1.0) * 0.5)
            r = mix(r, 95.0 * ring_hi, ring_alpha)
            g = mix(g, 175.0 * ring_hi, ring_alpha)
            b = mix(b, 255.0 * ring_hi, ring_alpha)

            # Subtle diagonal glass sheen
            sheen = math.exp(-((nx * 0.65 + ny + 0.45) ** 2) * 18.0) * 0.09
            r += 180.0 * sheen
            g += 215.0 * sheen
            b += 255.0 * sheen

            # Soft drop shadow under trophy
            sh_d = trophy_sdf(nx - 0.025, ny - 0.045)
            if sh_d < 0.14:
                sh_alpha = smoothstep(0.14, -0.02, sh_d) * 0.45
                r *= 1.0 - sh_alpha
                g *= 1.0 - sh_alpha
                b *= 1.0 - sh_alpha

            # Metallic gold trophy body
            d = trophy_sdf(nx, ny)
            aa = 0.008
            if d < aa:
                coverage = smoothstep(aa, -aa, d)
                # Cylindrical metallic gold shading with crisp left specular band
                cyl = clamp01(1.0 - abs(nx + 0.08) * 1.85)
                spec = math.exp(-((nx + 0.12) ** 2) * 42.0) * smoothstep(0.35, -0.45, ny)
                vert = clamp01(1.0 - (ny + 0.55) * 0.42)

                # Base darker bronze-gold for lower pedestal contrast
                is_base = smoothstep(0.36, 0.40, ny)
                gold_r = mix(198.0, 255.0, clamp01(0.35 + 0.55 * cyl * vert)) + 40.0 * spec
                gold_g = mix(138.0, 214.0, clamp01(0.30 + 0.55 * cyl * vert)) + 42.0 * spec
                gold_b = mix(36.0, 92.0, clamp01(0.20 + 0.45 * cyl * vert)) + 75.0 * spec

                # Slight darkened plinth for PS5 trophy elegance
                gold_r = mix(gold_r, gold_r * 0.72, is_base * 0.45)
                gold_g = mix(gold_g, gold_g * 0.70, is_base * 0.45)
                gold_b = mix(gold_b, gold_b * 0.74, is_base * 0.45)

                # Subtle inner edge bevel highlight
                bevel = smoothstep(-0.045, -0.006, d) * 0.18
                gold_r += 255.0 * bevel
                gold_g += 235.0 * bevel
                gold_b += 165.0 * bevel

                r = mix(r, gold_r, coverage)
                g = mix(g, gold_g, coverage)
                b = mix(b, gold_b, coverage)

            # Crisp 4-point gleam star on top-right cup rim
            sx = nx - 0.25
            sy = ny + 0.43
            star_core = math.exp(-(sx * sx + sy * sy) * 320.0)
            star_cross = (
                math.exp(-abs(sx) * 42.0 - abs(sy) * 9.0)
                + math.exp(-abs(sy) * 42.0 - abs(sx) * 9.0)
            ) * 0.65
            gleam = clamp01(star_core + star_cross)
            r = mix(r, 255.0, gleam * 0.92)
            g = mix(g, 250.0, gleam * 0.92)
            b = mix(b, 225.0, gleam * 0.92)

            raw.append(max(0, min(255, int(r))))
            raw.append(max(0, min(255, int(g))))
            raw.append(max(0, min(255, int(b))))
            raw.append(255)

    ihdr = struct.pack(">IIBBBBB", WIDTH, HEIGHT, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=9)
    png_bytes = (
        b"\x89PNG\r\n\x1a\n"
        + png_chunk(b"IHDR", ihdr)
        + png_chunk(b"IDAT", idat)
        + png_chunk(b"IEND", b"")
    )

    os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
    with open(output_path, "wb") as f:
        f.write(png_bytes)


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate 512x512 PS5 icon0.png.")
    parser.add_argument(
        "-o", "--output", default="assets/icon0.png", help="Output PNG path"
    )
    args = parser.parse_args()
    generate_icon(args.output)
    size = os.path.getsize(args.output)
    print(f"Generated {args.output} ({WIDTH}x{HEIGHT} RGBA PNG, {size} bytes)")


if __name__ == "__main__":
    main()
