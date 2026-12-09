"""Reference-defined local probes for artwork and rendered glyphs."""

from dataclasses import dataclass

import numpy as np
from PIL import Image, ImageFilter


def gradient(image: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    padded = np.pad(image, 1, mode="edge")
    return ((padded[1:-1, 2:] - padded[1:-1, :-2]) * 0.5,
            (padded[2:, 1:-1] - padded[:-2, 1:-1]) * 0.5)


def box_mean(image: np.ndarray, radius: int) -> np.ndarray:
    padded = np.pad(image, radius, mode="edge")
    integral = np.pad(padded, ((1, 0), (1, 0))).cumsum(0, dtype=np.float64).cumsum(1)
    width = radius * 2 + 1
    total = integral[width:, width:] - integral[:-width, width:]
    total -= integral[width:, :-width] - integral[:-width, :-width]
    return (total / (width * width)).astype(np.float32)


def extrema(image: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    height, width = image.shape
    padded = np.pad(image, 1, mode="edge")
    low, high = image.copy(), image.copy()
    for row in range(3):
        for column in range(3):
            view = padded[row:row + height, column:column + width]
            np.minimum(low, view, out=low)
            np.maximum(high, view, out=high)
    return low, high


def mean_where(values: np.ndarray, mask: np.ndarray) -> float | None:
    return float(np.mean(values[mask], dtype=np.float64)) if np.any(mask) else None


@dataclass(frozen=True)
class Probes:
    reference: np.ndarray
    keep_art: np.ndarray
    edges: np.ndarray
    axis: np.ndarray
    gradient_x: np.ndarray
    gradient_y: np.ndarray
    strength: np.ndarray
    residual: np.ndarray
    texture: np.ndarray
    low: np.ndarray
    high: np.ndarray
    glyph: np.ndarray
    halo: np.ndarray
    artwork_crop: tuple[int, int, int, int]
    text_crop: tuple[int, int, int, int]


def crop_for_texture(texture: np.ndarray, strong: np.ndarray,
                     panel_y: int) -> tuple[int, int, int, int]:
    height, width = texture.shape
    cw, ch = min(218, width - 12), min(104, panel_y - 20, height - 12)
    if cw < 24 or ch < 24:
        raise ValueError("Artwork is too small for local crops")
    best = -1.0
    chosen = (6, 6, 6 + cw, 6 + ch)
    for y in range(6, panel_y - ch - 5, max(16, ch // 3)):
        for x in range(6, width - cw - 5, max(16, cw // 4)):
            zone = np.s_[y:y + ch, x:x + cw]
            value = float(np.mean(texture[zone]) + 4 * np.mean(strong[zone]))
            if value > best:
                chosen = (x, y, x + cw, y + ch)
                best = value
    return chosen


def reference_probes(reference: np.ndarray, panel_y: int, alpha: Image.Image) -> Probes:
    height, width = reference.shape
    keep_art = np.zeros(reference.shape, dtype=np.bool_)
    keep_art[6:panel_y - 24, 6:width - 6] = True
    dx, dy = gradient(reference)
    strength = np.hypot(dx, dy)
    limit = max(4.0, float(np.quantile(strength[keep_art], 0.84)))
    edges = keep_art & (strength >= limit)
    angle = np.mod(np.rad2deg(np.arctan2(dy, dx)), 180)
    axis = (np.floor((angle + 22.5) / 45).astype(np.uint8)) % 4
    residual = reference - box_mean(reference, radius=2)
    energy = np.sqrt(np.maximum(0, box_mean(residual ** 2, radius=3)))
    texture_limit = max(0.6, float(np.quantile(energy[keep_art], 0.80)))
    texture = keep_art & (energy >= texture_limit) & ~edges
    low, high = extrema(reference)
    mask = np.asarray(alpha)
    glyph = mask >= 128
    if not np.any(glyph):
        raise ValueError("Glyph mask contains no readable strokes")
    nonzero = mask > 0
    halo = (np.asarray(alpha.filter(ImageFilter.MaxFilter(9))) > 0) & ~nonzero
    cw = min(218, width - 12)
    x0, y0, _, _ = alpha.getbbox()
    tx = min(width - cw, max(0, x0 - 8))
    ty = min(height - 104, max(0, y0 - 8))
    return Probes(reference, keep_art, edges, axis, dx, dy, strength, residual, texture,
                  low, high, glyph, halo, crop_for_texture(energy, edges, panel_y - 16),
                  (tx, ty, tx + cw, ty + 104))


def measure(image: np.ndarray, probes: Probes) -> dict:
    if image.shape != probes.reference.shape:
        raise ValueError("Candidate and local reference differ in size")
    delta = image - probes.reference
    dx, dy = gradient(image)
    # Measure the change along the reference normal so sign flips count as errors.
    strength = np.maximum(probes.strength, 1e-6)
    projected = (dx * probes.gradient_x + dy * probes.gradient_y) / strength
    directed_error = np.abs(projected - probes.strength)
    directions = {}
    for axis in range(4):
        zone = probes.edges & (probes.axis == axis)
        directions[str(axis * 45)] = {"count": int(zone.sum()),
                                     "normal_gradient_mae": mean_where(directed_error, zone)}
    texture_residual = image - box_mean(image, radius=2)
    source_energy = mean_where(probes.residual ** 2, probes.texture)
    target_energy = mean_where(texture_residual ** 2, probes.texture)
    excess = np.maximum(image - probes.high - 0.75, 0) + np.maximum(probes.low - image - 0.75, 0)
    return {
        "artwork": {"luma_mae": mean_where(np.abs(delta), probes.keep_art), "directions": directions,
                    "strong_edge_count": int(probes.edges.sum()),
                    "edge_envelope_excess": mean_where(excess, probes.edges)},
        "texture": {"count": int(probes.texture.sum()),
                    "bandpass_mae": mean_where(np.abs(texture_residual - probes.residual), probes.texture),
                    "energy_ratio": (float(np.sqrt(target_energy / source_energy))
                                     if source_energy and target_energy is not None else None)},
        "glyph": {"count": int(probes.glyph.sum()), "luma_mae": mean_where(np.abs(delta), probes.glyph),
                  "halo_count": int(probes.halo.sum()),
                  "halo_bright_error": mean_where(np.maximum(delta, 0), probes.halo),
                  "halo_dark_error": mean_where(np.maximum(-delta, 0), probes.halo)},
    }
