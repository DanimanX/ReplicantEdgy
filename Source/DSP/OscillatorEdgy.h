#pragma once

#include "CommonEdgy.h"

namespace ReplicantEdgy
{
    //==============================================================================
    /** Behringer Edge 1:1 Triangle-Core Analog VCO.

        Both VCO 1 and VCO 2 on the hardware Edge are 10-octave triangle-core
        oscillators selectable between Triangle and Square/Pulse (Saw is kept
        in the enum for backwards compatibility with unit tests).

        - Triangle uses PolyBLAMP slope-discontinuity antialiasing plus subtle
          discrete transistor tip-shaping for the Edge's punchy analog core
          with flat amplitude from sub-audio LFO (0.5 Hz) to ultrasonic.
        - Square uses PolyBLEP edge antialiasing plus subtle analog comparator
          tilt so high-register percussion bites cleanly without harsh digital
          aliasing.
        - Hard sync supports subsample-accurate phase reset using the master
          oscillator's exact fractional wrap offset.
    */
    class OscillatorEdgy
    {
    public:
        enum class Shape : int
        {
            Triangle = 0,
            Square,
            Saw
        };

        void prepare (double newSampleRate, juce::uint32 driftSeed = 0x51a7c3u) noexcept
        {
            sampleRate = juce::jmax (1000.0, newSampleRate);
            driftState = driftSeed != 0 ? driftSeed : 0x51a7c3u;
            // Subtle AC-coupling / comparator tilt pole (~18 Hz) for authentic
            // analog square pulse flatness without audible bass loss.
            tiltCoeff = (float) std::exp (-Math::twoPi * 18.0 / sampleRate);
            reset();
        }

        void reset() noexcept
        {
            phase = 0.0;
            wrapped = false;
            wrapFraction = 0.0;
            tiltState = 0.0f;
            driftSmooth = 0.0f;
            driftCounter = 0;
        }

        void setShape (Shape newShape) noexcept { shape = newShape; }
        Shape getShape() const noexcept { return shape; }

        void setAnalogDrift (float amount) noexcept
        {
            driftAmount = juce::jlimit (0.0f, 0.01f, amount);
        }

        void setFrequency (float hz) noexcept
        {
            frequency = juce::jlimit (0.05f, (float) sampleRate * 0.45f,
                                      std::isfinite (hz) ? hz : 110.0f);
            increment = (double) frequency / sampleRate;
        }

        float getFrequency() const noexcept { return (float) frequency; }

        /** Advances one sample. `fmCycles` adds phase increment modulation
            (cycles per sample), used for linear FM if desired. */
        float process (double fmCycles = 0.0) noexcept
        {
            wrapped = false;
            wrapFraction = 0.0;

            // Slow analog thermal drift (~0.06% wander) so dual-VCO unisons
            // breathe organically like real discrete circuits.
            double driftMul = 1.0;
            if (driftAmount > 0.0f)
            {
                if (++driftCounter >= 64)
                {
                    driftCounter = 0;
                    driftState ^= driftState << 13;
                    driftState ^= driftState >> 17;
                    driftState ^= driftState << 5;
                    const float target = (float) ((juce::int32) driftState) * (1.0f / 2147483648.0f);
                    driftSmooth += 0.0025f * (target - driftSmooth);
                }
                driftMul = 1.0 + (double) (driftSmooth * driftAmount);
            }

            const double inc = juce::jlimit (-0.45, 0.45, increment * driftMul + fmCycles);
            phase += inc;

            if (phase >= 1.0)
            {
                // Subsample fraction of how far past the wrap boundary we stepped.
                wrapFraction = (inc > 1.0e-9) ? juce::jlimit (0.0, 1.0, (phase - 1.0) / inc) : 0.0;
                phase -= std::floor (phase);
                wrapped = true;
            }
            else if (phase < 0.0)
            {
                wrapFraction = (inc < -1.0e-9) ? juce::jlimit (0.0, 1.0, (-phase) / (-inc)) : 0.0;
                phase -= std::floor (phase);
                wrapped = true;
            }

            return evaluateWaveform (phase, juce::jlimit (1.0e-7, 0.45, std::abs (inc)));
        }

        /** True when the last process() call wrapped the phase (hard sync master). */
        bool didWrap() const noexcept { return wrapped; }

        /** Fractional subsample position past the wrap (0..1) for subsample hard sync. */
        double getWrapFraction() const noexcept { return wrapFraction; }

        /** Subsample-accurate hard sync reset: aligns VCO 2 phase to the exact
            instant within the sample when VCO 1 wrapped, eliminating sync jitter. */
        void hardSyncTo (double masterWrapFraction) noexcept
        {
            const double frac = juce::jlimit (0.0, 1.0, masterWrapFraction);
            phase = juce::jlimit (0.0, 0.999999, frac * std::abs (increment));
            wrapped = true;
        }

        /** Direct phase reset (kept for compatibility). */
        void resetPhase (double newPhase = 0.0) noexcept
        {
            phase = newPhase - std::floor (newPhase);
            wrapped = true;
        }

    private:
        float evaluateWaveform (double t, double dt) noexcept
        {
            switch (shape)
            {
                case Shape::Saw:
                {
                    const double raw = 2.0 * t - 1.0 - polyBlep (t, dt);
                    return (float) raw;
                }

                case Shape::Square:
                {
                    // Band-limited 50% pulse (Edge comparator output from triangle core).
                    double sq = t < 0.5 ? 1.0 : -1.0;
                    sq += polyBlep (t, dt);
                    sq -= polyBlep (t + 0.5 >= 1.0 ? t - 0.5 : t + 0.5, dt);

                    // Subtle analog capacitor tilt gives the Behringer Edge's
                    // sharper, punchier square attack without losing sub weight.
                    const float s = (float) sq;
                    tiltState = Math::flushDenormal (tiltCoeff * tiltState + (1.0f - tiltCoeff) * s);
                    const float tilted = s - 0.14f * tiltState;
                    return juce::jlimit (-1.25f, 1.25f, tilted);
                }

                case Shape::Triangle:
                default:
                {
                    // Exact symmetric triangle wave: rises -1 -> +1 on [0, 0.5),
                    // falls +1 -> -1 on [0.5, 1.0).
                    double tri = (t < 0.5) ? (4.0 * t - 1.0) : (3.0 - 4.0 * t);

                    // PolyBLAMP corrects the slope discontinuities (+8 at t=0, -8 at t=0.5)
                    // so the triangle is band-limited across all 10 octaves with zero DC.
                    tri += 8.0 * dt * polyBlamp (t, dt);
                    tri -= 8.0 * dt * polyBlamp (t + 0.5 >= 1.0 ? t - 0.5 : t + 0.5, dt);

                    // Subtle analog triangle-core diode/transistor tip warmth
                    // (slightly richer 3rd harmonic like discrete Edge VCOs).
                    const float shaped = Math::fastTanh ((float) tri * 1.12f) * 1.24f;
                    return juce::jlimit (-1.15f, 1.15f, shaped);
                }
            }
        }

        static double polyBlep (double t, double dt) noexcept
        {
            if (t < dt)
            {
                const double x = t / dt;
                return x + x - x * x - 1.0;
            }

            if (t > 1.0 - dt)
            {
                const double x = (t - 1.0) / dt;
                return x * x + x + x + 1.0;
            }

            return 0.0;
        }

        /** Integrated PolyBLEP (PolyBLAMP) for band-limiting triangle corners. */
        static double polyBlamp (double t, double dt) noexcept
        {
            if (t < dt)
            {
                const double x = t / dt - 1.0;
                return -(1.0 / 3.0) * x * x * x;
            }

            if (t > 1.0 - dt)
            {
                const double x = (t - 1.0) / dt + 1.0;
                return (1.0 / 3.0) * x * x * x;
            }

            return 0.0;
        }

        double sampleRate = 44100.0;
        double phase = 0.0;
        double increment = 0.0;
        double frequency = 440.0;
        double wrapFraction = 0.0;

        float tiltCoeff = 0.997f;
        float tiltState = 0.0f;

        float driftAmount = 0.0f;
        float driftSmooth = 0.0f;
        int driftCounter = 0;
        juce::uint32 driftState = 0x51a7c3u;

        bool wrapped = false;
        Shape shape = Shape::Triangle;
    };
}
