#include "CachePositionsDisplay.h"
#include "GuiHelpers.h"

namespace
{
// A filled min/max envelope for one take, into `area` of `g` in `colour`.
// Pairs are interleaved min0,max0,min1,max1,... — the same decimation shape
// SynthPanel builds from an inference cache entry's channel 0. Fewer than
// one pair draws nothing rather than guess at a shape with no data.
void drawPeakStrip (juce::Graphics& g, juce::Rectangle<float> area,
                    const std::vector<float>& minMaxPairs, juce::Colour colour)
{
    const int numPairs = static_cast<int>(minMaxPairs.size() / 2);
    if (numPairs < 1 || area.getWidth() < 1.0f || area.getHeight() < 1.0f)
        return;

    const float midY  = area.getCentreY();
    const float halfH = area.getHeight() * 0.5f;
    const float denom = static_cast<float>(juce::jmax(1, numPairs - 1));
    auto xAt = [&](int i) { return area.getX() + area.getWidth() * (static_cast<float>(i) / denom); };

    // Top edge left-to-right on the max values, then back right-to-left on
    // the min values, closed — the standard filled-envelope waveform shape,
    // legible at the few pixels of height a row gets here.
    juce::Path p;
    for (int i = 0; i < numPairs; ++i)
    {
        const float maxV = juce::jlimit(-1.0f, 1.0f, minMaxPairs[static_cast<size_t>(i * 2 + 1)]);
        const float y = midY - maxV * halfH;
        if (i == 0) p.startNewSubPath(xAt(i), y);
        else        p.lineTo(xAt(i), y);
    }
    for (int i = numPairs - 1; i >= 0; --i)
    {
        const float minV = juce::jlimit(-1.0f, 1.0f, minMaxPairs[static_cast<size_t>(i * 2)]);
        p.lineTo(xAt(i), midY - minV * halfH);
    }
    p.closeSubPath();

    g.setColour(colour);
    g.fillPath(p);
}
} // namespace

void CachePositionsDisplay::setPositions (const std::vector<std::vector<float>>& strips)
{
    positionStrips_ = strips;
    rebuildRowSoundingCounts();
    rebuildStripsImages();
    repaint();
}

void CachePositionsDisplay::clearPositions()
{
    positionStrips_.clear();
    rebuildRowSoundingCounts();
    rebuildStripsImages();
    repaint();
}

void CachePositionsDisplay::rebuildRowSoundingCounts()
{
    rowSoundingCount_.fill(0);
    const int n = static_cast<int>(positionStrips_.size());
    for (const auto& v : voices_)
    {
        const int row = resolvePosition(v.cur);
        if (row >= 0 && row < n)
            ++rowSoundingCount_[static_cast<size_t>(row)];
    }
}

void CachePositionsDisplay::rebuildStripsImages()
{
    const int w = leftThirdBounds_.getWidth();
    const int h = leftThirdBounds_.getHeight();
    const int n = static_cast<int>(positionStrips_.size());
    if (w <= 0 || h <= 0 || n <= 0)
    {
        // No data or no room yet (e.g. setPositions() arriving before the
        // first resized()) — an invalid Image is what paint()'s isValid()
        // check expects, not a zero-sized one.
        stripsActiveImage_ = {};
        stripsMutedImage_  = {};
        return;
    }

    stripsActiveImage_ = juce::Image(juce::Image::ARGB, w * kImageScale, h * kImageScale, true);
    stripsMutedImage_  = juce::Image(juce::Image::ARGB, w * kImageScale, h * kImageScale, true);
    juce::Graphics gActive(stripsActiveImage_);
    juce::Graphics gMuted(stripsMutedImage_);
    gActive.addTransform(juce::AffineTransform::scale(static_cast<float>(kImageScale)));
    gMuted.addTransform(juce::AffineTransform::scale(static_cast<float>(kImageScale)));

    const int rowH = h / n;
    const auto mono = juce::Font(juce::FontOptions(juce::jlimit(8.0f, 12.0f, static_cast<float>(rowH) * 0.62f))
                                 .withName(juce::Font::getDefaultMonospacedFontName()));
    // GlyphArrangement, not Font::getStringWidth (deprecated) - same idiom
    // LcoTraceView.h uses for its own monospace measurements, and the only
    // one of the two that actually measures THIS font rather than the
    // default proportional one.
    const int labelW = juce::jmin(w / 3,
        static_cast<int>(std::ceil(juce::GlyphArrangement::getStringWidth(mono, "W16"))) + 6);
    const juce::Colour mutedColour = kTextMuted.withAlpha(0.34f);

    for (int row = 0; row < n; ++row)
    {
        // rowBoundsFor is in the component's own coordinates; both images are
        // sized to leftThirdBounds_ alone, so translate into their local
        // (0,0) origin before drawing into them.
        auto rb = rowBoundsFor(row).translated(-leftThirdBounds_.getX(), -leftThirdBounds_.getY());
        rb.removeFromLeft(2);                         // a W drawn at the very edge loses its first stroke
        auto labelArea = rb.removeFromLeft(labelW);   // rb is left holding the strip's own area

        const juce::String label = "W" + juce::String(row + 1);
        gActive.setColour(kOscCol);
        gActive.setFont(mono);
        gActive.drawText(label, labelArea, juce::Justification::centredLeft, false);
        drawPeakStrip(gActive, rb.toFloat(), positionStrips_[static_cast<size_t>(row)], kOscCol);

        gMuted.setColour(mutedColour);
        gMuted.setFont(mono);
        gMuted.drawText(label, labelArea, juce::Justification::centredLeft, false);
        drawPeakStrip(gMuted, rb.toFloat(), positionStrips_[static_cast<size_t>(row)], mutedColour);
    }
}

juce::Rectangle<int> CachePositionsDisplay::rowBoundsFor (int row) const
{
    const int n = static_cast<int>(positionStrips_.size());
    if (row < 0 || row >= n || leftThirdBounds_.isEmpty())
        return {};
    const int rowH = leftThirdBounds_.getHeight() / n;
    const int y = leftThirdBounds_.getY() + row * rowH;
    // The last row absorbs the integer-division remainder so the strips
    // cover the card's full height rather than leaving a gap under the
    // bottom one.
    const int bottom = (row == n - 1) ? leftThirdBounds_.getBottom() : y + rowH;
    return { leftThirdBounds_.getX(), y, leftThirdBounds_.getWidth(), bottom - y };
}

void CachePositionsDisplay::updateRowCount (int row, int delta)
{
    if (row < 0 || row >= static_cast<int>(positionStrips_.size()))
        return;
    auto& count = rowSoundingCount_[static_cast<size_t>(row)];
    const bool wasSounding = count > 0;
    count = juce::jmax(0, count + delta);
    if (wasSounding != (count > 0))
        repaint(rowBoundsFor(row));
}

juce::Rectangle<int> CachePositionsDisplay::cellBoundsFor (int voice) const
{
    if (voice < 0 || voice >= kNumVoices || rightAreaBounds_.isEmpty())
        return {};
    const int col  = voice / 8;    // 0: v01..v08, 1: v09..v16
    const int row  = voice % 8;
    const int colW = rightAreaBounds_.getWidth() / 2;
    const int rowH = rightAreaBounds_.getHeight() / 8;
    const int x = rightAreaBounds_.getX() + col * colW;
    const int y = rightAreaBounds_.getY() + row * rowH;
    // The right column and the bottom row absorb the integer-division
    // remainder so the grid fills the card exactly, like rowBoundsFor above.
    const int right  = (col == 1) ? rightAreaBounds_.getRight()  : x + colW;
    const int bottom = (row == 7) ? rightAreaBounds_.getBottom() : y + rowH;
    return { x, y, right - x, bottom - y };
}

int CachePositionsDisplay::resolvePosition (int byte) const
{
    if (byte == 0xFF) return -1;
    if (byte == 0)     return masterIndex_;   // -1 when the loaded sound is not a take
    return byte - 1;
}

juce::String CachePositionsDisplay::labelFor (int byte) const
{
    const int pos = resolvePosition(byte);
    return pos < 0 ? juce::String::fromUTF8("\xE2\x80\x94")   // "—"
                   : "W" + juce::String(pos + 1);
}

juce::String CachePositionsDisplay::codeFor (const VoiceCell& v) const
{
    if (v.cur == 0xFF)
        return juce::String::fromUTF8("\xE2\x80\x94");   // "—" — not sounding, full stop
    if (v.crossfading)
        return labelFor(v.prev) + " " + juce::String::fromUTF8("\xE2\x86\x92") + " " + labelFor(v.cur);
    return labelFor(v.cur);
}

void CachePositionsDisplay::setVoiceState (int voice, int cur, int prev, bool crossfading)
{
    if (voice < 0 || voice >= kNumVoices)
        return;
    auto& v = voices_[static_cast<size_t>(voice)];
    if (v.cur == cur && v.prev == prev && v.crossfading == crossfading)
        return;   // SynthPanel already gates its call on a genuine change; this mirrors that defensively

    const int oldRow = resolvePosition(v.cur);
    v.cur = cur; v.prev = prev; v.crossfading = crossfading;
    const int newRow = resolvePosition(v.cur);
    if (oldRow != newRow)
    {
        updateRowCount(oldRow, -1);
        updateRowCount(newRow, +1);
    }
    repaint(cellBoundsFor(voice));
}

void CachePositionsDisplay::setMasterIndex (int idx)
{
    if (idx == masterIndex_)
        return;
    const int oldIdx = masterIndex_;
    masterIndex_ = idx;

    // Any voice reading byte 0 — cur (what it plays now) or prev (the far
    // side of an in-flight crossfade arrow) — is bound to this index via
    // resolvePosition, and its own cur/prev did not change, so setVoiceState
    // never ran for it. Without this pass such a voice's cell would go on
    // naming the take the master left, and the row it used to belong to
    // would stay lit, for as long as the note stays held through a fresh
    // generation landing.
    int soundingOnMaster = 0;
    for (int i = 0; i < kNumVoices; ++i)
    {
        const auto& v = voices_[static_cast<size_t>(i)];
        if (v.cur == 0)
            ++soundingOnMaster;
        if (v.cur == 0 || v.prev == 0)
            repaint(cellBoundsFor(i));
    }
    if (soundingOnMaster > 0)
    {
        updateRowCount(oldIdx, -soundingOnMaster);
        updateRowCount(idx,    +soundingOnMaster);
    }
}

void CachePositionsDisplay::paint (juce::Graphics& g)
{
    g.fillAll(kSurface);

    g.setFont(juce::FontOptions(11.0f));
    g.setColour(juce::Colour(0xffaaaaaa));   // the waveform view's region label
    g.drawText("Cache", getLocalBounds().removeFromTop(kHeaderHeight), juce::Justification::centredLeft);

    // ── Left third: cache-take strips, blitted from the cached images — see
    // their member comments for why paint() never draws them directly. ──
    const int n = static_cast<int>(positionStrips_.size());
    for (int row = 0; row < n; ++row)
    {
        auto rb = rowBoundsFor(row);
        if (rb.isEmpty())
            continue;
        const bool sounding = rowSoundingCount_[static_cast<size_t>(row)] > 0;
        auto& img = sounding ? stripsActiveImage_ : stripsMutedImage_;
        if (! img.isValid())
            continue;
        auto src = rb.translated(-leftThirdBounds_.getX(), -leftThirdBounds_.getY());
        g.drawImage(img, rb.getX(), rb.getY(), rb.getWidth(), rb.getHeight(),
                   src.getX() * kImageScale, src.getY() * kImageScale,
                   src.getWidth() * kImageScale, src.getHeight() * kImageScale);
    }

    // ── Right two-thirds: sixteen voice cells ──
    if (rightAreaBounds_.isEmpty())
        return;
    // Tag and code side by side: a row is about 17 px high on the standard card,
    // which has no room for the code under the tag.
    const float codeFs  = juce::jlimit(9.0f, 15.0f, static_cast<float>(rightAreaBounds_.getHeight()) / 8.0f * 0.66f);
    const float labelFs = juce::jmax(8.0f, codeFs * 0.8f);
    const auto monoCode  = juce::Font(juce::FontOptions(codeFs).withName(juce::Font::getDefaultMonospacedFontName()));
    const auto monoLabel = juce::Font(juce::FontOptions(labelFs).withName(juce::Font::getDefaultMonospacedFontName()));
    const int labelW = static_cast<int>(std::ceil(juce::GlyphArrangement::getStringWidth(monoLabel, "v16"))) + 4;

    for (int i = 0; i < kNumVoices; ++i)
    {
        auto cell = cellBoundsFor(i);
        if (cell.isEmpty())
            continue;
        const auto& v = voices_[static_cast<size_t>(i)];
        const bool sounding = v.cur != 0xFF;

        auto bg = cell.reduced(1);
        g.setColour(sounding ? kOscCol.withAlpha(0.16f) : kSurface);
        g.fillRect(bg);
        g.setColour(sounding ? kOscCol.withAlpha(0.8f) : kBorder);
        g.drawRect(bg, 1);

        auto inner = cell.reduced(5, 1);
        auto labelArea = inner.removeFromLeft(labelW);
        g.setFont(monoLabel);
        g.setColour(kTextMuted);
        g.drawText("v" + juce::String(i + 1).paddedLeft('0', 2), labelArea, juce::Justification::centredLeft, false);

        g.setFont(monoCode);
        g.setColour(sounding ? kTextPrimary : kTextMuted);
        g.drawText(codeFor(v), inner, juce::Justification::centred, false);
    }
}

void CachePositionsDisplay::resized()
{
    auto b = getLocalBounds();
    b.removeFromTop(kHeaderHeight);
    leftThirdBounds_ = b.removeFromLeft(b.getWidth() / 3);
    rightAreaBounds_ = b;
    rebuildStripsImages();
}
