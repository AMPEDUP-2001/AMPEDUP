"""Generate the close BC2 mip for the optional pine foliage materials."""
import numpy as np
from PIL import Image
from powder import luminance

def needle_detail(path):
    with Image.open(path) as src:
        tile = np.asarray(src.convert("L"), dtype=np.float32)
    if tile.shape != (256, 256):
        raise ValueError("Expected a 256-pixel pine-needle swatch")
    blur = tile
    for axis in (0, 1):
        for step in (1, 2):
            blur = (np.roll(blur, step, axis=axis) + 2 * blur + np.roll(blur, -step, axis=axis)) * .25
    high = tile - blur
    return np.clip(high * min(2.5, 14.0 / max(float(high.std()), .01)), -28, 28)

def double(channel, resampling):
    image = Image.fromarray(channel.astype(np.float32, copy=False))
    return np.asarray(image.resize((2 * image.width, 2 * image.height), resampling))

def foliage_level(original, detail=None, *, protect_snow=False):
    rgba = np.asarray(original, dtype=np.float32)
    alpha = rgba[..., 3]
    if alpha.min() != 0 or alpha.max() != 255:
        raise ValueError("Expected a foliage cutout")
    weight = double(alpha, Image.Resampling.BILINEAR)
    cubic_weight = double(alpha, Image.Resampling.BICUBIC)
    # Retain both sides of the original alpha comparisons at 08 and 80 hex.
    linear = np.rint(weight)
    bounds = np.array([0, 8, 9, 128, 129, 256])
    bucket = np.searchsorted(bounds, linear, side="right") - 1
    mask = np.clip(np.rint(linear + .75 * (cubic_weight - linear)),
                   bounds[bucket], bounds[bucket + 1] - 1).astype(np.uint8)
    channels = []
    for channel in rgba.transpose(2, 0, 1)[:3]:
        associated = channel * alpha
        coarse = np.divide(double(associated, Image.Resampling.BILINEAR), weight,
                           out=double(channel, Image.Resampling.BILINEAR).copy(), where=weight > 0)
        fine = np.divide(double(associated, Image.Resampling.BICUBIC), cubic_weight,
                         out=coarse.copy(), where=cubic_weight > 64)
        channels.append(coarse + np.clip(fine - coarse, -12, 12))
    rgb = np.clip(np.rint(np.stack(channels, axis=-1)), 0, 255)
    if detail is not None:
        r, g, b = rgb.transpose(2, 0, 1)
        # Needle relief belongs to green foliage. Keep warm stems and snow.
        green = np.clip((g - b) / 24, 0, 1) * np.clip((g - r + 12) / 22, 0, 1)
        weight = green * np.clip(mask.astype(np.float32) / 128, 0, 1)
        if protect_snow:
            low = rgb.min(axis=-1)
            chroma = rgb.max(axis=-1) - low
            snow = np.clip((low - 125) / 40, 0, 1) * np.clip((35 - chroma) / 20, 0, 1)
            detail = detail * (1 - snow)
        delta = np.clip(weight * detail, -rgb.min(axis=-1), 255 - rgb.max(axis=-1))
        rgb = np.rint(rgb + delta[..., None])
    return Image.fromarray(np.dstack((rgb.astype(np.uint8), mask)))


def filtered(field, axis, side, center, divisor):
    values = np.moveaxis(field, axis, 0)
    padded = np.concatenate((values[:1], values, values[-1:]), axis=0)
    result = (side * padded[:-2] + center * values + side * padded[2:]) / divisor
    return np.moveaxis(result, 0, axis)


def smooth(field):
    return filtered(filtered(field, 0, 1, 2, 4), 1, 1, 2, 4)


def expand_coverage(field, axis):
    # Normalized overlap of a bilinear source texel and each close texel.
    values = np.moveaxis(field, axis, 0)
    padded = np.concatenate((values[:1], values, values[-1:]), axis=0)
    result = np.empty((2 * values.shape[0], *values.shape[1:]), dtype=values.dtype)
    result[::2] = (67 * padded[:-2] + 186 * values + 3 * padded[2:]) / 256
    result[1::2] = (3 * padded[:-2] + 186 * values + 67 * padded[2:]) / 256
    return np.moveaxis(result, 0, axis)


def close_opacity(mask, linear):
    # Bilinear sampling the upscaled mask softens its edge twice. Fit the displayed
    # opacity to the disc at four subpixel positions per axis per close texel.
    target = expand_coverage(expand_coverage(mask.astype(np.float64), 0), 1)
    level = linear.astype(np.float64)
    for _ in range(3):
        observed = filtered(filtered(level, 0, 11, 42, 64), 1, 11, 42, 64)
        level = np.clip(level + 1.35 * (target - observed), 0, 255)
    # Limit faint fringes around the snow. The upper three quarters retain the fit.
    return np.rint(np.interp(np.rint(level), [0, 12, 64, 255], [0, 0, 64, 255])).astype(np.uint8)


def trunk_frost_level(original, artwork):
    mask = np.asarray(original.getchannel('A'), dtype=np.float32)
    if original.size != (64, 128) or not np.all((mask == 0) | (mask == 255)):
        raise ValueError('Expected the original binary snow-on-bark decal')
    linear = double(mask, Image.Resampling.BILINEAR)
    resized = np.asarray(foliage_level(original), dtype=np.float32)
    alpha = np.where(np.rint(linear) == 0, 0, np.maximum(resized[..., 3], 1))
    with Image.open(artwork) as image:
        grain = np.asarray(image.convert('L').resize((128, 256), Image.Resampling.LANCZOS), dtype=np.float32)
    grain -= smooth(smooth(grain))
    grain /= max(float(grain.std()), .05)
    rgb = resized[..., :3]
    light = luminance(rgb)
    detail = .3 * (light - smooth(smooth(light))) + 2 * np.clip(grain, -2, 2) * np.clip(alpha / 150, 0, 1)
    detail = np.clip(detail, -14, 14)
    delta = np.rint(np.clip(detail, -rgb.min(axis=2), 255 - rgb.max(axis=2)))
    return Image.fromarray(np.dstack(((rgb + delta[..., None]).astype(np.uint8), close_opacity(mask, linear))))


def snow_likelihood(rgb):
    brightness = np.clip((rgb.min(axis=2) - 118) / 60, 0, 1)
    neutral = np.clip((38 - np.ptp(rgb, axis=2)) / 23, 0, 1)
    return brightness * neutral


def snowy_bough_level(original, needle_relief, guide):
    close = foliage_level(original, needle_relief, protect_snow=True)
    rgba = np.asarray(close, dtype=np.float32)
    linear = np.rint(double(np.asarray(original.getchannel('A'), dtype=np.float32), Image.Resampling.BILINEAR))
    alpha = np.where(linear == 0, 0, np.maximum(rgba[..., 3], 1)).astype(np.uint8)
    if guide.mode != 'RGB' or guide.size != close.size:
        raise ValueError('Snowy branch guide dimensions differ from the close texture')
    encoded = np.asarray(guide, dtype=np.float32)
    rgb = rgba[..., :3]
    # The guide carries fine relief, snow likelihood and confidence. The disc supplies
    # every base colour, needle silhouette and snow cap.
    confidence = np.clip(1 - 1.5 * np.abs(snow_likelihood(rgb) - encoded[..., 1] / 255), 0, 1)
    confidence *= (encoded[..., 2] / 255) * (alpha.astype(np.float32) / 255)
    detail = ((encoded[..., 0] - 128) / 4) * confidence
    mean = detail.reshape(original.height, 2, original.width, 2).mean(axis=(1, 3))
    detail -= .82 * double(mean, Image.Resampling.BILINEAR) * confidence
    detail = np.clip(detail, -21, 21)
    delta = np.rint(np.clip(detail, -rgb.min(axis=2), 255 - rgb.max(axis=2)))
    return Image.fromarray(np.dstack(((rgb + delta[..., None]).astype(np.uint8), alpha)))
