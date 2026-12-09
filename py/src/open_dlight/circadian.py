"""Off-safe solar-elevation circadian lighting curve calculator."""

from __future__ import annotations

import math
from dataclasses import dataclass

MIN_KELVIN = 2600
MAX_KELVIN = 6000


@dataclass(frozen=True, slots=True)
class CircadianTarget:
    """Computed brightness and warmth target for a given solar elevation angle."""

    color_temp_kelvin: int
    color_temp_slider: int
    brightness_pct: int


def kelvin_to_slider(kelvin: int) -> int:
    """Map Kelvin [2600..6000] to raw Megawin slider [0=6000K Cool .. 100=2600K Warm]."""
    clamped = max(MIN_KELVIN, min(MAX_KELVIN, kelvin))
    return ((MAX_KELVIN - clamped) * 100 + 1700) // (MAX_KELVIN - MIN_KELVIN)


def slider_to_kelvin(slider: int) -> int:
    """Map raw Megawin slider [0=6000K Cool .. 100=2600K Warm] to Kelvin [2600..6000]."""
    clamped = max(0, min(100, slider))
    return MAX_KELVIN - ((clamped * (MAX_KELVIN - MIN_KELVIN) + 50) // 100)


def compute_circadian_target(
    solar_elevation_deg: float,
    *,
    min_brightness_pct: int = 50,
    max_brightness_pct: int = 100,
) -> CircadianTarget:
    """Map solar elevation [-90..+90 deg] via sin(elevation) to warmth & brightness."""
    elev_clamped = max(0.0, min(90.0, solar_elevation_deg))
    factor = math.sin(math.radians(elev_clamped))
    kelvin = round(MIN_KELVIN + factor * (MAX_KELVIN - MIN_KELVIN))
    bri = round(min_brightness_pct + factor * (max_brightness_pct - min_brightness_pct))
    return CircadianTarget(
        color_temp_kelvin=kelvin,
        color_temp_slider=kelvin_to_slider(kelvin),
        brightness_pct=max(0, min(100, bri)),
    )
