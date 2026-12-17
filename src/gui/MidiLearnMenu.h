#pragma once
#include <JuceHeader.h>
#include "../PluginProcessor.h"

/**
 * Show a context menu for MIDI CC Learn on a named APVTS parameter.
 * Call from a right-click handler on any learnable control.
 */
inline void showMidiLearnMenu(T5ynthProcessor& proc,
                               const juce::String& paramId,
                               juce::Point<int> screenPos)
{
    // A learned binding answers the device it was learned from: the Launch Control XL,
    // or any other. A control can have one of each.
    const int otherCc = proc.findBoundCc(paramId, /*fromXl=*/false);
    const int xlCc    = proc.findBoundCc(paramId, /*fromXl=*/true);
    const bool learningThis = proc.isMidiLearnActive()
                           && proc.getMidiLearnParamId() == paramId;

    juce::PopupMenu menu;
    menu.addItem(1, learningThis ? "Cancel MIDI Learn" : "MIDI Learn");

    if (otherCc >= 0 || xlCc >= 0)
    {
        juce::StringArray bound;
        if (otherCc >= 0) bound.add("CC " + juce::String(otherCc));
        if (xlCc >= 0)    bound.add("XL CC " + juce::String(xlCc));
        menu.addSeparator();
        menu.addItem(2, "Clear " + bound.joinIntoString(" and ")
                        + (bound.size() > 1 ? " bindings" : " binding"));
        menu.addItem(3, "Bound to " + bound.joinIntoString(", "), false, false);
    }

    menu.showMenuAsync(
        juce::PopupMenu::Options().withTargetScreenArea(
            juce::Rectangle<int>(screenPos, screenPos)),
        [procPtr = &proc, paramId](int result)
        {
            if (result == 1)
            {
                if (procPtr->isMidiLearnActive()
                    && procPtr->getMidiLearnParamId() == paramId)
                    procPtr->cancelMidiLearn();
                else
                    procPtr->startMidiLearn(paramId);
            }
            else if (result == 2)
            {
                for (const bool fromXl : { false, true })
                    if (const int cc = procPtr->findBoundCc(paramId, fromXl); cc >= 0)
                        procPtr->clearCcMapping(cc, fromXl);
            }
        });
}
