#include "VoiceManager.h"
#include "CsoundEngine.h"

namespace
{
constexpr bool kSamplerDebugLogging = false;

// The guard has to sit at the CALL SITE, not in the body. Every call here
// builds its message by concatenating juce::Strings, and that concatenation is
// evaluated BEFORE the call -- an `if constexpr` inside the function cannot
// reach it. Measured: eleven heap allocations per poly note-on, twenty-four
// with a sample loaded, on the audio thread, in a build where the logging is
// switched off. A sequencer at 1/32 and 240 BPM is some 350 malloc calls per
// second there, which is the one thing the audio thread must never do.
#define T5_SAMPLER_DEBUG_LOG(...) \
    do { if constexpr (kSamplerDebugLogging) samplerVoiceDebugLog (__VA_ARGS__); } while (false)

void samplerVoiceDebugLog(const juce::String& message)
{
    if constexpr (kSamplerDebugLogging)
    {
        juce::Logger::writeToLog("[SamplerDebug] " + message);
        juce::FileOutputStream out(juce::File("/tmp/t5ynth_sampler_debug.log"));
        if (out.openedOk())
        {
            out << "[SamplerDebug] " << message << juce::newLine;
            out.flush();
        }
    }
}

const char* engineModeName(SynthVoice::EngineMode mode)
{
    switch (mode)
    {
        case SynthVoice::EngineMode::Sampler:   return "Sampler";
        case SynthVoice::EngineMode::Wavetable: return "Wavetable";
        case SynthVoice::EngineMode::Freeze:    return "Granular";
        case SynthVoice::EngineMode::Csound:    return "Csound";
    }
    return "?";
}

void equalPowerPan(float pan, float& left, float& right)
{
    pan = juce::jlimit(-1.0f, 1.0f, pan);
    const float angle = (pan + 1.0f) * juce::MathConstants<float>::pi * 0.25f;
    // √2 normalization: CENTER gain = cos(π/4)·√2 = 1.0 (unity), not the bare
    // equal-power 0.707. This is the ONLY pan-law point in the mixer and it is applied
    // ONLY to generative-strand voices (sourceId 0-3); step/manual voices use the
    // full-level stereo passthrough (gain 1.0). With the bare 0.707 a centered gen
    // strand sat ~3 dB BELOW a step note, so switching STEP↔GEN jumped in loudness —
    // the "GenSeq→StepSeq verändert Lautstärke" bug. Unity-center makes a centered gen
    // strand match the passthrough level exactly (mono voice → sampleMono·1.0 = s, same
    // as step's sampleLeft/sampleRight). Still constant power (left²+right² = 2 for all
    // pan), so the stereo spread is unchanged and perceived loudness stays flat as a
    // strand pans; only the absolute reference rises to meet the centered passthrough.
    constexpr float kUnityCenter = juce::MathConstants<float>::sqrt2;  // 1.41421356…
    left  = kUnityCenter * std::cos(angle);
    right = kUnityCenter * std::sin(angle);
}
}

void VoiceManager::prepare(double sampleRate, int samplesPerBlock)
{
    sr = sampleRate;
    maxBlockSize = samplesPerBlock;
    // Sized before the voices are handed pointers into it — the 3 s ceiling
    // SynthVoice::updateSamplerPreStretchNorm clamps its analysis window to.
    dcaAnalysisScratch.assign(static_cast<size_t>(sampleRate * 3.0), 0.0f);
    for (auto& v : voices)
    {
        v.prepare(sampleRate, samplesPerBlock);
        v.setDcaAnalysisScratch(dcaAnalysisScratch.data(),
                                static_cast<int>(dcaAnalysisScratch.size()));
    }
    for (auto& scratch : voiceScratch)
        scratch.resize(static_cast<size_t>(samplesPerBlock));
    for (auto& scratch : voiceScratchRight)
        scratch.resize(static_cast<size_t>(samplesPerBlock));
    voicePan.fill(0.0f);
    voiceSourceId.fill(-1);
    voiceMidiChannel_.fill(0);
    voiceStartedByHand_.fill(false);
    voiceExprChannel_.fill(0);
    voiceMpePressure_.fill(0.0f);
    sustainedVoice.fill(false);
    sostenutoVoice.fill(false);
    sostenutoReleasedVoice.fill(false);
    polyPressureByNote.fill(0.0f);
    // With the latch, never without it: a mask left standing suppresses every
    // later clear AND every later first-finger reset for that note number, so
    // one held key across a stream restart would deafen that pitch for good.
    keyDownChannels_.fill(0);
    keysDown_ = 0;
    bufferedPress_.fill(false);
    freshPresses_ = 0;
    channelPressure = 0.0f;
    modWheelPressure = 0.0f;
    breathPressure = 0.0f;
    expressionGain = 1.0f;
    channelVolumeGain = 1.0f;
    pitchBendSemitones = 0.0f;
    for (auto& v : voices) v.setPerVoicePitchBend(0.0f);
    sustainPedalDown = false;
    sostenutoPedalDown = false;
    softPedalDown = false;
    currentGain = 1.0f;
    targetGain = 1.0f;
    gainRampSamplesLeft = 0;
}

void VoiceManager::reset()
{
    for (auto& v : voices)
        v.reset();
    noteOnCounter = 0;
    currentGain = 1.0f;
    targetGain = 1.0f;
    gainRampSamplesLeft = 0;
    currentSamplerMaster_ = nullptr;
    currentWavetableMaster_ = nullptr;
    currentFreezeMaster_ = nullptr;
    for (auto& m : voiceSamplerMaster_) m.store(nullptr, std::memory_order_relaxed);
    for (auto& m : voiceOscMaster_) m.store(nullptr, std::memory_order_relaxed);
    for (auto& m : voiceFreezeMaster_) m.store(nullptr, std::memory_order_relaxed);
    hasCurrentBlockParams_ = false;
    droneVoiceIndex = -1;
    droneNote = -1;
    voicePan.fill(0.0f);
    voiceSourceId.fill(-1);
    voiceMidiChannel_.fill(0);
    voiceStartedByHand_.fill(false);
    voiceExprChannel_.fill(0);
    voiceMpePressure_.fill(0.0f);
    channelTimbre_.fill(SynthVoice::kTimbreRest);
    sustainedVoice.fill(false);
    sostenutoVoice.fill(false);
    sostenutoReleasedVoice.fill(false);
    polyPressureByNote.fill(0.0f);
    // With the latch, never without it: a mask left standing suppresses every
    // later clear AND every later first-finger reset for that note number, so
    // one held key across a stream restart would deafen that pitch for good.
    keyDownChannels_.fill(0);
    keysDown_ = 0;
    bufferedPress_.fill(false);
    freshPresses_ = 0;
    channelPressure = 0.0f;
    modWheelPressure = 0.0f;
    breathPressure = 0.0f;
    expressionGain = 1.0f;
    channelVolumeGain = 1.0f;
    pitchBendSemitones = 0.0f;
    for (auto& v : voices) v.setPerVoicePitchBend(0.0f);
    sustainPedalDown = false;
    sostenutoPedalDown = false;
    softPedalDown = false;
}

void VoiceManager::setBlockParams(const BlockParams& bp)
{
    currentBlockParams_ = bp;
    hasCurrentBlockParams_ = true;
}

// ═══════════════════════════════════════════════════════════════════
// MIDI → Voice allocation
// ═══════════════════════════════════════════════════════════════════

void VoiceManager::noteOn(int note, float velocity, bool isBind, float glideMs,
                           bool lfo1TrigMode, bool lfo2TrigMode, bool lfo3TrigMode,
                           int sourceId, float pan, int mpeChannel)
{
    sourceId = sourceId >= 0 ? juce::jlimit(0, StrandId::Max, sourceId) : -1;
    pan = juce::jlimit(-1.0f, 1.0f, pan);

    // Origin is explicit: mpeChannel 1-16 = external controller note (tracked so
    // per-note pitch bend / pressure / timbre route to it); 0 = internal note
    // (sequencer or arp) which is never part of any MPE zone.
    const int8_t effectiveMidiChannel =
        (mpeChannel >= 1 && mpeChannel <= 16) ? static_cast<int8_t>(mpeChannel) : 0;

    // ── Mono mode: always voice 0, legato (no retrigger if held) ──
    if (voiceLimit == 1)
    {
        // Drone owns voice 0 in mono: seq noteOns are fully suppressed while held.
        if (droneVoiceIndex == 0)
            return;
        auto& v = voices[0];
        v.setTuningTable(tuningHz_);
        if (hasCurrentBlockParams_)
            v.configureForBlock(applyPerformanceControllers(currentBlockParams_));
        bool legato = v.isActive() && !v.isReleasing();
        if (legato || (isBind && v.isActive()))
        {
            const int8_t previousChannel = voiceMidiChannel_[0];
            voiceSourceId[0] = sourceId;
            voicePan[0] = pan;
            voiceMidiChannel_[0] = effectiveMidiChannel;
            voiceStartedByHand_[0] = effectiveMidiChannel > 0
                                || sourceId == kComputerKeyboardSourceId;
            claimExprChannel(0, effectiveMidiChannel);
            voiceMpePressure_[0] = 0.0f;
            // Y's origin is NOT re-captured for a slide under one finger: this
            // branch is the same note continuing to a new pitch, and moving the
            // ground there would move it under a hand that never left the key.
            // It IS re-captured when the finger changes, below, after the
            // conditional noteOn -- which resets the rest itself, so anything
            // set before it is undone.
            // A hold can end WITHOUT a release. Taking this voice over wipes the
            // three flags above, so neither pedal scan will ever see it again and
            // the pitch it was on would keep its poly-pressure latch for the rest
            // of the session -- every later note of that pitch entering at full
            // aftertouch, from any source, until a panic. Asked BEFORE the seed
            // below, because the seed reads the latch; and with this voice
            // excluded, because it still reports the old note at this point.
            const int displacedNote = v.isActive() ? v.getCurrentNote() : -1;
            sustainedVoice[0] = false;
            sostenutoVoice[0] = false;
            sostenutoReleasedVoice[0] = false;
            clearPolyPressureIfReleased(displacedNote, 0);
            v.setPerVoicePitchBend(0.0f);
            v.setAftertouch(pressureForNote(note));
            // Glide pitch without retriggering envelopes
            // (If voice is releasing, re-hold it so it stays alive during glide)
            const bool wasReleasing = v.isReleasing();
            if (wasReleasing)
            {
                v.noteOn(v.getCurrentNote(), velocity, false);
                // Don't retrigger sampler — keep audio continuous
            }
            // A different member channel is a different FINGER. On a channel-
            // rotating MPE controller the mono "legato slide" is the next key
            // played, not the same key sliding, and measuring the new finger
            // against the old one's slide origin put the note off by the
            // difference between the two -- with Y -> Cutoff, the default
            // source, up to several octaves, and a different amount note to
            // note. Re-held voices are re-based too: SynthVoice::noteOn resets
            // timbreRest_ itself, so the origin they would otherwise keep is
            // already gone. A true slide under one finger reaches neither.
            if (effectiveMidiChannel != previousChannel || wasReleasing)
                v.beginTimbre(channelTimbreFor(effectiveMidiChannel));
            v.glideToNote(note, glideMs > 0.0f ? glideMs : 30.0f);
            return;
        }
            // A hold ending without a release -- see the mono legato branch.
        const int displacedNote = v.isActive() ? v.getCurrentNote() : -1;
        if (v.isActive())
            v.beginRestartFade();
        sustainedVoice[0] = false;
        sostenutoVoice[0] = false;
        sostenutoReleasedVoice[0] = false;
        clearPolyPressureIfReleased(displacedNote, 0);
        v.setAftertouch(pressureForNote(note));
        // A fresh note starts on the instrument-wide master. The cache position
        // it will follow is ITS OWN, and nothing has read the new key's lateral
        // position yet - inheriting the displaced note's would put the sound of
        // somebody else's finger under this one.
        clearVoiceEngineMasters(0);
        if (v.getEngineMode() == SynthVoice::EngineMode::Sampler && currentSamplerMaster_ != nullptr)
        {
            v.getSampler().shareBufferFrom(*currentSamplerMaster_);
            T5_SAMPLER_DEBUG_LOG("noteOn mono share voice=0 note=" + juce::String(note)
                                 + " engine=" + juce::String(engineModeName(v.getEngineMode())));
        }
        if (v.getEngineMode() == SynthVoice::EngineMode::Wavetable && currentWavetableMaster_ != nullptr)
            v.getOsc().shareFramesFrom(*currentWavetableMaster_);
        if (v.getEngineMode() == SynthVoice::EngineMode::Freeze && currentFreezeMaster_ != nullptr)
            v.getFreezeEngine().shareBufferFrom(*currentFreezeMaster_);
        v.noteOn(note, velocity, false);
        voiceSourceId[0] = sourceId;
        voicePan[0] = pan;
        voiceMidiChannel_[0] = effectiveMidiChannel;
        voiceStartedByHand_[0] = effectiveMidiChannel > 0
                            || sourceId == kComputerKeyboardSourceId;
        claimExprChannel(0, effectiveMidiChannel);
        voiceMpePressure_[0] = 0.0f;
        v.beginTimbre(channelTimbreFor(effectiveMidiChannel));
        v.setPerVoicePitchBend(0.0f);
        T5_SAMPLER_DEBUG_LOG("noteOn mono trigger voice=0 note=" + juce::String(note)
                             + " velocity=" + juce::String(velocity, 3)
                             + " engine=" + juce::String(engineModeName(v.getEngineMode())));
        v.noteOnTimestamp = ++noteOnCounter;
        v.triggerEpoch = v.noteOnTimestamp;  // genuine fresh strike (D8) — mono, non-legato
        if (lfo1TrigMode) v.getPerVoiceLfo1().reset();
        if (lfo2TrigMode) v.getPerVoiceLfo2().reset();
        if (lfo3TrigMode) v.getPerVoiceLfo3().reset();
        if (v.getEngineMode() == SynthVoice::EngineMode::Sampler && v.getSampler().hasAudio())
        {
            v.getSampler().retrigger();
            T5_SAMPLER_DEBUG_LOG("noteOn mono retrigger voice=0 note=" + juce::String(note));
        }
        if (v.getEngineMode() == SynthVoice::EngineMode::Wavetable)
        {
            v.getSampler().stop();
            v.getOsc().retriggerAutoScan();
        }
        updateGainTarget();
        return;
    }

    // ── Poly: glide handling ──
    if (isBind)
    {
        // Continue the most recently triggered active voice OF THE SAME SOURCE
        // (exclude drone). A bind/slide must never hijack a voice owned by another
        // origin (e.g. a held keyboard note while the step-seq slides): gliding it
        // drifts that voice's currentNote so neither origin's note-off can match it
        // again, stranding the voice held until a panic/restart. Same-source match
        // mirrors noteOff() (sourceId<0 ↔ voiceSourceId<0). The owning source's
        // note-off can then always release the continued voice.
        int newest = -1;
        uint64_t maxTs = 0;
        for (int i = 0; i < voiceLimit; ++i)
        {
            if (i == droneVoiceIndex) continue;
            auto& vi = voices[static_cast<size_t>(i)];
            const bool sourceMatches = sourceId >= 0
                ? voiceSourceId[static_cast<size_t>(i)] == sourceId
                : voiceSourceId[static_cast<size_t>(i)] < 0;
            // The sourceId<0 bucket conflates the step-seq with external MIDI (both
            // pass -1), so also require the same ORIGIN: a step-seq slide (internal,
            // channel 0) must not continue a held external-MIDI note (channel 1-16),
            // which would strand that key's voice. Binds are always internal, so this
            // never blocks a real slide. (channel 0 == internal sequencer/arp.)
            const bool originMatches =
                voiceMidiChannel_[static_cast<size_t>(i)] == effectiveMidiChannel;
            // And it must still be SOUNDING. What that blocks is a corpse: allNotesOff wipes
            // voiceMidiChannel_ to 0 across every release tail, so after a panic
            // a keyboard tail reads as internal (channel 0, sourceId -1) and
            // satisfies originMatches. If the hand played after the line, that
            // tail is also the NEWEST match, so the next sliding step took it --
            // and unlike the mono legato branch, which re-holds what it takes,
            // this one only calls glideToNote. The line did not come back after
            // a transport stop; it faded out where it should have played.
            //
            // It was first justified with "a sliding step schedules no gate-off,
            // so a real slide never arrives at a releasing voice" -- and that is
            // FALSE, measured. slidesToNext is decided at the SOURCE step's
            // note-on from steps[nextIdx].enabled; whether the next step emits a
            // Glide is decided at ITS OWN boundary from steps[prevIdx].enabled
            // and its bindMode. Both inputs are live controls, so the two can
            // disagree: toggling a step's enable while the pattern runs gave 4
            // refusals at 120 BPM and 12 at 300, with no panic anywhere.
            //
            // The guard is kept because what happens there is better, not worse
            // -- the slide falls through to a fresh strike where the old code
            // dragged a corpse, 38 silent blocks against 107 over the same 500.
            // The price is that the Glide silently becomes a strike: triggerEpoch
            // bumps, the sampler retriggers, and in Csound/LRO mode changed2(trig)
            // fires, which this branch exists to avoid. The real repair is to
            // make the sequencer's two decisions agree; that is not this fix.
            //
            // Also not "both sequencers": the generative one never emits Glide or
            // Bind at all (GenerativeSequencer: Articulation::Normal,
            // unconditional), so this branch is unreachable from it.
            //
            // Nor may it be one a pedal alone still holds: its note is over. The
            // slide would take the held tone away and leave the line's note on
            // the pedal's mark, to be cut when the pedal comes up. Reached when
            // a line comes back from velocity 0 in the middle of a slide.
            const bool onPedalOnly = sustainedVoice[static_cast<size_t>(i)]
                                  || sostenutoReleasedVoice[static_cast<size_t>(i)];
            if (vi.isActive() && ! vi.isReleasing() && ! onPedalOnly && sourceMatches && originMatches
                && vi.noteOnTimestamp >= maxTs)
            {
                maxTs = vi.noteOnTimestamp;
                newest = i;
            }
        }
        if (newest >= 0)
        {
            auto& v = voices[static_cast<size_t>(newest)];
            v.setTuningTable(tuningHz_);
            v.setPerVoicePitchBend(0.0f);
            voiceSourceId[static_cast<size_t>(newest)] = sourceId;
            voiceMidiChannel_[static_cast<size_t>(newest)] = effectiveMidiChannel;
            voiceStartedByHand_[static_cast<size_t>(newest)] = effectiveMidiChannel > 0
                                || sourceId == kComputerKeyboardSourceId;
            claimExprChannel(newest, effectiveMidiChannel);
            voiceMpePressure_[static_cast<size_t>(newest)] = 0.0f;
            // No beginTimbre: same reason as the mono legato branch above --
            // this is a continued voice gliding, not a fresh strike.
            //
            // A sixth path that takes a voice off its pitch with nothing
            // released -- see the mono legato branch. Reached whenever a
            // sequencer step carries Glide or Bind, so: play along with a
            // gliding line, touch the pitch it is on, lean, lift. The voice arm
            // rightly keeps the reading while the step's voice still holds that
            // pitch; when the step glides away, nothing was asking any more.
            const int displacedNote = v.isActive() ? v.getCurrentNote() : -1;
            clearPolyPressureIfReleased(displacedNote, newest);
            // And the voice takes the pressure of the pitch it ARRIVES on, the
            // way the mono legato branch and the drone's glide both do. Without
            // it the voice kept the reading of the pitch it left, frozen, while
            // everything that computes its pressure said zero -- so it stayed
            // leaned-into for the rest of its life and then collapsed in one
            // step the moment any wheel, breath or channel-pressure message
            // moved. On aftertouch->DCA that step is full level to silence.
            v.setAftertouch(pressureForNote(note));
            v.glideToNote(note, glideMs);
            // Continued voice is now the newest: keeps it from becoming the steal
            // victim mid-slide, and makes the next same-source bind find it.
            // Deliberately NOT touching v.triggerEpoch here — a poly BIND is a
            // glide continuation, not a fresh strike (D8), so the orchestra's
            // changed2(trig) must not see a change.
            v.noteOnTimestamp = ++noteOnCounter;
            return;
        }
        // No same-source active voice to continue — fall through to a fresh noteOn.
    }

    // Rotate voices: take a FREE voice first, steal the oldest only when every
    // voice is busy. A repeated note (same pitch) MUST land on a fresh voice so
    // the previous note keeps its own voice and rings out its release. The old
    // first priority — re-trigger the SAME-pitch voice — grabbed that voice back
    // and beginRestartFade + retriggered it, so the release was cut dead and the
    // sample onset replayed at full level: the audible "new attack" with no
    // release, on every repeat (sequencer AND manual, same allocation path).
    int idx = findFreeVoice();
    if (idx < 0) idx = stealVoice();

    auto& v = voices[static_cast<size_t>(idx)];
    v.setTuningTable(tuningHz_);
    if (hasCurrentBlockParams_)
        v.configureForBlock(applyPerformanceControllers(currentBlockParams_));

    // A hold ending without a release -- see the mono legato branch.
    const int displacedNote = v.isActive() ? v.getCurrentNote() : -1;
    if (v.isActive())
        v.beginRestartFade();
    sustainedVoice[static_cast<size_t>(idx)] = false;
    sostenutoVoice[static_cast<size_t>(idx)] = false;
    sostenutoReleasedVoice[static_cast<size_t>(idx)] = false;
    clearPolyPressureIfReleased(displacedNote, idx);
    v.setAftertouch(pressureForNote(note));
    clearVoiceEngineMasters(idx);   // see the mono branch above

    if (v.getEngineMode() == SynthVoice::EngineMode::Sampler && currentSamplerMaster_ != nullptr)
    {
        v.getSampler().shareBufferFrom(*currentSamplerMaster_);
        T5_SAMPLER_DEBUG_LOG("noteOn poly share voice=" + juce::String(idx)
                             + " note=" + juce::String(note)
                             + " engine=" + juce::String(engineModeName(v.getEngineMode())));
    }
    if (v.getEngineMode() == SynthVoice::EngineMode::Wavetable && currentWavetableMaster_ != nullptr)
        v.getOsc().shareFramesFrom(*currentWavetableMaster_);
    if (v.getEngineMode() == SynthVoice::EngineMode::Freeze && currentFreezeMaster_ != nullptr)
        v.getFreezeEngine().shareBufferFrom(*currentFreezeMaster_);
    v.noteOn(note, velocity, false);
    voiceSourceId[static_cast<size_t>(idx)] = sourceId;
    voicePan[static_cast<size_t>(idx)] = pan;
    voiceMidiChannel_[static_cast<size_t>(idx)] = effectiveMidiChannel;
    voiceStartedByHand_[static_cast<size_t>(idx)] = effectiveMidiChannel > 0
                        || sourceId == kComputerKeyboardSourceId;
    claimExprChannel(idx, effectiveMidiChannel);
    voiceMpePressure_[static_cast<size_t>(idx)] = 0.0f;
    v.beginTimbre(channelTimbreFor(effectiveMidiChannel));
    v.setPerVoicePitchBend(0.0f);
    T5_SAMPLER_DEBUG_LOG("noteOn poly trigger voice=" + juce::String(idx)
                         + " note=" + juce::String(note)
                         + " velocity=" + juce::String(velocity, 3)
                         + " engine=" + juce::String(engineModeName(v.getEngineMode())));
    v.noteOnTimestamp = ++noteOnCounter;
    v.triggerEpoch = v.noteOnTimestamp;  // genuine fresh strike (D8) — poly, new/stolen voice

    // LFO trigger mode: reset per-voice LFO phase
    if (lfo1TrigMode)
        v.getPerVoiceLfo1().reset();
    if (lfo2TrigMode)
        v.getPerVoiceLfo2().reset();
    if (lfo3TrigMode)
        v.getPerVoiceLfo3().reset();

    // Retrigger sampler if in sampler mode
    if (v.getEngineMode() == SynthVoice::EngineMode::Sampler && v.getSampler().hasAudio())
    {
        v.getSampler().retrigger();
        T5_SAMPLER_DEBUG_LOG("noteOn poly retrigger voice=" + juce::String(idx)
                             + " note=" + juce::String(note));
    }
    if (v.getEngineMode() == SynthVoice::EngineMode::Wavetable)
    {
        v.getSampler().stop();
        v.getOsc().retriggerAutoScan();
    }

    updateGainTarget();
}

void VoiceManager::noteOff(int note, int sourceId, bool forceRelease, int mpeChannel)
{
    sourceId = sourceId >= 0 ? juce::jlimit(0, StrandId::Max, sourceId) : -1;
    // An external note-off names its member channel: the same pitch held on two
    // of them is two notes -- an MPE controller does exactly that when a second
    // finger lands on a key another finger is already holding, or when a
    // repeated note is rotated onto a fresh channel while the first is still
    // down. Matching by pitch alone released BOTH, and the finger still on the
    // key was then pointing at a dying voice. 0 is not a wildcard: it is the
    // origin every internal note carries.
    // Origin, filed exactly as noteOn files it: 0 for everything a sequencer or
    // the arpeggiator plays, 1-16 for a note an external key struck.
    const int8_t effectiveMidiChannel =
        (mpeChannel >= 1 && mpeChannel <= 16) ? static_cast<int8_t>(mpeChannel) : 0;
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        if (i == droneVoiceIndex) continue; // drone holds independent of MIDI noteOff
        auto& v = voices[static_cast<size_t>(i)];
        // Same form as the bind branch, which says why: the sourceId<0 bucket
        // conflates the step sequencer and the arpeggiator with external MIDI,
        // because all three pass -1. `sourceId < 0` as a WILDCARD matched every
        // voice instead -- so a step or arp note-off ended any voice of that
        // pitch, including a key the player was holding. Measured: hold C4,
        // start the sequencer, and the note is cut the first time the pattern
        // reaches that pitch, 0.05 s at 240 BPM, with the finger still down.
        // With the damper down it did not cut the voice but marked it sustained,
        // which is worse: isKeyHeldVoice then reads false under a hand that
        // never moved, claimExprChannel is free to strip that voice's member
        // channel, and lifting the pedal releases a key that was never lifted.
        const bool sourceMatches = sourceId >= 0
            ? voiceSourceId[static_cast<size_t>(i)] == sourceId
            : voiceSourceId[static_cast<size_t>(i)] < 0;
        // ORIGIN, not the expression tag: the key that is being lifted is the
        // key that struck the voice, whatever has since taken the channel over.
        // It is what separates the two halves of that -1 bucket, and it is now
        // required in both directions -- an internal note-off ends internal
        // notes and nothing else. Every caller that means an external key
        // therefore has to name its channel, and all of them do.
        const bool channelMatches = voiceMidiChannel_[static_cast<size_t>(i)]
                                        == effectiveMidiChannel;
        if (v.isActive() && !v.isReleasing() && v.getCurrentNote() == note && sourceMatches
            && channelMatches)
        {
            if (hasCurrentBlockParams_)
                v.configureForBlock(applyPerformanceControllers(currentBlockParams_));
            // The key is up, so this voice stops answering its member channel --
            // here, at the key event, and not at the next note-on. claimExprChannel
            // is a hand-off and only runs from noteOn, but a controller resets its
            // member channel BEFORE the note-on it is preparing: this project's own
            // Osmose capture has CC74 = 0 immediately ahead of 201 of 203 note-ons
            // (section 4a). So the reset burst arrived while the previous note still
            // owned the tag, and every release tail was yanked back to rest a few
            // milliseconds after the key came up -- Y and Z to zero, and the bend
            // in the burst snapping the tail back through the whole per-note
            // range, two octaves at the shipped default of 24 either way.
            //
            // Only at the OWN key-up, which is what keeps a chord held on one
            // channel together: each voice keeps the channel until its own key
            // lifts -- corpus case 33's second half, which fails on the obvious
            // over-broad version of this line (strip every voice carrying the
            // channel) with two keys still down. And never on a voice whose key
            // is still down: no setter reaches expression channel 0 and the idle
            // clear cannot run on a sounding voice, so nothing would ever end
            // that freeze.
            voiceExprChannel_[static_cast<size_t>(i)] = 0;
            const bool heldBySostenuto = ! forceRelease
                                      && StrandId::followsPedals(sourceId)
                                      && sostenutoPedalDown
                                      && sostenutoVoice[static_cast<size_t>(i)];
            if (heldBySostenuto)
                sostenutoReleasedVoice[static_cast<size_t>(i)] = true;

            if (! forceRelease && StrandId::followsPedals(sourceId) && sustainPedalDown)
            {
                sustainedVoice[static_cast<size_t>(i)] = true;
                continue;
            }
            if (heldBySostenuto)
                continue;
            v.noteOff();
            sustainedVoice[static_cast<size_t>(i)] = false;
            sostenutoVoice[static_cast<size_t>(i)] = false;
            sostenutoReleasedVoice[static_cast<size_t>(i)] = false;
        }
    }
    // Poly key pressure is a LATCH indexed by note number, and pressureForNote
    // takes the max -- so it is a FLOOR under everything else that note's voice
    // can receive, MPE Z included. Nothing ever lowered it except a panic, so it
    // outlived the key that set it: press hard in Poly-AT mode, switch the
    // controller to MPE, and that note number stayed pinned at the old pressure
    // for the rest of the session while the finger on it did nothing.
    //
    // Cleared here rather than inside the loop above because the same note
    // number can be sounding on more than one voice, and the drone is scanned
    // too: a drone holding this pitch is still a reason to keep the latch.
    // No refresh after this: measured, the loop that used to stand here visited
    // 13086 voices across a 160 s randomised soak and changed not one value. It
    // cannot fire, because the only quantity that can diverge at a note-off is
    // the latch, and clearPolyPressureIfReleased returns early while any
    // non-releasing voice still holds that pitch -- which is exactly the voice
    // the loop would have refreshed. What it claimed to fix (a drone pinned at a
    // departed finger's pressure, because pressureForNote takes the max and the
    // latch is a FLOOR) is real and is NOT fixed here: the latch's lifetime is a
    // deliberate design, frozen in cases 34/35/37/41/48/53, and narrowing it to
    // hand-started voices breaks all five. Open question, not a side effect.
    clearPolyPressureIfReleased(note);

    // Update gain: held voice count decreased (releasing voices don't count).
    updateGainTarget();
}

void VoiceManager::endLine(int strandId)
{
    if (strandId < 0) return;
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        const auto& v = voices[static_cast<size_t>(i)];
        if (i != droneVoiceIndex && v.isActive() && ! v.isReleasing()
            && voiceSourceId[static_cast<size_t>(i)] == strandId)
            noteOff(v.getCurrentNote(), strandId);
    }
}

void VoiceManager::allNotesOff(bool cutSound)
{
    // The pitches the KEY-UP path ends, so the poly-aftertouch latch of each can
    // be re-asked afterwards exactly as a key-up asks it. Fixed size, on the
    // stack: this runs on the audio thread. The cut path does not fill it --
    // there the whole array goes at once, through resetPerformanceControllers.
    //
    // The two messages part company on WHAT ending a note means. CC 123 is every
    // key coming up: the pedals keep what they hold, a tail already fading is
    // left alone. CC 120 is the stop: every sounding voice is cut over the
    // synth's declick floor, no pedal is asked, and a tail already fading is cut
    // too. Before that split existed both did the key-up, so a panic left up to
    // ten seconds of release standing -- measured 1980 ms at a 2 s release, with
    // the message and without it alike.
    int endedNotes[MAX_VOICES];
    int endedCount = 0;

    for (int i = 0; i < MAX_VOICES; ++i)
    {
        auto& v = voices[static_cast<size_t>(i)];
        if (! v.isActive())
            continue;
        // A voice already on its way out is left alone on the KEY-UP path.
        // ADSREnvelope::beginRelease sets releaseStartLevel = currentLevel and
        // restarts the ramp from zero samples, so a second noteOff() here does
        // not hurry the note along -- it starts its release over. Measured with
        // a 2 s release, a note let go and 0.58 s into its tail: 337 blocks to
        // silence instead of 243, so the message LENGTHENED the fading chord by
        // 546 ms. Backwards for CC 123, which is meant to be a key-up, and
        // backwards for CC 120, which is defined as envelopes to zero as fast
        // as possible -- which is cutSound() below, and the reason this skip
        // is on the key-up path only. A fading voice is exactly what the cut
        // is FOR; it is only noteOff that must not be repeated on one.
        if (! cutSound && v.isReleasing())
            continue;
        if (cutSound)
        {
            // Every active voice, releasing or not, and no pedal is asked:
            // both pedals are cleared below anyway, and a message that means
            // "stop" cannot leave the damper an opinion. No pitch is recorded
            // here -- the latch is not asked note by note on this path,
            // resetPerformanceControllers clears the whole array below.
            v.cutSound();
            continue;
        }
        // CC 123 is every key coming up at once and nothing else, so it takes
        // the same three steps a single key-up takes. The MIDI spec is explicit
        // that this message is not a panic and that the damper may go on
        // holding what it holds; CC 120 is the panic, and it is the branch
        // below.
        //
        // "The same steps" is exact for an external key and for the machine's
        // own notes. It is NOT exact for the computer keyboard: noteOff gates
        // both pedal branches on StrandId::followsPedals, which leaves the
        // computer keyboard's 15 out, so a real key-up there goes straight through the damper while
        // this holds it. Measured, damper down: key-up 0 voices held, CC 123 1.
        // The odd one out is the key-up -- a damper should hold those notes --
        // so this is left as it is and the gap is recorded where it belongs.
        if (! cutSound)
        {
            // The key is up, so the voice stops answering its member channel --
            // the same line noteOff runs, for the same reason: a controller's
            // reset burst must not land on the tail.
            voiceExprChannel_[static_cast<size_t>(i)] = 0;
            // The drone is not a key, so no pedal has a claim on it -- exactly
            // the reason noteOff gates its own two pedal branches rather than
            // applying them to everything. Letting a pedal keep it here left an
            // ORPHAN: the handle below is cleared either way, and clearDroneNote
            // early-returns on droneVoiceIndex < 0, so the mouse coming up --
            // the drone's only control -- became a no-op. Measured: one voice
            // still sounding with hasDrone() false, unreachable by the mouse,
            // answering the wheel at Z = 1.0000 with nobody holding anything,
            // a second one added by the next step pressed, and both ending only
            // when a pedal they have nothing to do with was lifted.
            if (i != droneVoiceIndex)
            {
                // Sostenuto is asked FIRST, and the order is not free: it is
                // the order noteOff uses, and the two part company on
                // "sostenuto down, damper down, then sostenuto up". Marking the
                // voice sustained instead leaves releaseSostenutoVoices unable
                // to reach it -- it wants sostenutoReleasedVoice, which the
                // other branch never sets -- so the note is still sounding
                // after the pedal it was caught by has come up. Measured: 1
                // voice standing where this order leaves 0, and where noteOff
                // on the identical gesture leaves 0.
                if (sostenutoPedalDown && sostenutoVoice[static_cast<size_t>(i)])
                {
                    sostenutoReleasedVoice[static_cast<size_t>(i)] = true;
                    continue;
                }
                if (sustainPedalDown)
                {
                    sustainedVoice[static_cast<size_t>(i)] = true;
                    continue;
                }
            }
        }
        endedNotes[endedCount++] = v.getCurrentNote();
        v.noteOff();
    }
    // Both messages end a drone hold: it is a note, and neither message leaves
    // notes standing on purpose. Clearing the handle is load-bearing on BOTH
    // paths, not only the cut: in mono the drone reserves voice 0, and a stale
    // index there makes the synth stop answering the keyboard altogether.
    droneVoiceIndex = -1;
    droneNote = -1;
    if (! cutSound)
    {
        // The same question a key-up asks, for every pitch this actually ended.
        // The processor's own allKeysReleased() that follows covers the pitches
        // a KEY was on -- and only those: it early-returns when no key is down,
        // which is exactly the case a drone or a sequencer note creates. Before
        // this, poly aftertouch pressed hard into a pitch the drone went on
        // holding stayed latched at 0.9449 through CC 123. Not at the note's
        // birth -- a voice is born at no pressure whatever the latch says, and
        // only a writer pushes one in -- but refreshPerformancePressure pushes
        // pressureForVoice into everything that followsLivePressure, and a
        // handless drone, sequencer or arpeggiator note is exactly that. So the
        // next touch of the wheel lifts it there in one block: measured 0.9449
        // on a wheel asking for 0.0079. CC 120 clears the whole array through
        // resetPerformanceControllers below.
        for (int k = 0; k < endedCount; ++k)
            clearPolyPressureIfReleased(endedNotes[k]);
        return;
    }
    sustainedVoice.fill(false);
    sostenutoVoice.fill(false);
    sostenutoReleasedVoice.fill(false);
    resetPerformanceControllers(/*endingEveryNote=*/true);
    // The tags, unconditionally -- which resetPerformanceControllers cannot do
    // for us, because it also runs for CC 121, where nothing was un-owned. Here
    // everything was. The voices are all in their release tail at this point,
    // so they are still "active" and would otherwise keep their member channel
    // for the whole of it: a panic's own dying notes going on obeying the hand,
    // swelling, changing timbre and sliding up to four octaves, because an MPE
    // controller streams X/Y/Z for as long as a finger rests on a key.
    voiceMidiChannel_.fill(0);
    voiceExprChannel_.fill(0);
}

void VoiceManager::setSustainPedal(bool down)
{
    if (sustainPedalDown == down)
        return;

    sustainPedalDown = down;
    if (!sustainPedalDown)
        releaseSustainedVoices();
}

void VoiceManager::setSostenutoPedal(bool down)
{
    if (sostenutoPedalDown == down)
        return;

    sostenutoPedalDown = down;
    if (sostenutoPedalDown)
    {
        for (int i = 0; i < MAX_VOICES; ++i)
        {
            auto& v = voices[static_cast<size_t>(i)];
            const bool manualVoice = StrandId::followsPedals(voiceSourceId[static_cast<size_t>(i)]);
            sostenutoVoice[static_cast<size_t>(i)] = manualVoice && v.isActive() && !v.isReleasing();
            sostenutoReleasedVoice[static_cast<size_t>(i)] = false;
        }
    }
    else
    {
        releaseSostenutoVoices();
    }
}

void VoiceManager::setSoftPedal(bool down)
{
    softPedalDown = down;
}

void VoiceManager::setPitchBendSemitones(float semitones)
{
    pitchBendSemitones = juce::jlimit(-24.0f, 24.0f, semitones);
}

void VoiceManager::setModWheel(float value)
{
    modWheelPressure = juce::jlimit(0.0f, 1.0f, value);
    refreshPerformancePressure();
}

void VoiceManager::setBreathController(float value)
{
    breathPressure = juce::jlimit(0.0f, 1.0f, value);
    refreshPerformancePressure();
}

void VoiceManager::setExpression(float value)
{
    expressionGain = juce::jlimit(0.0f, 1.0f, value);
}

void VoiceManager::setChannelVolume(float value)
{
    channelVolumeGain = juce::jlimit(0.0f, 1.0f, value);
}

void VoiceManager::setChannelPressure(float pressure)
{
    channelPressure = juce::jlimit(0.0f, 1.0f, pressure);
    refreshPerformancePressure();
}

void VoiceManager::setPolyPressure(int note, float pressure, int sourceId)
{
    note = juce::jlimit(0, 127, note);
    // Nothing is pressing that key, so there is no reading to record. This is
    // an ORDER problem, not a filter: the key events of a whole buffer are read
    // at the top of the block, while aftertouch is applied in the sample-
    // accurate walk further down -- so an aftertouch message sitting in the
    // same buffer as the note-off that ended the key arrives after the reading
    // was already closed. At 256 samples that window is under six milliseconds,
    // which a controller streaming pressure hits on most releases; and with the
    // arpeggiator on nothing asks a second time, so the value it re-armed would
    // stand for the session. Note-ons are read in that same pass, so a fresh
    // press and its first aftertouch in one buffer are still in the right order.
    if (keyDownChannels_[static_cast<size_t>(note)] == 0
        || bufferedPress_[static_cast<size_t>(note)])
        return;
    sourceId = sourceId >= 0 ? juce::jlimit(0, StrandId::Max, sourceId) : -1;
    polyPressureByNote[static_cast<size_t>(note)] = juce::jlimit(0.0f, 1.0f, pressure);

    for (int i = 0; i < MAX_VOICES; ++i)
    {
        auto& v = voices[static_cast<size_t>(i)];
        const bool sourceMatches = sourceId < 0
                                || voiceSourceId[static_cast<size_t>(i)] == sourceId;
        // The same boundary refreshPerformancePressure draws, and it has to be
        // drawn here too: poly aftertouch is a live performance control like the
        // wheel, and this loop reached voices whose key was long up. Press hard,
        // let go, press the same key again and lean on it lightly, and the first
        // note's decaying tail dropped to the new light value in a single block
        // -- a click, not a fade. Under the damper the pedalled voice did the
        // same. The wheel path was closed and this one was not.
        if (v.isActive() && v.getCurrentNote() == note && sourceMatches
            && followsLivePressure(i))
            v.setAftertouch(pressureForVoice(i));
    }
}

void VoiceManager::resetPerformanceControllers(bool endingEveryNote)
{
    // The pedals come UP first, and the order is load-bearing. Each release
    // function defers to the other pedal while that pedal is still down --
    // releaseSustainedVoices hands its voices to sostenuto, releaseSostenutoVoices
    // hands its voices to the damper -- so calling them with both flags still
    // true passes a voice held by both from one to the other and back, after
    // which the fill(false) below takes the flags away and nothing can ever
    // release it. RP-015 puts all four pedals at 0 anyway, which is what these
    // two lines say; here they also have to be said BEFORE the calls.
    const bool sustainWasDown = sustainPedalDown;
    const bool sostenutoWasDown = sostenutoPedalDown;
    sustainPedalDown = false;
    sostenutoPedalDown = false;
    softPedalDown = false;
    if (sustainWasDown)
        releaseSustainedVoices();
    if (sostenutoWasDown)
        releaseSostenutoVoices();
    sustainedVoice.fill(false);
    sostenutoVoice.fill(false);
    sostenutoReleasedVoice.fill(false);
    channelPressure = 0.0f;
    modWheelPressure = 0.0f;
    // Breath is KEPT although CC 2 is not on RP-015's list either -- the same
    // criterion the volume below is removed under, answered the other way, so
    // the difference is written down rather than left looking like an oversight.
    // A breath controller RESTS at 0, so zeroing it states where the player
    // actually is; a volume fader rests wherever it was left, so zeroing that
    // states something false. And breath feeds pressureForNote beside the mod
    // wheel, which RP-015 does list.
    breathPressure = 0.0f;
    expressionGain = 1.0f;
    // NOT channelVolumeGain. RP-015 enumerates what Reset All Controllers
    // resets -- modulation to 0, EXPRESSION to 127, the four pedals to 0,
    // RPN/NRPN to null, pitch bend to centre, channel and poly pressure to 0 --
    // and Volume is deliberately not on that list, so a mixer setting survives
    // the message. Resetting it here multiplied every output sample by 1.0
    // regardless of where the fader stood: measured, CC 7 = 40 gives 0.31496,
    // and CC 121 raised the whole instrument to full in one unsmoothed block,
    // +10.03 dB. A DAW sends CC 121 on transport stop and on locate. The
    // expression half above stays, because RP-015 does list CC 11.
    pitchBendSemitones = 0.0f;
    polyPressureByNote.fill(0.0f);
    // NOT keyDownChannels_. This runs for Reset All Controllers (CC 121), whose
    // own effect on notes is limited to lifting the pedals (the two calls at the
    // top of this function, which RP-015 asks for): no key is released, the
    // chord goes on sounding and the hand goes on leaning into it. Dropping
    // the keys here would leave the reading gate shut for every one of them
    // until they are lifted and pressed again -- the
    // instrument deaf to pressure on a chord it is still playing. Resetting
    // controller VALUES is not the hand leaving the keys. A real panic clears
    // the ledger where that belongs, beside the arpeggiator's own allKeysUp.
    // Under CC 121 the pressure follows the same rule every other writer
    // follows, and this was the one that did not: a decaying note and a note the
    // pedal is holding were zeroed too. With aftertouch -> DCA at full that is a note cut off in
    // one block instead of fading -- measured, a hand's tail from level 0.2851
    // to 0.0000 in 5.3 ms, a pedal-held note from 0.629, a sequencer's tail from
    // 0.219. It is the second half of the criterion the gesture tool states:
    // silent as a swell, very audible as a decaying note cut off.
    //
    // A key that is still DOWN is zeroed exactly as before, which is what CC 121
    // asks for and what cases 46 and 49 hold: such a voice passes
    // followsLivePressure, so nothing about the held-chord behaviour changes.
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        auto& v = voices[static_cast<size_t>(i)];
        if (! v.isActive())
        {
            // An idle slot holds nothing anyone can hear, and every note-on
            // clears the per-note bend before it sounds anyway -- all five of
            // them (:219, :271, :360, :443, :1803), and renderBlock clears it
            // again the moment a slot goes idle. Housekeeping, not the seed of
            // the next note.
            v.setPerVoicePitchBend(0.0f);
            continue;
        }
        // Inside THIS function the predicate collapses to "not releasing",
        // because the two calls at the top have already released every voice
        // the pedal flags could disagree about. It is written as the shared
        // predicate anyway: the two must not drift apart, and a future caller
        // that does not lift the pedals first would need the full test.
        const bool followsALiveHand = followsLivePressure(i);
        if (endingEveryNote || followsALiveHand)
        {
            v.setAftertouch(0.0f);
            // RP-015 DOES list Pitch Bend among what this message resets, so a
            // key still down is centred and stays so. The gate is the same one
            // the pressure above uses, for the same reason and with a much
            // bigger number: this reached every voice, so a note whose key was
            // already up snapped by the whole per-note range in one block --
            // measured 47.9941 semitones at the shipped +-48, four octaves,
            // unramped, mid-release, while the level went on decaying. noteOff
            // clears voiceExprChannel_ at the key-up precisely so a
            // controller's between-note reset burst cannot do that (case 58);
            // this writer went around the tag instead of asking it. One block
            // is 5.805 ms at the corpus's 44.1 kHz, 5.333 at the gesture tool's
            // 48 -- the pressure figures above are the gesture tool's.
            //
            // endingEveryNote is NOT in this test, and that is the one place
            // where bend and pressure part company. A panic zeroing the
            // pressure makes the note it is taking away go quiet, which is what
            // a panic is for; a panic centring the bend makes it no quieter at
            // all, only four octaves out of tune on its way. Measured on a key
            // still down, which allNotesOff releases at full level rather than
            // partway through a decay: +47.9941 -> +0.0000 in one block.
            if (followsALiveHand)
                v.setPerVoicePitchBend(0.0f);
        }
    }
    // Only voices that are not sounding. A channel tag is not a controller
    // value -- it is which finger owns the note -- and this runs for CC 121,
    // which releases nothing. Untagging a sounding voice cuts it off from its
    // own member channel's bend, pressure and slide for the rest of its life,
    // with no way back: the tag is only ever written at note-on. A voice that
    // IS sounding here is one a panic has just released, and it loses its tag
    // when it goes idle, exactly as it always did.
    for (int i = 0; i < MAX_VOICES; ++i)
        if (! voices[static_cast<size_t>(i)].isActive())
        {
            voiceMidiChannel_[static_cast<size_t>(i)] = 0;
            voiceStartedByHand_[static_cast<size_t>(i)] = false;
            voiceExprChannel_[static_cast<size_t>(i)] = 0;
        }
    voiceMpePressure_.fill(0.0f);
    // NOT channelTimbre_. It is not a controller value this synth owns -- it is
    // the record of what each channel last CARRIED, kept because a note's Y rest
    // is the CC 74 in force when it BEGAN and MPE controllers send that before
    // the note-on, when no voice holds the channel (the field's own note in the
    // header). Filling it here reset no controller: it asserted that the channel
    // rests at 0 while the finger was somewhere else, and nothing corrected the
    // claim until the finger moved. Measured with a resting CC 74 of 64: the
    // note after the message read Y = +0.5039 where the identical note before it
    // read 0.0000, and a controller that sends CC 74 only on change read its
    // first 6/127 of movement as 70/127. With Y -> Cutoff that is half the
    // filter range, finger at rest, after a transport stop. RP-015 does not list
    // CC 74 among what Reset All Controllers resets.
    //
    // That leaves the field exactly ONE bulk clear in the whole program:
    // reset(), reached only from releaseResources(). prepare() does not clear it
    // and should not -- changing the sample rate does not move the finger, and a
    // fill there would fabricate the same false rest one layer down. Measured:
    // CC 74 = 127, then prepareToPlay(48000), and the memory still reads
    // 1.00000, which is where the finger actually is.
}

namespace
{
    // Bit 0 is everything without a MIDI channel of its own -- the computer
    // keyboard -- and bits 1..16 are the channels. Deliberately NOT folded onto
    // channel 1: a key on the machine's own keyboard and an external key on
    // channel 1 are two fingers, and one of them going up must not take the
    // other's reading with it.
    inline uint32_t keyChannelBit(int midiChannel) noexcept
    {
        return 1u << ((midiChannel >= 1 && midiChannel <= 16) ? midiChannel : 0);
    }
}

void VoiceManager::noteKeyDown(int note, int midiChannel) noexcept
{
    if (note < 0 || note > 127)
        return;
    auto& mask = keyDownChannels_[static_cast<size_t>(note)];
    const uint32_t bit = keyChannelBit(midiChannel);
    if ((mask & bit) != 0)
        return;                       // a note-on re-sent on a channel already down
    // The FIRST finger on a pitch starts its reading over. A second one does
    // not: it leans on the same key number, and the reading is theirs jointly.
    if (mask == 0)
    {
        polyPressureByNote[static_cast<size_t>(note)] = 0.0f;
        ++keysDown_;
    }
    mask |= bit;
}

void VoiceManager::noteKeyDownBuffered(int note, int midiChannel) noexcept
{
    if (note < 0 || note > 127)
        return;
    // Only a FIRST finger creates the hazard. When the key was already down,
    // noteKeyDown performs no reset, and an aftertouch message earlier in this
    // buffer belongs to a finger that was on the key the whole time -- refusing
    // it would throw away a good reading for nothing. A retransmitted note-on
    // and a second finger are both that case, and the corpus names both.
    const bool firstFinger = keyDownChannels_[static_cast<size_t>(note)] == 0;
    noteKeyDown(note, midiChannel);
    if (firstFinger && ! bufferedPress_[static_cast<size_t>(note)])
    {
        bufferedPress_[static_cast<size_t>(note)] = true;
        ++freshPresses_;
    }
}

void VoiceManager::beginBlockKeyEvents() noexcept
{
    if (freshPresses_ == 0)
        return;
    bufferedPress_.fill(false);
    freshPresses_ = 0;
}

void VoiceManager::noteKeyUp(int note, int midiChannel) noexcept
{
    if (note < 0 || note > 127)
        return;
    auto& mask = keyDownChannels_[static_cast<size_t>(note)];
    if (mask == 0)
        return;
    // A key-up that names a channel nothing is down on removes nothing. It used
    // to take the whole entry, on the theory that a lost note-on would otherwise
    // leave the reading standing -- but the entry it takes belongs to whichever
    // fingers ARE down, and there is a plain path to it: the computer keyboard
    // declines to register a key while a replay runs and reports its key-up
    // afterwards all the same, so the key-up of a key that was never registered
    // lands on a pitch another finger is holding.
    mask &= ~keyChannelBit(midiChannel);
    if (mask == 0)
    {
        if (keysDown_ > 0)
            --keysDown_;
        clearPolyPressureIfReleased(note);
    }
}

void VoiceManager::allKeysReleased() noexcept
{
    if (keysDown_ == 0)
        return;
    keyDownChannels_.fill(0);
    keysDown_ = 0;
    bufferedPress_.fill(false);
    freshPresses_ = 0;
    for (int n = 0; n < 128; ++n)
        clearPolyPressureIfReleased(n);
}

void VoiceManager::clearPolyPressureIfReleased(int note, int ignoreVoice) noexcept
{
    if (note < 0 || note > 127)
        return;

    // A finger still on the key is the first and strongest reason to keep it,
    // and it is invisible from here -- see noteKeyDown. Under the arpeggiator
    // this is the ONLY reason there is: between two steps nothing of that pitch
    // is sounding, so the scan below would find nothing and clear the latch on
    // every gap, under a hand that never moved.
    if (keyDownChannels_[static_cast<size_t>(note)] != 0)
        return;

    // The same note number can be sounding on more than one voice, and the
    // drone is scanned too: a drone holding this pitch is still a reason to keep
    // the latch. Releasing voices do not count -- one keeps the pressure its own
    // finger left, exactly as it does when it loses its expression channel.
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        if (i == ignoreVoice)
            continue;
        const auto& v = voices[static_cast<size_t>(i)];
        if (v.isActive() && ! v.isReleasing() && v.getCurrentNote() == note)
            return;
    }
    polyPressureByNote[static_cast<size_t>(note)] = 0.0f;
}

void VoiceManager::claimExprChannel(int voiceIndex, int8_t channel) noexcept
{
    // A member channel is taken over by the newest note struck on it -- but ONLY
    // from voices no finger is on any more. The controller reuses its channels,
    // and without the hand-off the previous note there (releasing, or held by
    // the pedal) keeps following the NEW key's pressure, bend and slide.
    //
    // The isKeyHeldVoice guard is not a refinement, it is the boundary: two
    // notes really can be down on one channel at the same time, and there the
    // channel's expression belongs to BOTH.
    //   - A plain MIDI keyboard on any channel but 1. Channels 2-16 are per-note
    //     routed here whatever the zone says, so a three-note chord held on
    //     channel 2 shares one channel. Stripping the older two would leave only
    //     the last-struck note bending, and the chord would tear apart under the
    //     wheel -- and under pressure and CC74 with it.
    //   - An MPE zone with fewer member channels than fingers, where the
    //     controller doubles two live notes onto one channel. MPE's own rule
    //     there is that the channel's expression applies to every note on it.
    //
    // Since the key-up in noteOff clears the tag itself, every voice this loop
    // could strip now arrives with it already zero -- it is a backstop, kept
    // because it is the only thing that would catch a voice holding a live tag
    // with no finger on it by some other route.
    //
    // It is also what bounds the freeze. A voice that loses the channel keeps
    // the expression its own finger left, which ends with its release or with
    // the pedal -- but on a voice whose key is still DOWN nothing would ever end
    // it: no setter reaches expression channel 0 and the idle clear cannot run
    // on a sounding voice. Its X, Y and Z would be nailed where they stood for
    // as long as the key is held, and maxHeldExpression would keep reading them
    // into the instrument-wide Cache/Snap targets.
    if (channel != 0)
        for (int i = 0; i < MAX_VOICES; ++i)
            if (i != voiceIndex && voiceExprChannel_[static_cast<size_t>(i)] == channel
                && ! isKeyHeldVoice(i))
                voiceExprChannel_[static_cast<size_t>(i)] = 0;

    voiceExprChannel_[static_cast<size_t>(voiceIndex)] = channel;
}

void VoiceManager::setPerVoicePitchBend(int midiChannel, float semitones, float normalised)
{
    if (midiChannel < 1 || midiChannel > 16)
        return;
    const auto ch = static_cast<int8_t>(midiChannel);
    for (int i = 0; i < MAX_VOICES; ++i)
        if (voiceExprChannel_[static_cast<size_t>(i)] == ch)
            voices[static_cast<size_t>(i)].setPerVoicePitchBend(semitones, normalised);
}

void VoiceManager::setChannelPressureForChannel(int midiChannel, float pressure)
{
    if (midiChannel < 1 || midiChannel > 16)
        return;
    pressure = juce::jlimit(0.0f, 1.0f, pressure);
    const auto ch = static_cast<int8_t>(midiChannel);
    for (int i = 0; i < MAX_VOICES; ++i)
        if (voiceExprChannel_[static_cast<size_t>(i)] == ch
            && voices[static_cast<size_t>(i)].isActive())
        {
            // Per-note Z stored separately, then the voice's effective pressure is
            // max(this, zone-wide pressure) — so member and master pressure compose
            // instead of clobbering each other.
            voiceMpePressure_[static_cast<size_t>(i)] = pressure;
            voices[static_cast<size_t>(i)].setAftertouch(pressureForVoice(i));
        }
}

void VoiceManager::setTimbre(int midiChannel, float value)
{
    if (midiChannel < 1 || midiChannel > 16)
        return;
    value = juce::jlimit(0.0f, 1.0f, value);
    // Remembered per channel, because a note's Y REST is the value in force when
    // it began (SynthVoice::beginTimbre) and MPE controllers send it just BEFORE
    // the note-on rather than after. Kept even while no voice holds the channel:
    // that is exactly the moment it is being set for.
    channelTimbre_[static_cast<size_t>(midiChannel)] = value;
    const auto ch = static_cast<int8_t>(midiChannel);
    for (int i = 0; i < MAX_VOICES; ++i)
        if (voiceExprChannel_[static_cast<size_t>(i)] == ch)
            voices[static_cast<size_t>(i)].setTimbre(value);
}

// ═══════════════════════════════════════════════════════════════════
// Per-block rendering
// ═══════════════════════════════════════════════════════════════════

VoiceManager::VoiceOutput VoiceManager::renderBlock(
    juce::AudioBuffer<float>& buffer, const BlockParams& bp,
    const float* lfo1Buf, const float* lfo2Buf, const float* lfo3Buf,
    int startSample, int numSamples, const CsoundEngine* cs)
{
    // Back-compat single-engine convenience (Phase-1 call sites): builds the
    // per-voice pointer array cs->voiceBuffer(vi) once and forwards. Mirrors
    // exactly what this function used to compute inline, per voice, below.
    if (cs == nullptr)
        return renderBlock(buffer, bp, lfo1Buf, lfo2Buf, lfo3Buf, startSample, numSamples,
                            static_cast<const float* const*>(nullptr));

    const float* bufs[CsoundEngine::kMaxVoices];
    for (int vi = 0; vi < CsoundEngine::kMaxVoices; ++vi)
        bufs[vi] = cs->voiceBuffer(vi);
    return renderBlock(buffer, bp, lfo1Buf, lfo2Buf, lfo3Buf, startSample, numSamples, bufs);
}

VoiceManager::VoiceOutput VoiceManager::renderBlock(
    juce::AudioBuffer<float>& buffer, const BlockParams& bp,
    const float* lfo1Buf, const float* lfo2Buf, const float* lfo3Buf,
    int startSample, int numSamples, const float* const* csoundVoiceBufs)
{
    VoiceOutput out;

    // Early exit when no voices are active — buffer already cleared by caller
    if (!hasActiveVoices())
    {
        out.hasActiveVoices = false;
        return out;
    }

    const int numChannels = buffer.getNumChannels();

    // Pass tuning table and configure all active voices once per block
    const BlockParams performanceParams = applyPerformanceControllers(bp);
    for (auto& v : voices)
    {
        v.setTuningTable(tuningHz_);
        if (v.isActive())
            v.configureForBlock(performanceParams);
    }

    // Track which voice was triggered most recently (for pitch mod / DCF)
    int newestIdx = -1;
    uint64_t maxTs = 0;
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        if (voices[static_cast<size_t>(i)].isActive()
            && voices[static_cast<size_t>(i)].noteOnTimestamp >= maxTs)
        {
            maxTs = voices[static_cast<size_t>(i)].noteOnTimestamp;
            newestIdx = i;
        }
    }

    bool anyBecameInactive = false;

    // ── Voice-first rendering: each voice renders its full block ──
    int activeCount = 0;
    int activeIndices[MAX_VOICES];

    for (int vi = 0; vi < MAX_VOICES; ++vi)
    {
        auto& v = voices[static_cast<size_t>(vi)];
        if (!v.isActive()) continue;

        // Use sub-block renderBlock for active voices
        float* scratch = voiceScratch[static_cast<size_t>(vi)].data();
        float* scratchRight = voiceScratchRight[static_cast<size_t>(vi)].data();
        // Csound voice bridge (Phase-1 spec §3): only voice indices below the
        // fixed 16-instrument orchestra (D1) have a channel/buffer at all — the
        // vi bound here is MANDATORY, not defensive style. An engine switch
        // into Csound while >16 voices are already active must not read past
        // CsoundEngine's fixed-size per-voice array (confirmed crash vector,
        // adversarial review); voices >= kMaxVoices simply keep rendering
        // silently (null csoundBuf, SynthVoice's own safety net) until they
        // end — no forced note-off on an engine switch, ever, in this codebase.
        // csoundVoiceBufs[vi] is block-aligned (starts at sample 0 of THIS
        // host block, Phase-2 spec S7), unlike lfo1Buf/lfo2Buf/lfo3Buf above
        // which the caller already offset by startSample — so the
        // +startSample offset is applied here, once, matching what those
        // buffers already reflect.
        const float* csoundVoiceBuf = nullptr;
        if (csoundVoiceBufs != nullptr && vi < CsoundEngine::kMaxVoices)
        {
            if (const float* base = csoundVoiceBufs[vi])
                csoundVoiceBuf = base + startSample;
        }
        v.renderBlock(scratch, scratchRight, performanceParams, lfo1Buf, lfo2Buf, lfo3Buf, numSamples,
                      csoundVoiceBuf);

        if (!v.isActive())
        {
            voiceSourceId[static_cast<size_t>(vi)] = -1;
            voicePan[static_cast<size_t>(vi)] = 0.0f;
            voiceMidiChannel_[static_cast<size_t>(vi)] = 0;
            voiceStartedByHand_[static_cast<size_t>(vi)] = false;
            voiceExprChannel_[static_cast<size_t>(vi)] = 0;
            voiceMpePressure_[static_cast<size_t>(vi)] = 0.0f;
            // The per-note cache position goes with it. A RELEASING voice keeps
            // its position deliberately (it must go on playing the sample it is
            // playing), which is why updateVoiceCachePositions leaves the
            // pointer alone - but a voice that has gone fully silent has
            // nothing left to keep, and leaving the pointer standing would hold
            // hasVoiceEngineMasters() true for the rest of the session and make
            // processBlock redistribute all three engines every block with
            // nothing sounding.
            clearVoiceEngineMasters(vi);
            v.setPerVoicePitchBend(0.0f);
            sustainedVoice[static_cast<size_t>(vi)] = false;
            sostenutoVoice[static_cast<size_t>(vi)] = false;
            sostenutoReleasedVoice[static_cast<size_t>(vi)] = false;
            anyBecameInactive = true;
        }

        activeIndices[activeCount++] = vi;
    }

    // ── Sum voice buffers + apply gain ramp ──
    for (int i = 0; i < numSamples; ++i)
    {
        if (gainRampSamplesLeft > 0)
        {
            currentGain += gainRampIncr;
            if (--gainRampSamplesLeft == 0)
                currentGain = targetGain;
        }

        float monoSum = 0.0f;
        float leftSum = 0.0f;
        float rightSum = 0.0f;
        for (int a = 0; a < activeCount; ++a)
        {
            const int vi = activeIndices[a];
            const float sampleLeft = voiceScratch[static_cast<size_t>(vi)][static_cast<size_t>(i)];
            const float sampleRight = voiceScratchRight[static_cast<size_t>(vi)][static_cast<size_t>(i)];
            const float sampleMono = 0.5f * (sampleLeft + sampleRight);
            monoSum += sampleMono;

            if (voiceSourceId[static_cast<size_t>(vi)] < 0
                || voiceSourceId[static_cast<size_t>(vi)] > 3)
            {
                leftSum += sampleLeft;
                rightSum += sampleRight;
            }
            else
            {
                float leftGain = 1.0f;
                float rightGain = 1.0f;
                equalPowerPan(voicePan[static_cast<size_t>(vi)], leftGain, rightGain);
                leftSum  += sampleMono * leftGain;
                rightSum += sampleMono * rightGain;
            }
        }

        const float outputGain = currentGain * performanceOutputGain();
        monoSum *= outputGain;
        leftSum *= outputGain;
        rightSum *= outputGain;

        if (numChannels <= 1)
        {
            buffer.setSample(0, startSample + i, monoSum);
        }
        else
        {
            buffer.setSample(0, startSample + i, leftSum);
            buffer.setSample(1, startSample + i, rightSum);
            for (int ch = 2; ch < numChannels; ++ch)
                buffer.setSample(ch, startSample + i, 0.5f * (leftSum + rightSum));
        }
    }

    // Update gain target if voices became inactive during this block
    if (anyBecameInactive)
        updateGainTarget();

    // Capture mod values from newest voice (end-of-block snapshot)
    if (newestIdx >= 0)
    {
        auto& nv = voices[static_cast<size_t>(newestIdx)];
        out.lastAmpVal = nv.getAmpEnvLevel();
        const float* mv = nv.getLastModVals();
        for (int m = 0; m < kNumModEnvs; ++m) out.lastModVal[m] = mv[m];
        out.lastModulatedCutoff = nv.getLastModulatedCutoff();
        out.lastModulatedResonance = nv.getLastModulatedResonance();
        out.lastModulatedScan = nv.getLastModulatedScan();
        out.lastModulatedNoiseLevel = nv.getLastModulatedNoiseLevel();
        out.lastTriggeredNote = nv.getCurrentNote();
        out.hasActiveVoices = true;
    }
    else
    {
        out.hasActiveVoices = hasActiveVoices();
    }

    return out;
}

void VoiceManager::writeCsoundControls(CsoundEngine* const* engines, int numEngines,
                                       float performancePitchRatio, int samplesSinceLastWrite,
                                       const BlockParams* modParams,
                                       float lfo1Raw, float lfo2Raw, float lfo3Raw)
{
    // Phase-1 spec §3/D2 (extended Phase-2 spec S6): publishes CURRENT voice
    // state to the orchestra's cached channels, right before the processor
    // pumps csoundPerformKsmps forward — so gate/freq/vel/pres/timb/trig
    // always reflect every event dispatched so far this block. Only voices
    // 0..kMaxVoices-1 have a Csound instrument at all (D1's fixed 16-voice
    // orchestra); voices beyond that are silently skipped here (they still
    // render — silently — via SynthVoice's own null-csoundBuf_ safety net
    // until they end).
    //
    // S6: readCsoundFreq() ADVANCES the per-voice glide smoother by
    // samplesSinceLastWrite — it must be called exactly ONCE per write point,
    // never once per engine, or a two-engine crossfade would advance the
    // glide twice as fast as a single-engine write (subtle, audible). Compute
    // each voice's controls ONCE here, then fan the SAME values out to every
    // engine in `engines` (numEngines is 1 during normal play, 2 while
    // crossfading to a new orchestra).
    for (int vi = 0; vi < CsoundEngine::kMaxVoices; ++vi)
    {
        auto& v = voices[static_cast<size_t>(vi)];

        CsoundEngine::VoiceControls c;
        // D3: gate = voice ACTIVE (including release), never bare note-held —
        // closing the gate on note-off would abort the release tail; the
        // orchestra's own portk declick (~8ms) is inaudible under the VCA,
        // which is already at/heading to 0 by then.
        c.gate     = v.isActive() ? 1.0f : 0.0f;
        // Composition mirrors effectivePitchRatio (SynthVoice.cpp): smoothed
        // base Hz × global performance pitch ratio × per-voice MPE bend ×
        // the PITCH MODULATION BUS.
        //
        // That last factor was missing, and its absence is what made vibrato
        // not work on the Csound engine at all: an LFO routed to Pitch reached
        // wavetable/sampler/freeze (which resolve the bus per sample inside
        // renderBlock) and reached the orchestra never, because the only pitch
        // factors published here were the two BENDS. The wire existed, carried
        // a value, and nobody summed the bus into it -- so vibrato was not weak
        // on the LCO, it was absent. Both paths now call the same
        // SynthVoice::pitchBusSemitones, which is the point of it being one
        // function rather than a fourth hand-kept copy.
        //
        // KNOWN LIMITS of publishing the bus here rather than per sample. Both
        // were found by adversarial review, and neither is "coarseness":
        //
        //  (a) The control rate is the HOST BLOCK, so a fast LFO ALIASES to a
        //      WRONG RATE, not merely a stepped one. Writes happen once per MIDI
        //      sub-segment -- once per block with no event inside. At 2048
        //      samples / 48 kHz that is 23.4 Hz, so anything above ~11.7 Hz
        //      folds: a 20 Hz LFO (the rate range reaches 30) reads as 3.4 Hz on
        //      the orchestra while the internal engines play it at 20. The
        //      sampling instants are also non-uniform, because MIDI events split
        //      the block -- in dense passages the vibrato is jittered by note
        //      timing. Correct for the slow vibrato this fixes; wrong above
        //      ~11.7 Hz at 2048, ~16.9 Hz at 1024. `kfreq` carries no portk in
        //      the orchestra (only `kgate` does), so nothing smooths it after.
        //
        //  (b) Trig-mode LFOs are invisible here. SynthVoice::renderBlock swaps
        //      in the per-voice, note-reset perVoiceLfoBuf*_ when p.lfoNTrigMode
        //      -- but it FILLS those buffers itself, and it runs AFTER this
        //      write. So at this point the per-voice LFO has not been advanced
        //      for this block and cannot be read; the orchestra gets the global
        //      free-running LFO instead. Same rate, wrong phase: with LFO1 in
        //      Trig mode routed to Pitch, the other three engines give note-
        //      synced vibrato and the LCO gives free-running. Advancing the
        //      per-voice LFO from here would be the S6 double-advance trap in a
        //      second place; the real fix is ordering, not a peek.
        c.freqHz   = v.readCsoundFreq(samplesSinceLastWrite)
                   * performancePitchRatio
                   * std::exp2(v.getPerVoicePitchBend() / 12.0f)
                   * (modParams != nullptr
                        ? v.pitchBusRatioFromRawLfo(*modParams, lfo1Raw, lfo2Raw, lfo3Raw)
                        : 1.0f);
        c.velocity = v.getCurrentVelocity();
        // The STORED pressure, not a fresh pressureForVoice(): every writer
        // already stores through setAftertouch, so this is the same number the
        // four internal engines read -- and recomputing it here re-opened the
        // door the guard above closes. An orchestra saw a released note swell
        // with the wheel and get cut off by a reset burst while the internal
        // engines held it frozen: the same gesture behaving differently
        // depending on which engine happened to be selected.
        c.pressure = v.getAftertouch();
        // The `timb` channel a body reads is 0..1 and means "how far the player
        // has pushed Y", so it takes the UPWARD half of the signed travel. On a
        // controller whose Y rests at the bottom -- the Osmose, and every
        // Initial-position device -- that is the whole travel and nothing
        // changes. On an Initial-64 controller the downward half has nowhere to
        // go in a 0..1 channel; better a body that rests at 0 everywhere than
        // one that rests at half scale on some instruments.
        c.timbre   = juce::jmax(0.0f, v.getTimbre());
        // D8: wrap to stay float-exact (well inside float's 24-bit exact-
        // integer range) — the orchestra only needs changed2() to detect a
        // step, not the absolute value.
        c.trigEpoch = static_cast<float>(v.triggerEpoch % 1000000ULL);

        for (int e = 0; e < numEngines; ++e)
            if (engines[e] != nullptr)
                engines[e]->setVoiceControls(vi, c);
    }
}

void VoiceManager::writeCsoundControls(CsoundEngine& cs, float performancePitchRatio,
                                       int samplesSinceLastWrite)
{
    // Back-compat single-engine convenience (Phase-1 call sites, e.g.
    // tools/audition_csound_engine.cpp) — forwards to the array form above
    // with numEngines=1, so the single-advance guarantee (S6) applies here too.
    CsoundEngine* engines[1] = { &cs };
    writeCsoundControls(engines, 1, performancePitchRatio, samplesSinceLastWrite);
}

void VoiceManager::snapshotCsoundState(float epochsOut[], float freqsOut[],
                                       float performancePitchRatio)
{
    // Phase-2 (spec S3/S4): read-only snapshot for CsoundEngine::primeForTakeover,
    // captured by the requester (PluginProcessor::requestCsoundOrchestra, message
    // thread, under getCallbackLock — never the audio thread). readCsoundFreq(0)
    // is a pure peek: samplesToAdvance<=0 skips the smoother's .skip() call (see
    // its own header comment), so this never advances glide state and is safe to
    // call off the audio thread.
    //
    // Mirrors writeCsoundControls' formula EXCEPT its pitch-modulation-bus
    // factor, and cannot do otherwise: this runs on the message thread, where no
    // LFO sample for a given block position exists. The divergence is bounded
    // and deliberate -- primeForTakeover settles the fresh orchestra for 0.25 s
    // with the gate CLOSED, so the cost is that its filter/reverb state settles
    // at the unmodulated pitch instead of the vibrato'd one. Do not "fix" this
    // by reaching for a live LFO value here; the honest options are to accept it
    // or to snapshot the bus factor alongside the freq at request time.
    for (int vi = 0; vi < CsoundEngine::kMaxVoices; ++vi)
    {
        auto& v = voices[static_cast<size_t>(vi)];
        epochsOut[vi] = static_cast<float>(v.triggerEpoch % 1000000ULL);
        freqsOut[vi]  = v.readCsoundFreq(0)
                      * performancePitchRatio
                      * std::exp2(v.getPerVoicePitchBend() / 12.0f);
    }
}

// ═══════════════════════════════════════════════════════════════════
// Engine data distribution
// ═══════════════════════════════════════════════════════════════════

void VoiceManager::setEngineMode(SynthVoice::EngineMode mode)
{
    for (auto& v : voices)
        v.setEngineMode(mode);
}

void VoiceManager::drainRetiredSamplerSnapshots()
{
    for (auto& v : voices)
        v.getSampler().drainRetiredSnapshot();
}

void VoiceManager::distributeSamplerBuffer(const SamplePlayer& master, float morphMs, bool allowMorph,
                                           bool onAudioThread)
{
    currentSamplerMaster_ = &master;
    for (int vi = 0; vi < MAX_VOICES; ++vi)
    {
        auto& v = voices[static_cast<size_t>(vi)];
        // A voice pointed at a cache position of its own follows THAT master.
        // Same crossfade, same snapshot discipline - only the source differs.
        const SamplePlayer* own =
            voiceSamplerMaster_[static_cast<size_t>(vi)].load(std::memory_order_relaxed);
        // hasAudio() as well as non-null: a master still being prepared, or one
        // whose cache was cleared under it, would otherwise hand the voice an
        // empty buffer - shareBufferFrom sizes playBuffer to 0 on a null
        // snapshot, i.e. silence. Falling back to the instrument-wide master
        // keeps the voice sounding until its own position is ready.
        const SamplePlayer& src = (own != nullptr && own->hasAudio()) ? *own : master;
        // Nothing to hand over. Only reachable once a per-note master exists,
        // because the audio-thread caller gates on the instrument-wide master
        // having audio - and there sharing an empty snapshot would size the
        // voice's buffer to zero, i.e. silence a voice that is sounding.
        //
        // Empty master: skip only on the AUDIO thread, where handing a sounding
        // voice an empty snapshot would size its buffer to zero. OFF it, no
        // voice is skipped - active ones included. An active voice in SAMPLER
        // mode is already protected by the branch below (it never reaches
        // shareBufferFrom off-thread); an active voice in any OTHER mode is not
        // sounding through this engine at all, and it is exactly the one that
        // can be left the last owner of a snapshot its old position has since
        // dropped - which then dies on the audio thread instead.
        //
        // The thread is a PARAMETER, never derived from allowMorph. allowMorph
        // says which engine's morph is legal, and the two engines' morphs are
        // legal on opposite threads - so reading it as a thread flag gets the
        // polarity right in one of these functions and wrong in the other, and
        // wrong again at the one background-thread caller that passes false
        // deliberately (serviceSamplerReprepare, which must not morph).
        if (! src.hasAudio() && onAudioThread)
            continue;
        if (v.isActive() && v.getEngineMode() == SynthVoice::EngineMode::Sampler)
        {
            // Held sampler note: equal-power crossfade-follow the freshly published
            // snapshot (over morphMs = Drift Crossfade) so a held tone plays the
            // CURRENT sample during A/B-drift regenerate. Crossfade ONLY on the
            // audio-thread pass (allowMorph) — morphToBufferFrom's own contract
            // confines it to the audio thread (its doc comment in SamplePlayer.h).
            // It parks the displaced snapshot into retiredSnapshot_ with a real
            // atomic_store_explicit (release), which is what keeps it from racing
            // drainRetiredSamplerSnapshots()'s off-thread atomic_exchange on EVERY
            // format — including CLAP, where processBlock holds no lock at all
            // (see retiredSnapshot_'s declaration in SamplePlayer.h). The retired
            // snapshot is freed later by drainRetiredSamplerSnapshots(), off-thread.
            // Never shareBufferFrom a held voice — that hard-swaps mid-note and clicks.
            if (allowMorph)
                v.getSampler().morphToBufferFrom(src, morphMs);
            continue;
        }

        v.getSampler().shareBufferFrom(src);
    }
}

void VoiceManager::distributeWavetableFrames(const WavetableOscillator& masterOsc)
{
    currentWavetableMaster_ = &masterOsc;
    // A HELD wavetable-mode voice crossfades onto the new bank (morphToFramesFrom,
    // equal-power over the Regen XFade window — the held-note-live-follow
    // invariant); an inactive voice adopts it immediately (shareFramesFrom). Both
    // early-out on hasFrames(), so an empty master leaves every voice untouched.
    for (int vi = 0; vi < MAX_VOICES; ++vi)
    {
        auto& v = voices[static_cast<size_t>(vi)];
        const WavetableOscillator* own =
            voiceOscMaster_[static_cast<size_t>(vi)].load(std::memory_order_relaxed);
        const WavetableOscillator& src = (own != nullptr && own->hasFrames()) ? *own : masterOsc;
        // The comment above is a claim about BOTH calls, and only half of it was
        // true: morphToFramesFrom and shareFramesFrom each call
        // syncSharedConfigFrom BEFORE their null-bank check, so an empty master
        // still overwrote every voice's AutoScan rate, start, loop window and
        // morph time. Harmless while the call site gated on masterOsc.hasFrames(),
        // reachable now that a per-note master can bring it here with the
        // instrument-wide one empty - which is exactly the cache-only preset.
        if (! src.hasFrames())
            continue;
        if (v.isActive() && v.getEngineMode() == SynthVoice::EngineMode::Wavetable)
            v.getOsc().morphToFramesFrom(src);
        else
            v.getOsc().shareFramesFrom(src);
    }
}

void VoiceManager::distributeFreezeBuffer(const FreezeTextureEngine& masterFreeze, float morphMs, bool allowMorph,
                                          bool onAudioThread)
{
    currentFreezeMaster_ = &masterFreeze;
    for (int vi = 0; vi < MAX_VOICES; ++vi)
    {
        auto& v = voices[static_cast<size_t>(vi)];
        const FreezeTextureEngine* own =
            voiceFreezeMaster_[static_cast<size_t>(vi)].load(std::memory_order_relaxed);
        const FreezeTextureEngine& src = (own != nullptr && own->hasAudio()) ? *own : masterFreeze;
        // Empty master: skip only on the AUDIO thread. Off it, a voice must be
        // handed the empty master so it releases a snapshot it may be the last
        // owner of - HEAD did that unconditionally and this had removed it, so
        // with a cache-only preset (no live take, sixteen full positions) the
        // release never happened anywhere and a whole mixdown was freed inside
        // processBlock.
        //
        // The thread is a PARAMETER here too - see distributeSamplerBuffer.
        if (! src.hasAudio() && onAudioThread)
            continue;
        const bool heldGranular = v.isActive()
            && v.getEngineMode() == SynthVoice::EngineMode::Freeze
            && v.getFreezeEngine().hasAudio();

        if (heldGranular)
        {
            // Held granular voice. allowMorph (off-audio-thread sites only) →
            // crossfade-adopt the new buffer live; otherwise keep the old buffer
            // until note-off (legacy behaviour, and the only RT-safe option on the
            // audio thread). Either way, never shareBufferFrom — that hard-swaps
            // mid-grain and clicks.
            if (allowMorph)
                v.getFreezeEngine().morphToBufferFrom(src, morphMs);
            continue;
        }

        v.getFreezeEngine().shareBufferFrom(src);
    }
}

void VoiceManager::setVoiceEngineMasters(int voice,
                                         const SamplePlayer* sampler,
                                         const WavetableOscillator* osc,
                                         const FreezeTextureEngine* freeze)
{
    if (voice < 0 || voice >= MAX_VOICES)
        return;
    const size_t i = static_cast<size_t>(voice);
    constexpr auto rlx = std::memory_order_relaxed;
    voiceSamplerMaster_[i].store(sampler, rlx);
    voiceOscMaster_[i].store(osc, rlx);
    voiceFreezeMaster_[i].store(freeze, rlx);
    // Nothing else to update: hasVoiceEngineMasters() reads these same three
    // slots, so there is no side table that can fall out of step with them.
}

void VoiceManager::clearVoiceEngineMasters(int voice)
{
    setVoiceEngineMasters(voice, nullptr, nullptr, nullptr);
}

void VoiceManager::clearAllVoiceEngineMasters()
{
    // No early-out on "nobody has one". The audio thread can be installing a
    // claim at this very moment, and an early-out that reads the mask a hair
    // before that store walks past the one voice this call exists to revoke -
    // which is a held note going deaf to the regenerate that is landing. 128
    // unconditional clears cost nothing off the audio thread.
    for (int vi = 0; vi < MAX_VOICES; ++vi)
        clearVoiceEngineMasters(vi);
}

void VoiceManager::morphHeldFreezeVoicesToOwnMasters(float morphMs)
{
    if (! hasVoiceEngineMasters())
        return;
    for (int vi = 0; vi < MAX_VOICES; ++vi)
    {
        const FreezeTextureEngine* own =
            voiceFreezeMaster_[static_cast<size_t>(vi)].load(std::memory_order_relaxed);
        if (own == nullptr || ! own->hasAudio())
            continue;
        auto& v = voices[static_cast<size_t>(vi)];
        if (! v.isActive()
            || v.getEngineMode() != SynthVoice::EngineMode::Freeze
            || ! v.getFreezeEngine().hasAudio())
            continue;
        v.getFreezeEngine().morphToBufferFrom(*own, morphMs);
    }
}

// ═══════════════════════════════════════════════════════════════════
// Voice allocation helpers
// ═══════════════════════════════════════════════════════════════════

int VoiceManager::findFreeVoice() const
{
    for (int i = 0; i < voiceLimit; ++i)
    {
        if (i == droneVoiceIndex) continue;
        if (!voices[static_cast<size_t>(i)].isActive())
            return i;
    }
    return -1;
}

int VoiceManager::stealVoice() const
{
    // Tiered voice-stealing policy:
    //   Tier 0: releasing voices, oldest first (longest in release = most expendable)
    //   Tier 1: active held voices, lowest amplitude first, oldest as tiebreaker
    // The drone voice (sequencer-held step) is never stolen.
    //
    // getAmpEnvLevel() returns the last rendered amp-envelope level (0..1),
    // already computed in renderBlock — no extra CPU cost for the comparison.

    int bestIdx = -1;
    uint64_t bestTs = 0;

    // ── Tier 0: prefer releasing voices, oldest first ──
    for (int i = 0; i < voiceLimit; ++i)
    {
        if (i == droneVoiceIndex) continue;
        if (!voices[static_cast<size_t>(i)].isReleasing()) continue;

        if (bestIdx < 0 || voices[static_cast<size_t>(i)].noteOnTimestamp < bestTs)
        {
            bestTs = voices[static_cast<size_t>(i)].noteOnTimestamp;
            bestIdx = i;
        }
    }
    if (bestIdx >= 0) return bestIdx;

    // ── Tier 1: any active voice — lowest amplitude wins, oldest breaks ties ──
    float bestAmp = 2.0f;  // higher than any possible ampEnvLevel (0..1)
    for (int i = 0; i < voiceLimit; ++i)
    {
        if (i == droneVoiceIndex) continue;
        if (!voices[static_cast<size_t>(i)].isActive()) continue;

        float amp = voices[static_cast<size_t>(i)].getAmpEnvLevel();
        bool better = (amp < bestAmp)
                   || (amp == bestAmp && voices[static_cast<size_t>(i)].noteOnTimestamp < bestTs);
        if (better)
        {
            bestAmp = amp;
            bestTs  = voices[static_cast<size_t>(i)].noteOnTimestamp;
            bestIdx = i;
        }
    }

    // Fallback (should never be reached — stealVoice() is only called when
    // findFreeVoice() == -1, i.e. at least one non-drone voice is active).
    return bestIdx >= 0 ? bestIdx : 0;
}

int VoiceManager::getActiveVoiceCount() const
{
    int count = 0;
    for (const auto& v : voices)
    {
        if (v.isActive()) count++;
    }
    return count;
}

bool VoiceManager::hasActiveVoices() const
{
    for (const auto& v : voices)
    {
        if (v.isActive()) return true;
    }
    return false;
}

void VoiceManager::updateGainTarget()
{
    // Very gentle per-voice compensation (1/N^0.1):
    //   n=2  → -0.30 dB     n=8  → -0.90 dB
    //   n=4  → -0.60 dB     n=16 → -1.20 dB
    // Sub-perceptual per-voice so engaging a drone or adding a chord note
    // doesn't audibly duck the mix, while still leaving ~1.2 dB of headroom
    // at full 16-voice polyphony before the end limiter starts working.
    int n = getHeldVoiceCount();
    float newTarget = (n > 0) ? 1.0f / std::pow(static_cast<float>(n), 0.1f) : 1.0f;

    if (newTarget != targetGain)
    {
        targetGain = newTarget;
        int rampSamples = std::max(1, static_cast<int>(GAIN_RAMP_MS * 0.001f * static_cast<float>(sr)));
        gainRampIncr = (targetGain - currentGain) / static_cast<float>(rampSamples);
        gainRampSamplesLeft = rampSamples;
    }
}

int VoiceManager::getHeldVoiceCount() const
{
    int count = 0;
    for (const auto& v : voices)
    {
        if (v.isActive() && !v.isReleasing()) count++;
    }
    return count;
}

void VoiceManager::releaseSustainedVoices()
{
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        auto& v = voices[static_cast<size_t>(i)];
        if (sustainedVoice[static_cast<size_t>(i)] && v.isActive() && !v.isReleasing())
        {
            if (hasCurrentBlockParams_)
                v.configureForBlock(applyPerformanceControllers(currentBlockParams_));
            if (sostenutoPedalDown && sostenutoVoice[static_cast<size_t>(i)])
                sostenutoReleasedVoice[static_cast<size_t>(i)] = true;
            else
            {
                const int releasedNote = v.getCurrentNote();
                v.noteOff();
                clearPolyPressureIfReleased(releasedNote);
            }
        }
        sustainedVoice[static_cast<size_t>(i)] = false;
    }
    updateGainTarget();
}

void VoiceManager::releaseSostenutoVoices()
{
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        auto& v = voices[static_cast<size_t>(i)];
        if (sostenutoVoice[static_cast<size_t>(i)]
            && sostenutoReleasedVoice[static_cast<size_t>(i)]
            && v.isActive()
            && !v.isReleasing())
        {
            if (hasCurrentBlockParams_)
                v.configureForBlock(applyPerformanceControllers(currentBlockParams_));
            // The damper still has it. On a piano the two pedals are two
            // INDEPENDENT claims on the same string: the damper falls back only
            // when none of them holds -- key up, damper pedal up, and sostenuto
            // not holding that string. The right pedal lifts every damper
            // physically, and the middle one coming up cannot put one back.
            // This released the note anyway, so holding the damper through and
            // letting the middle pedal go silenced what the damper was holding.
            // The mirror image of releaseSustainedVoices above, which has always
            // handed its voices to sostenuto this way.
            if (sustainPedalDown)
                sustainedVoice[static_cast<size_t>(i)] = true;
            else
            {
                const int releasedNote = v.getCurrentNote();
                v.noteOff();
                clearPolyPressureIfReleased(releasedNote);
            }
        }
        sostenutoVoice[static_cast<size_t>(i)] = false;
        sostenutoReleasedVoice[static_cast<size_t>(i)] = false;
    }
    updateGainTarget();
}

void VoiceManager::refreshPerformancePressure()
{
    // A voice whose KEY came up keeps the pressure that key left -- the same
    // boundary the poly latch (noteOff) and the expression hand-off
    // (claimExprChannel) already draw, and for the same reason: nothing about
    // that note is being played any more, so nothing about it may still move.
    // Without this, a wheel, a breath or a channel-pressure message rewrote the
    // stored pressure of every sounding voice, released and pedal-held ones
    // included: with aftertouch -> DCA, moving the wheel while a chord decays
    // brought the whole decayed chord back at full level, and moving it after a
    // hard press cut the ringing tail to silence in one block -- a click, not a
    // fade. The bind path was fixed for exactly this and the release paths were
    // not.
    //
    // Not narrowed to isKeyHeldVoice: the sequencers', the arpeggiator's and
    // the drone's notes never had a finger to lose, and the wheel is the only
    // thing that drives them. They follow it for their whole sounding life.
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        if (! voices[static_cast<size_t>(i)].isActive() || ! followsLivePressure(i))
            continue;
        voices[static_cast<size_t>(i)].setAftertouch(pressureForVoice(i));
    }
}

float VoiceManager::pressureForNote(int note) const
{
    note = juce::jlimit(0, 127, note);
    return juce::jmax(juce::jmax(channelPressure, modWheelPressure),
                      juce::jmax(breathPressure, polyPressureByNote[static_cast<size_t>(note)]));
}

float VoiceManager::pressureForVoice(int voiceIdx) const
{
    const auto& v = voices[static_cast<size_t>(voiceIdx)];
    return juce::jmax(pressureForNote(v.getCurrentNote()),
                      voiceMpePressure_[static_cast<size_t>(voiceIdx)]);
}

bool VoiceManager::isKeyHeldVoice(int i) const
{
    // A key that is DOWN, and nothing else.
    //   - releasing: its pressure is frozen at what it had when it was let go,
    //     and stays readable through the whole amp tail;
    //   - the damper and sostenuto: the voice sings on with the key up, and its
    //     stored pressure with it;
    //   - the drone: the step sequencer's, held with nobody at the keyboard;
    //   - anything the sequencers or the arpeggiator play: those are internal
    //     notes (MIDI channel 0), not hands.
    // Every one of them reads as a held key to a naive test, and each would let
    // a control that is meant to follow a finger follow something else instead.
    if (i == droneVoiceIndex) return false;
    const auto& v = voices[static_cast<size_t>(i)];
    return v.isActive()
        && ! v.isReleasing()
        && ! sustainedVoice[static_cast<size_t>(i)]
        && ! sostenutoReleasedVoice[static_cast<size_t>(i)]
        // An external key carries its MIDI channel; the computer keyboard plays
        // on none and is told apart by its source id. Both are hands. The
        // arpeggiator's held-key list covers them as well, but it is keyed by
        // note NUMBER - hold C4 on the computer keyboard, then play and release
        // C4 on the MIDI keyboard, and that list drops a key still held.
        && (voiceMidiChannel_[static_cast<size_t>(i)] > 0
            || voiceSourceId[static_cast<size_t>(i)] == kComputerKeyboardSourceId);
}

int VoiceManager::getKeyHeldVoiceCount() const
{
    int count = 0;
    for (int i = 0; i < MAX_VOICES; ++i)
        if (isKeyHeldVoice(i)) ++count;
    return count;
}

float VoiceManager::maxHeldExpression(int src) const
{
    // Furthest from rest, sign kept. For pressure and velocity that is the
    // largest value, since neither goes below zero; X and Y are both bipolar,
    // and there "leaning hardest" has to be able to lean the other way.
    // A target nobody wired reads rest, and says so before walking the pool.
    if (src == ExprSource::None)
        return 0.0f;

    float furthest = 0.0f;
    for (int i = 0; i < MAX_VOICES; ++i)
    {
        if (! isKeyHeldVoice(i))
            continue;
        const float value = voiceExpression(i, src);
        if (std::abs(value) > std::abs(furthest))
            furthest = value;
    }
    return furthest;
}

float VoiceManager::voiceExpression(int voice, int src) const
{
    // None reads rest, exactly as maxHeldExpression's own early-out does - the
    // `default:` arm below is Z's alone, because that early-out already caught
    // None before this switch was ever extracted out of it.
    if (voice < 0 || voice >= MAX_VOICES || src == ExprSource::None)
        return 0.0f;
    const auto& v = voices[static_cast<size_t>(voice)];
    switch (src)
    {
        case ExprSource::Velocity: return v.getCurrentVelocity();
        case ExprSource::X:        return v.getPerVoicePitchBendNorm();
        case ExprSource::Y:        return v.getTimbre();
        default:                   return pressureForVoice(voice);
    }
}

float VoiceManager::performanceOutputGain() const
{
    const float softGain = softPedalDown ? 0.65f : 1.0f;
    return juce::jlimit(0.0f, 1.0f, channelVolumeGain * expressionGain * softGain);
}

BlockParams VoiceManager::applyPerformanceControllers(const BlockParams& bp) const
{
    auto out = bp;
    out.performancePitchRatio = std::pow(2.0f, pitchBendSemitones / 12.0f);
    if (softPedalDown)
        out.baseCutoff *= 0.72f;
    return out;
}

// ═══════════════════════════════════════════════════════════════════
// Drone (step-hold) handling
// ═══════════════════════════════════════════════════════════════════

void VoiceManager::setDroneNote(int note, float velocity, bool lfo1TrigMode, bool lfo2TrigMode, bool lfo3TrigMode)
{
    note = juce::jlimit(0, 127, note);
    velocity = juce::jlimit(0.0f, 1.0f, velocity);

    // Same pitch as current drone → no-op (mouse stayed at same drag-Y).
    if (droneVoiceIndex >= 0 && droneNote == note)
        return;

    if (droneVoiceIndex < 0)
    {
        // ── First drone trigger: pick a voice and do a full noteOn on it. ──
        int idx;
        if (isMono())
        {
            idx = 0;
        }
        else
        {
            idx = findFreeVoice();
            if (idx < 0) idx = stealVoice();
        }

        auto& v = voices[static_cast<size_t>(idx)];
        v.setTuningTable(tuningHz_);
        if (hasCurrentBlockParams_)
            v.configureForBlock(applyPerformanceControllers(currentBlockParams_));
            // A hold ending without a release -- see the mono legato branch.
        const int displacedNote = v.isActive() ? v.getCurrentNote() : -1;
        if (v.isActive())
            v.beginRestartFade();
        sustainedVoice[static_cast<size_t>(idx)] = false;
        sostenutoVoice[static_cast<size_t>(idx)] = false;
        sostenutoReleasedVoice[static_cast<size_t>(idx)] = false;
        clearPolyPressureIfReleased(displacedNote, idx);
        v.setAftertouch(pressureForNote(note));
        clearVoiceEngineMasters(idx);   // see the mono noteOn branch
        if (v.getEngineMode() == SynthVoice::EngineMode::Sampler && currentSamplerMaster_ != nullptr)
            v.getSampler().shareBufferFrom(*currentSamplerMaster_);
        if (v.getEngineMode() == SynthVoice::EngineMode::Wavetable && currentWavetableMaster_ != nullptr)
            v.getOsc().shareFramesFrom(*currentWavetableMaster_);
        if (v.getEngineMode() == SynthVoice::EngineMode::Freeze && currentFreezeMaster_ != nullptr)
            v.getFreezeEngine().shareBufferFrom(*currentFreezeMaster_);

        v.noteOn(note, velocity, false);
        voiceSourceId[static_cast<size_t>(idx)] = -1;
        voicePan[static_cast<size_t>(idx)] = 0.0f;
        voiceMidiChannel_[static_cast<size_t>(idx)] = 0;  // drone is not an MPE note
        voiceStartedByHand_[static_cast<size_t>(idx)] = false;
        claimExprChannel(idx, 0);
        voiceMpePressure_[static_cast<size_t>(idx)] = 0.0f;
        v.setPerVoicePitchBend(0.0f);
        v.noteOnTimestamp = ++noteOnCounter;
        v.triggerEpoch = v.noteOnTimestamp;  // genuine fresh strike (D8) — first drone trigger
        if (lfo1TrigMode) v.getPerVoiceLfo1().reset();
        if (lfo2TrigMode) v.getPerVoiceLfo2().reset();
        if (lfo3TrigMode) v.getPerVoiceLfo3().reset();
        if (v.getEngineMode() == SynthVoice::EngineMode::Sampler && v.getSampler().hasAudio())
            v.getSampler().retrigger();
        if (v.getEngineMode() == SynthVoice::EngineMode::Wavetable)
        {
            v.getSampler().stop();
            v.getOsc().retriggerAutoScan();
        }
        droneVoiceIndex = idx;
    }
    else
    {
        // ── Drone pitch change while held: glide on same voice, no env retrigger. ──
        auto& v = voices[static_cast<size_t>(droneVoiceIndex)];
        v.setTuningTable(tuningHz_);
        if (hasCurrentBlockParams_)
            v.configureForBlock(applyPerformanceControllers(currentBlockParams_));
        // Same as the four allocation sites: the pitch this voice was on ends
        // here without anything being released, so its latch has to be asked
        // about before the seed below reads one.
        const int displacedNote = v.isActive() ? v.getCurrentNote() : -1;
        clearPolyPressureIfReleased(displacedNote, droneVoiceIndex);
        v.setAftertouch(pressureForNote(note));
        v.glideToNote(note, 15.0f);  // short glide keeps mouse-drag scrubs click-free
    }

    droneNote = note;
    updateGainTarget();
}

void VoiceManager::clearDroneNote()
{
    if (droneVoiceIndex < 0) return;
    auto& v = voices[static_cast<size_t>(droneVoiceIndex)];
    if (v.isActive())
    {
        const int releasedNote = v.getCurrentNote();
        v.noteOff();
        clearPolyPressureIfReleased(releasedNote);
    }
    droneVoiceIndex = -1;
    droneNote = -1;
    updateGainTarget();
}
