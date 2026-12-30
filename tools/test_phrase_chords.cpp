// The Phrase sequencer's chords: what Ext stacks, how a chord is voiced close
// (Stab, the Chord layer) and wide (Chord +).
// docs/PHRASE_SEQ_CONCEPT.md §3.3, §3.5, §3.10.
//
//   A. Ext, all 64 sets of its tones, every scale, degree and key, against the
//      scale's own degree table: the root and what is on, nothing else; a
//      seven-note scale's step of each number, another one's interval in each
//      number's band, and what it has not left out.
//   B. Names written out, scale by scale.
//   C. Close voicings: R 3 5 6 7 within an octave, the lowest note within a
//      tritone of the anchor, a 9 and an 11 above them, a ninth or more above
//      the nearest root; every tone once.
//   D. Wide voicings (Chord +): the lowest note within the octave below the
//      anchor, under a 9 or 11 a third more; no 9 or 11: the drop 2 (up to
//      three tones) or drop 2 and 4 (four, five) of a close inversion, checked
//      by undoing the drops; with one: the root lowest, a fourth or more below
//      the others, and those a drop 2 (up to four) or drop 2 and 4 (more) of a
//      close inversion. The outer voices no further apart than kMaxWideSpan
//      and, from three tones up or with a 9 or 11, not less than an octave;
//      two neighbours a semitone apart only under a 9 or 11 whose every
//      inversion has some, or in five tones. Every tone once.
//   E. Voice-leading: with 3 to 7 no other inversion moves less; with a 9 or 11
//      the bass mostly takes the step to a root a step away; a loop's voicing at a
//      bar is the same however far playback has run.
//   F. Stab as rendered: a chord itself, close; Chord and Chord + do nothing.
//   G. Bass, Riff and Lead: Chord + is their Chord layer, hit for hit, in the
//      wide voicing, and leaves their line alone.
//   H. What a chord's function leaves of Ext: written out for the major key,
//      the minor keys and the modes, and for progressions; for every scale,
//      loop and Ext, only a 6, 9 or 11 goes, and with none of them on every
//      chord is the scale's. Chromatic is left alone.
//   I. The B parts' own chords: which bar plays which slot, written out; every slot
//      is heard, in its letter's parts; functions and voice-leading go across
//      the seams.
//
// Build: clang++ -std=c++17 -O1 -Isrc tools/test_phrase_chords.cpp \
//          src/sequencer/PhraseModel.cpp -o /tmp/test_phrase_chords
// Exits non-zero on failure.
#include "sequencer/PhraseModel.h"
#include "sequencer/ScaleQuantizer.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace PhraseModel;

namespace
{
int failures = 0;

void check(bool ok, const std::string& what)
{
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (! ok) ++failures;
}

/** Counts what is off and keeps the first few. */
struct Off
{
    int n = 0;
    std::string why;
    void operator()(const std::string& w) { if (n++ < 4) why += " | " + w; }
    std::string text() const { return " (" + std::to_string(n) + " off)" + why; }
};

int mod(int a, int b) { return ((a % b) + b) % b; }

constexpr int kSets = static_cast<int>(Ext::All) + 1;
constexpr Ext kExt6 = Ext::Triad | Ext::T6, kExt7 = Ext::Triad | Ext::T7, kExt9 = kExt7 | Ext::T9, kExt11 = kExt9 | Ext::T11;

std::string extName(Ext e)
{
    static const char* const kTone[] = { "3", "5", "6", "7", "9", "11" };
    std::string t;
    for (int i = 0; i < 6; ++i) if ((static_cast<int>(e) >> i) & 1) t += std::string(t.empty() ? "" : " ") + kTone[i];
    return t.empty() ? "none" : t;
}

std::string text(const std::vector<int>& v)
{
    std::string t;
    for (int n : v) t += (t.empty() ? "" : " ") + std::to_string(n);
    return "[" + t + "]";
}

std::set<int> pitchClasses(const std::vector<int>& notes, int rootPc)
{
    std::set<int> s;
    for (int n : notes) s.insert(mod(n - rootPc, 12));
    return s;
}

long movement(const std::vector<int>& a, const std::vector<int>& b)
{
    long c = 0;
    auto one = [&](const std::vector<int>& x, const std::vector<int>& y) {
        for (int n : x)
        {
            int d = 1000;
            for (int m : y) d = std::min(d, std::abs(n - m));
            c += d;
        }
    };
    one(a, b); one(b, a);
    return c;
}

bool ascending(const std::vector<int>& v)
{
    for (size_t i = 1; i < v.size(); ++i) if (v[i] <= v[i - 1]) return false;
    return ! v.empty();
}

/** Whether `v`, ascending, is a close-position inversion with the voices at
 *  `drops` (counted from the top of the close position, 1 = top) an octave
 *  down: raising the right ones closes it to within an octave. */
bool isDrop(const std::vector<int>& v, const std::vector<int>& drops)
{
    const int n = static_cast<int>(v.size());
    for (int bits = 0; bits < (1 << n); ++bits)
    {
        std::vector<int> up;
        std::vector<int> raised;
        for (int i = 0; i < n; ++i)
        {
            const bool lift = (bits >> i) & 1;
            up.push_back(v[static_cast<size_t>(i)] + (lift ? 12 : 0));
            if (lift) raised.push_back(up.back());
        }
        if (raised.size() != drops.size()) continue;
        std::sort(up.begin(), up.end());
        if (up.back() - up.front() >= 12) continue;
        bool same = true;
        for (int d : drops)
            same = same && std::find(raised.begin(), raised.end(), up[static_cast<size_t>(n - d)]) != raised.end();
        if (same) return true;
    }
    return false;
}

/** Whether every inversion the wide voicing chooses from has two neighbours a
 *  semitone apart. */
bool secondsForced(const Chord& c)
{
    const bool tension = c.iv[Ninth] >= 0 || c.iv[Eleventh] >= 0;
    std::set<int> pcs;
    for (int iv : c.iv) if (iv > 0 || (iv == 0 && ! tension)) pcs.insert(iv);
    const std::vector<int> iv(pcs.begin(), pcs.end());
    const int n = static_cast<int>(iv.size());
    for (int inv = 0; inv < n; ++inv)
    {
        std::vector<int> v;
        for (int k = 0; k < n; ++k) v.push_back(iv[static_cast<size_t>((inv + k) % n)] + (inv + k >= n ? 12 : 0));
        if (n >= 2) v[static_cast<size_t>(n - 2)] -= 12;
        if (n >= (tension ? 5 : 4)) v[static_cast<size_t>(n - 4)] -= 12;
        std::sort(v.begin(), v.end());
        bool any = false;
        for (int k = 1; k < n; ++k) any = any || v[static_cast<size_t>(k)] - v[static_cast<size_t>(k - 1)] == 1;
        if (! any) return false;
    }
    return true;
}

std::vector<int> voiced(int (*f)(const Chord&, int, const int*, int, int*), const Chord& c, const std::vector<int>& prev)
{
    int out[kMaxVoices];
    const int n = f(c, 60, prev.empty() ? nullptr : prev.data(), static_cast<int>(prev.size()), out);
    return std::vector<int>(out, out + n);
}

struct Case { Chord c; std::string name; };

std::vector<Case> everyChord()
{
    std::vector<Case> all;
    for (int sc = 0; sc < ScaleQuantizer::COUNT; ++sc)
        for (int d = 0; d < std::max(1, degreeCount(sc)); ++d)
            for (int root = 0; root < 12; ++root)
                for (int e = 0; e < kSets; ++e)
                {
                    const Chord c = chordForDegree(d, sc, root, static_cast<Ext>(e));
                    all.push_back({ c, chordNameText(c) + " (scale " + std::to_string(sc) + " degree " + std::to_string(d + 1) + " Ext "
                                           + extName(static_cast<Ext>(e)) + ")" });
                }
    return all;
}
} // namespace

int main()
{
    std::printf("== A. Ext's tones\n");
    {
        Off off;
        int seen = 0, sevenNote = 0;
        for (int sc = 0; sc < ScaleQuantizer::COUNT; ++sc)
        {
            if (! chordsAvailable(sc)) continue;
            const int n = degreeCount(sc);
            const int* deg = ScaleQuantizer::kScaleDegrees[sc];
            for (int d = 0; d < n; ++d)
                for (int root = 0; root < 12; ++root)
                    for (int set = 0; set < kSets; ++set)
                    {
                        const Ext e = static_cast<Ext>(set);
                        const Chord c = chordForDegree(d, sc, root, e);
                        ++seen;
                        auto step = [&](int k) { return mod(deg[(d + k) % n] - deg[d], 12); };
                        auto band = [&](std::initializer_list<int> ivs, int taken = -1) {
                            for (int iv : ivs)
                                for (int k = 1; k < n; ++k) if (step(k) == iv && iv != taken) return iv;
                            return -1;
                        };
                        // 3 5 6 7 9 11 are the bits 1 2 4 8 16 32.
                        auto on = [set](int bit, int iv) { return (set & bit) != 0 ? iv : -1; };
                        std::vector<int> want;   // R 3 5 7 9 11 6
                        if (n == 7)
                        {
                            ++sevenNote;
                            want = { 0, on(1, step(2)), on(2, step(4)), on(8, step(6)), on(16, step(1)), on(32, step(3)), on(4, step(5)) };
                        }
                        else
                        {
                            const int fifth = band({ 7, 6, 8 });
                            want = { 0, on(1, band({ 3, 4 })), on(2, fifth), on(8, band({ 10, 11 })), on(16, band({ 2, 1 })),
                                     on(32, band({ 5, 6 }, fifth)), on(4, band({ 9, 8 }, fifth)) };
                        }
                        if (std::vector<int>(c.iv.begin(), c.iv.end()) != want || c.rootPc != mod(root + deg[d], 12))
                            off("scale " + std::to_string(sc) + " degree " + std::to_string(d + 1) + " Ext "
                                + extName(e) + ": " + text({ c.iv.begin(), c.iv.end() }) + ", want " + text(want));
                    }
        }
        check(off.n == 0 && seen > 50000 && sevenNote > 30000, std::to_string(seen) + " chords, " + std::to_string(sevenNote)
                                                                 + " of seven-note scales: each Ext's tones are the scale's" + off.text());
    }

    std::printf("== B. Names\n");
    {
        const std::string fl = "\xe2\x99\xad", sh = "\xe2\x99\xaf", dg = "\xc2\xb0", hd = "\xc3\xb8";
        auto row = [](int sc, int root, Ext e) {
            std::string t;
            for (int d = 0; d < degreeCount(sc); ++d) t += (d ? " " : "") + chordNameText(chordForDegree(d, sc, root, e));
            return t;
        };
        auto expect = [&](int sc, int root, Ext e, const std::string& want) {
            const std::string got = row(sc, root, e);
            check(got == want, "Ext " + extName(e) + ": " + got + (got == want ? "" : " (want " + want + ")"));
        };
        const int Maj = ScaleQuantizer::Major, Min = ScaleQuantizer::Minor;
        expect(Maj, 0, Ext::Triad, "C Dm Em F G Am B" + dg);
        expect(Maj, 0, Ext::T5,  "C5 D5 E5 F5 G5 A5 B(" + fl + "5)no3");
        expect(Maj, 0, kExt6,   "C6 Dm6 Em(" + fl + "6) F6 G6 Am(" + fl + "6) B" + dg + "(" + fl + "6)");
        expect(Maj, 0, kExt7, "Cmaj7 Dm7 Em7 Fmaj7 G7 Am7 B" + hd + "7");
        expect(Maj, 0, kExt9,  "Cmaj9 Dm9 Em7(" + fl + "9) Fmaj9 G9 Am9 B" + hd + "7(" + fl + "9)");
        expect(Maj, 0, kExt11, "Cmaj11 Dm11 Em7(" + fl + "9)add11 Fmaj9(" + sh + "11) G11 Am11 B" + hd + "7(" + fl + "9)add11");
        expect(Maj, 0, Ext::None,  "Cno3,5 Dno3,5 Eno3,5 Fno3,5 Gno3,5 Ano3,5 Bno3,5");
        expect(Maj, 0, kExt6 | Ext::T9, "C6add9 Dm6add9 Em(" + fl + "6)add" + fl + "9 F6add9 G6add9 Am(" + fl + "6)add9 B" + dg + "(" + fl + "6)add" + fl + "9");
        expect(Maj, 0, kExt9 | Ext::T6, "Cmaj13 Dm13 Em7(" + fl + "9" + fl + "13) Fmaj13 G13 Am9(" + fl + "13) B" + hd + "7(" + fl + "9" + fl + "13)");
        expect(Maj, 0, Ext::T3 | Ext::T7, "Cmaj7no5 Dm7no5 Em7no5 Fmaj7no5 G7no5 Am7no5 Bm7no5");
        expect(Maj, 0, Ext::All, "Cmaj11add13 Dm11add13 Em7(" + fl + "9" + fl + "13)add11 Fmaj9(" + sh + "11)add13 G11add13 Am11(" + fl + "13) B" + hd + "7(" + fl + "9" + fl + "13)add11");
        expect(Min, 9, kExt9,  "Am9 B" + hd + "7(" + fl + "9) Cmaj9 Dm9 Em7(" + fl + "9) Fmaj9 G9");
        expect(ScaleQuantizer::HarmonicMinor, 9, kExt9,
               "Am(maj9) B" + hd + "7(" + fl + "9) C+(maj9) Dm9 E7(" + fl + "9) Fmaj7(" + sh + "9) G#" + dg + "7add" + fl + "9");
        expect(ScaleQuantizer::MinorPentatonic, 9, kExt11, "Am7add11 Cadd9 D11no3 Em7(" + sh + "5)add11 Gadd9,11no3");
    }

    const std::vector<Case> all = everyChord();
    std::mt19937 rng(5);
    auto U = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
    auto prevFor = [&](int (*f)(const Chord&, int, const int*, int, int*)) {
        return U(0, 4) == 0 ? std::vector<int>{} : voiced(f, all[static_cast<size_t>(U(0, static_cast<int>(all.size()) - 1))].c, {});
    };

    std::printf("== C. Close voicings\n");
    {
        Off shape, tones, above;
        int tensions = 0, most = 0;
        for (const auto& [c, name] : all)
        {
            const auto v = voiced(voiceChord, c, prevFor(voiceChord));
            most = std::max(most, static_cast<int>(v.size()));
            std::set<int> core, want;
            for (int m : { static_cast<int>(Root), static_cast<int>(Third), static_cast<int>(Fifth), static_cast<int>(Sixth), static_cast<int>(Seventh) })
                if (c.iv[static_cast<size_t>(m)] >= 0) core.insert(c.iv[static_cast<size_t>(m)]);
            want = core;
            for (int m : { static_cast<int>(Ninth), static_cast<int>(Eleventh) })
                if (c.iv[static_cast<size_t>(m)] >= 0) want.insert(c.iv[static_cast<size_t>(m)]);
            if (pitchClasses(v, c.rootPc) != want || v.size() != want.size()) tones(name + " " + text(v));
            if (! ascending(v) || v.front() < 54 || v.front() > 66
                || v[core.size() - 1] - v.front() >= 12) shape(name + " " + text(v));
            if (want.size() == core.size()) continue;
            ++tensions;
            for (size_t i = core.size(); i < v.size(); ++i)
            {
                int root = -1;
                for (int n : v) if (n < v[i] && mod(n - c.rootPc, 12) == 0) root = n;
                if (root < 0 || v[i] - root < 13) above(name + " " + text(v));
            }
        }
        check(tones.n == 0, std::to_string(all.size()) + " chords: every tone once" + tones.text());
        check(shape.n == 0 && most == 7, "R 3 5 6 7 within an octave, the lowest note within a tritone of the anchor, up to " + std::to_string(most) + " voices" + shape.text());
        check(above.n == 0 && tensions > 1000, std::to_string(tensions) + " chords with a 9 or 11: it lies a ninth or more above the root" + above.text());
    }

    std::printf("== D. Wide voicings\n");
    {
        Off range, tones, drop, wider, lead;
        int rootBelow = 0, fours = 0, small = 0, widest = 0, least = 99, seconds = 0;
        for (const auto& [c, name] : all)
        {
            const auto prev = prevFor(voiceChordWide);
            const auto v = voiced(voiceChordWide, c, prev);
            const int span = v.back() - v.front();
            const bool tension = c.iv[Ninth] >= 0 || c.iv[Eleventh] >= 0;
            std::set<int> want;
            for (int iv : c.iv) if (iv >= 0) want.insert(iv);
            if (pitchClasses(v, c.rootPc) != want || v.size() != want.size()) tones(name + " " + text(v) + " want " + text({ want.begin(), want.end() }));
            if (! ascending(v) || v.front() < (tension ? 45 : 48) || v.front() > 60 || span > kMaxWideSpan) range(name + " " + text(v));
            if (v.size() >= 2) { widest = std::max(widest, span); least = std::min(least, span); }
            for (size_t i = 1; i < v.size(); ++i)
            {
                if (v[i] - v[i - 1] == 1) { ++seconds; if (! secondsForced(c)) range(name + " " + text(v)); }
            }
            if (tension)
            {
                ++rootBelow;
                const std::vector<int> upper(v.begin() + 1, v.end());
                if (mod(v[0] - c.rootPc, 12) != 0 || v[1] - v[0] < 5 || (upper.size() >= 2 && ! isDrop(upper, upper.size() >= 5 ? std::vector<int> { 2, 4 } : std::vector<int> { 2 }))) drop(name + " " + text(v));
            }
            else if (v.size() >= 4) { ++fours; if (! isDrop(v, { 2, 4 })) drop(name + " " + text(v)); }
            else if (v.size() >= 2) { ++small; if (! isDrop(v, { 2 })) drop(name + " " + text(v)); }
            if (span < 12 && (v.size() >= 3 || tension)) wider(name + " " + text(v));

            // With no chord before: the root lowest.
            const auto first = voiced(voiceChordWide, c, {});
            if (mod(first[0] - c.rootPc, 12) != 0) lead(name + " " + text(first));
        }
        check(tones.n == 0, "every tone once" + tones.text());
        check(range.n == 0, "the lowest note in 48..60, under a 9 or 11 in 45..60, the span at most " + std::to_string(kMaxWideSpan) + ": " + std::to_string(least) + ".."
                                + std::to_string(widest) + " semitones, neighbours a semitone apart only where every inversion has some ("
                                + std::to_string(seconds) + ")" + range.text());
        check(drop.n == 0 && rootBelow > 1000 && fours > 1000 && small > 1000,
              std::to_string(small) + " drop 2, " + std::to_string(fours) + " drop 2 and 4, " + std::to_string(rootBelow)
                  + " root below a drop 2" + drop.text());
        check(wider.n == 0, "each of three tones or more, or with a 9 or 11, spans an octave or more" + wider.text());
        check(lead.n == 0, "with no chord before it, the root is lowest" + lead.text());
        for (const auto& [what, c] : { std::pair<const char*, Chord>{ "Am", chordForDegree(0, ScaleQuantizer::Minor, 9, Ext::Triad) },
                                       { "Am7", chordForDegree(0, ScaleQuantizer::Minor, 9, kExt7) },
                                       { "Am9", chordForDegree(0, ScaleQuantizer::Minor, 9, kExt9) },
                                       { "G11", chordForDegree(4, ScaleQuantizer::Major, 0, kExt11) },
                                       { "Fmaj9(#11)", chordForDegree(3, ScaleQuantizer::Major, 0, kExt11) } })
            std::printf("        %-11s close %-22s wide %s\n", what, text(voiced(voiceChord, c, {})).c_str(), text(voiced(voiceChordWide, c, {})).c_str());
    }

    std::printf("== E. Voice-leading\n");
    {
        // Every loop of four chords in turn: the wide voicing moves no more
        // than any other the same function gives for that chord (its choice
        // from other chords before it), all of them valid.
        Off off, stable;
        int seen = 0;
        double moved = 0.0, fixedMoved = 0.0;
        for (int t = 0; t < 3000; ++t)
        {
            const size_t i = static_cast<size_t>(U(0, static_cast<int>(all.size()) - 1)), j = static_cast<size_t>(U(0, static_cast<int>(all.size()) - 1));
            // Under a 9 or 11 the bass counts twice and semitone neighbours
            // are shunned: measured below.
            if (all[j].c.iv[Ninth] >= 0 || all[j].c.iv[Eleventh] >= 0) continue;
            const auto a = voiced(voiceChordWide, all[i].c, {});
            const auto b = voiced(voiceChordWide, all[j].c, a);
            for (int k = 0; k < 12; ++k)
            {
                const auto other = voiced(voiceChordWide, all[j].c, voiced(voiceChordWide, all[static_cast<size_t>(U(0, static_cast<int>(all.size()) - 1))].c, {}));
                if (movement(a, other) < movement(a, b)) off(all[i].name + " " + text(a) + " to " + all[j].name + " " + text(b) + ", less to " + text(other));
            }
            ++seen;
            moved += static_cast<double>(movement(a, b));
            fixedMoved += static_cast<double>(movement(a, voiced(voiceChordWide, all[j].c, {})));
        }
        check(off.n == 0 && moved < fixedMoved, std::to_string(seen) + " changes take the inversion that moves least, on average "
                                                    + std::to_string(moved / seen).substr(0, 5) + " against "
                                                    + std::to_string(fixedMoved / seen).substr(0, 5) + " from root position to root position" + off.text());
        // Walks through a key's 9 and 11 chords.
        int steps = 0, turns = 0;
        Off drift;
        for (int t = 0; t < 2000; ++t)
        {
            const int type = std::array { ScaleQuantizer::Major, ScaleQuantizer::Minor, ScaleQuantizer::Dorian }[static_cast<size_t>(t % 3)];
            const Ext ext = t % 4 == 0 ? Ext::All : t % 2 ? kExt9 : kExt11;
            const int key = U(0, 11);
            int d = U(0, 6);
            auto v = voiced(voiceChordWide, chordForDegree(d, type, key, ext), {});
            for (int bar = 0; bar < 40; ++bar)
            {
                const int by = U(0, 6);
                d = (d + by) % 7;
                const auto w = voiced(voiceChordWide, chordForDegree(d, type, key, ext), v);
                if (by == 1 || by == 6) { ++steps; turns += std::abs(w[0] - v[0]) > 2; }
                if (w.front() < 45 || w.front() > 60 || w.back() > 93) drift("bar " + std::to_string(bar) + " " + text(w));
                v = w;
            }
        }
        check(steps > 5000 && turns * 12 < steps, "to a root a step away the bass goes that step, but for " + std::to_string(turns) + " of " + std::to_string(steps));
        check(drift.n == 0, "over 40 changes the chords stay in their register" + drift.text());
        for (int t = 0; t < 600; ++t)
        {
            Config c;
            c.part = static_cast<Part>(t % 4);
            c.layer = t % 8 < 4 ? Layer::ChordPlus : Layer::Off;
            c.harm = Harm::Chords;
            c.ext = static_cast<Ext>(U(0, kSets - 1));
            c.scaleType = U(1, ScaleQuantizer::COUNT - 1);
            c.scaleRoot = U(0, 11);
            c.chordDegrees = { U(1, 5), U(0, 5), U(0, 5), U(0, 5) };
            std::array<int, 4> deg {};
            const int n = activeChordSlots(c, deg);
            if (n == 0) continue;
            for (int bar = 0; bar < n; ++bar)
            {
                int x[kMaxVoices], y[kMaxVoices];
                const int nx = voicingForBar(c, bar, 60, x), ny = voicingForBar(c, bar + 5 * n, 60, y);
                if (std::vector<int>(x, x + nx) != std::vector<int>(y, y + ny)) stable("t " + std::to_string(t));
            }
        }
        Off seam;
        int loops = 0;
        for (int t = 0; t < 4000; ++t)
        {
            Config c;
            c.part = Part::Riff;
            c.layer = Layer::ChordPlus;
            c.harm = Harm::Chords;
            c.ext = static_cast<Ext>(t % 4 == 0 ? static_cast<int>(Ext::Triad) : U(0, kSets - 1));
            c.scaleType = U(1, ScaleQuantizer::COUNT - 1);
            c.scaleRoot = U(0, 11);
            c.chordDegrees = { U(1, 5), U(0, 5), U(0, 5), U(0, 5) };
            std::array<int, 4> deg {};
            const int n = activeChordSlots(c, deg);
            ++loops;
            int last[kMaxVoices], first[kMaxVoices], want[kMaxVoices];
            const int nl = voicingForBar(c, n - 1, 60, last), nf = voicingForBar(c, n, 60, first);
            const int nw = voiceChordWide(chordForBar(c, n), 60, last, nl, want);
            if (std::vector<int>(first, first + nf) != std::vector<int>(want, want + nw)) seam("t " + std::to_string(t));
        }
        check(seam.n * 40 < loops, "Chord +: where the loop starts again, its first chord follows from its last, but for " + std::to_string(seam.n) + " loops of " + std::to_string(loops));
        check(stable.n == 0, "the voicing of a bar does not depend on how far the loop has run" + stable.text());
    }

    std::printf("== F. Stab as rendered\n");
    {
        Off voicing, inert, lineOff, layerOff, layerNotes, keysOff;
        int bars = 0, keysBars = 0, layerHits = 0, mostEvents = 0;
        for (int t = 0; t < 6000; ++t)
        {
            Config c;
            c.part = static_cast<Part>(t % 2 == 0 ? U(0, 2) : 3);
            c.harm = static_cast<Harm>(U(0, 2));
            c.ext = static_cast<Ext>(U(0, kSets - 1));
            c.scaleType = U(0, ScaleQuantizer::COUNT - 1);
            c.scaleRoot = U(0, 11);
            c.chordDegrees = { U(1, 7), U(0, 7), U(0, 7), U(0, 7) };
            c.stepsPerBar = 4 << U(0, 2);
            c.pulses = U(1, c.stepsPerBar);
            c.form = static_cast<Form>(U(0, 3));
            c.variation = 0.25f * static_cast<float>(U(0, 4));
            c.transpose = 12 * U(-2, 2);
            const Motif m = fitMotif(generateMotif(static_cast<std::uint32_t>(t), 0, c), c);
            RenderInput in;
            in.motif = &m; in.nextPhraseMotif = &m;
            in.bar = U(0, 31); in.barLenQ = 4.0;
            in.prevNote = in.prevPrevNote = 60;
            if (c.harm == Harm::Keys)
            {
                in.keys = true;
                std::uint16_t mask = 0;
                const int low = U(36, 60);
                for (int k = 0; k < 4; ++k) mask |= static_cast<std::uint16_t>(1u << mod(low + (k ? U(1, 11) : 0), 12));
                in.keysChord = chordFromKeys(low, mask);
            }
            auto render = [&](Layer l) {
                Config x = c;
                x.layer = l;
                in.cfg = &x;
                BarRender r;
                renderBar(in, r);
                return r;
            };
            const BarRender plain = render(Layer::Off), plus = render(Layer::ChordPlus), chord = render(Layer::Chord);
            auto sameEvents = [](const BarRender& a, const BarRender& b) {
                if (a.count != b.count) return false;
                for (int i = 0; i < a.count; ++i)
                {
                    const Event &x = a.events[static_cast<size_t>(i)], &y = b.events[static_cast<size_t>(i)];
                    if (x.onQ != y.onQ || x.offQ != y.offQ || x.note != y.note || x.vel != y.vel || x.strand != y.strand) return false;
                }
                return true;
            };
            mostEvents = std::max({ mostEvents, plus.count, chord.count });
            if (c.part != Part::Stab)
            {
                // Line and layer apart: the layer's strands are 5 and up.
                auto part = [](const BarRender& r, bool layer) {
                    BarRender p;
                    for (int i = 0; i < r.count; ++i)
                        if (const Event& e = r.events[static_cast<size_t>(i)]; (e.strand >= 5) == layer) p.events[static_cast<size_t>(p.count++)] = e;
                    return p;
                };
                if (! sameEvents(plain, part(plus, false))) lineOff("t " + std::to_string(t));
                std::map<double, std::vector<Event>> a, b;
                const BarRender close = part(chord, true), wide = part(plus, true);
                for (int i = 0; i < close.count; ++i) a[close.events[static_cast<size_t>(i)].onQ].push_back(close.events[static_cast<size_t>(i)]);
                for (int i = 0; i < wide.count; ++i)  b[wide.events[static_cast<size_t>(i)].onQ].push_back(wide.events[static_cast<size_t>(i)]);
                const int anchor = c.part == Part::Lead ? 48 : 60;
                Config x = c;
                x.layer = Layer::ChordPlus;
                int w[kMaxVoices];
                const int nw = in.keys ? voiceChordWide(in.keysChord, anchor, nullptr, 0, w) : voicingForBar(x, in.bar, anchor, w);
                bool ok = a.size() == b.size();
                for (auto ia = a.begin(), ib = b.begin(); ok && ia != a.end(); ++ia, ++ib)
                {
                    ++layerHits;
                    ok = ia->first == ib->first && ia->second.size() == ib->second.size();
                    std::set<int> strands;
                    std::vector<int> n;
                    for (const Event& e : ib->second)
                    {
                        ok = ok && e.offQ == ia->second[0].offQ && e.vel == ia->second[0].vel;
                        strands.insert(e.strand);
                        n.push_back(e.note - c.transpose);
                    }
                    ok = ok && strands.size() == ib->second.size() && *strands.rbegin() < 5 + kMaxVoices;
                    std::sort(n.begin(), n.end());
                    const int lift = n.front() - w[0];   // an octave where Var lifts the bar
                    for (int& k : n) k -= lift;
                    if (n.back() + lift + c.transpose < 127 && (n != std::vector<int>(w, w + nw) || (lift != 0 && lift != 12))) layerNotes("t " + std::to_string(t) + " " + text(n) + " want " + text(std::vector<int>(w, w + nw)));
                }
                if (! ok) layerOff("t " + std::to_string(t));
                continue;
            }
            // Stab is the chord itself, close whatever its layer.
            ++bars;
            keysBars += in.keys;
            if (! sameEvents(plain, chord) || ! sameEvents(plain, plus)) inert("t " + std::to_string(t));
            int out[kMaxVoices];
            Config x = c;
            x.layer = Layer::ChordPlus;
            const int nv = in.keys ? voiceChord(in.keysChord, 60, nullptr, 0, out) : voicingForBar(x, in.bar, 60, out);
            std::map<double, std::vector<int>> hits;
            for (int i = 0; i < plus.count; ++i) hits[plus.events[static_cast<size_t>(i)].onQ].push_back(plus.events[static_cast<size_t>(i)].note);
            for (auto& [q, n] : hits)
            {
                std::vector<int> w(out, out + nv);
                std::sort(n.begin(), n.end());
                std::sort(w.begin(), w.end());
                const int shift = n.front() - w.front();
                for (int& k : w) k += shift;
                const bool octaves = shift == c.transpose || shift == c.transpose + 12;   // Lift's octave
                if (n.back() < 127 && (n != w || ! octaves)) (in.keys ? keysOff : voicing)("t " + std::to_string(t) + " " + text(n) + " want " + text(w));
            }
        }
        check(inert.n == 0 && bars > 2000, std::to_string(bars) + " bars: Chord and Chord + change nothing for Stab" + inert.text());
        check(voicing.n == 0, "each hit is the chord loop's close voicing" + voicing.text());
        check(keysOff.n == 0 && keysBars > 500, std::to_string(keysBars) + " bars with held keys: each hit is their chord, close" + keysOff.text());
        std::printf("== G. Bass, Riff and Lead with Chord +\n");
        check(lineOff.n == 0, "their line plays as without a layer" + lineOff.text());
        check(layerOff.n == 0 && layerHits > 3000, std::to_string(layerHits) + " hits: onsets, lengths, velocities and voice count of the Chord layer, a strand each" + layerOff.text());
        check(layerNotes.n == 0, "each is the bar's chord in the wide voicing" + layerNotes.text());
        check(mostEvents < kMaxEvents, "a bar holds " + std::to_string(mostEvents) + " events at most, room for " + std::to_string(kMaxEvents));
    }

    std::printf("== H. By function\n");
    {
        // The available 9, 11 and 13 (6) of each degree, all six tones on: the
        // degree alone in the loop.
        const struct { int scale; const char* name; std::array<const char*, 7> kept; } alone[] = {
            { ScaleQuantizer::Major,         "major",          { "9 13", "9 11 13", "11", "9 11 13", "9 13", "9 11", "11 13" } },
            { ScaleQuantizer::Minor,         "natural minor",  { "9 11", "11 13", "9 13", "9 11 13", "11", "9 11 13", "9 13" } },
            { ScaleQuantizer::HarmonicMinor, "harmonic minor", { "9 11", "11", "9", "9 13", "9 13", "11 13", "13" } },
            { ScaleQuantizer::MelodicMinor,  "melodic minor",  { "9 11 13", "11 13", "9 11", "9 11 13", "9 13", "9 11 13", "13" } },
            { ScaleQuantizer::Dorian,        "dorian",         { "9 11 13", "11", "9 11 13", "9 13", "9 11", "11 13", "9 13" } },
            { ScaleQuantizer::Phrygian,      "phrygian",       { "11", "9 11 13", "9 13", "9 11", "11 13", "9 13", "9 11 13" } },
            { ScaleQuantizer::Lydian,        "lydian",         { "9 11 13", "9 13", "9 11", "11 13", "9 13", "9 11 13", "11" } },
            { ScaleQuantizer::Mixolydian,    "mixolydian",     { "9 13", "9 11", "11 13", "9 13", "9 11 13", "11", "9 11 13" } },
        };
        auto tensions = [](const Chord& c) {
            std::string t;
            for (const auto& [m, n] : { std::pair<int, const char*>{ Ninth, "9" }, { Eleventh, "11" }, { Sixth, "13" } })
                if (c.iv[static_cast<size_t>(m)] >= 0) t += (t.empty() ? "" : " ") + std::string(n);
            return t;
        };
        auto loopOf = [&](int scale, std::initializer_list<int> degrees, int ext) {
            Config c;
            c.harm = Harm::Chords;
            c.scaleType = scale;
            c.ext = static_cast<Ext>(ext);
            c.chordDegrees = { 0, 0, 0, 0 };
            size_t i = 0;
            for (int d : degrees) c.chordDegrees[i++] = d;
            return c;
        };
        const int all = static_cast<int>(Ext::All), no3 = all & ~static_cast<int>(Ext::T3), no7 = all & ~static_cast<int>(Ext::T7);
        for (const auto& t : alone)
        {
            Off off;
            for (int d = 1; d <= 7; ++d)
                if (const auto got = tensions(chordForBar(loopOf(t.scale, { d }, all), 0)); got != t.kept[static_cast<size_t>(d - 1)])
                    off("degree " + std::to_string(d) + ": " + got + " want " + t.kept[static_cast<size_t>(d - 1)]);
            check(off.n == 0, std::string(t.name) + ": 9, 11 and 13 by degree" + off.text());
        }
        const struct { const char* name; int scale; std::initializer_list<int> degrees; int ext; std::initializer_list<const char*> kept; } loops[] = {
            { "ii V I",                        ScaleQuantizer::Major,         { 2, 5, 1 },    all, { "9 11", "9 13", "9 13" } },
            { "I vi ii V",                     ScaleQuantizer::Major,         { 1, 6, 2, 5 }, all, { "9 13", "9 11", "9 11", "9 13" } },
            { "ii ii V V: a repeated chord",   ScaleQuantizer::Major,         { 2, 2, 5, 5 }, all, { "9 11", "9 11", "9 13", "9 13" } },
            { "ii iii, dorian",                ScaleQuantizer::Major,         { 2, 3 },       all, { "9 11 13", "11" } },
            { "minor: iv bVII bIII",           ScaleQuantizer::Minor,         { 4, 7, 3 },    all, { "9 11", "9 13", "9 13" } },
            { "minor: i iv v",                 ScaleQuantizer::Minor,         { 1, 4, 5 },    all, { "9 11", "9 11 13", "11" } },
            { "harmonic minor: ii V i",        ScaleQuantizer::HarmonicMinor, { 2, 5, 1 },    all, { "11", "9 13", "9 11" } },
            { "dorian: i IV stays the tonic",  ScaleQuantizer::Dorian,        { 1, 4 },       all, { "9 11 13", "9 13" } },
            { "dorian: i IV bVII, a ii V I",   ScaleQuantizer::Dorian,        { 1, 4, 7 },    all, { "9 11", "9 13", "9 13" } },
            { "mixolydian: v I",               ScaleQuantizer::Mixolydian,    { 5, 1 },       all, { "9 11 13", "9 13" } },
            { "mixolydian: v I IV, a ii V I",  ScaleQuantizer::Mixolydian,    { 5, 1, 4 },    all, { "9 11", "9 13", "9 13" } },
            { "no 3: ii V I",                  ScaleQuantizer::Major,         { 2, 5, 1 },    no3, { "9 11 13", "9 11 13", "9 13" } },
            { "no 3: iii ii, no flat 9",       ScaleQuantizer::Major,         { 3, 2 },       no3, { "11", "9 11 13" } },
            { "no 3: phrygian i, 7sus flat 9", ScaleQuantizer::Phrygian,      { 1, 2 },       no3, { "9 11", "9 11 13" } },
            { "no 3: minor v, 7sus flat 9",    ScaleQuantizer::Minor,         { 5, 1 },       no3, { "9 11 13", "9 11" } },
            { "no 3: harmonic minor V i",      ScaleQuantizer::HarmonicMinor, { 5, 1 },       no3, { "9 11 13", "9" } },
            { "In Sen i, 7sus flat 9",         ScaleQuantizer::InSen,         { 1 },          all, { "9 11" } },
            { "no 7: harmonic minor V i",      ScaleQuantizer::HarmonicMinor, { 5, 1 },       no7, { "9", "9 11" } },
            { "double harmonic V I, 13 flat 5", ScaleQuantizer::DoubleHarmonic, { 5, 1 },     all, { "9 13", "" } },
        };
        for (const auto& t : loops)
        {
            const Config c = loopOf(t.scale, t.degrees, t.ext);
            Off off;
            int bar = 0;
            for (const char* want : t.kept)
            {
                if (const auto got = tensions(chordForBar(c, bar)); got != want) off("chord " + std::to_string(bar + 1) + ": " + got + " want " + want);
                ++bar;
            }
            check(off.n == 0, std::string(t.name) + off.text());
        }

        Off only, plain, chromatic, voicing;
        int chords = 0, cut = 0;
        for (int sc = 1; sc < ScaleQuantizer::COUNT; ++sc)
            for (int e = 0; e < kSets; ++e)
                for (int t = 0; t < 40; ++t)
                {
                    Config c;
                    c.harm = t % 8 ? Harm::Chords : Harm::Pedal;
                    c.scaleType = sc;
                    c.scaleRoot = U(0, 11);
                    c.ext = static_cast<Ext>(e);
                    c.chordRateBars = 1 << U(0, 2);
                    c.chordDegrees = { U(0, 7), U(0, 7), U(0, 7), U(0, 7) };
                    const int bar = U(0, 40);
                    const Chord got = chordForBar(c, bar), scale = chordForDegree(chordDegreeForBar(c, bar), sc, c.scaleRoot, c.ext);
                    ++chords;
                    bool ok = got.rootPc == scale.rootPc;
                    for (int m = 0; m < kMaxVoices; ++m)
                    {
                        const int a = got.iv[static_cast<size_t>(m)], b = scale.iv[static_cast<size_t>(m)];
                        const bool tension = m == Sixth || m == Ninth || m == Eleventh;
                        ok = ok && (a == b || (tension && a < 0));
                        cut += a != b;
                    }
                    if (! ok) only("scale " + std::to_string(sc) + " Ext " + std::to_string(e));
                    if ((e & ~(1 | 2 | 8)) == 0 && ! (got == scale)) plain("scale " + std::to_string(sc) + " Ext " + std::to_string(e));
                    int v[kMaxVoices];
                    const int n = voicingForBar(c, bar, 60, v);
                    for (int i = 0; i < n; ++i)
                    {
                        bool in = false;
                        for (int iv : got.iv) in = in || (iv >= 0 && mod(v[i] - got.rootPc - iv, 12) == 0);
                        if (! in) voicing("scale " + std::to_string(sc) + " note " + std::to_string(v[i]));
                    }
                }
        check(only.n == 0 && cut > 5000, std::to_string(chords) + " chords: " + std::to_string(cut) + " tones left out, none but a 6, 9 or 11, none put in" + only.text());
        check(plain.n == 0, "with 3, 5 and 7 alone every chord is the scale's" + plain.text());
        check(voicing.n == 0, "a voicing holds the bar's chord and nothing else" + voicing.text());
        for (int e = 0; e < kSets; ++e)
            for (int root = 0; root < 12; ++root)
            {
                Config c;
                c.scaleType = ScaleQuantizer::Off; c.scaleRoot = root; c.ext = static_cast<Ext>(e);
                if (! (chordForBar(c, 3) == chordForDegree(0, c.scaleType, root, c.ext))) chromatic("Ext " + std::to_string(e));
            }
        check(chromatic.n == 0, "Chromatic: the pedal's chord as it was" + chromatic.text());
    }

    std::printf("== I. The B parts' own chords\n");
    {
        // Degrees bar by bar, written out; minor, so that every degree is one.
        const struct { const char* name; int bars; Form form; int rate; std::array<int, 4> a, b; std::vector<int> want; } rows[] = {
            { "16 bars AABA, a chord a bar: a bridge",  16, Form::AABA, 1, { 1, 6, 4, 5 }, { 3, 7, 6, 2 },
              { 1,6,4,5, 1,6,4,5, 3,7,6,2, 1,6,4,5 } },
            { "16 bars ABAB: eight chords",             16, Form::ABAB, 1, { 1, 6, 4, 5 }, { 3, 7, 6, 2 },
              { 1,6,4,5, 3,7,6,2, 1,6,4,5, 3,7,6,2 } },
            { "16 bars AAAB, 2 bars a chord",           16, Form::AAAB, 2, { 1, 6, 4, 5 }, { 3, 7, 0, 0 },
              { 1,1,6,6, 4,4,5,5, 1,1,6,6, 3,3,7,7 } },
            { "8 bars AAAB: an ending of its own",       8, Form::AAAB, 1, { 1, 6, 4, 5 }, { 0, 2, 0, 5 },
              { 1,6, 4,5, 1,6, 2,5,  1,6, 4,5, 1,6, 2,5 } },
            { "8 bars ABAB: eight chords in eight bars", 8, Form::ABAB, 1, { 1, 6, 4, 5 }, { 3, 7, 6, 2 },
              { 1,6, 3,7, 4,5, 6,2,  1,6, 3,7, 4,5, 6,2 } },
            { "4 bars ABAB: eight chords in two phrases", 4, Form::ABAB, 1, { 1, 6, 4, 5 }, { 3, 7, 6, 2 },
              { 1,3,6,7,  4,6,5,2,  1,3,6,7 } },
            { "8 bars AABA: the last A starts anew",     8, Form::AABA, 1, { 1, 6, 4, 5 }, { 3, 7, 0, 0 },
              { 1,6, 4,5, 3,7, 1,6,  1,6, 4,5, 3,7, 1,6 } },
            { "4 bars AABA: the last A goes on",         4, Form::AABA, 1, { 1, 6, 4, 0 }, { 7, 0, 0, 0 },
              { 1,6,7,4,  1,6,7,4 } },
            { "8 bars AABA: three for two run on",       8, Form::AABA, 1, { 1, 0, 0, 0 }, { 3, 7, 6, 0 },
              { 1,1, 1,1, 3,7, 1,1,  1,1, 1,1, 6,3, 1,1,  1,1, 1,1, 7,6, 1,1,  1,1, 1,1, 3,7, 1,1 } },
            { "16 bars AABA, three in A",               16, Form::AABA, 1, { 1, 6, 4, 0 }, { 5, 0, 0, 0 },
              { 1,6,4,1, 6,4,1,6, 5,5,5,5, 1,6,4,1,  1,6,4,1 } },
            { "8 bars AAAB, three in A",                 8, Form::AAAB, 1, { 1, 6, 4, 0 }, { 5, 0, 0, 0 },
              { 1,6, 4,1, 6,4, 5,5,  1,6 } },
            { "16 bars, three in four bars start anew", 16, Form::ABAB, 1, { 1, 4, 0, 0 }, { 3, 7, 6, 0 },
              { 1,4,1,4, 3,7,6,3, 1,4,1,4, 3,7,6,3 } },
            { "4 bars AAAB: four endings in turn",       4, Form::AAAB, 1, { 1, 6, 4, 5 }, { 3, 7, 6, 2 },
              { 1,6,4,3,  1,6,4,7,  1,6,4,6,  1,6,4,2,  1,6,4,3 } },
            { "8 bars AABA, 4 bars a chord: B cuts in",  8, Form::AABA, 4, { 1, 6, 0, 0 }, { 3, 7, 0, 0 },
              { 1,1,1,1, 3,3, 6,6,  1,1,1,1, 7,7, 6,6 } },
            { "4 bars AAAB, three in A and one in B",    4, Form::AAAB, 1, { 1, 6, 4, 0 }, { 5, 0, 0, 0 },
              { 1,6,4,5,  1,6,4,5 } },
            { "4 bars ABAB, 2 bars a chord",             4, Form::ABAB, 2, { 1, 6, 4, 0 }, { 5, 7, 0, 0 },
              { 1,5,6,7,  4,5,1,7,  6,5,4,7,  1,5,6,7 } },
            { "no chord in A: the tonic",                8, Form::AABA, 1, { 0, 0, 0, 0 }, { 4, 5, 0, 0 },
              { 1,1, 1,1, 4,5, 1,1 } },
            { "Loop has no B part",                      8, Form::Loop, 1, { 1, 6, 4, 5 }, { 3, 7, 6, 2 },
              { 1,6,4,5, 1,6,4,5 } },
            { "no B slot in play: the A slots",          8, Form::AAAB, 1, { 1, 6, 4, 5 }, { 0, 0, 0, 0 },
              { 1,6, 4,5, 1,6, 4,5 } },
        };
        auto configOf = [](const auto& r) {
            Config c;
            c.harm = Harm::Chords;
            c.scaleType = ScaleQuantizer::Minor;
            c.phraseBars = r.bars; c.form = r.form; c.chordRateBars = r.rate;
            c.chordDegrees = r.a; c.chordDegreesB = r.b;
            return c;
        };
        for (const auto& r : rows)
        {
            Off off;
            const Config c = configOf(r);
            for (int bar = 0; bar < static_cast<int>(r.want.size()); ++bar)
            {
                const int want = r.want[static_cast<size_t>(bar)];
                if (chordDegreeForBar(c, bar) + 1 != want || ! (chordForBar(c, bar) == chordForDegree(want - 1, c.scaleType, c.scaleRoot, c.ext)))
                    off("bar " + std::to_string(bar + 1) + ": " + std::to_string(chordDegreeForBar(c, bar) + 1) + " want " + std::to_string(want));
            }
            check(off.n == 0, std::string(r.name) + off.text());
        }
        // Pedal and Keys have no slots.
        Config p = configOf(rows[0]);
        p.harm = Harm::Pedal;
        bool pedal = true;
        for (int bar = 0; bar < 16; ++bar) pedal = pedal && chordDegreeForBar(p, bar) == 0 && chordForBar(p, bar) == tonicChord(p);
        check(pedal, "Pedal keeps the tonic in every part");
        // A chord's function hears the chord that follows it across the seam:
        // vi goes to ii in A, to a V7 a fourth up only from the ii of B.
        {
            Config c;
            c.harm = Harm::Chords; c.scaleType = ScaleQuantizer::Major; c.ext = Ext::All;
            c.phraseBars = 4; c.form = Form::AAAB; c.chordRateBars = 1;
            c.chordDegrees = { 3, 3, 3, 3 };
            const bool alone = chordForBar(c, 2).iv[Ninth] < 0 && chordForBar(c, 2).iv[Eleventh] >= 0;
            c.scaleType = ScaleQuantizer::Dorian; c.chordDegrees = { 1, 1, 1, 1 }; c.chordDegreesB = { 4, 0, 0, 0 };
            const bool vamp = chordForBar(c, 2).iv[Sixth] >= 0;          // i IV: the dorian sixth
            c.chordDegrees = { 7, 1, 1, 1 };
            const bool turned = chordForBar(c, 2).iv[Sixth] < 0;         // i IV bVII: a ii V I, V in B, I in the next phrase
            check(alone && vamp && turned, "a chord's function is read across the seams of A and B");
        }
        Off everyA, everyB, aAsBefore, lap, seam, held;
        int seams = 0;
        for (int t = 0; t < 6000; ++t)
        {
            Config c;
            c.part = static_cast<Part>(t % 4);
            c.layer = t % 8 < 4 ? Layer::ChordPlus : Layer::Off;
            c.harm = Harm::Chords;
            c.ext = static_cast<Ext>(t % 3 ? U(0, kSets - 1) : static_cast<int>(Ext::Triad));
            c.scaleType = U(1, ScaleQuantizer::COUNT - 1);
            c.scaleRoot = U(0, 11);
            c.chordRateBars = 1 << U(0, 2);
            c.phraseBars = 4 << U(0, 2);
            c.form = static_cast<Form>(U(1, 3));
            c.chordDegrees = { U(0, 5), U(0, 5), U(0, 5), U(0, 5) };
            c.chordDegreesB = { U(1, 5), U(0, 5), U(0, 5), U(0, 5) };
            const std::string at = "t " + std::to_string(t);
            Config without = c;
            without.chordDegreesB = {};
            // Every slot is heard, each in its letter's parts: 4 bars, 4 in play,
            // one a phrase is the longest it takes. Only a fourth A slot is not
            // where three A parts have a chord each.
            auto setOf = [](const std::array<int, 4>& slots) {
                std::uint32_t m = 0;
                for (int d : slots) if (d > 0) m |= 1u << (d - 1);
                return m;
            };
            std::uint32_t aHeard = 0, bHeard = 0, aSet = setOf(c.chordDegrees);
            const std::uint32_t bSet = setOf(c.chordDegreesB);
            const bool longer = c.chordRateBars > c.phraseBars / 4;
            for (int bar = 0; bar < 4 * c.phraseBars; ++bar)
            {
                (isBUnit(c, bar) ? bHeard : aHeard) |= 1u << chordDegreeForBar(c, bar);
                if (longer && ! isBUnit(c, bar) && chordDegreeForBar(c, bar) != chordDegreeForBar(without, bar)) aAsBefore(at);
            }
            if (aSet == 0) aSet = 1;
            const bool three = c.chordRateBars == c.phraseBars / 4 && c.form != Form::ABAB && c.chordDegrees[0] > 0 && c.chordDegrees[1] > 0
                               && c.chordDegrees[2] > 0 && c.chordDegrees[3] > 0;
            if (three) aSet = setOf({ c.chordDegrees[0], c.chordDegrees[1], c.chordDegrees[2], 0 });
            if (aHeard != aSet) everyA(at);
            if (bHeard != bSet) everyB(at);
            // 192 bars hold every combination of the two loops' lengths.
            const int bar = U(0, 191);
            if (chordDegreeForBar(c, bar) != chordDegreeForBar(c, bar + 192) || ! (chordForBar(c, bar) == chordForBar(c, bar - 192))) lap(at);
            int x[kMaxVoices], y[kMaxVoices], w[kMaxVoices];
            const int nx = voicingForBar(c, bar, 60, x), nz = voicingForBar(c, bar + 192, 60, w);
            if (std::vector<int>(x, x + nx) != std::vector<int>(w, w + nz)) lap(at + " voicing");
            // Each chord follows from the one before it, everywhere.
            const int ny = voicingForBar(c, bar + 1, 60, y);
            const std::vector<int> now(x, x + nx), then(y, y + ny);
            const bool sameSlot = chordDegreeForBar(c, bar) == chordDegreeForBar(c, bar + 1) && isBUnit(c, bar) == isBUnit(c, bar + 1)
                                  && (bar + 1) % c.chordRateBars != 0 && ((bar + 1) % (c.phraseBars / 4) != 0 || c.chordRateBars > c.phraseBars / 4);
            if (sameSlot) { if (now != then) held(at + " bar " + std::to_string(bar)); }
            else
            {
                ++seams;
                const bool wide = c.layer == Layer::ChordPlus && c.part != Part::Stab;
                const int nw = (wide ? voiceChordWide : voiceChord)(chordForBar(c, bar + 1), 60, x, nx, w);
                if (then != std::vector<int>(w, w + nw)) seam(at + " bar " + std::to_string(bar));
            }
        }
        check(aAsBefore.n == 0, "a chord longer than a part: A plays what it plays without B slots" + aAsBefore.text());
        check(everyA.n == 0 && everyB.n == 0, "every slot in play is heard within four phrases, in its letter's parts and nowhere else" + everyA.text() + everyB.text());
        check(lap.n == 0, "a bar's chord and voicing do not depend on how far playback has run" + lap.text());
        check(held.n == 0, "a chord that goes on keeps its voicing" + held.text());
        check(seam.n * 200 < seams, "each chord is led from the one before it, but for " + std::to_string(seam.n) + " of " + std::to_string(seams) + seam.text());
    }

    std::printf(failures == 0 ? "ALL PASS\n" : "FAILURES (%d)\n", failures);
    return failures == 0 ? 0 : 1;
}
