// The waveform card's two views while the neural cache is full.
//
// The voices view (CachePositionsDisplay) lies over the whole card, and the
// waveform view under it holds P1/P2/P3, the lock and, in the wavetable fan, the
// scan drag. The VOICES button in the header strip switches between them, so:
//
//   A. with the cache off or still filling there is nothing to switch to: no
//      button, the waveform view is there;
//   B. with the cache full the button is there and the view is the one chosen;
//   C. a click on the button shows the voices view, a second one brings the
//      waveform view back, and the click lands on the button in both;
//   D. the choice is the machine's: a panel built afterwards opens with it;
//   E. emptying the cache while the voices view shows brings the waveform back;
//   F. a sounding voice's field shows WHICH take it plays: the code is drawn in
//      the room the card really leaves it, so another take is another picture;
//   G. a reload of the same sound (the HF button) stays the take it was, and a
//      processor that has stopped shows no sounding voice.
//
// With a directory as argument, writes the card's pictures there.
//
// The choice is stored in the settings file of the machine the test runs on;
// the value found there is put back at the end.
//
// Build: tools/build_offline_tool.sh. Exits non-zero on failure.
#include "JuceHeader.h"
#include "PluginProcessor.h"
#include "gui/CachePositionsDisplay.h"
#include "gui/SynthPanel.h"
#include "gui/T5ynthLookAndFeel.h"
#include "gui/WaveformDisplay.h"

#include <cmath>
#include <cstdio>
#include <memory>

namespace
{
int failures = 0;
constexpr double kRate = 48000.0;
constexpr int kBlock = 512;

void check(const char* what, bool ok)
{
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (! ok) ++failures;
}

void blocks(T5ynthProcessor& p, int n, juce::MidiBuffer first = {})
{
    juce::AudioBuffer<float> buf(2, kBlock);
    for (int i = 0; i < n; ++i)
    {
        buf.clear();
        p.processBlock(buf, first);
        first.clear();
    }
    p.announcePendingParamChanges();
}

juce::AudioBuffer<float> take(int index)
{
    juce::AudioBuffer<float> b(2, 48000);
    for (int s = 0; s < b.getNumSamples(); ++s)
    {
        const float t = static_cast<float>(s) / 48000.0f;
        const float env = std::exp(-t * static_cast<float>(1 + index % 5));
        const float v = 0.8f * env * std::sin(6.2831853f * 110.0f * static_cast<float>(index + 1) * t);
        b.setSample(0, s, v);
        b.setSample(1, s, v);
    }
    return b;
}

template <typename T> T* childOf(juce::Component& parent)
{
    for (auto* c : parent.getChildren())
        if (auto* t = dynamic_cast<T*>(c))
            return t;
    return nullptr;
}

struct Card
{
    explicit Card(T5ynthProcessor& p) : panel(p)
    {
        panel.setLookAndFeel(&lnf);
        panel.setSize(620, 900);
        panel.setVisible(true);           // getComponentAt answers for a visible panel only
        waveform = childOf<WaveformDisplay>(panel);
        grid     = childOf<CachePositionsDisplay>(panel);
        button   = childOf<WaveformDisplay::LockButton>(panel);
        tick();
    }

    void tick()
    {
        juce::Thread::sleep(45);          // the panel's timer runs at 30 Hz
        juce::Timer::callPendingTimersSynchronously();
    }
    /** A click at the button's centre, delivered to whatever lies on top there. */
    bool clickButton()
    {
        auto* hit = panel.getComponentAt(button->getBounds().getCentre());
        if (hit != button)
            return false;
        const auto src = juce::Desktop::getInstance().getMainMouseSource();
        const auto now = juce::Time::getCurrentTime();
        button->mouseDown(juce::MouseEvent(src, { 2.0f, 2.0f }, {}, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                           button, button, now, { 2.0f, 2.0f }, now, 1, false));
        return true;
    }
    void picture(const juce::File& dir, const char* name)
    {
        if (dir == juce::File()) return;
        auto img = panel.createComponentSnapshot(waveform->getBounds().expanded(6), true, 2.0f);
        auto f = dir.getChildFile(juce::String(name) + ".png");
        f.deleteFile();
        juce::FileOutputStream out(f);
        juce::PNGImageFormat().writeImageToStream(img, out);
    }

    T5ynthLookAndFeel lnf;
    SynthPanel panel;
    WaveformDisplay* waveform = nullptr;
    CachePositionsDisplay* grid = nullptr;
    WaveformDisplay::LockButton* button = nullptr;
};
} // namespace

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI gui;
    const juce::File dir = argc > 1 ? juce::File(juce::String::fromUTF8(argv[1])) : juce::File();

    T5ynthProcessor p;
    p.setPlayConfigDetails(0, 2, kRate, kBlock);
    p.prepareToPlay(kRate, kBlock);
    const bool before = p.getCachePositionsShown();
    p.setCachePositionsShown(false);

    constexpr int kDepth = 8;
    {
        Card c(p);
        if (c.waveform == nullptr || c.grid == nullptr || c.button == nullptr)
        {
            std::printf("  the card's parts were not found\n");
            p.setCachePositionsShown(before);
            return 1;
        }
        check("cache off: no button, waveform view", ! c.button->isVisible() && c.waveform->isVisible() && ! c.grid->isVisible());

        p.setInferenceCacheCapacity(kDepth);
        for (int i = 0; i < kDepth - 1; ++i)
            p.addInferenceCacheEntry(take(i), 48000.0);
        c.tick();
        check("cache filling: no button, waveform view", ! c.button->isVisible() && c.waveform->isVisible() && ! c.grid->isVisible());

        p.addInferenceCacheEntry(take(kDepth - 1), 48000.0);
        p.playInferenceCacheEntry(2);
        c.tick();
        check("cache full: button there, waveform view", c.button->isVisible() && c.waveform->isVisible() && ! c.grid->isVisible());
        check("the button lies inside the card's header strip",
              c.waveform->getBounds().removeFromTop(CachePositionsDisplay::kHeaderHeight).contains(c.button->getBounds()));
        c.picture(dir, "waveform_view");

        check("a click reaches the button over the waveform view", c.clickButton());
        check("then the voices view shows, the waveform is gone", c.grid->isVisible() && ! c.waveform->isVisible());

        juce::MidiBuffer chord;
        for (int n : { 48, 55, 60 })
            chord.addEvent(juce::MidiMessage::noteOn(1, n, 0.8f), 0);
        blocks(p, 8, chord);
        c.tick();
        c.picture(dir, "voices_view");
        int sounding = 0;
        for (int v = 0; v < CachePositionsDisplay::kNumVoices; ++v)
            sounding += (p.getVoicePositionPublish(v) & 0xFFu) != 0xFFu ? 1 : 0;
        check("three held notes are three sounding voices", sounding == 3);

        // The first field, v01, with the same voice on two different takes: ground
        // and border are the same, only the code can differ.
        auto field = [&] {
            auto g = c.grid->getLocalBounds().withTrimmedTop(CachePositionsDisplay::kHeaderHeight);
            g.removeFromLeft(c.grid->getWidth() / 3);
            return c.grid->createComponentSnapshot(g.removeFromLeft(g.getWidth() / 2).removeFromTop(g.getHeight() / 8), true, 2.0f);
        };
        auto same = [](const juce::Image& a, const juce::Image& b) {
            for (int y = 0; y < a.getHeight(); ++y)
                for (int x = 0; x < a.getWidth(); ++x)
                    if (a.getPixelAt(x, y) != b.getPixelAt(x, y)) return false;
            return true;
        };
        const auto onThird = field();
        p.playInferenceCacheEntry(4);
        blocks(p, 8);
        c.tick();
        check("a held voice on another take is another picture of its field", ! same(onThird, field()));
        c.picture(dir, "voices_view_after_switch");

        p.loadGeneratedAudio(p.getGeneratedAudioRaw(), p.getGeneratedSampleRate());
        check("a reload of the same sound stays its take", p.getInferenceCacheLoadedIndex() == 4);
        p.loadGeneratedAudio(take(20), 48000.0);
        check("another sound is no take", p.getInferenceCacheLoadedIndex() == -1);
        p.playInferenceCacheEntry(4);

        Card second(p);
        check("a panel built now opens in the voices view", second.grid->isVisible() && ! second.waveform->isVisible());

        check("a click reaches the button over the voices view", c.clickButton());
        check("then the waveform view is back", c.waveform->isVisible() && ! c.grid->isVisible());

        c.clickButton();
        p.setInferenceCacheCapacity(0);
        c.tick();
        check("cache emptied in the voices view: waveform back, no button", ! c.button->isVisible() && c.waveform->isVisible() && ! c.grid->isVisible());
    }

    p.setCachePositionsShown(before);
    p.releaseResources();
    int left = 0;
    for (int v = 0; v < CachePositionsDisplay::kNumVoices; ++v)
        left += p.getVoicePositionPublish(v) != 0xFFFFu ? 1 : 0;
    check("stopped with three notes held: no voice shown as sounding", left == 0);
    std::printf("%s\n", failures == 0 ? "ALL PASS" : (juce::String(failures) + " FAIL").toRawUTF8());
    return failures == 0 ? 0 : 1;
}
