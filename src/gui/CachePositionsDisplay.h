#pragma once
#include <JuceHeader.h>
#include <array>
#include <vector>

/**
 * CachePositionsDisplay — the waveform card's other view while the neural
 * inference cache is full: which cache take each of the sixteen voices is
 * currently playing. The player switches between the two with the VOICES
 * button in the card's header strip (SynthPanel), because the waveform view
 * holds P1/P2/P3, the lock and, in the wavetable fan, the scan drag.
 *
 * HEADER: the same strip the waveform view has, with the caption on the left;
 * its right end is the button's.
 *
 * LEFT THIRD: one thin peak-waveform strip per cache take, stacked
 * vertically, each with a "W1".."W16" row label. A row lights up in the
 * accent colour while at least one sounding voice is on that take; every
 * other row sits at kTextMuted @ ~0.34 alpha.
 *
 * RIGHT TWO THIRDS: sixteen cells, 2 columns x 8 rows (voice 1..8 down the
 * left column, 9..16 down the right), each a terse monospace readout of
 * what that voice is doing right now: "—" silent, "W7" on take 7, or
 * "W7 → W8" while a per-note Cache-bar re-point is still inside its Regen
 * XFade window.
 *
 * This component owns no timer and never reads the processor: every pixel
 * comes from state pushed in through setPositions/setVoiceState/
 * setMasterIndex, and paint() only ever looks at that cached state.
 * SynthPanel's existing 30 Hz timer is the only writer (see its
 * timerCallback for the polling that turns processor state into these
 * calls).
 */
class CachePositionsDisplay : public juce::Component
{
public:
    /** A fixed display window, NOT the platform's real ceiling: "Voice
     *  Count" actually goes to 64 and 128 (PluginProcessor.cpp's
     *  voiceCounts[] = {1,4,6,8,12,16,64,128}, backed by
     *  VoiceManager::MAX_VOICES == 128) — a patch running above 16 voices
     *  has voices sounding that this grid has no cell for at all. The
     *  sixteen-cell, 2x8 layout is what the visual spec asked for; it is
     *  not derived from any real platform limit. Coincidentally also the
     *  cache's own depth ceiling (kMaxCachePositions in PluginProcessor.h),
     *  which is why one constant reads naturally for both — that agreement
     *  is real, the "voice ceiling" one above was not. */
    static constexpr int kNumVoices = 16;

    /** Height of the header strip; the waveform view's, so the button does not
     *  move when the view changes. */
    static constexpr int kHeaderHeight = 18;

    CachePositionsDisplay() { setInterceptsMouseClicks (false, false); }   // pure readout, never eats clicks
    ~CachePositionsDisplay() override = default;

    /** One take's peak strip per outer entry, already decimated to min/max
     *  pairs (inner vector: min0,max0,min1,max1,...). Rebuilds the two
     *  cached row images used by paint() — see their member comments below.
     *  Safe to call with fewer than kNumVoices takes; draws exactly as many
     *  rows as it is given. */
    void setPositions (const std::vector<std::vector<float>>& strips);
    void clearPositions();

    /** cur/prev use the processor's byte encoding: 0xFF silent, 0 the
     *  instrument-wide master, 1..16 cache position index + 1 (see
     *  T5ynthProcessor::voicePosPublish_'s comment for where this comes
     *  from). Repaints ONLY the one cell that changed, plus at most the two
     *  position rows whose "is anything playing this take" highlight
     *  flipped between zero and non-zero sounding voices. */
    void setVoiceState (int voice, int cur, int prev, bool crossfading);

    /** T5ynthProcessor::getInferenceCacheLoadedIndex() — -1 when the
     *  instrument-wide sound is not a cache take at all. Every voice
     *  currently reading byte 0 (the master) is bound to this index, see
     *  resolvePosition() below, so changing it can move cells and row
     *  highlights that never got their own setVoiceState call — which is
     *  why this carries its own repaint pass rather than the fixed scope
     *  setVoiceState documents above. */
    void setMasterIndex (int idx);

    void paint (juce::Graphics& g) override;
    void resized() override;

private:
    // ── Left third: cache-take peak strips ──────────────────────────────────
    std::vector<std::vector<float>> positionStrips_;
    // Every row pre-rendered ONCE, in setPositions()/resized(), in each of
    // the two colours a row can show. paint() only ever blits a row-height
    // slice of whichever of these two is current for that row; it never
    // strokes a path, decimates audio or measures text on a paint call —
    // that is the whole point of caching them as images rather than
    // re-drawing on every highlight flip.
    // Baked at twice the component's size, so they stay sharp on a Retina screen.
    static constexpr int kImageScale = 2;
    juce::Image stripsActiveImage_;   // every row, baked in kOscCol, full opacity
    juce::Image stripsMutedImage_;    // every row, baked in kTextMuted @ 0.34 alpha
    // How many currently-sounding voices resolve (see resolvePosition) to
    // each row. Entries at or beyond positionStrips_.size() stay 0 and are
    // never read — guarded in updateRowCount and the paint loop, both of
    // which stop at positionStrips_.size() rather than kNumVoices.
    std::array<int, kNumVoices> rowSoundingCount_ {};
    juce::Rectangle<int> leftThirdBounds_;

    void rebuildStripsImages();
    juce::Rectangle<int> rowBoundsFor (int row) const;
    /** Adjust one row's sounding-voice count and repaint that row's bounds
     *  only on the 0 <-> non-zero transition that actually changes its
     *  colour. Out-of-range rows (no strip built for that position, e.g. a
     *  voice still pointing at a position from a deeper cache the panel has
     *  since shrunk from) are silently ignored — which is exactly why a
     *  CACHE DEPTH change (setPositions changing how many strips exist -
     *  nothing to do with Component::resized()) needs
     *  rebuildRowSoundingCounts() below rather than trusting the running
     *  counts to have tracked it. */
    void updateRowCount (int row, int delta);
    /** Recomputes rowSoundingCount_ from voices_ from scratch. Called from
     *  setPositions()/clearPositions() because updateRowCount's own guard
     *  above drops any count update for a row the CURRENT positionStrips_
     *  does not reach — an increment for a row that does not exist yet is
     *  lost the same way a decrement for a row that no longer exists is, so
     *  a cache depth change can leave the running counts wrong in either
     *  direction (a row stuck lit with nothing on it, or stuck dark with
     *  something on it) for as long as the cache stays at its new depth. voices_ is the
     *  ground truth of what each voice is doing right now, so throwing the
     *  running counts away and rebuilding from it is the only fix, not a
     *  cleverer guard. Both callers already repaint() the whole component
     *  right after, so this does not scope its own repaint. */
    void rebuildRowSoundingCounts();

    // ── Right two-thirds: sixteen voice cells ────────────────────────────────
    struct VoiceCell
    {
        int  cur  = 0xFF;
        int  prev = 0xFF;
        bool crossfading = false;
    };
    std::array<VoiceCell, kNumVoices> voices_;
    juce::Rectangle<int> rightAreaBounds_;

    juce::Rectangle<int> cellBoundsFor (int voice) const;
    /** -1 (no take to show) or 0..15, resolving byte 0 through masterIndex_ —
     *  the one place both the cell text and the row counting agree on what
     *  "playing the master" means in cache-take terms. */
    int resolvePosition (int byte) const;
    juce::String labelFor (int byte) const;    // "—" or "Wn" for one raw byte
    juce::String codeFor (const VoiceCell& v) const;

    int masterIndex_ = -1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (CachePositionsDisplay)
};
