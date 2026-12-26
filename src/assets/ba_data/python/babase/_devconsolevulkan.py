# Released under the MIT License. See LICENSE for details.
#
"""The dev console's Vulkan tab."""

from functools import partial
from typing import TYPE_CHECKING, override

import _babase

from babase._devconsole import DevConsoleTab

if TYPE_CHECKING:
    from typing import Any

#: The tab's sections, in button order.
_SECTIONS = ('Ray Tracing', 'Color Bleeding', 'Look', 'Display', 'Debug')

#: Presets for the float settings (the Settings > Graphics sliders'
#: ranges, which step by 0.05 for strengths and 0.25 for the radius),
#: including each setting's default so a fresh config shows one chosen.
_STRENGTHS = (0.0, 0.2, 0.4, 0.7, 1.0)
_AO_STRENGTHS = (0.0, 0.35, 0.7, 0.85, 1.0)
_SOFTNESSES = (0.0, 0.15, 0.3, 0.6, 1.0)
_RADII = (0.5, 1.0, 1.5, 2.0, 3.0)
_BLEEDING_STRENGTHS = (0.5, 1.0, 1.5, 2.0, 3.0)
_BLEEDING_RANGES = (1.0, 2.0, 4.0, 6.0)

#: Presets for the look controls (see _babase.set_renderer_look()), each
#: including the default. Sun angles are in degrees.
_SUN_HEIGHTS = (
    (None, 'Map default'),
    (25.0, '25'),
    (40.0, '40'),
    (55.0, '55'),
    (70.0, '70'),
    (90.0, '90'),
)
_SUN_DIRECTIONS = tuple(
    (45.0 * i, name)
    for i, name in enumerate(('N', 'NE', 'E', 'SE', 'S', 'SW', 'W', 'NW'))
)
_SHININESSES = (0.0, 0.5, 1.0, 1.5, 2.0)
_POWERUP_SHINES = (0.1, 0.2, 0.35, 0.5)
_BLURS = (0.0, 0.5, 1.0, 2.0)

#: Max FPS presets (-1 is unlimited, as the setting stores it).
_MAX_FPS = (30, 60, 120, 144, 240, -1)

#: Internal views the renderer can show, as (name, button label).
_DEBUG_VIEWS = (
    ('off', 'Off'),
    ('history', 'History'),
    ('light', 'Light'),
    ('lights', 'Lights'),
    ('reflections', 'Reflections'),
    ('bounce', 'Bounce'),
)

# Layout, in virtual units.
_LABEL_X = -460.0
_VALUES_X = -230.0
_VALUE_WIDTH = 88.0
_VALUE_GAP = 6.0
_MIN_ROW_HEIGHT = 24.0
_MAX_ROW_HEIGHT = 36.0
#: How far the console's tab buttons hang below it, before base scale (see
#: DevConsole::RefreshTabButtons_()).
_TAB_BAR_HEIGHT = 26.0


class DevConsoleTabVulkan(DevConsoleTab):
    """Vulkan renderer settings and debug controls.

    Every setting is a row of value buttons, so any change is two clicks
    at most: the section, then the value.
    """

    def __init__(self) -> None:
        self._section = _SECTIONS[0]
        self._info: dict[str, Any] = {}
        self._y = 0.0
        self._row_height = _MAX_ROW_HEIGHT

    @override
    def refresh(self) -> None:
        self._info = _babase.get_renderer_info()
        backend = self._info['backend']
        vulkan = backend == 'Vulkan'
        yes_no = {True: 'yes', False: 'no'}

        top = self.height
        if vulkan:
            rt = yes_no[self._info['ray_tracing']]
            refl = yes_no[self._info['ray_reflections']]
            device = self._info['device']
            info = (
                f'Renderer: Vulkan   Device: {device}'
                f'   Ray tracing: {rt}   Reflections: {refl}'
            )
        else:
            name = backend or 'no renderer'
            info = f'Vulkan renderer not active (using {name}).'
        self.text(
            info,
            pos=(0.0, top - 16.0),
            scale=0.6,
            v_align='center',
        )

        # Section buttons.
        sec_w = 150.0
        sec_h = 34.0
        sec_gap = 10.0
        sec_y = top - 16.0 - 14.0 - sec_h
        total = len(_SECTIONS) * sec_w + (len(_SECTIONS) - 1) * sec_gap
        for i, name in enumerate(_SECTIONS):
            self.button(
                name,
                pos=(-total * 0.5 + i * (sec_w + sec_gap), sec_y),
                size=(sec_w, sec_h),
                label_scale=0.6,
                call=partial(self.set_section, name),
                style='bright' if name == self._section else 'normal',
            )

        # Rows fill what's left below the strip, shrinking if the
        # console is short. Where they don't fit at all (it's only partly
        # open), they all go below its tab buttons instead.
        self._y = sec_y - 10.0
        nrows = {
            'Ray Tracing': 10,
            'Color Bleeding': 3,
            'Look': 7,
            'Display': 3,
            'Debug': 2,
        }[self._section]
        self._row_height = max(
            _MIN_ROW_HEIGHT, min(_MAX_ROW_HEIGHT, (self._y - 6.0) / nrows)
        )
        if self._y < nrows * self._row_height:
            self._y = -_TAB_BAR_HEIGHT * self.base_scale - 8.0

        if self._section == 'Ray Tracing':
            self._ray_tracing_rows(vulkan)
        elif self._section == 'Color Bleeding':
            self._color_bleeding_rows(vulkan)
        elif self._section == 'Look':
            self._look_rows(vulkan)
        elif self._section == 'Display':
            self._display_rows(vulkan)
        else:
            self._debug_rows(vulkan)

    def set_section(self, name: str) -> None:
        """Show a section (button callback)."""
        self._section = name
        self.request_refresh()

    def set_config(self, key: str, value: Any) -> None:
        """Set a config value and apply it, as Settings > Graphics does."""
        cfg = _babase.app.config
        cfg[key] = value
        cfg.apply_and_commit()
        self.request_refresh()

    def set_look(self, key: str, value: float | None) -> None:
        """Set one of the look controls' values (button callback)."""
        look = _babase.get_renderer_look()
        look[key] = value
        _babase.set_renderer_look(
            sun_height=look['sun_height'],
            sun_direction=look['sun_direction'],
            shininess=look['shininess'],
            powerup_shine=look['powerup_shine'],
            blur=look['blur'],
        )
        self.request_refresh()

    def reset_look(self) -> None:
        """Put all look controls back to default (button callback)."""
        _babase.set_renderer_look()
        self.request_refresh()

    def set_debug_view(self, name: str) -> None:
        """Show an internal renderer view (button callback)."""
        _babase.set_renderer_debug_view(name)
        self.request_refresh()

    def set_gpu_profile(self, enabled: bool) -> None:
        """Turn render timing logs on or off (button callback)."""
        _babase.set_render_profile(enabled)
        self.request_refresh()

    def _ray_tracing_rows(self, vulkan: bool) -> None:
        unsupported = not (vulkan and self._info['ray_tracing'])
        off_on = ((False, 'Off'), (True, 'On'))
        for label, key in (
            ('Shadows', 'Ray Traced Shadows'),
            ('Occlusion', 'Ray Traced AO'),
            ('Smoothing', 'Ray Traced Smoothing'),
            ('Lights', 'Ray Traced Lights'),
        ):
            self._row(
                label,
                off_on,
                bool(_babase.app.config.resolve(key)),
                partial(self.set_config, key),
                disabled=unsupported,
            )
        self._row(
            'Reflections',
            off_on,
            bool(_babase.app.config.resolve('Ray Traced Reflections')),
            partial(self.set_config, 'Ray Traced Reflections'),
            disabled=unsupported or not self._info['ray_reflections'],
        )
        for label, key, presets in (
            ('Shadow Strength', 'Ray Traced Shadow Strength', _STRENGTHS),
            ('Shadow Softness', 'Ray Traced Shadow Softness', _SOFTNESSES),
            ('Occlusion Strength', 'Ray Traced AO Strength', _AO_STRENGTHS),
            ('Occlusion Radius', 'Ray Traced AO Radius', _RADII),
        ):
            value = float(_babase.app.config.resolve(key))
            self._row(
                label,
                tuple((p, f'{p:g}') for p in presets),
                value,
                partial(self.set_config, key),
                disabled=unsupported,
                match=lambda a, b: abs(a - b) < 0.02,
                fallback=f'{value:.2f}',
            )
        key = 'Ray Traced AO Quality'
        self._row(
            'Occlusion Quality',
            (('Low', 'Low'), ('Medium', 'Medium'), ('High', 'High')),
            str(_babase.app.config.resolve(key)),
            partial(self.set_config, key),
            disabled=unsupported,
        )

    def _color_bleeding_rows(self, vulkan: bool) -> None:
        cfg = _babase.app.config
        unsupported = not (vulkan and self._info['ray_color_bleeding'])
        key = 'Ray Traced Color Bleeding'
        self._row(
            'Color Bleeding',
            ((False, 'Off'), (True, 'On')),
            bool(cfg.resolve(key)),
            partial(self.set_config, key),
            disabled=unsupported,
        )
        for label, key, presets in (
            (
                'Strength',
                'Ray Traced Color Bleeding Strength',
                _BLEEDING_STRENGTHS,
            ),
            ('Range', 'Ray Traced Color Bleeding Range', _BLEEDING_RANGES),
        ):
            value = float(cfg.resolve(key))
            self._row(
                label,
                tuple((p, f'{p:g}') for p in presets),
                value,
                partial(self.set_config, key),
                disabled=unsupported,
                match=lambda a, b: abs(a - b) < 0.02,
                fallback=f'{value:.2f}',
            )
        self.text(
            'Needs High or Higher graphics quality. The Bounce view under'
            ' Debug shows the bounced light alone.',
            pos=(_LABEL_X, self._y - 0.5 * self._row_height),
            h_align='left',
            scale=0.5,
            style='faded',
        )

    def _look_rows(self, vulkan: bool) -> None:
        cfg = _babase.app.config
        look = _babase.get_renderer_look()
        unsupported = not (vulkan and self._info['ray_tracing'])
        reflections = (
            not unsupported
            and self._info['ray_reflections']
            and bool(cfg.resolve('Ray Traced Reflections'))
        )
        # The sun only matters to what's ray traced.
        sun = reflections or (
            not unsupported and bool(cfg.resolve('Ray Traced Shadows'))
        )
        height = look['sun_height']
        direction = look['sun_direction']

        def near(a: float | None, b: float | None) -> bool:
            if a is None or b is None:
                return a is b
            return abs(a - b) < 0.02

        self._row(
            'Sun Height',
            _SUN_HEIGHTS,
            height,
            partial(self.set_look, 'sun_height'),
            disabled=not sun,
            match=near,
            fallback=None if height is None else f'{height:g}',
        )
        # The direction isn't used without a height, so none shows as
        # chosen then.
        self._row(
            'Sun Direction',
            _SUN_DIRECTIONS,
            None if height is None else direction,
            partial(self.set_look, 'sun_direction'),
            disabled=not sun or height is None,
            match=near,
            fallback='pick a height' if height is None else f'{direction:g}',
        )
        for label, key, presets in (
            ('Shininess', 'shininess', _SHININESSES),
            ('Powerup Shine', 'powerup_shine', _POWERUP_SHINES),
            ('Blur', 'blur', _BLURS),
        ):
            value = look[key]
            self._row(
                label,
                tuple((p, f'{p:g}') for p in presets),
                value,
                partial(self.set_look, key),
                disabled=not reflections,
                match=near,
                fallback=f'{value:.2f}',
            )
        self._row(
            'All of the above',
            ((True, 'Reset'),),
            None,
            lambda _value: self.reset_look(),
            disabled=unsupported,
        )
        self.text(
            'The sun moves ray traced shadows only, not the engine\'s own'
            ' shadow maps. N is away from the camera. Nothing here is saved.',
            pos=(_LABEL_X, self._y - 0.5 * self._row_height),
            h_align='left',
            scale=0.5,
            style='faded',
        )

    def _display_rows(self, vulkan: bool) -> None:
        cfg = _babase.app.config
        off = not vulkan

        # MSAA: what the device supports, plus off and auto (empty where
        # it isn't configurable). A stored count the device can't do
        # shows as the nearest lower one it can, which the renderer
        # gives it.
        counts = _babase.get_msaa_sample_counts()
        msaa = str(cfg.resolve('MSAA'))
        if msaa not in ('Auto', 'Off'):
            try:
                usable = [c for c in counts if c <= int(msaa)]
                msaa = str(max(usable)) if usable else 'Off'
            except ValueError:
                msaa = 'Auto'
        self._row(
            'MSAA',
            (('Auto', 'Auto'), ('Off', 'Off'))
            + tuple((str(c), f'{c}x') for c in counts),
            msaa,
            partial(self.set_config, 'MSAA'),
            disabled=off or not counts,
        )
        self._row(
            'Vertical Sync',
            (('Never', 'Never'), ('Always', 'Always'), ('Auto', 'Auto')),
            str(cfg.resolve('Vertical Sync')),
            partial(self.set_config, 'Vertical Sync'),
            disabled=off or not _babase.supports_vsync(),
        )
        fps = int(cfg.resolve('Max FPS'))
        self._row(
            'Max FPS',
            tuple((v, 'Unlimited' if v == -1 else str(v)) for v in _MAX_FPS),
            fps,
            partial(self.set_config, 'Max FPS'),
            disabled=off or not _babase.supports_max_fps(),
            fallback=str(fps),
        )
        # (Graphics quality and renderer or GPU changes need a restart or
        # an asset reload, so they stay in Settings > Graphics.)
        backend = self._info['backend'] or 'none'
        device = self._info['device'] or 'none'
        self.text(
            f'Renderer: {backend}   Device: {device}'
            '   (change in Settings > Graphics)',
            pos=(_LABEL_X, self._y - 3.5 * self._row_height),
            h_align='left',
            scale=0.5,
            style='faded',
        )

    def _debug_rows(self, vulkan: bool) -> None:
        rt_off = not (vulkan and self._info['ray_tracing'])
        self._row(
            'Debug view',
            _DEBUG_VIEWS,
            _babase.get_renderer_debug_view(),
            self.set_debug_view,
            disabled=rt_off,
        )
        self._row(
            'GPU profiler',
            ((False, 'Off'), (True, 'On')),
            _babase.get_render_profile(),
            self.set_gpu_profile,
            disabled=not vulkan,
        )
        self.text(
            'Debug view replaces shading with an internal ray-tracing'
            ' view. The profiler logs frame timings every 5 seconds.',
            pos=(_LABEL_X, self._y - 2.5 * self._row_height),
            h_align='left',
            scale=0.5,
            style='faded',
        )

    def _row(
        self,
        label: str,
        options: tuple[tuple[Any, str], ...],
        current: Any,
        call: Any,
        *,
        disabled: bool = False,
        match: Any = None,
        fallback: str | None = None,
    ) -> None:
        """Add a labeled row with a button per value, then move down.

        The button matching ``current`` is highlighted. If none does,
        ``fallback`` (the current value) is added to the label.
        """
        height = self._row_height
        ybot = self._y - height + 3.0
        isequal = match or (lambda a, b: a == b)
        found = any(isequal(value, current) for value, _ in options)
        if not found and fallback is not None:
            label = f'{label} ({fallback})'
        self.text(
            label,
            pos=(_LABEL_X, ybot + (height - 6.0) * 0.5),
            h_align='left',
            scale=0.6,
            style='faded' if disabled else 'normal',
        )
        for i, (value, text) in enumerate(options):
            self.button(
                text,
                pos=(_VALUES_X + i * (_VALUE_WIDTH + _VALUE_GAP), ybot),
                size=(_VALUE_WIDTH, height - 6.0),
                label_scale=0.5,
                call=partial(call, value),
                style='bright' if isequal(value, current) else 'normal',
                disabled=disabled,
            )
        self._y -= height
