# Released under the MIT License. See LICENSE for details.
#
"""Renderer choices and helpers for the graphics settings page."""

from enum import Enum
from typing import TYPE_CHECKING, assert_never

from bacommon.langstr import LangStrSpecValue
import bauiv1 as bui
from bauiv1lib import _commonassets

if TYPE_CHECKING:
    from bacommon.langstr import LangStrSpec

#: Step sizes for the ray-tracing sliders.
RAY_STRENGTH_INCREMENT = 0.05
RAY_RADIUS_INCREMENT = 0.25
#: The occlusion radius slider's top (world units).
RAY_RADIUS_MAX = 3.0

#: The 'Vulkan Device' value that picks the best GPU.
DEVICE_AUTO = 'Auto'


class RendererChoice(Enum):
    """Renderer settings (their config values)."""

    AUTO = 'Auto'
    OPENGL = 'OpenGL'
    VULKAN = 'Vulkan'


class AOQuality(Enum):
    """Ray-traced ambient occlusion quality (its config values)."""

    LOW = 'Low'
    MEDIUM = 'Medium'
    HIGH = 'High'


def renderer_label(choice: RendererChoice) -> LangStrSpec:
    """A renderer choice's display text."""
    match choice:
        case RendererChoice.AUTO:
            return _commonassets.strings.values.auto.spec
        case RendererChoice.OPENGL:
            return LangStrSpecValue.literal('OpenGL')
        case RendererChoice.VULKAN:
            return LangStrSpecValue.literal('Vulkan')
        case _:
            assert_never(choice)


def ao_quality_label(quality: AOQuality) -> LangStrSpec:
    """An occlusion quality's display text."""
    valstrs = _commonassets.strings.values
    match quality:
        case AOQuality.LOW:
            return valstrs.low.spec
        case AOQuality.MEDIUM:
            return valstrs.medium.spec
        case AOQuality.HIGH:
            return valstrs.high.spec
        case _:
            assert_never(quality)


def device_choices(devices: list[str]) -> list[tuple[str, LangStrSpec]]:
    """The GPU popup's choices."""
    choices: list[tuple[str, LangStrSpec]] = [
        (DEVICE_AUTO, _commonassets.strings.values.auto.spec)
    ]
    for name in devices:
        choices.append((name, LangStrSpecValue.literal(name)))
    return choices


def snap_ray_value(
    value: float, min_value: float, max_value: float, increment: float
) -> float:
    """A ray-tracing setting as its slider can show it."""
    return bui.snap_slider_value(
        float(value),
        min_value=min_value,
        max_value=max_value,
        increment=increment,
    )
