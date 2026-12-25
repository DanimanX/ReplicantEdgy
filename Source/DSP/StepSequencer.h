#pragma once

#include "CommonEdgy.h"

#include <atomic>

namespace ReplicantEdgy
{
    //==============================================================================
    /** Eight-step analog-style sequencer with independent pitch and velocity per
        step, modelled 1:1 on the Behringer Edge / Moog DFAM sequencer row.

        Supports the full hardware internal tempo range of 10 .. 10,000 BPM
        (enabling audio-rate wavetable-style sequencing), host/MIDI transport
        sync, and external clock stepping via ADV/CLOCK.
    */
    class StepSequencer
    {
    public:
        static constexpr int numSteps = 8;
        static constexpr float minBpm = 10.0f;
        static constexpr float maxBpm = 10000.0f;

        struct Event
        {
            bool advanced = false;    // the step index moved
            bool triggered = false;   // fire the envelopes
        };

        void prepare (double newSampleRate) noexcept;
        void reset() noexcept;

        void setTempo (float bpm) noexcept;
        void setScale (ClockScale newScale) noexcept { scale.store ((int) newScale); }
        void setClockSource (ClockSource newSource) noexcept
        {
            clockSource.store ((int) newSource);
        }
        ClockSource getClockSource() const noexcept
        {
            return (ClockSource) clockSource.load (std::memory_order_relaxed);
        }

        void setHostState (bool hostIsPlaying, double hostBpm) noexcept;
        void setHostTransportAvailable (bool available) noexcept;

        void setPlaying (bool shouldPlay) noexcept { playing.store (shouldPlay); }
        bool isPlaying() const noexcept;
        void togglePlaying() noexcept { playing.store (! playing.load (std::memory_order_relaxed)); }

        bool followsHost() const noexcept
        {
            return clockSource.load (std::memory_order_relaxed) == (int) ClockSource::Midi;
        }

        double getHostBpm() const noexcept { return hostBpm.load (std::memory_order_relaxed); }
        bool hasHostTempo() const noexcept
        {
            return hostBpmValid.load (std::memory_order_relaxed);
        }

        float getEffectiveBpm() const noexcept
        {
            return (followsHost() && hasHostTempo()) ? (float) getHostBpm()
                                                     : tempoBpm.load (std::memory_order_relaxed);
        }

        /** Manual TRIGGER button: fire the envelopes, keep the step position. */
        void triggerNow() noexcept { pendingTrigger.store (true); }

        /** Manual ADVANCE button: move one step and fire. */
        void advanceNow() noexcept { pendingAdvance.store (true); }

        void setStep (int index, float pitch, float velocity) noexcept;
        float getPitch (int index) const noexcept;
        float getVelocity (int index) const noexcept;

        int getCurrentStep() const noexcept
        {
            return currentStep.load (std::memory_order_relaxed);
        }

        /** 0..1 progress through the current step, for the UI. */
        float getPhase() const noexcept;

        /** One sample of clock. `tempoCv` is a bipolar CV offset (patch TEMPO,
            +/-3 octaves), `playGate` a gate from PLAY/STOP and `advClock` the
            signal patched into ADV/CLOCK. */
        Event process (float tempoCv, float playGate, float advClock) noexcept;

    private:
        void advance() noexcept;

        double sampleRate = 44100.0;
        double samplesPerStep = 12000.0;
        double samplesIntoStep = 0.0;

        std::atomic<float> tempoBpm { 120.0f };
        std::atomic<double> hostBpm { 0.0 };
        std::atomic<bool> hostBpmValid { false };
        std::atomic<bool> hostPlaying { false };
        std::atomic<bool> hostAvailable { false };
        std::atomic<bool> hostSeen { false };

        std::atomic<int> scale { (int) ClockScale::Div16 };
        std::atomic<int> clockSource { (int) ClockSource::Internal };

        std::atomic<bool> playing { false };
        bool needsInitialTrigger = true;
        bool transportWasRunning = false;
        bool playGateHigh = false;
        bool lastAdvClock = false;

        std::atomic<bool> pendingTrigger { false };
        std::atomic<bool> pendingAdvance { false };

        std::atomic<int> currentStep { 0 };

        std::atomic<float> pitch[numSteps] {};
        std::atomic<float> velocity[numSteps] {};
    };
}
