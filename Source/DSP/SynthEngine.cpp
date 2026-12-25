#include "SynthEngine.h"

namespace ReplicantEdgy
{
    namespace
    {
        /** True 10-octave Behringer Edge VCO range: 5 Hz (sub-audio LFO) to
            5120 Hz (high percussion), spanning exactly 2^10 = 1024x. */
        float freqFromNorm (float norm) noexcept
        {
            return Math::logMap (norm, 5.0f, 5120.0f);
        }

        /** Bipolar +/-5 octave (+/-60 semitone) VCO EG depth with fine musical
            resolution near 12 o'clock and massive analog kick/zap sweeps at the
            extremes. */
        float vcoEnvSemitones (float bipolarAmount) noexcept
        {
            const float a = Math::bipolar (bipolarAmount);
            const float mag = std::abs (a);
            const float curved = mag * (0.35f + 0.65f * mag);
            return (a >= 0.0f ? curved : -curved) * 60.0f;
        }

        float scaledDecay (float seconds, float cv) noexcept
        {
            return seconds * std::pow (2.0f, juce::jlimit (-1.5f, 1.5f, cv) * 2.0f);
        }
    }

    //==============================================================================
    SynthEngine::SynthEngine()
    {
        for (int i = 0; i < StepSequencer::numSteps; ++i)
            sequencer.setStep (i, 0.0f, 0.65f);
    }

    void SynthEngine::prepare (double newSampleRate)
    {
        sampleRate = juce::jmax (1000.0, newSampleRate);
        oversampledRate = sampleRate * (double) oversampleFactor;

        osc1.prepare (oversampledRate, 0x51a7c3u);
        osc2.prepare (oversampledRate, 0x9b4e17u);
        osc1.setAnalogDrift (0.00045f);
        osc2.setAnalogDrift (0.00065f);

        noise.prepare (oversampledRate);
        filter.prepare (oversampledRate);

        oscEnv.prepare (sampleRate);
        vcfEnv.prepare (sampleRate);
        vcaEnv.prepare (sampleRate);
        oscEnv.setAttackTime (0.0006f);
        vcfEnv.setAttackTime (0.0008f);
        vcaEnv.setFastMode (true);

        sequencer.prepare (sampleRate);

        // ~1.5 ms panel cutoff smoothing (prevents knob zipper without dulling EGs).
        cutoffSmoothCoeff = (float) (1.0 - std::exp (-1.0 / (0.0015 * sampleRate)));

        // ~7 Hz DC blocker for asymmetric analog mixer saturation.
        dcR = (float) std::exp (-Math::twoPi * 7.0 / sampleRate);

        // Trigger pulse lasts ~8 ms (doubles as TRIGGER output jack gate).
        triggerDecay = (float) std::exp (-1.0 / (0.008 * sampleRate));

        reset();
    }

    void SynthEngine::reset()
    {
        osc1.reset();
        osc2.reset();
        noise.reset();
        filter.reset();
        oscEnv.reset();
        vcfEnv.reset();
        vcaEnv.reset();
        sequencer.reset();

        patchInputs = {};
        patchOutputs = {};
        smoothedPanelCutoff = params.cutoffHz;
        dcX1 = 0.0f;
        dcY1 = 0.0f;
        triggerPulse = 0.0f;
        lastTriggerInput = false;
        midiHeld = false;
    }

    void SynthEngine::setHostState (bool hostIsPlaying, double hostBpm) noexcept
    {
        sequencer.setHostState (hostIsPlaying, hostBpm);
    }

    void SynthEngine::setHostTransportAvailable (bool available) noexcept
    {
        sequencer.setHostTransportAvailable (available);
    }

    void SynthEngine::noteOn (int note, float velocity) noexcept
    {
        midiNote = juce::jlimit (0, 127, note);
        midiHeld = true;

        const float amount = juce::jlimit (0.0f, 1.0f, velocity);
        currentVelocity = amount;

        // Hardware 1:1: VCO EG always fires at full 8 V; Velocity scales VCF & VCA EGs.
        oscEnv.trigger (1.0f);
        vcfEnv.trigger (amount);
        vcaEnv.trigger (amount);
        triggerPulse = 1.0f;
    }

    void SynthEngine::allNotesOff() noexcept
    {
        midiHeld = false;
    }

    //==============================================================================
    void SynthEngine::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
    {
        const int numSamples = buffer.getNumSamples();

        if (numSamples <= 0)
            return;

        // One lock-free copy of the patch cables + patched input bitmask per block.
        cableSnapshot = patchBay.snapshot();

        sequencer.setTempo (params.tempo);
        sequencer.setClockSource ((ClockSource) juce::jlimit (0, 2, params.clockSource));
        sequencer.setScale ((ClockScale) juce::jlimit (0, 7, params.scale));

        // 1:1 Behringer Edge: BOTH VCO 1 and VCO 2 switch between Triangle and Square.
        osc1.setShape (params.osc1Shape == 1 ? OscillatorEdgy::Shape::Square
                                             : OscillatorEdgy::Shape::Triangle);
        osc2.setShape (params.osc2Shape == 1 ? OscillatorEdgy::Shape::Square
                                             : OscillatorEdgy::Shape::Triangle);
        noise.setColour (params.noiseColour == 1 ? NoiseEdgy::Colour::White
                                                  : NoiseEdgy::Colour::Pink);
        filter.setHighpass (params.vcfHighpass);
        filter.setResonance (params.resonance);

        oscEnv.setAttackTime (0.0006f);
        vcfEnv.setAttackTime (0.0008f);
        vcaEnv.setFastMode (params.vcaFast);

        auto midiIterator = midi.begin();
        auto* left = buffer.getWritePointer (0);
        auto* right = buffer.getNumChannels() > 1 ? buffer.getWritePointer (1) : nullptr;

        for (int i = 0; i < numSamples; ++i)
        {
            while (midiIterator != midi.end() && (*midiIterator).samplePosition <= i)
            {
                const auto message = (*midiIterator).getMessage();
                ++midiIterator;

                if (message.isNoteOn())
                    noteOn (message.getNoteNumber(), message.getFloatVelocity());
                else if (message.isNoteOff() || message.isAllNotesOff() || message.isAllSoundOff())
                    allNotesOff();
            }

            float l = 0.0f, r = 0.0f;
            processSample (l, r);

            left[i] = l;

            if (right != nullptr)
                right[i] = r;
        }
    }

    //==============================================================================
    void SynthEngine::processSample (float& left, float& right)
    {
        // --- patched modulation (one-sample delay keeps feedback stable) ------
        patchInputs = PatchBay::resolve (cableSnapshot, patchOutputs);

        const bool extAudioPatched = cableSnapshot.isInputPatched (Jack::ExtAudio);
        const bool vcfModPatched   = cableSnapshot.isInputPatched (Jack::VcfMod);
        const bool vcaCvPatched    = cableSnapshot.isInputPatched (Jack::VcaCv);

        // --- sequencer --------------------------------------------------------
        const auto event = sequencer.process (patchInputs.tempo,
                                              patchInputs.playStop,
                                              patchInputs.advClock);

        const float stepVelocity = juce::jlimit (
            0.0f, 1.0f, sequencer.getVelocity (sequencer.getCurrentStep())
                            + patchInputs.velocity);

        // While a MIDI note was explicitly played and sequencer is stopped,
        // keep the MIDI velocity; otherwise follow the sequencer step row.
        if (sequencer.isPlaying() || event.triggered || cableSnapshot.isInputPatched (Jack::VelocityIn))
            currentVelocity = stepVelocity;

        const bool triggerEdge = patchInputs.trigger > 0.5f && ! lastTriggerInput;
        lastTriggerInput = patchInputs.trigger > 0.5f;

        if (event.triggered || triggerEdge)
        {
            const float amount = juce::jlimit (0.0f, 1.0f, stepVelocity);
            currentVelocity = amount;
            oscEnv.trigger (1.0f);
            vcfEnv.trigger (amount);
            vcaEnv.trigger (amount);
            triggerPulse = 1.0f;
        }

        triggerPulse = Math::flushDenormal (triggerPulse * triggerDecay);

        // --- envelope decay times, CV controlled ------------------------------
        oscEnv.setDecay (scaledDecay (params.egDecay, patchInputs.oscDecay));
        vcfEnv.setDecay (scaledDecay (params.vcfDecay, patchInputs.vcfDecay));
        vcaEnv.setDecay (scaledDecay (params.vcaDecay, patchInputs.vcaDecay));

        const float oscEgValue = oscEnv.process();
        const float vcfEgValue = vcfEnv.process();
        const float vcaEgValue = vcaEnv.process();

        // --- oscillator pitch (10 octaves, +/-5 octave EG sweep) --------------
        const float seqPitch = sequencer.getPitch (sequencer.getCurrentStep())
                               * params.seqPitchMod;
        const float seqSemis = seqPitch * 12.0f;
        const bool seqToOsc1 = params.seqPitchTarget == 2;
        const bool seqToOsc2 = params.seqPitchTarget >= 1;

        const float midiSemis = (float) (midiNote - 60);

        const float semis1 = (seqToOsc1 ? seqSemis : 0.0f)
                             + vcoEnvSemitones (params.osc1Env) * oscEgValue
                             + patchInputs.osc1Cv * 24.0f
                             + midiSemis;

        const float semis2 = (seqToOsc2 ? seqSemis : 0.0f)
                             + vcoEnvSemitones (params.osc2Env) * oscEgValue
                             + patchInputs.osc2Cv * 24.0f
                             + midiSemis;

        const float maxOscHz = (float) oversampledRate * 0.44f;
        const float osc1TargetHz = juce::jlimit (0.05f, maxOscHz,
                                                 freqFromNorm (params.osc1FreqNorm)
                                                 * Math::semitonesToRatio (semis1));
        const float osc2TargetHz = juce::jlimit (0.05f, maxOscHz,
                                                 freqFromNorm (params.osc2FreqNorm)
                                                 * Math::semitonesToRatio (semis2));

        osc1.setFrequency (osc1TargetHz);

        // --- panel cutoff smoothing (leaves EG and audio-rate VCF FM crisp) ---
        smoothedPanelCutoff += cutoffSmoothCoeff * (params.cutoffHz - smoothedPanelCutoff);

        const float fmTotal = juce::jlimit (0.0f, 1.5f, params.fmAmount + patchInputs.fmAmount);
        const float noiseLevel = juce::jlimit (0.0f, 1.2f, params.noiseLevel + patchInputs.noiseLevel);
        const float envOctaves = params.vcfEnv * vcfEgValue * 6.5f;

        // --- 2x oversampled voice core: VCO1 -> 1-2 FM + Sync -> VCO2 -> Mixer -> 24dB Ladder ---
        float s1Avg = 0.0f;
        float s2Avg = 0.0f;
        float filteredAvg = 0.0f;
        float lastCutoff = smoothedPanelCutoff;

        for (int os = 0; os < oversampleFactor; ++os)
        {
            // 1. VCO 1 (master for both 1-2 FM and Hard Sync — 1:1 Behringer Edge!)
            const float s1 = osc1.process();

            // 2. 1-2 FM (VCO 1 modulates VCO 2 frequency exponentially, audio-rate)
            if (fmTotal > 1.0e-5f)
            {
                const float fmOctaves = s1 * fmTotal * 3.6f;
                const float modHz = juce::jlimit (0.05f, maxOscHz,
                                                  osc2TargetHz * std::exp2 (fmOctaves));
                osc2.setFrequency (modHz);
            }
            else
            {
                osc2.setFrequency (osc2TargetHz);
            }

            // 3. Subsample-accurate Hard Sync (VCO 1 resets VCO 2 phase)
            if (params.hardSync && osc1.didWrap())
                osc2.hardSyncTo (osc1.getWrapFraction());

            // 4. VCO 2
            const float s2 = osc2.process();

            // 5. Noise / normalled EXT AUDIO switching jack
            const float noiseSample = noise.process();
            const float noiseOrExt = extAudioPatched ? patchInputs.extAudio : noiseSample;

            // 6. Discrete transistor mixer with authentic Edge overdrive into ladder
            const float mixerRaw = s1 * params.osc1Level * 0.92f
                                 + s2 * params.osc2Level * 0.92f
                                 + noiseOrExt * noiseLevel * (extAudioPatched ? 0.95f : 0.78f);

            const float mixer = Math::mixerOverdrive (mixerRaw * 1.28f);

            // 7. Normalled VCF MOD switching jack (internal noise unless patched)
            const float vcfModSignal = vcfModPatched ? patchInputs.vcfMod : noiseSample;
            const float modOctaves = vcfModSignal * params.noiseVcfMod
                                     * (vcfModPatched ? 5.0f : 3.2f);

            const float instCutoff = juce::jlimit (
                20.0f, maxOscHz,
                smoothedPanelCutoff * std::exp2 (juce::jlimit (-10.0f, 10.0f,
                                                               envOctaves + modOctaves)));
            lastCutoff = instCutoff;

            filter.setCutoff (instCutoff);
            const float filtered = filter.process (mixer);

            s1Avg += s1;
            s2Avg += s2;
            filteredAvg += filtered;
        }

        const float invOs = 1.0f / (float) oversampleFactor;
        const float s1 = s1Avg * invOs;
        const float s2 = s2Avg * invOs;
        const float filtered = filteredAvg * invOs;

        // --- VCA (velocity already scales VCA EG peak; VCA CV opens/modulates directly) ---
        float vcaGain = vcaEgValue;
        if (vcaCvPatched)
            vcaGain = vcaEgValue * (1.0f + patchInputs.vcaCv * 0.5f)
                      + juce::jmax (0.0f, patchInputs.vcaCv) * 0.35f;

        vcaGain = juce::jlimit (0.0f, 2.2f, vcaGain);

        const float vca = filtered * vcaGain;

        // DC blocker + warm analog output limiting.
        const float dcBlocked = vca - dcX1 + dcR * dcY1;
        dcX1 = vca;
        dcY1 = Math::flushDenormal (dcBlocked);

        const float output = Math::softClip (dcBlocked * params.volumeGain * 1.15f);

        left = output;
        right = output;

        // --- oscilloscope ring buffer -----------------------------------------
        const int writePos = scopeWrite.load (std::memory_order_relaxed);
        scopeBuffer[writePos] = output;
        scopeWrite.store ((writePos + 1) % scopeCapacity, std::memory_order_relaxed);

        // --- outputs available at the jacks -----------------------------------
        patchOutputs.osc1     = s1;
        patchOutputs.osc2     = s2;
        patchOutputs.oscEg    = oscEgValue;
        patchOutputs.trigger  = triggerPulse;
        patchOutputs.velocity = currentVelocity;
        patchOutputs.pitch    = seqPitch;
        patchOutputs.vcfEg    = vcfEgValue;
        patchOutputs.vca      = output;
        patchOutputs.vcaEg    = vcaEgValue;

        // --- telemetry (relaxed atomics, UI only) -----------------------------
        telemetryStep.store (sequencer.getCurrentStep(), std::memory_order_relaxed);
        telemetryPlaying.store (sequencer.isPlaying(), std::memory_order_relaxed);
        telemetryOsc1.store (s1, std::memory_order_relaxed);
        telemetryOsc2.store (s2, std::memory_order_relaxed);
        telemetryVca.store (vca, std::memory_order_relaxed);
        telemetryCutoff.store (lastCutoff, std::memory_order_relaxed);
        telemetryOscEnv.store (oscEgValue, std::memory_order_relaxed);
        telemetryVcfEnv.store (vcfEgValue, std::memory_order_relaxed);
        telemetryVcaEnv.store (vcaEgValue, std::memory_order_relaxed);
        telemetryTrigger.store (triggerPulse, std::memory_order_relaxed);
        telemetryVelocity.store (currentVelocity, std::memory_order_relaxed);
        telemetryPitch.store (seqPitch, std::memory_order_relaxed);
        telemetryOsc1Out.store (s1, std::memory_order_relaxed);
        telemetryOsc2Out.store (s2, std::memory_order_relaxed);
        telemetryVcaOut.store (output, std::memory_order_relaxed);
        telemetryPitchOut.store (seqPitch, std::memory_order_relaxed);
    }

    //==============================================================================
    EngineTelemetry SynthEngine::getTelemetry() const
    {
        EngineTelemetry t;
        t.step     = telemetryStep.load (std::memory_order_relaxed);
        t.playing  = telemetryPlaying.load (std::memory_order_relaxed);
        t.osc1     = telemetryOsc1.load (std::memory_order_relaxed);
        t.osc2     = telemetryOsc2.load (std::memory_order_relaxed);
        t.vca      = telemetryVca.load (std::memory_order_relaxed);
        t.cutoff   = telemetryCutoff.load (std::memory_order_relaxed);
        t.oscEnv   = telemetryOscEnv.load (std::memory_order_relaxed);
        t.vcfEnv   = telemetryVcfEnv.load (std::memory_order_relaxed);
        t.vcaEnv   = telemetryVcaEnv.load (std::memory_order_relaxed);
        t.trigger  = telemetryTrigger.load (std::memory_order_relaxed);
        t.velocity = telemetryVelocity.load (std::memory_order_relaxed);
        t.pitch    = telemetryPitch.load (std::memory_order_relaxed);
        return t;
    }

    void SynthEngine::copyScope (float* destination, int count) const
    {
        if (destination == nullptr || count <= 0)
            return;

        const int clamped = juce::jmin (count, scopeSize);
        const int write = scopeWrite.load (std::memory_order_relaxed);

        // Search backwards in the older half of the ring buffer for a rising
        // zero-crossing so the scope waveform locks steadily like a hardware CRT.
        int startOffset = scopeCapacity - clamped;
        for (int back = clamped + 1; back < scopeCapacity - 2; ++back)
        {
            const int idxPrev = (write - back - 1 + scopeCapacity) % scopeCapacity;
            const int idxCurr = (write - back + scopeCapacity) % scopeCapacity;
            if (scopeBuffer[idxPrev] <= 0.0f && scopeBuffer[idxCurr] > 0.0f)
            {
                startOffset = scopeCapacity - back;
                break;
            }
        }

        int read = (write + startOffset) % scopeCapacity;

        for (int i = 0; i < clamped; ++i)
        {
            destination[i] = scopeBuffer[read];
            read = (read + 1) % scopeCapacity;
        }
    }

    float SynthEngine::getJackOutput (Jack jack) const noexcept
    {
        switch (jack)
        {
            case Jack::Osc1:        return telemetryOsc1Out.load (std::memory_order_relaxed);
            case Jack::Osc2:        return telemetryOsc2Out.load (std::memory_order_relaxed);
            case Jack::Vca:         return telemetryVcaOut.load (std::memory_order_relaxed);
            case Jack::OscEg:       return telemetryOscEnv.load (std::memory_order_relaxed);
            case Jack::VcfEg:       return telemetryVcfEnv.load (std::memory_order_relaxed);
            case Jack::VcaEg:       return telemetryVcaEnv.load (std::memory_order_relaxed);
            case Jack::TriggerOut:  return telemetryTrigger.load (std::memory_order_relaxed);
            case Jack::VelocityOut: return telemetryVelocity.load (std::memory_order_relaxed);
            case Jack::Pitch:       return telemetryPitchOut.load (std::memory_order_relaxed);
            default:                return 0.0f;
        }
    }
}
