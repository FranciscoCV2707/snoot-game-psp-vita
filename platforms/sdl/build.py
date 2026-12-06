"""Compila Snoot para SDL2 con el toolchain MSYS2 ucrt64."""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MSYS = Path(r"C:\msys64\ucrt64\bin")


def profile_view(profile: str) -> tuple[int, int]:
    """La vista logica de la consola, sacada de la unica tabla de perfiles que hay en este repo."""
    import sys

    if str(ROOT) not in sys.path:
        sys.path.insert(0, str(ROOT))
    from tools.assetpipe.profiles import PROFILES

    if profile not in PROFILES:
        raise SystemExit(f"perfil desconocido: {profile} (hay {', '.join(sorted(PROFILES))})")
    return PROFILES[profile].get("image_size", (320, 180))


def view_flags(profile: str | None) -> list[str]:
    """La vista logica de la consola (engine/platform/video.h) segun el perfil de `tools/assetpipe`.

    Sin perfil quedan los numeros de PS1, que son los que producen el disco de v1.0. La vista de una consola
    nativa ocupa la pantalla entera: no hay letterbox que escalar.
    """
    if not profile:
        return []
    w, h = profile_view(profile)
    return [f"-DSCREEN_W={w}", f"-DSCREEN_H={h}", "-DVIEW_Y=0", f"-DVIEW_H={h}"]


def presentation_flags(profile: str | None) -> list[str]:
    """El rectangulo de presentacion del backend SDL (`sdl_target.h`, usado cuando MANUAL_SCALE = 1).

    Los valores de PS1 (una ventana 4:3 centrada) dejan el render de un perfil nativo aplastado: en PSP
    SCREEN_W=480 dentro de VIEW_W=360 escala 0,75x. Con perfil, la vista ocupa la pantalla completa y el
    escalado pasa a ser identidad.
    """
    if not profile:
        return []
    w, h = profile_view(profile)
    return ["-DSDL_TARGET_VIEW_X=0", "-DSDL_TARGET_VIEW_Y=0", f"-DSDL_TARGET_VIEW_W={w}", f"-DSDL_TARGET_VIEW_H={h}"]


# Perfil HD de PC -> macro que elige su bloque en sdl_target.h. Los numeros viven solo en el header.
PROFILE_TARGET_MACRO = {"ps3": "__PSL1GHT__", "ps4": "__ORBIS__", "ps5": "__PROSPERO__"}


def profile_cache_flags(profile: str | None) -> list[str]:
    """Los limites de cache del eboot para PC con perfil HD (T-1021).

    Sin perfil el PC no cambia (512 entradas, sin cota de bytes, como en main). Con ps3/ps4/ps5 se define lo
    mismo que la consola: RES_CACHE/RES_BYTES/RES_SOFT_BYTES salen del bloque `__PSL1GHT__`/`__ORBIS__`/
    `__PROSPERO__` de `sdl_target.h` (que los guarda con #ifndef, asi el -D de aqui gana). Asi el laboratorio
    reproduce la memoria de la consola en vez de medir con 750 MiB libres.
    """
    if profile not in PROFILE_TARGET_MACRO:
        return []
    text = (Path(__file__).resolve().parent / "sdl_target.h").read_text(encoding="utf-8")
    macro = PROFILE_TARGET_MACRO[profile]
    branch = re.compile(rf"^[ \t]*#[ \t]*elif\s+defined\s*\(\s*{re.escape(macro)}\s*\)", re.MULTILINE)
    lines = text.splitlines()
    start = next((index for index, line in enumerate(lines) if branch.match(line)), None)
    if start is None:
        raise SystemExit(f"bloque {macro} no encontrado en sdl_target.h")
    expected = {
        "ps3": ("SDL_TARGET_RES_CACHE", "SDL_TARGET_RES_BYTES", "SDL_TARGET_RES_SOFT_BYTES"),
        "ps4": ("SDL_TARGET_RES_CACHE", "SDL_TARGET_RES_BYTES"),
        "ps5": ("SDL_TARGET_RES_CACHE", "SDL_TARGET_RES_BYTES"),
    }[profile]
    define = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(SDL_TARGET_RES_CACHE|SDL_TARGET_RES_BYTES|SDL_TARGET_RES_SOFT_BYTES)"
                        r"[ \t]+(.+?)[ \t]*$", re.MULTILINE)
    block_lines = []
    depth = 0
    directive = re.compile(r"^[ \t]*#[ \t]*(if|ifdef|ifndef|elif|else|endif)\b")
    for line in lines[start + 1:]:
        match = directive.match(line)
        if match:
            kind = match.group(1)
            if kind in ("if", "ifdef", "ifndef"):
                depth += 1
            elif kind == "endif":
                if depth == 0:
                    break
                depth -= 1
            elif depth == 0:
                break
        block_lines.append(line)
    found = {}
    for name, raw in define.findall("\n".join(block_lines)):
        value = re.sub(r"/\*.*?\*/|//.*$", "", raw).strip()
        if not value:
            raise SystemExit(f"{name} sin valor en el bloque {macro} de sdl_target.h")
        found[name] = "".join(value.split())
    missing = [name for name in expected if name not in found]
    if missing:
        raise SystemExit(f"faltan limites de cache en el bloque {macro} de sdl_target.h: {', '.join(missing)}")
    return [f"-D{name}={found[name]}" for name in expected]


def flags_changed(out_dir: Path, flags: list[str]) -> bool:
    """True si las flags de compilacion son distintas a las del ultimo build de esta carpeta.

    `make` no compara CFLAGS para decidir que recompilar: cambiar de perfil sin limpiar deja los objetos con la
    vista del perfil anterior, que es exactamente el caso en que alguien jura que `--profile` no hizo nada. Los
    builds de consola (psp, vita) limpian su `obj/` cuando esto devuelve True.
    """
    marker = out_dir / ".flags"
    key = " ".join(sorted(flags)) + "\n"
    previous = marker.read_text(encoding="utf-8") if marker.exists() else ""
    if previous == key:
        return False
    out_dir.mkdir(parents=True, exist_ok=True)
    marker.write_text(key, encoding="utf-8")
    return True


def build(trace: bool = False, profile: str | None = None, defines=()) -> Path:
    if profile == "psp":
        import sys

        if str(ROOT) not in sys.path:
            sys.path.insert(0, str(ROOT))
        from tools.profile.psp_menu import build as build_menu

        build_menu(Path(os.environ.get("SNOOT_SOURCE", "E:/snoot/snootgame/game")),
                   ROOT / "build/psp-data/DATA", ROOT / "build/psp-menu-preview")
    out = ROOT / "build" / "pc"
    out.mkdir(parents=True, exist_ok=True)
    generated = out / "generated"
    generated.mkdir(exist_ok=True)
    (generated / "game_config.h").write_text(
        '#pragma once\n#define VN_SEEN_BYTES 2048\n#define VN_SAVE_TITLE "SNOOT GAME"\n'
        '#define VN_SAVE_PREFIX "BASLUS-99999SNOOT"\n#define VN_SAVE_MAGIC "SNS1"\n',
        encoding="utf-8",
        newline="\n",
    )
    env = os.environ.copy()
    env["PATH"] = str(MSYS) + os.pathsep + r"C:\msys64\usr\bin" + os.pathsep + env.get("PATH", "")
    config = subprocess.run([r"C:\msys64\usr\bin\bash.exe", str(MSYS / "sdl2-config"), "--cflags", "--libs"],
                            check=True, capture_output=True, text=True, encoding="utf-8", env=env)
    flags = [flag for flag in config.stdout.split() if flag != "-mwindows"]
    sources = []
    for folder in ("engine/core", "engine/app", "engine/modules", "games/snoot", "platforms/sdl"):
        sources.extend(sorted((ROOT / folder).glob("*.c")))
    # Los menus HD viven en games/snoot/hd/ y solo entran en los builds HD (T-973): el PC sin perfil compila
    # lo mismo que main, sin ese codigo.
    hd = profile in ("ps3", "ps4", "ps5")
    if hd:
        sources.extend(sorted((ROOT / "games/snoot/hd").glob("*.c")))
    command = [str(MSYS / "gcc.exe"), "-std=c99", "-Wall", "-Wextra", "-Wno-unused-parameter", "-pedantic", "-O2"]
    command.extend(f"-I{ROOT / path}" for path in (
        "engine/core", "engine/platform", "engine/app", "engine/modules", "games/snoot",
        "platforms/sdl", "build/pc/generated",
    ))
    if hd:
        command.append(f"-I{ROOT / 'games/snoot/hd'}")
    if trace:
        command.append("-DVN_TRACE")
    command.extend(view_flags(profile))
    command.extend(presentation_flags(profile))
    command.extend(profile_cache_flags(profile))
    if profile == "psp":
        command.extend(["-DVN_PSP_NATIVE_MENU", "-DVN_NATIVE_AUDIO"])
    elif profile == "vita":
        command.extend(["-DVN_VITA_NATIVE_MENU", "-DVN_NATIVE_AUDIO"])
    elif profile == "ps3":
        # Los mismos flags que el eboot (platforms/ps3/Makefile:34-40). El PCM stereo no va aqui: en PS3 lo pone
        # SDL_TARGET_HD_PORT (sdl_target.h:423), que en PC sale solo de SDL_TARGET_VIEW_W >= 1280.
        command.extend(["-DVN_VITA_NATIVE_MENU", "-DVN_NATIVE_AUDIO", "-DVN_FONT_VARIANTS"])
    elif profile in ("ps4", "ps5"):
        # Mismos flags que el eboot/ELF de la consola (platforms/ps4|ps5/Makefile): menu nativo
        # con variantes de fuente y audio nativo; el ctl prueba asi lo que corre en la consola.
        command.extend(["-DVN_VITA_NATIVE_MENU", "-DVN_FONT_VARIANTS",
                        "-DVN_NATIVE_AUDIO", "-DSDL_TARGET_PCM_STEREO=1"])
    command.extend(f"-D{d}" for d in defines)
    command.extend(str(source) for source in sources)
    command.extend(flags)
    if profile in ("psp", "vita", "ps3", "ps4", "ps5"):
        command.extend(["-lvorbisfile", "-lvorbis", "-logg"])
        for library in ("libvorbisfile-3.dll", "libvorbis-0.dll", "libogg-0.dll"):
            shutil.copy2(MSYS / library, out / library)
    target = out / "snoot.exe"
    command.extend(["-o", str(target)])
    subprocess.run(command, cwd=ROOT, env=env, check=True)
    shutil.copy2(MSYS / "SDL2.dll", out / "SDL2.dll")
    return target


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--trace", action="store_true")
    parser.add_argument("--profile", help="vista de la consola a la que se apunta (vacio = la de PS1, la de siempre)")
    parser.add_argument("--define", action="append", default=[], metavar="K=V",
                        help="-D extra; sirve para medir un limite del backend sin tocar el codigo")
    args = parser.parse_args()
    print(build(args.trace, args.profile, args.define))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
