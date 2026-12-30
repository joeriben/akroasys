# Changelog

The project was released as **T5ynth** through v2.5.3. From 3.0.0 it is
**akróasys**; the repository, the preset format and the version line continue
unbroken.

## Unreleased

### Language-Resonant Oscillator

The new and repaired instruments below are not approved yet unless it says so;
each entry is marked open in the library.

- **The singing bowl and the clarinet are back in the panel,** both approved as
  v1.0.

- **Struck and circuit drums.** "Drum", "tom", "timpani", "taiko" and their
  German forms open `struck_drum`, a membrane struck once and left to ring:
  Kettle runs from a free skin (a tom-like thump) to a measured kettledrum with
  a real note, Strike moves the stroke towards the rim, Slack sets how far a
  hard stroke stretches the head, Mallet hardens the stroke. "Kick", "bass
  drum" and "808" open `analog_kick`, the TR-808 bass drum's bridged-T
  resonator with Decay and Sweep; "snare" opens `analog_snare`, the 808 snare's two shell resonators
  under noise, with Tone, Snappy and Decay; "cowbell" opens `cowbell`, the 808
  cowbell's two squares through its band-pass, which follows the key; "hi-hat",
  "closed hat", "open hat" and "808 cymbal" open `metal_squares`, the 808's six
  squares, which does not follow the key. "Karplus-Strong drum" and "ks drum"
  open `ks_drum`, the 1983 noise-loop drum, between a pitched rattle and a
  pitchless snap (Rough, Length). All of these decay by themselves: a long ring
  needs a long amp release.

- **Bars, tines, bells.** "Marimba", "xylophone", "glockenspiel", "celesta" open
  `mallet_bar`, a struck bar that rings down (Tuning from glockenspiel through
  xylophone to marimba, Material from rosewood to aluminium, Mallet, Spot). "Kalimba", "mbira", "music box", "thumb piano" open
  `plucked_tine`, a clamped tongue plucked once (Bridge, Pluck from thumb to
  nail, Ring).
  "Handpan", "hang drum" open `handpan`, one tone field with its octave and a
  third mode from a twelfth to two octaves above, the octave neighbour ringing
  up after the strike and the shell's air resonance (Upper, Hand, Neighbour,
  Cavity). "Church bell", "carillon", "tower bell" open `cast_bell`, a cast
  bell from its measured partials: the key is the strike note, the hum sounds
  an octave below it, Third runs from the minor-third to the major-third bell,
  Clapper from heavy to light, Warble sets how far the split pairs beat. A
  prompt that says "bell" still opens `fm_bell` beside it.

- **A sung vowel.** "Vowel", "singing voice", "formant synthesis", "fof" open
  `formant_voice`: formant-wave-function synthesis, five formants per vowel.
  Vowel glides through u, o, a, e, i; Voice runs bass, tenor, alto, soprano.
  The formants stay where they are while the key moves, so a high note is
  darker than a transposed sample would be. A vowel, not a singer: no
  consonants, no vibrato of its own.

- **Three digital sound generators.** "Shepard tone", "endless glissando",
  "barber pole" open `shepard`, octave-spaced partials under a fixed spectral
  bell that rise or fall without arriving (Height, Follow, Rise). "Phase
  distortion", "cz", "casio cz" open `phase_dist`, the CZ's windowed resonant
  wave (Dcw, Window). "Gendy", "xenakis", "stochastic synthesis" open `gendy`,
  a waveform whose breakpoints walk at random (Rough, Points, Wander).

- **Five existing instruments repaired.** `fm_bell`, `drum_head` and
  `driven_metal` had their controls declared but not wired; they now have
  knobs (Index, Ring, Detune; Pitched, Strikepos, Damping; Stretch, Drive).
  `drum_head` and `driven_metal` no longer fall about 3 dB per octave up the
  keyboard and no longer burst when a sounding voice takes a lower key, and
  `driven_metal` plays in tune at low keys. `bass_saw` now moves within the
  note and no longer clicks on an upward key change; the acid words no longer
  lead to it. `sub_sine` is a phase-locked octave under the note whose level
  no longer depends on when the note starts.

- **The plucked string follows the pitch while it rings.** Glide, pitch bend,
  vibrato and a pitch LFO now move a `plucked_wire` note that is already
  sounding; before, the string read its pitch once per pluck, so a held note
  stood still and each new note landed wherever the LFO happened to be. The
  string plays the note you press at the default Refl, where it was 9 cents
  flat at A4, 26 at A5 and 63 at A6; the detuning along Refl is kept as the
  same interval around that. It rings equally long at every oversampling
  setting, where at 1x an A4 used to be gone within a fifth of a second. A
  session or preset keeps the string it was saved with; the new one comes with
  a new prompt.

- **The plucked string has four controls that reach further.** Pick now runs
  from the very end of the wire (wiry) to its middle (hollow, without even
  harmonics), where it used to cover a tenth of the wire. Damper is new: a hand
  on the string that makes a note short and dry at every pitch; Refl only did
  that to high notes. Bridge is new: at 1 the string is heard at its bridge,
  bright and rich in harmonics. Refl rings longer at its low end and no longer
  detunes the string. The default sounds as before.

- **A wavefolder.** "Wavefolder", "west coast", "buchla", "folded sine" open
  `wavefolder`, a sine through the five folding cells of the Buchla 259 timbre
  circuit. Fold is not a brightness knob: round at 1, brightest near 5 and
  again near 8, dull at 10. The fold drifts slowly by itself.

- **The author's memory.** The language model that writes the sound loads its
  65,536-token window in 13.5 GB of graphics memory instead of 33.6, which a
  32 GB card refused. `T5YNTH_CODER_SWA_FULL=1` restores the old behaviour.
  Not yet measured on a Mac.

- **Prompts that asked for too much of the library.** A prompt whose
  instruments did not fit the author's window ("church bell", "timpani", "an
  angry insect") ended in `Requested tokens exceed context window` and no
  sound. The author is now told what each page costs and chooses again; if it
  still does not fit, the message says so and what to do. On 24 test prompts,
  22 now give a sound instead of 18. The author's second choice is often the
  small page rather than the instrument the prompt names ("church bell"
  without `cast_bell`). A larger window does not cure that: the author has to
  write out again every page it opens, and above roughly 3,000 tokens of
  instrument it starts reciting instead of writing.

- **Repairs that repair.** When the first draft does not compile, the author
  is shown the line the compiler means. For an undefined variable it used to
  be shown the line above, for a wrong argument list no line at all, and for a
  bracket error a fragment of the line. A variable named without a rate
  letter (`r2`, `m1`) is now called that, where Csound only reports a type
  mismatch, an `endif` too many is called that, with the line it follows, and
  an `i` variable given a k-rate value gets the sentence about `i()`. A line
  that begins with an opcode's name is told what is missing. A macro called
  without its `#define`, a global variable that no line sets, a number with
  two decimal points and an `i()` around an expression are each named as
  what they are. A `#define` with a space before its argument bracket used to
  reach the author as a bare colour code and now comes as Csound's sentence
  with the line. A macro called with fewer arguments than it is defined
  with is told both numbers, and a made-up opcode name is told that this
  Csound has no opcode of that name.

- **Bells and a drum skin the author can write.** `cast_bell` listed its 29
  resonators one after the other, and the author has to write out again
  whatever it opens: 11,282 tokens, which it never managed. The bank is now
  one resonator definition and fifteen calls (1,597 tokens), the same samples
  as before. `drum_head` is folded the same way (10,865 to 3,353 tokens, same
  samples, about 5 % more CPU), and so is `struck_drum` (2,836 to 1,503, same
  samples), which "timpani" opens. `cast_bell` and `tubular_bell` also had a line
  layout in their strike block that the author copied with one `endif` too
  many; both are laid out unambiguously now. "Church bell", "tubular bells,
  soft hammer", "a bell with a major third, heavy clapper" and "kettledrum
  roll" gave a sound in every run since; "timpani" and "taiko" in some runs
  and not in others. The author's answer to the same prompt depends on what
  it was asked before in the same session, so one prompt is not one result:
  of 34 test prompts, 29 gave a sound in the last run.

- **The page's parameter list no longer ends up in the code.** The author
  sometimes copied the parameter record that follows an instrument's code on
  its page into its answer, and the orchestra did not compile. Those lines are
  dropped when the answer is read.

- **Room for the answer grows with what was opened.** The author's window
  kept a fixed 4,096 tokens free for the answer, less than some pages take to
  write out again; such an answer was cut off mid-line and reported as a
  bracket error. The room now grows with the bodies opened, so the author is
  asked to choose fewer pages more often.

- **A Level fader for seventeen more instruments.** The panel draws a layer's
  Level fader only for a body that reads its level; seventeen bodies did not,
  among them the struck bar, cymbal, organ, flute, brass, strings and supersaw.
  At 1.0 they sound exactly as before.

### Sequencer

- **Phrase: Bass, Riff, Lead and Stab play together.** Each part has its own
  switch, motif, Len, Pulses, Rot, Slide, Var, Evolve, Layer, Oct and velocity, so a bass
  stays as it is while you change the lead over it. Key, harmony, Bars and Form
  are shared: the parts are in the same bar over the same chord. A
  click on a part adds it and shows its controls; a click on the framed one
  switches it off or on. A part used for the first time starts with the line of
  the part shown before, in its own register; Dice gives it its own. Dice, Keep,
  Undo and From Step, and the change to Step, take the framed part. The
  arpeggiator plays one part's line and the others sound on. All parts share the
  Voice Count, so Mono leaves one voice for all of them.
- **Phrase: the display shows what plays.** One row per part with the names of
  its notes, a slide drawn through to the note it reaches, and at the left the
  bar, the form's letter and the chord in words. The abbreviations under the
  notes are gone.
- **Phrase: an octave per part.** Oct moves the framed part, its layer included;
  Step's octave no longer moves Phrase. The octave goes along both ways: from
  Phrase to Step, and back with From Step.
- **Phrase: Evolve goes on from the line that plays.** Turning it no longer goes
  back to the stored motif: 0 holds the line as it has become, and turning it up
  again develops it from there. STOP still returns to the stored motif, Keep
  stores the line. The control now works over its whole travel with few Pulses
  too: with 4 Pulses, 25 % changes a note in about every fourth phrase, 100 % in
  every phrase. It is dimmed for Stab, whose motif has no notes to change.
- **Phrase and Gen: a velocity per voice.** In Phrase, hold the button of
  a part that is on and slide up or down; the button and the part's notes in the
  display run from light green at full velocity to black at 0. In Gen, S2 to S5 have a Vel
  slider beside Gravity. It scales the velocities the sequencer plays, so it is
  heard as far as the sound answers to velocity; at 0 the voice is silent in
  any sound.
- **Phrase: four chords more, for the B parts of the form.** The four fields
  behind the B are the chords the B parts play, the first four are then the A
  parts': with ABAB over 8 bars eight different chords, with AABA over 16 a
  bridge of its own. With the B fields at – all parts play the first four, as
  before and as in every existing preset. The chord fields and Rate can now
  also be set while they are dimmed.
- **Phrase: Ext switches each tone of the chords.** 3, 5, 6, 7, 9 and 11, any of
  them together, always the scale's own; the root sounds in any case. Stab and
  the Chord layers play them at once, Riff and Lead from the next Dice. A 6, 9
  or 11 that jazz harmony avoids on a chord is left out there, by the chord's
  function in the key and in the chord slots: no 11 on Imaj7, no 13 on the ii
  of a ii–V–I. 3, 5 and 7 always sound.
- **Phrase: Chord +, a layer like Chord in wide voicings.** For Bass, Riff and
  Lead: drop 2 and drop 2 and 4, and with a ninth or eleventh the root alone in
  the bass under the rest.
- Changing from Step to Phrase or Gen with the arpeggiator on no longer cuts the
  arpeggio's note.
- Presets and sessions with a Phrase part from 3.2.0 play as before, at the
  octave they had; with Evolve up, the notes it changes can be others. Host
  automation of Seq Octave no longer reaches Phrase, and automation recorded
  on that version's Phrase Part, Len, Pulses, Rotation, Variation, Evolve,
  Layer and Slide is not carried over; each part has its own now. A session
  saved with this version opens in 3.2.0 with those eight at their defaults.

### MIDI

- **The standalone tells MIDI devices apart for every controller, not only CC 7
  and CC 11.** With an XL selected as output, everything the XL is mapped to
  answers the XL alone: a controller on another device reaches its own MIDI-learn
  binding or its usual meaning (volume, expression, the pedals) on every channel
  and CC, and never moves a parameter of the XL's mapping. A plugin gets one
  stream from its host with no origin, so there the channels decide: the XL's
  mapping answers on channel 16 on its DAW port and on channels 1 and 16 on its
  MIDI port, and every other channel belongs to the other devices. A Custom Mode
  that sends on any other channel is therefore another device in a plugin.
- **A MIDI-learned binding answers only the device it was learned from.** A
  knob learned on a keyboard no longer moves with the XL control that sends the
  same CC, and a control learned on the XL no longer moves with a keyboard; the
  XL's port counts as the XL in the standalone whether or not it is the output.
  A parameter can be learned on both, and the learn menu shows and clears both
  ("Bound to CC 20, XL CC 13"). Presets store the device with each binding.
  Presets saved before this carried the XL's own mapping as bindings, which
  then moved those parameters from any device; that part is now left to the
  XL's mapping, and every other binding in them is another device's. An XL
  encoder can be learned (it used to be stored under the number it sends in
  relative mode and never answered); the XL's function buttons keep their
  function while a learn waits, and the learn no longer ends when one is
  pressed. The XL's knob light changes only for a control learned on the XL,
  and clearing it gives the control its own colour back instead of switching
  it off. Loading a sequence pattern no longer clears the learned bindings.
- **A controller moving a parameter no longer takes locks inside the audio
  processing.** A MIDI-learned control, the XL's encoders and the sequencer's
  own step, pulse and mutation changes told the interface and the host about
  each move from inside the audio processing, which takes locks and wakes the
  interface there. That now happens on a thread of its own; the sound still
  takes the change in the same audio block. Host automation in the plug-ins
  keeps its own path.
- **In the CLAP plug-in the host hears every change.** A parameter changed on
  the interface or by a controller while the host was applying its own
  automation could fail to reach the host; it now arrives.

### Effects

- **Plate Md is the medium plate.** It had been playing a second recording of the
  bright one, longer than Plate Br but nearly as bright. It now plays the medium
  recording of the same length, between Plate Dk and Plate Br in tone and as loud
  as before. Presets with Plate Md keep their Mix and sound darker in the reverb.

### Interface

- **The computer keyboard plays whenever Kbd is lit, unless you are typing.** A
  click beside the prompt fields could put the cursor into a prompt, and the
  keys then typed there instead of playing. They also play again after Return in
  a prompt and after a click on the window's title bar or its MIDI/Audio button.
  Cmd+K switches the keyboard on macOS, as the guide says.

- **See which cached sound each voice plays.** While the neural cache is full,
  the waveform card has a VOICES button. It shows the cached sounds one below
  the other and sixteen voices with the one each is playing ("W7", or "W7 → W8"
  while it crossfades). The same button brings back the waveform with its
  markers, LOCK and scan. The choice is remembered on this computer.

### Session log, presets, plug-in

- **Closing and reopening the plug-in window no longer resets the sound.** A
  session without a T5 render (only an LRO instrument, or knobs moved before the
  first GENERATE) went back to Init each time its window opened. The window now
  opens on the panel of the engine that is sounding and shows its instrument.

- **While a session log replays, nothing else can load or save.** Snapshots from
  the XL, cache takes from GENERATE or pressure, a Re-Prompt step, Export, the
  preset name's menu and an open Library now wait like Init, Save and Library
  did.

- **Stop gives back everything that was there before Play:** the author's knob
  settings, the panel's engine and the MIDI clock as well as the patch and the
  instrument.

- **A project or preset the host loads during a replay stays.** It ends the
  replay; Stop used to put the old patch back over it.

- **Session logs hold what was played.** Play and Stop of a replay leave no
  events in a running recording, events at the same instant replay in the order
  they were made, and a log begun after a preset load starts from the sound as
  it stood at the first note, not as the preset was loaded. A note the
  arpeggiator takes over from a sequencer ends in the log too; its replay left
  it sounding.

- **The preset name follows its file.** A failed Save As keeps the old name,
  renaming the loaded preset renames it in the status bar, and deleting it
  clears the name.

- **A render of a Re-Prompt loop that has been switched off is dropped,** instead
  of sounding under the restored prompts.

- **The interface no longer freezes while an LRO instrument compiles,** and a
  bake that a preset load has overtaken no longer writes into the LRO window.

- **On Apple Silicon with an Intel Csound installed, the LRO checks its code with
  its own Csound,** not with the other one, which knows different instruments.

- **Linux: unloading the plug-in while the update check waits for an answer no
  longer aborts the host.**

## 3.2.0 — shipped as v3.2.0-beta.0

### Sequencer

- **Phrase, a third sequencer mode between Step and Gen.** For conventional
  electronic music: a bass line, riff, lead or stab that loops, fits your
  chords, varies at the ends of phrases and sits in the host's bars. Choose a
  Part (Bass, Riff, Lead, Stab). The harmony is a pedal on the tonic, a loop of
  up to four chord slots changing every 1, 2 or 4 bars (Ext 7 adds sevenths),
  or the keys you hold, which then steer and do not sound. Pulses and Rot set a
  Euclidean rhythm over a motif of one or two bars; the strongest pulse of
  each beat (each half bar for Lead) takes a chord tone, the others passing,
  neighbour and approach notes. Bars (4, 8,
  16) and Form (Loop, AAAB, AABA, ABAB) shape the phrase, and Var sets how much
  the last bar of a unit and the B units change: a note re-pitched, the last
  beat an octave up, a 16th run into the next downbeat, a ratchet, a silent
  last beat. ABAB ends its A units open and its B units on the root. Evolve
  changes a few notes of the motif at every phrase boundary. ⚄ rolls a new
  motif, Keep holds the one you hear, ↶ goes back, and From Step takes the
  Step pattern as the motif; switching from Phrase to Step puts the bar the
  phrase view shows into the step grid. A layer adds the line an octave away,
  the chord on the line's strong notes, or an Answer motif in the B units.
  Shuffle, Gate, Slide and Seq Octave apply. What a bar plays depends only on
  the motif, the settings and the bar number, so locating in the host or
  bouncing plays what was heard, and the motif is saved with the preset. The
  Launch Control XL buttons that switched Step and Gen now cycle Step, Phrase,
  Gen. Concept: `docs/PHRASE_SEQ_CONCEPT.md`.

### Language-Resonant Oscillator

- **A bowed string.** Violin, viola, cello, double bass, "bowed string", "arco",
  "bow" and their German forms now open `bowed_string`: a bow drawn across a
  waveguide string, with the string's losses set in hertz so it is the same
  instrument at every engine rate, a bow arm that bites at the start of the note
  and drifts in weight and speed, and a body of five violin resonances. Three
  controls: Place (near the bridge to over the fingerboard), Gut (gut to steel
  string) and Box (a cello's body up past a violin's). The bowed note sits a few
  cents sharp, more the higher it is played (about four cents at A4, thirteen at
  E6). The string follows the key to about 1.9 kHz at a 44.1 kHz engine rate and
  2.5 kHz at the 4× rate; above that the bow walks toward the middle of the
  string by itself. The plucked words (guitar, harp, koto, pizzicato) stay with
  `string`, whose own Bow control is unchanged.

- The singing bowl is missing from the oscillator's instrument list in this
  version.

### Generation

- **A prompt that names a note keeps every regenerate on that note.** With a
  trailing note in a prompt ("…, c3"), a new seed or a wide drift no longer
  makes a held note jump: the model often lands an octave or two away, and on
  "c3" it also makes real G4 sounds a twelfth up. Every new sample with a clear
  pitch is now moved exactly onto one note of the series, note and cents, as
  the synth's Tuning and Scale Root tune it: measured, the moved samples sit
  within about one cent of it. The series keeps the octave the sound already
  plays in; a sample that shows no octave of the named note goes to the note as
  the prompt writes it. The move is tape-style: up plays faster and lasts
  shorter, down plays slower and keeps its length, holding the first part of
  the material. A prompt without a note is left as the model made it, as is a
  sample without a clear pitch or more than two octaves from the target. A
  prompt edit or translation that keeps the note keeps the series; an edit
  that changes the note starts afresh, and so does a preset, a snapshot, Init
  or the restore when Re-Prompt is switched off. A loaded preset, snapshot or
  cache take with a clear pitch is what the next regenerate follows. The
  wavetable plays one period at a time at the key's pitch and is left alone.
  Within a session, internal Resynth still seeds from the model's own output;
  after a moved sound is reloaded from a preset or the saved session, it seeds
  from the moved sample. The Re-Prompt loop listens to the sample as it plays,
  and a recorded session replays with the same moves.

- **Loading a preset no longer brings back the old Re-Prompt state.** A Re-Prompt
  rewrite that was waiting for the next render still went into it after a
  preset, snapshot or Init was loaded, and then replaced the preset's prompt in
  the text field. A clean re-render still owed from switching Re-Prompt off
  fired on its own after the load and replaced the audio the preset brought.
  Both are now dropped when a preset loads.

- **A translation no longer overwrites newer prompts.** If a preset, snapshot or
  Init was loaded, or the text was edited, while a translation was running, the
  old prompt arrived in English over the new one. It now only replaces the text
  it translated, and the status line says when it was not applied.

- **After Re-Prompt is switched off, a saved preset holds the prompts you see.**
  Switching Re-Prompt off puts the original prompts back and renders them again.
  If you had typed in a prompt field while the loop ran, a preset saved
  afterwards still stored that typed text instead of the restored prompts.

- **A render still running when a preset, snapshot or Init loads, a session
  log starts playing or the plugin host recalls a state, is dropped.** It used
  to arrive after the load, replace the loaded sound with a render of the old
  prompts and set the seed to that render's. The status line says when a
  render was dropped.

- **The same holds for the oscillator.** An instrument still being written, or
  a Re-Prompt rewrite still running, is dropped when Init or a preset with an
  oscillator sound or cache loads, a session log starts playing or the host
  recalls a state. It used to replace the loaded instrument, its knobs and its
  cache, and clear the preset's name, so the next save went under a new name.
  A preset without an oscillator sound and a T5 oscillator snapshot leave it
  alone.

- **An instrument that lands while the T5 oscillator is shown no longer clears
  a neural preset's name.** It is only kept for when you switch back to the
  oscillator, so the preset has not changed, yet Save stopped offering to
  replace the loaded file. The name still goes when the oscillator is shown as
  the instrument lands, when the instrument goes into the oscillator cache, or
  when the loaded preset has an oscillator sound of its own.

- **An oscillator snapshot holding only a prompt now waits while an instrument
  is being written,** like one holding a sound already did. Recalled during a
  Re-Prompt rewrite, the rewrite of the previous prompt replaced the recalled
  one and was authored; recalled while an instrument was written, the next
  Re-Prompt step listened to that instrument but rewrote the recalled prompt.
  The status line says to recall when the instrument lands. A pass that a load
  has already dropped no longer holds any snapshot back.

- **Dimension Explorer offsets no longer carry over into a loaded preset.**
  Apply + Generate pressed while a render could not start (a Re-Prompt step
  listening, a tape replaying, no backend) left its offsets waiting, and the
  first render of the next preset, snapshot or Init carried them.

- **During a tape replay, the re-render owed from switching Re-Prompt off
  waits.** It was attempted on every timer tick of the replay and wrote "replay
  running" over the status line each time; it now runs once the replay stops.

- **Init, Save and Library are greyed out while a session log replays.** The
  patch is then the tape's: Save stored it as a preset of your own, and Init or
  a load from the Library changed it under the tape, which Stop then restored
  only in part.

- **Stopping a session log gives back your oscillator instrument.** If the T5
  oscillator was shown when you pressed Play and the tape had been recorded
  with the oscillator, Stop restored your patch but kept the tape's oscillator
  instrument, its prompt and its knob names: switching back to the oscillator
  played the tape's sound, and a save there stored it. Your instrument, its
  prompt, its knobs and the settings it asked for now come back as they were.

- **A render still running when you stop a session log now lands.** A render
  or an oscillator instrument asked for before Play that finished after Stop
  was dropped, and the status line said a new sound had been loaded while it
  ran. Stop gives back the patch it was asked from, so it now arrives as it
  would have without the tape. One that finishes while the tape still plays is
  dropped as before.

- **Re-Prompt switched off and on again while a render runs starts over from
  your prompts.** The render still running lands, but the loop no longer takes
  it as its first step: it listened to a sound made from the old loop's words
  and rewrote your restored prompts from it. Its first step is now the clean
  render of your prompts that switching off asks for. The same holds across a
  session log: its Play switches Re-Prompt off, and Stop switches it back on.

- **The session log has its own button in the status bar.** Session holds
  Record, Save Session Log… and Play Session Log…; recording was a switch on the
  Settings tab, and the other two sat in the Export menu. While the log
  records, the button carries an accent dot; a replay is never recorded, so
  the dot is off while a tape plays. Record and the Settings tab's Record Event
  Log are the same setting. Export writes a WAV again with one click.

- **Record switched on while a session log replays makes a log that plays.**
  The new log took no start patch then, and Play refused it ("no usable start
  patch"). It now starts from your patch, the one Stop gives back.

### Sample engine

- **Loop and ping-pong seams are found and faded the way sample editors do
  it.** The old search compared single samples, undid its own result in a
  second step, and ping-pong had no crossfade at all, so a turnaround was a
  bare reversal of the waveform, audible on nearly every preset. Now a seam
  candidate is a zero crossing of the same direction on both sides, scored
  over a window for value, slope and curvature, and the two regions the fade
  mixes are checked for coherence. The fade law follows that coherence: a
  linear blend where the sides match, equal-power where they do not. Loop
  mode fades the material before the loop start into the loop's tail; Ping-
  Pong fades the forward continuation into the reversed playback at both
  turnarounds, over the Crossfade time. Auto placement after a generation
  first compares the spectra of the regions a loop would join and only then
  aligns samples. Loop Optimize Off takes the markers literally (a ping-pong
  turnaround within ±2 ms of them), Low searches ±10 ms, High ±50 ms. A loop
  that starts at the very beginning of its sample, with nothing before it to
  fade in, fades the material after its end into its head instead. A held
  note that regenerates keeps playing its old sample exactly as it was under
  the Regen XFade, on its own playhead with its own loop points, while the
  new sample fades in; it used to be read through the new sample's loop
  points and clicked at every regenerate whose loop landed elsewhere. A
  transposed note that ends (OneShot) now plays out its last window instead of
  being cut one window early. The
  methods are the published ones (Polyphone and LoopAuditioneer's
  documentation, the music-dsp crossfade derivation, an expired Sony loop
  patent); the code is this project's own.

### MIDI

- **With a Launch Control XL selected as the MIDI output, an MPE controller no
  longer loses every fifteenth note.** Choosing an XL output made the synth
  ignore all notes on channel 16, which is the XL's encoder channel but also
  one of the channels an MPE controller rotates through. An Expressive E Osmose
  lands there on every fifteenth key, so that key made no sound. Only the XL's
  own echo of its mode switch is ignored now.
- **The sustain, sostenuto and soft pedals work with a Launch Control XL
  selected as the MIDI output.** A map of secondary parameters that answers on
  every channel held Inference Steps and four others on the pedal controllers
  64-69, so the sustain pedal did not hold and pressing it moved a parameter.
  Those five now sit on CC 59, 60, 76, 105 and 108.
- **The standalone tells MIDI devices apart.** It keeps the port every message
  came from, so volume and expression from another device work on every channel,
  though the XL's faders 3 and 7 send the same CCs, and a key on another device
  is a key even in the bytes of the XL's mode switch. A plugin gets one stream
  from its host with no origin, so there the channels decide: CC 7 and CC 11 are
  the faders' on channel 16 on the XL's DAW port and on channels 1 and 16 on its
  MIDI port.
- **Shift and a mode change on the XL no longer write a parameter.** On its DAW
  port the XL reports both on channel 7, and they landed on the bindings for
  CC 63 and CC 30. A switch to a Custom Mode now also hands CC 7 and CC 11 on
  channel 1 back to the faders, and selecting an XL output by hand brings back
  the volume and expression its faders may have pulled down.

## 3.1.2 — shipped as v3.1.2-beta.0

### The instrument

- **The dice composes a new pair on every roll instead of drawing from a fixed
  list.** Its right-click menu offers ten categories, each setting two kinds
  of sound against each other: *waveform × sound*, *voices* (a light vocal
  sound against a dark one), *no sound source*, *one attribute changed* (one
  source, two contrasting words), *instrument × instrument* (struck against
  sustained), *instrument × nature*, *instrument × machine*, *instrument ×
  voice*, *nature scene* and *groove* (one tempo on both sides). A roll draws
  each side from its category's word pools and decides which lands on A;
  *Any category* picks the category too. The 32 tested pairs became words in
  those pools, and the pairs are no longer tested. Pitch is no longer always
  C: speech, cries and laughter, words without a source and nature scenes
  leave it to the model, and grooves carry a tempo.
- **The dice no longer generates.** A roll writes the pair into both impulse
  fields as typing would: Generate or Return renders it, a running Regenerate
  takes it up at its cadence, and the cadence no longer drops to manual. The
  dice now dims only while a generation, a translation or a Re-Prompt step is
  under way, since each of them writes over the fields or stores them with the
  sound it made; a full Inference Cache or an unconnected backend no longer
  stops it.

## 3.1.1 — shipped as v3.1.1-beta.0

### The instrument

- **A dice on the T5 Oscillator rolls a tested pair of impulses.** It sits next
  to the translate flag, writes one of 32 A/B pairs into both fields and
  generates it, as a press of Generate would: the A/B slider, the engine,
  Resynth and the Semantic Axes act on the pair, and Regenerate drops to
  manual. Every pair was rendered at nine positions between A and B and on two
  seeds, on Stable Audio 3 Medium in the `SA3mus` slot with Linear injection,
  and every prompt ends in `, c3`. Right-click opens a menu of crossings — each
  prompt is tagged by how the sound unfolds, what vibrates and what makes it —
  and narrows the draw to one of them; only crossings with at least two pairs
  are listed, and the same pair never comes twice in a row. While a roll could
  not render its pair (a generation, a translation or a Re-Prompt step under
  way, the backend not connected, or a full Inference Cache, where Generate
  would play a stored variant) the dice is dimmed, its tooltip says why, and a
  click writes nothing.

### Under the hood

- The standalone LRO check records BlackHole through CoreAudio's AudioQueue
  instead of ffmpeg, whose capture dropped about one frame in ten, and before a
  take it proves the recorder holds time by recording bursts of known spacing.

## 3.1.0 — shipped as v3.1.0-beta.0, v3.1.0-beta.1

### The instrument

- **Every part of a written instrument is a whole instrument, and has its own
  fader.** An "a > b" transition and an "a through b" pair used to collapse into
  one part: the second end was written as whatever fed the crossfade, so its
  parameter lines went missing and only the first end reached a mix channel.
  Measured on "a vibraphone > a saw wave", the saw end came back as a single
  oscillator with one dead control where the library entry has five. The
  contract now asks for every part to be built in full, with every one of its
  parameter lines, and scales each by its own level — and a control frozen to a
  constant that nothing reads is handed back to the author like a compiler
  error, so the collapse cannot pass silently. Pitch stays shared for those two
  relations; they are one voice, and only the mixing is per part. Instruments
  written before this sound exactly as they did.
- **An LRO orchestra no longer stops after 100 hours.** The always-on voices
  were scored for 360 000 s; past that the performance ended and the render path
  kept reading Csound's frozen output — a held note became a standing 64-sample
  buzz, an idle synth permanent silence, until the next regeneration. The score
  now runs 2·10⁹ s (~63 years), and a preset written before today has its stored
  score rewritten as it is compiled, so it does not carry the old cliff either.
- **The Reading field says when an orchestra stopped its own performance.** A
  body can end the Csound performance from inside; the only symptom used to be
  silence. The engine latches that moment and the RUNNING station reports it with
  a warning dot, and regenerating the same text really does recompile instead of
  reporting success for an engine that can no longer sound.
- **The clarinet is a clarinet bore.** The library entry the LRO reaches for on
  a clarinet prompt is Csound's `wgclar` — reed, bore and bell — where it was FM
  standing in for one. Its first control is named for the blowing pressure it
  sets, not for the model's own argument, and the blown bottle's is corrected
  the same way. `wgclar`'s measured facts were re-read at the rate the plugin
  actually runs (4× oversampled), because the figures on record had been taken
  at 44100, which the oscillator never renders at.
- **Envelope curves became a continuous travel.** Each stage's shape was a
  five-entry choice (Log … Exp); it is now one bend control that passes through
  those five as named anchors and reaches beyond them on the release. Presets
  and event-log tapes written before this migrate to the matching anchor
  (`CalibrationMigration.h`, epoch 9). The ADSR display's three stages stopped
  sharing one width, so it draws what is set.
- **Shift is fine adjustment on every control that is dragged** — knobs,
  sliders, and the waveform brackets. It used to be on some and not others.
- **The LRO is at the level of the engines it is A/B'd against.** It was 12.4 dB
  quieter, so every comparison was decided by loudness before it was decided by
  sound.
- **Louder, and one level at every voice count.** The output gain no longer
  depends on the voice-count switch, so a single note is as loud at 16 voices
  as at Mono. Dense chords reach the standalone's output ceiling sooner.
- **MPE:** the zone layout is `juce::MPEZoneLayout`'s now, and an NRPN can no
  longer declare a zone or have its data byte read as a bend range. A parity
  suite freezes what the hand-written path could do.
- **The in-app manual** describes the instrument instead of defending it, says
  what the player sees rather than what the code does, and the Re-Prompt section
  says that its ear hears the bare oscillator, not the speakers.
- **A cache take records the same run on a fast and on a slow computer.** Filling
  a cache used to sample the Drift wherever the machine happened to be ready: a
  render in flight let the cadence point pass unused while the sweep carried on,
  so a quick computer caught the trajectory every bar and a slow one every few —
  and Resynth's carry and the Re-Prompt rewrite skipped the same steps with it.
  The new **A/S** switch in the CACHE row holds the generation parameters at each
  cache point until the render lands and then steps them on by exactly one
  Regenerate interval, so the recording is a property of the settings and not of
  the hardware. Everything audible the Drift reaches keeps moving throughout. A
  finished take plays back like any other cache, now including with a Re-Prompt
  stance engaged: the recording is that evolution, so it repeats rather than
  being re-rendered differently every cycle. The switch has the cells the 32- and
  64-deep caches used to hold — presets that deep ran to hundreds of megabytes —
  and the remaining depths gained the room to be readable at any window size. A
  preset saved at 32 or 64 still loads, with its cache kept at 16.
- **A Snap recall no longer crackles.** The voice sum fades out over 5 ms, the
  recall is written into that gap, and the sound fades back in over 5 ms. A new
  sample then arrives through the Regen XFade crossfade, as on a regeneration;
  an LRO slot's orchestra arrives through the engine's crossfaded swap. Delay
  and reverb tails ring on across the fade. The cost is a dip in the dry sound
  of roughly 13–17 ms on every recall, and the recall lands about one host
  period later than before. An offline render gets no fade. The digit keys 1–4
  recall on key-down only, so auto-repeat no longer recalls a slot again and
  again, and the synth panel lays itself out once per recall instead of once per
  changed choice box.
- **A setting that changes under a sounding note ramps instead of stepping.**
  A Snap recall, a preset, automation or a MIDI CC used to step these at a block
  or sub-block boundary, and the step clicked. Cutoff, key tracking, resonance,
  mix and drive, an envelope's target and amount, and master volume now reach a
  playing voice over 1 ms. A change of filter model, slope, type or on/off
  crossfades from the old filter to the new one, which first runs over the last
  10 ms of the voice's input so that it does not start from silence. The output
  gain moves along a smooth curve, and every gain ramp starts from the level
  last heard, also after bypass, after idle and after the host re-prepares the
  plugin.
- **Changing WT Frames no longer drops out.** The re-slice held the audio for
  its whole computation: 19–35 ms of silence on a recall that changed the frame
  count. It now computes beside the audio and runs once per change, whether the
  change comes from the box, automation, a MIDI CC, a Snap recall or a preset,
  and whether the editor is open or not. Opening the editor no longer re-slices,
  and a MIDI CC mapped to WT Frames can no longer lock the audio and the editor
  against each other.
- **The SVF's 6 and 18 dB slopes work at the top of the cutoff range.** With the
  cutoff at 20 kHz — the knob's default, and where key tracking clamps — they
  ran on an unset coefficient until the cutoff first moved on that voice: silent
  as a low-pass, the full band as a high-pass.
- **The reverb no longer runs away on a short block.** When a host called with
  fewer samples than it had prepared for, the reverb read its own previous
  output back in as input, and the algorithmic reverb grew without bound within
  about a second.
- **All Sound Off, All Notes Off and Reset All Controllers do what the MIDI
  spec asks.** A DAW sends them on transport stop and on locate, so this is heard
  in ordinary use, not only from a panic button.
  - All Sound Off (CC 120) cuts every voice within a few milliseconds. It used
    to release over the patch's own release time, up to 10 s.
  - All Notes Off (CC 123) is a key-up for every note. It resets no controller,
    and the pedals keep what they hold: with the sustain pedal down, the notes
    ring until it comes up.
  - Reset All Controllers (CC 121) leaves channel volume alone; with CC 7 at 40
    the instrument used to jump +10 dB. It no longer retunes or silences a note
    that is still sounding, or detaches it from its MPE channel.

  The panic button still cuts everything.
- **A panic leaves no arpeggiator or sequencer note behind.** Switching the
  arpeggiator on while a sequencer note sounded could leave that note droning
  until the next panic. After a panic, the sequencer's, the arpeggiator's and a
  drone's notes no longer answer the mod wheel or pressure through their
  release, and a sliding step no longer carries on a note the panic has ended.
  A sequencer step no longer cuts a key held on the same pitch.
- **Per-note MPE expression stays with the finger that plays it.** A controller
  that rotates its member channels hands a new key a channel on which a released
  note may still be sounding. That key's pressure, bend and slide used to drive
  the old note as well: it swelled back up, brightened again, or its bend
  jumped. Poly pressure now ends with the key: a note pressed hard, or pressure
  that arrived just after its key-up, no longer holds that note's pressure up
  for the rest of the session. A note held by a pedal, taken over by the
  arpeggiator or continued by a sequencer slide no longer answers someone else's
  finger. Still open: releasing a key on the pitch a drone holds can leave the
  drone at that key's last pressure.
- **Every row of the Expression column picks its own source.** Each target now
  has a source beside its depth: velocity, per-note bend (X), MPE Y (CC 74) or
  pressure. Y used to be wired to the cutoff alone, at ±4 octaves around an
  assumed centre, so on a controller that rests Y at the bottom (measured on an
  Osmose) every MPE note sat about four octaves dark. Y is now read as the travel
  from where the note began, so the same movement means the same thing whether
  a controller rests Y at the bottom or in the middle. A fresh patch routes level
  to pressure and cutoff and scan to Y, all at depth zero, and the pitch row
  routes X to the per-note bend; moving that row to another source switches the
  bend off. A preset written before sources existed plays as it did, because all
  of its depths meant pressure. LRO instruments that read the timbre control
  now see its rest at 0 rather than at the middle, so they can sound different
  at the same settings. An aftertouch bar's first drag no longer starts in the
  negative direction.
- **An MPE tab shows what the controller sends.** A controller announces its
  zone and bend range once, at power-on or when its MPE mode is chosen, and a
  plugin opened later never hears it. The new tab beside Settings shows which
  channels carry notes, whether a zone and a bend range were transmitted, how far
  the lateral lean reaches, CC 74's span and which kinds of pressure arrive. It
  sets the per-note and the master bend range by hand, and what a full lateral
  lean is worth as a modulation source. All three belong to the machine, not to
  the preset. Without a transmitted range, the per-note bend range is now the
  MPE spec's 48 semitones instead of 24, so such a controller bends over the
  whole interval it means instead of half of it.
- **Aftertouch travels the cache, one position per note.** The Cache row steps
  through the cache positions the way Re-Prompt steps, and with several notes
  held each follows its own position instead of all changing sample together.
  The LRO has a cache of its own: a slot holds an authored orchestra with its
  prompt, reading and knobs, so sixteen of them take a few kilobytes. The cache
  depth follows the Duration — 16 positions up to 12 s, 8 up to 24 s, 4 up to
  48 s, 2 up to 96 s — and a depth the Duration cannot afford is dimmed. While a
  control is dragged, the positions rebuild once the hand has rested for 250 ms,
  and never later than 2 s. A preset stores a cache only when it holds entries,
  and reopening akróasys no longer brings back the last sitting's cache. With
  several notes on different positions, the waveform and the Cache row's
  highlight show no single one.
- **The Expression column and the effect lamps show only what is active.** A
  row reads OFF while its depth is zero and it still stands where it shipped;
  a preset written before expression sources used to light fifteen rows. Delay
  and reverb at Mix 0 read OFF, a modulated Mix counts as in play, and the
  cell's fill still shows the switch a click toggles.
- **On the computer keyboard, a key struck again plays again, and no note starts
  by itself.** A key released and struck again within 20 ms made no second note.
  On macOS the system can report a key as held that nobody presses (measured:
  the key for C); that note used to sound and hang whenever another key was
  played, and go dead after a panic. A note now starts only on a keystroke.
- **Smaller fixes.** Letting the sostenuto pedal up no longer silences a note
  the sustain pedal still holds. In step recording on macOS, a modifier change
  while Space is held no longer adds a rest, and the Space rest no longer goes
  dead after its key-up went to another window; a Command tap while Space is
  held still adds one. The known-tags cloud in the preset drawer uses the room
  the drawer has instead of two rows.

### Under the hood

- **The 27 STK opcodes are available to Csound bodies on macOS.** `libstkops`
  was in the payload all along and declined to register because STK's data files
  had no `RAWWAVE_PATH` to be found through; the 41 `.raw` files now ship as
  `Contents/libs/rawwaves/` and both the plugin and the backend point the
  variable at them. The bundler and the verifier keep module and data together,
  because a file STK asks for and cannot find aborts the host process. No
  library entry uses one yet. What they are:
  [`docs/STK_OPCODES.html`](docs/STK_OPCODES.html).
- The LRO measurement tools now measure the Csound the app ships rather than
  whichever one the machine happens to have installed.
- The Windows backend smoke-test in CI no longer reads a still-locked log file
  as a backend that failed to start — the failure that broke the v3.0.0-beta.2
  tag run on a commit that had passed on `main` four minutes earlier.
- **Under CLAP, the audio thread and the editor no longer race.** The CLAP
  wrapper calls the audio callback without JUCE's callback lock, which
  everything that hands samples and wavetables to the audio thread relied on.
  The audio callback now takes the lock itself, and the sampler's audio path no
  longer takes a mutex to read a snapshot.
- **A note-on no longer allocates memory on the audio thread.** A switched-off
  debug log still built its message, eleven allocations per note. A new test
  counts allocations through the real audio callback, and it reads zero.

## 3.0.0 — shipped as v3.0.0-beta.0 … v3.0.0-beta.2

Two things make this a major version: the instrument is renamed, and it gains a
second oscillator built on a different principle from the first.

### New: the Language-Resonant Oscillator (LRO)

A second oscillator, peer to the existing one, in which **the sounding program
itself is generated at run time by a language model from a description in
ordinary language, then compiled and executed as the instrument's voice
source.** First landed 2026-07-22 (`3728a42f`).

The architecture:

1. The player types a description of an instrument ("a bowed cello", "bright
   shimmer degrading to a dark rumble"). No code, no parameters, no keyword
   vocabulary.
2. A **curated, parametrised library of synthesis code** is held beside the
   model — currently 30 instrument bodies, 51 sound-character words and 17
   motions, each entry carrying real Csound source, the synthesis method it
   implements, a published source for that method, and named parameters with
   ranges and one-line glosses (`backend/lco_library.json`).
3. **Two-turn consultation.** In the first turn the model is shown the library's
   index and *names the entries it wants opened*; nothing is matched to it by
   keyword and nothing restricts it to what it opened. In the second turn it is
   shown those entries in full and writes a complete Csound orchestra
   (`backend/lco_write.py`).
4. A **fixed host scaffold** is the only contract: sixteen voice channels, gate,
   frequency, velocity, pressure, timbre and trigger per voice, `ksmps = 64`,
   and the rule that the body shapes spectrum and timbre while the host's
   amplitude envelope owns loudness. The model writes the instrument; it never
   writes the transport, the polyphony or the envelope
   (`src/dsp/CsoundEngine.cpp`).
5. The orchestra is **compiled and performance-checked before it is allowed to
   play** — it must compile and produce non-silent output for a quarter of a
   second. A failure is fed back to the model as a repair round rather than
   falling back to anything.
6. **The player's control surface is derived from the generated program.** A
   parameter line from an opened library entry that survives into the body the
   model actually wrote becomes a knob on the panel, carrying the library's
   name, gloss and range and the model's chosen value; a line the body never
   reads does not become a knob (`src/dsp/LroControls.h`).
7. The compiled orchestra is **hot-swapped into the running audio engine**
   without an audible break, and travels inside the preset as source text.

The library orients the model rather than
constraining it: it may combine any number of methods in one program, layer up
to three bodies, morph one into another across a note, drive one with another,
or write something the library does not contain at all.

The full technical description, in the form a third party can read and cite, is
[`docs/LRO_TECHNICAL_DISCLOSURE.md`](docs/LRO_TECHNICAL_DISCLOSURE.md).

Milestones, dated: Csound detection and engine wrapper 2026-07-16 (`3d7663a4`);
voice bridge and playable engine mode 2026-07-17 (`cf21475a`); **the language
model writes the orchestra** 2026-07-22 (`3728a42f`); the panel derives its
knobs from the written body 2026-07-30 (`a8b45824`, `0e7f9709`); per-part levels
2026-08-01 (`8c36dc13`).

### New: the authoring trace

The LRO's panel shows the whole authoring path rather than a progress bar —
nine stations covering what the model was given, which library entries it asked
to have opened, its reasoning as it streams, the orchestra it wrote, a repair
round if the first attempt failed, and whether the result compiled and played.
A station that does not appear is itself information. Hold the panel to read the
Csound the model wrote.

### New: Csound ships inside the app

Csound 6.18.1 travels in the bundle on macOS, Windows and Linux, linked
dynamically as LGPL 2.1 requires. Nothing needs installing. Linux takes the
distribution's `libcsound64-6.0` in the Debian package and has no scanned
synthesis (`scanu`/`scanu2`/`scans`).

### New: one language model for the whole instrument

Gemma 4 12B (QAT, 4-bit GGUF, run through llama.cpp) writes the LRO's Csound,
translates prompts to English and drives Re-Prompt. Alternatively an external
provider — OpenRouter, Mistral AI, IONOS, Mammouth AI, Anthropic, OpenAI, a
local Ollama, or any OpenAI-compatible endpoint — with only the text step
leaving the machine. The separately-installed 1.5B translator is gone.

### Also in 3.0.0

- **CLAP plug-in format on macOS.** The `.pkg` now installs a fourth artefact,
  `akroasys.clap`, into `/Library/Audio/Plug-Ins/CLAP` — selectable in the
  installer like the VST3 and the AU. It is the same instrument: one processor,
  one parameter set, one preset format, built from the same shared code by
  [clap-juce-extensions](https://github.com/free-audio/clap-juce-extensions).
  Windows and Linux keep Standalone + VST3. (Not to be confused with CLAP the
  audio-text model that Re-Prompt listens with — same acronym, unrelated thing.)
- **MPE is now declared, not just implemented.** The synth has always parsed a
  full MPE zone from raw MIDI; it never told the host so. CLAP hosts and Logic
  now see it and send per-note channels. The zone layout is read from the MPE
  Configuration Message as well, so channel 16 is treated as the member channel
  it is in the fifteen-channel lower zone every host defaults to — one note in
  fifteen no longer sends its pressure and slide to every voice.
- **Five envelopes** instead of three, with COPY/PASTE between the tabs.
- **Amp effects chain** — distortion as an overdriven amplifier, tremolo with
  four shapes, chorus and phaser, behind the voices.
- **Advanced/Easy view removed.** The toggle that remains switches oscillators.
- **Every engine's shared controls in one top bar**, with the tuning selector
  and the octave switchbox.
- **Re-Prompt listens on both oscillators** — for the LRO it renders a probe of
  the compiled orchestra and hands that to CLAP, rather than re-reading its own
  text.
- **A preset restores what it does not say.** A preset file that leaves a
  setting out now loads that setting's default. Before, a missing entry was read
  as a literal zero — so a hand-edited, converted or older-format file could
  arrive with the filter closed down to 20 Hz, the amplitude envelope at no
  depth, the sequencer at 0 BPM, the loop reduced to a sliver, or the output
  three decibels down, none of which looks like a gap once loaded. Files this
  instrument writes itself carry every entry and load exactly as before; the
  rule third-party writers can rely on is now written down in
  `docs/PRESET_FORMAT.md`.
- **A preset's loop window no longer depends on which preset you loaded
  before it.** The two loop markers were applied one at a time, and each was
  held back by the other one's leftover position from the previous patch — so a
  preset whose loop begins later than the last one ended started somewhere it
  had never been saved, and stayed there, because the lock that preserves a
  preset's markers also stops the automatic re-bracketing that would have
  corrected it. Ten of the 46 presets in the UCDCAE AI Lab bank were affected.
  They now load the loop they were saved with, every time. Nothing about the
  files changes — they always held the right window.
- **Session log** (`.t5evt`) — opt-in recording and replay of a playing session.
- **The in-app manual rewritten** against the code, with the two oscillators as
  peers and background chapters on Csound's MUSIC-N lineage and on the code
  library.

---

## v2.5.3-beta.1 — 2026-06-30

- **Fix: CUDA on small-VRAM cards.** The prompt translator is pinned to CPU where VRAM is tight, and `T5YNTH_CUDA_FP32` forces fp32 when a card's fp16 path misbehaves.
- **Presets: cross-device presets are flagged** on the detail card, so a preset made on another machine's device announces itself before it is loaded.
- **Delay: `Tp4`** restores the legacy additive tape wobble beside the newer voicings.

## v2.5.3-beta.0 — 2026-06-29

- **Delay: Tape and BBD character presets.** The delay-type buttons become a combo box; each family carries named characters instead of numbered variants.

## v2.5.2-beta.1 / v2.5.2-beta.0 — 2026-06-26 / 2026-06-25

- **New: BBD delay mode**, with tape playback rolloff that darkens with delay time rather than only with age.
- **Delay: per-mode Damp** with an intrinsic tape baseline and an honest percentage label.
- **New: step recording.** Double-click *Step* to play notes into the grid; Space or a sustain pedal enters a rest.
- **Keyboard: the typing map reaches ~2 octaves** (`o l p ö ä ü # +`).

## v2.5.1-beta.0 — 2026-06-23

- **New: CORE MONITOR.** The generative sequencer's Strand 1 slot holds a read-only phosphor-green readout that names each pattern mutation as it fires — the operation, the result, and the rule that chose it.
- **Generative sequencer: Range as a compact switchbox**, per-strand group cards, roles and tempo multipliers in one row.

## v2.5.0-beta.1 / v2.5.0-beta.0 — 2026-06-22

- **New: the Delta panel.** Semantic Axes and the Dimension Explorer share one box behind a two-segment switch; the DimExplorer inherits the freed band and gains a binned |A−B| focus-spectrum mini-view.
- **New: looping envelopes** as a self-retriggering A→D→Hold→R cycle, with a Loop toggle in each envelope header. In loop mode Sustain becomes the hold time.
- **New: tabbed settings overlay** with the filter-oversampling control.
- **Drift: its own BPM-sync division range**, 1/4 … 64/1 — slower than the LFOs and the delay.
- **Filter: LP/HP/BP as a type toggle.**
- **Re-Prompt and Translate are gated** on the translation model actually being installed.

## v2.4.0-beta.0 — 2026-06-19

- **New: the delay is reworked** into Digital / Ping-Pong / Tape multi-head voicings.
- **New: graphical ADSR editor**, replacing the faders. Clicking a segment body cycles that stage's curve.
- **New: continuous signed per-stage velocity sensitivity.**
- **UI: module cards** for the FX Delay/Reverb sections and the generative sequencer's Euclidean controls.

## v2.3.0-beta.0 — 2026-06-12

- **New: Resynth.** A generation can start from a waveform instead of from pure noise and denoise away from there — an audio-conditioned feedback loop with an anti-convergence controller, an Off→Full slider, drift as a target, and preset/snapshot persistence.
- **Presets: a maintainer checkout writes bank presets directly**, so the live preset directory is the git checkout.

## v2.2.0-beta.1 / v2.2.0-beta.0 — 2026-06-06 / 2026-06-04

- **New: Stable Audio 3.** SA3 Small Music and Small SFX with the t5gemma text encoder, a model-metadata IPC channel, and the layer-split slider clamped to each model's own DiT block count. First landed 2026-05-26.
- **Filter: the Warp algorithm becomes true ZDF**, with per-style resonance recalibration and output makeup that holds level parity across styles.
- **Setup: per-row inline download progress**, cancel, and a `~/Downloads` pre-scan.
- **Fix: preset JSON is decoded as UTF-8**, not Latin-1 — the cause of prompt mojibake after a restart.

## v2.1.0-beta.1 / v2.1.0-beta.0 — 2026-06-03 / 2026-06-02

- **Held voices follow a new generation.** Granular and Freeze voices crossfade-morph live when inference returns, rather than being cut or frozen on the old buffer.
- **New: MIDI Panic** in the status bar.
- **Presets: "+ Bank" is decoupled from Save**, and a name that exists in another bank blocks the save rather than silently shadowing it.
- **UI: the scan playhead** is drawn in its own colour across the full waveform height.

## v2.0.2-beta.0 — 2026-05-23

- **New: curated tag vocabulary** with a click-to-add cloud and autocomplete; long-press a tag row to drag it onto the detail card.
- **Presets: edits to the UCDCAE bank fork to My Presets** with a mandatory rename, so the shipped bank cannot be edited in place.
- **Presets: session snapshots persist in `.t5p`**, and the FLAC v4 write/read path is active.

## v2.0.1-beta.0 — 2026-05-20

- **New: Semantic Axes master Amount**, a single attenuator over all three axis slots.
- **Fix: embedding-noise sigma halved** so the slider has usable resolution across its range.

## v2.0.0-beta.1 / v2.0.0-beta.0 — 2026-05-17

- **New: Easy view.** A second, compact layout for the whole instrument — generation column, oscillator, filter, LFOs and modulation — switched from the engine title. (Removed again in 3.0.0, where a single layout replaces both.)
- **New: true L/R stereo filter path.**
- **New: in-plugin sync of the UCDCAE AI Lab preset bank** from GitHub.

## v1.9.0-beta.1 — 2026-05-16

- **New: Granular engine.** Adds a third engine beside Sampler and Wavetable. Granular reuses loaded/generated sample material but renders through its own texture engine with pitch-independent grain timing, conservative texture macros, stereo spread, and sample-near defaults.
- **UI: Granular integration.** Engine selection now exposes Sampler / Wavetable / Granular, with the Granular controls aligned to the existing one-line engine menu style.
- **Fix: Granular normalisation and modulation targets.** Granular `Norm` now normalises the mono freeze input that the engine actually renders from, and Env/LFO target order is aligned around Filter / Scan / Pitch / Delay / Reverb / Noise.
- **UI: compact startup layout.** LFO, Drift, and Regenerate controls now size their menu/button cells from actual label text so the default window width does not crush Scan/Magnitude/max controls.

## v1.8.0-beta.1 — 2026-05-10

- **New: sequencer one-shot sample slots.** Each Step Sequencer step now has three compact sample slots for drum-style one-shots. Samples are copied physically from the current P1→P3 waveform region, each slot has Normal / Accent / Mute cycling, and the slots are saved inside presets together with their WAV data.
- **New: T5 oscillator snapshots.** The Generation column now has a `SNAP OFF / 1 / 2` switchbox beside the inference cache controls. Long-clicking slot 1 or 2 stores the current main sound and T5-Osc state from the beginning of the long click; short-clicking recalls the snapshot.
- **New: preset-persistent inference cache.** Presets now save cache capacity and already generated cache audio entries by default, then restore them on load so cached alternate generations survive the preset round-trip.
- **UI: compact Snap / Cache row.** Snapshot and cache controls share one switchbox-style row using the same bordered button format as the Engine controls.

## v1.7.0-beta.1 — 2026-05-01

- **New: BPM-sync for LFOs, Drift, and Delay.** Each of the three LFOs, three Drift LFOs, and the Delay-Time control now has a clock-icon toggle that swaps the free-rate slider for a musical division (`16/1` … `1/32`, including triplet `T` and quintuplet `Q` variants). The slow end (`16/1`, `8/1`, `4/1`, `2/1`) gives drift cycles spanning multiple bars — suited to slow harmonic motion and long auto-regen swings. Sync follows the host transport when the DAW is playing; in standalone or with the host transport stopped, the in-app sequencer (step or generative) takes over; if neither is running, the rate freezes at the last-seen host BPM and falls back to the Seq-BPM field as a last resort. The UI swaps the rate/time row for a division stepper when Sync is on.
- **Fix: clock-mode persisted across preset loads.** Loading a pre-v1.7 preset would inherit whatever clock state was last touched in the host process — Drift 1's clock would mysteriously stay on Sync after loading a vanilla preset. The state restore now patches missing clock-param defaults straight into the loaded ValueTree, so the swap is atomic and old presets land at Off / `1/4` as intended. Old `.t5p` JSON imports get the same explicit-default treatment.
- **Fix: injection mode persisted across `.t5p` loads.** Pre-injection presets (saved before v1.6) didn't carry the injection-mode field, so loading one would leave the panel on whatever mode (e.g. Combo 3) was active before — and the resulting audio no longer matched the preset's source. Old presets now default to `linear / 0.75 / 4 / 16` on load, reproducing the original A↔B crossfade behaviour they were generated with.
- **Fix: LFO Free / Trigger mode.** Trigger mode previously had no audible effect — per-voice LFOs were reset on note-on but their output was never read by the voice rendering, so all voices kept tracking the same free-running global LFO regardless of mode. Voices now consume their own retriggered LFO for per-voice modulation (filter, pitch, scan) when Trigger is selected. Free mode is unchanged. Global FX targets (Dly Time/FB/Mix, Rev Mix) keep using the global LFO since the FX bus is shared across voices.
- **Fix: delay dry/wet curve.** The Delay's mix knob was a hybrid that attenuated the dry path by 30 % at full wet (mislabelled as "parallel send-bus"); cranking the mix could feel like the delay was eating the signal, especially in external loopbacks. The mix is now a true crossfade — `out = dry × (1 − mix) + wet × mix`, identical to the Reverb's curve. At mix = 1 the dry path vanishes and only the delay tail (with its own feedback) remains.

## v1.6.0-beta.1 — 2026-04-30

- **New: polyphonic generative sequencer.** The Generative Sequencer grows from a single Euclidean / Turing-Machine voice to up to **five independent strands**, each with its own Div×, octave offset, dominance, role, and panning. Strands draw from a shared **Pitch Field** (12-bit pitch-class set with Static / Drift / Transform / Pivot evolution modes) so harmonic coherence is provided at the field level rather than per-event. Coordination is handled via priority displacement (DensityBudget) caps. New in-app Manual sections cover strand roles, the pitch field, and the principles behind ensemble-aware coordination. State is persisted in `.t5p` JSON and `.t5seq` files; the older single-strand format is restored as Strand 1 with the others muted.
- **New: Injection Modes.** The Generation panel grows a six-button mode row above the Alpha slider. The classical A↔B movement is now one of six modes — *Linear*, *Step-in*, *Layer*, *Combo 1*, *Combo 2*, *Combo 3* — that select different ways Impulse B enters Impulse A inside the diffusion pipeline. Linear preserves bit-for-bit compatibility with prior versions; the other five modes operate on the diffusion sampler steps and on individual DiT block cross-attention layers. See the in-app Manual §1 for the user-facing description and ARCHITECTURE.md §6.5 for the mechanics.
- **Step-in mode** — early sampler steps see Impulse A only; after a transition step the cross-attention conditioning swaps to a Step-in-controlled blend of A and B. Drives a single intensity slider (0–1) coupled to both the transition point and the late-phase blend amount. Implemented as a `DiTWrapper.forward` kwargs swap on the inner sampler.
- **Layer mode** — a two-thumb range slider defines a B-zone over the 16 DiT blocks. Per-block forward_pre_hooks override each block's cross-attention context with a sigmoid top-hat blend of A and B. Built for surgical "this impulse only on these layers" experiments.
- **Combo 1 / 2 / 3** — preset combinations of step phase × layer band, each with a hardcoded layer range and a Step-in-style intensity slider. Combo 1 = surface (blocks 0..4), Combo 2 = broad mid (blocks 4..12), Combo 3 = narrow center (blocks 6..10). Hard layer mask (no edge softening) so slider=1 is genuinely 100 % B in the band's blocks.
- **Per-mode slider memory.** Step-in and the three Combo modes each remember their own intensity-slider value, so A/B-ing them by clicking buttons does not destroy the last-used position of any individual mode. Linear and Layer already had independent state.
- **Mode buttons trigger regeneration.** Clicking any of the six mode buttons fires a fresh inference with the newly selected mode, matching the existing slider/drift auto-regen UX.
- **Slider-scale fix.** The Step-in/Combo intensity slider now displays 0–1 (was 0.5–1.0) — internal mapping onto the audible region of `injection_transition_at` / `late_phase_alpha` is unchanged. Old presets reload their stored value into the corresponding mode slot, but their effective rendering may differ since the slider value is no longer remapped before being sent to the backend.

## v1.3.0-beta.1 - 2026-04-24

- Expanded the instrument from an early beta into a fuller text-to-sound workflow with independent wavetable extraction regions, shared P1/P2/P3 traversal controls, and a clearer wavetable start-point model.
- Added session persistence for the standalone app so working states survive quit/relaunch instead of behaving like disposable test sessions.
- Reworked the preset workflow with factory presets, `INIT`, explicit P1/P2/P3 locks, auto-trim support, and cleaner preset migration/loading behavior.
- Broadened the musical control surface with a microtuning system, non-Western scales, Shruti support, sampler-mode tuning support, and a more expressive generative sequencer.
- Extended modulation and motion design with drift random waveforms, additional drift targets, sample-and-hold LFO support, ghost sliders, and a denser but more legible sequencer layout.
- Moved the user-facing setup flow toward installer-first distribution on macOS, added a Windows installer path, and tightened model/preset placement around per-user defaults with system-wide scan fallbacks.
- Improved the guided onboarding and in-app documentation with the embedded manual overlay, clearer install guidance, and a more robust download/setup flow for model assets.
- Hardened backend startup, model discovery, and download handling so failures surface more clearly and model paths behave consistently across packaged installs.
- Stabilized playback and interaction around generate/regenerate, active-voice sampler behavior, modulation editing, shutdown, and repaint-heavy GUI paths.
- Kept the core dependency baseline unchanged across the beta line: `backend/requirements.txt` and the top-level CMake `FetchContent` pins for `nlohmann/json` and `signalsmith-stretch` did not change between `v1.0.0-beta.1`, `v1.0.0-beta.2`, and `v1.0.0-beta.3`.

## Notes

- `v1.3.0-beta.1` keeps the release on the beta line while the broader rollout (VST3/AU and additional public platforms) is still unfinished; the current tagged release asset remains the macOS installer only.
- The version number stays monotonic with the older internal `1.2.x` build line and avoids another downgrade in bundle / installer versioning.
