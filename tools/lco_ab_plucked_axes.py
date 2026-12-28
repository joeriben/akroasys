#!/usr/bin/env python3
"""Listening comparison: how far the plucked wire's two axes can be opened.

BJ, 2026-12-28, on the parameter page of `plucked_wire`: "plucked_wire: ok, aber die
ausprägungen sidn insgesamt schwach und zwischen hollow und round höre ich ohne
kopfhörer kaum einen unterschied".

WHAT SHIPS, measured at 176400 through the real head. `pick` runs from 0.25 to 0.35 and
its anchors `hollow` and `round` are 0.33 and 0.35: the second partial of a 220 Hz note
differs by 1.0 dB between them, and the third, where they do differ, is 35 dB down at
the one and 69 at the other. The output is the string's DISPLACEMENT, whose partials
fall with 1/n^2. `refl` is the pole of the bridge's low-pass and nothing else, and a
low-pass takes next to nothing out of a low fundamental: three seconds into a 110 Hz
note `ringing` and `dry` are 0.8 dB apart.

METHOD AND SOURCE, written before the first orchestra line (CLAUDE.md, Instrument
Authoring rule 1). The string stays the one that ships (Karplus-Strong / Jaffe-Smith,
`t5pluck`). Three things around it are varied, each published:

  RING    a second, frequency-independent loss once per trip round the loop,
          rho = 0.001 ^ (1 / (f * t60)). Jaffe & Smith, CMJ 7(2), 1983, the decay-
          shortening factor; in this form in Julius O. Smith, "Making Virtual Electric
          Guitars and Associated Effects Using Faust", "One-Zero String Damping Filter".
          It shortens a note by the same number of seconds at every pitch and does not
          touch the tuning.
  PLACE   the pick-position comb over the half string, 0 to 1/2 (ibid., "Pick-Position
          Comb Filter", whose slider spans exactly that). 1/2 removes the even partials.
  SPREAD  by commutation of linear elements (Smith, Physical Audio Signal Processing,
          "Equivalent Forms") a wire released right at its end and heard at x has the
          partials sin(n pi x) / n, which are those of a wire plucked at x and heard as
          the FORCE ON ITS BRIDGE. `wgpluck2`'s own pluck-point argument does it: 0.03
          in place of 0.25.
  LEVEL   derived, not fitted. `opened`: a displacement comb at x scales the fundamental
          with sin(pi x), close to 4 x (1 - x); its inverse, relative to the default, is
          the gain. `bridge`: plucks of equal ENERGY (h^2 / (x (1 - x)) constant) give a
          bridge force of equal rms, which is the gain sqrt(x (1 - x)) inverted.
  TUNING  the shipped body's `klag` line, which detunes the wire away from refl 0.78, is
          left out of both candidates. At 0.78 it is zero.

SIDES   today   the library's body of 2026-12-20 to 2026-12-28 at its shipped anchors.
        opened  the same wire, same sound at the default, the axes opened.
        bridge  the wire heard at the bridge; its default is brighter than today's.

VERDICT, BJ, 2026-12-28: "plucked_wire in dieser Form akzeptiert.", and asked which column:
"die letzten beiden. Ich dachte das wäre die neu parametrisierten." Both are now ONE entry:
`plucked_wire` with `bridge` at 0 is `opened`, with `bridge` at 1 it is `bridge`, on the
head's own `t5pluck`. What was heard is kept beside the takes, an opcode and a body per side,
and the sides are rendered from those files, so that the page stays the page he heard.
`--built` renders the library's entry at the same settings and compares it with them.

Six notes A2 E3 A3 C4 E4 A4, each held to
the end of the clip, and the A3 alone. Every side carries ONE gain, set at its default,
so the axes keep whatever level they move.

    .venv/bin/python tools/lco_ab_plucked_axes.py --side today|opened|bridge   # renders
    .venv/bin/python tools/lco_ab_plucked_axes.py --page                       # wavs + index.html
    .venv/bin/python tools/lco_ab_plucked_axes.py --built                      # library against heard
"""
from __future__ import annotations

import argparse
import html
import json
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np
import soundfile as sf
from scipy.signal import resample_poly

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "tools"))
sys.path.insert(0, str(REPO / "backend"))
import lco_ab_plucked_follow as A  # noqa: E402
import lco_measure as M  # noqa: E402
import lco_write as W  # noqa: E402

OUT = REPO / "tools" / "lco_ab_plucked_axes"
RATE = A.RATE
DUR = 6.0
STEP = 0.35
NOTES = [110.0, 164.814, 220.0, 261.626, 329.628, 440.0]
NEVER = 100000.0        # seconds: no loss beyond the bridge's own

# anchor -> the axis values it sets, and what the page says about it
SIDES = {
    "today": {
        "default": dict(refl=0.78, pick=0.31),
        "ringing": dict(refl=0.70, pick=0.31),
        "dry": dict(refl=0.85, pick=0.31),
        "wiry": dict(refl=0.78, pick=0.25),
        "hollow": dict(refl=0.78, pick=0.33),
        "round": dict(refl=0.78, pick=0.35),
    },
    "opened": {
        "default": dict(refl=0.78, pick=0.31, ring=NEVER),
        "ringing": dict(refl=0.55, pick=0.31, ring=NEVER),
        "dry": dict(refl=0.78, pick=0.31, ring=0.6),
        "wiry": dict(refl=0.78, pick=0.05, ring=NEVER),
        "hollow": dict(refl=0.78, pick=0.50, ring=NEVER),
    },
}
SIDES["bridge"] = SIDES["opened"]


def udo(side: str) -> str:
    """The opcode the side was heard with: `t5pluck` of 2026-12-20 for `today`; the other
    two add a loss per trip (`kt60`) and, for `bridge`, a pluck point of 0.03."""
    return (OUT / f"{side}_udo.orc").read_text()


def body(side: str, anchor: str) -> str:
    b = (OUT / f"{side}_body.orc").read_text().rstrip("\n")
    for name, value in SIDES[side][anchor].items():
        b = A._with(b, name, value)
    return b


def built(side: str, anchor: str) -> str:
    """The library's entry at the settings that are this side's anchor."""
    import lco_axis_probe as P
    b, v = A.challenger(), SIDES[side][anchor]
    for name, value in (("refl", v["refl"]), ("pick", v["pick"]),
                        ("damper", 1.0 if v["ring"] < NEVER else 0.0),
                        ("bridge", 1.0 if side == "bridge" else 0.0)):
        b = P.with_axis(b, name, value)
    return b


def compare() -> None:
    M.SR = RATE
    W._HEAD = W._HEAD.replace(W._PLUCK_UDO, W._PLUCK_UDO + "".join("\n" + udo(s) for s in SIDES))
    jobs = [(s, a, f) for s in ("opened", "bridge") for a in SIDES[s] for f in (110.0, 220.0, 440.0)]

    page_db = json.loads((OUT / "levels.json").read_text())["side_gain_db"]

    def one(j):
        heard, now = (A._render(b(j[0], j[1]), j[2], None, 2.0) for b in (body, built))
        g = float(np.sqrt(np.mean(now ** 2) / np.mean(heard ** 2)))
        rest = float(np.sqrt(np.mean((now / g - heard) ** 2) / np.mean(heard ** 2)))
        return (f"{j[0]:7}{j[1]:8}{j[2]:5.0f} Hz  level against the page "
                f"{20 * np.log10(g) - page_db[j[0]]:+5.2f} dB  "
                f"difference at equal level {20 * np.log10(rest + 1e-15):7.1f} dB")
    with ThreadPoolExecutor(5) as ex:
        for line in ex.map(one, jobs):
            print(line, flush=True)


def render(side: str) -> None:
    M.SR = RATE
    OUT.mkdir(parents=True, exist_ok=True)
    W._HEAD = W._HEAD.replace(W._PLUCK_UDO, W._PLUCK_UDO + "\n" + udo(side))
    jobs = [(a, i) for a in SIDES[side] for i in range(len(NOTES))]
    one = lambda j: A._render(body(side, j[0]), NOTES[j[1]], None, DUR - j[1] * STEP)
    with ThreadPoolExecutor(5) as ex:
        got = dict(zip(jobs, ex.map(one, jobs)))
    out = {}
    for a in SIDES[side]:
        mix = np.zeros(int(DUR * RATE))
        for i, f in enumerate(NOTES):
            y, at = got[(a, i)], int(i * STEP * RATE)
            n = min(len(y), len(mix) - at)
            mix[at:at + n] += y[:n]
        out[f"{a}__phrase"], out[f"{a}__A3"] = mix, got[(a, 2)]
        peak = max(float(np.abs(got[(a, i)]).max()) for i in range(len(NOTES)))
        fall = " ".join(f"{A._fall20(got[(a, i)]):5.2f}" for i in (0, 2, 5))
        tune = " ".join(f"{A._cents(got[(a, i)], NOTES[i]):+5.1f}" for i in (0, 2, 5))
        part = " ".join(f"{x:6.1f}" for x in A._partials(got[(a, 2)], 220.0, 8))
        print(f"{side:7}{a:8} rms {20 * np.log10(np.sqrt(np.mean(mix ** 2))):6.1f} dB  one-note peak {peak:.2f}"
              f"  s to -20 dB A2/A3/A4 {fall}  cents {tune}  A3 partials 2..8 {part}", flush=True)
    np.savez(OUT / f"{side}.npz", **out)


ROWS = [("default", "Vorgabe", "der Klang, den du mit „ok“ gehört hast; am Steg ist er heller"),
        ("ringing", "ringing", "lange klingend"), ("dry", "dry", "kurz, abgedämpft"),
        ("wiry", "wiry", "drahtig"), ("hollow", "hollow", "hohl"), ("round", "round", "rund")]
COLS = [("today", "Heute", "so, wie es im Synth ist"),
        ("opened", "Weiter geöffnet", "gleicher Klang in der Vorgabe, Regler mit größerem Weg"),
        ("bridge", "Am Steg gehört", "mehr Obertöne im ganzen Klang, Regler mit größerem Weg")]


def page() -> None:
    raw = {s: dict(np.load(OUT / f"{s}.npz")) for s in SIDES}
    ref = np.sqrt(np.mean(raw["today"]["default__phrase"] ** 2))
    gain = {s: ref / np.sqrt(np.mean(raw[s]["default__phrase"] ** 2)) for s in SIDES}
    low = {(s, k): resample_poly(y * gain[s], 1, RATE // 44100) for s in SIDES for k, y in raw[s].items()}
    fade = np.linspace(1.0, 0.0, 44100 // 4)          # the clip ends while the wire still rings
    for y in low.values():
        y[-len(fade):] *= fade
    top = max(float(np.abs(y).max()) for y in low.values())
    for (s, k), y in low.items():
        sf.write(OUT / f"{s}__{k}.wav", y * 0.95 / top, 44100, subtype="PCM_24")
    (OUT / "levels.json").write_text(json.dumps(
        {"side_gain_db": {s: round(20 * float(np.log10(g)), 2) for s, g in gain.items()},
         "common_gain_db": round(20 * float(np.log10(0.95 / top)), 2)}, indent=1))
    t = []
    for what, title in (("phrase", "Sechs Töne nacheinander, alle gehalten (A2 E3 A3 C4 E4 A4)"),
                        ("A3", "Ein einzelner Ton (A3)")):
        t.append(f"<h2>{title}</h2><table><tr><th></th>" + "".join(
            f"<th>{n}<small>{html.escape(d)}</small></th>" for _, n, d in COLS) + "</tr>")
        for a, n, d in ROWS:
            cells = "".join(
                f"<td><audio controls preload=none src='{s}__{a}__{what}.wav'></audio></td>" if a in SIDES[s]
                else "<td class=same>entspricht hier der Vorgabe</td>" for s, _, _ in COLS)
            t.append(f"<tr><th>{n}<small>{html.escape(d)}</small></th>{cells}</tr>")
        t.append("</table>")
    (OUT / "index.html").write_text(
        "<!doctype html><html lang=de><meta charset=utf-8><title>Gezupfte Saite: stärkere Ausprägungen</title>"
        "<style>body{font:16px/1.45 system-ui;margin:2rem;max-width:1180px;color:#1b1b1b;background:#fff}"
        "table{border-collapse:collapse;width:100%}th,td{border-top:1px solid #ccc;padding:.55rem .6rem;text-align:left;"
        "vertical-align:top}small{display:block;font-weight:400;color:#555}audio{width:270px}.same{color:#555}</style>"
        "<h1>Gezupfte Saite: stärkere Ausprägungen</h1><p>Spaltenweise hören: wie weit liegen die Ausprägungen "
        "auseinander? Zeilenweise: welcher Klang gefällt? Jede Spalte ist als Ganzes gleich laut gestellt, die "
        "einzelnen Ausprägungen nicht.</p>" + "".join(t) +
        "<script>document.addEventListener('play',e=>document.querySelectorAll('audio').forEach("
        "a=>{if(a!==e.target)a.pause()}),true)</script></html>", encoding="utf-8")
    print(OUT / "index.html")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    what = ap.add_mutually_exclusive_group(required=True)
    what.add_argument("--side", choices=tuple(SIDES))
    what.add_argument("--page", action="store_true")
    what.add_argument("--built", action="store_true")
    args = ap.parse_args()
    if args.built:
        compare()
    elif args.page:
        page()
    else:
        render(args.side)


if __name__ == "__main__":
    main()
