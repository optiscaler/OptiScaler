#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

// Where the driver puts a group of presents against where the presenter aimed it, at a constant rate with the
// driver's pacing.
//
// The driver times a group's held flips from when its first present got through, which varies by a few ms from group
// to group and isn't known before. Afterwards it is: the driver's flip history, or the swapchain's frame statistics
// without one, give the display time of a present one or two back. A group's offset is the median of (display time -
// target) over its held presents, the targets being the ones on the presenter's own clock, before any shift. The
// presenter can then send the next group shifted by how far this one sat from the usual offset, so it continues this
// group's timeline.
//
// Without enough display times the offset is taken from when the GPU was done with the copy of the group's first
// frame, which tells it nearly as well, and failing that it is the usual one.
// Used from the presenter thread only. All times are QueryPerformanceCounter ticks.
class FlipMeterFollow
{
  public:
    static constexpr uint32_t Window = 32;     // Groups the usual offset is the median of
    static constexpr uint32_t MinSamples = 4;  // Display times a group's offset needs
    static constexpr uint32_t SettledSlot = 4; // The slots before it still catch up with the group's first

    enum class Source : uint32_t
    {
        None,
        DisplayTimes,
        CopyDone,
        Usual,
    };

    struct Offset
    {
        bool valid = false;
        int64_t offset = 0; // Of the group that ended
        int64_t usual = 0;  // Median of the last groups' offsets, this one included
        uint32_t samples = 0;
        Source source = Source::None;
        uint64_t group = 0;
        int64_t shift = 0;
        int64_t firstTarget = 0;
        int64_t copyDone = 0;
    };

    void Reset() { *this = {}; }

    // Ends the group in progress and starts one, whose first present has this target
    Offset StartGroup(uint64_t group, int64_t firstTarget)
    {
        const Offset ended = End();

        _started = true;
        _group = group;
        _firstTarget = firstTarget;
        _shift = 0;
        _copyDone = 0;
        _sampleCount = 0;

        return ended;
    }

    // How much later than their targets the presents of the group in progress are sent
    void SetShift(int64_t shift) { _shift = shift; }

    // A present of the group in progress: its count, the same Displayed gets, and its target before the shift
    void Sent(uint32_t presentCount, uint32_t slot, int64_t target)
    {
        _sent[presentCount % SentCount] = { presentCount, _group, slot, target, true };
    }

    // The present with this count was displayed at syncTime
    void Displayed(uint32_t presentCount, int64_t syncTime, int64_t step)
    {
        if (presentCount == _lastDisplayed || syncTime == 0)
            return;

        _lastDisplayed = presentCount;

        const auto& sent = _sent[presentCount % SentCount];

        if (!sent.used || sent.presentCount != presentCount || sent.group != _group || sent.slot < SettledSlot ||
            _sampleCount == MaxSamples)
        {
            return;
        }

        // A time that belongs to another present, or a frame that missed its flip, is far from where the group's
        // frames are expected
        const int64_t sample = syncTime - sent.target;
        const bool plausible = _offsets.Empty() ? sample > -step && sample < 4 * step
                                                : std::abs(sample - _shift - _offsets.Get()) <= 2 * step;

        if (plausible)
            _samples[_sampleCount++] = sample;
    }

    // The GPU is done with the copy of the first frame of the group in progress
    void CopyDone(int64_t time) { _copyDone = time; }

    uint64_t Group() const { return _group; }

  private:
    static constexpr uint32_t SentCount = 64;
    static constexpr uint32_t MaxSamples = 32;

    struct Median
    {
        int64_t values[Window] {};
        uint32_t count = 0;
        uint32_t next = 0;

        bool Empty() const { return count == 0; }

        void Add(int64_t value)
        {
            values[next] = value;
            next = (next + 1) % Window;
            count = std::min(count + 1, Window);
        }

        int64_t Get() const
        {
            int64_t sorted[Window];
            std::copy(values, values + count, sorted);
            return Of(sorted, count);
        }

        // Sorts values
        static int64_t Of(int64_t* values, uint32_t count)
        {
            if (count == 0)
                return 0;

            std::sort(values, values + count);
            return (values[(count - 1) / 2] + values[count / 2]) / 2;
        }
    };

    struct SentPresent
    {
        uint32_t presentCount = 0;
        uint64_t group = 0;
        uint32_t slot = 0;
        int64_t target = 0;
        bool used = false;
    };

    Offset End()
    {
        Offset ended {};

        if (!_started)
            return ended;

        ended.group = _group;
        ended.shift = _shift;
        ended.firstTarget = _firstTarget;
        ended.copyDone = _copyDone;
        ended.samples = _sampleCount;

        if (_sampleCount >= MinSamples)
        {
            ended.offset = Median::Of(_samples, _sampleCount);
            ended.source = Source::DisplayTimes;

            // What the copy's time has to be added to for the offset, for the groups without display times
            if (_copyDone != 0)
                _copyToOffset.Add(ended.offset - (_copyDone - _firstTarget));
        }
        else if (_copyDone != 0 && !_copyToOffset.Empty())
        {
            ended.offset = _copyDone - _firstTarget + _copyToOffset.Get();
            ended.source = Source::CopyDone;
        }
        else if (!_offsets.Empty())
        {
            // Nothing is known about it, the next group then isn't shifted
            ended.offset = _offsets.Get();
            ended.source = Source::Usual;
        }
        else
        {
            return ended;
        }

        // The usual offset is of measured groups
        if (ended.source != Source::Usual)
            _offsets.Add(ended.offset);

        ended.usual = _offsets.Get();
        ended.valid = true;

        return ended;
    }

    bool _started = false;
    uint64_t _group = 0;
    int64_t _firstTarget = 0;
    int64_t _shift = 0;
    int64_t _copyDone = 0;
    int64_t _samples[MaxSamples] {};
    uint32_t _sampleCount = 0;
    uint32_t _lastDisplayed = 0;
    SentPresent _sent[SentCount] {};
    Median _offsets;
    Median _copyToOffset;
};
