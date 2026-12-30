#pragma once
#include <JuceHeader.h>
#include <array>
#include <cstdint>
#include "../sequencer/PhraseModel.h"

class T5ynthProcessor;

/** What a playing part's velocity `v` makes of its colour, on its button and its
 *  notes: `full` at 1, black at 0. */
inline juce::Colour phraseVelocityColour(juce::Colour full, float v)
{
    return juce::Colours::black.interpolatedWith(full, juce::jlimit(0.0f, 1.0f, v));
}

/**
 * The read-only phrase view (docs/PHRASE_SEQ_CONCEPT.md §4). At the left, in
 * words, the bar playing, the form's letter for it and its chord. Beside it
 * one row per part that is on, and for the part the controls show: its name
 * and the bar's steps, each note a block with its name in it. A rest is empty,
 * an accent brighter, the step playing lit; a slide's block runs on into the
 * note it glides to. Stab's blocks carry no name: its notes are the chord.
 * The higher a part's velocity, the more opaque its blocks.
 *
 * It reads the phrase sequencer's GUI atomics and the phrase parameters and
 * never writes. poll() is driven by SequencerPanel's timer while the view
 * shows, and repaints only what changed; paint() draws only what poll()
 * cached.
 */
class PhraseView : public juce::Component
{
public:
    explicit PhraseView(T5ynthProcessor& p);

    /** Reads the sequencer and the parameters; repaints what changed. */
    void poll();

    void paint(juce::Graphics& g) override;
    void resized() override;

private:
    static constexpr int kNumParts = 4;

    struct Step
    {
        int note = -1;         // −1 a rest
        bool accent = false;
        /** A slide: the step it glides into, the bar's step count when that
         *  is in the next bar; −1 none. */
        int slideTo = -1;
        bool operator==(const Step& o) const
        {
            return note == o.note && accent == o.accent && slideTo == o.slideTo;
        }
    };
    struct Row
    {
        int part = -1;
        bool on = false;       // off: only the part the controls show has a row
        bool shown = false;
        bool operator==(const Row& o) const { return part == o.part && on == o.on && shown == o.shown; }
    };

    void pollRows();
    void pollSteps(int part);
    void pollInfo();
    int  rowOf(int part) const;
    juce::Rectangle<int> rowBounds(int row) const;
    juce::Rectangle<int> stepColumn(int row, int k) const;
    /** The steps the note sounding at step k covers; k alone at a rest. */
    juce::Range<int> noteSpan(int part, int k) const;
    /** Repaints steps lo..hi (clamped to the bar's) of a part's row. */
    void repaintSteps(int part, int lo, int hi);
    void updateFonts();

    T5ynthProcessor& processor;

    std::array<Row, kNumParts> rows {};
    int numRows = 0;

    // Per part: the published view, re-read on a new generation.
    struct PartView
    {
        std::uint32_t generation = 0;
        bool read = false;
        std::array<Step, PhraseModel::kMaxBarSteps> steps {};
        int transpose = 0;     // the part's Oct: the published notes are the ones before it
        float velocity = 1.0f;
    };
    std::array<PartView, kNumParts> parts {};
    int numSteps = 0;
    int currentStep = -1;
    int stepsPerQuarter = 4;

    std::array<juce::String, 3> info {};   // bar, form, chord

    // Geometry and fonts, from resized() and the number of rows.
    juce::Rectangle<int> infoArea, nameArea, gridArea;
    juce::Font infoFont { juce::FontOptions(11.0f) },
               nameFont { juce::FontOptions(11.0f) }, nameBold { juce::FontOptions(11.0f) },
               stepFont { juce::FontOptions(11.0f) };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PhraseView)
};
