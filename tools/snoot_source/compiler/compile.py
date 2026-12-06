"""Compilador del fuente Ren'Py al bytecode portátil del perfil PSP.
"""
import json

from tools.snoot_source.config import PROFILE
from tools.snoot_source.compiler import assemble
from tools.snoot_source.compiler.atl import CURVE_LINEAR, build_anim_table, encode_keys, image_size
from tools.snoot_source.compiler.lower import ChapterIR, CompileError, Inst, Lowerer, Registry
from tools.snoot_source.compiler.opcodes import OP_CODE, Z_KEEP
from tools.snoot_source.compiler.project import GAME, Project

from tools.snoot_source.config import DATA as OUT
# El perfil PSP se fija en config.py.



class Result:
    def __init__(self):
        self.irs = {}
        self.story = None
        self.warnings = []
        self.errors = []


def lower_all(project, registry):
    result = Result()
    snapshot, group = None, None
    for name, chapter in project.lowering_order():
        if name != group:
            if group == "base":
                snapshot = dict(registry.last_key)
            registry.last_key = dict(snapshot) if (name.startswith("route") and snapshot is not None) else {}
            registry.music, registry.music_cur = {}, None
            group = name
        try:
            ir = Lowerer(project, registry, chapter).run()
            result.irs[chapter.index] = ir
            result.warnings.extend(ir.warnings)
        except CompileError as exc:
            result.errors.append(str(exc))
    return result


def register_gallery(project, registry):
    """Registra las imagenes de la galeria (aunque la historia no las muestre) y devuelve sus entradas."""
    data = json.loads((GAME / "src" / "gallery_dataset.json").read_text(encoding="utf-8-sig"))
    entries = []
    for tab in data["tabs"]:
        for item in tab.get("items", []):
            key = project.images.resolve(item["image"].split())
            entry = {"tab": tab["tab_name"], "name": item["name"], "image": item["image"], "id": None}
            if key is not None:
                entry["id"] = registry.image_id(key)[0]
                spec = project.images.animation_of(key)
                if spec and spec.get("patch"):     # video: la galeria necesita los parches y sus tiempos
                    entry["movie"] = {"path": spec["path"],
                                      "patches": [registry.image_id(k)[0] for k in spec["frames"]],
                                      "times": spec["times"]}
            entries.append(entry)
    # pestana "Animations" (se agrega por codigo en src/cg_gallery.rpy): el video fang tail con su miniatura
    movie_key = ("fang_tail_movie",)
    if movie_key in project.images.recipes:
        spec = project.images.animation_of(movie_key)
        project.images.recipes[("ui", "tail_thumb")] = {"op": "file", "path": "images/animations/fang tail thumbnail.webp"}
        entries.append({"tab": "Animations", "name": "fang_tail_movie", "image": "fang_tail_movie",
                        "id": registry.image_id(movie_key)[0], "thumb": registry.image_id(("ui", "tail_thumb"))[0],
                        "movie": {"path": spec["path"], "patches": [registry.image_id(k)[0] for k in spec["frames"]],
                                  "times": spec["times"]}})
    return entries


def register_ui(project, registry):
    """Imagenes de la interfaz propia: logo del titulo y candado de los capitulos extra (D4/D5)."""
    project.images.recipes[("ui", "logo")] = {"op": "file", "path": "gui/snootgame.png"}
    project.images.recipes[("ui", "lock")] = {"op": "generated", "name": "lock"}
    for key in (("ui", "logo"), ("ui", "lock")):
        registry.image_id(key)
    registry.audio_id("audio/ui/uiClick.wav")
    registry.audio_id("audio/ui/uiBack.wav")


def story_insts(project, registry):
    """STORY.VNB: valores iniciales, capitulos base, eleccion de ruta y cadena de la ruta (de src/storyline.rpy)."""
    insts = []
    story_anims = []  # tabla ANIM propia de STORY (pan del fondo e intro con zoom de los creditos HD)
    # Solo perfiles HD (T-1082): psp/vita/ps2 compilan exactamente la secuencia de antes.
    hd = PROFILE.name in ("ps3", "ps4", "ps5")

    def emit(_name, **args):
        insts.append(Inst(_name, args, 0, "STORY"))

    def label(name):
        emit("LABEL", name=name)

    def call(label_name):
        emit("LOAD_CHAPTER", chapter=project.label_chapter[label_name], entry=label_name, mode=0)

    var = registry.var
    for name, value in (("anonscore", 0), ("fangscore", 0), ("wingStory", 0), ("ending_route_number", 0)):
        emit("SET_VAR", var=var(name), value=value)
    for chapter in project.base_chapters:
        call(chapter)

    def cmp(name, op, value):
        emit("PUSH_VAR", var=var(name))
        emit("PUSH_CONST", value=value)
        emit("OP", op=OP_CODE[op])

    def route(num, lbl_next):
        emit("SET_VAR", var=var("ending_route_number"), value=num)
        emit("JUMP", target="story.dispatch")

    # El capitulo 11 ya llamo a setup_ending() (get_ending) y dejo la ruta en ending_route_number.
    label("story.dispatch")
    for num in sorted(project.ending_routes):
        cmp("ending_route_number", "==", num)
        emit("JUMP_IF_FALSE", target=f"story.skip{num}")
        for chapter in project.ending_routes[num]:
            call(chapter)
        if num != 1:
            emit("JUMP", target="story.credits")
        else:
            emit("END")   # el final Shooter cierra el juego (renpy.quit)
        label(f"story.skip{num}")
    emit("HALT")

    # label lending de src/credits.rpy: musica, creditos (los dibuja el motor) y la imagen final de las rutas 3 y 4.
    # En HD ademas: fondo con paneo, intro de ruta 4, bocetos y musica final como el original (T-1082).
    def image(name):
        return registry.image_id(project.images.resolve(name.split()))[0]

    def track(path):
        return registry.audio_id(path)

    def story_anim(keys):
        anim = (0, tuple(encode_keys(keys)), ())
        if anim in story_anims:
            return story_anims.index(anim) + 1
        story_anims.append(anim)
        return len(story_anims)

    def bg_pan_anim(key, x0, y0, x1, y1, seconds):
        """Pan del fondo como `scene X at Pan(...)` (atl.compile_pan): esquina de la vista en 1920x1080."""
        w, h = image_size(project, key)

        def frac(px, py):
            return {"x": px / (w - 1920.0) if w > 1920.0 else 0.0,
                    "y": py / (h - 1080.0) if h > 1080.0 else 0.0, "alpha": 1.0, "zoom": 1.0,
                    "xzoom": 1.0, "rotate": 0.0, "r": 1.0, "g": 1.0, "b": 1.0, "clip": 1.0}

        return story_anim([(0.0, frac(x0, y0), CURVE_LINEAR), (seconds, frac(x1, y1), CURVE_LINEAR)])

    def zoom_anim(seconds, target):
        """Zoom lineal centrado para la intro de ruta 4 (`linear 6 zoom 1.2`, credits.rpy:299)."""
        base = {"x": 0.5, "y": 0.5, "alpha": 1.0, "xzoom": 1.0, "rotate": 0.0,
                "r": 1.0, "g": 1.0, "b": 1.0, "clip": 1.0}
        return story_anim([(0.0, dict(base, zoom=1.0), CURVE_LINEAR),
                           (seconds, dict(base, zoom=target), CURVE_LINEAR)])

    art_tag = registry.tag("creditsart") if hd else 0

    def show_art(name, pos_name, anim=0):
        emit("SHOW", tag=art_tag, image=image(name), pos=project.positions[pos_name],
             z=Z_KEEP, flags=0, anim=anim)

    label("story.credits")
    cmp("ending_route_number", "==", 4)
    emit("JUMP_IF_FALSE", target="story.credits.other")
    if hd:
        # Intro de ruta 4 (credits.rpy:293-310): logo con zoom 6 s y pausas; la musica del 14D sigue sonando.
        show_art("snootgame_big", "truecenter", anim=zoom_anim(6.0, 1.2))
        emit("TRANSITION", type=1, a=30, b=0, c=0)
        emit("PAUSE", frames=30, flags=1)
        emit("PAUSE", frames=105, flags=1)
        emit("PAUSE", frames=120, flags=1)
        emit("HIDE", tag=art_tag)
        emit("TRANSITION", type=1, a=30, b=0, c=0)
    else:
        emit("MUSIC_QUEUE", track=track("audio/OST/amberlight brillance live end.ogg"))
    emit("JUMP", target="story.credits.roll")
    label("story.credits.other")
    emit("MUSIC_PLAY", track=track("audio/OST/Dino Destiny Reader.ogg"), fade=0, flags=0)
    label("story.credits.roll")
    if hd:
        # Fondo con paneo de 78 s como el original (credits.rpy:325, Pan((0,-1080),(0,8100),78)).
        base_key = project.images.resolve("credits_base".split())
        emit("SCENE", image=image("credits_base"),
             anim=bg_pan_anim(base_key, 0.0, -1080.0, 0.0, 8100.0, 78.0))
    emit("SPECIAL", id=2)
    if hd:
        # live-end al final como en credits.rpy:331 (antes iba en cola al inicio y nunca sonaba).
        cmp("ending_route_number", "==", 4)
        emit("JUMP_IF_FALSE", target="story.credits.sketch")
        emit("MUSIC_QUEUE", track=track("audio/OST/amberlight brillance live end.ogg"))
        label("story.credits.sketch")
        # Bocetos al pie como el original (credits.rpy:249-255): una vista estatica tras el roll.
        cmp("ending_route_number", "==", 2)
        emit("JUMP_IF_FALSE", target="story.credits.sk3")
        show_art("b_sketch", "center")
        emit("JUMP", target="story.credits.skdone")
        label("story.credits.sk3")
        cmp("ending_route_number", "==", 3)
        emit("JUMP_IF_FALSE", target="story.credits.sk4")
        show_art("c_sketch", "center")
        emit("JUMP", target="story.credits.skdone")
        label("story.credits.sk4")
        show_art("d_sketch", "center")
        label("story.credits.skdone")
        emit("PAUSE", frames=180, flags=1)
        emit("HIDE", tag=art_tag)
    else:
        emit("MUSIC_STOP", fade=50)
    emit("SCENE", image=image("black"), anim=0)
    emit("TRANSITION", type=1, a=180, b=0, c=0)
    emit("PAUSE", frames=120, flags=1)
    for num, name in ((3, "c10"), (4, "golden ending")):
        cmp("ending_route_number", "==", num)
        emit("JUMP_IF_FALSE", target=f"story.credits.n{num}")
        emit("SCENE", image=image(name), anim=0)
        emit("TRANSITION", type=1, a=90, b=0, c=0)
        emit("PAUSE", frames=1200, flags=1)
        emit("SCENE", image=image("black"), anim=0)
        emit("TRANSITION", type=1, a=120, b=0, c=0)
        emit("PAUSE", frames=60, flags=1)
        label(f"story.credits.n{num}")
    if hd:
        emit("MUSIC_STOP", fade=50)
    emit("END")
    return insts, story_anims


FONT_PATH = GAME / "gui" / "fonts" / "FallingSky.otf"
TEXT_WIDTH = PROFILE.text_width    # píxeles útiles de la caja PSP
TEXT_LINES = 3
CHOICE_WIDTH = PROFILE.choice_width
CHOICE_LINES = 3


def paginate_strings(result):
    """Parte cada cadena en lineas y paginas segun D6. Devuelve estadisticas."""
    from tools.snoot_source.compiler import textfmt
    measure = textfmt.make_measure(FONT_PATH, PROFILE.text_size)
    stats = {"strings": 0, "multipage": 0, "pages": 0, "choice_overflow": 0}
    for ir in result.irs.values():
        for s in ir.strings:
            lines = CHOICE_LINES if s.get("choice") else TEXT_LINES
            width = CHOICE_WIDTH if s.get("choice") else TEXT_WIDTH
            s["text"], pages = textfmt.paginate(s["text"], measure, width, lines)
            stats["strings"] += 1
            stats["pages"] += pages
            if pages > 1:
                stats["multipage"] += 1
                if s.get("choice"):
                    stats["choice_overflow"] += 1
    return stats


def compile_all(out=OUT):
    out.mkdir(parents=True, exist_ok=True)
    project = Project()
    registry = Registry(project)
    result = lower_all(project, registry)
    if result.errors:
        return project, registry, result
    result.text_stats = paginate_strings(result)
    gallery = register_gallery(project, registry)
    register_ui(project, registry)
    story, story_anims = story_insts(project, registry)

    # --- primera pasada: offsets de etiquetas de cada capitulo
    units = [(ch.index, ch.name, result.irs[ch.index].insts) for ch in project.chapters]
    story_index = len(project.chapters)
    units.append((story_index, "STORY", story))
    story_ir = ChapterIR(None)
    story_ir.insts = story
    story_ir.anims = story_anims
    result.irs[story_index] = story_ir
    layouts = {idx: assemble.layout(insts) for idx, _, insts in units}

    def entry_resolver(chapter, label):
        return layouts[chapter][0][label]

    # --- ids de etiquetas y segunda pasada
    label_ids, bases, text_chapters, files = {}, {}, [], {}
    base = 0
    for idx, name, insts in units:
        offsets, size = layouts[idx]
        code = assemble.encode(insts, offsets, entry_resolver, name)
        exported = sorted((n, o) for n, o in offsets.items() if not n.startswith(".") and not n.startswith("story."))
        table = []
        for n, o in exported:
            table.append((label_ids.setdefault(n, len(label_ids)), o))
        strings = [s["text"] for s in result.irs[idx].strings] if idx in result.irs else []
        anims = result.irs[idx].anims if idx in result.irs else []
        bases[idx] = base
        blob = assemble.build_vnb(idx, code, table, base, len(strings), build_anim_table(anims) if anims else b"", len(anims))
        base += len(strings)
        files[f"C{idx:02d}.VNB" if idx != story_index else "STORY.VNB"] = blob
        text_chapters.append((idx, strings))

    (out / "SCRIPT").mkdir(exist_ok=True)
    for fname, blob in files.items():
        (out / "SCRIPT" / fname).write_bytes(blob)
    (out / "TEXT_ES.BIN").write_bytes(assemble.build_text_table(text_chapters))

    ending_names = {"e1of4": 1, "e2of4": 2, "e3of4": 3, "e4of4": 4}
    gallery_ids = {e["id"]: i for i, e in enumerate(g for g in gallery if g["id"] is not None)}
    movies = {g["id"]: g["movie"] for g in gallery if g.get("movie")}
    images = []
    for i, img in enumerate(registry.images):
        if img is None:
            images.append(None)
            continue
        entry = dict(img)
        entry["gallery"] = gallery_ids.get(i)
        entry["visible"] = registry.visible.get(i)
        entry["movie"] = movies.get(i)
        entry["ending"] = next((v for nm in img["names"] for k, v in ending_names.items() if nm == k), None)
        images.append(entry)
    entries = {n: {"chapter": project.label_chapter[n], "offset": layouts[project.label_chapter[n]][0][n]}
               for n in project.label_chapter if n.startswith("chapter_")}
    meta = {
        "chapters": [{"index": ch.index, "name": ch.name, "text_base": bases[ch.index],
                      "text_count": len(result.irs[ch.index].strings), "code_size": layouts[ch.index][1]} for ch in project.chapters]
                    + [{"index": story_index, "name": "STORY", "text_base": bases[story_index], "text_count": 0, "code_size": layouts[story_index][1]}],
        "entries": entries,
        "labels": {str(v): k for k, v in label_ids.items()},
        "speakers": project.speaker_info,
        "positions": project.position_info,
        "tags": {str(v): k for k, v in registry.tag_ids.items()},
        "vars": registry.vars,
        "audio": registry.audio,
        "images": images,
        "gallery": gallery,
        "extra_chapters": project.extra_chapters,
        "base_chapters": project.base_chapters,
        "ending_routes": project.ending_routes,
        "text_total": base,
    }
    (out / "meta.json").write_text(json.dumps(meta, ensure_ascii=False, indent=1), encoding="utf-8")
    return project, registry, result
