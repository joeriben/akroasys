#include "ParamHandoff.h"
#include <semaphore>

// Kept out of the header: <semaphore> is C++20, and the offline tools in tools/
// compile PluginProcessor.h, which includes this header, as C++17.
struct ParamHandoff::Signal
{
    std::counting_semaphore<> semaphore { 0 };
};

ParamHandoff::ParamHandoff (juce::AudioProcessorValueTreeState& apvts, juce::AsyncUpdater& messageThreadWork)
    : juce::Thread ("akroasys parameter handoff"),
      apvts_ (apvts),
      messageThreadWork_ (messageThreadWork),
      signal_ (std::make_unique<Signal>())
{
    const auto& params = apvts.processor.getParameters();
    numSlots_ = params.size();
    slots_ = std::make_unique<Slot[]> (static_cast<size_t> (numSlots_));

    for (auto* p : params)
    {
        auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (p);
        const int index = p->getParameterIndex();
        if (ranged == nullptr || ! juce::isPositiveAndBelow (index, numSlots_))
            continue;
        slots_[index].param = ranged;
        slots_[index].raw   = apvts.getRawParameterValue (ranged->getParameterID());
    }
}

ParamHandoff::~ParamHandoff()
{
    stop();
}

void ParamHandoff::start()
{
    startThread (juce::Thread::Priority::high);
}

void ParamHandoff::stop()
{
    signalThreadShouldExit();
    signal_->semaphore.release();
    stopThread (-1);
}

void ParamHandoff::wake() noexcept
{
    if (! wakeWanted_.exchange (true, std::memory_order_acq_rel))
        signal_->semaphore.release();
}

void ParamHandoff::run()
{
    for (;;)
    {
        signal_->semaphore.acquire();
        if (threadShouldExit())
            return;

        wakeWanted_.exchange (false, std::memory_order_acq_rel);

        // Counted before the pass looks at a single flag, and fenced against
        // quiesce(), which clears the flags and then reads the count: either it
        // sees this pass and waits for it, or this pass sees the flags cleared.
        passes_.fetch_add (1, std::memory_order_seq_cst);
        std::atomic_thread_fence (std::memory_order_seq_cst);
        announcePending();
        passes_.fetch_sub (1, std::memory_order_release);

        if (asyncUpdateWanted_.exchange (false, std::memory_order_acq_rel))
            messageThreadWork_.triggerAsyncUpdate();
    }
}

void ParamHandoff::quiesce()
{
    announcePending();
    std::atomic_thread_fence (std::memory_order_seq_cst);
    while (passes_.load (std::memory_order_acquire) != 0)
        juce::Thread::yield();
}
