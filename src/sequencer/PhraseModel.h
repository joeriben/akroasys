#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <string>

/**
 * Phrase sequencer — the pure model (docs/PHRASE_SEQ_CONCEPT.md §3).
 *
 * Everything in here is a function of its arguments: no state, no allocation,
 * no locks, no JUCE. The audio thread (T5ynthPhraseSequencer) and the message
 * thread (phrase view, Dice / Keep / From Step) call the same functions, so
 * what the GUI shows and what the audio thread plays cannot drift apart.
 *
 * Determinism (§3.9): the notes of bar b are a function of (stored motif,
 * its seed, the parameters, b). Every random draw is a hash of the seed and a
 * position, never an RNG stream.
 *
 * Positions are in quarter notes; a 4/4 bar is 4.0. The motif lives on a 4/4
 * grid of `stepsPerBar` steps measured from each bar start; a shorter host bar
 * truncates it, a longer one leaves the tail silent (§6, non-4/4 is open).
 */
namespace PhraseModel
{

static constexpr int kMaxBarSteps   = 16;              // 1/16 grid
static constexpr int kMaxMotifSteps = 2 * kMaxBarSteps; // Len 2
static constexpr int kMaxVoices     = 7;               // R 3 5 6 7 9 11
static constexpr int kMaxEvents     = 384;             // per rendered bar
static constexpr int kMaxWideSpan   = 31;              // semitones, lowest to highest voice
static constexpr int kMaxPhraseBars = 16;              // Bars 16

enum class Part : int { Bass = 0, Riff, Lead, Stab };
enum class Harm : int { Pedal = 0, Keys, Chords };
enum class Form : int { Loop = 0, AAAB, AABA, ABAB };
/** ChordPlus is Chord in a wide voicing (voiceChordWide). Neither does anything
 *  for Stab, which is the chord already. */
enum class Layer : int { Off = 0, Octave, Chord, Answer, ChordPlus };
/** Which tones the chords have above the root, any of them together. */
enum class Ext : int { None = 0, T3 = 1, T5 = 2, T6 = 4, T7 = 8, T9 = 16, T11 = 32, Triad = T3 | T5, All = 63 };
constexpr Ext  operator|(Ext a, Ext b) { return static_cast<Ext>(static_cast<int>(a) | static_cast<int>(b)); }
constexpr bool has(Ext e, Ext tone)    { return (static_cast<int>(e) & static_cast<int>(tone)) != 0; }

/** What a step IS (§3.4). Approach directions name the motion INTO the
 *  target: ApproachUp comes from the scale step below T and rises into it. */
enum class Fn : std::uint8_t
{
    Rest = 0,
    ChordTone,
    Repeat,
    Octave,
    Passing,
    NeighbourUp,
    NeighbourDown,
    ApproachUp,
    ApproachDown,
    ApproachChromatic,
    Count
};

enum Member : std::uint8_t { Root = 0, Third = 1, Fifth = 2, Seventh = 3, Ninth = 4, Eleventh = 5, Sixth = 6 };

struct Slot
{
    Fn           fn     = Fn::Rest;
    std::uint8_t member = Root;     // ChordTone only
    std::int8_t  octave = 0;        // ChordTone only, −1..+1
    bool         accent = false;
    bool         slide  = false;    // forced slide (From Step); generated motifs leave it off
};

/** A motif's slots and the shape they were made for; when the parameters
 *  still match that shape the slots play verbatim, and when they do not,
 *  fitMotif() derives the heard motif without touching them. */
struct MotifBody
{
    std::array<Slot, kMaxMotifSteps> slots {};
    int           len         = 0;    // bars, 1 | 2; 0 = empty record (fits nothing)
    int           stepsPerBar = 16;   // 1 2 4 8 16
    int           pulses      = 4;
    int           rotation    = 0;
    Part          part        = Part::Bass;
    std::uint32_t seed        = 1;

    int numSteps() const { return len * stepsPerBar; }
};

/** The stored asset. */
struct Motif : MotifBody
{
    int           origin      = 0;    // phrase index evolution counts from (§3.8)

    /** Keep: the motif heard in the phrase before the one it was kept in.
     *  A phrase before the origin plays the motif itself, so without it the
     *  origin phrase's first bar would enter from the motif's own last bar
     *  rather than from what preceded it when it was heard. The first bar of
     *  the origin phrase enters from it (entryNotes renders the bar before
     *  with it), so the entry follows every later change of
     *  the config as it would without the Keep. It names the phrase it
     *  preceded (leadInPhrase) and applies only while that phrase is the
     *  origin; otherwise the phrase before leads in, as for a motif without
     *  one. */
    bool          leadInKept   = false;
    MotifBody     leadIn;
    int           leadInPhrase = 0;
};

/** A kept lead-in as a motif of its own, to fit and render it. */
Motif leadInMotif(const Motif& m);

/** Motif::origin of a motif stored while the transport is stopped: it starts
 *  evolving from the phrase where it is first heard, which the scheduler
 *  fills in when the next start reads the motif (§3.8). Where playback
 *  resumes is the host's choice, so it cannot be known earlier. */
static constexpr int kOriginAtNextEntry = std::numeric_limits<int>::min();

/** Every parameter the model reads. Filled from APVTS once per block. */
struct Config
{
    Part  part        = Part::Bass;
    Harm  harm        = Harm::Pedal;
    std::array<int, 4> chordDegrees { 1, 0, 0, 0 };  // 0 = empty slot, 1.. = scale degree
    std::array<int, 4> chordDegreesB {};            // the form's B parts'; none in play: as chordDegrees
    int   chordRateBars = 1;                        // 1 | 2 | 4
    Ext   ext         = Ext::Triad;
    int   len         = 1;
    int   stepsPerBar = 16;
    int   pulses      = 4;
    int   rotation    = 0;
    int   phraseBars  = 8;                          // 4 | 8 | 16
    Form  form        = Form::AAAB;
    float variation   = 0.0f;
    float evolve      = 0.0f;
    float slide       = 0.0f;
    Layer layer       = Layer::Off;
    int   scaleType   = 2;                          // ScaleQuantizer::Scale (Minor)
    int   scaleRoot   = 9;                          // pitch class (A)
    float gate        = 0.8f;                       // 0.1..1
    float shuffle     = 0.0f;                       // 0..0.75
    int   transpose   = 0;                          // the Part's Oct, semitones

    bool operator==(const Config& o) const;
    bool operator!=(const Config& o) const { return !(*this == o); }
};

/** A chord: root pitch class plus the interval above it for each Member,
 *  all within the octave (a 9 is 1..3, an 11 4..6; −1 = the member is
 *  absent). A line plays them there, beside the others; a chord's voicing
 *  puts the 9 and the 11 above. */
struct Chord
{
    int rootPc = 0;
    std::array<int, kMaxVoices> iv { 0, -1, -1, -1, -1, -1, -1 };
    bool operator==(const Chord& o) const { return rootPc == o.rootPc && iv == o.iv; }
};

// ─── Small helpers ──────────────────────────────────────────────────────────

int floorDiv(int a, int b);
int floorMod(int a, int b);

/** Uniform [0,1) from a hash of the seed and up to three positions. */
float hash01(std::uint32_t seed, int a, int b = 0, int c = 0);
std::uint32_t hashU32(std::uint32_t seed, int a, int b = 0, int c = 0);

/** Lerdahl/Jackendoff metric weight on the 16th grid: trailing zero bits,
 *  w(0) = 4 (§3.1). */
int metricWeight16(int p16);

/** Steps per 4/4 bar for the shared Division index (0 = 1/1 … 4 = 1/16). */
int stepsPerBarForDivision(int division);

/** Absolute pitch-class mask of the shared scale. */
std::uint16_t scaleMask(int scaleType, int scaleRoot);

/** The next scale tone strictly above (dir > 0) or below (dir < 0) `note`. */
int scaleStep(int note, int dir, std::uint16_t mask);
/** `n` scale steps from `note` (n may be negative). */
int scaleSteps(int note, int n, std::uint16_t mask);
/** Scale steps between two notes (|count| of scale tones crossed). */
int scaleDistance(int a, int b, std::uint16_t mask);

// ─── Harmony (§3.3) ─────────────────────────────────────────────────────────

/** Number of degrees of a scale; chromatic counts as 12. */
int degreeCount(int scaleType);
bool chordsAvailable(int scaleType);   // false for chromatic (Off)

/** Chord on a 0-based scale degree, with the tones of `ext` the scale has:
 *  its steps above the degree for heptatonic scales, tertian bands for the
 *  others, R + 5 whatever `ext` for chromatic. */
Chord chordForDegree(int degree0, int scaleType, int scaleRoot, Ext ext);

/** The key's tonic chord, whatever the loop. */
Chord tonicChord(const Config& cfg);

/** Chord from held keys: lowest key is the root; held pitch classes fill the
 *  tertian bands of R 3 5 7, leftovers fill empty members (sus4 → 4 as
 *  third). */
Chord chordFromKeys(int lowestNote, std::uint16_t pcMask);

/** The chord-loop slots in play, in order; returns their count (0 → Pedal). */
int activeChordSlots(const Config& cfg, std::array<int, 4>& degrees0);
/** The same of the B slots, whatever the form; 0: the B parts have no chords
 *  of their own. */
int activeChordSlotsB(const Config& cfg, std::array<int, 4>& degrees0);

/** Scale degree (0-based) of the chord sounding in `bar` for the Pedal and
 *  Chords sources: the loop's slot for the bar, in the form's B parts the B
 *  slots' where any is in play (§3.3); 0 (the tonic) for Pedal and for a loop
 *  with no slot in play. */
int chordDegreeForBar(const Config& cfg, int bar);

/** Chord sounding in `bar` for the Pedal and Chords sources: of the bar's
 *  degree, with the tones of Ext its function in the key and among the chords
 *  around it leaves it (§3.3): 3, 5 and 7 always, a 6 (13), 9 or 11 where jazz
 *  harmony plays it. */
Chord chordForBar(const Config& cfg, int bar);

/** Roman-numeral description of a degree's triad for the UI. What Ext makes
 *  of it is left out: Ext shows it, for every slot at once, except where the
 *  scale has none above the degree or the 7 it stacks there is a sixth. */
struct ChordLabel
{
    int  numeral    = 1;      // 1..7
    int  accidental = 0;      // −1 flat, +1 sharp
    int  third      = -1;     // semitones above the root, −1 none
    int  fifth      = -1;
    int  sixth      = -1;     // the others: of those Ext asks for, −1 none
    int  seventh    = -1;
    int  ninth      = -1;
    int  eleventh   = -1;
    Ext  ext        = Ext::Triad;   // what it asks for and the scale lacks is marked
};
/** The degree, whatever its function leaves of Ext. Default label (numeral 1,
 *  no members) for chromatic, which has no degrees. */
ChordLabel chordLabel(int degree0, int scaleType, Ext ext);
/** The label as UTF-8 text: ♭/♯, the numeral (lower case on a minor third),
 *  then ° (diminished), + (augmented), 5 (open fifth, no third), 6 when
 *  Ext's 7 is a major sixth over a triad that is not diminished (over one
 *  it is the °7), sus2 / sus4, or no3, and ♭5 / ♯5 for a fifth the triad's
 *  name does not imply, or no5 when the scale has no fifth above the
 *  degree, and no7 (no6, no9, no7,9 …) when Ext asks for one the scale does
 *  not have there. The order is chordNameText's: double harmonic iii6 is Em6.
 *  Aeolian: i ii° ♭III iv v ♭VI ♭VII. */
std::string chordLabelText(const ChordLabel& l);

// ─── Register ───────────────────────────────────────────────────────────────

int partAnchor(Part part);
/** Tonic note of the key inside [anchor, anchor + 11]. */
int tonicNote(int anchor, int scaleRoot);
/** Root note of a chord, placed nearest to the tonic: [tonic − 5, tonic + 6]. */
int chordRootNote(const Chord& c, int tonic);
/** The member `c` sounds for `member`: itself, or for a member the chord
 *  lacks its fallback (7 → 6 → R an octave up, 6 → 7 → 5 → 3 → R, 3 → 5 → R,
 *  5 → 3 → R, 9 → R, 11 → 3 → 5 → R), adding the octave the fallback adds to
 *  `octave`. */
int soundingMember(const Chord& c, int member, int& octave);
/** A chord member at an octave, as soundingMember() sounds it. */
int chordToneNote(const Chord& c, int member, int octave, int tonic);

/** Close-position voicing of `c` whose lowest note lies in
 *  [anchor − 6, anchor + 6], chosen for least movement from `prev` (or nearest
 *  to the anchor when prevCount == 0). R 3 5 6 7 lie within an octave, in any
 *  inversion but, under a 9 or 11, the one with the root on top; a 9 and an
 *  11 lie above them, a ninth or more above the root. Every tone of the chord
 *  sounds. Returns the voice count. */
int voiceChord(const Chord& c, int anchor, const int* prev, int prevCount, int* out);

/** Wide voicing of `c` (Chord +), from the close position by drop voicings:
 *  voices counted from the top go down an octave.
 *   - up to three tones: drop 2; four or five: drop 2 and 4, in any inversion,
 *     lowest note in [anchor − 12, anchor];
 *   - with a 9 or 11: the root alone at the bottom, in [anchor − 15,
 *     anchor], and at least a fourth above it the other tones, up to four in
 *     drop 2, more in drop 2 and 4, in any inversion. An inversion with two
 *     neighbours a semitone apart only where all have some.
 *  Every tone of the chord sounds.
 *  Chosen for least movement from `prev`, under a 9 or 11 with the root's
 *  counted twice; when prevCount == 0 the root position, under a 9 or 11
 *  the narrowest inversion, near anchor − 6. */
int voiceChordWide(const Chord& c, int anchor, const int* prev, int prevCount, int* out);

// ─── Motif (§3.2, §3.6, §3.8) ───────────────────────────────────────────────

/** Head flags of a motif: per span (beat / half bar / every pulse) the pulse
 *  of highest metric weight, ties to the longer duration, then the earlier. */
void computeHeads(const Motif& m, std::array<bool, kMaxMotifSteps>& heads);

/** The motif the parameters ask for. Returns `stored` unchanged when its shape
 *  matches cfg; otherwise re-fits it to the cfg's Euclid rhythm, keeping every
 *  slot whose time position is still a pulse in the same role. Non-destructive:
 *  the stored motif is never modified. */
Motif fitMotif(const Motif& stored, const Config& cfg);

/** A fresh motif for `seed`, origin `origin`. */
Motif generateMotif(std::uint32_t seed, int origin, const Config& cfg);

/** The Answer layer's motif: same rhythm as `main`, functions drawn from a
 *  derived seed. */
Motif answerMotif(const Motif& main, const Config& cfg);

/** Applies phrase `phrase`'s evolution changes in place (§3.8). */
void evolveOnce(Motif& m, const Config& cfg, int phrase);

/** The heard motif at `phrase`: fit, then the evolution changes of every
 *  phrase in (origin, phrase]. Before origin the fitted motif plays, and so it
 *  does for an origin of kOriginAtNextEntry. */
Motif evolvedMotif(const Motif& fitted, const Config& cfg, int phrase);

/** True when `a` and `b` yield the same heard motif in every phrase, Evolve
 *  aside: they agree on every field the motif functions above read and on
 *  the phrase length. The other fields only change how a bar renders. */
bool sameMotifInputs(const Config& a, const Config& b);

// ─── Phrase grammar (§3.7) ──────────────────────────────────────────────────

/** Bars per phrase: 4, 8 or 16. */
int phraseBarsOf(const Config& cfg);

/** True when `bar` lies in a B unit of the form. */
bool isBUnit(const Config& cfg, int bar);

struct BarVariation
{
    int  repitchStep = -1;            // motif step whose embellishment changes kind
    Fn   repitchFn   = Fn::Rest;
    bool lift = false, fill = false, ratchet = false, drop = false;
    int  ratchetHits = 2;
    int  cadence = 0;                 // 0 none, 1 open (A), 2 closed (B) — ABAB only
};
BarVariation variationForBar(const Motif& m, const std::array<bool, kMaxMotifSteps>& heads,
                             const Config& cfg, int bar);

// ─── Rendering ──────────────────────────────────────────────────────────────

/** The line whose next onset ends a note (finishLine): the main line for its
 *  own notes, Stab's chord, and the Octave and Chord layers, which take the
 *  main line's lengths; the Answer for the Answer layer, a line of its own.
 *  The strand cannot tell them apart: the Octave and the Answer both play on
 *  strand 5. */
enum class Line : std::uint8_t { Main, Answer };

struct Event
{
    double onQ   = 0.0;    // quarters from bar start
    double offQ  = 0.0;    // quarters from bar start (may exceed the bar)
    /** The note's own off: gate x its step, from bar start. offQ is that,
     *  bounded by its line's next onset in this render; a re-render may take
     *  that onset away (PhraseSequencer bounds the note again by the render
     *  then playing). */
    double gateOffQ = 0.0;
    int    note  = 60;
    float  vel   = 0.67f;  // 0..1
    int    strand = -1;    // VoiceEvent::strandId
    Line   line  = Line::Main;
    bool   glide = false;  // continues the strand's held voice (slide target)
    bool   held  = false;  // slide source: no note-off, the next onset glides it
};

/** The chord tone a step sounds: which member (the view names it by its
 *  ToneLabel). */
enum class Tone : std::uint8_t
{
    None = 0,   // no chord tone: a rest, a silenced step, an embellishment
    Root, Third, Fifth, Seventh, Ninth, Eleventh, Sixth,   // Member's order
    Second,     // scale degree 2: the open cadence over a tonic pedal (§3.7)
                // where it is no chord tone
    Chord,      // Stab: the whole chord
    Count
};

/** A sounding chord tone as the view names it: by the interval the chord's
 *  name (chordNameText) gives that member. A sus chord's third is its 2 or
 *  4, a sixth in the seventh's place its 6 (the °7's 7), a 9 or 11 the one
 *  its interval is, a member outside that vocabulary the extension its
 *  interval is (held keys: Cadd9's D is a 9). Second: the open cadence's scale degree 2 (§3.7)
 *  where it is no chord tone. */
enum class ToneLabel : std::uint8_t
{
    None = 0,
    Root, Second, Third, Fourth, Fifth, Sixth, Seventh,
    Flat9, Ninth, Sharp9, Eleventh, Sharp11, Flat13, Major7, Flat6, Flat11, Thirteenth,
    Count
};

/** What the phrase view shows per step of the rendered bar. */
struct StepView
{
    int  note   = -1;      // −1 = rest
    /** The function the note has as it plays. A Fill run note on a step is
     *  Passing where it is the scale step from the note before it towards
     *  the run's head, strictly between the two; otherwise ApproachUp or
     *  ApproachDown for the side of the head the run comes from, at any
     *  distance from it (the run counts up to 4 scale steps back from its
     *  head), not only the adjacent step. */
    Fn   fn     = Fn::Rest;
    /** The chord tone the step sounds, its name in the bar's chord, and its
     *  octave against the part's register: the member the chord gives
     *  (soundingMember), the tone a cadence puts on its head. `octave` adds
     *  the one a Lift puts on any step, an embellishment's or a Fill note's
     *  (tone None) included. The label is the model's, not the GUI's: the
     *  view and the chord the GUI reads are published apart. */
    Tone      tone   = Tone::None;
    ToneLabel label  = ToneLabel::None;
    int       octave = 0;
    bool head   = false;
    bool accent = false;
    bool slide  = false;
};

struct BarRender
{
    std::array<Event, kMaxEvents> events {};
    int    count = 0;
    std::array<StepView, kMaxBarSteps> view {};
    int    viewSteps = 0;
    int    lastNote = -1, prevNote = -1;   // main line P and PP after the bar
    bool   endsHeld = false;               // the last main note slides into the next bar
    std::array<int, kMaxVoices> lastVoicing {};
    int    lastVoicingCount = 0;
    Chord  chord {};                       // chord at the bar start (for the view)
};

struct RenderInput
{
    const Config* cfg       = nullptr;
    const Motif*  motif     = nullptr;   // heard motif of this bar's phrase
    /** Heard motif of the phrase after this bar's (nullptr = `motif`). The
     *  lookahead (approach notes, Fill, the next bar's first onset) reads up
     *  to two bars on; a bar of the next phrase is read from this one. */
    const Motif*  nextPhraseMotif = nullptr;
    const Motif*  answer    = nullptr;   // Answer layer motif (nullptr = none)
    int    bar      = 0;
    double barLenQ  = 4.0;
    bool   keys     = false;             // Keys source: `keysChord` everywhere
    Chord  keysChord {};
    int    prevNote = -1, prevPrevNote = -1;
    bool   slideIn  = false;             // the previous bar's last note is held
    const int* prevVoicing = nullptr;    // Keys: live voicing for Stab / Chord layer
    int    prevVoicingCount = 0;
};

/** Renders one whole bar. A change inside a running bar re-renders the whole
 *  bar and the scheduler plays the events from the current position on. */
void renderBar(const RenderInput& in, BarRender& out);

/** The main line's P / PP entering `bar`: the last notes of bar − 1,
 *  rendered on its own as renderBar renders it, from the chord root, from
 *  `motif` (the heard motif of bar − 1's phrase, or the kept lead-in into an
 *  origin phrase) with `nextPhraseMotif` (the heard motif of the phrase after
 *  bar − 1's). `keysChord` is the Keys source's chord bar − 1 ended on;
 *  nullptr for Pedal and Chords, whose chord at bar − 1 the config gives.
 *  Keeps continuous play and a locate equal, and keeps a line from carrying
 *  a drift on from bar to bar. */
void entryNotes(const Config& cfg, const Motif& motif, const Motif& nextPhraseMotif,
                int bar, double barLenQ, const Chord* keysChord, BarRender& scratch, int& p, int& pp);

/** Stab / Chord-layer voicing of the chord loop at `bar`, voice-led round
 *  the loop so it does not depend on where playback started; wide
 *  for the ChordPlus layer. */
int voicingForBar(const Config& cfg, int bar, int anchor, int* out);

// ─── View text (§4) ─────────────────────────────────────────────────────────
// UTF-8 texts the read-only phrase view shows.

/** A pitch class as the synth names pitches elsewhere: C C# D … B. */
std::string pitchClassName(int pc);

/** A MIDI note as the synth names notes elsewhere: A3 for 57, C4 for 60. */
std::string noteNameText(int note);

/** The chord as a chord symbol: root, then m / ° / ø / +, the seventh (7,
 *  maj7, or 6 for a sixth without one, °7 over a diminished triad; a sixth
 *  beside it is a 13), sus2 / sus4, 5 for root and fifth alone, (♭5) / (♯5) for a fifth the name does
 *  not imply, add… for a member outside that vocabulary (only held keys
 *  make one), no3 / no5 for a member the chord lacks. Am, F, G7, Bø7, C5,
 *  Dm(maj7), Esus4no5. */
std::string chordNameText(const Chord& c);

/** What a step plays, as the phrase view writes it: · a rest or a silenced
 *  step; a chord tone by its name in the bar's chord (its ToneLabel: R,
 *  2 / 3 / 4, 5, 6 / 7, and an added member's ♭9 9 11 ♯11 ♭13 maj7; 2 also
 *  the scale step a cadence puts there), ● a Stab hit of the whole chord;
 *  = repeat, 8ve octave, p passing, n↑ / n↓ neighbour, ↗ / ↘ the approach
 *  that rises / falls into the next head, ½↗ the chromatic approach from a
 *  semitone below. Each takes ' per octave above the part's register and ,
 *  per octave below: a chord tone's octave, and the one Lift puts on any
 *  step. */
std::string stepGlyphText(const StepView& v);

/** One bar of the phrase strip (§4). */
struct StripCell
{
    char form = 0;        // 'A' / 'B' on the first bar of a unit of the form; 0 inside a unit and for Loop
    std::string chord;    // chordNameText of the bar's chord where it is not the bar before's,
                          // and on the phrase's first bar; empty elsewhere
};

/** The strip of the phrase holding `bar`: one cell per bar of it
 *  (phraseBarsOf), from its first bar. Pedal and Chords name each bar's
 *  chordForBar, so a loop whose length does not divide the phrase shows the
 *  chords of this phrase. Keys (`keysChord` non-null) names the held chord
 *  on `bar` alone: no other bar is known to play it. Returns the cell count. */
int phraseStrip(const Config& cfg, int bar, const Chord* keysChord,
                std::array<StripCell, kMaxPhraseBars>& out);

// ─── Step → Phrase (§4) ─────────────────────────────────────────────────────

struct StepInput { int note; bool enabled; bool slide; float velocity; };

/** Analyses step-grid notes against the chord of bar 0: heads → nearest chord
 *  member, other steps → the embellishment that explains them. The result has
 *  cfg's grid; its Len follows the step count (1 bar, 2 when the steps exceed
 *  one bar of the grid; later steps are dropped), pulses = the enabled steps
 *  within that length, rotation 0. The caller writes Len / Pulses / Rotation
 *  back so fitMotif keeps the analysed motif as it is. */
Motif motifFromSteps(const StepInput* steps, int count, const Config& cfg,
                     std::uint32_t seed, int origin);

} // namespace PhraseModel
