#include "PluginProcessor.h"

namespace
{
    // Rate choices and their length in quarter-note beats
    const juce::StringArray kRateNames { "1/4", "1/8", "1/8T", "1/16", "1/16T", "1/32", "1/64" };
    const double kRateBeats[] { 1.0, 0.5, 1.0 / 3.0, 0.25, 1.0 / 6.0, 0.125, 0.0625 };
}

VoxStutterAudioProcessor::VoxStutterAudioProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PARAMS", createLayout())
{
}

juce::AudioProcessorValueTreeState::ParameterLayout VoxStutterAudioProcessor::createLayout()
{
    using namespace juce;
    std::vector<std::unique_ptr<RangedAudioParameter>> p;

    p.push_back (std::make_unique<AudioParameterBool>   (ParameterID { "stutter", 1 }, "Stutter", false));
    p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "rate",    1 }, "Rate", kRateNames, 3));
    p.push_back (std::make_unique<AudioParameterFloat>  (ParameterID { "mix",     1 }, "Mix",
                                                         NormalisableRange<float> (0.0f, 1.0f), 1.0f));
    p.push_back (std::make_unique<AudioParameterFloat>  (ParameterID { "gate",    1 }, "Gate",
                                                         NormalisableRange<float> (0.05f, 1.0f), 1.0f));
    p.push_back (std::make_unique<AudioParameterFloat>  (ParameterID { "pitch",   1 }, "Pitch (semitones)",
                                                         NormalisableRange<float> (-12.0f, 12.0f, 0.01f), 0.0f));
    p.push_back (std::make_unique<AudioParameterBool>   (ParameterID { "reverse", 1 }, "Reverse", false));
    p.push_back (std::make_unique<AudioParameterFloat>  (ParameterID { "fade",    1 }, "Fade (ms)",
                                                         NormalisableRange<float> (0.5f, 20.0f, 0.1f, 0.5f), 3.0f));

    return { p.begin(), p.end() };
}

void VoxStutterAudioProcessor::prepareToPlay (double sampleRate, int)
{
    sr = sampleRate;
    ringSize = (int) (sampleRate * 4.0); // 4 seconds of history
    ring.setSize (2, ringSize);
    loop.setSize (2, ringSize);
    ring.clear();
    loop.clear();
    writePos = 0;
    wasEngaged = false;
    engageSmooth = 0.0f;
    midiNotesHeld = 0;
    readPos = 0.0;
    loopLen = 1;
}

bool VoxStutterAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto& out = layouts.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
        return false;
    return out == layouts.getMainInputChannelSet();
}

void VoxStutterAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;

    const int numCh = juce::jmin (buffer.getNumChannels(), 2);
    const int numSamples = buffer.getNumSamples();

    // --- MIDI: any held note engages the stutter
    for (const auto meta : midi)
    {
        const auto m = meta.getMessage();
        if (m.isNoteOn())             ++midiNotesHeld;
        else if (m.isNoteOff())       midiNotesHeld = juce::jmax (0, midiNotesHeld - 1);
        else if (m.isAllNotesOff() || m.isAllSoundOff()) midiNotesHeld = 0;
    }

    // --- Parameters
    const bool  stutterParam = apvts.getRawParameterValue ("stutter")->load() > 0.5f;
    const int   rateIdx      = (int) apvts.getRawParameterValue ("rate")->load();
    const float mix          = apvts.getRawParameterValue ("mix")->load();
    const float gate         = apvts.getRawParameterValue ("gate")->load();
    const float semis        = apvts.getRawParameterValue ("pitch")->load();
    const bool  reverse      = apvts.getRawParameterValue ("reverse")->load() > 0.5f;
    const float fadeMs       = apvts.getRawParameterValue ("fade")->load();

    const bool engaged = stutterParam || midiNotesHeld > 0;

    // --- Tempo from host (FL Studio provides it); default 120 BPM
    double bpm = 120.0;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
            if (auto b = pos->getBpm())
                bpm = juce::jmax (20.0, *b);

    const double beats = kRateBeats[juce::jlimit (0, (int) std::size (kRateBeats) - 1, rateIdx)];
    const int requestedLen = (int) std::round (60.0 / bpm * beats * sr);

    // --- Capture the last slice of audio when the stutter turns on
    if (engaged && ! wasEngaged)
    {
        loopLen = juce::jlimit (64, ringSize - 1, requestedLen);
        for (int ch = 0; ch < 2; ++ch)
        {
            const float* src = ring.getReadPointer (ch);
            float* dst = loop.getWritePointer (ch);
            for (int i = 0; i < loopLen; ++i)
                dst[i] = src[(writePos - loopLen + i + ringSize) % ringSize];
        }
        readPos = 0.0;
    }
    wasEngaged = engaged;

    const double speed = std::pow (2.0, (double) semis / 12.0);
    const double fadeSamples = juce::jmax (1.0, (double) fadeMs * 0.001 * sr);
    const float smoothCoef = 1.0f - std::exp (-1.0f / (0.005f * (float) sr)); // ~5 ms engage ramp
    const float target = engaged ? 1.0f : 0.0f;

    for (int i = 0; i < numSamples; ++i)
    {
        engageSmooth += (target - engageSmooth) * smoothCoef;
        const bool active = engageSmooth > 0.0001f;

        float env = 0.0f;
        int i0 = 0, i1 = 0;
        float frac = 0.0f;

        if (active)
        {
            const double gateLen = (double) gate * loopLen;
            env = 1.0f;
            if (readPos >= gateLen)
                env = 0.0f;
            else
            {
                const double a = readPos / fadeSamples;
                const double b = (gateLen - readPos) / fadeSamples;
                env = (float) juce::jlimit (0.0, 1.0, juce::jmin (a, b));
            }

            double idx = reverse ? ((double) loopLen - 1.0 - readPos) : readPos;
            idx = juce::jlimit (0.0, (double) loopLen - 1.0, idx);
            i0 = (int) idx;
            frac = (float) (idx - i0);
            i1 = (i0 + 1) % loopLen;
        }

        for (int ch = 0; ch < numCh; ++ch)
        {
            float* data = buffer.getWritePointer (ch);
            const float dry = data[i];

            // always record input
            ring.getWritePointer (ch)[writePos] = dry;

            if (active)
            {
                const float* lp = loop.getReadPointer (ch);
                const float wet = (lp[i0] + (lp[i1] - lp[i0]) * frac) * env;
                const float amt = mix * engageSmooth;
                data[i] = dry * (1.0f - amt) + wet * amt;
            }
        }

        writePos = (writePos + 1) % ringSize;

        if (active)
        {
            readPos += speed;
            while (readPos >= (double) loopLen)
                readPos -= (double) loopLen;
        }
    }
}

juce::AudioProcessorEditor* VoxStutterAudioProcessor::createEditor()
{
    return new juce::GenericAudioProcessorEditor (*this);
}

void VoxStutterAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (auto xml = apvts.copyState().createXml())
        copyXmlToBinary (*xml, destData);
}

void VoxStutterAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new VoxStutterAudioProcessor();
}
