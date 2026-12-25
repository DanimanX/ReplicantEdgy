#pragma once

#include "CommonEdgy.h"

namespace ReplicantEdgy
{
    //==============================================================================
    /** Behringer Edge 1:1 Analog Percussion Envelope (Attack -> Exponential Decay).

        Matches the three hardware EGs (VCO EG, VCF EG, VCA EG):
        - VCO EG & VCF EG: ultra-fast analog rise (~0.6 - 0.8 ms) into an
          exponential capacitor decay (10 ms .. 10 s).
        - VCA EG: hardware FAST / SLOW mode switch changes the attack time
          just like the real Behringer Edge / Moog DFAM:
            * FAST = ~1 ms snappy attack (classic percussive transient punch)
            * SLOW = ~100 ms soft rising swell (eliminates clicks for pads/drones)
        - Re-triggering charges smoothly from the current capacitor voltage
          rather than slamming back to 0 V, avoiding digital clicks.
    */
    class DecayEnvelope
    {
    public:
        enum class Stage : int { Idle = 0, Attack, Decay };

        void prepare (double newSampleRate) noexcept
        {
            sampleRate = juce::jmax (1000.0, newSampleRate);
            reset();
        }

        void reset() noexcept
        {
            level = 0.0f;
            targetPeak = 1.0f;
            stage = Stage::Idle;
        }

        void setDecay (float seconds) noexcept
        {
            decay = juce::jlimit (0.005f, 10.0f, std::isfinite (seconds) ? seconds : 0.3f);
        }

        float getDecay() const noexcept { return decay; }

        /** Custom attack time in seconds (e.g. 0.0006 s for VCO EG, 0.0008 s for VCF EG). */
        void setAttackTime (float seconds) noexcept
        {
            customAttack = juce::jlimit (0.0002f, 0.5f, std::isfinite (seconds) ? seconds : 0.001f);
            useVcaModeAttack = false;
        }

        /** Hardware VCA FAST / SLOW switch:
            FAST (~1 ms attack) vs SLOW (~100 ms attack). */
        void setFastMode (bool shouldBeFast) noexcept
        {
            fast = shouldBeFast;
            useVcaModeAttack = true;
        }

        bool isFastMode() const noexcept { return fast; }

        /** Fires the envelope. `amount` is the velocity scaling (0..1.5).
            At 0 velocity the envelope stays silent (authentic rest/ghost). */
        void trigger (float amount = 1.0f) noexcept
        {
            targetPeak = juce::jlimit (0.0f, 1.5f, std::isfinite (amount) ? amount : 0.0f);

            if (targetPeak <= 1.0e-4f)
            {
                // Zero velocity produces no new charge; any existing tail decays naturally.
                if (stage == Stage::Attack)
                    stage = Stage::Decay;
                return;
            }

            stage = Stage::Attack;
        }

        float process() noexcept
        {
            if (stage == Stage::Idle)
                return 0.0f;

            if (stage == Stage::Attack)
            {
                const float attackSeconds = useVcaModeAttack ? (fast ? 0.001f : 0.100f)
                                                             : customAttack;
                // Analog RC capacitor charge toward 1.15 * targetPeak so it reaches
                // targetPeak cleanly in ~attackSeconds with a natural analog curve.
                const float overshoot = targetPeak * 1.15f;
                const float alpha = 1.0f - std::exp (-2.0f / juce::jmax (1.0f, attackSeconds * (float) sampleRate));
                level += alpha * (overshoot - level);

                if (level >= targetPeak)
                {
                    level = targetPeak;
                    stage = Stage::Decay;
                }

                return level;
            }

            // Exponential capacitor discharge to -60 dB in `decay` seconds.
            const float coeff = std::exp (-6.907755f / juce::jmax (1.0f, decay * (float) sampleRate));
            level = Math::flushDenormal (level * coeff);

            if (level < 1.0e-4f)
            {
                level = 0.0f;
                stage = Stage::Idle;
            }

            return level;
        }

        float getValue() const noexcept { return level; }
        bool isActive() const noexcept { return stage != Stage::Idle; }
        Stage getStage() const noexcept { return stage; }

    private:
        double sampleRate = 44100.0;
        float decay = 0.4f;
        float customAttack = 0.0008f;
        float level = 0.0f;
        float targetPeak = 1.0f;
        Stage stage = Stage::Idle;
        bool fast = true;
        bool useVcaModeAttack = true;
    };
}
