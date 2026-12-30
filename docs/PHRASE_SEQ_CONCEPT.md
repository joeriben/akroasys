# Phrase Sequencer — Concept

Status: concept 2026-11-13; engine, params, persistence, transfers and the
Phrase UI (§4) implemented 2026-11-14, shipped in v3.2.0-beta.0 with one Part
at a time. Since 2026-12-29 the four Parts play together (§3.5, §5) and the
phrase view shows notes only (§4), each Part has a velocity, Ext switches each
of the chords' tones 3 5 6 7 9 11 on or off, and chords can be opened into wide
voicings (§3.3, §3.10). Where the implementation settled a point differently
from the first draft, this text says what was built.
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
  only on bar boundaries. The form's B parts can have 1–4 slots of their own
  (below); without them the loop runs through all parts alike.

No progression library ships with the mode — no stock pop progressions
(consistent with the devlog's "keine 1625-Klischees", 2026-04-24). The
musician sets the degrees or plays the chords.

**Chords of the B parts.** As soon as a B slot has a chord, the A parts of the
form go through the first four slots and the B parts through theirs, both at
Rate. One rule for both:

- Parts of one letter side by side are one stretch. A stretch starts on its
  letter's first chord. Chords the stretch had no room for come first in the
  letter's next one. ABAB over 8 bars at Rate 1 is so
  `1 2 | B1 B2 | 3 4 | B3 B4`: eight chords in eight bars.
- What a whole phrase has no room for goes on in the next phrase, so every slot
  is heard: one B part of one bar takes four chords in four phrases. Otherwise
  every phrase starts on the first chord.
- The one exception: three A parts with room for one chord each (AAAB and AABA,
  4 bars at Rate 1, 8 at 2, 16 at 4) and four A slots. B stands in the fourth
  one's place, which is not heard, and every phrase starts on the first.
- A chord longer than a part (Rate 4 over 8 bars) is not cut up: the A parts
  play what they play without B slots, and B cuts into it.
- All A slots empty: the A parts have the tonic. Form Loop has no B part, the B
  slots do nothing there.

**Chord construction** from the shared Scale (global `scaleRoot` /
`scaleType`, the same params Gen uses):

- **Ext**: six switches, 3 5 6 7 9 11, any of them together; they set which
  tones the chords have beside the root, for all slots at once. Default 3
  and 5, the triad; with none on a chord is its root. A number is always the
  scale's own tone: the 9 on aeolian ii° is a ♭9, the 11 on ♭VI a ♯11, and
  the 6 on i a ♭6 (Am(♭6), not Am6; dorian i has the major one). What the
  scale does not have stays out, and so does a 6, 9 or 11 the chord's function
  does not carry (below). Stab and the Chord layers play the others that are
  on, all at once. Riff's and Lead's motifs name members
  (§3.4): they take a tone switched on from the next Dice or an Evolve step
  on, and play another in the place of one switched off (§3.4). Bass keeps to
  R, and to 5 where it is on.
- Heptatonic scales: a number is the scale's step of that number above the
  degree (3 the third, 9 the second an octave up, 11 the fourth). Slots are
  displayed as roman numerals whose case and accidentals follow from the
  scale (aeolian: i, ii°, ♭III, iv, v, ♭VI, ♭VII). On some degrees of the
  exotic heptatonics the 7th step above is a major sixth (double harmonic
  iii: E–G–B–D♭); the slot names it, iii6, as the phrase view does (Em6).
- Other scales (pentatonic, hexatonic, …): for each member take the scale
  tone inside its tertian band above the root (third 3–4 semitones, fifth
  6–8, sixth 8–9, seventh 10–11, ninth 1–2, eleventh 5–6), except the tone
  the fifth takes, which is no other member's whether the 5 is on or off. If
  two qualify, the fifth prefers 7, the sixth 9, the ninth 2, the eleventh 5,
  third and seventh the lower. If none qualifies, the member is omitted
  (open voicing). Example: A minor pentatonic on A gives A–C–E (with the 7:
  A–C–E–G); on D there is no third, so it becomes D–A (with the 7: D–A–C).
- The slot's label shows the numeral with the quality of its third and
  fifth, and what is left out, whether the scale lacks it or Ext has it off
  (D: IV5; no5; no3,7), since the bare numeral reads as the full chord. A 6,
  7, 9 or 11 is named only where Ext asks for it and the scale has none
  (major pentatonic I with the 7: Ino7). To be checked by listening (§6).
- Chromatic (`Off`): Chords source is disabled (degrees are meaningless);
  Pedal gives root + fifth; full chords come only from Keys.
- **What a chord's function leaves of Ext.** Which of the 6 (13), 9 and 11
  sound is decided per chord, by its degree in the key and its place in the
  loop. The filter only leaves tones out; 3, 5 and 7 always stay.
  - A 6, 9 or 11 stays where it is an *available tension*: a whole step above
    a tone of the degree's seventh chord and a semitone (a minor ninth) above
    none. The others are the *avoid notes*.
  - Major: I 9 13 · ii 9 11 · iii 11 · IV 9 ♯11 13 · V 9 13 · vi 9 11 ·
    vii 11 ♭13. Natural minor: i 9 11 · ii° 11 ♭13 · ♭III 9 13 · iv 9 11 13 ·
    v 11 · ♭VI 9 ♯11 13 · ♭VII 9 13. Harmonic minor: V ♭9 ♭13, no 13 on ii°
    and no ♭13 on i.
  - The ii has no 13: it is the third of the V, which it would anticipate. It
    is a ii when the key's tonic, V or VII is in the loop, and so is any other
    minor chord that goes to a dominant seventh chord a fourth up (minor iv
    ♭VII). The tonic's own chord keeps it, the dorian sixth, also in a vamp i
    IV; but where the loop spells a ii–V–I of another key (dorian i IV ♭VII,
    mixolydian v I IV) that goes first. A dorian vamp ii iii keeps it.
  - A dominant seventh chord also takes the ♭9 and ♯9, the ♭13 as long as its 7
    is on (without it the tones are another chord's), and the 13 over a ♭5.
  - Where no third sounds, because the 3 is off or the scale has none, a
    perfect 11 is the fourth of a sus chord and stays, but for a chord with a
    major 7. A ♭9 stays beside it (7sus♭9) on the tonic (the phrygian chord),
    on the V, on a chord alone in the loop and on one that goes a fourth up; on
    the V the ♭13 too. The ii then keeps its 13.
  - Where schools differ: the 13 on iv in minor stays, the ♭9 on a phrygian i
    with its third goes, and V7(♭13) keeps its 5.
  - It can leave two notes: 3 6 9 on iii is root and third.
  - The other scales follow the same rule; no literature covers them.
- Keys: the chord is the held keys, up to four of them. Ext does not add to
  it; it only sets which members Dice draws. The control is dimmed there and
  with Chromatic, and can still be set.

Chord members: **R, 3, 5, 6, 7, 9, 11**, of which a chord has those that are on
in Ext, in the scale and in its function.

### 3.4 Function representation

The motif stores what each step *is*, not which pitch it has. Per step:

- **Rest**
- **Chord tone**: member ∈ {R, 3, 5, 6, 7, 9, 11}, octave ∈ {−1, 0, +1} relative to
  the Part's register anchor.
- **Embellishment**: kind ∈ {Repeat, Octave, Passing, Neighbour ↑/↓,
  Approach ↑/↓ (diatonic), Approach chromatic (Bass only)}.
- Flags: **accent**, **slide** (legato glide into the next note, the
  existing Bind/Glide voice path).

A chord tone its chord does not have, because the scale lacks it, Ext has it
off or the chord's function leaves it out, is played by another: 3 by 5 and 5 by 3, else R; 6 by 7 and 7 by 6, else
the 6 as a 5 and the 7 as R an octave up; 9 by R; 11 as a 3. The motif keeps
the member it stores, so the tone is back on a chord that has it.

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
| Riff | MIDI 48 | beat | R and what Ext has on, evenly | Repeat, Neighbour, Passing |
| Lead | MIDI 60 | half bar | 3, 5 > R and the others Ext has on | Passing, Neighbour, Approach (diatonic) |
| Stab | MIDI 60 | every pulse | whole chord | none (pulses and rests only) |

- Bass: the first head of the motif is always R (downbeat root).
- Stab plays the chord on every pulse, in close position near the anchor,
  voice-led across chord changes: common tones stay, the other voices move
  to the nearest member. R, 3, 5, 6 and 7 lie within an octave in any
  inversion; a 9 and an 11 lie above them, a ninth or more above the root,
  which then is not on top of the others. Every tone the chord has (§3.3)
  sounds. The whole chord is the Part's main line, so
  the voice manager treats every voice alike: same stereo image, same
  sustain/sostenuto handling. Under the arp, the lowest note of the latest
  onset is the lead.
- **Oct** (−2..+2) moves a Part, its layer included, by octaves from its
  register. Seq Octave (`seqOctave`) is Step's and Gen's and moves no Part.
- **Velocity** (0..1, default 1) scales the velocities of a Part's notes, its
  layer included, from the next note on. What a velocity does to the sound is
  the instrument's (Velocity Amount, velocity as a modulation source): with
  those at zero it changes nothing one hears, down to 0. At 0 the Part is
  silent in every patch: as in MIDI, a note struck with 0 is none. Its
  arpeggio is then silent too and keeps its place in the bar.
- **Own and shared.** Each Part has its own motif (with its Undo), Len,
  Pulses, Rotation, Var, Evolve, Slide, Layer, Oct and Velocity. All share Key, Harm
  with its chord slots, Rate and Ext, Bars, Form, Division, Gate and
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

- Evolve (0–1): at every phrase boundary Evolve × max(1, pulses / 4)
  steps change their function: head member (within the Part's
  preferences), embellishment kind, or head octave. What is left over a
  whole number of steps is the chance of one more, drawn per phrase from
  the seed: at 4 pulses, Evolve 0.25 changes one step in about every
  fourth phrase, Evolve 1 one step in every phrase. The rhythm never
  evolves; Bass keeps R on its first head. A Stab motif is a rhythm:
  Evolve has nothing to change in it, and the control is dimmed there.
- Evolve = 0 is a locked loop (the locked end of Marbles' Déjà vu): the
  line stands as it is, as far as it has evolved.
- Evolve is latched at phrase entry: turning it changes the evolution from
  the next phrase boundary on, not the phrase now playing. The line into
  the next phrase leads into the motif that phrase will play with Evolve
  as it stands, re-led from where playback is when it turns.
- **Every phrase evolves the line of the phrase before**, also after a
  turn. The line of the phrase Evolve was turned in becomes the starting
  point: it plays in that phrase and evolves from the next one on by the
  new value, as if Keep had stored it. The stored motif stays as it is,
  and with it the preset. The starting point is fitted to a change of
  Len, Pulses, Rot or Division as the stored motif is, and a change of
  the phrase length or the meter leaves it where it was in time:
  evolution goes on with the first phrase, as now numbered, that starts
  where the phrase after it did, or later.
- The starting point lasts as long as the playback: STOP, a new start of
  the host's transport, and a newly stored motif (Dice, Keep, From Step,
  Undo, a load) drop it, and the stored motif is the starting point again.
  A part that is off while the transport runs follows on silently, from
  the start of the playback on, and comes on with the line it would have
  reached; one whose motif was never heard starts where it comes on. A
  part used for the first time takes over the line that plays, as Keep
  would store it.
- A newly stored motif counts from its origin with Evolve as it is set:
  a preset loaded while playing goes on with its own line and its own
  Evolve.
- A locate that latches a new value makes the line heard before it the
  starting point in the phrase it lands in. A locate to before the phrase
  Evolve was turned in (a host's cycle) moves the starting point to where
  it lands, so the line evolves in every pass, and every pass is the same
  as long as Evolve stays where it is. With Evolve automated in the cycle
  each jump back latches a new value: the line goes on from pass to pass.
- **Keep** stores the motif heard in the phrase now playing (evolved, as
  the audio thread played it) as the new stored motif, so playback goes on
  unchanged and starts from it after a stop. It keeps the motif the
  phrase entered from as its lead-in and takes the phrase it was heard in
  as its origin; evolution counts from there. After a stop, playback resumes from the phrase where it starts,
  and enters it as heard only if that is the phrase it was heard in. A
  motif stored while stopped (Dice, From Step, preset load) gets its
  origin at the phrase where it is first heard. Keep does nothing while
  the stored motif has not been heard yet.

### 3.9 Determinism

The output at bar b is a pure function of (starting point, seed, parameters,
b). Variations are seeded from (seed, phrase index); evolution at phrase i
is the starting point after i deterministic mutation steps, recomputed on
locate. The starting point is the stored motif until Evolve is turned
during playback (§3.8). Consequences:

- Playing from the same start twice gives the same notes, with Evolve
  automated too; a bounce from there is what was heard.
- Locating to bar 97 plays what bar 97 plays, not "whatever the RNG is at",
  as long as Evolve was not turned since playback started. After a turn, or
  with Evolve automated, a start in the middle knows nothing of the values
  before it: it evolves the stored motif by the Evolve it finds, and can
  play another line there than a run from the beginning does.
- The stored motif is part of the plugin state and the preset; reloading
  plays the same line. (Gen's patterns are re-randomised; that difference
  is intentional.)

Each bar's line enters from the last notes of the bar before, that bar
rendered on its own from its chord root; no drift carries on from bar to
bar. Under Keys the chord is played, not a function of b, so the bar
before is rendered with the chord it ended on (after a locate: the chord
held at the locate). A bar then plays the same whether it is reached by
playing or by locating with the same chord held, and Keys on one chord
plays what Chords on that chord plays. The voicing of Stab and of the
Chord layer is the exception: it is voice-led live from the voicing before
(§3.5), which keeps it near its anchor.

### 3.10 Layers

One extra layer per Part, using the strand mechanism, panned centre
(panning is the musician's mix decision):

- **Off**
- **Octave**: the line doubled (Bass +12, Riff/Lead −12).
- **Chord**: the chord, voice-led as in Stab, on the heads the line plays
  (not on the pulse Bass's Lift turns into an Octave).
- **Chord +**: as Chord, in wide voicings as jazz players open them. From the
  close position:
  - Up to three tones, **drop 2**: the second voice from the top goes down an
    octave. Four and five tones, **drop 2 and 4**: the second and the fourth
    do. Any inversion, the lowest note within the octave up to the anchor. Am7
    is A–E–C–G.
  - With a 9 or 11: the root alone at the bottom, and at least a fourth above
    it the other tones, up to four in drop 2, more in drop 2 and 4, in any
    inversion. A 9 or 11 as the only other tone stands an octave higher, as
    in the close chord.
  - Of the inversions the one that moves least from the chord before. A first
    chord stands in root position, with a 9 or 11 in the narrowest inversion.
    With a 9 or 11 one with two neighbours a semitone apart only where no
    other is without. The root has 16 semitones of room there, so a root a
    step away is mostly a step in the bass; at the edge it turns back an
    octave.
- **Answer**: a second motif (own seed, register +12 or −12 relative to the
  Part) that sounds only in B units — call and response.

Chord and Chord + are for Bass, Riff and Lead. Stab is a chord itself, in close
position; of the layers only Octave does anything for it.

  Drop 2 and drop 2 and 4 are common practice (§7). The rest are choices made
  here, to be judged by ear: the root alone at the bottom under a 9 or 11, the
  fourth above it, and the preference against semitone neighbours.

A layer has up to seven voices a Part, as many as a chord with every tone on.

## 4. UI

The Phrase area replaces Gen's controls, not the shared header and not the
Arp row.

```
Row 1 (shared)  [▶] [Step|Phrase|Gen]  BPM[==]  [1/1 … 1/16]  Gate[==]  Shuffle[==]  MIDI
Row P1          Part [Bass][Riff][Lead][Stab]   Layer [Off▾]   Slide[==]  Len [1|2]  Pulses[==]  Rot[==]   Var[==]  Evolve[==]
Row P2          Key [A▾][Minor▾]   Oct [-2 -1 0 +1 +2]   Bars [4|8|16]   Form [AAAB▾]        [Dice][Keep][Undo] [From Step]
Row P3          Harm [Pedal|Keys|Chords]   [i▾][♭VI▾][♭VII▾][–▾]  B [iv▾][v▾][–▾][–▾]   Rate [1|2|4]   Ext [3|5|6|7|9|11]
Phrase view     Bar 4 of 16    Bass  ▐ G2 ▌      ▐ D3 ▌      ▐ G2 ▌      ▐ G2 ▌
                Form A         Lead  ▐ B4 ▌  ▐ C5       ▌  ▐ D5 ▌        ▐ B4 ▌
                Chord G
Arp (shared)    [ARP] [modes] [rate] [OCT 1 2 3 4]
```

Row P1 holds the Parts and what the shown one has of its own; rows P2 and P3
hold what all Parts share, and in P2 also the shown Part's Oct and the motif
actions, which act on the shown Part.

- **Part buttons.** Filled: the Part plays. Framed: the controls beside it are
  its own. A click on another Part frames it and switches it on; a click on
  the framed one switches it off or on. All four may be off. Which Part is
  framed is not a parameter; it is saved with the preset and the session.
  A Part that is on: hold its button and slide up or down for its velocity
  (120 px from none to full, finer with Shift); it neither switches nor frames
  the Part. The fill of the button and the Part's blocks in the phrase view run
  from light green at full velocity to black at 0.
- **Layer** lists Off, Octave, Chord, Chord +, Answer. For Stab, Chord and
  Chord + cannot be chosen; a layer that does nothing for the Part is dimmed
  while it is set. A Part
  switched on for the first time does not take over a layer that does nothing
  for it or for the Part it comes from.
- **Chord slots.** The first four, then behind the B those of the form's B
  parts. Slots and Rate are dimmed while they do nothing (Harm not on Chords,
  Chromatic, the B parts' also with Form Loop) and can be set all the same. In a
  narrow window the end of a long name is cut, never its degree; the menu has
  all of it.
- **Phrase view.** Read-only; hand editing happens in Step. At the left, in
  words, the bar of the phrase, its form letter (none for Loop) and its chord.
  Beside it one row per Part that plays, and the framed one's if it is off.
  A note is a block with its name in it, in the octave it sounds in (its Part's
  Oct included), an accent is brighter, the step
  playing is lit, a rest stays empty, and a slide's block runs on into the
  note it glides to. Stab's blocks carry no name: its notes are the chord.
  The function names of §3.4 are the model's and not shown.

| Gen element | In Phrase |
|-------------|-----------|
| Steps + FIX | Len (bars); no drift, so no FIX |
| Pulses, Rotation | kept, own params; FIX dropped |
| Evolve + FIX | Evolve, per phrase instead of per cycle; Keep / Dice / Undo |
| Root, Scale | kept (same global params) |
| Rng | dropped; register comes from Part + head octave + the Part's Oct |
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
    accent velocity 1.0, every other step the Step default velocity. The
    Part's Oct goes into Seq Octave: the grid sounds where the Part did and
    its notes stay in the Part's register.
    The Part's velocity stays with the Part, the steps get the line's own.
  - Step → Phrase: an explicit "From Step" action, for the framed Part,
    that analyses the step
    notes against the current chord (heads → nearest member, other steps →
    classified embellishment). Not automatic on mode switch, because
    Phrase's motif is a stored asset and a switch must not overwrite it.
    It refuses and changes nothing when no step in the bars it reads (at
    most two) is enabled; otherwise it writes Len, Pulses and Rotation
    back to the params so they describe the analysed motif, and Seq Octave
    into the Part's Oct, so the pattern keeps its octave. Undo takes the
    Oct back with the motif.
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
  `phr_chord_b1`…`phr_chord_b4`, `phr_chord_rate`, `phr_ext3`, `phr_ext5`, `phr_ext6`, `phr_ext7`,
  `phr_ext9`, `phr_ext11` (one switch a tone), `phr_bars`, `phr_form`. Per Part
  (`PID::phrParts`): `phr_bass_on`, `_layer`, `_slide`, `_len`, `_pulses`,
  `_rotation`, `_variation`, `_evolve`, `_octave`, `_velocity`, and the same
  for `riff`, `lead`, `stab`. There is no seed param: the seed belongs to the motif. The motif
  (function slots, seed, origin, kept lead-in) is not an APVTS param; the
  four are persisted as the `phraseMotifs` attribute of the state XML and in
  the `phraseSeq` block of the JSON preset (`PRESET_FORMAT.md` §3.4).
- **From one Part to four.** v3.2.0-beta.0 had `phr_part` and one set of
  `phr_layer`…`phr_evolve`. A state or preset from it loads with that Part on,
  its values and its motif, and the others off. Host automation recorded on
  those eight params is not carried over. The Parts played at Seq Octave until
  they got their own Oct: a file without it gives its Seq Octave to the Parts
  it has in use. Its `phr_ext7` is the 7's switch still; 3 and 5, which it
  always had, are on by default.
- **Strands.** `StrandId` (`VoiceEvent.h`): main lines 9–12, layers 16–43,
  seven voices a Part. Each Part's note-offs and slides reach its own voices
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
- **Non-heptatonic chord building** (§3.3), the **Part weights** (§3.5) and
  the **voicings** (§3.5, §3.10) are decided by listening, not by measurement.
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
- Wikipedia, "Voicing (music)", "Ninth chord", "Eleventh chord", "Jazz chord"
  (read 2026-12-29). — drop 2 and drop 2 and 4; the fifth usually omitted in a
  ninth chord, third and fifth in an eleventh chord; the perfect eleventh lies
  a minor ninth above a major third. The section on drop voicings is itself marked as
  lacking citations. The articles' own references, not read here: Benward &
  Saker, *Music in Theory and Practice*; Nettles & Graf (1997), *The Chord
  Scale Theory & Jazz Harmony*.
- Avoid notes, available tensions and function (§3.3), read 2026-12-30:
  Wikipedia, "Avoid note", "Chord-scale system", "Jazz scale" and "Jazz
  harmony"; M. Lang, "Avoid Notes" (mathiaslang.com, quoting Nettles & Graf's
  definition); jazz-library.com, "Avoid notes"; thejazzpianosite.com, "Avoid
  notes" and "Phrygian chord"; BYU–Idaho, "Theory 2" (avoid notes over sus
  chords, 7sus♭9); hubguitar.com, "Advanced chord scales, part 2" (degree
  tables for major and minor); bonedo.de, "Scale Essentials: Dorisch" and
  sleepfreaks-dtm.com, "Avoid note 2" (the sixth on a II); oolimo.com,
  "Diatonic chords" (no sus4 beside a major 7); *Open Music Theory*,
  "Chord-scale theory" and "ii–V–I". Named there and not read here: Nettles &
  Graf (1997); Levine, *The Jazz Theory Book*; Terefenko, *Jazz Theory*;
  Haerle, *The Jazz Language*. Rules of our own, without a source: the ♭13 only
  beside a sounding 7, and where a loop counts as the II of another key.
- Design references (instruments, not theory): Mutable Instruments Marbles
  (Déjà vu: lock vs. randomness), Elektron conditional trigs (A:B, FILL).
