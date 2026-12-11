#!/usr/bin/env python3
"""Writes hud/layout/at_kit.xml: the Auto Tournament HUD, three elements, one shown at a time.

  card  (#at_card)  left, above the chat: routine information
  mid   (#at_mid)   centre of the lower half: moments everyone must see
  end   (#at_end)   the leaderboard when a map or series is over (blurs the world)

The layout is generated because of its fixed slots (sentence parts, command slots, 2 x 5
leaderboard rows); the ids and classes the server drives are in hud/README.md. Run it after
changing the structure:  python hud/tools/gen_kit.py
The full component compiler (P2) replaces this.
"""
from pathlib import Path

OUT = Path(__file__).resolve().parents[1] / "layout" / "at_kit.xml"


def label(id_=None, cls="", text="{s:text}"):
    i = f' id="{id_}"' if id_ else ""
    return f'<Label{i} class="{cls}" text="{text}" hittest="false" />'


def panel(id_=None, cls="", children="", hit=False):
    i = f' id="{id_}"' if id_ else ""
    h = "true" if hit else "false"
    if not children:
        return f'<Panel{i} class="{cls}" hittest="{h}" />'
    return f'<Panel{i} class="{cls}" hittest="{h}">{children}</Panel>'


def brand():
    return panel(cls="at-brand", children=panel(cls="at-brandlogo") + label(cls="at-brandname", text="AUTO TOURNAMENT"))


def sentence(prefix):
    # Five parts: text, bold, text, command, text. Each part can be hidden, bold, a command or coloured.
    return panel(cls="at-sentence", children="".join(
        panel(f"{prefix}{n}", "at-part", label(f"{prefix}{n}_t", "at-parttext")) for n in range(5)))


def card():
    head = panel(cls="at-head", children=(
        panel(cls="at-dot")
        + panel(cls="at-lyrbox at-kindbox", children=label("at_kind_a", "at-lyr at-kind cur") + label("at_kind_b", "at-lyr at-kind old"))
        + panel(cls="at-lyrbox at-textbox", children=label("at_text_a", "at-lyr at-text cur") + label("at_text_b", "at-lyr at-text old"))))
    rules = panel(cls="at-body at-rules", children="".join(
        panel(f"at_r{n}", "at-rule", label(f"at_r{n}_k", "at-rulek") + label(f"at_r{n}_v", "at-rulev")) for n in range(3)))
    line = panel(cls="at-body at-line-body", children=sentence("at_p"))
    dmg_head = panel(cls="at-drow at-dhead", children=(
        label("at_dh_name", "at-dname") + label("at_dh_given", "at-dnum") + label("at_dh_taken", "at-dnum") + label("at_dh_hp", "at-dhp")))
    dmg_rows = "".join(panel(f"at_d{n}", "at-drow", (
        label(f"at_d{n}_name", "at-dname") + label(f"at_d{n}_given", "at-dnum at-given")
        + label(f"at_d{n}_taken", "at-dnum at-taken") + label(f"at_d{n}_hp", "at-dhp"))) for n in range(5))
    # The stat strip over the table (addon version 8): DEALT / TOOK / FLASHED, each a small key, the
    # number and a side note ("· 2.7s"). Shown when the server puts `dstrip` on #at_card.
    dmg_strip = panel(cls="at-dstrip", children="".join(panel(f"at_ds{n}", "at-dstat", (
        label(f"at_ds{n}_k", "at-dsk")
        + panel(cls="at-dsrow", children=label(f"at_ds{n}_v", "at-dsv") + label(f"at_ds{n}_s", "at-dss")))) for n in range(3)))
    # Last round's money (addon 21, canvas option B): LAST ROUND, earned, spent, then the net, big.
    dmg_money = panel("at_dmoney", "at-dmoney gone", (
        label("at_dm_k", "at-dmk") + label("at_dm_e", "at-dme") + label("at_dm_s", "at-dms")
        + panel(cls="at-dmgap") + label("at_dm_n", "at-dmn")))
    dmg = panel(cls="at-body at-dmg", children=dmg_strip + dmg_head + dmg_rows + dmg_money)
    bar = panel(cls="at-body at-bar", children=(
        panel(cls="at-segs", children="".join(panel(f"at_s{n}", "at-seg") for n in range(10))) + label("at_pct", "at-pct")))
    chat = label(cls="at-chat", text="Press Y to chat")
    # The divider runs edge to edge, so the brand row and the content carry their own padding.
    flow = panel(cls="at-cardflow", children=(
        panel(cls="at-brandrow", children=brand()) + panel(cls="at-divider at-carddivider")
        + panel(cls="at-content", children=head + rules + line + dmg + bar + chat)))
    return panel("at_card", "at-card", flow + panel(cls="at-line") + panel(cls="at-ring"))


def mid():
    confirm = panel(cls="at-confirm", children="".join(
        panel(f"at_mc{n}", "at-confirmrow", label(f"at_mc{n}_team", "at-confirmteam") + label(f"at_mc{n}_state", "at-confirmstate"))
        for n in range(2)))
    cmds = panel(cls="at-cmds", children="".join(
        panel(f"at_mk{n}", "at-cmd", label(f"at_mk{n}_l", "at-cmdlabel") + panel(cls="at-chip", children=label(f"at_mk{n}_c", "at-chiptext")))
        for n in range(4)))
    content = panel(cls="at-midcontent", children=(
        brand() + label("at_mkind", "at-mkind") + label("at_mtext", "at-mtext") + label("at_msub", "at-msub")
        + confirm + sentence("at_mp") + cmds + label(cls="at-chat", text="Press Y to chat")))
    extras = label("at_mtimer", "at-mtimer") + label("at_mcounter", "at-mcounter") + panel(cls="at-line") + panel(cls="at-sweep")
    return panel(cls="at-midwrap", children=panel("at_mid", "at-mid", content + extras))


# The end screen is a toolkit (2026-10-27: no publish for a new column, colour or tooltip): fixed
# slots the server fills and styles with utility classes (hud/styles/at_kit.css, "end screen
# utilities"). Every id below is driven by plugins/match/readyup/end_screen.cpp.
END_COLS = 12    # table columns per team (header text, tooltip and width all from the server)
END_ROWS = 6     # player rows per team
END_ROUNDS = 30  # round history slots
END_AWARDS = 8


def end():
    def head_cell(side, n):
        tip = panel(f"at_e{side}h_c{n}_tip", "at-tip", label(f"at_e{side}h_c{n}_tk", "at-tipk") + label(f"at_e{side}h_c{n}_tv", "at-tipv"))
        return panel(f"at_e{side}h_c{n}", "at-ehc", label(f"at_e{side}h_c{n}_t", "at-ehct") + tip, hit=True)

    def table(side):
        head = panel(f"at_e{side}h", "at-erow at-ehead", label(f"at_e{side}_name", "at-en") + "".join(head_cell(side, n) for n in range(END_COLS)))
        rows = "".join(panel(f"at_e{side}{r}", "at-erow", (
            panel(cls="at-enbox", children=label(f"at_e{side}{r}_n", "at-en") + label(f"at_e{side}{r}_g", "at-etag"))
            + "".join(label(f"at_e{side}{r}_c{n}", "at-ec") for n in range(END_COLS)))) for r in range(END_ROWS))
        return panel(f"at_et{side}", "at-eteam", head + rows)

    def teambox(side, align):
        return panel(cls=f"at-eteambox at-e{side}box", children=(
            label(f"at_e_t{side}", f"at-eteamname {align}") + label(f"at_e_side{side}", f"at-esides {align}")))

    score = panel(cls="at-escore", children=(
        teambox("a", "at-right") + label("at_e_sa", "at-enum") + label(cls="at-ecolon", text=":")
        + label("at_e_sb", "at-enum") + teambox("b", "at-left")))
    # Round strip (Leaderboard v5): team names on the left (at_e_rla / at_e_rlb, hidden with
    # `empty` until the server fills them), then a square per round. A slot with `half` gets the
    # side-switch line before it; a slot with `todo` is a round not played yet (an outline).
    strip_names = panel(cls="at-erlbox", children=(
        label("at_e_rla", "at-erl empty") + label("at_e_rlb", "at-erl empty")))
    rounds = panel("at_erounds", "at-erounds", "".join(
        # Each part a panel holding its icon (addon 21): Panorama can only tint a whole panel, so the
        # black icon on the side-coloured square (as the canvas draws it) needs its own child.
        panel(f"at_rt{n}", "at-rt", panel(cls="at-rtswitch") + panel(f"at_rt{n}_u", "at-rtp", panel(cls="at-rtico"))
              + panel(cls="at-rtmid") + panel(f"at_rt{n}_d", "at-rtp at-rtd", panel(cls="at-rtico")))
        for n in range(END_ROUNDS)))
    strip = panel(cls="at-estrip", children=strip_names + rounds)
    # Awards: two rows of four. Slots past the ones an older server fills start `empty`.
    awards = panel("at_eawards", "at-eawards", "".join(
        panel(f"at_aw{n}", "at-aw" + (" empty" if n >= 4 else ""), label(f"at_aw{n}_l", "at-awl") + panel(cls="at-awrow", children=(
            label(f"at_aw{n}_n", "at-awn") + label(f"at_aw{n}_v", "at-awv")))) for n in range(END_AWARDS)))
    # Close (at_e_close), an X over the card's top right: hud.so turns a click into `.lb` while
    # match.so holds the cursor. Shown only with `can-close` on at_end, so older servers never show it.
    close = '<Button id="at_e_close" class="at-eclose">' + label(cls="at-eclosex", text="×") + "</Button>"
    # One card as wide as its content (Leaderboard v5 on the HUD kit canvas): the result, the round
    # strip, the two teams side by side with a fixed name column, the awards, then what is next.
    hero = panel(cls="at-ehero", children=(
        panel("at_e_howbox", "at-howbox", label("at_e_how", "at-how"))
        + label("at_e_head", "at-ehead-text") + score + strip))
    teams = panel(cls="at-eteams", children=table("a") + table("b"))
    foot = panel(cls="at-efoot", children=label("at_e_where", "at-ewhere") + label("at_e_next", "at-enext"))
    flow = panel(cls="at-ecardflow", children=hero + teams + awards)
    card_ = panel("at_ecard", "at-ecard", panel(cls="at-ecol", children=flow + foot) + panel(cls="at-line") + close)
    return panel("at_end", "at-end", panel(cls="at-eblur") + card_)


def main():
    body = card() + mid() + end()
    xml = f"""<!--
  Auto Tournament HUD (generated by hud/tools/gen_kit.py: edit that, then run it).
  Design: https://claude.ai/artifact/Nnt5WzmHAQbt8bXpoYKv97
  m_strLayout = "panorama/layout/custom_game/at_kit.xml"
  Only Panel and Label; hittest="false" everywhere; the root has no id.
-->
<root>
	<styles>
		<include src="s2r://panorama/styles/custom_game/at_kit.vcss_c" />
	</styles>
	<Panel class="at-root" hittest="false">{body}</Panel>
</root>
"""
    OUT.write_text(xml.replace("><", ">\n<"), encoding="utf-8")
    print(f"wrote {OUT}")


if __name__ == "__main__":
    main()
