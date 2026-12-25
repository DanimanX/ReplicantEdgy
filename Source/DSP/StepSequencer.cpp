#include "StepSequencer.h"

namespace ReplicantEdgy
{
    void StepSequencer::prepare (double newSampleRate) noexcept
    {
        sampleRate = juce::jmax (1000.0, newSampleRate);
        reset();
    }

    void StepSequencer::reset() noexcept
    {
        for (int i = 0; i < numSteps; ++i)
        {
            pitch[i].store (0.0f, std::memory_order_relaxed);
            velocity[i].store (0.65f, std::memory_order_relaxed);
        }

        samplesIntoStep = 0.0;
        currentStep.store (0);
        playing.store (false);
        hostBpm.store (0.0, std::memory_order_relaxed);
        hostBpmValid.store (false, std::memory_order_relaxed);
        hostPlaying.store (false, std::memory_order_relaxed);
        hostAvailable.store (false, std::memory_order_relaxed);
        hostSeen.store (false, std::memory_order_relaxed);
        needsInitialTrigger = true;
        transportWasRunning = false;
        playGateHigh = false;
        lastAdvClock = false;
        pendingTrigger.store (false);
        pendingAdvance.store (false);
        samplesPerStep = sampleRate * 60.0 / juce::jmax ((double) minBpm, (double) tempoBpm.load())
                         * scaleToBeats ((ClockScale) scale.load());
    }

    void StepSequencer::setTempo (float bpm) noexcept
    {
        tempoBpm.store (juce::jlimit (minBpm, maxBpm, std::isfinite (bpm) ? bpm : 120.0f));
    }

    void StepSequencer::setHostState (bool hostIsPlaying, double hostBpmValue) noexcept
    {
        hostPlaying.store (hostIsPlaying, std::memory_order_relaxed);

        if (hostBpmValue > 1.0 && std::isfinite (hostBpmValue))
        {
            hostBpm.store (hostBpmValue, std::memory_order_relaxed);
            hostBpmValid.store (true, std::memory_order_relaxed);
            hostAvailable.store (true, std::memory_order_relaxed);
            hostSeen.store (true, std::memory_order_relaxed);
        }

        if (hostIsPlaying)
            hostAvailable.store (true, std::memory_order_relaxed);
    }

    void StepSequencer::setHostTransportAvailable (bool available) noexcept
    {
        hostAvailable.store (available, std::memory_order_relaxed);

        if (available)
            hostSeen.store (true, std::memory_order_relaxed);
        else
            hostPlaying.store (false, std::memory_order_relaxed);
    }

    bool StepSequencer::isPlaying() const noexcept
    {
        if (! followsHost())
            return playing.load (std::memory_order_relaxed);

        return hostPlaying.load (std::memory_order_relaxed)
               || (! hostSeen.load (std::memory_order_relaxed)
                   && playing.load (std::memory_order_relaxed));
    }

    void StepSequencer::setStep (int index, float pitchValue, float velocityValue) noexcept
    {
        if (! juce::isPositiveAndBelow (index, numSteps))
            return;

        pitch[index].store (juce::jlimit (-1.0f, 1.0f, pitchValue), std::memory_order_relaxed);
        velocity[index].store (juce::jlimit (0.0f, 1.0f, velocityValue), std::memory_order_relaxed);
    }

    float StepSequencer::getPitch (int index) const noexcept
    {
        return pitch[juce::jlimit (0, numSteps - 1, index)].load (std::memory_order_relaxed);
    }

    float StepSequencer::getVelocity (int index) const noexcept
    {
        return velocity[juce::jlimit (0, numSteps - 1, index)].load (std::memory_order_relaxed);
    }

    float StepSequencer::getPhase() const noexcept
    {
        if (samplesPerStep <= 0.0)
            return 0.0f;

        return (float) juce::jlimit (0.0, 1.0, samplesIntoStep / samplesPerStep);
    }

    void StepSequencer::advance() noexcept
    {
        currentStep.store ((currentStep.load() + 1) % numSteps);
        samplesIntoStep = 0.0;
    }

    StepSequencer::Event StepSequencer::process (float tempoCv, float playGate, float advClock) noexcept
    {
        Event event;

        const bool gateHigh = playGate > 0.5f;

        if (gateHigh != playGateHigh)
        {
            playGateHigh = gateHigh;
            playing.store (gateHigh);
        }

        if (pendingTrigger.exchange (false))
            event.triggered = true;

        if (pendingAdvance.exchange (false))
        {
            advance();
            event.advanced = true;
            event.triggered = true;
        }

        const bool advHigh = advClock > 0.5f;
        if (advHigh && ! lastAdvClock)
        {
            advance();
            event.advanced = true;
            event.triggered = true;
        }
        lastAdvClock = advHigh;

        const auto source = (ClockSource) clockSource.load();
        const bool followsHost = source == ClockSource::Midi;
        const bool hostRuns = hostPlaying.load (std::memory_order_relaxed);
        const bool hostEverSeen = hostSeen.load (std::memory_order_relaxed);
        const bool isPlayingNow = playing.load (std::memory_order_relaxed);

        const bool runs = followsHost ? (hostRuns || (! hostEverSeen && isPlayingNow))
                                      : isPlayingNow;
        const auto currentScale = (ClockScale) scale.load();

        if (runs && ! transportWasRunning)
        {
            samplesIntoStep = 0.0;
            needsInitialTrigger = true;
        }

        transportWasRunning = runs;

        if (! runs || source == ClockSource::External)
            return event;

        double bpm = followsHost && hostBpmValid.load (std::memory_order_relaxed)
                         ? hostBpm.load (std::memory_order_relaxed)
                         : (double) tempoBpm.load();

        // TEMPO CV jack: +/-3 octaves of clock rate modulation (Behringer Edge spec).
        bpm *= std::pow (2.0, (double) juce::jlimit (-1.5f, 1.5f, tempoCv) * 2.0);
        bpm = juce::jlimit (2.0, 20000.0, bpm);

        samplesPerStep = juce::jmax (2.0,
                                     sampleRate * 60.0 / bpm
                                     * (double) scaleToBeats (currentScale));

        if (needsInitialTrigger)
        {
            needsInitialTrigger = false;
            event.triggered = true;
        }

        if (samplesIntoStep >= samplesPerStep)
        {
            // Keep fractional phase remainder without losing sync at audio-rate BPM.
            samplesIntoStep = std::fmod (samplesIntoStep, samplesPerStep);
            currentStep.store ((currentStep.load() + 1) % numSteps);
            event.advanced = true;
            event.triggered = true;
        }

        samplesIntoStep += 1.0;

        return event;
    }
}
