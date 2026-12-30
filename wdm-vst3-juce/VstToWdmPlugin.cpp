// VST-TO-WDM plugin entry point (JUCE VST3)
#include <JuceHeader.h>
#include "VstToWdmProcessor.h"

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new VstToWdmAudioProcessor();
}
