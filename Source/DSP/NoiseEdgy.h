#pragma once

#include "CommonEdgy.h"

namespace ReplicantEdgy
{
    //==============================================================================
    /** Behringer Edge White / Darker Pink analog noise generator.

        Unlike the Moog DFAM (white noise only), the Behringer Edge includes a
        panel switch between bright White Noise and a darker, heavier Pink Noise
        tailored for punchy snares, claps and gritty audio-rate VCF modulation.

        Pink uses Paul Kellet's high-accuracy 6-pole -3 dB/octave shaping
        network plus a subtle 14 kHz analog roll-off so it matches the Edge's
        dark pink transistor noise floor. Zero-allocation, deterministic.
    */
    class NoiseEdgy
    {
    public:
        enum class Colour : int { Pink = 0, White = 1 };

        void prepare (double newSampleRate) noexcept
        {
            sampleRate = juce::jmax (1000.0, newSampleRate);
            // Gentle analog transistor-noise ceiling (~16 kHz) so ultrasonic
            // aliasing never turns white noise harsh in 2x oversampled mode.
            analogLpCoeff = (float) (1.0 - std::exp (-Math::twoPi * 16000.0 / sampleRate));
            reset();
        }

        void reset() noexcept
        {
            b0 = b1 = b2 = b3 = b4 = b5 = b6 = 0.0f;
            lpState = 0.0f;
            randomState = 0x9e3779b9u;
        }

        void setColour (Colour newColour) noexcept { colour = newColour; }
        Colour getColour() const noexcept { return colour; }

        float process() noexcept
        {
            const float rawWhite = nextWhite();
            lpState = Math::flushDenormal (lpState + analogLpCoeff * (rawWhite - lpState));

            if (colour == Colour::White)
                return lpState;

            // Full Paul Kellet 6-stage -3 dB/oct pink filter (accurate down to 20 Hz).
            b0 = 0.99886f * b0 + lpState * 0.0555179f;
            b1 = 0.99332f * b1 + lpState * 0.0750759f;
            b2 = 0.96900f * b2 + lpState * 0.1538520f;
            b3 = 0.86650f * b3 + lpState * 0.3104856f;
            b4 = 0.55000f * b4 + lpState * 0.5329522f;
            b5 = -0.7616f * b5 - lpState * 0.0168980f;

            const float pink = (b0 + b1 + b2 + b3 + b4 + b5 + b6 + lpState * 0.5362f) * 0.18f;
            b6 = lpState * 0.115926f;

            return juce::jlimit (-1.0f, 1.0f, pink);
        }

    private:
        float nextWhite() noexcept
        {
            randomState ^= randomState << 13;
            randomState ^= randomState >> 17;
            randomState ^= randomState << 5;
            return (float) ((juce::int32) randomState) * (1.0f / 2147483648.0f);
        }

        double sampleRate = 44100.0;
        Colour colour = Colour::Pink;
        float analogLpCoeff = 0.7f;
        float lpState = 0.0f;
        float b0 = 0.0f, b1 = 0.0f, b2 = 0.0f, b3 = 0.0f, b4 = 0.0f, b5 = 0.0f, b6 = 0.0f;
        juce::uint32 randomState = 0x9e3779b9u;
    };
}
