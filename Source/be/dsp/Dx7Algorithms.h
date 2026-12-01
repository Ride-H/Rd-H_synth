/*
  ==============================================================================
    Dx7Algorithms.h
    The 32 operator routings ("algorithms") of the Yamaha DX7, as static data
    for FMEngine's DX7 algorithm set.

    Each row lists, per target operator, which operators modulate it, plus the
    carriers and the operator that takes the feedback amount. Table index =
    DX7 algorithm number − 1.

    Feedback: the engine applies a single self-feedback. DX7 algorithms 4 and 6
    feed a lower operator back into OP6 (a loop across 3 and 2 operators); they
    are approximated here by self-feedback on OP6, the top of that loop.

    Namespace: rdh::synth (REQ-COMPAT-019).
  ==============================================================================
*/

#pragma once
#include <cstdint>

namespace rdh::synth {

//==============================================================================
// Operators are 0-based in code: index 0 = OP1 … index 5 = OP6.
struct Dx7Algorithm
{
    std::uint8_t modulators[6];   // modulators[target]: bit m set = OP(m+1) modulates OP(target+1)
    std::uint8_t carriers;        // bit c set = OP(c+1) goes to the output
    std::int8_t  feedbackOp;      // 0-based operator that takes the feedback amount

    constexpr bool modulates (int m, int target) const noexcept { return ((modulators[target] >> m) & 1) != 0; }
    constexpr bool isCarrier (int op)            const noexcept { return ((carriers >> op) & 1) != 0; }
};

inline constexpr int NUM_DX7_ALGORITHMS = 32;

namespace dx7detail
{
    enum : std::uint8_t { OP1 = 1, OP2 = 2, OP3 = 4, OP4 = 8, OP5 = 16, OP6 = 32 };
    enum : std::int8_t  { FB2 = 1, FB3 = 2, FB4 = 3, FB5 = 4, FB6 = 5 };
}

//==============================================================================
namespace dx7detail
{
    //                modulators of
    //                OP1              OP2     OP3              OP4         OP5   OP6    carriers                             feedback
    inline constexpr Dx7Algorithm DX7_ALGORITHMS[NUM_DX7_ALGORITHMS] =
    {
        /*  1 */ { { OP2            , 0     , OP4            , OP5       , OP6 , 0 }, OP1 | OP3,                           FB6 },
        /*  2 */ { { OP2            , 0     , OP4            , OP5       , OP6 , 0 }, OP1 | OP3,                           FB2 },
        /*  3 */ { { OP2            , OP3   , 0              , OP5       , OP6 , 0 }, OP1 | OP4,                           FB6 },
        /*  4 */ { { OP2            , OP3   , 0              , OP5       , OP6 , 0 }, OP1 | OP4,                           FB6 },
        /*  5 */ { { OP2            , 0     , OP4            , 0         , OP6 , 0 }, OP1 | OP3 | OP5,                     FB6 },
        /*  6 */ { { OP2            , 0     , OP4            , 0         , OP6 , 0 }, OP1 | OP3 | OP5,                     FB6 },
        /*  7 */ { { OP2            , 0     , OP4 | OP5      , 0         , OP6 , 0 }, OP1 | OP3,                           FB6 },
        /*  8 */ { { OP2            , 0     , OP4 | OP5      , 0         , OP6 , 0 }, OP1 | OP3,                           FB4 },
        /*  9 */ { { OP2            , 0     , OP4 | OP5      , 0         , OP6 , 0 }, OP1 | OP3,                           FB2 },
        /* 10 */ { { OP2            , OP3   , 0              , OP5 | OP6 , 0   , 0 }, OP1 | OP4,                           FB3 },
        /* 11 */ { { OP2            , OP3   , 0              , OP5 | OP6 , 0   , 0 }, OP1 | OP4,                           FB6 },
        /* 12 */ { { OP2            , 0     , OP4 | OP5 | OP6, 0         , 0   , 0 }, OP1 | OP3,                           FB2 },
        /* 13 */ { { OP2            , 0     , OP4 | OP5 | OP6, 0         , 0   , 0 }, OP1 | OP3,                           FB6 },
        /* 14 */ { { OP2            , 0     , OP4            , OP5 | OP6 , 0   , 0 }, OP1 | OP3,                           FB6 },
        /* 15 */ { { OP2            , 0     , OP4            , OP5 | OP6 , 0   , 0 }, OP1 | OP3,                           FB2 },
        /* 16 */ { { OP2 | OP3 | OP5, 0     , OP4            , 0         , OP6 , 0 }, OP1,                                 FB6 },
        /* 17 */ { { OP2 | OP3 | OP5, 0     , OP4            , 0         , OP6 , 0 }, OP1,                                 FB2 },
        /* 18 */ { { OP2 | OP3 | OP4, 0     , 0              , OP5       , OP6 , 0 }, OP1,                                 FB3 },
        /* 19 */ { { OP2            , OP3   , 0              , OP6       , OP6 , 0 }, OP1 | OP4 | OP5,                     FB6 },
        /* 20 */ { { OP3            , OP3   , 0              , OP5 | OP6 , 0   , 0 }, OP1 | OP2 | OP4,                     FB3 },
        /* 21 */ { { OP3            , OP3   , 0              , OP6       , OP6 , 0 }, OP1 | OP2 | OP4 | OP5,               FB3 },
        /* 22 */ { { OP2            , 0     , OP6            , OP6       , OP6 , 0 }, OP1 | OP3 | OP4 | OP5,               FB6 },
        /* 23 */ { { 0              , OP3   , 0              , OP6       , OP6 , 0 }, OP1 | OP2 | OP4 | OP5,               FB6 },
        /* 24 */ { { 0              , 0     , OP6            , OP6       , OP6 , 0 }, OP1 | OP2 | OP3 | OP4 | OP5,         FB6 },
        /* 25 */ { { 0              , 0     , 0              , OP6       , OP6 , 0 }, OP1 | OP2 | OP3 | OP4 | OP5,         FB6 },
        /* 26 */ { { 0              , OP3   , 0              , OP5 | OP6 , 0   , 0 }, OP1 | OP2 | OP4,                     FB6 },
        /* 27 */ { { 0              , OP3   , 0              , OP5 | OP6 , 0   , 0 }, OP1 | OP2 | OP4,                     FB3 },
        /* 28 */ { { OP2            , 0     , OP4            , OP5       , 0   , 0 }, OP1 | OP3 | OP6,                     FB5 },
        /* 29 */ { { 0              , 0     , OP4            , 0         , OP6 , 0 }, OP1 | OP2 | OP3 | OP5,               FB6 },
        /* 30 */ { { 0              , 0     , OP4            , OP5       , 0   , 0 }, OP1 | OP2 | OP3 | OP6,               FB5 },
        /* 31 */ { { 0              , 0     , 0              , 0         , OP6 , 0 }, OP1 | OP2 | OP3 | OP4 | OP5,         FB6 },
        /* 32 */ { { 0              , 0     , 0              , 0         , 0   , 0 }, OP1 | OP2 | OP3 | OP4 | OP5 | OP6,   FB6 },
    };

    // Structural DX7 routing rules, checked at compile time: a modulator always
    // has a higher number than its target, carriers modulate nothing, every
    // other operator modulates something, and feedback sits on OP2–OP6. This
    // catches malformed rows only; that each row is the right algorithm is
    // checked against a reference by test_presets/verify_dx7.py.
    constexpr bool isValid (const Dx7Algorithm& a) noexcept
    {
        if (a.carriers == 0 || a.carriers > 63)          return false;
        if (a.feedbackOp < 1 || a.feedbackOp > 5)        return false;

        int usedAsModulator = 0;
        for (int target = 0; target < 6; ++target)
        {
            const int mods      = a.modulators[target];
            const int higherOps = 63 & ~((2 << target) - 1);
            if ((mods & ~higherOps) != 0)                return false;
            usedAsModulator |= mods;
        }
        return (usedAsModulator & a.carriers) == 0
            && (usedAsModulator | a.carriers) == 63;
    }

    constexpr bool allValid() noexcept
    {
        for (const auto& a : DX7_ALGORITHMS)
            if (! isValid (a)) return false;
        return true;
    }

    static_assert (allValid(), "DX7 algorithm table breaks a DX7 routing rule");
}

using dx7detail::DX7_ALGORITHMS;

} // namespace rdh::synth
