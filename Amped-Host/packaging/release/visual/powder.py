"""Preserve the disc snow's low-frequency shading while placing grain between its texels."""
import numpy as np
from PIL import Image
from textures import tile_detail, wrap_resize


def enlarge_field(field):
    """Interpolate a disc-sized field to the close mip with a wrapped border."""
    border = 4
    padded = Image.fromarray(np.pad(field.astype(np.float32), border, mode="wrap"))
    enlarged = padded.resize((4 * padded.width, 4 * padded.height), Image.Resampling.BICUBIC)
    trim = 4 * border
    return np.asarray(enlarged)[trim:-trim, trim:-trim]


def luminance(rgb):
    return .299 * rgb[..., 0] + .587 * rgb[..., 1] + .114 * rgb[..., 2]


def snow_levels(base, middle, detail, middle_weight):
    # Apply one luminance offset to all channels, keeping the colour of the snow.
    delta = np.rint(np.clip(detail, -base.min(axis=2), 255 - base.max(axis=2)))
    top = Image.fromarray((base + delta[..., None]).astype(np.uint8)).convert("RGBA")
    reduced = top.resize(middle.size, Image.Resampling.BOX)
    return top, Image.blend(reduced, middle, middle_weight)


def wind_powder_levels(original, artwork, rotation, contrast):
    middle = wrap_resize(original)
    base = np.asarray(wrap_resize(middle), dtype=np.float32)[..., :3]
    h, w = original.height, original.width
    grain = tile_detail(artwork, (4 * w, 4 * h), rotation, contrast)
    luma = np.asarray(original.convert("L"), dtype=np.float32)
    neighbours = (np.roll(luma, 1, 0) + np.roll(luma, -1, 0) +
                  np.roll(luma, 1, 1) + np.roll(luma, -1, 1)) * .25
    activity = np.abs(luma - neighbours)
    for axis in (0, 1):
        activity = (np.roll(activity, 2, axis) + 2 * activity + np.roll(activity, -2, axis)) * .25
    # The wind crust is finer in the original tile's softly shaded areas.
    grain *= .70 + .50 * np.clip(enlarge_field(activity) / 4, 0, 1)
    for _ in range(2):
        grain -= enlarge_field(grain.reshape(h, 4, w, 4).mean(axis=(1, 3)))
    grain = np.clip(grain, -20, 20)
    # Restore the original average shading. A continuous correction avoids
    # square edges between footprints when the surface fills the screen.
    source_luma = luminance(np.asarray(original.convert("RGB"), dtype=np.float32))
    coarse = (luminance(base) + grain).reshape(h, 4, w, 4).mean(axis=(1, 3))
    grain -= .8 * enlarge_field(coarse - source_luma)
    return snow_levels(base, middle, grain, .18)


def cut_snowbank_levels(original, artwork):
    middle = wrap_resize(original)
    base = np.asarray(wrap_resize(middle), dtype=np.float32)[..., :3]
    h, w = original.height, original.width
    with Image.open(artwork) as relief:
        if relief.size != (4 * w, 4 * h) or relief.mode != "L":
            raise ValueError("Expected a grayscale relief map matching the close snowbank mip")
        grain = np.asarray(relief, dtype=np.float32) - 128
    # Keep the disc shading as the bank curves round from its lip to its foot.
    target = luminance(np.asarray(original.convert("RGB"), dtype=np.float32))
    correction = (luminance(base) + grain).reshape(h, 4, w, 4).mean(axis=(1, 3)) - target
    grain = grain - .85 * enlarge_field(correction)
    return snow_levels(base, middle, grain, .2)
