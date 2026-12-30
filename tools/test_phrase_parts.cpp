// The Phrase sequencer's four parts — Bass, Riff, Lead, Stab — playing
// together (docs/PHRASE_SEQ_CONCEPT.md §3.5, §5), on the real processor and its
// processBlock.
//
// The note stream is read from internalNoteEvents_ (what the block's note
// sources hand to the voices), the voices from the voice manager.
//
//   a. The bass goes on unchanged while Riff, Lead and Stab are switched on
//      and off, mid-bar too: its main line (strand 9) and its layer are the
//      same, note for note and sample for sample, as with Bass alone. That is
//      the request the parts exist for.
//   b. A part switched off ends what it sounds, mid-slide included, under the
//      pedal rules of a STOP (the main lines follow the damper, the layers do
//      not); switched on again it plays the onsets it would have played had it
//      never been off.
//   c. All four with every Layer: main lines are strands 9..12, layers 16..43,
//      never the computer keyboard's 15; the voices carry those ids and none
//      hangs after a STOP.
//   d. All four off: nothing plays and the bar start still comes once per bar.
//   e. phrasePartClicked: another part is shown and switched on; the shown one
//      toggles; a part never used takes the shown part's values and motif, its
//      velocity aside, a used one keeps its own.
//   f. Preset and host state round-trip four motifs, 40 parameters, the shown
//      part, the arpeggiator's part, and that a part was never used.
//   g. Files of the one-part sequencer (v3.2.0-beta.0): the part they name is
//      on with their values and motif, the others off; a state saved after the
//      load holds none of the eight old parameters.
//   i. Each part's octave moves that part alone, and Step's moves none; From
//      Step takes Step's octave along, Phrase -> Step sounds as the part did;
//      files from when the parts shared Step's octave give it to the parts
//      they have in use.
//   j. Velocity: a part's scales its own notes, layer included, and no other
//      line's; the arpeggio of that part and the session log have it; Gen's S2
//      to S5 have one each, S1 none.
//   (Also: a session log gets the note-off of a note the arpeggiator takes
//   away; an engine switch with the arp on leaves the arpeggio's note alone.)
//   h. The arpeggiator takes one part's line and keeps it while that part is
//      on; the others sound on; switched off, it moves to the first one on in
//      the order Bass, Riff, Lead, Stab, and nothing hangs.
//
// Build: the processor-level recipe of tools/test_seq_engine_idle.cpp
// (libakroasys_SharedCode.a + libT5ynthData.a). Exits non-zero on failure.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include "JuceHeader.h"
#define private public
#include "PluginProcessor.h"
#undef private
#include "dsp/BlockParams.h"

namespace
{
int failures = 0;

constexpr double kRate = 48000.0;
constexpr int kBlock = 512;
constexpr int kBar = 96000;   // 4/4 at 120 BPM

constexpr int kBass = PhrPart::Bass, kRiff = PhrPart::Riff, kLead = PhrPart::Lead, kStab = PhrPart::Stab;

int barBlocks(double bars) { return static_cast<int>(bars * kBar / kBlock); }

void check(const std::string& what, bool ok)
{
    std::printf("  %-70s %s\n", what.c_str(), ok ? "ok" : "FAIL");
    if (! ok) ++failures;
}

int mainStrand(int part) { return StrandId::PhraseMain + part; }
bool isLayerOf(int strand, int part)
{
    const int first = StrandId::PhraseLayer + StrandId::kPhraseLayerVoices * part;
    return strand >= first && strand < first + StrandId::kPhraseLayerVoices;
}
bool isOf(int strand, int part) { return strand == mainStrand(part) || isLayerOf(strand, part); }

struct Ev
{
    long at;
    bool on;
    int note, strand, artic;
    float vel;
    bool operator==(const Ev& o) const
    {
        return at == o.at && on == o.on && note == o.note && strand == o.strand && artic == o.artic && vel == o.vel;
    }
    bool operator<(const Ev& o) const
    {
        return std::tie(at, on, strand, note, artic, vel) < std::tie(o.at, o.on, o.strand, o.note, o.artic, o.vel);
    }
};

struct PlayHead : juce::AudioPlayHead
{
    bool playing = false;
    double ppq = 0.0;

    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo info;
        info.setIsPlaying(playing);
        info.setBpm(120.0);
        info.setPpqPosition(ppq);
        info.setTimeSignature(TimeSignature { 4, 4 });
        return info;
    }
};

struct Rig
{
    std::unique_ptr<T5ynthProcessor> own = std::make_unique<T5ynthProcessor>();
    T5ynthProcessor& p = *own;
    std::vector<Ev> ev;
    std::vector<int> barFlags;   // block indices
    long at = 0;
    int block = 0;
    PlayHead head;       // set on the processor only by syncToHost()
    bool synced = false;
    std::vector<Ev> logged;   // the session log's notes, after record()

    void syncToHost() { synced = true; head.playing = true; p.setPlayHead(&head); }

    /** Records the session log, read from the writer's ring instead of its file. */
    void record()
    {
        p.eventLogWriter_->stopThread(2000);
        drainLog();
        logged.clear();
        p.eventLogEnabled_.store(true);
    }
    void drainLog()
    {
        auto& w = *p.eventLogWriter_;
        int s1, n1, s2, n2;
        w.noteFifo_.prepareToRead(w.noteFifo_.getNumReady(), s1, n1, s2, n2);
        auto take = [&](int start, int count)
        {
            for (int i = 0; i < count; ++i)
            {
                const auto& e = w.noteRing_[static_cast<size_t>(start + i)];
                logged.push_back({ static_cast<long>(e.timestamp), e.type == VoiceEvent::Type::NoteOn, e.note,
                                   e.strandId, static_cast<int>(e.artic), e.velocity });
            }
        };
        take(s1, n1);
        take(s2, n2);
        w.noteFifo_.finishedRead(n1 + n2);
    }

    Rig()
    {
        p.setRateAndBufferSizeDetails(kRate, kBlock);
        p.prepareToPlay(kRate, kBlock);
        blocks(3);
        set(PID::seqEngine, SeqEngine::Phrase);
        set(PID::scaleType, ScaleType::Min);
        set(PID::phrHarm, PhrHarm::Chords);
        set(PID::phrChord1, 1.0f);
        set(PID::phrChord2, 6.0f);
        set(PID::phrChord3, 4.0f);
        set(PID::phrChord4, 5.0f);
        set(PID::seqBpm, 120.0f);
        blocks(3);
        ev.clear();
        barFlags.clear();
        at = 0;
        block = 0;
    }

    void set(const char* id, float plain)
    {
        auto* par = p.getValueTreeState().getParameter(id);
        if (par == nullptr) { check(std::string("no parameter ") + id, false); return; }
        par->setValueNotifyingHost(par->convertTo0to1(plain));
    }
    float get(const char* id) { return p.getValueTreeState().getRawParameterValue(id)->load(); }
    void on(int part, bool v) { set(PID::phrParts[part].on, v ? 1.0f : 0.0f); }

    void blocks(int n, const juce::MidiBuffer* first = nullptr)
    {
        juce::AudioBuffer<float> buf(2, kBlock);
        for (int i = 0; i < n; ++i)
        {
            buf.clear();
            juce::MidiBuffer midi;
            if (i == 0 && first != nullptr) midi = *first;
            p.processBlock(buf, midi);
            for (const auto& e : p.internalNoteEvents_)
                ev.push_back({ at + e.sampleOffset, e.type == VoiceEvent::Type::NoteOn, e.note, e.strandId,
                               static_cast<int>(e.artic), e.velocity });
            if (p.barBoundaryFlag.exchange(false)) barFlags.push_back(block);
            if (p.eventLogEnabled_.load()) drainLog();
            if (synced && head.playing) head.ppq += kBlock * 120.0 / (60.0 * kRate);
            at += kBlock;
            ++block;
        }
    }

    void start() { set(PID::seqRunning, 1.0f); }
    void stop() { set(PID::seqRunning, 0.0f); }

    void pedal(bool down)
    {
        juce::MidiBuffer m;
        m.addEvent(juce::MidiMessage::controllerEvent(1, 64, down ? 127 : 0), 0);
        blocks(1, &m);
    }

    /** Voices of the source that sound on: active and not releasing. */
    int sounding(int source)
    {
        int n = 0;
        for (int i = 0; i < VoiceManager::MAX_VOICES; ++i)
        {
            const auto s = static_cast<size_t>(i);
            if (p.voiceManager.voices[s].isActive() && ! p.voiceManager.voices[s].isReleasing()
                && p.voiceManager.voiceSourceId[s] == source)
                ++n;
        }
        return n;
    }
    int soundingPart(int part)
    {
        int n = sounding(mainStrand(part));
        for (int v = 0; v < StrandId::kPhraseLayerVoices; ++v) n += sounding(StrandId::PhraseLayer + StrandId::kPhraseLayerVoices * part + v);
        return n;
    }
    int soundingAll()
    {
        int n = sounding(-1);
        for (int s = 0; s <= StrandId::Max; ++s) n += sounding(s);
        return n;
    }
};

/** Events the predicate takes, sorted: the order within one tick is free. */
std::vector<Ev> pick(const std::vector<Ev>& all, const std::function<bool(const Ev&)>& f)
{
    std::vector<Ev> v;
    for (const auto& e : all) if (f(e)) v.push_back(e);
    std::sort(v.begin(), v.end());
    return v;
}

int countOns(const std::vector<Ev>& all, const std::function<bool(const Ev&)>& f)
{
    int n = 0;
    for (const auto& e : all) n += e.on && f(e) ? 1 : 0;
    return n;
}

/** Notes the stream leaves sounding on the strands the predicate takes: a
 *  note-on stands until its note-off; a glide hands the strand's note over. */
int leftSounding(const std::vector<Ev>& all, const std::function<bool(int)>& strand)
{
    std::map<int, std::vector<int>> held;
    for (const auto& e : all)
    {
        if (! strand(e.strand)) continue;
        auto& h = held[e.strand];
        if (e.on)
        {
            if (e.artic == static_cast<int>(VoiceEvent::Articulation::Glide)) h.clear();
            h.push_back(e.note);
        }
        else if (auto it = std::find(h.begin(), h.end(), e.note); it != h.end())
            h.erase(it);
    }
    int n = 0;
    for (const auto& [s, h] : held) n += static_cast<int>(h.size());
    return n;
}

bool sameBody(const PhraseModel::MotifBody& a, const PhraseModel::MotifBody& b)
{
    if (a.len != b.len || a.stepsPerBar != b.stepsPerBar || a.pulses != b.pulses
        || a.rotation != b.rotation || a.part != b.part || a.seed != b.seed)
        return false;
    for (int i = 0; i < a.numSteps(); ++i)
    {
        const auto& x = a.slots[static_cast<size_t>(i)];
        const auto& y = b.slots[static_cast<size_t>(i)];
        if (x.fn != y.fn || x.member != y.member || x.octave != y.octave
            || x.accent != y.accent || x.slide != y.slide)
            return false;
    }
    return true;
}

bool sameMotif(const PhraseModel::Motif& a, const PhraseModel::Motif& b)
{
    return sameBody(a, b) && a.origin == b.origin && a.leadInKept == b.leadInKept
        && (! a.leadInKept || (sameBody(a.leadIn, b.leadIn) && a.leadInPhrase == b.leadInPhrase));
}

PhraseModel::Motif motifOf(T5ynthProcessor& p, int part) { return p.getPhraseSequencer(part).getStoredMotif(); }

constexpr int kOwn = static_cast<int>(PID::phrParts[0].all().size());   // `on` first
constexpr int kAll = 4 * kOwn;
using Values = std::array<float, kAll>;

const char* pidAt(int i) { return PID::phrParts[i / kOwn].all()[static_cast<size_t>(i % kOwn)]; }

Values values(Rig& r)
{
    Values v {};
    for (int i = 0; i < kAll; ++i) v[static_cast<size_t>(i)] = r.get(pidAt(i));
    return v;
}

bool near(float a, float b) { return std::abs(a - b) < 1.0e-4f; }

bool sameValues(const Values& a, const Values& b)
{
    bool ok = true;
    for (int i = 0; i < kAll; ++i)
        if (! near(a[static_cast<size_t>(i)], b[static_cast<size_t>(i)]))
        {
            std::printf("    %s: %.4f / %.4f\n", pidAt(i), a[static_cast<size_t>(i)], b[static_cast<size_t>(i)]);
            ok = false;
        }
    return ok;
}

/** What one part has of its own, its switch aside, equals another's. */
bool sameOwn(const Values& a, int partA, const Values& b, int partB)
{
    for (int k = 1; k < kOwn; ++k)
        if (! near(a[static_cast<size_t>(kOwn * partA + k)], b[static_cast<size_t>(kOwn * partB + k)]))
            return false;
    return true;
}

/** As sameOwn, the velocity aside: what a part takes over from another. */
bool sameLine(const Values& a, int partA, const Values& b, int partB)
{
    const auto& ids = PID::phrParts[partA];
    for (int k = 1; k < kOwn; ++k)
        if (ids.all()[static_cast<size_t>(k)] != ids.velocity
            && ! near(a[static_cast<size_t>(kOwn * partA + k)], b[static_cast<size_t>(kOwn * partB + k)]))
            return false;
    return true;
}

/** Values of its own for part i, every one off its default. */
void setOwnValues(Rig& r, int i)
{
    const auto& id = PID::phrParts[i];
    r.set(id.layer, static_cast<float>((i % 3) + 1));
    r.set(id.slide, 0.15f + 0.2f * static_cast<float>(i));
    r.set(id.len, 1.0f);
    r.set(id.pulses, static_cast<float>(5 + 2 * i));
    r.set(id.rotation, static_cast<float>(1 + 2 * i));
    r.set(id.variation, 0.2f + 0.19f * static_cast<float>(i));
    r.set(id.evolve, 0.25f + 0.18f * static_cast<float>(i));
    r.set(id.octave, static_cast<float>(i < 2 ? i : i + 1));
    r.set(id.velocity, 0.9f - 0.15f * static_cast<float>(i));
}

// ── a ──────────────────────────────────────────────────────────────────────

std::vector<Ev> bassRun(bool others, bool lively)
{
    Rig r;
    r.set(PID::phrParts[kBass].layer, PhrLayer::Octave);
    r.set(PID::phrParts[kBass].pulses, 7.0f);
    if (lively)
    {
        r.set(PID::phrParts[kBass].slide, 1.0f);
        r.set(PID::phrParts[kBass].variation, 0.8f);
        r.set(PID::phrParts[kBass].evolve, 0.8f);
    }
    // A fixed seed, not phraseDice(): the system random is shared with the
    // processor's own threads, and every run has to play the same motif.
    r.p.phraseParts.part(kBass).dice(r.p.phraseConfigFromParams(kBass), 0x5eed1234u);
    r.start();
    const int total = barBlocks(20);
    // Toggles by bar position: mid-bar, on the bar line, right after it.
    const std::vector<std::tuple<double, int, int>> plan = {   // bar, part, how
        { 0.40, kRiff, 0 }, { 1.00, kLead, 0 }, { 2.01, kStab, 1 }, { 3.55, kRiff, 0 },
        { 4.00, kRiff, 1 }, { 5.30, kLead, 1 }, { 7.99, kStab, 0 }, { 8.00, kStab, 1 },
        { 9.70, kRiff, 0 }, { 11.2, kLead, 0 }, { 11.25, kStab, 0 }, { 14.6, kLead, 1 },
        { 16.0, kRiff, 1 }, { 18.3, kRiff, 0 } };
    size_t next = 0;
    for (int b = 0; b < total; ++b)
    {
        while (others && next < plan.size() && b >= barBlocks(std::get<0>(plan[next])))
        {
            const auto [bar, part, how] = plan[next++];
            if (how == 1) r.p.phrasePartClicked(part);      // the panel's click
            else          r.on(part, ! r.p.isPhrasePartOn(part));   // automation
        }
        r.blocks(1);
    }
    if (others)
    {
        check("  the other three parts played",
              countOns(r.ev, [](const Ev& e) { return isOf(e.strand, kRiff); }) > 10
              && countOns(r.ev, [](const Ev& e) { return isOf(e.strand, kLead); }) > 10
              && countOns(r.ev, [](const Ev& e) { return isOf(e.strand, kStab); }) > 10);
        check("  every toggle was made", next == plan.size());
    }
    return r.ev;
}

void bassUnchanged()
{
    std::printf("a. The bass goes on while the others come and go\n");
    const auto isBass = [](const Ev& e) { return isOf(e.strand, kBass); };
    const auto alone = pick(bassRun(false, true), isBass);
    const auto joined = pick(bassRun(true, true), isBass);
    const auto plain = pick(bassRun(false, false), isBass);

    const int mains = countOns(alone, [](const Ev& e) { return e.strand == mainStrand(kBass); });
    const int layers = countOns(alone, [](const Ev& e) { return isLayerOf(e.strand, kBass); });
    std::printf("    bass alone: %d main onsets, %d layer onsets\n", mains, layers);
    check("  the bass played through 20 bars, with layer",
          mains >= 60 && layers > 20 && ! alone.empty() && alone.back().at > 19 * kBar);
    check("  it slides", std::any_of(alone.begin(), alone.end(), [](const Ev& e)
          { return e.on && e.artic == static_cast<int>(VoiceEvent::Articulation::Glide); }));
    check("  Var, Evolve and Slide change the line", alone != plain);
    if (alone != joined)
    {
        size_t i = 0;
        while (i < alone.size() && i < joined.size() && alone[i] == joined[i]) ++i;
        std::printf("    %zu / %zu events, first difference at %zu\n", alone.size(), joined.size(), i);
        for (size_t k = i >= 3 ? i - 3 : 0; k < i + 5; ++k)
            for (const auto* v : { &alone, &joined })
                if (k < v->size())
                {
                    const auto& e = (*v)[k];
                    std::printf("      %s [%zu] bar %.3f %s note %d strand %d artic %d vel %.3f\n",
                                v == &alone ? "alone " : "joined", k, static_cast<double>(e.at) / kBar,
                                e.on ? "on " : "off", e.note, e.strand, e.artic, e.vel);
                }
    }
    check("  the bass is the same stream with the others coming and going", alone == joined);
}

// ── b ──────────────────────────────────────────────────────────────────────

void setRiffForB(Rig& r)
{
    r.on(kRiff, true);
    const auto& id = PID::phrParts[kRiff];
    r.set(id.pulses, 9.0f);
    r.set(id.slide, 1.0f);
    r.set(id.variation, 0.8f);
    r.set(id.evolve, 0.8f);
    r.set(id.layer, PhrLayer::Octave);
}

void offAndOnAgain()
{
    std::printf("b. A part switched off and on again\n");
    const auto isRiff = [](const Ev& e) { return isOf(e.strand, kRiff); };
    const int total = barBlocks(16);

    Rig ref;
    setRiffForB(ref);
    ref.start();
    ref.blocks(total);
    // The first riff glide past bar 2.
    int glideBlock = -1;
    for (const auto& e : ref.ev)
        if (e.on && e.strand == mainStrand(kRiff) && e.at > 2 * kBar + kBar / 3
            && e.artic == static_cast<int>(VoiceEvent::Articulation::Glide))
        { glideBlock = static_cast<int>(e.at / kBlock); break; }
    check("  the reference riff slides", glideBlock >= 0);
    if (glideBlock < 0) return;

    for (const int offBlock : { glideBlock + 1, barBlocks(5.45), barBlocks(3.0) })
    {
        const int onBlock = offBlock + barBlocks(3.37);
        std::printf("    off at block %d, on at block %d\n", offBlock, onBlock);
        Rig r;
        setRiffForB(r);
        r.start();
        r.blocks(offBlock);
        const int before = r.soundingPart(kRiff);
        r.on(kRiff, false);
        r.blocks(1);
        const auto soFar = r.ev.size();
        const bool streamClosed = leftSounding(r.ev, [](int s) { return isOf(s, kRiff); }) == 0;
        const int after = r.soundingPart(kRiff);
        r.blocks(onBlock - r.block);
        const bool silent = std::none_of(r.ev.begin() + static_cast<long>(soFar), r.ev.end(), isRiff)
                            && r.soundingPart(kRiff) == 0;
        r.on(kRiff, true);
        r.blocks(total - r.block);

        const long back = static_cast<long>(onBlock) * kBlock;
        const auto onsets = [&](const std::vector<Ev>& all)
        { return pick(all, [&](const Ev& e) { return e.on && isOf(e.strand, kRiff) && e.at >= back; }); };
        auto want = onsets(ref.ev), got = onsets(r.ev);
        // The first note of each strand after entering has nothing to glide from.
        std::set<int> entered;
        for (auto& g : got)
            if (entered.insert(g.strand).second)
                for (const auto& w : want)
                    if (w.at == g.at && w.strand == g.strand) g.artic = w.artic;
        if (offBlock == glideBlock + 1) check("  mid-slide: the part sounded when switched off", before > 0);
        check("  every note-on of the part has its note-off", streamClosed);
        check("  no voice of the part sounds on", after == 0);
        check("  nothing of the part while off", silent);
        check("  it really played after coming back", got.size() > 10);
        check("  from then on the onsets of a run that was never off", got == want);
        r.stop();
        r.blocks(3);
        check("  after STOP nothing is left sounding",
              leftSounding(r.ev, [](int) { return true; }) == 0 && r.soundingAll() == 0);
    }

    // The damper: a part switched off behaves as a STOP does.
    for (const bool viaStop : { false, true })
    {
        Rig r;
        setRiffForB(r);
        r.on(kBass, false);
        r.set(PID::seqGate, 1.0f);
        r.start();
        r.blocks(barBlocks(1.5));
        r.pedal(true);
        r.blocks(barBlocks(0.5));
        for (int i = 0; i < 400 && (r.sounding(mainStrand(kRiff)) == 0
                                    || r.soundingPart(kRiff) == r.sounding(mainStrand(kRiff))); ++i)
            r.blocks(1);
        const int mainBefore = r.sounding(mainStrand(kRiff));
        const int layerBefore = r.soundingPart(kRiff) - mainBefore;
        if (viaStop) r.stop(); else r.on(kRiff, false);
        r.blocks(3);
        const int mainHeld = r.sounding(mainStrand(kRiff));
        const int layerHeld = r.soundingPart(kRiff) - mainHeld;
        r.pedal(false);
        r.blocks(3);
        std::printf("    %s under the pedal: main %d -> %d, layer %d -> %d, pedal up -> %d\n",
                    viaStop ? "STOP" : "part off", mainBefore, mainHeld, layerBefore, layerHeld,
                    r.soundingPart(kRiff));
        const std::string how = viaStop ? "  STOP: " : "  part off: ";
        check(how + "main and layer sounded before", mainBefore > 0 && layerBefore > 0);
        check(how + "the damper holds the main line, not the layer", mainHeld >= mainBefore && layerHeld == 0);
        check(how + "pedal up ends it", r.soundingPart(kRiff) == 0);
    }
}

/** Evolve turned while playing: the line it was turned on goes on for as long
 *  as playback does, also through the part being off, and every playback
 *  starts from the stored motif. */
void evolveTurned()
{
    std::printf("b2. Evolve turned while playing\n");
    const auto& id = PID::phrParts[kRiff];
    const auto setUp = [&](Rig& r, float evolve)
    {
        r.on(kRiff, true);
        r.on(kBass, false);
        r.set(PID::phrBars, 0.0f);
        r.set(id.pulses, 11.0f);
        r.set(id.variation, 0.0f);   // it varies phrases of the same line
        r.set(id.evolve, evolve);
        r.p.phraseParts.part(kRiff).dice(r.p.phraseConfigFromParams(kRiff), 0x5eed1234u);
        r.p.phraseParts.part(kRiff).setStoredMotif(r.p.phraseParts.part(kRiff).getStoredMotif());
    };
    const auto onsets = [](const Rig& r, long from, long to, long shift)
    {
        // An onset on a block boundary may fall on the sample before it.
        auto v = pick(r.ev, [&](const Ev& e) { return e.on && isOf(e.strand, kRiff) && e.at + 1 >= from && e.at + 1 < to; });
        for (auto& e : v) { e.at = (e.at + 1 - shift) / (kBar / 16); e.artic = 0; }   // on 16ths
        return v;
    };
    // Evolve 1 up to phrase 2, 0 from there: the line stands from phrase 3 on.
    const auto play = [&](Rig& r)
    {
        r.start();
        r.blocks(barBlocks(9));
        r.set(id.evolve, 0.0f);
        r.blocks(barBlocks(12) - barBlocks(9));
    };
    Rig ref;
    setUp(ref, 1.0f);
    const auto stored = motifOf(ref.p, kRiff);
    play(ref);
    ref.blocks(barBlocks(20) - barBlocks(12));
    Rig still;
    setUp(still, 0.0f);
    still.start();
    still.blocks(barBlocks(20));
    const long phrase = 4L * kBar;
    // The phrase's last three bars: its first enters from the phrase before.
    const auto tail = [&](const Rig& r, int p) { return onsets(r, p * phrase + kBar, (p + 1) * phrase, p * phrase); };
    check("  the riff plays", tail(ref, 2).size() > 10);
    check("  Evolve had changed the line", tail(ref, 2) != tail(still, 2));
    check("  at 0 the line stands as it was", tail(ref, 3) == tail(ref, 2) && tail(ref, 4) == tail(ref, 2));
    check("  the stored motif is untouched", sameBody(motifOf(ref.p, kRiff), stored));

    {
        Rig r;
        setUp(r, 1.0f);
        play(r);
        r.blocks(barBlocks(1.3));
        r.on(kRiff, false);
        r.blocks(barBlocks(2.1));
        r.on(kRiff, true);
        r.blocks(barBlocks(20) - barBlocks(12) - barBlocks(1.3) - barBlocks(2.1));
        check("  the part off and on: the same line goes on", tail(r, 4) == tail(ref, 4));
    }
    // Our own transport, and ours under a host that stops and starts.
    {
        Rig r;
        setUp(r, 1.0f);
        play(r);
        r.blocks(30);
        r.stop();
        r.blocks(20);
        const long from = r.at;
        r.start();
        r.blocks(barBlocks(8));
        check("  Stop and Start: the stored motif again",
              onsets(r, from, from + 2 * phrase, from) == onsets(still, 0, 2 * phrase, 0));
    }
    {
        // Stopped with the part off, it has a line to forget too.
        Rig r;
        setUp(r, 1.0f);
        play(r);
        r.on(kRiff, false);
        r.blocks(30);
        r.stop();
        r.blocks(20);
        r.on(kRiff, true);
        r.blocks(3);
        const long from = r.at;
        r.start();
        r.blocks(barBlocks(8));
        check("  Stop with the part off, on again, Start: the stored motif again",
              onsets(r, from, from + 2 * phrase, from) == onsets(still, 0, 2 * phrase, 0));
    }
    {
        Rig r;
        setUp(r, 1.0f);
        r.syncToHost();
        play(r);
        r.blocks(barBlocks(8));
        const bool held = tail(r, 4) == tail(ref, 4);
        r.head.playing = false;
        r.blocks(20);
        r.head.ppq = 0.0;
        r.head.playing = true;
        const long from = r.at;
        r.blocks(barBlocks(8));
        check("  under a host: the line stands", held);
        check("  the host stops and starts at 0: the stored motif again",
              onsets(r, from, from + 2 * phrase, from) == onsets(still, 0, 2 * phrase, 0));
    }
    {
        // A bounce: the host prepares anew and plays from the start, with no
        // block in between that says it had stopped.
        Rig r;
        setUp(r, 1.0f);
        r.syncToHost();
        play(r);
        r.blocks(30);
        r.p.prepareToPlay(kRate, kBlock);
        r.head.ppq = 0.0;
        const long from = r.at;
        r.blocks(barBlocks(8));
        check("  the host prepares anew and plays from 0: the stored motif again",
              onsets(r, from, from + 2 * phrase, from) == onsets(still, 0, 2 * phrase, 0));
    }
    {
        // A part used for the first time takes over the line that plays.
        Rig r;
        setUp(r, 1.0f);
        r.p.setPhraseShownPart(kRiff);
        play(r);
        r.blocks(barBlocks(2));
        r.p.phrasePartClicked(kLead);
        r.p.setPhraseShownPart(kRiff);
        const auto lead = motifOf(r.p, kLead);
        r.p.phraseKeep();
        check("  a part used for the first time takes over the line, not the stored motif",
              ! sameBody(lead, stored) && sameMotif(lead, motifOf(r.p, kRiff)));
    }
    {
        // Also in the very phrase Evolve was turned in, which still plays with
        // the value before: that phrase's line, which the riff goes on from.
        Rig r;
        setUp(r, 1.0f);
        r.p.setPhraseShownPart(kRiff);
        r.start();
        r.blocks(barBlocks(9));
        r.set(id.evolve, 0.0f);
        r.blocks(barBlocks(0.5));
        r.p.phrasePartClicked(kLead);
        const auto lead = motifOf(r.p, kLead);
        r.p.setPhraseShownPart(kRiff);
        r.p.phraseKeep();
        check("  used for the first time in the phrase Evolve is turned in: that phrase's line",
              ! sameBody(lead, stored) && lead.origin == 2 && sameMotif(lead, motifOf(r.p, kRiff)));
    }
    {
        // Off from Start on, Evolve turned meanwhile: on, it plays the line of
        // one that was on throughout. Its motif was heard before: one never
        // heard starts where the part comes on.
        Rig r;
        setUp(r, 1.0f);
        r.start();
        r.blocks(barBlocks(1));
        r.stop();
        r.blocks(20);
        r.on(kRiff, false);
        r.on(kBass, true);
        const long from = r.at;
        play(r);
        r.blocks(barBlocks(2.1));
        r.on(kRiff, true);
        r.blocks(barBlocks(20) - barBlocks(12) - barBlocks(2.1));
        const long at4 = from + 4 * phrase;
        check("  off from Start on, on after the turn: the line it would have reached",
              onsets(r, at4 + kBar, at4 + phrase, at4) == tail(ref, 4));
    }
    {
        // A preset loaded while another one plays with Evolve up.
        Rig src;
        setUp(src, 0.0f);
        const auto json = src.p.exportJsonPreset();
        Rig r;
        setUp(r, 1.0f);
        r.p.phraseParts.part(kRiff).dice(r.p.phraseConfigFromParams(kRiff), 0x0badcafeu);
        r.start();
        r.blocks(barBlocks(9));
        const bool loaded = r.p.importJsonPreset(json);
        r.blocks(barBlocks(8));
        r.p.setPhraseShownPart(kRiff);
        r.p.phraseKeep();
        check("  a preset loaded while playing plays its own line",
              loaded && r.p.isPhrasePartOn(kRiff) && sameBody(motifOf(r.p, kRiff), stored));
    }
    // Two passes from the start with the same automation play the same.
    {
        Rig r;
        setUp(r, 1.0f);
        r.syncToHost();
        r.head.playing = false;
        r.start();
        std::vector<Ev> pass[2];
        for (auto& v : pass)
        {
            r.head.playing = false;
            r.set(id.evolve, 1.0f);
            r.blocks(20);
            r.head.ppq = 0.0;
            r.head.playing = true;
            const long from = r.at;
            for (const float e : { 0.7f, 0.2f, 0.0f, 0.9f, 0.4f })
            {
                r.blocks(barBlocks(3.5));
                r.set(id.evolve, e);
            }
            v = onsets(r, from, from + 17L * kBar, from);
        }
        check("  the same automation from the start twice: the same notes", pass[0].size() > 60 && pass[0] == pass[1]);
    }
}

// ── c ──────────────────────────────────────────────────────────────────────

void allFourStrands()
{
    std::printf("c. All four parts, every Layer\n");
    for (int layer = 0; layer < PhrLayer::kCount; ++layer)
    {
        Rig r;
        for (int i = 0; i < 4; ++i)
        {
            r.on(i, true);
            r.set(PID::phrParts[i].layer, static_cast<float>(layer));
        }
        r.set(PID::seqGate, 0.9f);
        r.start();
        std::set<int> voiceSources;
        for (int b = 0; b < barBlocks(8); ++b)
        {
            r.blocks(1);
            for (int i = 0; i < VoiceManager::MAX_VOICES; ++i)
                if (r.p.voiceManager.voices[static_cast<size_t>(i)].isActive())
                    voiceSources.insert(r.p.voiceManager.voiceSourceId[static_cast<size_t>(i)]);
        }
        std::set<int> strands;
        for (const auto& e : r.ev) strands.insert(e.strand);
        std::string s;
        for (int v : strands) s += " " + std::to_string(v);
        const std::string name = std::string("  Layer ") + PhrLayer::kEntries[layer].label + ": ";
        std::printf("    Layer %s strands:%s\n", PhrLayer::kEntries[layer].label, s.c_str());
        const auto inRange = [](int v) { return (v >= 9 && v <= 12) || (v >= 16 && v <= StrandId::Max); };
        check(name + "strands are 9..12 and 16..43 only", std::all_of(strands.begin(), strands.end(), inRange));
        check(name + "so are the voices' source ids",
              ! voiceSources.empty() && std::all_of(voiceSources.begin(), voiceSources.end(), inRange));
        check(name + "all four main lines play",
              strands.count(9) && strands.count(10) && strands.count(11) && strands.count(12));
        bool layers = true;
        for (int i = 0; i < 4; ++i)
        {
            const bool has = std::any_of(strands.begin(), strands.end(), [i](int v) { return isLayerOf(v, i); });
            // Off has none; Stab, a chord itself, has no Chord layers.
            if (layer == PhrLayer::Off || ((layer == PhrLayer::Chord || layer == PhrLayer::ChordPlus) && i == kStab)) layers = layers && ! has;
            else if (layer != PhrLayer::Answer) layers = layers && has;
        }
        if (layer == PhrLayer::Answer)
            layers = std::any_of(strands.begin(), strands.end(), [](int v) { return v >= 16; });
        check(name + "layer strands as the Layer has them", layers);
        r.stop();
        r.blocks(3);
        check(name + "the stream is closed after STOP", leftSounding(r.ev, [](int) { return true; }) == 0);
        check(name + "no voice hangs after STOP", r.soundingAll() == 0);
        r.blocks(barBlocks(6));
        check(name + "the voices die away", r.p.getVoiceManager().getActiveVoiceCount() == 0);
    }
}

// ── d ──────────────────────────────────────────────────────────────────────

void allOff()
{
    std::printf("d. All four off\n");
    const int total = barBlocks(16);
    Rig with;
    with.start();
    with.blocks(total);
    Rig none;
    none.on(kBass, false);
    none.start();
    none.blocks(total);
    std::printf("    bar starts: bass on %zu, all off %zu\n", with.barFlags.size(), none.barFlags.size());
    bool oneEach = with.barFlags.size() == 15;
    for (size_t i = 0; oneEach && i < with.barFlags.size(); ++i)
        oneEach = std::abs(with.barFlags[i] - barBlocks(static_cast<double>(i + 1))) <= 1;
    check("  Bass on: notes and one bar start per bar", ! with.ev.empty() && oneEach);
    check("  all off: nothing plays", none.ev.empty() && none.p.getVoiceManager().getActiveVoiceCount() == 0);
    check("  all off: the bar starts come in the same blocks", none.barFlags == with.barFlags);

    Rig mixed;
    mixed.start();
    const double toggles[] = { 0.5, 1.5, 2.999, 3.5, 4.0, 5.001, 5.999, 7.5, 9.0, 10.0, 12.5, 12.52 };
    size_t next = 0;
    for (int b = 0; b < total; ++b)
    {
        while (next < std::size(toggles) && b >= barBlocks(toggles[next]))
        {
            mixed.on(kBass, ! mixed.p.isPhrasePartOn(kBass));
            ++next;
        }
        mixed.blocks(1);
    }
    if (mixed.barFlags != with.barFlags)
    {
        std::string a, b;
        for (int x : with.barFlags) a += " " + std::to_string(x);
        for (int x : mixed.barFlags) b += " " + std::to_string(x);
        std::printf("    bass on:%s\n    toggled:%s\n", a.c_str(), b.c_str());
    }
    check("  Bass toggled mid-run: still once per bar, same blocks", mixed.barFlags == with.barFlags);

    // Under a host: playback enters, and later locates, just before a bar line
    // that falls inside the same block.
    for (const bool bassOn : { false, true })
    {
        Rig r;
        r.on(kBass, bassOn);
        r.syncToHost();
        r.head.ppq = 8.0 - 0.01;
        r.start();
        r.blocks(1);
        const size_t entered = r.barFlags.size();
        r.blocks(20);
        const size_t onwards = r.barFlags.size();
        r.head.ppq = 24.0 - 0.01;
        r.blocks(1);
        const size_t located = r.barFlags.size();
        const std::string how = std::string("  host, ") + (bassOn ? "Bass on" : "all off") + ": ";
        std::printf("    %sbar starts after entry %zu, after 20 blocks %zu, after the locate %zu\n",
                    how.c_str() + 2, entered, onwards, located);
        check(how + "the bar line in the entry block is a bar start", entered == 1 && onwards == 1);
        check(how + "and so is the one in the block of a locate", located == onwards + 1);
    }
}

// ── e ──────────────────────────────────────────────────────────────────────

void clicks()
{
    std::printf("e. phrasePartClicked\n");
    Rig r;
    auto& p = r.p;
    setOwnValues(r, kBass);
    p.phraseDice();
    r.blocks(2);
    const Values v0 = values(r);
    check("  start: Bass on and shown, Riff unused",
          p.getPhraseShownPart() == kBass && p.isPhrasePartOn(kBass) && ! p.isPhrasePartOn(kRiff)
          && ! sameOwn(v0, kBass, v0, kRiff) && ! sameMotif(motifOf(p, kBass), motifOf(p, kRiff)));

    p.phrasePartClicked(kRiff);
    r.blocks(2);
    const Values v1 = values(r);
    check("  a click on Riff shows it and switches it on",
          p.getPhraseShownPart() == kRiff && p.isPhrasePartOn(kRiff) && p.isPhrasePartOn(kBass));
    check("  never used: it takes the shown part's own values", sameLine(v1, kRiff, v0, kBass));
    check("  its velocity stays its own", near(r.get(PID::phrParts[kRiff].velocity), 1.0f)
                                          && near(r.get(PID::phrParts[kBass].velocity), 0.9f));
    check("  and its motif", sameMotif(motifOf(p, kRiff), motifOf(p, kBass)));
    bool others = true;
    for (int i = 0; i < kAll; ++i)
        if (i / kOwn != kRiff) others = others && near(v1[static_cast<size_t>(i)], v0[static_cast<size_t>(i)]);
    check("  the other parts' values are untouched", others);

    p.phrasePartClicked(kRiff);
    check("  a click on the shown part switches it off, it stays shown",
          ! p.isPhrasePartOn(kRiff) && p.getPhraseShownPart() == kRiff);
    p.phrasePartClicked(kRiff);
    check("  and on again", p.isPhrasePartOn(kRiff) && p.getPhraseShownPart() == kRiff);

    const Values v2 = values(r);
    p.phrasePartClicked(kBass);
    check("  a click on a playing part only shows it",
          p.getPhraseShownPart() == kBass && sameValues(values(r), v2));

    // Riff gets a line of its own, goes off, and is called again from Bass.
    p.phrasePartClicked(kRiff);
    r.set(PID::phrParts[kRiff].pulses, 11.0f);
    p.phraseDice();
    r.blocks(2);
    const auto riffOwn = motifOf(p, kRiff);
    p.phrasePartClicked(kRiff);   // off
    p.phrasePartClicked(kBass);
    const Values v3 = values(r);
    p.phrasePartClicked(kRiff);
    Values v3on = v3;
    v3on[static_cast<size_t>(kOwn * kRiff)] = 1.0f;
    check("  a used part comes back with its own values",
          p.isPhrasePartOn(kRiff) && sameValues(values(r), v3on) && ! sameOwn(v3, kRiff, v3, kBass));
    check("  and its own motif", sameMotif(motifOf(p, kRiff), riffOwn)
                                 && ! sameMotif(riffOwn, motifOf(p, kBass)));

    // Used, with every value at its default and no motif of its own.
    p.phrasePartClicked(kBass);
    r.on(kStab, true);            // automation
    p.phrasePartClicked(kRiff);   // any click sees what is on
    r.on(kStab, false);
    const Values v4 = values(r);
    p.phrasePartClicked(kStab);
    check("  a part switched on before keeps even its default values",
          p.isPhrasePartOn(kStab) && sameOwn(values(r), kStab, v4, kStab) && ! sameOwn(v4, kStab, v4, kRiff));
    // Never on, but set: keeps what was set.
    r.set(PID::phrParts[kLead].pulses, 13.0f);
    const Values v5 = values(r);
    p.phrasePartClicked(kLead);
    check("  a part with a value of its own keeps it", sameOwn(values(r), kLead, v5, kLead));

    // The layer goes along where it does something for both parts.
    const struct { int from, layer, to, want; } takes[] = {
        { kRiff, PhrLayer::Chord,     kLead, PhrLayer::Chord },  { kRiff, PhrLayer::Answer, kBass, PhrLayer::Answer },
        { kRiff, PhrLayer::Octave,    kStab, PhrLayer::Octave }, { kStab, PhrLayer::Octave, kRiff, PhrLayer::Octave },
        { kStab, PhrLayer::ChordPlus, kRiff, PhrLayer::Off },    { kStab, PhrLayer::Chord,  kRiff, PhrLayer::Off },
        { kStab, PhrLayer::Answer,    kLead, PhrLayer::Off },    { kRiff, PhrLayer::Chord,  kStab, PhrLayer::Off },
        { kLead, PhrLayer::Answer,    kStab, PhrLayer::Off },    { kRiff, PhrLayer::ChordPlus, kStab, PhrLayer::Off },
        { kBass, PhrLayer::ChordPlus, kLead, PhrLayer::ChordPlus },
    };
    bool layers = true;
    for (const auto& t : takes)
    {
        Rig q;
        q.p.setPhraseShownPart(t.from);
        q.on(kBass, false);
        q.p.phrasePartUsed_[kBass].store(false);
        q.on(t.from, true);
        q.set(PID::phrParts[t.from].layer, static_cast<float>(t.layer));
        q.set(PID::phrParts[t.from].pulses, 9.0f);
        q.blocks(2);
        q.p.phrasePartClicked(t.to);
        const bool ok = static_cast<int>(std::lround(q.get(PID::phrParts[t.to].layer))) == t.want
                        && near(q.get(PID::phrParts[t.to].pulses), 9.0f) && q.p.isPhrasePartOn(t.to);
        if (! ok) std::printf("    layer %d from part %d to part %d: %.0f\n", t.layer, t.from, t.to, static_cast<double>(q.get(PID::phrParts[t.to].layer)));
        layers = layers && ok;
    }
    check("  a layer that does nothing for one of the two is not taken over", layers);
}

/** Never clicked, only automated on: it has played, so it is used. */
void usedByAutomation()
{
    for (const bool running : { false, true })
    {
        Rig r;
        setOwnValues(r, kBass);
        r.blocks(2);
        if (running) r.start();
        r.on(kStab, true);
        r.blocks(running ? barBlocks(1) : 3);
        r.on(kStab, false);
        r.blocks(3);
        const Values v = values(r);
        const std::string how = std::string("  on by automation only (") + (running ? "playing" : "stopped") + "): ";
        check(how + "Bass's values differ from Stab's", ! sameOwn(v, kBass, v, kStab));
        r.p.phrasePartClicked(kStab);
        check(how + "a click keeps Stab's values", sameOwn(values(r), kStab, v, kStab) && r.p.isPhrasePartOn(kStab));
    }
}

// ── f ──────────────────────────────────────────────────────────────────────

struct Saved
{
    Values v {};
    std::array<PhraseModel::Motif, 4> m;
    int shown = 0, arp = -1;
};

/** `withStab` false leaves Stab never used. */
Saved makePatch(Rig& r, bool withStab)
{
    for (int i = 0; i < (withStab ? 4 : 3); ++i)
    {
        setOwnValues(r, i);
        r.p.setPhraseShownPart(i);
        r.p.phraseDice();
        r.blocks(2);
    }
    // Set from outside, and still never used.
    if (! withStab) r.set(PID::phrParts[kStab].velocity, 0.4f);
    // The arpeggiator takes Riff, the first one on, and keeps it when Bass joins.
    r.on(kBass, false);
    r.on(kRiff, true);
    r.on(kLead, true);
    r.set(PID::arpMode, 1.0f);
    r.start();
    r.blocks(barBlocks(1));
    r.on(kBass, true);
    r.blocks(barBlocks(1));
    r.stop();
    r.blocks(3);
    r.on(kRiff, true);
    r.on(kLead, false);
    r.on(kStab, false);
    r.p.setPhraseShownPart(kLead);
    r.blocks(3);
    Saved s;
    s.v = values(r);
    for (int i = 0; i < 4; ++i) s.m[static_cast<size_t>(i)] = motifOf(r.p, i);
    s.shown = r.p.getPhraseShownPart();
    s.arp = r.p.phraseParts.getArpPart();
    return s;
}

void dirty(Rig& r)
{
    for (int i = 0; i < 4; ++i)
    {
        r.on(i, i == kStab);
        r.set(PID::phrParts[i].pulses, 2.0f);
        r.set(PID::phrParts[i].rotation, 9.0f);
        r.p.setPhraseShownPart(i);
        r.p.phraseDice();
        r.blocks(2);
    }
    r.p.phraseParts.setArpPart(kStab);
}

void roundTrip()
{
    std::printf("f. Save and load\n");
    for (const bool withStab : { true, false })
    {
        Rig src;
        const Saved s = makePatch(src, withStab);
        bool distinct = true;
        for (int i = 0; i < 4; ++i)
            for (int j = i + 1; j < 4; ++j)
                distinct = distinct && ! sameMotif(s.m[static_cast<size_t>(i)], s.m[static_cast<size_t>(j)])
                           && ! sameOwn(s.v, i, s.v, j);
        check(std::string("  the patch has four different parts") + (withStab ? "" : " (Stab never used)"),
              distinct && s.shown == kLead && s.arp == kRiff && (withStab || s.m[kStab].len == 0));

        const juce::String json = src.p.exportJsonPreset();
        juce::MemoryBlock state;
        src.p.getStateInformation(state);

        for (const bool viaState : { false, true })
        {
            const std::string how = std::string(viaState ? "  state" : "  preset")
                                    + (withStab ? "" : ", Stab unused") + ": ";
            Rig r;
            dirty(r);
            if (viaState) r.p.setStateInformation(state.getData(), static_cast<int>(state.getSize()));
            else check(how + "loads", r.p.importJsonPreset(json));
            r.blocks(3);
            check(how + "the 40 parameters", sameValues(values(r), s.v));
            bool motifs = true;
            for (int i = 0; i < 4; ++i)
                if (! sameMotif(motifOf(r.p, i), s.m[static_cast<size_t>(i)]))
                {
                    std::printf("    motif of part %d differs\n", i);
                    motifs = false;
                }
            check(how + "the four motifs", motifs);
            check(how + "the shown part", r.p.getPhraseShownPart() == s.shown);
            check(how + "the arp's part", r.p.phraseParts.getArpPart() == s.arp);
            check(how + "Stab " + (withStab ? "is used" : "is still never used"),
                  r.p.isPhrasePartUsed(kStab) == withStab);
            if (! withStab)
            {
                Values v = values(r);
                r.p.phrasePartClicked(kStab);
                // Lead's layer aside, which Stab has not (section e).
                for (int k = 0; k < kOwn; ++k)
                    if (PID::phrParts[kLead].all()[static_cast<size_t>(k)] == PID::phrParts[kLead].layer
                        && ! PhrLayer::works(static_cast<int>(std::lround(v[static_cast<size_t>(kOwn * kLead + k)])), kStab))
                        v[static_cast<size_t>(kOwn * kLead + k)] = static_cast<float>(PhrLayer::Off);
                check(how + "a click on Stab takes over the shown part",
                      sameLine(values(r), kStab, v, kLead) && sameMotif(motifOf(r.p, kStab), s.m[kLead]));
                r.p.phrasePartClicked(kStab);
            }
            // The arp takes the saved part again, though Bass is on too.
            r.on(kRiff, true);
            r.on(kBass, true);
            r.on(kStab, false);
            r.set(PID::arpMode, 1.0f);
            r.ev.clear();
            r.start();
            r.blocks(barBlocks(2));
            check(how + "playing, the arp has Riff's line",
                  countOns(r.ev, [](const Ev& e) { return e.strand == mainStrand(kBass); }) > 0
                  && countOns(r.ev, [](const Ev& e) { return e.strand == mainStrand(kRiff); }) == 0
                  && countOns(r.ev, [](const Ev& e) { return e.strand == -1; }) > 0);
        }
    }
}

/** A state saved after other loads says what the session is now: an arp part
 *  from an earlier state load must not ride along in it. */
void arpPartAfterLoads()
{
    Rig src;
    const Saved s = makePatch(src, true);
    juce::MemoryBlock state;
    src.p.getStateInformation(state);
    Rig r;
    r.p.setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    r.blocks(3);
    check("  the state's arp part is restored", s.arp == kRiff && r.p.phraseParts.getArpPart() == kRiff);
    r.p.resetParametersToDefaults();   // Init: no arp part
    r.blocks(3);
    check("  Init forgets it", r.p.phraseParts.getArpPart() == -1);
    juce::MemoryBlock after;
    r.p.getStateInformation(after);
    Rig back;
    back.p.setStateInformation(after.getData(), static_cast<int>(after.getSize()));
    back.blocks(3);
    std::printf("    arp part after state load, Init, save, load: %d\n", back.p.phraseParts.getArpPart());
    check("  a state saved after Init carries no arp part", back.p.phraseParts.getArpPart() == -1);
}

// ── g ──────────────────────────────────────────────────────────────────────

/** What one part of the one-part sequencer was set to. */
struct Old
{
    int layer = PhrLayer::Answer, len = 1, pulses = 11, rotation = 5;
    float slide = 0.62f, variation = 0.26f, evolve = 0.93f;
    int octave = 1;   // Step's, which that version's part played at

    bool is(Rig& r, int part) const
    {
        const auto& id = PID::phrParts[part];
        return near(r.get(id.layer), static_cast<float>(layer)) && near(r.get(id.len), static_cast<float>(len))
            && near(r.get(id.pulses), static_cast<float>(pulses)) && near(r.get(id.rotation), static_cast<float>(rotation))
            && near(r.get(id.slide), slide) && near(r.get(id.variation), variation) && near(r.get(id.evolve), evolve)
            && near(r.get(id.octave), static_cast<float>(octave));
    }
};

bool atDefaults(Rig& r, int part)
{
    bool ok = true;
    for (int k = 1; k < kOwn; ++k)
    {
        auto* par = r.p.getValueTreeState().getParameter(PID::phrParts[part].all()[static_cast<size_t>(k)]);
        ok = ok && near(par->getValue(), par->getDefaultValue());
    }
    return ok;
}

void checkOldLoad(const std::string& how, Rig& r, int named, const Old& o, const PhraseModel::Motif& motif)
{
    bool on = true, others = true;
    for (int i = 0; i < 4; ++i)
    {
        on = on && r.p.isPhrasePartOn(i) == (i == named);
        if (i != named)
            others = others && atDefaults(r, i) && motifOf(r.p, i).len == 0;
    }
    check(how + "only the named part is on", on);
    check(how + "it has the old values", o.is(r, named));
    check(how + "and the old motif", sameMotif(motifOf(r.p, named), motif));
    check(how + "the others: defaults, empty motifs", others);
    check(how + "the named part is shown", r.p.getPhraseShownPart() == named);
}

void oldFiles()
{
    std::printf("g. Files of the one-part sequencer\n");
    // A motif made for Bass, whatever part the file names.
    Rig src;
    src.p.phraseDice();
    src.blocks(2);
    const auto motif = motifOf(src.p, kBass);
    const juce::var exported = juce::JSON::parse(src.p.exportJsonPreset());
    const juce::var motifVar = exported.getProperty("phraseSeq", {}).getProperty("motif", {});
    juce::MemoryBlock fresh;
    src.p.getStateInformation(fresh);
    check("  the motif to carry is a diced one", motif.len > 0 && motifVar.isObject());

    static const char* const kOld[] = { "phr_part", "phr_layer", "phr_slide", "phr_len",
                                        "phr_pulses", "phr_rotation", "phr_variation", "phr_evolve" };
    const Old o;
    {
        // APVTS saves a node without a value for a parameter at its default.
        auto xml = juce::AudioProcessor::getXmlFromBinary(fresh.getData(), static_cast<int>(fresh.getSize()));
        for (int i = 0; i < kAll; ++i)
            if (auto* node = xml->getChildByAttribute("id", pidAt(i))) xml->removeChildElement(node, true);
        for (const char* id : kOld) xml->createNewChildElement("PARAM")->setAttribute("id", id);
        juce::MemoryBlock old;
        juce::AudioProcessor::copyXmlToBinary(*xml, old);
        Rig r, def;
        dirty(r);
        r.p.setStateInformation(old.getData(), static_cast<int>(old.getSize()));
        r.blocks(3);
        const auto& ids = PID::phrParts[kBass];
        bool defaults = true;
        for (const char* id : ids.all())
            if (id != ids.on) defaults = defaults && near(r.get(id), def.get(id));
        check("  a state with values left out at their default gives Bass the defaults", defaults);
    }
    // Ext as v3.2.0-beta.0 has it, the 7's switch over a triad; and as one
    // choice, whose entries were 3, 5, 6, 7, 9 and 11, each with what it had on.
    const struct { const char* what; const char* id; const char* value; int want; } exts[] = {   // want: 3 5 6 7 9 11 from the lowest bit
        { "phr_ext7 on",           "phr_ext7", "1.0", 0b001011 }, { "phr_ext7 off",           "phr_ext7", "0.0", 0b000011 },
        { "phr_ext7 at default",   "phr_ext7", nullptr, 0b000011 }, { "no Ext at all",        nullptr, nullptr, 0b000011 },
        { "phr_ext 3",             "phr_ext", "0.0", 0b000011 }, { "phr_ext 5",               "phr_ext", "1.0", 0b000010 },
        { "phr_ext 6",             "phr_ext", "2.0", 0b000111 }, { "phr_ext 7",               "phr_ext", "3.0", 0b001011 },
        { "phr_ext 9",             "phr_ext", "4.0", 0b011011 }, { "phr_ext 11",              "phr_ext", "5.0", 0b111011 },
        { "phr_ext at default",    "phr_ext", nullptr, 0b000011 },
    };
    for (const auto& e : exts)
    {
        auto xml = juce::AudioProcessor::getXmlFromBinary(fresh.getData(), static_cast<int>(fresh.getSize()));
        for (const auto& tone : PhrExt::kTones)
            if (auto* node = xml->getChildByAttribute("id", tone.id)) xml->removeChildElement(node, true);
        if (e.id != nullptr)
        {
            auto* node = xml->createNewChildElement("PARAM");
            node->setAttribute("id", e.id);
            if (e.value != nullptr) node->setAttribute("value", e.value);
        }
        juce::MemoryBlock old;
        juce::AudioProcessor::copyXmlToBinary(*xml, old);
        Rig r;
        for (int i = 0; i < PhrExt::kCount; ++i) r.set(PhrExt::kTones[i].id, (e.want >> i) & 1 ? 0.0f : 1.0f);
        r.blocks(3);
        r.p.setStateInformation(old.getData(), static_cast<int>(old.getSize()));
        r.blocks(3);
        juce::MemoryBlock again;
        r.p.getStateInformation(again);
        const auto saved = juce::AudioProcessor::getXmlFromBinary(again.getData(), static_cast<int>(again.getSize()));
        int got = 0;
        for (int i = 0; i < PhrExt::kCount; ++i) got |= r.get(PhrExt::kTones[i].id) > 0.5f ? 1 << i : 0;
        check(std::string("  a state with ") + e.what, got == e.want && saved->getChildByAttribute("id", "phr_ext") == nullptr);
    }

    for (int named = 0; named < 4; ++named)
    {
        const std::string part = PhrPart::kEntries[named].key;
        // Preset.
        {
            auto parsed = juce::JSON::parse(juce::JSON::toString(exported));
            auto* ph = parsed.getProperty("phraseSeq", {}).getDynamicObject();
            ph->removeProperty("parts");
            ph->removeProperty("arpPart");
            ph->removeProperty("octave");
            parsed.getProperty("sequencer", {}).getDynamicObject()->setProperty("octaveShift", SeqOctave::kEntries[o.octave].key);
            ph->setProperty("part", juce::String(part));
            ph->setProperty("layer", PhrLayer::kEntries[o.layer].key);
            ph->setProperty("slide", o.slide);
            ph->setProperty("len", PhrLen::kEntries[o.len].key);
            ph->setProperty("pulses", o.pulses);
            ph->setProperty("rotation", o.rotation);
            ph->setProperty("variation", o.variation);
            ph->setProperty("evolve", o.evolve);
            ph->setProperty("motif", motifVar);
            Rig r;
            dirty(r);
            const bool loaded = r.p.importJsonPreset(juce::JSON::toString(parsed));
            r.blocks(3);
            check("  preset " + part + ": loads", loaded);
            checkOldLoad("  preset " + part + ": ", r, named, o, motif);
        }
        // State.
        for (const bool withMotif : { true, false })
        {
            auto xml = juce::AudioProcessor::getXmlFromBinary(fresh.getData(), static_cast<int>(fresh.getSize()));
            int removed = 0;
            for (int i = 0; i < kAll; ++i)
                if (auto* node = xml->getChildByAttribute("id", pidAt(i)))
                { xml->removeChildElement(node, true); ++removed; }
            const double vals[] = { double(named), double(o.layer), double(o.slide), double(o.len),
                                    double(o.pulses), double(o.rotation), double(o.variation), double(o.evolve) };
            for (int i = 0; i < 8; ++i)
            {
                auto* node = xml->createNewChildElement("PARAM");
                node->setAttribute("id", kOld[i]);
                node->setAttribute("value", vals[i]);
            }
            if (auto* node = xml->getChildByAttribute("id", PID::seqOctave)) xml->removeChildElement(node, true);
            auto* octNode = xml->createNewChildElement("PARAM");
            octNode->setAttribute("id", PID::seqOctave);
            octNode->setAttribute("value", o.octave);
            for (const char* a : { "phraseMotifs", "phraseShownPart", "phraseArpPart" })
                xml->removeAttribute(a);
            if (withMotif) xml->setAttribute("phraseMotif", juce::JSON::toString(motifVar, true));
            juce::MemoryBlock old;
            juce::AudioProcessor::copyXmlToBinary(*xml, old);

            Rig r;
            dirty(r);
            r.p.setStateInformation(old.getData(), static_cast<int>(old.getSize()));
            r.blocks(3);
            const std::string how = "  state " + part + (withMotif ? "" : " without motif") + ": ";
            check(how + "the old state was built from 40 nodes", removed == kAll);
            checkOldLoad(how, r, named, o, withMotif ? motif : PhraseModel::Motif {});

            juce::MemoryBlock again;
            r.p.getStateInformation(again);
            auto saved = juce::AudioProcessor::getXmlFromBinary(again.getData(), static_cast<int>(again.getSize()));
            bool noOld = true;
            for (const char* id : kOld)
                if (auto* node = saved->getChildByAttribute("id", id))
                {
                    noOld = false;
                    std::printf("    still there: %s value %s\n", id,
                                node->getStringAttribute("value").toRawUTF8());
                }
            check(how + "saved again: none of the 8 old nodes",
                  noOld && saved->getChildByAttribute("id", PID::phrParts[named].on) != nullptr);
            if (saved->hasAttribute("phraseMotif"))
                std::printf("    note: the one-part attribute phraseMotif is saved again too\n");
            // And that state loads as it stands.
            Rig back;
            dirty(back);
            back.p.setStateInformation(again.getData(), static_cast<int>(again.getSize()));
            back.blocks(3);
            check(how + "saved again, loads the same",
                  back.p.isPhrasePartOn(named) && o.is(back, named)
                  && sameMotif(motifOf(back.p, named), withMotif ? motif : PhraseModel::Motif {}));
        }
    }
}

// ── h ──────────────────────────────────────────────────────────────────────

void arpeggiator()
{
    std::printf("h. The arpeggiator takes one part's line\n");
    Rig r;
    for (int i = 0; i < 4; ++i)
    {
        r.on(i, true);
        r.set(PID::phrParts[i].pulses, 8.0f);
    }
    r.set(PID::seqGate, 1.0f);
    r.set(PID::arpMode, 1.0f);
    r.start();

    int maxArpVoices = 0;
    /** Two bars; which parts' main lines were heard raw, and the arp's notes. */
    auto phase = [&](const std::string& name, const std::array<bool, 4>& raw, bool arp)
    {
        const auto from = r.ev.size();
        for (int b = 0; b < barBlocks(2); ++b)
        {
            r.blocks(1);
            maxArpVoices = std::max(maxArpVoices, r.sounding(-1));
        }
        const std::vector<Ev> seen(r.ev.begin() + static_cast<long>(from), r.ev.end());
        std::array<int, 4> n {};
        for (int i = 0; i < 4; ++i)
            n[static_cast<size_t>(i)] = countOns(seen, [i](const Ev& e) { return e.strand == mainStrand(i); });
        const int arps = countOns(seen, [](const Ev& e) { return e.strand == -1; });
        std::printf("    %s: raw %d %d %d %d, arp %d\n", name.c_str(), n[0], n[1], n[2], n[3], arps);
        bool ok = true;
        for (int i = 0; i < 4; ++i)
            ok = ok && (n[static_cast<size_t>(i)] > 0) == raw[static_cast<size_t>(i)];
        check("  " + name + ": the raw lines", ok);
        check("  " + name + (arp ? ": the arpeggio plays" : ": no arpeggio"), arp ? arps > 4 : arps == 0);
    };
    /** After one block, the part's voices are gone. */
    auto ended = [&](int part, const std::string& what)
    {
        r.blocks(1);
        check("  " + what + ": no voice of it sounds on", r.sounding(mainStrand(part)) == 0);
    };

    phase("all four on: the arp has Bass", { false, true, true, true }, true);
    r.on(kRiff, false);
    ended(kRiff, "Riff off");
    r.on(kRiff, true);
    phase("Riff off and on: still Bass", { false, true, true, true }, true);

    // Switch off where Riff, about to be taken, is sounding.
    for (int i = 0; i < 400 && r.sounding(mainStrand(kRiff)) == 0; ++i) r.blocks(1);
    check("  Riff sounds as Bass goes off", r.sounding(mainStrand(kRiff)) > 0);
    r.on(kBass, false);
    r.blocks(1);
    check("  Bass off: neither Bass's nor the new line's voices sound raw",
          r.soundingPart(kBass) == 0 && r.sounding(mainStrand(kRiff)) == 0);
    phase("Bass off: the arp has Riff", { false, false, true, true }, true);
    r.on(kBass, true);
    phase("Bass back: the arp keeps Riff", { true, false, true, true }, true);
    r.on(kRiff, false);
    ended(kRiff, "Riff (the arp's) off");
    phase("Riff off: the arp has Bass", { false, false, true, true }, true);
    r.on(kBass, false);
    ended(kBass, "Bass off");
    phase("then Lead", { false, false, false, true }, true);
    r.on(kLead, false);
    ended(kLead, "Lead off");
    phase("then Stab", { false, false, false, false }, true);
    r.on(kStab, false);
    ended(kStab, "Stab off");
    r.blocks(barBlocks(1));
    phase("none on", { false, false, false, false }, false);
    check("  none on: nothing sounds", r.soundingAll() == 0);
    r.on(kLead, true);
    phase("Lead on: the arp has it", { false, false, false, false }, true);
    check("  one arpeggio note at a time", maxArpVoices == 1);
    r.stop();
    r.blocks(5);
    check("  after STOP no voice hangs", r.soundingAll() == 0);

    // Switching the arp on ends only the line it takes.
    Rig on;
    for (int i = 0; i < 4; ++i) on.on(i, true);
    on.set(PID::seqGate, 1.0f);
    on.start();
    on.blocks(barBlocks(1));
    for (int i = 0; i < 800 && (on.sounding(9) == 0 || on.sounding(10) + on.sounding(11) + on.sounding(12) == 0); ++i)
        on.blocks(1);
    const std::array<int, 4> before { on.sounding(9), on.sounding(10), on.sounding(11), on.sounding(12) };
    const auto mark = on.ev.size();
    on.set(PID::arpMode, 1.0f);
    on.blocks(1);
    bool othersKept = true;
    for (int i = 1; i < 4; ++i)
    {
        const bool offInBlock = std::any_of(on.ev.begin() + static_cast<long>(mark), on.ev.end(),
            [i](const Ev& e) { return ! e.on && e.strand == mainStrand(i); });
        if (! offInBlock) othersKept = othersKept && on.sounding(mainStrand(i)) >= before[static_cast<size_t>(i)];
    }
    check("  arp switched on: Bass and another part sounded",
          before[0] > 0 && before[1] + before[2] + before[3] > 0);
    check("  Bass's voices end, the other parts' sound on", on.sounding(9) == 0 && othersKept);
}
/** The session log has the note-off of a note the arpeggiator takes away:
 *  when it is switched on, and when it moves to another part. */
void arpTakesLogged()
{
    Rig r;
    for (int i = 0; i < 4; ++i) r.on(i, true);
    r.set(PID::seqGate, 1.0f);
    r.record();
    r.start();
    r.blocks(barBlocks(1));
    const auto open = [&](int part)
    { return leftSounding(r.logged, [part](int s) { return s == mainStrand(part); }); };
    for (int i = 0; i < 800 && open(kBass) == 0; ++i) r.blocks(1);
    check("  log: Bass has a note open before the arp is switched on", open(kBass) > 0);
    r.set(PID::arpMode, 1.0f);
    r.blocks(1);
    check("  log: switching the arp on logs that note's off", open(kBass) == 0);
    r.blocks(barBlocks(1));
    for (int i = 0; i < 800 && r.sounding(mainStrand(kRiff)) == 0; ++i) r.blocks(1);
    check("  log: Riff has a note open before the arp moves to it", open(kRiff) > 0);
    r.on(kBass, false);
    r.blocks(1);
    check("  log: the arp moving to Riff logs that note's off", open(kRiff) == 0);
    r.blocks(barBlocks(1));
    r.stop();
    r.blocks(5);
    check("  log: nothing is left open at the end", leftSounding(r.logged, [](int) { return true; }) == 0);
    r.p.eventLogEnabled_.store(false);
}

// ── i ──────────────────────────────────────────────────────────────────────

/** Two bars of all four parts, every one with a layer, at these octaves. */
std::vector<Ev> octaveRun(const std::array<int, 4>& oct, int stepOct)
{
    Rig r;
    r.set(PID::seqOctave, static_cast<float>(stepOct));
    for (int i = 0; i < 4; ++i)
    {
        const auto& id = PID::phrParts[i];
        r.on(i, true);
        r.set(id.layer, static_cast<float>(i == kStab ? PhrLayer::Octave : PhrLayer::Chord));
        r.set(id.pulses, static_cast<float>(5 + i));
        r.set(id.octave, static_cast<float>(oct[static_cast<size_t>(i)]));
        r.p.phraseParts.part(i).dice(r.p.phraseConfigFromParams(i), 0x0c7a0000u + static_cast<std::uint32_t>(i));
    }
    r.start();
    r.blocks(barBlocks(2));
    return r.ev;
}

void octaves()
{
    std::printf("i. Each part's own octave\n");
    const auto partOf = [](const std::vector<Ev>& ev, int part)
    { return pick(ev, [part](const Ev& e) { return isOf(e.strand, part); }); };

    const std::array<int, 4> level { 2, 2, 2, 2 };
    const auto flat = octaveRun(level, 2);
    for (int i = 0; i < 4; ++i)
        for (const int oct : { 0, 1, 3, 4 })
        {
            auto at = level;
            at[static_cast<size_t>(i)] = oct;
            const auto run = octaveRun(at, 2);
            bool moved = true, others = true;
            for (int j = 0; j < 4; ++j)
            {
                auto want = partOf(flat, j);
                if (j == i) for (auto& e : want) e.note += 12 * (oct - 2);
                std::sort(want.begin(), want.end());
                const bool same = ! want.empty() && partOf(run, j) == want;
                (j == i ? moved : others) = (j == i ? moved : others) && same;
            }
            const std::string how = std::string("  ") + PhrPart::kEntries[i].label + " " + SeqOctave::kEntries[oct].label + ": ";
            check(how + "line and layer move by it", moved);
            check(how + "the other three stay", others);
        }
    check("  Step's octave moves no part", octaveRun(level, 4) == flat);

    // Phrase -> Step -> From Step -> Undo. What Step plays is what the part
    // played, whatever the two octaves are, and the pattern comes back as it
    // does at 0/0, moved by the part's octave (the analysis itself may name a
    // step differently; that is the same at every octave).
    struct Trip { std::vector<int> phrase, step, back, undone; int stepOct = -1, backOct = -1, undoneOct = -1, redoneOct = -1; };
    const auto trip = [](int part, int partOct, int stepOct, std::uint32_t seed, bool moveStepAfter, bool keepUnheard = false)
    {
        Rig r;
        r.set(PID::seqOctave, static_cast<float>(stepOct));
        for (int i = 0; i < 4; ++i) r.on(i, i == part);
        r.p.setPhraseShownPart(part);
        r.set(PID::phrParts[part].pulses, 8.0f);
        r.set(PID::phrParts[part].octave, static_cast<float>(partOct));
        r.p.phraseParts.part(part).dice(r.p.phraseConfigFromParams(part), seed);
        r.blocks(3);
        const auto notes = [&](int strand)
        {
            r.ev.clear();
            r.start();
            r.blocks(barBlocks(1) - 1);
            r.stop();
            r.blocks(3);
            std::vector<int> v;
            for (const auto& e : r.ev) if (e.on && e.strand == strand) v.push_back(e.note);
            return v;
        };
        const auto engine = [&](int e) { r.set(PID::seqEngine, static_cast<float>(e)); r.blocks(2); };
        const auto partOctave = [&] { return static_cast<int>(r.get(PID::phrParts[part].octave)); };
        Trip t;
        // Stopped, the view is the bar playback starts on: the one heard.
        t.phrase = notes(mainStrand(part));
        engine(SeqEngine::Step);
        t.step = notes(-1);
        t.stepOct = static_cast<int>(r.get(PID::seqOctave));
        if (moveStepAfter) r.set(PID::seqOctave, static_cast<float>(t.stepOct == 4 ? 3 : t.stepOct + 1));
        if (! r.p.phraseFromSteps()) return t;
        t.backOct = partOctave();
        engine(SeqEngine::Phrase);
        if (keepUnheard) r.p.phraseKeep();   // not played since From Step: nothing to keep
        else t.back = notes(mainStrand(part));
        r.p.phraseUndo();
        t.undoneOct = partOctave();
        r.blocks(2);
        t.undone = notes(mainStrand(part));
        r.p.phraseUndo();
        t.redoneOct = partOctave();
        return t;
    };
    const auto movedBy = [](std::vector<int> v, int octs) { for (int& n : v) n += 12 * octs; return v; };
    const auto line = [](const char* what, const std::vector<int>& v)
    { std::printf("    %-7s", what); for (int n : v) std::printf(" %d", n); std::printf("\n"); };
    for (const int part : { kBass, kRiff, kLead })
        for (const std::uint32_t seed : { 2u, 0x57e90000u })
        {
            const auto level0 = trip(part, 2, 2, seed, false);
            for (const auto& [partOct, stepOct] : std::vector<std::pair<int, int>> {
                     { 3, 2 }, { 4, 2 }, { 1, 2 }, { 0, 2 }, { 1, 3 }, { 4, 0 }, { 2, 4 } })
            {
                const auto t = trip(part, partOct, stepOct, seed, false);
                const std::string how = std::string("  ") + PhrPart::kEntries[part].label + " at " + SeqOctave::kEntries[partOct].label
                                        + ", Step at " + SeqOctave::kEntries[stepOct].label + ", seed " + std::to_string(seed) + ": ";
                const bool same = t.phrase.size() > 4 && t.step == t.phrase;
                const bool back = t.back == movedBy(level0.back, partOct - 2) && t.phrase == movedBy(level0.phrase, partOct - 2);
                if (! same || ! back) { line("phrase", t.phrase); line("step", t.step); line("back", t.back); line("at 0", level0.back); }
                check(how + "Step sounds the same and has the part's octave", same && t.stepOct == partOct);
                check(how + "From Step brings it back at its pitch", back && t.backOct == partOct);
                check(how + "Undo brings the motif back as it was", t.undone == t.phrase && t.undoneOct == partOct);
            }
        }
    {
        const auto t = trip(kBass, 4, 2, 2u, true);   // Step's octave moved before From Step
        check("  Step moved to +1: From Step takes it", t.backOct == 3);
        check("  Step moved to +1: Undo brings motif and octave back", t.undone == t.phrase && t.undoneOct == 4);
        check("  Step moved to +1: a second Undo redoes both", t.redoneOct == 3);
        const auto k = trip(kBass, 4, 2, 2u, true, true);
        check("  Step moved to +1: a Keep with nothing heard leaves Undo as it was", k.undone == k.phrase && k.undoneOct == 4);
    }

    // Files from when the parts shared Step's octave: Bass and Lead in use
    // (Lead off), Riff and Stab never.
    Rig src;
    src.set(PID::seqOctave, 3.0f);
    src.p.phraseDice();
    src.blocks(2);
    src.p.phrasePartClicked(kLead);
    src.p.phrasePartClicked(kLead);   // off again
    src.blocks(2);
    auto json = juce::JSON::parse(src.p.exportJsonPreset());
    auto* ph = json.getProperty("phraseSeq", {}).getDynamicObject();
    ph->removeProperty("octave");
    for (const char* key : { "bass", "lead" })
        ph->getProperty("parts").getProperty(key, {}).getDynamicObject()->removeProperty("octave");
    juce::MemoryBlock now;
    src.p.getStateInformation(now);
    auto xml = juce::AudioProcessor::getXmlFromBinary(now.getData(), static_cast<int>(now.getSize()));
    int removed = 0;
    for (const auto& id : PID::phrParts)
        if (auto* node = xml->getChildByAttribute("id", id.octave)) { xml->removeChildElement(node, true); ++removed; }
    juce::MemoryBlock old;
    juce::AudioProcessor::copyXmlToBinary(*xml, old);
    check("  the old state was built from 4 octave nodes", removed == 4);
    if (auto* node = xml->getChildByAttribute("id", PID::seqOctave)) node->removeAttribute("value");
    juce::MemoryBlock noValue;
    juce::AudioProcessor::copyXmlToBinary(*xml, noValue);
    {
        Rig r;
        r.p.setStateInformation(noValue.getData(), static_cast<int>(noValue.getSize()));
        r.blocks(3);
        check("  a Step octave saved without a value is 0, for the parts too",
              near(r.get(PID::seqOctave), 2.0f) && near(r.get(PID::phrParts[kBass].octave), 2.0f));
    }
    for (const bool viaState : { false, true })
    {
        const std::string how = viaState ? "  shared octave, state: " : "  shared octave, preset: ";
        Rig r;
        dirty(r);
        for (const auto& id : PID::phrParts) r.set(id.octave, 0.0f);
        if (viaState) r.p.setStateInformation(old.getData(), static_cast<int>(old.getSize()));
        else check(how + "loads", r.p.importJsonPreset(juce::JSON::toString(json)));
        r.blocks(3);
        const auto oct = [&](int i) { return static_cast<int>(r.get(PID::phrParts[i].octave)); };
        std::printf("    octaves %d %d %d %d\n", oct(0), oct(1), oct(2), oct(3));
        check(how + "Bass and Lead take it", oct(kBass) == 3 && oct(kLead) == 3);
        check(how + "Riff and Stab are still never used, at 0",
              oct(kRiff) == 2 && oct(kStab) == 2 && ! r.p.isPhrasePartUsed(kRiff) && ! r.p.isPhrasePartUsed(kStab));
        r.p.phrasePartClicked(kRiff);
        check(how + "Riff, clicked, takes the shown part's", oct(kRiff) == oct(r.p.getPhraseShownPart()) && oct(kRiff) == 3);
    }
}

/** An engine switch ends the old sequencer's notes, not the arpeggio's. */
void switchKeepsArpNote()
{
    for (const int to : { SeqEngine::Phrase, SeqEngine::Gen })
    {
        Rig r;
        r.set(PID::seqEngine, static_cast<float>(SeqEngine::Step));
        r.blocks(2);
        {
            const juce::ScopedLock sl(r.p.getCallbackLock());
            auto& st = r.p.getStepSequencer();
            st.setNumSteps(16);
            for (int i = 0; i < 16; ++i) { st.setStepNote(i, 57); st.setStepEnabled(i, true); }
        }
        r.set(PID::seqSteps, 16.0f);
        r.set(PID::arpMode, 1.0f);
        r.start();
        r.blocks(barBlocks(1));
        // Just after an arpeggio note has started.
        const auto arpOn = [&](size_t from)
        { return std::any_of(r.ev.begin() + static_cast<long>(from), r.ev.end(),
                             [](const Ev& e) { return e.on && e.strand == -1; }); };
        bool started = false;
        for (int i = 0; i < 800 && ! started; ++i)
        {
            const auto mark = r.ev.size();
            r.blocks(1);
            started = arpOn(mark) && r.sounding(-1) > 0;
        }
        const std::string how = std::string("  Step -> ") + (to == SeqEngine::Phrase ? "Phrase" : "Gen")
                                + " with the arp on: ";
        check(how + "an arpeggio note has just started", started);
        const auto mark = r.ev.size();
        r.set(PID::seqEngine, static_cast<float>(to));
        r.blocks(1);
        const bool newNote = arpOn(mark);
        check(how + "its voice sounds on", r.sounding(-1) > 0 && ! newNote);
        r.blocks(barBlocks(1));
        r.stop();
        r.blocks(5);
        check(how + "after STOP no voice hangs", r.soundingAll() == 0);
    }
}
// ── j ──────────────────────────────────────────────────────────────────────

/** All four parts over four bars, each with the Octave layer and a motif of a
 *  fixed seed, at the given velocities. */
std::vector<Ev> velocityRun(const std::array<float, 4>& vel, bool arp, std::vector<Ev>* logged = nullptr)
{
    Rig r;
    for (int i = 0; i < 4; ++i)
    {
        r.on(i, true);
        r.set(PID::phrParts[i].layer, PhrLayer::Octave);
        r.set(PID::phrParts[i].velocity, vel[static_cast<size_t>(i)]);
        r.p.phraseParts.part(i).dice(r.p.phraseConfigFromParams(i), 0x5eed1234u + static_cast<unsigned>(i));
    }
    if (arp) r.set(PID::arpMode, 1.0f);
    r.blocks(2);
    r.ev.clear();
    if (logged) r.record();
    r.start();
    r.blocks(barBlocks(4));
    if (logged) *logged = r.logged;
    return r.ev;
}

void velocities()
{
    std::printf("j. Velocity\n");
    const std::array<float, 4> full { 1.0f, 1.0f, 1.0f, 1.0f }, some { 0.5f, 1.0f, 0.25f, 0.0f };
    // `b` is `a` with every note-on's velocity times its part's.
    auto scaled = [&](const std::vector<Ev>& a, const std::vector<Ev>& b, int arpPart)
    {
        if (a.size() != b.size() || a.empty()) return false;
        for (size_t i = 0; i < a.size(); ++i)
        {
            Ev want = a[i];
            int part = want.strand == -1 ? arpPart : -1;
            for (int p = 0; p < 4; ++p) if (isOf(want.strand, p)) part = p;
            if (part < 0) return false;
            if (want.on) want.vel *= some[static_cast<size_t>(part)];
            if (! (want == b[i]))
            {
                std::printf("    event %zu: strand %d vel %.4f, expected %.4f\n", i, b[i].strand, b[i].vel, want.vel);
                return false;
            }
        }
        return true;
    };
    const auto plain = velocityRun(full, false);
    std::vector<Ev> logged;
    const auto turned = velocityRun(some, false, &logged);
    for (int i = 0; i < 4; ++i)
        check("  part " + std::to_string(i) + " plays its line and its layer",
              countOns(plain, [i](const Ev& e) { return e.strand == mainStrand(i); }) > 4
              && countOns(plain, [i](const Ev& e) { return isLayerOf(e.strand, i); }) > 4);
    check("  each part's notes, layer included, are struck by its own velocity", scaled(plain, turned, -1));
    check("  the session log has the velocities heard",
          ! logged.empty() && pick(logged, [](const Ev& e) { return e.on; }).size()
                                  == pick(turned, [](const Ev& e) { return e.on; }).size()
          && std::equal(logged.begin(), logged.end(), turned.begin(), turned.end(), [](const Ev& a, const Ev& b)
                        { return a.on == b.on && a.note == b.note && a.strand == b.strand && (! a.on || a.vel == b.vel); }));
    const auto arpPlain = velocityRun(full, true), arpTurned = velocityRun(some, true);
    check("  the arpeggio of Bass has Bass's",
          countOns(arpPlain, [](const Ev& e) { return e.strand == -1; }) > 4 && scaled(arpPlain, arpTurned, kBass));

    // Gen: what the strand ids make of the note-ons, S1 untouched.
    {
        Rig r;
        r.set(PID::gen2Velocity, 0.8f);
        r.set(PID::gen3Velocity, 0.6f);
        r.set(PID::gen4Velocity, 0.4f);
        r.set(PID::gen5Velocity, 0.2f);
        r.blocks(2);
        auto& ev = r.p.internalNoteEvents_;
        ev.clear();
        for (int s : { 1, 0, 1, 2, 3, 4, -1, StrandId::ComputerKeyboard })
        {
            VoiceEvent e;
            e.strandId = s;
            e.velocity = 0.5f;
            ev.push_back(e);
        }
        VoiceEvent off;
        off.type = VoiceEvent::Type::NoteOff;
        off.strandId = 1;
        off.velocity = 0.5f;
        ev.push_back(off);
        r.p.scaleLineVelocities(1);
        const float want[] = { 0.5f, 0.5f, 0.4f, 0.3f, 0.2f, 0.1f, 0.5f, 0.5f, 0.5f };
        bool ok = ev.size() == std::size(want);
        for (size_t i = 0; ok && i < ev.size(); ++i) ok = near(ev[i].velocity, want[i]);
        check("  Gen: S2 to S5 by their Vel; S1, other lines, note-offs and earlier events untouched", ok);
        ev.clear();
    }
    {
        Rig r;
        r.set(PID::seqEngine, SeqEngine::Gen);
        for (const char* id : { PID::gen2Enable, PID::gen3Enable, PID::gen4Enable, PID::gen5Enable }) r.set(id, 1.0f);
        for (const char* id : { PID::gen2Velocity, PID::gen4Velocity }) r.set(id, 0.0f);
        r.start();
        r.blocks(barBlocks(6));
        bool ok = true;
        for (int s = 0; s < 5; ++s)
        {
            const auto ons = pick(r.ev, [s](const Ev& e) { return e.on && e.strand == s; });
            ok = ok && ! ons.empty();
            for (const auto& e : ons) ok = ok && (s == 1 || s == 3 ? e.vel == 0.0f : e.vel > 0.0f);
        }
        check("  Gen playing: S2 and S4 at 0 %, the others struck as before", ok);
        check("  and only the others sound", r.sounding(1) + r.sounding(3) == 0);
    }

    // At 0 a part is silent whatever the patch makes of velocity, and leaves the
    // others alone, with one voice too.
    for (const float amount : { 0.0f, 1.0f })
        for (const float voices : { 0.0f, 4.0f })
        {
            auto run = [&](bool withStab, bool withRiff, bool sounds)
            {
                Rig r;
                r.set(PID::velAmt, amount);
                r.set(PID::voiceCount, voices);
                r.on(kStab, withStab);
                r.on(kRiff, withRiff);
                for (int part : { kBass, kStab, kRiff })
                {
                    r.set(PID::phrParts[part].layer, PhrLayer::Octave);
                    r.set(PID::phrParts[part].slide, 1.0f);
                    r.set(PID::phrParts[part].pulses, 9.0f);
                    if (part != kBass) r.set(PID::phrParts[part].velocity, sounds ? 1.0f : 0.004f);
                    r.p.phraseParts.part(part).dice(r.p.phraseConfigFromParams(part), 77u + static_cast<unsigned>(part));
                }
                r.blocks(2);
                r.start();
                std::vector<std::pair<int, int>> heard;   // source and note of every voice held, block by block
                for (int b = 0; b < barBlocks(4); ++b)
                {
                    r.blocks(1);
                    for (int i = 0; i < VoiceManager::MAX_VOICES; ++i)
                        if (r.p.voiceManager.voices[static_cast<size_t>(i)].isActive() && ! r.p.voiceManager.voices[static_cast<size_t>(i)].isReleasing())
                            heard.push_back({ r.p.voiceManager.voiceSourceId[static_cast<size_t>(i)], r.p.voiceManager.voices[static_cast<size_t>(i)].getCurrentNote() });
                    heard.push_back({ -2, b });
                }
                return heard;
            };
            const auto bassAlone = run(false, false, true);
            const std::string how = "  Velocity Amount " + std::to_string(static_cast<int>(amount)) + (voices == 0.0f ? ", Mono: " : ": ");
            check(how + "Stab and Riff at 0 are not heard, Bass plays as alone", run(true, true, false) == bassAlone);
            check(how + "at 1 they are", run(true, true, true) != bassAlone);
        }

    // Turned down while its notes slide: the line ends, nothing hangs.
    {
        int slides = 0, hung = 0, late = 0;
        for (int t = 0; t < 40; ++t)
        {
            Rig r;
            r.on(kBass, false);
            r.on(kLead, true);
            r.set(PID::phrParts[kLead].slide, 1.0f);
            r.set(PID::phrParts[kLead].pulses, 14.0f);
            r.p.phraseParts.part(kLead).dice(r.p.phraseConfigFromParams(kLead), 1000u + static_cast<unsigned>(t));
            r.blocks(2);
            auto m = motifOf(r.p, kLead);   // every step slides, as From Step can store it
            for (auto& sl : m.slots) sl.slide = true;
            r.p.phraseParts.part(kLead).setStoredMotif(m);
            r.blocks(2);
            r.start();
            r.blocks(barBlocks(1) + 3 * t);
            r.ev.clear();
            r.set(PID::phrParts[kLead].velocity, 0.0f);
            r.blocks(barBlocks(1));
            const auto ons = pick(r.ev, [](const Ev& e) { return e.on; });
            slides += ! ons.empty() && ons[0].artic == static_cast<int>(VoiceEvent::Articulation::Glide);
            late += r.sounding(mainStrand(kLead));
            r.stop();
            r.blocks(5);
            hung += r.soundingAll();
        }
        check("  turned to 0 in mid-line: it falls silent and nothing hangs (" + std::to_string(slides) + " of 40 in a slide)",
              slides > 5 && late == 0 && hung == 0);
    }

    // The same with a pedal down and back up from 0 in mid-slide: the pedal's
    // tone stays, and the line's note is not cut when the pedal comes up.
    for (const int cc : { 64, 66 })
    {
        int tones = 0, taken = 0, cut = 0;
        auto pedal = [cc](Rig& r, bool down)
        {
            juce::MidiBuffer m;
            m.addEvent(juce::MidiMessage::controllerEvent(1, cc, down ? 127 : 0), 0);
            r.blocks(1, &m);
        };
        for (int t = 0; t < 20; ++t)
        {
            Rig r;
            r.on(kBass, false);
            r.on(kLead, true);
            r.set(PID::phrParts[kLead].slide, 1.0f);
            r.set(PID::phrParts[kLead].pulses, 16.0f);
            r.p.phraseParts.part(kLead).dice(r.p.phraseConfigFromParams(kLead), 2000u + static_cast<unsigned>(t));
            r.blocks(2);
            auto m = motifOf(r.p, kLead);
            for (auto& sl : m.slots) sl.slide = true;
            r.p.phraseParts.part(kLead).setStoredMotif(m);
            r.blocks(2);
            r.start();
            r.blocks(barBlocks(1) + 3 * t);
            pedal(r, true);
            r.set(PID::phrParts[kLead].velocity, 0.0f);
            r.blocks(barBlocks(1) / 4);
            const int held = r.sounding(mainStrand(kLead));
            tones += held;
            r.set(PID::phrParts[kLead].velocity, 1.0f);
            r.blocks(barBlocks(1) / 4);
            taken += r.sounding(mainStrand(kLead)) != held + 1;
            pedal(r, false);
            cut += r.sounding(mainStrand(kLead)) != 1;
            r.stop();
            r.blocks(5);
            cut += r.soundingAll();
        }
        check(std::string("  back from 0 in a slide with ") + (cc == 64 ? "the sustain" : "the sostenuto")
                  + " pedal down: its tone stays, the line's note is not cut",
              tones == 20 && taken == 0 && cut == 0);
    }

    // Down to 0 and back the arpeggio keeps its place in the bar.
    {
        auto run = [](float low)
        {
            Rig r;
            r.set(PID::arpMode, 1.0f);
            r.start();
            r.blocks(barBlocks(1) + 7);
            r.set(PID::phrParts[kBass].velocity, low);
            r.blocks(barBlocks(1) + 11);
            r.set(PID::phrParts[kBass].velocity, 1.0f);
            r.blocks(barBlocks(1));
            r.ev.clear();
            r.blocks(barBlocks(2));
            return r.ev;
        };
        const auto a = run(0.3f), b = run(0.0f);
        check("  back from 0 the arpeggio is where it would have been", a.size() > 8 && a == b);
    }

    // The arpeggio of a part at 0.
    {
        Rig r;
        r.set(PID::arpMode, 1.0f);
        r.start();
        r.blocks(barBlocks(2));
        const int before = countOns(r.ev, [](const Ev& e) { return e.strand == -1; });
        r.set(PID::phrParts[kBass].velocity, 0.0f);
        r.blocks(barBlocks(1));
        r.ev.clear();
        r.blocks(barBlocks(2));
        const int at0 = countOns(r.ev, [](const Ev& e) { return e.strand == -1; }) + r.soundingAll();
        r.set(PID::phrParts[kBass].velocity, 0.5f);
        r.ev.clear();
        r.blocks(barBlocks(2));
        check("  the arpeggio of a part at 0 falls silent and comes back with it",
              before > 4 && at0 == 0 && countOns(r.ev, [](const Ev& e) { return e.strand == -1; }) > 4);
    }
}
} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    juce::Random::getSystemRandom().setSeed(20261229);

    bassUnchanged();
    offAndOnAgain();
    evolveTurned();
    allFourStrands();
    allOff();
    clicks();
    usedByAutomation();
    roundTrip();
    arpPartAfterLoads();
    oldFiles();
    arpeggiator();
    arpTakesLogged();
    switchKeepsArpNote();
    octaves();
    velocities();

    std::printf("failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
