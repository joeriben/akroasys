#!/usr/bin/env python3
"""A/B: the plucked wire on the head's `t5pluck`, whose length follows the pitch
while the note rings, against the body `plucked_wire` shipped until 2026-12-20.

BJ, 2026-12-19: "anscheinend funktioniert der pitch LFO nicht mit dem LRO: Pitch
ändert sich nur bei Neuanschlägen". Measured on his session's sound in the real
processor: the pitch bus reaches the orchestra at every block and a k-rate body
follows it; the plucked wire in that sound did not, because `wgpluck2` reads its
frequency at i-rate and the body could only hand it a new one by `reinit` at the
strike. The entry said so itself ("IT TAKES THE KEY AT THE START OF THE NOTE AND
THEN HOLDS IT"). So an LFO, a bend, a glide or an MPE finger on the pitch moved
the wire only at the next pluck.

METHOD AND SOURCE, written before the first orchestra line (CLAUDE.md,
Instrument Authoring rule 1):

  METHOD  the SAME method the incumbent implements: the Karplus-Strong plucked
          string with the Jaffe-Smith extensions, as a digital waveguide --
          one travelling wave round a loop of one period, a rigid nut that
          inverts, a bridge that inverts through a one-pole low-pass which is
          the string's only loss, the string released from a triangular
          displacement at the pluck point, and the output read at a pickup
          point (the sum of the two travelling waves there). What is new is
          only that the loop's length is a delay time read while the note
          sounds (`delayr`/`deltap3`/`delayw`), not a rail allocated at the
          strike.
  SOURCE  Kevin Karplus & Alex Strong, "Digital Synthesis of Plucked-String
          and Drum Timbres", Computer Music Journal 7(2), 1983; David A. Jaffe
          & Julius O. Smith, "Extensions of the Karplus-Strong Plucked-String
          Algorithm", same issue (the loop filter, the tuning of the loop by
          the filter's own phase delay, the pick-position comb); Julius O.
          Smith, Physical Audio Signal Processing, "The Ideal Plucked String"
          (the initial displacement as the content of the two rails). The
          incumbent's own numbers are read from Csound's `Opcodes/repluck.c`
          (wgpset/wgpluck): triangle of height 1 with its peak at `iplk`
          measured from the bridge, half of it in each rail; output = (upper +
          lower rail at `kpick`) * amp; bridge `state = state*r + x*(1 - r)`,
          then inverted; nut inverted; a rail shorter than 512 samples run
          s = ceil(512 / floor(sr / f)) times per sample with the pole rescaled
          to 1 - (1 - r) / s.
  WHAT IS DIFFERENT FROM `wgpluck2`  (the opcode and the reasons are in
          `backend/lco_write.py` above `_PLUCK_UDO`; the copy this folder was
          rendered with is written beside the takes as `t5pluck_udo.orc`)
          1. The period is read at k-rate, so the pitch bus bends a ringing
             note. The strike is the change of `ktrig`; no `reinit`.
          2. The loop is one period less the bridge filter's phase delay at
             the fundamental, computed from its own pole (atan2(p sin w,
             1 - p cos w) / w, the form `t5bow` uses). `wgpluck2` truncates its
             rails to whole samples and leaves the filter's delay in the loop:
             9 cents flat at 440 Hz, 26 at 880, 63 at 1760 at 176400.
          3. The bridge takes per trip round the loop what `wgpluck2`'s takes
             at 176400, at every engine rate, steps of s included; the pole
             that does so is solved for in closed form. The wire rings the
             same length at every oversampling setting, and at 176400 the
             length the incumbent rings.
          4. The detuning across `refl` that the incumbent has is kept, in the
             BODY and not in the opcode: the difference between the one-pole's
             delay at refl and at 0.78, refl / (1 - refl) samples at 176400.
             On the note at 0.78, sharp below, flat above -- the same interval
             across the axis, around another zero.
  THE SAME  pluck point 0.25 from the bridge, amplitude 0.7, the `refl` and
          `pick` axes with their ranges, no dcblock.
  NOT CLAIMED  no stiffness (the partials are harmonic but for the bridge
          filter's dispersion), no second polarisation, no body.

RULE 4 -- comparison first, code second: the incumbent was rendered from the
built library before the new body existed, and its body is kept verbatim as
`nearest_existing_body.orc`, which is where `--side nearest_existing` reads it
now that the library carries the new one. `--side new` renders the library's
`plucked_wire` as built. Rendered at 176400 (the plugin's default 4x), 4 s after
a 0.5 s preroll: four held notes (A2 / A3 / A4 / A5), then A3 under a 5.5 Hz
vibrato of +-50 cents that starts with the note, and A3 bent up two semitones
over its first second. The last two are where the two sides must differ.
Levelled to the incumbent per take, then one gain over all files.

    .venv/bin/python tools/lco_ab_plucked_follow.py --side nearest_existing
    .venv/bin/python tools/lco_ab_plucked_follow.py --side new
    .venv/bin/python tools/lco_ab_plucked_follow.py --measure

`--measure` prints the figures the entry states, both sides side by side: the
tuning and the time to fall 20 dB at the three `refl` anchors, the partials at
the `pick` anchors, the peak. A diagnosis through the real head, offline; it
decides nothing about the sound.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
import soundfile as sf

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "tools"))
sys.path.insert(0, str(REPO / "backend"))
import lco_measure as M  # noqa: E402
import lco_write as W  # noqa: E402

OUT = REPO / "tools" / "lco_ab_plucked_follow"
DUR = 4.0
PREROLL = 0.5
RATE = 176400
SIDES = ("nearest_existing", "new")

# (file tag, asked frequency, the k-rate expression that drives the pitch)
TAKES = [
    ("A2_110hz", 110.0, None),
    ("A3_220hz", 220.0, None),
    ("A4_440hz", 440.0, None),
    ("A5_880hz", 880.0, None),
    ("A3_vibrato_5p5hz_50c", 220.0,
     "= 220 * 2 ^ ((50 / 1200) * sin(6.283185307 * 5.5 * (timeinsts() - {pre})))"),
    ("A3_bend_up_2st_in_1s", 220.0,
     "= 220 * 2 ^ ((2 / 12) * limit((timeinsts() - {pre}), 0, 1))"),
]

UDO_FILE = OUT / "t5pluck_udo.orc"
OLD_FILE = OUT / "nearest_existing_body.orc"


def incumbent() -> str:
    """The body `plucked_wire` shipped from 2026-07-26 to 2026-12-20 (434e6060,
    71b50293), verbatim. Read from the file because the library no longer has it."""
    return OLD_FILE.read_text()


def challenger() -> str:
    lib = json.loads((REPO / "backend" / "lco_library.json").read_text())
    return [x for x in lib["instruments"] if x["key"] == "plucked_wire"][0]["code"]


def _render(body: str, freq: float, kfreq_expr: str | None, dur: float = DUR):
    """`lco_measure.render`, with the pitch driven by an expression."""
    csd = M.scaffold(body, dur, freq, None, PREROLL)
    if kfreq_expr:
        csd = M._sub(csd, f"  kfreqraw = {freq}\n",
                     "  kfreqraw " + kfreq_expr.format(pre=PREROLL) + "\n",
                     "pitch expression")
    d = Path(tempfile.mkdtemp())
    try:
        (d / "x.csd").write_text(csd)
        command = M._csound_command()
        r = subprocess.run(command + ["-W", "--format=float", f"-o{d / 'o.wav'}",
                                      "-m0", "-d", str(d / "x.csd")],
                           capture_output=True, text=True, timeout=900,
                           env=M._csound_env(command))
        if r.returncode != 0:
            err = re.sub(r"\x1b\[[0-9;]*m", "", r.stderr)
            raise SystemExit("csound: " + err.strip()[-1200:])
        y, _ = sf.read(d / "o.wav")
        if y.ndim > 1:
            y = y[:, 0]
        if not np.isfinite(y).all():
            raise SystemExit("NaN/Inf")
        return y[M.preroll_edge(PREROLL):]
    finally:
        shutil.rmtree(d, ignore_errors=True)


def render(side: str) -> None:
    M.SR = RATE
    body = incumbent() if side == "nearest_existing" else challenger()
    OUT.mkdir(parents=True, exist_ok=True)
    if side == "new":
        # What this side was rendered with, beside the takes: the library's body
        # and the head's opcode as they stood at the render.
        (OUT / "new_body.orc").write_text(body if body.endswith("\n") else body + "\n")
        UDO_FILE.write_text(W._PLUCK_UDO.lstrip("\n"))
    raw = {}
    for tag, f, expr in TAKES:
        y = _render(body, f, expr)
        raw[tag] = y
        line = (f"{side:17} {tag:22} rms={M.rms_db(y):7.2f} dB  "
                f"peak={float(np.max(np.abs(y))):.3f}")
        if expr is None:
            line += (f"  f0={M.f0(y):8.2f} ({M.cents(M.f0(y), f):+6.1f} c)  "
                     f"cent={M.centroid_audible(y):8.1f}")
        print(line)
    np.savez(OUT / f"{side}.npz", **raw)


def write_wavs() -> None:
    sides = {s: np.load(OUT / f"{s}.npz") for s in SIDES
             if (OUT / f"{s}.npz").exists()}
    out, matched = {}, {}
    for tag, _, _ in TAKES:
        a = sides["nearest_existing"][tag]
        rms_a = float(np.sqrt(np.mean(a * a)))
        for s in sides:
            b = sides[s][tag]
            g = rms_a / float(np.sqrt(np.mean(b * b)))
            out[(s, tag)] = b * g
            matched.setdefault(s, {})[tag] = round(20 * float(np.log10(g)), 2)
    for s, per in matched.items():
        if s != "nearest_existing":
            print(f"{s}: matched to the incumbent by "
                  + ", ".join(f"{n} {d:+.2f} dB" for n, d in per.items()))
    top = max(float(np.max(np.abs(y))) for y in out.values())
    g = min(1.0, 0.98 / top)
    print(f"one gain over all {len(out)} files: {20 * np.log10(g):+.2f} dB "
          f"(loudest peak was {top:.3f})")
    for (side, tag), y in out.items():
        sf.write(OUT / f"{side}__{tag}.wav", y * g, RATE, subtype="PCM_24")
    (OUT / "levels.json").write_text(json.dumps(
        {"rate": RATE, "preroll_s": PREROLL, "seconds": DUR,
         "match_db": matched,
         "common_gain_db": round(20 * float(np.log10(g)), 2)}, indent=1))


def _with(body: str, name: str, value: float) -> str:
    """The body with one axis line set, both sides spelling it the same way."""
    out, n = re.subn(rf"^(k{name}\s*=\s*)[0-9.]+", rf"\g<1>{value}", body,
                     count=1, flags=re.MULTILINE)
    if n != 1:
        raise SystemExit(f"no `k{name} = <number>` line in the body")
    return out


def _cents(y, f: float) -> float:
    """The fundamental's peak in a long zero-padded spectrum of the note's start,
    read over a window short enough that the note is still there."""
    t1 = 0.5 if f < 800 else (0.12 if f < 1500 else 0.05)
    seg = y[int(0.02 * RATE):int(t1 * RATE)]
    n = 1 << 22
    mag = np.abs(np.fft.rfft(seg * np.hanning(len(seg)), n))
    fr = np.fft.rfftfreq(n, 1 / RATE)
    band = np.where((fr > f * 0.85) & (fr < f * 1.07))[0]
    i = band[int(np.argmax(mag[band]))]
    a, b, c = np.log(mag[i - 1]), np.log(mag[i]), np.log(mag[i + 1])
    peak = fr[i] + 0.5 * (a - c) / (a - 2 * b + c) * (fr[1] - fr[0])
    return float(1200 * np.log2(peak / f))


def _fall20(y) -> float:
    """Seconds until a 20 ms rms has fallen to a tenth of its first value."""
    n = int(0.02 * RATE)
    env = np.array([np.sqrt(np.mean(y[i:i + n] ** 2))
                    for i in range(0, len(y) - n, n // 4)])
    below = np.where(env < env[:8].max() * 0.1)[0]
    return float(below[0] * 0.005) if len(below) else float("inf")


def _partials(y, f: float, count: int = 6):
    """Partials 2..count in dB against the first, over the first half second."""
    seg = y[int(0.02 * RATE):int(0.52 * RATE)]
    mag = np.abs(np.fft.rfft(seg * np.hanning(len(seg))))
    fr = np.fft.rfftfreq(len(seg), 1 / RATE)
    lv = [20 * np.log10(mag[(fr > f * k * 0.97) & (fr < f * k * 1.03)].max() + 1e-12)
          for k in range(1, count + 1)]
    return [x - lv[0] for x in lv[1:]]


def measure() -> None:
    M.SR = RATE
    old, new = incumbent(), challenger()
    print(f"at {RATE}, through the real head; incumbent | new")
    print("\ntuning in cents, and seconds to fall 20 dB")
    for refl in (0.70, 0.78, 0.85):
        for f in (110.0, 220.0, 440.0, 880.0, 1760.0):
            dur = 26.0 if f < 400 else (8.0 if f < 800 else 2.0)
            ya = _render(_with(old, "refl", refl), f, None, dur)
            yb = _render(_with(new, "refl", refl), f, None, dur)
            print(f"  refl {refl:.2f} {f:6.0f} Hz   {_cents(ya, f):+7.1f} | {_cents(yb, f):+7.1f} c"
                  f"   {_fall20(ya):7.3f} | {_fall20(yb):7.3f} s", flush=True)
    print("\npartials 2..6 against the first (220 Hz, first half second), and the peak in dB")
    for pick in (0.25, 0.31, 0.33, 0.35):
        ya = _render(_with(old, "pick", pick), 220.0, None)
        yb = _render(_with(new, "pick", pick), 220.0, None)
        print(f"  pick {pick:.2f}  " + " ".join(f"{x:6.1f}" for x in _partials(ya, 220.0))
              + "  |  " + " ".join(f"{x:6.1f}" for x in _partials(yb, 220.0))
              + f"    peak {20 * np.log10(np.abs(ya).max()):6.2f} | "
                f"{20 * np.log10(np.abs(yb).max()):6.2f}", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    what = ap.add_mutually_exclusive_group(required=True)
    what.add_argument("--side", choices=SIDES)
    what.add_argument("--measure", action="store_true",
                      help="print the entry's figures for both sides; renders no file")
    args = ap.parse_args()
    if args.measure:
        measure()
        return
    render(args.side)
    if all((OUT / f"{s}.npz").exists() for s in SIDES):
        write_wavs()


if __name__ == "__main__":
    main()
