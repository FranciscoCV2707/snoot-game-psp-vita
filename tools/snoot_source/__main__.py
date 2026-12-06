"""Genera los datos portatiles directamente desde Snoot Game, sin abrir artefactos de otros ports."""
import argparse
import hashlib
import importlib.metadata
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


RUNTIME_DATA_PATTERN = re.compile(
    r"(?:GAME\.BIN|FONT\.BIN|GALLERY\.BIN|NATIVE\.AUD|C\d{2,}\.VNB|T\d{2,}\.TXT|"
    r"A\d{4}\.(?:OGG|PCM)|I\d{4,}\.IMG|G\d{4,}\.IMG|GV\d{3,}\.IMG|GT\d{3,}\.IMG|"
    r"GM\d{3,}_\d{3,}\.IMG|MENU\d+E?\.IMG|GLOCK\.IMG|BOX_(?:NAME|NONE)\.IMG|"
    r"CHOICE_(?:IDLE|HOVER)\.IMG|SYSTEM_MENU\.IMG|HD_[A-Z0-9_]+\.IMG)"
)


def ps3_menu_rgba(output: Path, preview: Path, manifest: dict) -> None:
    """Conserva también las páginas de menú PS3 sin la cuantización del exportador portátil."""
    from PIL import Image
    from . import images

    for entry in manifest["files"]:
        with Image.open(preview / Path(entry["name"]).with_suffix(".png")) as image:
            blob = images.encode(image, 0, image.size)
        (output / entry["name"]).write_bytes(blob)
        entry.update(bytes=len(blob), sha256=hashlib.sha256(blob).hexdigest())
    manifest["format"] = "RGBA8888"
    (output / "PS3_MENU.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def background_sources(meta: dict) -> dict[int, str]:
    """Map generated camera stills to their single original background source."""

    def files(recipe):
        if isinstance(recipe, dict):
            if recipe.get("op") == "file" and isinstance(recipe.get("path"), str):
                yield recipe["path"]
            for value in recipe.values():
                yield from files(value)
        elif isinstance(recipe, list):
            for value in recipe:
                yield from files(value)

    sources = {}
    for image_id, entry in enumerate(meta["images"]):
        if entry is None or not any(name.startswith("camera shot ") for name in entry.get("names", [])):
            continue
        paths = set(files(entry.get("recipe")))
        if len(paths) != 1:
            continue
        path = next(iter(paths))
        if path.startswith("images/backgrounds/"):
            sources[image_id] = Path(path).stem
    return sources


def hash_source_tree(root: Path) -> dict[str, str]:
    root = root.resolve(strict=True)
    files = sorted(path for path in root.rglob("*") if path.is_file())
    if any(path.is_symlink() or not path.resolve(strict=True).is_relative_to(root) for path in files):
        raise ValueError(f"El árbol fuente contiene archivos externos o enlaces: {root}")
    return {path.relative_to(root).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest() for path in files}


DEFAULT_GAME = Path(r"E:/snoot/snootgame/game")
STAMP_VERSION = 1


def generation_code_hashes() -> dict[str, str]:
    """Código local del generador y módulos que importa desde otras carpetas."""
    root = Path(__file__).resolve().parents[2]
    paths = [*Path(__file__).resolve().parent.rglob("*.py"),
             root / "tools/assetpipe/profiles.py", root / "tools/profile/psp_menu.py"]
    return {path.relative_to(root).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in sorted(set(paths)) if "__pycache__" not in path.parts}


def generation_versions() -> dict[str, str]:
    """Versiones de Python y herramientas que afectan a los artefactos generados."""
    versions = {"python": sys.version.split()[0],
                "pillow": importlib.metadata.version("Pillow"),
                "lz4": importlib.metadata.version("lz4"),
                "numpy": importlib.metadata.version("numpy")}
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg:
        result = subprocess.run([ffmpeg, "-version"], check=True, capture_output=True, text=True,
                                encoding="utf-8")
        versions["ffmpeg"] = result.stdout.splitlines()[0]
    else:
        versions["ffmpeg"] = "missing"
    return versions


def compute_stamp(profile_fields: dict, code: dict[str, str], game: dict[str, str],
                  versions: dict[str, str] | None = None) -> str:
    """Sello estable de los tres ingredientes: perfil, código del generador y juego original."""
    payload = {"version": STAMP_VERSION, "profile": profile_fields, "code": code, "game": game,
               "versions": versions if versions is not None else generation_versions()}
    return hashlib.sha256(json.dumps(payload, sort_keys=True).encode("utf-8")).hexdigest()


def current_stamp(profile_name: str, game_dir: Path | None = None) -> str:
    """Sello esperado hoy para el perfil: para comparar con el manifest guardado."""
    from dataclasses import asdict

    from .config import PROFILES

    game = game_dir if game_dir is not None else DEFAULT_GAME
    return compute_stamp(asdict(PROFILES[profile_name]), generation_code_hashes(),
                         hash_source_tree(game), generation_versions())


def read_stamp(manifest_path: Path) -> str | None:
    """Sello guardado en el manifest, o None (sin sello = regenerar)."""
    try:
        info = json.loads(Path(manifest_path).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not isinstance(info, dict):
        return None
    stamp = info.get("stamp")
    if not isinstance(stamp, dict):
        return None
    return stamp.get("sha256")


def data_is_fresh(out_dir: Path, profile_name: str, game_dir: Path | None = None) -> bool:
    """DATA reutilizable: existe y su sello coincide con el esperado hoy (código, perfil y juego).

    Sin manifest se conserva la compatibilidad con DATA legado; un manifiesto propio debe estar completo.
    """
    out = Path(out_dir)
    if not (out / "DATA").is_dir():
        return False
    manifest = out / "manifest.json"
    if not manifest.is_file():
        return True
    try:
        info = json.loads(manifest.read_text(encoding="utf-8"))
        if not isinstance(info, dict):
            return False
        if info.get("audio_only") or not info.get("images_complete", False):
            return False
        data = out / "DATA"
        required = {"FONT.BIN", "GAME.BIN"}
        files = info.get("data_files")
        if not isinstance(files, list) or not required.issubset(files):
            return False
        if any(not isinstance(name, str) or Path(name).name != name or not (data / name).is_file()
               for name in files):
            return False
        image_count = sum(path.suffix.upper() == ".IMG" for path in data.iterdir() if path.is_file())
        audio_count = sum(bool(re.fullmatch(r"A\d{4}\.(?:OGG|PCM)", path.name))
                          for path in data.iterdir() if path.is_file())
        if info.get("image_file_count") != image_count or info.get("audio_file_count") != audio_count:
            return False
        expected = current_stamp(profile_name, game_dir)
    except (OSError, ValueError, TypeError):
        return False
    return read_stamp(manifest) == expected


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game", type=Path, default=DEFAULT_GAME)
    parser.add_argument("--out", type=Path, default=Path("build/psp-data"))
    parser.add_argument("--skip-images", action="store_true", help="reutilizar imágenes de una compilación propia anterior")
    parser.add_argument("--profile", choices=("psp", "ps2", "vita", "ps3", "ps4", "ps5"), default="psp",
                        help="perfil de imagen, texto y audio (psp, ps2, vita, ps3, ps4 o ps5)")
    parser.add_argument("--audio-only", action="store_true", help="generar solo NATIVE.AUD y sus pistas; requiere el fuente original")
    args = parser.parse_args()
    source_root = args.game.resolve(strict=True)
    source_file_hashes = hash_source_tree(source_root)
    os.environ["SNOOT_SOURCE"] = str(source_root)
    os.environ["SNOOT_BUILD"] = str(args.out.resolve() / "compiled")
    os.environ["SNOOT_PROFILE"] = args.profile
    from dataclasses import asdict

    from . import audio, font, gallery, images, tables
    from .compiler.compile import compile_all
    from .config import PROFILES
    from .vnb import Program

    work = args.out.resolve() / "compiled"
    output = args.out.resolve() / "DATA"
    output.mkdir(parents=True, exist_ok=True)
    project, _, result = compile_all(work)
    for warning in result.warnings:
        print(f"Aviso del compilador: {warning}", flush=True)
    if result.errors:
        raise RuntimeError("\n".join(result.errors))
    program = Program(work)
    meta = program.meta
    if args.audio_only:
        output = args.out.resolve() / "DATA"
        output.mkdir(parents=True, exist_ok=True)
        audio_entries = audio.build(meta, output, args.profile)
        pcm_count = sum(e["codec"] == "pcm_s16le_mono" for e in audio_entries)
        audio_manifest = {"profile": args.profile, "audio_only": True, "images_complete": False,
                          "audio_file_count": sum(
                              bool(re.fullmatch(r"A\d{4}\.(?:OGG|PCM)", path.name))
                              for path in output.iterdir() if path.is_file()),
                          "stamp": {"version": STAMP_VERSION,
                                    "sha256": compute_stamp(asdict(PROFILES[args.profile]), generation_code_hashes(),
                                                           source_file_hashes, generation_versions())}}
        (args.out / "manifest.json").write_text(json.dumps(audio_manifest, ensure_ascii=False, indent=2) + "\n",
                                                  encoding="utf-8")
        print(f"Audio {args.profile}: {len(audio_entries) - pcm_count} OGG y {pcm_count} PCM; {output}", flush=True)
        return
    bases = {chapter["index"]: chapter["text_base"] for chapter in meta["chapters"]}
    resource_map = {
        "text": {bases[i] + j: entry["id"] for i, ir in result.irs.items() for j, entry in enumerate(ir.strings)},
        "speakers": {i: entry["name"] for i, entry in enumerate(meta["speakers"])},
        "images": {i: entry["names"] for i, entry in enumerate(meta["images"]) if entry is not None},
        "background_sources": background_sources(meta),
        "tracks": {i: entry["path"] for i, entry in enumerate(meta["audio"])},
        "tags": meta["tags"],
    }
    (work / "snoot-map.json").write_text(json.dumps(resource_map, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"Fuente: {args.game}; {len(program.chapters)} unidades; español; lewd=True", flush=True)
    font.main()
    game_bin = tables.build_game_bin(meta, program.story_index, 0)
    game_bin += tables.dev_chapter_table(program, meta) + tables.ui_table(program, meta)
    (output / "GAME.BIN").write_bytes(game_bin)
    shutil.copy2(work / "FONT.BIN", output / "FONT.BIN")
    raw = (work / "TEXT_ES.BIN").read_bytes()
    for chapter in meta["chapters"]:
        i = chapter["index"]
        source = "STORY.VNB" if chapter["name"] == "STORY" else f"C{i:02d}.VNB"
        shutil.copy2(work / "SCRIPT" / source, output / f"C{i:02d}.VNB")
        (output / f"T{i:02d}.TXT").write_bytes(tables.text_block(raw, i))
    if not args.skip_images:
        converted = images.build(meta, output, project.images)
        # DATA is incremental so builds can reuse expensive assets, but old
        # numbered images must not leak into a package after the source shrinks.
        expected_images = {f"I{entry['id']:04d}.IMG" for entry in converted}
        for path in output.glob("I[0-9][0-9][0-9][0-9].IMG"):
            if path.name not in expected_images:
                path.unlink()
        (work / "images.json").write_text(json.dumps(converted, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"Imágenes desde el fuente: {len(converted)}", flush=True)
    else:
        missing = [i for i, entry in enumerate(meta["images"])
                   if entry is not None and not (output / f"I{i:04d}.IMG").is_file()]
        if missing:
            raise FileNotFoundError(f"Faltan {len(missing)} imágenes: ejecutar sin --skip-images")
    # Ni ps4 ni ps5 generan el menú portátil (ps4 usa el nativo 16:9; en PC vale el de texto).
    if args.profile in {"psp", "ps2", "vita", "ps3"}:
        from tools.profile.psp_menu import build as build_menu

        menu_manifest = build_menu(args.game, output, args.out / "menu-preview", args.profile)
        if args.profile == "ps3":
            ps3_menu_rgba(output, args.out / "menu-preview", menu_manifest)
    gallery.build(meta, output, project.images, reuse=args.skip_images)
    for name, asset in (("BOX_NAME", "textbox_long.png"), ("BOX_NONE", "textbox_no_hitch.png")):
        images.convert((0, {"recipe": {"op": "file", "path": f"gui/{asset}"}, "names": [name]}, str(work)))
        shutil.move(str(work / "I0000.IMG"), str(output / f"{name}.IMG"))
    for name, asset in (("CHOICE_IDLE", "choice_idle_background.png"),
                        ("CHOICE_HOVER", "choice_hover_background.png")):
        images.convert((0, {"recipe": {"op": "file", "path": f"gui/button/{asset}"}, "names": [name]}, str(work)))
        shutil.move(str(work / "I0000.IMG"), str(output / f"{name}.IMG"))
    if args.profile != "ps2":
        images.convert((0, {"recipe": {"op": "file", "path": "gui/game_menu.png"}, "names": ["SYSTEM_MENU"]}, str(work)))
        shutil.move(str(work / "I0000.IMG"), str(output / "SYSTEM_MENU.IMG"))
    # Arte original para los menús HD (título/opciones/guardar, T-890/T-915): solo los
    # perfiles de alta resolución lo usan; PSP/Vita/PS2 no cambian.
    if args.profile in ("ps3", "ps4", "ps5"):
        for name, asset in (
                ("HD_TITLE_BG", "gui/main_menu.png"),
                ("HD_TITLE_VEIL", "gui/overlay/main_menu.png"),
                ("HD_TITLE_BTN", "gui/button/menubuttons/template_idle.png"),
                ("HD_TITLE_BTN_E", "gui/button/menubuttons/template_idle_epilogue.png"),
                ("HD_EPILOGUE_BG", "images/cgs/big ending.webp"),
                ("HD_LOGO", "gui/snootgame.png"),
                ("HD_GAME_VEIL", "gui/overlay/game_menu.png"),
                ("HD_CHECK", "gui/button/check_foreground.png"),
                ("HD_CHECK_SEL", "gui/button/check_selected_foreground.png"),
                ("HD_SLIDER_BAR", "gui/slider/horizontal_idle_bar.png"),
                ("HD_SLIDER_THUMB", "gui/slider/horizontal_idle_thumb.png"),
                ("HD_SLIDER_BAR_HOVER", "gui/slider/horizontal_hover_bar.png"),
                ("HD_SLIDER_THUMB_HOVER", "gui/slider/horizontal_hover_thumb.png"),
                ("HD_SLOT_IDLE", "gui/button/slot_idle_background.png"),
                ("HD_SLOT_HOVER", "gui/button/slot_hover_background.png"),
                ("HD_SKIP", "gui/skip.png"),
                ("HD_CONFIRM_VEIL", "gui/overlay/confirm.png")):
            images.convert((0, {"recipe": {"op": "file", "path": asset}, "names": [name]}, str(work)))
            shutil.move(str(work / "I0000.IMG"), str(output / f"{name}.IMG"))
        # Botones de capítulos extra (T-969, extra_chapters_menu.rpy:32-34):
        # plantilla del título con zoom 0.9 (460x116 a 1080p, 307x77 a 720p).
        for name, asset in (("HD_EXTRA_BTN", "gui/button/menubuttons/template_idle.png"),
                            ("HD_EXTRA_BTN_E", "gui/button/menubuttons/template_idle_epilogue.png")):
            recipe = {"op": "effect", "effect": "im.FactorScale", "args": [0.9, 0.9],
                      "src": {"op": "file", "path": asset}}
            images.convert((0, {"recipe": recipe, "names": [name]}, str(work)))
            shutil.move(str(work / "I0000.IMG"), str(output / f"{name}.IMG"))
    audio_entries = audio.build(meta, output, args.profile)
    pcm_count = sum(e["codec"] == "pcm_s16le_mono" for e in audio_entries)
    print(f"Audio fuente: {len(audio_entries) - pcm_count} OGG y {pcm_count} efectos/UI PCM mono", flush=True)
    sources = {str(p.relative_to(args.game)): hashlib.sha256(p.read_bytes()).hexdigest()
               for p in sorted(args.game.rglob("*.rpy"))}
    manifest = {"source": str(args.game.resolve()), "language": "es", "lewd": True, "profile": args.profile,
                "scripts_sha256": sources, "chapters": len(program.chapters),
                "images": sum(e is not None for e in meta["images"]), "audio": len(audio_entries),
                "audio_pending": False, "source_file_count": len(source_file_hashes),
                "source_files_sha256": source_file_hashes,
                "images_complete": not args.skip_images,
                "data_files": sorted(path.name for path in output.iterdir() if path.is_file()),
                "runtime_files": sorted(path.name for path in output.iterdir()
                                         if path.is_file() and RUNTIME_DATA_PATTERN.fullmatch(path.name)),
                "image_file_count": sum(path.suffix.upper() == ".IMG" for path in output.iterdir() if path.is_file()),
                "audio_file_count": sum(bool(re.fullmatch(r"A\d{4}\.(?:OGG|PCM)", path.name))
                                         for path in output.iterdir() if path.is_file()),
                "stamp": {"version": STAMP_VERSION,
                          "sha256": compute_stamp(asdict(PROFILES[args.profile]), generation_code_hashes(),
                                                 source_file_hashes, generation_versions())}}
    (args.out / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Datos {args.profile.upper()}: {output}", flush=True)


if __name__ == "__main__":
    main()
