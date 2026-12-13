#!/usr/bin/env python3
"""Settings catalog generator (v8.54 GUI).

From the cfg.boolOr / cfg.f64Or / cfg.i64Or("key", <constant>) calls in src/*.cpp it extracts the key, type and
the default value IN THE CODE; it takes a short description from the comments in config/nbot.cfg.
Output: src/SettingsCatalog.inc  (the GUI "All Settings" page lists this).

Apply class:
  bot     : key is read only in Bot.cpp -> when changed in the GUI the bot controller is rebuilt (immediate)
  esp     : ESP drawing option -> immediate
  restart : read elsewhere (main / detector / input) -> when the program is restarted

Usage: python tools/gen_settings_catalog.py   (from the repo root)
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src")
CFG = os.path.join(ROOT, "config", "nbot.cfg")
OUT = os.path.join(SRC, "SettingsCatalog.inc")

CALL = re.compile(r'\be?cfg_?\.(boolOr|f64Or|i64Or)\(\s*"([a-z0-9_.]+)"\s*,\s*([^)]+?)\s*\)')
LITERAL = re.compile(r'^(true|false|-?[0-9]+(\.[0-9]*)?([eE][-+]?[0-9]+)?|0x[0-9a-fA-F]+)$')
EXCLUDE_PREFIX = ("ui.", "visual.", "hotkey.", "gui.")
ESP_LIVE = {"esp.paths", "esp.segments", "esp.blast_lines", "esp.hitboxes", "esp.hurtboxes", "esp.items",
            "esp.assist", "esp.resources", "esp.target", "esp.box_half_width", "esp.box_height"}


def scan_code():
    found = {}  # key -> dict(kind, default, files)
    for name in sorted(os.listdir(SRC)):
        if not name.endswith(".cpp"):
            continue
        text = open(os.path.join(SRC, name), encoding="utf-8", errors="replace").read()
        for m in CALL.finditer(text):
            fn, key, dflt = m.group(1), m.group(2), m.group(3).strip()
            if not LITERAL.match(dflt):
                continue
            kind = {"boolOr": "Bool", "f64Or": "Real", "i64Or": "Int"}[fn]
            e = found.setdefault(key, {"kind": kind, "default": dflt, "files": set()})
            e["files"].add(name)
    return found


def scan_cfg():
    """key -> (comment, value). Comment: the first meaningful line of the comment block right above the key line."""
    out = {}
    if not os.path.exists(CFG):
        return out
    block = []
    for raw in open(CFG, encoding="utf-8", errors="replace"):
        line = raw.rstrip("\r\n")
        s = line.strip()
        if not s:
            block = []
            continue
        if s.startswith("#"):
            t = s.lstrip("#").strip()
            if t and not set(t) <= set("-=_ "):
                block.append(t)
            continue
        if "=" not in s:
            continue
        key = s.split("=", 1)[0].strip().lower()
        val = s.split("=", 1)[1].split("#", 1)[0].strip()
        inline = s.split("#", 1)[1].strip() if "#" in s.split("=", 1)[1] else ""
        short = key.split(".", 1)[-1]
        cand = [b for b in block if not b.startswith(("---", "===", "***"))]
        hit = [b for b in cand if short in b.lower()]
        desc = inline or (hit[0] if hit else (cand[-1] if cand else ""))
        out[key] = (desc, val)
        # the same comment block also stays for consecutive keys (until a blank line)
    return out


def cstr(s):
    s = s.replace("\\", "\\\\").replace('"', '\\"')
    return '"' + s + '"'


def main():
    code = scan_code()
    cfg = scan_cfg()
    rows = []
    for key in sorted(code):
        if key.startswith(EXCLUDE_PREFIX):
            continue
        e = code[key]
        files = e["files"]
        if key in ESP_LIVE:
            apply = "Esp"
        elif files == {"Bot.cpp"}:
            apply = "Bot"
        else:
            apply = "Restart"
        desc = cfg.get(key, ("", ""))[0]
        if len(desc) > 150:
            desc = desc[:147].rstrip() + "..."
        dflt = e["default"]
        if e["kind"] == "Bool":
            dflt = "true" if dflt == "true" else "false"
        rows.append('    {%s, SettingKind::%s, %s, SettingApply::%s, %s},' % (
            cstr(key), e["kind"], cstr(dflt), apply, cstr(desc)))
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("// GENERATED: tools/gen_settings_catalog.py - do not edit by hand.\n")
        f.write("// {key, kind, default in code, apply, config comment}\n")
        f.write("\n".join(rows) + "\n")
    n = {"Bool": 0, "Real": 0, "Int": 0}
    a = {"Bot": 0, "Esp": 0, "Restart": 0}
    for key in code:
        if key.startswith(EXCLUDE_PREFIX):
            continue
        n[code[key]["kind"]] += 1
    for r in rows:
        for k in a:
            if "SettingApply::" + k in r:
                a[k] += 1
    print("catalog: %d settings (bool %d, real %d, int %d) | immediate bot %d, esp %d, restart %d -> %s" % (
        len(rows), n["Bool"], n["Real"], n["Int"], a["Bot"], a["Esp"], a["Restart"], OUT))


if __name__ == "__main__":
    sys.exit(main())
