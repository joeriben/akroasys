// The phrase motifs across a load.
//
// A phrase part's motif is not a parameter: it is the stored asset
// Dice / Keep / From Step write (PhraseSequencer::setStoredMotif). Every load
// that replaces the patch replaces it too, so a patch never plays the motif
// the previous one diced: a JSON preset restores the motif it carries, and a
// preset without a phrase block (saved before the phrase sequencer existed)
// restores the empty record, which the seed and the parameters fill, as a
// reset does; a host state likewise. The load also ends the Undo level: Undo
// after a load would bring back the previous patch's motif.
//
// The legacy XML preset (an APVTS dump, the .t5p format of 2026-03/04, read by
// PresetFormat::loadFromFile into importLegacyXmlPreset) predates the phrase
// sequencer: its load sets the phrase parameters to their defaults and kept
// the motif diced before it, with its Undo. Found 2026-11-14 in the review of
// the phrase sequencer's load paths.
//
// Init (resetParametersToDefaults, MainPanel::loadInitPreset) is such a load
// too and set only the parameters: the motif diced before it, and its Undo,
// played on in the Init patch. Found in the same review.
//
// Each of the four parts has a motif of its own, and a load replaces all four.
// Each case dices every part first, so no motif before the load is the empty
// record and each has an Undo; the dice are asserted, so a case whose dice did
// not take fails instead of passing vacuously.
//
// Build: the processor-level recipe of tools/test_preset_missing_key_defaults.cpp
// (libakroasys_SharedCode.a + libT5ynthData.a). Exits non-zero on failure.
#include "JuceHeader.h"
#include "PluginProcessor.h"
#include "dsp/BlockParams.h"
#include "presets/PresetFormat.h"

#include <array>
#include <cstdio>
#include <vector>

namespace
{
int failures = 0;

constexpr double kRate = 48000.0;
constexpr int kBlock = 512;

void check(const char* what, bool ok)
{
    std::printf("  %-62s %s\n", what, ok ? "ok" : "FAIL");
    if (! ok) ++failures;
}

void blocks(T5ynthProcessor& p, int n)
{
    juce::AudioBuffer<float> buf(2, kBlock);
    for (int i = 0; i < n; ++i)
    {
        buf.clear();
        juce::MidiBuffer midi;
        p.processBlock(buf, midi);
    }
}

bool sameMotif(const PhraseModel::Motif& a, const PhraseModel::Motif& b)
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

enum class Load { LegacyXml, JsonWithout, JsonWith, StateWithout, StateWith, Init };

/** Shows each part in turn and dices it. */
void diceAll(T5ynthProcessor& proc)
{
    for (int i = 0; i < PhrPart::kCount; ++i)
    {
        proc.setPhraseShownPart(i);
        proc.phraseDice();
        blocks(proc, 2);
    }
}

/** Dices, then loads. `with` loads carry motifs diced and saved before the
 *  ones now stored. Returns whether every part's stored motif after the load is
 *  the load's (the empty record for a load without one) and its Undo is gone. */
bool loadReplacesMotif(Load load)
{
    T5ynthProcessor proc;
    proc.prepareToPlay(kRate, kBlock);
    blocks(proc, 4);

    // What a load that carries motifs carries: those of an earlier dice.
    diceAll(proc);
    std::array<PhraseModel::Motif, PhrPart::kCount> saved, before;
    for (int i = 0; i < PhrPart::kCount; ++i)
        saved[static_cast<size_t>(i)] = proc.getPhraseSequencer(i).getStoredMotif();
    const juce::String json = proc.exportJsonPreset();
    juce::MemoryBlock state;
    proc.getStateInformation(state);

    diceAll(proc);
    for (int i = 0; i < PhrPart::kCount; ++i)
    {
        auto& b = before[static_cast<size_t>(i)];
        b = proc.getPhraseSequencer(i).getStoredMotif();
        if (b.len == 0 || sameMotif(b, saved[static_cast<size_t>(i)]) || ! proc.getPhraseSequencer(i).canUndo())
        {
            std::printf("    the dice of part %d before the load did not take\n", i);
            return false;
        }
    }

    bool loaded = false;
    if (load == Load::LegacyXml)
    {
        // An APVTS dump of 2026-03/04: no phrase parameters, no seq_engine.
        std::vector<const char*> newer {
            PID::seqEngine, PID::phrHarm, PID::phrChord1, PID::phrChord2, PID::phrChord3,
            PID::phrChord4, PID::phrChordB1, PID::phrChordB2, PID::phrChordB3, PID::phrChordB4,
            PID::phrChordRate, PID::phrBars, PID::phrForm
        };
        for (const auto& tone : PhrExt::kTones)
            newer.push_back(tone.id);
        for (const auto& ids : PID::phrParts)
            for (const char* id : ids.all())
                newer.push_back(id);
        auto tree = proc.getValueTreeState().copyState();
        for (const char* id : newer)
            tree.removeChild(tree.getChildWithProperty("id", id), nullptr);
        const juce::TemporaryFile file(".t5p");
        loaded = file.getFile().replaceWithText(tree.createXml()->toString())
              && PresetFormat::loadFromFile(file.getFile(), proc).success;
    }
    else if (load == Load::JsonWithout || load == Load::JsonWith)
    {
        auto parsed = juce::JSON::parse(json);
        if (load == Load::JsonWithout)
            if (auto* root = parsed.getDynamicObject())
                root->removeProperty("phraseSeq");
        loaded = proc.importJsonPreset(juce::JSON::toString(parsed));
    }
    else if (load == Load::Init)
    {
        proc.resetParametersToDefaults();
        loaded = true;
    }
    else
    {
        std::unique_ptr<juce::XmlElement> xml(
            juce::AudioProcessor::getXmlFromBinary(state.getData(),
                                                   static_cast<int>(state.getSize())));
        if (xml != nullptr && xml->hasAttribute("phraseMotifs"))
        {
            if (load == Load::StateWithout)
                xml->removeAttribute("phraseMotifs");
            juce::MemoryBlock edited;
            juce::AudioProcessor::copyXmlToBinary(*xml, edited);
            proc.setStateInformation(edited.getData(), static_cast<int>(edited.getSize()));
            loaded = true;
        }
    }
    if (! loaded)
    {
        std::printf("    the load failed\n");
        return false;
    }
    blocks(proc, 3);

    const bool carries = load == Load::JsonWith || load == Load::StateWith;
    bool ok = true;
    for (int i = 0; i < PhrPart::kCount; ++i)
    {
        const auto after = proc.getPhraseSequencer(i).getStoredMotif();
        const auto& s = saved[static_cast<size_t>(i)];
        const bool motifOk = carries ? sameMotif(after, s) : after.len == 0;
        const bool undoGone = ! proc.getPhraseSequencer(i).canUndo();
        std::printf("    %s: motif after the load: len %d seed %u (%s), undo %s\n",
                    PhrPart::kEntries[i].key, after.len, static_cast<unsigned>(after.seed),
                    sameMotif(after, before[static_cast<size_t>(i)]) ? "the dice before the load"
                        : sameMotif(after, s) ? "the saved one" : "other",
                    undoGone ? "gone" : "still there");
        ok = ok && motifOk && undoGone;
    }
    return ok;
}
} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    std::printf("A load replaces the phrase motif and ends Undo\n");
    check("legacy XML preset: the empty record",
          loadReplacesMotif(Load::LegacyXml));
    check("JSON preset without a phrase block: the empty record",
          loadReplacesMotif(Load::JsonWithout));
    check("JSON preset with a motif: that motif",
          loadReplacesMotif(Load::JsonWith));
    check("host state without a motif: the empty record",
          loadReplacesMotif(Load::StateWithout));
    check("host state with a motif: that motif",
          loadReplacesMotif(Load::StateWith));
    check("Init: the empty record",
          loadReplacesMotif(Load::Init));

    std::printf("failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
