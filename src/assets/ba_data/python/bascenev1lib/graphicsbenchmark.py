# Released under the MIT License. See LICENSE for details.
#
"""Graphics benchmarks: a scripted scene timed with chosen settings."""

import math
import random
import logging
import weakref
from enum import Enum
from dataclasses import dataclass, field
from typing import TYPE_CHECKING, override

import babase
import bascenev1 as bs

from bascenev1lib.maps import DoomShroom
from bascenev1lib.actor.bomb import Blast
from bascenev1lib.actor.powerupbox import PowerupBox
from bascenev1lib.actor.spaz import Spaz

if TYPE_CHECKING:
    from typing import Any

#: Where the player's own settings are kept in the config while a
#: benchmark has changed them, so a crash can't lose them.
SAVED_SETTINGS_KEY = 'Benchmark Saved Settings'

#: Settings every benchmark runs with, so nothing holds frames back.
RUN_SETTINGS: dict[str, Any] = {'Vertical Sync': 'Never', 'Max FPS': -1}

#: Ray traced effects, by config key, with what device info says whether
#: they're available.
RAY_EFFECTS = (
    ('Shadows', 'Ray Traced Shadows', 'ray_tracing'),
    ('Ambient Occlusion', 'Ray Traced AO', 'ray_tracing'),
    ('Lights', 'Ray Traced Lights', 'ray_tracing'),
    ('Reflections', 'Ray Traced Reflections', 'ray_reflections'),
    ('Color Bleeding', 'Ray Traced Color Bleeding', 'ray_color_bleeding'),
)

_CHARACTERS = (
    'Spaz',
    'Kronk',
    'Zoe',
    'Mel',
    'Snake Shadow',
    'Bones',
    'Bernard',
    'Pascal',
)
_COLORS = (
    (1.0, 0.15, 0.15),
    (0.2, 1.0, 0.2),
    (0.1, 0.1, 1.0),
    (0.2, 1.0, 1.0),
    (0.5, 0.25, 1.0),
    (1.0, 1.0, 0.0),
    (1.0, 0.5, 0.0),
    (1.0, 0.3, 0.5),
)

#: Middle of the fighting area.
_CENTER = (0.5, 2.5, -3.5)


class BenchmarkKind(Enum):
    """The benchmarks we can run."""

    GRAPHICS = 'Graphics Benchmark'
    RAY_TRACING = 'Ray Tracing Benchmark'
    HEAVY = 'Heavy Scene Benchmark'


@dataclass
class BenchmarkPass:
    """One timed run of the scene."""

    label: str
    settings: dict[str, Any]
    warmup: float
    duration: float

    #: What babase.get_frame_timing() gave us.
    timing: dict[str, Any] | None = None

    def summary(self, base: BenchmarkPass | None = None) -> str:
        """Results as a line of text, compared to another pass if given."""
        timing = self.timing
        if timing is None:
            return f'{self.label}: no frames were drawn'
        fps = timing['frames'] / timing['seconds']
        slowest = 1000.0 / timing['slowest_ms']
        cpu = timing['cpu_ms']
        gpu = timing['gpu_ms']
        out = f'{self.label}: {fps:,.0f} fps (1% low {slowest:,.0f})'
        if gpu is None:
            return out + f', CPU {cpu:.2f} ms'
        out += f', CPU {cpu:.2f}, GPU {gpu:.2f} ms'
        if base is not None and base is not self and base.timing:
            base_gpu = base.timing['gpu_ms']
            if base_gpu is not None:
                out += f' ({gpu - base_gpu:+.2f})'
        return out


@dataclass
class BenchmarkResults:
    """A finished benchmark."""

    kind: BenchmarkKind
    passes: list[BenchmarkPass]
    description: str
    lines: list[str] = field(default_factory=list)


_g_last_results: BenchmarkResults | None = None


def get_last_results() -> BenchmarkResults | None:
    """Results of the last benchmark finished since launch."""
    return _g_last_results


def apply_settings(settings: dict[str, Any]) -> None:
    """Change settings for a benchmark, first saving the player's own."""
    cfg = babase.app.config
    saved = cfg.setdefault(SAVED_SETTINGS_KEY, {})
    for key in settings:
        # Lists, since a setting may not be in the config at all.
        saved.setdefault(key, [cfg[key]] if key in cfg else [])
    # Get the saved values to disk before changing anything.
    cfg.commit()
    cfg.update(settings)
    cfg.apply()


def restore_settings() -> None:
    """Put back settings a benchmark changed, if any."""
    cfg = babase.app.config
    saved = cfg.pop(SAVED_SETTINGS_KEY, None)
    if not isinstance(saved, dict):
        return
    for key, value in saved.items():
        if value:
            cfg[key] = value[0]
        else:
            cfg.pop(key, None)
    cfg.apply_and_commit()


def _make_passes(kind: BenchmarkKind) -> list[BenchmarkPass]:
    if kind is not BenchmarkKind.RAY_TRACING:
        return [BenchmarkPass(kind.value, {}, 3.0, 20.0)]

    info = babase.get_renderer_info()
    effects = [(name, key) for name, key, need in RAY_EFFECTS if info[need]]
    all_off: dict[str, Any] = {key: False for _name, key, _need in RAY_EFFECTS}

    # Most effects need High quality or better.
    quality = babase.app.config.resolve('Graphics Quality')
    if quality not in ('High', 'Higher'):
        all_off['Graphics Quality'] = 'High'

    passes = [BenchmarkPass('Off', all_off, 3.0, 7.0)]
    for name, key in effects:
        passes.append(BenchmarkPass(name, {**all_off, key: True}, 2.0, 7.0))
    passes.append(
        BenchmarkPass(
            'All', {**all_off, **{key: True for _n, key in effects}}, 2.0, 7.0
        )
    )
    return passes


class BenchmarkActivity(bs.Activity[bs.Player, bs.Team]):
    """The scene we time: the same fight and camera path each time."""

    def __init__(self, settings: dict):
        super().__init__(settings)
        self._pass: BenchmarkPass = settings['pass']
        self._heavy: bool = settings['heavy']
        self._status: str = settings['status']
        self._map: bs.Map | None = None
        self._status_node: bs.Node | None = None
        self._rng = random.Random(1234)
        self._spazzes: list[Spaz | None] = []
        self._boxes: list[PowerupBox | None] = []
        self._timers: list[bs.Timer] = []

    @override
    def on_transition_in(self) -> None:
        super().on_transition_in()
        DoomShroom.preload()
        self._map = DoomShroom()

        # Our own camera path has no zoom of its own; this mode's is
        # always the same, where the default one's depends on the action.
        self.globalsnode.camera_mode = 'rotate'

        self._status_node = bs.newnode(
            'text',
            attrs={
                'text': self._status,
                'position': (0, 40),
                'h_attach': 'center',
                'v_attach': 'bottom',
                'h_align': 'center',
                'scale': 0.9,
                'shadow': 1.0,
                'flatness': 1.0,
            },
        )

    @override
    def on_begin(self) -> None:
        super().on_begin()

        # Actors use the shared generator for their own variety.
        random.seed(1234)

        self._spazzes = [None] * (16 if self._heavy else 6)
        self._boxes = [None] * 4
        self._update_actors()
        self._timers = [
            bs.Timer(0.25, bs.WeakCallStrict(self._update_actors), repeat=True),
            bs.Timer(
                0.35 if self._heavy else 2.0,
                bs.WeakCallStrict(self._explode),
                repeat=True,
            ),
            bs.Timer(0.2, bs.WeakCallStrict(self._start_camera)),
            bs.Timer(self._pass.warmup, bs.WeakCallStrict(self._warmed_up)),
        ]

    def _start_camera(self) -> None:
        babase.set_camera_manual(True)
        self._update_camera()
        self._timers.append(
            bs.Timer(0.008, bs.WeakCallStrict(self._update_camera), repeat=True)
        )

    def _update_camera(self) -> None:
        # Swing from side to side, drifting closer and further.
        time = float(bs.time())
        angle = 0.6 * math.sin(time * 0.7)
        dist = 12.0 + 2.5 * math.sin(time * 0.45)
        babase.set_camera_position(
            _CENTER[0] + dist * math.sin(angle),
            _CENTER[1] + 0.5 * dist,
            _CENTER[2] + dist * math.cos(angle),
        )
        babase.set_camera_target(*_CENTER)

    def _spawn_point(
        self, index: int, count: int
    ) -> tuple[float, float, float]:
        angle = 2.0 * math.pi * index / count
        return (
            _CENTER[0] + 4.5 * math.cos(angle),
            _CENTER[1],
            _CENTER[2] + 2.5 * math.sin(angle),
        )

    def _update_actors(self) -> None:
        rng = self._rng
        count = len(self._spazzes)
        for i, spaz in enumerate(self._spazzes):
            if spaz is None or not spaz.is_alive() or not spaz.node:
                spaz = self._spazzes[i] = Spaz(
                    color=_COLORS[i % len(_COLORS)],
                    highlight=_COLORS[(i + 3) % len(_COLORS)],
                    character=_CHARACTERS[i % len(_CHARACTERS)],
                    start_invincible=False,
                    can_accept_powerups=False,
                )
                spaz.handlemessage(
                    bs.StandMessage(self._spawn_point(i, count), i * 60.0)
                )
                if self._heavy and i % 2 == 0:
                    spaz.equip_shields()

            # Nobody dies of anything but falling off.
            spaz.hitpoints = spaz.hitpoints_max = 1000000
            if spaz.shield is not None:
                spaz.shield_hitpoints = spaz.shield_hitpoints_max

            # Always draw the same number of random values so one
            # character's luck doesn't change everyone else's moves.
            wander = rng.uniform(-math.pi, math.pi)
            action = rng.random()
            dx = _CENTER[0] - spaz.node.position[0]
            dz = _CENTER[2] - spaz.node.position[2]
            if (dx / 5.0) ** 2 + (dz / 3.0) ** 2 > 1.0:
                length = math.hypot(dx, dz)
                move = (dx / length, dz / length)
            else:
                move = (math.cos(wander), math.sin(wander))
            spaz.on_move_left_right(move[0])
            spaz.on_move_up_down(-move[1])
            spaz.on_run(1.0 if action > 0.5 else 0.0)
            if action < 0.2:
                spaz.on_punch_press()
                spaz.on_punch_release()
            elif action < 0.28:
                spaz.on_jump_press()
                spaz.on_jump_release()
            elif action < 0.33:
                spaz.on_bomb_press()
                spaz.on_bomb_release()

        for i, box in enumerate(self._boxes):
            if box is None or not box.node:
                self._boxes[i] = PowerupBox(
                    position=(
                        _CENTER[0] + (-4.5, -1.5, 1.5, 4.5)[i],
                        _CENTER[1] + 1.0,
                        _CENTER[2] + (1.0, -2.5, 1.5, -1.0)[i],
                    ),
                    poweruptype=('shield', 'punch', 'health', 'ice_bombs')[i],
                    expire=False,
                ).autoretain()

    def _explode(self) -> None:
        rng = self._rng
        Blast(
            position=(
                _CENTER[0] + rng.uniform(-5.0, 5.0),
                _CENTER[1] + 0.2,
                _CENTER[2] + rng.uniform(-3.0, 3.0),
            ),
            blast_radius=2.0,
            blast_type=rng.choice(('normal', 'ice', 'sticky')),
        ).autoretain()

    def _warmed_up(self) -> None:
        # Don't count frames that are still waiting on things to load.
        ref = weakref.ref(self)

        def _loaded() -> None:
            activity = ref()
            if activity is None or activity.expired:
                return
            with activity.context:
                activity.start_timing()

        babase.add_clean_frame_callback(_loaded)

    def start_timing(self) -> None:
        """Start the part that counts."""
        babase.set_frame_timing(True)
        self._timers.append(
            bs.Timer(self._pass.duration, bs.WeakCallStrict(self._finish))
        )

    def _finish(self) -> None:
        self._pass.timing = babase.get_frame_timing()
        babase.set_frame_timing(False)
        self.end()


class BenchmarkSession(bs.Session):
    """Runs a benchmark's passes, then heads back to the main menu."""

    #: The in-game menu offers 'End Test' when this is set.
    benchmark_type = 'graphics'

    #: Which benchmark to run; set through run_benchmark().
    kind = BenchmarkKind.GRAPHICS

    def __init__(self) -> None:
        super().__init__()
        self._passes = _make_passes(self.kind)
        self._index = 0
        self._cleaned_up = False
        self._start_pass()

    def __del__(self) -> None:
        # In case we go away without being asked to end.
        self._clean_up()

    @override
    def on_player_request(self, player: bs.SessionPlayer) -> bool:
        return False

    @override
    def end(self) -> None:
        self._clean_up()
        super().end()

    @override
    def on_activity_end(self, activity: bs.Activity, results: Any) -> None:
        if self._cleaned_up:
            return
        self._index += 1
        if self._index < len(self._passes):
            self._start_pass()
            return
        self._store_results()
        self.end()

    def _start_pass(self) -> None:
        bpass = self._passes[self._index]
        status = self.kind.value
        if len(self._passes) > 1:
            status += f': {bpass.label} ({self._index + 1}/{len(self._passes)})'
        apply_settings({**RUN_SETTINGS, **bpass.settings})
        self.setactivity(
            bs.newactivity(
                BenchmarkActivity,
                {
                    'pass': bpass,
                    'heavy': self.kind is BenchmarkKind.HEAVY,
                    'status': status,
                },
            )
        )

    def _clean_up(self) -> None:
        if self._cleaned_up:
            return
        self._cleaned_up = True
        babase.set_frame_timing(False)
        babase.set_camera_manual(False)
        restore_settings()

    def _store_results(self) -> None:
        global _g_last_results  # pylint: disable=global-statement

        info = babase.get_renderer_info()
        cfg = babase.app.config
        parts = [info['backend'] or 'Unknown renderer']
        if info['device']:
            parts.append(info['device'])
        timing = self._passes[0].timing
        if timing is not None:
            width, height = timing['width'], timing['height']
            parts.append(f'{width}x{height}')
            parts.append(timing['quality'] + ' quality')
        parts.append('MSAA ' + str(cfg.resolve('MSAA')))
        if self.kind is not BenchmarkKind.RAY_TRACING and info['ray_tracing']:
            names = [n for n, key, _need in RAY_EFFECTS if cfg.resolve(key)]
            parts.append('ray tracing: ' + (', '.join(names) or 'off'))

        results = BenchmarkResults(self.kind, self._passes, ', '.join(parts))
        results.lines = [p.summary(self._passes[0]) for p in self._passes]
        _g_last_results = results
        logging.getLogger('ba.app').info(
            '%s results\n%s\n%s',
            self.kind.value,
            results.description,
            '\n'.join(results.lines),
        )


def run_benchmark(kind: BenchmarkKind) -> None:
    """Start a benchmark, leaving whatever's running now."""
    session_type = type('BenchmarkSession', (BenchmarkSession,), {'kind': kind})
    bs.new_host_session(session_type)
