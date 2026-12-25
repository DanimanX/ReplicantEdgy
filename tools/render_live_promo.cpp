//==============================================================================
// ReplicantEdgy v2.0 — Human-Style Live Performance 1080p Promo Renderer.
//
// Captures a REAL live performance directly from the compiled JUCE plugin DSP
// and vector UI at 30 fps (exact 1600 audio samples per video frame @ 48 kHz):
//   - Knobs actually turn smoothly in real time
//   - Switches physically flip on the beat
//   - Patch cables plug in live on the 15x10 bay
//   - Step LEDs, VCA LED, Tempo 7-segment display and Oscilloscope move in
//     100% sample-accurate sync with the audio
//   - Smooth macro camera glides & subtle studio lighting (Arturia/Moog/YouTube
//     "No Talking Hardware Jam" aesthetic — zero PowerPoint bullet slides)
//   - Warm stereo ping-pong dub delay + dark plate reverb + subtle 909 groove
//
// Usage:
//   ./build/render_live_promo [--preview] [output.mp4]
//==============================================================================

#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "PluginProcessor.h"
#include "PluginEditor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <vector>

namespace
{
    constexpr int    kWidth       = 1920;
    constexpr int    kHeight      = 1080;
    constexpr int    kFps         = 30;
    constexpr double kSampleRate  = 48000.0;
    constexpr int    kSamplesPerFrame = (int) (kSampleRate / kFps); // 1600 exact
    constexpr double kDuration    = 54.0;
    constexpr int    kTotalFrames = (int) (kDuration * kFps);       // 1620 frames
    constexpr float  kBpm         = 136.0f;

    //==========================================================================
    // Math & Easing Helpers
    //==========================================================================
    inline float clamp01 (float x) noexcept { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

    inline float smoothstep (float t) noexcept
    {
        t = clamp01 (t);
        return t * t * (3.0f - 2.0f * t);
    }

    inline float easeInOutCubic (float t) noexcept
    {
        t = clamp01 (t);
        return t < 0.5f ? 4.0f * t * t * t
                        : 1.0f - std::pow (-2.0f * t + 2.0f, 3.0f) * 0.5f;
    }

    inline float segProgress (double t, double a, double b) noexcept
    {
        if (b <= a) return t >= b ? 1.0f : 0.0f;
        return clamp01 ((float) ((t - a) / (b - a)));
    }

    inline float lerp (float a, float b, float t) noexcept { return a + (b - a) * t; }

    //==========================================================================
    // Warm Analog Stereo Ping-Pong Dub Delay + Dark Studio Reverb (YouTube Jam FX)
    //==========================================================================
    struct DubDelay
    {
        static constexpr int kMaxDelay = 48000;
        std::vector<float> bufL, bufR;
        int writePos = 0;
        int delayL = 15882; // dotted 8th @ 136 BPM
        int delayR = 10588; // 8th @ 136 BPM
        float lpL = 0.0f, lpR = 0.0f;
        float hpL = 0.0f, hpR = 0.0f;

        void prepare (double sr, float bpm)
        {
            bufL.assign (kMaxDelay, 0.0f);
            bufR.assign (kMaxDelay, 0.0f);
            const double beat = 60.0 / bpm;
            delayL = juce::jlimit (1000, kMaxDelay - 2, (int) std::round (beat * 0.75 * sr));
            delayR = juce::jlimit (1000, kMaxDelay - 2, (int) std::round (beat * 0.50 * sr));
        }

        void process (float inL, float inR, float wet, float feedback, float& outL, float& outR) noexcept
        {
            const int rL = (writePos - delayL + kMaxDelay) % kMaxDelay;
            const int rR = (writePos - delayR + kMaxDelay) % kMaxDelay;

            const float dL = bufL[(size_t) rL];
            const float dR = bufR[(size_t) rR];

            // Warm dark analog tape tone inside feedback (~2.2 kHz LP + ~180 Hz HP)
            lpL += 0.22f * (dL - lpL);
            lpR += 0.22f * (dR - lpR);
            hpL += 0.022f * (lpL - hpL);
            hpR += 0.022f * (lpR - hpR);

            const float filtL = std::tanh ((lpL - hpL) * 1.15f);
            const float filtR = std::tanh ((lpR - hpR) * 1.15f);

            // Ping-pong cross-feed
            bufL[(size_t) writePos] = inL * 0.75f + filtR * feedback;
            bufR[(size_t) writePos] = inR * 0.35f + filtL * feedback;
            writePos = (writePos + 1) % kMaxDelay;

            outL = inL + filtL * wet;
            outR = inR + filtR * wet;
        }
    };

    struct DarkPlateReverb
    {
        // Compact 4-comb + 2-allpass stereo dark studio plate
        struct Comb
        {
            std::vector<float> buf;
            int pos = 0;
            float lp = 0.0f;
            void init (int len) { buf.assign ((size_t) len, 0.0f); pos = 0; lp = 0.0f; }
            float process (float x, float fb, float damp) noexcept
            {
                const float y = buf[(size_t) pos];
                lp += (1.0f - damp) * (y - lp);
                buf[(size_t) pos] = x + lp * fb;
                if (++pos >= (int) buf.size()) pos = 0;
                return y;
            }
        };

        struct Allpass
        {
            std::vector<float> buf;
            int pos = 0;
            void init (int len) { buf.assign ((size_t) len, 0.0f); pos = 0; }
            float process (float x) noexcept
            {
                const float b = buf[(size_t) pos];
                const float y = -x + b;
                buf[(size_t) pos] = x + b * 0.52f;
                if (++pos >= (int) buf.size()) pos = 0;
                return y;
            }
        };

        std::array<Comb, 4> combL, combR;
        std::array<Allpass, 2> apL, apR;
        float hpState = 0.0f;

        void prepare()
        {
            const int lenL[4] = { 1687, 1933, 2179, 2417 };
            const int lenR[4] = { 1723, 1979, 2221, 2467 };
            for (int i = 0; i < 4; ++i)
            {
                combL[(size_t) i].init (lenL[i]);
                combR[(size_t) i].init (lenR[i]);
            }
            apL[0].init (347); apL[1].init (113);
            apR[0].init (373); apR[1].init (127);
        }

        void process (float inL, float inR, float wet, float& outL, float& outR) noexcept
        {
            const float mono = 0.5f * (inL + inR);
            // High-pass reverb send (~240 Hz) to keep sub-bass punchy & clean
            hpState += 0.032f * (mono - hpState);
            const float send = mono - hpState;

            float sL = 0.0f, sR = 0.0f;
            for (int i = 0; i < 4; ++i)
            {
                sL += combL[(size_t) i].process (send, 0.78f, 0.42f);
                sR += combR[(size_t) i].process (send, 0.78f, 0.42f);
            }
            sL *= 0.25f;
            sR *= 0.25f;

            sL = apL[1].process (apL[0].process (sL));
            sR = apR[1].process (apR[0].process (sR));

            outL = inL + sL * wet;
            outR = inR + sR * wet;
        }
    };

    //==========================================================================
    // Tasteful Analog 909 Backing Pocket (stays subtle behind Replicant Edge)
    //==========================================================================
    struct BackingDrums
    {
        juce::uint32 rng = 0x1337beefu;
        double beatSamples = 48000.0 * 60.0 / kBpm;
        double stepSamples = 48000.0 * 60.0 / kBpm * 0.25;
        double sampleCounter = 0.0;
        int lastBeat = -1;
        int lastStep = -1;

        // Kick state
        double kickAge = 10.0;
        double kickPhase = 0.0;

        // Hat state
        double hatAge = 10.0;
        float hatDecay = 65.0f;
        float hatAmp = 0.0f;
        float hatHp1 = 0.0f, hatHp2 = 0.0f;

        float nextNoise() noexcept
        {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return (float) ((juce::int32) rng) * (1.0f / 2147483648.0f);
        }

        void process (double timeSec, bool kickEnabled, bool hatsEnabled, float& l, float& r, float& duckGain) noexcept
        {
            const int beatIdx = (int) std::floor (sampleCounter / beatSamples);
            const int stepIdx = (int) std::floor (sampleCounter / stepSamples);

            if (beatIdx != lastBeat)
            {
                lastBeat = beatIdx;
                if (kickEnabled)
                {
                    kickAge = 0.0;
                    kickPhase = 0.0;
                }
            }

            if (stepIdx != lastStep)
            {
                lastStep = stepIdx;
                if (hatsEnabled)
                {
                    const int s = stepIdx % 4;
                    hatAge = 0.0;
                    if (s == 2)      { hatDecay = 18.0f; hatAmp = 0.22f; } // offbeat open hat
                    else if (s == 3) { hatDecay = 85.0f; hatAmp = 0.11f; }
                    else if (s == 1) { hatDecay = 95.0f; hatAmp = 0.08f; }
                    else             { hatDecay = 110.0f; hatAmp = 0.04f; }
                }
            }

            // Warm 909-style punchy sub kick
            float kick = 0.0f;
            if (kickAge < 0.45)
            {
                const float t = (float) kickAge;
                const float f = 45.0f + 165.0f * std::exp (-t * 40.0f);
                kickPhase += 6.28318530718 * f / kSampleRate;
                const float body = (float) std::sin (kickPhase) * std::exp (-t * 7.2f);
                const float click = nextNoise() * std::exp (-t * 170.0f) * 0.20f;
                kick = std::tanh ((body + click) * 1.65f) * 0.56f;
                kickAge += 1.0 / kSampleRate;
            }

            // Crisp metallic high-passed 909 hat
            float hat = 0.0f;
            if (hatAge < 0.25)
            {
                const float n = nextNoise();
                hatHp1 += 0.55f * (n - hatHp1);
                const float hp1 = n - hatHp1;
                hatHp2 += 0.55f * (hp1 - hatHp2);
                const float hp2 = hp1 - hatHp2;
                hat = hp2 * std::exp (-(float) hatAge * hatDecay) * hatAmp;
                hatAge += 1.0 / kSampleRate;
            }

            // Subtle sidechain ducking when kick hits
            duckGain = (kickEnabled && kickAge < 0.24)
                           ? 1.0f - 0.34f * std::exp (-(float) kickAge / 0.065f)
                           : 1.0f;

            // Slight stereo width on hat
            l = kick + hat * 0.92f;
            r = kick + hat * 1.08f;

            sampleCounter += 1.0;
            juce::ignoreUnused (timeSec);
        }
    };

    //==========================================================================
    // Camera Rig: smoothly focuses on any logical coordinate (x, y) on the
    // 1280x760 JUCE panel at any vector zoom factor!
    //==========================================================================
    struct Camera
    {
        float focusX = 640.0f; // panel logical X (0..1280)
        float focusY = 380.0f; // panel logical Y (0..760)
        float zoom   = 1.24f;  // 1.24 fits 1280x760 nicely inside 1920x1080 with studio border
        float focusHaloX = -1.0f;
        float focusHaloY = -1.0f;
        float focusHaloAlpha = 0.0f;
        juce::String captionMain;
        juce::String captionSub;
        float captionAlpha = 0.0f;
    };

    Camera evaluateCamera (double t)
    {
        Camera c;
        // Organic subtle camera breathing so it feels hand-shot, never static
        const float driftX = std::sin ((float) t * 0.52f) * 4.5f;
        const float driftY = std::cos ((float) t * 0.41f) * 3.0f;

        if (t < 5.0)
        {
            // Scene 1 (0-5s): Macro close-up on Filter Cutoff & Resonance opening live!
            const float p = easeInOutCubic (segProgress (t, 0.0, 5.0));
            c.focusX = lerp (620.0f, 680.0f, p) + driftX * 0.5f;
            c.focusY = lerp (462.0f, 452.0f, p) + driftY * 0.5f;
            c.zoom   = lerp (2.45f, 2.15f, p);
            c.focusHaloX = 592.0f; // Cutoff knob
            c.focusHaloY = 454.0f;
            c.focusHaloAlpha = 0.55f * (1.0f - segProgress (t, 4.2, 5.0));
            c.captionMain = juce::String::fromUTF8 ("REPLICANT EDGE 2.0");
            c.captionSub  = juce::String::fromUTF8 ("1:1 Behringer Edge  •  Live Filter Sweep");
            c.captionAlpha = smoothstep (segProgress (t, 0.5, 1.3))
                             * (1.0f - smoothstep (segProgress (t, 4.3, 4.95)));
        }
        else if (t < 12.5)
        {
            // Scene 2 (5-12.5s): Smooth pull-out to full hardware panel + live step knobs
            const float pull = easeInOutCubic (segProgress (t, 5.0, 6.8));
            c.focusX = lerp (680.0f, 640.0f, pull) + driftX;
            c.focusY = lerp (452.0f, 412.0f, pull) + driftY; // sits slightly higher for clean studio floor margin
            c.zoom   = lerp (2.15f, 1.18f, pull) + 0.02f * std::sin ((float) t * 0.4f);

            // Highlight step knobs as they turn live
            if (t >= 6.5 && t < 8.5)      { c.focusHaloX = 596.0f + 2 * 84.0f + 24.0f; c.focusHaloY = 644.0f; c.focusHaloAlpha = 0.65f; }
            else if (t >= 8.5 && t < 10.5){ c.focusHaloX = 596.0f + 6 * 84.0f + 24.0f; c.focusHaloY = 644.0f; c.focusHaloAlpha = 0.65f; }
            else if (t >= 10.5 && t < 12.2){ c.focusHaloX = 596.0f + 4 * 84.0f + 24.0f; c.focusHaloY = 724.0f; c.focusHaloAlpha = 0.65f; }

            c.captionMain = juce::String::fromUTF8 ("8-Step Analog Sequencer");
            c.captionSub  = juce::String::fromUTF8 ("Live pitch & velocity shaping");
            c.captionAlpha = smoothstep (segProgress (t, 6.0, 6.8))
                             * (1.0f - smoothstep (segProgress (t, 11.7, 12.4)));
        }
        else if (t < 20.5)
        {
            // Scene 3 (12.5-20.5s): Macro zoom into VCO 1 & VCO 2 — 1-2 FM + Hard Sync!
            const float move = easeInOutCubic (segProgress (t, 12.5, 14.0));
            const float pan  = easeInOutCubic (segProgress (t, 14.0, 20.5));
            c.focusX = lerp (640.0f, lerp (245.0f, 340.0f, pan), move) + driftX * 0.5f;
            c.focusY = lerp (412.0f, lerp (440.0f, 465.0f, pan), move) + driftY * 0.5f;
            c.zoom   = lerp (1.18f, lerp (2.10f, 2.35f, pan), move);

            if (t >= 14.2 && t < 20.0)
            {
                c.focusHaloX = 430.0f; // 1-2 FM AMT knob
                c.focusHaloY = 458.0f;
                c.focusHaloAlpha = 0.65f;
            }

            c.captionMain = juce::String::fromUTF8 ("VCO 1 → VCO 2 FM  +  Hard Sync");
            c.captionSub  = juce::String::fromUTF8 ("Dual 10-octave Triangle/Square VCOs  •  2x oversampled");
            c.captionAlpha = smoothstep (segProgress (t, 13.5, 14.3))
                             * (1.0f - smoothstep (segProgress (t, 19.7, 20.4)));
        }
        else if (t < 29.5)
        {
            // Scene 4 (20.5-29.5s): Macro pan across the 15x10 Patch Bay as cables plug in LIVE!
            const float move = easeInOutCubic (segProgress (t, 20.5, 22.0));
            const float pan  = easeInOutCubic (segProgress (t, 22.0, 29.5));
            c.focusX = lerp (340.0f, lerp (740.0f, 520.0f, pan), move) + driftX * 0.6f;
            c.focusY = lerp (465.0f, 152.0f, move) + driftY * 0.4f;
            c.zoom   = lerp (2.35f, 1.56f, move);

            c.captionMain = juce::String::fromUTF8 ("15x10 Semi-Modular Patch Bay");
            c.captionSub  = juce::String::fromUTF8 ("Live patching  •  Normalled EXT AUDIO & VCF MOD jacks");
            c.captionAlpha = smoothstep (segProgress (t, 21.4, 22.2))
                             * (1.0f - smoothstep (segProgress (t, 28.7, 29.4)));
        }
        else if (t < 36.0)
        {
            // Scene 5 (29.5-36s): Macro on 24dB Ladder Filter + Noise (LP -> HP self-oscillation!)
            const float move = easeInOutCubic (segProgress (t, 29.5, 30.8));
            const float pan  = easeInOutCubic (segProgress (t, 30.8, 36.0));
            c.focusX = lerp (520.0f, lerp (620.0f, 700.0f, pan), move) + driftX * 0.5f;
            c.focusY = lerp (152.0f, 456.0f, move) + driftY * 0.4f;
            c.zoom   = lerp (1.56f, 2.25f, move);

            if (t >= 31.0 && t < 35.5)
            {
                c.focusHaloX = 660.0f; // Resonance knob
                c.focusHaloY = 454.0f;
                c.focusHaloAlpha = 0.60f;
            }

            c.captionMain = juce::String::fromUTF8 ("24 dB/oct ZDF Transistor Ladder");
            c.captionSub  = juce::String::fromUTF8 ("LP & pole-mixed HP self-oscillation + noise FM");
            c.captionAlpha = smoothstep (segProgress (t, 30.5, 31.2))
                             * (1.0f - smoothstep (segProgress (t, 35.2, 35.9)));
        }
        else if (t < 42.5)
        {
            // Scene 6 (36-42.5s): Macro on Tempo Knob & Red 7-Segment LED climbing to 2,200 BPM!
            const float move = easeInOutCubic (segProgress (t, 36.0, 37.2));
            const float pan  = easeInOutCubic (segProgress (t, 37.2, 42.5));
            c.focusX = lerp (700.0f, lerp (240.0f, 430.0f, pan), move) + driftX * 0.4f;
            c.focusY = lerp (456.0f, 665.0f, move) + driftY * 0.3f;
            c.zoom   = lerp (2.25f, 2.10f, move);

            if (t >= 37.2 && t < 41.8)
            {
                c.focusHaloX = 78.0f; // Tempo knob
                c.focusHaloY = 644.0f;
                c.focusHaloAlpha = 0.65f;
            }

            c.captionMain = juce::String::fromUTF8 ("10 - 10,000 BPM Audio-Rate Sequencer");
            c.captionSub  = juce::String::fromUTF8 ("Turn the 8-step pitch row into a buzzing wavetable");
            c.captionAlpha = smoothstep (segProgress (t, 36.9, 37.6))
                             * (1.0f - smoothstep (segProgress (t, 41.7, 42.4)));
        }
        else if (t < 49.0)
        {
            // Scene 7 (42.5-49s): Full panel peak finale — crisp beat-matched cuts across 3 skins!
            const float move = easeInOutCubic (segProgress (t, 42.5, 43.3));
            c.focusX = lerp (430.0f, 640.0f, move) + driftX;
            c.focusY = lerp (665.0f, 412.0f, move) + driftY;
            c.zoom   = lerp (2.10f, 1.18f, move) + 0.025f * segProgress (t, 43.3, 49.0);

            if (t < 44.7)
            {
                c.captionMain = juce::String::fromUTF8 ("Neon Magenta");
                c.captionSub  = juce::String::fromUTF8 ("30 factory presets  •  50-300% resizable UI");
            }
            else if (t < 46.8)
            {
                c.captionMain = juce::String::fromUTF8 ("Toxic Lime");
                c.captionSub  = juce::String::fromUTF8 ("30 factory presets  •  50-300% resizable UI");
            }
            else
            {
                c.captionMain = juce::String::fromUTF8 ("Chrome Blue");
                c.captionSub  = juce::String::fromUTF8 ("30 factory presets  •  50-300% resizable UI");
            }
            c.captionAlpha = smoothstep (segProgress (t, 43.0, 43.6))
                             * (1.0f - smoothstep (segProgress (t, 48.2, 48.9)));
        }
        else
        {
            // Scene 8 (49-54s): Gentle pull-back & fade into minimalist end card
            const float p = easeInOutCubic (segProgress (t, 49.0, 51.5));
            c.focusX = 640.0f;
            c.focusY = 412.0f;
            c.zoom   = lerp (1.20f, 1.10f, p);
        }

        return c;
    }

    //==========================================================================
    // Organic Studio Framing + Minimalist Human Typography + End Card
    //==========================================================================
    void drawStudioBackground (juce::Graphics& g, juce::Colour accent, float kickPulse)
    {
        // Warm dark studio desk gradient (NOT cheesy matrix city)
        juce::ColourGradient bg (juce::Colour (0xff120f17), kWidth * 0.5f, kHeight * 0.12f,
                                 juce::Colour (0xff050408), kWidth * 0.5f, (float) kHeight, false);
        g.setGradientFill (bg);
        g.fillAll();

        // Soft diffused studio bounce light behind the hardware unit
        juce::ColourGradient glow (accent.withAlpha (0.14f + 0.08f * kickPulse),
                                   kWidth * 0.5f, kHeight * 0.48f,
                                   juce::Colours::transparentBlack,
                                   kWidth * 0.5f, kHeight * 0.98f, true);
        g.setGradientFill (glow);
        g.fillAll();
    }

    void drawVignetteAndGrain (juce::Graphics& g, int frameIdx)
    {
        // Soft cinematic studio lens vignette (keeps hardware punchy & tactile)
        juce::ColourGradient vig (juce::Colours::transparentBlack, kWidth * 0.5f, kHeight * 0.5f,
                                  juce::Colours::black.withAlpha (0.48f),
                                  kWidth * 0.5f, (float) kHeight * 1.15f, true);
        g.setGradientFill (vig);
        g.fillAll();

        // Subtle organic 35mm dust/grain (very light, human feel)
        juce::uint32 s = (juce::uint32) (frameIdx * 2654435761u + 97u);
        g.setColour (juce::Colours::white.withAlpha (0.022f));
        for (int i = 0; i < 220; ++i)
        {
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            const int x = (int) (s % (juce::uint32) kWidth);
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            const int y = (int) (s % (juce::uint32) kHeight);
            g.fillRect (x, y, 2, 2);
        }
    }

    void drawMinimalCaption (juce::Graphics& g, const Camera& cam, juce::Colour accent)
    {
        if (cam.captionAlpha <= 0.01f || cam.captionMain.isEmpty())
            return;

        const float a = cam.captionAlpha;
        const float x = 76.0f;
        const float y = (float) kHeight - 92.0f;

        // Compact frosted studio lower-third that sits cleanly below full-panel shots
        const float pillW = 620.0f;
        const float pillH = 68.0f;
        g.setColour (juce::Colour (0xff07060b).withAlpha (0.80f * a));
        g.fillRoundedRectangle (x - 18.0f, y - 8.0f, pillW, pillH, 8.0f);
        g.setColour (accent.withAlpha (0.90f * a));
        g.fillRoundedRectangle (x - 18.0f, y - 8.0f, 4.0f, pillH, 2.0f);

        g.setColour (juce::Colours::white.withAlpha (0.96f * a));
        g.setFont (juce::FontOptions ("Helvetica Neue", 27.0f, juce::Font::bold));
        g.drawText (cam.captionMain, (int) x, (int) y - 3, 590, 32, juce::Justification::centredLeft);

        g.setColour (juce::Colour (0xffcfc8de).withAlpha (0.90f * a));
        g.setFont (juce::FontOptions ("Helvetica Neue", 16.5f, juce::Font::plain));
        g.drawText (cam.captionSub, (int) x, (int) y + 30, 590, 24, juce::Justification::centredLeft);
    }

    void drawEndCard (juce::Graphics& g, double t)
    {
        const float alpha = smoothstep (segProgress (t, 49.5, 51.0));
        if (alpha <= 0.001f)
            return;

        // Darken hardware smoothly into clean minimalist end card
        g.setColour (juce::Colour (0xff06050a).withAlpha (0.94f * alpha));
        g.fillAll();

        const float fadeOut = 1.0f - smoothstep (segProgress (t, 53.0, 54.0));
        const float a = alpha * fadeOut;

        const float cx = kWidth * 0.5f;
        const float cy = kHeight * 0.44f;

        // Soft magenta ambient halo
        juce::ColourGradient halo (juce::Colour (0xffff2f8e).withAlpha (0.18f * a), cx, cy,
                                   juce::Colours::transparentBlack, cx, cy + 320.0f, true);
        g.setGradientFill (halo);
        g.fillAll();

        // Clean geometric Edge emblem
        const float ey = cy - 115.0f;
        g.setColour (juce::Colour (0xffff2f8e).withAlpha (0.90f * a));
        g.drawEllipse (cx - 34.0f, ey - 34.0f, 68.0f, 68.0f, 2.5f);
        juce::Path zig;
        zig.startNewSubPath (cx - 18.0f, ey + 7.0f);
        zig.lineTo (cx - 7.0f, ey - 10.0f);
        zig.lineTo (cx + 1.0f, ey + 8.0f);
        zig.lineTo (cx + 10.0f, ey - 10.0f);
        zig.lineTo (cx + 18.0f, ey + 6.0f);
        g.setColour (juce::Colour (0xff2fe6ff).withAlpha (0.95f * a));
        g.strokePath (zig, juce::PathStrokeType (3.0f, juce::PathStrokeType::curved,
                                                 juce::PathStrokeType::rounded));

        // Title
        g.setColour (juce::Colours::white.withAlpha (0.98f * a));
        g.setFont (juce::FontOptions ("Helvetica Neue", 86.0f, juce::Font::bold));
        g.drawText ("REPLICANT EDGE", 0, (int) (cy - 44.0f), kWidth, 94, juce::Justification::centred);

        // Version & 1:1 line
        g.setColour (juce::Colour (0xffff2f8e).withAlpha (0.95f * a));
        g.setFont (juce::FontOptions ("Menlo", 24.0f, juce::Font::bold));
        g.drawText (juce::String::fromUTF8 ("v2.0   •   1:1 BEHRINGER EDGE EMULATION"),
                    0, (int) (cy + 62.0f), kWidth, 34, juce::Justification::centred);

        g.setColour (juce::Colour (0xffb8b0c8).withAlpha (0.90f * a));
        g.setFont (juce::FontOptions ("Helvetica Neue", 22.0f, juce::Font::plain));
        g.drawText (juce::String::fromUTF8 ("VST3  •  AU  •  Standalone   |   macOS  •  Windows  •  Linux   |   Free & Open Source (MIT)"),
                    0, (int) (cy + 114.0f), kWidth, 32, juce::Justification::centred);

        g.setColour (juce::Colour (0xff2fe6ff).withAlpha (0.95f * a));
        g.setFont (juce::FontOptions ("Menlo", 26.0f, juce::Font::bold));
        g.drawText ("github.com/DanimanX/ReplicantEdgy",
                    0, (int) (cy + 182.0f), kWidth, 38, juce::Justification::centred);

        g.setColour (juce::Colours::white.withAlpha (0.45f * a));
        g.setFont (juce::FontOptions ("Menlo", 16.0f, juce::Font::plain));
        g.drawText ("DANIMANX", 0, (int) (cy + 236.0f), kWidth, 24, juce::Justification::centred);
    }
}

//==============================================================================
int main (int argc, char* argv[])
{
    bool previewOnly = false;
    juce::String outPath = "assets/replicantedgy_promo_1080p.mp4";

    for (int i = 1; i < argc; ++i)
    {
        const juce::String arg (argv[i]);
        if (arg == "--preview")
            previewOnly = true;
        else
            outPath = arg;
    }

    const juce::File root = juce::File::getCurrentWorkingDirectory();
    const juce::File mp4File = root.getChildFile (outPath);
    const juce::File posterFile = root.getChildFile ("assets/replicantedgy_poster.png");
    const juce::File mixWavFile = root.getChildFile ("assets/replicantedgy_mix.wav");
    const juce::File previewDir = root.getChildFile ("build/live_promo_preview");

    juce::ScopedJuceInitialiser_GUI gui;

    ReplicantEdgyAudioProcessor processor;
    processor.prepareToPlay (kSampleRate, kSamplesPerFrame);

    auto setParam = [&processor] (const juce::String& id, float plainVal)
    {
        processor.setParameterValue (id, plainVal);
    };

    // Start from a killer, authentic 1:1 Behringer Edge groove (Neon Pulse base)
    processor.applyPreset (0);
    setParam (ReplicantEdgy::ParamID::clockSource, 0.0f); // INT clock
    setParam (ReplicantEdgy::ParamID::tempo, kBpm);
    setParam (ReplicantEdgy::ParamID::scale, 1.0f);       // 1/16
    setParam (ReplicantEdgy::ParamID::osc1Shape, 0.0f);   // Triangle
    setParam (ReplicantEdgy::ParamID::osc2Shape, 0.0f);   // Triangle
    setParam (ReplicantEdgy::ParamID::osc1Freq, 0.32f);   // Fat sub-kick/bass register
    setParam (ReplicantEdgy::ParamID::osc2Freq, 0.42f);
    setParam (ReplicantEdgy::ParamID::osc1Env, 0.58f);
    setParam (ReplicantEdgy::ParamID::osc2Env, 0.15f);
    setParam (ReplicantEdgy::ParamID::osc1Level, 0.95f);
    setParam (ReplicantEdgy::ParamID::osc2Level, 0.55f);
    setParam (ReplicantEdgy::ParamID::egDecay, 0.11f);
    setParam (ReplicantEdgy::ParamID::cutoff, 220.0f);
    setParam (ReplicantEdgy::ParamID::resonance, 0.42f);
    setParam (ReplicantEdgy::ParamID::vcfEnv, 0.65f);
    setParam (ReplicantEdgy::ParamID::vcfDecay, 0.24f);
    setParam (ReplicantEdgy::ParamID::vcaMode, 0.0f);     // FAST 1 ms punch
    setParam (ReplicantEdgy::ParamID::vcaDecay, 0.26f);
    setParam (ReplicantEdgy::ParamID::noiseLevel, 0.08f);
    setParam (ReplicantEdgy::ParamID::noiseColour, 0.0f); // Pink
    setParam (ReplicantEdgy::ParamID::volume, -2.5f);
    setParam (ReplicantEdgy::ParamID::seqPitchMod, 0.72f);
    setParam (ReplicantEdgy::ParamID::seqPitchTarget, 2.0f);

    // Punchy hypnotic 8-step baseline
    const float basePitch[8] = { 0.0f, 0.0f, 0.25f, 0.0f, -0.15f, 0.0f, 0.30f, 0.05f };
    const float baseVel[8]   = { 1.0f, 0.42f, 0.80f, 0.35f, 0.92f, 0.45f, 0.78f, 0.50f };
    for (int i = 0; i < 8; ++i)
    {
        setParam (ReplicantEdgy::ParamID::stepPitch (i), basePitch[i]);
        setParam (ReplicantEdgy::ParamID::stepVelocity (i), baseVel[i]);
    }

    processor.getEngine().getSequencer().setPlaying (true);

    // Create the REAL live JUCE plugin editor!
    std::unique_ptr<juce::AudioProcessorEditor> baseEditor (processor.createEditor());
    auto* editor = dynamic_cast<ReplicantEdgyAudioProcessorEditor*> (baseEditor.get());
    if (editor == nullptr)
    {
        std::cerr << "[ERROR] Failed to create editor" << std::endl;
        return 1;
    }
    editor->setSize (ReplicantEdgy::Layout::panelWidth, ReplicantEdgy::Layout::panelHeight);
    editor->setVisible (true);

    // FX & Backing Groove
    DubDelay dubDelay;
    dubDelay.prepare (kSampleRate, kBpm);
    DarkPlateReverb reverb;
    reverb.prepare();
    BackingDrums drums;

    // Track state milestones so live switches & patch cables fire cleanly once
    bool didHardSyncOn = false;
    bool didCable1 = false, didCable2 = false, didCable3 = false;
    bool didHpFlip = false, didNoiseWhite = false;
    bool didReturnLp = false;
    int currentTheme = 0;

    auto setSkin = [&] (int idx)
    {
        if (idx == currentTheme) return;
        currentTheme = idx;
        if (auto* tp = processor.apvts.getParameter (ReplicantEdgy::ParamID::uiTheme))
            tp->setValueNotifyingHost (ReplicantEdgy::ThemeManager::indexToNormalized (idx));
        ReplicantEdgy::ThemeManager::getInstance().setCurrentIndex (idx);
        editor->refreshFromProcessor();
    };

    //--------------------------------------------------------------------------
    // PASS 1: Render full live performance audio + capture automation snapshot
    // Wait: we can render audio AND video in ONE SINGLE PASS so visual knob
    // positions, LED states, oscilloscope and audio are 100% IDENTICAL!
    // We store audio in memory (54s stereo float = ~20 MB), normalize cleanly,
    // write WAV, and stream frames directly into a temp raw H.264 file or mux!
    //--------------------------------------------------------------------------
    const juce::File tempVideoFile = root.getChildFile ("build/live_promo_video_only.mp4");
    tempVideoFile.getParentDirectory().createDirectory();

    FILE* ffmpegPipe = nullptr;
    if (! previewOnly)
    {
        const juce::String cmd =
            "ffmpeg -y -loglevel warning "
            "-f rawvideo -vcodec rawvideo -s 1920x1080 -pix_fmt rgb24 -r 30 -i - "
            "-c:v libx264 -pix_fmt yuv420p -preset medium -crf 17 "
            "\"" + tempVideoFile.getFullPathName() + "\"";
        ffmpegPipe = popen (cmd.toRawUTF8(), "w");
        if (ffmpegPipe == nullptr)
        {
            std::cerr << "[ERROR] Cannot spawn ffmpeg" << std::endl;
            return 1;
        }
    }
    else
    {
        previewDir.createDirectory();
    }

    const std::vector<int> previewFrames = { 65, 240, 480, 740, 960, 1185, 1360, 1550 };
    auto isPreviewFrame = [&] (int f)
    {
        return std::find (previewFrames.begin(), previewFrames.end(), f) != previewFrames.end();
    };

    std::vector<float> audioL ((size_t) kTotalFrames * kSamplesPerFrame, 0.0f);
    std::vector<float> audioR ((size_t) kTotalFrames * kSamplesPerFrame, 0.0f);
    std::vector<uint8_t> rgbBuffer ((size_t) kWidth * kHeight * 3, 0);

    juce::Image frameImage (juce::Image::RGB, kWidth, kHeight, true);

    std::cout << "[live_promo] Rendering " << kTotalFrames << " live frames ("
              << kDuration << "s @ 30fps, 1920x1080 vector JUCE)..." << std::endl;

    for (int f = 0; f < kTotalFrames; ++f)
    {
        const double t = (double) f / (double) kFps;

        // =====================================================================
        // LIVE HUMAN KNOB & PATCH CHOREOGRAPHY
        // =====================================================================
        if (t < 5.0)
        {
            // Scene 1: Smooth human filter opening & rising resonance
            const float p = easeInOutCubic (segProgress (t, 0.2, 4.8));
            setParam (ReplicantEdgy::ParamID::cutoff, lerp (220.0f, 1650.0f, p));
            setParam (ReplicantEdgy::ParamID::resonance, lerp (0.42f, 0.68f, p));
        }
        else if (t < 12.5)
        {
            // Scene 2: Live step pitch & velocity tweaking + gentle cutoff groove
            const float p1 = smoothstep (segProgress (t, 6.5, 8.3));
            const float p2 = smoothstep (segProgress (t, 8.5, 10.3));
            const float p3 = smoothstep (segProgress (t, 10.5, 12.1));
            setParam (ReplicantEdgy::ParamID::stepPitch (2), lerp (0.25f, 0.62f, p1));
            setParam (ReplicantEdgy::ParamID::stepPitch (6), lerp (0.30f, -0.42f, p2));
            setParam (ReplicantEdgy::ParamID::stepVelocity (4), lerp (0.92f, 1.0f, p3));
            setParam (ReplicantEdgy::ParamID::stepVelocity (1), lerp (0.42f, 0.12f, p3));
            setParam (ReplicantEdgy::ParamID::cutoff, 1450.0f + 420.0f * std::sin ((float) t * 1.1f));
        }
        else if (t < 20.5)
        {
            // Scene 3: VCO 1 -> VCO 2 FM + Hard Sync!
            if (t >= 13.5 && ! didHardSyncOn)
            {
                didHardSyncOn = true;
                setParam (ReplicantEdgy::ParamID::osc2Shape, 1.0f); // Square
                setParam (ReplicantEdgy::ParamID::hardSync, 1.0f);  // Hard Sync ON
            }
            const float fm = easeInOutCubic (segProgress (t, 14.0, 19.6));
            setParam (ReplicantEdgy::ParamID::fmAmount, lerp (0.0f, 0.72f, fm));
            setParam (ReplicantEdgy::ParamID::osc2Freq, lerp (0.42f, 0.64f, fm));
            setParam (ReplicantEdgy::ParamID::osc2Level, lerp (0.55f, 0.82f, fm));
            setParam (ReplicantEdgy::ParamID::cutoff, lerp (1550.0f, 2600.0f, fm));
        }
        else if (t < 29.5)
        {
            // Scene 4: Live Patch Bay Cable Plugging!
            if (t >= 21.2 && ! didCable1)
            {
                didCable1 = true;
                editor->connectJacks (ReplicantEdgy::Jack::VelocityOut, ReplicantEdgy::Jack::VcfMod);
                setParam (ReplicantEdgy::ParamID::noiseVcfMod, 0.72f);
            }
            if (t >= 23.8 && ! didCable2)
            {
                didCable2 = true;
                editor->connectJacks (ReplicantEdgy::Jack::VcfEg, ReplicantEdgy::Jack::Osc1Cv);
            }
            if (t >= 26.4 && ! didCable3)
            {
                didCable3 = true;
                editor->connectJacks (ReplicantEdgy::Jack::Vca, ReplicantEdgy::Jack::ExtAudio);
                setParam (ReplicantEdgy::ParamID::noiseLevel, 0.56f);
            }
            setParam (ReplicantEdgy::ParamID::fmAmount, lerp (0.72f, 0.38f, segProgress (t, 20.5, 24.0)));
            setParam (ReplicantEdgy::ParamID::cutoff, 1200.0f + 650.0f * std::sin ((float) t * 1.4f));
        }
        else if (t < 36.0)
        {
            // Scene 5: 24dB Ladder Self-Oscillation & LP -> HP flip!
            const float r = easeInOutCubic (segProgress (t, 29.5, 32.5));
            setParam (ReplicantEdgy::ParamID::resonance, lerp (0.68f, 0.91f, r));
            if (t >= 31.2 && ! didHpFlip)
            {
                didHpFlip = true;
                setParam (ReplicantEdgy::ParamID::vcfMode, 1.0f); // 24 dB/oct Pole-Mixed HP!
                processor.getEngine().getPatchBay().disconnect (ReplicantEdgy::Jack::ExtAudio);
                setParam (ReplicantEdgy::ParamID::noiseLevel, 0.34f);
            }
            if (t >= 33.4 && ! didNoiseWhite)
            {
                didNoiseWhite = true;
                setParam (ReplicantEdgy::ParamID::noiseColour, 1.0f); // White Noise
            }
            setParam (ReplicantEdgy::ParamID::cutoff,
                      lerp (650.0f, 1850.0f, 0.5f + 0.5f * std::sin ((float) (t - 29.5) * 1.8f)));
        }
        else if (t < 42.5)
        {
            // Scene 6: 10 - 10,000 BPM Audio-Rate Sequencer showcase!
            if (! didReturnLp)
            {
                didReturnLp = true;
                setParam (ReplicantEdgy::ParamID::vcfMode, 0.0f); // Back to crushing LP
                setParam (ReplicantEdgy::ParamID::resonance, 0.74f);
                setParam (ReplicantEdgy::ParamID::noiseLevel, 0.06f);
                setParam (ReplicantEdgy::ParamID::fmAmount, 0.20f);
                setParam (ReplicantEdgy::ParamID::vcaMode, 1.0f); // SLOW 100ms swell blends audio-rate!
                setParam (ReplicantEdgy::ParamID::vcaDecay, 0.45f);
                setParam (ReplicantEdgy::ParamID::vcfDecay, 0.14f);
            }
            const float ramp = easeInOutCubic (segProgress (t, 36.8, 41.2));
            const float drop = smoothstep (segProgress (t, 41.6, 42.45));
            // Logarithmic climb 136 -> 2200 BPM, then snap back to 136 BPM!
            const float logBpm = lerp (std::log2 (kBpm), std::log2 (2200.0f), ramp * (1.0f - drop));
            setParam (ReplicantEdgy::ParamID::tempo, std::pow (2.0f, logBpm));
            setParam (ReplicantEdgy::ParamID::cutoff, lerp (950.0f, 2400.0f, ramp));
        }
        else if (t < 49.0)
        {
            // Scene 7: Finale groove drop + Beat-Matched 3-Skin Showcase!
            setParam (ReplicantEdgy::ParamID::tempo, kBpm);
            setParam (ReplicantEdgy::ParamID::vcaMode, 0.0f); // Snappy 1ms FAST
            setParam (ReplicantEdgy::ParamID::vcaDecay, 0.28f);
            setParam (ReplicantEdgy::ParamID::fmAmount, 0.44f);
            setParam (ReplicantEdgy::ParamID::resonance, 0.76f);
            setParam (ReplicantEdgy::ParamID::cutoff, 1400.0f + 950.0f * std::sin ((float) t * 1.9f));

            if (t < 44.7)      setSkin (0); // Neon Magenta
            else if (t < 46.8) setSkin (1); // Toxic Lime
            else               setSkin (2); // Chrome Blue
        }
        else
        {
            // Scene 8: Warm analog filter closing down into dub delay tail
            setSkin (0);
            const float close = easeInOutCubic (segProgress (t, 49.0, 52.2));
            setParam (ReplicantEdgy::ParamID::cutoff, lerp (1400.0f, 95.0f, close));
            setParam (ReplicantEdgy::ParamID::resonance, lerp (0.76f, 0.25f, close));
            setParam (ReplicantEdgy::ParamID::volume, lerp (-2.5f, -48.0f, close));
        }

        // Process exact 1600 audio samples (33.333 ms) through REAL plugin DSP
        juce::AudioBuffer<float> block (2, kSamplesPerFrame);
        juce::MidiBuffer midi;
        processor.processBlock (block, midi);

        const auto* srcL = block.getReadPointer (0);
        const auto* srcR = block.getReadPointer (1);

        const bool kickOn = (t >= 3.53 && t < 36.0) || (t >= 42.5 && t < 49.0);
        const bool hatsOn = (t >= 7.06 && t < 36.0) || (t >= 42.5 && t < 49.0);
        const float delayWet = (t >= 36.0 && t < 42.5) ? 0.14f : 0.26f;
        const float delayFb  = (t >= 49.0) ? 0.52f : 0.44f;
        const float revWet   = (t >= 36.0 && t < 42.5) ? 0.10f : 0.16f;

        for (int s = 0; s < kSamplesPerFrame; ++s)
        {
            const int globalIdx = f * kSamplesPerFrame + s;
            const double sampleTime = (double) globalIdx / kSampleRate;

            float dl = 0.0f, dr = 0.0f, duck = 1.0f;
            drums.process (sampleTime, kickOn, hatsOn, dl, dr, duck);

            // Synth through warm stereo dub delay + dark plate reverb
            float synL = srcL[s] * 1.38f * duck;
            float synR = srcR[s] * 1.38f * duck;

            float dOutL = 0.0f, dOutR = 0.0f;
            dubDelay.process (synL, synR, delayWet, delayFb, dOutL, dOutR);

            float rOutL = 0.0f, rOutR = 0.0f;
            reverb.process (dOutL, dOutR, revWet, rOutL, rOutR);

            // Sum synth + subtle 909 pocket + warm analog bus glue
            const float mixL = std::tanh ((rOutL + dl) * 1.15f) / std::tanh (1.15f);
            const float mixR = std::tanh ((rOutR + dr) * 1.15f) / std::tanh (1.15f);

            audioL[(size_t) globalIdx] = mixL;
            audioR[(size_t) globalIdx] = mixR;
        }

        // Pull live DSP telemetry into the JUCE panel (scope, LEDs, cables, tempo LED)
        editor->stepLiveVisuals();

        // Only paint when encoding full video OR capturing a preview keyframe
        const bool needPaint = (! previewOnly) || isPreviewFrame (f) || (f == 240);
        if (! needPaint)
            continue;

        const Camera cam = evaluateCamera (t);
        const auto& theme = ReplicantEdgy::ThemeManager::getInstance().getCurrentTheme();
        const float beatPhase = std::fmod ((float) t, 60.0f / kBpm) / (60.0f / kBpm);
        const float kickPulse = kickOn ? std::max (0.0f, 1.0f - beatPhase * 3.8f) : 0.0f;

        {
            juce::Graphics g (frameImage);
            drawStudioBackground (g, theme.accent, kickPulse);

            // Compute vector camera transform mapping (cam.focusX, cam.focusY) -> screen center
            const float tx = (float) kWidth  * 0.5f - cam.focusX * cam.zoom;
            const float ty = (float) kHeight * 0.5f - cam.focusY * cam.zoom;

            // Soft hardware drop shadow on studio desk
            const juce::Rectangle<float> panelRect (tx, ty,
                                                    ReplicantEdgy::Layout::panelWidth * cam.zoom,
                                                    ReplicantEdgy::Layout::panelHeight * cam.zoom);
            g.setColour (juce::Colours::black.withAlpha (0.62f));
            g.fillRoundedRectangle (panelRect.translated (0.0f, 18.0f).expanded (10.0f), 12.0f);

            // Render the ACTUAL live JUCE synth panel at crisp native vector resolution!
            {
                juce::Graphics::ScopedSaveState state (g);
                g.addTransform (juce::AffineTransform::scale (cam.zoom).translated (tx, ty));
                editor->paintEntireComponent (g, false);

                // Subtle human "touch focus" ring on whichever knob is currently turning
                if (cam.focusHaloAlpha > 0.01f && cam.focusHaloX > 0.0f)
                {
                    const float pulseR = 34.0f + 4.0f * std::sin ((float) t * 7.0f);
                    g.setColour (theme.accentAlt.withAlpha (0.20f * cam.focusHaloAlpha));
                    g.drawEllipse (cam.focusHaloX - pulseR, cam.focusHaloY - pulseR,
                                   pulseR * 2.0f, pulseR * 2.0f, 3.0f);
                    g.setColour (theme.accentAlt.withAlpha (0.65f * cam.focusHaloAlpha));
                    g.drawEllipse (cam.focusHaloX - pulseR * 0.85f, cam.focusHaloY - pulseR * 0.85f,
                                   pulseR * 1.7f, pulseR * 1.7f, 1.4f);
                }
            }

            // Subtle rim light around hardware chassis
            g.setColour (theme.accent.withAlpha (0.35f));
            g.drawRoundedRectangle (panelRect, 4.0f, 1.5f);

            drawVignetteAndGrain (g, f);
            drawMinimalCaption (g, cam, theme.accent);
            drawEndCard (g, t);

            // Clean fade-in from black (0.35s)
            if (t < 0.35)
            {
                g.setColour (juce::Colours::black.withAlpha (1.0f - (float) (t / 0.35)));
                g.fillAll();
            }
        }

        if (previewOnly && isPreviewFrame (f))
        {
            const juce::File pngOut = previewDir.getChildFile (
                "frame_" + juce::String (f).paddedLeft ('0', 4) + "_t"
                + juce::String (t, 1) + ".png");
            pngOut.deleteFile();
            juce::FileOutputStream stream (pngOut);
            juce::PNGImageFormat png;
            png.writeImageToStream (frameImage, stream);
            std::cout << "[preview] saved " << pngOut.getFullPathName().toRawUTF8() << std::endl;
        }

        // Save crisp 1080p hero poster at t=8.0s (full Neon Magenta live jam!)
        if (! previewOnly && f == 240)
        {
            posterFile.deleteFile();
            juce::FileOutputStream stream (posterFile);
            juce::PNGImageFormat png;
            png.writeImageToStream (frameImage, stream);
            std::cout << "[poster] wrote " << posterFile.getFullPathName().toRawUTF8() << std::endl;
        }

        if (! previewOnly && ffmpegPipe != nullptr)
        {
            // Fast raw RGB24 extraction from JUCE BitmapData
            const juce::Image::BitmapData bmp (frameImage, juce::Image::BitmapData::readOnly);
            uint8_t* dst = rgbBuffer.data();
            for (int y = 0; y < kHeight; ++y)
            {
                const auto* line = bmp.getLinePointer (y);
                for (int x = 0; x < kWidth; ++x)
                {
                    const auto* px = reinterpret_cast<const juce::PixelRGB*> (line + x * bmp.pixelStride);
                    *dst++ = px->getRed();
                    *dst++ = px->getGreen();
                    *dst++ = px->getBlue();
                }
            }
            fwrite (rgbBuffer.data(), 1, rgbBuffer.size(), ffmpegPipe);

            if ((f + 1) % 150 == 0 || f + 1 == kTotalFrames)
                std::cout << "[live_promo] " << (f + 1) << "/" << kTotalFrames
                          << " frames (" << juce::String (100.0 * (f + 1) / kTotalFrames, 1) << "%)"
                          << std::endl;
        }
    }

    if (ffmpegPipe != nullptr)
    {
        const int ret = pclose (ffmpegPipe);
        if (ret != 0)
        {
            std::cerr << "[ERROR] ffmpeg video pass failed with " << ret << std::endl;
            return 1;
        }
    }

    // Normalise audio to -1.0 dBFS true peak and write master WAV
    float peak = 0.0f;
    for (float v : audioL) peak = juce::jmax (peak, std::abs (v));
    for (float v : audioR) peak = juce::jmax (peak, std::abs (v));
    const float norm = peak > 1.0e-5f ? 0.891f / peak : 1.0f;

    juce::AudioBuffer<float> master (2, (int) audioL.size());
    for (size_t i = 0; i < audioL.size(); ++i)
    {
        master.setSample (0, (int) i, audioL[i] * norm);
        master.setSample (1, (int) i, audioR[i] * norm);
    }

    master.applyGainRamp (0, (int) (0.12 * kSampleRate), 0.0f, 1.0f);
    master.applyGainRamp (master.getNumSamples() - (int) (1.8 * kSampleRate),
                          (int) (1.8 * kSampleRate), 1.0f, 0.0f);

    mixWavFile.deleteFile();
    {
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::FileOutputStream> stream (mixWavFile.createOutputStream());
        if (stream == nullptr)
        {
            std::cerr << "[ERROR] Cannot write " << mixWavFile.getFullPathName().toRawUTF8() << std::endl;
            return 1;
        }
        std::unique_ptr<juce::AudioFormatWriter> writer (
            wav.createWriterFor (stream.get(), kSampleRate, 2, 24, {}, 0));
        stream.release();
        writer->writeFromAudioSampleBuffer (master, 0, master.getNumSamples());
    }
    std::cout << "[audio] wrote " << mixWavFile.getFullPathName().toRawUTF8()
              << " (peak " << peak << " -> -1.0 dBFS)" << std::endl;

    if (previewOnly)
    {
        std::cout << "[SUCCESS] Preview frames + master WAV ready!" << std::endl;
        return 0;
    }

    // Mux crisp H.264 video + 256 kbps AAC audio with +faststart for X / Reddit / YouTube!
    const juce::String muxCmd =
        "ffmpeg -y -loglevel warning "
        "-i \"" + tempVideoFile.getFullPathName() + "\" "
        "-i \"" + mixWavFile.getFullPathName() + "\" "
        "-c:v copy -c:a aac -b:a 256k -movflags +faststart -shortest "
        "\"" + mp4File.getFullPathName() + "\"";

    const int muxRet = std::system (muxCmd.toRawUTF8());
    tempVideoFile.deleteFile();

    if (muxRet != 0)
    {
        std::cerr << "[ERROR] ffmpeg mux failed with " << muxRet << std::endl;
        return 1;
    }

    std::cout << "[SUCCESS] Live human-style 1080p promo ready: "
              << mp4File.getFullPathName().toRawUTF8() << std::endl;
    return 0;
}
