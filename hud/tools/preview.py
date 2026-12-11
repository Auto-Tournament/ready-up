#!/usr/bin/env python3
"""Draws a piece of the HUD as HTML from the addon's own layout and CSS, for the design canvas.

The canvas mocks were drawn by hand and drifted from the game (Sivert, 2026-12-11: "the card
doesn't look identical to your designs"). This renders the real at_kit.xml / at_ui.xml with the
real at_kit.css / at_ui.css, so a mock is the code. Browsers are not Panorama, so the CSS is
translated declaration by declaration (flow-children -> flex, horizontal-align -> auto margins,
visibility: collapse -> display: none, Noto Mono -> Noto Sans Mono). Motion is dropped: every
element shows its end state. CS2's own icons (s2r://panorama/images/icons/...) come from the game's
pak01 when --game points at it; anything else that is not in the addon renders empty.

  python hud/tools/preview.py STATE.json > card.html

STATE.json:
  {
    "layout": "at_kit",            # or at_ui
    "root": "at_card",             # the element to draw (its id)
    "scope": "HUD_SCOREBOARD_VISIBLE",  # optional classes on the page root (CS2's HUD state)
    "classes": {"at_card": ["on", "b-dmg", "dstrip"], "at_d0": ["hit", "kill"]},
    "text": {"at_kind_a": "Round 7", "at_d0_name": "kyousuke"},
    "hide": ["at_d4"],             # ids to drop
    "fragment": true               # only the element + its CSS (for a .dc.html board)
  }
"""
import argparse
import base64
import html
import json
import re
import struct
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

HUD = Path(__file__).resolve().parents[1]
SCOPE = "atpv"


# ---- CSS ---------------------------------------------------------------------------------------

def strip_comments(css):
    return re.sub(r"/\*.*?\*/", "", css, flags=re.S)


def split_rules(css):
    """(selectors, body) pairs; @keyframes and other at-rules are dropped."""
    out, i, n = [], 0, len(css)
    while i < n:
        j = css.find("{", i)
        if j < 0:
            break
        sel = css[i:j].strip()
        depth, k = 1, j + 1
        while k < n and depth:
            if css[k] == "{":
                depth += 1
            elif css[k] == "}":
                depth -= 1
            k += 1
        body = css[j + 1:k - 1]
        if not sel.startswith("@"):
            out.append((sel, body))
        i = k
    return out


def px(v):
    return v.strip()


def length(prop, v):
    v = v.strip()
    if v == "fit-children":
        return {prop: "max-content" if prop == "width" else "auto"}
    m = re.match(r"fill-parent-flow\(\s*([\d.]+)\s*\)", v)
    if m:
        return {"flex": f"{m.group(1)} 1 0", ("min-width" if prop == "width" else "min-height"): "0",
                "align-self": "stretch"}
    return {prop: v}


def gradient(v):
    m = re.match(r"gradient\(\s*linear\s*,\s*([\d.]+)%\s+([\d.]+)%\s*,\s*([\d.]+)%\s+([\d.]+)%\s*,\s*from\(\s*(#[0-9a-fA-F]+)\s*\)\s*,\s*to\(\s*(#[0-9a-fA-F]+)\s*\)", v)
    if m:
        x0, y0, x1, y1 = map(float, m.group(1, 2, 3, 4))
        ang = 180 if y1 > y0 and x0 == x1 else 90 if x1 > x0 and y0 == y1 else 180
        return f"linear-gradient({ang}deg, {m.group(5)}, {m.group(6)})"
    m = re.match(r"gradient\(\s*radial\s*,\s*([\d.]+)%\s+([\d.]+)%.*?from\(\s*(#[0-9a-fA-F]+)\s*\)\s*,\s*to\(\s*(#[0-9a-fA-F]+)\s*\)", v)
    if m:
        return f"radial-gradient(circle at {m.group(1)}% {m.group(2)}%, {m.group(3)}, {m.group(4)} 45%)"
    return None


def translate(prop, v, icons):
    """One Panorama declaration -> a dict of browser declarations (empty: dropped)."""
    v = v.strip()
    if prop == "flow-children":
        return {"none": {"--disp": "grid"},
                "down": {"flex-direction": "column", "--disp": "flex"},
                "right": {"flex-direction": "row", "--disp": "flex"},
                "right-wrap": {"flex-direction": "row", "flex-wrap": "wrap", "--disp": "flex"},
                "down-wrap": {"flex-direction": "column", "flex-wrap": "wrap", "--disp": "flex"},
                "left": {"flex-direction": "row-reverse", "--disp": "flex"},
                "up": {"flex-direction": "column-reverse", "--disp": "flex"}}.get(v, {})
    if prop == "horizontal-align":
        return {"center": {"margin-left": "auto !important", "margin-right": "auto !important", "justify-self": "center"},
                "right": {"margin-left": "auto !important", "justify-self": "end"},
                "left": {"justify-self": "start"}}.get(v, {})
    if prop == "vertical-align":
        return {"center": {"margin-top": "auto !important", "margin-bottom": "auto !important", "align-self": "center"},
                "bottom": {"margin-top": "auto !important", "align-self": "end"},
                "top": {"align-self": "start"}}.get(v, {})
    if prop == "visibility":
        return {"collapse": {"display": "none"}, "visible": {"display": "var(--disp)"}}.get(v, {})
    if prop in ("width", "height"):
        return length(prop, v)
    if prop == "font-family":
        return {"font-family": v.replace('"Noto Mono"', "'Noto Sans Mono', monospace").replace('"Noto Sans"', "'Noto Sans', sans-serif")}
    if prop in ("background-color", "background"):
        if v.startswith("gradient"):
            g = gradient(v)
            return {"background-image": g} if g else {}
        return {"background-color": v}
    if prop == "background-image":
        m = re.search(r'url\(\s*"([^"]+)"', v)
        if m and m.group(1) in icons:
            # CS2's icons are white SVGs tinted with wash-color: drawn as a mask over the colour.
            u = f'url("{icons[m.group(1)]}")'
            return {"background-image": "none", "-webkit-mask-image": u, "mask-image": u,
                    "background-color": "var(--wash, #ffffff)"}
        return {"background-image": "none"}
    if prop == "overflow":
        return {"overflow": "hidden" if "clip" in v or "squish" in v and "scroll" not in v else "hidden auto" if "scroll" in v else v}
    if prop == "transform":
        v = re.sub(r"rotateZ\(", "rotate(", v)
        v = re.sub(r"scale3d\(\s*([^,]+),\s*([^,]+),[^)]*\)", r"scale(\1, \2)", v)
        return {"transform": v}
    if prop == "wash-color":
        return {"--wash": v}
    if prop in ("background-size", "background-position", "background-repeat"):
        k = prop.split("-", 1)[1]
        return {prop: v, f"-webkit-mask-{k}": v, f"mask-{k}": v}
    if prop.startswith(("transition", "animation", "world-blur", "blur", "sound", "pre-transform", "context-menu",
                        "tooltip", "-s2-", "img-shadow", "text-shadow", "box-shadow", "uiscale", "z-index")):
        return {}
    if prop in ("margin", "margin-top", "margin-bottom", "margin-left", "margin-right", "padding", "padding-top",
                "padding-bottom", "padding-left", "padding-right", "border", "border-left", "border-right",
                "border-top", "border-bottom", "border-radius", "color", "font-size", "font-weight", "letter-spacing",
                "text-transform", "text-align", "opacity", "min-width", "min-height", "max-width", "max-height",
                "white-space", "text-overflow", "line-height", "transform-origin", "font-style"):
        return {prop: v}
    return {}


def convert_css(css, icons):
    out = []
    for sel, body in split_rules(strip_comments(css)):
        decls = {}
        for d in body.split(";"):
            if ":" not in d:
                continue
            p, v = d.split(":", 1)
            decls.update(translate(p.strip().lower(), v, icons))
        if not decls:
            continue
        # A wash-coloured icon: the picture becomes a mask filled with the colour.
        if "--wash" in decls and "background-image" in decls:
            pass
        sels = ", ".join(f".{SCOPE} {s.strip()}" for s in sel.split(","))
        out.append(sels + " { " + "; ".join(f"{k}: {v}" for k, v in decls.items()) + "; }")
    return "\n".join(out)


BASE = f"""
.{SCOPE} {{ position: relative; overflow: hidden; color: #ffffff; font-family: 'Noto Sans', sans-serif; font-size: 16px; }}
.{SCOPE} div {{ --disp: grid; display: var(--disp); grid-template: auto / auto; justify-items: start; align-items: start;
  box-sizing: border-box; min-width: 0; flex: none; }}
.{SCOPE} div > div {{ grid-area: 1 / 1; }}
.{SCOPE} .pv-label {{ --disp: block; white-space: nowrap; overflow: hidden; }}
"""


# ---- icons from the game ---------------------------------------------------------------------

def vpk_svgs(game_dir, wanted):
    """s2r://panorama/images/....vsvg -> data: URI, read from the game's pak01."""
    d = Path(game_dir)
    if not (d / "pak01_dir.vpk").exists():
        return {}
    want = {w.replace("s2r://", "").replace(".vsvg", ".vsvg_c"): w for w in wanted}
    f = open(d / "pak01_dir.vpk", "rb")
    sig, ver, tree = struct.unpack("<III", f.read(12))
    if ver == 2:
        f.read(16)

    def cstr():
        b = b""
        while (c := f.read(1)) != b"\0":
            b += c
        return b.decode("utf-8", "replace")
    hits = {}
    while ext := cstr():
        while path := cstr():
            while name := cstr():
                _crc, pre, arc, off, ln, _t = struct.unpack("<IHHIIH", f.read(18))
                pre_b = f.read(pre)
                full = f"{path}/{name}.{ext}"
                if full in want:
                    hits[full] = (arc, off, ln, pre_b)
    out = {}
    for full, (arc, off, ln, pre_b) in hits.items():
        with open(d / f"pak01_{arc:03d}.vpk", "rb") as a:
            a.seek(off)
            data = pre_b + a.read(ln)
        m = re.search(rb"<svg.*?</svg>", data, re.S)
        if m:
            out[want[full]] = "data:image/svg+xml;base64," + base64.b64encode(m.group(0)).decode()
    return out


# ---- layout ------------------------------------------------------------------------------------

def render(node, st, out):
    tag = node.tag
    if tag not in ("Panel", "Label", "Button", "Image"):
        for c in node:
            render(c, st, out)
        return
    nid = node.get("id")
    if nid and nid in st.get("hide", []):
        return
    cls = (node.get("class") or "").split()
    cls += st.get("classes", {}).get(nid, [])
    if tag == "Label":
        cls.append("pv-label")
    a = f' id="{nid}"' if nid else ""
    out.append(f'<div{a} class="{" ".join(cls)}">')
    if tag == "Label":
        t = st.get("text", {}).get(nid)
        if t is None:
            t = node.get("text") or ""
            if t.startswith("{"):
                t = ""
        out.append(html.escape(t))
    for c in node:
        render(c, st, out)
    out.append("</div>")


def find(node, nid):
    if node.get("id") == nid:
        return node
    for c in node:
        r = find(c, nid)
        if r is not None:
            return r
    return None


def build(st, game=None):
    layout = st.get("layout", "at_kit")
    xml = (HUD / "layout" / f"{layout}.xml").read_text(encoding="utf-8")
    xml = re.sub(r"<!--.*?-->", "", xml, flags=re.S)
    root = ET.fromstring(xml)
    css = (HUD / "styles" / f"{layout}.css").read_text(encoding="utf-8")
    icons = vpk_svgs(game, set(re.findall(r'"(s2r://panorama/images/icons/[^"]+\.vsvg)"', css))) if game else {}
    target = find(root, st["root"]) if st.get("root") else root
    if target is None:
        sys.exit(f"no element with id {st['root']}")
    body = []
    render(target, st, body)
    # The element sits in a page-sized root so its own alignment and margins work as in game.
    w, h = st.get("size", [1920, 1080])
    page_cls = " ".join(["at-root", "ui-root"] + st.get("scope", "").split())
    style = BASE + convert_css(css, icons)
    if st.get("free"):  # draw the element at the page's top left, its own placement dropped
        style += f"\n.{SCOPE} #{st['root']} {{ margin: 0 !important; justify-self: start !important; align-self: start !important; }}"
    frag = (f'<style>{style}</style>'
            f'<div class="{SCOPE} {page_cls}" style="width:{w}px;height:{h}px;background:{st.get("bg", "transparent")}">'
            + "".join(body) + "</div>")
    if st.get("fragment"):
        return frag
    return ("<!doctype html><html><head><meta charset='utf-8'>"
            "<link rel='stylesheet' href='https://fonts.googleapis.com/css2?family=Noto+Sans:wght@400;700&family=Noto+Sans+Mono:wght@400;700&display=swap'>"
            "<style>body{margin:0;background:#333}</style></head><body>" + frag + "</body></html>")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("state")
    ap.add_argument("--game", help="CS2's game/csgo folder, for its icons")
    a = ap.parse_args()
    st = json.loads(Path(a.state).read_text(encoding="utf-8"))
    sys.stdout.write(build(st, a.game))


if __name__ == "__main__":
    main()
