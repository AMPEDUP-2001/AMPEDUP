"""Bake close snow detail for the rider's trail and spray from the disc effects."""
from hashlib import sha256
import struct

import numpy as np
from PIL import Image, ImageFilter

from inspect_directory import directory
from textures import tile_detail


TRACKS = {
    "nwtrack1.xpr": "92f247199996f2ca76af3c1daaa296f61c8bdcf4f6781919f6f7d8f9f1a662e5",
    "edge4.xpr": "b632d00cb09d964c1c48121abd61f891f4d3c3abbd2f9e376bc8e1fe48292bba",
}
POWDER_KEY = "bcac6466f667ce7112a2c231d17fa22eb1e017bc7465394dd0a563123f431a6a"


def effect_image(payload, expected, size):
    magic, total, start, common, addr, _, fmt, _, end = struct.unpack_from("<4s8I", payload)
    raw = payload[start:]
    if ((magic, total, start, common, addr, end) != (b"XPR0", len(payload), 36, 0x40001, 0, 0xffffffff)
            or (fmt >> 8 & 255, fmt >> 16 & 15) != (6, 1)
            or (1 << (fmt >> 20 & 15), 1 << (fmt >> 24 & 15)) != (size, size)
            or len(raw) != size * size * 4 or sha256(raw).hexdigest() != expected):
        raise ValueError("Unexpected single-level ARGB image in the disc effects archive")
    axis = np.arange(size, dtype=np.uint32)
    morton = sum(((axis >> n) & 1) << (2*n) for n in range(size.bit_length() - 1))
    addresses = morton[None, :] | (morton[:, None] << 1)
    bgra = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 4)[addresses]
    return raw, bgra[..., [2, 1, 0, 3]]


def track_level(name, original, artwork):
    # U crosses the board. V follows the carved line and repeats along the slope.
    # Filter colour and opacity independently, just as the original shader samples them.
    channels = []
    for plane in original.transpose(2, 0, 1):
        padded = np.pad(np.pad(plane, ((4, 4), (0, 0)), mode="wrap"), ((0, 0), (4, 4)), mode="edge")
        zoom = Image.fromarray(padded).resize((272, 272), Image.Resampling.BICUBIC)
        channels.append(np.asarray(zoom.crop((8, 8, 264, 264)), dtype=np.float32))
    r, g, b, alpha = channels
    grain = tile_detail(artwork, (256, 256), 0, 10)
    striae = (grain + np.roll(grain, 2, axis=0) + np.roll(grain, -2, axis=0)) / 3
    opacity = alpha / 255
    if name == "edge4.xpr":
        # Preserve the opaque interior. Vary just the feathered coverage along the lip.
        feather = 4 * (alpha / 255) * (1 - alpha / 255)
        alpha = alpha + grain * feather
        shade = np.clip(3 + .55 * striae + .28 * grain, 0, 16) * opacity * (.18 + .82 * feather)
        r, g, b = r - shade, g - shade, b - shade
    else:
        # The disc already draws the dark compressed wall and pale displaced snow.
        # Follow those tones with irregular grains, leaving the transparent margins alone.
        strength = np.clip((alpha - 12) / 110, 0, 1)
        side = np.clip((244 - r) / 54, 0, 1)
        relief = grain * strength + striae * .9 * side * opacity
        r, g, b = r + relief, g + relief, b + relief
    return Image.fromarray(np.clip(np.rint(np.stack((r, g, b, alpha), axis=-1)), 0, 255).astype(np.uint8))


def append_tracks(pack, archive, artwork):
    records = {name: archive[at:at+size] for name, at, size in directory(archive) if name in TRACKS}
    for name, expected in TRACKS.items():
        raw, original = effect_image(records[name], expected, 128)
        close = track_level(name, original, artwork)
        pack.extend(struct.pack("<4I", 128, 128, 6, 1))
        pack.extend(raw)
        pack.extend(close.tobytes("raw", "BGRA"))


def append_powder(pack, archive, artwork):
    offset, size = next((o, s) for n, o, s in directory(archive) if n == "particle2.xpr")
    key, original = effect_image(archive[offset:offset + size], POWDER_KEY, 64)
    # Upscale straight channels separately to match the game's bilinear RGBA sampling.
    planes = [p.resize((128, 128), Image.Resampling.BILINEAR) for p in Image.fromarray(original).split()]
    alpha = np.asarray(planes[3], dtype=np.float32)
    with Image.open(artwork) as image:
        if image.size != (128, 128) or image.mode != "L":
            raise ValueError("Expected a 128 by 128 grayscale powder swatch")
        detail = np.asarray(image, dtype=np.float32) - np.asarray(image.filter(ImageFilter.GaussianBlur(2.4)), dtype=np.float32)
    detail = np.clip(detail / max(float(detail.std()), 1.0), -2.6, 2.6)
    # Preserve the plume's total density and transparent perimeter.
    response = 4 * (alpha / 255) * (1 - alpha / 255)
    delta = detail * response
    delta -= response * float(delta.sum() / response.sum())
    planes[3] = Image.fromarray(np.rint(np.clip(alpha + 24 * delta, 0, 255)).astype(np.uint8))
    pack.extend(struct.pack("<4I", 64, 64, 6, 1))
    pack.extend(key)
    pack.extend(Image.merge("RGBA", planes).tobytes("raw", "BGRA"))
