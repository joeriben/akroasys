#pragma once
#include <JuceHeader.h>
#include <functional>

/** Background, non-blocking check against the GitHub "latest release" API.
 *  Runs entirely on its own thread — never touches audio-thread state and never
 *  blocks plugin construction or Python backend/model startup. A result (if any)
 *  is marshalled onto the message thread before onUpdateAvailable fires. */
class UpdateChecker : public juce::Thread
{
public:
    explicit UpdateChecker(juce::String currentVersion);
    ~UpdateChecker() override;

    /** Fired on the message thread iff the GitHub "latest" release is newer than
     *  currentVersion. Never fired on network error, timeout, or "no update". */
    std::function<void(juce::String newVersion, juce::String htmlUrl)> onUpdateAvailable;

    void run() override;

    /** Ends the check without ever killing the thread: aborts a connect or read
     *  in progress (WebInputStream::cancel; not on Windows, where WinINet's own
     *  5 s timeouts bound it — see the .cpp) and waits up to timeoutMs (-1 = no
     *  limit) for run() to return. True once the thread has exited. Callable
     *  from any thread.
     *
     *  juce::Thread::stopThread(timeout) kills a thread that misses its timeout,
     *  and on Linux/glibc that kill (pthread_cancel's forced unwind through C++
     *  frames) aborts the whole process — the VST3 moduleinfo helper in CI, or
     *  a host unloading the plugin. A blocking HTTPS read used to outlast the
     *  old 4 s stop timeout whenever the API answered slowly. */
    bool cancelAndWait(int timeoutMs);

private:
    juce::String currentVersion_;

    // The request in flight, so another thread can cancel it. Set and cleared by
    // run() around the network I/O; the stream itself lives on run()'s stack and
    // is cleared from here before it is destroyed.
    juce::CriticalSection streamLock_;
    juce::WebInputStream* activeStream_ = nullptr;   // guarded by streamLock_
    bool cancelled_ = false;                          // guarded by streamLock_

    juce::String fetchReleasesJson();
    static bool isNewer(const juce::String& latestTag, const juce::String& current);

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(UpdateChecker)
};
