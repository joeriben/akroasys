#include "PhraseModel.h"
#include "EuclideanRhythm.h"
#include "ScaleQuantizer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <numeric>

namespace PhraseModel
{

namespace
{
constexpr float kVelAccent = 100.0f / 127.0f;   // Gen's strand-0 accent / normal pair
constexpr float kVelNormal =  85.0f / 127.0f;
constexpr float kVelFill   =  72.0f / 127.0f;
constexpr float kLayerVel  = 0.85f;
constexpr double kEps      = 1.0e-9;

ScaleQuantizer::Scale scaleOf(int t)
{
    return static_cast<ScaleQuantizer::Scale>(
        std::clamp(t, 0, static_cast<int>(ScaleQuantizer::COUNT) - 1));
}

std::uint32_t mix32(std::uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

bool isApproach(Fn f)
{
    return f == Fn::ApproachUp || f == Fn::ApproachDown || f == Fn::ApproachChromatic;
}

int clampNote(int n) { return std::clamp(n, 0, 127); }

int t16Of(int step, int spb)
{
    return (step / spb) * 16 + (step % spb) * (16 / spb);
}

/** Stable insertion sort of a[0..n) by `less`. In place and allocation-free
 *  (std::stable_sort may take a heap buffer, and this runs on the audio
 *  thread); the lists are short and nearly sorted. */
template <typename T, typename Less>
void insertionSort(T* a, int n, Less less)
{
    for (int i = 1; i < n; ++i)
    {
        const T v = a[i];
        int j = i - 1;
        while (j >= 0 && less(v, a[j])) { a[j + 1] = a[j]; --j; }
        a[j + 1] = v;
    }
}
} // namespace

// ─── Config ────────────────────────────────────────────────────────────────

bool Config::operator==(const Config& o) const
{
    return part == o.part && harm == o.harm && chordDegrees == o.chordDegrees
        && chordDegreesB == o.chordDegreesB
        && chordRateBars == o.chordRateBars && ext == o.ext && len == o.len
        && stepsPerBar == o.stepsPerBar && pulses == o.pulses && rotation == o.rotation
        && phraseBars == o.phraseBars && form == o.form && variation == o.variation
        && evolve == o.evolve && slide == o.slide && layer == o.layer
        && scaleType == o.scaleType && scaleRoot == o.scaleRoot && gate == o.gate
        && shuffle == o.shuffle && transpose == o.transpose;
}

// ─── Helpers ───────────────────────────────────────────────────────────────

int floorDiv(int a, int b)
{
    const int q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

int floorMod(int a, int b) { return a - floorDiv(a, b) * b; }

std::uint32_t hashU32(std::uint32_t seed, int a, int b, int c)
{
    std::uint32_t h = mix32(seed ^ 0x9e3779b9U);
    h = mix32(h ^ (static_cast<std::uint32_t>(a) + 0x85ebca6bU));
    h = mix32(h ^ (static_cast<std::uint32_t>(b) + 0xc2b2ae35U));
    h = mix32(h ^ (static_cast<std::uint32_t>(c) + 0x27d4eb2fU));
    return h;
}

float hash01(std::uint32_t seed, int a, int b, int c)
{
    return static_cast<float>(hashU32(seed, a, b, c) >> 8) * (1.0f / 16777216.0f);
}

int metricWeight16(int p16)
{
    p16 = floorMod(p16, 16);
    if (p16 == 0) return 4;
    int w = 0;
    while ((p16 & 1) == 0) { p16 >>= 1; ++w; }
    return w;
}

int stepsPerBarForDivision(int division)
{
    static constexpr int kSpb[] = { 1, 2, 4, 8, 16 };
    return kSpb[std::clamp(division, 0, 4)];
}

std::uint16_t scaleMask(int scaleType, int scaleRoot)
{
    return ScaleQuantizer::pcSetFromScale(scaleOf(scaleType), floorMod(scaleRoot, 12));
}

int scaleStep(int note, int dir, std::uint16_t mask)
{
    const int d = dir >= 0 ? 1 : -1;
    if ((mask & 0x0FFFu) == 0) return note + d;
    for (int i = 1; i <= 12; ++i)
    {
        const int n = note + d * i;
        if (mask & (1u << floorMod(n, 12))) return n;
    }
    return note + d;
}

int scaleSteps(int note, int n, std::uint16_t mask)
{
    for (int i = 0; i < std::abs(n); ++i)
        note = scaleStep(note, n, mask);
    return note;
}

int scaleDistance(int a, int b, std::uint16_t mask)
{
    const int lo = std::min(a, b), hi = std::max(a, b);
    int count = 0;
    for (int n = lo + 1; n <= hi; ++n)
        if (mask & (1u << floorMod(n, 12))) ++count;
    return count;
}

// ─── Harmony ───────────────────────────────────────────────────────────────

int degreeCount(int scaleType)
{
    return ScaleQuantizer::degreesPerOctave(scaleOf(scaleType));
}

bool chordsAvailable(int scaleType)
{
    return scaleOf(scaleType) != ScaleQuantizer::Off;
}

Chord chordForDegree(int degree0, int scaleType, int scaleRoot, Ext ext)
{
    const auto s = scaleOf(scaleType);
    Chord c;
    if (s == ScaleQuantizer::Off)
    {
        // Chromatic: degrees mean nothing; root + fifth on the tonic (§3.3).
        c.rootPc = floorMod(scaleRoot, 12);
        c.iv = { 0, -1, 7, -1, -1, -1, -1 };
        return c;
    }

    const int n = degreeCount(scaleType);
    const int d = floorMod(degree0, n);
    const auto& deg = ScaleQuantizer::kScaleDegrees[s];
    const int rootSemi = deg[d];
    c.rootPc = floorMod(scaleRoot + rootSemi, 12);

    if (n == 7)
    {
        // Heptatonic: each number is the scale's step of that number.
        auto step = [&](Ext tone, int k) { return has(ext, tone) ? floorMod(deg[(d + k) % 7] - rootSemi, 12) : -1; };
        c.iv = { 0, step(Ext::T3, 2), step(Ext::T5, 4), step(Ext::T7, 6),
                 step(Ext::T9, 1), step(Ext::T11, 3), step(Ext::T6, 5) };
        return c;
    }

    // Other scales: the scale tone inside each tertian band above the root.
    // What the fifth takes no other member has, whether the 5 is asked for
    // or not: a number means the same tone beside any others.
    std::uint16_t rel = 0;
    for (int k = 0; k < n; ++k)
        rel |= static_cast<std::uint16_t>(1u << floorMod(deg[k] - rootSemi, 12));
    auto in = [&](int iv) { return ((rel >> iv) & 1u) != 0; };
    const int fifth = in(7) ? 7 : in(6) ? 6 : in(8) ? 8 : -1;
    if (has(ext, Ext::T3))  c.iv[Third]    = in(3) ? 3 : in(4) ? 4 : -1;
    if (has(ext, Ext::T5))  c.iv[Fifth]    = fifth;
    if (has(ext, Ext::T6))  c.iv[Sixth]    = in(9) ? 9 : in(8) && fifth != 8 ? 8 : -1;
    if (has(ext, Ext::T7))  c.iv[Seventh]  = in(10) ? 10 : in(11) ? 11 : -1;
    if (has(ext, Ext::T9))  c.iv[Ninth]    = in(2) ? 2 : in(1) ? 1 : -1;
    if (has(ext, Ext::T11)) c.iv[Eleventh] = in(5) ? 5 : in(6) && fifth != 6 ? 6 : -1;
    return c;
}

namespace
{
/** Where a chord stands in the loop: a bit per degree in play, and the next two
 *  chords, each another than the one before it; −1 for none. */
struct Place { std::uint16_t loop = 1; int next = -1, afterNext = -1; };

/** What of Ext a chord keeps by its function (§3.3). 3, 5 and 7 stay. A 6, 9
 *  or 11 stays where it is an available tension: a whole step above a tone of
 *  the degree's seventh chord and a semitone above none. Beside that:
 *   - On a dominant seventh chord the ♭9 and ♯9, the ♭13 beside its 7, the 13
 *     over a ♭5.
 *   - Where no third sounds a perfect 11 is the fourth of a sus chord; not
 *     beside a major 7. Over it a ♭9 stays (7sus♭9) on the tonic, on the V, on
 *     a chord alone in the loop and on one that goes a fourth up; on the V the
 *     ♭13 with it.
 *   - Beside its third a II has no 13: it is the third of the V to come. */
Ext availableTones(int d, int scaleType, Ext ext, const Place& at)
{
    const auto s = scaleOf(scaleType);
    if (s == ScaleQuantizer::Off) return ext;
    const auto& deg = ScaleQuantizer::kScaleDegrees[s];
    auto fourthUp = [&deg](int from, int to) { return to >= 0 && floorMod(deg[to] - deg[from], 12) == 5; };
    auto isDominant = [](const Chord& c) { return c.iv[Third] == 4 && c.iv[Seventh] == 10; };

    // The degree's seventh chord is the scale's, whether Ext has its 5 and 7 on
    // or not: a tone's function does not change with them.
    const Chord c = chordForDegree(d, scaleType, 0, Ext::All);
    const int third = c.iv[Third], seventh = c.iv[Seventh];
    const int ninth = c.iv[Ninth], eleventh = c.iv[Eleventh], sixth = c.iv[Sixth];
    const int fifth = c.iv[Fifth] >= 0 ? c.iv[Fifth] : 7;
    const bool dominant = isDominant(c), withSeventh = has(ext, Ext::T7);
    auto tension = [&](int iv)
    {
        bool wholeStep = false;
        for (const int tone : { 0, third, fifth, seventh })
        {
            if (tone < 0) continue;
            const int up = floorMod(iv - tone, 12);
            if (up == 1) return false;
            wholeStep = wholeStep || up == 2;
        }
        return wholeStep;
    };

    const bool thirdSounds = has(ext, Ext::T3) && third >= 0;
    const bool sus = eleventh == 5 && !thirdSounds;
    const bool susFlat9 = sus && has(ext, Ext::T11) && ninth == 1 && fifth == 7 && seventh != 11
                          && (d == 0 || deg[d] == 7 || at.next < 0 || fourthUp(d, at.next));

    bool second = false;
    if (thirdSounds && third == 3 && sixth == 9)
    {
        // The II of the key, whose tonic, V or VII is in the loop.
        if (deg[d] == 2)
            for (int k = 0; k < degreeCount(scaleType); ++k)
                second = second || (((at.loop >> k) & 1u) != 0 && (deg[k] == 0 || deg[k] == 7 || deg[k] == 11));
        // The II of another: it goes to that key's V. The tonic's chord and a
        // V that is the tonic's stay the tonic (Dorian i IV, Mixolydian v I),
        // but where the V goes on to its own I.
        if (fourthUp(d, at.next) && isDominant(chordForDegree(at.next, scaleType, 0, Ext::All)))
            second = second || (d != 0 && at.next != 0) || fourthUp(at.next, at.afterNext);
    }

    const bool has9 = tension(ninth) || (dominant && (ninth == 1 || ninth == 3)) || susFlat9;
    const bool has11 = sus ? !(withSeventh && seventh == 11) : tension(eleventh);
    const bool has13 = !second && (tension(sixth)
                                   || (sixth == 8 && withSeventh && (dominant || (susFlat9 && deg[d] == 7)))
                                   || (sixth == 9 && dominant && fifth == 6));
    int out = static_cast<int>(ext);
    if (!has9)  out &= ~static_cast<int>(Ext::T9);
    if (!has11) out &= ~static_cast<int>(Ext::T11);
    if (!has13) out &= ~static_cast<int>(Ext::T6);
    return static_cast<Ext>(out);
}
} // namespace

Chord tonicChord(const Config& cfg)
{
    return chordForDegree(0, cfg.scaleType, cfg.scaleRoot, availableTones(0, cfg.scaleType, cfg.ext, {}));
}

Chord chordFromKeys(int lowestNote, std::uint16_t pcMask)
{
    Chord c;
    c.rootPc = floorMod(lowestNote, 12);
    std::uint16_t rel = 0;
    for (int pc = 0; pc < 12; ++pc)
        if ((pcMask >> pc) & 1u)
            rel |= static_cast<std::uint16_t>(1u << floorMod(pc - c.rootPc, 12));
    rel |= 1u;   // the lowest key is the root by definition

    std::uint16_t used = 1u;
    auto take = [&](std::initializer_list<int> band) {
        for (int iv : band)
            if ((rel >> iv) & 1u) { used |= static_cast<std::uint16_t>(1u << iv); return iv; }
        return -1;
    };
    c.iv[1] = take({ 3, 4 });
    c.iv[2] = take({ 7, 6, 8 });
    c.iv[3] = take({ 10, 11 });

    // Leftover held pitch classes fill the members the bands left empty, in
    // ascending order (sus4 → the 4th sounds as the third, a sixth as the 7).
    for (int m = Third; m <= Seventh; ++m)
    {
        if (c.iv[static_cast<size_t>(m)] >= 0) continue;
        for (int iv = 1; iv < 12; ++iv)
            if (((rel >> iv) & 1u) && !((used >> iv) & 1u))
            {
                c.iv[static_cast<size_t>(m)] = iv;
                used |= static_cast<std::uint16_t>(1u << iv);
                break;
            }
    }
    return c;
}

namespace
{
int slotsInPlay(const Config& cfg, const std::array<int, 4>& slots, std::array<int, 4>& degrees0)
{
    if (!chordsAvailable(cfg.scaleType)) return 0;
    const int n = degreeCount(cfg.scaleType);
    int count = 0;
    for (int d : slots)
        if (d >= 1 && d <= n)
            degrees0[static_cast<size_t>(count++)] = d - 1;
    return count;
}

/** The chords bar by bar, for Pedal and Chords (§3.3). The slots loop over the
 *  absolute bar. Where the form has B parts and a B slot is in play, the A
 *  parts go through the A slots and the B parts through the B slots. */
class Progression
{
public:
    explicit Progression(const Config& c) : cfg(c), rate(std::max(1, c.chordRateBars)), grid(rate)
    {
        if (c.harm == Harm::Chords)
        {
            a.n = activeChordSlots(c, a.degrees);
            b.n = c.form == Form::Loop ? 0 : activeChordSlotsB(c, b.degrees);
        }
        if (b.n == 0) return;
        if (a.n == 0) a.n = 1;   // no slot in play: the tonic, degree 0
        phrase = phraseBarsOf(c);
        unit = phrase / 4;
        grid = std::min(rate, unit);
        perPart = std::max(1, unit / rate);
        a.perPhrase = perPart * (c.form == Form::ABAB ? 2 : 3);
        b.perPhrase = perPart * (c.form == Form::ABAB ? 2 : 1);
    }

    bool tonicOnly() const { return a.n == 0; }
    bool hasB() const { return b.n > 0; }
    /** Bars from one place a chord can change to the next. */
    int gridBars() const { return grid; }
    /** After how many of them the chords repeat. */
    int period() const
    {
        if (!hasB()) return a.n;
        const int ofA = rate > unit ? std::lcm(a.n * rate, phrase) / phrase : a.phrases();
        return std::lcm(ofA, b.phrases()) * (phrase / grid);
    }

    /** The degree at grid place `at`. */
    int degree(int at) const
    {
        if (tonicOnly()) return 0;
        const int bar = at * grid;
        const bool isB = inB(bar);
        const Slots& s = isB ? b : a;
        // One chord over more than a part: B only cuts into it.
        if (!hasB() || (!isB && rate > unit)) return s.at(floorDiv(bar, rate));

        // The parts of a letter side by side are one stretch. It starts on the
        // letter's first chord; what the stretch before had no room for comes
        // first, and what the phrase has none for goes on in the next phrase.
        const int inPhrase = floorMod(bar, phrase), part = inPhrase / unit;
        const bool aaba = cfg.form == Form::AABA;
        const bool second = cfg.form != Form::AAAB && part >= (aaba ? 3 : 2);
        const int from = isB ? part : second ? (aaba ? 3 : 2) : 0;
        const int before = second ? (aaba ? 2 : 1) * perPart : 0;
        const int k = (inPhrase - from * unit) / rate;
        if (s.phrases() == 1) return s.at((before < s.n ? before : 0) + k);
        return s.at(floorDiv(bar, phrase) * s.perPhrase + before + k);
    }

    /** Whether a slot begins at grid place `at`, the one before's chord or not. */
    bool begins(int at) const
    {
        if (!hasB()) return true;
        const int bar = at * grid;
        const bool isB = inB(bar);
        return isB != inB(bar - 1) || (isB ? floorMod(bar, unit) : bar) % rate == 0;
    }

    Chord chord(int at) const
    {
        if (tonicOnly()) return tonicChord(cfg);
        // Its place among the chords: which are played, and the next two, each
        // another than the one before it.
        if (played == 0)
            for (int k = 0, n = period(); k < n; ++k)
                played |= static_cast<std::uint16_t>(1u << degree(k));
        const int d = degree(at);
        Place in;
        in.loop = played;
        if ((played & (played - 1u)) != 0)   // more than one: both come round
            for (int k = 1; in.afterNext < 0; ++k)
            {
                const int other = degree(at + k);
                if (in.next < 0) { if (other != d) in.next = other; }
                else if (other != in.next) in.afterNext = other;
            }
        return chordForDegree(d, cfg.scaleType, cfg.scaleRoot, availableTones(d, cfg.scaleType, cfg.ext, in));
    }

private:
    /** A letter's slots in play, and how many chords a phrase has room for. */
    struct Slots
    {
        std::array<int, 4> degrees {};
        int n = 0, perPhrase = 1;

        int at(int k) const { return degrees[static_cast<size_t>(floorMod(k, n))]; }
        /** After how many phrases they start again. Of four over three A parts
         *  the fourth goes: B stands in its place, and every phrase starts on
         *  the first. */
        int phrases() const { return perPhrase >= n || perPhrase == 3 ? 1 : n / std::gcd(n, perPhrase); }
    };

    bool inB(int bar) const { return hasB() && isBUnit(cfg, bar); }

    const Config& cfg;
    Slots a, b;
    int rate, grid;
    // With B slots in play: the phrase and a part in bars, and the chords a part
    // has room for.
    int phrase = 4, unit = 1, perPart = 1;
    mutable std::uint16_t played = 0;   // a bit per degree, once chord() needs it
};
} // namespace

int activeChordSlots(const Config& cfg, std::array<int, 4>& degrees0)
{
    return slotsInPlay(cfg, cfg.chordDegrees, degrees0);
}

int activeChordSlotsB(const Config& cfg, std::array<int, 4>& degrees0)
{
    return slotsInPlay(cfg, cfg.chordDegreesB, degrees0);
}

int chordDegreeForBar(const Config& cfg, int bar)
{
    const Progression p(cfg);
    return p.degree(floorDiv(bar, p.gridBars()));
}

Chord chordForBar(const Config& cfg, int bar)
{
    const Progression p(cfg);
    return p.chord(floorDiv(bar, p.gridBars()));
}

ChordLabel chordLabel(int degree0, int scaleType, Ext ext)
{
    ChordLabel l;
    const auto s = scaleOf(scaleType);
    if (s == ScaleQuantizer::Off) return l;
    const int n = degreeCount(scaleType);
    const int d = floorMod(degree0, n);
    const int rootSemi = ScaleQuantizer::kScaleDegrees[s][d];

    if (n == 7)
    {
        static constexpr int kMajor[] = { 0, 2, 4, 5, 7, 9, 11 };
        int diff = rootSemi - kMajor[d];
        if (diff > 6) diff -= 12;
        if (diff < -6) diff += 12;
        l.numeral = d + 1;
        l.accidental = std::clamp(diff, -1, 1);
    }
    else
    {
        static constexpr int kNum[] = { 1, 2, 2, 3, 3, 4, 4, 5, 6, 6, 7, 7 };
        static constexpr int kAcc[] = { 0, -1, 0, -1, 0, 0, 1, 0, -1, 0, -1, 0 };
        l.numeral = kNum[rootSemi];
        l.accidental = kAcc[rootSemi];
    }

    // The triad names the degree, whether Ext has its 3 and 5 on or not.
    const Chord c = chordForDegree(d, scaleType, 0, ext | Ext::Triad);
    l.third = c.iv[Third];
    l.fifth = c.iv[Fifth];
    l.sixth = c.iv[Sixth];
    l.seventh = c.iv[Seventh];
    l.ninth = c.iv[Ninth];
    l.eleventh = c.iv[Eleventh];
    l.ext = ext;
    return l;
}

namespace
{
// UTF-8 in a std::string: this file has no JUCE, and the readers of the
// UI texts below decode them as UTF-8.
constexpr const char* kFlat   = "\xe2\x99\xad";  // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
constexpr const char* kSharp  = "\xe2\x99\xaf";  // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
constexpr const char* kDegree = "\xc2\xb0";      // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers

/** A chord's triad read from its third and fifth, the vocabulary the slot
 *  labels and the chord names share. A third outside {2 3 4 5} or a fifth
 *  outside {6 7 8} counts as absent. */
struct Triad
{
    bool minor = false;       // minor third
    bool dim   = false;       // minor third, diminished fifth
    bool aug   = false;       // major third, augmented fifth
    bool power = false;       // no third, perfect fifth
    int  sus   = 0;           // 2 | 4: a second or fourth in the third's place
    int  alteredFifth = 0;    // −1 ♭5, +1 ♯5: a fifth the triad's name does not imply
    bool noThird = false;     // no third and not a power chord
    bool noFifth = false;
};

bool inThirdVocabulary(int iv) { return iv == 2 || iv == 3 || iv == 4 || iv == 5; }
bool inFifthVocabulary(int iv) { return iv == 6 || iv == 7 || iv == 8; }

/** Whether the chord's name names member `m` in its own vocabulary (R, the
 *  triad, the seventh / sixth, a 9 or 11); a member it does not is an add…. */
bool namedByChord(const Chord& c, int m)
{
    const int iv = c.iv[static_cast<size_t>(m)];
    if (m == Third) return inThirdVocabulary(iv);
    if (m == Fifth) return inFifthVocabulary(iv);
    if (m == Seventh || m == Sixth) return iv >= 8 && iv <= 11;
    return true;
}

/** An add… member, named by the extension its interval is. */
ToneLabel addLabel(int iv)
{
    static constexpr ToneLabel kAdd[] = {
        ToneLabel::None,    ToneLabel::Flat9,   ToneLabel::Ninth,  ToneLabel::Sharp9,
        ToneLabel::Third,   ToneLabel::Eleventh, ToneLabel::Sharp11, ToneLabel::Fifth,
        ToneLabel::Flat13,  ToneLabel::Sixth,   ToneLabel::Seventh, ToneLabel::Major7 };
    return iv > 0 && iv < 12 ? kAdd[iv] : ToneLabel::None;
}

std::string toneLabelText(ToneLabel l)
{
    switch (l)
    {
        case ToneLabel::Root:     return "R";
        case ToneLabel::Second:   return "2";
        case ToneLabel::Third:    return "3";
        case ToneLabel::Fourth:   return "4";
        case ToneLabel::Fifth:    return "5";
        case ToneLabel::Sixth:    return "6";
        case ToneLabel::Seventh:  return "7";
        case ToneLabel::Flat9:    return std::string(kFlat) + "9";
        case ToneLabel::Ninth:    return "9";
        case ToneLabel::Sharp9:   return std::string(kSharp) + "9";
        case ToneLabel::Eleventh: return "11";
        case ToneLabel::Sharp11:  return std::string(kSharp) + "11";
        case ToneLabel::Flat13:   return std::string(kFlat) + "13";
        case ToneLabel::Major7:   return "maj7";
        case ToneLabel::Flat6:    return std::string(kFlat) + "6";
        case ToneLabel::Flat11:   return std::string(kFlat) + "11";
        case ToneLabel::Thirteenth: return "13";
        case ToneLabel::None:
        case ToneLabel::Count:    break;
    }
    return {};
}

Triad triadOf(int third, int fifth)
{
    if (!inThirdVocabulary(third)) third = -1;
    if (!inFifthVocabulary(fifth)) fifth = -1;
    Triad t;
    t.minor = third == 3;
    t.dim   = third == 3 && fifth == 6;
    t.aug   = third == 4 && fifth == 8;
    t.power = third < 0 && fifth == 7;
    t.sus   = third == 2 ? 2 : third == 5 ? 4 : 0;
    if (!t.dim && !t.aug) t.alteredFifth = fifth == 6 ? -1 : fifth == 8 ? 1 : 0;
    t.noThird = third < 0 && !t.power;
    t.noFifth = fifth < 0;
    return t;
}

/** Member `m` of `c` as chordNameText names it: a sus chord's third its 2
 *  or 4, any third 3, any fifth 5, a sixth 6 or ♭6 (7 over a diminished
 *  triad, the °7), beside a seventh 13 or ♭13, a seventh 7, a 9 and an 11
 *  with their ♭ or ♯, any other member its add…. */
ToneLabel toneLabelOf(const Chord& c, int m)
{
    const int iv = c.iv[static_cast<size_t>(m)];
    if (m == Root) return ToneLabel::Root;
    if (m == Sixth && c.iv[Seventh] >= 0) return iv == 9 ? ToneLabel::Thirteenth : addLabel(iv);
    if (!namedByChord(c, m)) return addLabel(iv);
    if (m == Third) return iv == 2 ? ToneLabel::Second : iv == 5 ? ToneLabel::Fourth : ToneLabel::Third;
    if (m == Fifth) return ToneLabel::Fifth;
    if (m == Ninth) return addLabel(iv);
    if (m == Eleventh) return iv == 4 ? ToneLabel::Flat11 : addLabel(iv);
    if (iv == 8) return ToneLabel::Flat6;
    return iv == 9 && !triadOf(c.iv[Third], c.iv[Fifth]).dim ? ToneLabel::Sixth : ToneLabel::Seventh;
}
} // namespace

std::string chordLabelText(const ChordLabel& l)
{
    static constexpr const char* kUpper[] = { "I", "II", "III", "IV", "V", "VI", "VII" };
    static constexpr const char* kLower[] = { "i", "ii", "iii", "iv", "v", "vi", "vii" };
    const int idx = std::clamp(l.numeral, 1, 7) - 1;
    const Triad tr = triadOf(l.third, l.fifth);

    std::string t = l.accidental < 0 ? kFlat : l.accidental > 0 ? kSharp : "";
    t += tr.minor ? kLower[idx] : kUpper[idx];

    // Under Ext the bare numeral reads as the chord Ext makes. Its 7 above a
    // heptatonic degree is the scale's 7th step above it, a major sixth on
    // some (double harmonic iii, Todi VII): named 6 as the strip names it,
    // Em6. Over a diminished triad that 9 is the °7.
    const bool sixth = l.seventh == 9 && !tr.dim;
    // 5 names an open fifth, as in chordNameText; under Ext = 7 a 7 above it
    // is implied as above any bare numeral (the strip names C7no3). A 6 is
    // named in the 5's place: I6no3.
    const bool power = tr.power && !sixth;
    if (tr.dim)                  t += kDegree;
    else if (tr.aug)             t += "+";
    else if (power)              t += "5";
    if (sixth)                   t += "6";
    // What is missing stands together at the end: no3, no3,7.
    const char* sep = "no";
    auto lacks = [&](bool asked, int iv, const char* name) {
        if (!asked || iv >= 0) return;
        t += std::string(sep) + name;
        sep = ",";
    };
    if (!tr.dim && !tr.aug && !power)
    {
        if (tr.sus)              t += tr.sus == 2 ? "sus2" : "sus4";
        if (tr.alteredFifth)     t += std::string(tr.alteredFifth < 0 ? kFlat : kSharp) + "5";
        lacks(tr.noThird || tr.power, -1, "3");
        // A scale with no fifth above the degree (Hirajoshi ♭III, Iwato ♭II,
        // Ryukyu V, Pelog ♭III) plays root and third only; the bare numeral
        // would read as the full triad.
        lacks(tr.noFifth, -1, "5");
    }
    // A degree the scale has no seventh above (Pent I, Hirajoshi i) plays
    // the root's octave for the motif's 7 (chordToneNote's 7 → R' fallback).
    lacks(has(l.ext, Ext::T6), l.sixth, "6");
    lacks(has(l.ext, Ext::T7), l.seventh, "7");
    lacks(has(l.ext, Ext::T9), l.ninth, "9");
    lacks(has(l.ext, Ext::T11), l.eleventh, "11");
    return t;
}

// ─── View text (§4) ────────────────────────────────────────────────────────

std::string pitchClassName(int pc)
{
    static constexpr const char* kNames[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    return kNames[floorMod(pc, 12)];
}

std::string noteNameText(int note)
{
    return pitchClassName(note) + std::to_string(floorDiv(note, 12) - 1);
}

std::string chordNameText(const Chord& c)
{
    static constexpr const char* kHalfDim = "\xc3\xb8";   // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    const int third = c.iv[Third], fifth = c.iv[Fifth];
    const int ninth = c.iv[Ninth], eleventh = c.iv[Eleventh];
    // A sixth without a seventh names the chord in its place, beside one it is
    // a 13.
    const bool sixthAlone = c.iv[Seventh] < 0;
    const int seventh    = sixthAlone ? c.iv[Sixth] : c.iv[Seventh];
    const int thirteenth = sixthAlone ? -1 : c.iv[Sixth];
    const Triad tr = triadOf(third, fifth);
    const bool hasSeventh = seventh >= 8 && seventh <= 11;

    // A member outside the triad / seventh vocabulary, named by the extension
    // its interval is (the step glyphs name it the same way). Several stand
    // together: add9,11.
    std::string adds;
    auto add = [&adds](ToneLabel l) { adds += (adds.empty() ? "add" : ",") + toneLabelText(l); };
    for (const int m : { static_cast<int>(Third), static_cast<int>(Fifth), static_cast<int>(sixthAlone ? Sixth : Seventh) })
    {
        const int iv = c.iv[static_cast<size_t>(m)];
        if (iv > 0 && iv < 12 && !namedByChord(c, m)) add(addLabel(iv));
    }

    // The 7 of the name counts the stack: 9 with the major ninth, 11 with the
    // perfect eleventh above that, 13 with the major sixth instead. A tone it
    // does not count is named after it: altered in brackets (E7(♭9)), a plain
    // one as an add….
    const bool stacked = seventh == 10 || seventh == 11;
    const bool counts13 = stacked && ninth == 2 && eleventh < 0 && thirteenth == 9;
    const char* number = "7";
    std::string altered;
    if (stacked && ninth == 2) number = counts13 ? "13" : eleventh == 5 ? "11" : "9";
    for (const int m : { static_cast<int>(Ninth), static_cast<int>(Eleventh) })
    {
        const int iv = c.iv[static_cast<size_t>(m)];
        const bool plain = iv == (m == Ninth ? 2 : 5);
        if (iv < 0 || (plain && stacked && ninth == 2)) continue;
        if (plain || !stacked) add(toneLabelOf(c, m));
        else                   altered += toneLabelText(toneLabelOf(c, m));
    }
    if (thirteenth >= 0 && !counts13)
    {
        if (thirteenth == 8 && stacked) altered += toneLabelText(ToneLabel::Flat13);
        else                            add(toneLabelOf(c, Sixth));
    }

    std::string t = pitchClassName(c.rootPc);
    std::string quality = tr.dim ? (seventh == 10 ? kHalfDim : kDegree) : tr.aug ? "+" : tr.minor ? "m" : "";
    t += quality;
    if (seventh == 10)      t += number;
    else if (seventh == 11) t += quality.empty() ? std::string("maj") + number : std::string("(maj") + number + ")";
    else if (seventh == 9)  t += tr.dim ? "7" : "6";
    const bool power = tr.power && !hasSeventh && adds.empty();
    if (power)              return t + "5";
    if (tr.sus)             t += tr.sus == 2 ? "sus2" : "sus4";
    if (tr.alteredFifth)    t += std::string("(") + (tr.alteredFifth < 0 ? kFlat : kSharp) + "5)";
    if (seventh == 8)       t += std::string("(") + kFlat + "6)";
    if (!altered.empty())   t += "(" + altered + ")";
    t += adds;
    const bool noThird = tr.noThird || tr.power;
    if (noThird)            t += "no3";
    if (tr.noFifth)         t += noThird ? ",5" : "no5";
    return t;
}

std::string stepGlyphText(const StepView& v)
{
    static constexpr const char* kRest     = "\xc2\xb7";               // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    static constexpr const char* kHit      = "\xe2\x97\x8f";          // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    static constexpr const char* kUp       = "\xe2\x86\x91";          // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    static constexpr const char* kDown     = "\xe2\x86\x93";          // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    static constexpr const char* kRise     = "\xe2\x86\x97";          // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    static constexpr const char* kFall     = "\xe2\x86\x98";          // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    static constexpr const char* kSemitone = "\xc2\xbd";               // charset-ok: UTF-8 in a std::string, decoded as UTF-8 by the UI texts' readers
    if (v.note < 0) return kRest;
    // ' per octave above, , per octave below: a chord tone's octave, and the
    // one Lift puts an embellishment up.
    const std::string marks = std::string(static_cast<size_t>(std::max(0, v.octave)), '\'')
                            + std::string(static_cast<size_t>(std::max(0, -v.octave)), ',');
    // A chord tone by its name in the bar's chord: Csus4's F a 4, not the 3
    // its member is.
    std::string t = v.tone == Tone::Chord ? std::string(kHit)
                  : v.tone != Tone::None  ? toneLabelText(v.label) : std::string();
    if (t.empty())
        switch (v.fn)
        {
            case Fn::Repeat:            t = "="; break;
            case Fn::Octave:            t = "8ve"; break;
            case Fn::Passing:           t = "p"; break;
            case Fn::NeighbourUp:       t = std::string("n") + kUp; break;
            case Fn::NeighbourDown:     t = std::string("n") + kDown; break;
            case Fn::ApproachUp:        t = kRise; break;
            case Fn::ApproachDown:      t = kFall; break;
            case Fn::ApproachChromatic: t = std::string(kSemitone) + kRise; break;
            case Fn::Rest:
            case Fn::ChordTone:
            case Fn::Count:             break;
        }
    if (!t.empty()) return t + marks;
    // A sounding step with neither a tone nor an embellishment does not
    // occur (a chord tone always names its tone); ? shows one should it.
    return "?";
}

int phraseStrip(const Config& cfg, int bar, const Chord* keysChord,
                std::array<StripCell, kMaxPhraseBars>& out)
{
    const int N = phraseBarsOf(cfg);
    const int unitBars = N / 4;
    const int first = bar - floorMod(bar, N);
    Chord before {};
    for (int j = 0; j < N; ++j)
    {
        StripCell& c = out[static_cast<size_t>(j)];
        c = StripCell {};
        if (cfg.form != Form::Loop && j % unitBars == 0)
            c.form = isBUnit(cfg, first + j) ? 'B' : 'A';
        if (keysChord != nullptr)
        {
            if (first + j == bar) c.chord = chordNameText(*keysChord);
            continue;
        }
        const Chord ch = chordForBar(cfg, first + j);
        if (j == 0 || !(ch == before)) c.chord = chordNameText(ch);
        before = ch;
    }
    return N;
}

// ─── Register ──────────────────────────────────────────────────────────────

int partAnchor(Part part)
{
    switch (part)
    {
        case Part::Bass: return 36;
        case Part::Riff: return 48;
        case Part::Lead: return 60;
        case Part::Stab: return 60;
    }
    return 48;
}

int tonicNote(int anchor, int scaleRoot)
{
    return anchor + floorMod(scaleRoot - anchor, 12);
}

int chordRootNote(const Chord& c, int tonic)
{
    int n = tonic + floorMod(c.rootPc - tonic, 12);
    if (n > tonic + 6) n -= 12;
    return n;
}

int soundingMember(const Chord& c, int member, int& octave)
{
    member = std::clamp(member, 0, kMaxVoices - 1);
    if (c.iv[static_cast<size_t>(member)] >= 0) return member;
    if (member == Seventh && c.iv[Sixth] >= 0) return Sixth;
    if (member == Seventh) { ++octave; return Root; }
    if (member == Sixth) return c.iv[Seventh] >= 0 ? static_cast<int>(Seventh) : soundingMember(c, Fifth, octave);
    if (member == Ninth) return Root;
    if (member == Eleventh) return soundingMember(c, Third, octave);
    const int other = member == Third ? Fifth : Third;
    return c.iv[static_cast<size_t>(other)] >= 0 ? other : Root;
}

int chordToneNote(const Chord& c, int member, int octave, int tonic)
{
    const int m = soundingMember(c, member, octave);
    return clampNote(chordRootNote(c, tonic) + c.iv[static_cast<size_t>(m)] + 12 * octave);
}

namespace
{
/** The chord's tones as a voicing takes them: R 3 5 6 7, each pitch class
 *  once, and above them what the 9 and the 11 add. */
struct ChordTones
{
    std::array<int, 5> core {};      // ascending by interval above the root
    std::array<int, 2> tension {};   // 9, 11
    int numCore = 0, numTension = 0;
};

ChordTones voicingTones(const Chord& c)
{
    ChordTones t;
    auto taken = [&t](int iv) {
        return std::find(t.core.begin(), t.core.begin() + t.numCore, iv) != t.core.begin() + t.numCore;
    };
    for (const int iv : { c.iv[Root], c.iv[Third], c.iv[Fifth], c.iv[Sixth], c.iv[Seventh] })
        if (iv >= 0 && !taken(iv)) t.core[static_cast<size_t>(t.numCore++)] = iv;
    std::sort(t.core.begin(), t.core.begin() + t.numCore);
    for (const int iv : { c.iv[Ninth], c.iv[Eleventh] })
        if (iv >= 0 && !taken(iv)) t.tension[static_cast<size_t>(t.numTension++)] = iv;
    return t;
}

/** What a voicing `v` costs coming from `prev`: the symmetric nearest-voice
 *  distance. Common tones cost nothing, the others pay their step to the
 *  nearest member. */
long movement(const int* v, int n, const int* prev, int prevCount)
{
    auto nearest = [](int note, const int* others, int count) {
        int d = 1000;
        for (int k = 0; k < count; ++k) d = std::min(d, std::abs(note - others[k]));
        return d;
    };
    long cost = 0;
    for (int k = 0; k < n; ++k)         cost += nearest(v[k], prev, prevCount);
    for (int j = 0; j < prevCount; ++j) cost += nearest(prev[j], v, n);
    return cost;
}

/** `iv` in close position from its `inv`-th tone up, as intervals above the
 *  root (iv ascending within an octave). */
void closePosition(const int* iv, int n, int inv, int* out)
{
    for (int k = 0; k < n; ++k) out[k] = iv[(inv + k) % n] + (inv + k >= n ? 12 : 0);
}

struct BestVoicing
{
    int  notes[kMaxVoices] = {};
    long cost = std::numeric_limits<long>::max();
    void offer(const int* v, int n, long c)
    {
        if (c >= cost) return;
        cost = c;
        std::copy(v, v + n, notes);
    }
    int take(int n, int* out) const
    {
        for (int k = 0; k < n; ++k) out[k] = clampNote(notes[k]);
        return n;
    }
};
} // namespace

int voiceChord(const Chord& c, int anchor, const int* prev, int prevCount, int* out)
{
    const ChordTones t = voicingTones(c);
    const int n = t.numCore + t.numTension;
    BestVoicing best;
    for (int inv = 0; inv < t.numCore; ++inv)
    {
        int v[kMaxVoices];
        closePosition(t.core.data(), t.numCore, inv, v);
        // A 9 above a root on top would be a second.
        if (t.numTension > 0 && t.numCore > 1 && floorMod(v[t.numCore - 1], 12) == 0) continue;
        const int root = inv == 0 ? 0 : 12;
        for (int k = t.numCore; k < n; ++k)
        {
            const int from = std::max(v[k - 1], root + 12) + 1;
            v[k] = from + floorMod(t.tension[static_cast<size_t>(k - t.numCore)] - from, 12);
        }

        const int lowIv = v[0];
        for (int low = anchor - 6; low <= anchor + 6; ++low)
        {
            if (floorMod(low - lowIv - c.rootPc, 12) != 0) continue;
            int notes[kMaxVoices];
            for (int k = 0; k < n; ++k) notes[k] = v[k] - lowIv + low;
            best.offer(notes, n, prevCount > 0 ? movement(notes, n, prev, prevCount) * 64 + std::abs(low - anchor)
                                               : std::abs(low - anchor) * 8 + inv);
        }
    }
    return best.take(n, out);
}

int voiceChordWide(const Chord& c, int anchor, const int* prev, int prevCount, int* out)
{
    const ChordTones t = voicingTones(c);
    const int lowest = anchor - 12, centre = anchor - 6;
    BestVoicing best;

    // The upper structure (everything, where the chord has neither 9 nor 11).
    int iv[kMaxVoices];
    int n = 0;
    const bool rootBelow = t.numTension > 0;
    for (int k = rootBelow ? 1 : 0; k < t.numCore; ++k) iv[n++] = t.core[static_cast<size_t>(k)];
    for (int k = 0; k < t.numTension; ++k)              iv[n++] = t.tension[static_cast<size_t>(k)];
    std::sort(iv, iv + n);
    const int voices = n + (rootBelow ? 1 : 0);

    for (int inv = 0; inv < n; ++inv)
    {
        int v[kMaxVoices];
        closePosition(iv, n, inv, v);
        if (n >= 2) v[n - 2] -= 12;                     // drop 2 …
        if (n >= (rootBelow ? 5 : 4)) v[n - 4] -= 12;   // … and 4
        std::sort(v, v + n);

        if (!rootBelow)
        {
            for (int low = lowest; low <= anchor; ++low)
            {
                if (floorMod(low - v[0] - c.rootPc, 12) != 0) continue;
                int notes[kMaxVoices];
                for (int k = 0; k < n; ++k) notes[k] = v[k] - v[0] + low;
                best.offer(notes, n, prevCount > 0
                    ? movement(notes, n, prev, prevCount) * 64 + std::abs(low - centre)
                    : (floorMod(v[0], 12) == 0 ? 0 : 1000 * (inv + 1)) + std::abs(low - centre) * 2 + (low > centre ? 1 : 0));
            }
            continue;
        }
        // The structure's lowest voice a fourth to a tenth above the root; a 9
        // or 11 alone, with nothing to open, where its number says.
        const int up = n == 1 ? 12 + iv[0] : 5 + floorMod(v[0] - 5, 12);
        // More than an octave of room for the root: where the next one is a
        // step away the bass mostly goes that step.
        for (int root = anchor - 15; root <= anchor; ++root)
        {
            if (floorMod(root - c.rootPc, 12) != 0) continue;
            int notes[kMaxVoices];
            notes[0] = root;
            for (int k = 0; k < n; ++k) notes[k + 1] = root + up + v[k] - v[0];
            // Out of reach, or two neighbours a semitone apart (the 9 under a
            // minor third): only where no inversion is without.
            const int span = notes[voices - 1] - root;
            bool cluster = false;
            for (int k = 1; k < voices; ++k) cluster = cluster || notes[k] - notes[k - 1] == 1;
            const long travel = prevCount > 0 ? movement(notes, voices, prev, prevCount) + std::abs(root - prev[0])
                                              : std::abs(root - centre);
            best.offer(notes, voices, travel * 64 + span + (cluster ? 100000 : 0) + (span > kMaxWideSpan ? 1000000 : 0));
        }
    }
    return best.take(voices, out);
}

// ─── Motif analysis ────────────────────────────────────────────────────────

void computeHeads(const Motif& m, std::array<bool, kMaxMotifSteps>& heads)
{
    heads.fill(false);
    const int L = std::min(m.numSteps(), kMaxMotifSteps);
    if (L <= 0) return;
    const int spb = m.stepsPerBar;

    if (m.part == Part::Stab)
    {
        for (int s = 0; s < L; ++s) heads[static_cast<size_t>(s)] = m.slots[static_cast<size_t>(s)].fn != Fn::Rest;
        return;
    }

    const int spanLen16 = m.part == Part::Lead ? 8 : 4;
    int bestStep[kMaxMotifSteps];
    std::fill(std::begin(bestStep), std::end(bestStep), -1);
    int bestW[kMaxMotifSteps] = {}, bestDur[kMaxMotifSteps] = {};

    for (int s = 0; s < L; ++s)
    {
        if (m.slots[static_cast<size_t>(s)].fn == Fn::Rest) continue;
        int dur = 1;
        while (dur < L && m.slots[static_cast<size_t>((s + dur) % L)].fn == Fn::Rest) ++dur;
        const int t16 = t16Of(s, spb);
        const int span = t16 / spanLen16;
        const int w = metricWeight16(t16);
        int& b = bestStep[span];
        // Earlier wins remaining ties: s ascends, so only a strict improvement replaces.
        if (b < 0 || w > bestW[span] || (w == bestW[span] && dur > bestDur[span]))
        {
            b = s; bestW[span] = w; bestDur[span] = dur;
        }
    }
    for (int sp = 0; sp < kMaxMotifSteps; ++sp)
        if (bestStep[sp] >= 0) heads[static_cast<size_t>(bestStep[sp])] = true;
}

namespace
{
struct HeadOption { std::uint8_t member; std::int8_t octave; float w; };

/** Heads are drawn from the root and what Ext has on: the 6, 7, 9 and 11 each
 *  as often as the others (Lead: as the root). Bass has of them only the 5. */
int headOptions(Part part, Ext ext, HeadOption* out)
{
    int n = 0;
    auto add = [&](std::uint8_t member, float w) { out[n++] = { member, 0, w }; };
    auto addUpper = [&](float w) {
        if (has(ext, Ext::T6))  add(Sixth, w);
        if (has(ext, Ext::T7))  add(Seventh, w);
        if (has(ext, Ext::T9))  add(Ninth, w);
        if (has(ext, Ext::T11)) add(Eleventh, w);
    };
    switch (part)
    {
        case Part::Bass:
            add(Root, 0.65f);
            if (has(ext, Ext::T5)) add(Fifth, 0.25f);
            out[n++] = { Root, 1, 0.10f };
            return n;
        case Part::Riff:
            add(Root, 1.0f);
            if (has(ext, Ext::T3)) add(Third, 1.0f);
            if (has(ext, Ext::T5)) add(Fifth, 1.0f);
            addUpper(1.0f);
            return n;
        case Part::Lead:
            if (has(ext, Ext::T3)) add(Third, 0.35f);
            if (has(ext, Ext::T5)) add(Fifth, 0.35f);
            add(Root, 0.15f);
            addUpper(0.15f);
            return n;
        case Part::Stab:
            out[0] = { Root, 0, 1.0f };
            return 1;
    }
    return 0;
}

bool headMemberAllowed(Part part, std::uint8_t member)
{
    if (part == Part::Bass) return member == Root || member == Fifth;
    return true;
}

struct KindOption { Fn fn; float w; };

int kindOptions(Part part, KindOption* out)
{
    switch (part)
    {
        case Part::Bass:
            out[0] = { Fn::Repeat, 0.35f };       out[1] = { Fn::Octave, 0.25f };
            out[2] = { Fn::ApproachUp, 0.10f };   out[3] = { Fn::ApproachDown, 0.07f };
            out[4] = { Fn::ApproachChromatic, 0.08f }; out[5] = { Fn::Passing, 0.15f };
            return 6;
        case Part::Riff:
            out[0] = { Fn::Repeat, 0.35f };        out[1] = { Fn::NeighbourUp, 0.175f };
            out[2] = { Fn::NeighbourDown, 0.175f }; out[3] = { Fn::Passing, 0.30f };
            return 4;
        case Part::Lead:
            out[0] = { Fn::Passing, 0.40f };       out[1] = { Fn::NeighbourUp, 0.175f };
            out[2] = { Fn::NeighbourDown, 0.175f }; out[3] = { Fn::ApproachUp, 0.15f };
            out[4] = { Fn::ApproachDown, 0.10f };
            return 5;
        case Part::Stab:
            return 0;
    }
    return 0;
}

bool kindAllowed(Part part, Fn fn)
{
    KindOption opts[8];
    const int n = kindOptions(part, opts);
    for (int i = 0; i < n; ++i) if (opts[i].fn == fn) return true;
    return false;
}

int nextPulse(const Motif& m, int s)
{
    const int L = m.numSteps();
    for (int d = 1; d <= L; ++d)
    {
        const int k = (s + d) % L;
        if (m.slots[static_cast<size_t>(k)].fn != Fn::Rest) return k;
    }
    return -1;
}

int prevHead(const std::array<bool, kMaxMotifSteps>& heads, int L, int s)
{
    for (int d = 1; d <= L; ++d)
    {
        const int k = floorMod(s - d, L);
        if (heads[static_cast<size_t>(k)]) return k;
    }
    return -1;
}

int nextHead(const std::array<bool, kMaxMotifSteps>& heads, int L, int s)
{
    for (int d = 1; d <= L; ++d)
    {
        const int k = (s + d) % L;
        if (heads[static_cast<size_t>(k)]) return k;
    }
    return -1;
}

/** Context for drawing an embellishment at non-head step s: Approach only into
 *  a head, Passing only between heads at least two scale steps apart over the
 *  tonic chord (§3.6). */
bool kindValidAt(Fn fn, const Motif& m, const std::array<bool, kMaxMotifSteps>& heads,
                 int s, const Config& cfg)
{
    const int L = m.numSteps();
    if (isApproach(fn))
    {
        const int np = nextPulse(m, s);
        return np >= 0 && heads[static_cast<size_t>(np)];
    }
    if (fn == Fn::Passing)
    {
        const int ph = prevHead(heads, L, s), nh = nextHead(heads, L, s);
        if (ph < 0 || nh < 0) return false;
        const Chord tonicC = tonicChord(cfg);
        const int tonic = tonicNote(partAnchor(m.part), cfg.scaleRoot);
        const auto& a = m.slots[static_cast<size_t>(ph)];
        const auto& b = m.slots[static_cast<size_t>(nh)];
        const int na = chordToneNote(tonicC, a.member, a.octave, tonic);
        const int nb = chordToneNote(tonicC, b.member, b.octave, tonic);
        return scaleDistance(na, nb, scaleMask(cfg.scaleType, cfg.scaleRoot)) >= 2;
    }
    return true;
}

void drawHead(Slot& slot, Part part, Ext ext, std::uint32_t seed, int key, int salt,
              int excludeMember = -1, int excludeOctave = 0)
{
    HeadOption opts[kMaxVoices];
    const int n = headOptions(part, ext, opts);
    float total = 0.0f;
    for (int i = 0; i < n; ++i)
    {
        if (opts[i].member == excludeMember && opts[i].octave == excludeOctave) opts[i].w = 0.0f;
        total += opts[i].w;
    }
    slot.fn = Fn::ChordTone;
    if (total <= 0.0f) return;   // nothing else to choose: keep the slot's member
    float r = hash01(seed, key, salt, 11) * total;
    int pick = -1;
    for (int i = 0; i < n; ++i)
    {
        if (opts[i].w <= 0.0f) continue;
        pick = i;                       // the last valid option catches rounding
        if (r < opts[i].w) break;
        r -= opts[i].w;
    }
    slot.member = opts[pick].member;
    slot.octave = opts[pick].octave;
}

Fn drawKind(const Motif& m, const std::array<bool, kMaxMotifSteps>& heads, int s,
            const Config& cfg, std::uint32_t seed, int key, int salt, Fn exclude = Fn::Rest)
{
    KindOption opts[8];
    const int n = kindOptions(m.part, opts);
    float total = 0.0f;
    for (int i = 0; i < n; ++i)
    {
        if (opts[i].fn == exclude || !kindValidAt(opts[i].fn, m, heads, s, cfg)) opts[i].w = 0.0f;
        total += opts[i].w;
    }
    if (total <= 0.0f)
    {
        if (exclude != Fn::Rest) return exclude;   // no alternative: keep it
        return m.part == Part::Lead ? Fn::NeighbourUp : Fn::Repeat;
    }
    float r = hash01(seed, key, salt, 23) * total;
    for (int i = 0; i < n; ++i)
    {
        if (opts[i].w <= 0.0f) continue;
        if (r < opts[i].w) return opts[i].fn;
        r -= opts[i].w;
    }
    for (int i = n - 1; i >= 0; --i) if (opts[i].w > 0.0f) return opts[i].fn;
    return Fn::Repeat;
}

int firstHead(const std::array<bool, kMaxMotifSteps>& heads, int L)
{
    for (int s = 0; s < L; ++s) if (heads[static_cast<size_t>(s)]) return s;
    return -1;
}

void computeAccents(Motif& m)
{
    // Gen's Euclidean rule: the first step and the pulse after the longest gap.
    const int L = m.numSteps();
    auto pulse = [&](int s) { return m.slots[static_cast<size_t>(floorMod(s, L))].fn != Fn::Rest; };
    auto gapBefore = [&](int s) {
        int gap = 0;
        for (int j = 1; j <= L; ++j) { if (pulse(s - j)) break; ++gap; }
        return gap;
    };
    int maxGap = 1;
    for (int s = 0; s < L; ++s) if (pulse(s)) maxGap = std::max(maxGap, gapBefore(s));
    for (int s = 0; s < L; ++s)
    {
        auto& sl = m.slots[static_cast<size_t>(s)];
        sl.accent = pulse(s) && (s == 0 || gapBefore(s) >= maxGap);
    }
}

/** Assigns functions to every pulse of `m` (whose rhythm is set). Slots of
 *  `keep` at the same time position, in the same role and valid for the Part,
 *  survive; the others are drawn from (seed, time position, role). */
void assignFunctions(Motif& m, const Config& cfg, const Motif* keep)
{
    const int L = m.numSteps();
    std::array<bool, kMaxMotifSteps> heads {};
    computeHeads(m, heads);
    std::array<bool, kMaxMotifSteps> keepHeads {};
    if (keep && keep->len > 0) computeHeads(*keep, keepHeads);

    auto keptSlot = [&](int s) -> const Slot* {
        if (!keep || keep->len <= 0) return nullptr;
        const int t16 = t16Of(s, m.stepsPerBar);
        const int ks = 16 / keep->stepsPerBar;
        if (t16 % ks != 0) return nullptr;
        const int k = (t16 / 16) * keep->stepsPerBar + (t16 % 16) / ks;
        if (k >= keep->numSteps()) return nullptr;
        const Slot& sl = keep->slots[static_cast<size_t>(k)];
        if (sl.fn == Fn::Rest) return nullptr;
        if (keepHeads[static_cast<size_t>(k)] != heads[static_cast<size_t>(s)]) return nullptr;
        return &sl;
    };

    // Heads first: embellishment validity reads the heads around it.
    for (int s = 0; s < L; ++s)
    {
        auto& sl = m.slots[static_cast<size_t>(s)];
        if (sl.fn == Fn::Rest || !heads[static_cast<size_t>(s)]) continue;
        const int t16 = t16Of(s, m.stepsPerBar);
        const Slot* k = keptSlot(s);
        if (m.part == Part::Stab)
        {
            sl.fn = Fn::ChordTone; sl.member = Root; sl.octave = 0;
            sl.slide = false;
        }
        else if (k && k->fn == Fn::ChordTone && headMemberAllowed(m.part, k->member))
        {
            sl.fn = k->fn; sl.member = k->member; sl.octave = k->octave; sl.slide = k->slide;
        }
        else
        {
            sl.slide = false;
            drawHead(sl, m.part, cfg.ext, m.seed, t16, 1);
        }
    }
    if (m.part == Part::Bass)
    {
        // The downbeat root: the motif's first head is always R (§3.5).
        const int fh = firstHead(heads, L);
        if (fh >= 0)
        {
            auto& sl = m.slots[static_cast<size_t>(fh)];
            sl.fn = Fn::ChordTone; sl.member = Root; sl.octave = 0;
        }
    }

    for (int s = 0; s < L; ++s)
    {
        auto& sl = m.slots[static_cast<size_t>(s)];
        if (sl.fn == Fn::Rest || heads[static_cast<size_t>(s)]) continue;
        const int t16 = t16Of(s, m.stepsPerBar);
        const Slot* k = keptSlot(s);
        if (k && (k->fn == Fn::ChordTone || kindAllowed(m.part, k->fn))
              && (k->fn == Fn::ChordTone || kindValidAt(k->fn, m, heads, s, cfg)))
        {
            sl.fn = k->fn; sl.member = k->member; sl.octave = k->octave; sl.slide = k->slide;
        }
        else
        {
            sl.slide = false; sl.member = Root; sl.octave = 0;
            sl.fn = drawKind(m, heads, s, cfg, m.seed, t16, 2);
        }
    }
}

void setRhythm(Motif& m, int len, int spb, int pulses, int rotation)
{
    m.len = len;
    m.stepsPerBar = spb;
    const int L = len * spb;
    m.pulses = pulses;
    m.rotation = rotation;
    const auto pattern = EuclideanRhythm::generateOnsetFirst(L, pulses, rotation);
    for (int s = 0; s < kMaxMotifSteps; ++s)
    {
        auto& sl = m.slots[static_cast<size_t>(s)];
        sl = Slot {};
        if (s < L && pattern[static_cast<size_t>(s)]) sl.fn = Fn::ChordTone;
    }
}

struct Shape { int len, spb, pulses, rotation; };

Shape shapeOf(const Config& cfg)
{
    Shape sh;
    sh.len = std::clamp(cfg.len, 1, 2);
    sh.spb = std::clamp(cfg.stepsPerBar, 1, kMaxBarSteps);
    const int L = sh.len * sh.spb;
    sh.pulses = std::clamp(cfg.pulses, 1, L);
    sh.rotation = floorMod(cfg.rotation, L);
    return sh;
}
} // namespace

Motif fitMotif(const Motif& stored, const Config& cfg)
{
    const Shape sh = shapeOf(cfg);
    if (stored.len == sh.len && stored.stepsPerBar == sh.spb && stored.pulses == sh.pulses
        && stored.rotation == sh.rotation && stored.part == cfg.part)
        return stored;

    Motif m;
    m.part = cfg.part;
    m.seed = stored.seed;
    m.origin = stored.origin;
    m.leadInKept = stored.leadInKept;
    m.leadIn = stored.leadIn;
    m.leadInPhrase = stored.leadInPhrase;
    setRhythm(m, sh.len, sh.spb, sh.pulses, sh.rotation);
    assignFunctions(m, cfg, &stored);
    computeAccents(m);
    return m;
}

Motif leadInMotif(const Motif& m)
{
    Motif l;
    static_cast<MotifBody&>(l) = m.leadIn;
    return l;
}

Motif generateMotif(std::uint32_t seed, int origin, const Config& cfg)
{
    Motif empty;
    empty.seed = seed;
    empty.origin = origin;
    return fitMotif(empty, cfg);
}

Motif answerMotif(const Motif& main, const Config& cfg)
{
    Motif m = main;
    m.seed = hashU32(main.seed, 0xA45E);
    for (int s = 0; s < m.numSteps(); ++s)
    {
        auto& sl = m.slots[static_cast<size_t>(s)];
        if (sl.fn != Fn::Rest) { const bool acc = sl.accent; sl = Slot {}; sl.fn = Fn::ChordTone; sl.accent = acc; }
    }
    assignFunctions(m, cfg, nullptr);
    return m;
}

void evolveOnce(Motif& m, const Config& cfg, int phrase)
{
    if (m.part == Part::Stab || cfg.evolve <= 0.0f) return;
    const int L = m.numSteps();
    int pulses[kMaxMotifSteps];
    int np = 0;
    for (int s = 0; s < L; ++s)
        if (m.slots[static_cast<size_t>(s)].fn != Fn::Rest) pulses[np++] = s;
    if (np == 0) return;

    std::array<bool, kMaxMotifSteps> heads {};
    computeHeads(m, heads);
    const int locked = m.part == Part::Bass ? firstHead(heads, L) : -1;

    // At Evolve 1 a quarter of the pulses, at least one. What is left over a
    // whole number is the chance of one more, drawn per phrase.
    const float share = cfg.evolve * std::max(1.0f, static_cast<float>(np) / 4.0f);
    int changes = static_cast<int>(share);
    if (hash01(m.seed, phrase, 0, 0xE6) < share - static_cast<float>(changes)) ++changes;
    for (int c = 0; c < changes; ++c)
    {
        int idx = static_cast<int>(hashU32(m.seed, phrase, c, 0xE7) % static_cast<std::uint32_t>(np));
        if (pulses[idx] == locked)
        {
            if (np == 1) return;
            idx = (idx + 1) % np;
        }
        const int s = pulses[idx];
        auto& sl = m.slots[static_cast<size_t>(s)];
        if (heads[static_cast<size_t>(s)])
        {
            if (sl.fn != Fn::ChordTone) { sl.fn = Fn::ChordTone; sl.member = Root; sl.octave = 0; }
            if (hash01(m.seed, phrase, c, 0xE8) < 2.0f / 3.0f)
            {
                drawHead(sl, m.part, cfg.ext, m.seed, phrase, 0xE900 + s, sl.member, sl.octave);
            }
            else if (m.part == Part::Bass)
            {
                if (sl.member == Root) sl.octave = sl.octave == 0 ? 1 : 0;
                else                   sl.octave = sl.octave == 0 ? -1 : 0;
            }
            else
            {
                sl.octave = sl.octave != 0 ? 0
                          : (hash01(m.seed, phrase, c, 0xEA) < 0.5f ? -1 : 1);
            }
        }
        else
        {
            sl.fn = drawKind(m, heads, s, cfg, m.seed, phrase, 0xEB00 + s, sl.fn);
        }
    }
}

Motif evolvedMotif(const Motif& fitted, const Config& cfg, int phrase)
{
    Motif m = fitted;
    if (fitted.origin == kOriginAtNextEntry) return m;   // not heard yet: nothing evolved
    for (int p = fitted.origin + 1; p <= phrase; ++p)
        evolveOnce(m, cfg, p);
    return m;
}

bool sameMotifInputs(const Config& a, const Config& b)
{
    // Every field fitMotif / generateMotif / evolveOnce read (directly or via
    // assignFunctions, drawHead, drawKind), plus the phrase length that
    // numbers the phrases. Evolve is the caller's: the scheduler latches it.
    return a.part == b.part && a.len == b.len && a.stepsPerBar == b.stepsPerBar
        && a.pulses == b.pulses && a.rotation == b.rotation && a.ext == b.ext
        && a.scaleType == b.scaleType && a.scaleRoot == b.scaleRoot
        && phraseBarsOf(a) == phraseBarsOf(b);
}

// ─── Phrase grammar ────────────────────────────────────────────────────────

int phraseBarsOf(const Config& cfg)
{
    return cfg.phraseBars >= 16 ? 16 : cfg.phraseBars >= 8 ? 8 : 4;
}

bool isBUnit(const Config& cfg, int bar)
{
    const int N = phraseBarsOf(cfg);
    const int unit = floorMod(bar, N) / (N / 4);
    switch (cfg.form)
    {
        case Form::Loop: return false;
        case Form::AAAB: return unit == 3;
        case Form::AABA: return unit == 2;
        case Form::ABAB: return unit == 1 || unit == 3;
    }
    return false;
}

BarVariation variationForBar(const Motif& m, const std::array<bool, kMaxMotifSteps>& heads,
                             const Config& cfg, int bar)
{
    BarVariation v;
    const int N = phraseBarsOf(cfg);
    const int unitBars = N / 4;
    const int j = floorMod(bar, N);
    const int phrase = floorDiv(bar, N);
    const int unit = j / unitBars;
    const bool b = isBUnit(cfg, bar);
    const bool lastOfPhrase = j == N - 1;
    const bool lastOfUnit = (j % unitBars) == unitBars - 1;

    // Antecedent / consequent belong to the form, not to Variation (§3.7).
    if (cfg.form == Form::ABAB && lastOfUnit && m.part != Part::Stab)
        v.cadence = b ? 2 : 1;

    const int ops = static_cast<int>(std::lround(std::clamp(cfg.variation, 0.0f, 1.0f) * 5.0f));
    if (ops == 0 || !(b || lastOfPhrase)) return v;

    // B: one draw per unit (Re-pitch holds across its bars); a phrase-end bar
    // outside B draws for itself.
    const int key = b ? unit : 100 + j;
    const int L = m.numSteps();

    if (m.part != Part::Stab)
    {
        int cand[kMaxMotifSteps];
        int nc = 0;
        const int mb = floorMod(bar, m.len);
        for (int s = 0; s < L; ++s)
        {
            if (m.slots[static_cast<size_t>(s)].fn == Fn::Rest || heads[static_cast<size_t>(s)]) continue;
            if (!b && s / m.stepsPerBar != mb) continue;
            cand[nc++] = s;
        }
        if (nc > 0)
        {
            const int s = cand[hashU32(m.seed, phrase, key, 0x01) % static_cast<std::uint32_t>(nc)];
            const Fn cur = m.slots[static_cast<size_t>(s)].fn;
            const Fn alt = drawKind(m, heads, s, cfg, m.seed, phrase, 0x200 + key, cur);
            if (alt != cur) { v.repitchStep = s; v.repitchFn = alt; }
        }
    }

    if ((b && lastOfUnit) || lastOfPhrase)
    {
        const bool fillAvailable = m.stepsPerBar >= 4;
        v.lift = ops >= 2;
        v.fill = ops >= 3 && fillAvailable;
        v.ratchet = ops >= 4;
        v.ratchetHits = 2 + static_cast<int>(hashU32(m.seed, phrase, key, 0x03) % 2u);
        if (ops >= 5)
        {
            // Drop excludes Fill: a seeded coin picks one of them.
            if (!fillAvailable || hash01(m.seed, phrase, key, 0x04) < 0.5f)
            {
                v.drop = true;
                v.fill = false;
            }
        }
    }
    return v;
}

// ─── Rendering ─────────────────────────────────────────────────────────────

namespace
{
struct Onset
{
    double onQ = 0.0, durQ = 0.0;
    double gridQ = 0.0;        // unshuffled position (Fill looks for free 16ths)
    int    note = 60;          // as it sounds: Lift included
    int    octShift = 0;       // Lift: +12 (Stab applies it to the voicing)
    float  vel = kVelNormal;
    int    step = -1;          // motif step, −1 for fill notes
    int    barStep = -1;       // step index inside the bar, −1 for fill notes
    Fn     fn = Fn::Rest;
    bool   head = false, accent = false, slideWanted = false, forcedSlide = false;
    bool   ratchetTail = false;
    bool   glide = false, held = false;
    double offQ = 0.0;
    double gateOffQ = 0.0;     // its own off: gate x durQ, no next onset bounds it
};

struct OnsetList
{
    std::array<Onset, 48> a {};
    int n = 0;
    void push(const Onset& o) { if (n < static_cast<int>(a.size())) a[static_cast<size_t>(n++)] = o; }
};

struct LineCtx
{
    const Config* cfg = nullptr;
    const Motif*  motif = nullptr;             // this bar's phrase
    const Motif*  nextPhraseMotif = nullptr;   // the phrase after it
    std::array<bool, kMaxMotifSteps> heads {}, nextPhraseHeads {};
    int    bar = 0;
    double barLenQ = 4.0;
    bool   keys = false;
    Chord  keysChord {};
    int    tonic = 48, center = 54;
    std::uint16_t mask = 0x0FFF;
    bool   lead = false, bass = false;
    const BarVariation* var = nullptr;
    /** The line plays only in B units (the Answer). */
    bool   bUnitsOnly = false;
};

/** The line plays in `bar`. A bar it does not play in has neither an onset
 *  to end its last note before it nor a head for a note before it to lead
 *  to. */
bool playsIn(const LineCtx& x, int bar)
{
    return !x.bUnitsOnly || isBUnit(*x.cfg, bar);
}

/** `bar` (one the lookahead reaches, at most two on: a phrase has four bars
 *  or more) lies in the phrase after the context's bar. */
bool inNextPhrase(const LineCtx& x, int bar)
{
    const int N = phraseBarsOf(*x.cfg);
    return floorDiv(bar, N) != floorDiv(x.bar, N);
}

int barStepsFor(int spb, double barLenQ)
{
    const double stepQ = 4.0 / spb;
    int n = 0;
    while (n < spb && static_cast<double>(n) * stepQ < barLenQ - kEps) ++n;
    return n;
}

/** End of a grid slot: the next grid position or the bar end, whichever comes
 *  first. A bar that is not a whole number of steps cuts its last slot short. */
double slotEnd(double posQ, double lenQ, double barLenQ)
{
    return std::min(posQ + lenQ, barLenQ);
}

/** Ratchet (§3.7 op 4): how often the step sounds, and the distance between
 *  its repeats on the straight grid: they divide what is left of its slot. */
int ratchetHitsOf(const BarVariation& var)
{
    return std::clamp(var.ratchetHits, 2, 3);
}

double ratchetGridHitQ(double posQ, double stepQ, double barLenQ, int hits)
{
    return (slotEnd(posQ, stepQ, barLenQ) - posQ) / hits;
}

/** Onset of grid step k: an odd step is delayed by `shuffle` of its slot.
 *  Taken of the slot rather than of a full step, so a slot the bar cuts short
 *  keeps its onset inside the bar (the scheduler plays a bar's events before
 *  it enters the next one; an onset at or past the bar end would be lost). */
double shuffled(int k, double stepQ, float shuffle, double barLenQ)
{
    const double posQ = static_cast<double>(k) * stepQ;
    if ((k & 1) == 0) return posQ;
    return posQ + static_cast<double>(shuffle) * (slotEnd(posQ, stepQ, barLenQ) - posQ);
}

Chord chordAt(const LineCtx& x, int bar)
{
    return x.keys ? x.keysChord : chordForBar(*x.cfg, bar);
}

int headNote(const Slot& sl, const Chord& ch, int tonic)
{
    return chordToneNote(ch, sl.member, sl.octave, tonic);
}

/** The tone an ABAB cadence (§3.7) puts on its bar's last sounding head:
 *  closed (2) the root, open (1) the fifth, or scale degree 2 over a tonic
 *  pedal. */
Tone cadenceTone(const LineCtx& x, int cadence)
{
    if (cadence == 2) return Tone::Root;
    if (x.cfg->harm == Harm::Pedal && !x.keys) return Tone::Second;
    return Tone::Fifth;
}

/** The note of cadenceTone() at the slot's octave. */
int cadenceNote(const LineCtx& x, int cadence, const Slot& sl, const Chord& ch)
{
    switch (cadenceTone(x, cadence))
    {
        case Tone::Root:   return chordToneNote(ch, Root, sl.octave, x.tonic);
        case Tone::Second: return scaleStep(chordToneNote(ch, Root, sl.octave, x.tonic), 1, x.mask);
        default:           return chordToneNote(ch, Fifth, sl.octave, x.tonic);
    }
}

/** The view's name for chord member `member`. */
Tone toneOfMember(int member)
{
    return static_cast<Tone>(static_cast<int>(Tone::Root) + member);
}

/** The view's name for the open cadence over a tonic pedal: scale degree 2,
 *  or the chord member it is where the scale steps from the root onto a
 *  chord tone (the minor pentatonic and the Blues onto the minor 3rd, Ryukyu
 *  onto the major 3rd). Named 2 there, it read as a second the line does not
 *  play, and the same pitch on a chord-tone step of the bar read 3. */
Tone secondTone(const LineCtx& x, const Chord& ch)
{
    const int root = chordToneNote(ch, Root, 0, x.tonic);
    const int d = scaleStep(root, 1, x.mask) - root;
    for (int member = Third; member < kMaxVoices; ++member)
        if (ch.iv[static_cast<size_t>(member)] == d) return toneOfMember(member);
    return Tone::Second;
}

/** A bar as its variation plays it (§3.7). The cadence lands on the bar's
 *  last sounding head; Lift (Bass) on the last sounding pulse of the last
 *  beat, which then plays an Octave and no head, so a cadence there lands on
 *  the head before it; Ratchet on the last beat's strongest head (or
 *  strongest pulse when it has none). Drop silences the last beat. */
struct BarShape
{
    BarVariation var;
    int    mb = 0, steps = 0;
    double stepQ = 0.25, lastBeatQ = 3.0;
    int    lastHeadK = -1, lastPulseInLastBeat = -1, ratchetK = -1;
    /** Fill: the free 16ths of the last beat in order, and the 16th of the
     *  beat each is (the run note there lies 4 - j scale steps from its head). */
    std::array<double, 4> fillQ {};
    std::array<int, 4>    fillJ {};
    int    fillN = 0;

    bool inLastBeat(int k) const { return static_cast<double>(k) * stepQ >= lastBeatQ - kEps; }
};

BarShape shapeOf(const Motif& m, const std::array<bool, kMaxMotifSteps>& heads, int bar,
                 double barLenQ, const BarVariation& var)
{
    BarShape b;
    b.var = var;
    const int spb = m.stepsPerBar;
    b.mb = floorMod(bar, m.len);
    b.steps = barStepsFor(spb, barLenQ);
    b.stepQ = 4.0 / spb;
    // The last beat on the bar's own 16th grid, the one its steps lie on: in
    // a bar off it (n/32) barLenQ − 1 falls a 32nd before a 16th, and the
    // beat starts on that 16th. A step is in it either way; the Fill's 16ths
    // count from it, and counted from barLenQ − 1 each would lie a 32nd from
    // a step, none taken by one: a run of 32nds between the steps.
    b.lastBeatQ = std::ceil((std::max(0.0, barLenQ - 1.0) - kEps) / 0.25) * 0.25;
    int headBefore = -1;   // the head before lastHeadK
    auto sounds = [&](int k) {
        return m.slots[static_cast<size_t>(b.mb * spb + k)].fn != Fn::Rest && !(var.drop && b.inLastBeat(k));
    };
    for (int k = 0; k < b.steps; ++k)
    {
        if (!sounds(k)) continue;
        if (heads[static_cast<size_t>(b.mb * spb + k)]) { headBefore = b.lastHeadK; b.lastHeadK = k; }
        if (b.inLastBeat(k)) b.lastPulseInLastBeat = k;
    }
    // Bass's Lift plays an Octave on the last pulse of the last beat in place
    // of what is there: that pulse is no head. When it is the last head, the
    // cadence lands on the head before it; a bar whose only head it is has
    // none (as under Drop).
    const int octavePulse = var.lift && m.part == Part::Bass ? b.lastPulseInLastBeat : -1;
    if (octavePulse >= 0 && b.lastHeadK == octavePulse)
        b.lastHeadK = headBefore;
    int ratchetW = -1;
    for (int k = 0; k < b.steps; ++k)
    {
        if (!sounds(k) || !b.inLastBeat(k)) continue;
        const bool head = heads[static_cast<size_t>(b.mb * spb + k)] && k != octavePulse;
        const int w = (head ? 16 : 0) + metricWeight16(t16Of(k, spb));
        if (w > ratchetW) { ratchetW = w; b.ratchetK = k; }
    }
    // Fill (§3.7 op 3): the 16ths of the last beat that carry no onset of the
    // line. Taken on the straight grid, so Shuffle never removes a run note:
    // a step's onset or a ratchet repeat within half a 16th takes one. Read
    // from the shape, before a note is rendered, so the line can go on from a
    // run note to the steps after it.
    if (var.fill)
    {
        auto taken = [&](double q) {
            for (int k = 0; k < b.steps; ++k)
                if (sounds(k) && std::abs(static_cast<double>(k) * b.stepQ - q) < 0.125 - kEps) return true;
            if (!var.ratchet || b.ratchetK < 0) return false;
            const double posQ = static_cast<double>(b.ratchetK) * b.stepQ;
            const int hits = ratchetHitsOf(var);
            const double gridHitQ = ratchetGridHitQ(posQ, b.stepQ, barLenQ, hits);
            for (int h = 1; h < hits; ++h)
                if (std::abs(posQ + h * gridHitQ - q) < 0.125 - kEps) return true;
            return false;
        };
        for (int j = 0; j < 4; ++j)
        {
            const double q = b.lastBeatQ + 0.25 * j;
            if (q >= barLenQ - kEps || taken(q)) continue;
            b.fillQ[static_cast<size_t>(b.fillN)] = q;
            b.fillJ[static_cast<size_t>(b.fillN)] = j;
            ++b.fillN;
        }
    }
    return b;
}

/** The context's bar and the two after it, as the line plays them: each
 *  bar's motif (a bar of the next phrase is read from that phrase's motif),
 *  heads and shape. A line without variation (the Answer) has none in any
 *  of them. */
struct Ahead
{
    std::array<const Motif*, 3> motif {};
    std::array<const std::array<bool, kMaxMotifSteps>*, 3> heads {};
    std::array<BarShape, 3> shape {};
};

Ahead aheadOf(const LineCtx& x)
{
    Ahead a;
    for (int i = 0; i < 3; ++i)
    {
        const int b = x.bar + i;
        const bool next = i > 0 && inNextPhrase(x, b);
        a.motif[static_cast<size_t>(i)] = next ? x.nextPhraseMotif : x.motif;
        a.heads[static_cast<size_t>(i)] = next ? &x.nextPhraseHeads : &x.heads;
        BarVariation v;
        if (x.var)
            v = i == 0 ? *x.var : variationForBar(*a.motif[static_cast<size_t>(i)], *a.heads[static_cast<size_t>(i)], *x.cfg, b);
        a.shape[static_cast<size_t>(i)] = shapeOf(*a.motif[static_cast<size_t>(i)], *a.heads[static_cast<size_t>(i)], b, x.barLenQ, v);
    }
    return a;
}

/** The note the head at bar-step k plays as its bar renders it (the cadence
 *  included, the octave Lift puts on the last beat not: notes are led in the
 *  line under it); −1 when the step plays no head: a rest, a step that is not
 *  a head, a step Drop silences, and Bass's last pulse under Lift, which
 *  plays an Octave of the note before it instead. */
int headAsPlayed(const LineCtx& x, const Ahead& a, int i, const Chord& ch, int k)
{
    const Motif& m = *a.motif[static_cast<size_t>(i)];
    const BarShape& b = a.shape[static_cast<size_t>(i)];
    const int s = b.mb * m.stepsPerBar + k;
    const Slot& sl = m.slots[static_cast<size_t>(s)];
    if (sl.fn == Fn::Rest || !(*a.heads[static_cast<size_t>(i)])[static_cast<size_t>(s)]) return -1;
    const bool inLast = b.inLastBeat(k);
    if (b.var.drop && inLast) return -1;
    if (b.var.lift && x.bass && inLast && k == b.lastPulseInLastBeat) return -1;
    if (b.var.cadence != 0 && k == b.lastHeadK) return cadenceNote(x, b.var.cadence, sl, ch);
    return headNote(sl, ch, x.tonic);
}

/** The next head after bar-step k of the bar (k = −1: from the bar start),
 *  as its bar plays it, rendered against the chord valid at its own position
 *  (§3.4). Bars the line does not play in have no head; −1 when none follows
 *  in the next two bars. */
int lookaheadHead(const LineCtx& x, const Ahead& a, int k, bool fromNextBar)
{
    for (int i = fromNextBar ? 1 : 0; i <= 2; ++i)
    {
        if (i > 0 && !playsIn(x, x.bar + i)) continue;
        const Chord ch = chordAt(x, x.bar + i);
        for (int j = i == 0 ? k + 1 : 0; j < a.shape[static_cast<size_t>(i)].steps; ++j)
        {
            const int n = headAsPlayed(x, a, i, ch, j);
            if (n >= 0) return n;
        }
    }
    return -1;
}

/** The note slot `sl` plays; `played` gets the function that note has, for
 *  the view. */
int renderSlot(const Slot& sl, const Chord& ch, int P, int PP, int T, const LineCtx& x, Fn& played)
{
    played = sl.fn;
    if (sl.fn == Fn::ChordTone || sl.fn == Fn::Rest)
        return headNote(sl, ch, x.tonic);
    if (T < 0) T = P >= 0 ? P : chordRootNote(ch, x.tonic);
    if (P < 0) P = T;

    // Post-skip reversal for Lead lines (Huron 2006): after a leap larger than
    // 4 semitones the next embellishment steps back the other way, a scale
    // step from the note before, which is what a neighbour plays. The view
    // names it so; shown as the stored Repeat or Neighbour, it claimed a
    // repeat or the other direction.
    if (x.lead && PP >= 0 && std::abs(P - PP) > 4
        && (sl.fn == Fn::Repeat || sl.fn == Fn::Passing
            || sl.fn == Fn::NeighbourUp || sl.fn == Fn::NeighbourDown))
        played = P > PP ? Fn::NeighbourDown : Fn::NeighbourUp;

    switch (played)
    {
        case Fn::Repeat:        return P;
        case Fn::Octave:        return P > x.center ? P - 12 : P + 12;
        case Fn::Passing:
        {
            // A scale step from P towards the head, where one lies strictly
            // between them. Where none does (the head is P, or no further
            // from it than that scale step: an off-scale Keys head can be
            // closer) the step plays P's neighbour away from the head (above
            // for T == P), and the view names it that neighbour: shown as p,
            // it claimed a note between two that it is not between.
            if (T > P)
            {
                const int n = scaleStep(P, 1, x.mask);
                if (n < T) return n;
                played = Fn::NeighbourDown;
                return scaleStep(P, -1, x.mask);
            }
            if (T < P)
            {
                const int n = scaleStep(P, -1, x.mask);
                if (n > T) return n;
                played = Fn::NeighbourUp;
                return scaleStep(P, 1, x.mask);
            }
            played = Fn::NeighbourUp;
            return scaleStep(P, 1, x.mask);
        }
        case Fn::NeighbourUp:   return scaleStep(P, 1, x.mask);
        case Fn::NeighbourDown: return scaleStep(P, -1, x.mask);
        case Fn::ApproachUp:    return scaleStep(T, -1, x.mask);
        case Fn::ApproachDown:  return scaleStep(T, 1, x.mask);
        case Fn::ApproachChromatic: return T - 1;
        default: break;
    }
    return P;
}

/** Main-line (or Answer) onsets of the bar, before durations and slides. */
void collectLine(const LineCtx& x, int& P, int& PP, OnsetList& out, BarRender* view)
{
    const Motif& m = *x.motif;
    const Config& cfg = *x.cfg;
    const int spb = m.stepsPerBar;
    const Ahead ahead = aheadOf(x);
    const BarShape& sh = ahead.shape[0];
    const BarVariation& var = sh.var;
    const double stepQ = sh.stepQ;
    const int steps = sh.steps;
    const int mb = sh.mb;
    const Chord ch = chordAt(x, x.bar);
    const int lastHeadK = sh.lastHeadK, lastPulseInLastBeat = sh.lastPulseInLastBeat, ratchetK = sh.ratchetK;

    // Lift (not Bass) transposes the last beat: the line is rendered as it
    // plays without Lift (P, PP, the Fill's start and the bar's last notes
    // are that line's), and the last beat sounds an octave above it. Lifted
    // in the line itself, every embellishment after a lifted note took the
    // octave again from P (two or three octaves up), and the Fill run stayed
    // below the notes around it.
    int pBeforeLastBeat = P;   // where a Fill run starts from
    // The Fill run: on the free 16ths of the last beat, scale steps counted
    // back from the next bar's first head, from the note before that beat
    // (§3.7 op 3). Its notes are set when the line reaches the beat, and the
    // line goes on from each: a step after a run note is resolved against it,
    // the note that sounds before the step (§3.4). Rendered after the steps,
    // the run left them resolved against the step before it, with a run note
    // sounding in between (a Repeat repeated that step, not the run note).
    std::array<int, 4> runNote {};
    std::array<int, 4> runPrev {};   // the note that sounds before each, for the view
    int runTarget = -1, runDir = 0;
    bool runSet = false;
    int runPlayed = 0;   // run notes the line has gone on from
    auto setRun = [&] {
        runSet = true;
        if (sh.fillN == 0) return;
        // No head ahead: into the note before the run.
        const int T = lookaheadHead(x, ahead, steps, true);
        runTarget = T >= 0 ? T : pBeforeLastBeat >= 0 ? pBeforeLastBeat : chordRootNote(ch, x.tonic);
        const int from = pBeforeLastBeat >= 0 ? pBeforeLastBeat : runTarget;
        runDir = runTarget >= from ? -1 : 1;   // counted back from the target
        for (int i = 0; i < sh.fillN; ++i)
            runNote[static_cast<size_t>(i)] = scaleSteps(runTarget, runDir * (4 - sh.fillJ[static_cast<size_t>(i)]), x.mask);
    };
    auto playRunBefore = [&](double q) {
        for (; runPlayed < sh.fillN && sh.fillQ[static_cast<size_t>(runPlayed)] < q - kEps; ++runPlayed)
        {
            runPrev[static_cast<size_t>(runPlayed)] = P;
            PP = P;
            P = runNote[static_cast<size_t>(runPlayed)];
        }
    };
    // What a run note is in the line, for the view: a passing note where it
    // is the scale step from the note before it towards the target, strictly
    // between the two (§3.4's Passing); otherwise a note of the approach run
    // into the target, from below or above. Shown as p throughout, a run
    // note the line leaps to claimed a step it does not take.
    auto runFn = [&](int i) {
        const int prev = runPrev[static_cast<size_t>(i)], n = runNote[static_cast<size_t>(i)];
        if (prev >= 0)
        {
            const int d = runTarget > prev ? 1 : -1;
            if (n == scaleStep(prev, d, x.mask) && (d > 0 ? n < runTarget : n > runTarget)) return Fn::Passing;
        }
        return runDir < 0 ? Fn::ApproachUp : Fn::ApproachDown;
    };
    for (int k = 0; k < steps; ++k)
    {
        const int s = mb * spb + k;
        const double posQ = static_cast<double>(k) * stepQ;
        const double onQ = shuffled(k, stepQ, cfg.shuffle, x.barLenQ);
        Slot sl = m.slots[static_cast<size_t>(s)];
        const bool head = x.heads[static_cast<size_t>(s)];
        const bool inLast = sh.inLastBeat(k);
        StepView* sv = view ? &view->view[static_cast<size_t>(k)] : nullptr;
        if (inLast && !runSet) setRun();
        playRunBefore(posQ);
        if (sl.fn == Fn::Rest) { if (sv) *sv = StepView {}; continue; }
        if (s == var.repitchStep) sl.fn = var.repitchFn;
        if (var.drop && inLast)
        {
            if (sv) { *sv = StepView {}; sv->fn = sl.fn; sv->head = head; }
            continue;
        }

        const int T = lookaheadHead(x, ahead, k, false);
        // The step keeps its stored function for what it does (Passing and
        // Approach may slide); the view shows the one its note has.
        Fn playedFn = sl.fn;
        int note = renderSlot(sl, ch, P, PP, T, x, playedFn);
        const bool cadence = var.cadence != 0 && head && k == lastHeadK;
        if (cadence) note = cadenceNote(x, var.cadence, sl, ch);
        const int octShift = var.lift && inLast && !x.bass ? 12 : 0;
        // Bass's Lift: the last pulse of the last beat plays an Octave of the
        // note before it in place of what is there, an embellishment and no
        // head (§3.7). A drawn slide neither goes into it nor leaves it (it
        // is no head, and no Passing or Approach), the Chord layer does not
        // hit it, and the view shows it as an Octave.
        const bool octavePulse = var.lift && inLast && x.bass && k == lastPulseInLastBeat;
        if (octavePulse)
        {
            const int p = P >= 0 ? P : note;
            note = p > x.center ? p - 12 : p + 12;
            sl.fn = playedFn = Fn::Octave;
        }
        const bool playsHead = head && !octavePulse;

        // A step lasts its slot: a step longer than what is left of the bar
        // (one or two steps per bar in a short meter, the last slot of an odd
        // one) lasts what is left, the length shuffle and ratchet already
        // take their share of. Gate is a share of that, counted from the
        // shuffled onset: a shuffled step ends past a cut slot as it ends
        // past a full one (by at most 3/4 of the slot), never past the next
        // bar's first note (finishLine). Uncut, a note before a silent bar
        // (Drop, an empty motif bar) rang on into the bar beyond and under
        // its notes.
        Onset o;
        o.onQ = onQ; o.gridQ = posQ; o.durQ = slotEnd(posQ, stepQ, x.barLenQ) - posQ;
        o.note = note + octShift; o.octShift = octShift;
        o.vel = sl.accent ? kVelAccent : kVelNormal;
        o.step = s; o.barStep = k; o.fn = sl.fn; o.head = playsHead; o.accent = sl.accent;
        o.forcedSlide = sl.slide;
        o.slideWanted = sl.slide
            || ((sl.fn == Fn::Passing || isApproach(sl.fn))
                && hash01(m.seed, s, 0x51) < cfg.slide);

        if (var.ratchet && k == ratchetK)
        {
            // The repeats divide what is left of the step's slot after its
            // (shuffled) onset: they stay inside the slot, so none lands on
            // the next step's onset or past the bar end.
            const int hits = ratchetHitsOf(var);
            const double endQ = slotEnd(posQ, stepQ, x.barLenQ);
            const double hitQ = (endQ - onQ) / hits;
            const double gridHitQ = ratchetGridHitQ(posQ, stepQ, x.barLenQ, hits);
            o.durQ = hitQ;
            o.slideWanted = o.forcedSlide = false;
            out.push(o);
            for (int h = 1; h < hits; ++h)
            {
                Onset t = o;
                t.onQ = onQ + h * hitQ;
                t.gridQ = posQ + h * gridHitQ;
                t.vel = kVelNormal * 0.9f;
                t.ratchetTail = true;
                out.push(t);
            }
        }
        else
        {
            out.push(o);
        }
        if (sv)
        {
            sv->note = note + octShift; sv->fn = playedFn; sv->head = playsHead; sv->accent = sl.accent; sv->slide = false;
            // The chord tone it sounds: the cadence's (scale degree 2 lies
            // above the root at the slot's octave, named the member it is
            // when it is one), or the member the chord gives a chord-tone
            // step. Bass's Octave pulse is neither.
            int oct = sl.octave;
            Tone tone = Tone::None;
            if (cadence)
            {
                tone = cadenceTone(x, var.cadence);
                if (tone == Tone::Fifth) tone = toneOfMember(soundingMember(ch, Fifth, oct));
                else if (tone == Tone::Second) tone = secondTone(x, ch);
            }
            else if (sl.fn == Fn::ChordTone)
            {
                tone = toneOfMember(soundingMember(ch, sl.member, oct));
            }
            // The octave: a chord tone's against the part's register, and
            // the one Lift adds to any step (an embellishment showed none
            // and read as unlifted where it sounded an octave up).
            sv->tone = tone;
            sv->label = tone == Tone::Second ? ToneLabel::Second
                      : tone == Tone::None   ? ToneLabel::None
                      : toneLabelOf(ch, static_cast<int>(tone) - static_cast<int>(Tone::Root));
            sv->octave = (tone == Tone::None ? 0 : oct) + octShift / 12;
        }

        if (!inLast) pBeforeLastBeat = note;
        PP = P; P = note;
    }

    // The run's notes where no step of the bar lies in its last beat, and
    // the line on through those after its last step (P and PP are handed to
    // the next bar from the sorted onsets below).
    if (!runSet) setRun();
    playRunBefore(std::numeric_limits<double>::infinity());
    for (int i = 0; i < sh.fillN; ++i)
    {
        const double q = sh.fillQ[static_cast<size_t>(i)];
        // The run swings with the line: inside the slot of the step it falls
        // in, it divides what follows that step's (shuffled) onset, as the
        // ratchet repeats do. Shuffling it on the 16th grid instead put it on
        // the onset of a coarser odd step that shuffle had moved into this
        // 16th: two notes of the line on one tick. At 1/16 the two coincide.
        const int k = static_cast<int>(std::floor((q + kEps) / stepQ));
        const double slotQ = static_cast<double>(k) * stepQ;
        const double slotOnQ = shuffled(k, stepQ, cfg.shuffle, x.barLenQ);
        const double slotEndQ = slotEnd(slotQ, stepQ, x.barLenQ);
        const double onQ = slotOnQ + (q - slotQ) * (slotEndQ - slotOnQ) / (slotEndQ - slotQ);
        Onset f;
        f.onQ = onQ; f.gridQ = q;
        // Its slot is its 16th, as a step's is its step: in a bar off the 16th
        // grid (n/32) the last one starts a 32nd before the bar end and lasts
        // that 32nd. Uncut it rang on into the bar beyond.
        f.durQ = slotEnd(q, 0.25, x.barLenQ) - q;
        // The run goes up with its beat, as the lifted steps around it
        // (§3.7): led into the head as played without Lift, it ends an
        // octave above an unlifted downbeat and lands on a lifted head.
        // Bass's Lift is the Octave pulse; its run stays in place.
        f.octShift = var.lift && !x.bass ? 12 : 0;
        f.note = runNote[static_cast<size_t>(i)] + f.octShift;
        f.vel = kVelFill;
        f.fn = Fn::Passing;
        // A run note on a step's own grid position is that step's: the
        // motif leaves the step empty (an onset there would have taken the
        // 16th), and the view showed a rest where the run plays (Stab: a hit
        // of the whole chord). Between steps (a grid coarser than 16ths) or
        // past the bar's last step it is no step's, as the ratchet repeats
        // are not.
        if (k < steps && std::abs(q - slotQ) < kEps)
        {
            f.barStep = k;
            if (view)
            {
                StepView& v = view->view[static_cast<size_t>(k)];
                v = StepView {};
                v.note = f.note;
                v.fn = runFn(i);
                v.octave = f.octShift / 12;
            }
        }
        out.push(f);
    }

    insertionSort(out.a.data(), out.n, [](const Onset& a, const Onset& b) { return a.onQ < b.onQ; });
    if (out.n > 0)
    {
        const Onset& l1 = out.a[static_cast<size_t>(out.n - 1)];
        P = l1.note - l1.octShift;
        if (out.n > 1)
        {
            const Onset& l2 = out.a[static_cast<size_t>(out.n - 2)];
            PP = l2.note - l2.octShift;
        }
    }
}

/** The next bar's first onset as that bar plays it, in quarters from this
 *  bar's start (+inf when it plays nothing), and whether it is a step onset
 *  and a head. Collected by the code that renders the next bar, so a step its
 *  Drop removes does not count and a Fill note before its first step does.
 *  Onset times and kinds follow from that bar's motif and variation alone;
 *  the pitches, which also read the bars after it, are not used (in a next
 *  phrase they are read from that phrase's motif again: the phrase after it
 *  is not known here). A line rendered without variation (the Answer) has
 *  none in the next bar either. A line that does not play in the next bar
 *  has no onset there. */
void nextBarOnset(const LineCtx& x, double& onQ, bool& step, bool& head)
{
    if (!playsIn(x, x.bar + 1))
    {
        onQ = std::numeric_limits<double>::infinity();
        step = head = false;
        return;
    }
    LineCtx n = x;
    n.bar = x.bar + 1;
    if (inNextPhrase(x, n.bar))
    {
        n.motif = x.nextPhraseMotif;
        n.heads = x.nextPhraseHeads;
    }
    BarVariation var;
    if (x.var) var = variationForBar(*n.motif, n.heads, *x.cfg, n.bar);
    n.var = x.var ? &var : nullptr;
    int P = -1, PP = -1;
    OnsetList l;
    collectLine(n, P, PP, l, nullptr);
    if (l.n == 0)
    {
        onQ = std::numeric_limits<double>::infinity();
        step = head = false;
        return;
    }
    const Onset& first = l.a[0];
    onQ = x.barLenQ + first.onQ;
    step = first.step >= 0 && !first.ratchetTail;
    head = first.head;
}

/** Durations, slides and glides of a monophonic line. A slide holds its note
 *  and the next onset glides it: a drawn slide (Passing / Approach) only into
 *  a head, a forced one (From Step) into any step onset; never into a fill
 *  note or a ratchet repeat. */
void finishLine(OnsetList& l, const LineCtx& x, bool slideIn, bool allowSlides, bool& endsHeld)
{
    double nbOn; bool nbStep, nbHead;
    nextBarOnset(x, nbOn, nbStep, nbHead);
    endsHeld = false;
    const double gate = std::clamp(static_cast<double>(x.cfg->gate), 0.1, 1.0);
    for (int i = 0; i < l.n; ++i)
    {
        Onset& o = l.a[static_cast<size_t>(i)];
        const bool last = i == l.n - 1;
        const Onset* next = last ? nullptr : &l.a[static_cast<size_t>(i + 1)];
        const double nextOn = last ? nbOn : next->onQ;
        const bool nextIsStep = last ? nbStep : (next->step >= 0 && !next->ratchetTail);
        const bool nextHead = last ? nbHead : next->head;
        if (i == 0 && slideIn) o.glide = true;
        if (allowSlides && o.slideWanted && nextIsStep && (o.forcedSlide || nextHead))
        {
            o.held = true;
            if (last) endsHeld = true;
            else      l.a[static_cast<size_t>(i + 1)].glide = true;
        }
        o.gateOffQ = o.onQ + std::max(1.0e-3, gate * o.durQ);
        o.offQ = o.onQ + std::max(1.0e-3, std::min(gate * o.durQ, nextOn - o.onQ));
    }
}

void pushEvent(BarRender& out, const Event& e)
{
    if (out.count < kMaxEvents) out.events[static_cast<size_t>(out.count++)] = e;
}

void emitLine(BarRender& out, const OnsetList& l, int strand, Line line, int transpose, float velScale)
{
    for (int i = 0; i < l.n; ++i)
    {
        const Onset& o = l.a[static_cast<size_t>(i)];
        Event e;
        e.onQ = o.onQ; e.offQ = o.offQ; e.gateOffQ = o.gateOffQ;
        e.note = clampNote(o.note + transpose);
        e.vel = o.vel * velScale;
        e.strand = strand; e.line = line; e.glide = o.glide; e.held = o.held;
        pushEvent(out, e);
    }
}

/** One event per voice and onset. `oneStrand`: every voice on `strand` (Stab's
 *  chord is the main line, strand −1, so the voice manager treats the whole
 *  chord alike — pan, stereo, pedals); otherwise voice v on `strand` + v.
 *  Every chord takes the main line's lengths (Line::Main). */
void emitChords(BarRender& out, const OnsetList& l, const int* voicing, int nv,
                int strand, bool oneStrand, int shift, int transpose, float velScale)
{
    for (int i = 0; i < l.n; ++i)
    {
        const Onset& o = l.a[static_cast<size_t>(i)];
        for (int v = 0; v < nv; ++v)
        {
            Event e;
            e.onQ = o.onQ; e.offQ = o.offQ; e.gateOffQ = o.gateOffQ;
            e.note = clampNote(voicing[v] + shift + o.octShift + transpose);
            e.vel = o.vel * velScale;
            e.strand = oneStrand ? strand : strand + v;
            pushEvent(out, e);
        }
    }
}
} // namespace

namespace
{
/** Chord + is a wide voicing; every other one is close, Stab's always. */
auto voicerOf(const Config& cfg)
{
    return cfg.layer == Layer::ChordPlus && cfg.part != Part::Stab ? &voiceChordWide : &voiceChord;
}
} // namespace

int voicingForBar(const Config& cfg, int bar, int anchor, int* out)
{
    const Progression p(cfg);
    const auto voice = voicerOf(cfg);
    if (p.tonicOnly())
    {
        return voice(tonicChord(cfg), anchor, nullptr, 0, out);
    }
    const int n = p.period();
    const int idx = floorMod(floorDiv(bar, p.gridBars()), n);
    int prev[kMaxVoices];
    int nv = voice(p.chord(0), anchor, nullptr, 0, prev);
    auto lead = [&](int at)
    {
        if (!p.begins(at)) return;   // the chord goes on
        int cur[kMaxVoices];
        nv = voice(p.chord(at), anchor, prev, nv, cur);
        std::copy(cur, cur + nv, prev);
    };
    // One full lap, then on to idx in the second: the voicing at idx is then
    // independent of where playback started. A wide loop laps on until a lap
    // starts as the one before did, so that its first chord follows from its
    // last: within six, but for one loop in 60 that takes two or three laps to
    // come round. The close ones settle in one but for a few, which play as
    // they always have; with B slots, which no old patch has, they lap on too.
    const int laps = voice == &voiceChordWide || p.hasB() ? 6 : 1;
    for (int lap = 0; lap < laps; ++lap)
    {
        int start[kMaxVoices];
        const int ns = nv;
        std::copy(prev, prev + nv, start);
        for (int k = 1; k <= n; ++k) lead(k);
        if (ns == nv && std::equal(prev, prev + nv, start)) break;
    }
    for (int k = 1; k <= idx; ++k) lead(k);
    std::copy(prev, prev + nv, out);
    return nv;
}

void renderBar(const RenderInput& in, BarRender& out)
{
    out.count = 0;
    const Config& cfg = *in.cfg;
    const Motif& m = *in.motif;
    out.view.fill(StepView {});
    out.viewSteps = barStepsFor(m.stepsPerBar, in.barLenQ);
    out.endsHeld = false;

    LineCtx x;
    x.cfg = &cfg; x.motif = &m; x.nextPhraseMotif = in.nextPhraseMotif ? in.nextPhraseMotif : in.motif;
    computeHeads(m, x.heads);
    computeHeads(*x.nextPhraseMotif, x.nextPhraseHeads);
    x.bar = in.bar; x.barLenQ = in.barLenQ;
    x.keys = in.keys; x.keysChord = in.keysChord;
    x.tonic = tonicNote(partAnchor(m.part), cfg.scaleRoot);
    x.center = x.tonic + 6;
    x.mask = scaleMask(cfg.scaleType, cfg.scaleRoot);
    x.lead = m.part == Part::Lead;
    x.bass = m.part == Part::Bass;
    const BarVariation var = variationForBar(m, x.heads, cfg, in.bar);
    x.var = &var;
    out.chord = chordAt(x, in.bar);

    const int octaveShift = m.part == Part::Bass ? 12 : -12;
    int P = in.prevNote, PP = in.prevPrevNote;

    OnsetList line;
    collectLine(x, P, PP, line, &out);
    bool endsHeld = false;
    finishLine(line, x, in.slideIn, m.part != Part::Stab, endsHeld);
    for (int i = 0; i < line.n; ++i)
    {
        const Onset& o = line.a[static_cast<size_t>(i)];
        if (o.barStep >= 0 && !o.ratchetTail && o.held)
            out.view[static_cast<size_t>(o.barStep)].slide = true;
    }

    int voicing[kMaxVoices];
    int nv = 0;
    if (m.part == Part::Stab)
    {
        nv = in.keys ? voicerOf(cfg)(in.keysChord, partAnchor(Part::Stab), in.prevVoicing, in.prevVoicingCount, voicing)
                     : voicingForBar(cfg, in.bar, partAnchor(Part::Stab), voicing);
        for (int i = 0; i < line.n; ++i) line.a[static_cast<size_t>(i)].note = voicing[0];
        emitChords(out, line, voicing, nv, -1, true, 0, cfg.transpose, 1.0f);
        if (cfg.layer == Layer::Octave)
            emitChords(out, line, voicing, nv, 5, false, octaveShift, cfg.transpose, kLayerVel);
        // The view shows the chord's lowest voice, lifted with its step, and
        // names the step a hit of the whole chord.
        for (int i = 0; i < line.n; ++i)
        {
            const Onset& o = line.a[static_cast<size_t>(i)];
            if (o.barStep >= 0 && !o.ratchetTail)
            {
                StepView& v = out.view[static_cast<size_t>(o.barStep)];
                v.note = voicing[0] + o.octShift;
                v.tone = Tone::Chord;
                v.label = ToneLabel::None;
                v.octave = o.octShift / 12;
            }
        }
    }
    else
    {
        emitLine(out, line, -1, Line::Main, cfg.transpose, 1.0f);
        if (cfg.layer == Layer::Octave)
        {
            OnsetList dbl = line;
            for (int i = 0; i < dbl.n; ++i) dbl.a[static_cast<size_t>(i)].note += octaveShift;
            emitLine(out, dbl, 5, Line::Main, cfg.transpose, kLayerVel);
        }
        else if (cfg.layer == Layer::Chord || cfg.layer == Layer::ChordPlus)
        {
            const int anchor = m.part == Part::Lead ? 48 : 60;
            nv = in.keys ? voicerOf(cfg)(in.keysChord, anchor, in.prevVoicing, in.prevVoicingCount, voicing)
                         : voicingForBar(cfg, in.bar, anchor, voicing);
            OnsetList hits;
            for (int i = 0; i < line.n; ++i)
            {
                Onset o = line.a[static_cast<size_t>(i)];
                if (!o.head || o.ratchetTail) continue;
                o.glide = o.held = false;   // offQ already holds the gated length
                hits.push(o);
            }
            emitChords(out, hits, voicing, nv, 5, false, 0, cfg.transpose, kLayerVel);
        }
        else if (cfg.layer == Layer::Answer && in.answer && isBUnit(cfg, in.bar))
        {
            LineCtx a = x;
            // The next phrase's answer is this one: an answer is drawn from
            // the motif's rhythm and seed, which Evolve does not change.
            a.motif = in.answer; a.nextPhraseMotif = in.answer;
            computeHeads(*in.answer, a.heads);
            a.nextPhraseHeads = a.heads;
            a.tonic = tonicNote(partAnchor(m.part) + octaveShift, cfg.scaleRoot);
            a.center = a.tonic + 6;
            a.var = nullptr;
            a.bUnitsOnly = true;
            int aP = chordRootNote(out.chord, a.tonic), aPP = aP;
            OnsetList al;
            collectLine(a, aP, aPP, al, nullptr);
            bool aHeld = false;
            finishLine(al, a, false, false, aHeld);
            emitLine(out, al, 5, Line::Answer, cfg.transpose, kLayerVel);
        }
    }

    // The scheduler walks the events in time order: line and layer interleave.
    insertionSort(out.events.data(), out.count, [](const Event& a, const Event& b) { return a.onQ < b.onQ; });

    out.lastNote = P;
    out.prevNote = PP;
    out.endsHeld = endsHeld;
    for (int v = 0; v < nv; ++v) out.lastVoicing[static_cast<size_t>(v)] = voicing[v];
    out.lastVoicingCount = nv;
}

void entryNotes(const Config& cfg, const Motif& motif, const Motif& nextPhraseMotif,
                int bar, double barLenQ, const Chord* keysChord, BarRender& scratch, int& p, int& pp)
{
    RenderInput in;
    in.cfg = &cfg;
    in.motif = &motif;
    in.nextPhraseMotif = &nextPhraseMotif;
    in.bar = bar - 1;
    in.barLenQ = barLenQ;
    in.keys = keysChord != nullptr;
    if (keysChord) in.keysChord = *keysChord;
    const Chord ch = keysChord ? *keysChord : chordForBar(cfg, bar - 1);
    in.prevNote = in.prevPrevNote = chordRootNote(ch, tonicNote(partAnchor(motif.part), cfg.scaleRoot));
    Config c = cfg;
    c.layer = Layer::Off;   // only the main line's last notes matter
    in.cfg = &c;
    renderBar(in, scratch);
    p = scratch.lastNote;
    pp = scratch.prevNote;
}

// ─── Step → Phrase ─────────────────────────────────────────────────────────

Motif motifFromSteps(const StepInput* steps, int count, const Config& cfg,
                     std::uint32_t seed, int origin)
{
    Motif m;
    m.part = cfg.part;
    m.seed = seed;
    m.origin = origin;
    m.stepsPerBar = std::clamp(cfg.stepsPerBar, 1, kMaxBarSteps);
    m.len = count > m.stepsPerBar ? 2 : 1;
    m.rotation = 0;
    const int L = m.numSteps();
    int pulses = 0;
    for (int s = 0; s < L; ++s)
    {
        auto& sl = m.slots[static_cast<size_t>(s)];
        sl = Slot {};
        if (s < count && steps[s].enabled)
        {
            sl.fn = Fn::ChordTone;
            sl.accent = steps[s].velocity > 0.85f;
            sl.slide = steps[s].slide;
            ++pulses;
        }
    }
    m.pulses = pulses;
    if (pulses == 0) return m;

    std::array<bool, kMaxMotifSteps> heads {};
    computeHeads(m, heads);
    const Chord ch = chordForBar(cfg, 0);
    const int tonic = tonicNote(partAnchor(m.part), cfg.scaleRoot);
    const std::uint16_t mask = scaleMask(cfg.scaleType, cfg.scaleRoot);

    auto nearestMember = [&](int note, Slot& sl) {
        int best = 1 << 20;
        for (int mem = 0; mem < kMaxVoices; ++mem)
        {
            if (ch.iv[static_cast<size_t>(mem)] < 0) continue;
            if (m.part == Part::Bass && !headMemberAllowed(m.part, static_cast<std::uint8_t>(mem))) continue;
            for (int oct = -1; oct <= 1; ++oct)
            {
                const int cand = chordToneNote(ch, mem, oct, tonic);
                const int cost = (floorMod(cand - note, 12) != 0 ? 100 : 0) + std::abs(cand - note);
                if (cost < best)
                {
                    best = cost;
                    sl.member = static_cast<std::uint8_t>(mem);
                    sl.octave = static_cast<std::int8_t>(oct);
                }
            }
        }
        return best;
    };

    auto noteAt = [&](int s) { return steps[s].note; };
    for (int s = 0; s < L; ++s)
    {
        auto& sl = m.slots[static_cast<size_t>(s)];
        if (sl.fn == Fn::Rest) continue;
        const int n = noteAt(s);
        if (heads[static_cast<size_t>(s)] || m.part == Part::Stab) { nearestMember(n, sl); continue; }

        int ps = s;
        for (int d = 1; d <= L; ++d) { const int k = floorMod(s - d, L); if (m.slots[static_cast<size_t>(k)].fn != Fn::Rest) { ps = k; break; } }
        const int nh = nextHead(heads, L, s);
        const int P = noteAt(ps);
        const int T = nh >= 0 ? noteAt(nh) : P;
        const int np = nextPulse(m, s);
        const bool intoHead = np >= 0 && heads[static_cast<size_t>(np)];

        Fn fn = Fn::Rest;
        if (n == P)                                         fn = Fn::Repeat;
        else if (std::abs(n - P) == 12)                     fn = Fn::Octave;
        else if (T != P && ((T > P && n > P && n < T) || (T < P && n < P && n > T))
                 && n == scaleStep(P, T > P ? 1 : -1, mask)) fn = Fn::Passing;
        else if (intoHead && n == scaleStep(T, -1, mask))   fn = Fn::ApproachUp;
        else if (intoHead && n == scaleStep(T, 1, mask))    fn = Fn::ApproachDown;
        else if (intoHead && n == T - 1)                    fn = Fn::ApproachChromatic;
        else if (n == scaleStep(P, 1, mask))                fn = Fn::NeighbourUp;
        else if (n == scaleStep(P, -1, mask))               fn = Fn::NeighbourDown;

        if (fn == Fn::Rest)
        {
            // Nothing explains it as an embellishment: a chord tone if it is
            // one, otherwise the embellishment that lands nearest.
            Slot ct = sl;
            if (nearestMember(n, ct) < 100) { sl.fn = Fn::ChordTone; sl.member = ct.member; sl.octave = ct.octave; continue; }
            const Fn cands[] = { Fn::NeighbourUp, Fn::NeighbourDown, Fn::Passing, Fn::Repeat };
            int bestD = 1 << 20;
            for (Fn c : cands)
            {
                int r = c == Fn::NeighbourUp ? scaleStep(P, 1, mask)
                      : c == Fn::NeighbourDown ? scaleStep(P, -1, mask)
                      : c == Fn::Passing ? scaleStep(P, T >= P ? 1 : -1, mask) : P;
                if (std::abs(r - n) < bestD) { bestD = std::abs(r - n); fn = c; }
            }
        }
        sl.fn = fn;
    }
    return m;
}

} // namespace PhraseModel
