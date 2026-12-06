"""Perfiles del compilador directo de recursos Ren'Py de Snoot Game."""
from dataclasses import dataclass, replace
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GAME = Path(os.environ.get("SNOOT_SOURCE", r"E:/snoot/snootgame/game")).resolve()
DATA = Path(os.environ.get("SNOOT_BUILD", str(ROOT / "build/source-psp"))).resolve()
if DATA == GAME or DATA.is_relative_to(GAME):
    raise ValueError("La salida del port no puede estar dentro del juego original")


@dataclass(frozen=True)
class SourceProfile:
    name: str = "psp"
    view: tuple[int, int] = (480, 272)
    text_size: int = 14
    text_width: int = 365
    choice_width: int = 444
    textscroll_scale: float = 1.0
    true_color: bool = False


PROFILES = {
    "psp": SourceProfile(),
    "ps2": SourceProfile(name="ps2", view=(640, 360), text_size=18, text_width=488,
                         choice_width=592, textscroll_scale=4 / 3),
    "vita": SourceProfile(name="vita", view=(960, 544), text_size=21, text_width=730,
                          choice_width=888, textscroll_scale=1.0),
    "ps3": SourceProfile(name="ps3", view=(1280, 720), text_size=28, text_width=973,
                         choice_width=590, textscroll_scale=1.0, true_color=True),  # (1185 - 150 - 150) * 2/3: gui.rpy:244-247
    "ps4": SourceProfile(name="ps4", view=(1920, 1080), text_size=42, text_width=1460,
                         choice_width=885, textscroll_scale=1.0, true_color=True),  # gui.rpy:97,172,244-247
}
# PS5 rinde a 1920x1080 como PS4 (la consola escala la salida): mismos valores, otro nombre.
PROFILES["ps5"] = replace(PROFILES["ps4"], name="ps5")
PROFILE_NAME = os.environ.get("SNOOT_PROFILE", "psp").strip().lower() or "psp"
try:
    PROFILE = PROFILES[PROFILE_NAME]
except KeyError as exc:
    raise ValueError(f"perfil fuente no soportado: {PROFILE_NAME}") from exc
