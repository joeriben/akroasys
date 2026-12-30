#pragma once
#include "PhraseSequencer.h"
#include <array>
#include <atomic>
#include <vector>

/**
 * The Phrase engine's four parts — Bass, Riff, Lead, Stab — over one harmony
 * and one phrase (docs/PHRASE_SEQ_CONCEPT.md §3.5, §5).
 *
 * Each part is a T5ynthPhraseSequencer with its own motif, rhythm, layer,
 * slide and octave; Key, Harmony, Bars, Form, Division, Gate and Shuffle reach
 * all four alike. All run on one position, so their bars, chords and phrases
 * coincide. A part switched off is stopped and its notes end; switched on, it
 * enters at the common position and plays what it would have been playing
 * there (a bar is a function of its index, §3.9).
 *
 * Strands on the way out: the parts' main lines are StrandId::PhraseMain + part,
 * their layer voices StrandId::PhraseLayer + kPhraseLayerVoices * part + voice.
 *
 * Audio thread, except part(i)'s message-thread API and the arp part's
 * save / restore.
 */
class T5ynthPhraseParts
{
public:
    static constexpr int kNumParts = 4;

    struct Settings
    {
        std::array<PhraseModel::Config, kNumParts> config;
        std::array<bool, kNumParts> on {};
    };

    T5ynthPhraseSequencer& part(int i) { return parts[static_cast<size_t>(i)]; }
    const T5ynthPhraseSequencer& part(int i) const { return parts[static_cast<size_t>(i)]; }

    void prepare(double sampleRate);

    /** Keys harmony: every part holds the same chord, playing or not. */
    void keyOn(int note);
    void keyOff(int note);

    /** One block: takes the settings, starts and stops the parts as `play` and
     *  their switches say, and appends their events to `out`. */
    void processBlock(bool play, const Settings& s, int tsNumerator, int tsDenominator,
                      int numSamples, double bpm, bool hostSync, double hostPpq,
                      std::vector<VoiceEvent>& out);

    /** Ends every sounding note and stops all parts. */
    void stop(std::vector<VoiceEvent>& out);

    /** Note-offs for what part `i` sounds; it plays on. */
    void endNotes(int i, std::vector<VoiceEvent>& out);

    /** Whether a bar started in the blocks since the last call, in continuous
     *  playback; also while no part is on. */
    bool takeBarStart();

    /** Stopped: whether the next block would change any part's view. */
    bool viewPendingWhileStopped(const Settings& s, int tsNumerator, int tsDenominator) const;

    // ── Arpeggiator ──────────────────────────────────────────────────────
    /** The part whose main line the arpeggiator takes: the one it has for as
     *  long as that is on, then the first one on; −1 with none on. */
    int arpPartFor(const std::array<bool, kNumParts>& on);
    /** The part the arpeggiator took last, −1 none yet (saved with the patch). */
    int getArpPart() const { return arpPart.load(std::memory_order_relaxed); }
    void setArpPart(int i) { arpPart.store(i >= 0 && i < kNumParts ? i : -1, std::memory_order_relaxed); }

private:
    /** The part's strands (−1, 5..8) to the voices' source ids. */
    static void mapStrands(int part, size_t from, std::vector<VoiceEvent>& out);

    std::array<T5ynthPhraseSequencer, kNumParts> parts;
    double sampleRate = 44100.0;

    // The common position: a part switched on enters here, and with no part on
    // it counts the bars. It runs like a part's own (PhraseSequencer.cpp).
    bool playing = false;
    double clockQ = 0.0;       // internal transport, quarters since the start
    double reachedQ = 0.0;     // where playback has got to
    double expectedQ = 0.0;    // where the next block should start
    bool positioned = false;   // false: the next block enters, no bar starts by being entered
    bool lastHostSync = false;
    double barLenQ = 4.0;
    bool clockBarStart = false;

    std::atomic<int> arpPart { -1 };
};
