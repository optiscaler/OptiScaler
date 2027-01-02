#include "PersonDetector.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace persondetect
{

namespace
{
constexpr double DegToRad = 3.14159265358979323846 / 180.0;

template <typename A, typename B> double Dot3(const A* a, const B* b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

double Ramp(double x, double lo, double hi) { return std::clamp((x - lo) / (hi - lo), 0.0, 1.0); }

bool Normalize(const float* v, float* out)
{
    const double l = std::sqrt(Dot3(v, v));
    if (!(l > 1e-3) || !std::isfinite(l))
        return false;
    for (int i = 0; i < 3; i++)
        out[i] = float(v[i] / l);
    return true;
}

// Symmetric 3x3 inverse, false when singular
bool Inverse3(const double m[3][3], double inv[3][3])
{
    const double c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1];
    const double c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2];
    const double c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    const double det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (!(std::abs(det) > 1e-300) || !std::isfinite(det))
        return false;
    const double id = 1.0 / det;
    inv[0][0] = c00 * id;
    inv[1][0] = c01 * id;
    inv[2][0] = c02 * id;
    inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
    inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
    inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
    inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
    inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
    inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
    return true;
}

// Inverse of a small symmetric positive definite matrix (Cholesky), false when not positive definite
template <int N> bool InverseSpd(const double a[N][N], double inv[N][N])
{
    double l[N][N] = {};
    for (int j = 0; j < N; j++)
    {
        double d = a[j][j];
        for (int k = 0; k < j; k++)
            d -= l[j][k] * l[j][k];
        if (!(d > 0))
            return false;
        l[j][j] = std::sqrt(d);
        for (int i = j + 1; i < N; i++)
        {
            double s = a[i][j];
            for (int k = 0; k < j; k++)
                s -= l[i][k] * l[j][k];
            l[i][j] = s / l[j][j];
        }
    }
    // inv = L^-T L^-1, column by column
    for (int c = 0; c < N; c++)
    {
        double z[N];
        for (int i = 0; i < N; i++)
        {
            double s = (i == c) ? 1.0 : 0.0;
            for (int k = 0; k < i; k++)
                s -= l[i][k] * z[k];
            z[i] = s / l[i][i];
        }
        for (int i = N - 1; i >= 0; i--)
        {
            double s = z[i];
            for (int k = i + 1; k < N; k++)
                s -= l[k][i] * inv[k][c];
            inv[i][c] = s / l[i][i];
        }
    }
    return true;
}

float AsFloat(uint32_t u)
{
    float f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}
} // namespace

Translation SolveTranslation(const uint32_t* b)
{
    using namespace stats;

    // The stats pass leaves the sums at zero when it had too few inliers
    Translation tr;
    const uint32_t inliers = b[TInliers];
    if (inliers == 0)
        return tr;

    double a[3][3] = { { AsFloat(b[TJtJ + 0]), AsFloat(b[TJtJ + 1]), AsFloat(b[TJtJ + 2]) },
                       { AsFloat(b[TJtJ + 1]), AsFloat(b[TJtJ + 3]), AsFloat(b[TJtJ + 4]) },
                       { AsFloat(b[TJtJ + 2]), AsFloat(b[TJtJ + 4]), AsFloat(b[TJtJ + 5]) } };
    const double rhs[3] = { AsFloat(b[TJtr + 0]), AsFloat(b[TJtr + 1]), AsFloat(b[TJtr + 2]) };
    const double ridge = 1e-6 * (a[0][0] + a[1][1] + a[2][2]) + 1e-30;
    for (int i = 0; i < 3; i++)
        a[i][i] += ridge;

    double inv[3][3];
    if (!Inverse3(a, inv))
        return tr;

    for (int i = 0; i < 3; i++)
        tr.t[i] = inv[i][0] * rhs[0] + inv[i][1] * rhs[1] + inv[i][2] * rhs[2];

    // Residual at the solution: r.r - 2 t.J'r + t.J'J t
    double tAt = 0;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            tAt += tr.t[i] * (a[i][j] - (i == j ? ridge : 0.0)) * tr.t[j];
    const double rotationOnly = std::max(double(AsFloat(b[TRR])), 0.0);
    const double rr = std::max(rotationOnly - 2.0 * Dot3(tr.t, rhs) + tAt, 0.0);

    tr.solved = true;
    tr.variance = rr / std::max(2.0 * inliers - 3.0, 1.0) * (inv[0][0] + inv[1][1] + inv[2][2]);
    tr.residualFree = rotationOnly / (2.0 * inliers);
    tr.residualSolved = rr / (2.0 * inliers);
    return tr;
}

void Detector::Fit::Add(const double M[3][3], const double prevAxes[3][3], const double y[3], double decay, double dt)
{
    // Regressors: M (offset), dt I (pivot velocity in camera axes), dt R_prev (pivot velocity in world axes)
    double x[3][K];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
        {
            x[r][c] = M[r][c];
            x[r][3 + c] = r == c ? dt : 0.0;
            x[r][6 + c] = dt * prevAxes[r][c];
        }

    w = w * decay + 1.0;
    w2 = w2 * decay * decay + 1.0;
    syy = syy * decay + Dot3(y, y);
    for (int i = 0; i < K; i++)
    {
        sxy[i] = sxy[i] * decay + x[0][i] * y[0] + x[1][i] * y[1] + x[2][i] * y[2];
        for (int j = 0; j < K; j++)
            sxx[i][j] = sxx[i][j] * decay + x[0][i] * x[0][j] + x[1][i] * x[1][j] + x[2][i] * x[2][j];
    }
    std::memcpy(lastAxes, prevAxes, sizeof(lastAxes));
}

// Verdict of one regression. floor: movement per frame that counts as none, depthRef: near quantile of the centre
// depth in the regression's units (0 = none), positions: the regression is on the camera positions, whose movement
// may be turned around
Detector::Verdict Detector::Evaluate(const Fit& f, double floor, double depthRef, bool positions) const
{
    Verdict v;
    constexpr int N = Fit::K - 3;

    if (f.w < 3.0 || !(f.sxx[3][3] > 0))
        return v;

    // The pivot velocity is projected out. Walking keys and chase cameras move along the view (camera axes),
    // vehicles and characters keep going their way while the camera turns (world axes); the data picks the mix.
    // Scaling it with the frame time keeps frame pacing jitter, which scales rotation and movement alike,
    // from looking like rotation linked movement
    double snn[N][N], ninv[N][N];
    double traceN = 0;
    for (int i = 0; i < N; i++)
        traceN += f.sxx[3 + i][3 + i];
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++)
            snn[i][j] = f.sxx[3 + i][3 + j] + (i == j ? 1e-6 * traceN / N : 0.0);
    if (!InverseSpd<N>(snn, ninv))
        return v;

    double kon[3][N]; // S_on S_nn^-1
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < N; j++)
        {
            kon[i][j] = 0;
            for (int k = 0; k < N; k++)
                kon[i][j] += f.sxx[i][3 + k] * ninv[k][j];
        }

    double cmm[3][3], cmy[3];
    for (int i = 0; i < 3; i++)
    {
        cmy[i] = f.sxy[i];
        for (int k = 0; k < N; k++)
            cmy[i] -= kon[i][k] * f.sxy[3 + k];
        for (int j = 0; j < 3; j++)
        {
            cmm[i][j] = f.sxx[i][j];
            for (int k = 0; k < N; k++)
                cmm[i][j] -= kon[i][k] * f.sxx[3 + k][j];
        }
    }
    double cyy = f.syy;
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++)
            cyy -= f.sxy[3 + i] * ninv[i][j] * f.sxy[3 + j];
    cyy = std::max(cyy, 0.0);
    const double trace = cmm[0][0] + cmm[1][1] + cmm[2][2];

    // RMS variation of the angular velocity, |M|_F^2 = 2 angle^2 for small rotations, sxx[3][3] = sum of dt^2
    const double rateVar = std::sqrt(std::max(trace, 0.0) / (2.0 * f.sxx[3][3]));
    v.info = float(Ramp(rateVar, _t.rateVarLow * DegToRad, _t.rateVarHigh * DegToRad));
    v.valid = true;

    // Rotating about one axis leaves the offset along it unobservable, the ridge keeps it at 0
    double a[3][3], inv[3][3];
    const double ridge = 1e-3 * trace + 1e-30;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            a[i][j] = cmm[i][j] + (i == j ? ridge : 0.0);

    if (!Inverse3(a, inv))
        return v;

    double o[3];
    for (int i = 0; i < 3; i++)
        o[i] = inv[i][0] * cmy[0] + inv[i][1] * cmy[1] + inv[i][2] * cmy[2];

    const double explained = std::clamp(Dot3(o, cmy), 0.0, cyy);
    const double rho = cyy > floor * floor * f.w ? explained / cyy : 0.0;
    const double nEff = f.w * f.w / f.w2;
    const double s2 = (cyy - explained) / std::max(3.0 * nEff - Fit::K, 1.0);
    const double sigma = std::sqrt(std::max(s2 * inv[2][2], 0.0)) + 1e-30;

    // Pivot velocity, the camera's own speed: camera axes part + world part seen from the newest camera
    double vel[N];
    for (int i = 0; i < N; i++)
    {
        vel[i] = 0;
        for (int k = 0; k < N; k++)
            vel[i] +=
                ninv[i][k] * (f.sxy[3 + k] - f.sxx[3 + k][0] * o[0] - f.sxx[3 + k][1] * o[1] - f.sxx[3 + k][2] * o[2]);
    }
    double speed[3];
    for (int r = 0; r < 3; r++)
        speed[r] = vel[r] + Dot3(f.lastAxes[r], vel + 3);
    const double speedRef = _t.offsetSeconds * std::sqrt(Dot3(speed, speed));

    const double length = std::sqrt(Dot3(o, o));
    const double behind = -o[2];
    std::memcpy(v.o, o, sizeof(o));

    // 3rd person: offset behind the camera, significant, explaining the movement, not small next to the speed
    const double third = Ramp(behind / (length + 1e-30), _t.behindLo, _t.behindHi) *
                         Ramp(behind / sigma, _t.sigLo, _t.sigHi) * Ramp(rho, _t.fitLo, _t.fitHi) *
                         (speedRef > 0 ? Ramp(behind / speedRef, 1.0, 1.5) : 1.0);

    // An offset clearly in front that is large next to the camera's own speed and next to the depth in front is an
    // orbit whose movement is turned around (see the header). It is no 1st person evidence then, nor when it is large
    // next to the speed while the depth isn't known; the movement sign needs both
    const double front = -behind;
    const double frontClear = Ramp(front / (length + 1e-30), _t.behindLo, _t.behindHi) *
                              Ramp(front / sigma, _t.sigLo, _t.sigHi) * Ramp(rho, _t.fitLo, _t.fitHi);
    // The motion vector translation doesn't depend on the positions, its offset in front is what it is
    const double bySpeed = speedRef > 0 ? Ramp(front / speedRef, _t.mirrorSpeedLo, _t.mirrorSpeedHi) : 1.0;
    const double byDepth = depthRef > 0 ? Ramp(front / depthRef, _t.mirrorDepthLo, _t.mirrorDepthHi) : -1.0;
    const double ahead =
        positions ? Ramp(front / sigma, _t.sigLo, _t.sigHi) * bySpeed * (byDepth >= 0 ? byDepth : 1.0) : 0.0;
    v.mirrored = positions ? float(frontClear * bySpeed * std::max(byDepth, 0.0)) : 0.0f;

    // 1st person, any of:
    // rotating in place, the camera doesn't move at all
    double first = (f.syy / f.w <= 4.0 * floor * floor) ? 1.0 : 0.0;
    // significantly in front of its pivot (neck model, cockpit seat ahead of the yaw centre), a clean rigid fit
    // with the offset mostly forward (non rigid chase cameras give large offsets pointing anywhere), and small
    double cue =
        Ramp(front / sigma, _t.sigLo, _t.sigHi) * Ramp(rho, _t.fitLo, _t.fitHi) * (length <= 3.0 * front ? 1.0 : 0.0);
    // a clean rigid offset that is clearly perpendicular to the view: the pivot is not in front of the camera
    // (leaning around the hips, a side pivot when walking while turning)
    const double side = std::sqrt(o[0] * o[0] + o[1] * o[1]);
    const double sideSigma = std::sqrt(std::max(s2 * 0.5 * (inv[0][0] + inv[1][1]), 0.0)) + 1e-30;
    cue = std::max(cue, Ramp(side / sideSigma, _t.sigLo, _t.sigHi) * Ramp(rho, _t.fitLo, _t.fitHi) *
                            Ramp(0.25 * side - std::abs(behind) - 2.0 * sigma, 0.0, 0.125 * side) *
                            (1.0 - Ramp(behind / sigma, 1.0, 2.0)));
    // closer to no offset than to the smallest 3rd person one, as a log likelihood ratio of the two
    auto closer = [&](double smallest)
    { return smallest > 0 ? Ramp(smallest * (smallest - 2.0 * behind) / (2.0 * sigma * sigma), 1.0, 4.0) : 0.0; };
    cue = std::max(cue, closer(speedRef));
    // the smallest one from the distance of what's in front, only when the rotation explains next to nothing
    // (a 3rd person orbit always explains a lot, while the centre of an over the shoulder view can be far away)
    if (depthRef > 0)
        cue = std::max(cue, closer(_t.depthShare * depthRef) * Ramp(0.3 - rho, 0.0, 0.2));
    // An offset far in front is neither 0 nor behind, being closer to 0 than to behind says nothing then
    first = std::max(first, cue * (1.0 - ahead));

    v.third = float(third);
    v.first = float(first * (1.0 - third));
    v.rho = float(rho);
    v.sigma = float(sigma);
    v.speedRef = float(speedRef);
    v.depthRef = float(depthRef);
    return v;
}

float Detector::Stability(const double o[3], const double avg[3], double weight) const
{
    if (weight < 0.3)
        return 1.0f;

    const double lo = std::sqrt(Dot3(o, o)), la = std::sqrt(Dot3(avg, avg));
    if (!(lo > 0) || !(la > 0))
        return _t.stabilityFloor;

    const double agreement = Dot3(o, avg) / (lo * la) * std::min(lo / la, la / lo);
    return float(_t.stabilityFloor + (1.0 - _t.stabilityFloor) * Ramp(agreement, 0.5, 0.9));
}

void Detector::ResetFits()
{
    _world = {};
    _depth = {};
    _worldVerdict = {};
    _depthVerdict = {};
    _depthAge = 1e9f;
}

// A camera cut: everything starts over, the state is unknown until new evidence
void Detector::Cut()
{
    ResetFits();
    _evidence = 0;
    _worn = 0;
    _out.person = Person::Unknown;
    _avgWorldWeight = _avgDepthWeight = 0;
    _pairYT = _pairYY = _pairTT = 0;
    _probeAt = _lockCenter = _lockOuter = _lockPivot = -1;
    _probeAge = 1e9f;
    _out.cuts++;
}

void Detector::SetPositions(Positions p)
{
    if (p == _out.positions)
        return;

    // Whatever was measured with positions that don't follow the world is noise, and positions that just proved
    // themselves after noise have the noise in their history. Unproven ones only stood still, that is real
    const bool fromNoise = p == Positions::Credible && _out.positions == Positions::NotCredible;
    if (_out.positions == Positions::Credible || fromNoise)
    {
        _world = {};
        _worldVerdict = {};
        _avgWorldWeight = 0;
        _scaleNum = _scaleDen = 0;
        _pairYT = _pairYY = _pairTT = 0;
    }

    // The usual movement was the noise, the next real one starts it over
    if (fromNoise)
        _moveScale = 0;

    _out.positions = p;
}

// Coherence of consecutive movements, see Tunables. A camera that doesn't move gives nothing either way: a constant
// position stays unproven, a real 1st person camera standing still looks the same
void Detector::UpdateCredibility(const double move[3], double floor, float dt)
{
    const double decay = std::exp(-double(dt) / _t.coherenceSeconds);
    _cohNum *= decay;
    _cohDen *= decay;
    _cohDen2 *= decay * decay;
    _lastMoveAge += dt;

    const double length = std::sqrt(Dot3(move, move));
    const bool moved = length > 10.0 * floor;

    if (moved)
    {
        // A pause in between (a game simulating slower than it renders) compares with the movement before it.
        // A teleport is a jump in length, it says nothing about how the camera moves
        const double lastLength = std::sqrt(Dot3(_lastMove, _lastMove));
        if (_haveLastMove && _lastMoveAge <= _t.pairGapSeconds && length < _t.pairJumpRatio * lastLength &&
            lastLength < _t.pairJumpRatio * length)
        {
            const double w = length * lastLength;
            _cohNum += Dot3(move, _lastMove);
            _cohDen += w;
            _cohDen2 += w * w;
        }

        std::memcpy(_lastMove, move, sizeof(_lastMove));
        _haveLastMove = true;
        _lastMoveAge = 0;
    }

    const double samples = _cohDen2 > 0 ? _cohDen * _cohDen / _cohDen2 : 0.0;
    const double coherence = _cohDen > 0 ? _cohNum / _cohDen : 0.0;
    const bool enough = samples >= _t.coherenceSamples;

    _out.positionCoherence = float(coherence);
    _out.positionScore =
        float(Ramp(coherence, _t.coherentLo, _t.coherentHi) * std::min(samples / _t.coherenceSamples, 1.0));

    if (moved && enough && coherence <= _t.coherentLo)
        _incoherent += dt;
    else if (enough && coherence >= 0.5 * (_t.coherentLo + _t.coherentHi))
        _incoherent = 0;

    // Proven positions keep their credibility through a moment of shake or a staircase, it takes lasting incoherence
    if (enough && coherence >= _t.coherentHi)
        SetPositions(Positions::Credible);
    else if (Credible() ? _incoherent >= _t.incoherentSeconds : enough && coherence <= _t.coherentLo)
        SetPositions(Positions::NotCredible);
}

ShaderConstants Detector::BeginFrame(const CameraInput& in)
{
    const float dt = in.dt > 0 ? std::min(in.dt, _t.maxFrameSeconds) : 1.0f / 60.0f;
    _dt = dt;
    _depthAge += dt;
    _probeAge += dt;
    _signAge += dt;
    _worldToDepth = in.worldToDepth;

    float axes[3][3];
    const bool valid = in.valid && Normalize(in.right, axes[0]) && Normalize(in.up, axes[1]) &&
                       Normalize(in.forward, axes[2]) && std::isfinite(Dot3(in.position, in.position));

    if (!valid)
    {
        _havePrev = false;
    }
    else
    {
        // Float precision of the position, anything below is no movement
        _floor = 1e-6 * std::max(std::sqrt(Dot3(in.position, in.position)), 1.0);

        if (_havePrev)
        {
            double M[3][3], y[3], move[3];
            for (int i = 0; i < 3; i++)
            {
                move[i] = double(in.position[i]) - _prevPos[i];
                for (int j = 0; j < 3; j++)
                    M[i][j] = Dot3(_prevAxes[i], axes[j]) - (i == j ? 1.0 : 0.0);
            }
            for (int i = 0; i < 3; i++)
                y[i] = Dot3(_prevAxes[i], move);

            const double moveLength = std::sqrt(Dot3(move, move));
            const double cosAngle = std::clamp((M[0][0] + M[1][1] + M[2][2] + 2.0) * 0.5, -1.0, 1.0);
            const double angle = std::acos(cosAngle);

            // Across a reset the movement is whatever the game did in between
            if (in.reset)
                _haveLastMove = false;
            else
                UpdateCredibility(move, _floor, dt);

            // A movement far beyond the usual one, unless the rotation explains it (3rd person flick). Only positions
            // that follow the world can jump, noise has no usual movement to compare with
            const double avgLength = std::sqrt(Dot3(_avgWorld, _avgWorld));
            const bool jump = Credible() && _moveScale > 0 && moveLength > _t.jumpMoveRatio * _moveScale &&
                              moveLength > 3.0 * angle * avgLength && moveLength > 100.0 * _floor;
            const bool hard = in.reset || angle > _t.jumpAngleDeg * DegToRad || jump;
            // Zooming (aiming down sights) moves the camera along the view and changes its offset, the fits wait
            // until the field of view settles
            const bool zoom = _fovAvg > 0 && std::abs(in.tanHalfFovY - _fovAvg) > _t.zoomRatio * _fovAvg;

            if (moveLength > 10.0 * _floor)
            {
                _sinceMove = 0;
                if (!hard)
                    _moveScale =
                        _moveScale > 0 ? _moveScale + (moveLength - _moveScale) * (1.0 - std::exp(-dt)) : moveLength;
            }
            else
            {
                _sinceMove += dt;
            }

            if (hard)
            {
                Cut();
                _cutFrame = in.frameId;
            }
            else
            {
                if (zoom)
                    ResetFits();

                const double decay = std::exp(-dt / _t.windowSeconds);
                double prevAxes[3][3];
                for (int i = 0; i < 3; i++)
                    for (int j = 0; j < 3; j++)
                        prevAxes[i][j] = _prevAxes[i][j];
                _world.Add(M, prevAxes, y, decay, dt);

                Recent& r = _recent[in.frameId % 32];
                r.frameId = in.frameId;
                std::memcpy(r.M, M, sizeof(M));
                std::memcpy(r.y, y, sizeof(y));
                std::memcpy(r.axes, prevAxes, sizeof(prevAxes));
                r.dt = dt;
            }
        }

        std::memcpy(_prevAxes, axes, sizeof(axes));
        std::memcpy(_prevPos, in.position, sizeof(_prevPos));
        _fovAvg = _fovAvg > 0 ? _fovAvg + (in.tanHalfFovY - _fovAvg) * (1.0f - std::exp(-dt / 0.15f)) : in.tanHalfFovY;
        _havePrev = true;
    }

    // World units of the depth reference, from the parallax scale or from the two translations
    const bool credible = Credible();
    double worldPerDepth = credible && in.worldToDepth > 0 ? 1.0 / in.worldToDepth : 0.0;
    // Its size only: positions moving the other way than the motion vectors make it negative
    if (credible && worldPerDepth == 0 && _scaleDen > 0)
        worldPerDepth = std::abs(_scaleNum) / _scaleDen;
    _out.fastScale = credible && _scaleDen > 0 ? float(_scaleNum / _scaleDen) : 0.0f;

    // Unproven positions don't vote either way: a constant one says "turning never moves the camera" just like a
    // 1st person camera standing still
    const bool positionInformative = credible && _sinceMove < _t.positionStaleSeconds;
    _worldVerdict = positionInformative ? Evaluate(_world, _floor, _depthRef * worldPerDepth, true) : Verdict {};

    Integrate(dt);

    // The pivot the stats pass probes: the current hypothesis while there is one, else the long term offset
    ShaderConstants c {};
    const double* pivot = nullptr;
    double scale = 1.0;
    auto candidate = [](const Verdict& v) { return v.valid && v.o[2] < -3.0 * v.sigma; };
    if (candidate(_depthVerdict) && _depthAge < _t.statsFreshSeconds)
        pivot = _depthVerdict.o;
    else if (candidate(_worldVerdict) && worldPerDepth > 0)
    {
        pivot = _worldVerdict.o;
        scale = 1.0 / worldPerDepth;
    }
    else if (_avgDepthWeight > 0.2)
        pivot = _avgDepth;
    else if (_avgWorldWeight > 0.2 && worldPerDepth > 0)
    {
        pivot = _avgWorld;
        scale = 1.0 / worldPerDepth;
    }

    if (pivot && pivot[2] < 0)
    {
        for (int i = 0; i < 3; i++)
            c.pivotView[i] = float(-pivot[i] * scale);
        c.pivotView[3] = 1.0f;
    }

    return c;
}

void Detector::AddStats(const StatsInput& s)
{
    using namespace stats;

    if (s.frameId <= _cutFrame || !s.block)
        return;

    const uint32_t* b = s.block;
    const Recent& r = _recent[s.frameId % 32];
    const bool haveCamera = r.frameId == s.frameId;

    const uint32_t inliers = b[TInliers];
    const Translation tr = SolveTranslation(b);
    const double* t = tr.t;

    _out.mvFrame = s.frameId;
    _out.mvInliers = inliers;
    _out.mvSamples = b[TSamples];
    _out.mvUsed = false;
    _out.mvResidual = float(std::sqrt(tr.residualSolved));
    for (int i = 0; i < 3; i++)
        _out.mvTranslation[i] = float(t[i]);

    // Motion vectors that don't match the camera rotation closely lose most inliers whenever the camera turns, the
    // translation can't take up a rotation error
    if (haveCamera && b[TSamples] > 0 && (r.M[0][0] + r.M[1][1] + r.M[2][2] + 2.0) * 0.5 < std::cos(0.3 * DegToRad))
    {
        const float turnShare = float(double(inliers) / double(b[TSamples]));
        _turnShare = _turnShare < 0 ? turnShare : _turnShare + (turnShare - _turnShare) * 0.1f;
        _out.turnInlierShare = _turnShare;
    }

    if (!haveCamera || s.mvTrust < _t.minMvTrust)
        return;

    // Pivot probe and locked samples
    auto share = [](uint32_t part, uint32_t all) { return float(double(part) / double(all)); };
    _probeAt = b[PSamples] >= 30 ? share(b[PAt], b[PSamples]) : -1.0f;
    _lockPivot = b[PLockValid] >= 30 ? share(b[PLocked], b[PLockValid]) : -1.0f;
    _lockCenter = b[CLockValid] >= 40 ? share(b[CLocked], b[CLockValid]) : -1.0f;
    _lockOuter = b[OLockValid] >= 40 ? share(b[OLocked], b[OLockValid]) : 0.0f;
    _probeAge = 0;

    // Near quantile (25 %) of the centre depth, sky left out
    uint32_t solid = 0;
    for (uint32_t i = 0; i + 1 < DBins; i++)
        solid += b[DHist + i];
    _depthRef = 0;
    if (solid >= 20 && 10 * solid >= 3 * (solid + b[DHist + DBins - 1]))
    {
        uint32_t sum = 0;
        for (uint32_t i = 0; i + 1 < DBins; i++)
        {
            sum += b[DHist + i];
            if (sum * 4 >= solid)
            {
                _depthRef = s.cameraNear * std::exp2((float(i) + 0.5f) / DPerOctave);
                break;
            }
        }
    }

    // A translation that leaves most of the samples unexplained says nothing, the depth verdict ages
    if (!tr.solved || inliers < _t.minInliers || double(inliers) < _t.minInlierShare * double(b[TSamples]))
        return;

    _out.mvUsed = true;
    _depthNoise = _depthNoise > 0 ? _depthNoise + (tr.variance - _depthNoise) * 0.1 : tr.variance;

    _depth.Add(r.M, r.axes, t, std::exp(-r.dt / _t.windowSeconds), r.dt);
    _depthVerdict = Evaluate(_depth, std::sqrt(_depthNoise), _depthRef, false);
    _depthAge = 0;

    const double tt = Dot3(t, t);
    const double yy = Dot3(r.y, r.y);
    if (!(tt > 4.0 * _depthNoise))
        return;

    const double k = std::exp(-r.dt / 2.0);

    // Positions that haven't proven themselves against the motion vectors: the motion vectors clearly see the camera
    // move (the translation explains most of a noticeable motion beyond the rotation) and the positions sit still or
    // jitter (sign free, the movement may still be turned around)
    const bool clearlyMoving =
        tr.residualFree > double(_t.crossMotion) * _t.crossMotion && tr.residualSolved < 0.25 * tr.residualFree;
    if (clearlyMoving)
    {
        _crossYT = _crossYT * k + Dot3(r.y, t);
        _crossYY = _crossYY * k + yy;
        _crossTT = _crossTT * k + tt;
        _crossN = _crossN * k + 1.0;
    }

    if (_crossN >= _t.crossFrames)
    {
        const double cross = _crossYY > 0 ? _crossYT * _crossYT / (_crossYY * _crossTT) : 0.0;
        _out.positionCross = float(cross);
        if (!Credible() && cross < _t.crossLo)
            SetPositions(Positions::NotCredible);
    }

    if (!Credible())
        return;

    // World units per depth unit from the two translations of the same frame
    if (yy > 0)
    {
        _scaleNum = _scaleNum * k + Dot3(r.y, t);
        _scaleDen = _scaleDen * k + tt;
    }

    // How well one translation is a multiple of the other, frames where the camera doesn't move count too
    _pairYT = _pairYT * k + Dot3(r.y, t);
    _pairYY = _pairYY * k + yy;
    _pairTT = _pairTT * k + tt;

    // The same for the movement sign, only frames where both see the camera move
    if (yy > 0)
    {
        _signYT = _signYT * k + Dot3(r.y, t);
        _signYY = _signYY * k + yy;
        _signTT = _signTT * k + tt;
        _signN = _signN * k + 1.0;
        _signAge = 0;
    }
}

void Detector::NegatePositions()
{
    for (int i = 0; i < 3; i++)
    {
        _prevPos[i] = -_prevPos[i];
        _lastMove[i] = -_lastMove[i];
        _avgWorld[i] = -_avgWorld[i];
        _worldVerdict.o[i] = -_worldVerdict.o[i];
    }

    // Every regressor stays, every movement turns around
    for (int i = 0; i < Fit::K; i++)
        _world.sxy[i] = -_world.sxy[i];

    for (auto& r : _recent)
        for (int i = 0; i < 3; i++)
            r.y[i] = -r.y[i];

    _scaleNum = -_scaleNum;
    _pairYT = -_pairYT;
    _signYT = -_signYT;
    _crossYT = -_crossYT;
    _moveSign = -_moveSign;
    _out.movementSignWrong = _moveSign;
    _out.movementSignSuspect = _moveSign >= _t.signEnter;
}

void Detector::Integrate(float dt)
{
    const Verdict& w = _worldVerdict;
    const bool depthFresh = _depthAge < _t.statsFreshSeconds && _depthVerdict.valid;
    const Verdict& d = depthFresh ? _depthVerdict : Verdict {};

    // Leaving 3rd person takes 1st person evidence that has lasted a while: a chase camera swinging out with the
    // steering can look like a camera ahead of its pivot for a moment. Until the evidence has worn the 3rd person
    // state down it counts only in part, 3rd person evidence restores it
    const double held = _out.person == Person::Third ? _t.heldFirstShare + (1.0 - _t.heldFirstShare) * _worn : 1.0;
    auto rate = [&](const Verdict& v, const double* avg, double weight)
    {
        if (!v.valid)
            return 0.0;
        const bool mirrored = _t.mirroredIsThird && v.mirrored > v.third;
        const double turned[3] = { -v.o[0], -v.o[1], -v.o[2] };
        const double third =
            (mirrored ? v.mirrored : v.third) * Stability(mirrored ? turned : v.o, avg, weight) / _t.tauThird;
        return v.info * (third - v.first * held / _t.tauFirst);
    };

    const double rw = rate(w, _avgWorld, _avgWorldWeight);
    const double rd = rate(d, _avgDepth, _avgDepthWeight);

    // The positions decide when they are informative; the image can still say 3rd person against them
    // (a game that sends the pivot instead of the camera), 3rd person being the safe side. Only while the two
    // translations agree: motion vectors of the wrong scale leave part of the rotation in the translation, which
    // then turns with the camera like an orbit
    double r = w.valid ? rw : rd;
    const double agreement = _pairYY > 0 && _pairTT > 0 ? _pairYT * std::abs(_pairYT) / (_pairYY * _pairTT) : 0.0;
    if (w.valid && d.valid && rd > 0 && rd > rw)
        r = rw + (rd - rw) * Ramp(agreement, _t.agreementLo, _t.agreementHi);

    // 3rd person needs something at the pivot depth where the pivot projects (the character, the vehicle).
    // A fake offset (locomotion inertia, head bob, a neck) puts the pivot into thin air
    if (r > 0 && _probeAge < _t.statsFreshSeconds && _probeAt >= 0)
        r *= 0.15 + 1.1 * Ramp(_probeAt, 0.03, 0.2);

    // Without informative rotation: something in the middle keeps its place while the world moves past it,
    // and the outer part of the screen doesn't (that would be a cockpit, an elevator, a moving platform)
    // The reverse, the screen edges stay with the camera but the middle doesn't, is a cockpit or a cabin
    if (std::max(w.info, d.info) < 0.3f && _probeAge < _t.statsFreshSeconds)
    {
        const float locked = std::max(_lockCenter, _lockPivot);
        if (locked >= 0)
        {
            r += Ramp(locked - 2.0f * _lockOuter, 0.15, 0.35) / _t.tauLocked;
            r -= Ramp(_lockOuter - locked, 0.2, 0.4) / _t.tauLocked;
        }
    }

    _evidence = float(std::clamp(_evidence + r * dt, double(-_t.evidenceMax), double(_t.evidenceMax)));

    const double firstNow = std::max(w.valid ? w.info * w.first : 0.0f, d.valid ? d.info * d.first : 0.0f);
    const double thirdNow = std::max(w.valid ? w.info * w.third : 0.0f, d.valid ? d.info * d.third : 0.0f);
    _worn = thirdNow >= 0.3 ? 0.0f : float(std::min(_worn + dt * firstNow / _t.heldSeconds, 1.0));

    if (_evidence >= _t.enterThird)
        _out.person = Person::Third;
    else if (_evidence <= -_t.enterFirst)
        _out.person = Person::First;

    // Movement sign: whether the motion vector translation goes with the position movement, and which side of the
    // camera a clear orbit is on (weighted by signMirrorWeight). The motion vectors don't depend on the positions, a
    // 1st person camera moving around confirms or contradicts the sign as well as an orbit
    double signRate = w.valid ? w.info * (_t.signMirrorWeight * w.mirrored - w.third) : 0.0;
    double correlation = 0.0;
    if (_signN >= _t.signCorrSamples && _signYY > 0 && _signTT > 0)
    {
        correlation = _signYT / std::sqrt(_signYY * _signTT);
        if (_signAge < _t.statsFreshSeconds)
            signRate +=
                Ramp(-correlation, _t.signCorrLo, _t.signCorrHi) - Ramp(correlation, _t.signCorrLo, _t.signCorrHi);
    }
    _moveSign = float(std::clamp(_moveSign + signRate * dt / _t.signSeconds, -1.0, 1.0));
    _out.movementSignWrong = _moveSign;
    _out.movementSignSuspect = _moveSign >= _t.signEnter;
    _out.movementCorrelation = float(correlation);

    // Long term offsets, from the frames that look like 3rd person
    auto average = [&](const Verdict& v, double* avg, double& weight)
    {
        if (!v.valid || v.third < 0.3f)
            return;
        const double k = 1.0 - std::exp(-dt * v.info * v.third / _t.offsetSecondsAvg);
        for (int i = 0; i < 3; i++)
            avg[i] += (v.o[i] - avg[i]) * (weight > 0 ? k : 1.0);
        weight = std::min(weight + k, 1.0);
    };
    average(w, _avgWorld, _avgWorldWeight);
    average(d, _avgDepth, _avgDepthWeight);

    _out.thirdPerson = _out.person == Person::Third || (_out.person == Person::Unknown && _t.unknownIsThirdPerson);
    _out.evidence = _evidence / _t.evidenceMax;
    _out.confidence = std::abs(_out.evidence);

    _out.offsetValid = _avgWorldWeight > 0.2;
    _out.offsetDepthValid = _avgDepthWeight > 0.2;
    for (int i = 0; i < 3; i++)
    {
        _out.offset[i] = float(_avgWorld[i]);
        _out.offsetDepth[i] = float(_avgDepth[i]);
    }
    // Only one of them known: the parallax scale converts
    if (!_out.offsetValid && _out.offsetDepthValid && _worldToDepth > 0)
    {
        for (int i = 0; i < 3; i++)
            _out.offset[i] = float(_avgDepth[i] / _worldToDepth);
        _out.offsetValid = true;
    }
    _out.offsetConfidence = float(std::max(_avgWorldWeight, _avgDepthWeight));

    _out.worldInfo = w.info;
    _out.worldThird = w.third;
    _out.worldFirst = w.first;
    _out.worldMirrored = w.mirrored;
    _out.depthInfo = d.info;
    _out.depthThird = d.third;
    _out.depthFirst = d.first;
    for (int i = 0; i < 3; i++)
    {
        _out.worldO[i] = float(w.o[i]);
        _out.depthO[i] = float(d.o[i]);
    }
    _out.worldRho = w.rho;
    _out.worldSigma = w.sigma;
    _out.worldSpeedRef = w.speedRef;
    _out.worldDepthRef = w.depthRef;
    _out.depthRho = d.rho;
    _out.depthSigma = d.sigma;
    _out.depthSpeedRef = d.speedRef;
    _out.depthDepthRef = d.depthRef;
    _out.probeAt = _probeAt;
    _out.lockedCenter = std::max(_lockCenter, _lockPivot);
    _out.lockedOuter = _lockOuter;
}

} // namespace persondetect
