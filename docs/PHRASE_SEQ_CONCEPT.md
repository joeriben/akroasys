# Phrase Sequencer — Concept

Status: concept 2026-11-13; engine, params, persistence, transfers and the
Phrase UI (§4) implemented 2026-11-14, shipped in v3.2.0-beta.0 with one Part
at a time. Since 2026-12-29 the four Parts play together (§3.5, §5) and the
phrase view shows notes only (§4). Where the implementation settled a point
differently from the first draft, this text says what was built.
`GenerativeSequencer` is unchanged.

## 1. Purpose

A third sequencer mode for musicians who work in conventional electronic
idioms (techno, house, electro, trance, synth-pop, ambient with a pulse).
The mode switch becomes **Step | Phrase | Gen**, ordered by how much the
musician hands over:

| Mode   | Use case, in the musician's words |
|--------|-----------------------------------|
| Step   | "I write the pattern." |
| Phrase | "I want a bass line / riff / lead / stab that loops, fits my chords, varies at phrase ends, and sits in my DAW's bar structure." |
| Gen    | "I want an evolving, polymetric ensemble that I steer but do not control." |

Name: **Phrase**, because the organising principle of the mode is the phrase
(bar → 4/8/16-bar phrase), and the word means the same thing to a producer
and to a theory book.

## 2. Why Gen does not serve this use case

Read from `GenerativeSequencer.cpp`. Everything in Gen changes on the cycle
level, and there is no level above the cycle:

- Turing mutation moves notes ±1–4 scale degrees every cycle.
- Pulses, rotation and step count drift (pendulums over 8-cycle windows).
- The pitch field (pc-set) drifts / transforms / pivots every *Cyc* cycles.
- Strands run at different division multipliers (polymeter).
- Metric elasticity (rubato) and stage panning move timing and stereo.
- Pitch is a walk through a scale or pc-set. There is no chord and no
  distinction between a structural tone and an embellishing one.

All of that is Gen's point. Phrase replaces each of these with its
conventional counterpart: bar and phrase hierarchy, literal repetition,
change at phrase boundaries, and pitch organised by harmonic function.

## 3. Music-theoretical model

### 3.1 Meter

- 4/4 bar grid. The shared Division sets the step resolution:
  steps per bar = 1/16 → 16, 1/8 → 8, 1/4 → 4, 1/2 → 2, 1/1 → 1.
- **Metric weight** of a position = the number of metrical levels (bar,
  half bar, beat, 8th, 16th) on which it is a beat — the metrical grid of
  Lerdahl & Jackendoff (1983). On the 16th grid, position p (0-based):

  | p | 0 | 8 | 4, 12 | 2, 6, 10, 14 | odd |
  |---|---|---|-------|--------------|-----|
  | w | 4 | 3 | 2     | 1            | 0   |

  i.e. w(p) = number of trailing zero bits of p, w(0) = 4. Coarser divisions
  map their positions onto the 16th grid (p16 = p · 16 / stepsPerBar).
- No rubato, no step/pulse drift, no polymeter, no auto-panning. Shuffle
  (shared) applies, because swing is part of the groove.

### 3.2 Structural and embellishing pulses

Which pulses carry the harmony is decided by a time-span reduction
(Lerdahl & Jackendoff 1983, ch. 6–7):

- The bar is cut into **spans**. Span length depends on the Part (§3.5):
  beat for Bass and Riff, half bar for Lead; for Stab every pulse is
  structural.
- In each span, the **head** is the pulse with the highest metric weight;
  ties go to the longer duration until the next pulse (metrical preference
  for long events), then to the earlier one (preference for early strong
  beats).
- Heads are structural → chord tones. All other pulses are embellishments.
- A span without a pulse has no head.

The rule is relative to the pattern, not to the absolute grid. Worked
case: an offbeat bass (Euclid 16/4, rotation 2 → pulses on 2, 6, 10, 14)
has exactly one pulse per beat-span, so every offbeat is a head and plays
a chord tone — as an offbeat bass should. A 16th run in one beat gets its
chord tone on the beat and passing/neighbour tones in between.

### 3.3 Harmony

Three sources, selected per patch:

- **Pedal** (default): one chord on the tonic for the whole phrase. The
  normal case in techno and house.
- **Keys**: held keys define the chord. Held pitch classes are the chord
  members, the lowest held note is the root. The chord latches until the
  next chord is played; a change takes effect on the next beat. In this
  source the keys are control input and do not sound themselves.
- **Chords**: a chord loop of 1–4 slots, each slot a scale degree, one
  harmonic rhythm for all slots (1, 2 or 4 bars per chord). Changes happen
  only on bar boundaries.

No progression library ships with the mode — no stock pop progressions
(consistent with the devlog's "keine 1625-Klischees", 2026-04-24). The
musician sets the degrees or plays the chords.

**Chord construction** from the shared Scale (global `scaleRoot` /
`scaleType`, the same params Gen uses):

- Heptatonic scales: stack alternate scale steps (diatonic triads; with
  Ext = 7 also the seventh). Slots are displayed as roman numerals whose
  case and accidentals follow from the scale (aeolian: i, ii°, ♭III, iv,
  v, ♭VI, ♭VII). On some degrees of the exotic heptatonics the 7th step
  above is a major sixth (double harmonic iii: E–G–B–D♭); under Ext 7 the
  slot names it, iii6, as the phrase view does (Em6).
- Other scales (pentatonic, hexatonic, …): for each member take the scale
  tone inside its tertian band above the root (third 3–4 semitones, fifth
  6–8, seventh 10–11). If two qualify, the fifth prefers 7, third and
  seventh prefer the lower. If none qualifies, the member is omitted
  (open voicing). Example: A minor pentatonic on A gives A–C–E (Ext 7:
  A–C–E–G); on D there is no third, so it becomes D–A (Ext 7: D–A–C).
  The slot's label names what is left out (D: IV5; a missing fifth: no5),
  since the bare numeral reads as the full chord; under Ext 7 that is a
  seventh too (major pentatonic I: Ino7), whose 7 then plays the root an
  octave up.
  To be checked by listening (§6).
- Chromatic (`Off`): Chords source is disabled (degrees are meaningless);
  Pedal gives root + fifth; full chords come only from Keys.

Chord members: **R, 3, 5, 7** (7 only with Ext = 7).

### 3.4 Function representation

The motif stores what each step *is*, not which pitch it has. Per step:

- **Rest**
- **Chord tone**: member ∈ {R, 3, 5, 7}, octave ∈ {−1, 0, +1} relative to
  the Part's register anchor.
- **Embellishment**: kind ∈ {Repeat, Octave, Passing, Neighbour ↑/↓,
  Approach ↑/↓ (diatonic), Approach chromatic (Bass only)}.
- Flags: **accent**, **slide** (legato glide into the next note, the
  existing Bind/Glide voice path).

Rendering happens at playback, per step, against the chord and scale valid
at that moment. Embellishments are resolved against the previous sounding
note P and the next head T. T is computed with the chord valid at T's
position, so an approach note before a chord change targets the *new*
chord — which is what an approach note is for. T is the head as its bar
plays it: an ABAB cadence's note, not a head Drop silences, not the pulse
Bass's Lift turns into an Octave; under the octave Lift the line is led as
it plays without Lift. Where no head sounds in the rest of the bar and the
two bars after it, T is P.

| Kind | Resolution |
|------|-----------|
| Repeat | P |
| Octave | P ± 12, direction alternating to stay in range |
| Passing | the scale step from P toward T, where it lies strictly between them; otherwise (P and T adjacent or equal) the Neighbour of P away from T, above P when T = P |
| Neighbour ↑/↓ | scale step above/below P |
| Approach ↑/↓ | scale step below/above T, rising/falling into it |
| Approach chromatic | T − 1 semitone |

Categories after Aldwell, Schachter & Cadwallader (2011). Lead lines
follow post-skip reversal (Huron 2006): after a leap larger than 4
semitones, the next embellishment moves stepwise in the opposite direction.

Example — one bar, 8th grid, `R · 5 R' · 3 · ↗R`:

| Function | R | · | 5 | R' | · | 3 | · | ↗R |
|----------|---|---|---|----|---|---|---|----|
| over Am  | A | · | E | A' | · | C | · | G (→A) |
| over F   | F | · | C | F' | · | A | · | E (→F) |

When the chord changes, the motif follows by construction. This is the
conventional counterpart to Gen's degree walk.

### 3.5 Parts

There are four Parts, and any of them play together. A Part sets register,
span length, member preferences and the embellishment set. The weights are
starting values for the listening phase, not derived from data.

| Part | Register anchor | Span | Head members (preference) | Embellishments |
|------|-----------------|------|---------------------------|----------------|
| Bass | MIDI 36 | beat | R ≫ 5 > R+12 | Repeat, Octave, Approach (incl. chromatic), Passing |
| Riff | MIDI 48 | beat | R, 3, 5, 7 about evenly | Repeat, Neighbour, Passing |
| Lead | MIDI 60 | half bar | 3, 5 > R, 7 | Passing, Neighbour, Approach (diatonic) |
| Stab | MIDI 60 | every pulse | whole chord | none (pulses and rests only) |

- Bass: the first head of the motif is always R (downbeat root).
- Stab plays the chord on every pulse, close position within an octave
  above the anchor, voice-led across chord changes: common tones stay,
  the other voices move to the nearest member. The whole chord is the
  Part's main line, so the voice manager treats every voice alike: same
  stereo image, same sustain/sostenuto handling. Under the arp, the lowest
  note of the latest onset is the lead.
- The shared Seq Octave (`seqOctave`, already used by Step and Gen)
  transposes all Parts.
- **Own and shared.** Each Part has its own motif (with its Undo), Len,
  Pulses, Rotation, Var, Evolve, Slide and Layer. All share Key, Seq Octave,
  Harm with its chord slots, Rate and Ext, Bars, Form, Division, Gate and
  Shuffle: one harmony and one phrase, in which the Parts' bars, chords and
  B units coincide.
- **Switching a Part** changes nothing in the others. Switched off, its notes
  end; switched on, it enters at the common position and plays what that bar
  holds for it (§3.9), so it is back where it would have been.
- A Part switched on in the panel for the first time takes over the motif and
  the own values of the Part shown until then, recast for its register and
  tones. Dice gives it a line of its own.
- **Arpeggiator.** It takes one Part's main line and the other Parts sound on
  beside it: the first one on, in the order Bass, Riff, Lead, Stab, and that
  one for as long as it stays on.

### 3.6 Motif generation

- Motif length: 1 or 2 bars (`Len`).
- Rhythm: Euclid (Toussaint 2005) over the motif's step count with Pulses
  and Rotation. The step count is fixed by Len × steps per bar and never
  drifts. Euclid already covers the core figures: 16/4 = four-on-the-floor,
  16/4 rotated by 2 = offbeat 8ths, 8/3 = tresillo.
- Accents: Gen's Euclidean rule (step 0 and the pulse after the longest
  gap).
- Pitch: heads draw a member from the Part's preferences; non-heads draw an
  embellishment kind from the Part's set, constrained by context (Passing
  only if P and T are at least two scale steps apart, and so on).
- Slides: drawn at render time, not stored by Dice: a Passing or Approach
  step that leads into a head slides into it with probability = Slide
  (seeded per step). A slide stored in the motif (From Step takes the
  step's Glide bind) is forced and slides into whatever step comes next.
  No slide ever goes into a Fill note or a ratchet repeat, and Stab never
  slides.
- **Step length.** A step sounds for its slot × Gate, counted from its
  shuffled onset, and never past the next onset of its line; a shuffled
  step can end up to 3/4 of a slot after its slot. When the bar is
  re-rendered while a note sounds (a knob change, a chord from Keys), the
  note ends at the earlier of its own end and its line's next onset in the
  new render; bar entry bounds it the same way. A note that slides out
  waits for its line's next onset and glides into it; into a chord (Stab)
  it ends there instead. Re-rendered while it waits, it glides into the
  next onset the new render has on its line from where playback has
  reached; when there is none and the new render still ends the bar
  sliding on that line, it waits on into the next bar; otherwise (the layer
  turned off, a rhythm without that onset) it ends at the re-render.
- Generation is seeded; the seed is stored in the motif, not as a param.
  Dice draws a new seed and generates a new motif. Undo is one level over
  Dice, Keep and From Step: it returns to the motif before the last of
  them, and a second Undo goes forward again.

### 3.7 Phrase grammar and variation

- Phrase length: 4, 8 or 16 bars. Form ∈ {Loop, AAAB, AABA, ABAB}; each
  form letter covers a quarter of the phrase; inside a letter the motif
  repeats.
- **A** is the motif as stored. **B** is A with variation operators
  applied.
- ABAB is antecedent/consequent (Caplin 1998): A ends open (last head on 5,
  or scale degree 2 over a tonic pedal), B ends closed (last head on R).
  The last head is the last one that sounds: when Bass's Lift puts its
  Octave on the bar's last head, the cadence lands on the head before it.
- Variation operators, ordered from least to most intrusive. The Variation
  control (0–1) sets how many of them apply, in this order, to B units and
  to the last bar of every phrase:
  1. **Re-pitch**: one embellishment changes kind (e.g. Neighbour → Passing).
  2. **Register lift**: the last beat goes up an octave (Bass: an Octave
     embellishment on its last pulse instead, which is then no head). It
     transposes the line as it plays without Lift, Fill notes included;
     the bar after it enters from that line.
     A Fill run is led into the next head as played without Lift and goes
     up with its beat: it ends an octave above an unlifted downbeat and
     lands on a lifted head (a bar of one beat or less is all last beat).
  3. **Fill**: extra 16th pulses in the last beat, as a passing/approach run
     into the next downbeat. Needs at least 4 steps per bar. The free 16ths
     are found on the straight grid; the fill notes then swing with the
     line. They are the bar's own 16ths, the grid its steps lie on: in a
     bar of n/32 the last beat starts on the 16th a 32nd after barLen − 1.
     A fill note's slot is its 16th, cut at the bar end as a step's slot
     is (in n/32 the last one lasts a 32nd); it sounds by the step-length
     rule of §3.6. The view shows a run note on a step as p where it is
     the scale step from the note before it towards that head, otherwise
     as the approach it makes (↗ from below, ↘ from above).
  4. **Ratchet**: the last beat's strongest head (by metric weight, the
     earlier on a tie) repeats as 2 or 3 sub-steps, which divide what is
     left of its slot after its (shuffled) onset. A last beat without a head
     ratchets its strongest pulse; Bass's Lift Octave counts as no head. A
     last beat with nothing sounding has no ratchet.
     Neither the ratcheted step nor its repeats slide out.
  5. **Drop**: the last beat is silent (the gap before the next phrase).
     Drop and Fill exclude each other; when both would apply, a seeded coin
     picks one.
- Variation = 0 is a literal loop (ABAB keeps only its cadences, which
  belong to the form).
- Mechanically this is what Elektron's conditional trigs (A:B, FILL) do by
  hand; here the conditions follow from the phrase position.

**Phrase position** comes from the host when the host plays (bar index from
the PPQ position and the time-signature numerator, 4/4 if the host reports
none), otherwise from bars counted since Play. MIDI clock Song Position
Pointer is not implemented (the plugin reads no SPP anywhere). The chord
loop and the phrase
grammar both run off this one bar index, so they are aligned at bar 1 and
stay aligned.

### 3.8 Evolution

- Evolve (0–1): at every phrase boundary, round(Evolve × pulses / 4)
  steps (at least 1 if Evolve > 0) change their function: head member
  (within the Part's preferences), embellishment kind, or head octave.
  The rhythm never evolves; Bass keeps R on its first head.
- Evolve = 0 is a locked loop (the locked end of Marbles' Déjà vu).
- Evolve is latched at phrase entry: turning it changes the evolution from
  the next phrase boundary on, not the phrase now playing. The line into
  the next phrase leads into the motif that phrase will play with Evolve
  as it stands, re-led from where playback is when it turns. That phrase
  enters from the phrase before as it played, with the Evolve that phrase
  latched, and Keep keeps that one as its lead-in. A locate has no phrase
  that played before it: there the phrase before is derived with Evolve as
  it stands. Nor has a change of the phrase length, which numbers the
  phrases anew (phrases 0 and −1 too, though they keep their numbers):
  there it is derived with the Evolve latched last, the one the phrase
  playing plays with. A length that comes back within the phrase last
  entered, to the length it was entered with, numbers the phrases as they
  played again, and the phrase before is again the one that played. Where
  the length comes back in a later phrase, that phrase was never entered
  at that length (the other length entered phrases of its own, or has no
  boundary there): the phrases stay numbered anew.
- **Keep** stores the motif heard in the phrase now playing (evolved, as
  the audio thread played it) as the new stored motif, so playback goes on
  unchanged. It keeps the motif the phrase entered from as its lead-in and
  takes the phrase it was heard in as its origin; evolution counts from
  there. After a stop, playback resumes from the phrase where it starts,
  and enters it as heard only if that is the phrase it was heard in. A
  motif stored while stopped (Dice, From Step, preset load) gets its
  origin at the phrase where it is first heard. Keep does nothing while
  the stored motif has not been heard yet.

### 3.9 Determinism

The output at bar b is a pure function of (stored motif, seed, parameters,
b). Variations are seeded from (seed, phrase index); evolution at phrase i
is the stored motif after i deterministic mutation steps, recomputed on
locate. Consequences:

- Playing the same DAW region twice gives the same notes; a bounce is what
  was heard.
- Locating to bar 97 plays what bar 97 plays, not "whatever the RNG is at".
- The stored motif is part of the plugin state and the preset; reloading
  plays the same line. (Gen's patterns are re-randomised; that difference
  is intentional.)

Each bar's line enters from the last notes of the bar before, that bar
rendered on its own from its chord root; no drift carries on from bar to
bar. Under Keys the chord is played, not a function of b, so the bar
before is rendered with the chord it ended on (after a locate: the chord
held at the locate). A bar then plays the same whether it is reached by
playing or by locating with the same chord held, and Keys on one chord
plays what Chords on that chord plays. The first bar of a phrase after an
Evolve turn is the exception on the line: played into, it enters from the
phrase before as that played; located, from that phrase as Evolve now
makes it (§3.8). The voicing of Stab and of the Chord layer is the other
exception: it is voice-led live from the voicing before (§3.5), which
keeps it near its anchor.

### 3.10 Layers

One extra layer per Part, using the strand mechanism, panned centre
(panning is the musician's mix decision):

- **Off**
- **Octave**: the line doubled (Bass +12, Riff/Lead −12).
- **Chord**: the chord, voice-led as in Stab, on the heads the line plays
  (not on the pulse Bass's Lift turns into an Octave). Not available for
  Stab.
- **Answer**: a second motif (own seed, register +12 or −12 relative to the
  Part) that sounds only in B units — call and response.

## 4. UI

The Phrase area replaces Gen's controls, not the shared header and not the
Arp row.

```
Row 1 (shared)  [▶] [Step|Phrase|Gen]  BPM[==]  [1/1 … 1/16]  Gate[==]  Shuffle[==]  MIDI
Row P1          Part [Bass][Riff][Lead][Stab]   Layer [Off▾]   Slide[==]  Len [1|2]  Pulses[==]  Rot[==]   Var[==]  Evolve[==]
Row P2          Key [A▾][Minor▾]   Oct [-2 -1 0 +1 +2]   Bars [4|8|16]   Form [AAAB▾]        [Dice][Keep][Undo] [From Step]
Row P3          Harm [Pedal|Keys|Chords]   [ i ▾][♭VI▾][♭VII▾][ – ▾]   Rate [1|2|4]   Ext [3|7]
Phrase view     Bar 4 of 16    Bass  ▐ G2 ▌      ▐ D3 ▌      ▐ G2 ▌      ▐ G2 ▌
                Form A         Lead  ▐ B4 ▌  ▐ C5       ▌  ▐ D5 ▌        ▐ B4 ▌
                Chord G
Arp (shared)    [ARP] [modes] [rate] [OCT 1 2 3 4]
```

Row P1 holds the Parts and what the shown one has of its own; rows P2 and P3
hold what all Parts share, and the motif actions, which act on the shown Part.

- **Part buttons.** Filled: the Part plays. Framed: the controls beside it are
  its own. A click on another Part frames it and switches it on; a click on
  the framed one switches it off or on. All four may be off. Which Part is
  framed is not a parameter; it is saved with the preset and the session.
- **Phrase view.** Read-only; hand editing happens in Step. At the left, in
  words, the bar of the phrase, its form letter (none for Loop) and its chord.
  Beside it one row per Part that plays, and the framed one's if it is off.
  A note is a block with its name in it, in the octave it sounds in (Oct
  included), an accent is brighter, the step
  playing is lit, a rest stays empty, and a slide's block runs on into the
  note it glides to. Stab's blocks carry no name: its notes are the chord.
  The function names of §3.4 are the model's and not shown.

| Gen element | In Phrase |
|-------------|-----------|
| Steps + FIX | Len (bars); no drift, so no FIX |
| Pulses, Rotation | kept, own params; FIX dropped |
| Evolve + FIX | Evolve, per phrase instead of per cycle; Keep / Dice / Undo |
| Root, Scale | kept (same global params) |
| Rng | dropped; register comes from Part + head octave + Seq Octave |
| Drift (field mode), Cyc | replaced by Harm source + chord slots + Rate |
| Coord mode | dropped |
| Strand modules (Role, Div, Oct, Dom) | replaced by the Parts and their Layers |
| CRT monitor | replaced by the phrase view |

- Mode switch: three connected segments, widths from `measureTextWidth`,
  so "Phrase" never drops below the 11 px minimum
  (`INTERFACE_DESIGN_POLICY.md`).
- Transfers between modes:
  - Phrase → Step: the framed Part's current bar (as the phrase view
    shows it) goes into the step grid. A slide becomes a Glide bind, an
    accent velocity 1.0, every other step the Step default velocity.
  - Step → Phrase: an explicit "From Step" action, for the framed Part,
    that analyses the step
    notes against the current chord (heads → nearest member, other steps →
    classified embellishment). Not automatic on mode switch, because
    Phrase's motif is a stored asset and a switch must not overwrite it.
    It refuses and changes nothing when no step in the bars it reads (at
    most two) is enabled; otherwise it writes Len, Pulses and Rotation
    back to the params so they describe the analysed motif.
  - Gen ↔ Phrase: no transfer.
  - An engine switch caused by a preset load or Init carries no pattern
    over; only a switch by the musician transfers.
- Launchpad/XL: the two buttons that toggled Step ↔ Gen now cycle
  Step → Phrase → Gen.

## 5. Architecture

- New class `T5ynthPhraseSequencer` in `src/sequencer/PhraseSequencer.{h,cpp}`,
  beside Step and Gen; one instance plays one Part. `T5ynthPhraseParts`
  (`PhraseParts.{h,cpp}`) owns the four, starts and stops them by their
  switches and keeps the common position a Part enters at. Reuses `EuclideanRhythm.h` and `ScaleQuantizer.h`;
  shares no code with Gen's strand pipeline, so Gen stays byte-identical.
- **Engine parameter.** The bool `gen_seq_running` (a Step↔Gen toggle)
  became the Choice `seq_engine` (`PID::seqEngine`) {Step, Phrase, Gen}.
  Migration on state load, replay tapes and JSON preset import: if
  `seq_engine` is absent, `gen_seq_running` true → Gen, else Step. Host
  automation recorded on the old bool is not carried over.
- **Params** `phr_*`, shared: `phr_harm`, `phr_chord1`…`phr_chord4`,
  `phr_chord_rate`, `phr_ext7`, `phr_bars`, `phr_form`. Per Part
  (`PID::phrParts`): `phr_bass_on`, `_layer`, `_slide`, `_len`, `_pulses`,
  `_rotation`, `_variation`, `_evolve`, and the same for `riff`, `lead`,
  `stab`. There is no seed param: the seed belongs to the motif. The motif
  (function slots, seed, origin, kept lead-in) is not an APVTS param; the
  four are persisted as the `phraseMotifs` attribute of the state XML and in
  the `phraseSeq` block of the JSON preset (`PRESET_FORMAT.md` §3.4).
- **From one Part to four.** v3.2.0-beta.0 had `phr_part` and one set of
  `phr_layer`…`phr_evolve`. A state or preset from it loads with that Part on,
  its values and its motif, and the others off. Host automation recorded on
  those eight params is not carried over.
- **Strands.** `StrandId` (`VoiceEvent.h`): main lines 9–12, layers 16–31,
  four voices a Part. Each Part's note-offs and slides reach its own voices
  only, and the pedals hold the main lines as they hold Step's.
- **Threads.** The stored-motif writers (Dice, Keep, From Step, Undo,
  state/preset load) take a mutex, since a host may restore state off the
  message thread; the audio thread never does. The motif reaches the
  audio thread through a seqlock of relaxed atomic words, and the motif
  the audio thread plays comes back the same way, so Keep stores what was
  heard.
- **Host bar position.** Phrase is the first sequencer to read the PPQ
  position; it is taken once per block in the existing host-transport
  snapshot in `processBlock`, where only the BPM is read today.
- Audio thread: fixed-size arrays, no allocation; rendering a step is
  O(1); recomputing evolution after a locate is O(phrases × pulses).
- GUI: the phrase view repaints only on step change
  (`PERFORMANCE_GUIDE.md`).

## 6. Open points

- **Arp + Keys source** (settled in the implementation). With Phrase and
  Keys harmony, a held key only sets the chord: it starts no voice, feeds
  no arp key and records no step. The arp follows the sequencer's main
  line as its source.
- **Non-4/4 host time signatures.** The bar index follows the numerator;
  the weight table is 4/4. 3/4, 6/8 and 7/8 need their own grids.
- **Non-heptatonic chord building** (§3.3) and the **Part weights** (§3.5)
  are decided by listening, not by measurement.
- **Step → Phrase analysis**: how well the classification recovers a
  hand-written riff can only be judged on real riffs.
- With two generative modes, the label "Gen" is less distinctive than it
  was; a rename is outside this concept.

## 7. Sources

- Lerdahl, F. & Jackendoff, R. (1983). *A Generative Theory of Tonal Music.*
  MIT Press. — metrical grid, metrical preference rules, time-span reduction.
- Butler, M. J. (2006). *Unlocking the Groove: Rhythm, Meter, and Musical
  Design in Electronic Dance Music.* Indiana University Press. — loop- and
  phrase-based form in EDM.
- Huron, D. (2006). *Sweet Anticipation: Music and the Psychology of
  Expectation.* MIT Press. — pitch proximity, post-skip reversal.
- Aldwell, E., Schachter, C. & Cadwallader, A. (2011). *Harmony and Voice
  Leading*, 4th ed. Schirmer. — embellishing-tone categories, voice leading.
- Caplin, W. E. (1998). *Classical Form.* Oxford University Press. —
  antecedent/consequent.
- Toussaint, G. T. (2005). "The Euclidean Algorithm Generates Traditional
  Musical Rhythms." *Proc. BRIDGES*, 47–56.
- Design references (instruments, not theory): Mutable Instruments Marbles
  (Déjà vu: lock vs. randomness), Elektron conditional trigs (A:B, FILL).
