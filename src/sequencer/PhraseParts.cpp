#include "PhraseParts.h"

#include <algorithm>
#include <cmath>

static_assert(T5ynthPhraseParts::kNumParts <= StrandId::ComputerKeyboard - StrandId::PhraseMain
                  && StrandId::PhraseLayer + StrandId::kPhraseLayerVoices * T5ynthPhraseParts::kNumParts - 1 <= StrandId::Max
                  && StrandId::kPhraseLayerVoices == PhraseModel::kMaxVoices,
              "the phrase parts' strands fit their range");

void T5ynthPhraseParts::prepare(double newSampleRate)
{
    sampleRate = newSampleRate;
    // Under a host what plays after this is a new playback (a bounce, which
    // may come without a block in between that says the host had stopped).
    lastHostSync = false;
    for (auto& p : parts) p.prepare(newSampleRate);
}

void T5ynthPhraseParts::keyOn(int note)
{
    for (auto& p : parts) p.keyOn(note);
}

void T5ynthPhraseParts::keyOff(int note)
{
    for (auto& p : parts) p.keyOff(note);
}

void T5ynthPhraseParts::mapStrands(int part, size_t from, std::vector<VoiceEvent>& out)
{
    for (size_t i = from; i < out.size(); ++i)
    {
        int& s = out[i].strandId;
        s = s < 0 ? StrandId::PhraseMain + part
                  : StrandId::PhraseLayer + StrandId::kPhraseLayerVoices * part
                        + std::clamp(s - 5, 0, StrandId::kPhraseLayerVoices - 1);
    }
}

void T5ynthPhraseParts::endNotes(int i, std::vector<VoiceEvent>& out)
{
    const size_t from = out.size();
    part(i).allNotesOff(out);
    mapStrands(i, from, out);
}

void T5ynthPhraseParts::stop(std::vector<VoiceEvent>& out)
{
    for (int i = 0; i < kNumParts; ++i)
    {
        endNotes(i, out);
        part(i).stop();
    }
    playing = false;
}

void T5ynthPhraseParts::processBlock(bool play, const Settings& s, int tsNumerator, int tsDenominator,
                                     int numSamples, double bpm, bool hostSync, double hostPpq,
                                     std::vector<VoiceEvent>& out)
{
    if (play && ! playing)
    {
        clockQ = 0.0;
        positioned = false;
    }
    // Every playback starts from the stored motifs: ours, and the host's when
    // its transport starts under a sequencer that is running. A part that is
    // off has a line to forget too, and follows from the start.
    if (play != playing || (play && hostSync && ! lastHostSync))
        for (auto& p : parts) p.newPlayback(play, clockQ);
    playing = play;

    // A part that plays on through this block sees the bars start; with none,
    // the common position does.
    bool playedOn = false;
    for (int i = 0; i < kNumParts; ++i)
    {
        auto& p = part(i);
        p.setConfig(s.config[static_cast<size_t>(i)]);
        p.setTimeSignature(tsNumerator, tsDenominator);

        const bool wanted = play && s.on[static_cast<size_t>(i)];
        if (p.isRunning())
        {
            if (wanted)
            {
                playedOn = true;
            }
            else
            {
                // processBlock emits nothing once stopped: end what sounds first.
                endNotes(i, out);
                if (play) p.pause(); else p.stop();
            }
        }
        else if (wanted)
        {
            p.start(clockQ);
        }

        const size_t from = out.size();
        p.processBlock(numSamples, bpm, hostSync, hostPpq, out);
        mapStrands(i, from, out);
    }

    if (! play || numSamples <= 0 || ! (bpm > 0.0)) return;

    const double bar = part(0).getBarLength();
    const double q0 = hostSync ? hostPpq : clockQ;
    const double q1 = q0 + static_cast<double>(numSamples) * bpm / (60.0 * sampleRate);
    if (std::abs(bar - barLenQ) > 1.0e-9 || hostSync != lastHostSync
        || (hostSync && std::abs(q0 - expectedQ) > T5ynthPhraseSequencer::kJumpQ))
        positioned = false;
    barLenQ = bar;
    lastHostSync = hostSync;
    // Bars that start in [reachedQ, q1): what lies before was played. An entry
    // is no bar start itself, the next bar line in its block is.
    const double nextBar = (positioned ? std::ceil(reachedQ / bar) : std::floor(q0 / bar) + 1.0) * bar;
    if (! playedOn && nextBar < q1)
        clockBarStart = true;
    reachedQ = positioned ? std::max(reachedQ, q1) : q1;
    expectedQ = q1;
    positioned = true;
    if (! hostSync) clockQ = q1;
}

bool T5ynthPhraseParts::takeBarStart()
{
    bool started = clockBarStart;
    clockBarStart = false;
    for (auto& p : parts)
        started = p.barStartFlag.exchange(false, std::memory_order_relaxed) || started;
    return started;
}

bool T5ynthPhraseParts::viewPendingWhileStopped(const Settings& s, int tsNumerator, int tsDenominator) const
{
    for (int i = 0; i < kNumParts; ++i)
        if (part(i).viewPendingWhileStopped(s.config[static_cast<size_t>(i)], tsNumerator, tsDenominator))
            return true;
    return false;
}

int T5ynthPhraseParts::arpPartFor(const std::array<bool, kNumParts>& on)
{
    const int has = arpPart.load(std::memory_order_relaxed);
    if (has >= 0 && on[static_cast<size_t>(has)]) return has;
    for (int i = 0; i < kNumParts; ++i)
        if (on[static_cast<size_t>(i)])
        {
            arpPart.store(i, std::memory_order_relaxed);
            return i;
        }
    return -1;   // none on: the one it had is remembered for when it is back
}
