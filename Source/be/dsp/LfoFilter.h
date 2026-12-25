#pragma once
#include <JuceHeader.h>
#include <cstdint>
#include "LFO.h"
#include "ModMatrix.h"

namespace rdh::synth
{
// The low-pass of the LFO path: a state-variable filter integrated with the
// trapezoidal rule. For fixed values it has the transfer function of
// juce::IIRCoefficients::makeLowPass (f, Q); with values that change at every
// update its state never grows without input (the state transition has a
// largest singular value of 1 for every g > 0 and k > 0), so the output stays
// bounded however fast or far the LFO moves the filter.
struct LfoSvf
{
    struct Coeffs
    {
        double g = 0.0, k = 1.0;            // tan (pi f / sr), 1 / Q
        float  a1 = 1.0f, a2 = 0.0f, a3 = 0.0f;
    };

    static Coeffs fromGK (double g, double k) noexcept
    {
        Coeffs c;
        c.g = g;
        c.k = k;
        const double a1 = 1.0 / (1.0 + g * (g + k));
        c.a1 = (float) a1;
        c.a2 = (float) (g * a1);
        c.a3 = (float) (g * g * a1);
        return c;
    }

    static Coeffs fromFQ (double f, double q, double sr) noexcept
    {
        return fromGK (std::tan (juce::MathConstants<double>::pi * f / sr), 1.0 / q);
    }

    // The biquad (b0, b1, b2, a1, a2 with a0 = 1) of the same values, as makeLowPass makes it.
    static void biquad (const Coeffs& c, double out[5]) noexcept
    {
        const double a1 = 1.0 / (1.0 + c.g * (c.g + c.k));
        const double a2 = c.g * a1;
        const double a3 = c.g * a2;
        out[0] = a3;
        out[1] = 2.0 * a3;
        out[2] = a3;
        out[3] = 2.0 * (a3 - a1);
        out[4] = 1.0 - 2.0 * c.k * a2;
    }

    float process (const Coeffs& c, float x) noexcept
    {
        const float v3 = x - ic2;
        const float v1 = c.a1 * ic1 + c.a2 * v3;
        const float v2 = ic2 + c.a2 * ic1 + c.a3 * v3;
        ic1 = 2.0f * v1 - ic1;
        ic2 = 2.0f * v2 - ic2;
        return v2;
    }

    // The cutoff falls after the last sample, which was drawn with `from` (g). The
    // state is the last outputs of the two integrators (the second's is y, the
    // filter's own) plus g times what went into them. With the cutoff near half
    // the sample rate g is far above 1, and for a sound's highest frequencies
    // that part is many times the outputs: not heard there, but a filter with a
    // lower cutoff would ring with all of it. It becomes what the lower g `to`
    // gives for the same outputs and inputs. The outputs are the mean of the
    // state before and after the last sample, so the new state lies between that
    // mean and the present one: never longer than the longer of the two, and
    // without input the state still never grows beyond where it began.
    void fall (double from, double to, float y) noexcept
    {
        const double v1 = (ic2 - y) / from, w = to / from;
        ic1 = (float) (v1 + w * (ic1 - v1));
        ic2 = (float) (y + w * (ic2 - y));
    }

    // The state that continues a direct form I with the biquad of the same
    // values and the history x1, x2 (inputs), y1, y2 (outputs), through the
    // transposed direct form II state (in double: the inverse is poorly
    // conditioned at low cutoffs).
    void setFromHistory (const Coeffs& c, float x1, float x2, float y1, float y2) noexcept
    {
        double b[5];
        biquad (c, b);
        const double s1 = b[1] * x1 + b[2] * x2 - b[3] * y1 - b[4] * y2;
        const double s2 = b[2] * x1 - b[4] * y1;
        const double a1 = 1.0 / (1.0 + c.g * (c.g + c.k));
        const double a2 = c.g * a1;
        const double a3 = c.g * a2;
        const double P = a2 * (2.0 * a1 + 1.0 - 2.0 * a3 + b[3]);
        const double R = -2.0 * a2 * a2 + (1.0 - a3) * (1.0 - 2.0 * a3 + b[3]);
        const double det = a2 * R - (1.0 - a3) * P;
        ic1 = (float) ((R * s1 - (1.0 - a3) * s2) / det);
        ic2 = (float) ((-P * s1 + a2 * s2) / det);
    }

    // The next two outputs without input (process (c, 0) twice, in double).
    void ringing (const Coeffs& c, double& y0, double& y1) const noexcept
    {
        const double a1 = 1.0 / (1.0 + c.g * (c.g + c.k));
        const double a2 = c.g * a1;
        const double a3 = c.g * a2;
        double i1 = ic1, i2 = ic2;
        for (double* y : { &y0, &y1 })
        {
            const double v1 = a1 * i1 - a2 * i2;
            const double v2 = i2 + a2 * i1 - a3 * i2;
            i1 = 2.0 * v1 - i1;
            i2 = 2.0 * v2 - i2;
            *y = v2;
        }
    }

    float ic1 = 0.0f, ic2 = 0.0f;
};

// An LFO on the filter (a live Mod Matrix slot with source LFO 1 / LFO 2 on
// Cutoff or Reso, the LFO's depth not 0): what a voice needs to evaluate the
// filter part of the matrix at any sample of the block. The processor fills it
// once per block, before the LFOs advance, and keeps the previous block's.
//
// The terms are the block's live Cutoff / Reso slots with an instance source,
// in slot order: an LFO slot is evaluated at the sample asked for (its phase at
// the block start plus the increment per sample), any other slot uses the
// source value the processor read for the block. Each adds (source after the
// curve) x amount, summed in slot order and then a voice's own note slots (as
// ModMatrix::evaluate / noteOffsets do, in the same expression), clamped and
// scaled as ModMatrix::finalize, so at the block's first sample the result is
// the processor's block value.
struct LfoFilterContext
{
    // Phase and increment are set for both LFOs; the other fields only for an
    // LFO a term uses (the defaults otherwise, so they compare equal).
    struct Lfo
    {
        double phase = 0.0, inc = 0.0, offset = 0.0;   // phase at the block start, per sample, offset (0..1)
        int    wave = 0;
        float  depth = 0.0f, hold = 0.0f;
    };
    struct Term
    {
        int   lfo = -1;          // 0 / 1: an LFO slot; -1: `value` is the source after the curve
        int   dest = ModMatrix::DstCutoff;
        int   curve = 0;
        float amount = 0.0f;
        float value = 0.0f;
    };
    // A voice's note slot on the filter: Note Pressure / Note Slide after the curve, and the amount.
    struct NoteTerm
    {
        int   dest = ModMatrix::DstCutoff;
        float value = 0.0f, amount = 0.0f;
    };

    bool         active = false;     // the filter follows an LFO in this block
    bool         notePath = false;   // per-note evaluation: the voice adds its note terms
    std::int64_t start = 0;          // running position of the block's first sample
    std::int64_t grid = 0;           // the first multiple of 16 at or after it
    float        cutoff = 8000.0f, resonance = 1.0f, cutoffMax = 20000.0f;   // before the matrix
    Lfo          lfo[2];
    Term         terms[ModMatrix::NUM_SLOTS];
    int          numTerms = 0;

    float lfoValue (int i, std::int64_t pos) const noexcept
    {
        const auto& l = lfo[i];
        const double p = LFO::wrap01 ((l.phase + l.offset) + l.inc * (double) (pos - start));
        return LFO::waveValue (l.wave, p, l.hold) * l.depth;
    }

    // Cutoff (Hz) and resonance at running position `pos`.
    void filterAt (std::int64_t pos, const NoteTerm* notes, int numNotes, float& cutoffHz, float& reso) const noexcept
    {
        with (matrixAt (pos, notes, numNotes), cutoff, resonance, cutoffHz, reso);
    }

    // Whether an LFO moves the cutoff (and not only the resonance).
    bool movesCutoff() const noexcept
    {
        for (int k = 0; k < numTerms; ++k)
            if (terms[k].lfo >= 0 && terms[k].dest == ModMatrix::DstCutoff && ! juce::exactlyEqual (lfo[terms[k].lfo].depth, 0.0f))
                return true;
        return false;
    }

    // The matrix's part of them: a factor on the cutoff, and what the resonance gets.
    struct Matrix { float cutoffFactor, resoAdd; };

    // The two with this part, for these values of the knobs.
    void with (Matrix m, float cutoffKnob, float resoKnob, float& cutoffHz, float& reso) const noexcept
    {
        cutoffHz = juce::jlimit (20.0f, cutoffMax, cutoffKnob * m.cutoffFactor);
        reso     = juce::jlimit (0.1f, 10.0f, resoKnob + m.resoAdd);
    }

    Matrix matrixAt (std::int64_t pos, const NoteTerm* notes, int numNotes) const noexcept
    {
        float aggC = 0.0f, aggR = 0.0f;
        for (int k = 0; k < numTerms; ++k)
        {
            const auto& t = terms[k];
            const float v = t.lfo >= 0 ? ModMatrix::applyCurve (lfoValue (t.lfo, pos), t.curve) : t.value;
            (t.dest == ModMatrix::DstCutoff ? aggC : aggR) += v * t.amount;
        }
        for (int k = 0; k < numNotes; ++k)
        {
            const float v = notes[k].value;
            (notes[k].dest == ModMatrix::DstCutoff ? aggC : aggR) += v * notes[k].amount;
        }
        const float cutOct  = juce::jlimit (-1.0f, 1.0f, aggC) * 4.0f;
        const float resoAdd = juce::jlimit (-1.0f, 1.0f, aggR) * 5.0f;
        return { std::exp2f (cutOct), resoAdd };
    }

    // The fields that decide the values apart from the LFOs' phases and rates
    // (and the block's position).
    bool sameValuesAs (const LfoFilterContext& o) const noexcept
    {
        if (active != o.active || notePath != o.notePath || numTerms != o.numTerms
            || ! juce::exactlyEqual (cutoff, o.cutoff) || ! juce::exactlyEqual (resonance, o.resonance)
            || ! juce::exactlyEqual (cutoffMax, o.cutoffMax))
            return false;
        for (int i = 0; i < 2; ++i)
            if (lfo[i].wave != o.lfo[i].wave || ! juce::exactlyEqual (lfo[i].offset, o.lfo[i].offset)
                || ! juce::exactlyEqual (lfo[i].depth, o.lfo[i].depth) || ! juce::exactlyEqual (lfo[i].hold, o.lfo[i].hold))
                return false;
        for (int k = 0; k < numTerms; ++k)
        {
            const auto& a = terms[k];
            const auto& b = o.terms[k];
            if (a.lfo != b.lfo || a.dest != b.dest || a.curve != b.curve || ! juce::exactlyEqual (a.amount, b.amount)
                || ! juce::exactlyEqual (a.value, b.value))
                return false;
        }
        return true;
    }

    static bool sameNotes (const NoteTerm* a, int na, const NoteTerm* b, int nb) noexcept
    {
        if (na != nb)
            return false;
        for (int k = 0; k < na; ++k)
            if (a[k].dest != b[k].dest || ! juce::exactlyEqual (a[k].value, b[k].value) || ! juce::exactlyEqual (a[k].amount, b[k].amount))
                return false;
        return true;
    }
};
} // namespace rdh::synth
