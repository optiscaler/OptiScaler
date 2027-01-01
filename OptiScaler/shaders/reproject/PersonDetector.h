// 1st / 3rd person camera detector for the reprojection.
//
// Physical model: the camera sits at C = P + R^T o, P a pivot (head in 1st person, character or vehicle in 3rd
// person), R the camera rotation (rows right, up, forward), o the offset from the pivot in camera axes.
// Between two rendered frames, in the previous frame's axes:
//     y = R_prev (C - C_prev) = (R_prev R^T - I) o + R_prev (P - P_prev) = M o + pivot movement
// 1st person: o ~ 0 (a neck model puts the camera a little in front of / above the pivot).
// 3rd person: o points behind the camera by metres (the pivot is in front, on screen).
// The pivot movement is modelled as a constant velocity over a short window, part in camera axes (locomotion keys
// and chase cameras move along the view) and part in world axes (a vehicle or character keeps going its way while
// the camera turns), so only rotation that *varies* within the window identifies o. Steady motion (constant turn rate)
// carries no information, by design: a steady circle-strafe and a steady orbit produce the same camera path.
//
// The same regression runs twice: on the game's camera positions (world units) and on the camera translation the
// motion vectors give (depth units, from the stats pass), so it works without the parallax scale and without
// position data. Evidence goes into one accumulator that holds its value when nothing is informative.
//
// Some games send a camera position that doesn't follow the camera at all (a constant, or noise around a fixed
// point). Such positions say "turning never moves the camera", which is 1st person, so the positions have to prove
// first that they follow the world: consecutive movements of a real camera point the same way, noise makes them point
// back and forth. Until then the world path is silent and position jumps aren't cuts.
//
// Positions that move the other way than the axes say (a handedness mismatch) turn every movement around, and with it
// the offset: an orbit then shows up as a large offset in front of the camera that explains the movement just as
// well. 1st person needs an offset that is small next to the camera's own speed and the depth in front, so such a fit
// is no 1st person evidence; it is evidence that the movement sign is wrong (Output::movementSignWrong). So is a
// camera translation from the motion vectors that goes against the movement of the positions.
#pragma once

#include <cstdint>

namespace persondetect
{

// New block of the stats readback, after the 128 parallax bins and the 12 counters of today
namespace stats
{
enum : uint32_t
{
    TJtJ = 0,      // 6 floats xx xy xz yy yz zz of the translation normal equations (inlier pass)
    TJtr = 6,      // 3 floats
    TRR = 9,       // float, sum of r.r of the inliers (ndc^2), before the solve
    TInliers = 10, // uint
    TSamples = 11, // uint, samples of the first pass
    PSamples = 12, // pivot box around the projected pivot (sky counted)
    PNear = 13,    // nearer than 0.5 * pivot depth
    PAt = 14,      // 0.5 .. 1.25 * pivot depth
    PFar = 15,     // farther, or sky
    PLockValid = 16,
    PLocked = 17,
    CLockValid = 18, // screen centre box
    CLocked = 19,
    OLockValid = 20, // outer ring
    OLocked = 21,
    DHist = 22, // DBins bins of log2(viewZ / near) * DPerOctave in the centre box, sky in the last bin
    DBins = 32,
    Count = DHist + DBins,
};
constexpr float DPerOctave = 1.6f;
} // namespace stats

// Camera translation the motion vectors give, from the stats block, depth units in the previous view
struct Translation
{
    bool solved = false; // the stats pass had enough inliers
    double t[3] = {};
    double variance = 0;       // of the translation, the floor of "doesn't move"
    double residualFree = 0;   // mean squared motion beyond the rotation of the inliers, ndc^2
    double residualSolved = 0; // what the translation leaves of it
};

Translation SolveTranslation(const uint32_t* block);

struct Tunables
{
    // Regression window (time constant of the exponential weights)
    float windowSeconds = 0.3f;
    // RMS variation of the angular velocity within the window for no / full information, deg/s
    float rateVarLow = 4.0f, rateVarHigh = 20.0f;

    // 3rd person verdict, each a ramp from lo (0) to hi (1)
    float behindLo = 0.5f, behindHi = 0.8f; // -o.z / |o|, offset points behind the camera
    float sigLo = 3.0f, sigHi = 6.0f;       // -o.z / sigma, behind significantly
    float fitLo = 0.5f, fitHi = 0.8f;       // share of the movement variation the rotation explains
    // Smallest 3rd person offset in seconds of the camera's own speed: on foot 2-5 m at 2-7 m/s is 0.3-2 s,
    // chase cameras 4-8 m at 10-50 m/s 0.1-0.8 s, a neck or a rider behind a bike's yaw centre 0.01-0.05 s.
    // Only while the camera moves.
    float offsetSeconds = 0.08f;
    // Smallest 3rd person offset as a share of the near quantile of the centre depth, for 1st person evidence
    // while the rotation explains next to nothing of the movement
    float depthShare = 0.1f;
    float stabilityFloor = 0.5f; // weight of a fit whose offset disagrees with the long term one

    // Accumulator, units of "seconds of full evidence"
    float tauThird = 0.1f, tauFirst = 0.2f, tauLocked = 0.5f;
    float enterThird = 0.4f, enterFirst = 0.6f, evidenceMax = 1.0f;
    float offsetSecondsAvg = 0.5f; // time constant of the long term offset
    float heldFirstShare = 0.35f;  // weight of 1st person evidence while in 3rd person, until worn down
    float heldSeconds = 1.0f;      // full 1st person evidence that wears the 3rd person state down
    bool unknownIsThirdPerson = true;

    // Cuts and zooms
    float jumpMoveRatio = 25.0f; // movement against the usual per frame movement
    float jumpAngleDeg = 60.0f;  // rotation in one frame
    float zoomRatio = 0.05f;     // tan(fov/2) against its recent average
    float positionStaleSeconds = 20.0f;
    float maxFrameSeconds = 0.25f; // longer frames (loading, a paused game) count as this long

    // Motion vector path
    float minMvTrust = 0.35f;
    uint32_t minInliers = 200;
    float minInlierShare = 0.4f;
    float statsFreshSeconds = 0.3f;
    // Squared correlation of the two translations for the motion vectors to overrule the positions
    float agreementLo = 0.5f, agreementHi = 0.8f;

    // Camera position credibility. Coherence = sum of m_k . m_k-1 / sum of |m_k| |m_k-1| over consecutive movements m:
    // a moving camera gives about 1 (frame time jitter only changes the lengths), white noise in the position -0.5,
    // and a position that drifts and snaps back is dominated by the snaps
    float coherenceSeconds = 0.3f;              // time constant of the sums
    float coherentLo = 0.2f, coherentHi = 0.8f; // not credible at or below, credible at or above
    float coherenceSamples = 6.0f;              // effective number of movement pairs for either
    float incoherentSeconds = 1.0f;             // lasting incoherence of the movement that takes credibility back
    float pairJumpRatio = 25.0f;                // a pair of movements this different in length is a jump, not compared
    float pairGapSeconds = 0.25f;               // a pause up to this long compares with the movement before it
    // Motion vector cross check, only while the positions haven't proven themselves: the motion vectors keep seeing
    // the camera move (crossFrames effective frames whose motion beyond the rotation is more than crossMotion RMS, ndc,
    // and mostly explained by the translation) and the positions explain less than crossLo of it
    float crossLo = 0.1f, crossFrames = 10.0f, crossMotion = 0.002f;

    // Movement sign. An offset in front of the camera is a turned around orbit when it is large both next to the
    // camera's own speed (a neck model or a seat ahead of a vehicle's yaw centre is at most ~1.2 speedRef) and next to
    // the near depth in front (a neck model or a 1st person stick wobble is at most ~0.2 of it). Without the depth it
    // is only kept from counting as 1st person
    float mirrorSpeedLo = 1.5f, mirrorSpeedHi = 2.5f;  // offset / speedRef
    float mirrorDepthLo = 0.2f, mirrorDepthHi = 0.35f; // offset / depthRef
    bool mirroredIsThird = false;                      // a turned around orbit counts as 3rd person evidence
    // Correlation of the position movement with the motion vector translation, negative = turned around
    float signCorrLo = 0.3f, signCorrHi = 0.7f;
    float signCorrSamples = 5.0f; // effective number of frames of either for a verdict
    float signSeconds = 0.3f;     // full evidence that decides the sign
    // Of a turned around orbit next to the correlation. 0: a 1st person neck model rotating in place under a wrong
    // field of view (too small depth) looks like one
    float signMirrorWeight = 0.0f;
    float signEnter = 0.6f; // movementSignSuspect at or above
};

struct CameraInput
{
    float dt; // seconds since the previous rendered frame, 0 = unknown (1/60)
    uint64_t frameId;
    bool reset;     // game / frame generation reset
    bool valid;     // camera basis and position are usable
    float right[3]; // world, unit
    float up[3];
    float forward[3];
    float position[3]; // world units
    float tanHalfFovY;
    float worldToDepth; // 1 / parallax scale, 0 = not known
};

struct StatsInput
{
    uint64_t frameId;      // the rendered frame the stats were taken on
    const uint32_t* block; // stats::Count values
    float mvTrust;         // the kept motion vector trust, 0..1
    float cameraNear;      // CameraNear the stats pass used (depth histogram units)
};

struct ShaderConstants
{
    float pivotView[4]; // pivot in the current view space, depth units, w = 1 when valid
};

enum class Person : uint8_t
{
    Unknown,
    First,
    Third,
};

// Whether the camera positions follow the world
enum class Positions : uint8_t
{
    Unproven,    // not moved smoothly yet (a constant position, or the player hasn't moved)
    Credible,    // moved coherently, the positions are used
    NotCredible, // noise, or motion vectors that see the camera move while the positions don't
};

struct Output
{
    Person person = Person::Unknown;
    bool thirdPerson = false; // for the warp choice, Unknown maps to Tunables::unknownIsThirdPerson
    float evidence = 0.0f;    // -1 (1st) .. 1 (3rd), for the menu
    float confidence = 0.0f;  // 0..1

    // Camera relative to the pivot in (right, up, forward), for the orbit only translation
    float offset[3] = {}; // world units
    bool offsetValid = false;
    float offsetDepth[3] = {}; // depth units
    bool offsetDepthValid = false;
    float offsetConfidence = 0.0f;

    // Only Credible positions are used: the world path, position jumps as cuts, the parallax scale
    Positions positions = Positions::Unproven;
    float positionScore = 0.0f;     // 0..1, how coherent the recent movement is, weighted by how much there was
    float positionCoherence = 0.0f; // -1..1, see Tunables
    float positionCross = -1.0f;    // share of the motion vector translation the positions explain, -1 = no data

    // -1 (the positions move as the axes say, confirmed) .. 1 (they move the other way): from the side of the camera
    // a clear orbit is on and from the motion vector translation against the position movement. Kept across cuts,
    // it is a property of the game. The caller turns the positions around (and calls NegatePositions) when suspect
    float movementSignWrong = 0.0f;
    bool movementSignSuspect = false;
    float movementCorrelation = 0.0f; // of the position movement with the motion vector translation, 0 = no data

    // Diagnostics
    float worldInfo = 0, worldThird = 0, worldFirst = 0, worldMirrored = 0;
    float depthInfo = 0, depthThird = 0, depthFirst = 0;
    float probeAt = -1, lockedCenter = -1, lockedOuter = -1;
    float fastScale = 0; // world units per depth unit from the two translations
    float worldO[3] = {}, worldRho = 0, worldSigma = 0, worldSpeedRef = 0, worldDepthRef = 0;
    float depthO[3] = {}, depthRho = 0, depthSigma = 0, depthSpeedRef = 0, depthDepthRef = 0;
    uint32_t cuts = 0;

    // Camera translation of the last stats readback, depth units in the previous view, also when the gates rejected it
    uint64_t mvFrame = 0;
    float mvTranslation[3] = {};
    uint32_t mvInliers = 0, mvSamples = 0;
    float mvResidual = 0;       // RMS reprojection error of the inliers with that translation, ndc
    bool mvUsed = false;        // passed the trust and inlier gates
    float turnInlierShare = -1; // average inlier share of frames that turned by more than 0.3 deg, -1 = none yet
};

class Detector
{
  public:
    explicit Detector(const Tunables& t = {}) : _t(t) {}

    // Once per rendered frame, before the stats dispatch
    ShaderConstants BeginFrame(const CameraInput& in);

    // When the readback of an earlier frame's stats arrives
    void AddStats(const StatsInput& s);

    const Output& Result() const { return _out; }

    // The caller turned the positions it gives around (both the next ones and, in effect, the earlier ones): every
    // movement measured so far is turned around with them instead of starting over
    void NegatePositions();

  private:
    // Exponentially weighted least squares y = M o + dt v + dt R_prev u, v and u the pivot velocity in camera and in
    // world axes, in doubles
    struct Fit
    {
        static constexpr int K = 9;
        double w = 0, w2 = 0, syy = 0;
        double sxx[K][K] = {}, sxy[K] = {};
        double lastAxes[3][3] = {};
        void Add(const double M[3][3], const double prevAxes[3][3], const double y[3], double decay, double dt);
    };

    struct Verdict
    {
        bool valid = false;
        float info = 0, third = 0, first = 0;
        float mirrored = 0; // a clear orbit in front of the camera, the movement is turned around
        double o[3] = {};
        float rho = 0, sigma = 0, speedRef = 0, depthRef = 0;
    };

    struct Recent
    {
        uint64_t frameId = UINT64_MAX;
        double M[3][3];
        double y[3];       // world
        double axes[3][3]; // previous camera axes
        float dt;
    };

    Verdict Evaluate(const Fit& f, double floor, double depthRef, bool positions) const;
    void Integrate(float dt);
    void ResetFits();
    void Cut();
    void UpdateCredibility(const double move[3], double floor, float dt);
    void SetPositions(Positions p);
    bool Credible() const { return _out.positions == Positions::Credible; }
    float Stability(const double o[3], const double avg[3], double weight) const;

    Tunables _t;
    Output _out;

    bool _havePrev = false;
    float _prevAxes[3][3] = {};
    float _prevPos[3] = {};
    float _fovAvg = 0; // tan(fov/2) averaged over ~0.15 s
    float _dt = 1.0f / 60.0f;
    double _floor = 0;
    double _moveScale = 0;   // usual per frame movement, world units
    float _sinceMove = 1e9f; // seconds since the camera position last changed
    uint64_t _cutFrame = 0;  // stats of earlier frames are dropped
    float _worldToDepth = 0;

    Fit _world, _depth;
    Verdict _worldVerdict, _depthVerdict;
    float _depthAge = 1e9f; // seconds since the depth verdict was updated
    float _probeAge = 1e9f; // seconds since the pivot probe and the locked shares were updated

    // Position credibility, see Tunables
    double _lastMove[3] = {};
    bool _haveLastMove = false;
    float _lastMoveAge = 0;
    double _cohNum = 0, _cohDen = 0, _cohDen2 = 0;
    float _incoherent = 0;                                        // seconds of incoherent movement
    double _crossYT = 0, _crossYY = 0, _crossTT = 0, _crossN = 0; // positions against the motion vector translation
    float _turnShare = -1;

    Recent _recent[32];

    double _avgWorld[3] = {}, _avgWorldWeight = 0; // long term offsets
    double _avgDepth[3] = {}, _avgDepthWeight = 0;
    double _scaleNum = 0, _scaleDen = 0;                      // world-per-depth from paired translations
    double _pairYT = 0, _pairYY = 0, _pairTT = 0;             // agreement of the paired translations
    double _signYT = 0, _signYY = 0, _signTT = 0, _signN = 0; // the same for the movement sign, kept across cuts
    float _signAge = 1e9f;                                    // seconds since they were updated
    float _moveSign = 0;                                      // Output::movementSignWrong
    double _depthNoise = 0;                                   // variance of the motion vector translation

    float _depthRef = 0; // near quantile of the centre depth, depth units, 0 = none
    float _probeAt = -1, _lockCenter = -1, _lockOuter = -1, _lockPivot = -1;

    float _evidence = 0;
    float _worn = 0; // how far 1st person evidence has worn a 3rd person state down, 0..1
};

} // namespace persondetect
