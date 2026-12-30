#include "PhraseView.h"
#include "GuiHelpers.h"
#include "../PluginProcessor.h"

namespace
{
constexpr int kInfoW = 106, kInfoMaxW = 150;   // "Bar 16 of 16", "Chord Am(maj7)"
constexpr int kNameW = 38;
constexpr int kNoteGap = 4;   // between two notes; a slide closes it

juce::String fromUtf8(const std::string& s)
{
    return juce::String::fromUTF8(s.data(), static_cast<int>(s.size()));
}
} // namespace

PhraseView::PhraseView(T5ynthProcessor& p) : processor(p)
{
    // Read-only: clicks go through to the panel.
    setInterceptsMouseClicks(false, false);
}

// ─── Poll ───────────────────────────────────────────────────────────────────

void PhraseView::poll()
{
    pollRows();
    pollInfo();

    for (int r = 0; r < numRows; ++r)
    {
        const int part = rows[static_cast<size_t>(r)].part;
        const auto cfg = processor.phraseConfigFromParams(part);
        // All parts have the same steps per bar.
        const int spq = juce::jmax(1, cfg.stepsPerBar / 4);
        if (spq != stepsPerQuarter)
        {
            stepsPerQuarter = spq;
            repaint(gridArea);
        }
        auto& view = parts[static_cast<size_t>(part)];
        const float velocity = processor.getPhrasePartVelocity(part);
        if (cfg.transpose != view.transpose || ! juce::approximatelyEqual(velocity, view.velocity))
        {
            view.transpose = cfg.transpose;
            view.velocity = velocity;
            repaint(rowBounds(r));
        }
    }

    int cur = -1;
    bool anyOn = false;
    for (int r = 0; r < numRows; ++r)
    {
        const auto& row = rows[static_cast<size_t>(r)];
        if (! row.on) continue;
        anyOn = true;
        pollSteps(row.part);
        cur = juce::jmax(cur, processor.getPhraseSequencer(row.part)
                                  .currentStepForGui.load(std::memory_order_relaxed));
    }
    // All off: the bar's steps come from the shown part, which is not played.
    if (! anyOn && numRows > 0) pollSteps(rows[0].part);
    const int lit = cur < numSteps ? cur : -1;
    if (lit != currentStep)
    {
        const int before = currentStep;
        currentStep = lit;
        for (int r = 0; r < numRows; ++r)
        {
            const auto& row = rows[static_cast<size_t>(r)];
            if (! row.on) continue;
            for (const int k : { before, lit })
                if (k >= 0)
                {
                    const auto span = noteSpan(row.part, k);
                    repaintSteps(row.part, span.getStart(), span.getEnd() - 1);
                }
        }
    }
}

void PhraseView::pollRows()
{
    std::array<Row, kNumParts> now {};
    int n = 0;
    const int shown = processor.getPhraseShownPart();
    for (int p = 0; p < kNumParts; ++p)
        if (const bool on = processor.isPhrasePartOn(p); on || p == shown)
            now[static_cast<size_t>(n++)] = { p, on, p == shown };
    if (n == numRows && now == rows) return;
    rows = now;
    numRows = n;
    updateFonts();
    repaint();
}

void PhraseView::pollSteps(int part)
{
    const auto& seq = processor.getPhraseSequencer(part);
    auto& view = parts[static_cast<size_t>(part)];

    // The generation before the words: a view read while the sequencer
    // publishes the next one is read under the generation before that
    // publish, so the next poll reads it again.
    const std::uint32_t gen = seq.viewGeneration.load(std::memory_order_acquire);
    if (view.read && gen == view.generation) return;
    view.read = true;
    view.generation = gen;

    std::array<PhraseModel::StepView, PhraseModel::kMaxBarSteps> v {};
    const int n = seq.readView(v);
    if (n != numSteps)
    {
        numSteps = n;
        repaint(gridArea);
    }
    int lo = PhraseModel::kMaxBarSteps, hi = -1;
    for (int k = 0; k < PhraseModel::kMaxBarSteps; ++k)
    {
        Step t;
        if (k < n && v[static_cast<size_t>(k)].note >= 0)
        {
            const auto& s = v[static_cast<size_t>(k)];
            t.note = s.note;
            t.accent = s.accent;
            if (s.slide)
            {
                // The held note glides into the next onset; rests in between
                // are its sustain. None left in the bar: it glides into the
                // next bar.
                t.slideTo = n;
                for (int j = k + 1; j < n; ++j)
                    if (v[static_cast<size_t>(j)].note >= 0) { t.slideTo = j; break; }
            }
        }
        Step& old = view.steps[static_cast<size_t>(k)];
        if (! (t == old))
        {
            lo = juce::jmin(lo, k);
            hi = juce::jmax(hi, k, juce::jmax(old.slideTo, t.slideTo));
            old = t;
        }
    }
    if (hi >= lo) repaintSteps(part, lo, hi);
}

void PhraseView::pollInfo()
{
    // From a part that plays: all are in the same bar over the same chord, but
    // one just switched on stands at the first bar until its next block.
    int from = processor.getPhraseShownPart();
    bool found = false;
    for (int r = 0; r < numRows; ++r)
    {
        const auto& row = rows[static_cast<size_t>(r)];
        if (! row.on) continue;
        const bool plays = processor.getPhraseSequencer(row.part)
                               .currentStepForGui.load(std::memory_order_relaxed) >= 0;
        if (plays || ! found) from = row.part;
        found = true;
        if (plays) break;
    }

    const auto& seq = processor.getPhraseSequencer(from);
    const auto cfg = processor.phraseConfigFromParams(from);
    const int bar = seq.currentBarForGui.load(std::memory_order_relaxed);
    const int bars = PhraseModel::phraseBarsOf(cfg);

    std::array<juce::String, 3> now;
    now[0] = "Bar " + juce::String(PhraseModel::floorMod(bar, bars) + 1) + " of " + juce::String(bars);
    if (cfg.form != PhraseModel::Form::Loop)
        now[1] = PhraseModel::isBUnit(cfg, bar) ? "Form B" : "Form A";
    now[2] = "Chord " + fromUtf8(PhraseModel::chordNameText(seq.readChord()));
    if (now == info) return;
    info = now;
    repaint(infoArea);
}

// ─── Geometry ───────────────────────────────────────────────────────────────

int PhraseView::rowOf(int part) const
{
    for (int r = 0; r < numRows; ++r)
        if (rows[static_cast<size_t>(r)].part == part) return r;
    return -1;
}

juce::Rectangle<int> PhraseView::rowBounds(int row) const
{
    const int n = juce::jmax(1, numRows);
    const int y0 = gridArea.getY() + gridArea.getHeight() * row / n;
    const int y1 = gridArea.getY() + gridArea.getHeight() * (row + 1) / n;
    // A line between two rows.
    return { nameArea.getX(), y0, gridArea.getRight() - nameArea.getX(), y1 - y0 - (row < n - 1 ? 1 : 0) };
}

juce::Rectangle<int> PhraseView::stepColumn(int row, int k) const
{
    const int n = juce::jmax(1, numSteps);
    const int x0 = gridArea.getX() + gridArea.getWidth() * k / n;
    const int x1 = gridArea.getX() + gridArea.getWidth() * (k + 1) / n;
    const auto r = rowBounds(row);
    return { x0, r.getY(), x1 - x0, r.getHeight() };
}

juce::Range<int> PhraseView::noteSpan(int part, int k) const
{
    const auto& steps = parts[static_cast<size_t>(part)].steps;
    for (int j = k; j >= 0; --j)
    {
        const auto& s = steps[static_cast<size_t>(j)];
        if (s.note < 0) continue;
        if (j == k || s.slideTo > k) return { j, juce::jmax(j + 1, s.slideTo) };
        break;
    }
    return { k, k + 1 };
}

void PhraseView::repaintSteps(int part, int lo, int hi)
{
    lo = juce::jmax(lo, 0);
    hi = juce::jmin(hi, numSteps - 1);
    const int row = rowOf(part);
    if (hi < lo || row < 0) return;
    repaint(stepColumn(row, lo).getUnion(stepColumn(row, hi)));
}

void PhraseView::resized()
{
    auto b = getLocalBounds();
    infoArea = b.removeFromLeft(juce::jlimit(kInfoW, kInfoMaxW, b.getWidth() / 8));
    nameArea = b.removeFromLeft(kNameW);
    gridArea = b;
    updateFonts();
}

void PhraseView::updateFonts()
{
    auto sizeFor = [](int rowH) { return juce::jmin(14.0f, static_cast<float>(rowH) * 0.72f); };
    infoFont = uiFont(TextRole::Value, juce::jmin(12.5f, sizeFor(infoArea.getHeight() / 3)));
    const float rowSize = sizeFor(gridArea.getHeight() / juce::jmax(1, numRows));
    nameFont = uiFont(TextRole::Value, juce::jmin(12.5f, rowSize));
    nameBold = uiFont(TextRole::Value, juce::jmin(12.5f, rowSize), true);
    stepFont = uiFont(TextRole::Value, rowSize);
}

// ─── Paint ──────────────────────────────────────────────────────────────────

void PhraseView::paint(juce::Graphics& g)
{
    if (g.clipRegionIntersects(infoArea))
    {
        g.setFont(infoFont);
        for (int i = 0; i < 3; ++i)
        {
            const int y0 = infoArea.getY() + infoArea.getHeight() * i / 3;
            const int y1 = infoArea.getY() + infoArea.getHeight() * (i + 1) / 3;
            g.setColour(i == 0 ? kTextPrimary : kTextSecondary);
            const juce::Rectangle<int> line(infoArea.getX() + 2, y0, infoArea.getWidth() - 6, y1 - y0);
            // A long chord name (Bø7(♭9)add11) goes without the word, and is
            // squeezed rather than cut.
            auto text = info[static_cast<size_t>(i)];
            if (i == 2 && measureTextWidth(text, infoFont.getHeight()) > line.getWidth())
                text = text.fromFirstOccurrenceOf(" ", false, false);
            g.drawFittedText(text, line, juce::Justification::centredLeft, 1, 0.55f);
        }
    }

    // An accent lighter than a plain note, the sounding one lightest.
    const auto accentCol  = kSeqCol.withMultipliedBrightness(1.25f);
    const auto playingCol = kSeqCol.withBrightness(1.0f).withMultipliedSaturation(0.6f);

    for (int r = 0; r < numRows; ++r)
    {
        const auto& row = rows[static_cast<size_t>(r)];
        const auto bounds = rowBounds(r);
        if (! g.clipRegionIntersects(bounds)) continue;

        g.setFont(row.shown ? nameBold : nameFont);
        g.setColour(! row.on ? kTextMuted : row.shown ? kSeqCol : kTextSecondary);
        g.drawText(PhrPart::kEntries[row.part].label, bounds.withWidth(nameArea.getWidth()),
                   juce::Justification::centredLeft, false);

        const auto& view = parts[static_cast<size_t>(row.part)];
        const auto& steps = view.steps;
        // The empty bar first: a slide's note covers the columns it holds over.
        for (int k = 0; k < numSteps; ++k)
        {
            const auto col = stepColumn(r, k);
            // The quarter line stands in the gap before its column.
            if (! g.clipRegionIntersects(col.expanded(kNoteGap / 2, 0))) continue;
            g.setColour(row.on && k == currentStep ? kBorder : kBg);
            g.fillRect(col.withTrimmedRight(kNoteGap));
            if (k % stepsPerQuarter == 0)
            {
                g.setColour(kBorder);
                g.fillRect(col.getX() - (k > 0 ? kNoteGap / 2 : 0), col.getY(), 1, col.getHeight());
            }
        }
        if (! row.on) continue;

        g.setFont(stepFont);
        for (int k = 0; k < numSteps; ++k)
        {
            const auto& s = steps[static_cast<size_t>(k)];
            if (s.note < 0) continue;
            const int last = juce::jlimit(k, numSteps - 1, s.slideTo - 1);
            auto block = stepColumn(r, k).getUnion(stepColumn(r, last));
            if (s.slideTo < 0) block.removeFromRight(kNoteGap);
            if (! g.clipRegionIntersects(block)) continue;
            const bool playing = currentStep >= k && currentStep <= last;
            const auto fill = phraseVelocityColour(playing ? playingCol : s.accent ? accentCol : kSeqCol, view.velocity);
            g.setColour(fill);
            g.fillRect(block);
            if (row.part == PhrPart::Stab) continue;
            g.setColour(switchBoxSelectedTextColour(fill));
            g.drawFittedText(fromUtf8(PhraseModel::noteNameText(juce::jlimit(0, 127, s.note + view.transpose))),
                             stepColumn(r, k).withTrimmedRight(kNoteGap),
                             juce::Justification::centred, 1, 0.8f);
        }
    }
}
