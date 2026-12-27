#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Export a portable runner_config.json from an unpacked Artemis PC game tree.

Standalone script (Python standard library only).  Extracts resolution, entry
script, fonts, character offsets, path mappings and BGM metadata from the
game's own `system.ini` and `system/table/list_windows.tbl`.

Usage:
    python tools/export_config.py --root <unpacked_game_dir> --out runner_config.json
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

PROJECT_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ROOT = PROJECT_ROOT / "build_temp" / "pc_unpacked"
DEFAULT_OUT = PROJECT_ROOT / "runner_config.json"


# ---------------------------------------------------------------------------
# Minimal standalone AssetIndex & INI parser
# ---------------------------------------------------------------------------

class AssetIndex:
    """Case-insensitive relative-path index over an unpacked game directory."""

    def __init__(self, root: Path, entries: dict[str, Path]) -> None:
        self.root = root
        self._entries = entries

    @classmethod
    def build(cls, root: Path) -> "AssetIndex":
        entries: dict[str, Path] = {}
        if root.is_dir():
            for path in root.rglob("*"):
                if path.is_file():
                    rel = path.relative_to(root).as_posix()
                    entries[rel.lower()] = path
        return cls(root, entries)

    @staticmethod
    def _norm(relative: str) -> str:
        rel = relative.replace("\\", "/").lstrip("/")
        while rel.startswith("./"):
            rel = rel[2:]
        return rel

    def exists_exact(self, relative: str) -> bool:
        norm = self._norm(relative)
        if norm.lower() in self._entries:
            return True
        return (self.root / norm).is_file()

    def resolve(self, relative: str, kind: str = "file") -> Path:
        norm = self._norm(relative)
        hit = self._entries.get(norm.lower())
        if hit is not None:
            return hit
        direct = self.root / norm
        if direct.is_file():
            return direct
        raise FileNotFoundError(f"Missing {kind}: {relative} (under {self.root})")


def parse_ini(text: str) -> dict[str, dict[str, str]]:
    result: dict[str, dict[str, str]] = {}
    section = ""
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith(";") or line.startswith("#"):
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip()
            result.setdefault(section, {})
            continue
        if "=" in line:
            key, value = line.split("=", 1)
            result.setdefault(section, {})[key.strip()] = value.strip().strip('"')
    return result


# ---------------------------------------------------------------------------
# Minimal standalone Lua-table parser (for Artemis .tbl / .ast files)
# ---------------------------------------------------------------------------

class LuaTable:
    def __init__(self) -> None:
        self.named: dict[str, Any] = {}
        self.numeric: dict[int, Any] = {}
        self.array: list[Any] = []

    def get(self, key: Any, default: Any = None) -> Any:
        if isinstance(key, int):
            return self.numeric.get(key, default)
        return self.named.get(key, default)

    def to_plain(self) -> Any:
        if self.named:
            out: dict[str, Any] = {}
            for k, v in self.named.items():
                out[str(k)] = v.to_plain() if isinstance(v, LuaTable) else v
            for k, v in self.numeric.items():
                out[str(k)] = v.to_plain() if isinstance(v, LuaTable) else v
            return out
        if self.array:
            return [v.to_plain() if isinstance(v, LuaTable) else v for v in self.array]
        return {}


_TOKEN_RE = re.compile(
    r"""
    (?P<WS>\s+)
    | (?P<LCOMMENT>--\[(?P<lc_eq>=*)\[.*?\](?P=lc_eq)\])
    | (?P<COMMENT>--[^\n]*)
    | (?P<LSTRING>\[(?P<ls_eq>=*)\[.*?\](?P=ls_eq)\])
    | (?P<STRING>"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')
    | (?P<NUMBER>-?(?:0[xX][0-9a-fA-F]+|\d+(?:\.\d+)?(?:[eE][+-]?\d+)?))
    | (?P<IDENT>[A-Za-z_][A-Za-z0-9_]*)
    | (?P<PUNCT>[{}\[\]=,;:.()])
    """,
    re.VERBOSE | re.DOTALL,
)


def _unescape_lua_string(raw: str) -> str:
    body = raw[1:-1]
    out: list[str] = []
    i = 0
    n = len(body)
    escapes = {"n": "\n", "r": "\r", "t": "\t", "\\": "\\", '"': '"', "'": "'"}
    while i < n:
        ch = body[i]
        if ch == "\\" and i + 1 < n:
            nxt = body[i + 1]
            if nxt in escapes:
                out.append(escapes[nxt])
                i += 2
                continue
            if nxt == "x" and i + 3 < n:
                try:
                    out.append(chr(int(body[i + 2:i + 4], 16)))
                    i += 4
                    continue
                except ValueError:
                    pass
        out.append(ch)
        i += 1
    return "".join(out)


class _LuaParser:
    def __init__(self, text: str) -> None:
        self.tokens: list[tuple[str, str]] = []
        for m in _TOKEN_RE.finditer(text):
            kind = m.lastgroup
            if kind in ("WS", "COMMENT", "LCOMMENT") or kind is None:
                continue
            self.tokens.append((kind, m.group(0)))
        self.pos = 0

    def peek(self, offset: int = 0) -> tuple[str, str] | None:
        idx = self.pos + offset
        if 0 <= idx < len(self.tokens):
            return self.tokens[idx]
        return None

    def next(self) -> tuple[str, str]:
        tok = self.tokens[self.pos]
        self.pos += 1
        return tok

    def expect_punct(self, ch: str) -> None:
        tok = self.next()
        if tok != ("PUNCT", ch):
            raise ValueError(f"Expected '{ch}', got {tok}")

    def parse_assignments(self) -> dict[str, Any]:
        env: dict[str, Any] = {}
        while self.pos < len(self.tokens):
            tok = self.peek()
            if tok is None:
                break
            if tok == ("IDENT", "local"):
                self.next()
                continue
            if tok[0] == "IDENT":
                name = self.next()[1]
                # Support dotted assignments like init.foo = ...
                parts = [name]
                while self.peek() == ("PUNCT", "."):
                    self.next()
                    parts.append(self.next()[1])
                if self.peek() == ("PUNCT", "="):
                    self.next()
                    value = self.parse_value()
                    if len(parts) == 1:
                        env[parts[0]] = value
                    else:
                        cur = env.setdefault(parts[0], LuaTable())
                        for part in parts[1:-1]:
                            if isinstance(cur, LuaTable):
                                cur = cur.named.setdefault(part, LuaTable())
                        if isinstance(cur, LuaTable):
                            cur.named[parts[-1]] = value
                    if self.peek() == ("PUNCT", ";"):
                        self.next()
                    continue
            # Skip any unexpected top-level token safely
            self.next()
        return env

    def parse_value(self) -> Any:
        tok = self.peek()
        if tok is None:
            return None
        kind, val = tok
        if tok == ("PUNCT", "{"):
            return self.parse_table()
        if kind == "STRING":
            self.next()
            return _unescape_lua_string(val)
        if kind == "LSTRING":
            self.next()
            eq_end = val.index("[", 1)
            return val[eq_end + 1:-(eq_end + 1)]
        if kind == "NUMBER":
            self.next()
            if val.lower().startswith(("0x", "-0x")):
                return int(val, 16)
            if "." in val or "e" in val.lower():
                return float(val)
            return int(val)
        if kind == "IDENT":
            self.next()
            if val == "true":
                return True
            if val == "false":
                return False
            if val == "nil":
                return None
            return val
        self.next()
        return val

    def parse_table(self) -> LuaTable:
        self.expect_punct("{")
        table = LuaTable()
        next_index = 1
        while self.pos < len(self.tokens):
            tok = self.peek()
            if tok is None or tok == ("PUNCT", "}"):
                if tok is not None:
                    self.next()
                break
            if tok == ("PUNCT", "["):
                self.next()
                key = self.parse_value()
                self.expect_punct("]")
                self.expect_punct("=")
                value = self.parse_value()
                if isinstance(key, int):
                    table.numeric[key] = value
                else:
                    table.named[str(key)] = value
            elif tok[0] == "IDENT" and self.peek(1) == ("PUNCT", "="):
                key = self.next()[1]
                self.next()  # '='
                value = self.parse_value()
                table.named[key] = value
            else:
                value = self.parse_value()
                table.numeric[next_index] = value
                table.array.append(value)
                next_index += 1
            if self.peek() in (("PUNCT", ","), ("PUNCT", ";")):
                self.next()
        return table


def _read_text(path: Path) -> str:
    data = path.read_bytes()
    for encoding in ("utf-8-sig", "utf-8", "cp932"):
        try:
            return data.decode(encoding)
        except UnicodeDecodeError:
            continue
    return data.decode("latin-1")


def load_lua_file(path: Path) -> dict[str, Any]:
    return _LuaParser(_read_text(path)).parse_assignments()


# ---------------------------------------------------------------------------
# Config builder
# ---------------------------------------------------------------------------

def _join(base: str, relative: str) -> str:
    return (base.rstrip("/") + "/" + relative.lstrip("/")).replace("//", "/")


def _fgpos_to_json(table: LuaTable | None) -> dict[str, dict[str, list[int]]]:
    if not isinstance(table, LuaTable):
        return {}
    result: dict[str, dict[str, list[int]]] = {}
    for head, entries in table.named.items():
        if not isinstance(entries, LuaTable):
            continue
        faces: dict[str, list[int]] = {}
        for key, value in entries.named.items():
            if isinstance(value, LuaTable):
                faces[key] = [int(value.get("x", 0)), int(value.get("y", 0))]
        for key, value in entries.numeric.items():
            if isinstance(value, LuaTable):
                faces[str(key)] = [int(value.get("x", 0)), int(value.get("y", 0))]
        result[head] = faces
    return result


def _extra_bgm_to_json(csv_table: LuaTable | None, index: AssetIndex,
                       sound_base: str, sound_ext: str) -> dict[str, Any]:
    if not isinstance(csv_table, LuaTable):
        return {}
    extra = csv_table.get("extra_bgm")
    if not isinstance(extra, LuaTable):
        return {}
    result: dict[str, Any] = {}
    for name, entry in extra.named.items():
        if not isinstance(entry, LuaTable):
            continue
        strings = [value for value in entry.array if isinstance(value, str)]
        if not strings:
            continue
        intro_name = strings[0]
        intro_path = _join(sound_base, f"bgm/{intro_name}{sound_ext}")
        loop_name = None
        if intro_name.endswith("_a"):
            candidate = intro_name[:-2] + "_b"
            candidate_path = _join(sound_base, f"bgm/{candidate}{sound_ext}")
            if index.exists_exact(candidate_path):
                loop_name = candidate + sound_ext
        item: dict[str, Any] = {"intro": intro_name + sound_ext}
        if loop_name:
            item["loop"] = loop_name
        item["intro_exists"] = index.exists_exact(intro_path)
        result[name] = item
    return result


def build_config(root: Path) -> dict[str, Any]:
    index = AssetIndex.build(root)
    windows: dict[str, str] = {}
    if index.exists_exact("system.ini"):
        system_ini = parse_ini(_read_text(index.resolve("system.ini", kind="system.ini")))
        windows = system_ini.get("WINDOWS", {})

    assignments: dict[str, Any] = {}
    for tbl_candidate in ("system/table/list_windows.tbl", "system/table/list_common.tbl"):
        if index.exists_exact(tbl_candidate):
            assignments.update(load_lua_file(index.resolve(tbl_candidate, kind="config")))

    init = assignments.get("init")
    csv = assignments.get("csv")
    fgpos = assignments.get("fgpos")
    if not isinstance(init, LuaTable):
        init = LuaTable()

    system = init.get("system") if isinstance(init.get("system"), LuaTable) else LuaTable()
    mpath = init.get("mpath") if isinstance(init.get("mpath"), LuaTable) else LuaTable()
    lang = init.get("lang") if isinstance(init.get("lang"), LuaTable) else LuaTable()

    image_base = str(system.get("image_path", "image/"))
    sound_base = str(system.get("sound_path", "sound/"))
    ui_base = str(system.get("ui_path", "pc/"))
    movie_base = str(system.get("movie_path", "movie/"))
    lang_dir = str(lang.get("ja", "uija/"))
    sound_ext = str(system.get("sound_ext", ".ogg"))
    fg_ext = str(system.get("fg_ext", ".png"))
    rule_ext = str(system.get("rule_ext", ".png"))
    script_base = "script/"

    width = int(windows.get("WIDTH", system.get("game_width", 1280)))
    height = int(windows.get("HEIGHT", system.get("game_height", 720)))

    image_magic = mpath.get("image")
    sound_magic = mpath.get("sound")

    path_mappings: dict[str, str] = {
        "script": script_base,
        "image": image_base,
        "sound": sound_base,
        "ui": _join(ui_base, lang_dir),
        "movie": movie_base,
        "font": "font/",
        ":ui/": _join(ui_base, lang_dir),
        ":script/": script_base,
    }
    if isinstance(image_magic, LuaTable):
        for key, relative in image_magic.named.items():
            if isinstance(relative, str):
                path_mappings[f":{key}/"] = _join(image_base, relative + "/")
    if isinstance(sound_magic, LuaTable):
        for key, relative in sound_magic.named.items():
            if isinstance(relative, str):
                path_mappings[f":{key}/"] = _join(sound_base, relative + "/")

    title = init.get("game_title") or windows.get("TITLE") or root.name or "Artemis Game"
    font = init.get("font01")
    if not isinstance(font, str):
        font = "font/GenJyuuGothic-Monospace-Bold.ttf"

    ui_textbox = None
    if isinstance(csv, LuaTable):
        mw = csv.get("mw")
        if isinstance(mw, LuaTable):
            bg01 = mw.get("bg01")
            if isinstance(bg01, LuaTable):
                file_name = bg01.get("file")
                if isinstance(file_name, str):
                    ui_textbox = _join(path_mappings[":ui/"], file_name + ".png")

    font_layout = csv.get("font") if isinstance(csv, LuaTable) else None
    font_layout_json = font_layout.to_plain() if isinstance(font_layout, LuaTable) else {}

    entry = "gamestart.ast"
    if not index.exists_exact(script_base + entry):
        raise ValueError(f"entry script not found: {script_base + entry}")

    script_dir = root / "script"
    scripts = sorted(
        path.relative_to(root).as_posix()
        for path in script_dir.glob("*.ast")
    ) if script_dir.is_dir() else []

    # Auto-derive ASCII save_id for per-game save isolation on Switch
    raw_id = re.sub(r"[^a-zA-Z0-9]+", "_", root.name).strip("_").lower()
    if len(raw_id) < 3:
        import zlib
        raw_id = f"game_{zlib.crc32(str(title).encode('utf-8')) & 0xFFFFFFFF:08x}"

    # Auto-detect optional brand voice file (avoid hardcoding a single game's path)
    brand_voice = ""
    sysvo_dir = root / "sound" / "ogg" / "sysse" / "vo"
    if sysvo_dir.is_dir():
        for cand in sorted(sysvo_dir.glob("*brand*.ogg")):
            brand_voice = cand.relative_to(root).as_posix()
            break

    # Auto-extract per-character voice prefixes from ui_config4 (chsl01..chsl10)
    voice_prefixes: list[str] = []
    if isinstance(csv, LuaTable):
        cfg4 = csv.get("ui_config4")
        if isinstance(cfg4, LuaTable):
            for idx in range(1, 11):
                entry_tbl = cfg4.get(f"chsl{idx:02d}")
                if isinstance(entry_tbl, LuaTable):
                    ch_def = entry_tbl.get("def")
                    if isinstance(ch_def, str) and ch_def:
                        voice_prefixes.append(ch_def)

    config: dict[str, Any] = {
        "schema_version": 1,
        "save_id": raw_id,
        "window_title": str(title),
        "brand_voice": brand_voice,
        "voice_prefixes": voice_prefixes,
        "logical_width": width,
        "logical_height": height,
        "entry_script": entry,
        "script_base": script_base,
        "default_font": font,
        "fgpos_table": _fgpos_to_json(fgpos if isinstance(fgpos, LuaTable) else None),
        "extra_bgm": _extra_bgm_to_json(csv if isinstance(csv, LuaTable) else None, index, sound_base, sound_ext),
        "path_mappings": dict(sorted(path_mappings.items())),
        "font_layout": font_layout_json,
        "ui": {
            "textbox": ui_textbox,
            "language_dir": lang_dir,
        },
        "text": {
            "encoding": str(windows.get("CHARSET", "UTF-8")),
            "language": "ja",
            "name_font": "font01",
            "body_font": "font01",
            "name_layout": "name01",
            "body_layout": "adv01",
        },
        "audio": {
            "sound_ext": sound_ext,
            "voice_channels": [0],
            "se_channels": [1, 2, 3, 4, 5, 6, 7],
            "bgm_intro_suffix": "_a",
            "bgm_loop_suffix": "_b",
        },
        "extensions": {
            "image": ".png",
            "fg": fg_ext,
            "rule": rule_ext,
            "movie": str(system.get("movie_ext", ".wmv")),
        },
        "color_tones": {
            key: value
            for key, value in init.named.items()
            if isinstance(value, str)
            and (key == "sepia" or key.startswith("zone_"))
        },
        "game": {
            "title": str(title),
            "author": str(init.get("game_author", "")),
            "version_windows": str(init.get("game_ver_windows", "")),
        },
        "scripts": scripts,
    }
    return config


def main(argv: list[str] | None = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, OSError, ValueError):
            pass
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default=str(DEFAULT_ROOT))
    parser.add_argument("--out", default=str(DEFAULT_OUT))
    args = parser.parse_args(argv)

    root = Path(args.root).resolve()
    config = build_config(root)
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")

    print("=== runner_config export ===")
    print(f"root        : {root}")
    print(f"output      : {out}")
    print(f"title       : {config['window_title']}")
    print(f"resolution  : {config['logical_width']}x{config['logical_height']}")
    print(f"entry       : {config['entry_script']}")
    print(f"font        : {config['default_font']}")
    print(f"fgpos heads : {len(config['fgpos_table'])}")
    print(f"bgm entries : {len(config['extra_bgm'])}")
    print(f"mappings    : {len(config['path_mappings'])}")
    print(f"scripts     : {len(config['scripts'])}")
    print(f"ui textbox  : {config['ui']['textbox']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
