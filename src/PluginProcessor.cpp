#include "PluginProcessor.h"
#include <cstring>
#include "PluginEditor.h"
#include "BinaryData.h"
#include "UpdateChecker.h"
#include "dsp/Tuning.h"
#include "dsp/LoopFinder.h"
#include "midi/LaunchControlXLLeds.h"
#include "presets/CalibrationMigration.h"
#include <algorithm>
#include <chrono>

#define SAMPLER_PROCESSOR_DEBUG_LOG 0

// RAII around a load that may change the sequencer engine (preset import,
// DAW state restore): see seqTransferHoldDepth_. Gen re-reads its step /
// pulse / rotation / mutation params after the load either way.
struct T5ynthProcessor::SeqTransferHold
{
    explicit SeqTransferHold(T5ynthProcessor& p) : proc(p)
    {
        const juce::ScopedLock sl(proc.getCallbackLock());
        ++proc.seqTransferHoldDepth_;
    }
    ~SeqTransferHold()
    {
        const juce::ScopedLock sl(proc.getCallbackLock());
        if (--proc.seqTransferHoldDepth_ == 0)
        {
            proc.seqTransferSkipNext_ = true;
            proc.lastGenSteps = proc.lastGenPulses = proc.lastGenRotation = -1;
            proc.lastGenMutation = -1.0f;
        }
    }
    SeqTransferHold(const SeqTransferHold&) = delete;
    SeqTransferHold& operator=(const SeqTransferHold&) = delete;
    T5ynthProcessor& proc;
};

namespace
{
constexpr float kAlphaAnchorSnapThreshold = 0.04f;
// Centre/linear detent. Deliberately smaller than the ±1 anchor threshold: the
// alpha range's quadratic skew is flattest at 0, so a given value-window maps to
// a much wider pixel-window there. 0.02 gives a clearly findable "linear" detent
// without eating the fine-control band the skew exists to provide.
constexpr float kAlphaLinearSnapThreshold = 0.02f;
constexpr float kMagnitudeUnitySnapThreshold = 0.03f;
constexpr float kDurationSecondSnapThreshold = 0.05f;

// RAII around begin/endBulkParamLoad so an early return during a bulk parameter
// apply (preset import, DAW state restore) can't leave eventLogSuppressParamEvents_
// stuck on — commit() marks a real load happened; an uncommitted guard cancels
// silently (no marker), which is correct for a parse failure before anything
// was actually suppressed as well as for one after.
struct BulkParamLoadGuard
{
    explicit BulkParamLoadGuard(T5ynthProcessor& p) : proc(p) { proc.beginBulkParamLoad(); }
    ~BulkParamLoadGuard() { committed ? proc.endBulkParamLoad(name) : proc.cancelBulkParamLoad(); }
    void commit(juce::String presetName) { name = std::move(presetName); committed = true; }
    T5ynthProcessor& proc;
    juce::String name;
    bool committed = false;
};

float snapIfNear(float value, float target, float threshold)
{
    return std::abs(value - target) <= threshold ? target : value;
}

float snapToInterval(float rangeStart, float value, float interval)
{
    return rangeStart + interval * std::floor((value - rangeStart) / interval + 0.5f);
}

float snapGenerationAlpha(float rangeStart, float rangeEnd, float value)
{
    juce::ignoreUnused(rangeStart, rangeEnd);
    value = snapIfNear(value,  0.0f, kAlphaLinearSnapThreshold);  // linear (50/50) centre
    value = snapIfNear(value, -1.0f, kAlphaAnchorSnapThreshold);  // A1 anchor
    value = snapIfNear(value,  1.0f, kAlphaAnchorSnapThreshold);  // B1 anchor
    return juce::jlimit(rangeStart, rangeEnd, value);
}

// Per-target aftertouch amount param IDs in AftertouchTarget order (index by the
// enum; [0]=None unused). Shared by preset save/load + DAW migration so the old
// single-select aftertouch_target/_amount can be folded onto the right target.
const char* const kAftertouchAmtPid[AftertouchTarget::kCount] = {
    nullptr,                              // None
    PID::aftertouchAmtLfo1Depth,          // LFO1Depth
    PID::aftertouchAmtLfo2Depth,          // LFO2Depth
    PID::aftertouchAmtLfo3Depth,          // LFO3Depth
    PID::aftertouchAmtEnv1Sustain,        // Env1Sustain
    PID::aftertouchAmtEnv2Sustain,        // Env2Sustain
    PID::aftertouchAmtEnv3Sustain,        // Env3Sustain
    PID::aftertouchAmtCutoff,             // Cutoff
    PID::aftertouchAmtResonance,          // Resonance
    PID::aftertouchAmtScan,               // Scan
    PID::aftertouchAmtDca,                // DCA
    PID::aftertouchAmtPitch,              // Pitch
    PID::aftertouchAmtNoiseLevel,         // NoiseLevel
    PID::aftertouchAmtEnv4Sustain,        // Env4Sustain
    PID::aftertouchAmtEnv5Sustain,        // Env5Sustain
    PID::aftertouchAmtCache,              // Cache
    PID::aftertouchAmtSnap,               // Snap
};

// The matching expression-SOURCE param ids, same AftertouchTarget order and the
// same [0]=None hole. Kept beside the amounts because the two are read together
// everywhere: a routing is an amount AND a source.
const char* const kExprSrcPid[AftertouchTarget::kCount] = {
    nullptr,                              // None
    PID::exprSrcLfo1Depth,                // LFO1Depth
    PID::exprSrcLfo2Depth,                // LFO2Depth
    PID::exprSrcLfo3Depth,                // LFO3Depth
    PID::exprSrcEnv1Sustain,              // Env1Sustain
    PID::exprSrcEnv2Sustain,              // Env2Sustain
    PID::exprSrcEnv3Sustain,              // Env3Sustain
    PID::exprSrcCutoff,                   // Cutoff
    PID::exprSrcResonance,                // Resonance
    PID::exprSrcScan,                     // Scan
    PID::exprSrcDca,                      // DCA
    PID::exprSrcPitch,                    // Pitch
    PID::exprSrcNoiseLevel,               // NoiseLevel
    PID::exprSrcEnv4Sustain,              // Env4Sustain
    PID::exprSrcEnv5Sustain,              // Env5Sustain
    PID::exprSrcCache,                    // Cache
    PID::exprSrcSnap,                     // Snap
};

/** The authored instrument's twelve knob positions, and its three layer levels.
    Two lists, not one, because the two are owned by different people: a knob is
    the AUTHOR's — it means what the instrument says it means, and baking a new
    instrument resets it — while a level is the PLAYER's mix between the layers
    and no authoring may seize it. The preset payload writes both and the preset
    reader restores both; `setCsoundControls` walks only the knobs. Named here so
    the places that do walk both cannot fall out of step with each other. */
static constexpr const char* kLroKnobIds[] = {
    PID::lroP1a, PID::lroP1b, PID::lroP1c, PID::lroP1d,
    PID::lroP2a, PID::lroP2b, PID::lroP2c, PID::lroP2d,
    PID::lroP3a, PID::lroP3b, PID::lroP3c, PID::lroP3d };
static constexpr const char* kLroLevelIds[] = {
    PID::lroLvl1, PID::lroLvl2, PID::lroLvl3 };

/** Does any MOD envelope — ENV 2..5 — point at this target?
    Deliberately does NOT ask the amp envelope: some of the idle-gate predicates
    below include amp and some do not, and folding it in here would quietly
    change which of them fire. Ask `p.ampTarget` alongside where it belongs. */
static bool anyModEnvTargets (const BlockParams& p, int target)
{
    for (int i = 0; i < kNumModEnvs; ++i)
        if (p.modEnv[i].target == target) return true;
    return false;
}

float snapGenerationMagnitude(float rangeStart, float rangeEnd, float value)
{
    constexpr float interval = 0.001f;
    value = snapIfNear(value, 1.0f, kMagnitudeUnitySnapThreshold);
    value = snapToInterval(rangeStart, value, interval);
    return juce::jlimit(rangeStart, rangeEnd, value);
}

float snapGenerationDuration(float rangeStart, float rangeEnd, float value)
{
    constexpr float interval = 0.01f;
    // Whole-second detents across the whole range. For the default 11s slider
    // this is the historical 1..11; for the SA3 120s slider the detents simply
    // extend so round music lengths (30s, 60s, 90s) snap cleanly too. ceil()
    // keeps the 11.0 endpoint behaving exactly as before.
    const int maxSecond = static_cast<int>(std::ceil(rangeEnd));
    for (int seconds = 1; seconds <= maxSecond; ++seconds)
        value = snapIfNear(value, static_cast<float>(seconds), kDurationSecondSnapThreshold);

    value = snapToInterval(rangeStart, value, interval);
    return juce::jlimit(rangeStart, rangeEnd, value);
}

float convertSkew03From0To1(float rangeStart, float rangeEnd, float proportion)
{
    constexpr float skew = 0.3f;
    proportion = juce::jlimit(0.0f, 1.0f, proportion);
    if (proportion > 0.0f)
        proportion = std::exp(std::log(proportion) / skew);
    return rangeStart + (rangeEnd - rangeStart) * proportion;
}

float convertSkew03To0To1(float rangeStart, float rangeEnd, float value)
{
    constexpr float skew = 0.3f;
    auto proportion = juce::jlimit(0.0f, 1.0f, (value - rangeStart) / (rangeEnd - rangeStart));
    return std::pow(proportion, skew);
}

float applyNormalizedOffset(float baseValue, float modulationOffset)
{
    return juce::jlimit(0.0f, 1.0f, baseValue + modulationOffset);
}

#if SAMPLER_PROCESSOR_DEBUG_LOG
void samplerProcessorDebugLog(const juce::String& message)
{
    juce::Logger::writeToLog("[SamplerDebug] " + message);
    juce::FileOutputStream out(juce::File("/tmp/t5ynth_sampler_debug.log"));
    if (out.openedOk())
    {
        out << "[SamplerDebug] " << message << juce::newLine;
        out.flush();
    }
}
#else
// When debug logging is disabled, replace the call with a no-op so the
// expensive string-concat arguments are never evaluated (audio thread safety).
#define samplerProcessorDebugLog(...) ((void)0)
#endif

bool samePrepareConfig(const SamplePlayer::PrepareConfig& a,
                       const SamplePlayer::PrepareConfig& b)
{
    auto sameFloat = [] (float x, float y)
    {
        return std::abs(x - y) <= 1.0e-6f;
    };

    return a.loopMode == b.loopMode
        && sameFloat(a.crossfadeMs, b.crossfadeMs)
        && a.normalizeOn == b.normalizeOn
        && a.loopOptimizeLevel == b.loopOptimizeLevel
        && sameFloat(a.startPosFrac, b.startPosFrac)
        && sameFloat(a.loopStartFrac, b.loopStartFrac)
        && sameFloat(a.loopEndFrac, b.loopEndFrac);
}

juce::AudioBuffer<float> makeFreezeLoadBuffer(const juce::AudioBuffer<float>& source,
                                              double sourceRate,
                                              bool normalizeOn,
                                              float normalizeStartFrac,
                                              float normalizeEndFrac,
                                              const SamplePlayer& normalizer)
{
    juce::AudioBuffer<float> buffer;
    const int numSamples = source.getNumSamples();
    const int numChannels = source.getNumChannels();
    if (numSamples > 0 && numChannels > 0)
    {
        // Freeze renders from a mono snapshot, so normalize the exact folded
        // signal it will play instead of normalizing stereo and losing level
        // later through (L+R)/channels.
        buffer.setSize(1, numSamples, false, false, true);
        buffer.clear();

        const float invChannels = 1.0f / static_cast<float>(numChannels);
        for (int ch = 0; ch < numChannels; ++ch)
        {
            const float* src = source.getReadPointer(ch);
            float* dst = buffer.getWritePointer(0);
            for (int i = 0; i < numSamples; ++i)
                dst[i] += src[i] * invChannels;
        }
    }

    if (!normalizeOn || buffer.getNumSamples() <= 0 || buffer.getNumChannels() <= 0)
        return buffer;

    const int freezeSamples = buffer.getNumSamples();
    float startFrac = juce::jlimit(0.0f, 1.0f, normalizeStartFrac);
    float endFrac = juce::jlimit(0.0f, 1.0f, normalizeEndFrac);
    if (endFrac < startFrac)
        std::swap(startFrac, endFrac);

    int normStart = juce::roundToInt(startFrac * static_cast<float>(freezeSamples));
    int normEnd = juce::roundToInt(endFrac * static_cast<float>(freezeSamples));
    normStart = juce::jlimit(0, freezeSamples, normStart);
    normEnd = juce::jlimit(normStart, freezeSamples, normEnd);
    if (normEnd <= normStart)
    {
        normStart = 0;
        normEnd = freezeSamples;
    }

    normalizer.normalizeBuffer(buffer, normStart, normEnd, sourceRate);
    return buffer;
}
}

namespace {
// Nonlinear-filter oversampling: UI quality index 0/1/2 ↔ DSP factor 1/2/4.
inline int osFactorFromQualityIndex(int idx) noexcept
{
    switch (idx) { case 2: return 4; case 1: return 2; default: return 1; }
}
inline int osQualityIndexFromFactor(int factor) noexcept
{
    switch (factor) { case 4: return 2; case 2: return 1; default: return 0; }
}

// The output gain the master stage applies, from the `limiterThresh` parameter.
//
// WHAT THIS REPLACES. Until the compressor came out of the master stage, this
// was `juce::dsp::Limiter::update()`'s own `outputVolume`:
// `10^(10*(1 - 1/4)/40) * decibelsToGain(-threshold)`, i.e. +6.75 dB of MAKEUP
// for a 4:1 compressor plus the threshold read back as gain. Carrying the
// makeup forward without the compression it was compensating for is not a
// calibration, it is a leftover -- and it was 6.75 dB of the instrument's
// loudness borrowed from a stage that was squashing every chord to pay for it.
//
// WHAT IT IS NOW: one gain, the same at every position of the voice-count
// switch.
//
// BJ, 2026-09-27: *„DASS DER SYNTH OUTPUT ERHEBLICH ZU LEISE IST. KEIN EINZIGER
// meiner Softsynths auf diesm Gerät ist DERMASSEN LEISE."*
//
// WHAT WAS HERE BEFORE, and why it is gone. From 2026-08-05 the gain was a
// function of the switch: 0.9 / (the voice-chain peak of a chord FILLING the
// selected polyphony), so that such a chord landed exactly on the ceiling's
// knee. That priced every position for its densest possible chord, and the
// price was paid by every note: the same single note was 15.7 dB apart between
// Mono (x3.237) and 16 voices (x0.533), and a 16-voice patch played it at
// -16.6 dBFS. Measured over 27 presets of the bank (BS.1770-4, held C3, 4 s,
// built standalone), the median sat at -21.7 LUFS against -13.8 in 3.0.0 of
// 2026-08-02, and the 16-voice Sampler, Wavetable and Granular presets had
// lost 13 to 22 LU.
//
// WHERE THE NUMBER COMES FROM. The softsynths on the maintainer's Mac, rendered
// the same way (held C3, 4 s, BS.1770-4), default patches of eighteen of them:
// median -20.2 LUFS, loudest Vital -14.6 and Pigments -15.5. At x1.6 the median
// of the same 27 presets moves to about -15.4 LUFS, i.e. level with the
// loudest of them. The neutral patch's single note (voice-chain peak 0.278,
// the table below) then peaks at -7.0 dBFS.
//
// WHAT IT COSTS, stated rather than hidden. A chord now reaches the ceiling's
// knee (0.9) in the standalone well before it fills the polyphony. The
// voice-chain peak with N notes held, measured (tools/measure_engine_levels)
// with every partial coinciding as often as it can -- the worst case, not the
// typical one:
//
//   notes held      1      4      6      8     12     16     64
//   Wavetable   0.278  0.724  0.904  1.079  1.498  1.688  5.498
//   Sampler     0.278  0.606  0.703  0.828  1.051  1.151  2.707
//   Granular    0.278  0.433  0.603  0.717  0.857  1.000  2.444
//   LRO         0.278  0.499  0.613  0.697  0.936  0.958      --  (capped at 16)
//
// x1.6 puts the knee at a voice-chain peak of 0.5625. The table has no
// columns between 1 and 4 or 4 and 6, so it says only this much: four such
// notes on Wavetable or Sampler are already past it (Wavetable by 29%), and six
// on Granular or the LRO. Past it the ceiling saturates -- gently
// just above the knee, a flat top by +4.56 dBFS (dsp/Limiter.h). That is the
// ceiling's job, and it runs in the standalone only: a plugin hands its float
// buffer to the host, which lets it exceed 0 dBFS as it does for every other
// synth. Delay and reverb add up to ~2.7x on top of the voice sum (the
// gain-staging block below), so a wet patch reaches the ceiling sooner.
//
// The `limiterThresh` parameter still offsets the gain, over the same
// -30..0 dB range and in the same direction (more negative is louder). Its
// DEFAULT is the reference: at -3.0 dB the gain is exactly kOutputGain.
//
// NO CALIBRATION EPOCH, for the same reason the 08-05 repair gave: `voiceCount`
// is stored in every preset and every DAW session, so every one of them changes
// absolute level on load, and an epoch would have to undo the change preset by
// preset. Against the switch-dependent gain: Mono -6.1 dB, "4" +2.2, "6" +4.1,
// "8" +5.7, "12" +8.5, "16" and above +9.5; the sequencer's one-shots +5.7 at
// every position (they were referred to the "8" gain, see below).
constexpr float kThresholdRef = -3.0f;   // == the parameter default
constexpr float kOutputGain   = 1.6f;

// Anything that is NOT a voice -- the sequencer's one-shot samples -- leaves
// the master stage at this level: it is pre-divided by the output gain and
// multiplied back by it (addOneShots). So at the default threshold one-shots
// and voices sit against each other as they did at the "8" position before,
// now at every position; `limiterThresh` moves the voices and not the
// one-shots, as it has since the pre-divide was introduced.
constexpr float kOneShotReferenceGain = kOutputGain;

inline float outputGainForThreshold(float thresholdDb) noexcept
{
    return kOutputGain * juce::Decibels::decibelsToGain(kThresholdRef - thresholdDb, -100.0f);
}

// A straight-line gain ramp (buffer.applyGainRamp) has a corner at each end of
// the block: the slope jumps from whatever preceded it to the ramp's constant
// rate, and back again at the next block boundary. On a small step that corner
// is inaudible; on a large one it clicks in its own right, separately from the
// step it exists to smooth. A raised cosine has zero slope at both ends, so
// there is no jump to click on. The ramp is as long as the straight line was,
// one block, except in a block where master volume moves too (see
// outputRampLen); only the shape changes. Measured while the output gain
// still followed the voice-count switch (today only `limiterThresh` moves it,
// and the same shape serves it), on a held note across a 16-voices -> Mono
// switch, 48 kHz, with the log-domain curve below: at block
// 128 the straight line puts 16 dB of broadband (>6 kHz) energy above the
// settled sound at the corner, the raised cosine none (-1.9 dB, under the
// settled sound); at block 96, +19 dB vs -1.0 dB. (In the log domain the
// curve bends harder at its loud end than a raised cosine in gain would, 2.2x
// for this switch; those figures include that.)
//
// The shape is applied in the log domain, g(i) = start * (end/start)^shape(i),
// not linearly, for two reasons that only show up once more than one such gain
// moves in the same block. First, two gains ramped independently can move in
// opposite directions and overshoot their settled product under linear
// interpolation: master 0 -> -20 dB together with 16 -> Mono in the same block
// peaks at +5.8 dB over the start. Second, the one-shots' pre-gain K/o and the
// output gain o it is divided by are both ramped, and a linear ramp of each is
// not K in between -- +6.3 dB at the middle of a Mono <-> 16 block. Log-domain
// interpolation fixes both: the log of a product of such gains moves
// monotonically along the same shape, and (K/o)(i) * o(i) == K at every sample,
// to float rounding.
inline float blockRampShape (int i, int n) noexcept
{
    return 0.5f - 0.5f * std::cos(juce::MathConstants<float>::pi * (float) i / (float) n);
}

// Master volume used to step at the block boundary; a ramp there is a
// declick, so it gets the declick minimum, 1 ms, and not the whole block the
// output gain below ramps over (43 ms at a 2048-sample buffer). A block
// shorter than that ramps over the whole block. Measured on the real
// processor, offline (held C3 and C2 at 16 voices and at Mono, block 96,
// master stepped 11.1 and 20 dB down and back up; HF above 6 kHz in 1 ms
// windows, maximum in the 20 ms after the step, against the 99.5th percentile
// of the settled sound on both sides): stepped +42.6..+62.5 dB, over 1 ms
// -1.6..+10.4 dB, the loudest at -100.8 dBFS.
constexpr float kMasterRampMs = 1.0f;

// The shaped counterpart of buf.applyGainRamp(0, numSamples, start, end), for
// start != end: a gain per sample like that one's, but along blockRampShape's
// curve in the log domain (see the comment above) instead of a straight line.
// The curve runs over the first rampLen samples (clamped to [1, numSamples]);
// samples rampLen..numSamples-1 hold flat at `end` -- a caller ramping a
// large step over less than the whole block (master volume's declick) passes
// its own rampLen instead of always taking numSamples.
void applyGainRampShaped (juce::AudioBuffer<float>& buf, int numSamples, float start, float end, int rampLen) noexcept
{
    if (buf.hasBeenCleared())
        return;   // applyGainRamp does the same; getWritePointer below would clear the flag

    if (numSamples <= 0)
        return;

    rampLen = juce::jlimit (1, numSamples, rampLen);

    if (start > 0.0f && end > 0.0f)
    {
        const float logRatio = std::log(end / start);
        for (int ch = 0; ch < buf.getNumChannels(); ++ch)
        {
            auto* d = buf.getWritePointer(ch);
            for (int i = 0; i < rampLen; ++i)
                d[i] *= start * std::exp(logRatio * blockRampShape(i, rampLen));
            for (int i = rampLen; i < numSamples; ++i)
                d[i] *= end;
        }
    }
    else
    {
        // Cannot happen with this file's parameter ranges (master_vol -60..0 dB,
        // output gain >= 1.13) -- a ratio through zero or a negative gain has no
        // logarithm, so fall back to the linear-domain raised cosine instead.
        for (int ch = 0; ch < buf.getNumChannels(); ++ch)
        {
            auto* d = buf.getWritePointer(ch);
            for (int i = 0; i < rampLen; ++i)
                d[i] *= start + (end - start) * blockRampShape(i, rampLen);
            for (int i = rampLen; i < numSamples; ++i)
                d[i] *= end;
        }
    }
}

// The shaped counterpart of dest.addFromWithRamp(destChannel, 0, src,
// numSamples, start, end), for start != end -- same convention and the same
// log-domain curve as applyGainRampShaped, added into the destination rather
// than applied in place. Same rampLen convention as applyGainRampShaped: the
// curve runs over the first rampLen samples (clamped to [1, numSamples]),
// `end` holds flat for the rest.
void addFromWithRampShaped (juce::AudioBuffer<float>& dest, int destChannel, const float* src, int numSamples, float start, float end, int rampLen) noexcept
{
    if (numSamples <= 0)
        return;

    rampLen = juce::jlimit (1, numSamples, rampLen);

    auto* d = dest.getWritePointer(destChannel);   // sets isClear = false, as addFromWithRamp does

    if (start > 0.0f && end > 0.0f)
    {
        const float logRatio = std::log(end / start);
        for (int i = 0; i < rampLen; ++i)
            d[i] += src[i] * (start * std::exp(logRatio * blockRampShape(i, rampLen)));
        for (int i = rampLen; i < numSamples; ++i)
            d[i] += src[i] * end;
    }
    else
    {
        // Same safety net as applyGainRampShaped above; cannot happen with this
        // file's parameter ranges.
        for (int i = 0; i < rampLen; ++i)
            d[i] += src[i] * (start + (end - start) * blockRampShape(i, rampLen));
        for (int i = rampLen; i < numSamples; ++i)
            d[i] += src[i] * end;
    }
}
} // namespace

T5ynthProcessor::T5ynthProcessor()
    : AudioProcessor(BusesProperties()
                     .withInput("Input", juce::AudioChannelSet::stereo(), true)
                     .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      parameters(*this, nullptr, "T5ynth", createParameterLayout())
{
    paramCache.init(paramHandoff_);
    paramHandoff_.start();

    // -1 is "nowhere", and zero-initialised arrays would mean "zone 0, pointed
    // at position 0" on a voice that has never been read or pointed anywhere.
    atVoiceCache_.zone.fill(-1);
    atVoiceCache_.base.fill(-1);
    atVoiceCache_.engaged.fill(false);
    atVoicePosIdx_.fill(-1);
    atVoiceBarOwner_.fill(0);
    // Same reasoning as atVoicePosIdx_ above: 0 is a real cache position, so
    // "no position latched yet" has to be -1, not the array's own default.
    voicePosLatched_.fill(-1);
    // And the same reasoning again for the published words themselves: byte
    // 0 means "sounding, on the master", so the zero-initialised default
    // would tell a reader that has not yet seen a real processBlock (the
    // editor opened before the audio device started, a Standalone with no
    // working device, a preset with a full cache and no fresh generation)
    // that every one of sixteen voices is confidently sounding the master.
    // 0xFFFF - both bytes 0xFF - is the one word that means "nothing known
    // yet" under this encoding. voicePosPublish_ holds atomics, which
    // std::array::fill cannot touch, hence the loop; both start agreeing so
    // publishVoicePositions' own change-gate does not immediately re-publish
    // on the very first real block for a voice that is, in fact, still silent.
    for (auto& word : voicePosPublish_)
        word.store(0xFFFFu, std::memory_order_relaxed);
    voicePosPublished_.fill(0xFFFFu);

    // Load the global (machine-wide) nonlinear-filter oversampling quality from
    // the settings store into the audio-thread atomic. Default index 1 = 2×.
    {
        juce::PropertiesFile::Options opts;
        opts.applicationName     = "T5ynth";
        opts.filenameSuffix      = "settings";
        opts.folderName          = "T5ynth";
        opts.osxLibrarySubFolder = "Application Support";
        appProperties_.setStorageParameters(opts);

        const int qualityIdx = appProperties_.getUserSettings()->getIntValue("filterOsQuality", 1);
        filterOsFactor_.store(osFactorFromQualityIndex(qualityIdx), std::memory_order_relaxed);

        // LRO (Csound) oversampling — its own setting, its own default (index 2 = 4×).
        const int lroIdx = appProperties_.getUserSettings()->getIntValue("lroOsQuality", 2);
        lroOsFactor_.store(osFactorFromQualityIndex(lroIdx), std::memory_order_relaxed);

        // MPE device calibration. Machine-wide on purpose: it describes the
        // CONTROLLER, not the patch, so a preset stays playable on every
        // instrument and moving to another keyboard does not re-tune it. The
        // defaults are the MPE spec's own; a device that transmits RPN 0 will
        // overwrite the two ranges on its own, whichever spoke last.
        mpePerNoteBendRangeInForce_.store (
            juce::jlimit (kMpeBendRangeMin, kMpeBendRangeMax,
                          appProperties_.getUserSettings()
                              ->getIntValue ("mpePerNoteBendRange", kMpePerNoteBendRange)),
            std::memory_order_relaxed);
        mpeMasterBendRangeInForce_.store (
            juce::jlimit (kMpeBendRangeMin, kMpeBendRangeMax,
                          appProperties_.getUserSettings()
                              ->getIntValue ("mpeMasterBendRange", kMpeMasterBendRange)),
            std::memory_order_relaxed);
        // isfinite BEFORE jlimit, and that order is the whole point: juce::jlimit
        // compares with < in both directions, so a NaN fails both tests and is
        // returned unchanged -- and juce::String::getDoubleValue really does
        // return quiet_NaN() for the text "nan" (juce_CharacterFunctions.h,
        // readDoubleValue). It would divide into X on the audio thread.
        {
            const float x = (float) appProperties_.getUserSettings()
                                        ->getDoubleValue ("mpeXFullScale", kMpeXFullScaleSemitones);
            mpeXFullScaleInForce_.store (std::isfinite (x) ? juce::jlimit (0.25f, 96.0f, x)
                                                           : kMpeXFullScaleSemitones,
                                         std::memory_order_relaxed);
        }

        // LRO AUTHOR provider (external API alternative to the local GGUF) —
        // load once here so the very first translate/interpret/csound call
        // already knows about it, not just calls after the Settings UI is opened.
        pipeInference->setAuthorProviderConfig(getLroAuthorProviderConfig());
    }

    // Event Log (.t5evt): build the paramID<->index tables once (index is what
    // crosses the audio-thread-safe FIFO; the ID string only gets resolved back
    // on the writer thread) and register one listener for every parameter. The
    // writer thread itself always starts — recording is gated by
    // eventLogEnabled_ at every push site, not by the thread's lifecycle, so
    // toggling the Settings switch mid-session needs no thread restart.
    {
        std::vector<juce::String> paramIdByIndex;
        for (auto* p : getParameters())
        {
            auto* rap = dynamic_cast<juce::RangedAudioParameter*>(p);
            if (rap == nullptr)
                continue;   // every APVTS-created parameter in this codebase is one; defensive only
            const auto id = rap->getParameterID();
            eventLogParamIndexById_[id] = static_cast<int>(paramIdByIndex.size());
            paramIdByIndex.push_back(id);
            parameters.addParameterListener(id, this);
        }

       #if defined(T5YNTH_FULL_VERSION)
        const juce::String eventLogVersion { T5YNTH_FULL_VERSION };
       #else
        const juce::String eventLogVersion { ProjectInfo::versionString };
       #endif
        EventLogHeader header;
        header.t5ynthVersion = eventLogVersion;
        header.calibEpoch    = Calibration::kEpoch;   // what this tape's values mean
        const auto eventLogDir = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                                      .getChildFile("Library/T5ynth/eventlogs");
        eventLogWriter_ = std::make_unique<EventLogWriterThread>(eventLogDir, header, std::move(paramIdByIndex));
        // The writer owns its ingress FIFOs and drains itself — it never reaches
        // back into this processor, so recording is editor-independent and cannot
        // touch processor memory at shutdown. The audio-thread taps only call its
        // lock-free pushNote()/pushParam().
        eventLogWriter_->startThread(juce::Thread::Priority::background);

        eventLogEnabled_.store(appProperties_.getUserSettings()->getBoolValue("eventLogEnabled", false),
                               std::memory_order_relaxed);
    }

    // Kick off the (opt-out, throttled) background update check. Its own thread;
    // does not touch appProperties_ again after this call returns, so it cannot
    // race the audio thread or delay Python backend / model loading below.
    startUpdateCheckIfDue();

    // Cache the transport params the XL DAW-mode buttons toggle. They are set on the
    // message thread, in handleAsyncUpdate, which handleXLButtonPress asks for from
    // the audio thread through paramHandoff_.
    seqRunningParam_    = parameters.getParameter(PID::seqRunning);
    seqEngineParam_     = parameters.getParameter(PID::seqEngine);

    juce::File("/tmp/t5ynth_sampler_debug.log").deleteFile();
    samplerProcessorDebugLog("session start");
    stepSequencer.setOneShotTriggerCallback(
        [this](const T5ynthStepSequencer::OneShotTrigger& trigger)
        {
            queueSequencerOneShotTrigger(trigger);
        });
    samplerReprepareThread = std::thread([this] { samplerReprepareThreadMain(); });
}

void T5ynthProcessor::setFilterOsQuality(int qualityIndex)
{
    qualityIndex = juce::jlimit(0, 2, qualityIndex);
    filterOsFactor_.store(osFactorFromQualityIndex(qualityIndex), std::memory_order_relaxed);
    if (auto* s = appProperties_.getUserSettings())
    {
        s->setValue("filterOsQuality", qualityIndex);
        s->saveIfNeeded();
    }
}

int T5ynthProcessor::getFilterOsQuality() const
{
    return osQualityIndexFromFactor(filterOsFactor_.load(std::memory_order_relaxed));
}

void T5ynthProcessor::setLroOsQuality(int qualityIndex)
{
    qualityIndex = juce::jlimit(0, 2, qualityIndex);
    const int factor = osFactorFromQualityIndex(qualityIndex);
    if (factor == lroOsFactor_.load(std::memory_order_relaxed))
        return;                       // no-op change: never pay for a recompile

    lroOsFactor_.store(factor, std::memory_order_relaxed);
    if (auto* s = appProperties_.getUserSettings())
    {
        s->setValue("lroOsQuality", qualityIndex);
        s->saveIfNeeded();
    }

    // Unlike filterOsQuality, this cannot take effect on the next block: the
    // factor IS the compiled orchestra's sr, so it needs a recompile. Deliberately
    // NOT started here — handleAsyncUpdate's reconcile block owns that, because
    // deciding it here would mean testing isReady() at this instant and silently
    // dropping the change whenever a compile or prepareToPlay happens to be in
    // flight. Just poke the async pass; it compares compiled-vs-wanted itself and
    // keeps doing so until they agree.
    triggerAsyncUpdate();
}

int T5ynthProcessor::getLroOsQuality() const
{
    return osQualityIndexFromFactor(lroOsFactor_.load(std::memory_order_relaxed));
}

void T5ynthProcessor::setLroAuthorProviderConfig(const PipeInference::AuthorProviderConfig& config)
{
    if (auto* s = appProperties_.getUserSettings())
    {
        s->setValue("lroAuthorProvider", config.provider);
        s->setValue("lroAuthorApiBase", config.apiBase);
        s->setValue("lroAuthorApiModel", config.apiModel);
        s->setValue("lroAuthorApiKey", config.apiKey);
        s->saveIfNeeded();
    }
    // Forward immediately: PromptPanel's background thread reads whatever
    // PipeInference last got told, not this settings file, so a live edit in
    // Settings would otherwise not take effect until the next launch.
    pipeInference->setAuthorProviderConfig(config);
}

PipeInference::AuthorProviderConfig T5ynthProcessor::getLroAuthorProviderConfig()
{
    PipeInference::AuthorProviderConfig config;
    if (auto* s = appProperties_.getUserSettings())
    {
        config.provider = s->getValue("lroAuthorProvider", "");
        config.apiBase  = s->getValue("lroAuthorApiBase", "");
        config.apiModel = s->getValue("lroAuthorApiModel", "");
        config.apiKey   = s->getValue("lroAuthorApiKey", "");
    }
    return config;
}

void T5ynthProcessor::setCachePositionsShown(bool shown)
{
    if (auto* s = appProperties_.getUserSettings())
    {
        s->setValue("cachePositionsShown", shown);
        s->saveIfNeeded();
    }
}

bool T5ynthProcessor::getCachePositionsShown()
{
    auto* s = appProperties_.getUserSettings();
    return s != nullptr && s->getBoolValue("cachePositionsShown", false);
}

void T5ynthProcessor::startUpdateCheckIfDue()
{
    auto* s = appProperties_.getUserSettings();
    if (s == nullptr || ! s->getBoolValue("checkForUpdatesEnabled", true))
        return;

    const juce::int64 lastCheckSec = s->getValue("lastUpdateCheckEpochSec", "0").getLargeIntValue();
    const juce::int64 nowSec = juce::Time::getCurrentTime().toMilliseconds() / 1000;
    constexpr juce::int64 kMinIntervalSec = 24 * 60 * 60;
    if (nowSec - lastCheckSec < kMinIntervalSec)
        return;

    s->setValue("lastUpdateCheckEpochSec", juce::String(nowSec));
    s->saveIfNeeded();

    // Use the FULL tag (incl. -beta.N), not the JUCE-stripped X.Y.Z — otherwise
    // every beta→beta bump (how this project actually releases) is invisible.
   #if defined(T5YNTH_FULL_VERSION)
    const juce::String selfVersion { T5YNTH_FULL_VERSION };
   #else
    const juce::String selfVersion { ProjectInfo::versionString };
   #endif
    updateChecker_ = std::make_unique<UpdateChecker>(selfVersion);
    // Captures updateState_ by value (shared_ptr), never `this` — see the
    // UpdateState comment in PluginProcessor.h for why that matters.
    updateChecker_->onUpdateAvailable = [state = updateState_](juce::String version, juce::String url)
    {
        const juce::ScopedLock sl(state->lock);
        state->version = std::move(version);
        state->url = std::move(url);
        state->consumed = false;
    };
    updateChecker_->startThread(juce::Thread::Priority::background);
}

void T5ynthProcessor::setCheckForUpdatesEnabled(bool enabled)
{
    if (auto* s = appProperties_.getUserSettings())
    {
        s->setValue("checkForUpdatesEnabled", enabled);
        s->saveIfNeeded();
    }
}

bool T5ynthProcessor::getCheckForUpdatesEnabled() const
{
    if (auto* s = const_cast<juce::ApplicationProperties&>(appProperties_).getUserSettings())
        return s->getBoolValue("checkForUpdatesEnabled", true);
    return true;
}

bool T5ynthProcessor::takeAvailableUpdate(juce::String& versionOut, juce::String& urlOut)
{
    const juce::ScopedLock sl(updateState_->lock);
    if (updateState_->consumed)
        return false;
    versionOut = updateState_->version;
    urlOut = updateState_->url;
    updateState_->consumed = true;
    return true;
}

T5ynthProcessor::~T5ynthProcessor()
{
    // Its thread announces parameter changes into this processor's listeners and
    // triggers its AsyncUpdater, so it is joined before any of that is torn down.
    paramHandoff_.stop();

    // Unregister first, before anything else in this destructor runs — a
    // parameter change landing on `this` between here and `parameters`'s own
    // destruction would otherwise call parameterChanged() on a half-torn-down object.
    for (const auto& kv : eventLogParamIndexById_)
        parameters.removeParameterListener(kv.first, this);

    // Cancel any pending deferred LED burst + AsyncUpdater callback before members
    // are destroyed — both must run while all members are still alive.
    xlLedTimer_.stopTimer();
    replayTimer_.stopTimer();   // its callback reaches back into `this`
    cancelPendingUpdate();

    // Join the update-check thread before it (or its members) go away. Its result
    // callback only holds a shared_ptr to updateState_, never `this`, so even a
    // callAsync that was already queued before the join is harmless — it just
    // writes into a still-live, otherwise-unread UpdateState.
    //
    // Never stopThread(timeout): a thread that misses the timeout is killed, and
    // on Linux/glibc that kill aborts the process (the VST3 moduleinfo helper died
    // exactly 4 s after loading the plugin while the GitHub request was still
    // reading). cancelAndWait aborts the request, so the thread normally returns
    // within a second or two. If it still has not returned, LEAK the checker
    // instead of killing it: the thread touches only the checker's own members
    // and the shared UpdateState, so a leaked one finishes harmlessly as long as
    // the module stays loaded.
    if (updateChecker_ && ! updateChecker_->cancelAndWait(10000))
        updateChecker_.release();   // deliberate leak — see above

    // The writer thread is fully self-contained (owns its FIFOs + file), so a clean
    // join just deletes it. On the pathological path where stopThread(4000) times
    // out on stalled disk I/O and cannot join, we LEAK the object (release, not
    // delete) rather than free memory a still-live thread is using: it only ever
    // touches its own members, so a one-time small leak at process exit is strictly
    // safer than a use-after-free. (This is the only place that can happen; a
    // normal shutdown always joins well within 4 s for these tiny writes.)
    if (eventLogWriter_)
    {
        if (eventLogWriter_->stopThread(4000))
            eventLogWriter_.reset();
        else
            eventLogWriter_.release();   // deliberate leak — see above
    }

    closeMidiOutputDevice();

    samplerReprepareThreadShouldExit.store(true, std::memory_order_release);
    if (samplerReprepareThread.joinable())
        samplerReprepareThread.join();

    // D9 (extended Phase-2 S8): join any in-flight background Csound compile
    // — whichever kind, a D9 bootstrap or a Phase-2 orchestra-swap compile,
    // both share this one thread handle — before csoundEngines_ (members,
    // destroyed after this body returns) go away while that thread might
    // still be calling into one of them. The thread handle is moved out UNDER
    // the lifecycle mutex, but join() runs WITHOUT it: the compile thread
    // itself acquires csoundLifecycleMutex_ for its work, so joining while
    // holding it deadlocks if the thread was created but has not yet reached
    // its lock (adversarial-review finding).
    // cancelPendingUpdate() above already prevents a NEW compile from being
    // launched past this point.
    {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> csoundLock(csoundLifecycleMutex_);
            toJoin = std::move(csoundCompileThread_);
        }
        if (toJoin.joinable())
            toJoin.join();
    }
}

bool T5ynthProcessor::launchPipeInference(const juce::File& backendDir)
{
    return pipeInference->launch(backendDir);
}

bool T5ynthProcessor::canUseStepHoldPreview() const
{
    // Always available now: VoiceManager reserves the drone voice so the
    // mouse-held step is protected from seq voice-stealing (poly) and
    // suppresses seq noteOns on voice 0 (mono) for as long as the mouse is held.
    return true;
}

void T5ynthProcessor::beginStepHoldPreview(int midiNote, float velocity)
{
    const juce::ScopedLock sl(getCallbackLock());

    // Apply the same seq-wide octave shift the step sequencer adds to its
    // emitted MIDI (see PluginProcessor.cpp:1060 + StepSequencer.cpp:208).
    // The drone is the GUI mirror of the step's effective pitch, so it must
    // include this shift; the per-voice oscOctave is applied later inside
    // SynthVoice::noteOn via octaveShift_ from BlockParams.
    const int seqOctaveIdx = static_cast<int>(paramCache.seqOctave->load());
    const int seqOctaveSemi = (seqOctaveIdx - 2) * 12;
    const int note = juce::jlimit(0, 127, midiNote + seqOctaveSemi);
    const float vel = juce::jlimit(0.0f, 1.0f, velocity);
    const bool lfo1TrigMode = static_cast<int>(paramCache.lfo1Mode->load()) == 1;
    const bool lfo2TrigMode = static_cast<int>(paramCache.lfo2Mode->load()) == 1;
    const bool lfo3TrigMode = static_cast<int>(paramCache.lfo3Mode->load()) == 1;

    voiceManager.setDroneNote(note, vel, lfo1TrigMode, lfo2TrigMode, lfo3TrigMode);

    stepHoldPreviewActive = true;
    stepHoldPreviewNote = note;
    lastMidiNote.store(note, std::memory_order_relaxed);
    lastMidiVelocity.store(juce::roundToInt(vel * 127.0f), std::memory_order_relaxed);
    lastMidiNoteOn.store(true, std::memory_order_relaxed);
}

void T5ynthProcessor::updateStepHoldPreview(int midiNote, float velocity)
{
    beginStepHoldPreview(midiNote, velocity);
}

void T5ynthProcessor::endStepHoldPreview()
{
    const juce::ScopedLock sl(getCallbackLock());

    if (!stepHoldPreviewActive)
        return;

    voiceManager.clearDroneNote();
    stepHoldPreviewActive = false;
    stepHoldPreviewNote = -1;

    if (!voiceManager.hasActiveVoices())
        lastMidiNoteOn.store(false, std::memory_order_relaxed);
}

// Voice source id for notes played on the computer keyboard. Distinct from
// external MIDI (-1) so the two can be released independently.
static constexpr int kComputerKeyboardSourceId = VoiceManager::kComputerKeyboardSourceId;

void T5ynthProcessor::beginComputerKeyboardNote(int midiNote, float velocity, bool isKeystroke)
{
    // Computer-keyboard notes bypass the MIDI buffer (direct voiceManager call), so
    // the replay transport's midiMessages.clear() cannot neutralise them — gate here
    // or they'd play on top of the tape.
    if (isReplayActive())
        return;

    const juce::ScopedLock sl(getCallbackLock());

    const int note = juce::jlimit(0, 127, midiNote);
    const float vel = juce::jlimit(0.0f, 1.0f, velocity);

    // Phrase + Keys: the key sets the phrase chord and nothing else — no
    // voice, no arp key, no step record (routePhraseKeys does the same for
    // MIDI). A key this keyboard already holds there stays there.
    if (phraseTakesKeys() || phraseKeyFromComputer_[static_cast<size_t>(note)])
    {
        phraseKeyPress(note, /*channelBit=*/0);
        return;
    }

    // The arpeggiator tracks held keys unconditionally (see Arpeggiator.h): this
    // is what lets the computer keyboard drive the arp at all — it reads the MIDI
    // buffer, which these notes never enter — and what lets switching the arp on
    // mid-hold pick up keys that are already down.
    arpeggiator.noteOn(note, vel, kComputerKeyboardSourceId);
    // A key on this keyboard is a key. It never enters the MIDI buffer, so the
    // two loops that keep the ledger from raw MIDI never see it.
    voiceManager.noteKeyDown(note, /*midiChannel=*/0);

    // With the arp on, the arp's notes sound and the raw key does not, exactly as
    // for an external keyboard. The arp emits them from processBlock.
    if (static_cast<int>(paramCache.arpMode->load()) <= 0)
    {
        const bool lfo1TrigMode = static_cast<int>(paramCache.lfo1Mode->load()) == 1;
        const bool lfo2TrigMode = static_cast<int>(paramCache.lfo2Mode->load()) == 1;
        const bool lfo3TrigMode = static_cast<int>(paramCache.lfo3Mode->load()) == 1;

        voiceManager.noteOn(note, vel, false, 0.0f,
                            lfo1TrigMode, lfo2TrigMode, lfo3TrigMode,
                            kComputerKeyboardSourceId, 0.0f);
    }

    lastMidiNote.store(note, std::memory_order_relaxed);
    lastMidiVelocity.store(juce::roundToInt(vel * 127.0f), std::memory_order_relaxed);
    lastMidiNoteOn.store(true, std::memory_order_relaxed);

    // Step-record: capture this played note into the current step (self-gates
    // on stepRecordArmed; runs on the message thread under the callback lock).
    // Only a real keystroke advances the pattern — an octave key moving a note the
    // player is still holding is the same note, not a new one, and writing a step
    // for it would fill the pattern with notes nobody played.
    if (isKeystroke)
        recordStepNote(note, vel);
}

void T5ynthProcessor::endComputerKeyboardNote(int midiNote)
{
    const juce::ScopedLock sl(getCallbackLock());

    const int note = juce::jlimit(0, 127, midiNote);
    // A key the phrase sequencer took ends there, whatever the mode is now.
    if (phraseKeyFromComputer_[static_cast<size_t>(note)])
    {
        phraseKeyRelease(note, /*channelBit=*/0);
        return;
    }
    arpeggiator.noteOff(note, /*mpeChannel=*/0);
    voiceManager.noteKeyUp(note, /*midiChannel=*/0);
    // Unconditional: a no-op unless this key really started a direct voice (arp
    // off when it went down, or switched off while it was held).
    voiceManager.noteOff(note, kComputerKeyboardSourceId);
    if (!voiceManager.hasActiveVoices())
        lastMidiNoteOn.store(false, std::memory_order_relaxed);
}

void T5ynthProcessor::allComputerKeyboardNotesOff()
{
    const juce::ScopedLock sl(getCallbackLock());

    arpeggiator.allKeysUp();
    voiceManager.allKeysReleased();
    for (int note = 0; note < 128; ++note)
    {
        if (phraseKeyFromComputer_[static_cast<size_t>(note)])
            phraseKeyRelease(note, /*channelBit=*/0);
        voiceManager.noteOff(note, kComputerKeyboardSourceId);
    }
    if (!voiceManager.hasActiveVoices())
        lastMidiNoteOn.store(false, std::memory_order_relaxed);
}

void T5ynthProcessor::toggleStepRecord()
{
    const bool nowArmed = ! stepRecordArmed.load(std::memory_order_relaxed);
    if (nowArmed)
    {
        // Failsafe: every (re-)arm starts at step 1 and discards any stale
        // candidates an audio block may have queued during the last disarm.
        // Discard consumer-side (this runs on the message thread, the FIFO's
        // only consumer) — never reset() concurrently with the audio producer.
        stepRecordCursor.store(0, std::memory_order_relaxed);
        int s1, sz1, s2, sz2;
        stepRecFifo.prepareToRead(stepRecFifo.getNumReady(), s1, sz1, s2, sz2);
        stepRecFifo.finishedRead(sz1 + sz2);
    }
    stepRecordArmed.store(nowArmed, std::memory_order_relaxed);
}

void T5ynthProcessor::recordStepNote(int playedNote, float velocity)
{
    // Message thread only (computer-keyboard note path + drainStepRecordQueue).
    if (! stepRecordArmed.load(std::memory_order_relaxed))
        return;
    const int cursor = stepRecordCursor.load(std::memory_order_relaxed);
    if (cursor < 0 || cursor >= stepSequencer.getNumSteps())
        return;   // pattern full: ignore further notes, stay armed until toggled off

    // WYSIWYG: playback re-applies the seq-wide octave shift to step.note, so
    // store the played note MINUS that shift — the recorded pitch then sounds
    // identical on playback (mirrors beginStepHoldPreview's inverse).
    const int seqOctaveIdx  = static_cast<int>(paramCache.seqOctave->load());
    const int seqOctaveSemi = (seqOctaveIdx - 2) * 12;
    const int stored = juce::jlimit(0, 127, playedNote - seqOctaveSemi);

    stepSequencer.setStepNote(cursor, stored);
    stepSequencer.setStepVelocity(cursor, juce::jlimit(0.0f, 1.0f, velocity));
    stepSequencer.setStepEnabled(cursor, true);
    stepRecordCursor.store(cursor + 1, std::memory_order_relaxed);
}

void T5ynthProcessor::recordStepRest()
{
    // Message thread (Space key + sustain-pedal rest). Leave the current step
    // empty (disabled) and advance the cursor — a gap in the pattern.
    if (! stepRecordArmed.load(std::memory_order_relaxed))
        return;
    const int cursor = stepRecordCursor.load(std::memory_order_relaxed);
    if (cursor < 0 || cursor >= stepSequencer.getNumSteps())
        return;   // pattern full: ignore, stay armed until toggled off
    stepSequencer.setStepEnabled(cursor, false);
    stepRecordCursor.store(cursor + 1, std::memory_order_relaxed);
}

void T5ynthProcessor::pushStepRecordCandidate(int note, float velocity)
{
    // Audio thread (external MIDI note-on). Lock-free, no allocation.
    int s1, sz1, s2, sz2;
    stepRecFifo.prepareToWrite(1, s1, sz1, s2, sz2);
    if (sz1 > 0)
    {
        stepRecQueue[static_cast<size_t>(s1)] = { note, velocity };
        stepRecFifo.finishedWrite(1);
    }
}

void T5ynthProcessor::drainStepRecordQueue()
{
    // Message thread (SequencerPanel timer). Drains MIDI-played notes into the
    // step grid in arrival order.
    const int ready = stepRecFifo.getNumReady();
    if (ready <= 0)
        return;
    int s1, sz1, s2, sz2;
    stepRecFifo.prepareToRead(ready, s1, sz1, s2, sz2);
    auto apply = [this](const StepRecCandidate& c)
    {
        if (c.note < 0) recordStepRest();              // sentinel: empty step (rest)
        else            recordStepNote(c.note, c.velocity);
    };
    for (int i = 0; i < sz1; ++i) apply(stepRecQueue[static_cast<size_t>(s1 + i)]);
    for (int i = 0; i < sz2; ++i) apply(stepRecQueue[static_cast<size_t>(s2 + i)]);
    stepRecFifo.finishedRead(sz1 + sz2);
}

// ── Event Log (.t5evt) ───────────────────────────────────────────────────────

int T5ynthProcessor::arpLeadStrand() const
{
    if (activeSeqEngine == SeqEngine::Gen) return 0;
    if (activeSeqEngine == SeqEngine::Phrase)
        // No part on: nothing plays, and no strand has this number.
        return phraseArpPart_ >= 0 ? StrandId::PhraseMain + phraseArpPart_ : -2;
    return -1;
}

void T5ynthProcessor::scaleLineVelocities(size_t from)
{
    // Before the session log and the arpeggiator read the stream: a replay
    // and an arpeggio of the line then have the velocities heard. What reads
    // 0 % is 0, and a note struck with 0 is none (processBlock's dispatch).
    auto factor = [](float f) { return f < 0.005f ? 0.0f : f; };
    const float strand[] = { 1.0f, paramCache.gen2Velocity->load(), paramCache.gen3Velocity->load(),
                             paramCache.gen4Velocity->load(), paramCache.gen5Velocity->load() };
    for (size_t i = from; i < internalNoteEvents_.size(); ++i)
    {
        auto& ev = internalNoteEvents_[i];
        const int id = ev.strandId;
        if (ev.type != VoiceEvent::Type::NoteOn || id < 0)
            continue;
        if (id < static_cast<int>(std::size(strand)))
            ev.velocity *= factor(strand[id]);
        else if (id >= StrandId::PhraseLayer)
            ev.velocity *= factor(getPhrasePartVelocity((id - StrandId::PhraseLayer) / StrandId::kPhraseLayerVoices));
        else if (id >= StrandId::PhraseMain && id < StrandId::PhraseMain + PhrPart::kCount)
            ev.velocity *= factor(getPhrasePartVelocity(id - StrandId::PhraseMain));
    }
}

void T5ynthProcessor::endVoicesNow(size_t from, NoteEventLogEntry::Source source)
{
    // A session log holds the note-ons of what ends here: without the ends its
    // replay would leave the notes sounding.
    if (eventLogRecordingActive())
        logInternalNoteEventsFrom(from, source);
    for (size_t i = from; i < internalNoteEvents_.size(); ++i)
    {
        const auto& ev = internalNoteEvents_[i];
        if (ev.type == VoiceEvent::Type::NoteOff)
            voiceManager.noteOff(ev.note, ev.strandId, /*forceRelease=*/true, ev.mpeChannel);
    }
    internalNoteEvents_.resize(from);   // only shrinks: no allocation
}

void T5ynthProcessor::logInternalNoteEventsFrom(size_t startIndex, NoteEventLogEntry::Source source,
                                                bool skipLeadForArp)
{
    // Audio thread. internalNoteEvents_[startIndex..) is exactly what the
    // just-returned producer call appended (GenSeq/StepSeq/Arp all append their
    // own notes with a real sampleOffset), so no other tap can have touched this
    // range yet — but the seq-drives-arp lead-extraction erase() (later in this
    // same processBlock) still WILL touch it if skipLeadForArp is set, so those
    // entries are excluded here rather than logged and then also logged again
    // as the arp notes derived from them.
    const int leadStrand = arpLeadStrand();
    for (size_t i = startIndex; i < internalNoteEvents_.size(); ++i)
    {
        const auto& ev = internalNoteEvents_[i];
        if (skipLeadForArp && ev.strandId == leadStrand)
            continue;
        NoteEventLogEntry e;
        e.timestamp   = eventLogBlockStart_ + static_cast<uint64_t>(juce::jmax(0, ev.sampleOffset));
        e.source      = source;
        e.type        = ev.type;
        e.note        = ev.note;
        e.velocity    = ev.velocity;
        e.artic       = ev.artic;
        e.strandId    = ev.strandId;
        e.pan         = ev.pan;
        e.midiChannel = 0;

        // eventLogWriter_ is created in the ctor and only reset in the dtor, both
        // while the audio thread is stopped, so it is always valid here.
        eventLogWriter_->pushNote(e);
        eventLogRealEventLogged_.store(true, std::memory_order_relaxed);   // freeze the start-state
    }
}

void T5ynthProcessor::logExternalNoteEvent(bool noteOn, int note, float velocity, int channel,
                                           int sampleOffsetInBlock)
{
    // Audio thread.
    NoteEventLogEntry e;
    e.timestamp   = eventLogBlockStart_ + static_cast<uint64_t>(juce::jmax(0, sampleOffsetInBlock));
    e.source      = NoteEventLogEntry::Source::ExternalMidi;
    e.type        = noteOn ? VoiceEvent::Type::NoteOn : VoiceEvent::Type::NoteOff;
    e.note        = note;
    e.velocity    = velocity;
    e.artic       = VoiceEvent::Articulation::Normal;
    e.strandId    = -1;
    e.pan         = 0.0f;
    e.midiChannel = channel;

    eventLogWriter_->pushNote(e);
    eventLogRealEventLogged_.store(true, std::memory_order_relaxed);   // freeze the start-state
}

void T5ynthProcessor::parameterChanged(const juce::String& parameterID, float newValue)
{
    // Csound engine (Phase-1 spec D9), live engine_mode switch: this callback
    // runs on whatever thread announced the change - the message thread, the
    // paramHandoff_ thread (a MIDI-learned controller), or, in the plug-ins,
    // the audio thread itself (their wrappers apply host automation there and
    // announce it on the spot). So launching a std::thread here would be an
    // audio-thread-safety violation (allocation + kernel thread creation).
    // Just a flag, and the message-thread wake-up through paramHandoff_ -
    // triggerAsyncUpdate itself posts to the message queue under its lock - and
    // defer the actual decision (already ready? already compiling? still even
    // Csound mode by the time this runs?) to handleAsyncUpdate on the message
    // thread. Placed BEFORE the eventLog early-return below: engine switching
    // must work whether or not the event log is recording.
    if (parameterID == PID::engineMode
        && juce::roundToInt(newValue) == static_cast<int>(EngineMode::Csound))
    {
        csoundWantsPrepare_.store(true, std::memory_order_release);
        paramHandoff_.requestAsyncUpdate();
    }

    // The player granting or withdrawing the author's authority, and the
    // oscillator the authored orchestra plays on. "Off: they stay yours" is a
    // promise of the INSTRUMENT, so it is kept here and not in the LRO panel:
    // sited on the button it would hold only while that window happens to be
    // open, and not at all for host automation or a MIDI-learned controller.
    // Both directions, because the switch is an A/B: off hands the knobs back,
    // on takes them again. Same shape as above — a flag and the wake-up through
    // paramHandoff_, because this can arrive on the audio thread and reconciling
    // writes parameters. The flag carries no value: handleAsyncUpdate reads where
    // the switch and the engine actually stand, so a fast double-flip cannot land
    // on the wrong one of two queued edges.
    if (parameterID == PID::lcoSetsParams || parameterID == PID::engineMode)
    {
        authorReconcileWanted_.store(true, std::memory_order_release);
        paramHandoff_.requestAsyncUpdate();
    }

    // WT Frames: re-slice the neural table at the new frame count. Here and not
    // on the frame-count box: the box follows host automation and a MIDI-learned
    // controller only through its attachment, so there it held only while the
    // editor was open, and it re-sliced on every editor open, when the
    // attachment first sets the box. Deferred to handleAsyncUpdate like the
    // switches above, because this can arrive on the audio thread, where the
    // re-slice cannot run, and because a Snap recall or preset load that
    // changes WT Frames must not re-slice the sound it is leaving before it
    // publishes the one it recalls: two publishes, and a held note starts
    // following both. Whatever settles the table first drops the request
    // (loadGeneratedAudio in a wavetable mode, reextractWavetable), and so does
    // an installed LCO snapshot (setLcoBakeSnapshot), which the re-slice would
    // clear.
    if (parameterID == PID::wtFrames)
    {
        wtReextractWanted_.store(true, std::memory_order_release);
        paramHandoff_.requestAsyncUpdate();
    }

    // A change the audio thread made was logged where it made it, at that
    // block's time and with its origin (setParamFromAudioThread); this is only
    // the announcement of it arriving.
    if (paramHandoff_.isUnannouncedWrite(parameterID, newValue))
        return;

    // Everything else: host automation and, for now (see Phase 1 report), plain
    // GUI edits alike - the "not one of our own recognized paths" bucket.
    logParamEvent(parameterID, newValue, ParamOrigin::HostAutomation);
}

void T5ynthProcessor::setParamFromAudioThread(juce::RangedAudioParameter& param, float normalised,
                                              ParamOrigin origin) noexcept
{
    if (paramHandoff_.set(param, normalised))
        logParamEvent(param.paramID, param.convertFrom0to1(param.getValue()), origin);
}

void T5ynthProcessor::logParamEvent(const juce::String& parameterID, float value, ParamOrigin origin) noexcept
{
    // Runs on the audio thread, the paramHandoff_ thread or the message thread —
    // never assume which. No allocation, no lock beyond the lock-free FIFO.
    if (! eventLogRecordingActive())
        return;
    if (eventLogSuppressParamEvents_.load(std::memory_order_relaxed))
        return;

    const auto it = eventLogParamIndexById_.find(parameterID);
    if (it == eventLogParamIndexById_.end())
        return;

    ParamEventLogEntry e;
    e.timestamp  = eventLogTotalSamples_.load(std::memory_order_relaxed);
    e.paramIndex = it->second;
    e.value      = value;
    e.origin     = origin;

    // pushParam is multi-producer-safe (try-lock inside) and audio-thread-safe.
    // Guarded because parameterChanged could in principle fire before the writer
    // is constructed; in practice eventLogEnabled_ (checked above) is only set
    // true after construction, so this is belt-and-suspenders.
    if (eventLogWriter_)
    {
        eventLogWriter_->pushParam(e);
        eventLogRealEventLogged_.store(true, std::memory_order_relaxed);   // freeze the start-state
    }
}

void T5ynthProcessor::beginBulkParamLoad()
{
    // Message thread: BulkParamLoadGuard (importJsonPreset, setStateInformation)
    // and MainPanel::applyLoadedPreset. A legacy XML preset's replaceState
    // (importLegacyXmlPreset) runs before applyLoadedPreset and is under neither.
    eventLogSuppressParamEvents_.store(true, std::memory_order_relaxed);
}

void T5ynthProcessor::endBulkParamLoad(const juce::String& presetName)
{
    eventLogSuppressParamEvents_.store(false, std::memory_order_relaxed);
    if (! eventLogRecordingActive() || eventLogWriter_ == nullptr)
        return;

    // A replay's own start/stop restore is not a session event — no start-state
    // capture, no preset marker into the live log. eventLogRecordingActive()
    // above already says so for the whole transport (#33); this covers the
    // restore call itself by name. (See inReplayTransportRestore().)
    if (inReplayTransportRestore())
        return;

    // A preset/state load before the first musical event IS this session's start
    // patch — re-snapshot it so the .t5evt header carries the patch actually in
    // effect. This is the load that matters in the sticky-enabled case: the ctor
    // runs before standalone's _buffer.t5p (or a DAW's project state) is restored,
    // so capturing at construction would freeze the init patch instead.
    captureEventLogStartStateIfPending();

    PresetLoadedLogEntry e;
    e.timestamp  = eventLogTotalSamples_.load(std::memory_order_relaxed);
    e.presetName = presetName;
    eventLogWriter_->enqueue(e);
}

void T5ynthProcessor::captureEventLogStartStateIfPending()
{
    // Captures the replay start state, but only until the first real event is
    // logged — after that, the running patch no longer equals the tape's t=0
    // patch. Every hook that calls this (enable toggle, preset/state load,
    // prepareToPlay) takes what getStateInformation hands back at that moment,
    // which outside a replay is the live APVTS patch. The last one before the
    // writer opens the file wins: it opens the file, and stamps the header, on
    // the first entry that also sets the latch — a note, a parameter change or
    // a generation. A preset marker does neither; it waits for that entry
    // (#31), so a capture after a marker still reaches the file. Message thread, except
    // prepareToPlay, which the Standalone wrapper may run on the audio-device
    // setup thread and which therefore skips this during a replay (see there).
    //
    // During a replay too: the live APVTS then holds the tape's patch, but
    // getStateInformation hands back the user's (preReplayPatch_), which is the
    // patch Stop puts back. That is the live log's start patch when Record is
    // switched on during a tape, and it has to be taken then: at Stop, the
    // transport values setStateInformation zeroes after its bulk-load guard are
    // logged as the live log's first events, which freeze the start patch
    // before anything after the restore could take it, and the tape opened with
    // none, which Play refuses.
    if (eventLogWriter_ == nullptr
        || ! eventLogEnabled_.load(std::memory_order_relaxed)
        || eventLogRealEventLogged_.load(std::memory_order_relaxed))
        return;

    juce::MemoryBlock stateBlock;
    getStateInformation(stateBlock);
    eventLogWriter_->setStartState(
        juce::Base64::toBase64(stateBlock.getData(), stateBlock.getSize()));
}

void T5ynthProcessor::cancelBulkParamLoad()
{
    eventLogSuppressParamEvents_.store(false, std::memory_order_relaxed);
}

void T5ynthProcessor::recordEventLogGeneration(GenerationEventLogEntry entry, bool wasInternalResynth)
{
    if (! eventLogRecordingActive() || eventLogWriter_ == nullptr)
        return;

    const uint64_t id = eventLogNextGenerationId_.fetch_add(1, std::memory_order_relaxed);
    entry.timestamp    = eventLogTotalSamples_.load(std::memory_order_relaxed);
    entry.generationId = id;
    entry.parentGenerationId = wasInternalResynth
                             ? eventLogLastGenerationId_.load(std::memory_order_relaxed) : 0;

    eventLogWriter_->enqueue(entry);
    eventLogLastGenerationId_.store(id, std::memory_order_relaxed);
    eventLogRealEventLogged_.store(true, std::memory_order_relaxed);   // freeze the start-state
}

void T5ynthProcessor::setEventLogEnabled(bool enabled)
{
    eventLogEnabled_.store(enabled, std::memory_order_relaxed);
    if (auto* s = appProperties_.getUserSettings())
    {
        s->setValue("eventLogEnabled", enabled);
        s->saveIfNeeded();
    }

    // R0: capture the current patch as the replay start state (self-contained
    // .t5evt). On a runtime toggle this grabs exactly what the user is looking at;
    // during a replay, the user's patch beneath the tape, the one Stop gives back.
    if (enabled)
        captureEventLogStartStateIfPending();
}

bool T5ynthProcessor::getEventLogEnabled() const
{
    return eventLogEnabled_.load(std::memory_order_relaxed);
}

// ── MPE device calibration ───────────────────────────────────────────────────

void T5ynthProcessor::setMpePerNoteBendRange (int semitones)
{
    semitones = juce::jlimit (kMpeBendRangeMin, kMpeBendRangeMax, semitones);
    mpePerNoteBendRangeInForce_.store (semitones, std::memory_order_relaxed);
    if (auto* st = appProperties_.getUserSettings())
    {
        st->setValue ("mpePerNoteBendRange", semitones);
        st->saveIfNeeded();
    }
}

int T5ynthProcessor::getMpePerNoteBendRange() const
{
    return mpePerNoteBendRangeInForce_.load (std::memory_order_relaxed);
}

void T5ynthProcessor::setMpeMasterBendRange (int semitones)
{
    semitones = juce::jlimit (kMpeBendRangeMin, kMpeBendRangeMax, semitones);
    mpeMasterBendRangeInForce_.store (semitones, std::memory_order_relaxed);
    if (auto* st = appProperties_.getUserSettings())
    {
        st->setValue ("mpeMasterBendRange", semitones);
        st->saveIfNeeded();
    }
}

int T5ynthProcessor::getMpeMasterBendRange() const
{
    return mpeMasterBendRangeInForce_.load (std::memory_order_relaxed);
}

void T5ynthProcessor::setMpeXFullScaleSemitones (float semitones)
{
    // Divided by on the audio thread, so the clamp is the guarantee that it can
    // never be zero -- and the floor is generous rather than epsilon, because a
    // hundredth of a semitone would make X full-scale on intonation noise.
    semitones = std::isfinite (semitones) ? juce::jlimit (0.25f, 96.0f, semitones)
                                          : kMpeXFullScaleSemitones;   // jlimit passes NaN through
    mpeXFullScaleInForce_.store (semitones, std::memory_order_relaxed);
    if (auto* st = appProperties_.getUserSettings())
    {
        st->setValue ("mpeXFullScale", (double) semitones);
        st->saveIfNeeded();
    }
}

float T5ynthProcessor::getMpeXFullScaleSemitones() const
{
    return mpeXFullScaleInForce_.load (std::memory_order_relaxed);
}

void T5ynthProcessor::observeMpeMessage (const juce::MidiMessage& msg, int channel) noexcept
{
    // Audio thread. Diagnosis only: nothing here decides or consumes anything,
    // and every branch is a relaxed store on a fixed member.
    auto& o = mpeObs_;
    const juce::uint32 bit = (channel >= 1 && channel <= 16)
                           ? (juce::uint32) 1u << (channel - 1) : 0u;

    if (msg.isNoteOn())
    {
        o.noteChannels.fetch_or (bit, std::memory_order_relaxed);
    }
    else if (msg.isPitchWheel())
    {
        o.bendChannels.fetch_or (bit, std::memory_order_relaxed);
        // The EXTENT is per-note lean only. Channel 1 is the master wheel: it is
        // scaled by the master range and never reaches X, so counting it made a
        // plain keyboard with no MPE at all report a full-scale lean in the same
        // read-out that said "MPE is off". Mirrors the split in processBlock.
        if (channel != 1)
        {
            const int w = msg.getPitchWheelValue();
            if (w < o.bendMin.load (std::memory_order_relaxed)) o.bendMin.store (w, std::memory_order_relaxed);
            if (w > o.bendMax.load (std::memory_order_relaxed)) o.bendMax.store (w, std::memory_order_relaxed);
        }
    }
    else if (msg.isChannelPressure())
    {
        if (isMpeMasterChannel (channel)) o.masterPressure.store (true, std::memory_order_relaxed);
        else                              o.memberPressureChannels.fetch_or (bit, std::memory_order_relaxed);
    }
    else if (msg.isAftertouch())
    {
        o.polyPressure.store (true, std::memory_order_relaxed);
    }
    else if (msg.isController() && msg.getControllerNumber() == 74)
    {
        // Every CC74, master channel included: which channels it arrives on is
        // exactly what distinguishes an MPE slide from a ch1 control knob, and
        // hiding the ch1 case would hide the commonest misconfiguration.
        o.timbreChannels.fetch_or (bit, std::memory_order_relaxed);
        const int v = msg.getControllerValue();
        if (v < o.cc74Min.load (std::memory_order_relaxed)) o.cc74Min.store (v, std::memory_order_relaxed);
        if (v > o.cc74Max.load (std::memory_order_relaxed)) o.cc74Max.store (v, std::memory_order_relaxed);
    }
    else
    {
        return;   // counted below only if it was one of the kinds above
    }

    o.messages.fetch_add (1, std::memory_order_relaxed);
}

T5ynthProcessor::MpeStatus T5ynthProcessor::getMpeStatus() const
{
    const auto& o = mpeObs_;
    MpeStatus s;
    s.messages               = o.messages.load (std::memory_order_relaxed);
    s.noteChannels           = o.noteChannels.load (std::memory_order_relaxed);
    s.bendChannels           = o.bendChannels.load (std::memory_order_relaxed);
    s.timbreChannels         = o.timbreChannels.load (std::memory_order_relaxed);
    s.memberPressureChannels = o.memberPressureChannels.load (std::memory_order_relaxed);
    s.masterPressure         = o.masterPressure.load (std::memory_order_relaxed);
    s.polyPressure           = o.polyPressure.load (std::memory_order_relaxed);
    s.rpnRange               = o.rpnRange.load (std::memory_order_relaxed);
    s.rpnChannel             = o.rpnChannel.load (std::memory_order_relaxed);
    s.mcmSeen                = o.mcmSeen.load (std::memory_order_relaxed);
    s.cc74Min                = o.cc74Min.load (std::memory_order_relaxed);
    s.cc74Max                = o.cc74Max.load (std::memory_order_relaxed);
    s.bendMin                = o.bendMin.load (std::memory_order_relaxed);
    s.bendMax                = o.bendMax.load (std::memory_order_relaxed);
    s.perNoteBendRange       = mpePerNoteBendRangeInForce_.load (std::memory_order_relaxed);
    s.masterBendRange        = mpeMasterBendRangeInForce_.load (std::memory_order_relaxed);
    s.xFullScale             = mpeXFullScaleInForce_.load (std::memory_order_relaxed);
    s.memberChannels         = o.memberChannels.load (std::memory_order_relaxed);
    s.upperZoneActive        = o.upperZone.load (std::memory_order_relaxed);
    return s;
}

void T5ynthProcessor::clearMpeObservation()
{
    auto& o = mpeObs_;
    o.messages.store (0, std::memory_order_relaxed);
    o.noteChannels.store (0, std::memory_order_relaxed);
    o.bendChannels.store (0, std::memory_order_relaxed);
    o.timbreChannels.store (0, std::memory_order_relaxed);
    o.memberPressureChannels.store (0, std::memory_order_relaxed);
    o.masterPressure.store (false, std::memory_order_relaxed);
    o.polyPressure.store (false, std::memory_order_relaxed);
    o.rpnRange.store (0, std::memory_order_relaxed);
    o.rpnChannel.store (0, std::memory_order_relaxed);
    o.mcmSeen.store (false, std::memory_order_relaxed);
    // memberChannels/upperZone are NOT reset: they mirror the layout that is
    // actually in force, which "watch again" does not undo. Only the claim that
    // the DEVICE declared it is forgotten, because that is an observation.
    o.cc74Min.store (128, std::memory_order_relaxed);
    o.cc74Max.store (-1, std::memory_order_relaxed);
    o.bendMin.store (16384, std::memory_order_relaxed);
    o.bendMax.store (-1, std::memory_order_relaxed);
}

// ── R2: Replay Transport ──────────────────────────────────────────────────────

bool T5ynthProcessor::startReplay(const EventLogReader& reader)
{
    // Message thread only.
    //
    // Decode and VALIDATE the tape's start patch before touching anything. A tape
    // whose start-state is missing or corrupt would otherwise play its notes against
    // whatever patch happens to be loaded — right notes, wrong sound — and, worse,
    // feed a garbage blob into setStateInformation.
    juce::MemoryOutputStream startStateBytes;
    {
        const auto& startState = reader.getHeader().startStateBase64;
        if (startState.isEmpty() || ! juce::Base64::convertFromBase64(startStateBytes, startState))
            return false;

        std::unique_ptr<juce::XmlElement> probe(
            getXmlFromBinary(startStateBytes.getData(), static_cast<int>(startStateBytes.getDataSize())));
        if (probe == nullptr || ! probe->hasTagName(parameters.state.getType()))
            return false;
    }

    // Stopping first also restores the user's patch, so the snapshot taken below is
    // theirs and not the outgoing tape's. Also a tape a host load superseded
    // whose stop has not run yet (#34): it gives nothing back, and closes it.
    if (isReplayActive() || replayTransportActive_.load(std::memory_order_acquire))
        stopReplay();

    // Play is non-destructive: remember the patch we are about to overwrite, plus the
    // three transport params setStateInformation insists on zeroing.
    // ...and the LRO instrument, which that patch holds only in Csound mode. One
    // read of the mode decides both (see writeState).
    announcePendingParamChanges();
    const bool patchCarriesLro = stateCarriesLro();
    juce::MemoryBlock userPatch;   // published as preReplayPatch_ with the transport, below
    writeState(userPatch, patchCarriesLro);
    if (patchCarriesLro)
        preReplayLro_.reset();
    else
        preReplayLro_ = PreReplayLro { getCsoundOrchestraText(), csoundPrompt_, csoundReading_,
                                       csoundParamsText_, csoundControls_ };
    // ...and what no patch carries in any mode (#36, see PreReplayKept).
    preReplayKept_ = PreReplayKept { authorSettings_, authorSettingsGeneration_,
                                     authorSetParams_, authorAppliedLines_,
                                     lcoEngineMode_, dcoPrevEngineMode_,
                                     midiClockEnabled_.load(std::memory_order_acquire) };
    preReplaySeqRunning_     = parameters.getRawParameterValue(PID::seqRunning)->load();
    preReplayRepromptStance_ = parameters.getRawParameterValue(PID::repromptStance)->load();
    preReplayDcoStance_      = parameters.getRawParameterValue(PID::dcoRepromptStance)->load();

    // Build the state off to the side (allocations, string decode) before it is
    // published — nothing here is visible to the audio thread yet.
    ReplayState state;
    state.noteEvents         = reader.getNoteEvents();
    state.paramEvents        = reader.getParamEvents();
    state.generationEvents   = reader.getGenerationEvents();
    state.sampleRate         = reader.getHeader().sampleRate;

    // ── Rebase and rescale the timeline ──────────────────────────────────────
    // Logged timestamps are absolute samples on the recorder's free-running clock,
    // which starts at plugin CONSTRUCTION, not at record-enable — a log whose first
    // event sits at t=80412160 would otherwise replay 28 minutes of silence before
    // the first note. Subtract the earliest event so the tape starts at zero.
    //
    // They are also counted in the RECORDING device's samples. Replaying a 48 kHz
    // log on a 44.1 kHz device without rescaling would play the whole performance
    // ~8.8 % slow, so convert into the current device's sample domain.
    uint64_t base = std::numeric_limits<uint64_t>::max();
    if (! state.noteEvents.empty())       base = std::min(base, state.noteEvents.front().timestamp);
    if (! state.paramEvents.empty())      base = std::min(base, state.paramEvents.front().timestamp);
    if (! state.generationEvents.empty()) base = std::min(base, state.generationEvents.front().timestamp);
    if (base == std::numeric_limits<uint64_t>::max())
        base = 0;   // empty tape

    const double logSR    = state.sampleRate > 0.0 ? state.sampleRate : 44100.0;
    const double deviceSR = getSampleRate() > 0.0 ? getSampleRate() : logSR;
    const double scale    = deviceSR / logSR;

    const auto rebase = [base, scale](uint64_t t) -> uint64_t
    {
        const uint64_t rel = t > base ? t - base : 0;
        return static_cast<uint64_t>(static_cast<double>(rel) * scale);
    };
    for (auto& n : state.noteEvents)       n.timestamp = rebase(n.timestamp);
    for (auto& p : state.paramEvents)      p.timestamp = rebase(p.timestamp);
    for (auto& g : state.generationEvents) g.timestamp = rebase(g.timestamp);

    // The tape's param values are DENORMALISED, so a number written under an
    // older calibration means something else today. Migrated ONCE here rather
    // than at each apply, so the tape feed on screen shows the same number the
    // parameter will take. The start-state went through migrateValueTree in
    // setStateInformation below; without this the tape would start correct and
    // jump wrong at the first curve event (a logged Lin index of 2 would land on
    // Exp). A tape with no epoch in its header is epoch 0 — see migrateLoggedValue
    // for what that does and does not cover.
    {
        const int tapeEpoch = reader.getHeader().calibEpoch;
        for (auto& p : state.paramEvents)
        {
            p.value = Calibration::migrateLoggedValue(p.paramId, p.value, tapeEpoch);
            // A tape from before seq_engine logged the Step<->Gen bool, which no
            // parameter carries any more.
            if (p.paramId == "gen_seq_running")
            {
                p.paramId = PID::seqEngine;
                p.value = static_cast<float>(p.value > 0.5f ? SeqEngine::Gen : SeqEngine::Step);
            }
        }
    }
    state.totalDurationSamples = rebase(reader.getTotalDurationSamples());
    state.sampleRate = deviceSR;   // the tail check below now lives in the device domain

    // Restore the start-state (decoded and validated at the top) so the engine is in
    // the exact configuration the session was recorded with. setStateInformation
    // guards the param flood itself — do NOT wrap it in a second BulkParamLoadGuard;
    // the suppress flag is a plain bool, not a counter. The transport opens FIRST
    // (#33): from here until stopReplay has given everything back, nothing reaches
    // a live recording — not the transport values this restore resets after its
    // bulk-load guard. inReplayTransportRestore() keeps this restore out of the
    // editor's load count (the replay epoch moved below stands for it).
    {
        // Stash and transport together (#34): a host getStateInformation now
        // reads either the live patch before this restore or the stash.
        const std::lock_guard<std::mutex> stashLock(preReplayPatchMutex_);
        preReplayPatch_ = std::move(userPatch);
        replayTransportActive_.store(true, std::memory_order_release);
    }
    replayRestoreThread_.store(juce::Thread::getCurrentThreadId(), std::memory_order_release);
    setStateInformation(startStateBytes.getData(), static_cast<int>(startStateBytes.getDataSize()));
    replayRestoreThread_.store(nullptr, std::memory_order_release);

    // Publish under the callback lock: processBlock reads replayState_ by
    // reference, so the vectors must not be reseated while a block is in flight.
    // The lock delivers that on Standalone/VST3/AU, where the JUCE wrapper holds
    // it across the whole processBlock call. NOT on CLAP: clap-juce-extensions
    // calls processBlock bare (zero getCallbackLock in its wrapper), so on that
    // format this publish is unsynchronised against a block in flight. Same hole
    // as every other lock-only publish here -- see
    // [[project_processblock_holds_callbacklock]]; it is not specific to this
    // site and is not fixed here.
    {
        const juce::ScopedLock sl(getCallbackLock());
        replayState_ = std::move(state);
        replayPlayhead_.store(0, std::memory_order_relaxed);
        replayDueGenerationId_.store(0, std::memory_order_relaxed);
        replayGenerationBusy_.store(false, std::memory_order_relaxed);
        replayRate_.store(1.0f, std::memory_order_relaxed);   // every tape starts at ×1
        replayRateFrac_ = 0.0;   // audio-thread member, but the callback is held out by this lock
        replayEpoch_.fetch_add(1, std::memory_order_acq_rel);   // invalidates in-flight generations from a prior tape
        replayModeActive_.store(true, std::memory_order_release);
    }

    // Kill anything the user was holding when they hit Play — the audio thread
    // consumes this on its next block (never call voiceManager from here).
    requestMidiPanic();

    replayTimer_.owner = this;
    replayTimer_.startTimerHz(30);   // param application + end-of-tape detection
    return true;
}

void T5ynthProcessor::stopReplay()
{
    // Message thread. A host load that superseded the tape (#34) has already
    // stopped it acting and emptied the patch stash; what is left is given back
    // to nobody — the host's state stands.
    const bool superseded = replayGiveBackSuperseded_.exchange(false, std::memory_order_acq_rel);

    // Whether this Stop asks for an orchestra — the patch's own (Csound mode) or
    // the LRO given back beside it — is read off the request generation (#36).
    uint64_t requestGenerationBefore = 0;
    {
        std::lock_guard<std::mutex> requestLock(csoundRequestMutex_);
        requestGenerationBefore = csoundSwapRequestGeneration_;
    }

    replayTimer_.stopTimer();

    // Clear the flag first so the audio thread stops injecting on the next block;
    // replayState_ itself is left alone (an in-flight block may still be reading it).
    replayModeActive_.store(false, std::memory_order_release);
    replayDueGenerationId_.store(0, std::memory_order_relaxed);
    replayGenerationBusy_.store(false, std::memory_order_relaxed);

    // Release whatever the tape left sounding. Audio-thread-consumed, so this is
    // safe from the message thread — unlike calling voiceManager.allNotesOff() here.
    requestMidiPanic();

    // Hand the user their patch back (see preReplayPatch_). Done after the flag is
    // cleared; the live log stays closed until the end of this function
    // (replayTransportActive_). inReplayTransportRestore() keeps the restore out of
    // the editor's load count.
    juce::MemoryBlock patch;
    {
        // A copy, and the stash stays until the end of this function (#34): a host
        // getStateInformation during the restore then still gets the user's patch,
        // not a half-restored one. Restored once; it is cleared at the end whatever
        // the restore did.
        const std::lock_guard<std::mutex> stashLock(preReplayPatchMutex_);
        patch = preReplayPatch_;
    }
    if (! superseded && patch.getSize() > 0)
    {
        replayRestoreThread_.store(juce::Thread::getCurrentThreadId(), std::memory_order_release);
        setStateInformation(patch.getData(), static_cast<int>(patch.getSize()));
        replayRestoreThread_.store(nullptr, std::memory_order_release);

        // setStateInformation zeroes these unconditionally ("no acoustic surprise on
        // session reopen"). Correct for a host reopening a project; wrong here, where
        // Stop Replay promises the user the state they left. Put them back.
        const auto restore = [this](const char* pid, float v)
        {
            if (auto* p = parameters.getParameter(pid))
                p->setValueNotifyingHost(p->convertTo0to1(v));
        };
        restore(PID::seqRunning,      preReplaySeqRunning_);
        restore(PID::repromptStance,  preReplayRepromptStance_);
        restore(PID::dcoRepromptStance, preReplayDcoStance_);
    }

    // The LRO instrument the patch did not carry (see preReplayLro_). After the
    // patch: restored in a neural mode, it leaves the csound fields as the tape
    // set them, and this puts the user's back. Knob NAMES only, as
    // setStateInformation does: the twelve values are parameters and came back
    // with the patch. The orchestra is requested only where the tape changed
    // it, so a tape that left it alone does not cost a recompile — and, while
    // Csound is not sounding, without the crossfade (#36): the engine it
    // replaces holds the tape's instrument, which the switch back to the LRO
    // would otherwise crossfade from under a held note.
    if (preReplayLro_ && superseded)
        preReplayLro_.reset();
    if (preReplayLro_)
    {
        const PreReplayLro lro = std::move(*preReplayLro_);
        preReplayLro_.reset();
        if (getCsoundOrchestraText() != lro.orchestra)
            requestCsoundOrchestra(lro.orchestra,
                /*adoptWithoutFade=*/ static_cast<int>(paramCache.engineMode->load())
                                          != static_cast<int>(EngineMode::Csound));
        setCsoundPrompt(lro.prompt);
        setCsoundReading(lro.reading);
        setCsoundParamsText(lro.paramsText);
        setCsoundControls(lro.controls, /*applyValues=*/false);
    }

    // What no patch carries (#36, see PreReplayKept), once the restore has reset
    // or forgotten it: the two remembered engine modes, the MIDI clock, and the
    // author's settings request exactly as it stood — its generation (the LRO
    // card adopted that one and would otherwise call it "a different patch")
    // and the record of what it borrowed, so those knobs can still be handed
    // back. With the patch back as well, that is the state before Play, so in
    // Csound mode with KNOBS on nothing more is done: taking the request again
    // would write the author's values over knobs the player had moved. Where it
    // may not hold, the borrowed knobs go back now — including the ones a host
    // flip to a neural mode just before Play left on the patch with the
    // give-back still pending; a knob the player moved stays theirs.
    if (preReplayKept_ && superseded)
        preReplayKept_.reset();
    if (preReplayKept_)
    {
        PreReplayKept kept = std::move(*preReplayKept_);
        preReplayKept_.reset();
        lcoEngineMode_     = kept.lcoEngineMode;
        dcoPrevEngineMode_ = kept.dcoPrevEngineMode;
        setMidiClockEnabled(kept.midiClockEnabled);
        authorSettings_           = std::move(kept.authorSettings);
        authorSettingsGeneration_ = kept.authorSettingsGeneration;
        authorSetParams_          = std::move(kept.authorSetParams);
        authorAppliedLines_       = std::move(kept.authorAppliedLines);
        ++authorSettingsRevision_;
        if (! authorMayHoldSettings())
            releaseAuthorSettings();
    }

    // An orchestra this Stop asked for — the patch's own or the given-back LRO —
    // compiles where nobody may be watching (#36): the compile watch opens when
    // Csound plays (takeLroGiveBackWatch), and a failed compile of it is asked
    // again once (lroGiveBackRetryOwed_) instead of leaving the tape's
    // instrument in the engine.
    {
        std::lock_guard<std::mutex> requestLock(csoundRequestMutex_);
        if (csoundSwapRequestGeneration_ != requestGenerationBefore)
        {
            lroGiveBackGeneration_ = csoundSwapRequestGeneration_;
            lroGiveBackWatchOwed_.store(true, std::memory_order_release);
        }
    }

    // Everything is given back: the live log may record again (#33). Lowered
    // last, so neither the restore above nor anything the tape left running —
    // a sequencer, a step still in flight — lands in it on the tape's patch.
    // The stash goes with it (#34): from here getStateInformation reads the
    // live patch, which is the user's again.
    const std::lock_guard<std::mutex> stashLock(preReplayPatchMutex_);
    preReplayPatch_.reset();
    replayTransportActive_.store(false, std::memory_order_release);
}

void T5ynthProcessor::supersedeReplayForHostLoad()
{
    // Any thread (a host's setStateInformation), so only what is safe from any
    // thread happens here (#34). Running stopReplay from here raced the
    // message-thread state it gives back and the tape timer's own callback. The
    // tape stops acting at once: the audio thread injects nothing from its next
    // block, and the tape timer's tick returns. The stash goes, so the host's
    // state is what a save reads from now on and what Stop leaves standing.
    // The message thread finishes the stop (handleAsyncUpdate), giving nothing
    // back, and tells the editor.
    replayModeActive_.store(false, std::memory_order_release);
    replayGiveBackSuperseded_.store(true, std::memory_order_release);
    {
        const std::lock_guard<std::mutex> stashLock(preReplayPatchMutex_);
        preReplayPatch_.reset();
    }
    requestMidiPanic();
    replayEndedByHostLoadTag_.store(replayEpoch_.load(std::memory_order_acquire) + 1,
                                    std::memory_order_release);
    triggerAsyncUpdate();
}

bool T5ynthProcessor::takeDueReplayGeneration(GenerationEventLogEntry& out)
{
    // Message thread. Claim the busy slot BEFORE consuming the due flag: taking the
    // flag first would leave a window in which the audio thread sees flag==0 and
    // busy==false and arms a second generation, breaking "one in flight".
    bool expected = false;
    if (! replayGenerationBusy_.compare_exchange_strong(expected, true,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_acquire))
        return false;

    const uint64_t oneBased = replayDueGenerationId_.exchange(0, std::memory_order_acquire);
    const size_t   idx      = static_cast<size_t>(oneBased) - 1;
    if (oneBased == 0 || idx >= replayState_.generationEvents.size())
    {
        replayGenerationBusy_.store(false, std::memory_order_release);   // nothing due; hand the slot back
        return false;
    }

    out = replayState_.generationEvents[idx];
    return true;
}

void T5ynthProcessor::replayGenerationFinished(uint32_t epoch)
{
    // A generation dispatched for a previous tape must not release the current
    // tape's slot — its own slot was already reset by that tape's startReplay().
    if (epoch != replayEpoch_.load(std::memory_order_acquire))
        return;
    replayGenerationBusy_.store(false, std::memory_order_release);
}

void T5ynthProcessor::replayTimerTick()
{
    // Message thread, 30 Hz. Param application is deliberately NOT sample-accurate:
    // a parameter landing a few ms late is inaudible, and setValueNotifyingHost
    // locks — it can never run on the audio thread.
    if (! isReplayActive())
        return;

    const uint64_t playhead = replayPlayhead_.load(std::memory_order_relaxed);
    auto& params = replayState_.paramEvents;

    // The logged value is DENORMALISED (APVTS::Listener hands parameterChanged the
    // denormalised value), so it goes back in through convertTo0to1 — the same
    // idiom every other programmatic param write in this file uses.
    while (replayState_.nextParamIdx < params.size()
           && params[replayState_.nextParamIdx].timestamp <= playhead)
    {
        const auto& pe = params[replayState_.nextParamIdx++];
        if (auto* p = parameters.getParameter(pe.paramId))
            p->setValueNotifyingHost(p->convertTo0to1(pe.value));
    }

    // End of tape: stop once the playhead has passed the last event, plus a short
    // tail so final releases ring out rather than being cut by the panic.
    const uint64_t tail = static_cast<uint64_t>(replayState_.sampleRate * 2.0);
    if (playhead > replayState_.totalDurationSamples + tail)
    {
        stopReplay();
        if (onReplayFinished)
            onReplayFinished();
    }
}

juce::NormalisableRange<float> T5ynthProcessor::makeDurationRange(float maxSeconds)
{
    // Single source for the Duration range's skew + snapping. The APVTS
    // parameter is registered once at the global maximum (120s) so it can hold
    // any model's duration; PromptPanel narrows the *slider* per model (11s
    // default, 120s for SA3) via setNormalisableRange using this same factory,
    // so the slider feel and the snapping never drift from the parameter.
    return juce::NormalisableRange<float>(0.1f, maxSeconds,
        convertSkew03From0To1,
        convertSkew03To0To1,
        snapGenerationDuration);
}

juce::AudioProcessorValueTreeState::ParameterLayout T5ynthProcessor::createParameterLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    // Helper: build a juce::StringArray of display labels from any
    // BlockParams.h kEntries table. Keeps AudioParameterChoice construction
    // in sync with the single source of truth.
    auto toChoices = [](const auto& entries) {
        juce::StringArray arr;
        for (const auto& e : entries) arr.add(e.label);
        return arr;
    };

    // Oscillator
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::oscScan, 1}, "Scan Position",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.0f));

    // Voice count: Mono, 4, 6, 8, 12, 16
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::voiceCount, 1}, "Voice Count",
        toChoices(VoiceCount::kEntries), 3)); // default 8

    // Tuning system
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::tuning, 1}, "Tuning",
        toChoices(TuningType::kEntries), 0)); // default 12-TET

    // Amplitude Envelope (A=0, D=200ms, S=10%, R=180ms)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampAttack, 1}, "Attack",
        juce::NormalisableRange<float>(0.0f, 5000.0f, 0.1f, 0.3f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampDecay, 1}, "Decay",
        juce::NormalisableRange<float>(0.0f, 5000.0f, 0.1f, 0.3f), 200.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampSustain, 1}, "Sustain",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.1f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampRelease, 1}, "Release",
        juce::NormalisableRange<float>(0.0f, 10000.0f, 0.1f, 0.3f), 180.0f));

    // Filter
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::filterCutoff, 1}, "Filter Cutoff",
        juce::NormalisableRange<float>(20.0f, 20000.0f, 0.1f, 0.25f), 20000.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::filterResonance, 1}, "Filter Resonance",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::filterType, 1}, "Filter Type",
        toChoices(FilterType::kEntries), 1));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::filterSlope, 1}, "Filter Slope",
        toChoices(FilterSlope::kEntries), 1));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::filterMix, 1}, "Filter Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f), 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::filterKbdTrack, 1}, "Filter Kbd Track",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::filterDrive, 1}, "Filter Drive",
        juce::NormalisableRange<float>(0.0f, 36.0f, 0.1f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::filterDriveOs, 1}, "Filter Drive OS",
        toChoices(FilterDriveOs::kEntries), FilterDriveOs::X2));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::filterAlgorithm, 1}, "Filter Algorithm",
        toChoices(FilterAlgorithm::kEntries), FilterAlgorithm::SVF));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::filterWarpStyle, 1}, "Filter Warp Style",
        toChoices(FilterWarpStyle::kEntries), FilterWarpStyle::Tanh));

    // Delay
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::delayTime, 1}, "Delay Time",
        juce::NormalisableRange<float>(1.0f, 2000.0f, 0.1f, 0.35f), 250.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::delayFeedback, 1}, "Delay Feedback",
        juce::NormalisableRange<float>(0.0f, 0.95f), 0.35f));
    // Mix defaults are knob positions, so they mean something different under the
    // epoch-5 FxMixLaw and CANNOT be migrated (a default is not a stored value).
    // Both effect TYPES default to Off, so there is no old default sound to
    // preserve — these are simply where the knob starts when an effect is switched
    // on, chosen for what they now produce. Under the old law delayMix 0.30 meant
    // -3.8 dB wet/dry (with the default feedback) and reverbMix 0.25 meant -3.5 dB
    // on the plate but -12.3 dB on Algo — the same number, two different sounds.
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::delayMix, 1}, "Delay Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.3f));   // -12.0 dB W/D

    // The amplifier chain: distortion -> chorus -> phaser -> tremolo, ahead of
    // delay and reverb (src/dsp/AmpEffects.h). BJ, 2026-07-31, asked for these
    // "ggf noch ohne UI", so they are declared here and reachable through the
    // author shelf and presets, with no control surface yet.
    //
    // EVERY DEFAULT IS OFF. Adding parameters to a shipping synth may not change
    // one existing preset, and an APVTS default is what every preset written
    // before today will load. 0 dB of drive, 0 depth, 0 mix.
    // The four bypasses. ON by default, which is the state every patch written
    // before them was in: the chain's OFF has always been "mix or depth at 0",
    // and that still holds — this switch only adds a way to silence an effect
    // without moving its settings, which is what the panel's OFF cell needs.
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::fxDistOn, 1}, "Dist On", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::fxChorusOn, 1}, "Chorus On", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::fxPhaserOn, 1}, "Phaser On", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::fxTremOn, 1}, "Trem On", true));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxDistDrive, 1}, "Dist Drive",
        juce::NormalisableRange<float>(0.0f, 36.0f, 0.1f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxDistMix, 1}, "Dist Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxTremRate, 1}, "Trem Rate",
        juce::NormalisableRange<float>(0.05f, 20.0f, 0.01f, 0.4f), 5.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxTremDepth, 1}, "Trem Amt",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxTremStereo, 1}, "Trem Stereo",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    // Sine first because that is what the tremolo was before it had a choice —
    // the default has to leave every existing patch sounding as it did.
    {
        juce::StringArray tremWaveLabels;
        for (const auto& e : TremWave::kEntries) tremWaveLabels.add(e.label);
        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{PID::fxTremWave, 1}, "Trem Wave",
            tremWaveLabels, TremWave::Sine));
    }
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxChorusRate, 1}, "Chorus Rate",
        juce::NormalisableRange<float>(0.05f, 10.0f, 0.01f, 0.5f), 0.8f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxChorusDepth, 1}, "Chorus Amt",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.35f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxChorusMix, 1}, "Chorus Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxPhaserRate, 1}, "Phaser Rate",
        juce::NormalisableRange<float>(0.02f, 10.0f, 0.01f, 0.5f), 0.4f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxPhaserDepth, 1}, "Phaser Amt",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxPhaserFeedback, 1}, "Phaser Feedback",
        juce::NormalisableRange<float>(-0.95f, 0.95f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::fxPhaserMix, 1}, "Phaser Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));

    // Reverb
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::reverbMix, 1}, "Reverb Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.3f));   // -15.6 dB W/D,
        // now identical for Algo and Plate. 0.25 would read -18.0 dB — audible but
        // shy for a starting point.

    // Algorithmic reverb parameters (only active when reverb_type == Algo)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::algoRoom, 1}, "Algo Room",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.7f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::algoDamping, 1}, "Algo Damping",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.4f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::algoWidth, 1}, "Algo Width",
        juce::NormalisableRange<float>(0.0f, 1.0f), 1.0f));

    // Generation
    // Alpha: quadratic curve around 0 for fine control near center (±0.15 sensitive zone)
    auto alphaRange = juce::NormalisableRange<float>(-2.0f, 2.0f,
        [](float s, float e, float n) {
            float c = n * 2.0f - 1.0f;
            float curved = (c >= 0.0f ? 1.0f : -1.0f) * c * c;
            return s + (e - s) * (curved * 0.5f + 0.5f);
        },
        [](float s, float e, float v) {
            float norm = (v - s) / (e - s);
            float c = norm * 2.0f - 1.0f;
            float uncurved = (c >= 0.0f ? 1.0f : -1.0f) * std::sqrt(std::abs(c));
            return uncurved * 0.5f + 0.5f;
        },
        snapGenerationAlpha);
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genAlpha, 1}, "Alpha",
        alphaRange, 0.0f));

    auto magnitudeRange = juce::NormalisableRange<float>(0.001f, 5.0f,
        convertSkew03From0To1,
        convertSkew03To0To1,
        snapGenerationMagnitude);
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genMagnitude, 1}, "Magnitude",
        magnitudeRange, 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genNoise, 1}, "Noise",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f, 0.3f), 0.0f));
    // Resynth (init_audio / i2i): a single Off->Full amount, no separate toggle —
    // the slider's minimum IS off. 0 = ordinary text-only generation; turning up
    // feeds the last raw generation back as the denoise seed so each render evolves
    // from the previous one, and 1 = full effect (output follows the fed-back
    // source most strongly). buildInferenceRequest maps the amount onto SA3's
    // MEASURED useful init_noise band (0.48..0.05); 0 sends no init_audio at all.
    // Default off so normal SA3 generation is unchanged until you opt in.
    // 0.05 grid (21 steps): the six named anchors (0 / .05 / .25 / .5 / .75 / 1 →
    // Off / Min / Subtle / Medium / Strong / Full) all land exactly on the grid so
    // the word readout maps one-to-one to a click-stop and "Full" is unambiguously
    // the rightmost stop; "Min" is the smallest active step (one grid notch above
    // Off). The 0.05 steps in between let you dial a value the words don't name (the
    // readout shows a percentage off-anchor). Drift modulates resynth through an
    // override path, not this param, so the stepped base does not coarsen drift's sweep.
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::resynthAmount, 1}, "Resynth",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.05f), 0.0f));

    // Semantic self-listening loop (CLAP ear → LLM interpreter → next prompt).
    // Read message-thread-only at generation time (PromptPanel::runSemanticLoopStep
    // + buildInferenceRequest's init_noise override) — deliberately NOT in
    // ParamCache / BlockParams / processBlock (no audio-thread consumer; an APVTS
    // lookup there would be a pure idle-CPU regression). Both default to index 0
    // (stance Off → loop disabled; coupling alpha → A anchor / B rewritten).
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::repromptStance, 1}, "Re-Prompt Stance",
        toChoices(RepromptStance::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::repromptCoupling, 1}, "Re-Prompt Coupling",
        toChoices(RepromptCoupling::kEntries), 0));
    // DCO panel's own Re-Prompt stance (docs/DCO_REPROMPT_CONCEPT.md) — a SEPARATE
    // parameter from repromptStance above (paradigm isolation), reusing the same
    // RepromptStance::kEntries table (the DCO stance bar's glyphs are index-
    // hardwired to that order; a curated DCO-specific stance set is a documented
    // follow-up, not this slice). Read message-thread-only by PromptPanel, same as
    // repromptStance — no audio-thread consumer.
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::dcoRepromptStance, 1}, "DCO Re-Prompt Stance",
        toChoices(RepromptStance::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::resynthSource, 1}, "Resynth Source",
        toChoices(ResynthSource::kEntries), 0));   // default 0 = Internal (self-feedback)

    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genAxesAmount, 1}, "Axes Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 1.0f));

    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genDuration, 1}, "Duration",
        // The parameter spans the global maximum (120s). The *slider* ceiling is
        // model-dependent (PromptPanel::applyDurationRangeForCurrentModel): 11s
        // for SAO/AudioLDM2 — T5ynth's short-sound default — and 120s for SA3,
        // whose rotary-DiT generates variable-length, music-scale audio for
        // embedded/deconstructed samples. The slider can't exceed its model's
        // real ceiling; the parameter just has to be able to hold 120s.
        makeDurationRange(120.0f), 3.0f));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::infSteps, 1}, "Steps", 1, 100, 8));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genCfg, 1}, "CFG Scale",
        juce::NormalisableRange<float>(1.0f, 15.0f, 0.1f), 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genStart, 1}, "Start Position",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genSeed, 1}, "Seed", -1, 999999999, 123456789));

    // Engine mode
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::engineMode, 1}, "Engine Mode",
        toChoices(EngineMode::kEntries), 0));
    // Whether an authored LRO instrument may also set the synth's own knobs.
    // Default OFF: the knobs are the player's until the player says otherwise.
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::lcoSetsParams, 1}, "LRO Sets Synth Params", false));
    // The twelve knobs an authored LRO instrument gives the player — the
    // library parameters its body kept (backend/lco_write.py, LroControls.h).
    // They exist ALWAYS and under these fixed ids, even when no orchestra has
    // one: a parameter that came and went with the sound could be neither
    // automated nor stored in a preset, and the host would drop its automation
    // lane every time a new instrument was written. What each one MEANS is not
    // decided here — the name over the slider is the library's, travelling with
    // the instrument. 0.5 is what a channel nothing reads sits at in the
    // orchestra head, so an unused knob reads the same on both sides.
    {
        static constexpr const char* kLroIds[] = {
            PID::lroP1a, PID::lroP1b, PID::lroP1c, PID::lroP1d,
            PID::lroP2a, PID::lroP2b, PID::lroP2c, PID::lroP2d,
            PID::lroP3a, PID::lroP3b, PID::lroP3c, PID::lroP3d };
        for (int i = 0; i < 12; ++i)
            params.push_back(std::make_unique<juce::AudioParameterFloat>(
                juce::ParameterID{kLroIds[i], 1},
                // charToString, not String(char): juce::String has no char
                // constructor, so a char promotes to int and picks String(int)
                // — the host's automation list would read "LRO 197".
                "LRO " + juce::String(1 + i / 4)
                       + juce::String::charToString(
                             static_cast<juce::juce_wchar>("abcd"[i % 4])),
                juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.5f));
    }
    // One level per part, on the scaffold's `osc1vol`…`osc3vol`. Default 1.0 is
    // not a taste: it is the constant those channels held while nothing wrote
    // them, so every preset and every already-authored orchestra sounds exactly
    // as before until the player moves one.
    {
        static constexpr const char* kLvlIds[] = {
            PID::lroLvl1, PID::lroLvl2, PID::lroLvl3 };
        for (int i = 0; i < 3; ++i)
            params.push_back(std::make_unique<juce::AudioParameterFloat>(
                juce::ParameterID{kLvlIds[i], 1},
                "LRO Level " + juce::String(1 + i),
                juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 1.0f));
    }
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::freezeTexture, 1}, "Granular Texture",
        toChoices(FreezeTexture::kEntries), FreezeTexture::Silk));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::freezeStereo, 1}, "Granular Stereo",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.25f));

    // Mod envelopes ENV 2..5 (A=0, D=2500ms, S=10%, R=4000ms, Amt=0)
    for (int i = 0; i < kNumModEnvs; ++i)
    {
        const auto& id = PID::modEnv[i];
        const juce::String n = "Mod" + juce::String(i + 1) + " ";
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.attack, 1}, n + "Attack",
            juce::NormalisableRange<float>(0.0f, 5000.0f, 0.1f, 0.3f), 0.0f));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.decay, 1}, n + "Decay",
            juce::NormalisableRange<float>(0.0f, 5000.0f, 0.1f, 0.3f), 2500.0f));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.sustain, 1}, n + "Sustain",
            juce::NormalisableRange<float>(0.0f, 1.0f), 0.1f));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.release, 1}, n + "Release",
            juce::NormalisableRange<float>(0.0f, 10000.0f, 0.1f, 0.3f), 4000.0f));
    }

    // LFO 1 (reference defaults: rate=2.0, depth=0, sine)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::lfo1Rate, 1}, "LFO1 Rate",
        juce::NormalisableRange<float>(0.01f, 30.0f, 0.01f, 0.3f), 2.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::lfo1Depth, 1}, "LFO1 Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo1Wave, 1}, "LFO1 Wave",
        toChoices(LfoWave::kEntries), 0));

    // LFO 2 (reference defaults: rate=0.5, depth=0, triangle)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::lfo2Rate, 1}, "LFO2 Rate",
        juce::NormalisableRange<float>(0.01f, 30.0f, 0.01f, 0.3f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::lfo2Depth, 1}, "LFO2 Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo2Wave, 1}, "LFO2 Wave",
        toChoices(LfoWave::kEntries), 1));

    // LFO 3 (defaults: rate=0.2, depth=0, sine)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::lfo3Rate, 1}, "LFO3 Rate",
        juce::NormalisableRange<float>(0.01f, 30.0f, 0.01f, 0.3f), 0.2f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::lfo3Depth, 1}, "LFO3 Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo3Wave, 1}, "LFO3 Wave",
        toChoices(LfoWave::kEntries), 0));

    // MIDI aftertouch performance routing: one bipolar amount per target
    // (-1..+1, default 0 = off). Each AT target owns its signed depth; the UI
    // binds to these per-target floats.
    {
        struct AtTarget { const char* pid; const char* name; };
        const AtTarget atTargets[] = {
            { PID::aftertouchAmtLfo1Depth,   "AT LFO1 Amount"   },
            { PID::aftertouchAmtLfo2Depth,   "AT LFO2 Amount"   },
            { PID::aftertouchAmtLfo3Depth,   "AT LFO3 Amount"   },
            { PID::aftertouchAmtEnv1Sustain, "AT ENV1 Sustain" },
            { PID::aftertouchAmtEnv2Sustain, "AT ENV2 Sustain" },
            { PID::aftertouchAmtEnv3Sustain, "AT ENV3 Sustain" },
            { PID::aftertouchAmtCutoff,      "AT Cutoff"       },
            { PID::aftertouchAmtResonance,   "AT Resonance"    },
            { PID::aftertouchAmtScan,        "AT Scan"         },
            { PID::aftertouchAmtDca,         "AT DCA"          },
            { PID::aftertouchAmtPitch,       "AT Pitch"        },
            { PID::aftertouchAmtNoiseLevel,  "AT Noise"        },
            { PID::aftertouchAmtEnv4Sustain, "AT ENV4 Sustain" },
            { PID::aftertouchAmtEnv5Sustain, "AT ENV5 Sustain" },
            { PID::aftertouchAmtCache,       "AT Cache"        },
            { PID::aftertouchAmtSnap,        "AT Snap"         },
        };
        // Honest linear bipolar amount, 0.01 step (two decimals). The DSP
        // full-scales are musical, so the control needs no skew or 1/1000-scale
        // values — the whole travel maps to a usable range. AT→Cutoff feeds the
        // shared cutoff bus, whose own depth law (ModCalib::cutoffDepthCurve)
        // curves this position on the way in: ±4 oct at 0.67, ±10 at full.
        for (const auto& a : atTargets)
            params.push_back(std::make_unique<juce::AudioParameterFloat>(
                juce::ParameterID{ a.pid, 1 }, a.name,
                juce::NormalisableRange<float>(-1.0f, 1.0f, 0.01f), 0.0f));

        // One source per target, beside its amount. Three rows start wired
        // (ExprSource::defaultFor): DCA on Z, Cutoff and Scan on Y. The other
        // thirteen start on None -- a fresh patch says what it is instead of
        // arming fourteen depths at once, and the column reads at a glance.
        // A default per row rather than one for the whole column because the
        // column is sixteen different things, and "which axis should this be on"
        // has sixteen answers, thirteen of them "none yet".
        static_assert(sizeof(atTargets) / sizeof(atTargets[0])
                          == AftertouchTarget::kCount - 1,
                      "Every target but None needs an amount AND a source.");
        for (int t = 1; t < AftertouchTarget::kCount; ++t)
            params.push_back(std::make_unique<juce::AudioParameterChoice>(
                juce::ParameterID{ kExprSrcPid[t], 1 },
                juce::String("Expr Source ") + AftertouchTarget::kEntries[t].label,
                toChoices(ExprSource::kEntries), ExprSource::defaultFor(t)));
    }

    // Drift LFO
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::driftEnabled, 1}, "Drift Enabled", false));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::driftRegen, 1}, "Regenerate",
        toChoices(DriftRegen::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::driftCrossfade, 1}, "Drift Crossfade",
        juce::NormalisableRange<float>(0.0f, 2000.0f, 1.0f), 200.0f));
    // Offline cache take. Not automatable: it does not shape a sound, it decides
    // how the cache RECORDS one — a take that is paced by the machine it runs on
    // captures a different stretch of the drift on a fast box than on a slow one.
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::cacheAsync, 1}, "Cache Offline Take", false,
        juce::AudioParameterBoolAttributes().withAutomatable(false)));
    // Drift rate floor = 1/128 Hz = 128 s/cycle (≈ 64 bars @120 BPM): the slowest
    // genuinely useful drift on T5ynth's short sounds — slower than that the cycle
    // is effectively static within a note. Free mode displays the period (s/cyc);
    // the param stays Hz with a log skew. Pre-existing sub-floor drift clamps up
    // to the floor on load (raising a floor is inherently lossy — accepted).
    // Default 0.25 Hz (4 s/cyc) = the 2/1 sync division @120 BPM, so a fresh
    // drift idles at the same musical rate whether free-running or BPM-synced.
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::drift1Rate, 1}, "Drift1 Rate",
        juce::NormalisableRange<float>(1.0f / 128.0f, 2.0f, 0.001f, 0.3f), 0.25f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::drift1Depth, 1}, "Drift1 Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::drift2Rate, 1}, "Drift2 Rate",
        juce::NormalisableRange<float>(1.0f / 128.0f, 2.0f, 0.001f, 0.3f), 0.25f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::drift2Depth, 1}, "Drift2 Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::drift3Rate, 1}, "Drift3 Rate",
        juce::NormalisableRange<float>(1.0f / 128.0f, 2.0f, 0.001f, 0.3f), 0.25f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::drift3Depth, 1}, "Drift3 Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));

    // Drift targets + waveform selection
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift1Target, 1}, "Drift1 Target",
        toChoices(DriftTarget::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift2Target, 1}, "Drift2 Target",
        toChoices(DriftTarget::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift1Wave, 1}, "Drift1 Wave",
        toChoices(DriftWave::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift2Wave, 1}, "Drift2 Wave",
        toChoices(DriftWave::kEntries), 0));

    // Drift 3 target + waveform (was missing — drift3 rate/depth existed but had no target/wave)
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift3Target, 1}, "Drift3 Target",
        toChoices(DriftTarget::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift3Wave, 1}, "Drift3 Wave",
        toChoices(DriftWave::kEntries), 0));

    // ENV Amount (per envelope)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampAmount, 1}, "Amp Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f), 1.0f));
    for (int i = 0; i < kNumModEnvs; ++i)
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{PID::modEnv[i].amount, 1},
            "Mod" + juce::String(i + 1) + " Amount",
            juce::NormalisableRange<float>(0.0f, 1.0f), 1.0f));

    // Global velocity amount: how strongly note velocity scales EVERY envelope's
    // peak — i.e. the env's depth on whatever it targets (DCA loudness, filter,
    // pitch, scan…). 1.0 = full (peak == velocity), 0.0 = velocity-independent.
    // Orthogonal to the per-env Amt (static depth); see SynthVoice::velPeakScale.
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::velAmt, 1}, "Velocity Amount",
        juce::NormalisableRange<float>(0.0f, 1.0f), 1.0f));

    // Per-stage velocity sensitivity, signed [-1..+1]: velocity→stage TIME only
    // (A/D/R), default 0 (no velocity effect). Velocity→peak is velAmt above; the
    // held level is expressed via Aftertouch, not velocity.
    auto addVelSens = [&params](const char* id, const juce::String& name, float def) {
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id, 1}, name,
            juce::NormalisableRange<float>(-1.0f, 1.0f), def));
    };
    addVelSens(PID::ampAttackVelSens,  "Amp Attack Vel Sens",  0.0f);
    addVelSens(PID::ampDecayVelSens,   "Amp Decay Vel Sens",   0.0f);
    addVelSens(PID::ampReleaseVelSens, "Amp Release Vel Sens", 0.0f);
    for (int i = 0; i < kNumModEnvs; ++i)
    {
        const auto& id = PID::modEnv[i];
        const juce::String n = "Mod" + juce::String(i + 1) + " ";
        addVelSens(id.attackVelSens,  n + "Attack Vel Sens",  0.0f);
        addVelSens(id.decayVelSens,   n + "Decay Vel Sens",   0.0f);
        addVelSens(id.releaseVelSens, n + "Release Vel Sens", 0.0f);
    }

    // ENV Loop (per envelope)
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::ampLoop, 1}, "Amp Loop", false));
    for (int i = 0; i < kNumModEnvs; ++i)
        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID{PID::modEnv[i].loop, 1},
            "Mod" + juce::String(i + 1) + " Loop", false));

    // ENV Curve — a CONTINUOUS per-stage bend since 2026-08-05, not the five-step
    // choice it was: -1 Log … -0.5 SLog … 0 Lin … +0.5 SExp … +1 Exp. The five old
    // shapes are those five VALUES exactly (ADSREnvelope.h), so no stored patch
    // changes its curve: the .t5p JSON stores the shape by key and maps straight
    // onto the anchor, and the APVTS XML in a DAW session or a .t5p snapshot
    // stores the raw index and travels through Calibration epoch 9.
    //
    // The range is ASYMMETRIC and differs by stage, because the extra travel BJ
    // asked for is one-sided (EnvCurve::kBendSag): an attack may go past Log, a
    // decay and a release past Exp. Consequence, stated because it is the one
    // thing this cannot carry over: a stored NORMALISED value no longer means
    // what it did. Nothing of ours reads one — but a DAW automation lane does,
    // and a lane written against the old 5-way choice now lands one shape off
    // (0.5 was Lin and is SLog on an attack). Lanes are the host's, not in our
    // state, so there is nothing to migrate; it is worth one look at any session
    // that automated an envelope curve.
    static_assert(EnvCurve::kBendSag == kMaxEnvBend,
                  "The parameter range and the DSP's bend clamp must agree.");
    const auto attackBendRange = juce::NormalisableRange<float>(
        -EnvCurve::kBendSag, EnvCurve::kBendPole, EnvCurve::kBendStep);
    const auto fallBendRange = juce::NormalisableRange<float>(
        -EnvCurve::kBendPole, EnvCurve::kBendSag, EnvCurve::kBendStep);
    // A DAW's automation list showed the shape's NAME while this was a choice.
    // It still does: the bend reads as the pole it leans to and how far, and the
    // five old words are accepted back (a typed "SExp" is +0.5, "Exp" is +1).
    // Without the pair, a host that lets you type would take its own read-out
    // ("Exp 0.50") apart as the number 0.
    const auto curveBendAttrs = juce::AudioParameterFloatAttributes()
        .withStringFromValueFunction([] (float v, int) -> juce::String
        {
            // "Lin" is decided by the digits that get PRINTED. A separate
            // threshold would let a value just outside it still print "0.00",
            // and a host that types its own read-out back reads that magnitude
            // as 0, i.e. as the pole — Lin would jump to Exp on a round-trip.
            const auto mag = juce::String(std::abs(v), 2);
            if (mag == "0.00") return "Lin";
            return juce::String(v > 0.0f ? "Exp " : "Log ") + mag;
        })
        .withValueFromStringFunction([] (const juce::String& text) -> float
        {
            const auto s = text.trim();
            const float mag = std::abs(s.retainCharacters("0123456789.+-").getFloatValue());
            const bool hasMag = mag > 0.0f;
            if (s.startsWithIgnoreCase("slog") || s.startsWithIgnoreCase("softlog"))
                return hasMag ? -mag : -0.5f;
            if (s.startsWithIgnoreCase("sexp") || s.startsWithIgnoreCase("softexp"))
                return hasMag ? mag : 0.5f;
            if (s.startsWithIgnoreCase("log")) return hasMag ? -mag : -1.0f;
            if (s.startsWithIgnoreCase("exp")) return hasMag ? mag : 1.0f;
            if (s.startsWithIgnoreCase("lin")) return 0.0f;
            return s.getFloatValue();
        });
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampAttackCurve, 2},  "Amp Attack Curve",  attackBendRange,
        EnvCurve::bendFromIndex(EnvCurve::Lin), curveBendAttrs));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampDecayCurve, 2},   "Amp Decay Curve",   fallBendRange,
        EnvCurve::bendFromIndex(EnvCurve::Lin), curveBendAttrs));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::ampReleaseCurve, 2}, "Amp Release Curve", fallBendRange,
        EnvCurve::bendFromIndex(EnvCurve::Exp), curveBendAttrs));
    for (int i = 0; i < kNumModEnvs; ++i)
    {
        const auto& id = PID::modEnv[i];
        const juce::String n = "Mod" + juce::String(i + 1) + " ";
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.attackCurve, 2},  n + "Attack Curve",  attackBendRange,
            EnvCurve::bendFromIndex(EnvCurve::Lin), curveBendAttrs));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.decayCurve, 2},   n + "Decay Curve",   fallBendRange,
            EnvCurve::bendFromIndex(EnvCurve::Lin), curveBendAttrs));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.releaseCurve, 2}, n + "Release Curve", fallBendRange,
            EnvCurve::bendFromIndex(EnvCurve::Exp), curveBendAttrs));
    }

    // ENV / LFO target choice lists — the single source of truth lives in
    // src/dsp/BlockParams.h (EnvTarget::kEntries / LfoTarget::kEntries). The
    // enum, this APVTS StringArray and gui/SynthPanel.cpp all iterate the
    // same array, so the index↔label mapping cannot drift.
    juce::StringArray envTargetChoices;
    for (const auto& e : EnvTarget::kEntries) envTargetChoices.add(e.label);
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::ampTarget, 1}, "Amp Target", envTargetChoices, EnvTarget::DCA));
    for (int i = 0; i < kNumModEnvs; ++i)
        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{PID::modEnv[i].target, 1},
            "Mod" + juce::String(i + 1) + " Target", envTargetChoices, 0));

    juce::StringArray lfoTargetChoices;
    for (const auto& e : LfoTarget::kEntries) lfoTargetChoices.add(e.label);
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo1Target, 1}, "LFO1 Target", lfoTargetChoices, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo2Target, 1}, "LFO2 Target", lfoTargetChoices, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo3Target, 1}, "LFO3 Target", lfoTargetChoices, 0));

    // LFO Mode
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo1Mode, 1}, "LFO1 Mode",
        toChoices(LfoMode::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo2Mode, 1}, "LFO2 Mode",
        toChoices(LfoMode::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo3Mode, 1}, "LFO3 Mode",
        toChoices(LfoMode::kEntries), 0));

    // BPM-sync clock mode + division for LFO 1/2/3, Drift 1/2/3, Delay.
    // ClockMode default Off. Division default 1/4 for LFO/Delay
    // (ClockDivision::D1_4); Drift has its own slower list, default 2/1.
    // No DSP behaviour yet — wired up here so presets save/load and the UI
    // can attach. Sync rate computation lands in a later step.
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo1ClockMode, 1}, "LFO1 Clock Mode",
        toChoices(ClockMode::kEntries), ClockMode::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo1ClockDivision, 1}, "LFO1 Clock Division",
        toChoices(ClockDivision::kEntries), ClockDivision::D1_4));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo2ClockMode, 1}, "LFO2 Clock Mode",
        toChoices(ClockMode::kEntries), ClockMode::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo2ClockDivision, 1}, "LFO2 Clock Division",
        toChoices(ClockDivision::kEntries), ClockDivision::D1_4));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo3ClockMode, 1}, "LFO3 Clock Mode",
        toChoices(ClockMode::kEntries), ClockMode::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::lfo3ClockDivision, 1}, "LFO3 Clock Division",
        toChoices(ClockDivision::kEntries), ClockDivision::D1_4));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift1ClockMode, 1}, "Drift1 Clock Mode",
        toChoices(ClockMode::kEntries), ClockMode::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift1ClockDivision, 1}, "Drift1 Clock Division",
        toChoices(DriftDivision::kEntries), DriftDivision::D2_1));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift2ClockMode, 1}, "Drift2 Clock Mode",
        toChoices(ClockMode::kEntries), ClockMode::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift2ClockDivision, 1}, "Drift2 Clock Division",
        toChoices(DriftDivision::kEntries), DriftDivision::D2_1));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift3ClockMode, 1}, "Drift3 Clock Mode",
        toChoices(ClockMode::kEntries), ClockMode::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::drift3ClockDivision, 1}, "Drift3 Clock Division",
        toChoices(DriftDivision::kEntries), DriftDivision::D2_1));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::delayClockMode, 1}, "Delay Clock Mode",
        toChoices(ClockMode::kEntries), ClockMode::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::delayClockDivision, 1}, "Delay Clock Division",
        toChoices(ClockDivision::kEntries), ClockDivision::D1_4));

    // Delay damp
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::delayDamp, 1}, "Delay Damp",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.5f));

    // Sampler controls
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::loopMode, 1}, "Loop Mode",
        toChoices(LoopMode::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::crossfadeMs, 1}, "Crossfade",
        juce::NormalisableRange<float>(0.0f, 500.0f, 10.0f), 150.0f));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::normalize, 1}, "Normalize", true));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::loopOptimize, 2}, "Loop Optimize",
        toChoices(LoopOptimize::kEntries), 0));

    // Effect enables
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::filterEnabled, 1}, "Filter Enabled", true));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::delayType, 1}, "Delay Type",
        toChoices(DelayType::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::reverbType, 1}, "Reverb Type",
        toChoices(ReverbType::kEntries), 0));

    // The master output stage. Neither of these is on the panel (FxPanel.h:
    // "Limiter is internal only"), so both are reachable only through a preset
    // or host automation.
    //
    // `limiterThresh` now OFFSETS the static output gain
    // (outputGainForThreshold). Same range, same direction it always ran; its
    // default is the reference the gain is written at. A stored value no longer
    // means the same absolute level it did when the master stage still carried a
    // compressor's makeup -- that makeup is gone. `limiterRelease` drives nothing any more -- a release time is
    // exactly what the master stage no longer has, and having one was the
    // paraphony (dsp/Limiter.h). It is KEPT rather than removed because the
    // APVTS stores a DAW session by parameter index: dropping it would re-point
    // every parameter after it in every saved session.
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::limiterThresh, 1}, "Limiter Threshold",
        juce::NormalisableRange<float>(-30.0f, 0.0f, 0.1f), -3.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::limiterRelease, 1}, "Limiter Release",
        juce::NormalisableRange<float>(1.0f, 500.0f, 0.1f, 0.3f), 100.0f));

    // (reverb_ir merged into reverb_type switchbox)

    // Sequencer / Arpeggiator
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::seqMode, 1}, "Seq Mode",
        toChoices(SeqMode::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::seqRunning, 1}, "Seq Running", false));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::seqBpm, 1}, "Seq BPM",
        juce::NormalisableRange<float>(20.0f, 300.0f, 0.1f), 120.0f));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::seqSteps, 1}, "Seq Steps", 1, 64, 16));
    // Sequencer note division (reference: 1/1, 1/2, 1/4, 1/8, 1/16)
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::seqDivision, 1}, "Seq Division",
        toChoices(SeqDivision::kEntries), 4)); // default 1/16
    // Sequencer glide time (reference: 10-500ms, default 80)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::seqGlideTime, 1}, "Glide Time",
        juce::NormalisableRange<float>(10.0f, 500.0f, 1.0f), 80.0f));
    // Arp rate: musical divisions (reference: 1/4, 1/8, 1/16, 1/32, 1/4T, 1/8T, 1/16T)
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::arpRate, 1}, "Arp Rate",
        toChoices(ArpRate::kEntries), 2));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::arpOctaves, 1}, "Arp Octaves", 1, 4, 1));
    // Arp mode (Off = disabled, rest = enabled with that pattern)
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::arpMode, 1}, "Arp Mode",
        toChoices(ArpMode::kEntries), 0));
    // Global seq gate + preset
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::seqGate, 1}, "Seq Gate",
        juce::NormalisableRange<float>(0.1f, 1.0f, 0.01f), 0.8f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::seqShuffle, 1}, "Seq Shuffle",
        juce::NormalisableRange<float>(0.0f, 0.75f, 0.01f), 0.0f));
    // Seq octave shift: -2..+2 octaves (choice index 0..4, default 2 = no shift)
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::seqOctave, 1}, "Seq Octave",
        toChoices(SeqOctave::kEntries), 2));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::seqPreset, 1}, "Seq Preset",
        toChoices(SeqPreset::kEntries), 0));

    // Sequencer engine: the Step | Phrase | Gen switch. A mode, not transport
    // (seq_running is the transport). Replaces the bool gen_seq_running, which
    // setStateInformation, startReplay and importJsonPreset migrate.
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::seqEngine, 1}, "Seq Engine",
        toChoices(SeqEngine::kEntries), SeqEngine::Step));

    // Phrase sequencer (docs/PHRASE_SEQ_CONCEPT.md): what all parts share,
    // then what each has of its own. The motifs are not parameters: they live
    // in the state XML and the preset's phraseSeq block.
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrHarm, 1}, "Phrase Harmony",
        toChoices(PhrHarm::kEntries), PhrHarm::Pedal));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChord1, 1}, "Phrase Chord 1",
        toChoices(PhrChord::kEntries), 1));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChord2, 1}, "Phrase Chord 2",
        toChoices(PhrChord::kEntries), PhrChord::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChord3, 1}, "Phrase Chord 3",
        toChoices(PhrChord::kEntries), PhrChord::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChord4, 1}, "Phrase Chord 4",
        toChoices(PhrChord::kEntries), PhrChord::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChordB1, 1}, "Phrase Chord B1",
        toChoices(PhrChord::kEntries), PhrChord::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChordB2, 1}, "Phrase Chord B2",
        toChoices(PhrChord::kEntries), PhrChord::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChordB3, 1}, "Phrase Chord B3",
        toChoices(PhrChord::kEntries), PhrChord::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChordB4, 1}, "Phrase Chord B4",
        toChoices(PhrChord::kEntries), PhrChord::Off));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrChordRate, 1}, "Phrase Chord Rate",
        toChoices(PhrChordRate::kEntries), PhrChordRate::B1));
    for (const auto& tone : PhrExt::kTones)
        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID{tone.id, 1}, juce::String("Phrase Ext ") + tone.label, tone.on));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrBars, 1}, "Phrase Bars",
        toChoices(PhrBars::kEntries), PhrBars::B8));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::phrForm, 1}, "Phrase Form",
        toChoices(PhrForm::kEntries), PhrForm::AAAB));
    for (int i = 0; i < PhrPart::kCount; ++i)
    {
        const auto& id = PID::phrParts[i];
        const juce::String name = juce::String("Phrase ") + PhrPart::kEntries[i].label + " ";
        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID{id.on, 1}, name + "On", i == PhrPart::Bass));
        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{id.layer, 1}, name + "Layer",
            toChoices(PhrLayer::kEntries), PhrLayer::Off));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.slide, 1}, name + "Slide",
            juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{id.len, 1}, name + "Len",
            toChoices(PhrLen::kEntries), PhrLen::B1));
        params.push_back(std::make_unique<juce::AudioParameterInt>(
            juce::ParameterID{id.pulses, 1}, name + "Pulses", 1, 32, 4));
        params.push_back(std::make_unique<juce::AudioParameterInt>(
            juce::ParameterID{id.rotation, 1}, name + "Rotation", 0, 31, 0));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.variation, 1}, name + "Variation",
            juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.evolve, 1}, name + "Evolve",
            juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{id.octave, 1}, name + "Octave",
            toChoices(SeqOctave::kEntries), SeqOctave::Zero));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{id.velocity, 1}, name + "Velocity",
            juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 1.0f));
    }

    // Generative sequencer
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genSteps, 1}, "Gen Steps", 2, 32, 21));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genPulses, 1}, "Gen Pulses", 1, 32, 16));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genRotation, 1}, "Gen Rotation", 0, 31, 2));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genMutation, 1}, "Gen Mutation",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.80f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::genRange, 1}, "Gen Range",
        toChoices(GenRange::kEntries), 2)); // default index 2 = "3" octaves
    // Fix toggles — lock parameters against Euclidean drift
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::genFixSteps, 1}, "Fix Steps", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::genFixPulses, 1}, "Fix Pulses", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::genFixRotation, 1}, "Fix Rotation", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::genFixMutation, 1}, "Fix Mutation", true));

    // ── Polyphonic generative sequencer — shared pitch field ──
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::genFieldMode, 1}, "Field Mode",
        toChoices(FieldMode::kEntries), FieldMode::Drift));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genFieldRate, 1}, "Field Rate", 1, 32, 8));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genFieldCenterPc, 1}, "Field Center PC", 0, 11, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::genFieldPivot, 1}, "Field Pivot",
        toChoices(FieldPivot::kEntries), FieldPivot::m3));

    // ── Inter-strand coordination ──
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::genCoordinationMode, 1}, "Coordination Mode",
        toChoices(CoordinationMode::kEntries), CoordinationMode::DensityBudget));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genCoordinationCap, 1}, "Coordination Cap", 1, 5, 3));

    // ── Strand 0 — role/octave/divMult/dominance (Euclidean params share legacy gen_* IDs) ──
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::genRole, 1}, "S1 Role",
        toChoices(StrandRole::kEntries), StrandRole::Line));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::genOctave, 1}, "S1 Octave", -2, 2, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::genDivMult, 1}, "S1 Div",
        toChoices(StrandDivMult::kEntries), StrandDivMult::X));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::genDominance, 1}, "S1 Gravity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));

    // ── Strand 2 ──
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen2Enable, 1}, "S2 Enable", false));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen2Role, 1}, "S2 Role",
        toChoices(StrandRole::kEntries), StrandRole::Line));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen2Octave, 1}, "S2 Octave", -2, 2, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen2DivMult, 1}, "S2 Div",
        toChoices(StrandDivMult::kEntries), StrandDivMult::X));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen2Dominance, 1}, "S2 Gravity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen2Velocity, 1}, "S2 Velocity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen2Steps, 1}, "S2 Steps", 2, 32, 16));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen2Pulses, 1}, "S2 Pulses", 1, 32, 5));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen2Rotation, 1}, "S2 Rotation", 0, 31, 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen2Mutation, 1}, "S2 Mutation",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.20f));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen2FixSteps, 1}, "S2 Fix Steps", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen2FixPulses, 1}, "S2 Fix Pulses", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen2FixRotation, 1}, "S2 Fix Rotation", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen2FixMutation, 1}, "S2 Fix Mutation", true));

    // ── Strand 3 ──
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen3Enable, 1}, "S3 Enable", false));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen3Role, 1}, "S3 Role",
        toChoices(StrandRole::kEntries), StrandRole::Line));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen3Octave, 1}, "S3 Octave", -2, 2, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen3DivMult, 1}, "S3 Div",
        toChoices(StrandDivMult::kEntries), StrandDivMult::X));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen3Dominance, 1}, "S3 Gravity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen3Velocity, 1}, "S3 Velocity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen3Steps, 1}, "S3 Steps", 2, 32, 16));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen3Pulses, 1}, "S3 Pulses", 1, 32, 5));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen3Rotation, 1}, "S3 Rotation", 0, 31, 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen3Mutation, 1}, "S3 Mutation",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.20f));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen3FixSteps, 1}, "S3 Fix Steps", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen3FixPulses, 1}, "S3 Fix Pulses", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen3FixRotation, 1}, "S3 Fix Rotation", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen3FixMutation, 1}, "S3 Fix Mutation", true));

    // ── Strand 4 ──
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen4Enable, 1}, "S4 Enable", false));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen4Role, 1}, "S4 Role",
        toChoices(StrandRole::kEntries), StrandRole::Line));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen4Octave, 1}, "S4 Octave", -2, 2, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen4DivMult, 1}, "S4 Div",
        toChoices(StrandDivMult::kEntries), StrandDivMult::X));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen4Dominance, 1}, "S4 Gravity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen4Velocity, 1}, "S4 Velocity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen4Steps, 1}, "S4 Steps", 2, 32, 16));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen4Pulses, 1}, "S4 Pulses", 1, 32, 5));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen4Rotation, 1}, "S4 Rotation", 0, 31, 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen4Mutation, 1}, "S4 Mutation",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.20f));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen4FixSteps, 1}, "S4 Fix Steps", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen4FixPulses, 1}, "S4 Fix Pulses", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen4FixRotation, 1}, "S4 Fix Rotation", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen4FixMutation, 1}, "S4 Fix Mutation", true));

    // ── Strand 5 ──
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen5Enable, 1}, "S5 Enable", false));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen5Role, 1}, "S5 Role",
        toChoices(StrandRole::kEntries), StrandRole::Line));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen5Octave, 1}, "S5 Octave", -2, 2, 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::gen5DivMult, 1}, "S5 Div",
        toChoices(StrandDivMult::kEntries), StrandDivMult::X));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen5Dominance, 1}, "S5 Gravity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen5Velocity, 1}, "S5 Velocity",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen5Steps, 1}, "S5 Steps", 2, 32, 16));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen5Pulses, 1}, "S5 Pulses", 1, 32, 5));
    params.push_back(std::make_unique<juce::AudioParameterInt>(
        juce::ParameterID{PID::gen5Rotation, 1}, "S5 Rotation", 0, 31, 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::gen5Mutation, 1}, "S5 Mutation",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.20f));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen5FixSteps, 1}, "S5 Fix Steps", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen5FixPulses, 1}, "S5 Fix Pulses", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen5FixRotation, 1}, "S5 Fix Rotation", false));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::gen5FixMutation, 1}, "S5 Fix Mutation", true));

    // Scale (shared between gen seq and future features)
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::scaleRoot, 1}, "Scale Root",
        toChoices(ScaleRoot::kEntries), 0));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::scaleType, 1}, "Scale Type",
        toChoices(ScaleType::kEntries), 0));

    // HF boost: compensate VAE decoder high-frequency rolloff
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::genHfBoost, 1}, "HF Boost", true));

    // Octave shift: -2 to +2 (index 0-4, default 2 = 0 octaves)
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::oscOctave, 1}, "Octave Shift",
        toChoices(OscOctave::kEntries), 2));

    // Noise oscillator: level + type
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::noiseLevel, 1}, "Noise Level",
        juce::NormalisableRange<float>(0.0f, 1.0f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::noiseType, 1}, "Noise Type",
        toChoices(NoiseKind::kEntries), 0));

    // Wavetable frame count: 0=32, 1=64, 2=128, 3=256
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{PID::wtFrames, 1}, "WT Frames",
        toChoices(WtFrames::kEntries), 3));

    // Wavetable smooth (Catmull-Rom interpolation between frames)
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::wtSmooth, 1}, "WT Smooth", true));
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{PID::wtAutoScan, 1}, "WT Auto Scan", true));

    // Master volume: purely attenuative (0dB max). DAW fader handles boost.
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        juce::ParameterID{PID::masterVol, 1}, "Master Volume",
        juce::NormalisableRange<float>(-60.0f, 0.0f, 0.1f), 0.0f));

    return { params.begin(), params.end() };
}

void T5ynthProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    dawModeEchoFilter_.prepare(sampleRate, arpFilteredMidi_);

    if (eventLogWriter_)
        eventLogWriter_->setSampleRate(sampleRate);

    // Fallback start-state capture: if recording is enabled but nothing has loaded a
    // patch (user just plays from the init patch), the header would otherwise carry
    // no start-state. Reads live APVTS, so it's also correct after a host restore.
    // Not inside a replay transport (#33), which is wider than isReplayActive():
    // this may run on the audio-device setup thread (see the Csound comment
    // below), and inside Play's or Stop's restore it would take the tape's patch
    // or a half-restored one. A replay needs no fallback here: Record switched on
    // during the tape takes its start patch in setEventLogEnabled, and Record
    // already on took one before Play (the transport restores do not capture).
    if (! replayTransportActive_.load(std::memory_order_acquire))
        captureEventLogStartStateIfPending();

    masterOsc.prepare(sampleRate, samplesPerBlock);

    // Csound engine(s) (Phase-1 spec D9, extended Phase-2 spec S9): lazy
    // compile that never stalls a normal session load. csoundLifecycleMutex_
    // (see its declaration comment in PluginProcessor.h) serializes this
    // against handleAsyncUpdate's background-compile launches below —
    // prepareToPlay is guaranteed NOT concurrent with processBlock, but is NOT
    // guaranteed to run on the message thread (adversarial review: the
    // Standalone wrapper's AudioProcessorPlayer calls it from the audio-device
    // setup thread), so without this lock a live engine-mode switch or
    // orchestra-swap racing a host prepareToPlay could enter an engine's
    // prepare() from two threads at once. Held for at most ~100-400ms, only in
    // that rare interleaving.
    bool csoundDroppedUnconsumedSwap = false;
    {
        // Join any in-flight background compile FIRST (whichever kind — D9
        // bootstrap or a Phase-2 orchestra swap; both share this one thread
        // handle). This also IS the "generation/SR check after async
        // completion" (D9b): if a host SR/buffer-size change lands mid-compile,
        // this join waits it out, then the prepare() call below re-checks
        // isReady() and recompiles at the (possibly new)
        // sampleRate/samplesPerBlock.
        // The join MUST run without holding csoundLifecycleMutex_: the compile
        // thread acquires that mutex for its work, so joining under it
        // deadlocks if the thread was created but has not yet reached its
        // lock (adversarial-review finding). Move the handle out under the
        // lock, join outside, then re-lock for the prepare decision.
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> csoundLock(csoundLifecycleMutex_);
            toJoin = std::move(csoundCompileThread_);
        }
        if (toJoin.joinable())
            toJoin.join();

        // (No csoundCompileInFlight_ store here: the compile thread clears it
        // itself as its last act, and handleAsyncUpdate may legitimately have
        // launched a NEW compile in the unlocked window above — clobbering the
        // flag would break its single-launch guard.)
        std::lock_guard<std::mutex> csoundLock(csoundLifecycleMutex_);

        // Phase-2 (S9): a swap not yet FINISHED being consumed — either the
        // just-joined compile just published csoundSwapPending_, or
        // processBlock had already started fading it (csoundSwapFading_) —
        // is RE-ARMED here, not dropped. Either way the inactive engine (or,
        // mid-fade, the fade itself) was prepared at the PRE-prepareToPlay
        // sample rate/block size (only the ACTIVE engine is re-prepared,
        // immediately below), so that stale-rate result is discarded. The
        // pending request itself is captured (below) and rewound so
        // handleAsyncUpdate recompiles the SAME orchestra text fresh, at the
        // NEW sample rate, once this lock releases — it is never left
        // stranded.
        csoundDroppedUnconsumedSwap = csoundSwapPending_.load(std::memory_order_acquire)
                                    || csoundSwapFading_.load(std::memory_order_acquire);
        csoundSwapPending_.store(false, std::memory_order_release);
        csoundSwapNoFade_.store(false, std::memory_order_release);
        csoundSwapFading_.store(false, std::memory_order_release);
        csoundFadePos_ = 0;
        csoundFadeLen_ = 1;

        // (a): compile synchronously ONLY if a preset/session is loading
        // straight into Csound mode (~100ms once, off the audio thread) or the
        // instance is already prepared (an actual SR/buffer-size change here
        // is a real recompile). Every other case (starting in another engine
        // mode) leaves the active engine untouched — selecting Csound later is
        // what triggers the background compile path (b), via parameterChanged
        // + handleAsyncUpdate below. Re-prepares with its CURRENT orchestra
        // text (S2 keeps it via orchestraText(); empty = built-in) so an
        // active custom orchestra survives a plain SR/buffer-size change — the
        // INACTIVE engine is left exactly as it was (stays inert until the
        // next swap, S9).
        const int csoundActiveIdxAtLoad = csoundActiveIdx_.load(std::memory_order_relaxed);
        auto& csoundActiveEngineAtLoad = csoundEngines_[csoundActiveIdxAtLoad];
        const std::string activeOrchestraTextAtLoad = csoundActiveEngineAtLoad.orchestraText();
        const bool wantsCsoundAtLoad =
            static_cast<int>(paramCache.engineMode->load()) == static_cast<int>(EngineMode::Csound);
        if (wantsCsoundAtLoad || csoundActiveEngineAtLoad.isReady())
            csoundActiveEngineAtLoad.prepare(sampleRate, samplesPerBlock,
                activeOrchestraTextAtLoad.empty() ? nullptr : activeOrchestraTextAtLoad.c_str(),
                lroOsFactor_.load(std::memory_order_relaxed));

        // Rewind the started-generation marker (generation counters live under
        // csoundRequestMutex_, taken here inside the lifecycle mutex — the one
        // lock order) so it no longer matches csoundSwapRequestGeneration_ —
        // handleAsyncUpdate's wantsNewSwapCompile sees the pending request as
        // unconsumed again and recompiles csoundPendingOrchestraText_
        // (untouched above) into the proper swap path: priming + fade, or
        // instant-adopt if the active engine isn't ready.
        if (csoundDroppedUnconsumedSwap)
        {
            std::lock_guard<std::mutex> requestLock(csoundRequestMutex_);
            csoundSwapStartedGeneration_ = csoundSwapRequestGeneration_ - 1;
        }
    }
    // Outside the lock (matches handleAsyncUpdate's own compile-thread pattern):
    // wake the message thread to actually launch the re-armed swap compile, and
    // to re-run any Csound launch decision a pass skipped because this held the
    // lifecycle mutex (csoundLaunchRecheckOwed_). Both read in full, no `||`
    // short-circuit, so the owed flag is always consumed here.
    const bool csoundRecheckOwed = csoundLaunchRecheckOwed_.exchange(false, std::memory_order_acq_rel);
    if (csoundDroppedUnconsumedSwap || csoundRecheckOwed)
        triggerAsyncUpdate();

    // Phase-2 fade mix buffers (spec S5/S8): preallocated here (message/setup
    // thread) so the audio thread never allocates during a crossfade.
    for (auto& buf : csoundMixBufs_)
        buf.assign((size_t) samplesPerBlock, 0.0f);
    // Per-sample equal-power gain scratch (adversarial-review finding, see
    // this file's declaration comment in PluginProcessor.h) — same
    // preallocate-here-never-on-the-audio-thread discipline as csoundMixBufs_.
    csoundFadeGainNew_.assign((size_t) samplesPerBlock, 0.0f);
    csoundFadeGainOld_.assign((size_t) samplesPerBlock, 0.0f);

    masterSampler.prepare(sampleRate, samplesPerBlock);
    masterFreeze.prepare(sampleRate, samplesPerBlock);
    // The per-note cache positions are prepared at the host's rate like every
    // other engine - but on the BUILD thread, not here. Their prepare/publish
    // calls are not const, and that thread is the only one that ever mutates
    // them; touching them from here would race it. Publishing the rate is
    // enough: it is part of the stamp, so the build thread sees the change,
    // drops what is built and re-prepares. A voice pointing at a position keeps
    // hearing it meanwhile - the engines are never destroyed.
    cachePosHostRate_.store(sampleRate, std::memory_order_release);
    cachePosHostBlock_.store(samplesPerBlock, std::memory_order_release);
    voiceManager.prepare(sampleRate, samplesPerBlock);
    lfo1.prepare(sampleRate);
    lfo2.prepare(sampleRate);
    lfo3.prepare(sampleRate);
    postFilter.prepare(sampleRate, samplesPerBlock);
    delay.prepare(sampleRate, samplesPerBlock);
    reverb.prepare(sampleRate, samplesPerBlock);
    algoReverb.prepare(sampleRate, samplesPerBlock);
    // Have the first block ramp the crossfade's dry gain from its own mix,
    // with every envelope at 0: left alone, the first block of a Mix 1.0
    // patch would ramp down from the bypass value (dry 1), the dry note at
    // full level. Only with no voice active: one whose ENV 1 is not routed to
    // the DCA keeps sounding through this call, and its crossfade goes on
    // from where it was, both halves together. hasActiveVoices() also counts
    // a voice this call silences (a held key whose ENV 1 is on the DCA, a
    // voice in its release); after one of those the crossfade ramps from
    // where it was, as before. The wet gain ramps from where it was, as
    // before. Same seeding as the deep-idle return -- see
    // seedReverbCrossfade().
    if (! voiceManager.hasActiveVoices())
        seedReverbCrossfade();
    // Load default IR (medium plate)
    reverb.loadImpulseResponse(BinaryData::emt_140_plate_medium_wav,
                               static_cast<size_t>(BinaryData::emt_140_plate_medium_wavSize));
    lastReverbIr = 1; // 0=Bright, 1=Medium, 2=Dark
    ampDistortion.prepare(sampleRate, samplesPerBlock);
    ampChorus.prepare(sampleRate, samplesPerBlock);
    ampPhaser.prepare(sampleRate, samplesPerBlock);
    ampTremolo.prepare(sampleRate, samplesPerBlock);
    // OutputCeiling holds no state and needs no preparing. The three output-
    // stage gains do: seeded here so the first block after a rate/size change
    // starts AT the current parameters' gain instead of ramping up to it from
    // whatever the last session left behind. Same seeding as the deep-idle
    // re-seed and the bypass override use -- see seedOutputStageGains' own
    // comment.
    seedOutputStageGains();
    settleSnapFadeWhileSilent();
    // The host period starts over with the new device settings: the restart's own
    // gap is not a period, and the old one may no longer apply. Seeded with the
    // host's maximum block, at least kSnapHostPeriodSeedMs: too long a seed costs
    // waiting time only when no block runs at all (snapFadeOut returns as soon as
    // the fade has closed), too short a one lets a recall in the first period go
    // unfaded.
    prevBlockStartTicks_ = 0;
    hostPeriodMs_.store ((float) juce::jlimit ((double) kSnapHostPeriodSeedMs, kSnapHostPauseMs,
                                               1000.0 * samplesPerBlock / juce::jmax (1.0, sampleRate)),
                         std::memory_order_relaxed);
    // Pre-size the internal note-event buffer so the audio thread never grows it
    // (a push_back reallocation would be a heap alloc on the audio thread). Worst
    // case is pathological — max BPM (300) + smallest division + all 5 strands +
    // arp, in a large offline-render block — which tops out around a few hundred
    // events even at an 8192-sample block. 2048 leaves a wide margin; the buffer
    // is allocated once here and only ever clear()ed (capacity retained) per block.
    internalNoteEvents_.reserve(2048);
    stepSequencer.prepare(sampleRate, samplesPerBlock);
    generativeSequencer.prepare(sampleRate, samplesPerBlock);
    phraseParts.prepare(sampleRate);
    arpeggiator.prepare(sampleRate, samplesPerBlock);
    lfo1Buffer.resize(static_cast<size_t>(samplesPerBlock));
    lfo2Buffer.resize(static_cast<size_t>(samplesPerBlock));
    lfo3Buffer.resize(static_cast<size_t>(samplesPerBlock));
    reverbSendBuffer.setSize(2, samplesPerBlock);
    oneShotBuffer.setSize(2, samplesPerBlock);
    pendingSequencerOneShotCount = 0;
    for (auto& voice : activeSequencerOneShots)
        voice.active = false;

    silentBlockCount = 0;
    // Allow ~10 seconds of reverb tail before deep idle
    tailBlocks = std::max(1, static_cast<int>(10.0 * sampleRate / samplesPerBlock));

    // External-capture ring: size for this host sample rate (usable history +
    // race margin). Allocation happens here on the prepare thread, never on the
    // audio thread. The lock serializes this (re)allocation against a concurrent
    // message-thread snapshot read — a host may re-call prepareToPlay (SR/buffer
    // change) while a regen snapshot is in flight; without it the reader would
    // copy from a buffer being freed. processBlock is already excluded by JUCE.
    {
        const std::lock_guard<std::mutex> lk(captureRingMutex);
        captureSampleRate    = sampleRate;
        captureUsableSamples = (int) std::ceil(kMaxCaptureSeconds * sampleRate);
        const int captureRingLen = captureUsableSamples
                                 + (int) std::ceil(kCaptureMarginSeconds * sampleRate);
        captureRing.setSize(2, captureRingLen, false, true, true);
        captureRing.clear();
        captureWritePos.store(0, std::memory_order_relaxed);
    }
}

bool T5ynthProcessor::requestCsoundOrchestra(const juce::String& orchestraText, bool adoptWithoutFade)
{
    // Tail migration (2026-07-25, kvel removal): presets, DAW sessions and SNAP
    // slots saved before that date carry the old host output line — with the
    // kvel factor that made the LRO scale as vel^2 — inside their stored
    // orchestra text. Every path an orchestra can enter by funnels through this
    // method (bake, preset JSON, DAW XML state, SNAP recall, LRO reconcile), so
    // rewriting the one scaffold line here re-bases ALL of them onto the
    // current tail while leaving the authored body byte-identical; and because
    // both save paths (getStateInformation, exportJsonPreset) read the pending
    // text stored below, a migrated preset heals on its next save.
    // Exact-match: a text without the old line passes through
    // unchanged, and the line is host scaffold outside the authored-body
    // markers, so no author-written code can be touched.
    const juce::String migratedText =
        orchestraText.replace("= asig * kgate * kvel * kpresGain",
                              "= asig * kgate * kpresGain");

    // Message thread or background (Phase-2 spec S4) — NEVER the audio thread.
    // getCallbackLock() below blocks until any in-progress processBlock call
    // returns ON Standalone/VST3/AU, where the JUCE wrapper holds that lock for
    // the whole call; on CLAP it does not, because clap-juce-extensions calls
    // processBlock bare and takes no callback lock at all, so there the read
    // below is unsynchronised. Same limit as every other lock-only reader here
    // (distributeSamplerBuffer et al.) -- see
    // [[project_processblock_holds_callbacklock]]. What the lock never is, on
    // any format, is a NEW lock introduced on the audio thread itself: taking it
    // here only ever blocks the CALLER (this method), never processBlock.
    float epochs[CsoundEngine::kMaxVoices];
    float freqs[CsoundEngine::kMaxVoices];
    {
        const juce::ScopedLock sl(getCallbackLock());
        // Mirrors what the real fade will write, which is the whole point of the
        // snapshot. This used to be a hardcoded 1.0f, justified in a comment as
        // matching processBlock's bp.performancePitchRatio — true at the time,
        // but only because THAT was itself a dead default and the pitch wheel
        // reached the orchestra nowhere. Now that the bridge publishes the real
        // wheel, passing 1.0f here would prime a swapped-in orchestra at the
        // unbent pitch while the fade immediately writes the bent one. Safe to
        // read: we hold getCallbackLock().
        voiceManager.snapshotCsoundState(epochs, freqs, voiceManager.globalPitchBendRatio());
    }

    {
        // UI mirror of the pending text, under its OWN short-lived lock (see
        // getCsoundOrchestraText). Written here, in the same call that writes
        // csoundPendingOrchestraText_, so the two never disagree.
        std::lock_guard<std::mutex> textLock(csoundOrchestraTextMutex_);
        csoundOrchestraTextForUi_ = migratedText;
    }

    {
        // csoundRequestMutex_, not csoundLifecycleMutex_ (#37): the compile
        // thread holds the lifecycle mutex across prepare() + primeForTakeover,
        // and every request site (bake landing, snapshot recall, cache install,
        // Stop's give-back) is on the message thread, which froze for the rest
        // of that compile. A request arriving mid-compile just re-writes the
        // pending slot; the compile then finds itself superseded (latest wins).
        std::lock_guard<std::mutex> lock(csoundRequestMutex_);
        csoundPendingOrchestraText_ = migratedText;
        csoundPendingNoFade_ = adoptWithoutFade;   // latest wins, like the text
        std::memcpy(csoundPendingEpochs_, epochs, sizeof(csoundPendingEpochs_));
        std::memcpy(csoundPendingFreqs_, freqs, sizeof(csoundPendingFreqs_));
        ++csoundSwapRequestGeneration_;
        // A fresh request supersedes whatever the PREVIOUS request left behind —
        // including a stale failure message. Without this, a caller polling
        // csoundCompileError() right after issuing a brand-new request (Phase 5:
        // PromptPanel's compile-window Timer) could read an old error belonging
        // to a completely different, earlier orchestra text and report a false
        // failure before this request's own compile has even run.
        csoundCompileErrorText_.clear();
    }

    triggerAsyncUpdate();
    return true;
}

bool T5ynthProcessor::takeLroGiveBackWatch()
{
    if (static_cast<int>(paramCache.engineMode->load()) != static_cast<int>(EngineMode::Csound))
        return false;   // waits for the switch back to the LRO
    return lroGiveBackWatchOwed_.exchange(false, std::memory_order_acq_rel);
}

bool T5ynthProcessor::csoundSwapQueued() const
{
    // A give-back retry owed counts too (#36): between its compile failing and
    // the async pass that asks again, a watch must not settle on the error.
    if (lroGiveBackRetryOwed_.load(std::memory_order_acquire))
        return true;
    std::lock_guard<std::mutex> lock(csoundRequestMutex_);
    return csoundSwapRequestGeneration_ != csoundSwapStartedGeneration_;
}

juce::String T5ynthProcessor::csoundCompileError() const
{
    // Polled by PromptPanel's compile-window timer on the message thread, so
    // the short request lock, never the one a compile holds (#37).
    std::lock_guard<std::mutex> lock(csoundRequestMutex_);
    return csoundCompileErrorText_;
}

bool T5ynthProcessor::csoundPerformanceEnded() const
{
    const int activeIdx = csoundActiveIdx_.load(std::memory_order_acquire);
    return csoundEngines_[activeIdx].performanceHasEnded();
}

void T5ynthProcessor::forceCsoundEngineMode()
{
    // Message thread. Mirrors loadDcoWavetable's engine-mode stash/force EXACTLY
    // (same dcoPrevEngineMode_ member, same restore site in loadGeneratedAudio —
    // see that function's isWavetableMode()-or-Csound check) but forces Csound
    // instead of Lco: the paradigm shift (SPEC_phase4_5_csound_llm_preset.md)
    // means PromptPanel::triggerDcoBake now authors a Csound orchestra, not a
    // wavetable bake. Re-triggering while ALREADY in Csound mode keeps the
    // ORIGINAL pre-Csound stash — the same "don't clobber an existing stash
    // with the forced mode itself" rule loadDcoWavetable applies for Lco.
    const int cur = static_cast<int>(paramCache.engineMode->load());
    if (cur != EngineMode::Csound)
        dcoPrevEngineMode_ = cur;
    if (auto* engineParam = parameters.getParameter(PID::engineMode))
        engineParam->setValueNotifyingHost(
            engineParam->convertTo0to1(static_cast<float>(EngineMode::Csound)));
}

void T5ynthProcessor::restoreNeuralEngineMode()
{
    // Message thread. The exact inverse of forceCsoundEngineMode above.
    const int cur = static_cast<int>(paramCache.engineMode->load());
    const bool onLanguageMode = (cur == EngineMode::Csound || cur == EngineMode::Lco);

    int target = dcoPrevEngineMode_;
    if (target < 0 || target == EngineMode::Csound || target == EngineMode::Lco)
        target = EngineMode::Sampler; // no stash to restore, or a language mode
    // Consume the stash unconditionally: it describes where to return FROM a
    // language mode, so once we are (or already were) on a neural engine it is
    // spent. Leaving it behind would let a stash written three steps ago
    // override an engine the user has since picked by hand.
    dcoPrevEngineMode_ = -1;
    // Leaving the LRO for a neural engine: the authored orchestra stops
    // sounding, so the knobs it borrowed go back. Discarding the record here
    // instead would strand them with nobody left able to return them.
    releaseAuthorSettings();

    if (!onLanguageMode)
        return;                       // already on a neural engine

    lcoEngineMode_ = cur;             // come back to THIS one, not a guess
    if (auto* engineParam = parameters.getParameter(PID::engineMode))
        engineParam->setValueNotifyingHost(
            engineParam->convertTo0to1(static_cast<float>(target)));
}

bool T5ynthProcessor::restoreLanguageEngineMode()
{
    // Message thread. Mirror image of restoreNeuralEngineMode: same stash, same
    // "don't clobber an existing stash with a language mode" rule as
    // forceCsoundEngineMode.
    if (lcoEngineMode_ < 0)
        return false;

    const int cur = static_cast<int>(paramCache.engineMode->load());
    if (cur != EngineMode::Csound && cur != EngineMode::Lco)
        dcoPrevEngineMode_ = cur;

    const int target = lcoEngineMode_;
    lcoEngineMode_ = -1;              // consumed; leaving again records it anew
    if (auto* engineParam = parameters.getParameter(PID::engineMode))
        engineParam->setValueNotifyingHost(
            engineParam->convertTo0to1(static_cast<float>(target)));
    return true;
}

bool T5ynthProcessor::hasCsoundOrchestra() const
{
    // Reads the UI mirror, not csoundPendingOrchestraText_: same value (both are
    // written by the same requestCsoundOrchestra call). The mirror's own lock
    // is the narrowest there is for a message-thread reader like the T5osc/LCO
    // toggle; the pending text used to sit under the lock a compile holds for
    // a whole prepare + warmup (#37).
    std::lock_guard<std::mutex> lock(csoundOrchestraTextMutex_);
    return csoundOrchestraTextForUi_.isNotEmpty();
}

juce::String T5ynthProcessor::getCsoundOrchestraText() const
{
    std::lock_guard<std::mutex> lock(csoundOrchestraTextMutex_);
    return csoundOrchestraTextForUi_;
}

void T5ynthProcessor::releaseResources()
{
    // The audio thread has stopped writing; announce what it left and wait out
    // a pass in flight, so the host can tear its wrapper down after this
    // without paramHandoff_ calling into it.
    paramHandoff_.quiesce();

    // The sampler-reprepare worker (samplerReprepareThreadMain) is NOT joined here
    // — it is started in the ctor and joined only in the dtor, so it keeps polling
    // across stop/start. Its publish critical section (serviceSamplerReprepare
    // block 4) mutates masterSampler/masterFreeze/voiceManager under getCallbackLock
    // (originalBuffer move, playBuffer.setSize, audioLoaded, snapshot atomic_store,
    // voice distribute). reset() rewrites those same members, so take the SAME lock
    // to serialize teardown against an in-flight publish; without it the two threads
    // could reallocate the same juce::AudioBuffer concurrently (heap corruption).
    // No deadlock: the worker never holds getCallbackLock and samplerReprepareSource-
    // Mutex at once, and neither do we (separate scopes); reset() takes no lock.
    {
        const juce::ScopedLock sl(getCallbackLock());
        masterOsc.reset();
        masterSampler.reset();
        masterFreeze.reset();
        voiceManager.reset();
        // No block follows that could publish the silence (publishVoicePositions).
        for (auto& word : voicePosPublish_)
            word.store(0xFFFFu, std::memory_order_release);
        voicePosPublished_.fill(0xFFFFu);
        voicePosLatched_.fill(-1);
    }
    {
        std::lock_guard<std::mutex> lock(samplerReprepareSourceMutex);
        samplerReprepareSourceBuffer.setSize(0, 0);
        samplerReprepareSourceValid = false;
        ++samplerReprepareSourceVersion;
    }
    captureWritePos.store(0, std::memory_order_relaxed);
}

bool T5ynthProcessor::assignSequencerOneShotFromCurrentRegion(int step, int slot)
{
    float regionStart = 0.0f;
    float regionEnd = 1.0f;
    {
        const juce::ScopedLock sl(getCallbackLock());
        regionStart = masterSampler.getStartPos();
        regionEnd = masterSampler.getLoopEnd();
    }

    return assignSequencerOneShotFromRegion(step, slot, regionStart, regionEnd);
}

bool T5ynthProcessor::assignSequencerOneShotFromRegion(int step, int slot, float regionStart, float regionEnd)
{
    if (step < 0 || step >= T5ynthStepSequencer::MAX_STEPS
        || slot < 0 || slot >= T5ynthStepSequencer::ONE_SHOT_SLOTS
        || !std::isfinite(regionStart) || !std::isfinite(regionEnd))
        return false;

    auto sample = std::make_shared<SequencerOneShotSample>();

    {
        const juce::ScopedLock sl(getCallbackLock());

        const auto& source = generatedAudioFull;
        const int sourceSamples = source.getNumSamples();
        const int sourceChannels = source.getNumChannels();
        if (sourceSamples <= 0 || sourceChannels <= 0)
            return false;

        const float start = juce::jlimit(0.0f, 1.0f, regionStart);
        const float end = juce::jlimit(0.0f, 1.0f, regionEnd);
        const float lo = std::min(start, end);
        const float hi = std::max(start, end);

        int startSample = juce::jlimit(0, sourceSamples - 1,
            static_cast<int>(std::floor(lo * static_cast<float>(sourceSamples))));
        int endSample = juce::jlimit(startSample + 1, sourceSamples,
            static_cast<int>(std::ceil(hi * static_cast<float>(sourceSamples))));
        if (endSample <= startSample)
            endSample = juce::jmin(sourceSamples, startSample + 1);

        const int length = endSample - startSample;
        sample->audio.setSize(sourceChannels, length, false, false, true);
        for (int ch = 0; ch < sourceChannels; ++ch)
            sample->audio.copyFrom(ch, 0, source, ch, startSample, length);

        sample->sampleRate = generatedSampleRate > 0.0 ? generatedSampleRate : getSampleRate();
        const double startSec = static_cast<double>(startSample) / sample->sampleRate;
        const double endSec = static_cast<double>(endSample) / sample->sampleRate;
        sample->label = "P1-P3 "
            + juce::String(startSec, 2) + "s-"
            + juce::String(endSec, 2) + "s";
    }

    stepSequencer.setStepOneShotMode(step, slot, T5ynthStepSequencer::OneShotMode::Normal);
    std::atomic_store_explicit(
        &sequencerOneShotSamples[static_cast<size_t>(step)][static_cast<size_t>(slot)],
        SequencerOneShotSamplePtr(std::move(sample)),
        std::memory_order_release);
    return true;
}

bool T5ynthProcessor::hasSequencerOneShotSample(int step, int slot) const
{
    if (step < 0 || step >= T5ynthStepSequencer::MAX_STEPS
        || slot < 0 || slot >= T5ynthStepSequencer::ONE_SHOT_SLOTS)
        return false;

    return std::atomic_load_explicit(
        &sequencerOneShotSamples[static_cast<size_t>(step)][static_cast<size_t>(slot)],
        std::memory_order_acquire) != nullptr;
}

void T5ynthProcessor::clearSequencerOneShotSample(int step, int slot)
{
    if (step < 0 || step >= T5ynthStepSequencer::MAX_STEPS
        || slot < 0 || slot >= T5ynthStepSequencer::ONE_SHOT_SLOTS)
        return;

    std::atomic_store_explicit(
        &sequencerOneShotSamples[static_cast<size_t>(step)][static_cast<size_t>(slot)],
        SequencerOneShotSamplePtr{},
        std::memory_order_release);
    stepSequencer.setStepOneShotMode(step, slot, T5ynthStepSequencer::OneShotMode::Normal);
}

void T5ynthProcessor::clearSequencerOneShotSamples()
{
    for (int step = 0; step < T5ynthStepSequencer::MAX_STEPS; ++step)
        for (int slot = 0; slot < T5ynthStepSequencer::ONE_SHOT_SLOTS; ++slot)
            clearSequencerOneShotSample(step, slot);
}

bool T5ynthProcessor::copySequencerOneShotSample(int srcStep, int srcSlot, int dstStep, int dstSlot)
{
    if (srcStep < 0 || srcStep >= T5ynthStepSequencer::MAX_STEPS
        || srcSlot < 0 || srcSlot >= T5ynthStepSequencer::ONE_SHOT_SLOTS
        || dstStep < 0 || dstStep >= T5ynthStepSequencer::MAX_STEPS
        || dstSlot < 0 || dstSlot >= T5ynthStepSequencer::ONE_SHOT_SLOTS)
        return false;

    if (srcStep == dstStep && srcSlot == dstSlot)
        return false;

    auto sample = std::atomic_load_explicit(
        &sequencerOneShotSamples[static_cast<size_t>(srcStep)][static_cast<size_t>(srcSlot)],
        std::memory_order_acquire);
    if (!sample || sample->audio.getNumSamples() <= 0)
        return false;

    // Duplicate the source slot's playback mode so the copy behaves identically.
    stepSequencer.setStepOneShotMode(dstStep, dstSlot,
        stepSequencer.getStepOneShotMode(srcStep, srcSlot));

    // Share the immutable sample by pointer — no deep audio copy. The audio
    // thread only atomic-loads these pointers and reads the const buffer, so
    // two slots aliasing one sample is the same lock-free sharing model used
    // for master→voice engine data. The previous dst pointer (if any) is
    // released here on the message thread by atomic_store.
    std::atomic_store_explicit(
        &sequencerOneShotSamples[static_cast<size_t>(dstStep)][static_cast<size_t>(dstSlot)],
        sample,
        std::memory_order_release);
    return true;
}

std::vector<T5ynthProcessor::SequencerOneShotExport>
T5ynthProcessor::exportSequencerOneShotSamples() const
{
    std::vector<SequencerOneShotExport> out;

    for (int step = 0; step < T5ynthStepSequencer::MAX_STEPS; ++step)
    {
        for (int slot = 0; slot < T5ynthStepSequencer::ONE_SHOT_SLOTS; ++slot)
        {
            auto sample = std::atomic_load_explicit(
                &sequencerOneShotSamples[static_cast<size_t>(step)][static_cast<size_t>(slot)],
                std::memory_order_acquire);
            if (!sample || sample->audio.getNumSamples() <= 0)
                continue;

            SequencerOneShotExport e;
            e.step = step;
            e.slot = slot;
            e.mode = stepSequencer.getStepOneShotMode(step, slot);
            e.label = sample->label;
            e.sampleRate = sample->sampleRate;
            e.audio.makeCopyOf(sample->audio);
            out.push_back(std::move(e));
        }
    }

    return out;
}

void T5ynthProcessor::importSequencerOneShotSamples(const std::vector<SequencerOneShotExport>& slots)
{
    clearSequencerOneShotSamples();

    for (const auto& slot : slots)
    {
        if (slot.step < 0 || slot.step >= T5ynthStepSequencer::MAX_STEPS
            || slot.slot < 0 || slot.slot >= T5ynthStepSequencer::ONE_SHOT_SLOTS
            || slot.audio.getNumSamples() <= 0 || slot.audio.getNumChannels() <= 0)
            continue;

        auto sample = std::make_shared<SequencerOneShotSample>();
        sample->audio.makeCopyOf(slot.audio);
        sample->sampleRate = slot.sampleRate > 0.0 ? slot.sampleRate : 44100.0;
        sample->label = slot.label;

        stepSequencer.setStepOneShotMode(slot.step, slot.slot, slot.mode);
        std::atomic_store_explicit(
            &sequencerOneShotSamples[static_cast<size_t>(slot.step)][static_cast<size_t>(slot.slot)],
            SequencerOneShotSamplePtr(std::move(sample)),
            std::memory_order_release);
    }
}

void T5ynthProcessor::queueSequencerOneShotTrigger(const T5ynthStepSequencer::OneShotTrigger& trigger)
{
    if (trigger.stepIndex < 0 || trigger.stepIndex >= T5ynthStepSequencer::MAX_STEPS
        || trigger.slotIndex < 0 || trigger.slotIndex >= T5ynthStepSequencer::ONE_SHOT_SLOTS
        || pendingSequencerOneShotCount >= kMaxSequencerOneShotVoices)
        return;

    auto& pending = pendingSequencerOneShots[static_cast<size_t>(pendingSequencerOneShotCount)];
    // `pending` is normally cleared at consume (startVoice), but a 0-sample block
    // (renderSequencerOneShots early-out) can leave a stale ref here. Retire it to the
    // bin before reusing the slot — and BEFORE loading `sample` below, so a ring-full
    // drop never strands a freshly-loaded shared_ptr local to release on the audio
    // thread. (A null pending is a no-op that returns true, so this falls through.)
    if (! retireOneShotSampleToBin(pending.sample))
        return;

    auto sample = std::atomic_load_explicit(
        &sequencerOneShotSamples[static_cast<size_t>(trigger.stepIndex)]
                                [static_cast<size_t>(trigger.slotIndex)],
        std::memory_order_acquire);
    // Test only for null here. A non-null one-shot is guaranteed non-empty by the
    // store side (assign/copy/import all reject 0-sample / 0-channel buffers), so a
    // getNumSamples()/getNumChannels() test would be dead code — and taking this
    // early return with a *non-null* `sample` would destruct the last reference on
    // the audio thread (CLAUDE.md #4). Returning only on null destructs a null and
    // never frees; renderSequencerOneShots still guards empties defensively.
    if (! sample)
        return;

    pending.sample = std::move(sample);  // assign over null
    pending.gain = trigger.gain;
    pending.sampleOffset = trigger.sampleOffset;
    ++pendingSequencerOneShotCount;
}

bool T5ynthProcessor::hasActiveSequencerOneShots() const
{
    for (const auto& voice : activeSequencerOneShots)
        if (voice.active)
            return true;
    return false;
}

bool T5ynthProcessor::retireOneShotSampleToBin(SequencerOneShotSamplePtr& ptr) noexcept
{
    // Audio thread. Hand a one-shot sample ref to the worker thread for release by
    // MOVING it into the SPSC ring — a move never changes the refcount, so it can
    // never trigger the held juce::AudioBuffer's free on the audio thread
    // (CLAUDE.md #4). A null ptr is a no-op. Returns false only when the ring is
    // full, leaving ptr untouched (still holding its ref) so the caller keeps it
    // in place rather than freeing it here.
    if (ptr == nullptr)
        return true;

    const int head = oneShotRetireHead.load(std::memory_order_relaxed);  // producer owns head
    const int next = (head + 1) & kOneShotRetireMask;
    // acquire pairs with the consumer's tail release-store: it guarantees the
    // consumer has already reset (nulled) slot `head` before we are allowed to
    // reuse it, so the move-assign below writes into a null slot and never
    // releases a ref on the audio thread.
    if (next == oneShotRetireTail.load(std::memory_order_acquire))
        return false;  // ring full — leave ptr in place (safe; retired on a later pass)

    oneShotRetireBin[static_cast<size_t>(head)] = std::move(ptr);
    oneShotRetireHead.store(next, std::memory_order_release);  // publishes the moved-in ptr
    return true;
}

void T5ynthProcessor::drainSequencerOneShotRetireBin() noexcept
{
    // Worker thread (samplerReprepareThreadMain). Releases the one-shot samples
    // the audio thread retired — the actual juce::AudioBuffer frees happen here,
    // off the audio thread. Single consumer: only this thread writes the tail.
    const int head = oneShotRetireHead.load(std::memory_order_acquire);  // see producer's moves
    int tail = oneShotRetireTail.load(std::memory_order_relaxed);        // consumer owns tail
    while (tail != head)
    {
        oneShotRetireBin[static_cast<size_t>(tail)].reset();
        tail = (tail + 1) & kOneShotRetireMask;
    }
    oneShotRetireTail.store(tail, std::memory_order_release);  // publishes the resets (slots now null)
}

void T5ynthProcessor::stopSequencerOneShots()
{
    pendingSequencerOneShotCount = 0;
    for (auto& voice : activeSequencerOneShots)
    {
        voice.active = false;
        retireOneShotSampleToBin(voice.sample);  // off-thread release (never reset() on the audio thread)
        voice.startOffset = 0;
        voice.position = 0.0;
    }
}

void T5ynthProcessor::renderSequencerOneShots(juce::AudioBuffer<float>& buffer)
{
    const int numSamples = buffer.getNumSamples();
    const int numChannels = buffer.getNumChannels();
    if (numSamples <= 0 || numChannels <= 0)
        return;

    auto startVoice = [this, numSamples](PendingSequencerOneShot& pending)
    {
        int target = -1;
        uint64_t oldest = std::numeric_limits<uint64_t>::max();

        for (int i = 0; i < kMaxSequencerOneShotVoices; ++i)
        {
            const auto& voice = activeSequencerOneShots[static_cast<size_t>(i)];
            if (!voice.active)
            {
                target = i;
                break;
            }
            if (voice.age < oldest)
            {
                oldest = voice.age;
                target = i;
            }
        }

        if (target < 0)
            return;

        auto& voice = activeSequencerOneShots[static_cast<size_t>(target)];

        // The chosen slot may still hold a ref: a stolen still-playing voice, or a
        // leftover from prepareToPlay / a previous bin-full retire. Releasing it by
        // overwriting voice.sample would free on the audio thread, so hand it to the
        // retire bin first. If the ring is full we must not overwrite a live ref —
        // drop this trigger instead (a missed one-shot is a glitch, never a crash).
        // A free voice holds null, so this is a no-op in the common case.
        if (! retireOneShotSampleToBin(voice.sample))
            return;

        voice.sample = pending.sample;  // assign over null (copy ⇒ refcount ≥ 2)
        voice.position = 0.0;
        const double hostRate = getSampleRate() > 0.0 ? getSampleRate() : 44100.0;
        voice.increment = juce::jmax(0.0001, pending.sample->sampleRate / hostRate);
        voice.gain = pending.gain;
        voice.startOffset = juce::jlimit(0, juce::jmax(0, numSamples - 1), pending.sampleOffset);
        voice.active = true;
        voice.age = ++sequencerOneShotAgeCounter;

        // The voice now owns a copy, so this drop can never be the last reference —
        // safe to release on the audio thread. Keeping `pending` null means the next
        // block's overwrite in queueSequencerOneShotTrigger also never frees here.
        pending.sample.reset();
    };

    for (int i = 0; i < pendingSequencerOneShotCount; ++i)
        startVoice(pendingSequencerOneShots[static_cast<size_t>(i)]);
    pendingSequencerOneShotCount = 0;

    for (auto& voice : activeSequencerOneShots)
    {
        if (!voice.active || !voice.sample)
            continue;

        const auto& source = voice.sample->audio;
        const int sourceSamples = source.getNumSamples();
        const int sourceChannels = source.getNumChannels();
        if (sourceSamples <= 0 || sourceChannels <= 0)
        {
            voice.active = false;
            continue;
        }

        const int start = juce::jlimit(0, numSamples, voice.startOffset);
        voice.startOffset = 0;

        for (int i = start; i < numSamples; ++i)
        {
            if (voice.position >= static_cast<double>(sourceSamples))
            {
                voice.active = false;
                retireOneShotSampleToBin(voice.sample);  // off-thread release (never reset() on the audio thread)
                break;
            }

            const int idx = juce::jlimit(0, sourceSamples - 1,
                static_cast<int>(voice.position));
            const int idx2 = juce::jmin(idx + 1, sourceSamples - 1);
            const float frac = static_cast<float>(voice.position - static_cast<double>(idx));

            for (int outCh = 0; outCh < numChannels; ++outCh)
            {
                const int srcCh = sourceChannels == 1 ? 0 : juce::jmin(outCh, sourceChannels - 1);
                const float s0 = source.getSample(srcCh, idx);
                const float s1 = source.getSample(srcCh, idx2);
                buffer.addSample(outCh, i, (s0 + (s1 - s0) * frac) * voice.gain);
            }

            voice.position += voice.increment;
        }
    }
}

void T5ynthProcessor::syncSamplerSettingsFromParametersLocked()
{
    int loopModeIdx = static_cast<int>(paramCache.loopMode->load());
    masterSampler.setLoopMode(static_cast<SamplePlayer::LoopMode>(juce::jlimit(0, 2, loopModeIdx)));
    masterSampler.setCrossfadeMs(paramCache.crossfadeMs->load());
    masterSampler.setNormalize(paramCache.normalize->load() > 0.5f);
    masterSampler.setLoopOptimizeLevel(static_cast<int>(paramCache.loopOptimize->load()));
}

void T5ynthProcessor::storeSamplerReprepareSource(const juce::AudioBuffer<float>& buffer,
                                                  double sampleRate,
                                                  float normalizeStartFrac,
                                                  float normalizeEndFrac)
{
    std::lock_guard<std::mutex> lock(samplerReprepareSourceMutex);
    samplerReprepareSourceBuffer.makeCopyOf(buffer);
    samplerReprepareSourceRate = sampleRate > 0.0 ? sampleRate : 44100.0;
    samplerReprepareNormalizeStartFrac = juce::jlimit(0.0f, 1.0f, normalizeStartFrac);
    samplerReprepareNormalizeEndFrac = juce::jlimit(0.0f, 1.0f, normalizeEndFrac);
    samplerReprepareSourceValid = samplerReprepareSourceBuffer.getNumSamples() > 0
                               && samplerReprepareSourceBuffer.getNumChannels() > 0;
    ++samplerReprepareSourceVersion;
}

bool T5ynthProcessor::serviceSamplerReprepare()
{
    SamplePlayer::PrepareConfig config;
    {
        const juce::ScopedLock sl(getCallbackLock());
        syncSamplerSettingsFromParametersLocked();
        if (!masterSampler.hasAudio() || !masterSampler.needsReprepare())
            return false;
        config = masterSampler.capturePrepareConfig();
    }

    juce::AudioBuffer<float> source;
    double sourceRate = 44100.0;
    juce::uint64 sourceVersion = 0;
    float normalizeStartFrac = 0.0f;
    float normalizeEndFrac = 1.0f;
    {
        std::lock_guard<std::mutex> lock(samplerReprepareSourceMutex);
        if (!samplerReprepareSourceValid)
            return false;
        source.makeCopyOf(samplerReprepareSourceBuffer);
        sourceRate = samplerReprepareSourceRate;
        sourceVersion = samplerReprepareSourceVersion;
        normalizeStartFrac = samplerReprepareNormalizeStartFrac;
        normalizeEndFrac = samplerReprepareNormalizeEndFrac;
    }

    auto prepared = masterSampler.prepareBufferLoad(source, sourceRate, config);
    auto preparedFreezeBuffer = makeFreezeLoadBuffer(source,
                                                     sourceRate,
                                                     config.normalizeOn,
                                                     normalizeStartFrac,
                                                     normalizeEndFrac,
                                                     masterSampler);

    {
        std::lock_guard<std::mutex> lock(samplerReprepareSourceMutex);
        if (!samplerReprepareSourceValid || samplerReprepareSourceVersion != sourceVersion)
        {
            samplerReprepareWorkRequested.store(true, std::memory_order_release);
            return false;
        }
    }

    {
        const juce::ScopedLock sl(getCallbackLock());
        syncSamplerSettingsFromParametersLocked();
        const auto currentConfig = masterSampler.capturePrepareConfig();
        if (!samePrepareConfig(config, currentConfig))
        {
            samplerReprepareWorkRequested.store(true, std::memory_order_release);
            return false;
        }

        voiceManager.drainRetiredSamplerSnapshots();
        masterSampler.applyPreparedBufferLoad(std::move(prepared), config);
        masterFreeze.loadBuffer(preparedFreezeBuffer, sourceRate);
        // Held sampler voices crossfade onto the re-prepared snapshot on the next
        // audio-thread distribute pass — morphToBufferFrom's own contract confines
        // it to the audio thread (see its doc comment in SamplePlayer.h), so this
        // background-thread (samplerReprepareThread) call passes allowMorph=false
        // and leaves the crossfade to start on processBlock's own redistribute
        // pass instead. Off-thread → allowMorph=false (sync inactive voices only).
        voiceManager.distributeSamplerBuffer(masterSampler, 0.0f, /*allowMorph=*/false,
                                             /*onAudioThread=*/false);
        // Sampler re-prepare (config change, not a new inference) → keep held
        // granular voices on their current buffer (no live morph).
        voiceManager.distributeFreezeBuffer(masterFreeze, 0.0f, false,
                                            /*onAudioThread=*/false);
    }

    return true;
}

void T5ynthProcessor::samplerReprepareThreadMain()
{
    while (!samplerReprepareThreadShouldExit.load(std::memory_order_acquire))
    {
        samplerReprepareWorkRequested.store(false, std::memory_order_release);
        serviceSamplerReprepare();
        drainSequencerOneShotRetireBin();  // release one-shot samples the audio thread retired (off-thread)
        // One per-note cache position per pass. Deliberately one: the work is
        // the expensive half of loadGeneratedAudio, and sixteen back to back
        // would hold getCallbackLock() long enough to matter. At ~5 ms a pass a
        // sixteen-deep cache is fully travellable inside a tenth of a second.
        serviceCachePositionEngines();
        // Not part of the stamp, so it is refreshed rather than rebuilt - see
        // this function's declaration.
        refreshMorphTimeOnCachePositions();

        for (int i = 0; i < 5 && !samplerReprepareThreadShouldExit.load(std::memory_order_acquire); ++i)
        {
            if (samplerReprepareWorkRequested.exchange(false, std::memory_order_acq_rel))
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

bool T5ynthProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    // Output must be mono or stereo.
    const auto out = layouts.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
        return false;
    // Input is OPTIONAL (live-capture seed for Resynth): allow it disabled, mono,
    // or stereo. A host that gives a synth no input simply disables the bus.
    const auto in = layouts.getMainInputChannelSet();
    if (! in.isDisabled()
        && in != juce::AudioChannelSet::mono()
        && in != juce::AudioChannelSet::stereo())
        return false;
    return true;
}

bool T5ynthProcessor::snapshotExternalCapture (juce::AudioBuffer<float>& dest,
                                               double& sampleRateOut,
                                               double seconds) const
{
    // Hold the ring lock across the whole read: it serializes against prepareToPlay
    // reallocating captureRing under us (use-after-free). Not contended by the audio
    // thread — the writer is lock-free and processBlock can't run during prepareToPlay.
    const std::lock_guard<std::mutex> lk(captureRingMutex);

    const int    ringN = captureRing.getNumSamples();
    const double sr    = captureSampleRate;
    if (ringN <= 0 || sr <= 0.0 || seconds <= 0.0 || captureUsableSamples <= 0)
        return false;

    // Never request more than the usable history; the remaining margin keeps the
    // writer from lapping the read window during this copy.
    int want = juce::jmin(captureUsableSamples, (int) std::llround(seconds * sr));
    want = juce::jmin(want, ringN);
    if (want <= 0)
        return false;

    const int wp = captureWritePos.load(std::memory_order_acquire);
    const int ch = captureRing.getNumChannels();

    // Message thread: allocation is allowed here.
    dest.setSize(ch, want, false, false, true);

    int start = wp - want; if (start < 0) start += ringN;
    const int firstLen = juce::jmin(want, ringN - start);
    for (int c = 0; c < ch; ++c)
    {
        dest.copyFrom(c, 0, captureRing, c, start, firstLen);
        if (want > firstLen)
            dest.copyFrom(c, firstLen, captureRing, c, 0, want - firstLen);
    }

    // Silence guard: no device / denied permission / nothing playing → report no
    // capture so the caller falls back to text-only rather than seeding silence.
    float mag = 0.0f;
    for (int c = 0; c < ch; ++c)
        mag = juce::jmax(mag, dest.getMagnitude(c, 0, want));
    if (mag < 1.0e-4f)
    {
        // Empty dest so the wire serializer (PipeInference.cpp, init_audio is
        // emitted whenever initAudio.getNumSamples() > 0) omits init_audio
        // entirely — a false return must mean "no seed", not "silent seed".
        dest.setSize(0, 0);
        return false;
    }

    // Peak-normalise to ~unit amplitude. The VAE encoder expects the seed in the
    // conditioned range the OLD self-feedback seed had: the backend peak-normalises
    // model output to 1.0 (pipe_inference.py, "SA3 outputs hot"), so the old loop
    // always fed a peak-1.0 seed. Raw live input arrives at an arbitrary/hot level
    // — nothing downstream normalises init_audio (prepare_audio only resamples /
    // pad-crops) — so an un-normalised hot capture drives the encode out of
    // distribution → audible overdrive. Target 0.95 (not 1.0) leaves headroom
    // against inter-sample overshoot from the backend's 48k→model-SR resample
    // (the old seed was model-native, so it never resampled). mag is the captured
    // peak, already computed above and guaranteed >= 1e-4 here.
    dest.applyGain(0.95f / mag);

    sampleRateOut = sr;
    return true;
}

// The same three expressions processBlock computes these gains from; see the
// declaration for where they are advanced and why they need seeding.
void T5ynthProcessor::seedOutputStageGains() noexcept
{
    const float g = outputGainForThreshold(paramCache.limiterThresh->load());
    outputGainPrev_     = g;
    oneShotPreGainPrev_ = kOneShotReferenceGain / juce::jmax(1.0e-6f, g);
    masterGainPrev_     = juce::Decibels::decibelsToGain(paramCache.masterVol->load());
}

// The reverb-crossfade counterpart of seedOutputStageGains() above, for the
// gap in which no voice sounds and the FX section that advances the crossfade
// does not run -- prepareToPlay with no voice active, and the deep-idle
// return. The first block with samples that runs the FX section then ramps
// the dry gain from its own mix with every envelope at 0, instead of from a
// value set before the gap (reverbDrySeedPending_, taken in
// crossfadeReverbInto): the knob plus the drift's share and, where the block
// renders its synthesis, the LFOs' at their knobs' depth. After such a gap
// the only envelopes are those of a note that starts in the block; they rise
// from 0 across it, and their share ramps in, the part they add through an
// LFO's Amt included -- except after deep idle, for an envelope a freed
// voice left at its level (routed inside the voice or nowhere while it
// sounded, then to Reverb Mix or an LFO's Amt): the next note on that slot
// resumes it from there. Only that block knows the rest: its
// updateDriftState() configures the drift, which after prepareToPlay, or
// after a change to its routing, may not have been yet, and prepareToPlay
// restarts the LFOs. A host bypass does not call this. The voices,
// envelopes, LFOs and drift stand still through it, and a held note
// resumes with the crossfade where it was, both halves together, as it does
// after a change the next block delivers. The wet gain is left where the last
// block put it: the wet path carries the reverb's own state, and neither
// reverb is reset outside prepareToPlay, so one that was switched out of
// circuit still holds the tail it had then. Seeded to the settled wet gain,
// re-entering would start that tail at full level from the first sample. A
// reverb that left through Off re-enters ramping from the 0 the Off branch
// stored, which fades the tail in, as it always has; one that the type switch
// replaced with the other reverb (plate <-> algorithmic) re-enters from that
// one's wet gain, trim included, which this does not change. With the reverb
// Off, both gains take the values the Off branch stores, so a reverb switched
// on later in the gap fades its tail in too.
void T5ynthProcessor::seedReverbCrossfade() noexcept
{
    if (static_cast<int>(paramCache.reverbType->load()) <= 0)   // processBlock's reverbEnabled test
    {
        prevReverbDry_ = 1.0f;
        prevReverbWet_ = 0.0f;
    }
    reverbDrySeedPending_ = true;
}

void T5ynthProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    // Taken before the lock, the earliest point of this callback the processor can
    // see; the filter-change pre-roll budget below counts from here.
    const juce::int64 blockStartTicks = juce::Time::getHighResolutionTicks();
    noteHostBlock (blockStartTicks, buffer.getNumSamples());

    // Hold the callback lock ourselves, for the whole block.
    //
    // Every off-thread publisher in this file takes getCallbackLock() before it
    // touches engine state, and the whole publish discipline -- masterSampler's
    // prepared load, masterFreeze's and masterOsc's snapshots, the traversal
    // brackets, replayState_ -- assumes that taking it excludes the audio
    // thread. On Standalone, VST3 and AU it does, because the JUCE wrapper holds
    // it across this call. On CLAP it does not: clap-juce-extensions calls
    // processBlock bare and its wrapper contains no getCallbackLock at all, so
    // there the lock excluded nothing and every plain member a publisher writes
    // -- originalBuffer, loop mode, the start/loop fractions, audioLoaded, the
    // wavetable extract brackets -- was read here unsynchronised.
    //
    // juce::CriticalSection is recursive, so on the three formats whose wrapper
    // already owns it this is a re-entry by the owning thread and costs an
    // increment. On CLAP it establishes the exclusion the rest of the file was
    // written for. This function takes no other lock anywhere in its 2600 lines,
    // so there is no ordering to get wrong; what it does inherit on CLAP is the
    // exposure the other three formats already have -- the audio thread can wait
    // on a publisher, which is why publishers keep the expensive work outside
    // the lock and only move already-prepared data inside it.
    const juce::ScopedLock callbackLock (getCallbackLock());

    // Here and nowhere else: from this line on, every note in this buffer is a key.
    if (! LaunchControlXLLeds::midiSourcesKnown.load(std::memory_order_relaxed))
        dawModeEchoFilter_.process(midiMessages, arpFilteredMidi_, buffer.getNumSamples());

    // The player selected an XL output. Should the device have dropped out of DAW mode
    // before this, its faders 3 and 7 arrived as channel volume and expression, and from
    // here on they are on channel 16 again and can no longer bring either back up.
    // The standalone knows whether they did; a plugin has to assume it.
    if (xlFaderGainsResetReq_.exchange(false, std::memory_order_acq_rel))
    {
        const bool sourcesKnown = LaunchControlXLLeds::midiSourcesKnown.load(std::memory_order_relaxed);
        if (xlFaderWroteVolume_ || ! sourcesKnown)
            voiceManager.setChannelVolume(1.0f);
        if (xlFaderWroteExpression_ || ! sourcesKnown)
            voiceManager.setExpression(1.0f);
    }

    juce::ScopedNoDenormals noDenormals;

    // ── External-audio capture (Resynth init_audio source) ──────────────────
    // Snapshot the live input bus into the pre-allocated ring BEFORE buffer.clear()
    // wipes the shared in/out buffer. RT-safe: block memcpy + one atomic store, no
    // alloc, no lock. numSamples is always << ring length, so the write wraps at
    // most once.
    if (getTotalNumInputChannels() > 0 && captureRing.getNumSamples() > 0)
    {
        auto inBus = getBusBuffer(buffer, true, 0);
        const int nIn   = inBus.getNumChannels();
        const int ringN = captureRing.getNumSamples();
        const int n     = buffer.getNumSamples();
        if (nIn > 0 && n > 0 && n <= ringN)
        {
            int wp = captureWritePos.load(std::memory_order_relaxed);
            const int first = juce::jmin(n, ringN - wp);
            for (int ch = 0; ch < captureRing.getNumChannels(); ++ch)
            {
                const int src = juce::jmin(ch, nIn - 1);   // mono input spreads to both ring channels
                const float* in = inBus.getReadPointer(src);
                captureRing.copyFrom(ch, wp, in, first);
                if (n > first)
                    captureRing.copyFrom(ch, 0, in + first, n - first);
            }
            wp += n; if (wp >= ringN) wp -= ringN;
            captureWritePos.store(wp, std::memory_order_release);
        }
    }

    buffer.clear();
    pendingSequencerOneShotCount = 0;


    const int numSamples = buffer.getNumSamples();
    const int numChannels = buffer.getNumChannels();

    // Event Log sample clock: snap this block's absolute start before any tap
    // below uses it, then advance for the next block. Audio thread is the sole
    // writer; relaxed is enough since readers only need an approximate count.
    eventLogBlockStart_ = eventLogTotalSamples_.load(std::memory_order_relaxed);
    eventLogTotalSamples_.fetch_add(static_cast<uint64_t>(numSamples), std::memory_order_relaxed);

    // ── R2: Replay transport ────────────────────────────────────────────────
    // Acquire pairs with startReplay's release store: everything it wrote into
    // replayState_ is visible here. Its own playhead starts at 0 for each tape,
    // independent of the recorder's running sample clock above. The playhead is in
    // TAPE samples and advances by numSamples×rate (Speed control) with a
    // fractional carry so non-integer rates stay drift-free.
    const bool replayActive = replayModeActive_.load(std::memory_order_acquire);
    const float replayRateNow = replayRate_.load(std::memory_order_relaxed);
    uint64_t replayBlockStart = 0, replayAdvance = 0;
    if (replayActive)
    {
        replayRateFrac_ += static_cast<double>(numSamples) * static_cast<double>(replayRateNow);
        replayAdvance    = static_cast<uint64_t>(replayRateFrac_);
        replayRateFrac_ -= static_cast<double>(replayAdvance);
        replayBlockStart = replayPlayhead_.fetch_add(replayAdvance, std::memory_order_relaxed);
    }

    // Live input is neutralised for the duration of the tape: dropping the whole
    // MIDI buffer here takes out external notes, pitch-bend, CC, CC-Learn and both
    // pushStepRecordCandidate sites in one move. (The sequencers and arp are held
    // stopped further down; their notes are already in the log.)
    //
    // Disclosed consequence: incoming MIDI Clock is dropped too, so a patch whose
    // LFO/Drift is set to Clock Sync falls back to internal BPM for the duration of
    // the replay. The tape's own transport is sample-driven and does not need it.
    if (replayActive)
        midiMessages.clear();

    // ── Host-transport snapshot (feeds resolveSyncBpm() and the phrase
    //    sequencer's bar position) ────────────────────────────────────────────
    {
        bool playing = false;
        hostPpqValid_ = false;
        hostTsNum_ = 4;
        hostTsDen_ = 4;
        if (auto* ph = getPlayHead())
        {
            if (auto pos = ph->getPosition())
            {
                if (pos->getIsPlaying())
                {
                    playing = true;
                    if (auto bpm = pos->getBpm())
                        hostBpmLastSeen.store(static_cast<float>(*bpm),
                                              std::memory_order_relaxed);
                    if (auto ppq = pos->getPpqPosition())
                    {
                        hostPpq_ = *ppq;
                        hostPpqValid_ = true;
                    }
                }
                if (auto ts = pos->getTimeSignature())
                {
                    hostTsNum_ = ts->numerator;
                    hostTsDen_ = ts->denominator;
                }
            }
        }
        hostPlayingNow.store(playing, std::memory_order_relaxed);
    }

    // ── MIDI Clock: loss detection + tick pre-pass (feeds resolveSyncBpm()) ─
    if (midiClockEnabled_.load(std::memory_order_relaxed))
    {
        // Re-enable edge: reset counters so stale intervals from a previous
        // session don't produce a wrong first post-re-enable tick interval.
        if (!midiClockPrevEnabled_)
        {
            midiClockTickCount_ = 0;
            midiClockLastTick_  = 0;
            midiClockPrevEnabled_ = true;
        }

        // Loss detection: no tick for > 1 second → invalidate.
        if (midiClockValid_.load(std::memory_order_relaxed)
            && midiClockLastTick_ > 0
            && midiClockBlockStart_ > midiClockLastTick_
            && (midiClockBlockStart_ - midiClockLastTick_)
               > static_cast<uint64_t>(getSampleRate()))
        {
            midiClockValid_.store(false, std::memory_order_release);
            midiClockTickCount_ = 0;
        }

        for (const auto& meta : midiMessages)
        {
            const auto msg = meta.getMessage();
            if (msg.isMidiClock())
            {
                const uint64_t tickSample = midiClockBlockStart_
                                          + static_cast<uint64_t>(meta.samplePosition);
                if (midiClockLastTick_ > 0 && tickSample > midiClockLastTick_)
                {
                    const uint32_t interval =
                        static_cast<uint32_t>(tickSample - midiClockLastTick_);
                    midiClockIntervals_[midiClockTickIdx_] = interval;
                    midiClockTickIdx_ = (midiClockTickIdx_ + 1) % 24;
                    if (midiClockTickCount_ < 24) ++midiClockTickCount_;

                    if (midiClockTickCount_ >= 4)
                    {
                        uint64_t sum = 0;
                        for (int i = 0; i < midiClockTickCount_; ++i)
                            sum += midiClockIntervals_[i];
                        const float avg = static_cast<float>(sum)
                                        / static_cast<float>(midiClockTickCount_);
                        const float bpm = 60.0f * static_cast<float>(getSampleRate())
                                        / (avg * 24.0f);
                        midiClockBpm_.store(juce::jlimit(20.0f, 300.0f, bpm),
                                            std::memory_order_release);
                        midiClockValid_.store(true, std::memory_order_release);
                    }
                }
                midiClockLastTick_ = tickSample;
            }
            else if (msg.isMidiStop())
            {
                midiClockValid_.store(false, std::memory_order_release);
                midiClockTickCount_ = 0;
                midiClockLastTick_  = 0;
            }
            else if (msg.isMidiStart())
            {
                midiClockValid_.store(false, std::memory_order_release);
                midiClockTickCount_ = 0;
                midiClockLastTick_  = 0;
            }
            // isMidiContinue: keep accumulating ticks without resetting warm-up
        }
    }
    else
    {
        midiClockPrevEnabled_ = false;  // reset so re-enable is detected next time
    }

    const float syncBpm = resolveSyncBpm();

    // ── MIDI Panic (StatusBar button) ────────────────────────────────────
    // GUI sets the flag from any thread; we consume it once here on the
    // audio thread. Mirrors the CC 120 path below — release all voices through
    // the pedals, clear sustain/sostenuto/drone, reset performance controllers.
    // CC 120 and not CC 123: this button is the panic, and the MIDI spec says
    // in as many words that 123 is not one.
    if (midiPanicRequested.exchange(false, std::memory_order_acq_rel))
    {
        voiceManager.allNotesOff();
        // Panic must drop what the arp believes is held too, or it keeps
        // arpeggiating into the silence it was just asked to produce. Keys +
        // lead, NOT reset(): reset() would also clear lastPlayedNote, and the
        // note-off the arp still owes for it would never be emitted.
        arpeggiator.allKeysUp();
        voiceManager.allKeysReleased();
        arpeggiator.clearSeqLead();
        // The same for the keys the phrase sequencer holds (its chord latches).
        releaseAllPhraseKeys();
        lastMidiNoteOn.store(false, std::memory_order_relaxed);
    }

    // ── Sync LFO/Drift phase alignment to the sequencer downbeat ────────────
    // A Drift/LFO switched to Sync should START its cycle on the beat (the
    // sequencer's "1"), not wherever the toggle happened to land.
    //   • Transport stop→start: the start instant IS step 0 (the downbeat) →
    //     align phase to 0 immediately, as before.
    //   • Switched Off→Sync WHILE the step sequencer already leads the clock:
    //     snapping now would lock the cycle between beats. Instead ARM the
    //     modulator — held silent at phase 0 (see LFO::setArmed /
    //     DriftLFO::setLfoArmed) — and release it on the next bar downbeat
    //     (where barStartFlag is consumed, below) so its first cycle starts on
    //     the "1". ("ggf. kurz warten bis der Beat kommt.")
    // Scope: only while the Step or Phrase engine leads (host not playing) —
    // those are the transports exposing a bar signal to align to; the Gen
    // engine and host-led playback keep the old immediate behaviour.
    // PID::seqEngine picks the engine, it is not transport.
    {
        const bool seqRunNow      = paramCache.seqRunning->load() > 0.5f;
        const bool transportStart = seqRunNow && !lastSeqRunning;
        const bool stepLeads      = seqRunNow && activeSeqEngine != SeqEngine::Gen
                                    && !hostPlayingNow.load(std::memory_order_relaxed);

        const int lc[3] = { static_cast<int>(paramCache.lfo1ClockMode->load()),
                            static_cast<int>(paramCache.lfo2ClockMode->load()),
                            static_cast<int>(paramCache.lfo3ClockMode->load()) };
        const int dc[3] = { static_cast<int>(paramCache.drift1ClockMode->load()),
                            static_cast<int>(paramCache.drift2ClockMode->load()),
                            static_cast<int>(paramCache.drift3ClockMode->load()) };
        // A generation-side slot frozen for an offline cache take is not running in
        // musical time at all — its phase is the RECORDING position and moves one
        // cadence step per captured entry. Aligning that to a downbeat would throw
        // the take back to the start of its trajectory (and redraw a sample-and-hold
        // value) on a PLAY press, which is a transport action, not a Drift setting:
        // the same take would then record differently depending on whether the
        // sequencer happened to be running. There is nothing to align, so skip it.
        const bool holdGen = driftGenHold_.load(std::memory_order_relaxed);
        const int dt[3] = { static_cast<int>(paramCache.drift1Target->load()),
                            static_cast<int>(paramCache.drift2Target->load()),
                            static_cast<int>(paramCache.drift3Target->load()) };
        LFO* const lfoPtr[3] = { &lfo1, &lfo2, &lfo3 };

        for (int i = 0; i < 3; ++i)
        {
            if (transportStart)
            {
                // Start coincides with the downbeat → align now, clear any arm.
                lfoSyncArmed[i]   = false;
                driftSyncArmed[i] = false;
                lfoPtr[i]->setArmed(false);
                driftLfo.setLfoArmed(i, false);
                if (lc[i] != ClockMode::Off) lfoPtr[i]->reset();
                if (dc[i] != ClockMode::Off && ! (holdGen && DriftLFO::isGenerationTarget(dt[i])))
                    driftLfo.resetLfoPhase(i);
            }
            else
            {
                // Arm on a mid-run Off→Sync edge (only while the step seq leads).
                if (stepLeads && lc[i] != ClockMode::Off && lastLfoClockMode[i] == ClockMode::Off)
                    lfoSyncArmed[i] = true;
                if (stepLeads && dc[i] != ClockMode::Off && lastDriftClockMode[i] == ClockMode::Off)
                    driftSyncArmed[i] = true;

                // Cancel a pending arm if Sync was switched off or the lead was lost.
                if (lc[i] == ClockMode::Off || !stepLeads) lfoSyncArmed[i]   = false;
                if (dc[i] == ClockMode::Off || !stepLeads) driftSyncArmed[i] = false;

                lfoPtr[i]->setArmed(lfoSyncArmed[i]);
                driftLfo.setLfoArmed(i, driftSyncArmed[i]);
            }

            lastLfoClockMode[i]   = lc[i];
            lastDriftClockMode[i] = dc[i];
        }
        lastSeqRunning = seqRunNow;
    }

    updateDriftState(numSamples, syncBpm);

    // ── Idle detection ──────────────────────────────────────────────────────
    // During replay the sequencers and arp are held stopped: the tape already
    // contains every note they emitted, so letting them run would double each one.
    // Overriding the local (rather than writing the APVTS params) keeps the user's
    // patch untouched — a Stop hands back exactly the transport state they had.
    bool seqRunning = paramCache.seqRunning->load() > 0.5f && ! replayActive;
    // A pending sequencer-preset change must keep the block awake for one cycle
    // so the apply further below runs even while stopped — otherwise picking a
    // preset in the dropdown does nothing until playback starts. Cheap (one
    // atomic load + compare) and self-clearing: once applied, lastSeqPreset
    // matches and the block idles again on the next cycle.
    bool seqPresetPending =
        static_cast<int>(paramCache.seqPreset->load()) != lastSeqPreset.load(std::memory_order_relaxed);
    // The sequencer engine the switch further below moves to. A switch made
    // while silent (the panel button, a preset load) wakes the block the same
    // way: the computer keyboard routes by the engine in effect
    // (phraseTakesKeys), and a computer key is no MIDI and wakes nothing, so
    // until the switch is applied the keys follow the old engine. Self-clearing:
    // the switch sets activeSeqEngine to it.
    const int seqEngineWanted = juce::jlimit(0, SeqEngine::kCount - 1,
                                             static_cast<int>(paramCache.seqEngine->load()));
    const bool seqEnginePending = seqEngineWanted != activeSeqEngine;
    // Whether a switch this block makes is a load's (SeqTransferHold): a load
    // is in progress, or the one that just ended marked this block's switch
    // as its own. The first block after the load consumes the mark here,
    // above the idle gate, whichever way that block goes: a load that leaves
    // the engine as it is makes no switch, and a mark that outlived it would
    // take the user's own next switch for the load's (Gen -> Step would copy
    // nothing). Consuming it here needs no wake, so a load made while silent
    // keeps the instrument idle. A load still in progress marks again when
    // it ends.
    const bool seqSwitchByLoad = seqTransferHoldDepth_ > 0 || seqTransferSkipNext_;
    seqTransferSkipNext_ = false;
    // The phrase view while stopped: each part's first bar rendered from its
    // stored motif and the parameters as they are now, brought up to date in the
    // phrase section below. A change made while silent (Dice, a load, a phrase
    // parameter) wakes the block the same way, or the view, and Phrase -> Step,
    // which copies it, would keep the bar from before the change. Self-clearing:
    // the phrase section takes the config and renders, after which nothing
    // differs; ~50 relaxed loads per idle block while Phrase is stopped.
    const bool phraseViewPending = activeSeqEngine == SeqEngine::Phrase && ! seqRunning
        && phraseParts.viewPendingWhileStopped(phraseSettingsFromParams(), hostTsNum_, hostTsDen_);
    // Read the arp's enable state HERE, above the idle gate, not down at the arp
    // stage: the deep-idle branch returns before the arp stage ever runs, and
    // arpWasEnabled has to be kept honest across that return (see below).
    const int arpModeRaw = static_cast<int>(paramCache.arpMode->load());
    const bool arpEnabled = arpModeRaw > 0 && ! replayActive;   // see seqRunning above
    // An arpeggiating held key is activity even when nothing is sounding YET:
    // computer-keyboard notes never enter midiMessages, and with the arp on they
    // start no voice of their own — so without this term a key pressed while the
    // synth sits in deep idle would return below and the arp would never start.
    // Gated on the arp being on: with it off, a held key sounds a voice, and
    // hasActiveVoices() already covers it (a zero-sustain patch would otherwise
    // keep the block awake for the whole time the key stays down).
    bool arpHoldingKeys = arpEnabled && arpeggiator.hasHeldKeys();
    // A Csound orchestra swap is serviced ONLY inside the synthesis path: the
    // pending→fade transition at the consume site (~:4109) and the fade advance
    // that flips csoundActiveIdx_ (~:4339) both sit inside `if (!skipSynthesis)`,
    // below the deep-idle early return. So a swap that lands while the instrument
    // is silent — a recall/bake with no key held, or a note released before the
    // Regen-XFade crossfade finishes — is never consumed: csoundSwapPending_/
    // csoundSwapFading_ stay set, freeToStartSwap (handleAsyncUpdate) stays false,
    // and every later requestCsoundOrchestra() bumps the generation without ever
    // compiling — the panel latches "compiling..." forever with no internal exit.
    // An outstanding swap therefore counts as activity and keeps the block awake
    // until the EXISTING machinery completes it (a note-free fade mixes silence
    // with silence and is inaudible; it just flips the active engine). Bounded by
    // the crossfade, then the instrument idles again. Gated on Csound mode: a swap
    // requested while another engine is live stays inert until the user switches
    // back (the S-spec's own "inert until switched back" rule) and must never keep
    // a non-Csound session awake — that would be an idle-CPU regression.
    const bool csoundSwapOutstanding =
        static_cast<int>(paramCache.engineMode->load()) == static_cast<int>(EngineMode::Csound)
        && (csoundSwapPending_.load(std::memory_order_acquire)
            || csoundSwapFading_.load(std::memory_order_acquire));
    bool hasActivity = voiceManager.hasActiveVoices()
                       || hasActiveSequencerOneShots()
                       || !midiMessages.isEmpty()
                       || seqRunning
                       || seqPresetPending
                       || seqEnginePending
                       || phraseViewPending
                       || arpHoldingKeys
                       || csoundSwapOutstanding
                       || replayActive;   // the tape must never idle out mid-playback

    if (hasActivity)
        silentBlockCount = 0;
    else
        ++silentBlockCount;

    // PHASE 2: Deep idle (tails fully decayed) → buffer already cleared, just return
    if (silentBlockCount > tailBlocks)
    {
        audioIdle.store(true, std::memory_order_relaxed);
        // The master stage below this return is never reached while idle, so the
        // three gain ramps have to be re-seeded HERE or they start the next block
        // from a value that can be ten seconds old. Two of them follow
        // `limiterThresh`, which a preset load can move while the instrument is
        // silent: a stale start value would ramp the next onset from the old
        // gain for the length of one block. Idle is exactly when a preset gets
        // loaded, so this is the normal case and not an edge one. The third, masterGainPrev_, follows
        // master_vol instead -- a fader move landing while idle must not ramp
        // from a value just as stale. The reverb crossfade's dry gain (also
        // below this return) is the same story, so seedReverbCrossfade()
        // has the first block after the idle ramp it from that block's own
        // mix, with every envelope at 0.
        seedOutputStageGains();
        seedReverbCrossfade();
        // Silent here, so a pending Snap fade has nothing to fade: it completes.
        settleSnapFadeWhileSilent();
        // The arp edges below this return are never evaluated while idle, so the
        // edge state has to track the parameter here — otherwise switching the arp
        // off during idle leaves arpWasEnabled true, and the first block after the
        // next key press fires the off-edge and sounds that key a SECOND time on
        // top of the voice the key press already started.
        arpWasEnabled = arpEnabled;
        // Same reason, for the aftertouch bars. updateAftertouchTraversal also
        // sits below this return, and it is the only writer of atAnyKeyHeld_ -
        // so a key released while the instrument is idle (a computer-keyboard
        // key makes no MIDI and wakes nothing) would never be seen as released.
        // The bars would still be engaged at the next key press, and the first
        // block of that note would land the position pressure 0 resolves to,
        // for a press with no aftertouch in it at all.
        //
        // Not quite "idle means hands off" - a chord with no sustain can decay
        // into idle with the keys still down. Ten seconds of silence ends a
        // gesture either way, and the bar re-arms from wherever the hand is.
        // Once on the way into idle, not on every idle block - the cancels below
        // would otherwise sit permanently raised (see cancelParkedCachePosition).
        if (atAnyKeyHeld_ || atCacheEngaged_
            || atCacheZone_ >= 0 || atCacheBaseZone_ >= 0)
        {
            atAnyKeyHeld_    = false;
            atCacheZone_     = -1;
            atCacheBaseZone_ = -1;
            atCacheEngaged_  = false;
            cancelParkedCachePosition();
        }
        // Keep free-running modulators phase-accurate. lastLfoXVal_ must be
        // refreshed here too, not just advanced — updateDriftState() (called
        // every block, including this deep-idle one, since it runs above this
        // return) reads it to modulate a Drift LFO's own Amt when an LFO
        // targets Drift1/2/3Depth. A bare advancePhase() would leave that
        // value frozen at whatever it was when the tail fully decayed, and
        // driftLfo.getOffsetForTarget() (which keeps modulating Alpha/Axis/
        // Noise/Magnitude/Resynth for the generation side "runs even during
        // tail" drift) would inherit that stale constant instead of a live
        // one — for a note-free session that can silently stop that drift
        // dead. bp doesn't exist yet at this point in processBlock, so pull
        // rate/waveform/Amount straight off paramCache (same Clock-Sync
        // resolution as the live path below) before sampling — otherwise the
        // Amount would react live while Rate/Wave/Clock-Sync edits go unheard
        // until a note breaks idle. Mirrors the free-running branch further
        // down (skipSynthesis-but-not-deep-idle) exactly.
        if (numSamples > 0)
        {
            const int c1 = static_cast<int>(paramCache.lfo1ClockMode->load());
            lfo1.setRate(c1 == ClockMode::Off ? paramCache.lfo1Rate->load()
                : ClockSync::computeRate(syncBpm, static_cast<int>(paramCache.lfo1ClockDivision->load())));
            lfo1.setWaveform(static_cast<int>(paramCache.lfo1Wave->load()));
            const int c2 = static_cast<int>(paramCache.lfo2ClockMode->load());
            lfo2.setRate(c2 == ClockMode::Off ? paramCache.lfo2Rate->load()
                : ClockSync::computeRate(syncBpm, static_cast<int>(paramCache.lfo2ClockDivision->load())));
            lfo2.setWaveform(static_cast<int>(paramCache.lfo2Wave->load()));
            const int c3 = static_cast<int>(paramCache.lfo3ClockMode->load());
            lfo3.setRate(c3 == ClockMode::Off ? paramCache.lfo3Rate->load()
                : ClockSync::computeRate(syncBpm, static_cast<int>(paramCache.lfo3ClockDivision->load())));
            lfo3.setWaveform(static_cast<int>(paramCache.lfo3Wave->load()));

            lastLfo1Val_ = lfo1.processSample() * paramCache.lfo1Depth->load();
            lastLfo2Val_ = lfo2.processSample() * paramCache.lfo2Depth->load();
            lastLfo3Val_ = lfo3.processSample() * paramCache.lfo3Depth->load();
            if (numSamples > 1)
            {
                lfo1.advancePhase(numSamples - 1);
                lfo2.advancePhase(numSamples - 1);
                lfo3.advancePhase(numSamples - 1);
            }
        }
        // MIDI Clock sample counter must advance unconditionally — a frozen base
        // would corrupt tick timestamps and break loss detection after idle gaps.
        midiClockBlockStart_ += static_cast<uint64_t>(numSamples);
        return;
    }
    audioIdle.store(false, std::memory_order_relaxed);

    // ── GAIN STAGING ────────────────────────────────────────────────────────
    // Per Voice: Osc +-1.0 → engine trim (EngineCalib) → VCA → Filter
    //            (gain-neutral, reso +12dB)
    // Sum:       N voices * 1/N^0.1 (VoiceManager::updateGainTarget)
    // Post-Sum:  Delay+Reverb up to ~2.7x → Master 0dB max → output gain
    //            (x1.6 at every voice count, outputGainForThreshold)
    //            → ceiling, STANDALONE only
    //
    // Three numbers here were stale and are corrected rather than carried:
    // the per-voice VCA is `ampEnvVal * prod(1 + Amt_m)` over the mod envelopes
    // pointed at the DCA (SynthVoice.cpp, computeDcaGain), so with all four at
    // Amt 1.0 it reaches x16, not the +-4.0 this line claimed from the two-mod-
    // envelope era; the sum scaling is 1/N^0.1 and not 1/sqrt(N), which is a
    // factor-of-five difference in the exponent; and the master stage is no
    // longer a limiter at all (dsp/Limiter.h).
    //
    // WHERE THE HEADROOM WENT, measured (tools/measure_engine_levels.cpp). The
    // engines were 13.7 dB apart at a single note and none of them was placed
    // against full scale; EngineCalib now matches them, and the output gain is
    // one number for every voice count, set so that the bank's median sits level
    // with the loudest softsynths measured beside it. Chords reach the
    // ceiling's knee well before they fill the polyphony; outputGainForThreshold's
    // comment has the numbers per engine.
    //
    // What still does NOT fit is the mod matrix on top of it: with all four mod
    // envelopes pointed at the DCA at Amt 1.0 the VCA alone is x16, and on
    // tools/measure_poly_independence.cpp's deliberately hot patch ONE held
    // note used to leave this chain at 1.86. No master stage can carry that --
    // the old compressor absorbed it, a memoryless ceiling can only flat-top
    // it. Whether the DCA product should be bounded is a separate question
    // about the modulation law, it is NOT decided here, and it is BJ's: it
    // changes the loudness of every preset that stacks mod envelopes on the
    // DCA.
    // ────────────────────────────────────────────────────────────────────────

    // ── Voice count ──────────────────────────────────────────────────────────
    {
        static constexpr int voiceCounts[] = { 1, 4, 6, 8, 12, 16, 64, 128 };
        int vcIdx = static_cast<int>(paramCache.voiceCount->load());
        int effectiveLimit = voiceCounts[juce::jlimit(0, 7, vcIdx)];
        // D1: Csound mode caps effective polyphony at min(voiceLimit, 16) — the
        // Phase-1 orchestra is a fixed 16-instrument/channel affair
        // (CsoundEngine::kMaxVoices), never an always-on-128 variant (idle-CPU
        // regression risk). bp (with its parsed engineMode) doesn't exist yet
        // at this point in the block — read the raw engine-mode choice
        // straight from the paramCache atomic instead.
        if (static_cast<int>(paramCache.engineMode->load()) == static_cast<int>(EngineMode::Csound))
            effectiveLimit = juce::jmin(effectiveLimit, CsoundEngine::kMaxVoices);
        voiceManager.setVoiceLimit(effectiveLimit);
    }

    // ── Tuning table ──────────────────────────────────────────────────────────
    {
        int tuningIdx = static_cast<int>(paramCache.tuning->load());
        int scaleRoot = static_cast<int>(paramCache.scaleRoot->load());
        auto tt = static_cast<Tuning::Type>(juce::jlimit(0, (int)Tuning::COUNT - 1, tuningIdx));
        Tuning::buildTable(tuningTable, tt, scaleRoot);
        voiceManager.setTuningTable(tuningTable);
    }

    // ── Read all parameters into BlockParams ──────────────────────────────────
    BlockParams bp;
    bp.ampAttack  = paramCache.ampAttack->load();
    bp.ampDecay   = paramCache.ampDecay->load();
    bp.ampSustain = paramCache.ampSustain->load();
    bp.ampRelease = paramCache.ampRelease->load();
    bp.ampAmount  = paramCache.ampAmount->load();
    bp.ampAmountBase = bp.ampAmount;
    bp.velAmt     = paramCache.velAmt->load();
    bp.ampTarget  = static_cast<int>(paramCache.ampTarget->load());
    bp.ampLoop    = paramCache.ampLoop->load() > 0.5f;
    bp.ampAttackBend  = paramCache.ampAttackCurve->load();
    bp.ampDecayBend   = paramCache.ampDecayCurve->load();
    bp.ampReleaseBend = paramCache.ampReleaseCurve->load();
    bp.ampAttackVelSens  = paramCache.ampAttackVelSens->load();
    bp.ampDecayVelSens   = paramCache.ampDecayVelSens->load();
    bp.ampReleaseVelSens = paramCache.ampReleaseVelSens->load();

    for (int i = 0; i < kNumModEnvs; ++i)
    {
        const auto& src = paramCache.modEnv[i];
        auto& dst = bp.modEnv[i];
        dst.attack  = src.attack->load();
        dst.decay   = src.decay->load();
        dst.sustain = src.sustain->load();
        dst.release = src.release->load();
        dst.amount  = src.amount->load();
        dst.amountBase = dst.amount;
        dst.target  = static_cast<int>(src.target->load());
        dst.loop    = src.loop->load() > 0.5f;
        dst.attackBend  = src.attackCurve->load();
        dst.decayBend   = src.decayCurve->load();
        dst.releaseBend = src.releaseCurve->load();
        dst.attackVelSens  = src.attackVelSens->load();
        dst.decayVelSens   = src.decayVelSens->load();
        dst.releaseVelSens = src.releaseVelSens->load();
    }


    // LFOs (global) — Clock-Sync override: when ClockMode::Sync, the rate
    // displayed on the slider is replaced by the sync-derived rate. We store
    // the effective rate back into `bp.lfo*Rate` so downstream env→LFO-rate
    // modulation (lines further down) scales relative to the sync rate.
    {
        const int   c1 = static_cast<int>(paramCache.lfo1ClockMode->load());
        const float r1 = paramCache.lfo1Rate->load();
        bp.lfo1Rate = (c1 == ClockMode::Off) ? r1
            : ClockSync::computeRate(syncBpm,
                static_cast<int>(paramCache.lfo1ClockDivision->load()));
        bp.lfo1Depth = paramCache.lfo1Depth->load();
        bp.lfo1Wave = static_cast<int>(paramCache.lfo1Wave->load());
        bp.lfo1TrigMode = static_cast<int>(paramCache.lfo1Mode->load()) == LfoMode::Trigger;
        lfo1.setRate(bp.lfo1Rate);
        lfo1.setDepth(1.0f);
        lfo1.setWaveform(bp.lfo1Wave);
        bp.lfo1Target = static_cast<int>(paramCache.lfo1Target->load());
    }
    {
        const int   c2 = static_cast<int>(paramCache.lfo2ClockMode->load());
        const float r2 = paramCache.lfo2Rate->load();
        bp.lfo2Rate = (c2 == ClockMode::Off) ? r2
            : ClockSync::computeRate(syncBpm,
                static_cast<int>(paramCache.lfo2ClockDivision->load()));
        bp.lfo2Depth = paramCache.lfo2Depth->load();
        bp.lfo2Wave = static_cast<int>(paramCache.lfo2Wave->load());
        bp.lfo2TrigMode = static_cast<int>(paramCache.lfo2Mode->load()) == LfoMode::Trigger;
        lfo2.setRate(bp.lfo2Rate);
        lfo2.setDepth(1.0f);
        lfo2.setWaveform(bp.lfo2Wave);
        bp.lfo2Target = static_cast<int>(paramCache.lfo2Target->load());
    }
    {
        const int   c3 = static_cast<int>(paramCache.lfo3ClockMode->load());
        const float r3 = paramCache.lfo3Rate->load();
        bp.lfo3Rate = (c3 == ClockMode::Off) ? r3
            : ClockSync::computeRate(syncBpm,
                static_cast<int>(paramCache.lfo3ClockDivision->load()));
        bp.lfo3Depth = paramCache.lfo3Depth->load();
        bp.lfo3Wave = static_cast<int>(paramCache.lfo3Wave->load());
        bp.lfo3TrigMode = static_cast<int>(paramCache.lfo3Mode->load()) == LfoMode::Trigger;
        lfo3.setRate(bp.lfo3Rate);
        lfo3.setDepth(1.0f);
        lfo3.setWaveform(bp.lfo3Wave);
        bp.lfo3Target = static_cast<int>(paramCache.lfo3Target->load());
    }

    {
        auto setAmt = [&](const ParamHandoff::Ref& p, int target) {
            bp.aftertouchTargetAmt[target] = p->load();
        };
        setAmt(paramCache.aftertouchAmtLfo1Depth,   AftertouchTarget::LFO1Depth);
        setAmt(paramCache.aftertouchAmtLfo2Depth,   AftertouchTarget::LFO2Depth);
        setAmt(paramCache.aftertouchAmtLfo3Depth,   AftertouchTarget::LFO3Depth);
        setAmt(paramCache.aftertouchAmtEnv1Sustain, AftertouchTarget::Env1Sustain);
        setAmt(paramCache.aftertouchAmtEnv2Sustain, AftertouchTarget::Env2Sustain);
        setAmt(paramCache.aftertouchAmtEnv3Sustain, AftertouchTarget::Env3Sustain);
        setAmt(paramCache.aftertouchAmtCutoff,      AftertouchTarget::Cutoff);
        setAmt(paramCache.aftertouchAmtResonance,   AftertouchTarget::Resonance);
        setAmt(paramCache.aftertouchAmtScan,        AftertouchTarget::Scan);
        setAmt(paramCache.aftertouchAmtDca,         AftertouchTarget::DCA);
        setAmt(paramCache.aftertouchAmtPitch,       AftertouchTarget::Pitch);
        setAmt(paramCache.aftertouchAmtNoiseLevel,  AftertouchTarget::NoiseLevel);
        setAmt(paramCache.aftertouchAmtEnv4Sustain, AftertouchTarget::Env4Sustain);
        setAmt(paramCache.aftertouchAmtEnv5Sustain, AftertouchTarget::Env5Sustain);
        setAmt(paramCache.aftertouchAmtCache,        AftertouchTarget::Cache);
        // No Snap. It is retired from the matrix, and these two reads would be
        // the only thing keeping parameters nothing routes warm on the audio
        // thread - see AftertouchTarget::Snap for why they still exist at all.

        auto setSrc = [&](const ParamHandoff::Ref& p, int target) {
            bp.aftertouchTargetSrc[static_cast<size_t>(target)] =
                juce::jlimit(0, ExprSource::kCount - 1,
                             static_cast<int>(p->load()));
        };
        setSrc(paramCache.exprSrcLfo1Depth,   AftertouchTarget::LFO1Depth);
        setSrc(paramCache.exprSrcLfo2Depth,   AftertouchTarget::LFO2Depth);
        setSrc(paramCache.exprSrcLfo3Depth,   AftertouchTarget::LFO3Depth);
        setSrc(paramCache.exprSrcEnv1Sustain, AftertouchTarget::Env1Sustain);
        setSrc(paramCache.exprSrcEnv2Sustain, AftertouchTarget::Env2Sustain);
        setSrc(paramCache.exprSrcEnv3Sustain, AftertouchTarget::Env3Sustain);
        setSrc(paramCache.exprSrcCutoff,      AftertouchTarget::Cutoff);
        setSrc(paramCache.exprSrcResonance,   AftertouchTarget::Resonance);
        setSrc(paramCache.exprSrcScan,        AftertouchTarget::Scan);
        setSrc(paramCache.exprSrcDca,         AftertouchTarget::DCA);
        setSrc(paramCache.exprSrcPitch,       AftertouchTarget::Pitch);
        setSrc(paramCache.exprSrcNoiseLevel,  AftertouchTarget::NoiseLevel);
        setSrc(paramCache.exprSrcEnv4Sustain, AftertouchTarget::Env4Sustain);
        setSrc(paramCache.exprSrcEnv5Sustain, AftertouchTarget::Env5Sustain);
        setSrc(paramCache.exprSrcCache,       AftertouchTarget::Cache);

        // The Pitch row does one thing the other fourteen do not: it decides
        // whether the per-note bend is HEARD. X is what an MPE controller's
        // lateral travel is for, so it ships wired that way; move the row to
        // another axis and the finger stops bending the note. Broadcast once
        // per block rather than gated where the bend arrives, so the switch
        // takes effect under a held, already-bent note - in both directions.
        voiceManager.setXBendsPitch(
            bp.aftertouchTargetSrc[static_cast<size_t>(AftertouchTarget::Pitch)]
                == ExprSource::X);
    }

    // The one target that moves the instrument rather than a voice. Resolved
    // here, once per block, from the same pressure the voices are reading.
    updateAftertouchTraversal(bp);
    // ONCE per block, here rather than from inside updateAftertouchTraversal:
    // that function returns early in most blocks (bar at rest, no key held, a
    // cache generation mid-swap) before touching every voice, and publishing
    // from inside it would broadcast a half-updated picture. atVoicePosIdx_
    // has finished changing for this block by the time control reaches here.
    // The cache positions display is the only reader.
    publishVoicePositions();

    // Filter
    // filter_type: 0=Off, 1=LP, 2=HP, 3=BP → filterEnabled from type, DSP type is 0-based
    {
        int ft = static_cast<int>(paramCache.filterType->load());
        bp.filterEnabled = (ft > 0);
        bp.filterType = ft > 0 ? ft - 1 : 0;  // 0=LP, 1=HP, 2=BP for DSP
    }
    bp.baseCutoff = paramCache.filterCutoff->load();
    bp.baseReso = paramCache.filterResonance->load();
    bp.filterSlope = static_cast<int>(paramCache.filterSlope->load());
    bp.filterMix = paramCache.filterMix->load();
    bp.kbdTrack = paramCache.filterKbdTrack->load();
    bp.filterDriveDb = paramCache.filterDrive->load();
    bp.filterDriveOs = static_cast<int>(paramCache.filterDriveOs->load());
    bp.filterAlgorithm = static_cast<int>(paramCache.filterAlgorithm->load());
    bp.filterWarpStyle = static_cast<int>(paramCache.filterWarpStyle->load());
    bp.filterOsFactor = filterOsFactor_.load(std::memory_order_relaxed);  // global, not per-preset
    bp.filterDriveGain = std::pow(10.0f, bp.filterDriveDb * (1.0f / 20.0f));
    // A filter-model change settles each transitioning voice's new filter on 10 ms
    // of its recent input, all in the block the change arrives in; a Snap recall
    // moves every sounding voice at once, so with many voices that one block could
    // overrun. The pre-roll therefore starts only in the first half of the block's
    // time; a voice past it changes without it. An offline render has no deadline.
    if (! isNonRealtime() && getSampleRate() > 0.0 && buffer.getNumSamples() > 0)
        bp.filterPreRollDeadlineTicks = blockStartTicks
            + (juce::int64) (0.5 * (double) buffer.getNumSamples() / getSampleRate()
                              * (double) juce::Time::getHighResolutionTicksPerSecond());

    // Scan
    bp.baseScan = paramCache.oscScan->load();

    // Octave shift (APVTS choice 0-4, maps to -2..+2)
    bp.octaveShift = static_cast<int>(paramCache.oscOctave->load()) - 2;

    // Noise oscillator
    bp.noiseLevel = paramCache.noiseLevel->load();
    bp.noiseType = static_cast<int>(paramCache.noiseType->load());

    bp.driftCrossfade = paramCache.driftCrossfade->load();

    // Wavetable smooth
    bp.wtSmooth = paramCache.wtSmooth->load() > 0.5f;
    bp.wtAutoScan = paramCache.wtAutoScan->load() > 0.5f;
    bp.freezeTexture = juce::jlimit(static_cast<int>(FreezeTexture::Hold),
                                    static_cast<int>(FreezeTexture::Cloud),
                                    static_cast<int>(paramCache.freezeTexture->load()));
    bp.freezeStereo = juce::jlimit(0.0f, 1.0f,
                                   paramCache.freezeStereo->load());

    // Engine mode — read directly from APVTS (0=Sampler, 1=Wavetable, 2=Granular, 3=LCO, 4=Csound)
    int engineModeRaw = static_cast<int>(paramCache.engineMode->load());
    bp.engineMode = juce::jlimit(static_cast<int>(EngineMode::Sampler),
                                 static_cast<int>(EngineMode::Csound),
                                 engineModeRaw);
    // LCO maps to the SAME Wavetable DSP path — it's a Wavetable bake with a
    // distinct preset identity, not a distinct SynthVoice engine. Csound is
    // NOT scan-driven (spec §2 item 8) — it stays out of both flags below,
    // same as Sampler.
    bp.engineIsWavetable = (bp.engineMode == EngineMode::Wavetable || bp.engineMode == EngineMode::Lco);
    bp.engineIsFreeze = (bp.engineMode == EngineMode::Freeze);
    switch (bp.engineMode)
    {
        case EngineMode::Wavetable:
        case EngineMode::Lco:
            voiceManager.setEngineMode(SynthVoice::EngineMode::Wavetable);
            break;
        case EngineMode::Freeze:
            voiceManager.setEngineMode(SynthVoice::EngineMode::Freeze);
            break;
        case EngineMode::Csound:
            voiceManager.setEngineMode(SynthVoice::EngineMode::Csound);
            break;
        case EngineMode::Sampler:
        default:
            voiceManager.setEngineMode(SynthVoice::EngineMode::Sampler);
            break;
    }

    // Master volume (dB → linear)
    float masterDb = paramCache.masterVol->load();
    float masterGain = juce::Decibels::decibelsToGain(masterDb);

    // Apply drift offsets to their respective targets
    bp.driftScanOffset   = driftLfo.getOffsetForTarget(DriftLFO::TgtWtScan);
    bp.driftFilterOffset = driftLfo.getOffsetForTarget(DriftLFO::TgtFilter);
    bp.driftPitchOffset  = driftLfo.getOffsetForTarget(DriftLFO::TgtPitch);
    // Phase-independent, for decisions a voice must make once at note start
    // rather than from wherever the drift waveform happens to sit.
    bp.driftPitchReach   = driftLfo.getReachForTarget(DriftLFO::TgtPitch);
    // Block-level drift targets (delay/reverb) applied after modDelayTime etc. are declared

    // Drift → envelope amounts (additive, clamped to 0–1)
    bp.ampAmount  = juce::jlimit(0.0f, 1.0f, bp.ampAmount  + driftLfo.getOffsetForTarget(DriftLFO::TgtEnv1Amt));
    // Drift's ENV n Amt targets are 1-based over ALL FIVE envelopes: ENV1 is the
    // amp envelope, so modEnv[i] is ENV (i+2) and its drift target is
    // TgtEnv2Amt + i.
    for (int i = 0; i < kNumModEnvs; ++i)
        bp.modEnv[i].amount = juce::jlimit(0.0f, 1.0f, bp.modEnv[i].amount
            + driftLfo.getOffsetForTarget(static_cast<DriftLFO::Target>(DriftLFO::TgtEnv2Amt + i)));

    // Give noteOn/noteOff access to the current envelope/modulation block state.
    voiceManager.setBlockParams(bp);

    // ── Sequencer / Arpeggiator (in series: Seq → Arp → synth) ─────────────
    // (seqRunning already read above for idle detection)
    float seqBpm = paramCache.seqBpm->load();
    int seqSteps = static_cast<int>(paramCache.seqSteps->load());
    int seqOctaveShift = static_cast<int>(paramCache.seqOctave->load()) - 2;
    float seqGate = paramCache.seqGate->load();
    float seqShuffle = paramCache.seqShuffle->load();
    int seqPreset = static_cast<int>(paramCache.seqPreset->load());
    // (arpModeRaw / arpEnabled already read above for idle detection)
    int arpMode = arpModeRaw > 0 ? arpModeRaw - 1 : 0; // 0=Up,1=Down,2=UpDown,3=Random
    int arpRate = static_cast<int>(paramCache.arpRate->load());
    int arpOctaves = static_cast<int>(paramCache.arpOctaves->load());

    // Internal note events for this block (sequencers + arp). Typed, never MIDI.
    // Cleared here (capacity retained — no allocation) before any source writes.
    internalNoteEvents_.clear();

    // ── R2: inject this block's replay notes ────────────────────────────────
    // They enter the same stream the sequencers write to, so the sort + merge-walk
    // below dispatch them to voiceManager exactly as if a sequencer had emitted
    // them. External-MIDI notes in the log come through here too: they lose their
    // MPE channel (VoiceEvent has none), which is the one disclosed fidelity gap.
    // Bounded by the reserved capacity — push_back must never allocate here.
    if (replayActive)
    {
        const uint64_t blockEnd = replayBlockStart + replayAdvance;
        const auto& notes = replayState_.noteEvents;
        while (replayState_.nextNoteIdx < notes.size()
               && internalNoteEvents_.size() < internalNoteEvents_.capacity())
        {
            const auto& n = notes[replayState_.nextNoteIdx];
            if (n.timestamp >= blockEnd)
                break;
            // Events already behind the playhead (a tape that starts mid-note, or a
            // block-size change) land at offset 0 rather than being dropped. The
            // tape-samples delta maps back into DEVICE samples via ÷rate (the block
            // covers `replayAdvance` tape samples across `numSamples` device samples).
            const uint64_t delta = n.timestamp > replayBlockStart ? n.timestamp - replayBlockStart : 0;

            VoiceEvent ev;
            ev.sampleOffset = juce::jlimit(0, numSamples - 1,
                static_cast<int>(static_cast<double>(delta) / static_cast<double>(replayRateNow)));
            ev.type         = n.type;
            ev.note         = n.note;
            ev.velocity     = n.velocity;
            ev.artic        = n.artic;
            ev.strandId     = n.strandId;
            ev.pan          = n.pan;
            internalNoteEvents_.push_back(ev);
            ++replayState_.nextNoteIdx;
        }

        // Arm the next logged generation once the playhead reaches it. At most one
        // is armed at a time (the message thread clears busy when it completes), so
        // a slow generation delays the following one instead of dropping it — the
        // same "one in flight" rule the live drift-regen loop follows.
        const auto& gens = replayState_.generationEvents;
        if (replayState_.nextGenIdx < gens.size()
            && ! replayGenerationBusy_.load(std::memory_order_acquire)
            && replayDueGenerationId_.load(std::memory_order_relaxed) == 0
            && gens[replayState_.nextGenIdx].timestamp < blockEnd)
        {
            replayDueGenerationId_.store(replayState_.nextGenIdx + 1, std::memory_order_release);
            ++replayState_.nextGenIdx;
        }
    }

    // Arp false→true edge: the active sequencer's currently-sounding note was
    // emitted direct-to-synth last block, and from this block on the arp will
    // swallow all seq note-offs — so flush that single note now before the
    // engines run. Manual keyboard notes stay untouched.
    if (arpEnabled && !arpWasEnabled)
    {
        const size_t flushFrom = internalNoteEvents_.size();
        if (activeSeqEngine == SeqEngine::Gen)
            generativeSequencer.allNotesOff(internalNoteEvents_);
        else if (activeSeqEngine == SeqEngine::Phrase)
        {
            // Only the part whose line it takes; the others sound on beside it.
            phraseArpPart_ = phraseParts.arpPartFor(phraseSettingsFromParams().on);
            if (phraseArpPart_ >= 0)
                phraseParts.endNotes(phraseArpPart_, internalNoteEvents_);
        }
        else
            stepSequencer.allNotesOff(internalNoteEvents_);

        // Applied to the voices HERE rather than left in the stream, and that is
        // the whole point of these four lines: the lead filter further down runs
        // in this same block and erases every lead event, note-offs included
        // ("drop lead note-ons AND note-offs"). It ate this flush. And because
        // allNotesOff has already set lastPlayedNote to -1 by then, no later
        // flush could ever re-emit it -- so the voice was never released by
        // anyone. Switch the arpeggiator on while a sequencer is inside a gated
        // step and that note droned under the arpeggio, survived releasing the
        // chord, survived stopping the transport, survived switching the arp
        // back off, and only a MIDI panic ended it. Measured on both sequencers
        // (tools/repro_arp_edge_stuck.cpp).
        //
        // Offset 0 is what allNotesOff stamps, so applying at block top is the
        // same instant the stream would have used. sourceId and channel are the
        // event's own, which is what keeps an external key of the same pitch out
        // of it. resize() only shrinks -- no allocation on the audio thread.
        //
        // FORCED, like the held-keys loop nine lines down and for its reason:
        // a step-sequencer note carries sourceId -1, so a plain note-off with
        // the damper or the sostenuto down only MARKS it sustained and leaves it
        // ringing -- which is exactly the drone this edge exists to prevent, and
        // they accumulate: pedal down, arpeggiator toggled on and off six times
        // over a running four-step line, four voices left gated open, surviving
        // the transport stop. This note is being TAKEN AWAY by the synth, not
        // lifted by a finger, which is what forceRelease means (VoiceManager.h).
        // Playing over a sequencer with the damper down is ordinary.
        endVoicesNow(flushFrom, activeSeqEngine == SeqEngine::Gen    ? NoteEventLogEntry::Source::GenerativeSequencer
                              : activeSeqEngine == SeqEngine::Phrase ? NoteEventLogEntry::Source::PhraseSequencer
                                                                     : NoteEventLogEntry::Source::StepSequencer);

        // Keys already down were sounding as ordinary voices; from this block on
        // the arp plays them instead. Release those voices or they drone under
        // the arpeggio — forced, because a plain note-off on an external key with
        // the sustain pedal down only MARKS the voice sustained and leaves it
        // ringing, which is exactly the drone this edge exists to prevent.
        for (const auto& heldKey : arpeggiator.getHeldKeys())
            voiceManager.noteOff(heldKey.note, heldKey.sourceId, /*forceRelease=*/true,
                                 heldKey.mpeChannel);
    }

    // Arp true→false edge: the mirror image. Keys still down were feeding the arp
    // and sounding nothing of their own — hand them to the voices now, with the
    // source id their eventual key-up will use, or they stay silent until released.
    // NOT on a replay start: replay also clears arpEnabled, and handing the keys
    // to the voices there would play a held chord on top of the tape for its whole
    // length — the very thing beginComputerKeyboardNote's replay gate prevents.
    //
    // Queued as internal events at offset 0, NOT called on voiceManager directly:
    // the arp still owes a note-off for its own sounding note, and the arp-off
    // branch below pushes it at offset 0 too. That note-off is INTERNAL (strandId
    // -1, channel 0) and with Octaves 1 the arp's note IS the held key, so the
    // hand-back has to survive it inside this same block. Going through the
    // stream puts both under the sort's NoteOff-before-NoteOn tiebreak, which is
    // exactly the order needed — and since 2026-08-23 the origin test in noteOff
    // holds it a second time, the handed-back key carrying its own channel while
    // the arp's note-off names channel 0. It used to be the tiebreak alone: that
    // note-off matched a voice of that pitch from ANY source. The key's
    // MPE channel rides along (VoiceEvent::mpeChannel) so an external key keeps its
    // per-note expression AND stays out of the internal channel-0 bucket that a
    // step-seq slide may hijack.
    if (!arpEnabled && arpWasEnabled && !replayActive)
    {
        for (const auto& heldKey : arpeggiator.getHeldKeys())
        {
            if (internalNoteEvents_.size() >= internalNoteEvents_.capacity())
                break;   // never allocate on the audio thread
            internalNoteEvents_.push_back({ 0, VoiceEvent::Type::NoteOn,
                                            heldKey.note, heldKey.velocity,
                                            VoiceEvent::Articulation::Normal,
                                            heldKey.sourceId, /*pan=*/0.0f,
                                            heldKey.mpeChannel });
        }
    }

    // Preset change detection
    const int prevSeqPreset = lastSeqPreset.load(std::memory_order_relaxed);
    if (seqPreset != prevSeqPreset)
    {
        stepSequencer.loadPreset(seqPreset);
        lastSeqPreset.store(seqPreset, std::memory_order_relaxed);

        // Adopt the preset's length into the seqSteps param on a genuine preset
        // application — fresh-startup default OR a runtime dropdown change — but
        // NOT on the first apply after a DAW state-restore. getStateInformation
        // persists seqPreset and seqSteps independently, so a restored session
        // can legitimately hold a hand-set step count (e.g. 24); forcing the
        // preset's natural length there would silently destroy the saved count on
        // every reload. setStateInformation sets seqStateRestored, which we
        // consume exactly once here: true → restore, skip the push (and clear the
        // flag so the *next* genuine change pushes again); false → fresh start or
        // runtime change, adopt the preset length. (The earlier prevSeqPreset>=0
        // test conflated fresh-startup with restore — both land at -1 — which was
        // harmless while every preset was 16 = the seqSteps default, but a 32-step
        // preset must push its length at startup or it'd be truncated back to 16.)
        // The push sticks because the non-GEN branch re-asserts setNumSteps(
        // seqSteps) every block and the GUI reads this param, not the sequencer;
        // we update the local copy so this block already uses it.
        if (! seqStateRestored.exchange(false, std::memory_order_relaxed))
        {
            seqSteps = stepSequencer.getNumSteps();
            if (auto* par = parameters.getParameter(PID::seqSteps))
                setParamFromAudioThread(*par, par->convertTo0to1(static_cast<float>(seqSteps)),
                                        ParamOrigin::HostAutomation);
        }
        // The GUI polls this and refreshes the grid, also when the preset was
        // applied while playback was stopped.
        stepSequencer.markPatternReplaced();
    }

    // Engine switch: PLAY is the master transport, PID::seqEngine picks the
    // engine (Step / Phrase / Gen). A change applies at once: the pattern
    // carries over where the target can hold it (Step → Gen seeds Gen,
    // Gen → Step and Phrase → Step copy into the step grid), then the
    // outgoing engine's sounding notes end and it stops. A switch a preset
    // import or state restore causes carries nothing over (SeqTransferHold):
    // the load brings its own patterns. seqEngineWanted and seqSwitchByLoad
    // are read above the idle gate.
    int seqDivision = static_cast<int>(paramCache.seqDivision->load());

    if (seqEnginePending)
    {
        const int from = activeSeqEngine;
        const int to = seqEngineWanted;
        const bool transfer = ! seqSwitchByLoad;

        if (transfer && from == SeqEngine::Step && to == SeqEngine::Gen)
        {
            // Step → Gen: seed from the step pattern
            int seqCount = stepSequencer.getNumSteps();
            int seedNotes[T5ynthStepSequencer::MAX_STEPS]{};
            bool seedEnabled[T5ynthStepSequencer::MAX_STEPS]{};
            int pulseCount = 0;
            for (int i = 0; i < seqCount; ++i)
            {
                const auto& step = stepSequencer.getStep(i);
                seedNotes[i] = step.note;
                seedEnabled[i] = step.enabled;
                if (step.enabled) pulseCount++;
            }

            generativeSequencer.setBpm(static_cast<double>(seqBpm));
            generativeSequencer.setDivision(seqDivision);
            generativeSequencer.setGate(seqGate);
            generativeSequencer.setShuffle(seqShuffle);
            generativeSequencer.setScale(
                static_cast<int>(paramCache.scaleType->load()),
                static_cast<int>(paramCache.scaleRoot->load()));
            generativeSequencer.setPrimaryTransposeSemitones(seqOctaveShift * 12);
            generativeSequencer.seedFromSteps(seedNotes, seedEnabled, seqCount);

            // Update gen params to match seeded pattern
            if (auto* par = parameters.getParameter(PID::genSteps))
                setParamFromAudioThread(*par, par->convertTo0to1(static_cast<float>(seqCount)),
                                        ParamOrigin::HostAutomation);
            if (auto* par = parameters.getParameter(PID::genPulses))
                setParamFromAudioThread(*par, par->convertTo0to1(static_cast<float>(pulseCount)),
                                        ParamOrigin::HostAutomation);
        }
        else if (transfer && from == SeqEngine::Gen && to == SeqEngine::Step)
        {
            // Gen → Step: copy the generated pattern into the step grid
            int genSteps = generativeSequencer.numStepsForGui.load(std::memory_order_relaxed);
            if (genSteps > 0)
            {
                stepSequencer.setNumSteps(genSteps);
                seqSteps = genSteps;   // the Step branch below re-asserts it this block
                if (auto* par = parameters.getParameter(PID::seqSteps))
                    setParamFromAudioThread(*par, par->convertTo0to1(static_cast<float>(genSteps)),
                                            ParamOrigin::HostAutomation);
                for (int i = 0; i < genSteps; ++i)
                {
                    int note = generativeSequencer.notePatternForGui[static_cast<size_t>(i)]
                        .load(std::memory_order_relaxed);
                    if (note > 0)
                    {
                        stepSequencer.setStepNote(i, note);
                        stepSequencer.setStepEnabled(i, true);
                    }
                    else
                    {
                        stepSequencer.setStepEnabled(i, false);
                    }
                }
                stepSequencer.markPatternReplaced();   // the GUI redraws the grid
            }
        }
        else if (transfer && from == SeqEngine::Phrase && to == SeqEngine::Step)
        {
            // Phrase → Step: the shown part's bar, as the phrase view has it,
            // goes into the step grid. Every phrase step is one step-long
            // onset; a slide holds it into the next onset, which is the step
            // grid's slide on the source step. Accents map to full velocity,
            // the rest to the step default, so From Step reads the accents
            // back (> 0.85).
            // Stopped, the view first takes what changed in this block (a
            // Dice, a load, a phrase parameter, the time signature): the
            // phrase section, which brings it up to date otherwise, does not
            // run in a block that switches away from Phrase.
            const int shown = getPhraseShownPart();
            auto& phrasePart = phraseParts.part(shown);
            if (! phrasePart.isRunning())
            {
                phrasePart.setConfig(phraseConfigFromParams(shown));
                phrasePart.setTimeSignature(hostTsNum_, hostTsDen_);
                phrasePart.updateStoppedView();
            }
            std::array<PhraseModel::StepView, PhraseModel::kMaxBarSteps> view {};
            const int n = phrasePart.readView(view);
            if (n > 0)
            {
                stepSequencer.setNumSteps(n);
                seqSteps = n;   // the Step branch below re-asserts it this block
                if (auto* par = parameters.getParameter(PID::seqSteps))
                    setParamFromAudioThread(*par, par->convertTo0to1(static_cast<float>(n)),
                                            ParamOrigin::HostAutomation);
                // Step takes the part's octave: the grid sounds where the part
                // did, its notes stay in the part's register, and From Step
                // reads them, and the octave, back as they were.
                if (auto* par = parameters.getParameter(PID::seqOctave))
                    setParamFromAudioThread(*par,
                        par->convertTo0to1(paramCache.phrPart[static_cast<size_t>(shown)].octave->load()),
                        ParamOrigin::HostAutomation);
                for (int i = 0; i < n; ++i)
                {
                    const auto& v = view[static_cast<size_t>(i)];
                    stepSequencer.setStepBindMode(i, v.slide ? T5ynthStepSequencer::BindMode::Glide
                                                             : T5ynthStepSequencer::BindMode::Off);
                    if (v.note >= 0)
                    {
                        stepSequencer.setStepNote(i, v.note);
                        stepSequencer.setStepVelocity(i, v.accent ? 1.0f
                                                                  : T5ynthStepSequencer::Step{}.velocity);
                        stepSequencer.setStepEnabled(i, true);
                    }
                    else
                    {
                        stepSequencer.setStepEnabled(i, false);
                    }
                }
                stepSequencer.markPatternReplaced();   // the GUI redraws the grid
            }
        }

        // The outgoing engine's sounding notes end here — no voice hangs
        // across the swap.
        if (from == SeqEngine::Step)
        {
            const size_t stepOffs = internalNoteEvents_.size();
            stepSequencer.allNotesOff(internalNoteEvents_);
            // With the arpeggiator on, the step line's note sounds nowhere: the
            // arp has it. Its note-off would reach the arp's own voice, which
            // plays under the same source id.
            if (arpEnabled)
                internalNoteEvents_.resize(stepOffs);   // only shrinks: no allocation
            stopSequencerOneShots();
            stepSequencer.stop();
        }
        else if (from == SeqEngine::Phrase)
        {
            phraseParts.stop(internalNoteEvents_);
            phraseArpPart_ = -1;
        }
        else
        {
            generativeSequencer.allNotesOff(internalNoteEvents_);
            generativeSequencer.stop();
        }

        if (to == SeqEngine::Gen)
        {
            // Gen re-reads its steps / pulses / rotation / mutation params.
            lastGenSteps = lastGenPulses = lastGenRotation = -1;
            lastGenMutation = -1.0f;
        }
        activeSeqEngine = to;
    }

    // Phrase + Keys: the played notes set the phrase chord and leave the
    // buffer here, before the engine reads the chord and before the arp and
    // the voices see any note.
    routePhraseKeys(midiMessages, replayActive);

    // Phrase tempo: the host's while it drives the bar position (the phrase
    // follows its PPQ), otherwise Seq BPM like Step and Gen.
    const bool phraseHostSync = hostPlayingNow.load(std::memory_order_relaxed) && hostPpqValid_;
    const float hostBpmNow = hostBpmLastSeen.load(std::memory_order_relaxed);
    const float phraseBpm = phraseHostSync && hostBpmNow > 0.0f ? hostBpmNow : seqBpm;
    // The tempo the arpeggiator runs at: the active engine's.
    const float engineBpm = activeSeqEngine == SeqEngine::Phrase ? phraseBpm : seqBpm;

    // Configure + run the active engine
    if (activeSeqEngine == SeqEngine::Gen)
    {
        generativeSequencer.setBpm(static_cast<double>(seqBpm));
        generativeSequencer.setDivision(seqDivision);
        generativeSequencer.setGate(seqGate);
        generativeSequencer.setShuffle(seqShuffle);
        generativeSequencer.setPrimaryTransposeSemitones(seqOctaveShift * 12);

        // Fix flags
        bool fxS = paramCache.genFixSteps->load() > 0.5f;
        bool fxP = paramCache.genFixPulses->load() > 0.5f;
        bool fxR = paramCache.genFixRotation->load() > 0.5f;
        bool fxM = paramCache.genFixMutation->load() > 0.5f;
        generativeSequencer.setFixSteps(fxS);
        generativeSequencer.setFixPulses(fxP);
        generativeSequencer.setFixRotation(fxR);
        generativeSequencer.setFixMutation(fxM);

        // Steps/Pulses/Rotation: if FIXED, overwrite every block.
        // If UNFIXED, only overwrite when user changes the slider.
        {
            int gs = static_cast<int>(paramCache.genSteps->load());
            int gp = static_cast<int>(paramCache.genPulses->load());
            int gr = static_cast<int>(paramCache.genRotation->load());

            if (fxS || gs != lastGenSteps)    { generativeSequencer.setSteps(gs);    lastGenSteps = gs; }
            if (fxP || gp != lastGenPulses)   { generativeSequencer.setPulses(gp);   lastGenPulses = gp; }
            if (fxR || gr != lastGenRotation) { generativeSequencer.setRotation(gr); lastGenRotation = gr; }
        }

        // Mutation: always update base; only overwrite effective rate if fixed or user changed slider
        {
            float gm = paramCache.genMutation->load();
            generativeSequencer.setBaseMutation(gm);
            if (fxM || gm != lastGenMutation) { generativeSequencer.setMutation(gm); lastGenMutation = gm; }
        }

        generativeSequencer.setRange(static_cast<int>(paramCache.genRange->load()) + 1);
        generativeSequencer.setScale(
            static_cast<int>(paramCache.scaleType->load()),
            static_cast<int>(paramCache.scaleRoot->load()));

        // ── Shared pitch-field setters ──
        generativeSequencer.setFieldMode(static_cast<int>(
            paramCache.genFieldMode->load()));
        generativeSequencer.setFieldChangeRate(static_cast<int>(
            paramCache.genFieldRate->load()));
        // Field Center PC follows Scale Root — they are conceptually the
        // same anchor, and a separate "second tonic" dropdown was confusing.
        const int scaleRootForField = static_cast<int>(
            paramCache.scaleRoot->load());
        generativeSequencer.setFieldCenterPc(scaleRootForField);

        // Field Pivot interval is derived from Scale Type — its musical
        // character chooses one of three universal pivots: P5 for major
        // flavours, m3 for minor flavours, Tri for symmetric / sharp-fourth
        // scales. Pivot mode then transposes the pc-set by this interval.
        {
            const int scaleTypeForField = static_cast<int>(
                paramCache.scaleType->load());
            int pivotSemitones = 7;  // P5 default
            switch (scaleTypeForField)
            {
                case ScaleType::WhlT: case ScaleType::Locr:
                case ScaleType::HunM: case ScaleType::Lyd:
                case ScaleType::Hjz:
                    pivotSemitones = 6; break;   // Tri
                case ScaleType::Min:  case ScaleType::Dor:  case ScaleType::Phry:
                case ScaleType::Harm: case ScaleType::MelM: case ScaleType::MinP:
                case ScaleType::Blu:  case ScaleType::Hira: case ScaleType::InSn:
                case ScaleType::Iwat: case ScaleType::Kumo: case ScaleType::Ryuk:
                case ScaleType::DblH: case ScaleType::Todi: case ScaleType::Purv:
                case ScaleType::Pers: case ScaleType::NeaM:
                    pivotSemitones = 3; break;   // m3
                default:
                    pivotSemitones = 7; break;   // P5
            }
            generativeSequencer.setFieldPivotInterval(pivotSemitones);
        }

        // ── Inter-strand coordination ──
        generativeSequencer.setCoordinationMode(static_cast<int>(
            paramCache.genCoordinationMode->load()));
        generativeSequencer.setCoordinationCap(static_cast<int>(
            paramCache.genCoordinationCap->load()));

        // ── Per-strand setters (0..4) ──
        {
            struct StrandPIDs {
                const char* enable;
                const char* role;
                const char* octave;
                const char* divMult;
                const char* dominance;
                const char* steps;
                const char* pulses;
                const char* rotation;
                const char* mutation;
                const char* fixSteps;
                const char* fixPulses;
                const char* fixRotation;
                const char* fixMutation;
            };
            static const StrandPIDs kStrands[5] = {
                { nullptr,         PID::genRole,  PID::genOctave,  PID::genDivMult,  PID::genDominance,
                  PID::genSteps,   PID::genPulses, PID::genRotation, PID::genMutation,
                  PID::genFixSteps, PID::genFixPulses, PID::genFixRotation, PID::genFixMutation },
                { PID::gen2Enable, PID::gen2Role, PID::gen2Octave, PID::gen2DivMult, PID::gen2Dominance,
                  PID::gen2Steps,  PID::gen2Pulses, PID::gen2Rotation, PID::gen2Mutation,
                  PID::gen2FixSteps, PID::gen2FixPulses, PID::gen2FixRotation, PID::gen2FixMutation },
                { PID::gen3Enable, PID::gen3Role, PID::gen3Octave, PID::gen3DivMult, PID::gen3Dominance,
                  PID::gen3Steps,  PID::gen3Pulses, PID::gen3Rotation, PID::gen3Mutation,
                  PID::gen3FixSteps, PID::gen3FixPulses, PID::gen3FixRotation, PID::gen3FixMutation },
                { PID::gen4Enable, PID::gen4Role, PID::gen4Octave, PID::gen4DivMult, PID::gen4Dominance,
                  PID::gen4Steps,  PID::gen4Pulses, PID::gen4Rotation, PID::gen4Mutation,
                  PID::gen4FixSteps, PID::gen4FixPulses, PID::gen4FixRotation, PID::gen4FixMutation },
                { PID::gen5Enable, PID::gen5Role, PID::gen5Octave, PID::gen5DivMult, PID::gen5Dominance,
                  PID::gen5Steps,  PID::gen5Pulses, PID::gen5Rotation, PID::gen5Mutation,
                  PID::gen5FixSteps, PID::gen5FixPulses, PID::gen5FixRotation, PID::gen5FixMutation }
            };

            for (int i = 0; i < 5; ++i)
            {
                const auto& ids = kStrands[i];

                if (ids.enable != nullptr)
                {
                    const bool en = paramHandoff_.load(ids.enable) > 0.5f;
                    generativeSequencer.setStrandEnabled(i, en);
                }

                generativeSequencer.setStrandRole(i, static_cast<int>(
                    paramHandoff_.load(ids.role)));

                if (i == 0)
                {
                    // Strand 0 is the legacy mono-gen voice: preserve its
                    // original melody/rhythm and let only Seq Octave transpose it.
                    generativeSequencer.setStrandOctave(i, 0);
                    generativeSequencer.setStrandDivMult(i, 1.0f);
                    generativeSequencer.setStrandDominance(i, 0.0f);
                    continue;
                }

                generativeSequencer.setStrandOctave(i, static_cast<int>(
                    paramHandoff_.load(ids.octave)));
                {
                    int dIdx = juce::jlimit(0, StrandDivMult::kCount - 1, static_cast<int>(
                        paramHandoff_.load(ids.divMult)));
                    generativeSequencer.setStrandDivMult(i, StrandDivMult::kFactor[dIdx]);
                }
                generativeSequencer.setStrandDominance(i, static_cast<float>(
                    paramHandoff_.load(ids.dominance)));

                const bool sFix = paramHandoff_.load(ids.fixSteps) > 0.5f;
                const bool pFix = paramHandoff_.load(ids.fixPulses) > 0.5f;
                const bool rFix = paramHandoff_.load(ids.fixRotation) > 0.5f;
                const bool mFix = paramHandoff_.load(ids.fixMutation) > 0.5f;
                generativeSequencer.setStrandFixSteps   (i, sFix);
                generativeSequencer.setStrandFixPulses  (i, pFix);
                generativeSequencer.setStrandFixRotation(i, rFix);
                generativeSequencer.setStrandFixMutation(i, mFix);

                const int gs = static_cast<int>(paramHandoff_.load(ids.steps));
                const int gp = static_cast<int>(paramHandoff_.load(ids.pulses));
                const int gr = static_cast<int>(paramHandoff_.load(ids.rotation));
                generativeSequencer.setStrandSteps   (i, gs);
                generativeSequencer.setStrandPulses  (i, gp);
                generativeSequencer.setStrandRotation(i, gr);

                const float gm = paramHandoff_.load(ids.mutation);
                generativeSequencer.setStrandBaseMutation(i, gm);
                generativeSequencer.setStrandMutation    (i, gm);
            }
        }

        if (seqRunning)
            generativeSequencer.start();
        else
            generativeSequencer.stop();
        const size_t eventLogGenSeqBefore_ = internalNoteEvents_.size();
        generativeSequencer.processBlock(buffer, internalNoteEvents_);
        scaleLineVelocities(eventLogGenSeqBefore_);
        if (eventLogRecordingActive())
            logInternalNoteEventsFrom(eventLogGenSeqBefore_, NoteEventLogEntry::Source::GenerativeSequencer,
                                     seqRunning && arpEnabled);

        // Write effective (post-drift) values back to APVTS so sliders move
        {
            int effS = generativeSequencer.effectiveStepsForGui.load(std::memory_order_relaxed);
            int effP = generativeSequencer.effectivePulsesForGui.load(std::memory_order_relaxed);
            float effM = generativeSequencer.effectiveMutationForGui.load(std::memory_order_relaxed);

            if (!fxS && effS != lastGenSteps)
            {
                if (auto* par = parameters.getParameter(PID::genSteps))
                    setParamFromAudioThread(*par, par->convertTo0to1(static_cast<float>(effS)),
                                            ParamOrigin::HostAutomation);
                lastGenSteps = effS;
            }
            if (!fxP && effP != lastGenPulses)
            {
                if (auto* par = parameters.getParameter(PID::genPulses))
                    setParamFromAudioThread(*par, par->convertTo0to1(static_cast<float>(effP)),
                                            ParamOrigin::HostAutomation);
                lastGenPulses = effP;
            }
            if (!fxM && effM != lastGenMutation)
            {
                if (auto* par = parameters.getParameter(PID::genMutation))
                    setParamFromAudioThread(*par, par->convertTo0to1(effM), ParamOrigin::HostAutomation);
                lastGenMutation = effM;
            }
        }
    }
    else if (activeSeqEngine == SeqEngine::Phrase)
    {
        const auto phraseSettings = phraseSettingsFromParams();
        for (size_t i = 0; i < phraseSettings.on.size(); ++i)
            if (phraseSettings.on[i])
                phrasePartUsed_[i].store(true, std::memory_order_relaxed);

        // The part the arpeggiator takes its line from. When that one is
        // switched off it moves on to another, whose sounding notes end here
        // like the lead's at the arp's own edge above: from this block on the
        // lead filter below drops their note-offs. The line it had is over,
        // so the arpeggio waits for the new one's first note.
        const int arpPart = arpEnabled ? phraseParts.arpPartFor(phraseSettings.on) : -1;
        if (arpPart != phraseArpPart_)
        {
            if (arpPart >= 0)
            {
                const size_t flushFrom = internalNoteEvents_.size();
                phraseParts.endNotes(arpPart, internalNoteEvents_);
                endVoicesNow(flushFrom, NoteEventLogEntry::Source::PhraseSequencer);
            }
            if (phraseArpPart_ >= 0)
                arpeggiator.clearSeqLead();
            phraseArpPart_ = arpPart;
        }

        const size_t eventLogPhraseSeqBefore_ = internalNoteEvents_.size();
        phraseParts.processBlock(seqRunning, phraseSettings, hostTsNum_, hostTsDen_,
                                 numSamples, static_cast<double>(phraseBpm),
                                 phraseHostSync, hostPpq_, internalNoteEvents_);
        scaleLineVelocities(eventLogPhraseSeqBefore_);
        if (eventLogRecordingActive())
            logInternalNoteEventsFrom(eventLogPhraseSeqBefore_, NoteEventLogEntry::Source::PhraseSequencer,
                                     seqRunning && arpEnabled);
    }
    else
    {
        stepSequencer.setBpm(static_cast<double>(seqBpm));
        stepSequencer.setNumSteps(seqSteps);
        stepSequencer.setDivision(seqDivision);
        stepSequencer.setShuffle(seqShuffle);
        stepSequencer.setAllGates(seqGate);
        int seqOctaveIdx = static_cast<int>(paramCache.seqOctave->load());
        stepSequencer.setOctaveShiftSemitones((seqOctaveIdx - 2) * 12);

        if (seqRunning)
            stepSequencer.start();
        else
            stepSequencer.stop();
        const size_t eventLogStepSeqBefore_ = internalNoteEvents_.size();
        stepSequencer.processBlock(buffer, internalNoteEvents_);
        if (eventLogRecordingActive())
            logInternalNoteEventsFrom(eventLogStepSeqBefore_, NoteEventLogEntry::Source::StepSequencer,
                                     seqRunning && arpEnabled);
    }

    // Consume the bar-start flags (sequencer display + sync-arm release). Both
    // are taken every block, so neither holds a stale bar across an engine
    // switch; only the engine that runs sets its flag.
    const bool stepBarStart   = stepSequencer.barStartFlag.exchange(false);
    const bool phraseBarStart = phraseParts.takeBarStart();
    if (stepBarStart || phraseBarStart)
    {
        barBoundaryFlag.store(true, std::memory_order_relaxed);

        // Release any sync-armed Drift/LFO on the downbeat: they have been held
        // silent at phase 0 since the Off→Sync switch, so from here their cycle
        // runs locked to the "1". (Released here, right after the step or
        // phrase engine sets barStartFlag for the bar it just crossed.)
        LFO* const lfoPtr[3] = { &lfo1, &lfo2, &lfo3 };
        for (int i = 0; i < 3; ++i)
        {
            if (lfoSyncArmed[i])   { lfoSyncArmed[i]   = false; lfoPtr[i]->setArmed(false); }
            if (driftSyncArmed[i]) { driftSyncArmed[i] = false; driftLfo.setLfoArmed(i, false); }
        }
    }

    // (driftRegenBpm is now stored in updateDriftState() with the resolved
    // sync BPM — no duplicate write needed here.)

    // Every block that reaches the sample-accurate walk passes here first, and
    // the walk is where a reading is judged against the ledger. Clearing the
    // buffered-press marks here therefore scopes them to exactly one block --
    // see VoiceManager::noteKeyDownBuffered.
    voiceManager.beginBlockKeyEvents();

    // Stage 2: Arpeggiator. The source is what is HELD: computer-keyboard keys
    // (registered in beginComputerKeyboardNote — they never enter the MIDI buffer)
    // and external MIDI keys (consumed here). A running sequencer's lead note is
    // only a stand-in for "nothing is held"; the moment the transport stops that
    // stand-in is dropped, so a stopped sequencer leaves the arp without a source
    // and it falls silent instead of cycling the last step forever.
    if (arpEnabled)
    {
        arpeggiator.setBpm(static_cast<double>(engineBpm));
        arpeggiator.setRate(arpRate);
        arpeggiator.setOctaveRange(arpOctaves);
        arpeggiator.setShuffle(seqShuffle);
        arpeggiator.setGate(seqGate);
        arpeggiator.setMode(static_cast<T5ynthArpeggiator::Mode>(arpMode));

        // External keys feed the arp whether or not the sequencer runs: the arp's
        // notes sound, the raw key does not. Pitch-bend/CC stay in the buffer so
        // they still reach the voices. arpFilteredMidi_ is a MEMBER that keeps its
        // storage across blocks (clear() is clearQuick()), and the survivors are
        // copied back into midiMessages rather than swapped in — a swap would hand
        // our high-water storage to the host and leave us with whatever it had.
        arpFilteredMidi_.clear();
        for (const auto metadata : midiMessages)
        {
            auto msg = metadata.getMessage();
            const int ch = msg.getChannel();
            if (msg.isNoteOn())
            {
                // With the arp ON the note events are filtered out of the
                // stream and never reach the walk, so this is the only place
                // the key ledger can be kept -- noteOff cannot do it either,
                // because an arp step note-off carries sourceId -1 exactly
                // like a key-up. It is therefore buffer-granular here, which
                // costs nothing that matters: the arp plays at its own step
                // times, not at the offsets these events carry.
                // Buffered, not deferred: the key event lands here in stream
                // order with the key-UP below, and what waits is only the GATE
                // for readings of this pitch, which stays shut for the rest of
                // the block. Deferring the event itself split a pair that has
                // to stay ordered, and moved the first-finger reset behind the
                // arp step it was for.
                voiceManager.noteKeyDownBuffered(msg.getNoteNumber(), ch);
                arpeggiator.noteOn(msg.getNoteNumber(), msg.getFloatVelocity(),
                                   /*sourceId=*/-1, ch);
                if (stepRecordArmed.load(std::memory_order_relaxed))
                    pushStepRecordCandidate(msg.getNoteNumber(), msg.getFloatVelocity());
            }
            else if (msg.isNoteOff())
            {
                arpeggiator.noteOff(msg.getNoteNumber(), ch);
                // The finger leaving is the ONLY thing that ends this note's
                // pressure reading while the arp is on. The arp drops a lifted
                // key from the pattern and never plays it again, so no note-off
                // for that pitch is ever emitted, and nothing downstream would
                // ask a second time.
                voiceManager.noteKeyUp(msg.getNoteNumber(), ch);
            }
            else
            {
                arpFilteredMidi_.addEvent(msg, metadata.samplePosition);
            }
        }
        midiMessages.clear();
        midiMessages.addEvents(arpFilteredMidi_, 0, -1, 0);

        if (seqRunning)
        {
            // The running sequencer offers its lead note. Lead = the step
            // sequencer's line, the main line of the phrase part the arp has,
            // or gen-seq strand 0 (arpLeadStrand); the other strands keep
            // sounding alongside the arp. Pull every lead
            // event out of the internal stream — held keys outrank the lead, but
            // either way it must not sound raw underneath the arp. The lead note
            // is the block's latest lead onset; a phrase Stab puts a whole chord
            // on one tick, and of that the lowest note leads.
            int leadNote = -1;
            int leadOffset = -1;
            float leadVel = 0.0f;
            const int leadStrand = arpLeadStrand();
            internalNoteEvents_.erase(
                std::remove_if(internalNoteEvents_.begin(), internalNoteEvents_.end(),
                    [&](const VoiceEvent& e)
                    {
                        if (e.strandId != leadStrand) return false;
                        if (e.type == VoiceEvent::Type::NoteOn
                            && (e.sampleOffset > leadOffset
                                || (e.sampleOffset == leadOffset && e.note < leadNote)))
                            { leadNote = e.note; leadVel = e.velocity; leadOffset = e.sampleOffset; }
                        return true;  // drop lead note-ons AND note-offs
                    }),
                internalNoteEvents_.end());
            // Of a strand or part turned down to velocity 0 the arpeggio is
            // silent, but keeps its place in the bar for when it comes back.
            if (leadNote >= 0)
                arpeggiator.setSeqLead(leadNote, leadVel, leadStrand >= 0 && leadVel <= 0.0f);
        }
        else
        {
            // Transport stopped → the stand-in goes away. Without this the arp
            // kept cycling the sequencer's last note for as long as it was on.
            arpeggiator.clearSeqLead();
        }
        const size_t eventLogArpBefore_ = internalNoteEvents_.size();
        arpeggiator.processBlock(buffer, internalNoteEvents_);
        if (eventLogRecordingActive())
            logInternalNoteEventsFrom(eventLogArpBefore_, NoteEventLogEntry::Source::Arpeggiator);
    }
    else
    {
        // Arp off: flush the arp's own sounding note (if any) and drop the
        // sequencer lead + timing — but KEEP tracking which keys are down, so
        // switching the arp on mid-hold picks them straight up. External notes
        // pass through to the voices untouched; we only observe them.
        const size_t eventLogArpOffBefore_ = internalNoteEvents_.size();
        arpeggiator.allNotesOff(internalNoteEvents_);
        if (eventLogRecordingActive())
            logInternalNoteEventsFrom(eventLogArpOffBefore_, NoteEventLogEntry::Source::Arpeggiator);
        arpeggiator.suspend();

        // Replay clears midiMessages before this point, so no external note-OFF can
        // reach the arp for the length of the tape. A key released mid-replay would
        // stay "held" forever: the arp would arpeggiate a key that is not down, and
        // arpHoldingKeys would pin the block permanently awake. Hold nothing during
        // replay — the transport owns the notes, exactly as in beginComputerKeyboardNote.
        if (replayActive)
        {
            arpeggiator.allKeysUp();
            voiceManager.allKeysReleased();
        }
        else
        {
            for (const auto metadata : midiMessages)
            {
                const auto msg = metadata.getMessage();
                const int ch = msg.getChannel();
                // No key ledger here. This loop runs over the WHOLE buffer
                // before a sample of it is walked, and the ledger decides what
                // an aftertouch message may write -- so keeping it here answers
                // with the state at the END of the buffer for messages that
                // arrive in the middle of it. Wrong in both directions: a key
                // already up accepts (the release-buffer case), and a key not
                // yet down accepts into a reading the press is about to be
                // seeded from. With the arp off the note events reach the
                // sample-accurate walk below, so the walk keeps the ledger and
                // every message is judged against the state at its own instant.
                if (msg.isNoteOn())
                    arpeggiator.noteOn(msg.getNoteNumber(), msg.getFloatVelocity(),
                                       /*sourceId=*/-1, ch);
                else if (msg.isNoteOff())
                    arpeggiator.noteOff(msg.getNoteNumber(), ch);
            }
        }
    }

    // The sequencers schedule per-strand and the arp appends after them, so the
    // internal stream is not globally time-ordered. Sort by sample offset so the
    // merge-walk below stays sample-accurate. std::sort is in-place (introsort) —
    // unlike std::stable_sort it never requests a heap temp buffer, so it is
    // audio-thread-safe. The secondary key (NoteOff before NoteOn at an equal
    // offset) replaces what stability was buying us: a note-off must free its
    // voice before a same-tick note-on can retrigger/steal it. All sequencer/arp
    // emissions are off-then-on at a shared tick, so this matches emit intent.
    std::sort(internalNoteEvents_.begin(), internalNoteEvents_.end(),
              [](const VoiceEvent& a, const VoiceEvent& b)
              {
                  if (a.sampleOffset != b.sampleOffset)
                      return a.sampleOffset < b.sampleOffset;
                  return a.type == VoiceEvent::Type::NoteOff
                      && b.type == VoiceEvent::Type::NoteOn;
              });

    arpWasEnabled = arpEnabled;

    // (barStartFlag consumed + forwarded to barBoundaryFlag above)

    // ── Sample-accurate MIDI + Voice rendering ──────────────────────────────
    const bool lfo1TrigMode = bp.lfo1TrigMode;
    const bool lfo2TrigMode = bp.lfo2TrigMode;
    const bool lfo3TrigMode = bp.lfo3TrigMode;

    // Re-check: seq/arp may have generated notes
    if (voiceManager.hasActiveVoices() || hasActiveSequencerOneShots() || !midiMessages.isEmpty())
        silentBlockCount = 0;

    bool skipSynthesis = (silentBlockCount > 0 && !voiceManager.hasActiveVoices()
                          && midiMessages.isEmpty());

    // Modulation values (zero when skipping synthesis)
    float modDelayTime = 0.0f, modDelayFb = 0.0f, modDelayMix = 0.0f, modReverbMix = 0.0f;

    // Drift → block-level FX targets (runs even during tail for smooth drift)
    modDelayTime += driftLfo.getOffsetForTarget(DriftLFO::TgtDelayTime);
    modDelayFb   += driftLfo.getOffsetForTarget(DriftLFO::TgtDelayFb);
    modDelayMix  += driftLfo.getOffsetForTarget(DriftLFO::TgtDelayMix);
    modReverbMix += driftLfo.getOffsetForTarget(DriftLFO::TgtReverbMix);
    // modReverbMix with every envelope at 0, the mix the reverb crossfade's
    // seed takes (see crossfadeReverbInto).
    float modReverbMixNoEnv = modReverbMix;
    VoiceManager::VoiceOutput voiceOut;

    if (!skipSynthesis)
    {
        // ── Audio generation via VoiceManager + global LFOs ─────────────────────
        float baseLfo1Rate = bp.lfo1Rate;
        float baseLfo2Rate = bp.lfo2Rate;
        float baseLfo3Rate = bp.lfo3Rate;
        float baseLfo1Depth = bp.lfo1Depth;
        float baseLfo2Depth = bp.lfo2Depth;
        float baseLfo3Depth = bp.lfo3Depth;

        // Re-prepare runs on samplerReprepareThread; the audio thread keeps
        // using the last published snapshot and only distributes it. This is the
        // ONE pass where held sampler voices crossfade onto the new snapshot —
        // on the audio thread, matching morphToBufferFrom's own audio-thread-only
        // contract (see its doc comment in SamplePlayer.h). The crossfade runs
        // over the Drift Crossfade time (Regen XFade); the generation guard makes
        // this a no-op once a held voice is current.
        // ...or a voice is following a per-note cache position, which can hold
        // audio the instrument-wide master does not: a preset restores the cache
        // without loading any of it into the master.
        if (masterSampler.hasAudio() || voiceManager.hasVoiceEngineMasters())
            voiceManager.distributeSamplerBuffer(masterSampler,
                                                 paramCache.driftCrossfade->load(),
                                                 /*allowMorph=*/true,
                                                 /*onAudioThread=*/true);
        if (masterFreeze.hasAudio() || voiceManager.hasVoiceEngineMasters())
            // Audio-thread per-block redistribution → allowMorph MUST be false
            // (morphToBufferFrom may free a retired snapshot off-thread). The
            // generation guard makes this a no-op when the buffer is unchanged.
            voiceManager.distributeFreezeBuffer(masterFreeze, 0.0f, false,
                                                /*onAudioThread=*/true);
        if (masterOsc.hasFrames() || voiceManager.hasVoiceEngineMasters())
        {
            // With a DCO/LCO-baked table the traversal was set once by
            // loadDcoWavetable (full-range motion loop) — re-deriving it from
            // the last neural sample's regions every block would clobber it.
            if (!dcoTableActive_.load(std::memory_order_relaxed)
                && generatedAudioFull.getNumSamples() > 0)
                syncWavetableTraversal(generatedSampleRate, generatedAudioFull.getNumSamples());
            else if (dcoTableActive_.load(std::memory_order_relaxed))
            {
                // A DCO/LCO table scans through the SAME standard AutoScan transport
                // as neural mode now (the oscillator owns no private motion), but does
                // not run through the full syncWavetableTraversal — that re-derives
                // extract brackets and rate from the neural buffer, which do not apply
                // to a DCO table. Mirror only the two live-adjustable controls every
                // block: the One-shot/Loop/Ping-pong buttons and the AutoScan toggle.
                // LoopMode enum order matches BlockParams LoopMode (OneShot=0, Loop=1,
                // PingPong=2). Rate is the recipe's motion tempo, set once at load.
                const auto dcoLoopMode = static_cast<WavetableOscillator::LoopMode>(
                    juce::jlimit(0, 2, static_cast<int>(paramCache.loopMode->load())));
                const bool dcoAutoScanOn = paramCache.wtAutoScan->load() > 0.5f;
                masterOsc.setAutoScanLoopMode(dcoLoopMode);
                masterOsc.setAutoScan(dcoAutoScanOn);
            }
            masterOsc.setMorphTimeMs(paramCache.driftCrossfade->load());
            voiceManager.distributeWavetableFrames(masterOsc);
        }

        // Pre-compute global LFO values for the block (needed by VoiceManager)
        float* lfo1Buf = lfo1Buffer.data();
        float* lfo2Buf = lfo2Buffer.data();
        float* lfo3Buf = lfo3Buffer.data();
        for (int i = 0; i < numSamples; ++i)
        {
            float l1 = lfo1.processSample();
            float l2 = lfo2.processSample();
            float l3 = lfo3.processSample();

            lfo1Buf[i] = l1;
            lfo2Buf[i] = l2;
            lfo3Buf[i] = l3;
        }

        // Csound engine pump (Phase-1 spec §3/D2/D9, extended Phase-2 S1/S4/S5):
        // decided ONCE per block — reused by every per-segment write below and
        // the end-of-block carry update, so the isReady() atomic load happens
        // once, not per segment. False whenever the engine mode isn't Csound or
        // the (possibly still background-compiling) ACTIVE engine isn't ready
        // yet — the entire bridge is then completely inert, a single bool
        // short-circuit, satisfying the audioIdle/performance gate's "zero new
        // per-block cost in every other mode" requirement.
        //
        // csoundActiveIdxNow is a LOCAL, mutable copy of csoundActiveIdx_: it
        // only ever changes (to the other slot) at the exact sample where a
        // running fade completes, later in this same function — so the rest of
        // the block's rendering always indexes the CORRECT engine even across
        // a mid-block flip (a fade completing partway through a MIDI-event-
        // bounded sub-range never leaves later sub-ranges reading the OLD
        // engine).
        int csoundActiveIdxNow = csoundActiveIdx_.load(std::memory_order_acquire);
        const bool csoundActive = (bp.engineMode == EngineMode::Csound)
                                && csoundEngines_[csoundActiveIdxNow].isReady();

        // Consume a compiled+primed swap (S4/S5) at the block's startBlock
        // site: arm the fade (fadePos=0, fadeLen=driftCrossfade in samples,
        // read ONCE here — a knob move mid-crossfade never retimes an
        // in-progress fade, exactly like the other engines' own morph calls
        // capture morphMs once at crossfade-start). Only when Csound is
        // actually the live engine mode; a swap requested while some OTHER
        // mode is selected stays queued untouched (picked up whenever the
        // user switches back to Csound — the entire bridge is inert until then).
        if (csoundActive && csoundSwapPending_.exchange(false, std::memory_order_acq_rel))
        {
            csoundFadePos_ = 0;
            // A swap asked with adoptWithoutFade (#36) — Stop's give-back while
            // another engine played — is taken over a single sample, but only if
            // Csound did not render in the last block: then this is the switch
            // back to the LRO and the outgoing engine, which holds the tape's
            // instrument, never sounded. Once it has (the switch came before the
            // compile landed), a held note gets the Regen-XFade crossfade.
            const bool noFade = csoundSwapNoFade_.exchange(false, std::memory_order_acq_rel)
                             && ! csoundSoundedLastBlock_;
            csoundFadeLen_ = noFade ? 1
                : juce::jmax(1, juce::roundToInt(bp.driftCrossfade * 0.001f * (float) getSampleRate()));
            csoundSwapFading_.store(true, std::memory_order_release);
        }
        csoundSoundedLastBlock_ = csoundActive;

        bool csoundFadingNow = csoundActive && csoundSwapFading_.load(std::memory_order_acquire);
        const int csoundOtherIdx = 1 - csoundActiveIdxNow;   // only meaningful while csoundFadingNow

        // startBlock() resets an engine's write position for this host block and
        // replays any ksmps carry from the previous one (CsoundEngine's own
        // bookkeeping) — placed next to the LFO fill above since neither
        // depends on the sample-accurate MIDI split below. Both engines are
        // pumped only while actually fading; a session that never swaps never
        // touches the second engine at all (byte-identical to Phase 1).
        if (csoundActive)
        {
            // The authored instrument's own knobs — the library parameters its
            // body kept (LroControls.h). Once per block, not per voice: they
            // describe the INSTRUMENT, so every voice reads the same twelve
            // channels. Written to BOTH engines while a swap
            // fades — the outgoing one is still sounding, and a knob that
            // stopped answering for the length of a crossfade would read as the
            // control breaking.
            const float lroKnobs[CsoundEngine::kNumGlobalControls] = {
                paramCache.lroP1a->load(), paramCache.lroP1b->load(),
                paramCache.lroP1c->load(), paramCache.lroP1d->load(),
                paramCache.lroP2a->load(), paramCache.lroP2b->load(),
                paramCache.lroP2c->load(), paramCache.lroP2d->load(),
                paramCache.lroP3a->load(), paramCache.lroP3b->load(),
                paramCache.lroP3c->load(), paramCache.lroP3d->load(),
                paramCache.lroLvl1->load(), paramCache.lroLvl2->load(),
                paramCache.lroLvl3->load() };

            csoundEngines_[csoundActiveIdxNow].setGlobalControls(lroKnobs);
            csoundEngines_[csoundActiveIdxNow].startBlock(numSamples);
            if (csoundFadingNow)
            {
                csoundEngines_[csoundOtherIdx].setGlobalControls(lroKnobs);
                csoundEngines_[csoundOtherIdx].startBlock(numSamples);
            }
        }

        // LFO → normalized amount targets (additive, clamped to 0–1). Drift
        // Amt is NOT handled here — driftLfo's depth is already consumed by
        // the time this runs (see updateDriftState), so it's modulated there
        // instead, before its own tick()/getOffsetForTarget calls.
        {
            // lfo?Buf holds the raw unit-amplitude LFO (the oscillators run at
            // setDepth(1.0)); the per-voice path multiplies by the LFO Amount
            // (bp.lfo?Depth) before use, so this block-rate Env-Amt path must
            // apply the same Amount too — otherwise the Amt control is
            // bypassed here and these targets always see full depth (100%).
            float l1End = (numSamples > 0 ? lfo1Buf[numSamples - 1] : 0.0f) * baseLfo1Depth;
            float l2End = (numSamples > 0 ? lfo2Buf[numSamples - 1] : 0.0f) * baseLfo2Depth;
            float l3End = (numSamples > 0 ? lfo3Buf[numSamples - 1] : 0.0f) * baseLfo3Depth;
            const int   lfoTgt[3] = { bp.lfo1Target, bp.lfo2Target, bp.lfo3Target };
            const float lfoEnd[3] = { l1End, l2End, l3End };
            for (int l = 0; l < 3; ++l)
            {
                if (lfoTgt[l] == LfoTarget::Env1Amt)
                    bp.ampAmount = applyNormalizedOffset(bp.ampAmount, lfoEnd[l]);
                for (int i = 0; i < kNumModEnvs; ++i)
                    if (lfoTgt[l] == LfoTarget::modEnvAmt(i))
                        bp.modEnv[i].amount = applyNormalizedOffset(bp.modEnv[i].amount, lfoEnd[l]);
            }
        }

        // Scan → P1 modulation offset (Sampler mode only: retrigger uses it).
        // Granular reads Scan directly inside the voice as its held position.
        if (bp.engineMode == EngineMode::Sampler)
        {
            float p1Mod = bp.driftScanOffset;
            float l1 = numSamples > 0 ? lfo1Buf[numSamples - 1] : 0.0f;
            float l2 = numSamples > 0 ? lfo2Buf[numSamples - 1] : 0.0f;
            float l3 = numSamples > 0 ? lfo3Buf[numSamples - 1] : 0.0f;
            if (bp.lfo1Target == LfoTarget::Scan) p1Mod += l1;
            if (bp.lfo2Target == LfoTarget::Scan) p1Mod += l2;
            if (bp.lfo3Target == LfoTarget::Scan) p1Mod += l3;
            masterSampler.setStartPosOffset(p1Mod);
        }
        else
        {
            masterSampler.setStartPosOffset(0.0f);
        }

        // ── Sample-accurate rendering: split block at MIDI event boundaries ──
        {
            auto midiIter = midiMessages.cbegin();
            size_t intIdx = 0;
            int renderPos = 0;
            // Sentinel strictly above any real event position (positions are
            // 0..numSamples-1) so an exhausted stream never wins the comparisons.
            const int kNoEvent = numSamples + 1;

            while (renderPos < numSamples)
            {
                // Next sub-block ends at the earliest pending event across BOTH
                // streams: external controller MIDI (real MPE channels) and the
                // internal typed events (sequencer/arp).
                int subEnd = numSamples;
                if (midiIter != midiMessages.cend())
                    subEnd = juce::jmin((*midiIter).samplePosition, subEnd);
                if (intIdx < internalNoteEvents_.size())
                    subEnd = juce::jmin(internalNoteEvents_[intIdx].sampleOffset, subEnd);
                // Phase-2 (S5): never let a sub-range straddle the fade's
                // completion point — the flip (csoundActiveIdx_/csoundSwapFading_,
                // below) must land on an exact sample boundary, right after the
                // LAST fading sub-range, so the very next sub-range in this same
                // block (if any) already takes the plain non-fading path with
                // the newly-active engine.
                if (csoundFadingNow)
                    subEnd = juce::jmin(subEnd, renderPos + (csoundFadeLen_ - csoundFadePos_));

                // Render voices up to this point
                int subLen = subEnd - renderPos;
                if (subLen > 0)
                {
                    if (csoundActive)
                    {
                        // Csound pump (D2, extended S5/S6): on-demand, right
                        // before this segment renders — so gate/freq/vel/pres/
                        // timb/trig reflect every event dispatched at renderPos,
                        // sample-accurate with the MIDI split. samplesSinceLastWrite
                        // is the length of the PRECEDING segment (renderPos minus
                        // the position of the previous write), which is exactly how
                        // far the glide smoother needs to advance to catch up to
                        // now, since the orchestra held the last-written controls
                        // constant (via its own portk) for that whole span.
                        // csoundLastWritePos_ carries across host-block boundaries
                        // as a negative offset (see the end-of-loop update below).
                        //
                        // S6: writeCsoundControls advances the glide smoother ONCE
                        // per call regardless of how many engines are fed — BOTH
                        // engines during a fade get the identical, single-advance
                        // control set (the "glide-double-advance trap").
                        CsoundEngine* pumpEngines[2] = { &csoundEngines_[csoundActiveIdxNow], nullptr };
                        int numPumpEngines = 1;
                        if (csoundFadingNow)
                        {
                            pumpEngines[1] = &csoundEngines_[csoundOtherIdx];
                            numPumpEngines = 2;
                        }
                        // Two pitch factors that never reached the orchestra,
                        // fixed together because they are one defect wearing two
                        // hats -- the bridge could not see what the synth does to
                        // pitch (§4: "pitch belongs to the synth; everything must
                        // track it"):
                        //
                        //  - globalPitchBendRatio(): the pitch WHEEL. This used
                        //    to pass bp.performancePitchRatio, which is assigned
                        //    only on the copy applyPerformanceControllers()
                        //    returns and so is a hard 1.0f here -- the wheel bent
                        //    every other engine and left the LCO standing.
                        //  - &bp + the three RAW global LFO samples AT this write
                        //    point: the pitch-modulation bus (LFO/env/drift/
                        //    aftertouch routed to Pitch). Without them an LFO on
                        //    Pitch was inaudible on the Csound engine while
                        //    reaching all three others, which resolve the bus per
                        //    sample inside renderBlock.
                        //
                        // See writeCsoundControls' body for the two known limits
                        // of publishing the bus at block rate rather than per
                        // sample (fast-LFO aliasing; Trig-mode LFOs unreadable).
                        voiceManager.writeCsoundControls(pumpEngines, numPumpEngines,
                                                          voiceManager.globalPitchBendRatio(),
                                                          renderPos - csoundLastWritePos_,
                                                          &bp,
                                                          lfo1Buf[renderPos], lfo2Buf[renderPos],
                                                          lfo3Buf[renderPos]);
                        for (int e = 0; e < numPumpEngines; ++e)
                            pumpEngines[e]->renderUpTo(subEnd - 1);
                        csoundLastWritePos_ = renderPos;

                        const float* csoundVoiceBufs[CsoundEngine::kMaxVoices];
                        if (csoundFadingNow)
                        {
                            // Equal-power crossfade (S5): TRUE sin/cos of each
                            // sample's ABSOLUTE fade position, computed ONCE per
                            // sample (hoisted above the per-voice loop — every
                            // voice shares the identical gain at a given sample,
                            // so this runs subLen times total, never subLen x
                            // kMaxVoices times). Equal-power (not the per-source-
                            // SmoothedValue SUM form) is correct here: the two
                            // orchestras are UNCORRELATED sources, exactly the
                            // morphToBufferFrom situation (CLAUDE.md invariant).
                            //
                            // Adversarial-review finding, post-implementation: an
                            // earlier version of this code computed sin/cos only
                            // at the sub-range's start/end, then LINEARLY
                            // interpolated per sample — which does NOT preserve
                            // gNew^2+gOld^2==1 in the interior of a sub-range
                            // (degrades toward a plain linear crossfade, a real
                            // -3dB power dip at the segment midpoint, whenever a
                            // sub-range spans a non-trivial arc of the quarter-
                            // circle — e.g. the WHOLE 200ms fade in one sub-range
                            // at a short Regen XFade time, or during an offline
                            // bounce with a large host block). Computing sin/cos
                            // directly per sample (hoisted above the voice loop)
                            // is both genuinely equal-power AND cheaper than that
                            // per-voice lerp was.
                            for (int s = 0; s < subLen; ++s)
                            {
                                const float t = (float) (csoundFadePos_ + s) / (float) csoundFadeLen_;
                                csoundFadeGainNew_[static_cast<size_t>(renderPos + s)] =
                                    std::sin(t * juce::MathConstants<float>::halfPi);
                                csoundFadeGainOld_[static_cast<size_t>(renderPos + s)] =
                                    std::cos(t * juce::MathConstants<float>::halfPi);
                            }

                            CsoundEngine& oldEngine = csoundEngines_[csoundActiveIdxNow];
                            CsoundEngine& newEngine = csoundEngines_[csoundOtherIdx];
                            for (int vi = 0; vi < CsoundEngine::kMaxVoices; ++vi)
                            {
                                const float* oldBuf = oldEngine.voiceBuffer(vi);
                                const float* newBuf = newEngine.voiceBuffer(vi);
                                float* mix = csoundMixBufs_[static_cast<size_t>(vi)].data();
                                for (int s = 0; s < subLen; ++s)
                                {
                                    const float gNew = csoundFadeGainNew_[static_cast<size_t>(renderPos + s)];
                                    const float gOld = csoundFadeGainOld_[static_cast<size_t>(renderPos + s)];
                                    const float o = oldBuf != nullptr ? oldBuf[renderPos + s] : 0.0f;
                                    const float n = newBuf != nullptr ? newBuf[renderPos + s] : 0.0f;
                                    mix[renderPos + s] = gOld * o + gNew * n;
                                }
                                csoundVoiceBufs[vi] = mix;
                            }
                        }
                        else
                        {
                            for (int vi = 0; vi < CsoundEngine::kMaxVoices; ++vi)
                                csoundVoiceBufs[vi] = csoundEngines_[csoundActiveIdxNow].voiceBuffer(vi);
                        }

                        voiceOut = voiceManager.renderBlock(buffer, bp,
                            lfo1Buf + renderPos, lfo2Buf + renderPos, lfo3Buf + renderPos,
                            renderPos, subLen, csoundVoiceBufs);

                        if (csoundFadingNow)
                        {
                            csoundFadePos_ += subLen;
                            if (csoundFadePos_ >= csoundFadeLen_)
                            {
                                // Fade complete exactly here: flip which engine is
                                // active (S5), clear the fade state, and rebind the
                                // LOCAL active-index copy so any remaining
                                // sub-ranges later in this same block already use
                                // the newly-active engine via the plain (non-
                                // fading) path above. The old engine simply stops
                                // being pumped — its instruments keep whatever
                                // state they're in, irrelevant until it is
                                // recompiled on the next swap.
                                csoundActiveIdx_.store(csoundOtherIdx, std::memory_order_release);
                                csoundSwapFading_.store(false, std::memory_order_release);
                                csoundActiveIdxNow = csoundOtherIdx;
                                csoundFadingNow = false;
                                paramHandoff_.requestAsyncUpdate();   // let a queued request (arrived during this fade) start
                            }
                        }
                    }
                    else
                    {
                        voiceOut = voiceManager.renderBlock(buffer, bp,
                            lfo1Buf + renderPos, lfo2Buf + renderPos, lfo3Buf + renderPos,
                            renderPos, subLen, static_cast<const float* const*>(nullptr));
                    }
                }

                // Dispatch every event at this position, internal and external
                // interleaved in time order (internal first on a tie so a seq
                // note-off precedes a same-tick external note-on).
                while (true)
                {
                    const int extPos = (midiIter != midiMessages.cend())
                                     ? (*midiIter).samplePosition : kNoEvent;
                    const int intPos = (intIdx < internalNoteEvents_.size())
                                     ? internalNoteEvents_[intIdx].sampleOffset : kNoEvent;
                    if (extPos > subEnd && intPos > subEnd)
                        break;

                    if (intPos <= extPos)
                    {
                        // ── Internal sequencer/arp event — typed, never MPE ──
                        const VoiceEvent& ev = internalNoteEvents_[intIdx++];
                        if (ev.type == VoiceEvent::Type::NoteOn)
                        {
                            const bool isBind = (ev.artic != VoiceEvent::Articulation::Normal);
                            // A strand or part turned down to velocity 0: as in
                            // MIDI, a note struck with 0 is no note, whatever
                            // the patch makes of velocity. A slide into it ends
                            // the note it comes from, which gets no note-off.
                            if (ev.strandId >= 0 && ev.velocity <= 0.0f)
                            {
                                if (isBind) voiceManager.endLine(ev.strandId);
                                continue;
                            }
                            // Bind = instant (glideMs 0); Glide + Normal = the
                            // active engine's glide time (Normal's value only
                            // feeds mono legato).
                            const float glideMs = (ev.artic == VoiceEvent::Articulation::Bind)
                                ? 0.0f
                                : activeSeqEngine == SeqEngine::Phrase
                                    ? phraseParts.part(0).getGlideTime(static_cast<double>(phraseBpm))
                                    : stepSequencer.getGlideTime();
                            lastMidiNote.store(ev.note, std::memory_order_relaxed);
                            lastMidiVelocity.store(juce::roundToInt(ev.velocity * 127.0f),
                                                   std::memory_order_relaxed);
                            lastMidiNoteOn.store(true, std::memory_order_relaxed);
                            voiceManager.noteOn(ev.note, ev.velocity, isBind, glideMs,
                                lfo1TrigMode, lfo2TrigMode, lfo3TrigMode,
                                ev.strandId, ev.pan, ev.mpeChannel);
                        }
                        else
                        {
                            // The channel rides along: it is what tells an
                            // internal note-off from an external key's, and
                            // both arrive here carrying strandId -1.
                            voiceManager.noteOff(ev.note, ev.strandId,
                                                 /*forceRelease=*/false, ev.mpeChannel);
                            if (!voiceManager.hasActiveVoices())
                                lastMidiNoteOn.store(false, std::memory_order_relaxed);
                        }
                        continue;
                    }

                    // ── External controller MIDI — real channels → full MPE ──
                    auto msg = (*midiIter).getMessage();
                    ++midiIter;
                    // With no XL output its port is one more controller to the pedals and
                    // the GM handling (its learned bindings stay its own); only with one
                    // are its controllers a surface.
                    const bool fromXlPort = LaunchControlXLLeds::midiSourcesKnown.load(std::memory_order_relaxed)
                                         && LaunchControlXLLeds::takeXlMark(msg);
                    const bool fromXl = fromXlPort && xlOutputOpen_.load(std::memory_order_relaxed);
                    const int channel = msg.getChannel();
                    // Watched before anything acts on it, so the MPE tab reports
                    // what ARRIVED rather than what survived the routing -- a CC74
                    // that this synth declines on channel 1 is exactly the case the
                    // read-out has to be able to show.
                    observeMpeMessage (msg, channel);
                    if (msg.isNoteOn())
                    {
                        const int note = msg.getNoteNumber();
                        const float velocity = msg.getFloatVelocity();
                        // Before the note is built: noteKeyDown starts this
                        // pitch's pressure reading over, and noteOn is seeded
                        // from it two lines down.
                        voiceManager.noteKeyDown(note, channel);
                        lastMidiNote.store(note, std::memory_order_relaxed);
                        lastMidiVelocity.store(juce::roundToInt(velocity * 127.0f),
                                               std::memory_order_relaxed);
                        lastMidiNoteOn.store(true, std::memory_order_relaxed);
                        // External note: tagged with its real MIDI channel so per-note
                        // MPE bend / pressure / timbre on that channel route to it. No
                        // bind/glide/strand — those are internal-sequencer concepts.
                        voiceManager.noteOn(note, velocity, /*isBind=*/false,
                            stepSequencer.getGlideTime(),
                            lfo1TrigMode, lfo2TrigMode, lfo3TrigMode,
                            /*sourceId=*/-1, /*pan=*/0.0f, /*mpeChannel=*/channel);
                        if (stepRecordArmed.load(std::memory_order_relaxed))
                            pushStepRecordCandidate(note, velocity);
                        if (eventLogRecordingActive())
                            logExternalNoteEvent(true, note, velocity, channel, extPos);
                    }
                    else if (msg.isNoteOff())
                    {
                        // Before the release: the reading closes with the key,
                        // and noteOff's own scan is the second half of the test.
                        voiceManager.noteKeyUp(msg.getNoteNumber(), channel);
                        voiceManager.noteOff(msg.getNoteNumber(), -1,
                                             /*forceRelease=*/false, /*mpeChannel=*/channel);
                        if (!voiceManager.hasActiveVoices())
                            lastMidiNoteOn.store(false, std::memory_order_relaxed);
                        if (eventLogRecordingActive())
                            logExternalNoteEvent(false, msg.getNoteNumber(), 0.0f, channel, extPos);
                    }
                    else if (msg.isAftertouch())
                    {
                        // Poly key pressure matches by note number across external voices.
                        const float pressure = static_cast<float>(msg.getAfterTouchValue()) / 127.0f;
                        voiceManager.setPolyPressure(msg.getNoteNumber(), pressure, -1);
                    }
                    else if (msg.isChannelPressure())
                    {
                        const float pressure = static_cast<float>(msg.getChannelPressureValue()) / 127.0f;
                        // MPE Loudness (Z). A zone MASTER channel = zone-wide pressure
                        // (all voices). A member channel = per-note pressure on the voice
                        // tagged with that channel only. Which channel 16 is depends on
                        // whether an upper zone was declared — see isMpeMasterChannel.
                        if (isMpeMasterChannel (channel))
                            voiceManager.setChannelPressure(pressure);
                        else
                            voiceManager.setChannelPressureForChannel(channel, pressure);
                    }
                    else if (msg.isPitchWheel())
                    {
                        const int pbChannel = msg.getChannel();
                        const float centered = (static_cast<float>(msg.getPitchWheelValue()) - 8192.0f) / 8192.0f;
                        // Ch1 = MPE master / standard MIDI global bend.
                        // Ch2-16 = MPE per-note bend; VoiceManager only forwards to voices
                        // that were tagged with that channel on noteOn (external notes only —
                        // internal sequencer notes are tagged channel 0 and never match).
                        //
                        // Deliberately NOT isMpeMasterChannel(): this is the one expression
                        // that already treated channel 16 as a member, so it needs no repair,
                        // and routing it through the predicate would turn a declared upper
                        // zone's master bend global. Correct per MPE, and untestable here —
                        // a change to what the pitch wheel does, arriving inside a change
                        // about which channel is a master.
                        if (pbChannel == 1)
                        {
                            voiceManager.setPitchBendSemitones(
                                juce::jlimit(-1.0f, 1.0f, centered)
                                * static_cast<float>(mpeMasterBendRangeInForce_
                                                         .load (std::memory_order_relaxed)));
                        }
                        else
                        {
                            // Two different quantities out of one wheel. The
                            // BEND is the travel times the range in force, as
                            // the spec says. X as a MODULATION source is that
                            // same bend measured against a musical interval
                            // (kMpeXFullScaleSemitones), not against the wheel:
                            // the wheel fraction is not comparable between
                            // instruments -- the Osmose's whole lateral travel
                            // is 2.1% of it, a LinnStrument's slide is many
                            // times it -- and a preset's depth has to mean the
                            // same gesture on both.
                            const float bendSemis =
                                centered * static_cast<float>(mpePerNoteBendRangeInForce_
                                                                  .load (std::memory_order_relaxed));
                            voiceManager.setPerVoicePitchBend(pbChannel, bendSemis,
                                juce::jlimit(-1.0f, 1.0f,
                                             bendSemis / mpeXFullScaleInForce_
                                                             .load (std::memory_order_relaxed)));
                        }
                    }
                    else if (msg.isAllNotesOff() || msg.isAllSoundOff())
                    {
                        // The MIDI spec separates the two and this used to be
                        // one path. CC 120 All Sound Off asks for the envelopes
                        // to reach zero as fast as possible; CC 123 All Notes
                        // Off asks only that the notes be released, says
                        // outright that it is not to be used as a panic button,
                        // and that notes may go on sounding under the damper.
                        // Sharing a path made 123 cut more than it should: it
                        // released through the damper, zeroed the stored
                        // aftertouch of what it released, and reset every
                        // performance controller as well -- none of which the
                        // message asks for. On a routed aftertouch that showed
                        // as pitch: with Z -> Pitch at full, a note taken away
                        // at full level jumped -10.3937 semitones in one block
                        // where the same note under a plain key-up jumps
                        // +0.0000.
                        voiceManager.allNotesOff(/*cutSound=*/msg.isAllSoundOff());
                        // Keys + lead only. reset() here would clear lastPlayedNote
                        // while this block's already-queued arp NoteOn is still
                        // ahead of us in internalNoteEvents_ — that voice would
                        // start after the panic and never receive its note-off.
                        arpeggiator.allKeysUp();
                        voiceManager.allKeysReleased();
                        arpeggiator.clearSeqLead();
                        lastMidiNoteOn.store(false, std::memory_order_relaxed);
                    }
                    else if (msg.isController())
                    {
                        const int cc = msg.getControllerNumber();
                        const int value7 = msg.getControllerValue();
                        // ── CC routing priority ──────────────────────────────────────
                        //  1. CC Learn: capture ANY incoming CC (incl. reserved) as target.
                        //  2. RPN state machine (pitch-bend range / MPE) + gen-seq strand pan:
                        //     internal/standard routing — kept ABOVE user bindings so a bound
                        //     CC6/CC10 can never shadow MPE bend-range or strand pan.
                        //  3. Explicit user binding (XL Map / CC Learn): wins over the built-in
                        //     GM performance CCs below — e.g. an XL fader on CC7/CC11 drives its
                        //     mapped param instead of channel-volume / expression.
                        //  4. Built-in GM / system CCs: fallback for unbound CCs.
                        //
                        // The RPN bytes go to juce::MPEZoneLayout, and the answer is
                        // needed BEFORE the chain rather than as a branch of it: an
                        // else-if cannot both consume a CC6 and decline it, and a CC6
                        // that completes no RPN we act on has to reach a user binding.
                        // The XL guard is the hand-written parser's, unchanged: in DAW
                        // mode channel 16 carries the Resynth fader on CC6 and the
                        // Drift3 Amt encoder on CC100, and reading either as RPN killed
                        // that control.
                        //
                        // Read ONCE and reused below: the message thread can flip
                        // this between two loads, and one CC6 would then both set
                        // the bend range and be captured as a learn target.
                        const bool learning = midiLearnActive.load(std::memory_order_relaxed);

                        // Whether this can be the XL at all. The standalone knows;
                        // a plugin has only the XL's channels to go by.
                        const bool sourcesKnown = LaunchControlXLLeds::midiSourcesKnown.load(std::memory_order_relaxed);
                        const bool maybeXl = sourcesKnown ? fromXl
                                                          : dawModeActive_.load(std::memory_order_relaxed);
                        // Which device's bindings this CC reaches, and which a learn binds.
                        const bool xlSent = xlSentController(channel, fromXlPort);

                        const bool consumedAsMpeRpn =
                            ! learning
                            && (isMpeRpnSelectController (cc)
                                || isNrpnSelectController (cc)
                                || cc == 6)
                            && ! (maybeXl && (sourcesKnown || msg.getChannel() == 16))
                            && handleMpeRpnByte (msg.getChannel(), cc, value7);

                        if (channel == LaunchControlXLLeds::kFeatureChannel
                            && LaunchControlXLLeds::isFeatureReport(cc)
                            && ! sourcesKnown
                            && xlOnDawPort_.load(std::memory_order_relaxed))
                        {
                            // The XL reporting on itself; the standalone stops this at its
                            // port, and here the output is all there is to go by. Falling
                            // through would have the channel-agnostic binding take Shift for
                            // gen_duration and a mode change for the Row 3 knob on CC 30, and
                            // a learn take either for a control.
                            if (cc == LaunchControlXLLeds::kSurfaceModeCc)
                            {
                                if (LaunchControlXLLeds::isCustomMode(value7))
                                    xlInCustomMode_.store(true, std::memory_order_relaxed);
                                else if (LaunchControlXLLeds::isDawSurface(value7))
                                    xlInCustomMode_.store(false, std::memory_order_relaxed);
                            }
                        }
                        else if (learning
                                 && ! (maybeXl
                                       && msg.getChannel() == 1
                                       && ((cc >= 37 && cc <= 52) || cc == 116 || cc == 118)))
                        {
                            // (The XL's DAW-mode buttons keep their function — the branch
                            // below takes them before any binding could — so a learn waits
                            // for a control that can take one.)
                            //
                            // CC Learn intercept: signal the message thread with the CC number
                            // and the device that sent it, which the binding will answer. An
                            // XL encoder in relative mode sends its CC + 64, and the encoder
                            // branch below looks its binding up under the CC itself.
                            const int learnCc = (maybeXl && msg.getChannel() == 16 && cc >= 77 && cc <= 100)
                                                    ? cc - 64 : cc;
                            midiLearnTargetCc.store(learnCc | (xlSent ? static_cast<int>(kCcFromXl) : 0),
                                                    std::memory_order_release);
                            paramHandoff_.requestAsyncUpdate();
                        }
                        else if (consumedAsMpeRpn)
                        {
                            // Already handled above by juce::MPEZoneLayout.
                        }
                        else if (cc == 74 && ! isMpeMasterChannel (channel))
                        {
                            // MPE Timbre (Y / the slide axis) → per-note brightness on the
                            // voice(s) tagged with this MEMBER channel. Gated off the zone
                            // MASTER channels on purpose: there CC74 is an ordinary knob
                            // (the XL's kExtMap binds it to osc_scan, any other device's
                            // reaches a MIDI-learn binding), and MPE timbre is always
                            // transmitted per-note on member channels, so the channel
                            // cleanly separates the two meanings — a ch1 knob keeps its
                            // binding, a LinnStrument slide drives brightness.
                            voiceManager.setTimbre(channel, static_cast<float>(value7) / 127.0f);
                        }
                        else if (maybeXl
                                 && msg.getChannel() == 1
                                 && ((cc >= 37 && cc <= 52) || cc == 116 || cc == 118))
                        {
                            // XL DAW-mode buttons (ch1): the two bottom rows CC 37-52 plus
                            // the left transport buttons Play ▶ = 116 / Record ● = 118
                            // (programmer's ref p.9). Act on press (value>=64); the release
                            // (0) is ignored. The device sends exactly one 127 per press, and
                            // transport toggles are de-duplicated by the atomic-request
                            // exchange in handleAsyncUpdate, so one press = one action with no
                            // per-button latch needed. Gated by dawModeActive_ so these CCs
                            // only act as buttons while the XL is driving us.
                            if (value7 >= 64)
                                handleXLButtonPress(cc);
                        }
                        else if (maybeXl
                                 && msg.getChannel() == 16
                                 && cc >= 77 && cc <= 100)
                        {
                            // XL DAW-mode encoders in RELATIVE mode (endless encoders): the
                            // ch16 guard matches the manual (p.9 "Encoders and faders output on
                            // channel 16") and is consistent with the cc100/cc6 guards above — it
                            // stops a second controller's CC 77-100 from nudging XL-mapped params.
                            // value is a signed delta around 64, and the relative CC is the
                            // absolute CC + 64. Nudge the bound param from its CURRENT value
                            // (no absolute position → no jump). Same setParamFromAudioThread /
                            // ScopedTryLock path as the absolute fader binding below.
                            const int absCc = cc - 64;          // 77-100 → 13-36
                            const int delta = value7 - 64;      // signed: >0 CW, <0 CCW
                            if (delta != 0)
                            {
                                const juce::SpinLock::ScopedTryLockType tryLock(ccMappingLock_);
                                if (tryLock.isLocked())
                                {
                                    const auto& mapping = resolveCcMapping(absCc, /*fromXl=*/true);
                                    if (mapping.param != nullptr)
                                    {
                                        // span is signed so an inverted binding keeps its direction.
                                        const float span = mapping.maxNorm - mapping.minNorm;
                                        // One detent is delta≈±1 → ±1/127≈0.008 normalized. For a
                                        // param with a fine interval AND low-end skew (e.g. Attack:
                                        // 0-5000 ms, interval 0.1 ms, skew 0.3) that step converts to
                                        // ~0.0005 ms and snaps back to 0 — so getValue() never advances
                                        // and the encoder is dead at its 0 default. Carry the unrealized
                                        // remainder across detents so it eventually crosses the snap.
                                        float& acc = relEncoderAccum_[static_cast<size_t>(absCc)];
                                        acc += static_cast<float>(delta) / 127.0f * span;
                                        const float cur  = mapping.param->getValue();
                                        const float next = juce::jlimit(0.0f, 1.0f, cur + acc);
                                        setParamFromAudioThread(*mapping.param, next, ParamOrigin::MidiCCLearn);
                                        if (next <= 0.0f || next >= 1.0f)
                                            acc = 0.0f;  // at a rail: drop remainder (no reversal dead-zone)
                                        else
                                            acc -= (mapping.param->getValue() - cur);  // keep sub-snap remainder
                                        const uint64_t seq =
                                            (midiTouchPacked_.load(std::memory_order_relaxed) >> 32) + 1;
                                        midiTouchPacked_.store(
                                            (seq << 32) | static_cast<uint32_t>(absCc) | kCcFromXl,
                                            std::memory_order_release);
                                    }
                                }
                            }
                        }
                        else
                        {
                            // Explicit user binding wins over the built-in GM CCs.
                            // ScopedTryLockType: if the message thread holds the lock (writing
                            // a new binding) we skip the apply — the binding becomes visible on
                            // the next CC event — and fall through to the GM handling below.
                            bool boundHandled = false;
                            {
                                const juce::SpinLock::ScopedTryLockType tryLock(ccMappingLock_);
                                if (tryLock.isLocked())
                                {
                                    // param* and minNorm/maxNorm only — no String access.
                                    const auto& mapping = resolveCcMapping(cc, xlSent);
                                    if (mapping.param != nullptr)
                                    {
                                        const float norm = juce::jmap(
                                            static_cast<float>(value7), 0.f, 127.f,
                                            mapping.minNorm, mapping.maxNorm);
                                        setParamFromAudioThread(*mapping.param, juce::jlimit(0.0f, 1.0f, norm),
                                                                ParamOrigin::MidiCCLearn);
                                        // Record the touch so the editor can make the easy-mode
                                        // ENV/LFO/Drift tab follow this controller (cosmetic).
                                        // Pack (seq+1, cc) into one word — single writer here.
                                        const uint64_t seq =
                                            (midiTouchPacked_.load(std::memory_order_relaxed) >> 32) + 1;
                                        midiTouchPacked_.store(
                                            (seq << 32) | static_cast<uint32_t>(cc)
                                                | (xlSent ? kCcFromXl : 0u),
                                            std::memory_order_release);
                                        boundHandled = true;
                                    }
                                }
                                else
                                {
                                    // The message thread has the map. A fader skips this
                                    // value and the next one follows; let through, it would
                                    // set a volume nothing brings back up.
                                    boundHandled = maybeXl
                                        && LaunchControlXLLeds::isFaderSharedWithPlayers(cc)
                                        && isXlFaderChannel(channel);
                                }
                            }

                            // A fader whose binding is not up yet, and Solo/Arm and
                            // Mute/Select on CC 65 and 66, are no player's controls.
                            const bool xlOwnControl = fromXl
                                && (LaunchControlXLLeds::isFaderSharedWithPlayers(cc)
                                    || LaunchControlXLLeds::isSurfaceButton(cc));

                            if (! boundHandled && ! xlOwnControl)
                            {
                                if (cc == 64)
                                {
                                    const bool down = value7 >= 64;
                                    // While step-record is armed the sustain pedal
                                    // enters a REST (empty step) on each press —
                                    // edge-triggered so a held pedal doesn't spam,
                                    // and normal sustain is suppressed. Otherwise it
                                    // is the usual damper pedal.
                                    if (stepRecordArmed.load(std::memory_order_relaxed))
                                    {
                                        if (down && ! sustainPedalDown_)
                                            pushStepRecordCandidate(-1, 0.0f);  // sentinel: rest
                                        // Never latch the damper while armed: arming
                                        // with the pedal already held would otherwise
                                        // leave notes stuck (the release routes here).
                                        // setSustainPedal early-returns if unchanged.
                                        voiceManager.setSustainPedal(false);
                                    }
                                    else
                                    {
                                        voiceManager.setSustainPedal(down);
                                    }
                                    sustainPedalDown_ = down;
                                }
                                else if (cc == 1)
                                {
                                    voiceManager.setModWheel(static_cast<float>(value7) / 127.0f);
                                }
                                else if (cc == 2)
                                {
                                    voiceManager.setBreathController(static_cast<float>(value7) / 127.0f);
                                }
                                else if (cc == 7)
                                {
                                    voiceManager.setChannelVolume(static_cast<float>(value7) / 127.0f);
                                    xlFaderWroteVolume_ = fromXlPort;
                                }
                                else if (cc == 11)
                                {
                                    voiceManager.setExpression(static_cast<float>(value7) / 127.0f);
                                    xlFaderWroteExpression_ = fromXlPort;
                                }
                                else if (cc == 66)
                                {
                                    voiceManager.setSostenutoPedal(value7 >= 64);
                                }
                                else if (cc == 67)
                                {
                                    voiceManager.setSoftPedal(value7 >= 64);
                                }
                                else if (cc == 120 || cc == 123)
                                {
                                    // Unreachable: CC120/123 ARE isAllSoundOff/
                                    // isAllNotesOff and were consumed above.
                                    voiceManager.allNotesOff();
                                    lastMidiNoteOn.store(false, std::memory_order_relaxed);
                                }
                                else if (cc == 121)
                                {
                                    voiceManager.resetPerformanceControllers();
                                    // Reset All Controllers returns the RPN selection to
                                    // Null. Inert while RPN 0 was the only one we read;
                                    // now a stale selection can swallow a CC6 that was
                                    // meant for a binding. NOT the zone layout — that is
                                    // a property of the device, not a controller value.
                                    //
                                    // Same XL guard as the RPN feed: in DAW mode channel
                                    // 16 is not a MIDI control channel for us, and this
                                    // is the one place that could still reach into it.
                                    if (! (maybeXl && msg.getChannel() == 16))
                                        deselectMpeRpn(msg.getChannel(), /*lsbOnly=*/false);
                                }
                            }
                        }
                    }
                    // (midiIter was advanced right after getMessage() above — the
                    // instant we committed to consuming this external message — so
                    // there is no second increment here.)
                }

                renderPos = subEnd;
            }
        }

        // Csound pump (D2): carry the write-position accounting across the
        // host-block boundary. The last write this block landed at some
        // renderPos < numSamples (there's rarely a MIDI event exactly at the
        // final sample); subtracting numSamples rebases it to a negative
        // offset so the FIRST write of the next block correctly measures the
        // gap all the way from that last write, through the unwritten tail of
        // THIS block, into the next one's renderPos (spec §3/D2 worked example).
        if (csoundActive)
            csoundLastWritePos_ -= numSamples;

        lastTriggeredNote = voiceOut.lastTriggeredNote;

        // Capture last LFO values for block-rate modulation + ghost display
        float lastAmpVal = voiceOut.lastAmpVal;
        // Every envelope as one list, amp first and then ENV 2..5, so each target
        // question below is asked once instead of once per envelope. An envelope
        // has exactly one target, so at most one arm of each group fires per
        // entry and the accumulation order across envelopes is unchanged.
        struct EnvSrc { int target; float value; };
        EnvSrc envSrc[1 + kNumModEnvs];
        envSrc[0] = { bp.ampTarget, lastAmpVal };
        for (int i = 0; i < kNumModEnvs; ++i)
            envSrc[1 + i] = { bp.modEnv[i].target, voiceOut.lastModVal[i] };

        float effectiveLfo1Depth = baseLfo1Depth;
        float effectiveLfo2Depth = baseLfo2Depth;
        float effectiveLfo3Depth = baseLfo3Depth;
        for (const auto& e : envSrc)
        {
            if (e.target == EnvTarget::LFO1Depth) effectiveLfo1Depth = applyNormalizedOffset(effectiveLfo1Depth, e.value);
            if (e.target == EnvTarget::LFO2Depth) effectiveLfo2Depth = applyNormalizedOffset(effectiveLfo2Depth, e.value);
            if (e.target == EnvTarget::LFO3Depth) effectiveLfo3Depth = applyNormalizedOffset(effectiveLfo3Depth, e.value);
        }
        float rawLastLfo1Val = numSamples > 0 ? lfo1Buf[numSamples - 1] : 0.0f;
        float rawLastLfo2Val = numSamples > 0 ? lfo2Buf[numSamples - 1] : 0.0f;
        float rawLastLfo3Val = numSamples > 0 ? lfo3Buf[numSamples - 1] : 0.0f;
        float lastLfo1Val = rawLastLfo1Val * effectiveLfo1Depth;
        float lastLfo2Val = rawLastLfo2Val * effectiveLfo2Depth;
        float lastLfo3Val = rawLastLfo3Val * effectiveLfo3Depth;
        lastLfo1Val_ = lastLfo1Val;
        lastLfo2Val_ = lastLfo2Val;
        lastLfo3Val_ = lastLfo3Val;

        // Filter is now per-voice (in SynthVoice::renderBlock)

        // ── Accumulate block-rate modulation for delay/reverb ─────────────────
        // (Pitch modulation is handled per-sample in SynthVoice::renderBlock)
        for (const auto& e : envSrc)
        {
            if (e.target == EnvTarget::DelayTime)  modDelayTime += e.value;
            if (e.target == EnvTarget::DelayFB)    modDelayFb   += e.value;
            if (e.target == EnvTarget::DelayMix)   modDelayMix  += e.value;
            if (e.target == EnvTarget::ReverbMix)  modReverbMix += e.value;
        }

        // Env → LFO modulation. The Depth arms repeat the ones above; that
        // double application is how this has always behaved and is left alone.
        for (const auto& e : envSrc)
        {
            if (e.target == EnvTarget::LFO1Rate)   lfo1.setRate(baseLfo1Rate * (1.0f + e.value));
            if (e.target == EnvTarget::LFO1Depth)  effectiveLfo1Depth = applyNormalizedOffset(effectiveLfo1Depth, e.value);
            if (e.target == EnvTarget::LFO2Rate)   lfo2.setRate(baseLfo2Rate * (1.0f + e.value));
            if (e.target == EnvTarget::LFO2Depth)  effectiveLfo2Depth = applyNormalizedOffset(effectiveLfo2Depth, e.value);
            if (e.target == EnvTarget::LFO3Rate)   lfo3.setRate(baseLfo3Rate * (1.0f + e.value));
            if (e.target == EnvTarget::LFO3Depth)  effectiveLfo3Depth = applyNormalizedOffset(effectiveLfo3Depth, e.value);
        }
        if (bp.lfo1Target == LfoTarget::DelayTime)  modDelayTime += lastLfo1Val;
        if (bp.lfo1Target == LfoTarget::DelayFB)    modDelayFb += lastLfo1Val;
        if (bp.lfo1Target == LfoTarget::DelayMix)   modDelayMix += lastLfo1Val;
        if (bp.lfo1Target == LfoTarget::ReverbMix)  modReverbMix += lastLfo1Val;
        if (bp.lfo2Target == LfoTarget::DelayTime)  modDelayTime += lastLfo2Val;
        if (bp.lfo2Target == LfoTarget::DelayFB)    modDelayFb += lastLfo2Val;
        if (bp.lfo2Target == LfoTarget::DelayMix)   modDelayMix += lastLfo2Val;
        if (bp.lfo2Target == LfoTarget::ReverbMix)  modReverbMix += lastLfo2Val;
        if (bp.lfo3Target == LfoTarget::DelayTime)  modDelayTime += lastLfo3Val;
        if (bp.lfo3Target == LfoTarget::DelayFB)    modDelayFb += lastLfo3Val;
        if (bp.lfo3Target == LfoTarget::DelayMix)   modDelayMix += lastLfo3Val;
        if (bp.lfo3Target == LfoTarget::ReverbMix)  modReverbMix += lastLfo3Val;
        // The same LFO shares at their knobs' depth, without what the
        // envelopes add to it (see modReverbMixNoEnv).
        if (bp.lfo1Target == LfoTarget::ReverbMix)  modReverbMixNoEnv += rawLastLfo1Val * baseLfo1Depth;
        if (bp.lfo2Target == LfoTarget::ReverbMix)  modReverbMixNoEnv += rawLastLfo2Val * baseLfo2Depth;
        if (bp.lfo3Target == LfoTarget::ReverbMix)  modReverbMixNoEnv += rawLastLfo3Val * baseLfo3Depth;
    }
    else
    {
        // Free-running LFOs: sample one value for ghost display, advance rest
        if (numSamples > 0)
        {
            lastLfo1Val_ = lfo1.processSample() * bp.lfo1Depth;
            lastLfo2Val_ = lfo2.processSample() * bp.lfo2Depth;
            lastLfo3Val_ = lfo3.processSample() * bp.lfo3Depth;
            if (numSamples > 1)
            {
                lfo1.advancePhase(numSamples - 1);
                lfo2.advancePhase(numSamples - 1);
                lfo3.advancePhase(numSamples - 1);
            }
        }
    }

    // GenSeq one-shots render into their own buffer. They are kept OUT of the
    // delay path (injected post-delay so the echo line never repeats them) but
    // folded into the signal before the reverb send so they still reverberate.
    // Match the current block length — renderSequencerOneShots advances voices by
    // the passed buffer's sample count. Allocated at samplesPerBlock in
    // prepareToPlay, so this is a no-op resize while the host honours its declared
    // max block (same RT-safety assumption as reverbSendBuffer).
    oneShotBuffer.setSize(2, numSamples, false, false, true);
    oneShotBuffer.clear();
    renderSequencerOneShots(oneShotBuffer);

    // The one-shots are not voices: they never pass through VoiceManager, and
    // EngineCalib and the 1/N^0.1 law never touch them. Pre-divided here by the
    // output gain applied at the end of this function, they come out of the
    // master stage at kOneShotReferenceGain whatever `limiterThresh` says.
    //
    // Read ONCE, here, and reused at the output gain stage below instead of
    // read again there: limiterThresh is a message-thread param (a preset load
    // or host automation writes it at any time), so two reads this far apart in
    // the same block can straddle a write and see different values -- the
    // one-shots pre-divided by one gain, the mix multiplied back by another.
    const float outputGainNow = outputGainForThreshold(paramCache.limiterThresh->load());
    const float oneShotPreGain = kOneShotReferenceGain / juce::jmax(1.0e-6f, outputGainNow);

    // When master volume and the output gain move in the same block, both --
    // and the one-shots' pre-gain, which must stay on the output gain's curve
    // -- take the master's length, so the log of their product still moves
    // monotonically along one curve and pre-gain times output gain stays
    // kOneShotReferenceGain at every sample, to float rounding. A block where
    // only the output gain moves keeps its one-block ramp.
    const bool masterMoves = ! juce::exactlyEqual (masterGainPrev_, masterGain);
    const int masterRampLen = juce::jmin (numSamples, juce::jmax (1, juce::roundToInt (kMasterRampMs * 0.001 * getSampleRate())));
    const int outputRampLen = masterMoves ? masterRampLen : numSamples;

    // Advanced HERE and not inside the lambda: the lambda runs in at most one of
    // four mutually exclusive routing branches, so a block that takes a branch
    // with no one-shots would otherwise leave the ramp's start value a block or
    // more behind and step the next one-shot that does sound.
    const float oneShotPreGainPrev = oneShotPreGainPrev_;
    // Only on a real block -- a numSamples == 0 call (a host flushing
    // parameters with its buses set) ramps nothing, so it must not move the
    // ramp's start either, or the next real block would start AT this gain
    // instead of ramping to it: a step where the ramp is supposed to be.
    if (numSamples > 0)
        oneShotPreGainPrev_ = oneShotPreGain;

    auto addOneShots = [&](juce::AudioBuffer<float>& dest)
    {
        const int ch = juce::jmin(dest.getNumChannels(), oneShotBuffer.getNumChannels());
        // The one-shots are pre-divided by the output gain above and multiplied
        // back by it downstream (the master and output stages apply to `dest`
        // too). Their pre-gain follows the output gain's curve over the same
        // length (outputRampLen), so the two multiply to kOneShotReferenceGain,
        // to float rounding, at every sample of a block where the output gain
        // moves.
        if (juce::exactlyEqual(oneShotPreGainPrev, oneShotPreGain))
        {
            for (int c = 0; c < ch; ++c)
                dest.addFromWithRamp(c, 0, oneShotBuffer.getReadPointer(c), numSamples,
                                     oneShotPreGainPrev, oneShotPreGain);
        }
        else
        {
            for (int c = 0; c < ch; ++c)
                addFromWithRampShaped(dest, c, oneShotBuffer.getReadPointer(c), numSamples,
                                      oneShotPreGainPrev, oneShotPreGain, outputRampLen);
        }
    };

    // The Snap switch fade, on the voice sum and nothing after it: the amp
    // chain, the delay and the reverb take the faded signal, so a step the
    // recall writes during the silence never enters their memory to come back
    // as an echo, and what they already hold keeps sounding across the switch.
    applySnapFade(buffer, numSamples);

    // ── The amplifier chain: distortion → chorus → phaser → tremolo ────────
    // Ahead of delay and reverb, which is the order an instrument goes through an
    // amp and its pedals: the dirt is on the note, the modulation is on the dirty
    // note, and the room is around all of it. It runs on the voice sum only —
    // sequencer one-shots join below, the same place they already skip the delay.
    //
    // The setters are NOT behind the gate — they run every block, and two of them
    // cost more than a comparison (`setDrive` is a std::pow, the widget setters
    // call juce::dsp::Chorus/Phaser::update()). Measured at APVTS defaults: 54.9
    // ns per block, which at 512/48k is 0.0005% of one core. The four
    // `processBlock` calls below are the ones that matter and they DO gate
    // themselves. Idle CPU is this project's number one historical class of bug
    // (docs/PERFORMANCE_GUIDE.md), and four always-on effects behind the voice sum
    // would be four new per-block costs on a synth playing nothing.
    {
        // The four bypasses go through the MIX (the tremolo through its depth),
        // not around the processBlock call. AmpEffects.h documents why in as
        // many words: "A GATE THAT OPENS AND SHUTS IS A CLICK", measured at
        // -1.29 on the phaser against a signal whose own largest step is 0.0144,
        // which is why each effect gates on its SMOOTHED value and keeps running
        // until its ramp has arrived. Routing the switch into the same ramp
        // inherits all of that; wrapping the call in an `if` would reintroduce
        // exactly the defect that mechanism exists for.
        const bool distOn   = paramCache.fxDistOn->load()   > 0.5f;
        const bool chorusOn = paramCache.fxChorusOn->load() > 0.5f;
        const bool phaserOn = paramCache.fxPhaserOn->load() > 0.5f;
        const bool tremOn   = paramCache.fxTremOn->load()   > 0.5f;

        ampDistortion.setDrive(paramCache.fxDistDrive->load());
        ampDistortion.setMix(distOn ? paramCache.fxDistMix->load() : 0.0f);
        ampChorus.setRate(paramCache.fxChorusRate->load());
        ampChorus.setDepth(paramCache.fxChorusDepth->load());
        ampChorus.setMix(chorusOn ? paramCache.fxChorusMix->load() : 0.0f);
        ampPhaser.setRate(paramCache.fxPhaserRate->load());
        ampPhaser.setDepth(paramCache.fxPhaserDepth->load());
        ampPhaser.setFeedback(paramCache.fxPhaserFeedback->load());
        ampPhaser.setMix(phaserOn ? paramCache.fxPhaserMix->load() : 0.0f);
        ampTremolo.setRate(paramCache.fxTremRate->load());
        ampTremolo.setDepth(tremOn ? paramCache.fxTremDepth->load() : 0.0f);
        ampTremolo.setStereo(paramCache.fxTremStereo->load());
        ampTremolo.setWave(static_cast<int>(paramCache.fxTremWave->load()));

        ampDistortion.processBlock(buffer);
        ampChorus.processBlock(buffer);
        ampPhaser.processBlock(buffer);
        ampTremolo.processBlock(buffer);
    }

    // ── Effects (parallel send-bus: dry + delay + reverb → limiter) ───────
    int delayType = static_cast<int>(paramCache.delayType->load());
    bool delayEnabled = delayType > 0;
    int reverbType = static_cast<int>(paramCache.reverbType->load());
    bool reverbEnabled = reverbType > 0;
    bool reverbIsAlgo = ReverbType::isAlgorithmic(reverbType);

    if (delayEnabled)
    {
        const int delayClock = static_cast<int>(paramCache.delayClockMode->load());
        const float baseDelayTime = (delayClock == ClockMode::Off)
            ? paramCache.delayTime->load()
            : ClockSync::computeDelayMs(syncBpm,
                static_cast<int>(paramCache.delayClockDivision->load()));
        float baseDelayFb = paramCache.delayFeedback->load();
        float baseDelayMix = paramCache.delayMix->load();
        // Apply modulation offsets to delay params
        delay.setTime(juce::jlimit(1.0f, 5000.0f, baseDelayTime * (1.0f + modDelayTime)));
        delay.setFeedback(juce::jlimit(0.0f, 0.95f, baseDelayFb + modDelayFb));
        delay.setMix(juce::jlimit(0.0f, 1.0f, baseDelayMix + modDelayMix));
        delay.setDamp(paramCache.delayDamp->load());
        delay.setMode(DelayType::baseMode(delayType));
        delay.setCharacter(DelayType::character(delayType));
    }

    if (reverbEnabled)
    {
        if (reverbIsAlgo)
        {
            algoReverb.setRoomSize(paramCache.algoRoom->load());
            algoReverb.setDamping(paramCache.algoDamping->load());
            algoReverb.setWidth(paramCache.algoWidth->load());
            // Freeverb+ only: the early-reflection front end. Freeverb stays
            // byte-for-byte JUCE's reverb, so no existing preset changes voicing.
            algoReverb.setEarlyReflections(reverbType == ReverbType::AlgoPlus);
        }
        else
        {
            // Convolution: map reverb_type 1=Dark→2, 2=Medium→1, 3=Bright→0
            int irIndex = reverbType == 1 ? 2 : reverbType == 2 ? 1 : 0;
            if (irIndex != lastReverbIr)
            {
                const void* irData = nullptr;
                size_t irSize = 0;
                switch (irIndex)
                {
                    case 0: irData = BinaryData::emt_140_plate_bright_wav;
                            irSize = static_cast<size_t>(BinaryData::emt_140_plate_bright_wavSize); break;
                    case 1: irData = BinaryData::emt_140_plate_medium_wav;
                            irSize = static_cast<size_t>(BinaryData::emt_140_plate_medium_wavSize); break;
                    case 2: irData = BinaryData::emt_140_plate_dark_wav;
                            irSize = static_cast<size_t>(BinaryData::emt_140_plate_dark_wavSize); break;
                }
                if (irData != nullptr)
                {
                    reverb.loadImpulseResponse(irData, irSize);
                    lastReverbIr = irIndex;
                }
            }
        }
        // Reverbs always render pure wet; the outer crossfade handles dry/wet.
        if (reverbIsAlgo) algoReverb.setMix(1.0f);
        else              reverb.setMix(1.0f);
    }

    // Wet-path normalisation. The retired kPlateWetGain = 2.0 did the opposite of
    // this: it pushed the (already unity) EMT-140 IRs UP to match the Freeverb,
    // which is itself +5.5 dB hot — matching to a broken reference. Measured with
    // tools/measure_fx_mix.cpp; constants and rationale in FxMixLaw. Folded into
    // the crossfade's wet gain rather than applied as a separate pass over the
    // send buffer: it is a per-block constant, so a whole extra multiply pass
    // (which JUCE would skip for the plate's 1.0 but not for Algo) buys nothing.
    const float reverbWetTrim = FxMixLaw::reverbTrim(reverbType);

    auto processReverb = [&](juce::AudioBuffer<float>& buf) {
        if (reverbIsAlgo)
            algoReverb.processBlock(buf);
        else
            reverb.processBlock(buf);
    };

    // Runs the reverb on this block's send, in place in reverbSendBuffer. Both
    // reverbs process the whole buffer -- buf.getNumSamples() samples, not a
    // length passed alongside it, and both channels (Freeverb sums its two
    // inputs) -- so every sample and every channel is rewritten here first:
    // the buffer is sized to numSamples, and on a mono bus the second channel
    // gets the same send as the first. Anything left over would be the
    // reverb's own output from the last block, which the algorithmic reverb
    // feeds back into itself without bound. Allocated at samplesPerBlock in
    // prepareToPlay, so the resize is a no-op while the host honours its
    // declared max block (same RT-safety assumption as oneShotBuffer above).
    // A call with no samples runs no reverb.
    auto runReverbOnSend = [&]
    {
        reverbSendBuffer.setSize(2, numSamples, false, false, true);
        for (int ch = 0; ch < reverbSendBuffer.getNumChannels(); ++ch)
        {
            if (ch < numChannels)
                reverbSendBuffer.copyFrom(ch, 0, buffer, ch, 0, numSamples);
            else if (numChannels > 0)
                reverbSendBuffer.copyFrom(ch, 0, buffer, 0, 0, numSamples);
            else
                reverbSendBuffer.clear(ch, 0, numSamples);
        }
        if (numSamples > 0)
            processReverb(reverbSendBuffer);
    };

    auto crossfadeReverbInto = [&](juce::AudioBuffer<float>& dest, float mix)
    {
        // Constant-power law on the normalised wet path — identical for Algo and
        // Plate now that neither is hot. The old `mix*mix` algo curve existed only
        // to restrain the untrimmed Freeverb and made its bottom end unusable
        // (-33.6 dB W/D at mix=0.10). mix=1.0 still reaches pure wet.
        //
        // RAMPED, not stepped. The dry slope is no longer the old law's constant
        // -1: it steepens to about -8.5 near mix=1.0, so a per-block step that was
        // inaudible under `dry = 1-mix` zippers audibly here when an LFO or
        // envelope rides Reverb Mix high in its travel.
        const float wetAmt = FxMixLaw::wetGain(mix) * reverbWetTrim;
        const float dryAmt = FxMixLaw::dryGain(mix);
        // After a gap no voice sounded through (seedReverbCrossfade()), ramp
        // the dry path from this block's mix with every envelope at 0: the
        // envelopes are a starting note's, rising from 0 across the block.
        if (reverbDrySeedPending_ && numSamples > 0)
            prevReverbDry_ = FxMixLaw::dryGain(juce::jlimit(0.0f, 1.0f,
                paramCache.reverbMix->load() + modReverbMixNoEnv));
        for (int ch = 0; ch < numChannels; ++ch)
        {
            dest.applyGainRamp(ch, 0, numSamples, prevReverbDry_, dryAmt);
            dest.addFromWithRamp(ch, 0, reverbSendBuffer.getReadPointer(ch), numSamples,
                                 prevReverbWet_, wetAmt);
        }
        // Only on a real block -- see the same guard at the one-shot pre-gain
        // site above for why.
        if (numSamples > 0)
        {
            prevReverbDry_ = dryAmt;
            prevReverbWet_ = wetAmt;
        }
    };

    if (delayEnabled && reverbEnabled)
    {
        // Serial chain: delay -> reverb. The reverb send is taken AFTER the delay
        // so the delay repeats are themselves reverberated (delay INTO reverb, the
        // classic lush routing); the crossfade then sums the reverb against the
        // post-delay dry. (Previously the send was pre-delay, leaving the delay
        // running parallel PAST the reverb — the repeats were never reverberated.)
        delay.processBlock(buffer);

        addOneShots(buffer);  // one-shots skip the delay, join before the reverb send

        runReverbOnSend();

        float revMix = juce::jlimit(0.0f, 1.0f,
            paramCache.reverbMix->load() + modReverbMix);
        crossfadeReverbInto(buffer, revMix);
    }
    else if (delayEnabled)
    {
        delay.processBlock(buffer);
        addOneShots(buffer);  // one-shots bypass the delay entirely
        // Real block only -- see crossfadeReverbInto's guard above.
        if (numSamples > 0)
        {
            prevReverbDry_ = 1.0f;   // reverb bypassed: dry passes at unity, no wet
            prevReverbWet_ = 0.0f;
        }
    }
    else if (reverbEnabled)
    {
        addOneShots(buffer);  // one-shots reverberate with everything else

        runReverbOnSend();

        float revMix = juce::jlimit(0.0f, 1.0f,
            paramCache.reverbMix->load() + modReverbMix);
        crossfadeReverbInto(buffer, revMix);
    }
    else
    {
        addOneShots(buffer);  // no FX: one-shots still need to reach the output
        // Real block only -- see crossfadeReverbInto's guard above.
        if (numSamples > 0)
        {
            prevReverbDry_ = 1.0f;   // reverb bypassed: dry passes at unity, no wet
            prevReverbWet_ = 0.0f;
        }
    }
    // Whichever branch ran, the gap seedReverbCrossfade() marked is over.
    if (numSamples > 0)
        reverbDrySeedPending_ = false;

    // ── Update modulated values for GUI ghost indicators ────────────────────
    // LFO-driven ghosts run continuously (LFOs are free-running) so the user
    // sees modulation movement even between notes. Envelope-driven ghosts
    // still require active voices (envelopes only produce values when a
    // voice is playing).
    constexpr float NO_GHOST = std::numeric_limits<float>::quiet_NaN();

    {
        bool hasVoices = voiceOut.hasActiveVoices;

        // Filter cutoff ghost
        {
            bool lfoModFilter = bp.lfo1Target == LfoTarget::Filter || bp.lfo2Target == LfoTarget::Filter
                                || bp.lfo3Target == LfoTarget::Filter;
            bool envModFilter = (bp.ampTarget == EnvTarget::Filter
                                 || anyModEnvTargets(bp, EnvTarget::Filter)
                                 || bp.kbdTrack > 0.0f) && hasVoices;
            bool aftertouchModFilter = bp.filterEnabled
                                    && bp.aftertouchTargetAmt[AftertouchTarget::Cutoff] != 0.0f && hasVoices;

            if (hasVoices && (lfoModFilter || envModFilter || aftertouchModFilter))
            {
                modulatedValues.filterCutoff.store(voiceOut.lastModulatedCutoff, std::memory_order_relaxed);
            }
            else if (lfoModFilter)
            {
                // Hypothetical cutoff from base + LFO (no envelope, no kbd track).
                // Same per-destination law as the audio path: each filter-targeted
                // LFO's depth travels ModCalib::cutoffDepthCurve, the normalized
                // contributions sum, and the sum is scaled once by
                // ModCalib::kCutoffModOctaves. lastLfo*Val_ is wave·depth, and with
                // no voices sounding no envelope can be modulating that depth, so
                // the base depth from bp is the effective one.
                float hypoOct = 0.0f;
                if (bp.lfo1Target == LfoTarget::Filter) hypoOct += lastLfo1Val_ * ModCalib::cutoffDepthCurve(bp.lfo1Depth);
                if (bp.lfo2Target == LfoTarget::Filter) hypoOct += lastLfo2Val_ * ModCalib::cutoffDepthCurve(bp.lfo2Depth);
                if (bp.lfo3Target == LfoTarget::Filter) hypoOct += lastLfo3Val_ * ModCalib::cutoffDepthCurve(bp.lfo3Depth);
                float hypo = bp.baseCutoff * std::pow(2.0f, hypoOct * ModCalib::kCutoffModOctaves);
                modulatedValues.filterCutoff.store(juce::jlimit(20.0f, 20000.0f, hypo), std::memory_order_relaxed);
            }
            else
            {
                modulatedValues.filterCutoff.store(NO_GHOST, std::memory_order_relaxed);
            }
        }

        // Filter resonance ghost
        {
            const bool aftertouchModResonance = bp.filterEnabled
                                             && bp.aftertouchTargetAmt[AftertouchTarget::Resonance] != 0.0f && hasVoices;
            modulatedValues.filterResonance.store(aftertouchModResonance
                ? voiceOut.lastModulatedResonance
                : NO_GHOST, std::memory_order_relaxed);
        }

        // Scan ghost
        {
            bool lfoModScan = bp.lfo1Target == LfoTarget::Scan || bp.lfo2Target == LfoTarget::Scan
                              || bp.lfo3Target == LfoTarget::Scan;
            bool envModScan = bp.ampTarget == EnvTarget::Scan
                           || anyModEnvTargets(bp, EnvTarget::Scan);
            bool driftModScan = std::abs(bp.driftScanOffset) > 0.001f && hasVoices;
            bool scanDrivenEngineActive = (bp.engineIsWavetable || bp.engineIsFreeze) && hasVoices;

            if (scanDrivenEngineActive)
            {
                modulatedValues.scanPosition.store(voiceOut.lastModulatedScan, std::memory_order_relaxed);
            }
            else if (hasVoices && (lfoModScan || envModScan || driftModScan))
            {
                modulatedValues.scanPosition.store(voiceOut.lastModulatedScan, std::memory_order_relaxed);
            }
            else if (lfoModScan)
            {
                float hypo = bp.baseScan;
                if (bp.lfo1Target == LfoTarget::Scan) hypo += lastLfo1Val_;
                if (bp.lfo2Target == LfoTarget::Scan) hypo += lastLfo2Val_;
                if (bp.lfo3Target == LfoTarget::Scan) hypo += lastLfo3Val_;
                modulatedValues.scanPosition.store(juce::jlimit(0.0f, 1.0f, hypo), std::memory_order_relaxed);
            }
            else
            {
                modulatedValues.scanPosition.store(NO_GHOST, std::memory_order_relaxed);
            }
        }

        // Noise level ghost
        {
            bool lfoModNoise = bp.lfo1Target == LfoTarget::NoiseLevel || bp.lfo2Target == LfoTarget::NoiseLevel
                               || bp.lfo3Target == LfoTarget::NoiseLevel;
            bool envModNoise = bp.ampTarget == EnvTarget::NoiseLevel
                            || anyModEnvTargets(bp, EnvTarget::NoiseLevel);

            if (hasVoices && (lfoModNoise || envModNoise))
            {
                modulatedValues.noiseLevel.store(
                    voiceOut.lastModulatedNoiseLevel, std::memory_order_relaxed);
            }
            else if (lfoModNoise)
            {
                float hypo = bp.noiseLevel;
                if (bp.lfo1Target == LfoTarget::NoiseLevel) hypo += lastLfo1Val_;
                if (bp.lfo2Target == LfoTarget::NoiseLevel) hypo += lastLfo2Val_;
                if (bp.lfo3Target == LfoTarget::NoiseLevel) hypo += lastLfo3Val_;
                modulatedValues.noiseLevel.store(
                    juce::jlimit(0.0f, 1.0f, hypo), std::memory_order_relaxed);
            }
            else
            {
                modulatedValues.noiseLevel.store(NO_GHOST, std::memory_order_relaxed);
            }
        }

        // LFO1/2 Rate/Depth ghost (env → LFO modulation, requires active voices)
        if (!skipSynthesis)
        {
            bool lfo1RateMod  = bp.ampTarget == EnvTarget::LFO1Rate
                              || anyModEnvTargets(bp, EnvTarget::LFO1Rate);
            bool lfo1DepthMod = bp.ampTarget == EnvTarget::LFO1Depth
                              || anyModEnvTargets(bp, EnvTarget::LFO1Depth);
            modulatedValues.lfo1Rate.store(lfo1RateMod ? lfo1.getRate() : NO_GHOST, std::memory_order_relaxed);
            float ghostLfo1Depth = bp.lfo1Depth;
            if (bp.ampTarget == EnvTarget::LFO1Depth) ghostLfo1Depth = applyNormalizedOffset(ghostLfo1Depth, voiceOut.lastAmpVal);
            for (int i = 0; i < kNumModEnvs; ++i)
                if (bp.modEnv[i].target == EnvTarget::LFO1Depth) ghostLfo1Depth = applyNormalizedOffset(ghostLfo1Depth, voiceOut.lastModVal[i]);
            modulatedValues.lfo1Depth.store(lfo1DepthMod ? ghostLfo1Depth : NO_GHOST, std::memory_order_relaxed);

            bool lfo2RateMod  = bp.ampTarget == EnvTarget::LFO2Rate
                              || anyModEnvTargets(bp, EnvTarget::LFO2Rate);
            bool lfo2DepthMod = bp.ampTarget == EnvTarget::LFO2Depth
                              || anyModEnvTargets(bp, EnvTarget::LFO2Depth);
            modulatedValues.lfo2Rate.store(lfo2RateMod ? lfo2.getRate() : NO_GHOST, std::memory_order_relaxed);
            float ghostLfo2Depth = bp.lfo2Depth;
            if (bp.ampTarget == EnvTarget::LFO2Depth) ghostLfo2Depth = applyNormalizedOffset(ghostLfo2Depth, voiceOut.lastAmpVal);
            for (int i = 0; i < kNumModEnvs; ++i)
                if (bp.modEnv[i].target == EnvTarget::LFO2Depth) ghostLfo2Depth = applyNormalizedOffset(ghostLfo2Depth, voiceOut.lastModVal[i]);
            modulatedValues.lfo2Depth.store(lfo2DepthMod ? ghostLfo2Depth : NO_GHOST, std::memory_order_relaxed);

            bool lfo3RateMod  = bp.ampTarget == EnvTarget::LFO3Rate
                              || anyModEnvTargets(bp, EnvTarget::LFO3Rate);
            bool lfo3DepthMod = bp.ampTarget == EnvTarget::LFO3Depth
                              || anyModEnvTargets(bp, EnvTarget::LFO3Depth);
            modulatedValues.lfo3Rate.store(lfo3RateMod ? lfo3.getRate() : NO_GHOST, std::memory_order_relaxed);
            float ghostLfo3Depth = bp.lfo3Depth;
            if (bp.ampTarget == EnvTarget::LFO3Depth) ghostLfo3Depth = applyNormalizedOffset(ghostLfo3Depth, voiceOut.lastAmpVal);
            for (int i = 0; i < kNumModEnvs; ++i)
                if (bp.modEnv[i].target == EnvTarget::LFO3Depth) ghostLfo3Depth = applyNormalizedOffset(ghostLfo3Depth, voiceOut.lastModVal[i]);
            modulatedValues.lfo3Depth.store(lfo3DepthMod ? ghostLfo3Depth : NO_GHOST, std::memory_order_relaxed);
        }
        else
        {
            modulatedValues.lfo1Rate.store(NO_GHOST, std::memory_order_relaxed);
            modulatedValues.lfo1Depth.store(NO_GHOST, std::memory_order_relaxed);
            modulatedValues.lfo2Rate.store(NO_GHOST, std::memory_order_relaxed);
            modulatedValues.lfo2Depth.store(NO_GHOST, std::memory_order_relaxed);
            modulatedValues.lfo3Rate.store(NO_GHOST, std::memory_order_relaxed);
            modulatedValues.lfo3Depth.store(NO_GHOST, std::memory_order_relaxed);
        }

        // LFO → Drift depth ghosts
        {
            auto computeDriftDepthGhost = [&](const char* paramId,
                                              int target,
                                              int driftTarget) -> float
            {
                // While a take freezes a generation slot, its Amount modulation is
                // suspended (see updateDriftState) — a ghost still sweeping there
                // would show a movement the engine has stopped reading.
                if (driftGenHold_.load(std::memory_order_relaxed)
                    && DriftLFO::isGenerationTarget(driftTarget))
                    return NO_GHOST;
                bool lfo1Mod = bp.lfo1Target == target;
                bool lfo2Mod = bp.lfo2Target == target;
                bool lfo3Mod = bp.lfo3Target == target;
                if (!lfo1Mod && !lfo2Mod && !lfo3Mod)
                    return NO_GHOST;

                float depth = paramHandoff_.load(paramId);
                if (lfo1Mod)
                    depth = applyNormalizedOffset(depth, lastLfo1Val_);
                if (lfo2Mod)
                    depth = applyNormalizedOffset(depth, lastLfo2Val_);
                if (lfo3Mod)
                    depth = applyNormalizedOffset(depth, lastLfo3Val_);
                return depth;
            };

            modulatedValues.drift1Depth.store(
                computeDriftDepthGhost(PID::drift1Depth, LfoTarget::Drift1Depth,
                                       static_cast<int>(paramCache.drift1Target->load())),
                std::memory_order_relaxed);
            modulatedValues.drift2Depth.store(
                computeDriftDepthGhost(PID::drift2Depth, LfoTarget::Drift2Depth,
                                       static_cast<int>(paramCache.drift2Target->load())),
                std::memory_order_relaxed);
            modulatedValues.drift3Depth.store(
                computeDriftDepthGhost(PID::drift3Depth, LfoTarget::Drift3Depth,
                                       static_cast<int>(paramCache.drift3Target->load())),
                std::memory_order_relaxed);
        }

        // Delay/Reverb ghosts (modulated by env or LFO targeting them)
        {
            bool dlyTimeMod = modDelayTime != 0.0f;
            bool dlyFbMod   = modDelayFb != 0.0f;
            bool dlyMixMod  = modDelayMix != 0.0f;
            bool revMixMod  = modReverbMix != 0.0f;
            const int delayClockGhost = static_cast<int>(paramCache.delayClockMode->load());
            const float delayBaseGhost = (delayClockGhost == ClockMode::Off)
                ? paramCache.delayTime->load()
                : ClockSync::computeDelayMs(syncBpm,
                    static_cast<int>(paramCache.delayClockDivision->load()));
            modulatedValues.delayTime.store(dlyTimeMod && delayEnabled
                ? juce::jlimit(1.0f, 2000.0f, delayBaseGhost * (1.0f + modDelayTime))
                : NO_GHOST, std::memory_order_relaxed);
            modulatedValues.delayFeedback.store(dlyFbMod && delayEnabled
                ? juce::jlimit(0.0f, 0.95f, paramCache.delayFeedback->load() * (1.0f + modDelayFb))
                : NO_GHOST, std::memory_order_relaxed);
            modulatedValues.delayMix.store(dlyMixMod && delayEnabled
                ? juce::jlimit(0.0f, 1.0f, paramCache.delayMix->load() + modDelayMix)
                : NO_GHOST, std::memory_order_relaxed);
            modulatedValues.reverbMix.store(revMixMod && reverbEnabled
                ? juce::jlimit(0.0f, 1.0f, paramCache.reverbMix->load() + modReverbMix)
                : NO_GHOST, std::memory_order_relaxed);
        }
    }

    // ── Master volume ───────────────────────────────────────────────────────
    // A moved master_vol ramps as a raised cosine (applyGainRampShaped) over
    // kMasterRampMs -- or the whole block, when the block is shorter -- instead
    // of stepping at the block boundary, where it used to click. See
    // kMasterRampMs's comment for why master gets the short declick rather
    // than the one-block ramp the output gain below still uses. Unchanged, it
    // is the single multiply it always was.
    if (juce::exactlyEqual(masterGainPrev_, masterGain))
        buffer.applyGain(masterGain);
    else
        applyGainRampShaped(buffer, numSamples, masterGainPrev_, masterGain, masterRampLen);
    // Only on a real block -- see the same guard at the one-shot pre-gain site
    // above for why.
    if (numSamples > 0)
        masterGainPrev_ = masterGain;

    // ── Output gain ─────────────────────────────────────────────────────────
    // The static half of what juce::dsp::Limiter used to do here. Ramped across
    // the block, because a moved control would otherwise step the whole mix by
    // whatever the control moved -- the widget smoothed the same value over
    // 1 ms for the same reason.
    {
        // outputGainNow was read once, above at the one-shot pre-gain site (see
        // its comment). Its one input is a control, not anything the sounding
        // voices do, so this gain cannot couple one held note to another. A move
        // of the control ramps as a raised cosine
        // (applyGainRampShaped), whose zero slope at both ends leaves no corner
        // for a large step to click on: across the block, or over master
        // volume's kMasterRampMs when master_vol moves in the same block (see
        // outputRampLen). Unchanged, the gain is constant.
        if (juce::exactlyEqual(outputGainPrev_, outputGainNow))
            buffer.applyGainRamp(0, numSamples, outputGainPrev_, outputGainNow);
        else
            applyGainRampShaped(buffer, numSamples, outputGainPrev_, outputGainNow, outputRampLen);
        // Only on a real block -- see the same guard at the one-shot pre-gain
        // site above for why.
        if (numSamples > 0)
            outputGainPrev_ = outputGainNow;
    }

    // ── Output ceiling: the STANDALONE only ─────────────────────────────────
    // A host carries float and lets a plugin exceed 0 dBFS; the standalone hands
    // its buffer to a converter that clips hard, so only it needs a bound. Both
    // used to get the same stage because both run this function, which is how
    // the plugin came to carry the standalone's converter protection -- and, in
    // the compressor that stage used to be, a coupling between every sounding
    // voice. Memoryless here, so meeting the ceiling costs the waveform its top
    // and not every held note its level. See dsp/Limiter.h for what it does and
    // does not promise.
    //
    // The non-finite scrub is NOT gated: the widget's own unconditional
    // clip(-1, 1) used to keep an Inf from reaching any host, and removing the
    // stage from plugin builds was meant to free the LEVEL, not that.
    OutputCeiling::scrubNonFinite(buffer);
    if (wrapperType == wrapperType_Standalone)
        outputCeiling.processBlock(buffer);

    midiClockBlockStart_ += static_cast<uint64_t>(numSamples);
}

// The VST3 and AU wrappers call this instead of processBlock while the host
// has the plugin bypassed, so processBlock -- the only other place the three
// output-stage gains are advanced -- never runs. Left alone, the first block
// after un-bypassing would ramp from whatever those gains were when the
// bypass began, however long ago and however far master_vol or
// limiterThresh have moved since. Same fix as the deep-idle re-seed, for
// the same reason. The reverb crossfade is left where it was: a held note
// resumes through it (see seedReverbCrossfade()).
void T5ynthProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    noteHostBlock (juce::Time::getHighResolutionTicks(), buffer.getNumSamples());
    if (! LaunchControlXLLeds::midiSourcesKnown.load(std::memory_order_relaxed))
        dawModeEchoFilter_.process(midiMessages, arpFilteredMidi_, buffer.getNumSamples());
    seedOutputStageGains();
    settleSnapFadeWhileSilent();
    AudioProcessor::processBlockBypassed(buffer, midiMessages);
}

// ── Snap switch fade ─────────────────────────────────────────────────────────
// BJ, 2026-09-27, on a Snap switch that crackled on every recall: *„WAS BITTE
// IST KOMPLIZIERT DARAN HIER EIN KURZES XFADE ZU VERWENDEN"*. A recall changes
// most of the patch at once -- parameters, markers, sample -- so the recall is
// written in silence: the voice sum fades out over kSnapFadeMs, the message
// thread writes the snap, and the voice sum fades back in over the same time.
// Delay and reverb sit after the fade and keep sounding across it. The cost: a
// dip of the dry sound of 2 x kSnapFadeMs plus the time the parameter writes
// take (a few ms), and the recall reaching the sound kSnapFadeMs plus up to one
// block later. A new sample the snap brings arrives after the fade-in and is
// crossfaded by the engines' own Regen XFade morph, as any regeneration is.
//
// Not in an offline render (isNonRealtime): the render thread would keep
// rendering the silence at many times real time while the message thread
// writes the snap, and the bounce would carry a gap of that length.
static constexpr double kSnapFadeMs = 5.0;

void T5ynthProcessor::snapFadeOut()
{
    if (isNonRealtime())
        return;
    snapFadeState_.store (kSnapFadeClosing, std::memory_order_release);
    // Long enough for the fade plus three of the host's periods, however long
    // they are, so a host calling every 85 ms (4096 frames) is waited for. A
    // host that runs no block at all is not sounding either, and after this
    // the snap is written anyway.
    const double waitMs = kSnapFadeMs + 20.0 + 3.0 * (double) hostPeriodMs_.load (std::memory_order_relaxed);
    const double t0 = juce::Time::getMillisecondCounterHiRes();
    while (snapFadeState_.load (std::memory_order_acquire) == kSnapFadeClosing
           && juce::Time::getMillisecondCounterHiRes() - t0 < waitMs)
        juce::Thread::sleep (1);
}

void T5ynthProcessor::snapFadeIn()
{
    // One read-modify-write loop, not two separate exchanges: the audio thread
    // can move Closing to Closed between two of them, and both would miss.
    int s = snapFadeState_.load (std::memory_order_acquire);
    while (s == kSnapFadeClosing || s == kSnapFadeClosed)
        if (snapFadeState_.compare_exchange_weak (s, kSnapFadeOpening, std::memory_order_acq_rel))
            return;
}

void T5ynthProcessor::noteHostBlock (juce::int64 startTicks, int numSamples) noexcept
{
    const double blockMs = 1000.0 * numSamples / juce::jmax (1.0, getSampleRate());
    double periodMs = (double) hostPeriodMs_.load (std::memory_order_relaxed);
    if (prevBlockStartTicks_ != 0)
    {
        const double gapMs = 1000.0 * (double) (startTicks - prevBlockStartTicks_)
                           / (double) juce::Time::getHighResolutionTicksPerSecond();
        // A gap of kSnapHostPauseMs is the host pausing, not its period: keep
        // what was measured before it.
        if (gapMs >= 0.0 && gapMs < kSnapHostPauseMs)
            periodMs = juce::jmax (gapMs, blockMs, periodMs * juce::jmax (0.0, 1.0 - gapMs / 2000.0));
    }
    else
    {
        periodMs = juce::jmax (periodMs, blockMs);
    }
    prevBlockStartTicks_ = startTicks;
    // Capped at the pause length, so no block size -- or a host reporting a
    // sample rate of 0 -- can stretch snapFadeOut's wait past 25 ms + 3 x that.
    hostPeriodMs_.store ((float) juce::jmin (periodMs, kSnapHostPauseMs), std::memory_order_relaxed);
}

void T5ynthProcessor::applySnapFade (juce::AudioBuffer<float>& buffer, int numSamples) noexcept
{
    if (numSamples <= 0)
        return;

    const int state = snapFadeState_.load (std::memory_order_acquire);
    const bool closing = (state == kSnapFadeClosing || state == kSnapFadeClosed);
    const float target = closing ? 0.0f : 1.0f;

    if (! juce::exactlyEqual (snapFadePos_, target))
    {
        const float step = (float) (1000.0 / (kSnapFadeMs * getSampleRate()));
        const bool write = ! buffer.hasBeenCleared();
        const int numCh = buffer.getNumChannels();
        auto* const* ch = write ? buffer.getArrayOfWritePointers() : nullptr;
        for (int i = 0; i < numSamples; ++i)
        {
            snapFadePos_ = closing ? juce::jmax (0.0f, snapFadePos_ - step)
                                   : juce::jmin (1.0f, snapFadePos_ + step);
            if (write)
            {
                const float g = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::pi * snapFadePos_);
                for (int c = 0; c < numCh; ++c)
                    ch[c][i] *= g;
            }
        }
    }
    else if (closing)
    {
        buffer.clear (0, numSamples);
    }

    if (state == kSnapFadeClosing && snapFadePos_ <= 0.0f)
    {
        int expected = kSnapFadeClosing;
        snapFadeState_.compare_exchange_strong (expected, kSnapFadeClosed, std::memory_order_acq_rel);
    }
    else if (state == kSnapFadeOpening && snapFadePos_ >= 1.0f)
    {
        int expected = kSnapFadeOpening;
        snapFadeState_.compare_exchange_strong (expected, kSnapFadeOpen, std::memory_order_acq_rel);
    }
}

void T5ynthProcessor::settleSnapFadeWhileSilent() noexcept
{
    int expected = kSnapFadeClosing;
    if (snapFadeState_.compare_exchange_strong (expected, kSnapFadeClosed, std::memory_order_acq_rel))
    {
        snapFadePos_ = 0.0f;
        return;
    }
    expected = kSnapFadeOpening;
    if (snapFadeState_.compare_exchange_strong (expected, kSnapFadeOpen, std::memory_order_acq_rel))
    {
        snapFadePos_ = 1.0f;
        return;
    }
    snapFadePos_ = (snapFadeState_.load (std::memory_order_acquire) == kSnapFadeClosed) ? 0.0f : 1.0f;
}

T5ynthProcessor::WtTraversalMapping T5ynthProcessor::makeWtTraversalMapping(int totalSamples) const
{
    const float p1 = masterSampler.getStartPos();
    const float p2 = masterSampler.getLoopStart();
    const float p3 = masterSampler.getLoopEnd();

    return makeWtTraversalMapping(totalSamples, p1, p2, p3);
}

T5ynthProcessor::WtTraversalMapping T5ynthProcessor::makeWtTraversalMapping(int totalSamples,
                                                                            float p1,
                                                                            float p2,
                                                                            float p3) const
{
    WtTraversalMapping mapping;

    mapping.extractStart = juce::jlimit(0.0f, 1.0f, std::min(p1, p2));
    mapping.extractEnd = juce::jlimit(0.0f, 1.0f, std::max(p1, p3));

    const float minWidth = totalSamples > 0
        ? 4.0f / static_cast<float>(totalSamples)
        : 0.01f;
    if (mapping.extractEnd - mapping.extractStart < minWidth)
    {
        mapping.extractEnd = juce::jmin(1.0f, mapping.extractStart + minWidth);
        if (mapping.extractEnd - mapping.extractStart < minWidth)
            mapping.extractStart = juce::jmax(0.0f, mapping.extractEnd - minWidth);
    }

    const float extractWidth = juce::jmax(0.0001f, mapping.extractEnd - mapping.extractStart);
    const float invWidth = 1.0f / extractWidth;

    mapping.startInExtract = juce::jlimit(0.0f, 1.0f, (p1 - mapping.extractStart) * invWidth);
    mapping.loopStartInExtract = juce::jlimit(0.0f, 1.0f, (p2 - mapping.extractStart) * invWidth);
    mapping.loopEndInExtract = juce::jlimit(0.0f, 1.0f, (p3 - mapping.extractStart) * invWidth);
    mapping.regionSamples = juce::jmax(1,
        static_cast<int>(std::round(extractWidth * static_cast<float>(juce::jmax(1, totalSamples)))));

    return mapping;
}

void T5ynthProcessor::syncWavetableTraversal(double bufferSampleRate, int totalSamples)
{
    if (totalSamples <= 0)
        return;

    const auto mapping = makeWtTraversalMapping(totalSamples);
    masterSampler.setWtExtractStart(mapping.extractStart);
    masterSampler.setWtExtractEnd(mapping.extractEnd);

    auto loopMode = masterSampler.getLoopMode();
    WavetableOscillator::LoopMode oscLoopMode;
    switch (loopMode)
    {
        case SamplePlayer::LoopMode::OneShot:  oscLoopMode = WavetableOscillator::LoopMode::OneShot;  break;
        case SamplePlayer::LoopMode::PingPong: oscLoopMode = WavetableOscillator::LoopMode::PingPong; break;
        default:                               oscLoopMode = WavetableOscillator::LoopMode::Loop;     break;
    }

    masterOsc.setAutoScanStartPos(mapping.startInExtract);
    masterOsc.setAutoScanLoop(mapping.loopStartInExtract, mapping.loopEndInExtract, oscLoopMode);
    if (paramCache.wtAutoScan->load() > 0.5f)
    {
        masterOsc.setAutoScan(true);
        masterOsc.setAutoScanRate(bufferSampleRate, mapping.regionSamples);
    }
    else
    {
        masterOsc.setAutoScan(false);
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// MPE zone layout — juce::MPEZoneLayout, plus this synth's three deviations
// from it. Everything here runs on the audio thread and allocates nothing;
// tools/measure_mpe_instrument_rt.cpp is the measurement.
// ═══════════════════════════════════════════════════════════════════════════

bool T5ynthProcessor::handleMpeRpnByte(int channel, int cc, int value7) noexcept
{
    // Both detectors see the same bytes in the same order, so they stay in step.
    // This one exists only to answer what the layout cannot be asked: WHICH
    // parameter a completed RPN carried, and with what value.
    const auto channelBit = static_cast<juce::uint16>(1u << (channel - 1));

    if (isNrpnSelectController(cc))
    {
        // Remembered, and passed to NOBODY -- not to either detector, and not
        // consumed. CC98/CC99 stay bindable, which in XL DAW mode they must:
        // there they are the Lfo3 Amt and Drift3 Rate encoders.
        mpeNrpnSelected_ = static_cast<juce::uint16>(mpeNrpnSelected_ | channelBit);
        return false;
    }

    if (cc == 6 && (mpeNrpnSelected_ & channelBit) != 0)
        return false;   // an NRPN's data byte. Not a bend range, not a zone.

    // An RPN selection replaces the NRPN one, exactly as the register does.
    mpeNrpnSelected_ = static_cast<juce::uint16>(mpeNrpnSelected_ & ~channelBit);

    const auto parsed = mpeRpnWatcher_.tryParse(channel, cc, value7);

    // The layout sees the same bytes, minus the data byte that COMPLETES RPN 0.
    // It would store a bend range nothing here reads -- the pair below is this
    // synth's -- and it range-checks the value already in the zone while
    // assigning the new one unchecked, so a controller transmitting a range
    // above 96 fires JUCE's own assertion from the audio thread on the next
    // change (juce_MPEZoneLayout.cpp:150-168).
    //
    // parsed->isNRPN is deliberately NOT tested here or below: ChannelState
    // sets it only from CC98/CC99, which the early return above keeps out of
    // this detector entirely, so it is permanently false. Testing it would
    // read as the protection -- and the protection is that the bytes never
    // arrive.
    const bool completesBendRangeRpn = parsed.has_value()
                                       && parsed->parameterNumber == 0;

    if (! completesBendRangeRpn)
        mpeZones_.processNextMidiEvent(juce::MidiMessage::controllerEvent(channel, cc, value7));

    const bool actedOn = parsed.has_value()
                         && (parsed->parameterNumber == 0
                             || parsed->parameterNumber == juce::MPEMessages::zoneLayoutMessagesRpnNumber);

    if (actedOn && parsed->parameterNumber == 0)
    {
        // Pitch Bend Sensitivity. MPE puts one range on the master channel and
        // another on the members, and MPEZoneLayout stores them that way; this
        // synth keeps ONE pair for the whole instrument, which is what every
        // call site assumes and what survives a later zone declaration.
        //
        // A master-channel RPN therefore reaches the MEMBERS too. That is not
        // an oversight: a LinnStrument transmits its Bend Range on the master
        // channel only, and taking MPE at its word there leaves its member
        // notes bending at the default instead of the range the player set.
        //
        // The floor of 1 is the hand-written parser's -- a transmitted 0 meant
        // one semitone, not none. Value 0 is what a controller sends to mean
        // "no bend", and honouring that would silently disable pitch bend.
        const int range = std::max(1, value7);
        mpePerNoteBendRangeInForce_.store (range, std::memory_order_relaxed);
        if (isMpeMasterChannel(channel))
            mpeMasterBendRangeInForce_.store (range, std::memory_order_relaxed);

        // For the MPE tab: that a range was transmitted AT ALL is the answer to
        // the question the settings under it exist for.
        mpeObs_.rpnRange.store (range, std::memory_order_relaxed);
        mpeObs_.rpnChannel.store (channel, std::memory_order_relaxed);
        mpeObs_.messages.fetch_add (1, std::memory_order_relaxed);
    }
    else if (actedOn)
    {
        // The layout has ALREADY consumed this event above, so the zone it
        // describes is the one to publish. Audio thread, where the layout lives.
        const auto lower = mpeZones_.getLowerZone();
        const auto upper = mpeZones_.getUpperZone();
        mpeObs_.memberChannels.store (lower.isActive() ? lower.numMemberChannels : 0,
                                      std::memory_order_relaxed);
        mpeObs_.upperZone.store (upper.isActive(), std::memory_order_relaxed);
        mpeObs_.mcmSeen.store (true, std::memory_order_relaxed);
        mpeObs_.messages.fetch_add (1, std::memory_order_relaxed);

        // The MPE Configuration Message is a one-shot declaration, but
        // MidiRPNDetector keeps the selected parameter latched per channel --
        // so the NEXT CC6 on this channel, a bound fader included, would be
        // read as another zone message and rewrite the layout from its
        // position. The layout itself is now juce::MPEZoneLayout's to keep.
        deselectMpeRpn(channel, /*lsbOnly=*/true);
    }

    // CC100/CC101 are RPN selection and nothing else, so they are always
    // consumed. A CC6 is only ours when it completed an RPN we act on;
    // otherwise it falls through to the user bindings below, exactly as it did
    // before.
    return cc != 6 || actedOn;
}

void T5ynthProcessor::deselectMpeRpn(int channel, bool lsbOnly) noexcept
{
    // Expressed as the MIDI a controller would send, so the library's own
    // detectors do the deselecting and no parser state is kept here -- bar the
    // one bit the library has no place for.
    mpeNrpnSelected_ = static_cast<juce::uint16>(mpeNrpnSelected_ & ~(1u << (channel - 1)));

    const auto feed = [this, channel](int cc, int value)
    {
        mpeRpnWatcher_.tryParse(channel, cc, value);
        mpeZones_.processNextMidiEvent(juce::MidiMessage::controllerEvent(channel, cc, value));
    };

    if (! lsbOnly)
        feed(101, 0x7F);

    // The LSB alone after a zone message: CC100=0 followed by CC6 is a legal way
    // for a controller to send a bend range next, and it must still find RPN 0's
    // MSB waiting.
    feed(100, 0x7F);
}

void T5ynthProcessor::updateDriftState(int numSamples, float syncBpm)
{
    driftLfo.setRegenMode(static_cast<int>(paramCache.driftRegen->load()));

    const int d1t = static_cast<int>(paramCache.drift1Target->load());
    const int d2t = static_cast<int>(paramCache.drift2Target->load());
    const int d3t = static_cast<int>(paramCache.drift3Target->load());

    bool driftHasTarget = (d1t != 0) || (d2t != 0) || (d3t != 0);
    bool hasOsc = false;
    for (int t : { d1t, d2t, d3t })
        if ((t >= DriftLFO::TgtAlpha && t <= DriftLFO::TgtAxis3)
            || t == DriftLFO::TgtNoise || t == DriftLFO::TgtMagnitude
            || t == DriftLFO::TgtResynth)
            hasOsc = true;

    driftHasOscTarget.store(hasOsc, std::memory_order_relaxed);
    driftRegenMode.store(static_cast<int>(paramCache.driftRegen->load()),
                         std::memory_order_relaxed);
    driftRegenBpm.store(syncBpm, std::memory_order_relaxed);

    bool driftManualEnable = paramCache.driftEnabled->load() > 0.5f;
    driftLfo.setEnabled(driftHasTarget || driftManualEnable);

    // Per-Drift sync-rate resolution — same pattern as LFO override.
    auto driftRate = [&](const char* clockPid, const char* divPid, const char* ratePid) {
        const int cm = static_cast<int>(paramHandoff_.load(clockPid));
        if (cm == ClockMode::Off)
            return paramHandoff_.load(ratePid);
        const int divIdx = juce::jlimit(0, DriftDivision::kCount - 1,
            static_cast<int>(paramHandoff_.load(divPid)));
        return ClockSync::computeRateFromFactor(syncBpm, DriftDivision::kFactor[divIdx]);
    };

    // LFO1/2/3 → Drift1/2/3 Amt must land HERE, before tick()/getOffsetForTarget
    // below consume driftLfo's depth — every real consumer of that depth (the
    // Alpha/Axis/Noise/Magnitude/Resynth offsets further down in this
    // function, plus WtScan/Filter/Pitch/EnvAmt and Delay/Reverb right after
    // this function returns) reads it within THIS block, so a later overwrite
    // is silently discarded on the very next call. bp isn't populated yet at
    // this point in processBlock, so read the LFO targets straight off
    // paramCache; lastLfoXVal_ is the previous block's LFO end-value (this
    // block's own LFOs haven't ticked yet either) — the ghost computation
    // further down uses the SAME member, just refreshed to this block's value
    // by the time it reads it, so ghost and sound are one block apart, same
    // lag as every other block-rate LFO ghost/effect pair in this file.
    const int lt1 = static_cast<int>(paramCache.lfo1Target->load());
    const int lt2 = static_cast<int>(paramCache.lfo2Target->load());
    const int lt3 = static_cast<int>(paramCache.lfo3Target->load());
    // Offline cache take, read here because the DEPTH has to freeze with the phase:
    // getOffsetForTarget multiplies the two, so a main LFO routed to Drift-N Amt
    // would keep a "held" generation value moving in real time and put machine
    // timing straight back into the recorded trajectory. The knob alone is also what
    // the take's precondition judges on (PromptPanel::driftCanCarryATake), so both
    // ends speak about the same quantity. Audible slots keep their modulation.
    const bool genHold = driftGenHold_.load(std::memory_order_relaxed);
    auto modulatedDriftDepth = [&](const ParamHandoff::Ref& depthParam, int target,
                                   int driftTarget)
    {
        float depth = depthParam->load();
        if (genHold && DriftLFO::isGenerationTarget(driftTarget))
            return depth;
        if (lt1 == target) depth = applyNormalizedOffset(depth, lastLfo1Val_);
        if (lt2 == target) depth = applyNormalizedOffset(depth, lastLfo2Val_);
        if (lt3 == target) depth = applyNormalizedOffset(depth, lastLfo3Val_);
        return depth;
    };

    driftLfo.setLfoRate(0, driftRate(PID::drift1ClockMode, PID::drift1ClockDivision, PID::drift1Rate));
    driftLfo.setLfoDepth(0, modulatedDriftDepth(paramCache.drift1Depth, LfoTarget::Drift1Depth, d1t));
    driftLfo.setLfoTarget(0, d1t);
    driftLfo.setLfoWaveform(0, static_cast<int>(paramCache.drift1Wave->load()));
    driftLfo.setLfoRate(1, driftRate(PID::drift2ClockMode, PID::drift2ClockDivision, PID::drift2Rate));
    driftLfo.setLfoDepth(1, modulatedDriftDepth(paramCache.drift2Depth, LfoTarget::Drift2Depth, d2t));
    driftLfo.setLfoTarget(1, d2t);
    driftLfo.setLfoWaveform(1, static_cast<int>(paramCache.drift2Wave->load()));
    driftLfo.setLfoRate(2, driftRate(PID::drift3ClockMode, PID::drift3ClockDivision, PID::drift3Rate));
    driftLfo.setLfoDepth(2, modulatedDriftDepth(paramCache.drift3Depth, LfoTarget::Drift3Depth, d3t));
    driftLfo.setLfoTarget(2, d3t);
    driftLfo.setLfoWaveform(2, static_cast<int>(paramCache.drift3Wave->load()));

    // Offline cache take. The hold has to be applied before the step and the step
    // before the tick: the step is the take's move from one cache point to the
    // next and must travel at the rates just written above, and it must land
    // before tick() so a single block cannot both step and free-run. exchange()
    // rather than load+store so a step requested between the two never vanishes.
    driftLfo.setGenerationHold(genHold);
    const float pendingDriftStep = driftGenStepSec_.exchange(0.0f, std::memory_order_relaxed);
    if (pendingDriftStep > 0.0f)
        driftLfo.stepGenerationTargets(static_cast<double>(pendingDriftStep));

    driftLfo.tick(static_cast<double>(numSamples) / getSampleRate());

    static constexpr float NO_GHOST = std::numeric_limits<float>::quiet_NaN();
    const float alphaOff = driftLfo.getOffsetForTarget(DriftLFO::TgtAlpha);
    const float ax1Off   = driftLfo.getOffsetForTarget(DriftLFO::TgtAxis1);
    const float ax2Off   = driftLfo.getOffsetForTarget(DriftLFO::TgtAxis2);
    const float ax3Off   = driftLfo.getOffsetForTarget(DriftLFO::TgtAxis3);
    const float noiseOff = driftLfo.getOffsetForTarget(DriftLFO::TgtNoise);
    const float magOff   = driftLfo.getOffsetForTarget(DriftLFO::TgtMagnitude);
    const float resynthOff = driftLfo.getOffsetForTarget(DriftLFO::TgtResynth);
    const float baseAlpha = paramCache.genAlpha->load();
    const float baseNoise = paramCache.genNoise->load();
    const float baseMag = paramCache.genMagnitude->load();
    const float baseResynth = paramCache.resynthAmount->load();

    modulatedValues.driftAlpha.store(
        std::abs(alphaOff) > 0.001f ? baseAlpha + alphaOff : NO_GHOST,
        std::memory_order_relaxed);
    modulatedValues.driftAxis1.store(
        std::abs(ax1Off) > 0.001f ? ax1Off : NO_GHOST, std::memory_order_relaxed);
    modulatedValues.driftAxis2.store(
        std::abs(ax2Off) > 0.001f ? ax2Off : NO_GHOST, std::memory_order_relaxed);
    modulatedValues.driftAxis3.store(
        std::abs(ax3Off) > 0.001f ? ax3Off : NO_GHOST, std::memory_order_relaxed);
    modulatedValues.driftNoise.store(
        std::abs(noiseOff) > 0.001f ? baseNoise + noiseOff : NO_GHOST,
        std::memory_order_relaxed);
    modulatedValues.driftMagnitude.store(
        std::abs(magOff) > 0.001f ? baseMag + magOff : NO_GHOST,
        std::memory_order_relaxed);
    modulatedValues.driftResynth.store(
        std::abs(resynthOff) > 0.001f ? juce::jlimit(0.0f, 1.0f, baseResynth + resynthOff)
                                      : NO_GHOST,
        std::memory_order_relaxed);
}

bool T5ynthProcessor::seqRunningNow() const
{
    return paramCache.seqRunning->load() > 0.5f;
}

// ─── Phrase sequencer ───────────────────────────────────────────────────────

static_assert(PhrPart::Bass == static_cast<int>(PhraseModel::Part::Bass)
              && PhrPart::Riff == static_cast<int>(PhraseModel::Part::Riff)
              && PhrPart::Lead == static_cast<int>(PhraseModel::Part::Lead)
              && PhrPart::Stab == static_cast<int>(PhraseModel::Part::Stab),
              "PhrPart index order must equal PhraseModel::Part.");
static_assert(PhrHarm::Pedal == static_cast<int>(PhraseModel::Harm::Pedal)
              && PhrHarm::Keys == static_cast<int>(PhraseModel::Harm::Keys)
              && PhrHarm::Chords == static_cast<int>(PhraseModel::Harm::Chords),
              "PhrHarm index order must equal PhraseModel::Harm.");
static_assert(PhrForm::Loop == static_cast<int>(PhraseModel::Form::Loop)
              && PhrForm::AAAB == static_cast<int>(PhraseModel::Form::AAAB)
              && PhrForm::AABA == static_cast<int>(PhraseModel::Form::AABA)
              && PhrForm::ABAB == static_cast<int>(PhraseModel::Form::ABAB),
              "PhrForm index order must equal PhraseModel::Form.");
static_assert(PhrLayer::Off == static_cast<int>(PhraseModel::Layer::Off)
              && PhrLayer::Octave == static_cast<int>(PhraseModel::Layer::Octave)
              && PhrLayer::Chord == static_cast<int>(PhraseModel::Layer::Chord)
              && PhrLayer::Answer == static_cast<int>(PhraseModel::Layer::Answer)
              && PhrLayer::ChordPlus == static_cast<int>(PhraseModel::Layer::ChordPlus),
              "PhrLayer index order must equal PhraseModel::Layer.");
static_assert((1 << PhrExt::T3) == static_cast<int>(PhraseModel::Ext::T3)
              && (1 << PhrExt::T5) == static_cast<int>(PhraseModel::Ext::T5)
              && (1 << PhrExt::T6) == static_cast<int>(PhraseModel::Ext::T6)
              && (1 << PhrExt::T7) == static_cast<int>(PhraseModel::Ext::T7)
              && (1 << PhrExt::T9) == static_cast<int>(PhraseModel::Ext::T9)
              && (1 << PhrExt::T11) == static_cast<int>(PhraseModel::Ext::T11),
              "PhrExt's order must be that of PhraseModel::Ext's bits.");

PhraseModel::Config T5ynthProcessor::phraseConfigFromParams(int part) const
{
    auto idx = [](const ParamHandoff::Ref& p, int count)
    {
        return juce::jlimit(0, count - 1, static_cast<int>(p->load()));
    };

    const auto& own = paramCache.phrPart[juce::jlimit(0, PhrPart::kCount - 1, part)];
    PhraseModel::Config c;
    c.part = static_cast<PhraseModel::Part>(juce::jlimit(0, PhrPart::kCount - 1, part));
    c.harm = static_cast<PhraseModel::Harm>(idx(paramCache.phrHarm, PhrHarm::kCount));
    c.chordDegrees = { idx(paramCache.phrChord1, PhrChord::kCount),
                       idx(paramCache.phrChord2, PhrChord::kCount),
                       idx(paramCache.phrChord3, PhrChord::kCount),
                       idx(paramCache.phrChord4, PhrChord::kCount) };
    c.chordDegreesB = { idx(paramCache.phrChordB1, PhrChord::kCount),
                        idx(paramCache.phrChordB2, PhrChord::kCount),
                        idx(paramCache.phrChordB3, PhrChord::kCount),
                        idx(paramCache.phrChordB4, PhrChord::kCount) };
    c.chordRateBars = PhrChordRate::bars(idx(paramCache.phrChordRate, PhrChordRate::kCount));
    using PhraseModel::Ext;
    auto tone = [](const ParamHandoff::Ref& p, Ext t) { return p->load() > 0.5f ? t : Ext::None; };
    c.ext        = tone(paramCache.phrExt3, Ext::T3) | tone(paramCache.phrExt5, Ext::T5)
                 | tone(paramCache.phrExt6, Ext::T6) | tone(paramCache.phrExt7, Ext::T7)
                 | tone(paramCache.phrExt9, Ext::T9) | tone(paramCache.phrExt11, Ext::T11);
    c.len        = PhrLen::bars(idx(own.len, PhrLen::kCount));
    c.stepsPerBar = PhraseModel::stepsPerBarForDivision(idx(paramCache.seqDivision, SeqDivision::kCount));
    c.pulses     = static_cast<int>(own.pulses->load());
    c.rotation   = static_cast<int>(own.rotation->load());
    c.phraseBars = PhrBars::bars(idx(paramCache.phrBars, PhrBars::kCount));
    c.form       = static_cast<PhraseModel::Form>(idx(paramCache.phrForm, PhrForm::kCount));
    c.variation  = own.variation->load();
    c.evolve     = own.evolve->load();
    c.slide      = own.slide->load();
    c.layer      = static_cast<PhraseModel::Layer>(idx(own.layer, PhrLayer::kCount));
    c.scaleType  = idx(paramCache.scaleType, ScaleType::kCount);
    c.scaleRoot  = idx(paramCache.scaleRoot, ScaleRoot::kCount);
    c.gate       = paramCache.seqGate->load();
    c.shuffle    = paramCache.seqShuffle->load();
    c.transpose  = (idx(own.octave, SeqOctave::kCount) - SeqOctave::Zero) * 12;
    return c;
}

bool T5ynthProcessor::isPhrasePartOn(int part) const
{
    return paramCache.phrPart[juce::jlimit(0, PhrPart::kCount - 1, part)].on->load() > 0.5f;
}

float T5ynthProcessor::getPhrasePartVelocity(int part) const
{
    return paramCache.phrPart[juce::jlimit(0, PhrPart::kCount - 1, part)].velocity->load();
}

T5ynthPhraseParts::Settings T5ynthProcessor::phraseSettingsFromParams() const
{
    T5ynthPhraseParts::Settings st;
    for (int i = 0; i < PhrPart::kCount; ++i)
    {
        st.config[static_cast<size_t>(i)] = phraseConfigFromParams(i);
        st.on[static_cast<size_t>(i)] = isPhrasePartOn(i);
    }
    return st;
}

void T5ynthProcessor::phrasePartClicked(int part)
{
    part = juce::jlimit(0, PhrPart::kCount - 1, part);
    const int shown = getPhraseShownPart();
    auto write = [this](const char* id, float normalised)
    {
        if (auto* par = parameters.getParameter(id))
            if (par->getValue() != normalised)
                par->setValueNotifyingHost(normalised);
    };
    const auto& ids = PID::phrParts[part];
    for (int i = 0; i < PhrPart::kCount; ++i)
        if (isPhrasePartOn(i))
            phrasePartUsed_[static_cast<size_t>(i)].store(true, std::memory_order_relaxed);
    if (part == shown)
    {
        write(ids.on, isPhrasePartOn(part) ? 0.0f : 1.0f);
        phrasePartUsed_[static_cast<size_t>(part)].store(true, std::memory_order_relaxed);
        return;
    }
    if (! isPhrasePartOn(part))
    {
        if (! isPhrasePartUsed(part))
        {
            // Never used: it takes over what the shown part plays, recast for
            // its own register and tones (fitMotif), as choosing a part did
            // when one played at a time. Dice gives it a line of its own. Its
            // velocity stays its own.
            const auto& from = PID::phrParts[shown];
            for (size_t i = 0; i < ids.line().size(); ++i)
                if (const auto* src = parameters.getParameter(from.line()[i]))
                    write(ids.line()[i], src->getValue());
            // A layer that does nothing for one of the two is not a sound to
            // take over (a Chord layer set on Stab, silent there, would add
            // chords here).
            if (const int layer = static_cast<int>(std::lround(parameters.getRawParameterValue(from.layer)->load()));
                ! PhrLayer::works(layer, shown) || ! PhrLayer::works(layer, part))
                if (const auto* own = parameters.getParameter(ids.layer))
                    write(ids.layer, own->getDefaultValue());
            phraseParts.part(part).setStoredMotif(phraseParts.part(shown).getPlayedMotif(
                parameters.getRawParameterValue(from.evolve)->load()));
        }
        phrasePartUsed_[static_cast<size_t>(part)].store(true, std::memory_order_relaxed);
        write(ids.on, 1.0f);
    }
    setPhraseShownPart(part);
}

bool T5ynthProcessor::isPhrasePartUsed(int part) const
{
    if (phrasePartUsed_[static_cast<size_t>(part)].load(std::memory_order_relaxed) || isPhrasePartOn(part))
        return true;
    for (const char* id : PID::phrParts[part].line())
        if (const auto* par = parameters.getParameter(id))
            if (std::abs(par->getValue() - par->getDefaultValue()) > 1.0e-4f)
                return true;
    const auto m = phraseParts.part(part).getStoredMotif();
    return m.len != 0 || m.seed != PhraseModel::Motif {}.seed;
}

bool T5ynthProcessor::phraseTakesKeys() const
{
    return activeSeqEngine == SeqEngine::Phrase
        && static_cast<int>(paramCache.phrHarm->load()) == PhrHarm::Keys
        && ! isReplayActive();
}

void T5ynthProcessor::phraseKeyPress(int note, std::uint16_t channelBit)
{
    const bool wasDown = phraseKeyIsDown(note);
    if (channelBit != 0)
        phraseKeyChannels_[static_cast<size_t>(note)] |= channelBit;
    else
        phraseKeyFromComputer_[static_cast<size_t>(note)] = true;
    if (! wasDown)
    {
        ++phraseKeysDown_;
        phraseParts.keyOn(note);
    }
}

void T5ynthProcessor::phraseKeyRelease(int note, std::uint16_t channelBit)
{
    const bool wasDown = phraseKeyIsDown(note);
    if (channelBit != 0)
        phraseKeyChannels_[static_cast<size_t>(note)] &= static_cast<std::uint16_t>(~channelBit);
    else
        phraseKeyFromComputer_[static_cast<size_t>(note)] = false;
    if (wasDown && ! phraseKeyIsDown(note))
    {
        --phraseKeysDown_;
        phraseParts.keyOff(note);
    }
}

void T5ynthProcessor::releaseAllPhraseKeys()
{
    if (phraseKeysDown_ == 0)
        return;
    for (int note = 0; note < 128; ++note)
        if (phraseKeyIsDown(note))
            phraseParts.keyOff(note);
    phraseKeyChannels_.fill(0);
    phraseKeyFromComputer_.fill(false);
    phraseKeysDown_ = 0;
}

void T5ynthProcessor::routePhraseKeys(juce::MidiBuffer& midi, bool replayActive)
{
    // The tape cleared the buffer, so no note-off of a key taken before it
    // can arrive: hold nothing, as the arp does during replay.
    if (replayActive)
    {
        releaseAllPhraseKeys();
        return;
    }
    if (midi.isEmpty())
        return;
    const bool take = phraseTakesKeys();
    if (! take && phraseKeysDown_ == 0)
        return;

    // A note-on goes to the phrase sequencer while Keys takes notes, and also
    // when its channel already holds the note there (a repeated note-on must
    // not start a voice whose note-off the phrase sequencer then takes).
    // Note-offs follow their note-on. CC 120/123 release the keys and stay in
    // the buffer for the voices.
    arpFilteredMidi_.clear();
    bool taken = false;
    for (const auto metadata : midi)
    {
        const auto msg = metadata.getMessage();
        if (msg.isNoteOn() || msg.isNoteOff())
        {
            const int note = msg.getNoteNumber();
            const auto bit = static_cast<std::uint16_t>(1u << (juce::jlimit(1, 16, msg.getChannel()) - 1));
            const bool held = (phraseKeyChannels_[static_cast<size_t>(note)] & bit) != 0;
            if (msg.isNoteOn() && (take || held))
            {
                phraseKeyPress(note, bit);
                taken = true;
                continue;
            }
            if (msg.isNoteOff() && held)
            {
                phraseKeyRelease(note, bit);
                taken = true;
                continue;
            }
        }
        else if (msg.isAllNotesOff() || msg.isAllSoundOff())
        {
            releaseAllPhraseKeys();
        }
        arpFilteredMidi_.addEvent(msg, metadata.samplePosition);
    }
    if (taken)
    {
        midi.clear();
        midi.addEvents(arpFilteredMidi_, 0, -1, 0);
    }
}

void T5ynthProcessor::phraseDice()
{
    const auto seed = static_cast<std::uint32_t>(juce::Random::getSystemRandom().nextInt());
    const int part = getPhraseShownPart();
    phraseParts.part(part).dice(phraseConfigFromParams(part), seed);
    phraseUndoOctave_[static_cast<size_t>(part)] = -1;
}

void T5ynthProcessor::phraseKeep()
{
    const int part = getPhraseShownPart();
    if (phraseParts.part(part).keep())   // else nothing kept, and Undo still means the action before
        phraseUndoOctave_[static_cast<size_t>(part)] = -1;
}

bool T5ynthProcessor::phraseFromSteps()
{
    const int part = getPhraseShownPart();
    std::array<PhraseModel::StepInput, T5ynthStepSequencer::MAX_STEPS> in {};
    const int count = juce::jlimit(0, T5ynthStepSequencer::MAX_STEPS, stepSequencer.getNumSteps());
    for (int i = 0; i < count; ++i)
    {
        const auto& st = stepSequencer.getStep(i);
        in[static_cast<size_t>(i)] = { st.note, st.enabled,
                                       st.bindMode == T5ynthStepSequencer::BindMode::Glide,
                                       st.velocity };
    }
    if (! phraseParts.part(part).fromSteps(in.data(), count, phraseConfigFromParams(part)))
        return false;

    // The analysed motif records the shape it was made for; with Len / Pulses
    // / Rotation set to it, fitMotif plays it as analysed. The octave the
    // pattern sounded in is Step's own switch, not its notes: it goes along.
    const auto m = phraseParts.part(part).getStoredMotif();
    auto write = [this](const char* id, float value)
    {
        if (auto* par = parameters.getParameter(id))
            par->setValueNotifyingHost(par->convertTo0to1(value));
    };
    write(PID::phrParts[part].len, static_cast<float>(m.len == 2 ? PhrLen::B2 : PhrLen::B1));
    write(PID::phrParts[part].pulses, static_cast<float>(m.pulses));
    write(PID::phrParts[part].rotation, static_cast<float>(m.rotation));
    phraseUndoOctave_[static_cast<size_t>(part)] =
        static_cast<int>(paramCache.phrPart[static_cast<size_t>(part)].octave->load());
    write(PID::phrParts[part].octave, paramCache.seqOctave->load());
    return true;
}

bool T5ynthProcessor::phraseUndo()
{
    const int part = getPhraseShownPart();
    if (! phraseParts.part(part).undo())
        return false;
    // From Step moved the part's octave with the motif, so the two go back,
    // and forth again, together.
    auto& octave = phraseUndoOctave_[static_cast<size_t>(part)];
    if (octave >= 0)
        if (auto* par = parameters.getParameter(PID::phrParts[part].octave))
        {
            const int now = static_cast<int>(paramCache.phrPart[static_cast<size_t>(part)].octave->load());
            par->setValueNotifyingHost(par->convertTo0to1(static_cast<float>(octave)));
            octave = now;
        }
    return true;
}

void T5ynthProcessor::clearPhraseMotifs()
{
    for (int i = 0; i < PhrPart::kCount; ++i)
    {
        phraseParts.part(i).setStoredMotif(PhraseModel::Motif {});
        phrasePartUsed_[static_cast<size_t>(i)].store(false, std::memory_order_relaxed);
    }
    setPhraseShownPart(PhrPart::Bass);
    phraseParts.setArpPart(-1);
}

float T5ynthProcessor::resolveSyncBpm() const
{
    if (midiClockEnabled_.load(std::memory_order_relaxed)
        && midiClockValid_.load(std::memory_order_relaxed))
        return midiClockBpm_.load(std::memory_order_relaxed);
    if (hostPlayingNow.load(std::memory_order_relaxed))
        return hostBpmLastSeen.load(std::memory_order_relaxed);
    if (seqRunningNow())
        return paramCache.seqBpm->load();
    const float h = hostBpmLastSeen.load(std::memory_order_relaxed);
    return (h > 0.0f) ? h : paramCache.seqBpm->load();
}

bool  T5ynthProcessor::isMidiClockActive()  const noexcept
{
    return midiClockEnabled_.load(std::memory_order_relaxed)
        && midiClockValid_.load(std::memory_order_relaxed);
}
float T5ynthProcessor::getMidiClockBpm()    const noexcept { return midiClockBpm_.load(std::memory_order_relaxed); }
bool  T5ynthProcessor::isMidiClockEnabled() const noexcept { return midiClockEnabled_.load(std::memory_order_relaxed); }

void T5ynthProcessor::setMidiClockEnabled(bool e)
{
    // Only flip the atomics here — called from message thread.
    // midiClockTickCount_ / midiClockLastTick_ are audio-thread-only;
    // the audio thread resets them when it first sees enabled=false.
    midiClockEnabled_.store(e, std::memory_order_release);
    if (!e)
        midiClockValid_.store(false, std::memory_order_release);
}

bool T5ynthProcessor::isWavetableMode() const
{
    // LCO is a Wavetable bake with a distinct preset identity — GUI callers
    // (WT display, engine window) treat it identically to plain Wavetable.
    const int m = static_cast<int>(paramCache.engineMode->load());
    return m == EngineMode::Wavetable || m == EngineMode::Lco;
}

bool T5ynthProcessor::isFreezeMode() const
{
    return static_cast<int>(paramCache.engineMode->load()) == EngineMode::Freeze;
}

bool T5ynthProcessor::isSamplerMode() const
{
    return static_cast<int>(paramCache.engineMode->load()) == EngineMode::Sampler;
}

// The region a freshly generated buffer offers: where its audible content sits,
// and the loop window a Sampler should prefer inside it. Buffer, rate and loop
// mode decide it and nothing else.
//
// Lifted out of loadGeneratedAudio unchanged so audio that is NOT the live
// generation can be prepared the same way. A stored position whose loop window
// came from some other analysis would not be the sound that playing the same
// position from the CACHE row produces, and those two must not drift apart.
namespace
{
struct GeneratedRegions
{
    float activeStartFrac = 0.0f;
    float activeEndFrac   = 1.0f;
    float loopStartFrac   = 0.0f;
    float loopEndFrac     = 1.0f;
};

GeneratedRegions analyzeGeneratedRegions (const juce::AudioBuffer<float>& feedBuffer,
                                          double sr,
                                          SamplePlayer::LoopMode samplerLoopMode,
                                          float crossfadeMs)
{
    float loopStartFrac = 0.0f;
    float loopEndFrac   = 1.0f;
    float activeStartFrac = 0.0f;
    float activeEndFrac   = 1.0f;

    // getReadPointer(0) below needs a channel to exist; a sample count alone
    // never guaranteed one.
    if (feedBuffer.getNumChannels() > 0)
    {

        const int numSamples = feedBuffer.getNumSamples();

        if (numSamples > 0)
        {
            const float* data = feedBuffer.getReadPointer(0);

            // Sustained windowed-RMS detection. The previous peak-per-window
            // algorithm tripped on isolated noise samples — VAE/decoder
            // artefacts in the -45..-55 dB band would anchor the start point
            // long before the actual content began. We now require ≥3
            // consecutive ~10 ms windows of meaningful RMS energy.
            const int windowSize = juce::jmax(64, static_cast<int>(std::round(sr * 0.010)));
            const int numWindows = numSamples / windowSize;
            constexpr int minSustainedWindows = 3;

            int firstActive = 0;
            int lastActive  = numSamples;

            if (numWindows >= minSustainedWindows)
            {
                std::vector<float> windowRms(static_cast<size_t>(numWindows), 0.0f);
                float globalPeakRms = 0.0f;
                for (int w = 0; w < numWindows; ++w)
                {
                    const float* base = data + w * windowSize;
                    double sumSq = 0.0;
                    for (int i = 0; i < windowSize; ++i)
                    {
                        double s = static_cast<double>(base[i]);
                        sumSq += s * s;
                    }
                    float rms = std::sqrt(static_cast<float>(sumSq / windowSize));
                    windowRms[static_cast<size_t>(w)] = rms;
                    globalPeakRms = std::max(globalPeakRms, rms);
                }

                // -35 dB from peak RMS captures musically present content while
                // rejecting low-level decoder hiss; floor at -50 dB absolute so
                // genuinely quiet generations don't collapse to threshold 0.
                const float relThreshold = globalPeakRms * 0.01778f; // -35 dB
                constexpr float absFloor = 0.00316f;                 // -50 dB
                const float threshold = std::max(relThreshold, absFloor);

                int run = 0;
                int firstRunStart = -1;
                int lastRunEnd    = -1;
                for (int w = 0; w < numWindows; ++w)
                {
                    if (windowRms[static_cast<size_t>(w)] > threshold)
                    {
                        ++run;
                        if (run >= minSustainedWindows)
                        {
                            if (firstRunStart < 0)
                                firstRunStart = w - minSustainedWindows + 1;
                            lastRunEnd = w + 1;
                        }
                    }
                    else
                    {
                        run = 0;
                    }
                }

                if (firstRunStart >= 0)
                {
                    firstActive = firstRunStart * windowSize;
                    lastActive  = juce::jmin(lastRunEnd * windowSize, numSamples);
                }
            }

            // Small margin (one window each side) — preserves natural attack/release
            firstActive = juce::jmax(0, firstActive - windowSize);
            lastActive  = juce::jmin(numSamples, lastActive + windowSize);

            activeStartFrac = static_cast<float>(firstActive) / static_cast<float>(numSamples);
            activeEndFrac   = static_cast<float>(lastActive)  / static_cast<float>(numSamples);

            if (activeEndFrac - activeStartFrac < 0.05f)
            {
                activeStartFrac = 0.0f;
                activeEndFrac   = 1.0f;
                firstActive = 0;
                lastActive = numSamples;
            }

            loopStartFrac = activeStartFrac;
            loopEndFrac   = activeEndFrac;

            // Sampler loops should prefer a stable sustain excerpt instead of
            // the full generated evolution. Looping the entire active region of
            // AI material often creates slow macro-dynamics that read like a
            // "broken normalize" even when the gain is static.
            //
            // WHERE that excerpt sits is decided by seam quality, not loudness:
            // LoopFinder runs the editor cascade (feature-level similarity of the
            // two regions the fade will mix, then zero-crossing candidates scored
            // by windowed splice mismatch and fade-region correlation). The
            // loudest window is only the fallback when the material is too short
            // for the search. docs/plans/SAMPLER_LOOP_FINDING_ANALYSIS.md.
            if (samplerLoopMode != SamplePlayer::LoopMode::OneShot)
            {
                const int activeLen = lastActive - firstActive;
                const int fadeSamples = juce::jmax (0, static_cast<int> (std::round (crossfadeMs * 0.001 * sr)));
                const int minLoopSamples = juce::jmin (static_cast<int> (std::round (sr * 1.5)),
                                                       juce::jmax (4, activeLen / 2));
                const int maxLoopSamples = juce::jmin (static_cast<int> (std::round (sr * 6.0)), activeLen);
                const int targetLoopSamples = juce::jlimit (minLoopSamples, juce::jmax (minLoopSamples, maxLoopSamples),
                                                            activeLen / 3);
                bool placed = false;

                if (samplerLoopMode == SamplePlayer::LoopMode::Loop)
                {
                    const auto seam = LoopFinder::findLoopInRegion (data, numSamples, sr, fadeSamples,
                                                                    firstActive, lastActive,
                                                                    minLoopSamples, maxLoopSamples,
                                                                    targetLoopSamples);
                    if (seam.valid && seam.end - seam.start >= minLoopSamples)
                    {
                        loopStartFrac = static_cast<float> (seam.start) / static_cast<float> (numSamples);
                        loopEndFrac   = static_cast<float> (seam.end)   / static_cast<float> (numSamples);
                        placed = true;
                    }
                }

                if (! placed && activeLen > targetLoopSamples + windowSize)
                {
                    // Loudest window of the target length (10 ms steps) — the
                    // ping-pong window, and the forward-loop fallback.
                    std::vector<double> powerPrefix(static_cast<size_t>(numSamples + 1), 0.0);
                    for (int i = 0; i < numSamples; ++i)
                    {
                        double s = static_cast<double>(data[i]);
                        powerPrefix[static_cast<size_t>(i + 1)]
                            = powerPrefix[static_cast<size_t>(i)] + s * s;
                    }

                    int bestStart = firstActive;
                    double bestPower = -1.0;
                    const int latestStart = lastActive - targetLoopSamples;
                    for (int pos = firstActive; pos <= latestStart; pos += windowSize)
                    {
                        const int end = pos + targetLoopSamples;
                        const double sumSq = powerPrefix[static_cast<size_t>(end)]
                                           - powerPrefix[static_cast<size_t>(pos)];
                        const double avgPower = sumSq / static_cast<double>(targetLoopSamples);
                        if (avgPower > bestPower)
                        {
                            bestPower = avgPower;
                            bestStart = pos;
                        }
                    }
                    int ls = bestStart;
                    int le = bestStart + targetLoopSamples;

                    if (samplerLoopMode == SamplePlayer::LoopMode::PingPong)
                    {
                        // A ping-pong window has no seam between its ends, only two
                        // turnarounds: pull each to the point of best local
                        // time-symmetry within +-50 ms that leaves the turnaround
                        // fade its forward continuation.
                        const int radius  = static_cast<int> (0.050 * sr);
                        const int halfLen = juce::jmax (4, (le - ls) / 2);
                        const int fadePP  = juce::jmin (fadeSamples, halfLen);
                        const auto tE = LoopFinder::findTurnaround (data, numSamples, fadePP,
                                                                    juce::jmax (ls + halfLen, le - radius), le + radius, le);
                        if (tE.valid) le = tE.position;
                        const auto tS = LoopFinder::findTurnaround (data, numSamples, fadePP,
                                                                    ls - radius, juce::jmin (ls + radius, le - halfLen), ls);
                        if (tS.valid && tS.position <= le - 4) ls = tS.position;
                    }

                    loopStartFrac = static_cast<float>(ls) / static_cast<float>(numSamples);
                    loopEndFrac   = static_cast<float>(le) / static_cast<float>(numSamples);
                }
            }
        }

    }

    return { activeStartFrac, activeEndFrac, loopStartFrac, loopEndFrac };
}
}  // namespace

juce::AudioBuffer<float> T5ynthProcessor::conditionGeneratedSource (const juce::AudioBuffer<float>& source,
                                                                    double sr,
                                                                    bool hfBoost) const
{
    // Everything a freshly generated buffer goes through before anything measures
    // or plays it. Lifted out of loadGeneratedAudio unchanged, for the same reason
    // analyzeGeneratedRegions was: audio that is NOT the live generation has to
    // arrive in exactly this state, or it is not the same sound.

    // Rumble filter — always on, removes DC/sub-bass from VAE output
    juce::AudioBuffer<float> conditioned;
    conditioned.makeCopyOf(source);
    applyRumbleFilter(conditioned, sr);

    // Conditionally apply HF boost to compensate VAE decoder rolloff
    if (hfBoost)
        applyHfBoost(conditioned, sr);

    // Pre-trim leading silence BEFORE computing activeStartFrac/activeEndFrac.
    // prepareBufferLoad() also trims internally; doing it here makes the trim
    // idempotent and ensures the fractions we compute below align with the
    // buffer the sampler ultimately plays. Without this the new sustained-RMS
    // trim would shift the buffer after we'd already measured an audible-start
    // fraction, landing P1 past the real attack.
    masterSampler.trimLeadingSilencePublic(conditioned);

    // Symmetric trailing trim: diffusion models emit the full requested duration
    // even when the sound is short, leaving a dead near-silent tail. The granular
    // engine (scan 0..1 across the whole buffer, no playhead) otherwise parks in
    // that pure-zero field, and the waveform/playhead show a flat tail. Drop it
    // here — before the active-region fractions below are computed — so sampler,
    // wavetable, freeze and the display all end at real content. No-op when the
    // content already runs to the end.
    masterSampler.trimTrailingSilencePublic(conditioned);
    return conditioned;
}

void T5ynthProcessor::loadGeneratedAudio(const juce::AudioBuffer<float>& audioBuffer, double sr,
                                         int cacheTake)
{
    samplerProcessorDebugLog("loadGeneratedAudio begin samples=" + juce::String(audioBuffer.getNumSamples())
                             + " sr=" + juce::String(sr, 2)
                             + " masterBefore={" + masterSampler.debugStateString() + "}");

    // NOTE (BJ 2026-07-22): this used to be where a bake's engine stash was
    // spent — a fresh generation handed the user back the engine the bake had
    // forced away. That made loading audio a paradigm switch, which is not what
    // it is: it fired on every audio reload (HF-boost reprocess, snapshot
    // recall, preset audio, an auto-regen landing) and could pull the engine
    // out from under a panel still showing the LCO, while the case it was meant
    // for — leaving the LCO — went unhandled whenever no generation followed or
    // the session had started in a language mode with no stash to spend. The
    // oscillator-mode toggle owns that switch now (restoreNeuralEngineMode /
    // restoreLanguageEngineMode); loading audio only loads audio.

    // Store raw audio (unmodified) for preset embedding and re-apply on toggle
    const bool newSound = (&audioBuffer != &generatedAudioRaw);   // see generatedLoadSerial_
    if (newSound)
    {
        generatedAudioRaw.makeCopyOf(audioBuffer);
        // Not on a reload of the same sound (the HF button): it stays the take it was.
        inferenceCacheLoadedIndex_.store(cacheTake, std::memory_order_release);
    }
    // A Resynth seed set for another load is let go here, not kept until the
    // next one is set (it can be a whole take).
    if (newSound && resynthSeedSerial_ != generatedLoadSerial_.load(std::memory_order_acquire) + 1)
        resynthSeed_ = juce::AudioBuffer<float>();

    const bool hfOn = paramCache.genHfBoost->load() > 0.5f;
    juce::AudioBuffer<float> cleanBuffer = conditionGeneratedSource (audioBuffer, sr, hfOn);

    const auto& feedBuffer = cleanBuffer;

    SamplePlayer::LoopMode samplerLoopMode = SamplePlayer::LoopMode::Loop;
    SamplePlayer::PrepareConfig samplerConfig;
    bool autoPositionPoints = false;
    float prevP1 = 0.0f;
    {
        const juce::ScopedLock sl (getCallbackLock());
        syncSamplerSettingsFromParametersLocked();
        samplerConfig = masterSampler.capturePrepareConfig();
        samplerLoopMode = samplerConfig.loopMode;
        autoPositionPoints = !masterSampler.getPointsLocked();
        prevP1 = masterSampler.getStartPos();
    }

    // ── Auto-position P1/P2/P3 BEFORE loadBuffer so that preparePlaybackBuffer
    //    (which runs normalization) already sees the correct region. ──────
    float loopStartFrac = 0.0f;
    float loopEndFrac   = 1.0f;
    float activeStartFrac = 0.0f;
    float activeEndFrac   = 1.0f;

    if (autoPositionPoints)
    {
        const auto regions = analyzeGeneratedRegions (feedBuffer, sr, samplerLoopMode, samplerConfig.crossfadeMs);
        activeStartFrac = regions.activeStartFrac;
        activeEndFrac   = regions.activeEndFrac;
        loopStartFrac   = regions.loopStartFrac;
        loopEndFrac     = regions.loopEndFrac;

        samplerConfig.loopStartFrac = loopStartFrac;
        samplerConfig.loopEndFrac = loopEndFrac;

        // P1: preserve the user's choice where possible, but clamp against
        // the active audio region rather than the loop window.
        if (prevP1 < activeStartFrac || prevP1 > activeEndFrac)
            samplerConfig.startPosFrac = activeStartFrac;
    }

    const bool wavetableMode = isWavetableMode();
    const auto wtMapping = makeWtTraversalMapping(feedBuffer.getNumSamples(),
                                                  samplerConfig.startPosFrac,
                                                  samplerConfig.loopStartFrac,
                                                  samplerConfig.loopEndFrac);
    const float extractStart = wavetableMode ? wtMapping.extractStart
                                             : samplerConfig.loopStartFrac;
    const float extractEnd   = wavetableMode ? wtMapping.extractEnd
                                             : samplerConfig.loopEndFrac;

    // In a wavetable mode this extraction uses the frame count in force and the
    // markers the caller set, so a re-slice still waiting from before it (a Snap
    // recall's parameter restore that changed WT Frames) would only republish
    // the sound being replaced here. Outside one it installs contiguous chunks,
    // which ignore the frame count, so a waiting re-slice stays for the switch
    // back (handleAsyncUpdate). Audio that yields no table (empty, shorter than
    // one frame, or every frame below -40 dBFS) leaves the previous bank as it
    // was, frame count included.
    if (wavetableMode)
        wtReextractWanted_.exchange(false, std::memory_order_acq_rel);
    constexpr int frameCounts[] = {32, 64, 128, 256};
    int fcIdx = static_cast<int>(paramCache.wtFrames->load());
    int maxFrames = frameCounts[juce::jlimit(0, 3, fcIdx)];

    auto preparedSamplerLoad = masterSampler.prepareBufferLoad(feedBuffer, sr, samplerConfig);
    storeSamplerReprepareSource(preparedSamplerLoad.originalBuffer, sr, activeStartFrac, activeEndFrac);
    auto preparedFreezeBuffer = makeFreezeLoadBuffer(feedBuffer,
                                                     sr,
                                                     samplerConfig.normalizeOn,
                                                     activeStartFrac,
                                                     activeEndFrac,
                                                     masterSampler);
    juce::AudioBuffer<float> preparedGeneratedAudio;
    preparedGeneratedAudio.makeCopyOf(feedBuffer);
    juce::AudioBuffer<float> preparedWaveformSnapshot;
    const bool normDisplay = wavetableMode
        || (paramCache.normalize->load() > 0.5f);
    if (feedBuffer.getNumChannels() > 0 && feedBuffer.getNumSamples() > 0)
    {
        preparedWaveformSnapshot.setSize(1, feedBuffer.getNumSamples(), false, false, true);
        preparedWaveformSnapshot.copyFrom(0, 0, feedBuffer, 0, 0, feedBuffer.getNumSamples());

        if (normDisplay)
        {
            float peak = 0.0f;
            const float* d = preparedWaveformSnapshot.getReadPointer(0);
            for (int i = 0; i < preparedWaveformSnapshot.getNumSamples(); ++i)
                peak = std::max(peak, std::abs(d[i]));
            if (peak > 0.001f)
                preparedWaveformSnapshot.applyGain(0.95f / peak);
        }
    }

    // Off-lock compute: extraction + FFT mip-levels only, no publish (see
    // WavetableOscillator::prepareFramesFromBuffer's doc comment). The actual
    // publish happens inside the lock below, alongside masterSampler's/
    // masterFreeze's. publishedMipData_ publishes through the real atomic
    // free-function API (that is what covers the CLAP build, which holds no
    // lock around processBlock at all); it is still computed off-lock here so
    // the expensive extraction/FFT work never delays the audio thread's next
    // processBlock on the formats where this lock IS in effect.
    auto preparedMipData = wavetableMode
        ? masterOsc.prepareFramesFromBuffer(feedBuffer, sr, extractStart, extractEnd, maxFrames)
        : masterOsc.prepareContiguousFrames(feedBuffer, sr, extractStart, extractEnd);
    // What masterOsc is sliced at once the publish below lands. No table: the
    // previous bank stays. If the snapshot a re-slice reads is still replaced
    // below, a re-slice of it can succeed where this extraction did not (it
    // reads the snapshot normalised; this drops frames below -40 dBFS of the raw
    // audio), so no count is known to match any more. Otherwise nothing changed.
    const int slicedAtIdx = preparedMipData != nullptr
                              ? (wavetableMode ? juce::jlimit(0, 3, fcIdx) : -1)
                          : preparedWaveformSnapshot.getNumSamples() > 0 ? -1
                          : wtSlicedAtFramesIdx_;
    // Off-lock compute: mixdown only, no publish (see FreezeTextureEngine::
    // prepareBufferLoad's doc comment). The actual publish happens inside the
    // lock below, alongside masterSampler's. masterFreeze.publishedSnapshot_
    // publishes through the real atomic free-function API (see its
    // declaration in FreezeTextureEngine.h) — computed off-lock here purely to
    // keep the expensive mixdown from delaying the audio thread's next
    // processBlock on the formats where this lock is in effect.
    auto preparedFreezeSnapshot = masterFreeze.prepareBufferLoad(preparedFreezeBuffer, sr);

    {
        // Guard engine-state mutation against the realtime callback. The Linux
        // standalone path takes this same lock around processBlock().
        const juce::ScopedLock sl (getCallbackLock());

        generatedSampleRate = sr;
        if (newSound)
            generatedLoadSerial_.fetch_add(1, std::memory_order_acq_rel);

        // Keep generatedAudioFull in sync (used for waveform display + presets)
        generatedAudioFull = std::move(preparedGeneratedAudio);

        // Release the reclaim slot the audio thread parked after the previous
        // regenerate (off-thread free), sequenced before publishing the new
        // snapshot so it cannot overlap a fresh audio-thread adoption.
        voiceManager.drainRetiredSamplerSnapshots();

        // Publish the already-prepared sampler, freeze, and wavetable state inside
        // the lock. All three snapshot pointers publish through the real atomic
        // free-function API (that is what actually excludes the audio thread on
        // CLAP, which holds no lock around processBlock); the lock here is real
        // and necessary on Standalone/VST3/AU and for the OTHER, non-atomic
        // engine state this same critical section also touches. masterOsc's
        // publish must land before distributeWavetableFrames below, which reads it.
        masterSampler.applyPreparedBufferLoad(std::move(preparedSamplerLoad), samplerConfig);
        masterFreeze.applyPreparedBufferLoad(std::move(preparedFreezeSnapshot));
        masterOsc.applyPreparedMipData(std::move(preparedMipData));
        wtSlicedAtFramesIdx_ = slicedAtIdx;

        dcoTableActive_.store(false, std::memory_order_relaxed);  // neural frames own masterOsc again
        clearLcoBakeSnapshot();  // masterOsc is neural again — an LCO save block would be stale
        // Neural regen gives masterOsc fresh, definitely-not-stale content.
        syncWavetableTraversal(sr, feedBuffer.getNumSamples());
        masterOsc.setMorphTimeMs(paramCache.driftCrossfade->load());

        // A HELD note plays the freshly generated sample: held sampler voices
        // crossfade onto the new snapshot on the next audio-thread distribute pass
        // (false here — morphToBufferFrom's contract confines it to the audio
        // thread, see SamplePlayer.h; this message-thread call leaves the
        // crossfade to start on processBlock's own redistribute pass instead).
        // THE PER-NOTE CLAIM ENDS HERE, and it has to. A HELD note always plays
        // the CURRENT sample - the platform invariant, and the reason A/B drift
        // works at all: it regenerates continuously under held notes. A voice
        // pointed at a cache position followed THAT master unconditionally, so
        // the sample the player just generated never reached it and the note
        // went deaf to Regenerate for the rest of its life. The hand's claim
        // says which of the OLD sounds this key plays; it does not outrank a
        // new one. Released before the sweep, so the three calls below crossfade
        // every held note onto the fresh audio over the Regen XFade - the same
        // call, now actually pointed at the new master.
        voiceManager.clearAllVoiceEngineMasters();
        // ...and told to the audio thread as well, because it owns the fingers'
        // gesture state and can be installing a claim in the same instant. See
        // voiceCacheRevokeReq_. This clears every voice's master, so every
        // finger on the bar has to take a bearing again.
        voiceCacheRevokeReq_.store(true, std::memory_order_release);
        voiceManager.distributeSamplerBuffer(masterSampler, 0.0f, /*allowMorph=*/false,
                                             /*onAudioThread=*/false);
        voiceManager.distributeWavetableFrames(masterOsc);
        // New inference → held granular voices crossfade-adopt it live (near
        // real-time), mirroring distributeWavetableFrames above. Off the audio
        // thread (under getCallbackLock), so morphToBufferFrom is RT-safe here.
        voiceManager.distributeFreezeBuffer(masterFreeze, paramCache.driftCrossfade->load(), true,
                                            /*onAudioThread=*/false);

        samplerProcessorDebugLog("loadGeneratedAudio end masterAfter={" + masterSampler.debugStateString() + "}");

        // Snapshot channel 0 for waveform display
        if (preparedWaveformSnapshot.getNumSamples() > 0)
        {
            waveformSnapshot = std::move(preparedWaveformSnapshot);
            newWaveformReady.store(true, std::memory_order_release);
        }
    }

    // Neural wavetable frames feed the engine-window 2.5D fan too (source-agnostic
    // display). Outside the lock — the strip build allocates. Sampler/Freeze skip.
    if (wavetableMode)
        publishWtDisplayFromOscFrames();
}

GeneratedPitchJob T5ynthProcessor::beginPitchFit(const juce::String& promptA,
                                                 const juce::String& promptB) const
{
    GeneratedPitchJob job;
    job.seriesVersion = pitchSeriesVersion_;
    job.named = GeneratedPitch::namedIn(promptA, promptB,
        static_cast<int>(parameters.getRawParameterValue(PID::tuning)->load()),
        static_cast<int>(parameters.getRawParameterValue(PID::scaleRoot)->load()));
    // No note named: the player is not asking for one, and the sample plays as
    // the model made it. The wavetable reads a pitched sample one period at a
    // time and plays each period at the key's pitch, so the pitch the model
    // chose is not heard there; a move would only change the material.
    // Nothing is read and nothing is moved in either case.
    job.skip = ! job.named.any() || isWavetableMode();
    if (job.skip)
        return job;
    job.series        = generatedPitch_;
    // What plays was not loaded by a fit (a preset, a snapshot, a cache take):
    // the series has to be read from it, and that reading costs as much as the
    // fresh one, so it goes to the generation thread as well.
    if (pitchSeriesSerial_ != generatedLoadSerial_.load(std::memory_order_acquire))
    {
        job.readLoaded = true;
        job.loaded.makeCopyOf(generatedAudioRaw);
        job.loadedRate = generatedSampleRate;
    }
    return job;
}

FittedGeneration T5ynthProcessor::finishPitchFit(GeneratedPitchJob& job,
                                                 const juce::AudioBuffer<float>& fresh)
{
    // A render lands on the series' target as it stood when it was asked for.
    // Whatever was loaded meanwhile (a cache take under the finger, a
    // snapshot) is replaced by this render as it lands, so the series goes on
    // from there.
    FittedGeneration fitted;
    const auto serial = generatedLoadSerial_.load(std::memory_order_acquire);

    if (job.skip)
    {
        // As the model made it. What plays is then not in the series: the next
        // request that names a note reads it, as after any other load - unless
        // the player asked anew while this rendered; then the series stays
        // empty and the first render of the new prompt starts it.
        fitted.audio.makeCopyOf(fresh);
        pitchSeriesSerial_ = (job.seriesVersion < pitchForgetVersion_)
                           ? serial + 1 : std::numeric_limits<juce::uint64>::max();
        ++pitchSeriesVersion_;
        return fitted;
    }

    if (job.seriesVersion < pitchForgetVersion_)
    {
        // The player asked anew while this rendered. It keeps the old series'
        // move but does not enter the series, which the forget emptied, so the
        // first render of the new prompt starts it.
        fitted.semitones = job.semitones;
        if (fitted.semitones != 0.0f)
            fitted.audio = std::move(job.moved);
    }
    else if (job.seriesVersion == pitchSeriesVersion_)
    {
        generatedPitch_ = job.series;
        fitted.semitones = job.semitones;
        if (fitted.semitones != 0.0f)
            fitted.audio = std::move(job.moved);
    }
    else
    {
        // Another render landed after this one was asked for. The generating
        // guard in PromptPanel keeps renders from overlapping, so this does not
        // happen today; if it ever does, the series as it now stands decides,
        // and the move runs on this thread. The loaded sound this request read
        // is not what plays any more (that render replaced it), so its reading
        // is not used.
        fitted.semitones = generatedPitch_.fit(job.named, job.freshReading);
        if (fitted.semitones != 0.0f)
            fitted.audio = GeneratedPitch::move(fresh, fitted.semitones);
    }

    if (fitted.semitones == 0.0f)
        fitted.audio.makeCopyOf(fresh);

    // The caller loads the result next; that load is the fit's own.
    pitchSeriesSerial_ = serial + 1;
    ++pitchSeriesVersion_;
    return fitted;
}

void T5ynthProcessor::forgetPitchSeries()
{
    generatedPitch_.forget();
    pitchSeriesSerial_ = generatedLoadSerial_.load(std::memory_order_acquire);
    pitchForgetVersion_ = ++pitchSeriesVersion_;
}

void T5ynthProcessor::setResynthSeedForNextLoad(juce::AudioBuffer<float> seed)
{
    resynthSeed_ = std::move(seed);
    resynthSeedSerial_ = generatedLoadSerial_.load(std::memory_order_acquire) + 1;
}

// ═══════════════════════════════════════════════════════════════════════════
// Per-note cache positions
// ═══════════════════════════════════════════════════════════════════════════
// See CachePositionEngines in PluginProcessor.h for why these exist. What
// follows is the build half; the audio-thread half that points voices at them
// is updateVoiceCachePositions, below updateAftertouchTraversal.

namespace
{
    // A cheap order-sensitive mix. Not a hash for lookup - only equality is ever
    // asked of these, and a value one collides with is a value that produces the
    // same audio anyway for every field but the generations, which are counters
    // and cannot repeat within a session.
    inline juce::uint64 stampMix (juce::uint64 h, juce::uint64 v)
    {
        h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
    inline juce::uint64 stampBits (float f)
    {
        juce::uint32 u = 0;
        std::memcpy (&u, &f, sizeof (u));
        return static_cast<juce::uint64> (u);
    }
}

juce::uint64 T5ynthProcessor::cachePositionSourceStamp () const
{
    // WHAT the positions would be built FROM, and nothing about HOW. Kept apart
    // from the settings because the two must be treated in opposite ways: audio
    // that has been replaced or deleted has to stop being reachable in the same
    // instant - a finger crossing a zone a moment later would otherwise land a
    // take that no longer exists - while a knob being dragged must not discard
    // anything until the hand comes off it.
    //
    // The cache is EMPTY as far as this is concerned unless it is FULL: the bar
    // does not travel a partial cache (isInferenceCacheFull gates the traversal
    // too), and building positions for entries about to be joined by more would
    // throw the work away on the next add.
    juce::uint64 entryCount = 0;
    {
        const std::lock_guard<std::mutex> lk (cacheEntriesMutex_);
        if (isInferenceCacheFull())
            entryCount = static_cast<juce::uint64> (inferenceCacheEntries.size());
    }
    if (entryCount == 0)
        return 0;      // nothing the bar could travel
    const double hostRate = cachePosHostRate_.load (std::memory_order_acquire);
    if (hostRate <= 0.0)
        return 0;      // prepareToPlay has not run; nothing can be prepared yet

    // The host rate and block belong HERE and not with the settings: a rate
    // change is not a hand on a control, and a position prepared at the old rate
    // is wrong rather than merely out of date.
    //
    // ...and so does the ENGINE MODE, for the same reason and not the obvious
    // one. Every other input to a position is a setting of the same object; this
    // one decides WHICH object: prepareCachePosition fills a position's
    // oscillator with pitch-synchronous resampled frames in one mode and raw
    // contiguous 2048-sample chunks in the other, and the block distributes
    // whichever it finds to held voices in every mode. Debounced, a note held
    // across an engine flip renders temporal chunks as single cycles - wrong
    // pitch, wrong timbre - for a quarter second, or for two seconds if
    // anything else is being automated at that moment. It is also not a hand on
    // a control: a toggle produces exactly one stamp change, so a settle window
    // buys nothing here and only costs.
    juce::uint64 h = 0x1234567890abcdefULL;
    h = stampMix (h, isWavetableMode() ? 1u : 2u);
    h = stampMix (h, stampBits (static_cast<float> (hostRate)));
    h = stampMix (h, static_cast<juce::uint64> (cachePosHostBlock_.load (std::memory_order_acquire)));
    h = stampMix (h, static_cast<juce::uint64> (getInferenceCacheGeneration()));
    h = stampMix (h, entryCount);
    return h == 0 ? 1 : h;   // 0 is reserved for "no positions wanted"
}

juce::uint64 T5ynthProcessor::cachePositionSettingsStamp() const
{
    // HOW a position would be built. Every field here is a CONTROL, and none of
    // them says WHAT the position holds - which is why the source is its own
    // stamp, and the only one of the two that acts at once.
    juce::uint64 h = 0x0fedcba098765432ULL;
    h = stampMix (h, stampBits (paramCache.genHfBoost->load()));
    h = stampMix (h, stampBits (paramCache.wtFrames->load()));
    h = stampMix (h, stampBits (paramCache.loopMode->load()));
    h = stampMix (h, stampBits (paramCache.normalize->load()));
    h = stampMix (h, stampBits (paramCache.loopOptimize->load()));
    h = stampMix (h, stampBits (paramCache.crossfadeMs->load()));
    h = stampMix (h, masterSampler.getPointsLocked() ? 3u : 4u);
    // AutoScan is an input because prepareCachePosition writes the whole
    // transport into a position before it is published - see the comment there.
    h = stampMix (h, paramCache.wtAutoScan->load() > 0.5f ? 5u : 6u);
    // driftCrossfade (Regen XFade) is deliberately NOT here, debounce or no
    // debounce. It is kept current WITHOUT a rebuild - morphTimeMs_ is an atomic
    // and refreshMorphTimeOnCachePositions() writes it in place - which is
    // strictly better than waiting for a hand that may never come off it.
    if (masterSampler.getPointsLocked())
    {
        // All three points, but only when they are LOCKED: locked points are the
        // player's own and apply to every entry, so they decide what every
        // position contains. Unlocked, all three are derived from each entry's
        // own audio and the live sampler's values are not an input at all.
        h = stampMix (h, stampBits (masterSampler.getStartPos()));
        h = stampMix (h, stampBits (masterSampler.getLoopStart()));
        h = stampMix (h, stampBits (masterSampler.getLoopEnd()));
    }
    return h;   // never 0-reserved: this one has no "nothing to build" state
}

void T5ynthProcessor::refreshMorphTimeOnCachePositions()
{
    const auto mask = cachePosReadyMask_.load (std::memory_order_acquire);
    if (mask == 0)
        return;
    const float ms = paramCache.driftCrossfade->load();
    for (int k = 0; k < kMaxCachePositions; ++k)
        if ((mask & (1u << static_cast<juce::uint32> (k))) != 0)
            cachePosEngines_[static_cast<size_t> (k)]->osc.setMorphTimeMs (ms);
}

const T5ynthProcessor::CachePositionEngines*
T5ynthProcessor::readyCachePosition (int index) const
{
    if (index < 0 || index >= kMaxCachePositions)
        return nullptr;
    const auto mask = cachePosReadyMask_.load (std::memory_order_acquire);
    if ((mask & (1u << static_cast<juce::uint32> (index))) == 0)
        return nullptr;
    // The unique_ptr itself is only ever assigned on the build thread BEFORE
    // that thread sets the ready bit, and never cleared while a bit is set -
    // clearing goes through the mask first (release) and the pointer stays put.
    // So an acquire on the mask is what orders this read.
    return cachePosEngines_[static_cast<size_t> (index)].get();
}

bool T5ynthProcessor::settingsRunEnded (juce::uint64 setNow, juce::uint32 nowMs)
{
    // Build thread. TRUE on exactly one pass: the one where a run of changes
    // ENDS - the hand came off the control, or the cap below ran out. Not "the
    // stamp differs from what is built": a control moved away and back inside
    // the window ends where it started, and comparing stamps would then see no
    // change and never rebuild, leaving whatever was built mid-gesture standing
    // under a record that claims it is current. What has to be rebuilt is
    // decided by whether a run HAPPENED, not by where it happened to land.
    auto& st = cachePosSettle_;
    // Unsigned modular arithmetic on juce::uint32, exact across the counter's
    // 49-day wrap: uint32 has the same conversion rank as int, so neither
    // subtraction is promoted to a signed type.
    if (setNow != st.pending)
    {
        if (! st.active)
        {
            st.active      = true;
            st.firstSeenMs = nowMs;
        }
        st.pending      = setNow;
        st.lastChangeMs = nowMs;
        // The cap belongs HERE too, not only where the value repeats. A
        // MODULATED input - an automation lane, a CC sweep - changes on every
        // pass and so reaches no other branch, and a cap it can never reach
        // cannot bound the one starvation it exists for.
        if ((nowMs - st.firstSeenMs) < kCachePosMaxDeferMs)
            return false;
        st.active = false;
        return true;
    }
    if (! st.active)
        return false;                       // no run in progress

    const bool quiet  = (nowMs - st.lastChangeMs) >= kCachePosSettleMs;
    const bool waited = (nowMs - st.firstSeenMs)  >= kCachePosMaxDeferMs;
    if (! quiet && ! waited)
        return false;
    st.active = false;
    return true;
}

bool T5ynthProcessor::positionsReadyInRange (int lo, int hiExclusive) const
{
    const juce::uint32 ready = cachePosReadyMask_.load (std::memory_order_acquire);
    for (int p = lo; p < hiExclusive; ++p)
        if ((ready & (1u << static_cast<juce::uint32> (p))) != 0)
            return true;
    return false;
}

void T5ynthProcessor::revokeVoiceClaimsInRange (int lo, int hiExclusive)
{
    // Caller holds getCallbackLock(). The engines in this range are about to be
    // refilled from different audio, so a voice left pointing at one would be
    // crossfaded onto a take it never travelled to - and would be reading plain
    // transport fields while the rebuild writes them, which on CLAP nothing
    // excludes. RANGED, because the other range is untouched and its voices must
    // keep travelling: the engines themselves are never destroyed.
    // ALL THREE masters, not just the sampler. setVoiceEngineMasters is three
    // separate stores, so this scan can land between them and see a voice whose
    // sampler is already null while its oscillator and freeze masters still
    // point into the range about to be refilled - and hasVoiceEngineMasters
    // scans the sampler slots, so it would report that voice as holding no claim
    // at all and the hand-back would skip it.
    for (int vi = 0; vi < VoiceManager::MAX_VOICES; ++vi)
    {
        const auto* heldSampler = voiceManager.voiceSamplerMaster (vi);
        const auto* heldOsc     = voiceManager.voiceOscMaster (vi);
        const auto* heldFreeze  = voiceManager.voiceFreezeMaster (vi);
        if (heldSampler == nullptr && heldOsc == nullptr && heldFreeze == nullptr)
            continue;
        for (int p = lo; p < hiExclusive; ++p)
        {
            const auto& slot = cachePosEngines_[static_cast<size_t> (p)];
            if (slot == nullptr)
                continue;
            if (heldSampler == &slot->sampler || heldOsc == &slot->osc
                || heldFreeze == &slot->freeze)
            {
                voiceManager.clearVoiceEngineMasters (vi);
                break;
            }
        }
    }
}

void T5ynthProcessor::invalidatePositionRange (int lo, int hiExclusive)
{
    juce::uint32 bits = 0;
    for (int p = lo; p < hiExclusive; ++p)
        bits |= (1u << static_cast<juce::uint32> (p));
    cachePosReadyMask_.fetch_and (~bits, std::memory_order_acq_rel);
    {
        const juce::ScopedLock sl (getCallbackLock());
        revokeVoiceClaimsInRange (lo, hiExclusive);
        // And hand back HERE, not "on the next distribute pass". A held GRANULAR
        // voice can only be crossfaded off the audio thread - processBlock's own
        // freeze pass always runs allowMorph=false - and when a range's stamp
        // goes to zero (the cache emptied, the last snapshot cleared) nothing is
        // ever built again, so the sweep in prepareCachePosition never runs and
        // that voice would play a take from a cache that no longer exists for the
        // rest of its life. Each distribute leaves voices that still hold a
        // master of their OWN alone, so the untouched range keeps travelling.
        voiceManager.distributeSamplerBuffer (masterSampler, 0.0f, /*allowMorph=*/false,
                                              /*onAudioThread=*/false);
        voiceManager.distributeWavetableFrames (masterOsc);
        voiceManager.distributeFreezeBuffer (masterFreeze,
                                             paramCache.driftCrossfade->load(), true,
                                             /*onAudioThread=*/false);
    }
    // The audio thread owns the gesture arrays and the record of where voices
    // point, and it can be in the middle of installing a claim this pass cannot
    // see, so it sweeps the same range itself.
    voiceCacheRevokeReq_.store (true, std::memory_order_release);
}

bool T5ynthProcessor::serviceCachePositionEngines()
{
    // Computed HERE rather than pushed from wherever a parameter changes: the
    // inputs are a vector the message thread grows, engine state the callback
    // lock guards, and a handful of APVTS atomics. One read under the lock, on
    // the thread that acts on the answer, is both cheaper and harder to get
    // wrong than a notification from each of a dozen sites.
    //
    // TWO stamps, not one. The SOURCE acts at once; the SETTINGS wait for the
    // hand to come off the control. Splitting them is the whole point - see
    // both functions.
    //
    // Under the lock, because getPointsLocked and the three point values are
    // engine state the callback lock guards.
    const juce::uint32 nowMs = juce::Time::getMillisecondCounter();
    juce::uint64 setNow = 0, srcCache = 0;
    {
        const juce::ScopedLock sl (getCallbackLock());
        setNow   = cachePositionSettingsStamp();
        srcCache = cachePositionSourceStamp();
    }
    // Asked every pass. TRUE on the single pass a run of settings changes ends.
    const bool setRunEnded = settingsRunEnded (setNow, nowMs);

    if (srcCache != cachePosSrcBuiltCache_ || setRunEnded)
    {
        // Nothing to build and nothing built: invalidating would take the
        // callback lock and run three distribute passes for no reason.
        if (srcCache != 0 || cachePosSrcBuiltCache_ != 0)
        {
            invalidatePositionRange (0, kMaxCachePositions);
            cachePosSrcBuiltCache_ = srcCache;
            cachePosNextToBuild_   = 0;
            return srcCache != 0;           // come back next pass to build
        }
    }

    if (srcCache == 0)
        return false;

    // Walk to the next position that is not already current.
    {
        const juce::uint32 ready = cachePosReadyMask_.load (std::memory_order_acquire);
        // Deliberately NOT "are its settings current": that made the walk stop
        // for a reason that can end WITHOUT a stamp change - the control moved
        // away and back - and this cursor is persistent, so the positions it
        // walked past meanwhile were lost for good, leaving a range that never
        // finished building and a bar that silently stopped travelling over most
        // of it. A source stamp change always invalidates and rewinds the cursor
        // with it.
        //
        // What the debounce still buys is above: a settings change discards and
        // rebuilds ONCE, when the hand comes off. In between, positions are
        // built with live settings under no claim that they are current - the
        // run that is open will invalidate them all when it ends.
        while (cachePosNextToBuild_ < kMaxCachePositions
               && (ready & (1u << static_cast<juce::uint32> (cachePosNextToBuild_))) != 0)
            ++cachePosNextToBuild_;
    }
    const int index = cachePosNextToBuild_;
    if (index >= kMaxCachePositions)
        return false;                       // all built and current

    juce::AudioBuffer<float> source;
    double sourceRate = 44100.0;
    {
        // The sources are grown on the message thread; copy this one out under
        // cacheEntriesMutex_ - NOT getCallbackLock(). A take is megabytes, and
        // makeCopyOf under the callback lock is that memcpy with processBlock
        // parked behind it on Standalone/VST3/AU: at the deep-and-long end of
        // the cache that is a dropout per position built. The audio thread
        // never reads these, so it has no business in this lock.
        const std::lock_guard<std::mutex> lk (cacheEntriesMutex_);
        // Only while the cache is FULL - the bar does not travel a partial one.
        const int count = isInferenceCacheFull()
            ? juce::jmin (static_cast<int> (inferenceCacheEntries.size()), kMaxCachePositions)
            : 0;
        if (index < count)
        {
            const auto& e = inferenceCacheEntries[static_cast<size_t> (index)];
            source.makeCopyOf (e.audio);
            sourceRate = e.sampleRate > 0.0 ? e.sampleRate : 44100.0;
        }
    }
    if (source.getNumSamples() <= 0 || source.getNumChannels() <= 0)
    {
        // An empty entry, or a cache that is not full: simply not a position.
        // Walk on - the slots are a fixed layout, not a packed list, so index k
        // always means the same thing to the bar.
        ++cachePosNextToBuild_;
        return true;
    }

    const double hostRate  = cachePosHostRate_.load (std::memory_order_acquire);
    const int    hostBlock = cachePosHostBlock_.load (std::memory_order_acquire);
    auto& slot = cachePosEngines_[static_cast<size_t> (index)];
    if (slot == nullptr)
        slot = std::make_unique<CachePositionEngines>();
    if (hostRate != slot->preparedRate || hostBlock != slot->preparedBlock)
    {
        // Under the lock, because this is the one write to a position's engines
        // that is not a snapshot publish: prepare() resizes buffers and resets
        // plain members, and a voice already pointed at this position reads
        // those through shareBufferFrom on the audio thread. Only ever taken on
        // the first build of a position and after a host rate change.
        const juce::ScopedLock sl (getCallbackLock());
        slot->sampler.prepare (hostRate, hostBlock);
        slot->freeze .prepare (hostRate, hostBlock);
        slot->osc    .prepare (hostRate, hostBlock);
        slot->preparedRate  = hostRate;
        slot->preparedBlock = hostBlock;
    }

    if (! prepareCachePosition (*slot, source, sourceRate))
    {
        ++cachePosNextToBuild_;
        return true;
    }

    // Publish the bit LAST and with release, so a voice that sees it also sees
    // the three snapshots. If the stamp moved while this position was being
    // prepared, the next pass throws it away wholesale (above) - marking it
    // ready here regardless is deliberate: it is not WRONG audio, only audio
    // built for the configuration of a moment ago, and it is about to be
    // rebuilt anyway.
    cachePosReadyMask_.fetch_or (1u << static_cast<juce::uint32> (index),
                                 std::memory_order_release);
    ++cachePosNextToBuild_;
    return true;
}

bool T5ynthProcessor::prepareCachePosition (CachePositionEngines& dest,
                                            const juce::AudioBuffer<float>& raw,
                                            double sr)
{
    // The same pipeline loadGeneratedAudio runs for the live master, on another
    // set of engines and without any of the instrument-wide side effects: no
    // waveform snapshot, no generatedAudioFull, no reprepare source, no
    // wavetable traversal, no LCO bake state. A position is audio and nothing
    // else. Everything that shapes the audio is shared with the live path
    // deliberately - a position conditioned differently is a different sound,
    // and the player would hear the bar change the timbre rather than the take.
    const bool hfOn = paramCache.genHfBoost->load() > 0.5f;
    juce::AudioBuffer<float> feed = conditionGeneratedSource (raw, sr, hfOn);
    if (feed.getNumSamples() <= 0 || feed.getNumChannels() <= 0)
        return false;

    SamplePlayer::PrepareConfig config;
    bool autoPositionPoints = false;
    {
        const juce::ScopedLock sl (getCallbackLock());
        syncSamplerSettingsFromParametersLocked();
        config = masterSampler.capturePrepareConfig();
        autoPositionPoints = ! masterSampler.getPointsLocked();
    }

    float activeStartFrac = 0.0f;
    float activeEndFrac   = 1.0f;
    if (autoPositionPoints)
    {
        // Per ENTRY, from that entry's own audio - two takes do not share a loop
        // window. The live path writes its regions back into the sampler's
        // points; this one deliberately does not touch them, because P1/P2/P3
        // are one set of controls on the panel and sixteen positions cannot all
        // own them.
        const auto regions = analyzeGeneratedRegions (feed, sr, config.loopMode, config.crossfadeMs);
        activeStartFrac = regions.activeStartFrac;
        activeEndFrac   = regions.activeEndFrac;
        config.loopStartFrac = regions.loopStartFrac;
        config.loopEndFrac   = regions.loopEndFrac;
        // P1 comes from THIS entry too, not from the live sampler. The live
        // path keeps the player's P1 where the new audio allows it, but the
        // live path has one entry to be consistent with and this has sixteen:
        // the same P1 sits inside one take's active region and outside the
        // next one's, so following it would make a position's start depend on
        // which take happened to play last. Worse, it does not settle - a
        // landing rewrites P1 (loadGeneratedAudio), the rewrite changes the
        // stamp, the stamp throws away all sixteen positions, and the next
        // landing does it again, so the per-note path never gets to come up.
        // Unlocked means derived per entry; this is the rest of that rule.
        config.startPosFrac = activeStartFrac;
    }

    const bool wavetableMode = isWavetableMode();
    const auto wtMapping = makeWtTraversalMapping (feed.getNumSamples(),
                                                   config.startPosFrac,
                                                   config.loopStartFrac,
                                                   config.loopEndFrac);
    const float extractStart = wavetableMode ? wtMapping.extractStart : config.loopStartFrac;
    const float extractEnd   = wavetableMode ? wtMapping.extractEnd   : config.loopEndFrac;

    constexpr int frameCounts[] = { 32, 64, 128, 256 };
    const int fcIdx = static_cast<int> (paramCache.wtFrames->load());
    const int maxFrames = frameCounts[juce::jlimit (0, 3, fcIdx)];

    auto preparedSampler = dest.sampler.prepareBufferLoad (feed, sr, config);
    auto freezeBuffer    = makeFreezeLoadBuffer (feed, sr, config.normalizeOn,
                                                 activeStartFrac, activeEndFrac,
                                                 masterSampler);
    auto preparedFreeze  = dest.freeze.prepareBufferLoad (freezeBuffer, sr);
    auto preparedMip     = wavetableMode
        ? dest.osc.prepareFramesFromBuffer (feed, sr, extractStart, extractEnd, maxFrames)
        : dest.osc.prepareContiguousFrames (feed, sr, extractStart, extractEnd);

    {
        // Publish under the same lock loadGeneratedAudio publishes under, and
        // for the same reason: it is the one that is real on Standalone/VST3/AU.
        // On CLAP the three atomic stores inside the apply calls are what holds.
        //
        // NO distribute* here. A voice adopts a position on the audio thread's
        // own pass (processBlock's distributeSamplerBuffer et al.), which is
        // where morphToBufferFrom is allowed to run and where the Regen XFade is
        // applied - exactly as a regenerate does.
        const juce::ScopedLock sl (getCallbackLock());
        voiceManager.drainRetiredSamplerSnapshots();
        dest.sampler.applyPreparedBufferLoad (std::move (preparedSampler), config);
        // The transport, from THIS position's own length and points, written
        // before the position enters cachePosReadyMask_. That ordering is the
        // whole reason this is here and not on a per-pass sweep - these are
        // plain fields a voice reads through syncSharedConfigFrom on the audio
        // thread, and on CLAP getCallbackLock() does not exclude it. Every input
        // is in one of the two stamps - the engine mode in the source stamp,
        // the rest in the settings stamp - so a control the player moves
        // rebuilds rather than reaching in behind a sounding voice.
        //
        // On a FIRST build that is airtight - nothing has ever pointed here. On
        // a REBUILD there is one narrow window, stated rather than claimed away:
        // the audio thread can read a position out of readyCachePosition, then
        // invalidatePositionRange clears the mask bit and its scan misses the
        // claim because it has not been stored yet, and only then does the audio
        // thread store it. That voice holds a claim into this range for the rest
        // of its block. The install itself is a few hundred nanoseconds wide and
        // the rebuild follows the invalidate by at least one background pass, so
        // it needs the two to land inside the same buffer; the backstop is the
        // audio thread's own forgetPositionIndices at the top of its NEXT block,
        // which reaches it because atVoicePosIdx_ is written before the masters.
        // Worst case is one block reading a transport being rewritten - a wrong
        // extract window for that buffer, not a stuck note and not a hard swap.
        {
            WavetableOscillator::LoopMode oscLoopMode;
            switch (config.loopMode)
            {
                case SamplePlayer::LoopMode::OneShot:  oscLoopMode = WavetableOscillator::LoopMode::OneShot;  break;
                case SamplePlayer::LoopMode::PingPong: oscLoopMode = WavetableOscillator::LoopMode::PingPong; break;
                default:                               oscLoopMode = WavetableOscillator::LoopMode::Loop;     break;
            }
            dest.sampler.setWtExtractStart (wtMapping.extractStart);
            dest.sampler.setWtExtractEnd   (wtMapping.extractEnd);
            dest.osc.setAutoScanStartPos (wtMapping.startInExtract);
            dest.osc.setAutoScanLoop (wtMapping.loopStartInExtract,
                                      wtMapping.loopEndInExtract, oscLoopMode);
            if (paramCache.wtAutoScan->load() > 0.5f)
            {
                dest.osc.setAutoScan (true);
                dest.osc.setAutoScanRate (sr > 0.0 ? sr : 44100.0, wtMapping.regionSamples);
            }
            else
            {
                dest.osc.setAutoScan (false);
            }
        }
        dest.freeze .applyPreparedBufferLoad (std::move (preparedFreeze));
        dest.osc    .applyPreparedMipData    (std::move (preparedMip));
        dest.osc.setMorphTimeMs (paramCache.driftCrossfade->load());
        // THE SWEEP, and it is not optional. Publishing drops this position's
        // own reference to the three snapshots it held a moment ago, and a
        // voice that is still holding one is then its LAST owner - so the next
        // audio-thread assignment that displaces it (noteOn's shareBufferFrom,
        // a morph completing) would free megabytes on the audio thread. Every
        // other publish site in this file follows itself with exactly these
        // three calls for exactly that reason (loadGeneratedAudio,
        // serviceSamplerReprepare); a position is no different, and it is the
        // one that can go unswept for a whole idle stretch because
        // skipSynthesis stops the audio thread's own distribute pass.
        //
        // Same arguments those callers pass. allowMorph=false for the sampler
        // (morphToBufferFrom is audio-thread-only by contract - the crossfade
        // starts on processBlock's next pass); wavetable and granular crossfade
        // here, off the audio thread, over the Regen XFade. Each loop reads
        // each voice's OWN master, so a voice following another position is
        // handed that one and not this.
        voiceManager.distributeSamplerBuffer (masterSampler, 0.0f, /*allowMorph=*/false,
                                              /*onAudioThread=*/false);
        voiceManager.distributeWavetableFrames (masterOsc);
        voiceManager.distributeFreezeBuffer (masterFreeze,
                                             paramCache.driftCrossfade->load(), true,
                                             /*onAudioThread=*/false);
        dest.sourceSamples = feed.getNumSamples();
        dest.sourceRate    = sr > 0.0 ? sr : 44100.0;
    }
    return true;
}

void T5ynthProcessor::loadDcoWavetable(const juce::AudioBuffer<float>& frameStrip,
                                       float motionRateHz)
{
    // Message thread. The strip is N baked single cycles laid end-to-end
    // (mono, N*2048 samples) — extractContiguousFrames re-slices it on exact
    // frame boundaries (no pitch detection, no resampling). Publish discipline
    // mirrors loadGeneratedAudio: frame-slicing off the lock (prepareExactFrames,
    // no publish — publishedMipData_ publishes through the real atomic
    // free-function API, which is what covers CLAP; kept off-lock here purely
    // so the extraction work never delays the audio thread's next processBlock
    // on the formats where this lock is in effect), traversal/morph/distribute
    // under it (applyPreparedMipData first, so distributeWavetableFrames sees it).
    if (frameStrip.getNumChannels() < 1
        || frameStrip.getNumSamples() < WavetableOscillator::FRAME_SIZE)
        return;

    const double sr = getSampleRate() > 0.0 ? getSampleRate() : 44100.0;

    // The DCO is a wavetable source: make it audible. Host-visible param
    // change, message thread, before the engine data lands so the block-param
    // mapper picks both up together. Remember the engine the user came from
    // so the next neural generation can restore it — a re-bake while the DCO
    // is already active keeps the original stash (the pre-DCO engine), and a
    // user genuinely on Wavetable for neural audio has nothing to restore.
    {
        const int cur = static_cast<int>(paramCache.engineMode->load());
        if (cur != EngineMode::Lco)
            dcoPrevEngineMode_ = cur;
        else if (!dcoTableActive_.load(std::memory_order_relaxed))
            dcoPrevEngineMode_ = -1;
    }
    if (auto* engineParam = parameters.getParameter(PID::engineMode))
        engineParam->setValueNotifyingHost(
            engineParam->convertTo0to1(static_cast<float>(EngineMode::Lco)));
    // Movement by default: a fresh bake must move continuously, so force the
    // transport to Loop — the param's registered default (the sampler's
    // One-shot) would freeze the motion after one pass. Same host-visible
    // write pattern as engineMode above, so the Loop button lights up; the
    // loop-mode buttons keep full control afterwards.
    if (auto* loopParam = parameters.getParameter(PID::loopMode))
        loopParam->setValueNotifyingHost(
            loopParam->convertTo0to1(static_cast<float>(LoopMode::Loop)));
    // Movement by default, continued: the DCO/LCO table's motion now runs
    // through the SAME standard AutoScan transport used everywhere else (the
    // oscillator owns no private motion), so make the AutoScan toggle
    // host-visible too — same write pattern as engineMode/loopMode above, so
    // the AutoScan button lights up and the user can switch it off immediately
    // after (mirrored onto masterOsc every block — see the dcoTableActive_
    // branch in processBlock).
    if (auto* autoScanParam = parameters.getParameter(PID::wtAutoScan))
        autoScanParam->setValueNotifyingHost(1.0f);

    // Bit-exact adoption — NOT extractContiguousFrames: its seam ramp and
    // per-frame renorm are corrections for arbitrary neural slices and
    // audibly corrupt exact closed-form cycles (setExactFrames doc). Also
    // marks the table content-seamless so auto-scan Loop wraps don't slew
    // back through the whole table (the "dropout every table-pass" defect).
    // Off-lock compute only (prepareExactFrames) — see this function's top
    // comment; the publish happens inside the lock below via
    // applyPreparedMipData().
    auto preparedMipData = masterOsc.prepareExactFrames(frameStrip);

    {
        // Guard engine-state mutation against the realtime callback (same
        // rule as loadGeneratedAudio).
        const juce::ScopedLock sl (getCallbackLock());

        // Publish before anything below reads it (setAutoScanLoop/setAutoScan/
        // distributeWavetableFrames all act on the newly adopted bank).
        masterOsc.applyPreparedMipData(std::move(preparedMipData));

        // NOT syncWavetableTraversal(): it re-derives extract brackets and rate
        // from a neural buffer, which do not apply to a DCO table. The DCO
        // table is an authored gesture with its own tempo, but it now moves
        // through the SAME standard AutoScan transport as neural mode (the
        // oscillator owns no private motion) — full range [0,1] (a DCO gesture
        // has no source brackets), Loop by default (already made host-visible
        // above). The recipe's motion_rate_hz sets the tempo; older recipes
        // without it fall back to the legacy strip-length rate. Movement is
        // always on at load (matching the prior behaviour); the AutoScan
        // toggle write above lets the user switch it off immediately after
        // (mirrored onto masterOsc every block — see processBlock), and the
        // manual Scan control and modulation still ADD on top.
        masterOsc.setAutoScanLoop(0.0f, 1.0f, WavetableOscillator::LoopMode::Loop);
        masterOsc.setAutoScanStartPos(0.0f);
        masterOsc.setAutoScanRateHz(
            motionRateHz > 0.0f
                ? motionRateHz
                : static_cast<float>(sr / static_cast<double>(frameStrip.getNumSamples())));
        masterOsc.setAutoScan(true);

        masterOsc.setMorphTimeMs(paramCache.driftCrossfade->load());
        // Gate the per-block traversal re-sync BEFORE distributing, so no
        // audio block can re-derive neural scan brackets over the DCO table.
        dcoTableActive_.store(true, std::memory_order_relaxed);
        wtSlicedAtFramesIdx_ = -1;   // masterOsc holds no neural slicing now
        // A HELD note plays the freshly baked table: active wavetable voices
        // equal-power crossfade over the Regen XFade time, silent voices adopt.
        voiceManager.distributeWavetableFrames(masterOsc);
    }

    // Publish the baked strip for the engine-window WT display. Message thread
    // (makeCopyOf allocates — fine here, never on the audio thread), OUTSIDE the
    // callback lock: it is display data, not engine state. The SynthPanel timer
    // reads it via hasNewWtDisplay() and draws the table frame-decimated. NOT the
    // sample path (newWaveformReady) — a bake sets no sample snapshot, so the
    // extraction-region sample view never fires for the LCO.
    wtDisplaySnapshot.makeCopyOf(frameStrip);
    newWtDisplayReady.store(true, std::memory_order_release);
}

void T5ynthProcessor::reloadProcessedAudio(const juce::AudioBuffer<float>& processed)
{
    samplerProcessorDebugLog("reloadProcessedAudio begin samples=" + juce::String(processed.getNumSamples())
                             + " masterBefore={" + masterSampler.debugStateString() + "}");
    SamplePlayer::PrepareConfig samplerConfig;
    bool wavetableMode = false;
    {
        const juce::ScopedLock sl (getCallbackLock());
        syncSamplerSettingsFromParametersLocked();
        samplerConfig = masterSampler.capturePrepareConfig();
        wavetableMode = isWavetableMode();
    }
    auto preparedSamplerLoad = masterSampler.prepareBufferLoad(processed, generatedSampleRate, samplerConfig);
    storeSamplerReprepareSource(preparedSamplerLoad.originalBuffer, generatedSampleRate);
    juce::AudioBuffer<float> preparedGeneratedAudio;
    preparedGeneratedAudio.makeCopyOf(processed);
    juce::AudioBuffer<float> preparedWaveformSnapshot;
    if (processed.getNumChannels() > 0 && processed.getNumSamples() > 0)
    {
        preparedWaveformSnapshot.setSize(1, processed.getNumSamples(), false, false, true);
        preparedWaveformSnapshot.copyFrom(0, 0, processed, 0, 0, processed.getNumSamples());
    }

    // Defaults to nullptr (no extraction below) — applyPreparedMipData() no-ops
    // on nullptr, matching this function's original behaviour of leaving
    // masterOsc's bank untouched when the outer condition below is false.
    WavetableOscillator::MipDataPtr preparedMipData;
    int slicedAtIdx = wtSlicedAtFramesIdx_;   // what masterOsc is sliced at after the publish below
    if (preparedWaveformSnapshot.getNumSamples() > 0 && masterOsc.hasFrames())
    {
        const auto wtMapping = makeWtTraversalMapping(preparedWaveformSnapshot.getNumSamples(),
                                                      samplerConfig.startPosFrac,
                                                      samplerConfig.loopStartFrac,
                                                      samplerConfig.loopEndFrac);
        float start = wavetableMode ? wtMapping.extractStart : samplerConfig.loopStartFrac;
        float end   = wavetableMode ? wtMapping.extractEnd   : samplerConfig.loopEndFrac;

        constexpr int frameCounts[] = {32, 64, 128, 256};
        int fcIdx = static_cast<int>(paramCache.wtFrames->load());
        int maxFrames = frameCounts[juce::jlimit(0, 3, fcIdx)];

        // Off-lock compute only, no publish (see WavetableOscillator::
        // prepareFramesFromBuffer's doc comment) — publishedMipData_ publishes
        // through the real atomic free-function API, which is what covers
        // CLAP; kept off-lock here purely so the extraction/FFT work never
        // delays the audio thread's next processBlock on the formats where
        // this lock is in effect. The publish happens inside the lock below
        // via applyPreparedMipData(), before distributeWavetableFrames reads it.
        preparedMipData = wavetableMode
            ? masterOsc.prepareFramesFromBuffer(preparedWaveformSnapshot, generatedSampleRate, start, end, maxFrames)
            : masterOsc.prepareContiguousFrames(preparedWaveformSnapshot, generatedSampleRate, start, end);
        if (preparedMipData != nullptr)
            slicedAtIdx = wavetableMode ? juce::jlimit(0, 3, fcIdx) : -1;
    }
    auto preparedFreezeBuffer = makeFreezeLoadBuffer(processed,
                                                     generatedSampleRate,
                                                     samplerConfig.normalizeOn,
                                                     0.0f,
                                                     1.0f,
                                                     masterSampler);
    // Off-lock compute: mixdown only, no publish (see FreezeTextureEngine::
    // prepareBufferLoad's doc comment). The actual publish happens inside the
    // lock below, alongside masterSampler's/masterOsc's. masterFreeze.
    // publishedSnapshot_ publishes through the real atomic free-function API
    // (see its declaration in FreezeTextureEngine.h) — computed off-lock here
    // purely to keep the mixdown from delaying the audio thread's next
    // processBlock on the formats where this lock is in effect.
    auto preparedFreezeSnapshot = masterFreeze.prepareBufferLoad(preparedFreezeBuffer, generatedSampleRate);
    {
        const juce::ScopedLock sl (getCallbackLock());

        // Update stored audio and reload into sampler without Rumble/HF/Normalize
        generatedAudioFull = std::move(preparedGeneratedAudio);
        voiceManager.drainRetiredSamplerSnapshots();
        masterSampler.applyPreparedBufferLoad(std::move(preparedSamplerLoad), samplerConfig);
        masterFreeze.applyPreparedBufferLoad(std::move(preparedFreezeSnapshot));
        masterOsc.applyPreparedMipData(std::move(preparedMipData));
        wtSlicedAtFramesIdx_ = slicedAtIdx;
        if (preparedWaveformSnapshot.getNumSamples() > 0)
            waveformSnapshot = std::move(preparedWaveformSnapshot);
        // Held sampler notes crossfade onto the reprocessed sample on the next
        // audio-thread distribute pass (off-thread → allowMorph=false).
        voiceManager.distributeSamplerBuffer(masterSampler, 0.0f, /*allowMorph=*/false,
                                             /*onAudioThread=*/false);
        if (masterOsc.hasFrames())
        {
            dcoTableActive_.store(false, std::memory_order_relaxed);  // re-extracted from processed audio above
            clearLcoBakeSnapshot();
            // Neural extraction reclaims masterOsc with fresh, definitely-not-
            // stale content.
            syncWavetableTraversal(generatedSampleRate, waveformSnapshot.getNumSamples());
            masterOsc.setMorphTimeMs(paramCache.driftCrossfade->load());
            voiceManager.distributeWavetableFrames(masterOsc);
        }
        // Reprocessed audio (e.g. Rumble/HF/Normalize changed) → held granular
        // voices crossfade-adopt it live, like Wavetable above. Off the audio
        // thread (under getCallbackLock), so morphToBufferFrom is RT-safe here.
        voiceManager.distributeFreezeBuffer(masterFreeze, paramCache.driftCrossfade->load(), true,
                                            /*onAudioThread=*/false);

        samplerProcessorDebugLog("reloadProcessedAudio end masterAfter={" + masterSampler.debugStateString() + "}");

        if (waveformSnapshot.getNumSamples() > 0)
        {
            newWaveformReady.store(true, std::memory_order_release);
        }
    }

    // Reprocessed audio re-extracted the WT frames above → refresh the fan too.
    if (wavetableMode)
        publishWtDisplayFromOscFrames();
}

int T5ynthProcessor::maxInferenceCacheCapacityForDuration() const
{
    // 192 slot-seconds; the header carries why the budget is slot-seconds and
    // not bytes. Descending, so the first fit is the deepest one that fits.
    constexpr float kSlotSecondBudget = 192.0f;

    // Half a display detent. The Duration slider steps in 0.01s, so this is the
    // widest tolerance that still separates two values the user can tell apart -
    // and it has to be here, because the number in the parameter is NOT the
    // number snapGenerationDuration produced. AudioParameterFloat::setValue
    // applies convertFrom0to1 without snapToLegalValue, and the atomic behind
    // getRawParameterValue is written as convertFrom0to1(convertTo0to1(v)) - two
    // trips through a 0.3 skew, whose 1/0.3 exponent multiplies the float error.
    // A slider reading exactly "96.00s" arrives here as 96.0000076, and a bare
    // <= 192 then denies the 2-slot rung that this Duration is supposed to grant.
    // Measured: without this tolerance all ten detents that display 96.00s give
    // 0, and 12s/24s only pass because this platform's libm happens to round
    // down - correctly-rounded arithmetic drops them a rung too.
    constexpr float kDetentTolerance = 0.005f;

    const float duration = juce::jmax(0.001f, paramCache.genDuration->load());
    for (int depth : { 16, 8, 4, 2 })
        if (duration <= kSlotSecondBudget / static_cast<float>(depth) + kDetentTolerance)
            return depth;
    return 0;
}


int T5ynthProcessor::sanitizeCacheCapacity(int capacity)
{
    // The five depths both rows offer. Anything else is ROUNDED UP to the next
    // one, never down, and only a request for 0 switches a cache off.
    //
    // It used to fall to 0 - the row can only ask for one of the five, so an
    // in-between value only ever arrives from a FILE, where it means "this many
    // entries are in here". Reading that as "off" threw every one of them away
    // and left a preset's recorded run unloadable, which is the opposite of what
    // widening the stored depth to the entry count was for.
    static constexpr int kAllowed[] = { 0, 2, 4, 8, 16 };
    constexpr int maxAllowed = kAllowed[sizeof(kAllowed) / sizeof(kAllowed[0]) - 1];
    if (capacity >= maxAllowed)
        return maxAllowed;
    for (int allowed : kAllowed)
        if (capacity <= allowed)
            return allowed;
    return maxAllowed;
}

void T5ynthProcessor::setInferenceCacheCapacity(int capacity)
{
    // 32 and 64 were dropped: a preset carrying a take that deep runs to hundreds of
    // megabytes, and the two switch cells they held now carry the offline-take mode
    // (and, next, the MPE feature). A preset saved at either clamps to 16 below.
    const int sanitized = sanitizeCacheCapacity(capacity);

    if (sanitized == inferenceCacheCapacity)
        return;

    // Under the same mutex clearInferenceCache takes: the position builder reads
    // this alongside the entries (isInferenceCacheFull), and the two must not
    // part company even for one pass.
    {
        const std::lock_guard<std::mutex> lk(cacheEntriesMutex_);
        inferenceCacheCapacity = sanitized;
    }
    clearInferenceCache();   // publishes the zone count for us
}

void T5ynthProcessor::clearInferenceCache()
{
    // Anything still on its way: a position posted into a cache that is being
    // emptied must not install into whatever fills it next.
    atCachePosReq_.store(0, std::memory_order_release);
    // Whatever it named is gone with the entries themselves - loadGeneratedAudio
    // is not necessarily what got here (a preset can restore a cache with
    // hasAudio false, going through addInferenceCacheEntry alone), so this is
    // the one place a clear is guaranteed to happen and the index has to
    // agree with it rather than keep pointing at an entry that no longer
    // exists.
    inferenceCacheLoadedIndex_.store(-1, std::memory_order_release);
    // UNDER cacheEntriesMutex_, because this vector is no longer read only by
    // the thread that writes it: the per-note position builder reads it from
    // samplerReprepareThread (see serviceCachePositionEngines), and a clear
    // that reallocates or frees underneath that read is a use-after-free on
    // the entries' AudioBuffers. Emptied by swapping into a local so the actual
    // deallocation happens after the mutex is released.
    std::vector<InferenceCacheEntry> doomed;
    {
        const std::lock_guard<std::mutex> lk(cacheEntriesMutex_);
        doomed.swap(inferenceCacheEntries);
        inferenceCachePlaybackIndex = 0;
        inferenceCacheIsOfflineTake = false;   // whatever it held, it is gone with it
        publishInferenceCacheTraversableZones();
    }
}

void T5ynthProcessor::publishInferenceCacheTraversableZones()
{
    // Every mutation of the cache ends here. Only a FULL cache is traversable:
    // while it is filling, the reachable positions would move under the hand.
    inferenceCacheTraversableZones_.store(
        isInferenceCacheFull() ? static_cast<int>(inferenceCacheEntries.size()) : 0,
        std::memory_order_release);
    inferenceCacheGeneration_.fetch_add(1, std::memory_order_acq_rel);
}

bool T5ynthProcessor::addInferenceCacheEntry(const juce::AudioBuffer<float>& buffer, double sampleRate,
                                             const juce::AudioBuffer<float>& resynthSeed)
{
    if (inferenceCacheCapacity <= 0
        || static_cast<int>(inferenceCacheEntries.size()) >= inferenceCacheCapacity
        || buffer.getNumSamples() <= 0
        || buffer.getNumChannels() <= 0)
        return false;

    // The COPY happens off the lock - it is the expensive part (a whole take)
    // and nothing else can see the local yet.
    InferenceCacheEntry entry;
    entry.audio.makeCopyOf(buffer);
    entry.sampleRate = sampleRate > 0.0 ? sampleRate : 44100.0;
    if (resynthSeed.getNumSamples() > 0)
        entry.resynthSeed.makeCopyOf(resynthSeed);

    // The push_back is under the mutex, for the reason clearInferenceCache
    // states: the position builder reads this vector from another thread, and a
    // push_back that reallocates frees the storage out from under that read.
    {
        const std::lock_guard<std::mutex> lk(cacheEntriesMutex_);
        inferenceCacheEntries.push_back(std::move(entry));
        if (isInferenceCacheFull())
            inferenceCachePlaybackIndex = 0;
        publishInferenceCacheTraversableZones();
    }
    return true;
}

bool T5ynthProcessor::playInferenceCacheEntry(int index)
{
    if (!isInferenceCacheFull())
        return false;


    const int count = static_cast<int>(inferenceCacheEntries.size());
    index = juce::jlimit(0, count - 1, index);
    const auto& entry = inferenceCacheEntries[static_cast<size_t>(index)];
    // The sequential cursor lands one past whatever was played, by hand or in
    // sequence, so a Re-Prompt step after a hand-driven jump carries on from
    // where the hand left off instead of from where the sweep had got to.
    inferenceCachePlaybackIndex = (index + 1) % count;
    juce::AudioBuffer<float> seed;   // empty: the take is its own seed
    if (entry.resynthSeed.getNumSamples() > 0)
        seed.makeCopyOf(entry.resynthSeed);
    setResynthSeedForNextLoad(std::move(seed));
    loadGeneratedAudio(entry.audio, entry.sampleRate, index);
    return true;
}

bool T5ynthProcessor::playNextInferenceCacheEntry()
{
    if (!isInferenceCacheFull())
        return false;
    return playInferenceCacheEntry(inferenceCachePlaybackIndex);
}

namespace
{
/** One aftertouch press, as it travels from the audio thread to the message
 *  thread: the position asked for and the serial of the press that asked, in a
 *  single word so the two cannot be read apart. 0 means the mailbox is empty. */
inline juce::uint64 makeTraversalReq(unsigned seq, int idx)
{
    return (static_cast<juce::uint64>(seq) << 32)
         | static_cast<juce::uint32>(idx + 1);
}
inline unsigned traversalReqSeq(juce::uint64 v) { return static_cast<unsigned>(v >> 32); }
inline int      traversalReqIdx(juce::uint64 v)
{
    return static_cast<int>(static_cast<juce::uint32>(v & 0xffffffffu)) - 1;
}
/** Serial `a` is at or before serial `b`, wrap included. */
inline bool traversalSeqReached(unsigned a, unsigned b)
{
    return static_cast<juce::int32>(a - b) <= 0;
}

/** Which of `zones` equal steps the pressure has reached, with a dead band so a
 *  finger resting on a boundary does not walk back and forth over it. Returns
 *  -1 when there is nothing to travel through.
 *
 *  The band is deliberately wide - three quarters of a step - because a step
 *  here is not a value change but a whole sample being crossfaded in. Getting
 *  one too late costs nothing; getting one twice is audible. */
int traversalZone(float pressure, float amount, int zones, int currentZone)
{
    if (zones <= 0)  return -1;
    if (zones == 1)  return 0;

    // The bar's amount is a DEPTH here as it is everywhere else in this module:
    // it says how far through the cache full pressure carries. Half a bar spans
    // half the entries, and its sign is read by the caller as the direction.
    // MAGNITUDE, because the reading is signed: maxHeldExpression returns the
    // held voice furthest from rest and keeps the sign, since X leans both ways.
    // Clamping instead of rectifying would make a down-bend read as rest — and
    // one voice bent down would cancel another bent up, leaving the whole
    // negative half of the axis inert for these two targets. Rest is still rest:
    // |0| is 0. The sign of the AMOUNT stays the caller's direction, as before.
    const float drive  = juce::jlimit(0.0f, 1.0f, std::abs(pressure)) * std::abs(amount);
    const float scaled = drive * static_cast<float>(zones);

    // EQUAL-WIDTH STEPS, and both ends always land. Rounding to the nearest
    // position instead would make the first and last steps half as wide as the
    // rest - measured on a 16-deep cache, the last entry then lived in the top
    // three aftertouch values alone, and a two-deep cache with the bar at half
    // could not be moved at all: armed, and inert over its whole travel. Each
    // step is now 1/N of the travel, and pressed fully in (or fully released)
    // the traveller is at an end of what this bar spans, where no hysteresis may
    // hold it back.
    //
    // The floor carries the SAME epsilon the test above does. The bar's amount
    // comes off a snapped slider grid, and the snap is a multiply-add that the
    // compiler contracts to an FMA - so the value drawn as 0.50 arrives as
    // 0.49999997. On a two-deep cache that is floor(0.99999994) = 0: the top of
    // the bar's travel resolves to the step it started in, and a bar that
    // engages on travel would then never engage at all. Inert over its whole
    // length, for every amount that lands exactly on 1/zones.
    if (drive >= std::abs(amount) - 1.0e-4f || drive <= 1.0e-4f)
        return juce::jlimit(0, zones - 1, static_cast<int>(std::floor(scaled + 1.0e-4f)));

    // A quarter of a step of overshoot before a boundary is crossed. Wide,
    // because a step here is not a value moving but a whole sample being
    // crossfaded in: taking one late costs nothing, taking one twice is audible.
    if (currentZone >= 0
        && scaled > static_cast<float>(currentZone) - 0.25f
        && scaled < static_cast<float>(currentZone) + 1.25f)
        return juce::jlimit(0, zones - 1, currentZone);   // a shrunken cache must not leak an old zone

    return juce::jlimit(0, zones - 1, static_cast<int>(std::floor(scaled + 1.0e-4f)));
}
} // namespace

void T5ynthProcessor::updateVoiceCachePositions(float cacheAmt, int cacheSrc, int zones)
{
    bool repointed = false;
    updateVoiceBarPositions(atVoiceCache_, cacheAmt, cacheSrc, zones, /*posBase=*/0, repointed);
    if (repointed)
        requestVoiceCacheService();
}

void T5ynthProcessor::updateVoiceHandChanges()
{
    // Audio thread, EVERY block, above both bars and above every early return.
    //
    // Whose hand is on a voice is a property of the VOICE. Kept per bar it went
    // stale in every gap - a bar at rest, a bar whose amount was zero, a bar
    // whose per-note path did not apply, all stop recording - and that bar's
    // first pass back then read its own staleness as "this voice changed hands"
    // and threw away the record of where the voice points and who owns it, under
    // a finger that had not moved.
    //
    // What is forgotten is the GESTURE, never the pointer. A releasing voice
    // must keep the sample it is playing, so the master is deliberately left
    // where it is; noteOn clears it. The index goes because the next key on this
    // voice must not read the last one's position as "already there" and skip
    // its own landing.
    for (int i = 0; i < VoiceManager::MAX_VOICES; ++i)
    {
        const size_t vi = static_cast<size_t>(i);
        const juce::uint64 epoch = voiceManager.getVoice(i).triggerEpoch;
        const int          chan  = voiceManager.voiceExprChannel(i);
        // Not a hand: free, releasing, or held by a pedal or a sequencer. Every
        // block it stays that way, which is idempotent and is what makes the
        // next key on this voice start from a bearing.
        //
        // A held voice changes hands two ways that are otherwise invisible: a
        // STEAL (a fresh strike on a voice whose old key was still down, which
        // bumps triggerEpoch) and the mono LEGATO hand-off (deliberately not a
        // fresh strike, but a new finger on a new member channel - the same
        // place re-bases Y and zeroes X for exactly this reason). Without
        // catching them the new key arrives already ENGAGED and lands a position
        // with no hand having moved - after a legato hand-off the FIRST one,
        // because X was just zeroed under it.
        if (voiceManager.isVoiceKeyHeld(i)
            && epoch == atVoiceEpoch_[vi] && chan == atVoiceChan_[vi])
            continue;
        atVoiceEpoch_[vi] = epoch;
        atVoiceChan_[vi]  = chan;
        atVoiceCache_.zone[vi]    = -1;
        atVoiceCache_.base[vi]    = -1;
        atVoiceCache_.engaged[vi] = false;
        atVoicePosIdx_[vi]   = -1;
        atVoiceBarOwner_[vi] = 0;
    }
}

void T5ynthProcessor::updateVoiceBarPositions(VoiceBarState& st, float amt, int src, int zones,
                                              int posBase, bool& repointed)
{
    // Audio thread. Every held key resolves its OWN position out of its own
    // reading on this bar's axis, and is pointed at the master prepared for that
    // position. Pointing is all this does: the crossfade onto it is the audio
    // thread's own distribute pass a few hundred lines up in processBlock, over
    // the same Regen XFade every other buffer change uses. Nothing here
    // allocates, locks or blocks.
    //
    // No mailbox, no engage-once claim, no acted index. That machinery exists
    // because an instrument-wide landing is a whole load - in the LRO a Csound
    // recompile - so it must happen once per position the hand reaches and
    // never under a motionless finger. Here a landing is one pointer, and
    // morphToBufferFrom's own pointer-identity guard makes a repeat free. What
    // does carry over is the rule that THE HAND HAS TO MOVE, per voice: a key
    // taken and not yet moved sits at the step it landed on, and until it is
    // carried off that step the voice keeps the sound the instrument is playing
    // instead of crossfading to position 0 on touch-down.
    // Derived, never passed: the two bars share one record of where each voice
    // points, and an argument for that is an argument that can be handed in
    // wrong. See atVoiceBarOwner_.
    const int8_t barId = (&st == &atVoiceCache_) ? 1 : 2;
    st.active = true;
    for (int i = 0; i < VoiceManager::MAX_VOICES; ++i)
    {
        const size_t vi = static_cast<size_t>(i);
        // Hands only. Who changed hands, and what that forgets, is asked once
        // per block for both bars in updateVoiceHandChanges - never from here,
        // because a bar that is not running cannot keep such a record current
        // and its first pass back would read its own staleness as a new finger.
        if (! voiceManager.isVoiceKeyHeld(i))
            continue;

        const float reading = voiceManager.voiceExpression(i, src);
        const int prevZone = static_cast<int>(st.zone[vi]);
        const int zone = traversalZone(reading, amt, zones, prevZone);
        if (zone < 0)
            continue;
        st.zone[vi] = static_cast<int16_t>(zone);

        if (! st.engaged[vi])
        {
            if (st.base[vi] < 0)
                st.base[vi] = static_cast<int16_t>(zone);
            else if (zone != st.base[vi])
                st.engaged[vi] = true;
        }
        if (! st.engaged[vi])
            continue;

        // WHOSE voice is this. Both bars run over every held key in the same
        // block and write the one record of where it points, so the question
        // cannot be dodged: without an owner, the bar that happens to run second
        // overwrites the first one's landing on every block the two of them are
        // both engaged, and the pair re-point the same voice back and forth on
        // every buffer under motionless fingers - a crossfade restarted at block
        // rate and an async update posted with it.
        //
        // MOVING is the claim, and only a landing that ACTUALLY HAPPENS. A bar
        // merely sitting in a zone is not what the player is steering with and
        // defers; a bar whose position is not built yet takes nothing, because
        // claiming a voice it cannot point anywhere would freeze the bar that IS
        // sounding it out of its own stationary re-points.
        //
        // THE TIE, stated rather than left to run order: when both bars change
        // zone on the same block, the CACHE bar takes the voice. It runs second
        // here and would win anyway - what matters is that this is a decision.
        // A voice has one set of engine masters, so two bars wired to the same
        // axis have asked for something that cannot both happen, and the cache
        // is the larger surface (sixteen positions against four) and the
        // instrument's own material. Snap's point on such a block costs three
        // pointer stores and reaches no audio: the distribute pass that morphs
        // runs after BOTH bars, once.
        const int idx = posBase + (amt > 0.0f ? zone : (zones - 1 - zone));
        const bool moved = (zone != prevZone);
        if (idx == atVoicePosIdx_[vi])
        {
            // Already there - but if this bar is what carried it here, it owns
            // it, or the other bar could take it on a block nobody moved.
            if (moved)
                atVoiceBarOwner_[vi] = barId;
            continue;
        }
        if (! moved && atVoiceBarOwner_[vi] != barId)
            continue;                       // not my voice, and I have not moved
        const auto* pos = readyCachePosition(idx);
        if (pos == nullptr)
            continue;                       // not prepared yet - keep what is
                                            // playing, and claim NOTHING
        atVoiceBarOwner_[vi] = barId;
        atVoicePosIdx_[vi] = static_cast<int16_t>(idx);
        voiceManager.setVoiceEngineMasters(i, &pos->sampler, &pos->osc, &pos->freeze);
        repointed = true;
    }
}

void T5ynthProcessor::requestVoiceCacheService()
{
    // Not only for Freeze. A sampler voice that morphed on THIS pass has a
    // full reclaim slot, and its next morph is refused until the message
    // thread empties it - so a scrub has to keep asking, once per pass on
    // which anything moved. Idempotent and collapsing, so a fast hand that
    // crosses three positions in one message-loop turn costs one drain.
    voiceCacheServicePending_.store(true, std::memory_order_release);
    paramHandoff_.requestAsyncUpdate();
}

void T5ynthProcessor::dropVoiceBarOwnership(const VoiceBarState& st)
{
    // A bar that is no longer steering must not go on OWNING voices. Ownership
    // is what makes the other bar defer between step boundaries, so a bar taken
    // to zero - or re-armed by an axis change - that kept its claims would
    // freeze the live bar out of the voice until its own reading happened to
    // cross a step. With a source that does not move by itself (the mod wheel,
    // a breath controller parked where it was left) that is never.
    const int8_t barId = (&st == &atVoiceCache_) ? 1 : 2;
    for (auto& owner : atVoiceBarOwner_)
        if (owner == barId)
            owner = 0;
}

void T5ynthProcessor::rearmVoiceBar(VoiceBarState& st)
{
    // ONE bar's gesture, and only the gesture. Not the other bar's - a cache
    // axis change is not an event on the Snap bar, and wiping both meant a
    // finger mid-slide on one of them lost its travel because the other one's
    // routing was touched. And not where any voice POINTS: a voice keeps
    // sounding the position it is on, takes a bearing again, and has to be
    // carried off it. Where the record would otherwise be stale, the caller
    // clears it - see forgetPositionIndices.
    st.zone.fill(-1);
    st.base.fill(-1);
    st.engaged.fill(false);
    dropVoiceBarOwnership(st);
}

void T5ynthProcessor::forgetPositionIndices(int lo, int hiExclusive)
{
    // Audio thread; it owns this record. RANGED because the caller names the
    // positions that were actually refilled - a voice pointing outside that
    // range must not lose its travel for an event that was not about it.
    for (int i = 0; i < VoiceManager::MAX_VOICES; ++i)
    {
        const size_t vi = static_cast<size_t>(i);
        if (atVoicePosIdx_[vi] >= lo && atVoicePosIdx_[vi] < hiExclusive)
        {
            atVoicePosIdx_[vi]   = -1;
            atVoiceBarOwner_[vi] = 0;
            voiceManager.clearVoiceEngineMasters(i);
        }
        // The cache positions display's latch (voicePosLatched_) goes with the
        // voice's own master, not with the guard above: a released, pedalled or
        // sequencer voice has atVoicePosIdx_ pinned at -1, so the guard never
        // sees it, yet a fresh sound re-points it too (clearAllVoiceEngineMasters,
        // which runs before the revoke that leads here). A voice that still has
        // a master of its own still plays that position, and keeps its latch.
        if (voiceManager.voiceSamplerMaster(i) == nullptr)
            voicePosLatched_[vi] = -1;
    }
}

void T5ynthProcessor::releaseVoiceBar(VoiceBarState& st)
{
    // ONE bar. Another may well be in the middle of a gesture, and wiping both
    // would mean a bar at rest silently re-arming a travelling one under a
    // moving finger every block - and, with only one of them wired at all, the
    // wired one could never engage, because its base zone was thrown away before
    // it could be carried off.
    if (! st.active)
        return;
    st.active = false;
    st.zone.fill(-1);
    st.base.fill(-1);
    st.engaged.fill(false);
    dropVoiceBarOwnership(st);
}

void T5ynthProcessor::releaseVoiceCachePositions()
{
    releaseVoiceBar(atVoiceCache_);
}

void T5ynthProcessor::cancelParkedCachePosition()
{
    // What is PARKED, and only that. A position already in a mailbox was asked
    // for by a hand that had moved, and it is one turn of the message loop from
    // landing - a millisecond or two. Taking it back would make the same gesture
    // load or not load depending on whether that turn happened to come first,
    // and it would bite hardest at the bottom of the travel: on most keyboards
    // the pressure reaches zero a few milliseconds BEFORE the note-off, so the
    // last step of every phrase would be a coin toss.
    //
    // What waits behind a Csound swap is a different matter. That one arrives a
    // second or more later, long after the gesture, and it lives in the drain's
    // own state where dropping it is exact rather than a race.
    atCacheCancelSeq_.store(atPostSeq_, std::memory_order_release);
}

bool T5ynthProcessor::arpIsHoldingKeys() const
{
    // processBlock's `arpHoldingKeys`, in one place both it and the cache bar
    // can ask. The enable term is not optional - see its comment there.
    const int arpModeRaw = static_cast<int>(paramCache.arpMode->load());
    return arpModeRaw > 0
        && ! replayModeActive_.load(std::memory_order_acquire)
        && arpeggiator.hasHeldKeys();
}

void T5ynthProcessor::updateAftertouchTraversal(const BlockParams& bp)
{
    // Snapped to a clean zero at the threshold below which the control cannot be
    // set at all: a bar at rest holds -2.235e-08, not 0 (kAftertouchAmtEpsilon),
    // and every `== 0.0f` / `!= 0.0f` in this function would otherwise read an
    // untouched bar as armed.
    auto amtOf = [&bp] (int t)
    {
        const float a = bp.aftertouchTargetAmt[t];
        return std::abs (a) >= kAftertouchAmtEpsilon ? a : 0.0f;
    };
    const float cacheAmt = amtOf(AftertouchTarget::Cache);

    // A new instrument-wide sound landed since the last pass: every claim goes
    // back and every finger takes a fresh bearing. Done HERE, on the audio
    // thread, because the message thread's own revoke cannot see a claim this
    // thread is in the middle of installing - and because the gesture arrays
    // are this thread's alone.
    //
    // At the TOP, above every early return in this function. The request is
    // raised by the events that also empty the ready mask, and it is a
    // hand-back, not a gesture: it has to be honoured whether or not a key is
    // held and whether or not the bar is up. Left under the bar's own amount it
    // latched - the held voice stayed on a master that had been torn down,
    // carrying a stale record of where it pointed, and turning the bar up
    // minutes later fired the hand-back retroactively.
    if (voiceCacheRevokeReq_.exchange(false, std::memory_order_acq_rel))
    {
        // A re-arm PERMITS the next landing, it does not fire one - every voice
        // takes a bearing again and has to be carried off it.
        forgetPositionIndices(0, kMaxCachePositions);
        rearmVoiceBar(atVoiceCache_);
        // The granular half of the hand-back is not this thread's to make -
        // see voiceCacheHandBackReq_.
        voiceCacheHandBackReq_.store(true, std::memory_order_release);
        paramHandoff_.requestAsyncUpdate();
    }

    // Unconditionally, above both bars AND above every early return below. A
    // record only kept while a bar is steering goes stale in every gap, and the
    // first pass back reads that staleness as a new finger - see the body.
    updateVoiceHandChanges();

    // A press this bar made was dropped, or the slot it holds was written over.
    // Either way it no longer holds what it last asked for, and going on
    // believing it does would leave that position unreachable until the finger
    // had visited another one and come back.
    //
    // A full RE-ARM, not just the claim. Letting go of the claim alone would
    // leave the bar engaged, and an engaged bar with nothing claimed posts on
    // the very next block - firing a landing under a motionless finger, for a
    // snapshot the player was storing or a press that was just discarded. The
    // same rule as every other re-arm in this function: it permits the next
    // landing, it does not make one.
    if (atCacheForgetActed_.exchange(false, std::memory_order_acq_rel))
    {
        atCacheZone_ = -1; atCacheActedIdx_ = -1;
        atCacheEngaged_ = false; atCacheBaseZone_ = -1;
    }

    // The bar re-arms when it goes down, or turning it back up with the finger
    // already resting where it left off would post nothing and the instrument
    // would sit on whatever is loaded instead of going where the hand is.
    // Once, when the bar goes down - not on every block it spends at zero. Most
    // patches leave it at zero forever, and a cancel raised on every block would
    // sit permanently true: harmless today, because nothing else fills the
    // parking slot, and a trap for whoever adds something that does.
    if (cacheAmt == 0.0f && (atCacheZone_ >= 0 || atCacheActedIdx_ >= 0
                             || atCacheEngaged_ || atCacheBaseZone_ >= 0))
    {
        atCacheZone_ = -1; atCacheActedIdx_ = -1;
        atCacheEngaged_ = false; atCacheBaseZone_ = -1;
        cancelParkedCachePosition();
    }
    if (cacheAmt == 0.0f)
    {
        // HERE, above the early returns that fire on exactly the cases it exists
        // for: the bar at zero, and every key lifted.
        releaseVoiceCachePositions();   // idempotent; held notes keep their sample
        return;
    }

    // Only while a key is actually HELD. Not "a voice is active": a voice stays
    // active through its whole release tail, and its pressure is not cleared
    // until it goes silent - so letting go of everything would read as a slow
    // slide back to the first position, a move nobody asked for at the one
    // moment nobody is playing.
    //
    // Hands off ends the gesture, and everything it had outstanding with it: a
    // position swept past and parked behind a Csound compile must not arrive a
    // second later over an empty keyboard, and the next note must be pressed
    // into before a bar claims anything again.
    //
    // The ARPEGGIATOR counts as hands on the keyboard. It plays its chord as a
    // run of short internal notes, and between two of them no voice is held at
    // all - so asking the voices alone would read every gap in the pattern as
    // the player letting go, forget where the traveller was, and then take the
    // next step as a fresh gesture: one whole sound loaded per arpeggiator step,
    // which in the language oscillator is one Csound recompile per step.
    //
    // And a PEDAL is not a hand. A voice held by the damper, by sostenuto or as
    // the step sequencer's drone is active and not releasing, so counting those
    // would mean the gesture never ends: with every key lifted the bar stays
    // engaged and keeps travelling on whatever the mod wheel or the breath
    // controller is parked at - one landing per step, nobody at the keyboard,
    // and the drone latches that state until it is cleared.
    const bool anyHeld = voiceManager.getKeyHeldVoiceCount() > 0
                      || arpeggiator.hasHeldKeys();
    if (anyHeld != atAnyKeyHeld_)
    {
        atAnyKeyHeld_ = anyHeld;
        if (! anyHeld)
        {
            // The gesture is over: the bar must be pressed into again before it
            // claims anything, and nothing it had outstanding may still arrive.
            //
            // What does NOT go is where the traveller stood. Forgetting that
            // would make every repeated note re-ask for the position already
            // loaded, and the pressure does not have to fall between two notes
            // for that to fire: the mod wheel and the breath controller feed the
            // same reading and stay where they were parked, and under the
            // arpeggiator the finger holding the chord makes no voice at all. In
            // the language oscillator each of those re-asks is a recompile of
            // the orchestra already sounding, one per note, back to back.
            atCacheZone_ = -1; atCacheEngaged_ = false; atCacheBaseZone_ = -1;
            cancelParkedCachePosition();
        }
    }
    if (! anyHeld)
        return;
    // The bar reads its OWN axis: it is a target in the expression matrix like
    // the rest, so which of V/X/Y/Z moves it is the player's choice, not a
    // constant.
    //
    // Same reason as above for the reading itself: in an arpeggiator gap there
    // is no voice to read the pressure off, and taking 0 there would walk the
    // traveller back to the first position on every gap. That repair is Z's
    // alone - an arpeggiated note is internal, carries no MIDI channel and so
    // has no MPE X or Y at all, and there is no per-held-key velocity to read
    // either. A bar on one of those axes is simply not armed during a gap,
    // which is the truth rather than a hole.
    auto axisReading = [this] (int src)
    {
        float value = voiceManager.maxHeldExpression(src);
        if (src == ExprSource::Z)
            for (const auto& k : arpeggiator.getHeldKeys())
                value = juce::jmax(value, voiceManager.pressureForHeldNote(k.note));
        return value;
    };
    const int   cacheSrc      = bp.aftertouchTargetSrc[AftertouchTarget::Cache];
    const float cachePressure = axisReading(cacheSrc);

    // Changing which axis a bar rides is not the hand moving, and without this
    // it looks exactly like it: the reading jumps from wherever the old axis was
    // to wherever the new one is, in one block, under a finger that has not
    // stirred. An engaged bar would post a landing on the spot - and on the
    // cache bar in the LRO a landing is a Csound recompile. Same re-arm as the
    // cache's own oscillator change further down, and for the same reason: a
    // re-arm PERMITS the next landing, it does not fire one. Travel one step and
    // the bar is back.
    if (cacheSrc != atCacheSrc_)
    {
        // Per note as well as instrument-wide: every voice's reading on this
        // axis jumps in one block under fingers that have not stirred. Only this
        // bar's gesture goes, and where the voices POINT stays, because an axis
        // change is not an instruction to crossfade every held note somewhere
        // else.
        rearmVoiceBar(atVoiceCache_);
        atCacheSrc_       = cacheSrc;
        atCacheZone_      = -1;
        atCacheActedIdx_  = -1;
        atCacheEngaged_   = false;
        atCacheBaseZone_  = -1;
    }

    // REST IS NOT A DESTINATION - see where the bar engages, below.

    {
        // The bar is up - the zero case returned above.
        //
        // Whichever oscillator is sounding owns the cache this bar travels.
        //
        // Asked of the PARAMETER, not of bp: this runs early in processBlock,
        // before bp.engineMode is filled in, so reading it from there would have
        // handed back the struct's default on every single block - the bar would
        // have sized itself against the neural cache forever, and in the LRO,
        // where that cache is usually empty, it would never have moved at all.
        // The atomic is lock-free and costs the same.
        const bool lro = isLanguageOscillatorSounding();
        // The claim is one number and the two caches take turns owning it, so
        // the oscillator changing under a held note has to release it: index 7
        // of the LRO's cache says nothing about index 7 of the neural one, and
        // leaving it standing would make the first travel to that position in
        // the new cache do nothing at all.
        if (lro != atCacheLro_)
        {
            atCacheLro_ = lro;
            atCacheZone_ = -1;
            atCacheActedIdx_ = -1;
            // Engagement goes too. A re-arm PERMITS the next landing, it does
            // not fire one: nothing here was the hand moving. Leaving the bar
            // engaged would post under a motionless finger the moment something
            // else changed the cache - and something else did, or we would not
            // be re-arming. The player travels one step and the bar is back.
            atCacheEngaged_ = false;
            atCacheBaseZone_ = -1;
            // The MAILBOXES go too, which the cancel deliberately leaves alone
            // everywhere else. Elsewhere a posted position is a millisecond from
            // landing and taking it back would be a race; here it is simply
            // wrong - it was resolved against the cache being left, and an LRO
            // landing forces the engine back to Csound on its way in. The flip
            // cannot post in this same block: it has just cleared engagement, so
            // the most this block does below is take a bearing.
            //
            // Emptying them is not enough on its own: a drain can already have
            // taken the press out of the mailbox before this block runs, and no
            // store order reaches backwards into a load that has happened. So
            // the serial is what actually discards it - anything posted up to
            // now is cancelled HARD, and the drain refuses it wherever it has
            // got to.
            atCachePosReq_.store(0, std::memory_order_release);
            atLroCachePosReq_.store(0, std::memory_order_release);
            atCacheHardCancelSeq_.store(atPostSeq_, std::memory_order_release);
            cancelParkedCachePosition();
        }
        // The size and the generation are two atomics, written in the opposite
        // order to the one they are read in. Release/acquire rules out the pair
        // that would be dangerous - a new generation over the old depth - and
        // leaves the harmless one, a fresh depth still carrying the generation
        // before the bump. Harmless only because of this sandwich: read the
        // generation on both sides and sit the block out if it moved, so the
        // bar can never record that generation as SEEN while it was steering by
        // a depth that did not belong to it. That mistake would not correct
        // itself; sitting out costs one block, 1-10 ms.
        // Do not "fix" this by swapping the two stores in the publishers - that
        // turns the self-correcting case into the permanent one.
        const unsigned genBefore = lro ? getCsoundCacheGeneration()
                                       : getInferenceCacheGeneration();
        const int zones = lro ? getCsoundCacheTraversableZones()
                              : getInferenceCacheTraversableZones();
        const unsigned gen = lro ? getCsoundCacheGeneration()
                                 : getInferenceCacheGeneration();
        if (gen != genBefore)
            return;   // sit this block out rather than steer by a mismatched pair
        // A cache that has been touched at all is a different cache, and the
        // position this bar last asked for says nothing about the new one - so
        // the bar re-arms and a finger already somewhere in it can travel there
        // again. A COUNTER, not the size: the size is only ever sampled on
        // blocks where this bar is armed and a key is down, so every value it
        // passes through in between is invisible. A preset load empties the
        // cache and refills it to the same depth inside one message-thread call;
        // watching the size, the bar would see 4 before and 4 after and go on
        // believing the position under the finger is loaded. A counter cannot be
        // stepped over.
        if (! atCacheGenValid_ || gen != atCacheGenSeen_)
        {
            atCacheGenValid_ = true;
            atCacheGenSeen_  = gen;
            atCacheZone_     = -1;
            atCacheActedIdx_ = -1;
            atCacheEngaged_  = false;   // permits, does not fire - see below
            atCacheBaseZone_ = -1;
            // And per note, for the same reason: position 3 of the cache that
            // has just replaced this one says nothing about position 3 of the
            // one the fingers were travelling. Here the record of where voices
            // point DOES go with it.
            rearmVoiceBar(atVoiceCache_);
            forgetPositionIndices(0, kMaxCachePositions);
        }
        // ── PER NOTE ────────────────────────────────────────────────────────
        // MPE means per note, so on the neural oscillator every held key steers
        // its OWN position and the instrument-wide claim above steps aside.
        // Everything below it - one zone, one index, one mailbox, one
        // instrument-wide install - is what makes two fingers move one sample
        // together, and it stays for the cases that genuinely have only one
        // reading to give:
        //
        //   the LRO, where a position is an orchestra and one Csound instance
        //   compiles one of them (per note there is a different instrument, not
        //   a different wiring);
        //
        //   the arpeggiator, whose chord is held by fingers that make no voice
        //   at all between steps - there is nothing per-note to read, and the
        //   instrument-wide path already repairs that gap through
        //   pressureForHeldNote;
        //
        //   and the moments before the positions are prepared, right after a
        //   cache fills or a parameter changes what they would contain.
        // ...and NOT while the ARPEGGIATOR holds keys. Its chord is held by
        // fingers that make no voice at all between steps, so those keys have
        // no per-note reading to give - the repair for that is the
        // instrument-wide path's pressureForHeldNote, a few lines up. A
        // computer-keyboard key IS a key-held voice, though, so one finger down
        // beside a running arp flipped this true and took the arp's own bar
        // away for as long as it was held. The arp's ENABLE state is part of
        // the question: hasHeldKeys() alone is true whenever any key is down,
        // arp on or off - the same reason processBlock writes
        // `arpEnabled && arpeggiator.hasHeldKeys()` and never the second half
        // on its own.
        //
        // WHETHER it applies and whether it is READY are two questions, and they
        // must not be made one. Falling through to the instrument-wide branch
        // while a position is still being built lands a whole sample on every
        // voice at once, which is the very thing per note exists to stop.
        const bool perNoteApplies = ! lro
                                 && ! arpIsHoldingKeys()
                                 && zones > 0
                                 && voiceManager.getKeyHeldVoiceCount() > 0;
        if (perNoteApplies)
        {
            if (positionsReadyInRange(0, kMaxCachePositions))
                updateVoiceCachePositions(cacheAmt, cacheSrc, zones);
            else
                releaseVoiceCachePositions();   // nothing to travel yet - wait
            // The instrument-wide claim is not in charge, so it is held
            // re-armed rather than left standing: when the per-note path hands
            // back (the player switches to the LRO, or lets go and lets the
            // arpeggiator run) the bar takes a bearing first. A re-arm PERMITS
            // the next landing, it does not fire one - the same rule as every
            // other re-arm in this function.
            atCacheZone_ = -1; atCacheActedIdx_ = -1;
            atCacheEngaged_ = false; atCacheBaseZone_ = -1;
            return;
        }
        releaseVoiceCachePositions();

        const int zone = traversalZone(cachePressure, cacheAmt, zones, atCacheZone_);
        if (zone >= 0)
        {
            atCacheZone_ = zone;
            // THE HAND HAS TO MOVE. Where a bar stands when it is re-armed is
            // its starting point, not a destination it was steered to, and until
            // the hand carries it off that step it claims nothing.
            //
            // Without this the first note of the session crossfades away the
            // sound the preset opened with - a key taken and not pressed into
            // sits at the first step, and in the language oscillator claiming it
            // is a recompile over a second long. And a re-arm would FIRE a
            // landing rather than permit one: the cache changing under a
            // motionless finger would install the position that finger happens
            // to rest on, for a movement nobody made.
            //
            // A threshold on the pressure cannot do this. One step is 1/N of the
            // bar's travel, so a level that reads as "pressed in" on a two-deep
            // cache is a quarter of the way through a sixteen-deep one, and a
            // keyboard whose aftertouch idles a few counts above zero engages on
            // contact. The step boundary is the only measure that scales with
            // both the bar's depth and the cache's - and it is the one the zone
            // decision above already computes, hysteresis included.
            //
            // Once engaged the bar follows the finger for the rest of the
            // phrase, rest included: by then rest is somewhere it was steered
            // back to.
            if (! atCacheEngaged_)
            {
                if (atCacheBaseZone_ < 0)          atCacheBaseZone_ = zone;
                else if (zone != atCacheBaseZone_) atCacheEngaged_ = true;
            }
            if (atCacheEngaged_)
            {
                // The sign of the bar is the direction of travel through the
                // cache: right for the order the samples were generated in, left
                // for the way back. That is the one thing this feature adds to
                // the stepping the Re-Prompt path already does.
                const int idx = cacheAmt > 0.0f ? zone : (zones - 1 - zone);
                // Asked for once per position the HAND reaches. Not "once per
                // position that is not currently loaded": both bars hang off the
                // same pressure, and every landing is a load, so a bar that
                // chases what is loaded is re-armed by the other bar's landing
                // under a finger that never moved - and each re-post lands again.
                if (idx != atCacheActedIdx_)
                {
                    atCacheActedIdx_ = idx;
                    // Into the mailbox of the cache this index was RESOLVED
                    // against. One shared mailbox would leave the message thread
                    // to guess, and it would guess with whatever the mode is by
                    // the time it drains - which a snapshot recall in the same
                    // drain pass can already have moved. An index means nothing
                    // without its cache.
                    if (lro)
                        atLroCachePosReq_.store(makeTraversalReq(++atPostSeq_, idx),
                                                std::memory_order_release);
                    else
                        atCachePosReq_.store(makeTraversalReq(++atPostSeq_, idx),
                                             std::memory_order_release);
                    paramHandoff_.requestAsyncUpdate();
                }
            }
        }
    }

}

void T5ynthProcessor::publishVoicePositions()
{
    // Audio thread, once per block, right after updateAftertouchTraversal has
    // finished changing atVoicePosIdx_ for every voice this block - see the
    // call site in processBlock. Cheap by design: MAX_VOICES iterations of a
    // handful of loads and, only on an actual change, one atomic store - no
    // allocation, no lock, no juce::String - so running it every block,
    // whether or not the cache positions display is even visible, is not
    // worth gating.
    for (int i = 0; i < VoiceManager::MAX_VOICES; ++i)
    {
        const size_t vi = static_cast<size_t>(i);

        // Latch update first - see voicePosLatched_'s own comment for why
        // atVoicePosIdx_ cannot be read directly below. A changed triggerEpoch
        // is a genuine (re)trigger, never a release, so that and only that
        // clears the latch; a really-engaged position refreshes it; anything
        // else (atVoicePosIdx_ reset by a release, a pedal/sostenuto hold, a
        // hand-off) leaves it exactly where the still-sounding voice is. Two
        // separate ifs, not if/else-if: on the rare block where a retrigger
        // and a same-block re-engagement both land, the retrigger clearing
        // first and the engaged check running second means the fresh
        // position wins rather than waiting one extra (inaudible, ~1 block)
        // tick to be picked up.
        const juce::uint64 epoch = voiceManager.getVoice(i).triggerEpoch;
        const bool struck = epoch != voicePosLastEpoch_[vi];
        if (struck)
        {
            voicePosLastEpoch_[vi] = epoch;
            voicePosLatched_[vi]   = -1;
        }
        if (atVoicePosIdx_[vi] >= 0)
        {
            voicePosLatched_[vi] = atVoicePosIdx_[vi];
        }

        // isActive() stays true through a voice's whole release tail - it is
        // only cleared once the envelope holding the level AND every envelope
        // still modulating something outside the voice have both finished
        // (SynthVoice::renderBlock) - the same query hasActiveVoices() and
        // getActiveVoiceCount() use elsewhere to mean "this voice is
        // producing sound". A releasing note therefore goes on showing which
        // take it is playing (the latch above) rather than blanking, or
        // falling back to "master", the instant the key lifts.
        const juce::uint32 cur = voiceManager.getVoice(i).isActive()
            ? (voicePosLatched_[vi] < 0 ? 0u : static_cast<juce::uint32>(voicePosLatched_[vi]) + 1u)
            : 0xFFu;
        const juce::uint32 previousCur = voicePosPublished_[vi] & 0xFFu;
        if (cur != previousCur)
        {
            // A strike starts the new sound, it does not fade over from the note
            // this voice held before: nothing to draw an arrow from.
            const juce::uint32 word = cur | ((struck ? 0xFFu : previousCur) << 8);
            voicePosPublished_[vi] = word;
            voicePosPublish_[vi].store(word, std::memory_order_release);
        }
    }
}

// ── The LRO's cache ─────────────────────────────────────────────────────────
void T5ynthProcessor::setCsoundCacheCapacity(int capacity)
{
    // The same five depths the neural row offers, and the same sanitizer.
    const int sanitized = sanitizeCacheCapacity(capacity);

    if (sanitized == csoundCacheCapacity)
        return;

    csoundCacheCapacity = sanitized;
    clearCsoundCache();
}

void T5ynthProcessor::clearCsoundCache()
{
    // Anything still on its way: a position posted into a cache that is being
    // emptied must not install into whatever fills it next.
    atLroCachePosReq_.store(0, std::memory_order_release);
    pendingLroCachePos_ = -1;
    csoundCacheEntries.clear();
    csoundCachePlaybackIndex = 0;
    csoundCacheIsOfflineTake = false;
    publishCsoundCacheTraversableZones();
}

void T5ynthProcessor::publishCsoundCacheTraversableZones()
{
    csoundCacheTraversableZones_.store(
        isCsoundCacheFull() ? static_cast<int>(csoundCacheEntries.size()) : 0,
        std::memory_order_release);
    csoundCacheGeneration_.fetch_add(1, std::memory_order_acq_rel);
}

bool T5ynthProcessor::addCsoundCacheEntry(const CsoundCacheEntry& entry)
{
    if (csoundCacheCapacity <= 0
        || static_cast<int>(csoundCacheEntries.size()) >= csoundCacheCapacity
        || entry.orchestra.isEmpty())
        return false;

    csoundCacheEntries.push_back(entry);
    if (isCsoundCacheFull())
        csoundCachePlaybackIndex = 0;
    publishCsoundCacheTraversableZones();
    return true;
}

bool T5ynthProcessor::playCsoundCacheEntry(int index)
{
    if (!isCsoundCacheFull())
        return false;

    const int count = static_cast<int>(csoundCacheEntries.size());
    index = juce::jlimit(0, count - 1, index);
    const auto& e = csoundCacheEntries[static_cast<size_t>(index)];
    csoundCachePlaybackIndex = (index + 1) % count;

    // What an authoring pass installs on the processor, in its order. Nothing is
    // left out: a slot that installed less than the pass did would sound like the
    // authored instrument with somebody else's knobs on it.
    //
    // The engine mode FIRST. A replay is a recall, and MainPanel's SNAP recall
    // forces it for the same reason: an LRO cache can be full while the engine
    // still sounds the neural oscillator (a preset carries the cache whatever
    // mode it was saved in, and the oscillator toggle deliberately leaves the
    // engine alone until something has been authored). Without it the whole
    // instrument installs and NOTHING IS HEARD - and since the replay gate then
    // fires on every further GENERATE, the LRO could never author its way out.
    //
    // ...but only while the LRO is still the paradigm in front, which is the
    // authoring pass's own guard (`if (! easyMode_)`) and the SNAP recall's
    // (activateSnapshot returns into its neural branch first). An authoring pass
    // runs for minutes and its tail can land long after the player has moved on
    // to T5osc; forcing there would yank the engine into Csound under a neural
    // panel AND let setAuthorSettings below write the author's filter, envelopes
    // and FX over the patch the player is holding.
    if (isSurfaceParadigmLanguage())
        forceCsoundEngineMode();
    requestCsoundOrchestra(e.orchestra);
    setCsoundPrompt(e.prompt);
    setCsoundReading(e.reading);
    setCsoundParamsText(e.paramsText);
    setCsoundControls(LroControls::fromVar(e.controls), /*applyValues=*/true);
    setAuthorSettings(e.settings);
    return true;
}

bool T5ynthProcessor::playNextCsoundCacheEntry()
{
    if (!isCsoundCacheFull())
        return false;
    return playCsoundCacheEntry(csoundCachePlaybackIndex);
}

// ── Whichever cache is in force ─────────────────────────────────────────────
bool T5ynthProcessor::isLanguageOscillatorSounding() const
{
    // Csound and nothing else. EngineMode::Lco is the retired wavetable-bake
    // paradigm, not a Csound path (BlockParams.h) - a cached orchestra does not
    // sound there, so counting it as "the language oscillator" would let the
    // aftertouch bar install orchestras into an engine playing a wavetable.
    return static_cast<int>(paramCache.engineMode->load()) == EngineMode::Csound;
}

void T5ynthProcessor::setSurfaceParadigmIsLanguage(bool isLanguage)
{
    surfaceParadigmIsLanguage_.store(isLanguage, std::memory_order_release);
}

int  T5ynthProcessor::getActiveCacheCapacity() const
{ return isSurfaceParadigmLanguage() ? getCsoundCacheCapacity() : getInferenceCacheCapacity(); }

void T5ynthProcessor::setActiveCacheCapacity(int capacity)
{
    if (isSurfaceParadigmLanguage()) setCsoundCacheCapacity(capacity);
    else                             setInferenceCacheCapacity(capacity);
}

void T5ynthProcessor::selectActiveCacheCapacity(int capacity)
{
    // The ceiling is the neural side's alone; maxActiveCacheCapacityForDuration
    // returns the full depth in the LRO, so this one call covers both.
    const int ceiling = maxActiveCacheCapacityForDuration();

    // A positive request is never clamped down to OFF. Above 96 s the ceiling is
    // 0, and clamping there turned every press on a dimmed depth cell into
    // "switch the cache off" - which CLEARS it. A player holding a finished
    // 16-deep take recorded at 10 s, who then moves the Duration, loses the take
    // to a press that asked for a smaller depth. Nothing is available at that
    // Duration, so the press does nothing; only an explicit 0 switches off.
    if (capacity > 0 && ceiling <= 0)
        return;

    setActiveCacheCapacity(juce::jmin(capacity, ceiling));
}

int  T5ynthProcessor::getActiveCacheFillCount() const
{ return isSurfaceParadigmLanguage() ? getCsoundCacheFillCount() : getInferenceCacheFillCount(); }

bool T5ynthProcessor::isActiveCacheFull() const
{ return isSurfaceParadigmLanguage() ? isCsoundCacheFull() : isInferenceCacheFull(); }


int T5ynthProcessor::maxActiveCacheCapacityForDuration() const
{
    // 16, always, in the LRO: the budget the ceiling enforces is slot-SECONDS of
    // audio, and an LRO slot carries none.
    return isSurfaceParadigmLanguage() ? 16 : maxInferenceCacheCapacityForDuration();
}

void T5ynthProcessor::reextractWavetable(bool deferredRequest)
{
    // Read once, for both uses: whether a waiting request may run now, and which
    // extraction below. Read twice, an engine switch landing in between (host
    // automation, a MIDI-learned CC) would let a request pass the first read and
    // then install contiguous chunks, and nothing would be left to re-slice on the
    // switch back to Wavetable.
    const bool wtMode = isWavetableMode();
    if (deferredRequest && ! wtMode)
        return;   // the request waits for the switch back (handleAsyncUpdate)

    // In a wavetable mode this settles a re-slice still waiting from a WT Frames
    // change: it extracts with the frame count in force (see parameterChanged,
    // wtReextractWanted_). Outside one (only a direct call gets here, with an
    // engine switch landing after its caller's check) it installs contiguous
    // chunks, and the request stays for the switch back.
    if (wtMode)
        wtReextractWanted_.exchange(false, std::memory_order_acq_rel);

    constexpr int frameCounts[] = {32, 64, 128, 256};
    const int fcIdx = juce::jlimit(0, 3, static_cast<int>(paramCache.wtFrames->load()));
    // A waiting request for the count the table already has: a load settled it.
    if (deferredRequest && fcIdx == wtSlicedAtFramesIdx_)
        return;

    // A DCO/LCO table owns the oscillator with bit-exact frames (setExactFrames).
    // Frame-count buttons and bracket drags must NOT re-slice the last neural
    // snapshot over it — that would revert the authored table to neural material.
    // The 256-frame standard stays pinned for a baked table (SynthPanel also greys
    // the frame-count buttons while the DCO lock is active).
    if (dcoTableActive_.load(std::memory_order_relaxed))
        return;

    // The extraction and its mip-level FFT run OFF getCallbackLock(), as in
    // loadGeneratedAudio / reloadProcessedAudio: holding the lock across them
    // stopped processBlock for the whole computation, which on Standalone/VST3/
    // AU is a dropout: measured in the built standalone as 19-35 ms of digital
    // silence per re-slice (frame-count change, end of a bracket drag). Only
    // the region is read under the lock (the sampler's points are shared with
    // the audio thread) and only the publish happens under it.
    // waveformSnapshot and generatedSampleRate are written on the message
    // thread alone, which is this one, so reading them here is race-free.
    const int snapshotSamples = waveformSnapshot.getNumSamples();
    if (snapshotSamples <= 0)
        return;

    float start = 0.0f, end = 1.0f;
    {
        const juce::ScopedLock sl (getCallbackLock());
        const auto wtMapping = makeWtTraversalMapping(snapshotSamples);
        start = wtMode ? wtMapping.extractStart : masterSampler.getLoopStart();
        end   = wtMode ? wtMapping.extractEnd   : masterSampler.getLoopEnd();
    }

    const int maxFrames = frameCounts[fcIdx];

    auto preparedMipData = wtMode
        ? masterOsc.prepareFramesFromBuffer(waveformSnapshot, generatedSampleRate, start, end, maxFrames)
        : masterOsc.prepareContiguousFrames(waveformSnapshot, generatedSampleRate, start, end);
    const int slicedAtIdx = preparedMipData == nullptr ? wtSlicedAtFramesIdx_
                          : wtMode ? fcIdx : -1;

    {
        const juce::ScopedLock sl (getCallbackLock());
        masterOsc.applyPreparedMipData(std::move(preparedMipData));
        wtSlicedAtFramesIdx_ = slicedAtIdx;

        dcoTableActive_.store(false, std::memory_order_relaxed);  // re-extracted from the snapshot above
        clearLcoBakeSnapshot();
        // Same neural-reclaims-masterOsc transition as reloadProcessedAudio /
        // loadGeneratedAudio: fresh content on A.
        syncWavetableTraversal(generatedSampleRate, snapshotSamples);
        masterOsc.setMorphTimeMs(paramCache.driftCrossfade->load());
        voiceManager.distributeWavetableFrames(masterOsc);
    }

    // Re-slicing changed the neural table → refresh the engine-window 2.5D fan.
    // The strip build allocates, so it stays OUTSIDE the callback lock (mirrors
    // the DCO publish in loadDcoWavetable). No-op in sampler mode / with no frames.
    if (wtMode)
        publishWtDisplayFromOscFrames();
}

void T5ynthProcessor::publishWtDisplayFromOscFrames()
{
    // Snapshot the current level-0 frames (numFrames * FRAME_SIZE, frame-major)
    // and hand them to the engine-window fan exactly like the DCO baked strip.
    // snapshotLevel0Frames reads the atomically-published bank (safe off the lock)
    // and returns false for an inharmonic additive bank (no frames) — a no-op.
    std::vector<float> flat;
    int frameSize = 0, numFrames = 0;
    if (! masterOsc.snapshotLevel0Frames(flat, frameSize, numFrames)
        || frameSize <= 0 || numFrames <= 0)
        return;

    wtDisplaySnapshot.setSize(1, numFrames * frameSize, false, false, true);
    std::copy(flat.begin(), flat.end(), wtDisplaySnapshot.getWritePointer(0));
    newWtDisplayReady.store(true, std::memory_order_release);
}

juce::AudioProcessorEditor* T5ynthProcessor::createEditor()
{
    return new T5ynthEditor(*this);
}

void T5ynthProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    // Mid-replay, the live APVTS holds the TAPE's patch, not the user's — a host
    // saving its project (or an auto-save) would silently persist the tape over
    // unsaved work. Hand back the patch we stashed at startReplay() instead.
    // startReplay() fills preReplayPatch_ through writeState, past this branch.
    // Under preReplayPatchMutex_ (#34): a host may call this off the message
    // thread, where the copy would race startReplay writing the stash and
    // stopReplay clearing it; and for the whole transport, Play's and Stop's
    // restores included, not just while isReplayActive(). Held across the live
    // writeState too, so a transport cannot start its restore in between.
    // What the audio thread set and nobody has announced yet goes out first, and
    // before the lock: the announcement calls the host, which must not find it held.
    announcePendingParamChanges();
    const std::lock_guard<std::mutex> stashLock(preReplayPatchMutex_);
    if (replayTransportActive_.load(std::memory_order_acquire) && preReplayPatch_.getSize() > 0)
    {
        destData = preReplayPatch_;
        return;
    }

    writeState(destData, stateCarriesLro());
}

// The phrase motif as JSON (state XML attribute, preset phraseSeq.motif);
// defined with the choice-key helpers below.
static juce::var phraseMotifToVar(const PhraseModel::Motif& m);
static PhraseModel::Motif phraseMotifFromVar(const juce::var& v);
static int phrasePartFromKey(const juce::String& key);

void T5ynthProcessor::writeState(juce::MemoryBlock& destData, bool withLro)
{
    // Reads APVTS's values: the caller has announced what was pending
    // (announcePendingParamChanges), outside any lock it holds here.
    auto state = parameters.copyState();
    std::unique_ptr<juce::XmlElement> xml(state.createXml());
    xml->setAttribute("midiOutputDeviceId", midiOutputDeviceId_);
    xml->setAttribute("midiClockEnabled", midiClockEnabled_.load());
    xml->setAttribute("modalityEpoch", currentModalityEpoch_);
    xml->setAttribute("calibEpoch", Calibration::kEpoch);
    // The phrase parts' motifs, the part the panel shows and the one the arp
    // has are not parameters (docs/PHRASE_SEQ_CONCEPT.md §5).
    {
        auto* motifs = new juce::DynamicObject();
        const juce::var motifsVar(motifs);
        for (int i = 0; i < PhrPart::kCount; ++i)
            if (isPhrasePartUsed(i))
                motifs->setProperty(PhrPart::kEntries[i].key,
                                    phraseMotifToVar(phraseParts.part(i).getStoredMotif()));
        xml->setAttribute("phraseMotifs", juce::JSON::toString(motifsVar, true));
        xml->setAttribute("phraseShownPart", PhrPart::kEntries[getPhraseShownPart()].key);
        // The tree keeps the attributes of the state it was loaded from.
        xml->removeAttribute("phraseMotif");
        xml->removeAttribute("phraseArpPart");
        if (const int arp = phraseParts.getArpPart(); arp >= 0)
            xml->setAttribute("phraseArpPart", PhrPart::kEntries[arp].key);
    }
    // Csound orchestra (mirrors exportJsonPreset's engine block): PID::engineMode
    // is an APVTS param, so a session saved in Csound mode would otherwise reload
    // with the wrong (built-in, or a reused live instance's previous-project)
    // orchestra text. Read pending, not the active engine's, for the same reason
    // exportJsonPreset does (see its fuller comment on the csound_orchestra
    // property) -- absence (non-Csound save) keeps the old-session XML shape.
    if (withLro)
    {
        juce::String pendingOrchestraText;
        {
            std::lock_guard<std::mutex> lock(csoundRequestMutex_);
            pendingOrchestraText = csoundPendingOrchestraText_;
        }
        xml->setAttribute("csoundOrchestra", pendingOrchestraText);
        xml->setAttribute("csoundPrompt", csoundPrompt_);
        xml->setAttribute("csoundReading", csoundReading_);
        xml->setAttribute("csoundParamsText", csoundParamsText_);
        // The knob NAMES. Their VALUES are already saved — they are twelve
        // ordinary parameters — but without the names the panel would come back
        // with twelve unlabelled sliders on a sound whose author had said
        // exactly what each of them does.
        xml->setAttribute("csoundControls", juce::JSON::toString(csoundControls_.toVar(), true));
    }
    copyXmlToBinary(*xml, destData);
}

bool T5ynthProcessor::stateCarriesLro() const
{
    return static_cast<int>(paramCache.engineMode->load()) == static_cast<int>(EngineMode::Csound);
}

void T5ynthProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    // A loaded state defines its own engine mode; a stale pre-bake stash must
    // not "restore" over it when the state's audio loads below. Same for the
    // language mode a toggle left BEFORE this state arrived: restoring it would
    // send the mode toggle back to a paradigm this state knows nothing about
    // (e.g. legacy Lco over a state that came back in Csound).
    dcoPrevEngineMode_ = -1;
    lcoEngineMode_ = -1;

    std::unique_ptr<juce::XmlElement> xml(getXmlFromBinary(data, sizeInBytes));
    const bool takesState = xml != nullptr && xml->hasTagName(parameters.state.getType());

    // A host load while a session log replays (#34). Taken as it stood, it ran
    // under the tape and Stop then put preReplayPatch_ back over it: the host's
    // project or preset was lost. It supersedes the tape instead: the tape stops
    // acting, nothing beneath it is given back over the host's state, and the
    // message thread finishes the stop. Only a state this call takes; the
    // transport's own restores are told apart by thread (inReplayTransportRestore).
    if (takesState && ! inReplayTransportRestore()
        && replayTransportActive_.load(std::memory_order_acquire))
        supersedeReplayForHostLoad();
    // The editor's load check (getStateRestoreSerial) counts only a state that
    // is taken on, and counts it at the start and again at the end: a host can
    // call this off the message thread, and a render or an LRO pass the editor
    // asks for meanwhile is built from a half-restored state. Not a replay's own
    // start and stop restores (inReplayTransportRestore): the editor reads the
    // replay epoch for those, and Stop's restore puts back the patch a render
    // asked before Play was built from.
    const bool countsAsLoad = takesState && ! inReplayTransportRestore();
    if (countsAsLoad)
        stateRestoreSerial_.fetch_add(1, std::memory_order_acq_rel);
    // A host restore settles the session's first patch, so no editor opened
    // later applies Init over it (#29). Not in the Standalone, whose wrapper
    // restores its own last state here at startup and whose first editor then
    // loads the session buffer over it, as it always has.
    if (countsAsLoad && wrapperType != wrapperType_Standalone)
        initialPatchSettled_.store(true, std::memory_order_release);
    if (takesState)
    {
        auto loadedTree = juce::ValueTree::fromXml(*xml);

        // BPM-sync clock params (v1.7.0-beta.1), patched into the tree so a
        // session saved before they existed restores at their defaults rather
        // than at whatever the host last touched.
        //
        // MEASURED against this build's JUCE (8.0.6), 2026-07-29, because the
        // comment that stood here said the opposite and was believed for two
        // years: `APVTS::replaceState` does NOT leave a parameter that has no
        // node in the tree untouched. `updateParameterConnectionsToChildTrees`
        // appends a node carrying only the id, and `setNewState` then reads
        // `value` off it with `getDenormalisedDefaultValue()` as the fallback —
        // so an absent parameter is RESET to its layout default. (That is the
        // opposite of the .t5p reader in importJsonPreset, which writes only
        // the fields the file carries and therefore really does let an absent
        // one inherit. The two loaders do not behave alike; do not reason from
        // one to the other.)
        //
        // What that leaves this block doing: the same values JUCE would apply
        // anyway, one step earlier, so the swap is atomic and no parameter
        // takes a visible detour through a pre-reset. Kept for that, and
        // because an explicit table is what the next migration will edit.
        struct ClockDefault { const char* pid; float defaultValue; };
        const ClockDefault clockDefaults[] = {
            { PID::lfo1ClockMode,      ClockMode::Off          },
            { PID::lfo1ClockDivision,  ClockDivision::D1_4     },
            { PID::lfo2ClockMode,      ClockMode::Off          },
            { PID::lfo2ClockDivision,  ClockDivision::D1_4     },
            { PID::lfo3ClockMode,      ClockMode::Off          },
            { PID::lfo3ClockDivision,  ClockDivision::D1_4     },
            { PID::drift1ClockMode,    ClockMode::Off          },
            { PID::drift1ClockDivision,DriftDivision::D2_1     },
            { PID::drift2ClockMode,    ClockMode::Off          },
            { PID::drift2ClockDivision,DriftDivision::D2_1     },
            { PID::drift3ClockMode,    ClockMode::Off          },
            { PID::drift3ClockDivision,DriftDivision::D2_1     },
            { PID::delayClockMode,     ClockMode::Off          },
            { PID::delayClockDivision, ClockDivision::D1_4     },
        };
        auto hasParam = [&](const juce::String& pid) {
            for (int i = 0; i < loadedTree.getNumChildren(); ++i)
                if (loadedTree.getChild(i).getProperty("id").toString() == pid)
                    return true;
            return false;
        };
        for (const auto& cd : clockDefaults)
        {
            if (hasParam(cd.pid)) continue;
            juce::ValueTree node("PARAM");
            node.setProperty("id", cd.pid, nullptr);
            node.setProperty("value", cd.defaultValue, nullptr);
            loadedTree.appendChild(node, nullptr);
        }

        // Same reasoning for ENV 4/5 and their aftertouch sustains (2026-07-29):
        // a session saved before they existed carries no node for them, so
        // without this they inherit whatever the last patch left. Defaults come
        // from the layout, not from a second copy of the numbers.
        auto patchToLayoutDefault = [&](const char* pid) {
            if (hasParam(pid)) return;
            auto* prm = parameters.getParameter(pid);
            if (prm == nullptr) return;
            juce::ValueTree node("PARAM");
            node.setProperty("id", pid, nullptr);
            node.setProperty("value", prm->convertFrom0to1(prm->getDefaultValue()), nullptr);
            loadedTree.appendChild(node, nullptr);
        };
        for (int e = 2; e < kNumModEnvs; ++e)          // mod3/mod4 = ENV 4/5
            for (const char* id : PID::modEnv[e].all())
                patchToLayoutDefault(id);
        // lcoSetsParams is here for completeness, not for effect: per the
        // measurement above, replaceState resets it to `false` whether this
        // line runs or not. A DAW project that predates the switch therefore
        // restores with KNOBS off, and there is no way to carry a permission
        // across a session restore short of writing it back AFTER replaceState.
        // Off is the right answer for a freshly instantiated plugin anyway —
        // nobody has granted anything in it yet. This is NOT the case that
        // broke: that one is the .t5p reader, where an absent field really did
        // fall through to a default and really did revoke (see importJsonPreset).
        patchToLayoutDefault(PID::lcoSetsParams);
        patchToLayoutDefault(PID::aftertouchAmtEnv4Sustain);
        patchToLayoutDefault(PID::aftertouchAmtEnv5Sustain);

        // Expression sources (2026-08-23). The layout default is NOT the right
        // answer here, and this is the one place in this block where that is
        // true. defaultFor leaves thirteen rows on None, so a session written
        // before sources existed would come back with its aftertouch amounts
        // intact and nothing driving them - the bars still orange, the pressure
        // dead - and with Cutoff and Scan quietly moved onto CC 74.
        //
        // The test is the GROUP, not the id: a session that carries even one of
        // these keys was written by a build that had them, and every value in it
        // is deliberate, including a None. A session that carries none of them
        // predates the whole idea, and every amount in it was written to mean
        // pressure. Same rule as importJsonPreset, which asks the same question
        // of the file's exprSource block.
        {
            bool sessionKnowsSources = false;
            for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
                sessionKnowsSources = sessionKnowsSources || hasParam(kExprSrcPid[t]);
            // Whether that session had a RAISED pitch amount. Same question the
            // .t5p reader asks, for the same reason: on the Pitch row the two
            // things a pre-sources session did cannot both survive, and the
            // amount says which one the player actually dialled in.
            //
            // BOTH shapes, because "no source block" spans two eras. Per-target
            // amounts arrived 20.06.2026 and sources 23.08.2026, so every
            // session written by a build in between - which is every release
            // from v2.5.0-beta.0 to v3.1.0-beta.0 - carries
            // aftertouch_amt_pitch and no expr_src_*: the first clause is the
            // one that answers for the whole real population. The second is for
            // what came before it, the single-select aftertouch_target plus one
            // global aftertouch_amount, which is folded onto the selected
            // target's param ~90 lines BELOW this - so asking only for the
            // per-target node would find nothing there and hand a deliberate
            // pressure-to-pitch depth to X.
            //
            // The second clause defers to the per-target node exactly as that
            // fold does. A dev build from the 44 minutes when both parameter
            // sets were registered writes both, and the fold then declines
            // (! hasParam) and leaves the per-target amount standing - so the
            // legacy pair is what the session no longer means, and reading it
            // would answer "raised" for a depth that is about to be zero.
            auto valueOf = [&] (const juce::String& pid, float fallback) -> float {
                for (int i = 0; i < loadedTree.getNumChildren(); ++i)
                    if (loadedTree.getChild(i).getProperty("id").toString() == pid)
                        return static_cast<float>(loadedTree.getChild(i).getProperty("value"));
                return fallback;
            };
            const bool sessionPitchAmtRaised =
                hasParam(PID::aftertouchAmtPitch)
                    ? std::abs(valueOf(PID::aftertouchAmtPitch, 0.0f)) >= kAftertouchAmtEpsilon
                    : (juce::roundToInt(valueOf("aftertouch_target", 0.0f))
                           == AftertouchTarget::Pitch
                       && std::abs(valueOf("aftertouch_amount", 0.0f)) >= kAftertouchAmtEpsilon);

            for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
            {
                if (sessionKnowsSources)
                {
                    patchToLayoutDefault(kExprSrcPid[t]);
                    continue;
                }
                juce::ValueTree node("PARAM");
                node.setProperty("id", kExprSrcPid[t], nullptr);
                // ...except PITCH at rest, which gets X. A session this old
                // predates sources, and the per-note bend played whatever any
                // row said; kLegacy there would take the bend away from every
                // MPE session ever saved. With the amount RAISED the player
                // dialled a pressure-to-pitch depth, and that is the half worth
                // keeping instead. See Calibration epoch 10.
                const bool pitchToX = (t == AftertouchTarget::Pitch)
                                   && ! sessionPitchAmtRaised;
                node.setProperty("value", (float) (pitchToX ? ExprSource::X
                                                            : ExprSource::kLegacy), nullptr);
                loadedTree.appendChild(node, nullptr);
            }
        }

        // Per-stage velocity sensitivity (continuous signed, A/D/R TIME only)
        // replaced the old global velSens + discrete A/D/R vel modes. Convert a
        // pre-redesign session's params straight into the loaded tree so the
        // velocity response survives the reload (same mapping as the .t5p preset
        // migration):  A/D/R velSens = sign(oldMode) * oldVelSens. The old
        // velocity→peak (loudness) is intentionally dropped — peak is Amt's job.
        // Legacy IDs are gone from PID:: by design — match them as raw strings.
        {
            auto paramVal = [&](const juce::String& pid, float fallback) -> float {
                for (int i = 0; i < loadedTree.getNumChildren(); ++i)
                    if (loadedTree.getChild(i).getProperty("id").toString() == pid)
                        return static_cast<float>(loadedTree.getChild(i).getProperty("value"));
                return fallback;
            };
            auto appendParam = [&](const char* pid, float value) {
                juce::ValueTree node("PARAM");
                node.setProperty("id", pid, nullptr);
                node.setProperty("value", value, nullptr);
                loadedTree.appendChild(node, nullptr);
            };
            auto modeSign = [](float idx) -> float {
                const int m = juce::roundToInt(idx);
                return m == EnvVelTimeMode::Positive ?  1.0f
                     : m == EnvVelTimeMode::Negative ? -1.0f : 0.0f;
            };
            struct VsMig {
                const char* oldVelSens;
                const char* oldAtkMode; const char* oldDecMode; const char* oldRelMode;
                const char* newAtk; const char* newDec; const char* newRel;
            };
            const VsMig vsMig[] = {
                { "amp_vel_sens",  "amp_attack_vel_mode",  "amp_decay_vel_mode",  "amp_release_vel_mode",
                  PID::ampAttackVelSens,  PID::ampDecayVelSens,  PID::ampReleaseVelSens },
                { "mod1_vel_sens", "mod1_attack_vel_mode", "mod1_decay_vel_mode", "mod1_release_vel_mode",
                  PID::mod1AttackVelSens, PID::mod1DecayVelSens, PID::mod1ReleaseVelSens },
                { "mod2_vel_sens", "mod2_attack_vel_mode", "mod2_decay_vel_mode", "mod2_release_vel_mode",
                  PID::mod2AttackVelSens, PID::mod2DecayVelSens, PID::mod2ReleaseVelSens },
            };
            for (const auto& m : vsMig)
            {
                // Only when genuinely pre-redesign: old global velSens present AND
                // the new per-stage params absent (don't clobber a new session).
                // (The old global velSens→loudness is intentionally dropped now —
                // peak is Amt's job; velocity only maps to the A/D/R times.)
                // newAtk is a valid "already-redesigned" discriminator because the
                // per-stage A/D/(S)/R velSens params have always been written as a
                // set since they were introduced together (f6e69410) — there is no
                // attack-less-but-sustain-bearing format to misclassify.
                if (!hasParam(m.oldVelSens) || hasParam(m.newAtk))
                    continue;
                const float vs = paramVal(m.oldVelSens, 1.0f);
                appendParam(m.newAtk, modeSign(paramVal(m.oldAtkMode, 0.0f)) * vs);
                appendParam(m.newDec, modeSign(paramVal(m.oldDecMode, 0.0f)) * vs);
                appendParam(m.newRel, modeSign(paramVal(m.oldRelMode, 0.0f)) * vs);
            }

            // Aftertouch: the single-select Choice (aftertouch_target) + global
            // aftertouch_amount were replaced by one bipolar amount per target.
            // Fold a pre-redesign session's routing onto the selected target's
            // per-target param. Legacy IDs are gone from PID:: — raw strings.
            if (hasParam("aftertouch_target"))
            {
                const int t = juce::roundToInt(paramVal("aftertouch_target", 0.0f));
                if (t >= AftertouchTarget::LFO1Depth && t <= AftertouchTarget::NoiseLevel
                    && ! hasParam(kAftertouchAmtPid[t]))
                    appendParam(kAftertouchAmtPid[t], paramVal("aftertouch_amount", 0.0f));
            }

            // The Step<->Gen bool gen_seq_running became the engine choice
            // seq_engine {Step, Phrase, Gen}: on -> Gen, off -> Step.
            if (hasParam("gen_seq_running") && ! hasParam(PID::seqEngine))
                appendParam(PID::seqEngine,
                            static_cast<float>(paramVal("gen_seq_running", 0.0f) > 0.5f
                                                   ? SeqEngine::Gen : SeqEngine::Step));
        }

        // One Phrase part played at a time until v3.2.0-beta.0, chosen by
        // phr_part, with one set of values. That part is on with them now and
        // the others are off. The old nodes go: the tree keeps nodes without a
        // parameter, and would save them beside the new ones.
        int oldPhrasePart = -1;
        {
            const auto find = [&](const char* id) { return loadedTree.getChildWithProperty("id", juce::String(id)); };
            const auto old = find(PhrOldId::part);
            if (old.isValid() && ! hasParam(PID::phrParts[0].on))
            {
                oldPhrasePart = juce::jlimit(0, PhrPart::kCount - 1,
                                             juce::roundToInt(static_cast<float>(old.getProperty("value"))));
                auto append = [&](const char* id, const juce::var& value)
                {
                    juce::ValueTree node("PARAM");
                    node.setProperty("id", id, nullptr);
                    node.setProperty("value", value, nullptr);
                    loadedTree.appendChild(node, nullptr);
                };
                for (int i = 0; i < PhrPart::kCount; ++i)
                    append(PID::phrParts[i].on, i == oldPhrasePart ? 1.0f : 0.0f);
                for (size_t i = 0; i < std::size(PhrOldId::values); ++i)
                    if (const auto node = find(PhrOldId::values[i]); node.hasProperty("value"))
                        append(PID::phrParts[oldPhrasePart].line()[i], node.getProperty("value"));
            }
            loadedTree.removeChild(find(PhrOldId::part), nullptr);
            for (const char* id : PhrOldId::values)
                loadedTree.removeChild(find(id), nullptr);

            // Ext as one choice: its tones' switches.
            if (const auto ext = find(PhrOldId::ext); ext.isValid())
            {
                const int entry = juce::jlimit(0, static_cast<int>(std::size(PhrOldId::exts)) - 1,
                                               juce::roundToInt(static_cast<float>(ext.getProperty("value", 0.0f))));
                for (int i = 0; i < PhrExt::kCount; ++i)
                {
                    loadedTree.removeChild(find(PhrExt::kTones[i].id), nullptr);
                    juce::ValueTree node("PARAM");
                    node.setProperty("id", PhrExt::kTones[i].id, nullptr);
                    node.setProperty("value", (PhrOldId::exts[entry].tones >> i) & 1 ? 1.0f : 0.0f, nullptr);
                    loadedTree.appendChild(node, nullptr);
                }
                loadedTree.removeChild(ext, nullptr);
            }

            // The parts shared Step's octave until each got its own: the ones
            // the state has in use (on, or with a motif, which it saves for
            // those only) take it over. One never used stays at its default,
            // which is what tells it apart (isPhrasePartUsed). APVTS saves a
            // parameter at its default without a value when the state loaded
            // before had no node for it.
            if (const auto seqOct = find(PID::seqOctave); seqOct.hasProperty("value"))
            {
                const auto motifs = juce::JSON::parse(xml->getStringAttribute("phraseMotifs"));
                for (int i = 0; i < PhrPart::kCount; ++i)
                {
                    const auto& ids = PID::phrParts[i];
                    const auto on = find(ids.on);
                    if (hasParam(ids.octave) || ! on.isValid()) continue;
                    if (static_cast<float>(on.getProperty("value")) <= 0.5f
                        && ! motifs.getProperty(PhrPart::kEntries[i].key, {}).isObject()) continue;
                    juce::ValueTree node("PARAM");
                    node.setProperty("id", ids.octave, nullptr);
                    node.setProperty("value", seqOct.getProperty("value"), nullptr);
                    loadedTree.appendChild(node, nullptr);
                }
            }
        }
        for (const auto& ids : PID::phrParts)
            for (const char* id : ids.all())
                patchToLayoutDefault(id);
        // A state from before Gen's strands had a velocity played them at full.
        for (const char* id : { PID::gen2Velocity, PID::gen3Velocity, PID::gen4Velocity, PID::gen5Velocity })
            patchToLayoutDefault(id);

        // Calibration migration: rescale values authored under older DSP full-scales
        // so the session sounds identical under the new ones. Done on the loaded tree
        // BEFORE replaceState so only params actually present in the file are touched
        // (never a stale live value). ABSENT calibEpoch = epoch 0. The legacy AT fold
        // above already appended its cutoff node, so it gets rescaled too.
        Calibration::migrateValueTree(loadedTree, xml->getIntAttribute("calibEpoch", 0));

        // Suppresses the per-param ParamEvent flood replaceState() otherwise
        // generates (one setValueNotifyingHost per changed param) — a DAW
        // reopening a saved session is a bulk load exactly like a preset import.
        BulkParamLoadGuard eventLogGuard(*this);
        // An engine switch the restore causes carries no pattern over: the
        // state brings its own (step grid, Gen params, phrase motif).
        SeqTransferHold seqTransferHold(*this);
        // A restored session is a different patch, so the last authoring's borrowed
    // knobs go back BEFORE the tree lands — free, since replaceState is about to
    // write every shelf parameter regardless: the ones the tree carries from the
    // tree, and the ones it does not from their layout defaults (measured above).
    // Sited here rather than at the top of the function on purpose: a state blob
    // that fails the tag check leaves the patch untouched, and forgetting the
    // record there would strand the authored knobs with nothing able to return
    // them. FORGET, not just release: the restored session is a different patch,
    // so flipping the switch on it must not fetch the previous sound's knobs.
    forgetAuthorSettings();
    // replaceState leaves a parameter alone whose restored value equals APVTS's
    // - which, for a controller write not yet announced, is the value before it.
    announcePendingParamChanges();
    parameters.replaceState(loadedTree);
        // Unnamed: a DAW-session restore. The replay transport's own restores
        // write no marker at all (endBulkParamLoad, eventLogRecordingActive).
        eventLogGuard.commit({});

        // The phrase motifs. A state without any (saved before the phrase
        // sequencer existed) restores the empty records, which the seed and
        // the parameters fill, as a reset does; the one motif of the one-part
        // sequencer belongs to the part phr_part named, whatever Part the
        // motif itself was made for.
        clearPhraseMotifs();
        if (oldPhrasePart >= 0)
        {
            if (xml->hasAttribute("phraseMotif"))
                phraseParts.part(oldPhrasePart).setStoredMotif(
                    phraseMotifFromVar(juce::JSON::parse(xml->getStringAttribute("phraseMotif"))));
            setPhraseShownPart(oldPhrasePart);
        }
        else
        {
            const auto motifs = juce::JSON::parse(xml->getStringAttribute("phraseMotifs"));
            for (int i = 0; i < PhrPart::kCount; ++i)
                if (const auto motif = motifs.getProperty(PhrPart::kEntries[i].key, {}); motif.isObject())
                {
                    phraseParts.part(i).setStoredMotif(phraseMotifFromVar(motif));
                    phrasePartUsed_[static_cast<size_t>(i)].store(true, std::memory_order_relaxed);
                }
            setPhraseShownPart(phrasePartFromKey(xml->getStringAttribute("phraseShownPart")));
            if (xml->hasAttribute("phraseArpPart"))
                phraseParts.setArpPart(phrasePartFromKey(xml->getStringAttribute("phraseArpPart")));
        }

        // Modality epoch (v2.5.0+) — restored only on a matching-tag state load, so a
        // foreign/empty blob (guard false) leaves the live epoch untouched rather than
        // clobbering it to legacy. ABSENT attribute = pre-2.5.0 session -> legacy routing
        // (an old project keeps the Music/SFX-only behaviour it was built with).
        currentModalityEpoch_ = xml->getIntAttribute("modalityEpoch", kLegacyModalityEpoch);

        // Csound orchestra (mirrors importJsonPreset's engine-block handling —
        // see requestCsoundOrchestra()'s own comment there for why queuing here,
        // before handleAsyncUpdate has ever run for this load, is race-free).
        // Absence of the attribute means the session was saved in a different
        // engine mode (see getStateInformation); if the RESTORED mode is
        // nonetheless Csound, a reused live instance would otherwise keep
        // whichever orchestra the PREVIOUS project last compiled -- purge it
        // back to the built-in so the state defines its own sound.
        if (xml->hasAttribute("csoundOrchestra"))
        {
            requestCsoundOrchestra(xml->getStringAttribute("csoundOrchestra"));
            setCsoundPrompt(xml->getStringAttribute("csoundPrompt"));
            setCsoundReading(xml->getStringAttribute("csoundReading"));
            setCsoundParamsText(xml->getStringAttribute("csoundParamsText"));
            // Names only — applyValues stays FALSE. The twelve values are
            // parameters and the state has already restored them; writing the
            // author's starting positions over them here would throw away every
            // knob the player had moved before saving.
            setCsoundControls(LroControls::fromVar(
                juce::JSON::parse(xml->getStringAttribute("csoundControls"))),
                /*applyValues=*/false);
        }
        else if (static_cast<int>(paramCache.engineMode->load()) == static_cast<int>(EngineMode::Csound))
        {
            requestCsoundOrchestra(juce::String());
            setCsoundReading(juce::String()); // pairs with the built-in orchestra above, not a stale reading
            setCsoundParamsText(juce::String());
            setCsoundControls({}, /*applyValues=*/false);   // ...and no knobs from the sound before it
            setCsoundPrompt(juce::String());  // ...and so does the prompt: a purge that
                                              // leaves it standing lets the next save write
                                              // the previous project's prompt beside an
                                              // empty orchestra, and the reload then
                                              // captions the built-in one with it
        }
    }

    // Never auto-start sequencers on session restore — no acoustic surprises.
    // (seq_engine is the engine choice, not a transport: it stays as saved.)
    parameters.getParameter(PID::seqRunning)->setValueNotifyingHost(0.0f);

    // Same anti-surprise rule for the Re-Prompt loop, but ONLY on this DAW host-state
    // path: a non-Off stance with a non-Manual cadence is a self-running generation
    // driver (Manual no longer auto-runs it — pollDriftRegen early-outs there), the
    // moral equivalent of seqRunning=1. A host silently re-opening a project must not
    // spontaneously render, so force the stance Off here. (A preset LOAD, by contrast,
    // is a deliberate user gesture and DOES restore the stance — see importJsonPreset.)
    // The coupling is a passive mode and is left untouched.
    parameters.getParameter(PID::repromptStance)->setValueNotifyingHost(0.0f);
    // The LCO stance is now the same kind of driver and gets the same treatment:
    // since pollLcoRepromptCadence exists, a restored dcoRepromptStance + a non-Manual
    // REGENERATE re-authors the orchestra unattended on project open, overwriting the
    // instrument the project was saved with. (It was safe to leave standing only while
    // the LCO stance was read exclusively by user-initiated presses.)
    parameters.getParameter(PID::dcoRepromptStance)->setValueNotifyingHost(0.0f);
    // After the stances are Off: a self-running step the restored stance could
    // start before this line is asked within the count, and dropped.
    if (countsAsLoad)
        stateRestoreSerial_.fetch_add(1, std::memory_order_acq_rel);

    // Treat the restored seqPreset as not-yet-applied so the next processBlock
    // reloads its canned pattern (the step pattern isn't part of the saved
    // state). seqStateRestored tells that apply to SUPPRESS the step-count push
    // this one time — the restored seqSteps is its own saved param and must
    // survive, even though the reload makes seqPreset look freshly changed.
    // (Without the flag the apply can't tell a restore from a fresh launch, and
    // a 32-step preset would clobber a hand-set count on every project load.)
    // Resetting lastSeqPreset to -1 (rather than leaving a stale value) also
    // covers hosts that reuse a live instance across project loads.
    lastSeqPreset.store(-1, std::memory_order_relaxed);
    seqStateRestored.store(true, std::memory_order_relaxed);

    // Restore MIDI output device (per-installation setting, not per-preset).
    // Null-guarded: getXmlFromBinary returns null for any blob that is not a JUCE
    // binary XML, and "Play Session Log…" now feeds an arbitrary user-chosen file
    // into this path. Everything above already tolerates a null xml; this did not.
    if (xml != nullptr)
    {
        const auto deviceId = xml->getStringAttribute("midiOutputDeviceId");
        if (deviceId.isNotEmpty())
            openMidiOutputDevice(deviceId, /*restoringState=*/ true);

        if (xml->getBoolAttribute("midiClockEnabled", false))
            setMidiClockEnabled(true);
    }
}

// ═══════════════════════════════════════════════════════════════════
// JSON Preset Import/Export (compatible with Vue reference format)
// ═══════════════════════════════════════════════════════════════════

// Conversion helpers matching useFilter.ts:
//   normalizedToFreq(n) = 20 * pow(1000, n)     // 0→20Hz, 1→20kHz
//   freqToNormalized(f) = log(f/20) / log(1000)
static float cutoffNormToHz(float n) { return 20.0f * std::pow(1000.0f, juce::jlimit(0.0f, 1.0f, n)); }
static float cutoffHzToNorm(float hz) { return std::log(juce::jlimit(20.0f, 20000.0f, hz) / 20.0f) / std::log(1000.0f); }

// ── Choice-parameter string↔index helpers ──
//
// All *FromString/*ToString helpers route through the single source of
// truth in BlockParams.h: every choice parameter has a kEntries[] table
// with a stable snake_case `.key` column used for JSON serialization.
// These helpers are 3-line wrappers over `choiceFromKey` / `choiceToKey`
// below, which do a linear scan over the .key column (kCount is small).

template <std::size_t N>
static int choiceFromKey(const juce::String& s, const ChoiceEntry (&entries)[N]) {
    for (std::size_t i = 0; i < N; ++i)
        if (s == entries[i].key) return static_cast<int>(i);
    return 0; // first entry (typically "none"/"off"/"---")
}
template <std::size_t N>
static juce::String choiceToKey(int i, const ChoiceEntry (&entries)[N]) {
    return juce::String(i >= 0 && i < static_cast<int>(N) ? entries[i].key : entries[0].key);
}

// ── Phrase motif ↔ JSON ──
// Keys, not enum values, so a reordered PhraseModel::Fn cannot change what a
// saved motif means. An unknown key reads as the first entry (Rest).
static constexpr ChoiceEntry kPhraseFnKeys[] = {
    { "rest",               "Rest"              },
    { "chord_tone",         "ChordTone"         },
    { "repeat",             "Repeat"            },
    { "octave",             "Octave"            },
    { "passing",            "Passing"           },
    { "neighbour_up",       "NeighbourUp"       },
    { "neighbour_down",     "NeighbourDown"     },
    { "approach_up",        "ApproachUp"        },
    { "approach_down",      "ApproachDown"      },
    { "approach_chromatic", "ApproachChromatic" }
};
static_assert(std::size(kPhraseFnKeys) == static_cast<std::size_t>(PhraseModel::Fn::Count),
              "kPhraseFnKeys must name every PhraseModel::Fn in order.");

// A motif's body: its shape, Part, seed and slots (the stored motif and its
// kept lead-in alike).
static void phraseMotifBodyToObject(const PhraseModel::MotifBody& b, juce::DynamicObject& obj)
{
    obj.setProperty("len", b.len);
    obj.setProperty("stepsPerBar", b.stepsPerBar);
    obj.setProperty("pulses", b.pulses);
    obj.setProperty("rotation", b.rotation);
    obj.setProperty("part", choiceToKey(static_cast<int>(b.part), PhrPart::kEntries));
    obj.setProperty("seed", static_cast<juce::int64>(b.seed));
    juce::Array<juce::var> slots;
    const int n = juce::jlimit(0, PhraseModel::kMaxMotifSteps, b.numSteps());
    for (int i = 0; i < n; ++i)
    {
        const auto& sl = b.slots[static_cast<size_t>(i)];
        auto* so = new juce::DynamicObject();
        so->setProperty("fn", choiceToKey(static_cast<int>(sl.fn), kPhraseFnKeys));
        so->setProperty("member", static_cast<int>(sl.member));
        so->setProperty("octave", static_cast<int>(sl.octave));
        so->setProperty("accent", sl.accent);
        so->setProperty("slide", sl.slide);
        slots.add(juce::var(so));
    }
    obj.setProperty("slots", slots);
}

static void phraseMotifBodyFromObject(const juce::DynamicObject& obj, PhraseModel::MotifBody& b)
{
    // Seed and Part belong to every record, the empty one (len 0) included:
    // the seed and the parameters fill that one.
    b.part = static_cast<PhraseModel::Part>(choiceFromKey(obj.getProperty("part").toString(), PhrPart::kEntries));
    if (obj.hasProperty("seed"))
        b.seed = static_cast<std::uint32_t>(static_cast<juce::int64>(obj.getProperty("seed")));

    // The slots only on a grid the Division can make; otherwise the record
    // stays empty.
    const int spb = static_cast<int>(obj.getProperty("stepsPerBar"));
    const bool gridOk = spb == 1 || spb == 2 || spb == 4 || spb == 8 || spb == 16;
    const int len = static_cast<int>(obj.getProperty("len"));
    if (! gridOk || len < 1 || len > 2)
        return;

    b.len = len;
    b.stepsPerBar = spb;
    b.pulses = juce::jlimit(0, b.numSteps(), static_cast<int>(obj.getProperty("pulses")));
    b.rotation = juce::jlimit(0, b.numSteps() - 1, static_cast<int>(obj.getProperty("rotation")));

    if (const auto* slots = obj.getProperty("slots").getArray())
    {
        const int n = juce::jmin(b.numSteps(), slots->size());
        for (int i = 0; i < n; ++i)
        {
            const auto* so = (*slots)[i].getDynamicObject();
            if (so == nullptr)
                continue;
            auto& sl = b.slots[static_cast<size_t>(i)];
            sl.fn = static_cast<PhraseModel::Fn>(choiceFromKey(so->getProperty("fn").toString(), kPhraseFnKeys));
            sl.member = static_cast<std::uint8_t>(juce::jlimit(0, PhraseModel::kMaxVoices - 1, static_cast<int>(so->getProperty("member"))));
            sl.octave = static_cast<std::int8_t>(juce::jlimit(-1, 1, static_cast<int>(so->getProperty("octave"))));
            sl.accent = static_cast<bool>(so->getProperty("accent"));
            sl.slide = static_cast<bool>(so->getProperty("slide"));
        }
    }
}

static int phrasePartFromKey(const juce::String& key) { return choiceFromKey(key, PhrPart::kEntries); }

static juce::var phraseMotifToVar(const PhraseModel::Motif& m)
{
    auto* obj = new juce::DynamicObject();
    juce::var out(obj);
    phraseMotifBodyToObject(m, *obj);
    // Not heard yet: it starts evolving where it is first heard.
    if (m.origin == PhraseModel::kOriginAtNextEntry)
        obj->setProperty("origin", "next");
    else
        obj->setProperty("origin", m.origin);
    if (m.leadInKept)
    {
        auto* lo = new juce::DynamicObject();
        phraseMotifBodyToObject(m.leadIn, *lo);
        lo->setProperty("phrase", m.leadInPhrase);
        obj->setProperty("leadIn", juce::var(lo));
    }
    return out;
}

static PhraseModel::Motif phraseMotifFromVar(const juce::var& v)
{
    PhraseModel::Motif m;
    const auto* obj = v.getDynamicObject();
    if (obj == nullptr)
        return m;

    phraseMotifBodyFromObject(*obj, m);
    const auto origin = obj->getProperty("origin");
    m.origin = origin.isInt() || origin.isInt64() || origin.isDouble()
                   ? static_cast<int>(origin)
                   : PhraseModel::kOriginAtNextEntry;

    // A lead-in holds only before the phrase it preceded: without one it
    // names no place to apply, and stays off.
    if (const auto* lo = obj->getProperty("leadIn").getDynamicObject(); lo != nullptr && lo->hasProperty("phrase"))
    {
        m.leadInKept = true;
        phraseMotifBodyFromObject(*lo, m.leadIn);
        m.leadInPhrase = static_cast<int>(lo->getProperty("phrase"));
    }
    return m;
}

static int filterTypeFromString(const juce::String& s)  { return choiceFromKey(s, FilterType::kEntries); }
static juce::String filterTypeToString(int i)           { return choiceToKey(i, FilterType::kEntries); }

static int filterSlopeFromString(const juce::String& s) { return choiceFromKey(s, FilterSlope::kEntries); }
static juce::String filterSlopeToString(int i)          { return choiceToKey(i, FilterSlope::kEntries); }

static int filterDriveOsFromString(const juce::String& s) { return choiceFromKey(s, FilterDriveOs::kEntries); }
static juce::String filterDriveOsToString(int i)          { return choiceToKey(i, FilterDriveOs::kEntries); }

static int filterAlgorithmFromString(const juce::String& s) { return choiceFromKey(s, FilterAlgorithm::kEntries); }
static juce::String filterAlgorithmToString(int i)          { return choiceToKey(i, FilterAlgorithm::kEntries); }

// The one renamed key in the whole parameter set (BlockParams.h says why).
// Without this, choiceFromKey falls through to index 0 and every preset that
// stored the old name would load Tanh — a different saturation, silently.
static int filterWarpStyleFromString(const juce::String& s) {
    if (s == "ojd") return FilterWarpStyle::Algebraic;
    return choiceFromKey(s, FilterWarpStyle::kEntries);
}
static juce::String filterWarpStyleToString(int i)          { return choiceToKey(i, FilterWarpStyle::kEntries); }

static int envTargetFromString(const juce::String& s)   { return choiceFromKey(s, EnvTarget::kEntries); }
static juce::String envTargetToString(int i)            { return choiceToKey(i, EnvTarget::kEntries); }

static int lfoTargetFromString(const juce::String& s)   { return choiceFromKey(s, LfoTarget::kEntries); }
static juce::String lfoTargetToString(int i)            { return choiceToKey(i, LfoTarget::kEntries); }

static int lfoWaveFromString(const juce::String& s)     { return choiceFromKey(s, LfoWave::kEntries); }
static juce::String lfoWaveToString(int i)              { return choiceToKey(i, LfoWave::kEntries); }

static int lfoModeFromString(const juce::String& s)     { return choiceFromKey(s, LfoMode::kEntries); }
static juce::String lfoModeToString(int i)              { return choiceToKey(i, LfoMode::kEntries); }

static int driftTargetFromString(const juce::String& s) { return choiceFromKey(s, DriftTarget::kEntries); }
static juce::String driftTargetToString(int i)          { return choiceToKey(i, DriftTarget::kEntries); }

static int driftWaveFromString(const juce::String& s)   { return choiceFromKey(s, DriftWave::kEntries); }
static juce::String driftWaveToString(int i)            { return choiceToKey(i, DriftWave::kEntries); }

static int clockModeFromString(const juce::String& s)     { return choiceFromKey(s, ClockMode::kEntries); }
static juce::String clockModeToString(int i)              { return choiceToKey(i, ClockMode::kEntries); }

static int clockDivisionFromString(const juce::String& s) { return choiceFromKey(s, ClockDivision::kEntries); }
static juce::String clockDivisionToString(int i)          { return choiceToKey(i, ClockDivision::kEntries); }

// Drift owns a SEPARATE, slower division list (DriftDivision, 64/1 … 1/4) and
// must serialise against THAT table, not the shared ClockDivision one. The keys
// overlap for the common divisions, so a pre-split preset reloads by key. An
// unknown/removed key (e.g. a now-too-fast "1_8" or a tuplet) maps to the
// fast-end 1/4 — the nearest surviving step for those removed faster divisions,
// NOT the 2/1 param default — instead of choiceFromKey()'s index-0 fallback
// (= 64/1, the slowest division).
static int driftDivisionFromString(const juce::String& s) {
    for (int i = 0; i < DriftDivision::kCount; ++i)
        if (s == DriftDivision::kEntries[i].key) return i;
    return DriftDivision::D1_4;
}
static juce::String driftDivisionToString(int i)          { return choiceToKey(i, DriftDivision::kEntries); }

// The env curve is a continuous bend now, but a preset still writes the nearest
// NAMED anchor as "<stage>Curve" alongside the exact "<stage>Bend": a build older
// than 2026-08-05 reads only the key and lands on the closest curve it owns
// instead of choiceFromKey's index-0 fallback (Log). New readers take the bend
// when it is there — see the reader in importJsonPreset.
static float curveBendFromString(const juce::String& s)
{
    return EnvCurve::bendFromIndex(choiceFromKey(s, EnvCurve::kEntries));
}
static juce::String curveBendToString(float bend)
{
    return choiceToKey(EnvCurve::nearestIndex(bend), EnvCurve::kEntries);
}
static int envVelTimeModeFromString(const juce::String& s) { return choiceFromKey(s, EnvVelTimeMode::kEntries); }
static juce::String envVelTimeModeToString(int i)          { return choiceToKey(i, EnvVelTimeMode::kEntries); }

// ── PID group tables for looped save/load of envelopes, LFOs, drift ──
// The save/load table is the amp envelope followed by PID::modEnv verbatim, so
// the mod envelopes' IDs are written down in exactly one place (BlockParams.h).
using EnvPIDs = PID::ModEnvIds;
static constexpr const EnvPIDs* kEnvPIDs   = PID::allEnvs;
static constexpr int            kNumEnvPIDs = PID::kNumEnvs;

struct LfoPIDs {
    const char* rate; const char* depth; const char* wave;
    const char* target; const char* mode;
    const char* clockMode; const char* clockDivision;
    constexpr std::array<const char*, 7> all() const
    { return { rate, depth, wave, target, mode, clockMode, clockDivision }; }
};
static_assert(sizeof(LfoPIDs) == 7 * sizeof(const char*),
              "LfoPIDs gained a field -- add it to all().");
static constexpr LfoPIDs kLfoPIDs[] = {
    { PID::lfo1Rate, PID::lfo1Depth, PID::lfo1Wave, PID::lfo1Target, PID::lfo1Mode,
      PID::lfo1ClockMode, PID::lfo1ClockDivision },
    { PID::lfo2Rate, PID::lfo2Depth, PID::lfo2Wave, PID::lfo2Target, PID::lfo2Mode,
      PID::lfo2ClockMode, PID::lfo2ClockDivision },
    { PID::lfo3Rate, PID::lfo3Depth, PID::lfo3Wave, PID::lfo3Target, PID::lfo3Mode,
      PID::lfo3ClockMode, PID::lfo3ClockDivision },
};
static constexpr int kNumLfoPIDs = sizeof(kLfoPIDs) / sizeof(kLfoPIDs[0]);

struct DriftPIDs {
    const char* rate; const char* depth; const char* target; const char* wave;
    const char* clockMode; const char* clockDivision;
    constexpr std::array<const char*, 6> all() const
    { return { rate, depth, target, wave, clockMode, clockDivision }; }
};
static_assert(sizeof(DriftPIDs) == 6 * sizeof(const char*),
              "DriftPIDs gained a field -- add it to all().");
static constexpr DriftPIDs kDriftPIDs[] = {
    { PID::drift1Rate, PID::drift1Depth, PID::drift1Target, PID::drift1Wave,
      PID::drift1ClockMode, PID::drift1ClockDivision },
    { PID::drift2Rate, PID::drift2Depth, PID::drift2Target, PID::drift2Wave,
      PID::drift2ClockMode, PID::drift2ClockDivision },
    { PID::drift3Rate, PID::drift3Depth, PID::drift3Target, PID::drift3Wave,
      PID::drift3ClockMode, PID::drift3ClockDivision },
};
static constexpr int kNumDriftPIDs = sizeof(kDriftPIDs) / sizeof(kDriftPIDs[0]);

// Helper to safely set a parameter value
static void setParam(juce::AudioProcessorValueTreeState& p, const juce::String& id, float val) {
    if (auto* param = p.getParameter(id))
        param->setValueNotifyingHost(param->convertTo0to1(val));
}

// Put a parameter back to the value createParameterLayout gave it. Reads the
// default OUT of the layout rather than restating it, so a load path can never
// disagree with the layout about what "unset" means.
static void setParamToLayoutDefault(juce::AudioProcessorValueTreeState& p, const juce::String& id) {
    if (auto* param = p.getParameter(id))
        param->setValueNotifyingHost(param->getDefaultValue());
}

// ── Reading a preset key the file may not carry ────────────────────────────
// getProperty() returns a VOID juce::var for a key that is not there, and a
// void var converts to 0.0f. So `static_cast<float>(obj->getProperty(key))` is
// not a tolerant read that falls back to anything — it writes a hard 0 into
// the parameter. For every parameter whose declared default is not 0 that is
// silently a different patch: a limiter threshold at 0 dB instead of -3 (which
// since the master-stage fix is 3 dB of output gain), a cutoff at 20 Hz
// instead of 20 kHz, a sequencer at 0 BPM, an amp envelope at Amt 0.
//
// The law is the one the Drift block below already states in prose: a key the
// file does not carry means the value createParameterLayout declared, never
// the void var's zero. The helpers below are how that law is applied, so no
// reader has to re-derive it per key. A key the file DOES carry is read
// exactly as before — this changes nothing about well-formed presets, only
// about hand-edited, foreign, truncated or older-format ones.
static void setParamFromJson(juce::AudioProcessorValueTreeState& p, const juce::String& id,
                             const juce::DynamicObject* obj, const char* key) {
    if (obj != nullptr && obj->hasProperty(key)) setParam(p, id, static_cast<float>(obj->getProperty(key)));
    else                                         setParamToLayoutDefault(p, id);
}

// Same, for a key the exporter writes as a bool.
static void setBoolParamFromJson(juce::AudioProcessorValueTreeState& p, const juce::String& id,
                                 const juce::DynamicObject* obj, const char* key) {
    if (obj != nullptr && obj->hasProperty(key))
        setParam(p, id, static_cast<bool>(obj->getProperty(key)) ? 1.0f : 0.0f);
    else
        setParamToLayoutDefault(p, id);
}

// Same, for a value that has to be converted or calibration-migrated on the
// way in: `read` receives the file's var and runs ONLY when the key is there,
// so a migration can never be handed a void var to rescale.
template <typename ReadFn>
static void setParamFromJson(juce::AudioProcessorValueTreeState& p, const juce::String& id,
                             const juce::DynamicObject* obj, const char* key, ReadFn&& read) {
    if (obj != nullptr && obj->hasProperty(key)) setParam(p, id, read(obj->getProperty(key)));
    else                                         setParamToLayoutDefault(p, id);
}

// Same, for a choice parameter stored as its stable snake_case key string.
// This one is the quiet half of the defect: choiceFromKey("") is 0, which is
// the right answer only where the layout's default is index 0 as well. Where
// it is not, an absent key picks the FIRST entry and reads as a deliberate
// setting — Octave -2, 32 frames, a 1/1 sequencer division, Anchor instead of
// Line. Declared after choiceFromKey, which it needs.
template <std::size_t N>
static void setChoiceParamFromJson(juce::AudioProcessorValueTreeState& p, const juce::String& id,
                                   const juce::DynamicObject* obj, const char* key,
                                   const ChoiceEntry (&entries)[N]) {
    if (obj != nullptr && obj->hasProperty(key))
        setParam(p, id, static_cast<float>(choiceFromKey(obj->getProperty(key).toString(), entries)));
    else
        setParamToLayoutDefault(p, id);
}

// Same, for the choices that have a NAMED key->index helper above. Those
// helpers are the single place a renamed or retired key can be repaired on the
// way in — filterWarpStyleFromString's "ojd" is the one that carries such a
// repair today, and it is hand-rolled below rather than routed through here —
// so a site that went straight to the table would be the wrong place to add
// the next one. A plain function pointer, not a template, so it cannot compete
// with the table overload above.
static void setChoiceParamFromJson(juce::AudioProcessorValueTreeState& p, const juce::String& id,
                                   const juce::DynamicObject* obj, const char* key,
                                   int (*fromString)(const juce::String&)) {
    if (obj != nullptr && obj->hasProperty(key))
        setParam(p, id, static_cast<float>(fromString(obj->getProperty(key).toString())));
    else
        setParamToLayoutDefault(p, id);
}

// A non-APVTS destination (the sampler's markers, a sequencer step, the LCO
// bake snapshot) has no layout to ask, so the fallback is stated at the call
// site and cited there. Returns the file's value, or `fallback` when the key
// is absent.
static float jsonFloatOr(const juce::DynamicObject* obj, const char* key, float fallback) {
    return (obj != nullptr && obj->hasProperty(key))
               ? static_cast<float>(static_cast<double>(obj->getProperty(key))) : fallback;
}

// The layout's default in the parameter's OWN units, for the cases that cannot
// just call setParamToLayoutDefault: a parameter two JSON keys share, and one
// whose value is also needed as a count before it is written. Rounds rather
// than truncates, because the round trip through the normalised domain does not
// always land back exactly on the integer (see exportJsonPreset's getInt).
static int layoutDefaultIntOf(juce::AudioProcessorValueTreeState& p, const juce::String& id) {
    auto* param = p.getParameter(id);
    return param != nullptr ? juce::roundToInt(param->convertFrom0to1(param->getDefaultValue())) : 0;
}

// ── The shelf of synth knobs the LRO author is shown ──
// BJ 2026-07-29: the author steers the filter (and the envelopes and LFOs) from
// OUTSIDE — through the synth's own parameters — not with a `tone` baked into
// the Csound body. This is the shelf that gets handed to it, built from the same
// id tables the preset loader walks so it cannot fall behind them.
//
// Sound-shaping only. Deliberately absent: everything about GENERATION (prompt,
// seed, duration, model), the engine's IDENTITY (mode, voice count, tuning) —
// neither is a knob on the instrument — and `amp_target`, which is the player's
// DCA routing and belongs to them (BJ: the switch decides whether the synth may
// touch the parameters at all; the DCA is not part of that bargain).
static const std::vector<const char*>& authorParamShelf()
{
    static const std::vector<const char*> shelf = [] {
        std::vector<const char*> v {
            PID::filterEnabled, PID::filterType, PID::filterSlope, PID::filterCutoff,
            PID::filterResonance, PID::filterMix, PID::filterKbdTrack, PID::filterDrive,
            PID::filterDriveOs, PID::filterAlgorithm, PID::filterWarpStyle,
            PID::noiseLevel, PID::noiseType,
            PID::delayType, PID::delayTime, PID::delayFeedback, PID::delayMix,
            PID::delayDamp, PID::delayClockMode, PID::delayClockDivision,
            PID::reverbType, PID::reverbMix,
            // The amplifier chain. On the shelf because BJ's answer to where the
            // wiring belongs was "die Woerter erreichbar machen": a prompt asking
            // for a Rhodes with tremolo, a phased stage piano or an overdriven
            // Wurlitzer has to be able to reach these, and this shelf is what the
            // author is allowed to set. The entry `ep_fm3` carries no effect of
            // its own -- a suitcase has ONE tremolo for the instrument, not one
            // per key -- so this is the only place those words can land.
            PID::fxDistOn, PID::fxChorusOn, PID::fxPhaserOn, PID::fxTremOn,
            PID::fxDistDrive, PID::fxDistMix,
            PID::fxTremRate, PID::fxTremDepth, PID::fxTremStereo, PID::fxTremWave,
            PID::fxChorusRate, PID::fxChorusDepth, PID::fxChorusMix,
            PID::fxPhaserRate, PID::fxPhaserDepth, PID::fxPhaserFeedback,
            PID::fxPhaserMix,
        };
        for (int i = 0; i < kNumEnvPIDs; ++i)
            for (const char* id : kEnvPIDs[i].all())
                if (std::strcmp(id, PID::ampTarget) != 0)   // the player's DCA routing
                    v.push_back(id);
        for (const auto& lp : kLfoPIDs)   for (const char* id : lp.all()) v.push_back(id);
        for (const auto& dp : kDriftPIDs) for (const char* id : dp.all()) v.push_back(id);
        v.push_back(PID::driftEnabled);
        for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
            // Not Cache, not Snap. This shelf is sound-shaping, and those two do
            // not shape a sound - they MOVE THE INSTRUMENT. Handing the Snap bar
            // to an authoring model would hand it, one pressure gesture later,
            // everything a snapshot recall restores: engine mode, voice count,
            // tuning, seed, duration, the prompts and the sample. That is the
            // generation state and the engine identity this shelf exists to
            // withhold. The loop is why this needs saying out loud - it takes
            // whatever the enum grows, and it grew two things it must not take.
            if (! AftertouchTarget::movesTheInstrument(t))
            {
                v.push_back(kAftertouchAmtPid[t]);
                // The source travels with its amount, for the same reason the
                // amount is here at all: a depth on an axis nobody is touching
                // is not the routing that was snapped.
                v.push_back(kExprSrcPid[t]);
            }
        return v;
    }();
    return shelf;
}

bool T5ynthProcessor::onAuthorParamShelf(const juce::String& id)
{
    for (const char* entry : authorParamShelf())
        if (id == entry) return true;
    return false;
}

// What the shelf CALLS a control — the panel's own name, not the APVTS one. The
// APVTS name is what a DAW's automation list shows and is not ours to rename,
// but every one of the five envelopes reads wrong through it: the amp
// envelope's stages are plain "Attack"/"Decay"/"Sustain"/"Release", with nothing
// saying which of five envelopes they belong to, and `modEnv[0]`'s are "Mod1 …"
// where the panel says ENV2. An author that takes "Mod1 Decay" and a player
// looking for it under ENV2 would then be talking about different envelopes.
static juce::String authorShelfName(const char* id, const juce::AudioProcessorParameter& prm)
{
    const juce::String plain = prm.getName(64);
    for (int e = 0; e < PID::kNumEnvs; ++e)
        for (const char* member : PID::allEnvs[e].all())
            if (std::strcmp(member, id) == 0)
            {
                // createParameterLayout writes "Mod<n> " on every mod-envelope
                // parameter and "Amp " on most of the amp envelope's — but its
                // four stage times carry no prefix at all ("Attack"), so both
                // branches have to be allowed to miss.
                juce::String stage = plain;
                if (stage.startsWith("Amp "))
                    stage = stage.substring(4);
                else if (stage.startsWith("Mod") && stage.indexOfChar(' ') > 0)
                    stage = stage.substring(stage.indexOfChar(' ') + 1);
                return "ENV" + juce::String(e + 1) + " " + stage;
            }
    return plain;
}

// The three per-stage curve parameters of any envelope, asked by id.
static bool isEnvCurveId(const char* id)
{
    for (int e = 0; e < PID::kNumEnvs; ++e)
    {
        const auto& ids = PID::allEnvs[e];
        if (std::strcmp(id, ids.attackCurve) == 0
            || std::strcmp(id, ids.decayCurve) == 0
            || std::strcmp(id, ids.releaseCurve) == 0)
            return true;
    }
    return false;
}

juce::var T5ynthProcessor::buildAuthorParamIndex() const
{
    juce::Array<juce::var> out;
    for (const char* id : authorParamShelf())
    {
        auto* prm = parameters.getParameter(id);
        if (prm == nullptr) continue;

        auto entry = juce::DynamicObject::Ptr(new juce::DynamicObject());
        entry->setProperty("id",   juce::String(id));
        entry->setProperty("name", authorShelfName(id, *prm));

        if (auto* bp = dynamic_cast<juce::AudioParameterBool*>(prm))
        {
            // A switch, shown as a switch: presented as 0 .. 1 the author has no
            // way to know it is not a continuous control.
            juce::Array<juce::var> words; words.add("off"); words.add("on");
            entry->setProperty("choices", words);
            entry->setProperty("value", bp->get() ? "on" : "off");
        }
        else if (auto* ch = dynamic_cast<juce::AudioParameterChoice*>(prm))
        {
            // The author names a choice by the LABEL the player reads on screen,
            // so what it writes and what the UI shows are the same word.
            juce::Array<juce::var> labels;
            for (const auto& c : ch->choices) labels.add(c);
            entry->setProperty("choices", labels);
            entry->setProperty("value", ch->getCurrentChoiceName());
        }
        else
        {
            const auto& r = prm->getNormalisableRange();
            entry->setProperty("min",   r.start);
            entry->setProperty("max",   r.end);
            entry->setProperty("value", prm->convertFrom0to1(prm->getValue()));
            // A bare number range hides what its sign means, and the env curve
            // used to hand the author the five words themselves. It is a
            // continuous bend now, so the words come along as the axis they still
            // label — as prose for the shelf line AND as a word→value table, so
            // an author that writes `SET amp_release_curve exp`, which is exactly
            // what it was shown until today, still lands on the shape it means
            // instead of being refused as "not a number".
            if (isEnvCurveId(id))
            {
                // The far end differs per stage, so it is read off THIS
                // parameter rather than written out once: an attack sags towards
                // Log and travels on that side, a decay and a release towards Exp.
                const bool sagsToLog = r.start < -EnvCurve::kBendPole;
                entry->setProperty("scale",
                    juce::String("-1 Log, -0.5 SLog, 0 Lin, +0.5 SExp, +1 Exp; and on to ")
                        + (sagsToLog ? "-2, a rise that stays down longer"
                                     : "+2, a faster fall with a longer quiet tail"));
                // BOTH spellings of each shape: the prose above names the labels
                // (SExp), the preset files name the keys (softexp), and an author
                // that has read either one must land on the same value.
                auto words = juce::DynamicObject::Ptr(new juce::DynamicObject());
                for (int c = 0; c < EnvCurve::kCount; ++c)
                {
                    words->setProperty(EnvCurve::kEntries[c].key,   EnvCurve::bendFromIndex(c));
                    words->setProperty(EnvCurve::kEntries[c].label, EnvCurve::bendFromIndex(c));
                }
                entry->setProperty("scale_words", juce::var(words.get()));
            }
        }
        out.add(juce::var(entry.get()));
    }
    return juce::var(out);
}

void T5ynthProcessor::releaseAuthorSettings()
{
    // Hand back what the last authoring borrowed. A knob whose NORMALISED value
    // is still exactly what was written there has not been touched since, so it
    // goes back; one that differs has been moved by the PLAYER and is left
    // where they left it. Compared normalised on purpose: the value that
    // survives the parameter's own 0..1 mapping is bit-stable, the denormalised
    // one it maps back to is not — over a skewed range like the filter cutoff's
    // two thirds of all values fail to compare equal to themselves, and every
    // one of those would strand the player's setting for good.
    for (const auto& prev : authorSetParams_)
        if (auto* prm = parameters.getParameter(prev.id))
            if (std::abs(prm->getValue() - prev.appliedNorm) < 1.0e-6f)
                setParam(parameters, prev.id, prev.before);
    authorSetParams_.clear();
    // Nothing of the author's stands on the patch now, so the station's live
    // half is empty — and anything showing it has to be told, since the give-back
    // can happen minutes after the authoring and from a switch on another thread.
    authorAppliedLines_.clear();
    ++authorSettingsRevision_;
}

T5ynthProcessor::AuthorKnobStand T5ynthProcessor::authorKnobStand() const
{
    // Both conditions read live, in ONE place: the take, the give-back and the
    // report all ask this, and a second copy of the test is how they would come
    // to describe different patches — a panel that re-read only the switch would
    // promise "turn KNOBS on and these land" while another oscillator is playing.
    if (static_cast<int>(paramCache.engineMode->load()) != EngineMode::Csound)
        return AuthorKnobStand::notSounding;
    if (! (parameters.getRawParameterValue(PID::lcoSetsParams)->load() > 0.5f))
        return AuthorKnobStand::switchOff;
    return AuthorKnobStand::onThePatch;
}

bool T5ynthProcessor::authorMayHoldSettings() const
{
    return authorKnobStand() == AuthorKnobStand::onThePatch;
}

void T5ynthProcessor::dropAuthorSettings()
{
    // No give-back: the caller is a patch replacement whose own values are about
    // to be written over every one of these knobs, and putting the previous
    // patch's values back first would only be a detour. The bookkeeping is the
    // point of the function — done by hand at the one call site, it was left out
    // and the KNOBS station went on showing the previous sound's answer.
    authorSetParams_.clear();
    authorSettings_ = juce::var();
    authorAppliedLines_.clear();
    ++authorSettingsRevision_;
    issueAuthorSettingsGeneration();
}

void T5ynthProcessor::reconcileAuthorSettings()
{
    // The knobs are the author's while the player allows it AND its orchestra is
    // what is sounding. Anything else and they are the player's.
    //
    // Both conditions are read here, live, rather than passed in: the two edges
    // that call this (the switch, the oscillator toggle) can arrive in either
    // order and more than once before the async update runs, and the state the
    // controls SHOW is the only one that cannot be stale. Re-applying is
    // idempotent — applyAuthorSettings releases first — so a redundant call
    // costs nothing and a missed one cannot leave the patch half-borrowed.
    if (authorMayHoldSettings())
        applyAuthorSettings(authorSettings_);   // a no-op while nothing is authored
    else
        releaseAuthorSettings();
}

void T5ynthProcessor::setAuthorSettings(const juce::var& settings)
{
    // The PREVIOUS sound's borrow goes back first, and its request is replaced
    // here whether or not either of them may stand on the patch right now. That
    // is the half that used to be missing: with the switch off nothing was
    // stored at all, so the last sound's request stayed on record and flipping
    // the switch on put THAT instrument's filter and envelopes on the patch.
    releaseAuthorSettings();
    authorSettings_ = settings;
    issueAuthorSettingsGeneration();   // a different instrument is asking now

    // Only the TAKING is gated. A sound authored while the switch is off is
    // written complete — its settings are made, they simply wait — and the
    // switch takes them when it arrives, through reconcileAuthorSettings.
    if (authorMayHoldSettings())
        applyAuthorSettings(authorSettings_);   // bumps the revision itself
    else
        ++authorSettingsRevision_;              // a new request is waiting: say so
}

bool T5ynthProcessor::resolveAuthorSetting(const juce::var& e,
                                           juce::RangedAudioParameter*& prm,
                                           float& target) const
{
    // The backend already checked this against the shelf it was handed and says
    // so. Checked AGAIN here, against the shelf itself, because the reply
    // crosses a process boundary: a REJECTED line still travels (it carries the
    // reason, for showing), and "the parameter exists" is not the same question
    // as "it was on the shelf" — amp_target exists.
    //
    // ONE resolver for the apply and for the report, so a line shown as waiting
    // is exactly a line that will land, and every refusal is refused in both.
    prm = nullptr;
    target = 0.0f;
    if (! static_cast<bool>(e.getProperty("ok", juce::var(false)))) return false;
    const auto id = e.getProperty("id", juce::var()).toString();
    if (! onAuthorParamShelf(id)) return false;
    prm = parameters.getParameter(id);
    if (prm == nullptr || ! e.hasProperty("value")) { prm = nullptr; return false; }

    const auto raw = e.getProperty("value", juce::var());
    if (dynamic_cast<juce::AudioParameterBool*>(prm) != nullptr)
    {
        const auto w = raw.toString().trim().toLowerCase();
        if (w != "on" && w != "off") { prm = nullptr; return false; }
        target = (w == "on") ? 1.0f : 0.0f;
    }
    else if (auto* ch = dynamic_cast<juce::AudioParameterChoice*>(prm))
    {
        const int idx = ch->choices.indexOf(raw.toString(), /*ignoreCase=*/true);
        if (idx < 0) { prm = nullptr; return false; }   // a label this parameter does not have
        target = static_cast<float>(idx);
    }
    else
    {
        // A number, and only a number: a juce::var holding a STRING converts
        // to a float silently, which is how a value the backend refused
        // ("0.5-0.7") would land as 0.5 anyway.
        if (! (raw.isDouble() || raw.isInt() || raw.isInt64())) { prm = nullptr; return false; }
        const auto& r = prm->getNormalisableRange();
        target = juce::jlimit(r.start, r.end, static_cast<float>(raw));
    }
    return true;
}

juce::StringArray T5ynthProcessor::describeAuthorSettings(AuthorKnobStand& stand) const
{
    stand = authorKnobStand();
    if (stand == AuthorKnobStand::onThePatch)
        return authorAppliedLines_;   // what actually stands, read back by the apply

    // Waiting: the same lines the apply would write, formatted from the request
    // itself. Only the resolver decides which they are, so this list cannot
    // promise a knob the switch would then refuse.
    juce::StringArray asked;
    if (auto* arr = authorSettings_.getArray())
        for (const auto& e : *arr)
        {
            juce::RangedAudioParameter* prm = nullptr;
            float target = 0.0f;
            if (! resolveAuthorSetting(e, prm, target)) continue;
            asked.add(authorShelfName(e.getProperty("id", juce::var()).toString().toRawUTF8(), *prm)
                      + "  " + prm->getText(prm->convertTo0to1(target), 0));
        }
    return asked;
}

void T5ynthProcessor::forgetAuthorSettings()
{
    // Order matters: give the knobs back to THIS patch first, then drop the
    // record. Dropping first would strand them at the authored values with
    // nothing left able to return them.
    releaseAuthorSettings();
    authorSettings_ = juce::var();
    issueAuthorSettingsGeneration();   // a different patch: this request is nobody's now
}

juce::StringArray T5ynthProcessor::applyAuthorSettings(const juce::var& settings)
{
    juce::StringArray applied;
    // Deliberately NOT under a BulkParamLoadGuard: that guard suppresses the
    // EVENT LOG's parameter events, and an authoring is not recorded there by
    // anything else — suppressing them would make a .t5evt replay play the
    // authored sound with the pre-authoring knobs. It buys no atomicity anyway.
    //
    // Before the next sound takes anything, the last one gives its knobs back;
    // otherwise every regeneration would leave its cutoff and its ENV3 routing
    // standing on top of the one before it.
    releaseAuthorSettings();

    // Remembered past the release, so the switch can take these again after
    // handing them back — that is what makes KNOBS an A/B rather than a
    // one-way door. Stored BEFORE the early return below: an authoring that
    // wrote no SET line asked for nothing, and the sound before it must not
    // keep standing in for it. The guard is for the re-take, which passes this
    // very member back in.
    if (&settings != &authorSettings_)
    {
        authorSettings_ = settings;
        // A foreign request REPLACES the standing one, so it is a new generation
        // like any other replacement. Both call sites today pass authorSettings_
        // itself and never reach this, but the guard exists for the other case,
        // and a replacement that left the generation alone is exactly how a
        // panel comes to report one sound's answer under another's card.
        issueAuthorSettingsGeneration();
    }

    auto* arr = settings.getArray();
    if (arr != nullptr)
      for (const auto& e : *arr)
      {
        juce::RangedAudioParameter* prm = nullptr;
        float target = 0.0f;
        if (! resolveAuthorSetting(e, prm, target)) continue;
        const auto id = e.getProperty("id", juce::var()).toString();

        AuthorSetParam rec;
        rec.id     = id;
        rec.before = prm->convertFrom0to1(prm->getValue());
        setParam(parameters, id, target);
        rec.appliedNorm = prm->getValue();   // read BACK: what actually stands there
        authorSetParams_.push_back(rec);

        // What the panel reports, taken from AFTER the write rather than from
        // the reply that asked for it. Every line the resolver refuses is one
        // the backend passed and this side still would not write, and each of
        // them would otherwise be shown as landed.
        applied.add(authorShelfName(id.toRawUTF8(), *prm)
                    + "  " + prm->getCurrentValueAsText());
      }

    // The station's live half, and the one signal that says it changed. Set on
    // every path, including the empty one: an authoring that asked for nothing
    // has to erase the previous sound's lines rather than leave them standing.
    authorAppliedLines_ = applied;
    ++authorSettingsRevision_;
    return applied;
}

void T5ynthProcessor::setCsoundControls(const LroControls& c, bool applyValues)
{
    csoundControls_ = c;
    ++csoundControlsRevision_;

    if (! applyValues)
        return;

    // Every one of the twelve, not only the declared ones. A knob left over
    // from the previous instrument would otherwise keep the position the player
    // had put it in and feed it to a body that means something entirely
    // different by that channel — the new sound would not be the sound the
    // author described, and nothing on screen would say why. Undeclared
    // channels go back to 0.5, which is what the orchestra head gives them.
    // The layer LEVELS are deliberately not in this reset: they are the
    // player's balance between the parts, a mixer and not a description of the
    // sound, so a new instrument does not seize them.
    for (const auto* id : kLroKnobIds)
    {
        float target = 0.5f;
        for (const auto& k : c.knobs)
            if (k.paramId == id)
            {
                target = k.value;
                break;
            }
        setParam(parameters, id, target);
    }
}

// ═══════════════════════════════════════════════════════════════════
// HF boost — two-band high shelf to compensate VAE decoder rolloff
// ═══════════════════════════════════════════════════════════════════

void T5ynthProcessor::applyHfBoost(juce::AudioBuffer<float>& buffer, double sampleRate)
{
    auto shelf1 = juce::dsp::IIR::Coefficients<float>::makeHighShelf(
        sampleRate, 4000.0, 0.6, juce::Decibels::decibelsToGain(3.0f));
    auto shelf2 = juce::dsp::IIR::Coefficients<float>::makeHighShelf(
        sampleRate, 10000.0, 0.6, juce::Decibels::decibelsToGain(4.5f));

    juce::dsp::IIR::Filter<float> f1, f2;
    f1.coefficients = shelf1;
    f2.coefficients = shelf2;

    for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
    {
        f1.reset();
        f2.reset();
        auto* data = buffer.getWritePointer(ch);
        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            data[i] = f1.processSample(data[i]);
            data[i] = f2.processSample(data[i]);
        }
    }
}

// ═══════════════════════════════════════════════════════════════════
// Rumble filter — 2nd-order Butterworth HP at 25 Hz
// Removes DC offset and sub-bass rumble from VAE decoder output
// ═══════════════════════════════════════════════════════════════════

void T5ynthProcessor::applyRumbleFilter(juce::AudioBuffer<float>& buffer, double sampleRate)
{
    auto hp = juce::dsp::IIR::Coefficients<float>::makeHighPass(sampleRate, 25.0, 0.707);
    juce::dsp::IIR::Filter<float> f;
    f.coefficients = hp;

    for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
    {
        f.reset();
        auto* data = buffer.getWritePointer(ch);
        for (int i = 0; i < buffer.getNumSamples(); ++i)
            data[i] = f.processSample(data[i]);
    }
}

juce::String T5ynthProcessor::exportJsonPreset() const
{
    announcePendingParamChanges();
    auto* p = const_cast<juce::AudioProcessorValueTreeState*>(&parameters);
    auto get = [&](const juce::String& id) -> float {
        auto* val = p->getRawParameterValue(id);
        jassert(val != nullptr); // fires in debug if PID is missing
        return val ? val->load() : 0.0f;
    };
    // Every integer-valued parameter (a step count, a choice index) arrives
    // here as a float, and a float carrying an integer is not always exactly
    // that integer: an AudioParameterInt/Choice that nothing has written yet
    // holds whatever its NORMALISED default converts back to, and inf_steps
    // sits at 7.9999995 in a freshly opened session. static_cast<int> truncated
    // that to 7, so a save recorded a value the parameter did not hold, and
    // reloading it moved the parameter. Round instead.
    //
    // Measured 2026-08-05 over all 120 int and choice parameters: inf_steps is
    // the only one that currently lands off-integer, and nothing downstream
    // reads it — the request forces the selected model's own step count at the
    // generation choke point (PromptPanel::…, "the request never trusts it").
    // So this is the export telling the truth about the parameter, not an
    // audible fix. It is done for all 67 casts because the conversion is wrong
    // for every one of them, not because inf_steps is special.
    auto getInt = [&](const juce::String& id) { return juce::roundToInt(get(id)); };

    juce::DynamicObject::Ptr root = new juce::DynamicObject();
    root->setProperty("version", 1);
    root->setProperty("name", "T5ynth Export");
    root->setProperty("timestamp", juce::Time::getCurrentTime().toISO8601(true));

    // Synth params
    juce::DynamicObject::Ptr synth = new juce::DynamicObject();
    synth->setProperty("promptA", ""); // prompts are GUI-only, not in APVTS
    synth->setProperty("promptB", "");
    synth->setProperty("alpha", get(PID::genAlpha));
    synth->setProperty("magnitude", get(PID::genMagnitude));
    synth->setProperty("noise", get(PID::genNoise));
    synth->setProperty("axesAmount", get(PID::genAxesAmount));
    synth->setProperty("resynth", get(PID::resynthAmount));
    synth->setProperty("velAmt", get(PID::velAmt));   // global velocity→peak amount
    // Re-Prompt (semantic loop): stance + coupling, saved as KEY strings so the
    // enum order can change without breaking presets. A preset saved before
    // Re-Prompt existed lacks both -> choiceFromKey("") -> 0 -> stance Off on load.
    synth->setProperty("repromptStance",
                       choiceToKey(getInt(PID::repromptStance), RepromptStance::kEntries));
    synth->setProperty("repromptCoupling",
                       choiceToKey(getInt(PID::repromptCoupling), RepromptCoupling::kEntries));
    synth->setProperty("resynthSource",
                       choiceToKey(getInt(PID::resynthSource), ResynthSource::kEntries));
    synth->setProperty("duration", get(PID::genDuration));
    synth->setProperty("startPosition", get(PID::genStart));
    synth->setProperty("steps", getInt(PID::infSteps));
    synth->setProperty("cfg", get(PID::genCfg));
    synth->setProperty("seed", getInt(PID::genSeed));
    synth->setProperty("model", lastModel);
    synth->setProperty("hfBoost", get(PID::genHfBoost) > 0.5f);
    // Modality epoch + authoring app version (v2.5.0+). A LEGACY preset (loaded
    // versionless, then re-saved) must stay versionless so it keeps the old routing,
    // so we OMIT both fields when legacy — absence is the switch (see importJsonPreset
    // and _native_modality_prefix in the backend).
    if (currentModalityEpoch_ != kLegacyModalityEpoch)
    {
        synth->setProperty("modalityEpoch", currentModalityEpoch_);
        synth->setProperty("appVersion", juce::String(ProjectInfo::versionString));
    }
    // Calibration epoch is unconditional (independent of the modality-legacy switch):
    // a fresh save is always at the current calibration, so a load→re-save never
    // re-migrates already-migrated values.
    synth->setProperty("calibEpoch", Calibration::kEpoch);
    root->setProperty("synth", synth.get());

    // Engine
    juce::DynamicObject::Ptr engine = new juce::DynamicObject();
    engine->setProperty("mode", choiceToKey(getInt(PID::engineMode), EngineMode::kEntries));
    // voiceCount and tuning are part of the engine config (polyphony + the
    // tuning table the VoiceManager applies). Both are in
    // MainPanel::kMainSnapshotParamIds so per-snapshot save round-trips
    // them, but they used to be omitted from the main preset JSON --
    // saving a preset with "12 voices / Maqam" would silently reset to
    // the APVTS defaults (8 voices / 12-TET) on reload.
    engine->setProperty("voiceCount", choiceToKey(getInt(PID::voiceCount), VoiceCount::kEntries));
    // NOT lcoSetsParams (BJ, 2026-07-30). It looked like part of the patch's
    // character and is not: the sound this file describes is fully in the values
    // it already carries — the cutoff and the envelope routings an authoring set
    // are saved like any others, and load back identically whether or not the
    // switch travels. What the switch decides is the NEXT authoring: whether it
    // may reach into the player's controls. That is authority over work not yet
    // done, and a file — least of all one from someone else — does not get to
    // grant it. It also made the switch unusable as the A/B it is, since every
    // preset load stamped it back down.
    engine->setProperty("tuning",     choiceToKey(getInt(PID::tuning),     TuningType::kEntries));
    engine->setProperty("loopMode", choiceToKey(getInt(PID::loopMode), LoopMode::kEntries));
    engine->setProperty("loopStartFrac", static_cast<double>(masterSampler.getLoopStart()));
    engine->setProperty("loopEndFrac", static_cast<double>(masterSampler.getLoopEnd()));
    engine->setProperty("startPosFrac", static_cast<double>(masterSampler.getStartPos()));
    engine->setProperty("wtExtractStart", static_cast<double>(masterSampler.getWtExtractStart()));
    engine->setProperty("wtExtractEnd", static_cast<double>(masterSampler.getWtExtractEnd()));
    engine->setProperty("pointsLocked", masterSampler.getPointsLocked());
    engine->setProperty("crossfadeMs", get(PID::crossfadeMs));
    engine->setProperty(PID::normalize, get(PID::normalize) > 0.5f);
    engine->setProperty("loopOptimize", choiceToKey(getInt(PID::loopOptimize), LoopOptimize::kEntries));
    // Csound orchestra (Phase 5, SPEC_phase4_5_csound_llm_preset.md): only
    // written when the engine is actually in Csound mode, mirroring the
    // modality-epoch "absence is the switch" convention above — a preset
    // saved in any other engine mode carries no csound_orchestra/csound_
    // reading at all, so an OLDER T5ynth build loading it sees exactly the
    // same JSON shape it always has. The orchestra TEXT is read from
    // csoundPendingOrchestraText_ (empty = built-in), NOT from the currently-
    // ACTIVE CsoundEngine's orchestraText() (adversarial-review finding,
    // post-implementation): csoundActiveIdx_ only flips at the END of a
    // post-bake crossfade, but requestCsoundOrchestra() writes
    // csoundPendingOrchestraText_ synchronously, in lockstep with
    // PromptPanel's setCsoundReading() call right after it (see
    // triggerDcoBake's completion lambda) — reading the active engine
    // instead would pair the OLD orchestra with the NEW reading for any Save
    // that lands inside that fade window (or before the very first bootstrap
    // compile has even started). Once the fade settles both sources agree
    // (the active engine's compiled text catches up to what was pending), so
    // this is a strict improvement with no behavior change in the settled
    // state. Locked because csoundPendingOrchestraText_ is written under
    // csoundRequestMutex_ from requestCsoundOrchestra(), which may run on
    // a different thread than this (const, but the mutex is `mutable`) call.
    if (getInt(PID::engineMode) == static_cast<int>(EngineMode::Csound))
    {
        juce::String pendingOrchestraText;
        {
            std::lock_guard<std::mutex> lock(csoundRequestMutex_);
            pendingOrchestraText = csoundPendingOrchestraText_;
        }
        engine->setProperty("csound_orchestra", pendingOrchestraText);
        engine->setProperty("csound_prompt", csoundPrompt_);
        engine->setProperty("csound_reading", csoundReading_);
        engine->setProperty("csound_params_text", csoundParamsText_);
        // What each of the twelve lro_p* parameters MEANS in this instrument —
        // the library parameters its body kept. Structured, not a text blob:
        // the panel reads it straight, and only backend/lco_write.py ever reads
        // a parameter line out of Csound.
        // Layers count as content here even with no knob at all: a body that
        // kept no library line still has its `kvolN` mix, and dropping the
        // block would take its levels off the panel on reload.
        if (! csoundControls_.isEmpty() || ! csoundControls_.layers.empty())
            engine->setProperty("csound_controls", csoundControls_.toVar());
        // …and WHERE each of them stands. `csound_controls` carries only what a
        // knob MEANS; the positions live in the twelve lro_p* parameters, and
        // this payload is a hand-written list, so until now a saved preset came
        // back with the right slider names under the player's hand and the
        // author's starting values behind them. The three layer levels are here
        // for the same reason. Written unconditionally: a value the player moved
        // on an orchestra that declared no knob for it is still their setting.
        {
            juce::DynamicObject::Ptr knobs = new juce::DynamicObject();
            for (const auto* id : kLroKnobIds)
                knobs->setProperty(id, get(id));
            for (const auto* id : kLroLevelIds)
                knobs->setProperty(id, get(id));
            engine->setProperty("csound_knob_values", knobs.get());
        }
    }
    root->setProperty("engine", engine.get());

    // Modulation: every envelope in kEnvPIDs (amp + ENV 2..5)
    juce::DynamicObject::Ptr modObj = new juce::DynamicObject();
    juce::Array<juce::var> envArr;
    for (int i = 0; i < kNumEnvPIDs; ++i)
    {
        const auto& ep = kEnvPIDs[i];
        juce::DynamicObject::Ptr env = new juce::DynamicObject();
        env->setProperty("attackMs", get(ep.attack));
        env->setProperty("decayMs", get(ep.decay));
        env->setProperty("sustain", get(ep.sustain));
        env->setProperty("releaseMs", get(ep.release));
        env->setProperty("amount", get(ep.amount));
        env->setProperty("target", envTargetToString(getInt(ep.target)));
        env->setProperty("loop", get(ep.loop) > 0.5f);
        // The three per-stage curves are no longer choice indices, so the
        // round-instead-of-truncate rule that governs every other integer
        // parameter in this export does not reach them: they are the bend
        // itself now, written as a float beside its readable name.
        env->setProperty("attackCurve", curveBendToString(get(ep.attackCurve)));
        env->setProperty("decayCurve", curveBendToString(get(ep.decayCurve)));
        env->setProperty("releaseCurve", curveBendToString(get(ep.releaseCurve)));
        env->setProperty("attackBend", get(ep.attackCurve));
        env->setProperty("decayBend", get(ep.decayCurve));
        env->setProperty("releaseBend", get(ep.releaseCurve));
        env->setProperty("attackVelSens", get(ep.attackVelSens));
        env->setProperty("decayVelSens", get(ep.decayVelSens));
        env->setProperty("releaseVelSens", get(ep.releaseVelSens));
        envArr.add(env.get());
    }
    modObj->setProperty("envs", envArr);

    // Modulation: 3 LFOs
    juce::Array<juce::var> lfoArr;
    for (int i = 0; i < 3; ++i)
    {
        const auto& lp = kLfoPIDs[i];
        juce::DynamicObject::Ptr lfo = new juce::DynamicObject();
        lfo->setProperty("rate", get(lp.rate));
        lfo->setProperty("depth", get(lp.depth));
        lfo->setProperty("waveform", lfoWaveToString(getInt(lp.wave)));
        lfo->setProperty("target", lfoTargetToString(getInt(lp.target)));
        lfo->setProperty("mode", lfoModeToString(getInt(lp.mode)));
        lfo->setProperty("clockMode", clockModeToString(getInt(lp.clockMode)));
        lfo->setProperty("clockDivision", clockDivisionToString(getInt(lp.clockDivision)));
        lfoArr.add(lfo.get());
    }
    modObj->setProperty("lfos", lfoArr);

    // MIDI aftertouch routing: one bipolar amount per target, keyed by target
    // key. (Superseded the old single-select target + global amount; pre-existing
    // presets are migrated on load.) Saved in the main preset JSON as well as
    // MainPanel::kMainSnapshotParamIds, so a routed preset reloads intact.
    juce::DynamicObject::Ptr aftertouch = new juce::DynamicObject();
    for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
        aftertouch->setProperty(AftertouchTarget::kEntries[t].key, get(kAftertouchAmtPid[t]));
    modObj->setProperty("aftertouch", aftertouch.get());

    // Which axis drives each of those amounts (ExprSource) — a sibling block
    // rather than a second field inside the one above, because that one is keyed
    // by target and a target cannot carry two values. Stored as the source's KEY
    // string, like every other choice in a .t5p, so the enum's order is free to
    // grow without re-pointing a saved routing.
    juce::DynamicObject::Ptr exprSrc = new juce::DynamicObject();
    for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
    {
        const int src = juce::jlimit(0, ExprSource::kCount - 1,
                                     juce::roundToInt(get(kExprSrcPid[t])));
        exprSrc->setProperty(AftertouchTarget::kEntries[t].key,
                             juce::String(ExprSource::kEntries[src].key));
    }
    modObj->setProperty("exprSource", exprSrc.get());

    root->setProperty("modulation", modObj.get());

    // Drift LFOs
    juce::Array<juce::var> driftArr;
    for (int i = 0; i < 3; ++i)
    {
        const auto& dp = kDriftPIDs[i];
        juce::DynamicObject::Ptr d = new juce::DynamicObject();
        d->setProperty("rate", get(dp.rate));
        d->setProperty("depth", get(dp.depth));
        d->setProperty("waveform", driftWaveToString(getInt(dp.wave)));
        d->setProperty("target", driftTargetToString(getInt(dp.target)));
        d->setProperty("clockMode", clockModeToString(getInt(dp.clockMode)));
        d->setProperty("clockDivision", driftDivisionToString(getInt(dp.clockDivision)));
        driftArr.add(d.get());
    }
    root->setProperty("driftLfos", driftArr);
    root->setProperty("driftEnabled", get(PID::driftEnabled) > 0.5f);
    root->setProperty("driftCrossfade", get(PID::driftCrossfade));
    root->setProperty("regenMode", choiceToKey(getInt(PID::driftRegen), DriftRegen::kEntries));
    root->setProperty("cacheAsync", get(PID::cacheAsync) > 0.5f);

    // Wavetable + Noise
    juce::DynamicObject::Ptr wt = new juce::DynamicObject();
    wt->setProperty("scan", get(PID::oscScan));
    wt->setProperty("octaveShift", choiceToKey(getInt(PID::oscOctave), OscOctave::kEntries));
    wt->setProperty("noiseLevel", get(PID::noiseLevel));
    wt->setProperty("noiseType", choiceToKey(getInt(PID::noiseType), NoiseKind::kEntries));
    wt->setProperty("frames", choiceToKey(getInt(PID::wtFrames), WtFrames::kEntries));
    wt->setProperty("smooth", get(PID::wtSmooth) > 0.5f);
    wt->setProperty("autoScan", get(PID::wtAutoScan) > 0.5f);
    root->setProperty("wavetable", wt.get());

    // LCO/DCO bake — prompt, both readings, A/B balance and the router's own
    // Re-Prompt stance. Written only when a bake snapshot exists (see
    // setLcoBakeSnapshot); its absence is the "not an LCO preset" fallback
    // for both legacy files and a session that never touched LCO. Frame data
    // (A's baked strip, B's additive stations) is patched in by
    // PresetFormat::saveToFile, which alone has access to a fresh
    // snapshotLevel0Frames()/snapshotAdditiveBank() read.
    if (hasLcoBakeSnapshot())
    {
        juce::DynamicObject::Ptr lco = new juce::DynamicObject();
        lco->setProperty("prompt", lcoPrompt_);
        lco->setProperty("readingA", lcoReadingA_);
        lco->setProperty("readingB", lcoReadingB_);
        lco->setProperty("motionRateHz", static_cast<double>(lcoMotionRateHz_));
        lco->setProperty("oscAHasContent", lcoOscAHasContent_);
        lco->setProperty("gainA", static_cast<double>(lcoGainA_));
        lco->setProperty("oscBHasContent", lcoOscBHasContent_);
        lco->setProperty("gainB", static_cast<double>(lcoGainB_));
        lco->setProperty("repromptStance",
                         choiceToKey(getInt(PID::dcoRepromptStance), RepromptStance::kEntries));
        root->setProperty("lco", lco.get());
    }

    // Granular
    juce::DynamicObject::Ptr freeze = new juce::DynamicObject();
    freeze->setProperty("texture", choiceToKey(getInt(PID::freezeTexture),
                                               FreezeTexture::kEntries));
    freeze->setProperty("stereo", get(PID::freezeStereo));
    root->setProperty("freeze", freeze.get());

    // Effects
    juce::DynamicObject::Ptr fx = new juce::DynamicObject();
    fx->setProperty("delayType", choiceToKey(getInt(PID::delayType), DelayType::kEntries));
    fx->setProperty("delayTimeMs", get(PID::delayTime));
    fx->setProperty("delayFeedback", get(PID::delayFeedback));
    fx->setProperty("delayMix", get(PID::delayMix));
    fx->setProperty("delayDamp", get(PID::delayDamp));
    fx->setProperty("delayClockMode",
                    clockModeToString(getInt(PID::delayClockMode)));
    fx->setProperty("delayClockDivision",
                    clockDivisionToString(getInt(PID::delayClockDivision)));
    fx->setProperty("distOn", get(PID::fxDistOn) > 0.5f);
    fx->setProperty("chorusOn", get(PID::fxChorusOn) > 0.5f);
    fx->setProperty("phaserOn", get(PID::fxPhaserOn) > 0.5f);
    fx->setProperty("tremOn", get(PID::fxTremOn) > 0.5f);
    fx->setProperty("distDrive", get(PID::fxDistDrive));
    fx->setProperty("distMix", get(PID::fxDistMix));
    fx->setProperty("tremRate", get(PID::fxTremRate));
    fx->setProperty("tremAmt", get(PID::fxTremDepth));
    fx->setProperty("tremStereo", get(PID::fxTremStereo));
    fx->setProperty("tremWave",
                    choiceToKey(getInt(PID::fxTremWave), TremWave::kEntries));
    fx->setProperty("chorusRate", get(PID::fxChorusRate));
    fx->setProperty("chorusAmt", get(PID::fxChorusDepth));
    fx->setProperty("chorusMix", get(PID::fxChorusMix));
    fx->setProperty("phaserRate", get(PID::fxPhaserRate));
    fx->setProperty("phaserAmt", get(PID::fxPhaserDepth));
    fx->setProperty("phaserFeedback", get(PID::fxPhaserFeedback));
    fx->setProperty("phaserMix", get(PID::fxPhaserMix));
    fx->setProperty("reverbType", choiceToKey(getInt(PID::reverbType), ReverbType::kEntries));
    fx->setProperty("reverbMix", get(PID::reverbMix));
    fx->setProperty("algoRoom", get(PID::algoRoom));
    fx->setProperty("algoDamping", get(PID::algoDamping));
    fx->setProperty("algoWidth", get(PID::algoWidth));
    // Limiter
    fx->setProperty("limiterThreshold", get(PID::limiterThresh));
    fx->setProperty("limiterRelease", get(PID::limiterRelease));
    root->setProperty("effects", fx.get());

    // Filter — store NORMALIZED cutoff (0-1), not Hz
    juce::DynamicObject::Ptr filt = new juce::DynamicObject();
    int ftRaw = getInt(PID::filterType);
    filt->setProperty("enabled", ftRaw > 0);
    filt->setProperty("type", filterTypeToString(ftRaw));
    filt->setProperty("slope", filterSlopeToString(getInt(PID::filterSlope)));
    filt->setProperty("cutoff", cutoffHzToNorm(get(PID::filterCutoff)));
    filt->setProperty("resonance", get(PID::filterResonance));
    filt->setProperty("mix", get(PID::filterMix));
    filt->setProperty("kbdTrack", get(PID::filterKbdTrack));
    filt->setProperty("drive", get(PID::filterDrive));
    filt->setProperty("driveOs", filterDriveOsToString(getInt(PID::filterDriveOs)));
    filt->setProperty("algorithm", filterAlgorithmToString(getInt(PID::filterAlgorithm)));
    filt->setProperty("warpStyle", filterWarpStyleToString(getInt(PID::filterWarpStyle)));
    root->setProperty("filter", filt.get());

    // Sequencer
    juce::DynamicObject::Ptr seq = new juce::DynamicObject();
    seq->setProperty("enabled", get(PID::seqRunning) > 0.5f);
    seq->setProperty("bpm", get(PID::seqBpm));
    int stepCount = getInt(PID::seqSteps);
    seq->setProperty("stepCount", stepCount);
    juce::Array<juce::var> stepArr;
    for (int i = 0; i < stepCount; ++i)
    {
        const auto& step = stepSequencer.getStep(i);
        juce::DynamicObject::Ptr s = new juce::DynamicObject();
        s->setProperty("active", step.enabled);
        s->setProperty("semitone", step.note - 60); // MIDI → semitone offset from C3
        s->setProperty("velocity", static_cast<double>(step.velocity));
        s->setProperty("gate", static_cast<double>(step.gate));
        // bindMode is authoritative (0=off,1=bind,2=glide); keep the legacy "bind"
        // bool so older builds still load these presets as instant binds.
        s->setProperty("bindMode", static_cast<int>(step.bindMode));
        s->setProperty("bind", step.bindMode != T5ynthStepSequencer::BindMode::Off);
        juce::Array<juce::var> oneShots;
        for (int slot = 0; slot < T5ynthStepSequencer::ONE_SHOT_SLOTS; ++slot)
        {
            juce::DynamicObject::Ptr shot = new juce::DynamicObject();
            shot->setProperty("mode", static_cast<int>(step.oneShotModes[static_cast<size_t>(slot)]));
            shot->setProperty("hasSample", hasSequencerOneShotSample(i, slot));
            oneShots.add(shot.get());
        }
        s->setProperty("oneShots", oneShots);
        stepArr.add(s.get());
    }
    seq->setProperty("steps", stepArr);
    seq->setProperty("octaveShift", choiceToKey(getInt(PID::seqOctave), SeqOctave::kEntries));
    seq->setProperty("division", choiceToKey(getInt(PID::seqDivision), SeqDivision::kEntries));
    seq->setProperty("glideTime", get(PID::seqGlideTime));
    seq->setProperty("gate", get(PID::seqGate));
    seq->setProperty("shuffle", get(PID::seqShuffle));
    seq->setProperty("scaleRoot", choiceToKey(getInt(PID::scaleRoot), ScaleRoot::kEntries));
    seq->setProperty("scaleType", choiceToKey(getInt(PID::scaleType), ScaleType::kEntries));
    seq->setProperty("engine", choiceToKey(getInt(PID::seqEngine), SeqEngine::kEntries));
    root->setProperty("sequencer", seq.get());

    // Arpeggiator — new v3 format stores pattern as a single key
    // (ArpMode::Off is "off", replacing the old `enabled` bool + pattern).
    juce::DynamicObject::Ptr arp = new juce::DynamicObject();
    arp->setProperty("pattern", choiceToKey(getInt(PID::arpMode), ArpMode::kEntries));
    arp->setProperty("rate", choiceToKey(getInt(PID::arpRate), ArpRate::kEntries));
    arp->setProperty("octaveRange", getInt(PID::arpOctaves));
    root->setProperty("arpeggiator", arp.get());

    // Generative sequencer
    juce::DynamicObject::Ptr genSeq = new juce::DynamicObject();
    // sequencer.engine is the engine; "enabled" stays for readers that
    // predate it (Gen on or off).
    genSeq->setProperty("enabled", getInt(PID::seqEngine) == SeqEngine::Gen);
    genSeq->setProperty("steps", getInt(PID::genSteps));
    genSeq->setProperty("pulses", getInt(PID::genPulses));
    genSeq->setProperty("rotation", getInt(PID::genRotation));
    genSeq->setProperty("mutation", get(PID::genMutation));
    genSeq->setProperty("range", choiceToKey(getInt(PID::genRange), GenRange::kEntries));
    genSeq->setProperty("fixSteps",    get(PID::genFixSteps) > 0.5f);
    genSeq->setProperty("fixPulses",   get(PID::genFixPulses) > 0.5f);
    genSeq->setProperty("fixRotation", get(PID::genFixRotation) > 0.5f);
    genSeq->setProperty("fixMutation", get(PID::genFixMutation) > 0.5f);

    // Inter-strand coordination (added 2026-07-16, was never persisted before)
    genSeq->setProperty("coordination",
                        choiceToKey(getInt(PID::genCoordinationMode),
                                    CoordinationMode::kEntries));
    genSeq->setProperty("coordinationCap", getInt(PID::genCoordinationCap));

    // Shared pitch field
    juce::DynamicObject::Ptr field = new juce::DynamicObject();
    field->setProperty("mode",     choiceToKey(getInt(PID::genFieldMode),  FieldMode::kEntries));
    field->setProperty("rate",     getInt(PID::genFieldRate));
    field->setProperty("centerPc", getInt(PID::genFieldCenterPc));
    field->setProperty("pivot",    choiceToKey(getInt(PID::genFieldPivot), FieldPivot::kEntries));
    genSeq->setProperty("pitchField", field.get());

    // Strand 0 extras (Euclidean params already serialised above under top-level keys)
    juce::DynamicObject::Ptr strand0 = new juce::DynamicObject();
    strand0->setProperty("role",      choiceToKey(getInt(PID::genRole),    StrandRole::kEntries));
    strand0->setProperty("octave",    getInt(PID::genOctave));
    strand0->setProperty("divMult",   choiceToKey(getInt(PID::genDivMult), StrandDivMult::kEntries));
    strand0->setProperty("dominance", get(PID::genDominance));
    genSeq->setProperty("strand0", strand0.get());

    // Strands 2..5 full state
    struct StrandIds {
        const char* enable;  const char* role;    const char* octave;  const char* divMult;
        const char* dominance; const char* velocity; const char* steps; const char* pulses;  const char* rotation;
        const char* mutation; const char* fS;     const char* fP;      const char* fR;      const char* fM;
    };
    static const StrandIds kExtras[4] = {
        { PID::gen2Enable, PID::gen2Role, PID::gen2Octave, PID::gen2DivMult,
          PID::gen2Dominance, PID::gen2Velocity, PID::gen2Steps, PID::gen2Pulses, PID::gen2Rotation,
          PID::gen2Mutation, PID::gen2FixSteps, PID::gen2FixPulses, PID::gen2FixRotation, PID::gen2FixMutation },
        { PID::gen3Enable, PID::gen3Role, PID::gen3Octave, PID::gen3DivMult,
          PID::gen3Dominance, PID::gen3Velocity, PID::gen3Steps, PID::gen3Pulses, PID::gen3Rotation,
          PID::gen3Mutation, PID::gen3FixSteps, PID::gen3FixPulses, PID::gen3FixRotation, PID::gen3FixMutation },
        { PID::gen4Enable, PID::gen4Role, PID::gen4Octave, PID::gen4DivMult,
          PID::gen4Dominance, PID::gen4Velocity, PID::gen4Steps, PID::gen4Pulses, PID::gen4Rotation,
          PID::gen4Mutation, PID::gen4FixSteps, PID::gen4FixPulses, PID::gen4FixRotation, PID::gen4FixMutation },
        { PID::gen5Enable, PID::gen5Role, PID::gen5Octave, PID::gen5DivMult,
          PID::gen5Dominance, PID::gen5Velocity, PID::gen5Steps, PID::gen5Pulses, PID::gen5Rotation,
          PID::gen5Mutation, PID::gen5FixSteps, PID::gen5FixPulses, PID::gen5FixRotation, PID::gen5FixMutation }
    };
    static const char* kExtraKeys[4] = { "strand2", "strand3", "strand4", "strand5" };
    for (int i = 0; i < 4; ++i)
    {
        const auto& ids = kExtras[i];
        juce::DynamicObject::Ptr sn = new juce::DynamicObject();
        sn->setProperty("enabled",     get(ids.enable) > 0.5f);
        sn->setProperty("role",        choiceToKey(getInt(ids.role),    StrandRole::kEntries));
        sn->setProperty("octave",      getInt(ids.octave));
        sn->setProperty("divMult",     choiceToKey(getInt(ids.divMult), StrandDivMult::kEntries));
        sn->setProperty("dominance",   get(ids.dominance));
        sn->setProperty("velocity",    get(ids.velocity));
        sn->setProperty("steps",       getInt(ids.steps));
        sn->setProperty("pulses",      getInt(ids.pulses));
        sn->setProperty("rotation",    getInt(ids.rotation));
        sn->setProperty("mutation",    get(ids.mutation));
        sn->setProperty("fixSteps",    get(ids.fS) > 0.5f);
        sn->setProperty("fixPulses",   get(ids.fP) > 0.5f);
        sn->setProperty("fixRotation", get(ids.fR) > 0.5f);
        sn->setProperty("fixMutation", get(ids.fM) > 0.5f);
        genSeq->setProperty(kExtraKeys[i], sn.get());
    }

    root->setProperty("generativeSeq", genSeq.get());

    // Phrase sequencer (docs/PHRASE_SEQ_CONCEPT.md): what all parts share, and
    // each part's own values and motif under "parts". The shown part's stand
    // beside the shared ones too, under the keys of the one-part sequencer:
    // v3.2.0-beta.0 reads those and plays that part.
    juce::DynamicObject::Ptr phrase = new juce::DynamicObject();
    const int shownPart = getPhraseShownPart();
    auto writePart = [&](juce::DynamicObject& obj, int part)
    {
        const auto& ids = PID::phrParts[part];
        obj.setProperty("layer",     choiceToKey(getInt(ids.layer), PhrLayer::kEntries));
        obj.setProperty("slide",     get(ids.slide));
        obj.setProperty("len",       choiceToKey(getInt(ids.len),   PhrLen::kEntries));
        obj.setProperty("pulses",    getInt(ids.pulses));
        obj.setProperty("rotation",  getInt(ids.rotation));
        obj.setProperty("variation", get(ids.variation));
        obj.setProperty("evolve",    get(ids.evolve));
        obj.setProperty("octave",    choiceToKey(getInt(ids.octave), SeqOctave::kEntries));
        obj.setProperty("velocity",  get(ids.velocity));
        obj.setProperty("motif",     phraseMotifToVar(phraseParts.part(part).getStoredMotif()));
    };
    phrase->setProperty("part",      choiceToKey(shownPart,                 PhrPart::kEntries));
    phrase->setProperty("harmony",   choiceToKey(getInt(PID::phrHarm),      PhrHarm::kEntries));
    phrase->setProperty("chord1",    choiceToKey(getInt(PID::phrChord1),    PhrChord::kEntries));
    phrase->setProperty("chord2",    choiceToKey(getInt(PID::phrChord2),    PhrChord::kEntries));
    phrase->setProperty("chord3",    choiceToKey(getInt(PID::phrChord3),    PhrChord::kEntries));
    phrase->setProperty("chord4",    choiceToKey(getInt(PID::phrChord4),    PhrChord::kEntries));
    phrase->setProperty("chordB1",   choiceToKey(getInt(PID::phrChordB1),   PhrChord::kEntries));
    phrase->setProperty("chordB2",   choiceToKey(getInt(PID::phrChordB2),   PhrChord::kEntries));
    phrase->setProperty("chordB3",   choiceToKey(getInt(PID::phrChordB3),   PhrChord::kEntries));
    phrase->setProperty("chordB4",   choiceToKey(getInt(PID::phrChordB4),   PhrChord::kEntries));
    phrase->setProperty("chordRate", choiceToKey(getInt(PID::phrChordRate), PhrChordRate::kEntries));
    for (const auto& tone : PhrExt::kTones)
        phrase->setProperty(tone.key, get(tone.id) > 0.5f);
    phrase->setProperty("bars",      choiceToKey(getInt(PID::phrBars),      PhrBars::kEntries));
    phrase->setProperty("form",      choiceToKey(getInt(PID::phrForm),      PhrForm::kEntries));
    writePart(*phrase, shownPart);
    juce::DynamicObject::Ptr phraseOwn = new juce::DynamicObject();
    for (int i = 0; i < PhrPart::kCount; ++i)
    {
        // Never switched on: the reader restores it so. Its velocity can have
        // been set all the same, by automation, and does not make it used.
        const bool used = isPhrasePartUsed(i);
        const auto* velocity = parameters.getParameter(PID::phrParts[i].velocity);
        if (! used && juce::approximatelyEqual(velocity->getValue(), velocity->getDefaultValue()))
            continue;
        juce::DynamicObject::Ptr one = new juce::DynamicObject();
        one->setProperty("on", get(PID::phrParts[i].on) > 0.5f);
        writePart(*one, i);
        if (! used)
            one->setProperty("used", false);
        phraseOwn->setProperty(PhrPart::kEntries[i].key, one.get());
    }
    phrase->setProperty("parts", phraseOwn.get());
    if (const int arp = phraseParts.getArpPart(); arp >= 0)
        phrase->setProperty("arpPart", choiceToKey(arp, PhrPart::kEntries));
    root->setProperty("phraseSeq", phrase.get());

    // CC bindings — sparse: only write entries that have a param assigned, each with the
    // device it was learned from ("xl" = the Launch Control XL, "other" = any other).
    // Old presets that lack this key default to no bindings on load.
    juce::Array<juce::var> ccArr;
    {
        const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
        auto addTable = [&ccArr](const std::array<CcMapping, 128>& table, const char* device)
        {
            for (int cc = 0; cc < 128; ++cc)
            {
                const auto& m = table[static_cast<size_t>(cc)];
                if (m.paramId.isEmpty()) continue;
                juce::DynamicObject::Ptr entry = new juce::DynamicObject();
                entry->setProperty("cc",     cc);
                entry->setProperty("param",  m.paramId);
                entry->setProperty("min",    static_cast<double>(m.minNorm));
                entry->setProperty("max",    static_cast<double>(m.maxNorm));
                entry->setProperty("device", juce::String(device));
                ccArr.add(entry.get());
            }
        };
        addTable(ccMappings_, "other");
        addTable(xlLearned_,  "xl");
    }
    root->setProperty("ccMappings", ccArr);

    return juce::JSON::toString(root.get(), true);
}

void T5ynthProcessor::resetParametersToDefaults()
{
    // Init is a load like a preset import: the engine switch it causes is not
    // the user's, so it carries nothing over.
    SeqTransferHold seqTransferHold(*this);
    for (auto* param : getParameters())
        if (param != nullptr)
            param->setValueNotifyingHost(param->getDefaultValue());
    // And like a preset without a phrase block, it replaces the phrase motif
    // with the empty record, which the seed and the parameters fill, and ends
    // its Undo, in every part: the patch before Init does not play on in it.
    clearPhraseMotifs();
}

void T5ynthProcessor::importLegacyXmlPreset(const juce::ValueTree& state)
{
    // A load like a JSON preset import: the dump predates seq_engine, so the
    // engine goes to Step, and that switch is not the user's.
    SeqTransferHold seqTransferHold(*this);
    announcePendingParamChanges();
    parameters.replaceState(state);
    // It predates the phrase sequencer too: as a JSON preset without a phrase
    // block, its load sets the phrase parameters to their defaults and the
    // motifs to the empty record, which the seed and the parameters fill.
    clearPhraseMotifs();
}

bool T5ynthProcessor::importJsonPreset(const juce::String& json)
{
    // Suppresses the per-param ParamEvent flood every setParam() call below would
    // otherwise generate; any early return below (parse failure) cancels silently
    // via the guard's destructor, no marker logged for a load that never happened.
    BulkParamLoadGuard eventLogGuard(*this);
    // An engine switch the import causes carries no pattern over: the preset
    // brings its own.
    SeqTransferHold seqTransferHold(*this);

    auto parsed = juce::JSON::parse(json);
    if (!parsed.isObject()) return false;

    auto* root = parsed.getDynamicObject();
    if (!root) return false;
    const bool importingSequencePattern = root->getProperty("kind").toString() == "t5seq";

    // Calibration epoch the file was authored under (ABSENT = 0 = pre-calibration).
    // Stored values authored under older DSP full-scales are rescaled as they are
    // read (Calibration::migrateScalar) so the preset sounds identical.
    int fileCalibEpoch = 0;
    if (auto* synth = root->getProperty("synth").getDynamicObject())
        fileCalibEpoch = synth->hasProperty("calibEpoch")
                             ? static_cast<int>(synth->getProperty("calibEpoch")) : 0;

    // ── Synth params ──
    if (auto* synth = root->getProperty("synth").getDynamicObject())
    {
        setParamFromJson(parameters, PID::genAlpha, synth, "alpha");
        // Magnitude scales the conditioning the whole oscillator exists to
        // drive; its default is 1.0, and an absent key used to land on 0 —
        // i.e. no conditioning at all, the model's own prior.
        setParamFromJson(parameters, PID::genMagnitude, synth, "magnitude");
        setParamFromJson(parameters, PID::genNoise, synth, "noise");
        if (synth->hasProperty("axesAmount"))
            setParam(parameters, PID::genAxesAmount, static_cast<float>(synth->getProperty("axesAmount")));
        // resynth's layout default is 0 (off), so absence lands on off either
        // way: a preset saved before Resynth existed resets the slider to off
        // on load, as a preset's full state should.
        setParamFromJson(parameters, PID::resynthAmount, synth, "resynth");
        // velAmt default is 1.0 (full velocity→peak). A preset saved before VEL AMT
        // existed lacks the property; treat absence as 1.0 so old patches regain full
        // velocity response (the chosen "1.0 global"), not silence-on-soft-notes 0.
        setParam(parameters, PID::velAmt,
                 synth->hasProperty("velAmt") ? static_cast<float>(synth->getProperty("velAmt")) : 1.0f);
        // Re-Prompt: restore BOTH the stance and the coupling — a preset is a full
        // patch, and a self-listening "machine" preset (a stance + a non-Manual
        // cadence + Resynth) cannot reproduce without the stance that drives the
        // prompt-rewriting loop. Forcing the stance Off here was the "Re-Prompt mode
        // is not saved" bug. Safety is preserved by CADENCE, not by nuking the stance:
        // Manual cadence never auto-runs a restored stance (pollDriftRegen early-outs
        // in Manual — the old "fires even in Manual" claim was fixed); a non-Manual
        // cadence DOES resume the loop on load, which is the whole point of loading
        // such a patch (and mirrors the Resynth loop, which already resumes on load).
        // loadPresetData resets the per-session loop runtime (loopEngaged_/seed) so the
        // restored stance re-captures the just-loaded prompts on its first step. The
        // DAW host-state path (setStateInformation) STILL forces the stance Off — a
        // host re-opening a project is a passive load that must not render unbidden.
        // An older .t5p missing the keys -> the layout default, which for all
        // three is index 0 -> Off / B-only / Internal, restoring the original
        // behaviour so old presets load correctly.
        setChoiceParamFromJson(parameters, PID::repromptStance, synth, "repromptStance",
                               RepromptStance::kEntries);
        setChoiceParamFromJson(parameters, PID::repromptCoupling, synth, "repromptCoupling",
                               RepromptCoupling::kEntries);
        setChoiceParamFromJson(parameters, PID::resynthSource, synth, "resynthSource",
                               ResynthSource::kEntries);
        // duration (3 s), steps (8), cfg (1.0) and seed all have non-zero
        // defaults; absence used to mean a 0-second, 0-step generation.
        setParamFromJson(parameters, PID::genDuration, synth, "duration");
        setParamFromJson(parameters, PID::genStart, synth, "startPosition");
        setParamFromJson(parameters, PID::infSteps, synth, "steps",
                         [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
        setParamFromJson(parameters, PID::genCfg, synth, "cfg");
        setParamFromJson(parameters, PID::genSeed, synth, "seed",
                         [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
        if (synth->hasProperty("hfBoost"))
            setParam(parameters, PID::genHfBoost, static_cast<bool>(synth->getProperty("hfBoost")) ? 1.0f : 0.0f);
        // Modality epoch (v2.5.0+): which TrackType-routing behaviour this preset was
        // authored under. ABSENT = legacy (pre-2.5.0) -> the backend keeps the old
        // Music/SFX-only prefixes. (A partial .t5seq has no synth block, so this whole
        // reader is skipped and the live epoch is left untouched.)
        currentModalityEpoch_ = synth->hasProperty("modalityEpoch")
            ? static_cast<int>(synth->getProperty("modalityEpoch"))
            : kLegacyModalityEpoch;
    }

    // ── Engine ──
    if (auto* engine = root->getProperty("engine").getDynamicObject())
    {
        // A preset is a different patch: what the last authoring borrowed from
        // the PREVIOUS one is no longer anybody's to give back, and flipping the
        // switch on this patch must not fetch it either. Every engine, not only
        // a Csound one — a neural preset replaces the patch just as completely.
        // The record is DROPPED rather than released: the file's own values are
        // about to be written over every one of these knobs anyway, and putting
        // the previous patch's values back first would only be a detour.
        dropAuthorSettings();
        setChoiceParamFromJson(parameters, PID::engineMode, engine, "mode", EngineMode::kEntries);
        // Old .t5p files predate voiceCount / tuning being saved; guard
        // with hasProperty so they keep loading with their previous
        // (now-default) polyphony and tuning instead of being rejected.
        if (engine->hasProperty("voiceCount"))
            setParam(parameters, PID::voiceCount,
                     static_cast<float>(choiceFromKey(engine->getProperty("voiceCount").toString(), VoiceCount::kEntries)));
        // KNOBS (`lcoSetsParams`) is deliberately NOT read, and no longer
        // written — see the matching note in exportJsonPreset. It is the
        // player's standing permission for the NEXT authoring, not a property of
        // this sound, and it stays where they left it no matter what a file
        // says. Presets written in the few hours the field existed still carry
        // it; it is ignored. What this replaces, and why it matters: the field
        // used to be read like every sound parameter, absent-means-default, and
        // since not one shipped preset carried it (the switch was a day newer
        // than all of them) every single preset load silently revoked the
        // permission. Measured 2026-07-29 — BJ switched it on, loaded a preset,
        // and the next authoring went out with no shelf at all, which is why the
        // whole feature looked broken.
        if (engine->hasProperty("tuning"))
            setParam(parameters, PID::tuning,
                     static_cast<float>(choiceFromKey(engine->getProperty("tuning").toString(), TuningType::kEntries)));
        setChoiceParamFromJson(parameters, PID::loopMode, engine, "loopMode", LoopMode::kEntries);

        // Restore P1/P2/P3 directly — the explicit pointsLocked flag gates
        // auto-bracketing in loadGeneratedAudio so no pending-apply dance is
        // needed. Older v3 presets without the flag default to unlocked.
        // The three markers are not APVTS parameters, so their fallbacks are
        // SamplePlayer's own declared values — P2 = 0, P3 = 1, P1 = 0, i.e. the
        // whole buffer. Notably P3: an absent loopEndFrac used to ask for 0,
        // which the pair clamp opens to loopStart + 0.01, a sliver one
        // hundredth of the buffer wide.
        //
        // Measured 2026-08-05, before the pair went in as a pair: 10 of the 46
        // presets in the shipped bank and 31 of the 148 on this machine loaded
        // a different window depending on what came before them, most with
        // pointsLocked set, so loadGeneratedAudio never re-bracketed and
        // corrected it. Guard: tools/test_preset_loop_window_order.cpp.
        //
        // Every value is read BEFORE the lock is taken. Each hasProperty() and
        // getProperty() builds a juce::Identifier from a char literal, which
        // takes the global StringPool's CriticalSection and may allocate, and
        // this lock is the one the audio callback needs — same rule the CC
        // block at the end of this function states for getParameter().
        const float loopStartFrac  = jsonFloatOr(engine, "loopStartFrac", 0.0f);
        const float loopEndFrac    = jsonFloatOr(engine, "loopEndFrac", 1.0f);
        const float startPosFrac   = jsonFloatOr(engine, "startPosFrac", 0.0f);
        const bool  haveWtExtract  = engine->hasProperty("wtExtractStart");
        const float wtExtractStart = jsonFloatOr(engine, "wtExtractStart", 0.0f);
        const float wtExtractEnd   = jsonFloatOr(engine, "wtExtractEnd", 1.0f);
        const bool  pointsLocked   = static_cast<bool>(engine->getProperty("pointsLocked"));
        {
            const juce::ScopedLock sl (getCallbackLock());
            // As a PAIR: setLoopStart clamps against whatever loop END is live,
            // so a preset whose region sits entirely to the right of the one
            // currently loaded had its start silently pulled back to the old
            // end — the region a preset played then depended on the preset
            // before it.
            masterSampler.setLoopRegion(loopStartFrac, loopEndFrac);
            masterSampler.setStartPos(startPosFrac);
            // WT extraction region (fallback to P2/P3 for presets without it).
            // Read BACK from the sampler, not from the locals above: a pair
            // that is degenerate in the FILE (end below start + 1%) still gets
            // opened up, so the pair that landed is not always the pair named.
            if (haveWtExtract)
            {
                masterSampler.setWtExtractStart(wtExtractStart);
                masterSampler.setWtExtractEnd(wtExtractEnd);
            }
            else
            {
                masterSampler.setWtExtractStart(masterSampler.getLoopStart());
                masterSampler.setWtExtractEnd(masterSampler.getLoopEnd());
            }
            masterSampler.setPointsLocked(pointsLocked);
        }
        // crossfadeMs defaults to 150 and normalize to ON; absence used to mean
        // a 0 ms loop crossfade and normalisation silently switched off.
        setParamFromJson(parameters, PID::crossfadeMs, engine, "crossfadeMs");
        setBoolParamFromJson(parameters, PID::normalize, engine, PID::normalize);
        setChoiceParamFromJson(parameters, PID::loopOptimize, engine, "loopOptimize",
                               LoopOptimize::kEntries);

        // Csound orchestra (Phase 5, SPEC_phase4_5_csound_llm_preset.md).
        // Ordering: the engineMode setParam() just above already fired
        // parameterChanged() SYNCHRONOUSLY (setValueNotifyingHost is
        // synchronous) when the file was saved in Csound mode, which flags
        // csoundWantsPrepare_ and asks paramHandoff_ for the async update — but
        // that only queues handleAsyncUpdate, it does not run it inline. requestCsoundOrchestra()
        // below queues its OWN swap request (bumping
        // csoundSwapRequestGeneration_) regardless of engine mode — it does not
        // gate on PID::engineMode at all, only handleAsyncUpdate's bootstrap
        // branch does — so calling it here, before handleAsyncUpdate has ever
        // run for this load, is safe and race-free: by the time
        // handleAsyncUpdate finally runs (message thread, shortly after this
        // synchronous import returns), the bootstrap guard added in Phase 5
        // (csoundSwapRequestGeneration_ != csoundSwapStartedGeneration_) sees
        // this request already queued and skips the built-in bootstrap
        // entirely, going straight to the swap-compile path. Since the active
        // Csound engine slot is virtually never already isReady() at this
        // point (a fresh instance, or an instance that was in a different
        // engine mode before this load), that path's instant-adopt branch
        // compiles the restored orchestra directly into the live slot with no
        // audible fade — exactly the "no ready active engine -> instant adopt"
        // case the spec calls for. A preset saved in a NON-Csound mode omits
        // both properties (see exportJsonPreset), so hasProperty guards the
        // whole thing off for every other engine.
        if (engine->hasProperty("csound_orchestra"))
        {
            requestCsoundOrchestra(engine->getProperty("csound_orchestra").toString());
            setCsoundPrompt(engine->hasProperty("csound_prompt")
                                 ? engine->getProperty("csound_prompt").toString()
                                 : juce::String());
            setCsoundReading(engine->hasProperty("csound_reading")
                                 ? engine->getProperty("csound_reading").toString()
                                 : juce::String());
            setCsoundParamsText(engine->hasProperty("csound_params_text")
                                 ? engine->getProperty("csound_params_text").toString()
                                 : juce::String());
            // WHERE the file says its knobs stand decides which source is right,
            // and the two blocks are not one contract: `csound_controls` is what
            // each knob MEANS and has been written since the knobs existed;
            // `csound_knob_values` is where the player left them and is new. A
            // file with both is the player's patch and the values below are the
            // truth. A file with only the names — every LRO preset written
            // before this — has its positions nowhere else, so the AUTHOR's
            // starting values, which travel inside `csound_controls`, are the
            // truth, and `applyValues` fetches them. Reading neither would leave
            // the twelve wherever the previous patch left them and play the
            // saved instrument at a stranger's settings.
            const bool haveValues = engine->hasProperty("csound_knob_values");
            setCsoundControls(LroControls::fromVar(
                engine->getProperty("csound_controls")), /*applyValues=*/! haveValues);
            if (auto* kv = engine->getProperty("csound_knob_values").getDynamicObject())
            {
                auto restore = [&](const char* id)
                {
                    const auto v = kv->getProperty(id);
                    if (! v.isVoid())
                        setParam(parameters, id, static_cast<float>(static_cast<double>(v)));
                };
                for (const auto* id : kLroKnobIds)  restore(id);
                for (const auto* id : kLroLevelIds) restore(id);
            }
            else
            {
                // The layer levels are the one thing `setCsoundControls` cannot
                // supply, because no author ever declared them — they are the
                // player's mix. A file that does not carry them was saved when
                // nothing did, so unity is the state it was saved in. Without
                // this they keep the previous patch's positions and silently
                // scale a loaded preset — a Level left at 0.2 is 14 dB down on
                // an instrument whose panel, for the same old file, shows no
                // fader to find it with.
                for (const auto* id : kLroLevelIds)
                    setParamToLayoutDefault(parameters, id);
            }
        }
    }

    // ── Modulation ──
    // What the file carries, so the slots it does NOT carry can be defaulted
    // below. importJsonPreset does not reset the APVTS first, so anything left
    // unwritten keeps the PREVIOUSLY loaded patch's routing — a modulation slot
    // silently driving a preset that never asked for it. The gates below are
    // outside the "modulation" / "driftLfos" tests on purpose: a file missing
    // the whole block must clear those slots too, not inherit them.
    // Per slot, not a count: a file may carry a malformed entry in the middle of
    // an otherwise good array, and that slot must be defaulted like a missing
    // one rather than counted as carried.
    bool envWritten[kNumEnvPIDs] = {};
    bool lfoWritten[kNumLfoPIDs] = {};
    bool driftWritten[kNumDriftPIDs] = {};
    bool fileHasAftertouch = false;
    // Whether a file that predates expression sources had a RAISED pitch
    // amount. It decides which half of what such a file did survives on the
    // Pitch row - see the source loop below and Calibration epoch 10.
    bool legacyPitchAmtRaised = false;
    if (auto* mod = root->getProperty("modulation").getDynamicObject())
    {
        auto* envsArr = mod->getProperty("envs").getArray();
        if (envsArr)
        {
            for (int i = 0; i < std::min(kNumEnvPIDs, envsArr->size()); ++i)
            {
                auto* env = (*envsArr)[i].getDynamicObject();
                if (!env) continue;   // malformed entry: leave it to the fill below
                envWritten[i] = true;
                const auto& ep = kEnvPIDs[i];
                // Resolve the env's target up front: the cutoff-bus migration
                // rescales a filter-targeted env's amount (target-conditional), and
                // the same value sets the target param below.
                const int envTarget = env->hasProperty("target")
                    ? envTargetFromString(env->getProperty("target").toString())
                    : (i == 0 ? EnvTarget::DCA : EnvTarget::None);
                // An entry that carries SOME stage keys and not others is a
                // half-written envelope, not a zeroed one: D/S/R and Amt all
                // have non-zero defaults (amp 200/0.1/180, mod 2500/0.1/4000,
                // Amt 1.0 on every envelope), and Amt 0 on the amp envelope is
                // a patch that makes no sound.
                setParamFromJson(parameters, ep.attack, env, "attackMs");
                setParamFromJson(parameters, ep.decay, env, "decayMs");
                setParamFromJson(parameters, ep.sustain, env, "sustain");
                setParamFromJson(parameters, ep.release, env, "releaseMs");
                setParamFromJson(parameters, ep.amount, env, "amount",
                                 [&](const juce::var& v) {
                                     return Calibration::migrateScalarCond(ep.amount,
                                         static_cast<float>(v), fileCalibEpoch, envTarget);
                                 });
                setBoolParamFromJson(parameters, ep.loop, env, "loop");
                // Velocity sensitivity = signed per-stage A/D/R TIME only.
                // Any "sustainVelSens" from older presets (velocity→peak) is
                // intentionally ignored — peak is Amt's job now. Legacy format:
                // a single "velSens" (0..1) + per-stage A/D/R vel *modes*
                // (off/+/-) → A/D/R velSens = sign(mode) * velSens (sustain dropped).
                if (env->hasProperty("attackVelSens"))
                {
                    setParam(parameters, ep.attackVelSens,  static_cast<float>(env->getProperty("attackVelSens")));
                    setParam(parameters, ep.decayVelSens,   static_cast<float>(env->getProperty("decayVelSens")));
                    setParam(parameters, ep.releaseVelSens, static_cast<float>(env->getProperty("releaseVelSens")));
                }
                else if (env->hasProperty("velSens"))
                {
                    const float legacyVs = static_cast<float>(env->getProperty("velSens"));
                    auto signFromMode = [](int m) -> float {
                        return m == EnvVelTimeMode::Positive ?  1.0f
                             : m == EnvVelTimeMode::Negative ? -1.0f : 0.0f;
                    };
                    const int aMode = env->hasProperty("attackVelMode")
                        ? envVelTimeModeFromString(env->getProperty("attackVelMode").toString()) : EnvVelTimeMode::Off;
                    const int dMode = env->hasProperty("decayVelMode")
                        ? envVelTimeModeFromString(env->getProperty("decayVelMode").toString()) : EnvVelTimeMode::Off;
                    const int rMode = env->hasProperty("releaseVelMode")
                        ? envVelTimeModeFromString(env->getProperty("releaseVelMode").toString()) : EnvVelTimeMode::Off;
                    setParam(parameters, ep.attackVelSens,  signFromMode(aMode) * legacyVs);
                    setParam(parameters, ep.decayVelSens,   signFromMode(dMode) * legacyVs);
                    setParam(parameters, ep.releaseVelSens, signFromMode(rMode) * legacyVs);
                }
                // Exact bend if the file carries one, else the named anchor the
                // key stands for. A file written before the bend existed only
                // ever held one of the five anchors, so the key IS the exact
                // value there — no epoch needed on this surface.
                auto applyBend = [&](const char* pid, const char* bendKey, const char* curveKey)
                {
                    if (env->hasProperty(bendKey))
                        setParam(parameters, pid, static_cast<float>((double) env->getProperty(bendKey)));
                    else if (env->hasProperty(curveKey))
                        setParam(parameters, pid,
                                 curveBendFromString(env->getProperty(curveKey).toString()));
                };
                applyBend(ep.attackCurve,  "attackBend",  "attackCurve");
                applyBend(ep.decayCurve,   "decayBend",   "decayCurve");
                applyBend(ep.releaseCurve, "releaseBend", "releaseCurve");
                setParam(parameters, ep.target, static_cast<float>(envTarget));
            }
        }

        auto* lfosArr = mod->getProperty("lfos").getArray();
        if (lfosArr)
        {
            for (int i = 0; i < std::min(kNumLfoPIDs, lfosArr->size()); ++i)
            {
                auto* lfo = (*lfosArr)[i].getDynamicObject();
                if (!lfo) continue;   // malformed entry: leave it to the fill below
                lfoWritten[i] = true;
                const auto& lp = kLfoPIDs[i];
                // Resolved once: the depth migration is target-conditional, and
                // it has to see the SAME target the target parameter gets. When
                // the key is absent that is the layout's default, not index 0 —
                // the two agree for all three LFOs today, and would part company
                // the moment a target default moved.
                const int lfoTarget = lfo->hasProperty("target")
                    ? lfoTargetFromString(lfo->getProperty("target").toString())
                    : layoutDefaultIntOf(parameters, lp.target);
                // Rate defaults differ per LFO (2.0 / 0.5 / 0.2 Hz) and the
                // LFO 2 waveform default is triangle, not the first entry —
                // absence has to reach the layout, not index 0 / 0 Hz.
                setParamFromJson(parameters, lp.rate, lfo, "rate");
                setParamFromJson(parameters, lp.depth, lfo, "depth",
                                 [&](const juce::var& v) {
                                     return Calibration::migrateScalarCond(lp.depth,
                                         static_cast<float>(v), fileCalibEpoch, lfoTarget);
                                 });
                setChoiceParamFromJson(parameters, lp.wave, lfo, "waveform", lfoWaveFromString);
                setChoiceParamFromJson(parameters, lp.target, lfo, "target", lfoTargetFromString);
                setChoiceParamFromJson(parameters, lp.mode, lfo, "mode", lfoModeFromString);
                // Pre-v1.7 presets have no clock fields — default to Off / 1/4
                // explicitly so the previous session's clock state cannot stick.
                setParam(parameters, lp.clockMode, lfo->hasProperty("clockMode")
                    ? static_cast<float>(clockModeFromString(lfo->getProperty("clockMode").toString()))
                    : static_cast<float>(ClockMode::Off));
                setParam(parameters, lp.clockDivision, lfo->hasProperty("clockDivision")
                    ? static_cast<float>(clockDivisionFromString(lfo->getProperty("clockDivision").toString()))
                    : static_cast<float>(ClockDivision::D1_4));
            }
        }

        // MIDI aftertouch routing. New format: one bipolar amount per target
        // keyed by target key. Legacy format (single-select target + global
        // amount) is migrated onto the selected target's per-target amount.
        // hasProperty-gated so older .t5p files keep loading at their previous
        // routing instead of being rejected.
        if (auto* at = mod->getProperty("aftertouch").getDynamicObject())
        {
            fileHasAftertouch = true;
            // The file's aftertouch block fully determines aftertouch routing:
            // a target the file does NOT mention is set to 0, never left where
            // the previously loaded preset put it. Without that, a target added
            // after a preset was written (ENV4/5 Sustain) survives every load of
            // the entire shipped bank, silently modulating the next patch.
            bool perTarget = false;
            for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
                if (at->hasProperty(AftertouchTarget::kEntries[t].key)) { perTarget = true; break; }
            if (perTarget)
                for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
                {
                    const float amt = at->hasProperty(AftertouchTarget::kEntries[t].key)
                        ? Calibration::migrateScalar(kAftertouchAmtPid[t],
                              static_cast<float>(at->getProperty(AftertouchTarget::kEntries[t].key)),
                              fileCalibEpoch)
                        : 0.0f;
                    setParam(parameters, kAftertouchAmtPid[t], amt);
                    if (t == AftertouchTarget::Pitch)
                        legacyPitchAmtRaised = std::abs(amt) >= kAftertouchAmtEpsilon;
                }
            if (! perTarget)
            {
                // Legacy single-select: clear every target FIRST, then migrate
                // the one the file names. Without the clear, a legacy block
                // (20 of the shipped presets carry target "none") would set
                // fileHasAftertouch and then write nothing, so the previous
                // patch's pressure routing would survive the load — exactly
                // what the per-target branch above exists to prevent.
                for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
                    setParam(parameters, kAftertouchAmtPid[t], 0.0f);

                const int t = choiceFromKey(at->getProperty("target").toString(), AftertouchTarget::kEntries);
                if (at->hasProperty("target")
                    && t >= AftertouchTarget::LFO1Depth && t <= AftertouchTarget::NoiseLevel)
                {
                    const float amt = Calibration::migrateScalar(kAftertouchAmtPid[t],
                        at->hasProperty("amount") ? static_cast<float>(at->getProperty("amount")) : 0.0f,
                        fileCalibEpoch);
                    setParam(parameters, kAftertouchAmtPid[t], amt);
                    // Which way the Pitch row falls back below depends on this.
                    if (t == AftertouchTarget::Pitch)
                        legacyPitchAmtRaised = std::abs(amt) >= kAftertouchAmtEpsilon;
                }
            }

            // The axis each of those amounts is driven by. Same rule as the
            // amounts: the file's block fully determines the routing, and a
            // target it does not name falls back rather than keeping what the
            // last preset left there.
            //
            // WHERE it falls back to depends on whether the file knew about
            // sources at all. A file with NO block predates them: every amount
            // in it was written to mean pressure, so pressure is what it gets --
            // ExprSource::kLegacy, not the fresh-patch default, which for most
            // rows is None and would silence a routing the file plainly meant.
            // A file that HAS the block and merely omits a key is hand-edited or
            // newer; there the row's own default is the honest answer.
            auto* es = mod->getProperty("exprSource").getDynamicObject();
            for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
            {
                // No block at all means the file predates sources: kLegacy.
                // PITCH is the exception, and the amount decides which way,
                // because the two things such a file did cannot both survive on
                // one row. At rest - which is every shipped preset - the only
                // thing there was to lose is the per-note bend, so X. RAISED,
                // the player deliberately dialled a pressure-to-pitch depth,
                // and that is the half worth keeping: kLegacy. See epoch 10.
                int src = ExprSource::kLegacy;
                if (es != nullptr)
                    src = ExprSource::defaultFor(t);
                else if (t == AftertouchTarget::Pitch && ! legacyPitchAmtRaised)
                    src = ExprSource::X;
                if (es != nullptr && es->hasProperty(AftertouchTarget::kEntries[t].key))
                {
                    // choiceFromKey returns 0 for "no match" as well as for a
                    // real hit on entry 0, which every other table it serves can
                    // live with because entry 0 is their none/off hole. This
                    // table's entry 0 is VELOCITY — the one source that does not
                    // move during a note — so an unknown key (a newer file, a
                    // hand edit, a non-string value) would silently freeze that
                    // target. Read the key back to tell the two apart.
                    const juce::String key = es->getProperty(AftertouchTarget::kEntries[t].key).toString();
                    const int k = choiceFromKey(key, ExprSource::kEntries);
                    if (k >= 0 && k < ExprSource::kCount && key == ExprSource::kEntries[k].key)
                        src = k;
                    // Calibration epoch 10, on THIS surface too. Sources landed
                    // while the epoch was 9 and Pitch defaulted to None, so
                    // every .t5p written between the two - the standalone's own
                    // session buffer among them - carries "pitch": "off" under
                    // epoch 9. That used to mean "nothing MODULATES the pitch"
                    // while the per-note bend played regardless; unmigrated it
                    // now reads as "the bend is off", and the instrument comes
                    // up with lateral finger travel doing nothing. The stored
                    // ValueTrees go through Calibration::migrateValueTree for
                    // this; the JSON has no such pass and needs the rule here.
                    if (t == AftertouchTarget::Pitch && fileCalibEpoch < 10
                        && src == ExprSource::None)
                    {
                        src = ExprSource::X;
                        // ...and the amount goes with it. Raised beside an
                        // "off" source it did nothing; carried across it would
                        // drive the pitch bus on top of the bend this row now
                        // switches on. Same pair migrateValueTree writes.
                        if (legacyPitchAmtRaised)
                            setParam(parameters, kAftertouchAmtPid[AftertouchTarget::Pitch], 0.0f);
                    }
                }
                setParam(parameters, kExprSrcPid[t], static_cast<float>(src));
            }
        }
    }

    // A .t5seq carries only sequencer/arp/generative and is loaded ON TOP of the
    // live patch — for it, "the file does not carry a modulation slot" means
    // "not mine to touch", not "clear it". Same reasoning as the two existing
    // importingSequencePattern gates further down.
    if (! importingSequencePattern)
    {
        // Envelope 0 is the amp envelope and has different defaults; a file
        // missing even that one is broken, so it is left alone rather than reset.
        for (int i = 1; i < kNumEnvPIDs; ++i)
            if (! envWritten[i])
                for (const char* id : kEnvPIDs[i].all())
                    setParamToLayoutDefault(parameters, id);

        for (int i = 0; i < kNumLfoPIDs; ++i)
            if (! lfoWritten[i])
                for (const char* id : kLfoPIDs[i].all())
                    setParamToLayoutDefault(parameters, id);

        if (! fileHasAftertouch)
            for (int t = AftertouchTarget::LFO1Depth; t < AftertouchTarget::kCount; ++t)
            {
                setParam(parameters, kAftertouchAmtPid[t], 0.0f);
                setParam(parameters, kExprSrcPid[t], static_cast<float>(ExprSource::defaultFor(t)));
            }
    }

    // ── Drift LFOs ──
    auto* driftArr = root->getProperty("driftLfos").getArray();
    if (driftArr)
    {
        for (int i = 0; i < std::min(kNumDriftPIDs, driftArr->size()); ++i)
        {
            auto* d = (*driftArr)[i].getDynamicObject();
            if (!d) continue;   // malformed entry: leave it to the fill below
            driftWritten[i] = true;
            const auto& dp = kDriftPIDs[i];
            // Same as the LFO block: the depth migration must see the target
            // the target parameter actually gets, layout default included.
            const int driftTarget = d->hasProperty("target")
                ? driftTargetFromString(d->getProperty("target").toString())
                : layoutDefaultIntOf(parameters, dp.target);
            setParamFromJson(parameters, dp.rate, d, "rate");   // default 0.25 Hz, not 0
            setParamFromJson(parameters, dp.depth, d, "depth",
                             [&](const juce::var& v) {
                                 return Calibration::migrateScalarCond(dp.depth,
                                     static_cast<float>(v), fileCalibEpoch, driftTarget);
                             });
            setChoiceParamFromJson(parameters, dp.wave, d, "waveform", driftWaveFromString);
            setChoiceParamFromJson(parameters, dp.target, d, "target", driftTargetFromString);
            setParam(parameters, dp.clockMode, d->hasProperty("clockMode")
                ? static_cast<float>(clockModeFromString(d->getProperty("clockMode").toString()))
                : static_cast<float>(ClockMode::Off));
            setParam(parameters, dp.clockDivision, d->hasProperty("clockDivision")
                ? static_cast<float>(driftDivisionFromString(d->getProperty("clockDivision").toString()))
                : static_cast<float>(DriftDivision::D2_1));
        }
    }
    if (! importingSequencePattern)
        for (int i = 0; i < kNumDriftPIDs; ++i)
            if (! driftWritten[i])
                for (const char* id : kDriftPIDs[i].all())
                    setParamToLayoutDefault(parameters, id);

    // Same law for the three loose drift params, and for the same reason: a key
    // the file does not carry means "layout default", never "the void var's
    // zero". Regen XFade is the one this actually bit — none of the presets
    // written before the exporter learned these keys carries driftCrossfade, so
    // every one of them was landing on 0 ms, and a 0 ms Regen XFade turns the
    // held-note follow into the hard swap the platform invariant forbids.
    if (! importingSequencePattern)
    {
        setBoolParamFromJson(parameters, PID::driftEnabled, root, "driftEnabled");
        setParamFromJson(parameters, PID::driftCrossfade, root, "driftCrossfade");
        setChoiceParamFromJson(parameters, PID::driftRegen, root, "regenMode", DriftRegen::kEntries);
        setBoolParamFromJson(parameters, PID::cacheAsync, root, "cacheAsync");
    }

    // ── Wavetable + Noise ──
    if (auto* wt = root->getProperty("wavetable").getDynamicObject())
    {
        setParamFromJson(parameters, PID::oscScan, wt, "scan");
        // Three of these have a default that is NOT the first entry: octave 0
        // is index 2 (index 0 is -2 octaves), 256 frames is index 3 (index 0
        // is 32), and smoothing is on. An absent key used to transpose the
        // oscillator two octaves down and drop it to the coarsest table.
        setChoiceParamFromJson(parameters, PID::oscOctave, wt, "octaveShift", OscOctave::kEntries);
        setParamFromJson(parameters, PID::noiseLevel, wt, "noiseLevel");
        setChoiceParamFromJson(parameters, PID::noiseType, wt, "noiseType", NoiseKind::kEntries);
        setChoiceParamFromJson(parameters, PID::wtFrames, wt, "frames", WtFrames::kEntries);
        setBoolParamFromJson(parameters, PID::wtSmooth, wt, "smooth");
        bool autoScan = wt->hasProperty("autoScan") ? static_cast<bool>(wt->getProperty("autoScan")) : true;
        setParam(parameters, PID::wtAutoScan, autoScan ? 1.0f : 0.0f);
    }
    // LCO/DCO bake metadata — the frame/station payload itself is restored by
    // PresetFormat::loadFromFile's caller (it alone has the FLAC blob cursor);
    // this only restores the text/balance/stance fields. Absence = not an LCO
    // preset, leaves the cached bake snapshot untouched (cleared already by
    // BulkParamLoadGuard's normal param flow, nothing else to do).
    if (auto* lco = root->getProperty("lco").getDynamicObject())
    {
        // The two gains are not APVTS parameters; their fallback is the
        // processor's own declared unity (PluginProcessor.h:676), because an
        // lco block without them would otherwise bake both oscillators silent.
        setLcoBakeSnapshot(lco->getProperty("prompt").toString(),
                           lco->getProperty("readingA").toString(),
                           lco->getProperty("readingB").toString(),
                           jsonFloatOr(lco, "motionRateHz", 0.0f),
                           static_cast<bool>(lco->getProperty("oscAHasContent")),
                           jsonFloatOr(lco, "gainA", 1.0f),
                           static_cast<bool>(lco->getProperty("oscBHasContent")),
                           jsonFloatOr(lco, "gainB", 1.0f));
        setChoiceParamFromJson(parameters, PID::dcoRepromptStance, lco, "repromptStance",
                               RepromptStance::kEntries);
    }
    if (auto* freeze = root->getProperty("freeze").getDynamicObject())
    {
        // Silk is index 1, so an absent texture used to select Hold.
        setChoiceParamFromJson(parameters, PID::freezeTexture, freeze, "texture",
                               FreezeTexture::kEntries);
        setParamFromJson(parameters, PID::freezeStereo, freeze, "stereo");
    }

    // ── Effects ──
    if (auto* fx = root->getProperty("effects").getDynamicObject())
    {
        // Back-compat: the retired 2-head "tape2" mode folds into the single
        // "Tape" (3-head, key "tape3") — remap so old presets don't fall back to
        // Off (choiceFromKey returns 0 for an unknown key).
        juce::String delayTypeKey = fx->getProperty("delayType").toString();
        if (delayTypeKey == "tape2") delayTypeKey = "tape3";
        // Absent still has to reach the layout rather than index 0 — the two
        // agree today, and the point of saying so here is that they need not.
        const int delayTypeIdx = fx->hasProperty("delayType")
            ? choiceFromKey(delayTypeKey, DelayType::kEntries)
            : layoutDefaultIntOf(parameters, PID::delayType);
        setParam(parameters, PID::delayType, static_cast<float>(delayTypeIdx));
        setParamFromJson(parameters, PID::delayTime, fx, "delayTimeMs");
        setParamFromJson(parameters, PID::delayFeedback, fx, "delayFeedback");
        // Epoch 5: the mix LAW changed, and how it changed depends on which delay
        // voicing the file selected — hence the type index rather than a factor.
        // Absent = the layout's 0.3, unmigrated: there is no stored value to
        // rescale, and a default is already expressed in today's law.
        setParamFromJson(parameters, PID::delayMix, fx, "delayMix",
                         [&](const juce::var& v) {
                             return Calibration::migrateMixScalar(PID::delayMix,
                                 static_cast<float>(v), fileCalibEpoch, delayTypeIdx);
                         });
        setParamFromJson(parameters, PID::delayDamp, fx, "delayDamp");
        setParam(parameters, PID::delayClockMode, fx->hasProperty("delayClockMode")
            ? static_cast<float>(clockModeFromString(fx->getProperty("delayClockMode").toString()))
            : static_cast<float>(ClockMode::Off));
        setParam(parameters, PID::delayClockDivision, fx->hasProperty("delayClockDivision")
            ? static_cast<float>(clockDivisionFromString(fx->getProperty("delayClockDivision").toString()))
            : static_cast<float>(ClockDivision::D1_4));
        const int reverbTypeIdx = fx->hasProperty("reverbType")
            ? choiceFromKey(fx->getProperty("reverbType").toString(), ReverbType::kEntries)
            : layoutDefaultIntOf(parameters, PID::reverbType);
        setParam(parameters, PID::reverbType, static_cast<float>(reverbTypeIdx));
        // Epoch 5: Algo and Plate had DIFFERENT old laws (squared vs linear) and
        // different old path gains, so the remap needs the reverb type.
        setParamFromJson(parameters, PID::reverbMix, fx, "reverbMix",
                         [&](const juce::var& v) {
                             return Calibration::migrateMixScalar(PID::reverbMix,
                                 static_cast<float>(v), fileCalibEpoch, reverbTypeIdx);
                         });
        setParamFromJson(parameters, PID::algoRoom, fx, "algoRoom");
        setParamFromJson(parameters, PID::algoDamping, fx, "algoDamping");
        setParamFromJson(parameters, PID::algoWidth, fx, "algoWidth");
        // The threshold's default is -3 dB and it now drives the static output
        // gain (outputGainForThreshold), so a file without the key used to load
        // 0 dB and play 3 dB quieter than the patch it describes. This is the
        // site the whole class was found through.
        setParamFromJson(parameters, PID::limiterThresh, fx, "limiterThreshold");
        setParamFromJson(parameters, PID::limiterRelease, fx, "limiterRelease");

        // The amplifier chain. `importJsonPreset` deliberately does not reset the
        // APVTS first, so a key that is not read here does not fall back to its
        // default — it KEEPS whatever the previous patch left, and the chain
        // becomes a sticky global that survives every load. Every one of these
        // twelve therefore falls back explicitly, and to the same value the
        // parameter layout declares, so a file written before today loads the
        // chain OFF rather than inheriting it.
        const auto fxOr = [&fx](const char* key, float fallback)
        {
            return fx->hasProperty(key) ? static_cast<float>(fx->getProperty(key))
                                        : fallback;
        };
        // The four bypasses fall back to ON, which is what a file without them
        // was: their OFF state has always been a mix or depth of 0, and those
        // are restored below from the file's own values.
        setParam(parameters, PID::fxDistOn,         fxOr("distOn", 1.0f));
        setParam(parameters, PID::fxChorusOn,       fxOr("chorusOn", 1.0f));
        setParam(parameters, PID::fxPhaserOn,       fxOr("phaserOn", 1.0f));
        setParam(parameters, PID::fxTremOn,         fxOr("tremOn", 1.0f));
        setParam(parameters, PID::fxDistDrive,      fxOr("distDrive", 0.0f));
        setParam(parameters, PID::fxDistMix,        fxOr("distMix", 0.0f));
        setParam(parameters, PID::fxTremRate,       fxOr("tremRate", 5.5f));
        setParam(parameters, PID::fxTremDepth,      fxOr("tremAmt", 0.0f));
        setParam(parameters, PID::fxTremStereo,     fxOr("tremStereo", 0.0f));
        // A file without it was a sine, which is index 0 — and choiceFromKey
        // returns 0 for an absent key, so the fallback is the same either way.
        setParam(parameters, PID::fxTremWave, static_cast<float>(
            choiceFromKey(fx->getProperty("tremWave").toString(), TremWave::kEntries)));
        setParam(parameters, PID::fxChorusRate,     fxOr("chorusRate", 0.8f));
        setParam(parameters, PID::fxChorusDepth,    fxOr("chorusAmt", 0.35f));
        setParam(parameters, PID::fxChorusMix,      fxOr("chorusMix", 0.0f));
        setParam(parameters, PID::fxPhaserRate,     fxOr("phaserRate", 0.4f));
        setParam(parameters, PID::fxPhaserDepth,    fxOr("phaserAmt", 0.5f));
        setParam(parameters, PID::fxPhaserFeedback, fxOr("phaserFeedback", 0.0f));
        setParam(parameters, PID::fxPhaserMix,      fxOr("phaserMix", 0.0f));
    }

    // ── Filter — CRITICAL: cutoff is normalized 0-1, convert to Hz ──
    if (auto* filt = root->getProperty("filter").getDynamicObject())
    {
        // Merge enabled + type: if enabled=false, force type to Off. The two
        // are views of ONE parameter, so they default together — a file
        // carrying neither lands on the layout's own type, and a file carrying
        // `type` alone is taken at its word instead of being forced Off by a
        // bool that simply is not there.
        int filtType = filt->hasProperty("type")
            ? filterTypeFromString(filt->getProperty("type").toString())
            : layoutDefaultIntOf(parameters, PID::filterType);
        if (filt->hasProperty("enabled") && ! static_cast<bool>(filt->getProperty("enabled")))
            filtType = FilterType::Off;
        setParam(parameters, PID::filterType, static_cast<float>(filtType));
        setChoiceParamFromJson(parameters, PID::filterSlope, filt, "slope", filterSlopeFromString);
        // Convert normalized cutoff to Hz: 20 * pow(1000, n). Absent is the
        // sharpest case in the whole importer: the conversion is exact at 0,
        // so a missing cutoff used to load a perfectly plausible 20 Hz — an
        // open filter closed all the way down, with nothing to look wrong.
        setParamFromJson(parameters, PID::filterCutoff, filt, "cutoff",
                         [](const juce::var& v) { return cutoffNormToHz(static_cast<float>(v)); });
        // Filter algorithm: absent in pre-Ladder/Warp presets -> SVF (bit-identical).
        // Read BEFORE the resonance, along with the warp style, because epoch 7
        // changed the resonance law for the two ladder algorithms — and the Warp's
        // pole is per saturation style.
        const int filtAlgIdx = filt->hasProperty("algorithm")
            ? filterAlgorithmFromString(filt->getProperty("algorithm").toString())
            : FilterAlgorithm::SVF;
        const int filtWarpStyleIdx = filt->hasProperty("warpStyle")
            ? filterWarpStyleFromString(filt->getProperty("warpStyle").toString())
            : FilterWarpStyle::Tanh;
        setParamFromJson(parameters, PID::filterResonance, filt, "resonance",
                         [&](const juce::var& v) {
                             return Calibration::migrateResoScalar(
                                 static_cast<float>(v), fileCalibEpoch,
                                 filtAlgIdx, filtWarpStyleIdx);
                         });
        setParamFromJson(parameters, PID::filterMix, filt, "mix");   // default 1.0, not 0
        setParamFromJson(parameters, PID::filterKbdTrack, filt, "kbdTrack");
        // Drive: absent in older presets -> treat as 0 dB.
        setParam(parameters, PID::filterDrive,
                 filt->hasProperty("drive") ? static_cast<float>(filt->getProperty("drive")) : 0.0f);
        // Drive OS: absent in older presets -> current default 2x.
        setParam(parameters, PID::filterDriveOs,
                 filt->hasProperty("driveOs")
                     ? static_cast<float>(filterDriveOsFromString(filt->getProperty("driveOs").toString()))
                     : static_cast<float>(FilterDriveOs::X2));
        setParam(parameters, PID::filterAlgorithm, static_cast<float>(filtAlgIdx));
        setParam(parameters, PID::filterWarpStyle, static_cast<float>(filtWarpStyleIdx));
    }

    // ── Sequencer ──
    if (auto* seq = root->getProperty("sequencer").getDynamicObject())
    {
        // We're about to write a custom step pattern straight into the
        // sequencer. Sync lastSeqPreset to the live dropdown value first, so the
        // audio-thread preset-apply (see processBlock) sees no pending change and
        // won't reload the canned preset over the pattern we just imported.
        // Read the way processBlock reads it: a controller's write the
        // paramHandoff_ thread has not announced yet is not in APVTS's value.
        lastSeqPreset.store(static_cast<int>(paramCache.seqPreset->load()),
                            std::memory_order_relaxed);

        // Preserve current seq_running state — don't stop playback on preset load
        // bool seqEnabled = seq->getProperty("enabled");
        // setParam(parameters, PID::seqRunning, seqEnabled ? 1.0f : 0.0f);
        // 0 BPM and a 0-step pattern are not states this sequencer has; the
        // layout says 120 and 16, and stepCount also drives setNumSteps and
        // the loop over the steps array below, so an absent key used to load a
        // sequencer with nothing in it.
        setParamFromJson(parameters, PID::seqBpm, seq, "bpm");
        const int stepCount = seq->hasProperty("stepCount")
            ? static_cast<int>(seq->getProperty("stepCount"))
            : layoutDefaultIntOf(parameters, PID::seqSteps);
        setParam(parameters, PID::seqSteps, static_cast<float>(stepCount));
        stepSequencer.setNumSteps(stepCount);
        if (!importingSequencePattern)
            clearSequencerOneShotSamples();

        auto* stepsArr = seq->getProperty("steps").getArray();
        if (stepsArr)
        {
            for (int i = 0; i < std::min(stepCount, stepsArr->size()); ++i)
            {
                auto* s = (*stepsArr)[i].getDynamicObject();
                if (!s) continue;
                // A step is not an APVTS parameter, so the fallbacks are
                // T5ynthStepSequencer::Step's own declared values
                // (StepSequencer.h:137-140 — note 60, velocity 0.8, enabled).
                // A step object that omits "velocity" or "active" describes a
                // step it did not think about, not a silent disabled one.
                int semitone = static_cast<int>(s->getProperty("semitone"));
                stepSequencer.setStepNote(i, 60 + semitone); // C3 + semitone offset
                stepSequencer.setStepVelocity(i, jsonFloatOr(s, "velocity", 0.8f));
                stepSequencer.setStepEnabled(i, s->hasProperty("active")
                                                    ? static_cast<bool>(s->getProperty("active")) : true);
                if (s->hasProperty("gate"))
                    stepSequencer.setStepGate(i, static_cast<float>(s->getProperty("gate")));
                if (s->hasProperty("bindMode"))
                    stepSequencer.setStepBindMode(i, static_cast<T5ynthStepSequencer::BindMode>(
                        juce::jlimit(0, 2, static_cast<int>(s->getProperty("bindMode")))));
                else if (s->hasProperty("bind"))
                    stepSequencer.setStepBindMode(i, static_cast<bool>(s->getProperty("bind"))
                        ? T5ynthStepSequencer::BindMode::Bind : T5ynthStepSequencer::BindMode::Off);
                else if (s->hasProperty("glide"))  // ancient pre-rename presets meant a ramped glide
                    stepSequencer.setStepBindMode(i, static_cast<bool>(s->getProperty("glide"))
                        ? T5ynthStepSequencer::BindMode::Glide : T5ynthStepSequencer::BindMode::Off);
                if (!importingSequencePattern)
                {
                    if (auto* oneShots = s->getProperty("oneShots").getArray())
                    {
                        for (int slot = 0; slot < std::min(T5ynthStepSequencer::ONE_SHOT_SLOTS, oneShots->size()); ++slot)
                        {
                            auto* shot = (*oneShots)[slot].getDynamicObject();
                            if (shot == nullptr || !shot->hasProperty("mode"))
                                continue;

                            const int mode = juce::jlimit(0, 2, static_cast<int>(shot->getProperty("mode")));
                            stepSequencer.setStepOneShotMode(i, slot,
                                static_cast<T5ynthStepSequencer::OneShotMode>(mode));
                        }
                    }
                }
            }
        }
        // The grid was written here, not by the audio thread, and nothing in
        // processBlock reacts to it (lastSeqPreset is synced above), so this
        // publishes it: the panel redraws the grid even with the audio idle.
        stepSequencer.markPatternReplaced();
        // Octave 0 is index 2 and 1/16 is index 4 — an absent key used to drop
        // the pattern two octaves and slow it to whole notes.
        setChoiceParamFromJson(parameters, PID::seqOctave, seq, "octaveShift", SeqOctave::kEntries);
        setChoiceParamFromJson(parameters, PID::seqDivision, seq, "division", SeqDivision::kEntries);
        setParamFromJson(parameters, PID::seqGlideTime, seq, "glideTime");
        setParamFromJson(parameters, PID::seqGate, seq, "gate");   // default 0.8; 0 is a gate that never opens
        setParamFromJson(parameters, PID::seqShuffle, seq, "shuffle");
        setChoiceParamFromJson(parameters, PID::scaleRoot, seq, "scaleRoot", ScaleRoot::kEntries);
        setChoiceParamFromJson(parameters, PID::scaleType, seq, "scaleType", ScaleType::kEntries);
    }

    // ── Arpeggiator ──
    if (auto* arp = root->getProperty("arpeggiator").getDynamicObject())
    {
        setChoiceParamFromJson(parameters, PID::arpMode, arp, "pattern", ArpMode::kEntries);
        // 1/16 is index 2 and the octave range defaults to 1 — absence used to
        // mean quarter notes over no octaves at all.
        setChoiceParamFromJson(parameters, PID::arpRate, arp, "rate", ArpRate::kEntries);
        setParamFromJson(parameters, PID::arpOctaves, arp, "octaveRange",
                         [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
    }

    // ── Engine ── sequencer.engine picks Step / Phrase / Gen. A file from
    // before it carries generativeSeq.enabled (Gen on or off); a sequencer
    // block that says neither was written before Gen existed and means the
    // layout's engine. A file with neither block leaves the engine alone, as
    // it leaves every block it does not carry.
    {
        const auto* seq = root->getProperty("sequencer").getDynamicObject();
        const auto* gs  = root->getProperty("generativeSeq").getDynamicObject();
        if (seq != nullptr && seq->hasProperty("engine"))
            setChoiceParamFromJson(parameters, PID::seqEngine, seq, "engine", SeqEngine::kEntries);
        else if (gs != nullptr && gs->hasProperty("enabled"))
            setParam(parameters, PID::seqEngine,
                     static_cast<float>(static_cast<bool>(gs->getProperty("enabled"))
                                            ? SeqEngine::Gen : SeqEngine::Step));
        else if (seq != nullptr || gs != nullptr)
            setParamToLayoutDefault(parameters, PID::seqEngine);
    }

    // ── Phrase sequencer ── (docs/PHRASE_SEQ_CONCEPT.md) What the parts share,
    // then each part's own values and motif. A preset without the block was
    // saved before the phrase sequencer existed: a preset is a full patch, so
    // it restores the defaults and the empty motifs (which the seed and the
    // parameters fill, as a reset does). A .t5seq without it loads on top of
    // the live patch and leaves the phrase sequencer as it is.
    const auto* ph = root->getProperty("phraseSeq").getDynamicObject();
    if (ph != nullptr || ! importingSequencePattern)
    {
        // A null object restores the defaults (setParamFromJson).
        const auto toInt = [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); };
        setChoiceParamFromJson(parameters, PID::phrHarm,      ph, "harmony",   PhrHarm::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChord1,    ph, "chord1",    PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChord2,    ph, "chord2",    PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChord3,    ph, "chord3",    PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChord4,    ph, "chord4",    PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChordB1,   ph, "chordB1",   PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChordB2,   ph, "chordB2",   PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChordB3,   ph, "chordB3",   PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChordB4,   ph, "chordB4",   PhrChord::kEntries);
        setChoiceParamFromJson(parameters, PID::phrChordRate, ph, "chordRate", PhrChordRate::kEntries);
        for (const auto& tone : PhrExt::kTones)
            setBoolParamFromJson(parameters, tone.id, ph, tone.key);
        if (ph != nullptr && ph->hasProperty("ext"))   // Ext as one choice
            for (const auto& entry : PhrOldId::exts)
                if (ph->getProperty("ext").toString() == entry.key)
                    for (int i = 0; i < PhrExt::kCount; ++i)
                        setParam(parameters, PhrExt::kTones[i].id, (entry.tones >> i) & 1 ? 1.0f : 0.0f);
        setChoiceParamFromJson(parameters, PID::phrBars,      ph, "bars",      PhrBars::kEntries);
        setChoiceParamFromJson(parameters, PID::phrForm,      ph, "form",      PhrForm::kEntries);

        // A file without "parts" is the one-part sequencer's (v3.2.0-beta.0):
        // its values and its motif belong to the part it names, which plays
        // alone.
        const int shown = ph != nullptr ? choiceFromKey(ph->getProperty("part").toString(), PhrPart::kEntries)
                                        : static_cast<int>(PhrPart::Bass);
        const bool hasParts = ph != nullptr && ph->hasProperty("parts");
        const auto* parts = hasParts ? ph->getProperty("parts").getDynamicObject() : nullptr;
        const auto partObject = [&](int i) -> const juce::DynamicObject*
        {
            if (! hasParts) return i == shown ? ph : nullptr;
            return parts != nullptr ? parts->getProperty(PhrPart::kEntries[i].key).getDynamicObject() : nullptr;
        };
        for (int i = 0; i < PhrPart::kCount; ++i)
        {
            const auto& ids = PID::phrParts[i];
            const auto* own = partObject(i);
            setChoiceParamFromJson(parameters, ids.layer,     own, "layer",     PhrLayer::kEntries);
            setParamFromJson      (parameters, ids.slide,     own, "slide");
            setChoiceParamFromJson(parameters, ids.len,       own, "len",       PhrLen::kEntries);
            setParamFromJson      (parameters, ids.pulses,    own, "pulses",    toInt);
            setParamFromJson      (parameters, ids.rotation,  own, "rotation",  toInt);
            setParamFromJson      (parameters, ids.variation, own, "variation");
            setParamFromJson      (parameters, ids.evolve,    own, "evolve");
            setParamFromJson      (parameters, ids.velocity,  own, "velocity");
            // Without the key: written when the parts shared Step's octave,
            // which the sequencer block above has set.
            if (own != nullptr && ! own->hasProperty("octave"))
                setParam(parameters, ids.octave, parameters.getRawParameterValue(PID::seqOctave)->load());
            else
                setChoiceParamFromJson(parameters, ids.octave, own, "octave", SeqOctave::kEntries);
            phraseParts.part(i).setStoredMotif(own != nullptr && own->hasProperty("motif")
                                                   ? phraseMotifFromVar(own->getProperty("motif"))
                                                   : PhraseModel::Motif {});
        }
        // Last, so a part that starts under a running transport starts with
        // its own values and motif.
        for (int i = 0; i < PhrPart::kCount; ++i)
        {
            // A full preset without the block is the layout's default. A part
            // left out of "parts" was never switched on.
            const auto* own = partObject(i);
            if (ph == nullptr || (hasParts && own != nullptr))
                setBoolParamFromJson(parameters, PID::phrParts[i].on, own, "on");
            else
                setParam(parameters, PID::phrParts[i].on, own != nullptr ? 1.0f : 0.0f);
            // After the switch: the audio thread marks a part it sees on.
            phrasePartUsed_[static_cast<size_t>(i)].store(own != nullptr
                                                              && (! own->hasProperty("used") || static_cast<bool>(own->getProperty("used"))),
                                                          std::memory_order_relaxed);
        }
        setPhraseShownPart(shown);
        phraseParts.setArpPart(ph != nullptr && ph->hasProperty("arpPart")
                                   ? choiceFromKey(ph->getProperty("arpPart").toString(), PhrPart::kEntries)
                                   : -1);
    }

    // ── Generative sequencer ──
    if (auto* gs = root->getProperty("generativeSeq").getDynamicObject())
    {
        // Every one of these has a non-zero default (21 steps, 16 pulses,
        // rotation 2, mutation 0.80, range 3, and two of the four Fix switches
        // on). A Euclidean strand of 0 steps and 0 pulses is not a pattern.
        setParamFromJson(parameters, PID::genSteps, gs, "steps",
                         [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
        setParamFromJson(parameters, PID::genPulses, gs, "pulses",
                         [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
        setParamFromJson(parameters, PID::genRotation, gs, "rotation",
                         [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
        setParamFromJson(parameters, PID::genMutation, gs, "mutation");
        setChoiceParamFromJson(parameters, PID::genRange, gs, "range", GenRange::kEntries);
        setBoolParamFromJson(parameters, PID::genFixSteps,    gs, "fixSteps");
        setBoolParamFromJson(parameters, PID::genFixPulses,   gs, "fixPulses");
        setBoolParamFromJson(parameters, PID::genFixRotation, gs, "fixRotation");
        setBoolParamFromJson(parameters, PID::genFixMutation, gs, "fixMutation");

        // Inter-strand coordination (persisted since 2026-07-16). Absent in
        // older presets → restore the defaults (Density Budget, cap 3, both
        // matching the param declarations) rather than inheriting whatever
        // the session had — a preset is a full patch. NOTE choiceFromKey('')
        // would yield 0 = Independent, not the default, hence the explicit
        // hasProperty branch.
        setParam(parameters, PID::genCoordinationMode,
                 static_cast<float>(gs->hasProperty("coordination")
                     ? choiceFromKey(gs->getProperty("coordination").toString(),
                                     CoordinationMode::kEntries)
                     : CoordinationMode::DensityBudget));
        setParam(parameters, PID::genCoordinationCap,
                 static_cast<float>(gs->hasProperty("coordinationCap")
                     ? static_cast<int>(gs->getProperty("coordinationCap"))
                     : 3));

        // Shared pitch field (optional — absent in pre-polyphonic presets)
        if (auto* pf = gs->getProperty("pitchField").getDynamicObject())
        {
            // Drift is index 1, so an absent mode used to freeze the field.
            setChoiceParamFromJson(parameters, PID::genFieldMode, pf, "mode", FieldMode::kEntries);
            setParamFromJson(parameters, PID::genFieldRate, pf, "rate",
                             [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
            setParamFromJson(parameters, PID::genFieldCenterPc, pf, "centerPc",
                             [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
            setChoiceParamFromJson(parameters, PID::genFieldPivot, pf, "pivot", FieldPivot::kEntries);
        }

        // Strand 0 extras (optional)
        if (auto* s0 = gs->getProperty("strand0").getDynamicObject())
        {
            // Line is index 1 and x1 is index 6 — absence used to make the
            // strand an Anchor running at a sixteenth of its speed.
            setChoiceParamFromJson(parameters, PID::genRole, s0, "role", StrandRole::kEntries);
            setParamFromJson(parameters, PID::genOctave, s0, "octave",
                             [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); });
            setChoiceParamFromJson(parameters, PID::genDivMult, s0, "divMult", StrandDivMult::kEntries);
            setParamFromJson(parameters, PID::genDominance, s0, "dominance");
        }

        // Strands 2..5 (optional — pre-polyphonic presets and 4-strand
        // presets simply skip the missing entries; the affected strand stays
        // at its APVTS default).
        struct StrandImportIds {
            const char* enable;  const char* role;    const char* octave;  const char* divMult;
            const char* dominance; const char* velocity; const char* steps; const char* pulses;  const char* rotation;
            const char* mutation; const char* fS;     const char* fP;      const char* fR;      const char* fM;
        };
        static const StrandImportIds kExtrasImport[4] = {
            { PID::gen2Enable, PID::gen2Role, PID::gen2Octave, PID::gen2DivMult,
              PID::gen2Dominance, PID::gen2Velocity, PID::gen2Steps, PID::gen2Pulses, PID::gen2Rotation,
              PID::gen2Mutation, PID::gen2FixSteps, PID::gen2FixPulses, PID::gen2FixRotation, PID::gen2FixMutation },
            { PID::gen3Enable, PID::gen3Role, PID::gen3Octave, PID::gen3DivMult,
              PID::gen3Dominance, PID::gen3Velocity, PID::gen3Steps, PID::gen3Pulses, PID::gen3Rotation,
              PID::gen3Mutation, PID::gen3FixSteps, PID::gen3FixPulses, PID::gen3FixRotation, PID::gen3FixMutation },
            { PID::gen4Enable, PID::gen4Role, PID::gen4Octave, PID::gen4DivMult,
              PID::gen4Dominance, PID::gen4Velocity, PID::gen4Steps, PID::gen4Pulses, PID::gen4Rotation,
              PID::gen4Mutation, PID::gen4FixSteps, PID::gen4FixPulses, PID::gen4FixRotation, PID::gen4FixMutation },
            { PID::gen5Enable, PID::gen5Role, PID::gen5Octave, PID::gen5DivMult,
              PID::gen5Dominance, PID::gen5Velocity, PID::gen5Steps, PID::gen5Pulses, PID::gen5Rotation,
              PID::gen5Mutation, PID::gen5FixSteps, PID::gen5FixPulses, PID::gen5FixRotation, PID::gen5FixMutation }
        };
        static const char* kExtraKeysImport[4] = { "strand2", "strand3", "strand4", "strand5" };
        for (int i = 0; i < 4; ++i)
        {
            auto* sn = gs->getProperty(kExtraKeysImport[i]).getDynamicObject();
            if (!sn) continue;
            const auto& ids = kExtrasImport[i];
            // Same defaults as strand 0's, plus 16 steps / 5 pulses / 0.20
            // mutation of their own — none of which is 0.
            const auto readInt = [](const juce::var& v) { return static_cast<float>(static_cast<int>(v)); };
            setBoolParamFromJson(parameters, ids.enable, sn, "enabled");
            setChoiceParamFromJson(parameters, ids.role, sn, "role", StrandRole::kEntries);
            setParamFromJson(parameters, ids.octave, sn, "octave", readInt);
            setChoiceParamFromJson(parameters, ids.divMult, sn, "divMult", StrandDivMult::kEntries);
            setParamFromJson(parameters, ids.dominance, sn, "dominance");
            setParamFromJson(parameters, ids.velocity, sn, "velocity");
            setParamFromJson(parameters, ids.steps,    sn, "steps",    readInt);
            setParamFromJson(parameters, ids.pulses,   sn, "pulses",   readInt);
            setParamFromJson(parameters, ids.rotation, sn, "rotation", readInt);
            setParamFromJson(parameters, ids.mutation, sn, "mutation");
            setBoolParamFromJson(parameters, ids.fS, sn, "fixSteps");
            setBoolParamFromJson(parameters, ids.fP, sn, "fixPulses");
            setBoolParamFromJson(parameters, ids.fR, sn, "fixRotation");
            setBoolParamFromJson(parameters, ids.fM, sn, "fixMutation");
        }
    }

    // CC bindings — resolve entries outside the lock (getParameter is lock-free
    // but non-trivial), then hold the lock only for fill + field writes.
    // Matches the handleAsyncUpdate() pattern: never call getParameter under
    // the SpinLock; doing so lengthens the audio thread's contended window.
    // A sequence pattern carries no bindings and leaves them as they are.
    if (! importingSequencePattern)
    {
        struct PendingEntry { int cc; bool fromXl; bool layoutPair; CcMapping m; };
        std::vector<PendingEntry> pending;
        int layoutPairs = 0;
        if (const auto* arr = root->getProperty("ccMappings").getArray())
        {
            for (const auto& entry : *arr)
            {
                auto* obj = entry.getDynamicObject();
                if (!obj) continue;
                const int cc = static_cast<int>(obj->getProperty("cc"));
                if (cc < 0 || cc >= 128) continue;
                juce::String pid = obj->getProperty("param").toString();
                if (pid.isEmpty()) continue;
                const bool fromXl = obj->getProperty("device").toString() == "xl";
                bool layoutPair = false;
                if (! obj->hasProperty("device"))
                {
                    pid = LaunchControlXLLeds::migrateLegacyKnobParam(cc, pid);   // repair pre-fix swapped XL knob layout
                    layoutPair = LaunchControlXLLeds::isPage1Binding(cc, pid);
                    layoutPairs += layoutPair ? 1 : 0;
                }
                auto* param = parameters.getParameter(pid);
                if (!param) continue;
                CcMapping m;
                m.paramId = pid;
                m.param   = param;
                m.minNorm = obj->hasProperty("min") ? static_cast<float>(obj->getProperty("min")) : 0.0f;
                m.maxNorm = obj->hasProperty("max") ? static_cast<float>(obj->getProperty("max")) : 1.0f;
                pending.push_back({ cc, fromXl, layoutPair, std::move(m) });
            }
        }
        // Saved before bindings knew their device. Until 2026-06-20 the XL's Page-1 layout
        // was written into the same table, all of it at once, and a preset loaded then and
        // saved again carried it on. Those entries are the XL's, its device layer brings
        // them, and read as bindings they would answer every other device. A learn that
        // happens to match one layout pair is a learn: only the layout as a whole is taken
        // for the layout (a learn over one of its CCs in the shared table took that pair).
        const bool carriesTheLayout = layoutPairs * 2 > LaunchControlXLLeds::kPage1Count;

        std::array<bool, 128> xlWasLearned {};
        {
            const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
            for (size_t i = 0; i < xlLearned_.size(); ++i)
                xlWasLearned[i] = xlLearned_[i].param != nullptr;
            ccMappings_.fill({});
            xlLearned_.fill({});
            for (auto& e : pending)
                if (! (carriesTheLayout && e.layoutPair))
                    (e.fromXl ? xlLearned_ : ccMappings_)[static_cast<size_t>(e.cc)] = std::move(e.m);
        }
        for (int cc = 0; cc < 128; ++cc)
        {
            bool learnedNow = false;
            for (const auto& e : pending)
                learnedNow = learnedNow || (e.fromXl && e.cc == cc);
            if (learnedNow != xlWasLearned[static_cast<size_t>(cc)])
                showXlLearnLed(cc, learnedNow);
        }
    }
    // NOTE: this replaces the learned bindings (preset content). The XL's device layer,
    // xlDefaults_, is not touched here and not serialized — so a preset load cannot wipe
    // the XL faders/encoders. No re-apply needed.

    eventLogGuard.commit({});   // no filename here; the caller's own marker (applyLoadedPreset) carries the real name
    return true;
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new T5ynthProcessor();
}

// ── MIDI CC Learn ──────────────────────────────────────────────────────────

void T5ynthProcessor::startMidiLearn(const juce::String& paramId)
{
    midiLearnParamId = paramId;
    midiLearnTargetCc.store(-1, std::memory_order_release);
    midiLearnActive.store(true, std::memory_order_release);
    sendLearnLed(true, -1);
    if (onMidiLearnStateChanged) onMidiLearnStateChanged(true, -1);
}

void T5ynthProcessor::cancelMidiLearn()
{
    midiLearnActive.store(false, std::memory_order_release);
    midiLearnParamId.clear();
    midiLearnTargetCc.store(-1, std::memory_order_release);
    // NOTE: do NOT cancelPendingUpdate() here — the AsyncUpdater is shared with the XL
    // button toggles, and cancelling would silently drop (then later replay) a pending
    // toggle. Cleanup is done inline below; if a learn-capture async is still queued it
    // runs harmlessly (handleAsyncUpdate returns at the !midiLearnActive guard).
    sendLearnLed(false, -1);
    if (onMidiLearnStateChanged) onMidiLearnStateChanged(false, -1);
}

void T5ynthProcessor::clearCcMapping(int cc, bool fromXl)
{
    if (cc < 0 || cc >= 128) return;
    {
        const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
        (fromXl ? xlLearned_ : ccMappings_)[static_cast<size_t>(cc)] = {};
    }
    if (fromXl)
        showXlLearnLed(cc, false);
}

void T5ynthProcessor::showXlLearnLed(int cc, bool learned)
{
    // Only a control learned on the XL changes its light, and only on an XL output:
    // the SysEx would reach whatever device is the output. Unlearned, the control goes
    // back to what the layout shows.
    // Only knobs and faders (CC 5-36): the buttons above them show their function,
    // which a DAW-mode XL keeps over any learn.
    if (! xlOutputOpen_.load(std::memory_order_relaxed) || cc < 5 || cc > 36)
        return;
    const int note = LaunchControlXLLeds::ccToLedNote(cc);
    if (note < 0)
        return;
    const int colour = learned ? LaunchControlXLLeds::kColorBound : xlBaseLedColour(cc);
    sendXlOutputMessage(colour >= 0 ? LaunchControlXLLeds::ledOn(note, colour)
                                      : LaunchControlXLLeds::ledOff(note));
}

void T5ynthProcessor::clearAllCcMappings()
{
    const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
    ccMappings_.fill({});
    xlLearned_.fill({});
}

T5ynthProcessor::CcMapping T5ynthProcessor::getCcMappingCopy(int cc, bool fromXl) const
{
    if (cc < 0 || cc >= 128) return {};
    // Hold the lock only for POD fields that the audio thread also reads.
    // paramId is message-thread-only, so it is safe to read after the lock.
    CcMapping result;
    {
        const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
        // Resolved the way the audio thread resolves it, so GUI consumers — e.g. the
        // easy-mode "ENV/LFO/Drift tab follows the controller" in SynthPanel, which
        // passes on the device the touch came from — see the binding that device moved.
        const auto& m = resolveCcMapping(cc, fromXl);
        result.param   = m.param;
        result.minNorm = m.minNorm;
        result.maxNorm = m.maxNorm;
        result.paramId = m.paramId;  // must be read under the lock (juce::String is not free-threaded)
    }
    return result;
}

void T5ynthProcessor::handleAsyncUpdate()
{
    // A host load superseded a running tape (#34), possibly off this thread:
    // its stop is finished here, on the message thread, giving nothing back, and
    // the editor's transport UI ends. Only for THAT tape: one started since is
    // left alone (its startReplay already closed the superseded one).
    if (const juce::uint32 tag = replayEndedByHostLoadTag_.exchange(0, std::memory_order_acq_rel);
        tag != 0 && tag == replayEpoch_.load(std::memory_order_acquire) + 1)
    {
        stopReplay();
        if (onReplayEndedByHostLoad)
            onReplayEndedByHostLoad();
    }

    // The KNOBS switch moved (click, automation or CC), or the oscillator did:
    // make the patch agree with what the two of them now say.
    if (authorReconcileWanted_.exchange(false, std::memory_order_acq_rel))
        reconcileAuthorSettings();

    // A voice was pointed at a per-note cache position last block. Two jobs,
    // both the message thread's alone - see voiceCacheServicePending_.
    if (voiceCacheServicePending_.exchange(false, std::memory_order_acq_rel))
    {
        const juce::ScopedLock sl(getCallbackLock());
        // Empty the one-deep reclaim slots FIRST, so the sampler morph the
        // audio thread will attempt on its very next pass is not refused. This
        // frees std::vector<float>s, which is why it can only happen here.
        voiceManager.drainRetiredSamplerSnapshots();
        // The granular morph, over the same Regen XFade every other buffer
        // change uses; idempotent, so collapsing several requests loses nothing.
        voiceManager.morphHeldFreezeVoicesToOwnMasters(paramCache.driftCrossfade->load());
    }

    // The other direction: the audio thread took every claim back and a held
    // granular voice has to be crossfaded onto the instrument-wide master, which
    // only this thread may do. Same call the two off-thread revokes make for
    // themselves; a no-op when that master is empty, and the generation guard
    // makes a repeat free.
    if (voiceCacheHandBackReq_.exchange(false, std::memory_order_acq_rel))
    {
        const juce::ScopedLock sl(getCallbackLock());
        voiceManager.distributeFreezeBuffer(masterFreeze, paramCache.driftCrossfade->load(), true,
                                            /*onAudioThread=*/false);
    }

    // XL DAW-mode transport buttons: toggle on the message thread (setValueNotifyingHost
    // locks, so it must not run on the audio thread). Consumed before — and independently
    // of — CC-Learn. exchange() collapses duplicate requests to a single toggle.
    if (xlSeqToggleReq_.exchange(false, std::memory_order_acq_rel) && seqRunningParam_ != nullptr)
        seqRunningParam_->setValueNotifyingHost(
            paramCache.seqRunning->load() > 0.5f ? 0.0f : 1.0f);
    if (xlSeqModeToggleReq_.exchange(false, std::memory_order_acq_rel) && seqEngineParam_ != nullptr)
    {
        // Step -> Phrase -> Gen -> Step, the order of the panel's switch.
        const int cur = juce::jlimit(0, SeqEngine::kCount - 1,
                                     static_cast<int>(paramCache.seqEngine->load()));
        seqEngineParam_->setValueNotifyingHost(
            seqEngineParam_->convertTo0to1(static_cast<float>((cur + 1) % SeqEngine::kCount)));
    }

    // XL "Generate" button (CC 37): trigger a generation on the message thread.
    // onGenerateRequested → MainPanel::triggerMainGeneration (which itself no-ops if a
    // generation is already in flight, and forces drift_regen = Manual). exchange()
    // collapses duplicate presses.
    if (xlGenerateReq_.exchange(false, std::memory_order_acq_rel) && onGenerateRequested)
        onGenerateRequested();

    // XL Re-Prompt stance buttons (CC 38-44): set reprompt_stance to the requested index
    // (0-6). The PromptPanel stance bar is attached to the param, so the UI follows. -1
    // (the reset sentinel) means no press is pending; last-press-wins on a duplicate.
    const int stanceReq = xlRepromptStanceReq_.exchange(-1, std::memory_order_acq_rel);
    if (stanceReq >= 0)
        if (auto* p = parameters.getParameter(PID::repromptStance))
            p->setValueNotifyingHost(p->convertTo0to1(static_cast<float>(stanceReq)));

    // XL snapshot buttons (CC 45-48): recall slot 1-4 via the editor (activateSnapshot
    // restores the params and refreshes the snapshot UI). -1 = no press pending.
    const int snapReq = xlSnapshotReq_.exchange(-1, std::memory_order_acq_rel);
    if (snapReq >= 0 && onSnapshotRequested)
        onSnapshotRequested(snapReq);

    // Aftertouch → Cache: play the entry the pressure has reached. Same editor
    // path the Re-Prompt stepping uses, so the held note crossfades to it.
    // Nothing waits here - a neural entry installs at once - so the only cancel
    // that can reach this one is the hard one, and it applies wherever the press
    // has got to.
    {
        const juce::uint64 req = atCachePosReq_.exchange(0, std::memory_order_acq_rel);
        const int idx = traversalReqIdx(req);
        if (idx >= 0)
        {
            if (traversalSeqReached(traversalReqSeq(req),
                                    atCacheHardCancelSeq_.load(std::memory_order_acquire)))
                atCacheForgetActed_.store(true, std::memory_order_release);
            else if (onCachePositionRequested)
                onCachePositionRequested(idx);
        }
    }

    // Aftertouch → Cache, LRO side. Out through the editor like the neural one:
    // installing a slot is only half done in this processor.
    //
    // And it WAITS for a free swap. This began as the way around a request that
    // blocked the message thread for a whole compile; requestCsoundOrchestra no
    // longer does (#37), and the wait stays because it keeps only the NEWEST
    // position and installs that one, so a gesture travelling through the cache
    // compiles where it rests rather than queueing every slot it passed. The
    // swap's own completion comes back through here (it re-triggers to let a
    // request that arrived during the fade start), so nothing is stranded.
    {
        // No ordering between the mailbox and the cancel is needed, and none is
        // attempted: the press carries the serial it was made under, the cancel
        // carries the serial it cancels up to, and comparing the two gives the
        // same answer however the two threads interleave. See the Snap bar above
        // for which presses a cancel is allowed to take back.
        const juce::uint64 lroReq = atLroCachePosReq_.exchange(0, std::memory_order_acq_rel);
        const bool arrivedNow = traversalReqIdx(lroReq) >= 0;
        if (arrivedNow)
        {
            pendingLroCachePos_ = traversalReqIdx(lroReq);
            pendingLroCacheSeq_ = traversalReqSeq(lroReq);   // latest wins
        }

        const bool swapBusy = csoundCompileInFlight_.load(std::memory_order_acquire)
                           || csoundSwapPending_.load(std::memory_order_acquire)
                           || csoundSwapFading_.load(std::memory_order_acquire);
        const bool stale = pendingLroCachePos_ >= 0
                        && traversalSeqReached(pendingLroCacheSeq_,
                               atCacheCancelSeq_.load(std::memory_order_acquire));
        // The hard one takes no exemption: a press resolved against the cache
        // the player has switched away from is wrong however fresh it is.
        const bool hardStale = pendingLroCachePos_ >= 0
                        && traversalSeqReached(pendingLroCacheSeq_,
                               atCacheHardCancelSeq_.load(std::memory_order_acquire));

        if (pendingLroCachePos_ >= 0
            && (hardStale || (stale && (swapBusy || ! arrivedNow))))
        {
            pendingLroCachePos_ = -1;
            atCacheForgetActed_.store(true, std::memory_order_release);
        }

        if (pendingLroCachePos_ >= 0 && ! swapBusy)
        {
            const int idx = pendingLroCachePos_;
            pendingLroCachePos_ = -1;
            // Through the EDITOR, exactly as the neural landing goes through
            // onCachePositionRequested. Installing the slot here directly would
            // do the processor half only - and the panel half is not decoration:
            // it opens the compile window the Re-Prompt gates read, and it hands
            // the chain the prompt and reading of the instrument now sounding.
            // Without it a bar press leaves the loop rewriting the orchestra it
            // just travelled away from, and the KNOBS card announcing that a
            // different patch has been loaded over the one that just landed.
            if (onLroCachePositionRequested)
                onLroCachePositionRequested(idx);
        }
    }

    // WT Frames moved (see parameterChanged). After the Snap and cache landings
    // above: in a wavetable mode the neural ones install their table through
    // loadGeneratedAudio and so drop this request, so a recall arriving in the
    // same pass as a frame-count change does not first re-slice the sound it
    // replaces. The LRO ones install no neural table and leave the request
    // standing.
    // Only in a wavetable mode: in Sampler, Freeze or Csound the re-slice would
    // install raw contiguous chunks (reextractWavetable), which nothing there
    // plays and which a later switch to Wavetable would play as single cycles.
    // The request waits instead. Every engine switch comes through here
    // (authorReconcileWanted_ in parameterChanged), so it runs on the switch
    // back to Wavetable, unless a load has settled the table before that.
    // reextractWavetable re-checks the mode itself, with the same read it
    // extracts by, and drops the request once it runs.
    if (isWavetableMode() && wtReextractWanted_.load(std::memory_order_acquire))
        reextractWavetable(/*deferredRequest=*/true);

    // XL cache button (CC 49): toggle the inference cache 4 ↔ Off via the editor (keeps the
    // on-screen radio buttons in sync).
    if (xlCacheToggleReq_.exchange(false, std::memory_order_acq_rel) && onCacheToggleRequested)
        onCacheToggleRequested();

    // XL generate-timing button (CC 50): toggle drift_regen between a.s.a.p. (Auto=1) and
    // 4 bars (Bar4=4). From any other mode (e.g. Manual after a Generate press) it engages
    // a.s.a.p. The REGENERATE switchbox is attached to drift_regen, so the UI follows.
    if (xlGenTimingToggleReq_.exchange(false, std::memory_order_acq_rel))
        if (auto* p = parameters.getParameter(PID::driftRegen))
        {
            const int cur  = static_cast<int>(p->convertFrom0to1(p->getValue()));
            const int next = (cur == DriftRegen::Auto) ? DriftRegen::Bar4 : DriftRegen::Auto;
            p->setValueNotifyingHost(p->convertTo0to1(static_cast<float>(next)));
        }

    // XL auto-(re)apply: a Launch Control XL output was selected or a session was restored.
    // (Re)enter DAW mode, repopulate the Page-1 bindings, and relight the LEDs — all on the
    // message thread — so selecting the port is self-sufficient and the faders/encoders are
    // never left unbound waiting for a manual "XL Map" click.
    if (xlAutoApplyReq_.exchange(false, std::memory_order_acq_rel))
        applyXLDefaultBindings();

    // Csound engine (Phase-1 spec D9b): a live engine_mode switch into Csound
    // flagged this from parameterChanged (which may have run on the audio
    // thread — see its comment). This is the message thread, so it's safe to
    // actually launch the background compile here. Re-check on this thread:
    // the mode may have changed again since the flag was set, the instance
    // may already be ready (e.g. a fast toggle back and forth), or a previous
    // compile may already be running.
    //
    // csoundLifecycleMutex_ (adversarial-review finding, post-implementation):
    // guards this entire join+launch-decision against prepareToPlay, which
    // is NOT guaranteed to run on this (message) thread — see the mutex's
    // declaration comment in PluginProcessor.h. The spawned thread below
    // re-acquires the same mutex around its own prepare() call so the two can
    // never run concurrently; that inner lock is only briefly contended
    // (waits out whichever prepare() call — this one's or prepareToPlay's —
    // got there first), never held on the message thread for the actual
    // ~100ms compile. Targets csoundEngines_[activeIdx] (Phase 2, S1) — a
    // session that never calls requestCsoundOrchestra() never moves
    // csoundActiveIdx_ off 0, so this is exactly Phase 1's single-engine
    // bootstrap, just indexed.
    // Stop's given-back orchestra failed to compile (#36): ask for it once more,
    // when Csound is the engine — the engine still holds the tape's instrument,
    // and a neural mode waits here for the switch back (which comes through
    // this async update). The retry is a plain request, so a second failure
    // stops here and shows in the compile watch.
    if (static_cast<int>(paramCache.engineMode->load()) == static_cast<int>(EngineMode::Csound)
        && lroGiveBackRetryOwed_.exchange(false, std::memory_order_acq_rel))
    {
        // The given-back text, and only if nothing was requested after it: a
        // newer orchestra supersedes the give-back, retry and all.
        juce::String retryText;
        bool retry = false;
        {
            std::lock_guard<std::mutex> requestLock(csoundRequestMutex_);
            retry = csoundSwapRequestGeneration_ == lroGiveBackRetryGeneration_;
            retryText = lroGiveBackRetryText_;
            lroGiveBackRetryText_.clear();
        }
        if (retry)
            requestCsoundOrchestra(retryText);
    }

    // #37: try_lock, never a blocking lock, here and in the two blocks below. A
    // holder is a compile thread (it re-triggers this async update when it is
    // done) or prepareToPlay (it re-triggers once it releases, through
    // csoundLaunchRecheckOwed_); waiting it out on the message thread froze the
    // UI for up to a whole compile. A skipped bootstrap re-arms its own flag.
    // The owed flag is raised BEFORE each try_lock and never lowered here:
    // raised after a failed attempt, prepareToPlay could release and read it
    // in between and the skipped decision would wait for an unrelated update.
    // A flag left standing after a successful attempt costs one spare async
    // update at the next prepareToPlay.
    {
        std::unique_lock<std::mutex> bootstrapLock(csoundLifecycleMutex_, std::defer_lock);
        if (csoundWantsPrepare_.exchange(false, std::memory_order_acq_rel))
        {
            csoundLaunchRecheckOwed_.store(true, std::memory_order_release);
            if (! bootstrapLock.try_lock())
                csoundWantsPrepare_.store(true, std::memory_order_release);
        }
        if (bootstrapLock.owns_lock())
        {
            const bool stillWantsCsound =
                static_cast<int>(paramCache.engineMode->load()) == static_cast<int>(EngineMode::Csound);
            const int activeIdx = csoundActiveIdx_.load(std::memory_order_relaxed);
            // Skip the built-in bootstrap entirely when a custom-orchestra swap
            // request is already queued (Phase 5, SPEC_phase4_5_csound_llm_
            // preset.md: "no ready active engine -> instant adopt without fade").
            // Without this guard a prompt-authored requestCsoundOrchestra() call
            // that arrives before the FIRST bootstrap compile has run would still
            // get the built-in orchestra compiled into activeIdx first, then
            // immediately need the swap-compile block below to replace it via a
            // fade — audible built-in-then-custom churn on the very first note,
            // instead of the custom orchestra landing directly.
            bool swapAlreadyQueued = false;
            {
                std::lock_guard<std::mutex> requestLock(csoundRequestMutex_);
                swapAlreadyQueued = csoundSwapRequestGeneration_ != csoundSwapStartedGeneration_;
            }
            if (stillWantsCsound && ! csoundEngines_[activeIdx].isReady()
                && ! csoundCompileInFlight_.load(std::memory_order_acquire)
                && ! swapAlreadyQueued)
            {
                // A std::thread object must be joined or detached before a new one
                // is move-assigned onto it; a previous compile's thread, if any,
                // has already signalled done via csoundCompileInFlight_ above, so
                // this join is immediate (not a stall).
                if (csoundCompileThread_.joinable())
                    csoundCompileThread_.join();

                const double sr = getSampleRate();
                const int blockSize = getBlockSize();
                // Captured by value alongside sr/blockSize so the compile thread uses
                // the factor that was current when the job was queued.
                const int lroOs = lroOsFactor_.load(std::memory_order_relaxed);
                if (sr > 0.0 && blockSize > 0)
                {
                    csoundCompileInFlight_.store(true, std::memory_order_release);
                    csoundCompileThread_ = std::thread([this, sr, blockSize, activeIdx, lroOs]
                    {
                        {
                            std::lock_guard<std::mutex> lock(csoundLifecycleMutex_);
                            csoundEngines_[activeIdx].prepare(sr, blockSize, nullptr, lroOs);   // built-in orchestra
                        }
                        csoundCompileInFlight_.store(false, std::memory_order_release);
                        // Phase-2 extension: a requestCsoundOrchestra() call that
                        // arrived while this bootstrap compile ran would otherwise be
                        // stranded (both job kinds share csoundCompileInFlight_) until
                        // some UNRELATED async update happened to fire next. Re-check
                        // now so a queued swap starts promptly.
                        triggerAsyncUpdate();
                    });
                }
            }
        }
    }

    // LRO oversampling reconcile: does the ACTIVE engine's compiled factor still
    // match what the user asked for? Done here rather than in setLroOsQuality
    // because doing it there is a check-then-act that loses the change outright:
    // prepare() holds ready == false for its whole ~1.2 s (and nothing re-reads
    // the factor afterwards), so a setting made while a compile or a
    // prepareToPlay is in flight would be stored, shown in the combo, and never
    // reach the engine — with no way to re-apply it, since re-picking the same
    // combo item fires no onChange. Here it is idempotent and self-healing: any
    // async pass with a ready active engine and a mismatch asks for a swap, and
    // an in-flight compile simply re-triggers us when it finishes.
    //
    // Compared against effectiveOversampleFactor(), NOT the raw request: at a
    // 96 kHz host rate a request of 4 legitimately compiles as 2, and comparing
    // against the raw 4 would recompile on every async pass, forever.
    {
        juce::String lroReconcileText;
        bool lroNeedsSwap = false;
        csoundLaunchRecheckOwed_.store(true, std::memory_order_release);   // #37, see above
        std::unique_lock<std::mutex> csoundLock(csoundLifecycleMutex_, std::try_to_lock);
        if (csoundLock.owns_lock())
        {
            auto& activeEngine = csoundEngines_[csoundActiveIdx_.load(std::memory_order_relaxed)];
            const int wantedFactor = CsoundEngine::effectiveOversampleFactor(
                getSampleRate(), lroOsFactor_.load(std::memory_order_relaxed));
            bool noSwapQueued = false;
            {
                std::lock_guard<std::mutex> requestLock(csoundRequestMutex_);
                noSwapQueued = csoundSwapRequestGeneration_ == csoundSwapStartedGeneration_;
            }
            if (! csoundCompileInFlight_.load(std::memory_order_acquire)
                && noSwapQueued
                && activeEngine.isReady()
                && activeEngine.oversampleFactor() != wantedFactor)
            {
                // The text the ACTIVE engine actually compiled — not the UI mirror
                // (csoundOrchestraTextForUi_), which holds the last REQUESTED text
                // and is never rolled back on a failed compile: recompiling that
                // would re-run a known-bad orchestra and republish its error out of
                // nowhere, on a swap the user only asked to change the rate of.
                lroReconcileText = juce::String(activeEngine.orchestraText());
                lroNeedsSwap = true;
            }
            csoundLock.unlock();
        }
        // After the lifecycle lock is released, so the request (request lock
        // only) never extends a hold the compile thread may be waiting on.
        if (lroNeedsSwap)
            requestCsoundOrchestra(lroReconcileText);
    }

    // Csound orchestra swap (Phase-2 spec S4): decide whether to launch a NEW
    // background compile for the latest requestCsoundOrchestra() call. Reuses
    // the SAME csoundCompileThread_/csoundCompileInFlight_ as the bootstrap
    // compile above — only one Csound compile (of either kind) runs at a time
    // — and the SAME csoundLifecycleMutex_ serializes this against
    // prepareToPlay exactly like the bootstrap path (S8: "extend it to cover
    // both engines + the pending text"). Runs on every handleAsyncUpdate call
    // (not gated behind midiLearnActive below), since triggerAsyncUpdate() is
    // also how a fade-completion or a superseded compile re-arms this check.
    {
        csoundLaunchRecheckOwed_.store(true, std::memory_order_release);   // #37, see above
        std::unique_lock<std::mutex> csoundLock(csoundLifecycleMutex_, std::try_to_lock);

        bool wantsNewSwapCompile = false;
        if (csoundLock.owns_lock())
        {
            std::lock_guard<std::mutex> requestLock(csoundRequestMutex_);
            wantsNewSwapCompile = csoundSwapRequestGeneration_ != csoundSwapStartedGeneration_;
        }
        const bool freeToStartSwap = ! csoundCompileInFlight_.load(std::memory_order_acquire)
                                   && ! csoundSwapPending_.load(std::memory_order_acquire)
                                   && ! csoundSwapFading_.load(std::memory_order_acquire);

        if (csoundLock.owns_lock() && wantsNewSwapCompile && freeToStartSwap)
        {
            if (csoundCompileThread_.joinable())
                csoundCompileThread_.join();

            const double sr = getSampleRate();
            const int blockSize = getBlockSize();
            if (sr > 0.0 && blockSize > 0)
            {
                // The request is read once, under its own lock, and the launch
                // claims it there: a request arriving after this copy bumps the
                // generation again and is picked up when this compile ends.
                std::unique_lock<std::mutex> requestLock(csoundRequestMutex_);
                const uint64_t myGeneration = csoundSwapRequestGeneration_;
                csoundSwapStartedGeneration_ = myGeneration;
                // The engine that is INACTIVE right now — stable for the whole
                // compile: csoundActiveIdx_ only ever flips at a fade's END, and
                // freeToStartSwap above already guarantees no fade is running.
                const int inactiveIdx = 1 - csoundActiveIdx_.load(std::memory_order_relaxed);
                const int currentActiveIdx = csoundActiveIdx_.load(std::memory_order_relaxed);
                // Phase 5 fix (SPEC_phase4_5_csound_llm_preset.md: "no ready
                // active engine -> instant adopt without fade"): if the engine
                // that's SUPPOSED to be live right now was never successfully
                // prepared (fresh instance, prepareToPlay raced ahead of this
                // request, or a previous compile failed), there is nothing
                // audible to fade FROM. Compile the new orchestra straight into
                // the already-active slot instead of the inactive one, so it
                // becomes ready in place — processBlock's existing
                // csoundActive check (isReady() on csoundActiveIdx_) picks it
                // up on the very next block with no swap/fade machinery
                // involved at all.
                const bool activeReadyBefore = csoundEngines_[currentActiveIdx].isReady();
                const int targetIdx = activeReadyBefore ? inactiveIdx : currentActiveIdx;
                const juce::String textCopy = csoundPendingOrchestraText_;
                const bool noFadeCopy = csoundPendingNoFade_;
                std::array<float, CsoundEngine::kMaxVoices> epochsCopy, freqsCopy;
                std::memcpy(epochsCopy.data(), csoundPendingEpochs_, sizeof(csoundPendingEpochs_));
                std::memcpy(freqsCopy.data(), csoundPendingFreqs_, sizeof(csoundPendingFreqs_));
                requestLock.unlock();

                const int lroOs = lroOsFactor_.load(std::memory_order_relaxed);
                csoundCompileInFlight_.store(true, std::memory_order_release);
                csoundCompileThread_ = std::thread([this, sr, blockSize, targetIdx, activeReadyBefore,
                                                     textCopy, epochsCopy, freqsCopy, myGeneration, lroOs,
                                                     noFadeCopy]
                {
                    bool ok = false;
                    {
                        std::lock_guard<std::mutex> lock(csoundLifecycleMutex_);
                        ok = csoundEngines_[targetIdx].prepare(sr, blockSize,
                                textCopy.isEmpty() ? nullptr : textCopy.toRawUTF8(), lroOs);
                        // primeForTakeover seeds the NEW engine's voice phase/
                        // freq state from the OLD (still-active) engine so a
                        // held note's crossfade doesn't re-strike — only
                        // meaningful when there IS an old active engine to
                        // hand off from (the fade case). The instant-adopt
                        // case has no prior audible engine, so there is
                        // nothing to prime from and no fade to prepare for.
                        if (ok && activeReadyBefore)
                            csoundEngines_[targetIdx].primeForTakeover(epochsCopy.data(), freqsCopy.data());
                    }

                    // Latest-wins (spec S4, guard case 6): if a NEWER request
                    // arrived while this compiled, discard this result
                    // unconditionally — even on success — and let the next
                    // handleAsyncUpdate (triggered below) pick up the newer
                    // text instead. Never publish a stale swap target.
                    bool stillCurrent = false;
                    bool giveBackFailed = false;
                    {
                        std::lock_guard<std::mutex> lock(csoundRequestMutex_);
                        stillCurrent = (myGeneration == csoundSwapRequestGeneration_);
                        if (stillCurrent)
                            csoundCompileErrorText_ = ok ? juce::String()
                                : juce::String("Csound orchestra compile failed (see console log)");
                        // Stop's give-back (#36): settled either way, and asked
                        // again once if it failed.
                        if (stillCurrent && myGeneration == lroGiveBackGeneration_)
                        {
                            lroGiveBackGeneration_ = 0;
                            giveBackFailed = ! ok;
                            if (giveBackFailed)
                            {
                                lroGiveBackRetryGeneration_ = myGeneration;
                                lroGiveBackRetryText_ = textCopy;
                            }
                        }
                    }
                    if (giveBackFailed)
                        lroGiveBackRetryOwed_.store(true, std::memory_order_release);

                    // Only the genuine fade case (an already-ready engine gets
                    // replaced) arms the crossfade machinery. The instant-adopt
                    // case compiled directly into csoundActiveIdx_, so it is
                    // already live — arming csoundSwapPending_ here would tell
                    // processBlock to fade INTO the same index it's already
                    // playing, which is a no-op at best and a self-referential
                    // fade at worst.
                    if (ok && stillCurrent && activeReadyBefore)
                    {
                        csoundSwapNoFade_.store(noFadeCopy, std::memory_order_release);
                        csoundSwapPending_.store(true, std::memory_order_release);
                    }

                    csoundCompileInFlight_.store(false, std::memory_order_release);
                    triggerAsyncUpdate();   // re-check: a newer request may be queued
                });
            }
        }
    }

    // The rest is CC-Learn, which only triggers this async update while a learn is
    // armed; a button-only update (above) has nothing more to do.
    if (! midiLearnActive.load(std::memory_order_acquire))
        return;

    const int target = midiLearnTargetCc.load(std::memory_order_acquire);
    if (target < 0 && midiLearnParamId.isNotEmpty())
        return;   // the update was another request's (an XL button, a voice); the learn waits on
    const int cc = target < 0 ? -1 : (target & 0xff);
    const bool fromXl = target >= 0 && (target & static_cast<int>(kCcFromXl)) != 0;
    if (cc < 0 || cc >= 128 || midiLearnParamId.isEmpty())
    {
        midiLearnActive.store(false, std::memory_order_release);
        midiLearnParamId.clear();
        sendLearnLed(false, -1);
        if (onMidiLearnStateChanged) onMidiLearnStateChanged(false, -1);
        return;
    }

    auto* param = parameters.getParameter(midiLearnParamId);
    if (param == nullptr)
    {
        midiLearnActive.store(false, std::memory_order_release);
        midiLearnParamId.clear();
        sendLearnLed(false, -1);
        if (onMidiLearnStateChanged) onMidiLearnStateChanged(false, -1);
        return;
    }

    {
        // The binding answers the device it was learned from, and no other.
        const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
        auto& m = (fromXl ? xlLearned_ : ccMappings_)[static_cast<size_t>(cc)];
        m.paramId  = midiLearnParamId;
        m.param    = param;
        m.minNorm  = 0.0f;
        m.maxNorm  = 1.0f;
    }

    midiLearnActive.store(false, std::memory_order_release);
    midiLearnParamId.clear();
    midiLearnTargetCc.store(-1, std::memory_order_release);
    if (fromXl)
        showXlLearnLed(cc, true);
    if (onMidiLearnStateChanged)
        onMidiLearnStateChanged(false, cc | (fromXl ? static_cast<int>(kCcFromXl) : 0));
}

int T5ynthProcessor::findBoundCc(const juce::String& paramId, bool fromXl) const
{
    const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
    const auto& table = fromXl ? xlLearned_ : ccMappings_;
    for (int cc = 0; cc < 128; ++cc)
        if (table[static_cast<size_t>(cc)].paramId == paramId)
            return cc;
    return -1;
}

// ── MIDI Output (LED feedback) ─────────────────────────────────────────────

void T5ynthProcessor::openMidiOutputDevice(const juce::String& deviceId, bool restoringState)
{
    closeMidiOutputDevice();
    if (deviceId.isEmpty()) return;

    // openDevice can block — call before acquiring the lock.
    auto device = juce::MidiOutput::openDevice(deviceId);
    if (!device) return;

    bool isXL = false;
    {
        const juce::SpinLock::ScopedLockType lock(midiOutputLock_);
        midiOutputDevice_   = std::move(device);
        midiOutputDeviceId_ = deviceId;
        // The original check for the full product name silently never matched the Mk3
        // and auto-apply never fired (the XL stayed in Custom mode → warm default LEDs =
        // the "orange cast").
        const auto outName = midiOutputDevice_->getName();
        isXL = LaunchControlXLLeds::isXlPort(outName);
        xlOutputOpen_.store(isXL, std::memory_order_relaxed);
        midiOutputEchoes_ = LaunchControlXLLeds::portEchoesDawMode(outName);
        xlOnDawPort_.store(isXL && LaunchControlXLLeds::isDawPort(outName), std::memory_order_relaxed);
    }

    // Selecting (or restoring) a Launch Control XL output is self-sufficient: auto-apply the
    // DAW-mode mapping so the faders/encoders bind and the LEDs light without a manual "XL
    // Map" click ("Dropdown = verbindlich aktiv"). Deferred to the message thread via the
    // shared AsyncUpdater because applyXLDefaultBindings sends SysEx + starts a Timer +
    // takes setValueNotifyingHost-class locks; triggerAsyncUpdate is safe from any thread,
    // so this also covers the setStateInformation restore path that may run off-message.
    if (isXL)
    {
        // Not on a restore unless the standalone can tell what a fader wrote: that runs
        // unasked, and a player's volume would jump to full.
        if (! restoringState || LaunchControlXLLeds::midiSourcesKnown.load(std::memory_order_relaxed))
            xlFaderGainsResetReq_.store(true, std::memory_order_release);
        xlAutoApplyReq_.store(true, std::memory_order_release);
        triggerAsyncUpdate();
    }
}

void T5ynthProcessor::closeMidiOutputDevice()
{
    {
        const juce::SpinLock::ScopedLockType lock(midiOutputLock_);
        if (midiOutputDevice_ != nullptr && dawModeActive_.load(std::memory_order_acquire))
        {
            // Restore the device to standalone/custom mode before we stop driving it.
            // Sent directly (not via sendMidiOutputMessage) because we already hold the
            // lock — the SpinLock is non-recursive.
            if (midiOutputEchoes_)
                LaunchControlXLLeds::countDawModeSwitch(false);
            try { midiOutputDevice_->sendMessageNow(LaunchControlXLLeds::dawMode(false)); } catch (...) {}
        }
        dawModeActive_.store(false, std::memory_order_release);
        midiOutputDevice_.reset();
        midiOutputDeviceId_.clear();
    }
    // Tear down the XL device layer so a disconnected/!XL output stops shadowing user
    // CC-learns. Separate lock scope — ccMappingLock_ is NEVER nested with midiOutputLock_.
    {
        const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
        xlDefaults_.fill({});
        relEncoderAccum_.fill(0.0f);   // drop any parked relative-encoder remainder with the bindings
    }
    // After the layer is gone: until then a player's CC 7 would still find the fader's binding.
    xlOnDawPort_.store(false, std::memory_order_relaxed);
    xlOutputOpen_.store(false, std::memory_order_relaxed);
    xlInCustomMode_.store(false, std::memory_order_relaxed);
    xlAutoApplyReq_.store(false, std::memory_order_release);   // or the layer comes back with no output
}

void T5ynthProcessor::sendMidiOutputMessage(const juce::MidiMessage& msg)
{
    // Message thread only — MidiOutput::sendMessageNow is not audio-thread-safe.
    const juce::SpinLock::ScopedLockType lock(midiOutputLock_);
    if (!midiOutputDevice_) return;
    try { midiOutputDevice_->sendMessageNow(msg); } catch (...) {}
}

void T5ynthProcessor::sendXlOutputMessage(const juce::MidiMessage& msg)
{
    // Only to an XL: the output and xlOutputOpen_ change together under this lock, so
    // a swap to another device between a check and the send cannot slip a message
    // meant for the XL's lights to it.
    const juce::SpinLock::ScopedLockType lock(midiOutputLock_);
    if (!midiOutputDevice_ || !xlOutputOpen_.load(std::memory_order_relaxed)) return;
    try { midiOutputDevice_->sendMessageNow(msg); } catch (...) {}
}

void T5ynthProcessor::sendLearnLed(bool learning, int boundCc)
{
    if (learning)
    {
        // No LED change on learn-start — the XL has no knob-ring LEDs to blink.
        // Amber pulse could be added here in future (button-row Phase 2).
        return;
    }
    if (boundCc >= 0 && xlOutputOpen_.load(std::memory_order_relaxed))
    {
        const int note = LaunchControlXLLeds::ccToLedNote(boundCc);
        if (note >= 0)
            sendMidiOutputMessage(LaunchControlXLLeds::ledOn(note, LaunchControlXLLeds::kColorBound));
    }
}

void T5ynthProcessor::applyXLDefaultBindings()
{
    // Host LED control requires the device in DAW mode (programmer's ref p.8-12);
    // a Custom Mode's LEDs cannot be recoloured by the host. Enable it first so the
    // deferred LED burst below is honoured. (User must select the XL's "DAW" USB
    // port; faders/knobs then transmit on ch16, which is what resolveCcMapping tells
    // fader 3 and 7 apart by.) Flag DAW mode active ONLY if a device actually
    // received the enable, and write the flag under the lock that guards it.
    {
        const juce::SpinLock::ScopedLockType lock(midiOutputLock_);
        if (midiOutputDevice_ != nullptr)
        {
            // Counted BEFORE sending so the echo filter in processBlock already
            // expects it if the OS MIDI stack loops back 0x9F 0x0C 0x7F. (Counting
            // after the send leaves a moment where the loopback arrives unexpected,
            // causing a stuck voice.)
            dawModeActive_.store(true, std::memory_order_release);
            if (midiOutputEchoes_)
                LaunchControlXLLeds::countDawModeSwitch(true);
            try { midiOutputDevice_->sendMessageNow(LaunchControlXLLeds::dawMode(true)); } catch (...) {}
        }
    }

    populateXLDefaultBindings();

    // Defer the LED burst so the device has time to finish entering DAW mode before
    // the colours arrive — otherwise the first XL-Map click leaves the LEDs dark.
    // Owned one-shot timer (not callAfterDelay) so ~T5ynthProcessor can cancel a
    // pending burst deterministically; capturing `this` is safe because the timer's
    // lifetime is bounded by the processor's and it is stopped before teardown.
    xlLedTimer_.fn = [this] { lightXLLeds(); };
    xlLedTimer_.startTimer(100);
}

void T5ynthProcessor::populateXLDefaultBindings()
{
    // Build the XL DEVICE layer from the fixed Page-1 layout. This writes xlDefaults_ — a
    // table separate from the preset-controlled ccMappings_ — so it is immune to preset
    // loads and is never serialized. No SysEx / no LED / no DAW-mode handshake here, so it
    // is safe to call from any thread. Resolve param pointers off the lock first.
    struct PendingEntry { int cc; CcMapping m; };
    std::vector<PendingEntry> pending;
    pending.reserve(LaunchControlXLLeds::kPage1Count + LaunchControlXLLeds::kExtMapCount);

    // Helper: resolve one Binding into a PendingEntry (shared by kPage1 + kExtMap)
    auto addBinding = [&](const lcxl3_detail::Binding& b)
    {
        if (b.cc < 0 || b.cc >= 128) return;
        auto* param = parameters.getParameter(b.paramId);
        if (!param) return;
        CcMapping m;
        m.paramId = b.paramId;
        m.param   = param;
        m.minNorm = b.minNorm;
        m.maxNorm = b.maxNorm;
        pending.push_back({ b.cc, std::move(m) });
    };

    for (int i = 0; i < LaunchControlXLLeds::kPage1Count; ++i)
        addBinding(LaunchControlXLLeds::kPage1[i]);

    for (int i = 0; i < LaunchControlXLLeds::kExtMapCount; ++i)
        addBinding(LaunchControlXLLeds::kExtMap[i]);

    {
        const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
        xlDefaults_.fill({});                                          // rebuild the whole device layer
        relEncoderAccum_.fill(0.0f);                                   // reset relative-encoder remainder on rebind
        for (auto& e : pending)
            xlDefaults_[static_cast<size_t>(e.cc)] = std::move(e.m);
    }
}

// XL DAW-mode action-button assignments. The SAME constants drive both the LED colour
// (lightXLLeds) and the action dispatch (handleXLButtonPress) so a button's light always
// matches what it does. The two bottom button rows (programmer's ref p.9) are laid out:
//   TOP row    CC 37-44: Generate, then the 7 Re-Prompt stances (reprompt_stance 0-6).
//   BOTTOM row CC 45-52: Snap 1-4, Cache 4/Off, a.s.a.p./4 bars, Step/Gen, Panic.
// Transport lives on the dedicated LEFT transport buttons (Play 116 / Record 118).
static constexpr int kXLBtnGenerate    = 37;   // top row 1 → trigger generation (+ force regen = Manual)
static constexpr int kXLReStanceFirst  = 38;   // top row 2-8 → reprompt_stance index 0-6
static constexpr int kXLReStanceLast   = 44;
static constexpr int kXLSnapFirst      = 45;   // bottom row 1-4 → snapshot slots 1-4
static constexpr int kXLSnapLast       = 48;
static constexpr int kXLBtnCache       = 49;   // bottom row 5 → toggle inference cache 4↔Off
static constexpr int kXLBtnGenTiming   = 50;   // bottom row 6 → toggle drift_regen a.s.a.p.↔4 bars
static constexpr int kXLBtnStepGen     = 51;   // bottom row 7 → cycle seq_engine (Step → Phrase → Gen)
static constexpr int kXLBtnPanic       = 52;   // bottom row 8 → MIDI panic (all notes off)
static constexpr int kXLBtnPlay        = 116;  // ▶ left transport → toggle seq_running (transport)
static constexpr int kXLBtnRecord      = 118;  // ● left transport → cycle seq_engine (Step → Phrase → Gen)

void T5ynthProcessor::lightXLLeds()
{
    // The burst is deferred, and the output may have changed to another device since.
    if (! xlOutputOpen_.load(std::memory_order_relaxed))
        return;

    // Deferred DAW-mode device setup (runs ~100 ms after the mode switch, once the XL
    // has entered DAW mode). First put the three encoder rows into RELATIVE mode so the
    // endless encoders nudge the bound param instead of jumping to an absolute position.
    for (int row = 0; row < 3; ++row)
        sendXlOutputMessage(LaunchControlXLLeds::encoderRelativeMode(row, true));

    // NOTE: Fader Pickup (soft takeover, LaunchControlXLLeds::faderPickup(true)) is left
    // OFF on purpose. The user reported jumping ENDLESS ENCODERS — fixed by relative mode
    // above; physical faders are absolute and SHOULD move the param immediately on touch.
    // Enabling pickup would make a fader dead until swept past its current value, an
    // unrequested trade-off. Re-enable here only if jump-free faders are explicitly wanted.

    // Light all XL Page-1 LEDs in their module accent colour (honoured only in DAW
    // mode). ccToLedNote()==-1 skips controls with no LED; sendMidiOutputMessage is
    // a no-op when no output device is open.
    for (const auto& b : LaunchControlXLLeds::kPage1)
    {
        const int note = LaunchControlXLLeds::ccToLedNote(b.cc);
        if (note >= 0)
            sendXlOutputMessage(LaunchControlXLLeds::ledOn(note, b.color));
    }

    // Bottom two button rows — FUNCTION legend (DAW mode only). The faders themselves have
    // NO LED (programmer's ref p.11), so their kPage1 module colours are invisible; these
    // buttons carry the action legend instead. Control-index == CC for buttons (p.9), so
    // send the CC directly. Colours are STATIC group accents drawn from the existing module
    // palette — LEDs that track the live active stance / cache / timing / Step-Gen state are
    // a deliberate follow-up.
    //
    // Both rows CC 37-52 and the LEFT transport buttons; the colours are in xlBaseLedColour.
    for (int cc = kXLBtnGenerate; cc <= kXLBtnPanic; ++cc)
        sendXlOutputMessage(LaunchControlXLLeds::ledOn(cc, xlBaseLedColour(cc)));
    sendXlOutputMessage(LaunchControlXLLeds::ledOn(kXLBtnPlay,   xlBaseLedColour(kXLBtnPlay)));
    sendXlOutputMessage(LaunchControlXLLeds::ledOn(kXLBtnRecord, xlBaseLedColour(kXLBtnRecord)));

    // What was learned on the XL shows over the layout colour.
    std::array<bool, 128> learned {};
    {
        const juce::SpinLock::ScopedLockType lock(ccMappingLock_);
        for (size_t i = 0; i < xlLearned_.size(); ++i)
            learned[i] = xlLearned_[i].param != nullptr;
    }
    for (int cc = 0; cc < 128; ++cc)
        if (learned[static_cast<size_t>(cc)])
            showXlLearnLed(cc, true);
}

int T5ynthProcessor::xlBaseLedColour(int cc) noexcept
{
    // TOP row CC 37-44: Generate (white) + the 7 Re-Prompt stances (periwinkle = Gen family).
    if (cc == kXLBtnGenerate)                               return lcxl3_detail::rgb(127, 127, 127); // ◆ Generate
    if (cc >= kXLReStanceFirst && cc <= kXLReStanceLast)    return LaunchControlXLLeds::kColorGen;   // Re-Prompt stance
    // BOTTOM row CC 45-52: Snap 1-4 (gold = LFO) · Cache (amber = Env) · a.s.a.p./4 bars (red-orange = Drift) ·
    // Engine Step/Phrase/Gen (violet = Filter) · Panic (red).
    if (cc >= kXLSnapFirst && cc <= kXLSnapLast)            return LaunchControlXLLeds::kColorLfo;   // Snap 1-4
    if (cc == kXLBtnCache)                                  return LaunchControlXLLeds::kColorEnv;   // Cache 4/Off
    if (cc == kXLBtnGenTiming)                              return LaunchControlXLLeds::kColorDrift; // a.s.a.p./4 bars
    if (cc == kXLBtnStepGen)                                return LaunchControlXLLeds::kColorFilter;// engine cycle
    if (cc == kXLBtnPanic)                                  return lcxl3_detail::rgb(127, 0, 0);     // Panic
    // LEFT transport buttons: Play ▶ green, Record ● periwinkle (engine cycle).
    if (cc == kXLBtnPlay)                                   return LaunchControlXLLeds::kColorVol;   // ▶ transport
    if (cc == kXLBtnRecord)                                 return LaunchControlXLLeds::kColorGen;   // ● engine cycle
    // Faders and encoders: their module accent from the Page-1 layout.
    for (const auto& b : LaunchControlXLLeds::kPage1)
        if (b.cc == cc)
            return b.color;
    return -1;
}

void T5ynthProcessor::handleXLButtonPress(int cc)
{
    // Audio-thread dispatch for an XL DAW-mode button press edge. Every action that sets a
    // parameter or calls into the editor is DEFERRED to the message thread
    // (handleAsyncUpdate) via an atomic request + paramHandoff_.requestAsyncUpdate(), because
    // setValueNotifyingHost / editor callbacks lock and must never run on the audio thread -
    // and neither may triggerAsyncUpdate, which posts to the message queue under its lock.
    // Only Panic acts inline (it just raises an atomic flag consumed in processBlock).
    // The two range groups (stances, snapshots) are handled first; the rest are exact CCs.

    if (cc >= kXLReStanceFirst && cc <= kXLReStanceLast)   // top row 2-8 → reprompt_stance 0-6
    {
        xlRepromptStanceReq_.store(cc - kXLReStanceFirst, std::memory_order_release);
        paramHandoff_.requestAsyncUpdate();
        return;
    }
    if (cc >= kXLSnapFirst && cc <= kXLSnapLast)           // bottom row 1-4 → snapshot slot 1-4
    {
        xlSnapshotReq_.store(cc - kXLSnapFirst + 1, std::memory_order_release);
        paramHandoff_.requestAsyncUpdate();
        return;
    }

    switch (cc)
    {
        case kXLBtnGenerate:
            xlGenerateReq_.store(true, std::memory_order_release);
            paramHandoff_.requestAsyncUpdate();
            break;
        case kXLBtnCache:
            xlCacheToggleReq_.store(true, std::memory_order_release);
            paramHandoff_.requestAsyncUpdate();
            break;
        case kXLBtnGenTiming:
            xlGenTimingToggleReq_.store(true, std::memory_order_release);
            paramHandoff_.requestAsyncUpdate();
            break;
        case kXLBtnStepGen:   // dedicated bottom-row engine button, same cycle as Record
        case kXLBtnRecord:
            xlSeqModeToggleReq_.store(true, std::memory_order_release);
            paramHandoff_.requestAsyncUpdate();
            break;
        case kXLBtnPlay:
            xlSeqToggleReq_.store(true, std::memory_order_release);
            paramHandoff_.requestAsyncUpdate();
            break;
        case kXLBtnPanic:
            requestMidiPanic();
            break;
        default:
            break;
    }
}
