#pragma once

#include "PeekSiteDiscovery.h"
#include "WaitPeekDiscovery.h"

#include <string>

// Orders discovered boundaries into the queue calibration tests one by one:
// wait -> Peek pairs first, then Peek sites that aren't already part of a pair.
class CandidateQueue
{
  public:
    enum class Source : uint32_t
    {
        WaitPeek,
        PeekSite
    };

    enum class Outcome : uint32_t
    {
        Pending,
        HealthRejected,
        NoResponse, // no Present moved with the delay
        Confirmed,
        UnsafeStopped,
        Interrupted,
        Skipped // one was confirmed, sample budget spent or A/B blocked
    };

    struct Candidate
    {
        Source source = Source::WaitPeek;
        WaitPeekDiscovery::Signature pair {};
        PeekSiteDiscovery::Site site {};
        uint32_t rank = 0;
        uint32_t coverage = 0;
    };

    static constexpr uint32_t MaxPairs = 3;
    static constexpr uint32_t MaxSites = 3;
    static constexpr uint32_t MaxCandidates = MaxPairs + MaxSites;
    static constexpr uint32_t MinCoverage = 95;

    struct Plan
    {
        std::array<Candidate, MaxCandidates> slots {};
        uint32_t count = 0;
    };

    // An overflowed table can't rank, use nothing from it
    static Plan Build(const WaitPeekDiscovery::Ranking& pairs, const PeekSiteDiscovery::Ranking& sites,
                      bool pairsOverflowed, bool sitesOverflowed)
    {
        Plan plan;

        if (pairsOverflowed || sitesOverflowed)
            return plan;

        uint32_t pairCount = 0;

        for (uint32_t i = 0; i < pairs.reported && pairCount < MaxPairs; ++i)
        {
            const auto& r = pairs.ranked[i];

            if (r.gate != WaitPeekDiscovery::Gate::Qualified || r.coveragePercent < MinCoverage)
                continue;

            auto& c = plan.slots[plan.count++];
            c.source = Source::WaitPeek;
            c.pair = r.signature;
            c.rank = i + 1;
            c.coverage = r.coveragePercent;
            pairCount++;
        }

        uint32_t siteCount = 0;

        for (uint32_t i = 0; i < sites.reported && siteCount < MaxSites; ++i)
        {
            const auto& r = sites.ranked[i];

            if (r.gate != PeekSiteDiscovery::Gate::Recognized || r.coveragePercent < MinCoverage)
                continue;

            bool duplicate = false;

            for (uint32_t j = 0; j < pairCount; ++j)
                duplicate |= plan.slots[j].pair.peekCaller == r.site.caller;

            if (duplicate)
                continue;

            auto& c = plan.slots[plan.count++];
            c.source = Source::PeekSite;
            c.site = r.site;
            c.rank = i + 1;
            c.coverage = r.coveragePercent;
            siteCount++;
        }

        return plan;
    }

    static bool SiteMatches(const Candidate& c, uintptr_t caller, uint32_t tid, uint32_t wide)
    {
        return c.source == Source::PeekSite && c.site.caller == caller && c.site.tid == tid && c.site.wide == wide;
    }

    // The game skips the wait of a pair in frames that have no slack, uneven ones with frame generation on. The pair's
    // Peek is the same boundary, found as a site then.
    static bool IsPairsPeek(const std::string& pairKey, const std::string& peekCaller)
    {
        return pairKey.starts_with("pair ") && pairKey.ends_with(" " + peekCaller);
    }

    // At least 95% of at least 30 fresh eligible Presents
    static bool HealthQualified(uint32_t hits, uint32_t presents)
    {
        return presents >= 30 && hits <= presents && uint64_t(hits) * 100 >= uint64_t(presents) * 95;
    }

    // 95% of the 240 Present budget is out of reach
    static bool HealthHopeless(uint32_t hits, uint32_t presents)
    {
        constexpr uint32_t limit = 240, required = 228;
        return presents >= 30 && presents <= limit && hits <= presents && hits + (limit - presents) < required;
    }

    static const char* SourceName(Source source) { return source == Source::WaitPeek ? "Wait->Peek" : "Site"; }

    static const char* OutcomeName(Outcome outcome)
    {
        switch (outcome)
        {
        case Outcome::Pending:
            return "Pending";
        case Outcome::HealthRejected:
            return "Health rejected";
        case Outcome::NoResponse:
            return "No response to delay";
        case Outcome::Confirmed:
            return "Confirmed";
        case Outcome::UnsafeStopped:
            return "Unsafe, stopped";
        case Outcome::Interrupted:
            return "Interrupted";
        case Outcome::Skipped:
            return "Skipped";
        }

        return "Unknown";
    }
};
