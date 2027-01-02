#include "camera_scan_core.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define CAMSCAN_SSE2 1
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace camscan
{

namespace
{

constexpr double kFixedScale = 1.0 / 131072.0;
constexpr double kFloatUlp = 1.0 / 8388608.0; // 2^-23, float rounding relative to the value
constexpr int kNone = 99;                     // a read that equals none of the cameras around it
constexpr double kTurnMin = 2e-3;             // direction change per frame that counts as turning, about 0.11 degrees
constexpr double kVectorEps = 4e-6;
constexpr double kQuaternionEps = 3e-5;
constexpr size_t kBlock = 4096; // candidates this close together are read with one copy
constexpr size_t kNeighbourhood = 1024;
constexpr size_t kProbeSize = 2 * kNeighbourhood + 64;
constexpr size_t kPieceMax = 1024;       // largest merged piece of a found layout's read
constexpr size_t kChunkOverflow = 32768; // candidates beyond the limit, from the chunk that reached it

std::string Fmt(const char* format, ...)
{
    char buffer[1024];
    va_list args;
    va_start(args, format);
    const int length = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (length <= 0)
        return {};

    return std::string(buffer, std::min<size_t>(size_t(length), sizeof(buffer) - 1));
}

std::string Gb(uint64_t bytes) { return Fmt("%.2f GB", double(bytes) / 1073741824.0); }

std::string Hex(Addr address) { return Fmt("%#llx", (unsigned long long) address); }

std::string Offset(int64_t offset)
{
    return offset < 0 ? Fmt("-%#llx", (long long) -offset) : Fmt("+%#llx", (long long) offset);
}

double DecodeOne(Scalar type, const uint8_t* p)
{
    switch (type)
    {
    case Scalar::F64:
    {
        double value;
        std::memcpy(&value, p, sizeof(value));
        return value;
    }
    case Scalar::Fixed17:
    {
        int32_t value;
        std::memcpy(&value, p, sizeof(value));
        return double(value) * kFixedScale;
    }
    default:
    {
        float value;
        std::memcpy(&value, p, sizeof(value));
        return double(value);
    }
    }
}

bool Decode(const Pattern& pattern, const uint8_t* bytes, double out[3])
{
    for (int i = 0; i < 3; i++)
    {
        out[i] = DecodeOne(pattern.type, bytes + size_t(i) * pattern.stride);

        if (!std::isfinite(out[i]))
            return false;
    }

    return true;
}

double Dot(const double a[3], const double b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

double Dist(const double a[3], const double b[3])
{
    const double d[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
    return std::sqrt(Dot(d, d));
}

void Cross(const double a[3], const double b[3], double out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

uint64_t Hash(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ull)
{
    for (size_t i = 0; i < n; i++)
    {
        h ^= p[i];
        h *= 1099511628211ull;
    }

    return h;
}

int LowestBit(unsigned value)
{
#if defined(_MSC_VER)
    unsigned long index;
    _BitScanForward(&index, value);
    return int(index);
#else
    return __builtin_ctz(value);
#endif
}

int PopCount(uint64_t value)
{
    int count = 0;

    while (value != 0)
    {
        value &= value - 1;
        count++;
    }

    return count;
}

// The render-time quaternion conventions: columns of the rotation matrix of (x, y, z, w)
void QuaternionColumns(double x, double y, double z, double w, double columns[3][3])
{
    columns[0][0] = 1.0 - 2.0 * (y * y + z * z);
    columns[0][1] = 2.0 * (x * y + w * z);
    columns[0][2] = 2.0 * (x * z - w * y);
    columns[1][0] = 2.0 * (x * y - w * z);
    columns[1][1] = 1.0 - 2.0 * (x * x + z * z);
    columns[1][2] = 2.0 * (y * z + w * x);
    columns[2][0] = 2.0 * (x * z + w * y);
    columns[2][1] = 2.0 * (y * z - w * x);
    columns[2][2] = 1.0 - 2.0 * (x * x + y * y);
}

void Transpose(const double in[3][3], double out[3][3])
{
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            out[i][j] = in[j][i];
}

const char* AxisName(int axis)
{
    static const char* names[3] = { "forward", "right", "up" };
    return names[axis];
}

} // namespace

size_t ScalarSize(Scalar type) { return type == Scalar::F64 ? 8 : 4; }

const char* ScalarName(Scalar type)
{
    switch (type)
    {
    case Scalar::F64:
        return "double";
    case Scalar::Fixed17:
        return "fixed point 1/131072";
    default:
        return "float";
    }
}

const char* PhaseName(Phase phase)
{
    switch (phase)
    {
    case Phase::Idle:
        return "idle";
    case Phase::ScanPosition:
        return "scanning for the position";
    case Phase::CheckPositions:
        return "checking positions";
    case Phase::FindOrientation:
        return "looking for the orientation";
    case Phase::ScanOrientation:
        return "scanning for the orientation";
    case Phase::CheckOrientations:
        return "checking orientations";
    case Phase::CheckTiming:
        return "checking the orientation's timing";
    case Phase::Found:
        return "found";
    case Phase::Retry:
        return "waiting to retry";
    case Phase::GaveUp:
        return "gave up";
    }

    return "?";
}

std::vector<Region> Subtract(std::vector<Region> regions, std::vector<Region> excluded)
{
    auto byBegin = [](const Region& a, const Region& b) { return a.begin < b.begin; };
    std::sort(regions.begin(), regions.end(), byBegin);
    std::sort(excluded.begin(), excluded.end(), byBegin);

    std::vector<Region> out;
    out.reserve(regions.size());

    for (const auto& region : regions)
    {
        Addr begin = region.begin;

        for (const auto& cut : excluded)
        {
            if (cut.end <= begin || cut.begin >= region.end)
                continue;

            if (cut.begin > begin)
                out.push_back({ begin, cut.begin });

            begin = std::max(begin, cut.end);

            if (begin >= region.end)
                break;
        }

        if (begin < region.end)
            out.push_back({ begin, region.end });
    }

    return out;
}

// ================================================================================================ value scan
void ScanBuffer(const uint8_t* data, size_t size, size_t limit, Addr base, const std::vector<Pattern>& patterns,
                const Target& target, std::vector<Hit>& hits, size_t maxHits, uint64_t& dropped)
{
    if (!target.valid || !(target.radius > 0.0))
        return;

    const bool forward = target.stream == Stream::Forward;
    const double r = target.radius;

    // Every pattern of a type shares the test of the first component, the rest is checked for each pattern
    const Scalar types[3] = { Scalar::F32, Scalar::F64, Scalar::Fixed17 };

    for (const Scalar type : types)
    {
        Pattern group[8];
        int groupCount = 0;
        size_t minSpan = SIZE_MAX;

        for (const auto& pattern : patterns)
        {
            if (pattern.type == type && groupCount < 8)
            {
                group[groupCount++] = pattern;
                minSpan = std::min(minSpan, pattern.Span());
            }
        }

        if (groupCount == 0 || size < minSpan)
            continue;

        const size_t es = ScalarSize(type);
        // Starts: multiples of the element size, before limit, with room for the smallest triple
        const size_t starts = std::min(limit, size - minSpan + 1);
        const size_t count = (starts + es - 1) / es;

        auto check = [&](size_t start)
        {
            for (int g = 0; g < groupCount; g++)
            {
                const Pattern& pattern = group[g];

                if (start + pattern.Span() > size)
                    continue;

                double v[3];

                if (!Decode(pattern, data + start, v))
                    continue;

                for (int sign = 1; sign >= -1; sign -= 2)
                {
                    if (sign < 0 && !forward)
                        break;

                    bool inside = true;

                    for (int i = 0; i < 3 && inside; i++)
                        inside = std::fabs(sign * v[i] - target.center[i]) <= r;

                    if (!inside)
                        continue;

                    if (forward)
                    {
                        const double length = Dot(v, v);

                        if (length < 0.98 || length > 1.02)
                            continue;
                    }
                    else if (v[0] == 0.0 && v[1] == 0.0 && v[2] == 0.0)
                    {
                        continue;
                    }

                    if (hits.size() >= maxHits)
                    {
                        dropped++;
                        continue;
                    }

                    hits.push_back({ base + start, pattern, int8_t(sign) });
                }
            }
        };

        const double c0 = target.center[0];

        if (type == Scalar::F32)
        {
            const float lo = std::nextafter(float(c0 - r), -std::numeric_limits<float>::infinity());
            const float hi = std::nextafter(float(c0 + r), std::numeric_limits<float>::infinity());
            const float nlo = forward ? -hi : 1.0f;
            const float nhi = forward ? -lo : -1.0f;
            size_t i = 0;

#if CAMSCAN_SSE2
            const __m128 vlo = _mm_set1_ps(lo), vhi = _mm_set1_ps(hi);
            const __m128 vnlo = _mm_set1_ps(nlo), vnhi = _mm_set1_ps(nhi);

            for (; i + 4 <= count; i += 4)
            {
                const __m128 v = _mm_loadu_ps(reinterpret_cast<const float*>(data + i * 4));
                __m128 m = _mm_and_ps(_mm_cmpge_ps(v, vlo), _mm_cmple_ps(v, vhi));

                if (forward)
                    m = _mm_or_ps(m, _mm_and_ps(_mm_cmpge_ps(v, vnlo), _mm_cmple_ps(v, vnhi)));

                unsigned bits = unsigned(_mm_movemask_ps(m));

                while (bits != 0)
                {
                    const int j = LowestBit(bits);
                    bits &= bits - 1;
                    check((i + size_t(j)) * 4);
                }
            }
#endif

            for (; i < count; i++)
            {
                float v;
                std::memcpy(&v, data + i * 4, 4);

                if ((v >= lo && v <= hi) || (forward && v >= nlo && v <= nhi))
                    check(i * 4);
            }
        }
        else if (type == Scalar::F64)
        {
            const double lo = c0 - r, hi = c0 + r;
            const double nlo = forward ? -hi : 1.0, nhi = forward ? -lo : -1.0;
            size_t i = 0;

#if CAMSCAN_SSE2
            const __m128d vlo = _mm_set1_pd(lo), vhi = _mm_set1_pd(hi);
            const __m128d vnlo = _mm_set1_pd(nlo), vnhi = _mm_set1_pd(nhi);

            for (; i + 2 <= count; i += 2)
            {
                const __m128d v = _mm_loadu_pd(reinterpret_cast<const double*>(data + i * 8));
                __m128d m = _mm_and_pd(_mm_cmpge_pd(v, vlo), _mm_cmple_pd(v, vhi));

                if (forward)
                    m = _mm_or_pd(m, _mm_and_pd(_mm_cmpge_pd(v, vnlo), _mm_cmple_pd(v, vnhi)));

                unsigned bits = unsigned(_mm_movemask_pd(m));

                while (bits != 0)
                {
                    const int j = LowestBit(bits);
                    bits &= bits - 1;
                    check((i + size_t(j)) * 8);
                }
            }
#endif

            for (; i < count; i++)
            {
                double v;
                std::memcpy(&v, data + i * 8, 8);

                if ((v >= lo && v <= hi) || (forward && v >= nlo && v <= nhi))
                    check(i * 8);
            }
        }
        else
        {
            // Positions beyond the int32 range of the format can't be in it
            const double scaledLo = std::ceil((c0 - r) / kFixedScale);
            const double scaledHi = std::floor((c0 + r) / kFixedScale);

            if (forward || scaledLo < double(INT32_MIN) + 2.0 || scaledHi > double(INT32_MAX) - 2.0 ||
                scaledLo > scaledHi)
                continue;

            const int32_t lo = int32_t(scaledLo), hi = int32_t(scaledHi);
            size_t i = 0;

#if CAMSCAN_SSE2
            const __m128i vlo = _mm_set1_epi32(lo - 1), vhi = _mm_set1_epi32(hi + 1);

            for (; i + 4 <= count; i += 4)
            {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i * 4));
                const __m128i m = _mm_and_si128(_mm_cmpgt_epi32(v, vlo), _mm_cmplt_epi32(v, vhi));
                unsigned bits = unsigned(_mm_movemask_ps(_mm_castsi128_ps(m)));

                while (bits != 0)
                {
                    const int j = LowestBit(bits);
                    bits &= bits - 1;
                    check((i + size_t(j)) * 4);
                }
            }
#endif

            for (; i < count; i++)
            {
                int32_t v;
                std::memcpy(&v, data + i * 4, 4);

                if (v >= lo && v <= hi)
                    check(i * 4);
            }
        }
    }
}

void RegionScanner::Begin(std::vector<Region> newRegions, std::vector<Pattern> newPatterns, uint8_t* newBuffer,
                          ClockFn newClock)
{
    regions = std::move(newRegions);
    patterns = std::move(newPatterns);
    buffer = newBuffer;
    clock = newClock;
    index = 0;
    cursor = regions.empty() ? 0 : regions[0].begin;
    total = scanned = skipped = dropped = 0;
    slowRegions = 0;
    slowStreak = 0;
    slowList.clear();
    maxSpan = 12;

    for (const auto& pattern : patterns)
        maxSpan = std::max(maxSpan, pattern.Span());

    for (const auto& region : regions)
        total += region.end - region.begin;
}

bool RegionScanner::Step(const Mem& mem, const Target& target, size_t maxBytes, size_t maxHits, std::vector<Hit>& hits)
{
    size_t done = 0;

    while (index < regions.size() && done < maxBytes && hits.size() < maxHits)
    {
        const Region& region = regions[index];

        if (cursor < region.begin)
            cursor = region.begin;

        if (cursor >= region.end)
        {
            if (++index < regions.size())
                cursor = regions[index].begin;

            slowStreak = 0;
            continue;
        }

        const size_t remaining = size_t(region.end - cursor);
        const size_t body = std::min(kChunk, remaining);
        // A triple that starts in this chunk may end in the next one
        const size_t readSize = std::min(body + maxSpan, remaining);

        const double started = clock != nullptr ? clock() : 0.0;

        if (!mem.Read(cursor, buffer, readSize))
        {
            // Freed or changed since the regions were listed: on to the next page
            const size_t skip = std::min<size_t>(4096 - size_t(cursor & 4095), remaining);
            skipped += skip;
            cursor += skip;
            done += skip;
            continue;
        }

        // A chunk is always scanned whole, so nothing in it is lost; the limit only stops the step between chunks
        ScanBuffer(buffer, readSize, body, cursor, patterns, target, hits, hits.size() + kChunk, dropped);
        cursor += body;
        scanned += body;
        done += body;

        // Memory that reads this slowly is not normal memory (device memory mapped for the CPU, or paged out), the
        // camera isn't in there and reading it would slow the game down
        if (clock != nullptr && body >= kChunk / 2)
        {
            slowStreak = clock() - started > kSlowChunkMs ? slowStreak + 1 : 0;

            if (slowStreak >= kSlowChunks && cursor < region.end)
            {
                if (slowList.size() < 16)
                    slowList.push_back(region);

                skipped += region.end - cursor;
                cursor = region.end;
                slowRegions++;
                slowStreak = 0;
            }
        }
    }

    return index < regions.size();
}

// ================================================================================================ layouts
std::string DescribeOrientation(const Orientation& o, Addr position)
{
    if (o.kind == Orientation::Kind::Vectors)
    {
        std::string text = "vectors:";

        for (int a = 0; a < 3; a++)
        {
            if (a == o.derived)
            {
                text += Fmt(" %s = %+.0f * cross product of the others;", AxisName(a), o.handedness);
                continue;
            }

            const auto& axis = o.axis[a];
            text += Fmt(" %s at %s from the position (%s, stride %u, sign %+.0f);", AxisName(a),
                        Offset(int64_t(axis.address - position)).c_str(), ScalarName(axis.pattern.type),
                        unsigned(axis.pattern.stride), axis.sign);
        }

        text.pop_back();
        return text;
    }

    if (o.kind == Orientation::Kind::Quaternion)
    {
        return Fmt("quaternion at %s from the position (%s, %s), matrix %s: forward %+.0f * %u, right %+.0f * %u, "
                   "up %+.0f * %u",
                   Offset(int64_t(o.quaternion - position)).c_str(), ScalarName(o.quaternionType),
                   o.wFirst ? "wxyz" : "xyzw", o.transposed ? "rows" : "columns", o.columnSign[0],
                   unsigned(o.column[0]), o.columnSign[1], unsigned(o.column[1]), o.columnSign[2],
                   unsigned(o.column[2]));
    }

    return "none";
}

bool ReadLayout(const Mem& mem, const Layout& layout, Sample& out, uint64_t& hash, bool& torn)
{
    torn = false;

    struct Piece
    {
        Addr begin;
        Addr end;
    };

    Piece pieces[5];
    int count = 0;

    pieces[count++] = { layout.position, layout.position + layout.positionPattern.Span() };
    const auto& o = layout.orientation;

    if (o.kind == Orientation::Kind::Vectors)
    {
        for (int a = 0; a < 3; a++)
        {
            if (a != o.derived && o.axis[a].present)
                pieces[count++] = { o.axis[a].address, o.axis[a].address + o.axis[a].pattern.Span() };
        }
    }
    else if (o.kind == Orientation::Kind::Quaternion)
    {
        pieces[count++] = { o.quaternion, o.quaternion + 4 * ScalarSize(o.quaternionType) };
    }
    else
    {
        return false;
    }

    for (int i = 1; i < count; i++)
        for (int j = i; j > 0 && pieces[j].begin < pieces[j - 1].begin; j--)
            std::swap(pieces[j], pieces[j - 1]);

    // Close together they are read in one copy, so that they come from the same moment
    Piece merged[5];
    int mergedCount = 0;

    for (int i = 0; i < count; i++)
    {
        if (mergedCount > 0 && pieces[i].begin <= merged[mergedCount - 1].end + 256 &&
            std::max(pieces[i].end, merged[mergedCount - 1].end) - merged[mergedCount - 1].begin <= kPieceMax)
        {
            merged[mergedCount - 1].end = std::max(merged[mergedCount - 1].end, pieces[i].end);
        }
        else
        {
            merged[mergedCount++] = pieces[i];
        }
    }

    uint8_t first[5][kPieceMax];
    uint8_t second[5][kPieceMax];

    for (int i = 0; i < mergedCount; i++)
    {
        if (merged[i].end - merged[i].begin > kPieceMax)
            return false;
    }

    // The game writes the camera without any lock: two copies in a row have to agree
    for (int pass = 0; pass < 2; pass++)
    {
        for (int i = 0; i < mergedCount; i++)
        {
            if (!mem.Read(merged[i].begin, pass == 0 ? first[i] : second[i], size_t(merged[i].end - merged[i].begin)))
                return false;
        }
    }

    auto in = [&](uint8_t (*copies)[kPieceMax], Addr address) -> const uint8_t*
    {
        for (int i = 0; i < mergedCount; i++)
        {
            if (address >= merged[i].begin && address < merged[i].end)
                return copies[i] + (address - merged[i].begin);
        }

        return nullptr;
    };

    auto at = [&](Addr address) { return in(first, address); };

    // Only the camera's own bytes: whatever else the game keeps between them may change without a new camera
    hash = 1469598103934665603ull;

    for (int i = 0; i < count; i++)
    {
        const size_t size = size_t(pieces[i].end - pieces[i].begin);

        if (std::memcmp(in(first, pieces[i].begin), in(second, pieces[i].begin), size) != 0)
        {
            torn = true;
            return false;
        }

        hash = Hash(at(pieces[i].begin), size, hash);
    }

    double position[3];

    if (!Decode(layout.positionPattern, at(layout.position), position))
        return false;

    std::memcpy(out.position, position, sizeof(position));

    double axes[3][3] {};

    if (o.kind == Orientation::Kind::Vectors)
    {
        for (int a = 0; a < 3; a++)
        {
            if (a == o.derived)
                continue;

            if (!Decode(o.axis[a].pattern, at(o.axis[a].address), axes[a]))
                return false;

            for (int i = 0; i < 3; i++)
                axes[a][i] *= o.axis[a].sign;
        }

        if (o.derived >= 0)
        {
            Cross(axes[(o.derived + 1) % 3], axes[(o.derived + 2) % 3], axes[o.derived]);

            for (int i = 0; i < 3; i++)
                axes[o.derived][i] *= o.handedness;
        }
    }
    else
    {
        const uint8_t* q = at(o.quaternion);
        const size_t es = ScalarSize(o.quaternionType);
        double v[4];

        for (int i = 0; i < 4; i++)
        {
            v[i] = DecodeOne(o.quaternionType, q + size_t(i) * es);

            if (!std::isfinite(v[i]))
                return false;
        }

        double columns[3][3];

        if (o.wFirst)
            QuaternionColumns(v[1], v[2], v[3], v[0], columns);
        else
            QuaternionColumns(v[0], v[1], v[2], v[3], columns);

        double rows[3][3];
        Transpose(columns, rows);
        const auto& m = o.transposed ? rows : columns;

        for (int a = 0; a < 3; a++)
            for (int i = 0; i < 3; i++)
                axes[a][i] = m[o.column[a]][i] * o.columnSign[a];
    }

    float* targets[3] = { out.forward, out.right, out.up };

    for (int a = 0; a < 3; a++)
    {
        for (int i = 0; i < 3; i++)
        {
            if (!std::isfinite(axes[a][i]))
                return false;

            targets[a][i] = float(axes[a][i]);
        }
    }

    return true;
}

// ================================================================================================ finder
namespace
{

struct FrameInfo
{
    double time = 0.0;
    RenderCamera camera {};
    double step[2] { -1.0, -1.0 }; // to the frame before, per stream
    double eps[2] { 0.0, 0.0 };    // float rounding, per stream
    bool moving[2] { false, false };
};

// The render-time cameras, numbered in arrival order (the same camera reported again is not a new one)
class History
{
  public:
    static constexpr uint64_t kSize = 256;

    uint64_t Newest() const { return newest; }
    bool Has(uint64_t i) const { return i != 0 && i >= first && i <= newest && newest - i < kSize; }
    const FrameInfo& At(uint64_t i) const { return frames[i % kSize]; }

    static void Vec(const RenderCamera& c, Stream s, double out[3])
    {
        const float* v = s == Stream::Position ? c.position : c.forward;

        for (int i = 0; i < 3; i++)
            out[i] = v[i];
    }

    static void Axis(const RenderCamera& c, int axis, double out[3])
    {
        const float* v = axis == 0 ? c.forward : axis == 1 ? c.right : c.up;

        for (int i = 0; i < 3; i++)
            out[i] = v[i];
    }

    void Vec(uint64_t i, Stream s, double out[3]) const { Vec(At(i).camera, s, out); }
    void Axis(uint64_t i, int axis, double out[3]) const { Axis(At(i).camera, axis, out); }

    bool Moving(uint64_t i, Stream s) const { return Has(i) && Has(i - 1) && At(i).moving[int(s)]; }
    double Step(uint64_t i, Stream s) const { return At(i).step[int(s)]; }
    double Eps(uint64_t i, Stream s) const { return At(i).eps[int(s)]; }

    // Tolerance for a value being frame i's: a quarter of its movement, so the frames around it are told apart
    double FrameTolerance(uint64_t i, Stream s) const { return 0.25 * Step(i, s) + 4.0 * Eps(i, s); }

    bool Add(const RenderCamera& camera, double time)
    {
        if (Has(newest) && std::memcmp(&At(newest).camera, &camera, sizeof(camera)) == 0)
            return false;

        newest++;
        FrameInfo& f = frames[newest % kSize];
        f = FrameInfo();
        f.time = time;
        f.camera = camera;

        for (int s = 0; s < 2; s++)
        {
            double v[3];
            Vec(camera, Stream(s), v);
            const double magnitude = std::max({ std::fabs(v[0]), std::fabs(v[1]), std::fabs(v[2]) });
            f.eps[s] = s == 0 ? std::max(magnitude * kFloatUlp, 1e-9) : 1e-7;

            if (!Has(newest - 1))
                continue;

            double p[3];
            Vec(newest - 1, Stream(s), p);
            const double step = Dist(v, p);
            f.step[s] = step;

            // A jump many times the usual movement is a cut or a teleport, not movement
            bool cut = false;

            if (recentCount[s] >= 4)
            {
                double sorted[16];
                std::memcpy(sorted, recent[s], sizeof(double) * size_t(recentCount[s]));
                std::nth_element(sorted, sorted + recentCount[s] / 2, sorted + recentCount[s]);
                cut = step > 30.0 * sorted[recentCount[s] / 2];
            }

            // A cut is one frame. Steps that stay this large are the camera moving much faster than before (walking
            // after standing with a slight sway), what "usual" is starts over
            cutRun[s] = cut ? cutRun[s] + 1 : 0;

            if (cutRun[s] >= 3)
            {
                cut = false;
                cutRun[s] = 0;
                recentCount[s] = recentPos[s] = 0;
            }

            const double minimum = s == 0 ? 32.0 * f.eps[0] : kTurnMin;
            f.moving[s] = std::isfinite(step) && step >= minimum && !cut;

            if (f.moving[s])
            {
                recent[s][recentPos[s]] = step;
                recentPos[s] = (recentPos[s] + 1) % 16;
                recentCount[s] = std::min(recentCount[s] + 1, 16);
            }
        }

        return true;
    }

    // Frames before a gap (the threads stopped) are forgotten, the numbering goes on
    void Restart()
    {
        first = newest + 1;
        recentCount[0] = recentCount[1] = 0;
    }

  private:
    FrameInfo frames[kSize];
    uint64_t newest = 0;
    uint64_t first = 1;
    double recent[2][16] {};
    int recentCount[2] {};
    int recentPos[2] {};
    int cutRun[2] {};
};

// A moment the candidates were read at: a render-time camera's arrival, with the newest render-time camera then
struct Event
{
    uint32_t seq = 0;
    uint64_t newest = 0;
    bool evaluated = false;
    bool usable[2] {};
    double tolerance[2] {};
    double eps[2] {};
};

// How a candidate's reads at the arrivals of moving render-time cameras compare to them
struct ArrivalStats
{
    uint32_t events = 0;
    uint32_t later[4] {}; // [0] the arriving camera itself, [1..3] the one that many frames later
    uint32_t previous = 0;
    uint32_t none = 0;
    uint32_t held = 0; // exactly the arriving camera or a later one

    float Share(uint32_t n) const { return events ? float(n) / float(events) : 0.0f; }
    float HeldShare() const { return Share(held); }
};

// Arrival time of a render-time camera minus the time a copy took its value, the newest kSize of them
struct LeadTimes
{
    static constexpr int kSize = 64;
    float ms[kSize] {};
    int pos = 0;
    int count = 0;

    void Add(double value)
    {
        ms[pos] = float(value);
        pos = (pos + 1) % kSize;
        count = std::min(count + 1, kSize);
    }

    // share in [0, 1]: 0.5 is the median
    double Percentile(double share) const
    {
        if (count == 0)
            return 0.0;

        float sorted[kSize];
        std::memcpy(sorted, ms, sizeof(float) * size_t(count));
        const int index = std::clamp(int(share * double(count - 1) + 0.5), 0, count - 1);
        std::nth_element(sorted, sorted + index, sorted + count);
        return sorted[index];
    }
};

struct Pending
{
    uint32_t event;
    float diff[3]; // value - the render-time vector of the event's newest frame; never a copy of the camera itself
};

// The values a candidate took, read every tick, and the lead times they give
struct Fast
{
    uint64_t lastHash = 0;
    bool hasLast = false;

    struct Seen
    {
        double time;
        uint64_t reference;
        float diff[3]; // as in Pending
    };

    Seen seen[8] {};
    int seenPos = 0;
    int seenCount = 0;
    uint64_t credited = 0; // newest frame whose lead time is known
    LeadTimes lead;
};

struct Candidate
{
    Addr address = 0;
    Pattern pattern;
    int8_t sign = 1;
    Pending pending[10] {};
    uint8_t pendingCount = 0;
    ArrivalStats stats;
    uint8_t readFailures = 0;
    uint64_t recentMiss = 0; // the last 64 verdicts, 1 = didn't hold the arriving camera
    uint8_t recentCount = 0;
    std::unique_ptr<Fast> fast;

    uint32_t LeadCount() const { return fast ? uint32_t(fast->lead.count) : 0; }
    double Lead(double share) const { return fast ? fast->lead.Percentile(share) : 0.0; }
};

// A render-side copy dropped for its lead time, kept for the log
struct Dropped
{
    double median;
    std::string line;
};

struct CandidateSet
{
    explicit CandidateSet(Stream s) : stream(s) {}

    Stream stream;
    std::vector<Candidate> items; // sorted by address
    uint64_t added = 0, droppedNone = 0, droppedInexact = 0, droppedLate = 0, droppedUnreadable = 0, droppedFull = 0;
    std::vector<Dropped> late; // the earliest of the dropped render-side copies
    size_t fastCursor = 0;     // where the next tick's reads start when not all fit

    void Clear()
    {
        items.clear();
        items.shrink_to_fit();
        late.clear();
        fastCursor = 0;
        added = droppedNone = droppedInexact = droppedLate = droppedUnreadable = droppedFull = 0;
    }
};

struct VecStats
{
    uint16_t matched[3][2] {}; // axis, sign (+, -)
};

struct QuatStats
{
    std::vector<std::pair<uint32_t, uint32_t>> votes; // mapping code, count
};

// The neighbourhood of an eligible position (or forward vector), read at every event and searched for the
// orientation once the frames after the event are known
struct Probe
{
    Addr anchor = 0;
    Pattern pattern;
    int8_t sign = 1;
    Stream stream = Stream::Position;
    Addr base = 0;
    int rank = 0;

    struct Snap
    {
        uint32_t event = 0;
        bool used = false;
        uint8_t bytes[kProbeSize];
        bool valid[kProbeSize / 64];
    };

    std::unique_ptr<Snap[]> snaps { new Snap[10] };
    std::unordered_map<uint32_t, VecStats> vectors;
    std::unordered_map<uint32_t, QuatStats> quaternions;
    uint32_t axisEvents[3] {};
    uint32_t events = 0;
    bool failed = false;

    bool Valid(const Snap& snap, size_t offset, size_t size) const
    {
        if (offset + size > kProbeSize)
            return false;

        for (size_t b = offset / 64; b <= (offset + size - 1) / 64; b++)
            if (!snap.valid[b])
                return false;

        return true;
    }
};

uint32_t VectorKey(size_t offset, Scalar type, uint8_t stride)
{
    return uint32_t(offset) | (uint32_t(type) << 12) | (uint32_t(stride) << 16);
}

void VectorFromKey(uint32_t key, size_t& offset, Pattern& pattern)
{
    offset = key & 0xFFF;
    pattern.type = Scalar((key >> 12) & 0xF);
    pattern.stride = uint8_t(key >> 16);
}

uint32_t QuaternionKey(size_t offset, Scalar type, bool wFirst)
{
    return uint32_t(offset) | (uint32_t(type) << 12) | (wFirst ? 1u << 16 : 0u);
}

// forward, right, up: column index (2 bits) and sign (1 bit) each, rows or columns
uint32_t MappingCode(const int column[3], const int sign[3], bool transposed)
{
    uint32_t code = transposed ? 1u << 9 : 0u;

    for (int a = 0; a < 3; a++)
        code |= (uint32_t(column[a]) | (sign[a] < 0 ? 4u : 0u)) << (3 * a);

    return code;
}

} // namespace

struct Finder::Impl
{
    Settings settings;
    const std::function<std::string(Addr)>* describe = nullptr;

    History history;
    Event events[64];
    uint32_t eventSeq = 0;

    Phase phase = Phase::Idle;
    std::string reason;
    std::vector<LogLine> log;
    double now = 0.0;

    CandidateSet positions { Stream::Position };
    CandidateSet forwards { Stream::Forward };
    CandidateSet monitor { Stream::Position };
    std::vector<std::unique_ptr<Probe>> probes;
    bool probesFromScan = false;

    struct Winner
    {
        Addr address = 0;
        Pattern pattern;
        double leadMs = 0.0; // median lead time
    } winner;

    // scan
    ScanJob job;
    bool jobPending = false;
    uint64_t scanScanned = 0, scanTotal = 0;
    uint64_t checkFrames = 0;
    double nextReportMs = 0.0;

    // timing check of a found orientation: the values the layout took, read every tick
    struct Timing
    {
        struct Seen
        {
            double time;
            double v[3];
        };

        Layout layout;
        Seen position[8] {};
        Seen forward[8] {};
        int positionPos = 0, positionCount = 0, forwardPos = 0, forwardCount = 0;
        bool hasLast = false;
        double lastPosition[3] {};
        float lastForward[3] {};
        uint32_t measured = 0, together = 0;
        LeadTimes positionLead, forwardLead;
    } timing;
    std::vector<Addr> rejectedOrientations; // failed the timing check
    int timingRejects = 0;

    // found
    Layout layout;
    bool hasSample = false;
    uint64_t lastSampleHash = 0;
    uint32_t sampleFailures = 0;
    uint32_t inactiveFrames = 0;
    bool everActive = false;
    uint64_t samplesTotal = 0, tornTotal = 0;

    // retries
    int attempts = 0;
    double retryAt = 0.0;
    std::vector<Addr> banned;

    // ------------------------------------------------------------------------------------------ helpers
    void Log(int level, std::string text)
    {
        if (log.size() < 2000)
            log.push_back({ level, "Game camera search: " + text });
    }

    std::string Describe(Addr address) const
    {
        if (describe != nullptr && *describe)
            return (*describe)(address);

        return Hex(address);
    }

    Event* FindEvent(uint32_t seq)
    {
        Event& e = events[seq % 64];
        return seq != 0 && e.seq == seq ? &e : nullptr;
    }

    void Evaluate(Event& e)
    {
        if (e.evaluated)
            return;

        e.evaluated = true;

        for (int s = 0; s < 2; s++)
        {
            e.usable[s] = false;
            double minStep = std::numeric_limits<double>::infinity();
            double eps = 0.0;
            bool ok = history.Has(e.newest - 1);

            for (uint64_t f = e.newest; ok && f <= e.newest + 3; f++)
            {
                ok = history.Moving(f, Stream(s));

                if (ok)
                {
                    minStep = std::min(minStep, history.Step(f, Stream(s)));
                    eps = std::max(eps, history.Eps(f, Stream(s)));
                }
            }

            if (!ok)
                continue;

            e.usable[s] = true;
            e.tolerance[s] = 0.25 * minStep + 4.0 * eps;
            e.eps[s] = 4.0 * eps;
        }
    }

    // Which render-time camera (frames from the event's newest one) a value is: -1 .. 3, or kNone
    int Classify(const Event& e, Stream s, const double value[3], double extraEps, bool& exact) const
    {
        int best = kNone;
        double bestDistance = std::numeric_limits<double>::infinity();

        for (int d = -1; d <= 3; d++)
        {
            const uint64_t f = e.newest + uint64_t(int64_t(d));

            if (!history.Has(f))
                continue;

            double v[3];
            history.Vec(f, s, v);
            const double distance = Dist(value, v);

            if (distance < bestDistance)
            {
                bestDistance = distance;
                best = d;
            }
        }

        exact = bestDistance <= e.eps[int(s)] + extraEps;
        return bestDistance <= e.tolerance[int(s)] + extraEps ? best : kNone;
    }

    static double ExtraEps(const Pattern& pattern) { return pattern.type == Scalar::Fixed17 ? kFixedScale : 0.0; }

    // A value that is exactly frame m's, rounding of the stored type aside
    bool ExactlyFrame(uint64_t m, Stream s, const Pattern& pattern, const double value[3]) const
    {
        double frame[3];
        history.Vec(m, s, frame);
        return Dist(value, frame) <= 4.0 * history.Eps(m, s) + ExtraEps(pattern);
    }

    // ------------------------------------------------------------------------------------------ candidates
    size_t AddHits(CandidateSet& set, const std::vector<Hit>& hits)
    {
        std::vector<Candidate> fresh;

        for (const auto& hit : hits)
        {
            if (std::find(banned.begin(), banned.end(), hit.address) != banned.end())
                continue;

            auto it = std::lower_bound(set.items.begin(), set.items.end(), hit.address,
                                       [](const Candidate& c, Addr a) { return c.address < a; });
            bool known = false;

            for (; it != set.items.end() && it->address == hit.address && !known; ++it)
                known = it->pattern == hit.pattern && it->sign == hit.sign;

            if (known)
                continue;

            // The scan pauses at the limit, only the last chunk before that can go over it
            if (set.items.size() + fresh.size() >= settings.maxCandidates + kChunkOverflow)
            {
                set.droppedFull++;
                continue;
            }

            Candidate c;
            c.address = hit.address;
            c.pattern = hit.pattern;
            c.sign = hit.sign;
            fresh.push_back(std::move(c));
        }

        if (fresh.empty())
            return 0;

        const size_t added = fresh.size();
        std::sort(fresh.begin(), fresh.end(),
                  [](const Candidate& a, const Candidate& b) { return a.address < b.address; });
        const size_t middle = set.items.size();

        for (auto& c : fresh)
            set.items.push_back(std::move(c));

        std::inplace_merge(set.items.begin(), set.items.begin() + ptrdiff_t(middle), set.items.end(),
                           [](const Candidate& a, const Candidate& b) { return a.address < b.address; });
        set.added += added;
        return added;
    }

    // Reads the candidates [first, last) of a set, the ones close together with one copy. fn(candidate, bytes) gets
    // nullptr for a candidate that can't be read
    template <typename Fn> void ReadCandidates(const Mem& mem, CandidateSet& set, size_t first, size_t last, Fn&& fn)
    {
        uint8_t block[kBlock + 64];
        size_t i = first;

        while (i < last)
        {
            const Addr start = set.items[i].address;
            Addr end = start + set.items[i].pattern.Span();
            size_t j = i + 1;

            while (j < last && set.items[j].address + set.items[j].pattern.Span() - start <= kBlock)
            {
                end = std::max(end, set.items[j].address + set.items[j].pattern.Span());
                j++;
            }

            const bool blockRead = mem.Read(start, block, size_t(end - start));

            for (size_t k = i; k < j; k++)
            {
                Candidate& c = set.items[k];
                uint8_t single[64];
                const uint8_t* bytes = nullptr;

                if (blockRead)
                    bytes = block + (c.address - start);
                else if (mem.Read(c.address, single, c.pattern.Span()))
                    bytes = single;

                fn(c, bytes);
            }

            i = j;
        }
    }

    void Snapshot(const Mem& mem, CandidateSet& set, uint32_t seq, uint64_t n)
    {
        if (set.items.empty() || !history.Has(n))
            return;

        double reference[3];
        history.Vec(n, set.stream, reference);

        ReadCandidates(mem, set, 0, set.items.size(),
                       [&](Candidate& c, const uint8_t* bytes)
                       {
                           if (bytes == nullptr)
                           {
                               c.readFailures = uint8_t(std::min(c.readFailures + 1, 255));
                               return;
                           }

                           c.readFailures = 0;
                           Pending p;
                           p.event = seq;
                           double v[3];

                           if (Decode(c.pattern, bytes, v))
                           {
                               for (int a = 0; a < 3; a++)
                                   p.diff[a] = float(c.sign * v[a] - reference[a]);
                           }
                           else
                           {
                               p.diff[0] = p.diff[1] = p.diff[2] = std::numeric_limits<float>::infinity();
                           }

                           if (c.pendingCount == 10)
                           {
                               std::memmove(c.pending, c.pending + 1, sizeof(Pending) * 9);
                               c.pendingCount = 9;
                           }

                           c.pending[c.pendingCount++] = p;
                       });
    }

    // Classifies the reads whose following frames are known
    void Resolve(CandidateSet& set)
    {
        const int s = int(set.stream);

        for (auto& c : set.items)
        {
            uint8_t keep = 0;

            for (uint8_t i = 0; i < c.pendingCount; i++)
            {
                const Pending p = c.pending[i];
                Event* e = FindEvent(p.event);

                if (e == nullptr || !history.Has(e->newest))
                    continue;

                if (e->newest + 3 > history.Newest())
                {
                    c.pending[keep++] = p;
                    continue;
                }

                Evaluate(*e);

                if (!e->usable[s])
                    continue;

                double reference[3], value[3];
                history.Vec(e->newest, set.stream, reference);

                for (int a = 0; a < 3; a++)
                    value[a] = reference[a] + double(p.diff[a]);

                bool exact = false;
                const int d = Classify(*e, set.stream, value, ExtraEps(c.pattern), exact);
                ArrivalStats& stats = c.stats;
                stats.events++;

                if (d >= 0 && d <= 3)
                    stats.later[d]++;
                else if (d == -1)
                    stats.previous++;
                else
                    stats.none++;

                const bool held = d >= 0 && d <= 3 && exact;

                if (held)
                    stats.held++;

                c.recentMiss = (c.recentMiss << 1) | (held ? 0u : 1u);
                c.recentCount = uint8_t(std::min(c.recentCount + 1, 64));
            }

            c.pendingCount = keep;
        }
    }

    void Prune(CandidateSet& set)
    {
        auto drop = [&](const Candidate& c)
        {
            if (c.readFailures >= 3)
            {
                set.droppedUnreadable++;
                return true;
            }

            const uint32_t events = c.stats.events;

            if (events >= settings.noneEvents && c.stats.HeldShare() < settings.noneShare)
            {
                set.droppedNone++;
                return true;
            }

            if (events >= settings.exactEvents && c.stats.HeldShare() < settings.minExactShare)
            {
                set.droppedInexact++;
                return true;
            }

            // A copy that takes the camera's value about when the renderer gets it, or after that
            if (c.LeadCount() >= settings.leadFrames && c.Lead(0.9) < settings.minLowLeadMs)
            {
                set.droppedLate++;
                const double median = c.Lead(0.5);

                if (set.late.size() < 3 || median > set.late.back().median)
                {
                    set.late.push_back({ median, CandidateLine(c) });
                    std::sort(set.late.begin(), set.late.end(),
                              [](const Dropped& x, const Dropped& y) { return x.median > y.median; });

                    if (set.late.size() > 3)
                        set.late.pop_back();
                }

                return true;
            }

            return false;
        };

        set.items.erase(std::remove_if(set.items.begin(), set.items.end(), drop), set.items.end());

        if (set.fastCursor >= set.items.size())
            set.fastCursor = 0;
    }

    // A copy of the camera: holds the arriving camera exactly on nearly every moving frame
    bool Eligible(const Candidate& c, uint32_t minEvents) const
    {
        return c.stats.events >= minEvents && c.stats.HeldShare() >= settings.acceptShare;
    }

    bool EarlyEnough(const Candidate& c) const
    {
        return c.LeadCount() >= settings.leadFrames && c.Lead(0.5) >= settings.minLeadMs &&
               c.Lead(0.1) >= settings.minLowLeadMs;
    }

    // Reads the candidates every tick, for the times their values show up; when there are more than fastCandidates,
    // that many per tick in turns
    void FastSample(const Mem& mem, CandidateSet& set)
    {
        const uint64_t n = history.Newest();

        if (set.items.empty() || !history.Has(n))
            return;

        double reference[3];
        history.Vec(n, set.stream, reference);

        auto sample = [&](Candidate& c, const uint8_t* bytes)
        {
            if (bytes == nullptr)
                return;

            if (!c.fast)
                c.fast = std::make_unique<Fast>();

            Fast& f = *c.fast;
            const uint64_t hash = Hash(bytes, c.pattern.Span());

            if (f.hasLast && hash == f.lastHash)
                return;

            f.lastHash = hash;
            f.hasLast = true;

            double v[3];

            if (!Decode(c.pattern, bytes, v))
                return;

            for (double& component : v)
                component *= c.sign;

            Fast::Seen& seen = f.seen[f.seenPos];
            seen.time = now;
            seen.reference = n;

            for (int a = 0; a < 3; a++)
                seen.diff[a] = float(v[a] - reference[a]);

            f.seenPos = (f.seenPos + 1) % 8;
            f.seenCount = std::min(f.seenCount + 1, 8);

            // The value of a frame that has arrived already: it came after the render-time camera
            for (uint64_t m = n; m + 3 >= n && history.Has(m) && m > f.credited; m--)
            {
                if (history.Moving(m, set.stream) && ExactlyFrame(m, set.stream, c.pattern, v))
                {
                    f.credited = m;
                    f.lead.Add(history.At(m).time - now);
                    break;
                }
            }
        };

        const size_t count = set.items.size();

        if (count <= settings.fastCandidates)
        {
            ReadCandidates(mem, set, 0, count, sample);
            return;
        }

        const size_t first = set.fastCursor % count;
        const size_t last = std::min(count, first + settings.fastCandidates);
        ReadCandidates(mem, set, first, last, sample);
        const size_t wrapped = first + settings.fastCandidates - last;

        if (wrapped > 0)
            ReadCandidates(mem, set, 0, std::min(wrapped, first), sample);

        set.fastCursor = (first + settings.fastCandidates) % count;
    }

    // A render-time camera arrived: how long before it the candidates held it
    void CreditArrival(CandidateSet& set, uint64_t m)
    {
        if (!history.Moving(m, set.stream))
            return;

        for (auto& c : set.items)
        {
            if (!c.fast || c.fast->credited >= m)
                continue;

            Fast& f = *c.fast;
            double earliest = std::numeric_limits<double>::infinity();

            for (int i = 0; i < f.seenCount; i++)
            {
                const Fast::Seen& seen = f.seen[i];

                if (!history.Has(seen.reference))
                    continue;

                double reference[3], value[3];
                history.Vec(seen.reference, set.stream, reference);

                for (int a = 0; a < 3; a++)
                    value[a] = reference[a] + double(seen.diff[a]);

                if (ExactlyFrame(m, set.stream, c.pattern, value))
                    earliest = std::min(earliest, seen.time);
            }

            if (std::isfinite(earliest))
            {
                f.credited = m;
                f.lead.Add(history.At(m).time - earliest);
            }
        }
    }

    std::string LeadText(const Candidate& c) const
    {
        if (c.LeadCount() == 0)
            return "lead time not measured";

        return Fmt(
            "there %.1f ms before the render-time camera arrives (median; 10th percentile %.1f ms, 90th %.1f ms, "
            "%u frames)",
            c.Lead(0.5), c.Lead(0.1), c.Lead(0.9), c.LeadCount());
    }

    std::string CandidateLine(const Candidate& c) const
    {
        const ArrivalStats& s = c.stats;
        return Fmt("%s %s stride %u%s: holds the arriving camera exactly on %.0f%% of %u moving frames (the arriving "
                   "one %.0f%%, 1 later %.0f%%, 2-3 later %.0f%%, the one before %.0f%%, none %.0f%%); %s",
                   Describe(c.address).c_str(), ScalarName(c.pattern.type), unsigned(c.pattern.stride),
                   c.sign < 0 ? " negated" : "", s.HeldShare() * 100.0f, s.events, s.Share(s.later[0]) * 100.0f,
                   s.Share(s.later[1]) * 100.0f, s.Share(s.later[2] + s.later[3]) * 100.0f,
                   s.Share(s.previous) * 100.0f, s.Share(s.none) * 100.0f, LeadText(c).c_str());
    }

    // Copies of the camera first, then the one whose values show up earliest, then how often they hold the camera
    std::vector<size_t> Rank(const CandidateSet& set, uint32_t minEvents, bool eligibleOnly) const
    {
        std::vector<size_t> order;

        for (size_t i = 0; i < set.items.size(); i++)
            if (!eligibleOnly || Eligible(set.items[i], minEvents))
                order.push_back(i);

        auto key = [&](size_t i)
        {
            const Candidate& c = set.items[i];
            const bool timed = c.LeadCount() >= settings.leadFrames;
            return std::make_tuple(Eligible(c, minEvents) ? 1 : 0, timed ? c.Lead(0.5) : -1e9,
                                   timed ? c.Lead(0.1) : -1e9, c.stats.HeldShare());
        };

        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return key(a) > key(b); });
        return order;
    }

    void LogTop(const CandidateSet& set, uint32_t minEvents, int level, size_t count)
    {
        const auto order = Rank(set, minEvents, false);

        for (size_t i = 0; i < order.size() && i < count; i++)
            Log(level, Fmt("  #%zu %s%s", i + 1, Eligible(set.items[order[i]], minEvents) ? "[copy] " : "",
                           CandidateLine(set.items[order[i]]).c_str()));
    }

    // The best few candidates and the render-side copies dropped for coming too late, for a failed search
    void LogBest(const CandidateSet& set, uint32_t minEvents)
    {
        LogTop(set, minEvents, 2, 3);

        for (const auto& dropped : set.late)
            Log(2, Fmt("  render-side copy: %s", dropped.line.c_str()));
    }

    // ------------------------------------------------------------------------------------------ phases
    void StartScan(Stream stream)
    {
        job.id++;
        job.stream = stream;
        job.patterns.clear();

        if (stream == Stream::Position)
        {
            job.patterns = { { Scalar::F32, 4 }, { Scalar::F64, 8 }, { Scalar::Fixed17, 4 } };
            positions.Clear();
            phase = Phase::ScanPosition;
        }
        else
        {
            job.patterns = { { Scalar::F32, 4 }, { Scalar::F32, 12 }, { Scalar::F32, 16 } };

            if (winner.pattern.type == Scalar::F64)
            {
                job.patterns.push_back({ Scalar::F64, 8 });
                job.patterns.push_back({ Scalar::F64, 24 });
                job.patterns.push_back({ Scalar::F64, 32 });
            }

            forwards.Clear();
            phase = Phase::ScanOrientation;
        }

        jobPending = true;
        scanScanned = scanTotal = 0;
        checkFrames = 0;
        nextReportMs = now + 5000.0;
    }

    void Failure(const std::string& why)
    {
        attempts++;
        rejectedOrientations.clear();
        timingRejects = 0;
        positions.Clear();
        forwards.Clear();
        monitor.Clear();
        probes.clear();
        jobPending = false;
        job.id++;
        reason = why;

        if (attempts >= settings.maxAttempts)
        {
            phase = Phase::GaveUp;
            Log(2, Fmt("not found: %s; gave up after %d searches", why.c_str(), attempts));
            return;
        }

        const double backoff = settings.backoffMs[std::min(attempts - 1, 2)];
        retryAt = now + backoff;
        phase = Phase::Retry;
        Log(2, Fmt("not found: %s; search %d of %d, the next one in %.0f s", why.c_str(), attempts,
                   settings.maxAttempts, backoff / 1000.0));
    }

    void Lost(const std::string& why)
    {
        Log(2, Fmt("lost the camera: %s; %llu samples read, %llu torn reads dropped; searching again", why.c_str(),
                   (unsigned long long) samplesTotal, (unsigned long long) tornTotal));
        monitor.Clear();
        reason = why;
        StartScan(Stream::Position);
    }

    // Why no copy of the camera is worth following, from the best ones
    std::string NotEarly(const CandidateSet& set, const std::vector<size_t>& copies, const char* what)
    {
        double median = -1e9, low = 0.0;
        bool timed = false;

        for (const size_t i : copies)
        {
            const Candidate& c = set.items[i];

            if (c.LeadCount() >= settings.leadFrames && c.Lead(0.5) > median)
                median = c.Lead(0.5), low = c.Lead(0.1), timed = true;
        }

        if (!timed && !set.late.empty())
            return Fmt("the copies of the %s in memory are render-side ones, the earliest is there %.1f ms before the "
                       "render-time camera arrives (median), at least %.1f ms needed",
                       what, set.late.front().median, settings.minLeadMs);

        if (!timed)
            return Fmt("the lead time of the %zu copies of the %s could not be measured", copies.size(), what);

        return Fmt("no copy of the %s comes early enough: the earliest is there %.1f ms before the render-time camera "
                   "arrives (median; %.1f ms at the 10th percentile), at least %.1f ms (%.1f ms) needed",
                   what, median, low, settings.minLeadMs, settings.minLowLeadMs);
    }

    void DecidePositions()
    {
        if (positions.items.empty())
        {
            if (!positions.late.empty())
            {
                Log(2, "position check done, the best candidates:");
                LogBest(positions, settings.acceptEvents);
                Failure(NotEarly(positions, {}, "camera position"));
                return;
            }

            Failure(Fmt("none of the %llu places near the camera position holds the rendered camera exactly",
                        (unsigned long long) positions.added));
            return;
        }

        bool ready = checkFrames >= settings.decideFrames;

        if (!ready)
        {
            ready = true;

            // Every candidate is decided, and the copies have their lead times
            for (const auto& c : positions.items)
            {
                const bool copy = Eligible(c, settings.acceptEvents);

                if ((c.stats.events < settings.decideEvents && !copy) || (copy && c.LeadCount() < settings.leadFrames))
                    ready = false;
            }
        }

        if (!ready)
            return;

        const auto order = Rank(positions, settings.acceptEvents, true);
        Log(1, Fmt("position check done after %llu moving frames, %zu places left (%llu holding the camera rarely, "
                   "%llu not exactly, %llu render-side copies, %llu unreadable)",
                   (unsigned long long) checkFrames, positions.items.size(), (unsigned long long) positions.droppedNone,
                   (unsigned long long) positions.droppedInexact, (unsigned long long) positions.droppedLate,
                   (unsigned long long) positions.droppedUnreadable));
        LogTop(positions, settings.acceptEvents, 1, 16);

        if (order.empty())
        {
            Log(2, "position check done, the best candidates:");
            LogBest(positions, settings.acceptEvents);

            if (!positions.late.empty())
            {
                Failure(NotEarly(positions, {}, "camera position"));
                return;
            }

            const auto all = Rank(positions, settings.acceptEvents, false);
            Failure(
                Fmt("nothing in memory holds the rendered camera exactly on %.0f%% of the moving frames (best %.0f%%)",
                    settings.acceptShare * 100.0f, positions.items[all[0]].stats.HeldShare() * 100.0f));
            return;
        }

        size_t early = 0;

        for (const size_t i : order)
            if (EarlyEnough(positions.items[i]))
                early++;

        const Candidate& top = positions.items[order[0]];

        if (!EarlyEnough(top))
        {
            Log(2, Fmt("position check done, %zu copies of the camera position, the earliest ones:", order.size()));
            LogBest(positions, settings.acceptEvents);
            Failure(NotEarly(positions, order, "camera position"));
            return;
        }

        winner.address = top.address;
        winner.pattern = top.pattern;
        winner.leadMs = top.Lead(0.5);
        rejectedOrientations.clear();
        timingRejects = 0;

        Log(2, Fmt("camera position at %s (%s), holds the arriving camera exactly on %.0f%% of %u moving frames, %s; "
                   "%zu copies of the camera position, %zu early enough",
                   Describe(top.address).c_str(), ScalarName(top.pattern.type), top.stats.HeldShare() * 100.0f,
                   top.stats.events, LeadText(top).c_str(), order.size(), early));

        for (size_t i = 1; i < order.size() && i < 4; i++)
            Log(2, Fmt("  also: %s", CandidateLine(positions.items[order[i]]).c_str()));

        // The orientation is looked for next to the copies that take their values when the winner does
        std::vector<size_t> probeOrder;

        for (const size_t i : order)
            if (EarlyEnough(positions.items[i]) &&
                std::fabs(positions.items[i].Lead(0.5) - winner.leadMs) <= settings.sameFrameMs)
                probeOrder.push_back(i);

        StartProbes(positions, probeOrder, Stream::Position);
        probesFromScan = false;
    }

    void StartProbes(CandidateSet& set, const std::vector<size_t>& order, Stream stream)
    {
        probes.clear();

        for (size_t i = 0; i < order.size() && int(probes.size()) < settings.maxProbes; i++)
        {
            const Candidate& c = set.items[order[i]];
            auto probe = std::make_unique<Probe>();
            probe->anchor = c.address;
            probe->pattern = c.pattern;
            probe->sign = c.sign;
            probe->stream = stream;
            probe->base = (c.address - kNeighbourhood) & ~Addr(7);
            probe->rank = int(i);
            probes.push_back(std::move(probe));
        }

        phase = Phase::FindOrientation;
        checkFrames = 0;
    }

    void SnapshotProbe(const Mem& mem, Probe& probe, uint32_t seq)
    {
        Probe::Snap* slot = nullptr;

        for (int i = 0; i < 10 && slot == nullptr; i++)
            if (!probe.snaps[i].used)
                slot = &probe.snaps[i];

        if (slot == nullptr)
        {
            // The oldest one gives way
            slot = &probe.snaps[0];

            for (int i = 1; i < 10; i++)
                if (probe.snaps[i].event < slot->event)
                    slot = &probe.snaps[i];
        }

        slot->used = true;
        slot->event = seq;

        // The position and the orientation have to come from the same camera: a copy that the game wrote into
        // while it was taken differs from the next one, which is taken again
        uint8_t check[kProbeSize];

        if (mem.Read(probe.base, slot->bytes, kProbeSize))
        {
            for (int attempt = 0; attempt < 2; attempt++)
            {
                if (!mem.Read(probe.base, check, kProbeSize))
                    break;

                if (std::memcmp(check, slot->bytes, kProbeSize) == 0)
                {
                    std::fill(std::begin(slot->valid), std::end(slot->valid), true);
                    return;
                }

                std::memcpy(slot->bytes, check, kProbeSize);
            }

            slot->used = false;
            return;
        }

        // The neighbourhood crosses into memory that can't be read: piece by piece
        for (size_t b = 0; b < kProbeSize / 64; b++)
        {
            slot->valid[b] = mem.Read(probe.base + b * 64, slot->bytes + b * 64, 64) &&
                             mem.Read(probe.base + b * 64, check, 64) &&
                             std::memcmp(check, slot->bytes + b * 64, 64) == 0;
        }
    }

    // The frames (from the event's newest one) a probe's event can hold: the anchor's own when it was classified,
    // otherwise the arriving one and the 3 after it
    bool ProbeLeads(Probe& probe, const Probe::Snap& snap, const Event& e, int allowed[4], int& allowedCount)
    {
        allowedCount = 0;
        const size_t offset = size_t(probe.anchor - probe.base);

        if (!probe.Valid(snap, offset, probe.pattern.Span()))
            return false;

        const int s = int(probe.stream);

        if (e.usable[s])
        {
            double v[3];

            if (!Decode(probe.pattern, snap.bytes + offset, v))
                return false;

            for (double& component : v)
                component *= probe.sign;

            bool exact = false;
            const int d = Classify(e, probe.stream, v, ExtraEps(probe.pattern), exact);

            if (d < 0 || d > 3 || !exact)
                return false;

            allowed[allowedCount++] = d;
            return true;
        }

        for (int d = 0; d <= 3; d++)
            allowed[allowedCount++] = d;

        return true;
    }

    void ProcessProbe(Probe& probe, const Probe::Snap& snap, Event& e)
    {
        Evaluate(e);

        int allowed[4];
        int allowedCount = 0;

        if (!ProbeLeads(probe, snap, e, allowed, allowedCount))
            return;

        // Per axis and allowed lead: turning into and out of that frame, and the tolerance there
        bool turning[3][4] {};
        double tolerance[3][4] {};
        double axes[3][4][3] {};
        bool tested[3] {};

        for (int a = 0; a < 3; a++)
        {
            bool all = true;

            for (int i = 0; i < allowedCount; i++)
            {
                const int d = allowed[i];
                const uint64_t f = e.newest + uint64_t(d);

                if (!history.Has(f - 1) || !history.Has(f) || !history.Has(f + 1))
                {
                    all = false;
                    continue;
                }

                double previous[3], next[3];
                history.Axis(f - 1, a, previous);
                history.Axis(f, a, axes[a][d]);
                history.Axis(f + 1, a, next);
                const double change = std::min(Dist(axes[a][d], previous), Dist(next, axes[a][d]));
                turning[a][d] = change >= kTurnMin;
                tolerance[a][d] = 0.25 * change + kVectorEps;
                all = all && turning[a][d];
            }

            tested[a] = all;

            if (all)
                probe.axisEvents[a]++;
        }

        probe.events++;

        const Scalar types[2] = { Scalar::F32, Scalar::F64 };

        // Vectors
        for (const Scalar type : types)
        {
            const size_t es = ScalarSize(type);
            const uint8_t strides[3] = { uint8_t(es), uint8_t(3 * es), uint8_t(4 * es) };

            for (const uint8_t stride : strides)
            {
                const Pattern pattern { type, stride };

                for (size_t offset = 0; offset + pattern.Span() <= kProbeSize; offset += es)
                {
                    if (!probe.Valid(snap, offset, pattern.Span()))
                        continue;

                    double v[3];

                    if (!Decode(pattern, snap.bytes + offset, v))
                        continue;

                    const double length = Dot(v, v);

                    if (length < 0.98 || length > 1.02)
                        continue;

                    for (int a = 0; a < 3; a++)
                    {
                        if (!tested[a])
                            continue;

                        for (int signIndex = 0; signIndex < 2; signIndex++)
                        {
                            const double sign = signIndex == 0 ? 1.0 : -1.0;
                            bool match = false;

                            for (int i = 0; i < allowedCount && !match; i++)
                            {
                                const int d = allowed[i];
                                const double signed_[3] = { sign * v[0], sign * v[1], sign * v[2] };
                                match = Dist(signed_, axes[a][d]) <= tolerance[a][d];
                            }

                            if (match)
                                probe.vectors[VectorKey(offset, type, stride)].matched[a][signIndex]++;
                        }
                    }
                }
            }
        }

        // Quaternions, only on frames where the forward vector turned
        if (!tested[0])
            return;

        for (const Scalar type : types)
        {
            const size_t es = ScalarSize(type);

            for (size_t offset = 0; offset + 4 * es <= kProbeSize; offset += es)
            {
                if (!probe.Valid(snap, offset, 4 * es))
                    continue;

                double q[4];
                bool finite = true;

                for (int i = 0; i < 4; i++)
                {
                    q[i] = DecodeOne(type, snap.bytes + offset + size_t(i) * es);
                    finite = finite && std::isfinite(q[i]);
                }

                const double length = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];

                if (!finite || length < 0.98 || length > 1.02)
                    continue;

                for (int order = 0; order < 2; order++)
                {
                    const bool wFirst = order == 1;
                    double columns[3][3], rows[3][3];

                    if (wFirst)
                        QuaternionColumns(q[1], q[2], q[3], q[0], columns);
                    else
                        QuaternionColumns(q[0], q[1], q[2], q[3], columns);

                    Transpose(columns, rows);
                    bool voted = false;

                    for (int i = 0; i < allowedCount && !voted; i++)
                    {
                        const int d = allowed[i];
                        const uint64_t f = e.newest + uint64_t(d);

                        for (int t = 0; t < 2 && !voted; t++)
                        {
                            const auto& m = t == 1 ? rows : columns;
                            int column[3] { -1, -1, -1 };
                            int sign[3] {};

                            for (int a = 0; a < 3; a++)
                            {
                                double axis[3];
                                history.Axis(f, a, axis);
                                // Axes that didn't turn have to be exact, the turning ones get a quarter of the turn
                                const double limit = (turning[a][d] ? tolerance[a][d] : 0.0) + kQuaternionEps;

                                for (int j = 0; j < 3 && column[a] < 0; j++)
                                {
                                    for (int sg = 1; sg >= -1; sg -= 2)
                                    {
                                        const double v[3] = { sg * m[j][0], sg * m[j][1], sg * m[j][2] };

                                        if (Dist(v, axis) <= limit)
                                        {
                                            column[a] = j;
                                            sign[a] = sg;
                                            break;
                                        }
                                    }
                                }
                            }

                            if (column[0] < 0 || column[1] < 0 || column[2] < 0 || column[0] == column[1] ||
                                column[0] == column[2] || column[1] == column[2])
                                continue;

                            const uint32_t code = MappingCode(column, sign, t == 1);
                            auto& votes = probe.quaternions[QuaternionKey(offset, type, wFirst)].votes;
                            auto it = std::find_if(votes.begin(), votes.end(),
                                                   [code](const auto& v) { return v.first == code; });

                            if (it == votes.end())
                                votes.push_back({ code, 1 });
                            else
                                it->second++;

                            voted = true;
                        }
                    }
                }
            }
        }
    }

    // Handedness of the render-time basis: right x up along forward (+1) or against it (-1), 0 when unclear
    float Handedness() const
    {
        int positive = 0, negative = 0;

        for (uint64_t i = history.Newest(); history.Has(i) && i + 16 > history.Newest(); i--)
        {
            double f[3], r[3], u[3], c[3];
            history.Axis(i, 0, f);
            history.Axis(i, 1, r);
            history.Axis(i, 2, u);
            Cross(r, u, c);
            const double h = Dot(c, f);

            if (h > 0.9)
                positive++;
            else if (h < -0.9)
                negative++;
            else
                return 0.0f;
        }

        if (positive > 0 && negative == 0)
            return 1.0f;

        if (negative > 0 && positive == 0)
            return -1.0f;

        return 0.0f;
    }

    std::string ProbeSummary(const Probe& probe) const
    {
        std::string text = Fmt("next to %s: %u events, turning forward %u right %u up %u;", Hex(probe.anchor).c_str(),
                               probe.events, probe.axisEvents[0], probe.axisEvents[1], probe.axisEvents[2]);

        for (int a = 0; a < 3; a++)
        {
            uint32_t bestKey = 0, bestMatched = 0;
            int bestSign = 0;

            for (const auto& [key, stats] : probe.vectors)
                for (int s = 0; s < 2; s++)
                    if (stats.matched[a][s] > bestMatched)
                        bestMatched = stats.matched[a][s], bestKey = key, bestSign = s;

            if (bestMatched == 0)
            {
                text += Fmt(" %s: nothing;", AxisName(a));
                continue;
            }

            size_t offset;
            Pattern pattern;
            VectorFromKey(bestKey, offset, pattern);
            text += Fmt(" %s: best %s (%s, stride %u, sign %c) %u/%u;", AxisName(a),
                        Offset(int64_t(probe.base + offset) - int64_t(probe.anchor)).c_str(), ScalarName(pattern.type),
                        unsigned(pattern.stride), bestSign ? '-' : '+', bestMatched, probe.axisEvents[a]);
        }

        uint32_t bestVotes = 0;

        for (const auto& [key, stats] : probe.quaternions)
            for (const auto& vote : stats.votes)
                bestVotes = std::max(bestVotes, vote.second);

        text += Fmt(" quaternion: best %u/%u", bestVotes, probe.axisEvents[0]);
        return text;
    }

    bool Rejected(Addr address) const
    {
        return std::find(rejectedOrientations.begin(), rejectedOrientations.end(), address) !=
               rejectedOrientations.end();
    }

    // Whether the probe has found the orientation, into o
    bool EvaluateProbe(Probe& probe, Orientation& o)
    {
        struct Best
        {
            uint32_t key = 0;
            int sign = 0;
            uint32_t matched = 0;
        } best[3];

        for (const auto& [key, stats] : probe.vectors)
        {
            if (Rejected(probe.base + (key & 0xFFF)))
                continue;

            for (int a = 0; a < 3; a++)
                for (int s = 0; s < 2; s++)
                    if (stats.matched[a][s] > best[a].matched)
                        best[a] = { key, s, stats.matched[a][s] };
        }

        auto accepted = [&](int a, uint32_t minEvents)
        {
            return probe.axisEvents[a] >= minEvents &&
                   float(best[a].matched) >= settings.orientationShare * float(probe.axisEvents[a]);
        };

        const bool forwardOk = accepted(0, settings.orientationForwardEvents);
        const bool rightOk = accepted(1, settings.orientationAxisEvents) && best[1].key != best[0].key;
        const bool upOk = accepted(2, settings.orientationAxisEvents) && best[2].key != best[0].key &&
                          (!rightOk || best[2].key != best[1].key);

        if (forwardOk && (rightOk || upOk))
        {
            const float handedness = Handedness();

            if (rightOk && upOk)
            {
                o.derived = -1;
            }
            else if (handedness != 0.0f)
            {
                o.derived = rightOk ? 2 : 1;
                o.handedness = handedness;
            }
            else
            {
                return false;
            }

            o.kind = Orientation::Kind::Vectors;

            for (int a = 0; a < 3; a++)
            {
                if (a == o.derived)
                    continue;

                size_t offset;
                VectorFromKey(best[a].key, offset, o.axis[a].pattern);
                o.axis[a].present = true;
                o.axis[a].address = probe.base + offset;
                o.axis[a].sign = best[a].sign ? -1.0f : 1.0f;
            }

            return true;
        }

        if (probe.axisEvents[0] >= settings.orientationForwardEvents)
        {
            uint32_t bestKey = 0, bestCode = 0, bestVotes = 0;

            for (const auto& [key, stats] : probe.quaternions)
            {
                if (Rejected(probe.base + (key & 0xFFF)))
                    continue;

                for (const auto& vote : stats.votes)
                    if (vote.second > bestVotes)
                        bestKey = key, bestCode = vote.first, bestVotes = vote.second;
            }

            if (float(bestVotes) >= settings.orientationShare * float(probe.axisEvents[0]))
            {
                o.kind = Orientation::Kind::Quaternion;
                o.quaternion = probe.base + (bestKey & 0xFFF);
                o.quaternionType = Scalar((bestKey >> 12) & 0xF);
                o.wFirst = (bestKey >> 16) & 1;
                o.transposed = (bestCode >> 9) & 1;

                for (int a = 0; a < 3; a++)
                {
                    const uint32_t part = (bestCode >> (3 * a)) & 7;
                    o.column[a] = uint8_t(part & 3);
                    o.columnSign[a] = (part & 4) ? -1.0f : 1.0f;
                }

                return true;
            }
        }

        // A forward vector without a second axis yet may only lack turns around the other axes
        const uint32_t giveUp = settings.orientationGiveUpEvents;

        if (probe.axisEvents[0] >= giveUp &&
            (!forwardOk || (probe.axisEvents[1] >= giveUp / 2 && probe.axisEvents[2] >= giveUp / 2) ||
             probe.axisEvents[0] >= 4 * giveUp))
            probe.failed = true;

        return false;
    }

    void ResolveProbes()
    {
        for (auto& probe : probes)
        {
            for (int i = 0; i < 10; i++)
            {
                Probe::Snap& snap = probe->snaps[i];

                if (!snap.used)
                    continue;

                Event* e = FindEvent(snap.event);

                if (e == nullptr || !history.Has(e->newest))
                {
                    snap.used = false;
                    continue;
                }

                // One frame more than the positions: the turn out of the frame counts too
                if (e->newest + 4 > history.Newest())
                    continue;

                ProcessProbe(*probe, snap, *e);
                snap.used = false;
            }
        }

        for (auto& probe : probes)
        {
            if (probe->failed)
                continue;

            Orientation o;

            if (EvaluateProbe(*probe, o))
            {
                FoundLayout(*probe, o);
                return;
            }
        }

        if (std::all_of(probes.begin(), probes.end(), [](const auto& p) { return p->failed; }))
            ProbesFailed();
    }

    void ProbesFailed()
    {
        for (const auto& probe : probes)
            Log(1, ProbeSummary(*probe));

        probes.clear();

        if (probesFromScan)
        {
            Failure("no orientation found next to the camera's forward vector");
            return;
        }

        Log(2, "no orientation next to the camera position, scanning memory for the forward vector");
        // The neighbourhood copies hold the orientation, they go before the scan could find them
        StartScan(Stream::Forward);
    }

    void FoundLayout(const Probe& probe, const Orientation& o)
    {
        Layout found;
        found.position = winner.address;
        found.positionPattern = winner.pattern;
        found.orientation = o;
        found.leadMs = winner.leadMs;

        if (probe.stream == Stream::Forward && o.kind == Orientation::Kind::Vectors && o.derived != 0)
        {
            // The scanned forward vector is the anchor, whatever the neighbourhood search picked
            found.orientation.axis[0].address = probe.anchor;
            found.orientation.axis[0].pattern = probe.pattern;
            found.orientation.axis[0].sign = float(probe.sign);
        }

        Log(1, ProbeSummary(probe));
        Log(2, Fmt("orientation found, %s; position at %s (%s); checking that it changes together with the position",
                   DescribeOrientation(found.orientation, found.position).c_str(), Describe(found.position).c_str(),
                   ScalarName(found.positionPattern.type)));

        if (found.orientation.kind == Orientation::Kind::Vectors)
        {
            for (int a = 0; a < 3; a++)
                if (a != found.orientation.derived)
                    Log(2, Fmt("  %s at %s", AxisName(a), Describe(found.orientation.axis[a].address).c_str()));
        }
        else
        {
            Log(2, Fmt("  quaternion at %s", Describe(found.orientation.quaternion).c_str()));
        }

        // The probes stay, the search there goes on if the timing doesn't fit
        positions.Clear();
        forwards.Clear();
        timing = Timing();
        timing.layout = found;
        phase = Phase::CheckTiming;
        checkFrames = 0;
    }

    // Every tick of the timing check: when the position and the orientation take new values
    void TimingTick(const Mem& mem)
    {
        Sample sample;
        uint64_t hash = 0;
        bool torn = false;

        if (!ReadLayout(mem, timing.layout, sample, hash, torn))
            return;

        Timing& t = timing;

        if (!t.hasLast || std::memcmp(t.lastPosition, sample.position, sizeof(t.lastPosition)) != 0)
        {
            Timing::Seen& seen = t.position[t.positionPos];
            seen.time = now;
            std::memcpy(seen.v, sample.position, sizeof(seen.v));
            t.positionPos = (t.positionPos + 1) % 8;
            t.positionCount = std::min(t.positionCount + 1, 8);
        }

        if (!t.hasLast || std::memcmp(t.lastForward, sample.forward, sizeof(t.lastForward)) != 0)
        {
            Timing::Seen& seen = t.forward[t.forwardPos];
            seen.time = now;

            for (int a = 0; a < 3; a++)
                seen.v[a] = sample.forward[a];

            t.forwardPos = (t.forwardPos + 1) % 8;
            t.forwardCount = std::min(t.forwardCount + 1, 8);
        }

        t.hasLast = true;
        std::memcpy(t.lastPosition, sample.position, sizeof(t.lastPosition));
        std::memcpy(t.lastForward, sample.forward, sizeof(t.lastForward));
    }

    // A render-time camera arrived during the timing check: when the position and the forward vector took its values
    void TimingFrame(uint64_t m)
    {
        if (!history.Moving(m, Stream::Position) || !history.Moving(m, Stream::Forward))
            return;

        Timing& t = timing;
        double frame[3];
        history.Axis(m, 0, frame);
        const double forwardTolerance = 0.25 * history.Step(m, Stream::Forward) + kQuaternionEps;
        double positionAt = std::numeric_limits<double>::infinity();
        double forwardAt = std::numeric_limits<double>::infinity();

        for (int i = 0; i < t.positionCount; i++)
            if (ExactlyFrame(m, Stream::Position, t.layout.positionPattern, t.position[i].v))
                positionAt = std::min(positionAt, t.position[i].time);

        for (int i = 0; i < t.forwardCount; i++)
            if (Dist(t.forward[i].v, frame) <= forwardTolerance)
                forwardAt = std::min(forwardAt, t.forward[i].time);

        const bool hasPosition = std::isfinite(positionAt), hasForward = std::isfinite(forwardAt);

        if (!hasPosition && !hasForward)
            return;

        const double arrival = history.At(m).time;
        t.measured++;

        if (hasPosition)
            t.positionLead.Add(arrival - positionAt);

        if (hasForward)
            t.forwardLead.Add(arrival - forwardAt);

        if (hasPosition && hasForward && std::fabs(positionAt - forwardAt) <= settings.sameFrameMs)
            t.together++;

        if (t.measured < settings.timingFrames)
            return;

        const float share = float(t.together) / float(t.measured);
        const std::string summary =
            Fmt("together on %.0f%% of %u turning frames; position there %.1f ms before the render-time camera "
                "arrives, orientation %.1f ms (medians)",
                share * 100.0f, t.measured, t.positionLead.Percentile(0.5), t.forwardLead.Percentile(0.5));

        if (share >= settings.timingShare)
        {
            Log(2, Fmt("the orientation changes together with the position: %s", summary.c_str()));
            layout = t.layout;
            probes.clear();
            EnterFound();
            return;
        }

        RejectTiming(summary);
    }

    void RejectTiming(const std::string& summary)
    {
        const Orientation& o = timing.layout.orientation;

        if (o.kind == Orientation::Kind::Quaternion)
        {
            rejectedOrientations.push_back(o.quaternion);
        }
        else
        {
            for (const auto& axis : o.axis)
                if (axis.present)
                    rejectedOrientations.push_back(axis.address);
        }

        timingRejects++;
        Log(2, Fmt("the orientation doesn't change together with the position (%s), looking further", summary.c_str()));
        checkFrames = 0;

        if (timingRejects >= settings.maxTimingRejects || probes.empty())
        {
            ProbesFailed();
            return;
        }

        phase = Phase::FindOrientation;
    }

    void EnterFound()
    {
        phase = Phase::Found;
        reason.clear();
        hasSample = false;
        sampleFailures = 0;
        inactiveFrames = 0;
        everActive = false;
        samplesTotal = tornTotal = 0;
        monitor.Clear();

        Candidate c;
        c.address = layout.position;
        c.pattern = layout.positionPattern;
        monitor.items.push_back(std::move(c));
        nextReportMs = now + 10000.0;
    }

    void DecideForwards()
    {
        if (forwards.items.empty())
        {
            if (!forwards.late.empty())
            {
                Log(2, "forward vector check done, the best candidates:");
                LogBest(forwards, settings.forwardAcceptEvents);
            }

            Failure(Fmt("none of the %llu places near the camera's forward vector holds the rendered one together with "
                        "the position",
                        (unsigned long long) forwards.added));
            return;
        }

        bool ready = checkFrames >= settings.decideFrames;

        if (!ready)
        {
            ready = true;

            for (const auto& c : forwards.items)
            {
                const bool copy = Eligible(c, settings.forwardAcceptEvents);

                if ((c.stats.events < settings.decideEvents && !copy) || (copy && c.LeadCount() < settings.leadFrames))
                    ready = false;
            }
        }

        if (!ready)
            return;

        // The copies that take their values when the position does, the closest first
        std::vector<size_t> order;

        for (const size_t i : Rank(forwards, settings.forwardAcceptEvents, true))
        {
            const Candidate& c = forwards.items[i];

            if (c.LeadCount() >= settings.leadFrames && std::fabs(c.Lead(0.5) - winner.leadMs) <= settings.sameFrameMs)
                order.push_back(i);
            else
                Log(1, Fmt("forward vector at %s takes its values at another time than the position (%s)",
                           Hex(c.address).c_str(), LeadText(c).c_str()));
        }

        auto distance = [&](size_t i) { return std::fabs(forwards.items[i].Lead(0.5) - winner.leadMs); };
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return distance(a) < distance(b); });

        Log(1, Fmt("forward vector check done after %llu turning frames, %zu places left",
                   (unsigned long long) checkFrames, forwards.items.size()));
        LogTop(forwards, settings.forwardAcceptEvents, 1, 16);

        if (order.empty())
        {
            Log(2, Fmt("forward vector check done, none changes together with the position (%.1f ms before the "
                       "render-time camera arrives); the best candidates:",
                       winner.leadMs));
            LogBest(forwards, settings.forwardAcceptEvents);
            Failure("nothing in memory turns together with the camera position");
            return;
        }

        const Candidate& top = forwards.items[order[0]];
        Log(2, Fmt("forward vector at %s (%s stride %u%s), holds the arriving camera exactly on %.0f%% of %u turning "
                   "frames, %s",
                   Describe(top.address).c_str(), ScalarName(top.pattern.type), unsigned(top.pattern.stride),
                   top.sign < 0 ? ", negated" : "", top.stats.HeldShare() * 100.0f, top.stats.events,
                   LeadText(top).c_str()));

        StartProbes(forwards, order, Stream::Forward);
        probesFromScan = true;
    }

    std::vector<CandidateSet*> ActiveSets()
    {
        switch (phase)
        {
        case Phase::ScanPosition:
        case Phase::CheckPositions:
            return { &positions };
        case Phase::ScanOrientation:
        case Phase::CheckOrientations:
            return { &forwards };
        case Phase::Found:
            return { &monitor };
        default:
            return {};
        }
    }

    void TakeSnapshot(const Mem& mem)
    {
        const uint64_t n = history.Newest();

        if (!history.Has(n))
            return;

        eventSeq = eventSeq + 1 == 0 ? 1 : eventSeq + 1;
        Event& e = events[eventSeq % 64];
        e = Event();
        e.seq = eventSeq;
        e.newest = n;

        for (CandidateSet* set : ActiveSets())
            Snapshot(mem, *set, eventSeq, n);

        if (phase == Phase::FindOrientation)
            for (auto& probe : probes)
                SnapshotProbe(mem, *probe, eventSeq);
    }

    void ResolveAll()
    {
        switch (phase)
        {
        case Phase::ScanPosition:
        case Phase::CheckPositions:
            Resolve(positions);
            Prune(positions);
            break;
        case Phase::ScanOrientation:
        case Phase::CheckOrientations:
            Resolve(forwards);
            Prune(forwards);
            break;
        case Phase::FindOrientation:
            ResolveProbes();
            break;
        case Phase::Found:
        {
            Resolve(monitor);

            if (monitor.items.empty())
                break;

            const Candidate& c = monitor.items[0];
            const uint32_t window = std::min<uint32_t>(c.recentCount, settings.lostWindow);
            const uint64_t mask = window >= 64 ? ~0ull : ((1ull << window) - 1);
            const int missed = PopCount(c.recentMiss & mask);

            if (window >= settings.lostMinEvents && float(missed) >= settings.lostShare * float(window))
                Lost(Fmt("its position didn't hold the arriving camera on %d of the last %u moving frames", missed,
                         window));

            break;
        }
        default:
            break;
        }
    }

    void Report()
    {
        if (now < nextReportMs)
            return;

        if (phase == Phase::Found)
        {
            nextReportMs = now + 10000.0;

            if (!monitor.items.empty())
                Log(1, Fmt("found camera: %llu samples, %llu torn reads dropped; %s", (unsigned long long) samplesTotal,
                           (unsigned long long) tornTotal, CandidateLine(monitor.items[0]).c_str()));

            return;
        }

        nextReportMs = now + 5000.0;
        CandidateSet* set = nullptr;
        uint32_t minEvents = settings.acceptEvents;

        if (phase == Phase::ScanPosition || phase == Phase::CheckPositions)
            set = &positions;
        else if (phase == Phase::ScanOrientation || phase == Phase::CheckOrientations)
            set = &forwards, minEvents = settings.forwardAcceptEvents;

        if (set != nullptr)
        {
            Log(1, Fmt("%s: %zu places (%llu found, %llu dropped holding the camera rarely, %llu not exactly, %llu "
                       "render-side copies, %llu unreadable, %llu over the limit), scan %.0f%%",
                       PhaseName(phase), set->items.size(), (unsigned long long) set->added,
                       (unsigned long long) set->droppedNone, (unsigned long long) set->droppedInexact,
                       (unsigned long long) set->droppedLate, (unsigned long long) set->droppedUnreadable,
                       (unsigned long long) set->droppedFull,
                       scanTotal ? 100.0 * double(scanScanned) / double(scanTotal) : 0.0));
            LogTop(*set, minEvents, 1, 3);
        }
        else if (phase == Phase::FindOrientation)
        {
            for (const auto& probe : probes)
                Log(0, ProbeSummary(*probe));
        }
        else if (phase == Phase::CheckTiming)
        {
            Log(1, Fmt("timing check: %u turning frames measured, %u together", timing.measured, timing.together));
        }
    }
};

Finder::Finder(Settings settings) : impl(std::make_unique<Impl>())
{
    impl->settings = settings;
    impl->describe = &describe;
}

Finder::~Finder() = default;

void Finder::OnRendered(const Mem& mem, const RenderCamera& camera, double timeMs, bool snapshot, bool sourceActive)
{
    Impl& d = *impl;
    d.now = std::max(d.now, timeMs);

    // Frames this far apart (a pause, a loading hitch) are not one step of movement
    const uint64_t previous = d.history.Newest();

    if (d.history.Has(previous) && timeMs - d.history.At(previous).time > 250.0 &&
        std::memcmp(&d.history.At(previous).camera, &camera, sizeof(camera)) != 0)
        d.history.Restart();

    if (!d.history.Add(camera, timeMs))
        return;

    const uint64_t m = d.history.Newest();

    for (CandidateSet* set : d.ActiveSets())
        d.CreditArrival(*set, m);

    const bool moving = d.history.Moving(m, Stream::Position);
    const bool turning = d.history.Moving(m, Stream::Forward);

    if ((d.phase == Phase::CheckPositions && moving) || (d.phase == Phase::CheckOrientations && turning) ||
        (d.phase == Phase::FindOrientation && turning) || (d.phase == Phase::CheckTiming && turning))
        d.checkFrames++;

    if (d.phase == Phase::CheckTiming)
    {
        d.TimingFrame(m);

        if (d.phase != Phase::CheckTiming)
            return;
    }

    if (d.phase == Phase::Found)
    {
        if (sourceActive)
        {
            if (!d.everActive)
                d.attempts = 0;

            d.everActive = true;
            d.inactiveFrames = 0;
        }
        else if (moving || turning)
        {
            d.inactiveFrames++;

            if (d.inactiveFrames >= d.settings.inactiveFrames)
            {
                // The position holds the camera (otherwise it would have been lost), the samples as a whole don't
                const float held = d.monitor.items.empty() ? 0.0f : d.monitor.items[0].stats.HeldShare();
                d.banned.push_back(d.layout.position);
                d.Failure(Fmt("the camera found at %s holds the arriving camera's position exactly on %.0f%% of the "
                              "moving frames, but its samples don't match the rendered frames well enough to be used",
                              Hex(d.layout.position).c_str(), held * 100.0f));
                return;
            }
        }
    }

    if (snapshot)
        d.TakeSnapshot(mem);

    d.ResolveAll();
}

void Finder::Tick(const Mem& mem, double nowMs, std::vector<Sample>& samples)
{
    Impl& d = *impl;
    d.now = std::max(d.now, nowMs);

    switch (d.phase)
    {
    case Phase::Idle:
        if (d.history.Has(d.history.Newest()))
        {
            d.Log(2, "searching memory for the camera position");
            d.StartScan(Stream::Position);
        }
        break;
    case Phase::Retry:
        if (d.now >= d.retryAt)
        {
            d.Log(2, Fmt("searching again, search %d of %d", d.attempts + 1, d.settings.maxAttempts));
            d.StartScan(Stream::Position);
        }
        break;
    case Phase::CheckPositions:
        d.DecidePositions();
        break;
    case Phase::CheckOrientations:
        d.DecideForwards();
        break;
    case Phase::CheckTiming:
        d.TimingTick(mem);
        break;
    case Phase::Found:
    {
        Sample sample;
        uint64_t hash = 0;
        bool torn = false;

        if (ReadLayout(mem, d.layout, sample, hash, torn))
        {
            d.sampleFailures = 0;

            if (!d.hasSample || hash != d.lastSampleHash)
            {
                sample.hash = hash;
                d.hasSample = true;
                d.lastSampleHash = hash;
                d.samplesTotal++;
                samples.push_back(sample);
            }
        }
        else if (torn)
        {
            d.tornTotal++;
        }
        else if (++d.sampleFailures >= d.settings.lostReadFailures)
        {
            d.Lost("the camera can't be read any more");
        }
        break;
    }
    default:
        break;
    }

    for (CandidateSet* set : d.ActiveSets())
        d.FastSample(mem, *set);

    d.Report();
}

bool Finder::FastTicks() const
{
    const Impl& d = *impl;

    if (d.phase == Phase::Found || d.phase == Phase::CheckTiming)
        return true;

    const CandidateSet* set = nullptr;

    if (d.phase == Phase::ScanPosition || d.phase == Phase::CheckPositions)
        set = &d.positions;
    else if (d.phase == Phase::ScanOrientation || d.phase == Phase::CheckOrientations)
        set = &d.forwards;

    return set != nullptr && !set->items.empty();
}

bool Finder::TakeScanJob(ScanJob& job)
{
    if (!impl->jobPending)
        return false;

    impl->jobPending = false;
    job = impl->job;
    return true;
}

bool Finder::ScanActive(uint32_t id) const
{
    return id == impl->job.id && (impl->phase == Phase::ScanPosition || impl->phase == Phase::ScanOrientation);
}

Target Finder::ScanTarget(uint32_t id) const
{
    const Impl& d = *impl;
    Target target;

    if (!ScanActive(id))
        return target;

    const Stream stream = d.job.stream;
    const uint64_t n = d.history.Newest();

    // A still camera tells nothing: everything that holds it looks the same
    if (!d.history.Moving(n, stream) || !d.history.Moving(n - 1, stream))
        return target;

    // Covers a copy a few frames ahead of the newest render-time camera
    double largest = 0.0;

    for (uint64_t i = n; d.history.Has(i) && i + 8 > n; i--)
        largest = std::max(largest, d.history.Step(i, stream));

    target.valid = true;
    target.stream = stream;
    d.history.Vec(n, stream, target.center);
    target.radius = 4.0 * largest + (stream == Stream::Position ? 16.0 * d.history.Eps(n, stream) : 1e-4);
    return target;
}

size_t Finder::ScanRoom(uint32_t id) const
{
    if (!ScanActive(id))
        return 0;

    const CandidateSet& set = impl->job.stream == Stream::Position ? impl->positions : impl->forwards;
    return set.items.size() >= impl->settings.maxCandidates ? 0 : impl->settings.maxCandidates - set.items.size();
}

void Finder::ScanHits(uint32_t id, const std::vector<Hit>& hits)
{
    if (!ScanActive(id))
        return;

    impl->AddHits(impl->job.stream == Stream::Position ? impl->positions : impl->forwards, hits);
}

void Finder::ScanProgress(uint32_t id, uint64_t scanned, uint64_t total)
{
    if (id != impl->job.id)
        return;

    impl->scanScanned = scanned;
    impl->scanTotal = total;
}

void Finder::ScanDone(uint32_t id, const ScanReport& report)
{
    Impl& d = *impl;

    if (!ScanActive(id))
        return;

    CandidateSet& set = d.job.stream == Stream::Position ? d.positions : d.forwards;
    const double seconds = report.wallMs / 1000.0;
    const double rate =
        report.activeMs > 0.0 ? double(report.scanned) / 1073741824.0 / (report.activeMs / 1000.0) : 0.0;

    d.Log(2, Fmt("%s scan %s: %s of %s in %u regions in %.1f s (%.1f s reading, %.2f GB/s), %s skipped (%u slow "
                 "regions), %llu places found, %llu over the limit, %zu still checked",
                 d.job.stream == Stream::Position ? "position" : "forward vector",
                 report.complete ? "done" : "stopped early", Gb(report.scanned).c_str(), Gb(report.total).c_str(),
                 report.regions, seconds, report.activeMs / 1000.0, rate, Gb(report.skipped).c_str(),
                 report.slowRegions, (unsigned long long) set.added,
                 (unsigned long long) (report.dropped + set.droppedFull), set.items.size()));

    d.scanScanned = report.scanned;
    d.scanTotal = report.total;
    d.checkFrames = 0;

    if (set.added == 0)
    {
        d.Failure(d.job.stream == Stream::Position ? "nothing in memory is close to the camera position"
                                                   : "nothing in memory is close to the camera's forward vector");
        return;
    }

    d.phase = d.job.stream == Stream::Position ? Phase::CheckPositions : Phase::CheckOrientations;
}

void Finder::Suspend()
{
    Impl& d = *impl;
    d.jobPending = false;
    d.job.id++;
    d.positions.Clear();
    d.forwards.Clear();
    d.probes.clear();
    d.history.Restart();

    for (auto& e : d.events)
        e = Event();

    switch (d.phase)
    {
    case Phase::ScanPosition:
    case Phase::CheckPositions:
    case Phase::FindOrientation:
    case Phase::ScanOrientation:
    case Phase::CheckOrientations:
    case Phase::CheckTiming:
        d.phase = Phase::Idle;
        break;
    case Phase::Found:
        d.EnterFound();
        break;
    default:
        break;
    }
}

Status Finder::GetStatus() const
{
    const Impl& d = *impl;
    Status status;
    status.phase = d.phase;
    status.reason = d.reason;

    switch (d.phase)
    {
    case Phase::ScanPosition:
    case Phase::ScanOrientation:
    {
        status.candidates = d.phase == Phase::ScanPosition ? d.positions.items.size() : d.forwards.items.size();
        status.progress = d.scanTotal ? float(double(d.scanScanned) / double(d.scanTotal)) : 0.0f;
        const Stream stream = d.job.stream;
        const uint64_t n = d.history.Newest();
        status.waitingForMovement = !d.history.Moving(n, stream) || !d.history.Moving(n - 1, stream);

        if (status.waitingForMovement)
            status.detail = stream == Stream::Position ? "move around" : "turn the camera";
        else
            status.detail =
                Fmt("%s memory, %.0f%%", stream == Stream::Position ? "searching" : "searching for its direction in",
                    status.progress * 100.0f);
        break;
    }
    case Phase::CheckPositions:
        status.candidates = d.positions.items.size();
        status.detail = Fmt("checking %zu places, keep moving", status.candidates);
        break;
    case Phase::CheckOrientations:
        status.candidates = d.forwards.items.size();
        status.detail = Fmt("checking %zu directions, keep turning", status.candidates);
        break;
    case Phase::FindOrientation:
        status.candidates = d.probes.size();
        status.detail = "looking for its direction, turn the camera";
        break;
    case Phase::CheckTiming:
        status.detail = "checking that its direction belongs to the same frame, keep turning";
        break;
    case Phase::Retry:
        status.detail = Fmt("trying again in %.0f s", std::max(0.0, (d.retryAt - d.now) / 1000.0));
        break;
    case Phase::Found:
        status.detail = "found";
        break;
    case Phase::GaveUp:
        status.detail = "gave up";
        break;
    default:
        status.detail = "starting";
        break;
    }

    return status;
}

Phase Finder::CurrentPhase() const { return impl->phase; }

const Layout* Finder::Found() const { return impl->phase == Phase::Found ? &impl->layout : nullptr; }

std::vector<LogLine> Finder::TakeLog()
{
    std::vector<LogLine> out;
    out.swap(impl->log);
    return out;
}

} // namespace camscan
