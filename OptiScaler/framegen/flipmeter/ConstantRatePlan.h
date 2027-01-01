#pragma once

#include <cstdint>

// Output frames a fixed period apart over game frame intervals of any length, for frame generation at a constant
// frame rate. phase is how far into the next interval its first frame falls, in (0, period].
// Writes the position of each frame of this interval, in (0, 1] with 1 being the game's frame, and, when offsets
// isn't null, its time from the start of the interval. Returns how many.
// An interval with more than max frames shows only the game's frame, the frames after it restart from there.
inline uint32_t PlanConstantRate(int64_t& phase, int64_t interval, int64_t period, float* positions, uint32_t max,
                                 int64_t* offsets = nullptr)
{
    if (period <= 0 || max == 0)
        return 0;

    if (phase <= 0 || phase > period)
        phase = period;

    if (interval <= 0 || phase + (int64_t) max * period <= interval)
    {
        positions[0] = 1.0f;

        if (offsets != nullptr)
            offsets[0] = interval > 0 ? interval : 0;

        phase = period;
        return 1;
    }

    uint32_t count = 0;
    int64_t tick = phase;

    for (; tick <= interval; tick += period)
    {
        if (offsets != nullptr)
            offsets[count] = tick;

        positions[count++] = (float) ((double) tick / (double) interval);
    }

    phase = tick - interval;

    return count;
}
