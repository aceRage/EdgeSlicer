#!/usr/bin/env python3
"""Bakes the realistic view environment maps (resources/env_maps/*.jpg) from the Showcase HDRIs.

Each source is one of the CC0 Poly Haven panoramas EdgeSlicer already ships in
resources/showcase/hdri (see the README there). Every source gives two maps, a Light one and a
Dark one, written as 2048 x 1024 equirectangular baseline JPEGs:

    python scripts/bake_realistic_env_maps.py resources/showcase/hdri/studio_small_09_2k.hdr
    python scripts/bake_realistic_env_maps.py --all            # the three sources in SOURCES
    options: --out DIR (default resources/env_maps)   --no-check (skip the source SHA-256 check)

The script never downloads anything. It is deterministic: the same source file, numpy, scipy and
Pillow give the same bytes (resources/env_maps/README.md records the versions and the hashes).

What it does to a panorama (all in linear light until the last step):
 1. Checks the source's SHA-256 against SOURCES (the hash resources/showcase/hdri/README.md lists).
 2. Keeps 15 % of the colour (SATURATION): the shader adds the map onto the filament colour, so a
    warm room would tint every model. What is left fades to neutral grey near white.
 3. Softens it with a Gaussian blur of BLUR_SIGMA_PX that wraps around the longitude seam, so the
    left and right edges still meet, and clamps at the poles.
 4. Tone maps luminance as d = min(1, (L / W) ** g). W is the 99th percentile of luminance, so the
    lamps and windows (about 1 % of the image) clip to white in both variants. Above the horizon g is
    g_upper, solved by bisection for a mean display value of UPPER_MEAN (the same for Light and
    Dark). Below it g blends over FLOOR_BLEND_DEG into g_floor, solved by bisection for the whole
    image's mean to be TARGET_MEAN of the variant: Light (0.55) lifts the floor to a pale studio
    floor, Dark (0.22) keeps it dark. That is how the six images this replaces told Light from Dark
    (same upper half, means 0.23-0.39; floor 0.76-0.82 Light, 0.16-0.17 Dark), and the targets are
    their averages (whole image Light 0.49-0.58, Dark 0.18-0.27).
 5. Writes d as the 8 bit display value (no further gamma).
 6. Flips the image left to right. The Phong shader reads u = 0.5 + atan2(y, x) / 2 pi, while the
    Poly Haven panoramas use u = 0.5 - atan2(y, x) / 2 pi; flipping shows the room un-mirrored in
    the reflections. World +Z (the zenith) stays the top row, as both conventions agree.

Needs Python 3.8+, numpy, scipy and Pillow. The .hdr reader is the Showcase baker's
(scripts/showcase/bake_showcase_assets.py, read_hdr).
"""

import argparse
import hashlib
import os
import sys

import numpy as np
from PIL import Image
from scipy.ndimage import gaussian_filter

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True  # leave scripts/showcase/__pycache__ (tracked) alone
sys.path.insert(0, os.path.join(HERE, 'showcase'))
from bake_showcase_assets import read_hdr  # noqa: E402  (Radiance RGBE reader, no downloads)

REPO = os.path.dirname(HERE)

# source .hdr file name -> (display base name, Poly Haven page, SHA-256 of the shipped source)
SOURCES = {
    'studio_small_09_2k.hdr': (
        'Softbox Studio', 'https://polyhaven.com/a/studio_small_09',
        '36724313c0fc66dab126ff90f081b85a0b1ef47be65eda1417bd20b033f0573f'),
    'photo_studio_loft_hall_2k.hdr': (
        'Loft Studio', 'https://polyhaven.com/a/photo_studio_loft_hall',
        '2eadabfce70a1f27d958aa18b2572d75883f9964f4656c10e706a44cafe129d0'),
    'artist_workshop_2k.hdr': (
        'Workshop Window', 'https://polyhaven.com/a/artist_workshop',
        '09e871a2f2bb34395a6c21c9bea78b0e5d9cd3abff4d6da47c547da373342159'),
}

WIDTH, HEIGHT = 2048, 1024
SATURATION = 0.15
BLUR_SIGMA_PX = 6.0
WHITE_PERCENTILE = 99.0
UPPER_MEAN = 0.30
FLOOR_BLEND_DEG = 20.0
TARGET_MEAN = {'Light': 0.55, 'Dark': 0.22}
JPEG_QUALITY = 85
LUMA = np.array([0.2126, 0.7152, 0.0722], np.float64)


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def prepare(img):
    """Linear HDR (H, W, 3) -> (desaturated, softened linear rgb, its luminance)."""
    img = img.astype(np.float64)
    if img.shape[:2] != (HEIGHT, WIDTH):
        raise ValueError('expected a %d x %d panorama, got %d x %d' % (WIDTH, HEIGHT, img.shape[1], img.shape[0]))
    lum = img @ LUMA
    img = lum[..., None] + SATURATION * (img - lum[..., None])
    # Rows clamp at the poles, columns wrap around the longitude seam.
    img = np.stack([gaussian_filter(img[..., c], BLUR_SIGMA_PX, mode=('nearest', 'wrap')) for c in range(3)], -1)
    img = np.maximum(img, 0.0)
    return img, img @ LUMA


def solve_exponent(x, weights, target_mean):
    """g with weighted mean(min(1, x ** g)) == target_mean; that mean falls as g grows (x <= 1 mostly)."""
    lo, hi = 0.02, 8.0
    for _ in range(60):
        g = 0.5 * (lo + hi)
        if np.average(np.minimum(1.0, x ** g), weights=weights) > target_mean:
            lo = g
        else:
            hi = g
    return 0.5 * (lo + hi)


def floor_weight():
    """(H, 1) weight of the floor curve: 0 above the horizon, 1 from FLOOR_BLEND_DEG below it on."""
    lat = 90.0 - (np.arange(HEIGHT) + 0.5) * 180.0 / HEIGHT  # degrees, + up
    t = np.clip(-lat / FLOOR_BLEND_DEG, 0.0, 1.0)
    return (t * t * (3.0 - 2.0 * t))[:, None]


def tone(img, lum, target_mean):
    """Display values in [0, 1]; see the module notes. Returns (rgb, g_upper, g_floor, white)."""
    white = float(np.percentile(lum, WHITE_PERCENTILE))
    x = np.maximum(lum / white, 1e-8)
    upper = np.zeros((HEIGHT, 1))
    upper[: HEIGHT // 2] = 1.0
    upper = np.broadcast_to(upper, x.shape)
    g_up = solve_exponent(x, upper, UPPER_MEAN)
    w = np.broadcast_to(floor_weight(), x.shape)
    lo, hi = 0.02, 8.0  # the whole image's mean falls as the floor exponent grows
    for _ in range(60):
        g_fl = 0.5 * (lo + hi)
        d = np.minimum(1.0, x ** ((1.0 - w) * g_up + w * g_fl))
        if d.mean() > target_mean:
            lo = g_fl
        else:
            hi = g_fl
    g_fl = 0.5 * (lo + hi)
    d = np.minimum(1.0, x ** ((1.0 - w) * g_up + w * g_fl))
    # The little colour that is left, fading to neutral grey as d nears white (a lifted floor would
    # otherwise clip one channel and turn pink).
    ratio = img / np.maximum(lum, 1e-12)[..., None]
    fade = np.minimum(1.0, 2.0 * (1.0 - d))[..., None]
    rgb = np.clip(d[..., None] * (1.0 + (ratio - 1.0) * fade), 0.0, 1.0)
    return rgb, g_up, g_fl, white


def bake(hdr_path, out_dir, check=True):
    name = os.path.basename(hdr_path)
    if name not in SOURCES:
        raise SystemExit('%s is not one of the sources: %s' % (name, ', '.join(sorted(SOURCES))))
    base, _page, sha = SOURCES[name]
    if check:
        got = sha256_of(hdr_path)
        if got != sha:
            raise SystemExit('%s: SHA-256 %s, expected %s' % (hdr_path, got, sha))
    img, lum = prepare(read_hdr(hdr_path))
    written = []
    for variant in ('Light', 'Dark'):
        rgb, g_up, g_fl, white = tone(img, lum, TARGET_MEAN[variant])
        px = np.round(rgb[:, ::-1] * 255.0).astype(np.uint8)
        out = os.path.join(out_dir, '%s %s.jpg' % (base, variant))
        Image.fromarray(px, 'RGB').save(out, 'JPEG', quality=JPEG_QUALITY, subsampling='4:2:0',
                                        optimize=True, progressive=False)
        print('%s: g_upper=%.4f g_floor=%.4f white=%.4g mean=%.3f -> %s (%d bytes, sha256 %s)'
              % (name, g_up, g_fl, white, px.mean() / 255.0, out, os.path.getsize(out), sha256_of(out)))
        written.append(out)
    return written


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('hdr', nargs='*', help='source .hdr file(s), one of: ' + ', '.join(sorted(SOURCES)))
    ap.add_argument('--all', action='store_true', help='bake every source from resources/showcase/hdri')
    ap.add_argument('--out', default=os.path.join(REPO, 'resources', 'env_maps'))
    ap.add_argument('--no-check', action='store_true', help='skip the source SHA-256 check')
    args = ap.parse_args()
    paths = list(args.hdr)
    if args.all:
        paths += [os.path.join(REPO, 'resources', 'showcase', 'hdri', n) for n in SOURCES]
    if not paths:
        ap.error('give a .hdr path or --all')
    os.makedirs(args.out, exist_ok=True)
    for p in paths:
        bake(p, args.out, check=not args.no_check)


if __name__ == '__main__':
    main()
