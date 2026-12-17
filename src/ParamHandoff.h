#pragma once
#include <JuceHeader.h>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>

/**
 * Parameter writes and message-thread wake-ups from the audio thread, with
 * everything that locks done on a thread of its own.
 *
 * `setValueNotifyingHost` is two things: the parameter's value (one atomic
 * store) and the announcement to its listeners. The announcement takes the
 * parameter's listener lock, then APVTS's listener lock, then - through every
 * slider attachment and through our own parameterChanged - posts to the JUCE
 * message queue, which takes the queue's lock, may grow its array and wakes
 * the run loop with a kernel call. Measured in the standalone with a bound CC:
 * a mutex wait and a realloc inside processBlock. The audio thread must do none
 * of that, so it does the first half only and leaves the second to this thread.
 *
 * What does not change is what the sound hears, and when. The DSP reads every
 * parameter through a Ref, and a Ref of a parameter set here but not yet
 * announced reads the parameter's own value, which the audio thread stored a
 * moment ago. So the block that took a controller already plays it - the
 * effects after the MIDI loop included - and the audio thread reads back what
 * it wrote itself (the sequencer's step count, its drifted steps and pulses)
 * however late this thread runs. Once announced, a Ref reads APVTS's value,
 * which the announcement has set to the same number by the same conversion.
 *
 * Host automation in the VST3, AU and CLAP plug-ins does not come through here:
 * their wrappers apply it on the audio thread and announce it there themselves.
 */
class ParamHandoff : private juce::Thread
{
public:
    struct Slot
    {
        juce::RangedAudioParameter* param = nullptr;
        std::atomic<float>*         raw   = nullptr;   // APVTS's value - what the listeners have been told
        std::atomic<uint32_t>       pending { 0 };      // non-zero: set here, not yet announced
        std::atomic<float>          written { 0.0f };   // the normalised value set here last; NaN once overtaken
    };

    /** What the audio thread reads a parameter through - drop-in for the
        `std::atomic<float>*` it replaces (`ref->load()`). */
    struct Ref
    {
        const Slot* slot = nullptr;

        const Ref* operator->() const noexcept { return this; }

        float load (std::memory_order order = std::memory_order_seq_cst) const noexcept
        {
            if (slot->pending.load (std::memory_order_acquire) != 0)
                return slot->param->convertFrom0to1 (slot->param->getValue());
            return slot->raw->load (order);
        }
    };

    ParamHandoff (juce::AudioProcessorValueTreeState& apvts, juce::AsyncUpdater& messageThreadWork);
    ~ParamHandoff() override;

    void start();

    /** Joins the thread. What is still unannounced stays so: the owner is going
        away. Idempotent. */
    void stop();

    /** Not the audio thread, and with it stopped (releaseResources): announce
        what is left and return once this thread is not announcing either.
        Nothing is pending again until the audio thread writes, so from here on
        no listener hears from this thread - the plugin wrapper included, which
        the host may tear down next. */
    void quiesce();

    /** The Ref for a parameter ID. Any thread: APVTS's map lookup, which does
        not allocate - the same one getRawParameterValue makes. */
    Ref ref (juce::StringRef paramId) const
    {
        auto* p = apvts_.getParameter (paramId);
        jassert (p != nullptr && slots_[p->getParameterIndex()].raw != nullptr);
        return { &slots_[p->getParameterIndex()] };
    }

    /** A parameter's value as the audio thread must see it, looked up by ID -
        for the few reads that do not go through ParamCache. */
    float load (juce::StringRef paramId) const noexcept
    {
        return ref (paramId).load();
    }

    /** Audio thread. Sets the parameter's own value - getValue() and every Ref
        read it from here on - and leaves the announcement to this thread.
        Returns whether the value changed. */
    bool set (juce::RangedAudioParameter& p, float normalised) noexcept
    {
        const float before = p.getValue();
        p.setValue (juce::jlimit (0.0f, 1.0f, normalised));
        if (p.getValue() == before)
            return false;

        const int index = p.getParameterIndex();
        if (! juce::isPositiveAndBelow (index, numSlots_))
            return true;
        slots_[index].written.store (p.getValue(), std::memory_order_relaxed);
        // Odd, so never 0. A fresh number per write lets the announcement clear
        // the flag only if nothing was written after it read the value.
        slots_[index].pending.store (sequence_.fetch_add (2, std::memory_order_relaxed) | 1u,
                                     std::memory_order_release);
        wake();
        return true;
    }

    /** Any thread. The owner's triggerAsyncUpdate(), made from this thread. */
    void requestAsyncUpdate() noexcept
    {
        asyncUpdateWanted_.store (true, std::memory_order_release);
        wake();
    }

    /** Any thread, from inside a parameter listener: whether the value it was
        told is the audio thread's write, not yet announced - which the writer
        has handled already - rather than a fresh change. Decided on the value
        the listener got (APVTS hands its listeners the parameter's own
        conversion of its value, the same conversion made here of what was
        written), so a GUI or host write that overtook the audio thread's, on
        whichever thread it is announced, reads as fresh. Once something else
        has been heard in between, the written value is no longer the audio
        thread's alone: a GUI or host write that goes back to it is fresh too. */
    bool isUnannouncedWrite (juce::StringRef paramId, float denormalised) const noexcept
    {
        auto* p = apvts_.getParameter (paramId);
        if (p == nullptr)
            return false;
        const int index = p->getParameterIndex();
        if (! juce::isPositiveAndBelow (index, numSlots_))
            return false;
        auto& s = slots_[index];
        if (s.pending.load (std::memory_order_acquire) == 0)
            return false;
        float written = s.written.load (std::memory_order_relaxed);
        if (std::isnan (written))
            return false;
        if (juce::exactlyEqual (p->convertFrom0to1 (written), denormalised))
            return true;
        // Fails, and leaves it, if the audio thread has written again meanwhile.
        s.written.compare_exchange_strong (written, std::numeric_limits<float>::quiet_NaN(),
                                           std::memory_order_relaxed);
        return false;
    }

    /** Any thread but the audio thread: announce what is pending now, instead of
        waiting for this thread. Safe to run alongside it - a parameter announced
        twice is told the same value twice. Whoever reads or replaces APVTS's
        state calls this first (state save and load, presets, snapshots), so it
        never reads a value older than the one playing. */
    void announcePending() const
    {
        for (int i = 0; i < numSlots_; ++i)
        {
            auto& s = slots_[i];
            uint32_t seq = s.pending.load (std::memory_order_acquire);
            if (seq == 0)
                continue;

            s.param->sendValueChangedMessageToListeners (s.param->getValue());

            // Cleared only after the announcement has set APVTS's value, so a Ref
            // that finds the flag clear finds that value already there. A write
            // that landed meanwhile changed the number and keeps the flag.
            s.pending.compare_exchange_strong (seq, 0u, std::memory_order_acq_rel,
                                               std::memory_order_acquire);
        }
    }

private:
    /** One release per sleep: the thread clears its flag before it looks, so a
        write after that wakes it again and a write before it is seen. */
    void wake() noexcept;
    void run() override;

    juce::AudioProcessorValueTreeState& apvts_;
    juce::AsyncUpdater& messageThreadWork_;
    std::unique_ptr<Slot[]> slots_;
    int numSlots_ = 0;

    struct Signal;                     // the semaphore - C++20, so it lives in the .cpp
    std::unique_ptr<Signal> signal_;
    std::atomic<bool> wakeWanted_ { false };
    std::atomic<bool> asyncUpdateWanted_ { false };
    std::atomic<uint32_t> sequence_ { 1 };
    std::atomic<int> passes_ { 0 };    // this thread is inside announcePending()

};
