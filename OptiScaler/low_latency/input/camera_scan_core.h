// Engine agnostic search for a game's simulation camera in its own memory, by value: the render-time camera of every
// rendered frame is known (position and basis), and the game's simulation side holds the same camera some time before
// it reaches the renderer. Nothing in the game is hooked, patched or called; every read goes through Mem.
//
// What counts is how many milliseconds before a render-time camera arrives a copy of it is in memory: the present path
// waits for the next frame's camera on the GPU (or briefly on the CPU), so a copy that has it a few milliseconds before
// the renderer does is worth following even when that is after the previous present.
//
// Pipeline (Finder):
//   position scan     RegionScanner walks the readable and writable memory for 3 floats / doubles / 17 bit fixed
//                     point values within a radius of the newest render-time position, only while the camera moves
//   position check    every candidate is read at every rendered camera's arrival; once the following render-time
//                     cameras are known each read is classified: exactly the arriving camera or one 1-3 frames later
//                     (holds it), the one before, or none. Candidates that rarely hold it are dropped, one that holds
//                     it on >= 95 % of the moving frames is a copy of the camera. Meanwhile the candidates are read
//                     every millisecond, which gives each copy's lead time: arrival time minus the time it took the
//                     arriving camera's value. The copy with the largest median lead time wins, if that is enough
//   orientation       next to the winning position (+-1 KB): vectors (float or double, stride of one element, of a 3
//                     element or of a 4 element row) equal to +-forward, +-right, +-up of the same frame, or a unit
//                     quaternion (xyzw or wxyz) whose matrix columns or rows are the render basis up to a fixed
//                     permutation and signs. Without one there, a second scan for the forward vector and a search next
//                     to that. Only frames where the camera turned count
//   timing check      the found orientation has to change at the same time as the position, so both describe one frame
//   found             the layout is read about every millisecond (twice, both copies have to agree) and turned into
//                     samples in the render-time convention; a position that stops holding the camera starts a new
//                     search
//
// The caller serialises every call of a Finder. The scan itself (RegionScanner) runs on its own thread and talks to the
// Finder through the Scan* calls. No platform or OptiScaler dependencies.
#pragma once

#include "ue_camera_core.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace camscan
{

using uecam::Addr;
using uecam::Mem;

enum class Scalar : uint8_t
{
    F32,
    F64,
    Fixed17, // int32 in units of 1/131072
};

size_t ScalarSize(Scalar type);
const char* ScalarName(Scalar type);

// Three values of one type, stride bytes apart
struct Pattern
{
    Scalar type = Scalar::F32;
    uint8_t stride = 4;

    size_t Span() const { return 2 * size_t(stride) + ScalarSize(type); }
    bool operator==(const Pattern& other) const { return type == other.type && stride == other.stride; }
};

// What a value stands for
enum class Stream : uint8_t
{
    Position,
    Forward,
};

struct Region
{
    Addr begin;
    Addr end;
};

// The regions without the excluded ranges
std::vector<Region> Subtract(std::vector<Region> regions, std::vector<Region> excluded);

struct RenderCamera
{
    float position[3];
    float forward[3];
    float right[3];
    float up[3];
};

// A camera read from the game, in the render-time convention
struct Sample
{
    double position[3];
    float forward[3];
    float right[3];
    float up[3];
    uint64_t hash; // of the bytes it was read from, the same camera read again has the same one
};

// The box a scan looks in: every component within radius of center (also of -center for Forward)
struct Target
{
    bool valid = false;
    Stream stream = Stream::Position;
    double center[3] {};
    double radius = 0.0;
};

struct Hit
{
    Addr address;
    Pattern pattern;
    int8_t sign; // the value is sign * the render-time vector
};

// Finds the values in one buffer: triples that start before limit (and end within size)
void ScanBuffer(const uint8_t* data, size_t size, size_t limit, Addr base, const std::vector<Pattern>& patterns,
                const Target& target, std::vector<Hit>& hits, size_t maxHits, uint64_t& dropped);

class RegionScanner
{
  public:
    using ClockFn = double (*)(); // milliseconds, for spotting memory that reads slowly (device memory)

    static constexpr size_t kChunk = 64 * 1024;
    // Chunks that take this long, kSlowChunks of them in a row: the rest of their region is skipped. Normal memory
    // copies a chunk in well under 0.1 ms; a single slow one can be the thread losing its time slice
    static constexpr double kSlowChunkMs = 1.0;
    static constexpr int kSlowChunks = 3;

    // buffer has to hold kChunk + 64 bytes
    void Begin(std::vector<Region> regions, std::vector<Pattern> patterns, uint8_t* buffer, ClockFn clock);

    // Scans about maxBytes, stops early between chunks once hits holds maxHits. False once every region is done
    bool Step(const Mem& mem, const Target& target, size_t maxBytes, size_t maxHits, std::vector<Hit>& hits);

    uint64_t Total() const { return total; }
    uint64_t Scanned() const { return scanned; }
    uint64_t Skipped() const { return skipped; }
    uint64_t Dropped() const { return dropped; }
    uint32_t SlowRegions() const { return slowRegions; }
    // The first of the skipped slow regions, for the log
    const std::vector<Region>& SlowList() const { return slowList; }

  private:
    std::vector<Region> regions;
    std::vector<Pattern> patterns;
    size_t index = 0;
    Addr cursor = 0;
    uint8_t* buffer = nullptr;
    ClockFn clock = nullptr;
    size_t maxSpan = 12;
    uint64_t total = 0, scanned = 0, skipped = 0, dropped = 0;
    uint32_t slowRegions = 0;
    int slowStreak = 0;
    std::vector<Region> slowList;
};

// ------------------------------------------------------------------------------------------------ found layout
struct AxisSource
{
    bool present = false;
    Addr address = 0;
    Pattern pattern;
    float sign = 1.0f;
};

struct Orientation
{
    enum class Kind : uint8_t
    {
        None,
        Vectors,    // forward, right, up read as vectors, at most one of them derived from the other two
        Quaternion, // matrix columns (or rows) of a unit quaternion, permuted and signed
    } kind = Kind::None;

    AxisSource axis[3]; // forward, right, up
    int derived = -1;   // the axis that is the cross product of the other two
    float handedness = 1.0f;

    Addr quaternion = 0;
    Scalar quaternionType = Scalar::F32;
    bool wFirst = false;     // wxyz, otherwise xyzw
    bool transposed = false; // rows of the matrix, otherwise columns
    uint8_t column[3] {};    // forward, right, up: which column (row)
    float columnSign[3] { 1.0f, 1.0f, 1.0f };
};

struct Layout
{
    Addr position = 0;
    Pattern positionPattern;
    Orientation orientation;
    double leadMs = 0.0; // median time the camera is there before the render-time camera arrives
};

std::string DescribeOrientation(const Orientation& orientation, Addr position);

// Reads the camera twice, false when a read fails or the two copies differ (written in between). hash identifies the
// bytes read, for telling a new camera from the same one
bool ReadLayout(const Mem& mem, const Layout& layout, Sample& out, uint64_t& hash, bool& torn);

// ------------------------------------------------------------------------------------------------ finder
struct Settings
{
    size_t maxCandidates = 8192;
    // read every tick, for when their values change; more of them are read in turns
    size_t fastCandidates = 1024;

    // a candidate is dropped when it holds the arriving camera exactly on less than half of the first moving frames,
    // or on less than minExactShare of more of them
    uint32_t noneEvents = 8;
    float noneShare = 0.5f;
    uint32_t exactEvents = 24;
    float minExactShare = 0.8f;

    // a copy of the camera: holds the arriving camera exactly on this share of the moving frames
    uint32_t acceptEvents = 60;
    uint32_t forwardAcceptEvents = 40;
    float acceptShare = 0.95f;

    // lead time: measured over this many frames, a copy is worth following with a median of at least minLeadMs and a
    // 10th percentile of at least minLowLeadMs. One whose 90th percentile stays below minLowLeadMs is a render-side
    // copy
    uint32_t leadFrames = 30;
    double minLeadMs = 2.0;
    double minLowLeadMs = 0.5;
    // a forward vector found by a scan takes its values within this of the position's median lead time
    double sameFrameMs = 1.5;

    // timing check of a found orientation: on this share of timingFrames turning frames it changes within sameFrameMs
    // of the position
    uint32_t timingFrames = 30;
    float timingShare = 0.9f;
    int maxTimingRejects = 3;

    // the decision waits for every candidate to have this many reads, or for this many moving frames
    uint32_t decideEvents = 120;
    uint32_t decideFrames = 1500;

    int maxProbes = 8;
    uint32_t orientationForwardEvents = 20;
    uint32_t orientationAxisEvents = 10;
    uint32_t orientationGiveUpEvents = 60;
    float orientationShare = 0.95f;

    // found: lost when it doesn't hold the arriving camera on this share of the moving frames, or after this many
    // failed reads in a row
    uint32_t lostWindow = 64;
    uint32_t lostMinEvents = 32;
    float lostShare = 0.5f;
    uint32_t lostReadFailures = 200;
    // found but never in use for this many moving frames: the layout is rejected
    uint32_t inactiveFrames = 1500;

    int maxAttempts = 4;
    double backoffMs[3] = { 15000.0, 60000.0, 180000.0 };
};

enum class Phase : uint8_t
{
    Idle,              // nothing to do yet
    ScanPosition,      // the position scan runs, its candidates are checked meanwhile
    CheckPositions,    // the scan is done, the candidates are checked
    FindOrientation,   // the orientation next to the best positions
    ScanOrientation,   // a scan for the forward vector runs
    CheckOrientations, // the forward vector candidates are checked
    CheckTiming,       // the found orientation has to change together with the position
    Found,             // the camera is read
    Retry,             // the last search failed, the next one waits
    GaveUp,
};

const char* PhaseName(Phase phase);

struct ScanJob
{
    uint32_t id = 0;
    Stream stream = Stream::Position;
    std::vector<Pattern> patterns;
};

struct ScanReport
{
    uint64_t total = 0;
    uint64_t scanned = 0;
    uint64_t skipped = 0;
    uint64_t dropped = 0;
    uint32_t slowRegions = 0;
    uint32_t regions = 0;
    double wallMs = 0.0;
    double activeMs = 0.0; // without the pauses for a camera that stood still or for room
    bool complete = true;
};

struct Status
{
    Phase phase = Phase::Idle;
    std::string detail; // what it is doing, for showing it
    std::string reason; // why the last search failed or gave up
    size_t candidates = 0;
    float progress = 0.0f; // of the running scan
    bool waitingForMovement = false;
};

struct LogLine
{
    int level; // 0 trace, 1 debug, 2 info, 3 warning
    std::string text;
};

class Finder
{
  public:
    explicit Finder(Settings settings = {});
    ~Finder();
    Finder(const Finder&) = delete;
    Finder& operator=(const Finder&) = delete;

    // Formats an address for the log (module + offset, region)
    std::function<std::string(Addr)> describe;

    // A rendered frame's camera arrived at timeMs. snapshot: read the candidates now (the newest event of a batch).
    // sourceActive: the found camera is in use
    void OnRendered(const Mem& mem, const RenderCamera& camera, double timeMs, bool snapshot, bool sourceActive);
    // About every millisecond: phase changes, the fast sampling, and the found camera's new samples
    void Tick(const Mem& mem, double nowMs, std::vector<Sample>& samples);
    // Tick is wanted every millisecond (sampling), otherwise only after events
    bool FastTicks() const;

    // Scan thread side
    bool TakeScanJob(ScanJob& job);
    bool ScanActive(uint32_t id) const;
    Target ScanTarget(uint32_t id) const;
    size_t ScanRoom(uint32_t id) const;
    void ScanHits(uint32_t id, const std::vector<Hit>& hits);
    void ScanProgress(uint32_t id, uint64_t scanned, uint64_t total);
    void ScanDone(uint32_t id, const ScanReport& report);

    // The threads stopped: what is being searched is dropped, a found layout is kept
    void Suspend();

    Status GetStatus() const;
    Phase CurrentPhase() const;
    const Layout* Found() const;
    std::vector<LogLine> TakeLog();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace camscan
