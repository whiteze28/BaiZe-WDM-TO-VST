// WDM-TO-VST plugin entry point (JUCE VST3)
#include <JuceHeader.h>
#include "WdmToVstProcessor.h"

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new WdmToVstAudioProcessor();
}
