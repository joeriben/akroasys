#include "UpdateChecker.h"

namespace
{
// The LIST endpoint, not /releases/latest: every release is a GitHub
// pre-release, and /releases/latest excludes pre-releases (returns 404 here),
// so it would never surface an update. /releases returns all non-draft releases
// newest-first and DOES include pre-releases.
constexpr const char* kReleasesApiUrl = "https://api.github.com/repos/joeriben/akroasys/releases?per_page=30";

// A parsed semantic version: {major, minor, patch} plus the raw pre-release
// identifiers after '-' ("beta", "0"). Empty prerelease == a final release,
// which by semver ranks ABOVE any pre-release of the same triplet.
struct SemVer
{
    int major = 0, minor = 0, patch = 0;
    juce::StringArray prerelease;   // e.g. {"beta", "1"}; empty for a final release
};

SemVer parseSemVer(juce::String s)
{
    s = s.trim();
    if (s.startsWithIgnoreCase("v"))
        s = s.substring(1);
    s = s.upToFirstOccurrenceOf("+", false, false);   // drop build metadata

    SemVer v;
    const juce::String core = s.upToFirstOccurrenceOf("-", false, false);
    const juce::String pre  = s.fromFirstOccurrenceOf("-", false, false);

    auto nums = juce::StringArray::fromTokens(core, ".", "");
    if (nums.size() > 0) v.major = nums[0].getIntValue();
    if (nums.size() > 1) v.minor = nums[1].getIntValue();
    if (nums.size() > 2) v.patch = nums[2].getIntValue();

    if (pre.isNotEmpty())
        v.prerelease = juce::StringArray::fromTokens(pre, ".", "");
    return v;
}

// Returns <0, 0, >0 like strcmp — full semver precedence including pre-release
// ordering (SemVer §11): numeric identifiers compare numerically, a longer set
// of pre-release fields wins ties, and a final release outranks any pre-release.
int compareSemVer(const SemVer& a, const SemVer& b)
{
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;

    const bool aPre = ! a.prerelease.isEmpty();
    const bool bPre = ! b.prerelease.isEmpty();
    if (! aPre && ! bPre) return 0;
    if (! aPre) return 1;    // a is final, b is pre-release → a is newer
    if (! bPre) return -1;

    const int n = juce::jmin(a.prerelease.size(), b.prerelease.size());
    for (int i = 0; i < n; ++i)
    {
        const juce::String& ai = a.prerelease[i];
        const juce::String& bi = b.prerelease[i];
        const bool aNum = ai.containsOnly("0123456789") && ai.isNotEmpty();
        const bool bNum = bi.containsOnly("0123456789") && bi.isNotEmpty();

        if (aNum && bNum)
        {
            const int an = ai.getIntValue(), bn = bi.getIntValue();
            if (an != bn) return an < bn ? -1 : 1;
        }
        else if (aNum != bNum)
        {
            return aNum ? -1 : 1;   // numeric identifiers rank below alphanumeric
        }
        else if (ai != bi)
        {
            return ai < bi ? -1 : 1;
        }
    }
    if (a.prerelease.size() != b.prerelease.size())
        return a.prerelease.size() < b.prerelease.size() ? -1 : 1;
    return 0;
}
} // namespace

UpdateChecker::UpdateChecker(juce::String currentVersion)
    : juce::Thread("akroasys Update Check"), currentVersion_(std::move(currentVersion))
{
}

UpdateChecker::~UpdateChecker()
{
    // The owner normally joins first (cancelAndWait with a bound, leaking the
    // object if that fails); this only waits, it never kills — see cancelAndWait.
    cancelAndWait(-1);
}

bool UpdateChecker::cancelAndWait(int timeoutMs)
{
    signalThreadShouldExit();
    {
        const juce::ScopedLock sl(streamLock_);
        cancelled_ = true;
       #if ! JUCE_WINDOWS
        // Not on Windows: JUCE's WinINet cancel() closes the handles under its
        // lock while the worker's own failure path closes them without it
        // (juce_Network_windows.cpp closeConnection), so a cross-thread cancel
        // can close one handle twice. WinINet bounds every phase itself there:
        // JUCE sets the connect, receive and send timeouts to the same 5 s.
        //
        // On curl (Linux) cancel() can itself wait: while a DNS lookup is still
        // in flight, libcurl's threaded resolver is joined inside
        // curl_multi_remove_handle until getaddrinfo returns (JUCE never sets
        // CURLOPT_QUICK_EXIT). That holds the caller for the resolver's own
        // timeout, never longer and never with a killed thread.
        if (activeStream_ != nullptr)
            activeStream_->cancel();
       #endif
    }
    return waitForThreadToExit(timeoutMs);
}

juce::String UpdateChecker::fetchReleasesJson()
{
    // Same request URL::createInputStream(inAddress, 5 s connect timeout, extra
    // headers) built, made directly so cancelAndWait() can reach the stream.
    juce::WebInputStream stream(juce::URL(kReleasesApiUrl), false);
    stream.withExtraHeaders("User-Agent: akroasys-UpdateChecker\r\nAccept: application/vnd.github+json")
          .withConnectionTimeout(5000);

    {
        const juce::ScopedLock sl(streamLock_);
        if (cancelled_)
            return {};
        activeStream_ = &stream;
    }

    // Unpublish before the stream goes out of scope — on every exit, a throw
    // from connect or the read included — so a concurrent cancel never touches
    // a destroyed stream. Declared after `stream`, so it runs first. cancel()
    // runs under this lock, so once this has the lock no cancel is inside the
    // stream any more.
    struct Unpublish
    {
        UpdateChecker& owner;
        ~Unpublish()
        {
            const juce::ScopedLock sl(owner.streamLock_);
            owner.activeStream_ = nullptr;
        }
    } unpublish { *this };

    juce::String body;
    if (stream.connect(nullptr) && ! stream.isError() && ! threadShouldExit())
        body = stream.readEntireStreamAsString();
    return body;
}

bool UpdateChecker::isNewer(const juce::String& latestTag, const juce::String& current)
{
    return compareSemVer(parseSemVer(latestTag), parseSemVer(current)) > 0;
}

void UpdateChecker::run()
{
    const auto body = fetchReleasesJson();
    if (threadShouldExit() || body.isEmpty())
        return;

    auto parsed = juce::JSON::parse(body);
    auto* releases = parsed.getArray();   // null if GitHub returned an error object
    if (releases == nullptr || threadShouldExit())
        return;

    // Pick the highest-precedence non-draft release across the page (the API sorts
    // by created_at, but a re-tagged patch could land out of version order, so we
    // compare rather than trusting position).
    juce::String bestTag, bestUrl;
    SemVer bestVer;
    bool haveBest = false;
    for (const auto& item : *releases)
    {
        auto* obj = item.getDynamicObject();
        if (obj == nullptr)
            continue;
        if (static_cast<bool>(obj->getProperty("draft")))
            continue;
        const juce::String tag = obj->getProperty("tag_name").toString();
        if (tag.isEmpty())
            continue;
        const SemVer v = parseSemVer(tag);
        if (! haveBest || compareSemVer(v, bestVer) > 0)
        {
            haveBest = true;
            bestVer  = v;
            bestTag  = tag;
            bestUrl  = obj->getProperty("html_url").toString();
        }
    }

    if (! haveBest || threadShouldExit())
        return;

    if (compareSemVer(bestVer, parseSemVer(currentVersion_)) > 0)
    {
        auto cb = onUpdateAvailable;
        juce::MessageManager::callAsync([cb, bestTag, bestUrl]
        {
            if (cb)
                cb(bestTag, bestUrl);
        });
    }
}
