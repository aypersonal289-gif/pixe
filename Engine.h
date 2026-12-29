#pragma once
#include <juce_audio_basics/juce_audio_basics.h>
#include <array>
#include <vector>

enum Fx { Throw, Reverse, Stutter, Tape, Demon, Doubler, NumFx };
enum Shape { Flat, FadeIn, FadeOut, NumShapes };
struct Region { double start = 0, end = 1; int fx = 0, shape = 0; };   // en pulsos (negras)
constexpr int maxRegions = 128;
struct RegionList { std::array<Region, maxRegions> r; int n = 0; };
struct Settings { float mix[NumFx] {}; bool on[NumFx] {}; double stutterBeats = 0.5, throwBeats = 0.75; float feedback = 0.45f; };

// Todo se reserva en prepare(); process() no asigna memoria.
class Engine
{
public:
    void prepare (double sampleRate)
    {
        sr = sampleRate;
        size = (int) (sr * 30.0);
        for (auto* b : { &hist, &echo }) { b->setSize (2, size); b->clear(); }
        for (auto& g : gain) g.reset (sr, 0.006);
        w = 0; phase = 0; lfo = 0; lp[0] = lp[1] = 0;
    }

    void process (float& l, float& r, double beat, double bpm, const RegionList& list, const Settings& s)
    {
        const double spb = sr * 60.0 / juce::jlimit (20.0, 400.0, bpm);
        float in[2] { l, r }, out[2] { l, r };
        for (int c = 0; c < 2; ++c) hist.setSample (c, w, in[c]);

        const Region* active[NumFx] {};
        for (int i = 0; i < list.n; ++i)
            if (beat >= list.r[(size_t) i].start && beat < list.r[(size_t) i].end)
                active[list.r[(size_t) i].fx] = &list.r[(size_t) i];

        float amt[NumFx];
        for (int f = 0; f < NumFx; ++f)
        {
            float target = 0;
            if (auto* a = active[f]; a != nullptr && s.on[f])
            {
                const float x = (float) ((beat - a->start) / juce::jmax (0.001, a->end - a->start));
                target = s.mix[f] * (a->shape == FadeIn ? x : a->shape == FadeOut ? 1.0f - x : 1.0f);
                last[f] = *a;
            }
            gain[f].setTargetValue (target);
            amt[f] = gain[f].getNextValue();
        }

        auto since = [&] (int f) { return juce::jmax (0.0, (beat - last[f].start) * spb); };
        auto blend = [&] (int f, int c, double delay) { out[c] += amt[f] * (read (hist, c, delay) - out[c]); };

        for (int c = 0; c < 2; ++c)
        {
            // Reverse: reproduce hacia atrás el audio que precede a la región
            if (amt[Reverse] > 0) blend (Reverse, c, 2.0 * since (Reverse));
            if (amt[Stutter] > 0)
            {
                const double t = since (Stutter), len = juce::jmax (32.0, s.stutterBeats * spb), pos = std::fmod (t, len);
                const float edge = (float) juce::jmin (1.0, pos / 96.0, (len - pos) / 96.0);
                const float wet = t < len ? out[c] : read (hist, c, t - pos) * edge;
                out[c] += amt[Stutter] * (wet - out[c]);
            }
            if (amt[Tape] > 0)
            {
                const double t = since (Tape), len = (last[Tape].end - last[Tape].start) * spb;
                const double d = t * t / (2.0 * juce::jmax (1.0, len));
                out[c] += amt[Tape] * (std::tanh (1.5f * read (hist, c, d)) / 1.2f - out[c]);
            }
        }

        // Demon: octava abajo con dos granos cruzados + saturación
        const double grain = sr * 0.06;
        phase += 0.5 / grain;
        if (phase >= 1.0) phase -= 1.0;
        if (amt[Demon] > 0)
            for (int c = 0; c < 2; ++c)
            {
                const double p2 = std::fmod (phase + 0.5, 1.0);
                const float a = (float) std::sin (juce::MathConstants<double>::pi * phase);
                const float b = (float) std::sin (juce::MathConstants<double>::pi * p2);
                const float v = read (hist, c, phase * grain) * a * a + read (hist, c, p2 * grain) * b * b;
                out[c] += amt[Demon] * (std::tanh (2.5f * v) * 0.7f - out[c]);
            }

        lfo += 0.6 / sr;
        if (lfo >= 1.0) lfo -= 1.0;
        if (amt[Doubler] > 0)
            for (int c = 0; c < 2; ++c)
            {
                const double ms = (c == 0 ? 17.0 : 29.0) + 3.0 * std::sin (juce::MathConstants<double>::twoPi * (lfo + 0.25 * c));
                out[c] = (out[c] + amt[Doubler] * read (hist, c, ms * 0.001 * sr)) / (1.0f + 0.4f * amt[Doubler]);
            }

        // Throw: solo entra señal dentro de la región; la cola sigue después
        for (int c = 0; c < 2; ++c)
        {
            const float wet = read (echo, c, s.throwBeats * spb);
            lp[c] += 0.35f * (wet - lp[c]);
            echo.setSample (c, w, out[c] * amt[Throw] + lp[c] * s.feedback);
            out[c] += wet;
        }

        l = juce::jlimit (-1.0f, 1.0f, out[0]);
        r = juce::jlimit (-1.0f, 1.0f, out[1]);
        w = (w + 1) % size;
    }

private:
    float read (const juce::AudioBuffer<float>& b, int c, double delay) const
    {
        delay = juce::jlimit (0.0, (double) size - 2, delay);
        double p = w - delay;
        if (p < 0) p += size;
        const int i = (int) p;
        const float f = (float) (p - i);
        return b.getSample (c, i % size) * (1 - f) + b.getSample (c, (i + 1) % size) * f;
    }
    double sr = 48000, phase = 0, lfo = 0;
    int size = 1, w = 0;
    float lp[2] {};
    juce::AudioBuffer<float> hist, echo;
    juce::SmoothedValue<float> gain[NumFx];
    Region last[NumFx];
};
