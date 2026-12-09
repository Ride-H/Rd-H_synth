#pragma once
#include <cmath>
#include <cstdint>

namespace rdh::synth
{
// Moves a value to a target with a critically damped second-order smoother:
// two one-pole stages with the same coefficient (s1 += a (target - s1);
// s2 += a (s1 - s2); the value is s2). A new target keeps the value and its
// speed, so automation that changes every block is followed with a lag of
// about 2 tau whatever the block size. Kept in double: in float the last steps
// fall below the value's resolution at high sample rates and the move never
// ends.
//
// The move ends, landing exactly on the target, when both stages are within
// eps of it, when an update no longer changes them, or 20 tau after the
// target (or an offset) last changed.
struct TwoPoleGlide
{
    double s1 = 0.0, s2 = 0.0;
    double target = 0.0;
    double a = 1.0;
    double eps = 1.0e-5;
    std::int64_t sinceChange = 0;
    std::int64_t maxUpdates = 1;
    bool active = false;

    // tau in seconds; updatesPerSecond = sample rate / samples per update.
    void setTiming (double tauSeconds, double updatesPerSecond, double endEps) noexcept
    {
        a          = 1.0 - std::exp (-1.0 / (tauSeconds * updatesPerSecond));
        maxUpdates = (std::int64_t) std::ceil (20.0 * tauSeconds * updatesPerSecond);
        eps        = endEps;
    }

    // From `from`, towards `to` (an inactive glide starts; an active one only
    // takes a new target, and the same target again changes nothing).
    void moveTo (double from, double to) noexcept
    {
        if (! active)
        {
            s1 = s2 = from;
            target = to;
            sinceChange = 0;
            active = true;
        }
        else if (! same (to, target))
        {
            target = to;
            sinceChange = 0;
        }
    }

    // A jump of the value (and of the first stage, so the speed is kept),
    // the target unchanged: a correction that must be moved back to it.
    void offset (double d) noexcept
    {
        if (! active)
        {
            s1 = s2 = target;
            active = true;
        }
        s1 += d;
        s2 += d;
        sinceChange = 0;
    }

    void stop() noexcept
    {
        s1 = s2 = target;
        active = false;
    }

    // Exact equality without a floating-point == (no warning).
    static bool same (double x, double y) noexcept { return ! (x < y) && ! (x > y); }

    // One update; returns the value.
    double step() noexcept
    {
        const double p1 = s1, p2 = s2;
        s1 += a * (target - s1);
        s2 += a * (s1 - s2);
        if ((std::abs (s1 - target) < eps && std::abs (s2 - target) < eps)
            || (same (s1, p1) && same (s2, p2))
            || ++sinceChange >= maxUpdates)
            stop();
        return s2;
    }
};
} // namespace rdh::synth
