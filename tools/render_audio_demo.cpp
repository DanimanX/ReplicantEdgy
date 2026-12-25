//==============================================================================
// Renders the ReplicantEdgy v2.0 demo track through the real 1:1 Behringer Edge
// plugin DSP engine.
//
//   render_audio_demo [output.wav]
//
// Showcases the refactored 1:1 hardware voice: +/-5-octave analog kick drops,
// true VCO 1 -> VCO 2 FM metallic snares, self-oscillating 24 dB/oct pole-mixed
// HP ladder pings, resonant LP acid lines, 5-cable modular patching, 1800 BPM
// audio-rate sequencing, and VCA -> EXT AUDIO analog feedback.
//==============================================================================

#include <juce_audio_utils/juce_audio_utils.h>

#include "PluginProcessor.h"

#include <iostream>
#include <vector>

namespace
{
    constexpr double kSampleRate = 48000.0;
    constexpr int kBlockSize = 512;
    constexpr double kDuration = 68.0;
    constexpr float kTempo = 134.0f;

    struct Section
    {
        double start;
        int preset;
        float cutoffScale;
        float volumeDb;
        bool keepPresetTempo;
        float sweepDepth;
    };

    // 68-second industrial techno / 1:1 Behringer Edge showcase arrangement:
    const Section sections[] =
    {
        {  0.0,  5,  0.75f,  -7.0f, false, 0.25f },  // Edge 909 Kick (filtered intro)
        {  6.0,  0,  1.00f,  -3.5f, false, 0.45f },  // Neon Pulse (punchy perc groove)
        { 14.0,  6,  1.05f,  -3.5f, false, 0.40f },  // Metallic FM Snare (1-2 FM + Pink Noise)
        { 22.0,  7,  1.00f,  -4.0f, false, 0.55f },  // Pinged Ladder HP (24dB HP self-osc)
        { 30.0,  8,  0.90f,  -3.5f, false, 0.65f },  // Acid Protocol (24dB LP squelch)
        { 38.0, 27,  1.00f,  -4.5f, false, 0.50f },  // Patch Lab (5 live patch cables)
        { 46.0, 29,  1.05f,  -5.0f, true,  0.55f },  // Audio-Rate Wavetable (1800 BPM!)
        { 54.0, 25,  0.95f,  -5.5f, false, 0.50f },  // Feedback Grid (VCA -> EXT AUDIO)
        { 61.0,  5,  0.65f,  -9.0f, false, 0.30f }   // Edge 909 Kick outro
    };

    void setParam (ReplicantEdgyAudioProcessor& processor, const juce::String& id, float value)
    {
        processor.setParameterValue (id, value);
    }
}

int main (int argc, char* argv[])
{
    const juce::File output = (argc > 1)
        ? juce::File::getCurrentWorkingDirectory().getChildFile (argv[1])
        : juce::File::getCurrentWorkingDirectory().getChildFile (
              "assets/replicantedgy_demo.wav");

    juce::ScopedJuceInitialiser_GUI gui;

    ReplicantEdgyAudioProcessor processor;
    processor.prepareToPlay (kSampleRate, kBlockSize);

    auto& sequencer = processor.getEngine().getSequencer();
    sequencer.setPlaying (true);

    processor.applyPreset (sections[0].preset);
    setParam (processor, ReplicantEdgy::ParamID::clockSource, 0.0f); // INT clock
    setParam (processor, ReplicantEdgy::ParamID::tempo, kTempo);

    const int totalBlocks = (int) std::ceil (kDuration * kSampleRate / kBlockSize);
    std::vector<float> left ((size_t) totalBlocks * kBlockSize, 0.0f);
    std::vector<float> right (left.size(), 0.0f);

    int sectionIndex = 0;
    float baseCutoff = processor.apvts.getRawParameterValue (ReplicantEdgy::ParamID::cutoff)->load();

    for (int block = 0; block < totalBlocks; ++block)
    {
        const double t = block * kBlockSize / kSampleRate;

        while (sectionIndex + 1 < (int) (sizeof (sections) / sizeof (sections[0]))
               && t >= sections[sectionIndex + 1].start)
        {
            ++sectionIndex;
            const auto& section = sections[sectionIndex];
            processor.applyPreset (section.preset);
            setParam (processor, ReplicantEdgy::ParamID::clockSource, 0.0f);

            if (! section.keepPresetTempo)
                setParam (processor, ReplicantEdgy::ParamID::tempo, kTempo);

            setParam (processor, ReplicantEdgy::ParamID::volume, section.volumeDb);
            baseCutoff = processor.apvts.getRawParameterValue (
                             ReplicantEdgy::ParamID::cutoff)->load();
        }

        const auto& section = sections[sectionIndex];

        // Expressive filter sweep so every 8-second phrase breathes dynamically.
        const float movement = 1.0f + section.sweepDepth * std::sin ((float) t * 0.72f);
        setParam (processor, ReplicantEdgy::ParamID::cutoff,
                  juce::jlimit (35.0f, 14000.0f,
                                baseCutoff * section.cutoffScale * movement));

        juce::AudioBuffer<float> buffer (2, kBlockSize);
        juce::MidiBuffer midi;
        processor.processBlock (buffer, midi);

        for (int ch = 0; ch < 2; ++ch)
        {
            auto* destination = (ch == 0 ? left.data() : right.data());
            const auto* source = buffer.getReadPointer (ch);
            std::copy (source, source + kBlockSize,
                       destination + (size_t) block * kBlockSize);
        }
    }

    // Normalise cleanly to -1.0 dBFS.
    float peak = 0.0f;
    for (float value : left)  peak = juce::jmax (peak, std::abs (value));
    for (float value : right) peak = juce::jmax (peak, std::abs (value));

    const float gain = peak > 0.0f ? 0.891f / peak : 1.0f;

    juce::AudioBuffer<float> song (2, (int) left.size());
    std::copy (left.begin(), left.end(), song.getWritePointer (0));
    std::copy (right.begin(), right.end(), song.getWritePointer (1));
    song.applyGain (gain);

    song.applyGainRamp (0, (int) (0.20 * kSampleRate), 0.0f, 1.0f);
    song.applyGainRamp (song.getNumSamples() - (int) (1.8 * kSampleRate),
                        (int) (1.8 * kSampleRate), 1.0f, 0.0f);

    juce::WavAudioFormat wav;
    output.getParentDirectory().createDirectory();
    output.deleteFile();

    std::unique_ptr<juce::FileOutputStream> stream (output.createOutputStream());
    if (stream == nullptr)
    {
        std::cerr << "Cannot write " << output.getFullPathName().toRawUTF8() << std::endl;
        return 1;
    }

    std::unique_ptr<juce::AudioFormatWriter> writer (
        wav.createWriterFor (stream.get(), kSampleRate, 2, 24, {}, 0));
    if (writer == nullptr)
    {
        std::cerr << "Cannot create the WAV writer" << std::endl;
        return 1;
    }

    stream.release();
    writer->writeFromAudioSampleBuffer (song, 0, song.getNumSamples());
    writer.reset();

    std::cout << "[SUCCESS] Wrote " << kDuration << " s to "
              << output.getFullPathName().toRawUTF8()
              << " (peak " << peak << " -> normalised)" << std::endl;
    return 0;
}
