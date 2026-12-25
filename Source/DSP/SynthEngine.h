#pragma once

#include "CommonEdgy.h"
#include "LadderFilter.h"
#include "EnvelopeEdgy.h"
#include "NoiseEdgy.h"
#include "OscillatorEdgy.h"
#include "PatchBay.h"
#include "StepSequencer.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <atomic>

namespace ReplicantEdgy
{
    //==============================================================================
    /** Plain snapshot of every panel control, produced once per block by the
        processor. Kept free of pointers and strings so the audio thread never
        touches the parameter tree. */
    struct EngineParams
    {
        float osc1FreqNorm = 0.45f;
        int   osc1Shape    = 0;      // 0 triangle, 1 square
        float osc1Env      = 0.0f;   // -1..1 (+/-5 octaves)
        float osc1Level    = 0.80f;

        float osc2FreqNorm = 0.50f;
        int   osc2Shape    = 0;      // 0 triangle, 1 square (1:1 Behringer Edge)
        float osc2Env      = 0.0f;   // -1..1 (+/-5 octaves)
        float osc2Level    = 0.65f;
        bool  hardSync     = false;  // VCO 1 -> VCO 2 hard sync
        float fmAmount     = 0.0f;   // VCO 1 -> VCO 2 FM amount

        float seqPitchMod    = 0.60f;
        int   seqPitchTarget = 2;    // 0 off, 1 osc2, 2 osc1&2

        float egDecay      = 0.30f;  // seconds

        int   noiseColour  = 0;      // 0 pink, 1 white
        float noiseLevel   = 0.0f;   // internal noise, or EXT AUDIO level when patched

        bool  vcfHighpass  = false;  // false = 24dB LP, true = 24dB pole-mixed HP
        float cutoffHz     = 700.0f;
        float resonance    = 0.25f;
        float vcfDecay     = 0.40f;
        float vcfEnv       = 0.35f;  // -1..1
        float noiseVcfMod  = 0.0f;   // internal noise -> VCF, or VCF MOD attenuator when patched

        bool  vcaFast      = true;   // true = ~1ms attack, false = ~100ms attack
        float vcaDecay     = 0.35f;
        float volumeGain   = 0.70f;

        float tempo        = 120.0f; // 10 .. 10,000 BPM
        int   clockSource  = 0;
        int   scale        = 1;
    };

    //==============================================================================
    struct EngineTelemetry
    {
        int   step = 0;
        bool  playing = false;
        float osc1 = 0.0f;
        float osc2 = 0.0f;
        float vca = 0.0f;
        float cutoff = 0.0f;
        float oscEnv = 0.0f;
        float vcfEnv = 0.0f;
        float vcaEnv = 0.0f;
        float trigger = 0.0f;
        float velocity = 0.0f;
        float pitch = 0.0f;
    };

    //==============================================================================
    /** 1:1 Behringer Edge Semi-Modular Percussion Voice Engine.

        Runs the VCO 1 -> (1-2 FM + Hard Sync) -> VCO 2 -> Transistor Mixer
        Overdrive -> 24 dB/oct ZDF Transistor Ladder Filter core at 2x internal
        oversampling with zero heap allocations and lock-free UI telemetry.
    */
    class SynthEngine
    {
    public:
        SynthEngine();

        void prepare (double sampleRate);
        void reset();

        /** Copies the current panel state. Audio thread only. */
        void setParams (const EngineParams& newParams) noexcept { params = newParams; }
        const EngineParams& getParams() const noexcept { return params; }

        void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi);

        StepSequencer& getSequencer() noexcept { return sequencer; }
        const StepSequencer& getSequencer() const noexcept { return sequencer; }

        PatchBay& getPatchBay() noexcept { return patchBay; }
        const PatchBay& getPatchBay() const noexcept { return patchBay; }

        /** UI telemetry, written once per block. */
        EngineTelemetry getTelemetry() const;

        /** Last output jack value, for the cable activity LEDs. */
        float getJackOutput (Jack jack) const noexcept;

        /** Copies the most recent `count` output samples for the UI scope,
            aligned to a rising zero-crossing for rock-solid CRT stability. */
        static constexpr int scopeSize = 512;
        static constexpr int scopeCapacity = 1024;
        void copyScope (float* destination, int count) const;

        void setHostState (bool hostIsPlaying, double hostBpm) noexcept;
        void setHostTransportAvailable (bool available) noexcept;

        void noteOn (int midiNote, float velocity) noexcept;
        void allNotesOff() noexcept;

    private:
        void processSample (float& left, float& right);

        static constexpr int oversampleFactor = 2;

        double sampleRate = 44100.0;
        double oversampledRate = 88200.0;
        EngineParams params;

        OscillatorEdgy osc1, osc2;
        NoiseEdgy noise;
        LadderFilter filter;
        DecayEnvelope oscEnv, vcfEnv, vcaEnv;
        StepSequencer sequencer;
        PatchBay patchBay;

        PatchBay::Snapshot cableSnapshot;
        PatchInputs patchInputs;
        PatchOutputs patchOutputs;

        // Smooth only front-panel cutoff knob (~1.5 ms) so fast percussive
        // VCF EG transients and audio-rate noise FM stay razor sharp.
        float smoothedPanelCutoff = 700.0f;
        float cutoffSmoothCoeff = 0.015f;

        // Output DC blocker (~7 Hz) removes any asymmetry offset from analog overdrive.
        float dcX1 = 0.0f;
        float dcY1 = 0.0f;
        float dcR = 0.999f;

        float triggerPulse = 0.0f;
        float triggerDecay = 0.995f;
        bool lastTriggerInput = false;

        float currentVelocity = 0.8f;
        int midiNote = 60;
        bool midiHeld = false;

        std::atomic<int>   telemetryStep { 0 };
        std::atomic<bool>  telemetryPlaying { false };
        std::atomic<float> telemetryOsc1 { 0.0f };
        std::atomic<float> telemetryOsc2 { 0.0f };
        std::atomic<float> telemetryVca { 0.0f };
        std::atomic<float> telemetryCutoff { 0.0f };
        std::atomic<float> telemetryOscEnv { 0.0f };
        std::atomic<float> telemetryVcfEnv { 0.0f };
        std::atomic<float> telemetryVcaEnv { 0.0f };
        std::atomic<float> telemetryTrigger { 0.0f };
        std::atomic<float> telemetryVelocity { 0.0f };
        std::atomic<float> telemetryPitch { 0.0f };
        std::atomic<float> telemetryOsc1Out { 0.0f };
        std::atomic<float> telemetryOsc2Out { 0.0f };
        std::atomic<float> telemetryVcaOut { 0.0f };
        std::atomic<float> telemetryPitchOut { 0.0f };

        float scopeBuffer[scopeCapacity] {};
        std::atomic<int> scopeWrite { 0 };
    };
}
