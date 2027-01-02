// Pairs the render-time camera of a frame (Streamline / FSR constants, no frame id that the game thread knows) with
// the game thread camera sample it was rendered from, by comparing orientation. Gives:
//   - the CameraLatch sequence number to label the rendered frame with, from the same numbering as the newest game
//     thread camera, so the warp is computed between two cameras of one numbering and convention;
//   - the lag in game thread samples between the newest camera and the rendered one (expected 1-2);
//   - the sign conventions of the render-time basis and the mapping of game thread positions into the render-time
//     positions, whose origin is arbitrary and can move (only their differences are used);
//   - a health verdict: the game thread source is only trusted while nearly every rendered frame finds its sample.
//
// CameraSource adds the hand over between the two CameraLatch publishers on top. Neither class is thread safe, the
// caller serialises every call. No platform or OptiScaler dependencies.
#pragma once

#include "ue_camera_core.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace uecam
{

struct BasisSample
{
    uint32_t id = 0;       // sample number, 0 = empty slot
    uint32_t latchSeq = 0; // CameraLatch sequence number it was published with, 0 = not published
    double position[3] {}; // game thread world position
    float forward[3] {};
    float right[3] {};
    float up[3] {};
};

struct MatchResult
{
    bool matched = false;
    uint32_t id = 0;          // matched sample
    uint32_t latchSeq = 0;    // its CameraLatch sequence number, 0 = it was not published
    int lag = -1;             // how many samples newer than the matched one there were
    bool hasPosition = false; // position replaces the render-time one, see Positions::GameThread
    float position[3] {};
};

class CameraMatcher
{
  public:
    static constexpr int kHistory = 64;
    static constexpr int kWindow = 120;      // rendered frames the match rate is taken over
    static constexpr float kMinRate = 0.95f; // share of them that has to find its sample
    static constexpr float kMaxLag = 4.0f;   // samples
    static constexpr int kPositionPairs = 30;

    enum class Positions
    {
        Unknown,      // not enough movement seen, mapped 1:1 (both are world units of the same axes)
        Verified,     // render-time movement follows the game thread movement, mapped with the learned scale
        Contradicted, // they disagree, the published position stays at the newest rendered one
        GameThread,   // the render-time ones don't follow the camera, rendered frames get their sample's position
    };

    float maxAngleDeg = 0.05f; // the rendered camera is the game thread one, rounding aside

    // The caller gives rendered frames MatchResult::position, allows Positions::GameThread
    bool replacePositions = false;

  private:
    BasisSample history[kHistory] {};
    uint32_t count = 0; // samples added

    // statistics over the last kWindow rendered frames
    bool window[kWindow] {};
    int windowPos = 0, windowFilled = 0, windowMatched = 0;
    float lagAverage = -1.0f;

    // learned: +1 or -1 once a rendered frame matched, 0 unknown
    float forwardSign = 0.0f, rightSign = 0.0f, upSign = 0.0f;

    // the newest matched rendered frame: its render-time position and the game thread position of its sample
    bool anchored = false;
    float anchorRendered[3] {};
    double anchorGame[3] {};

    // render-time against game thread movement between matched frames
    static constexpr int kRatios = 31;
    static constexpr float kUnrelated = 0.3f;
    int positionPairs = 0;
    float positionAgreement = 0.0f; // average of pairs that move along the same line by the usual ratio
    float positionCollinear = 0.0f; // average of pairs that move along the same line at all
    float positionScale = 0.0f;     // median render-time / game thread movement ratio of the recent collinear pairs
    float ratios[kRatios] {};
    int ratioCount = 0, ratioPos = 0;

    // Positions::GameThread: positions are the game thread ones relative to an origin that continues the render-time
    // position of the frame it started with. Stays on, the games that need it never send usable positions
    bool gamePositions = false;
    double gameOrigin[3] {};
    bool hasHeld = false; // the newest matched frame's position, for frames that match no sample
    float held[3] {};

    // some inputs report a frame's camera more than once
    bool hasLastRendered = false;
    float lastRendered[12] {};
    MatchResult lastResult;

    static float Dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

    // sin of the angle between two directions; small angles stay accurate in float, unlike 1 - cos
    static float SinAngle(const float a[3], const float b[3])
    {
        float c[3] = { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
        float len = std::sqrt(Dot(a, a) * Dot(b, b));
        return len > 0.0f ? std::sqrt(Dot(c, c)) / len : 1.0f;
    }

    // same direction (sign +1), opposite (-1), or neither within the tolerance (0)
    static float Aligned(const float a[3], const float b[3], float sinMax, float knownSign)
    {
        const float d = Dot(a, b);
        if (!(SinAngle(a, b) <= sinMax) || d == 0.0f)
            return 0.0f;
        const float sign = d > 0.0f ? 1.0f : -1.0f;
        return knownSign == 0.0f || knownSign == sign ? sign : 0.0f;
    }

    void Record(bool matched)
    {
        if (windowFilled == kWindow)
            windowMatched -= window[windowPos];
        else
            windowFilled++;
        window[windowPos] = matched;
        windowMatched += matched;
        windowPos = (windowPos + 1) % kWindow;
    }

    float ScaleForMapping() const
    {
        switch (PositionState())
        {
        case Positions::Verified:
            return positionScale;
        case Positions::Contradicted:
            return 0.0f;
        default:
            return 1.0f;
        }
    }

    void LearnPositions(const float rendered[3], const double game[3])
    {
        if (anchored)
        {
            double dr[3], dg[3];
            for (int i = 0; i < 3; i++)
            {
                dr[i] = double(rendered[i]) - double(anchorRendered[i]);
                dg[i] = game[i] - anchorGame[i];
            }
            const double nr = std::sqrt(dr[0] * dr[0] + dr[1] * dr[1] + dr[2] * dr[2]);
            const double ng = std::sqrt(dg[0] * dg[0] + dg[1] * dg[1] + dg[2] * dg[2]);

            // Half a world unit (UE: 5 mm) is well above the float rounding of the render-time positions
            if (ng >= 0.5 && std::isfinite(nr) && std::isfinite(ng))
            {
                const double dot = dr[0] * dg[0] + dr[1] * dg[1] + dr[2] * dg[2];
                const double cosine = nr > 0.0 ? dot / (nr * ng) : 0.0;
                const float ratio = float(dot / (ng * ng));
                const bool collinear = std::fabs(cosine) >= 0.95 && std::isfinite(ratio);

                // A moved render-time origin can look like a movement along the same line, the median of the recent
                // ratios ignores such single pairs
                if (collinear)
                {
                    ratios[ratioPos] = ratio;
                    ratioPos = (ratioPos + 1) % kRatios;
                    ratioCount = ratioCount < kRatios ? ratioCount + 1 : kRatios;

                    float sorted[kRatios];
                    std::memcpy(sorted, ratios, sizeof(float) * size_t(ratioCount));
                    std::nth_element(sorted, sorted + ratioCount / 2, sorted + ratioCount);
                    positionScale = sorted[ratioCount / 2];
                }

                const bool agree = collinear && std::fabs(ratio - positionScale) <= 0.1f * std::fabs(positionScale);
                positionPairs = positionPairs < 1000000 ? positionPairs + 1 : positionPairs;
                positionAgreement += ((agree ? 1.0f : 0.0f) - positionAgreement) * 0.05f;
                positionCollinear += ((collinear ? 1.0f : 0.0f) - positionCollinear) * 0.05f;
            }
        }

        anchored = true;
        std::memcpy(anchorRendered, rendered, sizeof(anchorRendered));
        std::memcpy(anchorGame, game, sizeof(anchorGame));
    }

    // Some games send a constant or noise as the render-time position. Positions that move along the game thread's
    // line by a changing ratio are left alone, there a neighbouring sample may have been matched
    void CheckGamePositions(const float rendered[3], const double game[3])
    {
        if (gamePositions || !replacePositions || PositionState() != Positions::Contradicted ||
            positionCollinear >= kUnrelated)
            return;

        gamePositions = true;
        for (int i = 0; i < 3; i++)
            gameOrigin[i] = game[i] - double(rendered[i]);
    }

    void GamePosition(const BasisSample& s, float position[3]) const
    {
        for (int i = 0; i < 3; i++)
            position[i] = float(s.position[i] - gameOrigin[i]);
    }

  public:
    // For another camera manager: everything is learned again, except that the game's positions are unusable
    void Restart()
    {
        CameraMatcher fresh;
        fresh.maxAngleDeg = maxAngleDeg;
        fresh.replacePositions = replacePositions;
        fresh.gamePositions = gamePositions;
        std::memcpy(fresh.gameOrigin, gameOrigin, sizeof(gameOrigin));
        *this = fresh;
    }

    void AddGameThread(const BasisSample& s)
    {
        history[count % kHistory] = s;
        count++;
    }

    // Newest sample, nullptr when there is none
    const BasisSample* Newest() const { return count ? &history[(count - 1) % kHistory] : nullptr; }

    MatchResult MatchRendered(const float position[3], const float forward[3], const float right[3], const float up[3])
    {
        float key[12];
        std::memcpy(key, position, 12);
        std::memcpy(key + 3, forward, 12);
        std::memcpy(key + 6, right, 12);
        std::memcpy(key + 9, up, 12);
        if (hasLastRendered && std::memcmp(key, lastRendered, sizeof(key)) == 0)
            return lastResult;

        const float sinMax = std::sin(maxAngleDeg * 3.14159265f / 180.0f);
        const uint32_t n = count < kHistory ? count : kHistory;

        // Walking without turning leaves several samples with the same orientation: the one whose position is where
        // the render-time movement since the last match predicts wins, then the one closest to the usual lag
        const bool usePositions =
            anchored && PositionState() != Positions::Contradicted && PositionState() != Positions::GameThread;
        const float scale = ScaleForMapping();
        double predicted[3] {};
        if (usePositions)
            for (int i = 0; i < 3; i++)
                predicted[i] = anchorGame[i] + (double(position[i]) - double(anchorRendered[i])) / double(scale);

        int best = -1;
        double bestDistance = 0.0;
        float bestLagScore = 0.0f;
        float signs[3] {};

        for (uint32_t k = 0; k < n; k++) // k = how many samples older than the newest
        {
            const BasisSample& s = history[(count - 1 - k) % kHistory];
            if (s.id == 0)
                continue;

            const float f = Aligned(s.forward, forward, sinMax, forwardSign);
            const float u = f != 0.0f ? Aligned(s.up, up, sinMax, upSign) : 0.0f;
            const float r = u != 0.0f ? Aligned(s.right, right, sinMax, rightSign) : 0.0f;
            if (r == 0.0f)
                continue;

            double distance = 0.0;
            if (usePositions)
                for (int i = 0; i < 3; i++)
                    distance += (s.position[i] - predicted[i]) * (s.position[i] - predicted[i]);

            // identical cameras (no movement) match many samples: prefer the usual lag
            const float lagScore = lagAverage < 0.0f ? float(k) : std::fabs(float(k) - lagAverage);
            const bool closer = best < 0 || distance < bestDistance - 0.01 ||
                                (std::fabs(distance - bestDistance) <= 0.01 && lagScore < bestLagScore);
            if (closer)
            {
                best = int(k);
                bestDistance = distance;
                bestLagScore = lagScore;
                signs[0] = f;
                signs[1] = r;
                signs[2] = u;
            }
        }

        Record(best >= 0);

        MatchResult result;
        if (best >= 0)
        {
            const BasisSample& s = history[(count - 1 - uint32_t(best)) % kHistory];
            forwardSign = signs[0];
            rightSign = signs[1];
            upSign = signs[2];
            lagAverage = lagAverage < 0.0f ? float(best) : lagAverage * 0.9f + float(best) * 0.1f;
            LearnPositions(position, s.position);
            CheckGamePositions(position, s.position);

            if (gamePositions)
            {
                GamePosition(s, held);
                hasHeld = true;
            }

            result.matched = true;
            result.id = s.id;
            result.latchSeq = s.latchSeq;
            result.lag = best;
        }
        else if (windowFilled == kWindow && windowMatched == 0)
        {
            // Nothing matched for a whole window: the conventions may have been learned from a wrong first match
            forwardSign = rightSign = upSign = 0.0f;
        }

        // Without a sample the frame stays where the last one was, going back to the render-time position for one
        // frame would be a jump
        if (gamePositions && hasHeld)
        {
            result.hasPosition = true;
            std::memcpy(result.position, held, sizeof(held));
        }

        hasLastRendered = true;
        std::memcpy(lastRendered, key, sizeof(key));
        lastResult = result;
        return result;
    }

    // A game thread sample in the render-time convention: the basis turned around like the rendered one, the position
    // as the render-time position of the newest matched frame plus the game thread movement since its sample, or the
    // game thread position itself with Positions::GameThread. False until a rendered frame has matched.
    bool MapToRendered(const BasisSample& s, float position[3], float right[3], float up[3], float forward[3]) const
    {
        if (!anchored || forwardSign == 0.0f || rightSign == 0.0f || upSign == 0.0f)
            return false;

        const double scale = ScaleForMapping();
        for (int i = 0; i < 3; i++)
        {
            position[i] = float(double(anchorRendered[i]) + scale * (s.position[i] - anchorGame[i]));
            right[i] = s.right[i] * rightSign;
            up[i] = s.up[i] * upSign;
            forward[i] = s.forward[i] * forwardSign;
        }

        if (gamePositions)
            GamePosition(s, position);

        return std::isfinite(position[0]) && std::isfinite(position[1]) && std::isfinite(position[2]);
    }

    // Starts the match rate over, so that it has to hold for a whole window again
    void ResetWindow()
    {
        std::memset(window, 0, sizeof(window));
        windowPos = windowFilled = windowMatched = 0;
    }

    Positions PositionState() const
    {
        if (gamePositions)
            return Positions::GameThread;
        if (positionPairs < kPositionPairs)
            return Positions::Unknown;
        if (positionAgreement >= 0.9f && std::fabs(positionScale) >= 1e-3f)
            return Positions::Verified;
        return positionAgreement < 0.5f ? Positions::Contradicted : Positions::Unknown;
    }

    float PositionScale() const { return positionScale; }
    float Lag() const { return lagAverage; }
    float MatchRate() const { return windowFilled ? float(windowMatched) / float(windowFilled) : 0.0f; }
    int WindowFilled() const { return windowFilled; }
    float ForwardSign() const { return forwardSign; }
    float RightSign() const { return rightSign; }
    float UpSign() const { return upSign; }

    bool Healthy() const
    {
        return windowFilled >= kWindow && MatchRate() >= kMinRate && lagAverage >= 0.0f && lagAverage <= kMaxLag;
    }
};

// The game thread camera as the CameraLatch publisher. While it is healthy every new game thread sample is published
// (mapped into the render-time convention) and rendered frames are labelled with the sequence number of their matched
// sample; otherwise nothing is published here and the render-time camera is published by the caller as usual. Both
// publish into the one CameraLatch numbering, so the comparison of a rendered frame's number with the newest one stays
// valid across the hand over:
//   - it starts after a rendered frame (that frame is still published by the caller), so every game thread number
//     comes after the render-time numbers of frames that are already labelled;
//   - a rendered frame whose sample was taken before the start has no number (0, no camera) for its frame;
//   - when it stops, the caller publishes again, after every game thread number.
class CameraSource
{
  public:
    using PublishFn = uint32_t (*)(void* context, const float position[3], const float right[3], const float up[3],
                                   const float forward[3]);

    struct Rendered
    {
        bool handled = false; // the game thread source is the publisher, seq labels the frame
        uint32_t seq = 0;
        MatchResult match;
        int transition = 0; // +1 publishing from the next sample on, -1 stopped
    };

  private:
    PublishFn publish;
    void* context;
    CameraMatcher matcher;
    bool active = false;
    uint32_t nextId = 0;
    uint32_t samples = 0;

  public:
    // replacePositions: the caller gives rendered frames MatchResult::position when there is one
    CameraSource(PublishFn fn, void* ctx, bool replacePositions = false) : publish(fn), context(ctx)
    {
        matcher.replacePositions = replacePositions;
    }

    // A new game thread camera: location in world units, rotation pitch yaw roll in degrees
    void AddSample(const double location[3], const double rotation[3])
    {
        BasisSample s;
        std::memcpy(s.position, location, sizeof(s.position));
        CameraBasis(rotation, s.forward, s.right, s.up);
        Add(s);
    }

    // A new game thread camera given as its world position and basis vectors
    void AddBasisSample(const double position[3], const float forward[3], const float right[3], const float up[3])
    {
        BasisSample s;
        std::memcpy(s.position, position, sizeof(s.position));
        std::memcpy(s.forward, forward, sizeof(s.forward));
        std::memcpy(s.right, right, sizeof(s.right));
        std::memcpy(s.up, up, sizeof(s.up));
        Add(s);
    }

  private:
    void Add(BasisSample& s)
    {
        nextId = nextId == UINT32_MAX ? 1 : nextId + 1;
        s.id = nextId;

        if (active)
        {
            float position[3], right[3], up[3], forward[3];
            if (matcher.MapToRendered(s, position, right, up, forward))
                s.latchSeq = publish(context, position, right, up, forward);
        }

        matcher.AddGameThread(s);
        samples++;
    }

  public:
    // allowed: the game thread camera is being read from a live camera manager
    Rendered OnRendered(const float position[3], const float up[3], const float right[3], const float forward[3],
                        bool allowed)
    {
        Rendered r;
        r.match = matcher.MatchRendered(position, forward, right, up);

        const bool healthy = allowed && matcher.Healthy();

        if (active && !healthy)
        {
            Deactivate();
            r.transition = -1;
            return r;
        }

        if (!active && healthy)
        {
            active = true;
            r.transition = 1;
            return r;
        }

        if (active)
        {
            r.handled = true;
            r.seq = r.match.matched ? r.match.latchSeq : 0;
        }

        return r;
    }

    // Stops publishing, a new start needs a whole window of matches
    void Deactivate()
    {
        active = false;
        matcher.ResetWindow();
    }

    // Forgets everything learned, for another camera manager
    void Reset()
    {
        active = false;
        matcher.Restart();
    }

    bool Active() const { return active; }
    const CameraMatcher& Matcher() const { return matcher; }
    uint32_t Samples() const { return samples; }
};

} // namespace uecam
