# Handover — the cache positions display

Status as of 2026-10-06. Branch `main`, HEAD `c41686f8`.

One commit is in. One feature is finished, builds, and is **uncommitted**, because
shipping it as it stands takes controls away from the player and that decision is
BJ's, not mine.

---

## 1. Done and committed — Snap left the expression matrix

`0b83a78a feat(expr): Snap is not something pressure drives`

BJ's decision, verbatim:

> "Keine Expression auf Snap. Cache bleibt autonom (z.B. kann ich per Snap das
> Settign wecheln bei aktiviertem Cache und manuell ein Snap-Sound in den cache
> bringen. Ergo kann cache auch als autonome struktur betrachtet werden). → Snap
> raus aus den Expression-Settings"

and the root he named:

> "Snap ist ein komplettes Setting, das daher auch seinen eigenen Cache brauchen
> würde. Ein Cache ist ja eine Einheit der Differenz selektierter Möglichkeiten
> eines Settings, das in jeweils 1 von 4 Snap aufgehoben ist."

**What went:** the Snap row in the Expression column, the bar's routing, the
per-note pass, the instrument-wide traversal with its mailbox, cancel serial and
forget flag, and the four Snap positions with everything that fed them
(`setSnapshotAudio`/`clearSnapshotAudio`, the generation and valid mask, the
second source stamp, the second built stamp, the ranged revoke bitmask, the
second `VoiceBarState`). Nothing travelled those positions any more, and each one
had been preparing all three engine forms on the build thread.

**What stayed:** the Snap bar itself (four buttons, long press stores, press
recalls patch and audio) and the hardware controller's snapshot press, both
untouched. `AftertouchTarget::Snap`, `kEntries[Snap]` and both parameters
(`aftertouch_amt_snap`, `expr_src_snap`) are still registered and now unread — a
DAW session stores parameter INDICES and a `.t5p` stores those keys, so dropping
them would re-point every patch saved since. `createParameterLayout` is untouched:
same parameters, same order.

**The rule that replaced `t != None`:** `AftertouchTarget::inExpressionMatrix(t)`,
with `kNumExprRows` counted by `countExprRows()` rather than written down. A bare
range loop over the enum would hand the retired entry a row back.

The Expression column has fifteen rows; the row height follows the count.

**Gates that went with the capability:** `test_mpe_parity` cases 84b (Snap travels
per note, audio half only) and 84c (two bars on one voice, the one that moved
wins). Their subject no longer exists.

**One leftover, named rather than hidden:** `atVoiceBarOwner_`'s tie rule survives
in `updateVoiceBarPositions` and is what keeps the shared landed index safe, but
with one claimant left no test can distinguish two. Recorded in
`docs/MPE_MIGRATION_PARITY.md` §5d, which also carries both of BJ's sentences
verbatim.

---

## 2. Finished, builds, NOT committed — the cache positions display

BJ's specification, verbatim, from the sketch round:

> "Ok, miminal wäre: Linkes drittel, die Wellen untereinander statisch angezeigt;
> rechte 2 Spalten, 16 Felder, Anzeige der jeweils abgespielten Wave pro Voice als
> "W1" W1→W2" "W3", "W3<-W2" (das hätte schönen digitalen Retro-Charakter nur
> diese Kürzel anzuzeigen, und stresst nicht so sehr. Zudem würde man die
> Stimmenbeegung sehen."

and his criterion: *"Lass die Frage der UI-CPU-Last entscheiden."*

The sketch he approved was delivered in the session and is not on disk any more. It
showed exactly the layout described below, plus four `S1`..`S4` rows under the
sixteen takes; those went with §1 and the built version has only the sixteen.

### Files

Uncommitted, all of it:

| File | State |
|---|---|
| `src/gui/CachePositionsDisplay.h` | new, untracked |
| `src/gui/CachePositionsDisplay.cpp` | new, untracked |
| `src/PluginProcessor.h` | modified |
| `src/PluginProcessor.cpp` | modified |
| `src/gui/SynthPanel.h` | modified |
| `src/gui/SynthPanel.cpp` | modified |
| `CMakeLists.txt` | modified (one source line) |

`docs/CachePositionsDisplay.md` is untracked and is **not from this work** (dated
2026-09-10). It is thin and partly wrong — it calls the right-hand cells
"voice-specific metrics" when they are the short codes above. Either correct it or
remove it; do not commit it as a description of this component.

### How it works

**Left third** — the cache takes stacked, one thin peak-waveform strip per take
with a monospace `W1`..`W16` label. A row at least one sounding voice is playing is
drawn in the accent colour; the rest muted. The strips are rendered once into a
`juce::Image` and rebuilt only in `setPositions()`/`resized()`.

**Right two thirds** — sixteen cells, 2 columns × 8 rows, each with a `v01`..`v16`
tag and a code: `—`, `W7`, or `W7 → W8` while the voice is crossfading.

**The publication path, which is the whole reason the CPU cost is acceptable:**

`T5ynthProcessor::publishVoicePositions()` runs on the audio thread, once per
block, on the line immediately after `updateAftertouchTraversal(bp)` — not inside
it, because that function has early returns and `atVoicePosIdx_` is written after
some of them. It writes `voicePosPublish_[v]`, one `std::atomic<uint32>` per voice,
and only when the value changes. No allocation, no lock, no `juce::String`, no
clock read.

Encoding: bits 0–7 CURRENT (`0xFF` = voice not sounding, `0` = the instrument-wide
master, `1..16` = cache position + 1), bits 8–15 PREVIOUS in the same encoding,
bits 16–31 unused and zero.

`voicePosLatched_` sits between `atVoicePosIdx_` and that word on purpose, and the
reason is worth keeping: `updateVoiceHandChanges` resets `atVoicePosIdx_` to -1 on
every release, pedal hold and hand-off — that is aftertouch bookkeeping, not a
statement about what the voice is sounding — so a direct read would report
"master" for a note's whole release tail whatever take it is actually fading out.
The latch clears on a genuine (re)trigger (`triggerEpoch` moved) and on a real
hand-back in `forgetPositionIndices`, where it clears unconditionally for every
voice because `clearAllVoiceEngineMasters` re-points sounding voices the guard
above it never sees.

Second feed: `inferenceCacheLoadedIndex_`, set to -1 at the top of
`loadGeneratedAudio` (any fresh sound is not a take) and re-stamped to `index` at
the end of `playInferenceCacheEntry`.

**The GUI side** lives entirely in the existing 30 Hz `SynthPanel::timerCallback()`
— no new timer. It rebuilds the strips only when
`getInferenceCacheGeneration()` moves, reads sixteen atomics per tick, and calls
`setVoiceState` only for voices whose word changed; the component then repaints the
one cell and, when a row's highlight flips, that one row. Nothing full-card per
frame. All of it is skipped while the card is not visible.

The crossfade arrow runs on a per-voice tick countdown derived from the live Regen
XFade (`PID::driftCrossfade`) at 30 Hz, minimum one tick. Decrement-and-expire runs
before the new-word scan so a one-tick countdown still reaches `paint()`.

### Why it was built this way

Measured, not argued: `WaveformDisplay::tickScan()` already calls `repaint()` on the
whole component whenever the playhead moves more than half a pixel — up to 30×/s
while a note sounds, over a 166-line `paint()`. The positions grid is event-driven;
a cell changes only on a landing. It costs less than what is already on screen,
which is what answered BJ's criterion.

---

## 3. The blocking decision — the card collision

**This is why nothing is committed.**

The grid takes the whole waveform card. With it go P1/P2/P3, the lock button, and —
in the wavetable fan — the scan drag, because in fan mode `WaveformDisplay::mouseDown`
treats *any* press on the whole surface as a Scan drag. The `scanRow` slider is
parked off-screen in that layout branch precisely because the waveform draws the
scan instead, so it is no fallback either.

That is not dimming. It is unreachable, and
`feedback_disabled_controls_stay_editable` is explicit: dimmed means "has no
effect", never "not touchable".

There is no free placement. Overlaying only the upper part does not help: the
bracket hit test is x-only and accepts a press at any height, and in fan mode the
entire surface is the scan control.

The current gate, in `reconcileWaveformDisplayMode()`:

```cpp
const bool showPositions = ! isCsoundEngine && processorRef.isInferenceCacheFull();
cachePositions.setVisible(showPositions);
waveformDisplay.setVisible(! isCsoundEngine && ! showPositions);
```

Three ways out, with their costs:

1. **Leave it as built** — the grid appears whenever the cache is full. The markers,
   the lock and the fan's scan drag are gone for as long as the cache is on.
2. **Only while something sounds** — at rest the waveform card returns with all its
   controls. Loses nothing permanently, but the card flips on every note and the
   markers are still out of reach while a key is down.
3. **A small toggle on the card** — costs one UI element, loses nothing.

**My recommendation is 3.** It is the only one under which nothing becomes
unreachable, and the card already carries an element of exactly that kind in the
lock button. It needs BJ's word because `Never add UI elements not requested`
otherwise forbids it.

Whichever he picks, it is one line in `reconcileWaveformDisplayMode()` plus, for 3,
a small button and its hit handling. Everything else is finished.

---

## 4. Two smaller open points

- **Voice counts above 16.** `VoiceManager::MAX_VOICES` is 128 and the Voice Count
  control goes to 64 and 128. BJ's specification says sixteen fields, so sixteen
  is what was built; at those settings voices 17+ sound and have no cell. Not a
  defect against the specification — a limit worth a decision if he ever plays up
  there.
- **`—` carries two meanings.** "Voice is silent" and "voice is sounding but the
  loaded sound is not a known cache take" (which is the state right after any
  GENERATE, and again after anything that re-runs `loadGeneratedAudio` on already
  loaded audio, e.g. an HF Boost toggle). Only the cell background separates them.
  A fourth glyph would fix it and would be an addition past the specification.
- **A voice steal or a mono retrigger can show a brief false crossfade arrow**, one
  Regen XFade long. The reported position is right; only the animation over-fires.
  A clean fix wants a bit in the word's reserved upper half.

---

## 5. Leftovers in the working tree

Not mine to delete — `feedback_no_destructive_rm` — so they are listed for BJ:

Five offline-tool binaries sit in the **repository root**, ~79 MB in total, and
**none of them is gitignored**, i.e. all five are one `git add -A` away from being
committed:

```
audition_sampler_follow  measure_at_gestures  repro_arp_edge_stuck
test_mpe_parity          test_rt_alloc
```

They are build artifacts, not user data, so no data rule is breached — but they
must not land in a commit. Either remove them:

```bash
cd /Users/joerissen/ai/t5ynth && rm -f audition_sampler_follow measure_at_gestures repro_arp_edge_stuck test_mpe_parity test_rt_alloc
```

or, better and once, add a rule that covers the class — `tools/build_offline_tool.sh`
writes to whatever outdir it is given, and the repo root is one typo away every
time.

The gate binaries belong in the session scratchpad, which is where the runs in §6
put them.

---

## 6. Verification state

The tree builds clean on `c41686f8` across Standalone, VST3, AU and CLAP.

All five gates were re-run on 2026-10-06 over the working tree as it stands —
`c41686f8` plus the uncommitted display — and all five are green:

| Gate | Result |
|---|---|
| `test_mpe_parity` | 443 checks, 0 failures |
| `audition_sampler_follow` | ALL PASS — the held-note Regen XFade invariant |
| `test_rt_alloc` | ALL PASS — covers the new audio-thread publish |
| `measure_at_gestures` | 0 violations |
| `repro_arp_edge_stuck` | 0 stuck notes |

Running them needs one thing that is easy to trip over: the tools link
`CsoundLib64`, whose install name is `@loader_path/../libs/…`, and dyld resolves
symlinks before computing `@loader_path`. So the binary has to sit in a directory
whose sibling `libs/` holds **real copies** of
`third_party/csound/macos-arm64/lib/*` — symlinks abort with
`Library not loaded`. Build with
`tools/build_offline_tool.sh <tool> <outdir>` **from the repository root** (the
script cds itself, but the outdir is taken relative to the caller).

The display itself was reviewed adversarially before this handover; the findings
that survived are §3 and §4.

**Not verified:** the thing BJ's own rule reserves for himself —
`feedback_test_only_in_built_synth`. Nobody has looked at this card in the built
standalone yet. It has never been seen on screen.

---

## 7. Where to pick up

1. Put §3 in front of BJ and get the gate condition decided. Nothing else blocks.
2. Build the standalone and let him look at the card — the retro character he asked
   for is the one thing no gate can check.
3. Commit as one concern: "the cache positions card shows which take each voice
   plays". The Snap removal is already its own commit and needs nothing.
4. Deal with §5 before any commit in this tree.
