#ifndef __HYPERGEOMETRICPROBABILITYLOOKUP_H
#define __HYPERGEOMETRICPROBABILITYLOOKUP_H

#include "MinimalGrowthArray.h"
#include "PrjException.h"
#include "Parameters.h"
#include <array>
#include <vector>
#include <set>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <boost/thread/mutex.hpp>
#include <boost/thread/condition_variable.hpp>
#include <atomic>
#include <deque>
#include <functional>

/** Provides negative hypergeometric tail probabilities for tree-time scans.
    The hypergeometric parameters used here are:
      C = total cases in the study population,
      S = cases in the spatial branch across all time,
      T = cases in the time window across all branches,
      x = observed cases in the branch-window cluster.

    TreeScan's hypergeometric scan stores probabilities as negative values so the
    existing likelihood code can maximize the strongest cluster by transforming
    -P(tail) into a positive test statistic later. */
class HypergeometricProbabilityLookup {
public:
    typedef std::array<count_t, 7> CountByDay_t;
    static constexpr double PROBABILITY_UNSET = -99.0;
    /** Above this case count, calculating every possible S in a dense table can
        consume too much memory. Larger populations use the memoized on-demand path. */
    static constexpr int DENSE_LOOKUP_CASE_THRESHOLD = 5000;
    /** A convolved day-of-week PMF must sum to one. What counts as an acceptable deviation
        is a judgment, not a trigger: the noise floor is set by lgamma precision in the
        per-day PMF entries and rises with C - about 2e-9 at C=1e6 and 8e-9 at C=3e6, since
        the absolute error of lgamma(C_d) scales with its magnitude - so any fixed threshold
        needs revisiting as C grows. This value sits several decades above the floor measured
        at C=3e6, and genuine mass loss would be orders of magnitude larger again. Used by
        tests and as the yardstick for reading maxMassDeviation in a scan report. */
    static constexpr double MASS_CONSERVATION_TOLERANCE = 1e-6;
    /** Sample one acquisition in this many when timing how long the cache mutex is held.
        A power of two so the check is a mask. Hold time varies little between acquisitions
        of the same kind, so a sparse sample estimates the mean well at negligible cost. */
    static constexpr size_t CACHE_LOCK_HOLD_SAMPLE_INTERVAL = 1024;
    /** Separation between independently locked shards, in bytes. The largest cache line
        across the supported targets: 64 on x86-64, 128 on Apple Silicon. */
    static constexpr size_t CACHE_LINE_ALIGNMENT = 128;
    /** Default memory allowed for the temporary workspace of mixed hybrid day-of-week distributions, shared by
        every thread that builds one at the same time through a WorkspaceBudget: a build reserves its exact
        workspace and waits while that would exceed the budget. A single build larger than the whole budget is
        refused. This is workspace only - not the caches. 4 GiB on 64-bit builds; 1 GiB on 32-bit ones, whose
        address space could not hold more. */
    static constexpr size_t DEFAULT_HYBRID_WORKSPACE_BUDGET_BYTES =
        sizeof(size_t) >= 8 ? (static_cast<size_t>(1) << 30) * 4 : static_cast<size_t>(1) << 30;
    /** Trimmed hybrid builds. A mixed distribution is first built dropping every probability below a
        cutoff, with the dropped mass delta counted where it is dropped. All terms of the recursion are
        non-negative, so every computed tail lies in [true tail - delta, true tail]. A tail is answered
        from a trimmed build only when delta <= HYBRID_TRIM_RELATIVE_ACCURACY * tail; otherwise the next,
        finer build of the ladder is made. The ladder always ends with an exact build (cutoff 0).
        The 1e-200 level answers tails down to about 1e-188 while still storing only the bands, so the
        exact build - every row at full width, by far the slowest - is left for tails smaller still. */
    static constexpr size_t HYBRID_MAX_TRIM_LEVELS = 4;
    static constexpr double HYBRID_TRIM_RELATIVE_ACCURACY = 1e-12;
    static std::vector<double> defaultHybridTrimLadder() { return { 1e-30, 1e-80, 1e-200, 0.0 }; }

    /** Stage B of the workspace guard: a shared memory budget that hybrid builds reserve from before allocating.
        A build waits only while the bytes it needs are taken by other builds, and waiters are served in arrival
        order, so a large reservation is never starved by a stream of small ones. A request larger than the whole
        budget can never fit and fails at once. Waiting holds no other lock. Thread-safe. */
    class WorkspaceBudget {
    public:
        explicit WorkspaceBudget(size_t bytes) : _total(bytes) {}
        /** Reserves `bytes`, waiting while they don't fit. Returns false, reserving nothing, if bytes exceed the
            whole budget, or if cancel() becomes true while waiting (checked every CANCEL_POLL_MILLISECONDS). */
        bool acquire(size_t bytes, const std::function<bool()>& cancel = std::function<bool()>());
        void release(size_t bytes);
        void setTotal(size_t bytes);    // not while any reservation is held
        size_t total() const;
        size_t inUse() const;
        size_t peak() const;
        size_t waits() const;
        unsigned long long waitedNanoseconds() const;
        static constexpr unsigned int CANCEL_POLL_MILLISECONDS = 200;
    private:
        mutable boost::mutex _mutex;
        boost::condition_variable _changed;
        size_t _total, _inUse = 0, _peak = 0, _waits = 0;
        unsigned long long _waited = 0;
        std::deque<unsigned long long> _queue;  // tickets of waiting requests, oldest first
        unsigned long long _nextTicket = 0;
    };
    /** Holds a WorkspaceBudget reservation and releases it on scope exit, including when a build throws. */
    class WorkspaceReservation {
    public:
        WorkspaceReservation(WorkspaceBudget& budget, size_t bytes, const std::function<bool()>& cancel = std::function<bool()>())
            : _budget(budget), _bytes(bytes), _held(budget.acquire(bytes, cancel)) {}
        ~WorkspaceReservation() { if (_held) _budget.release(_bytes); }
        bool held() const { return _held; }
        WorkspaceReservation(const WorkspaceReservation&) = delete;
        WorkspaceReservation& operator=(const WorkspaceReservation&) = delete;
    private:
        WorkspaceBudget& _budget;
        size_t _bytes;
        bool _held;
    };

    /** Fixed population margins of the hybrid day-of-week analysis, in which only non-sparse nodes
        keep their weekday counts under randomization:
          totalByDay  = C_d,   all cases on weekday d,
          sparseByDay = C^S_d, the cases of sparse nodes on weekday d (the weekday slots the sparse
                               population fills collectively in every simulation),
          sparseTotal = N_S,   all cases of sparse nodes.
        These never change during an analysis. */
    struct HybridPopulationMargins {
        CountByDay_t totalByDay = { 0, 0, 0, 0, 0, 0, 0 };
        CountByDay_t sparseByDay = { 0, 0, 0, 0, 0, 0, 0 };
        count_t sparseTotal = 0;

        bool anySparse() const { return sparseTotal > 0; }
        bool allSparse() const { return sparseTotal > 0 && sparseByDay == totalByDay; }
        bool operator==(const HybridPopulationMargins& other) const {
            return totalByDay == other.totalByDay && sparseByDay == other.sparseByDay && sparseTotal == other.sparseTotal;
        }
        bool operator!=(const HybridPopulationMargins& other) const { return !(*this == other); }

        std::string toString() const {
            std::stringstream buffer;
            buffer << "C_d=["; for (int x : totalByDay) buffer << x << ','; buffer << "]";
            buffer << ";C^S_d=["; for (int x : sparseByDay) buffer << x << ','; buffer << "]";
            buffer << ";N_S=" << sparseTotal;
            return buffer.str();
        }
    };

    /** Exact bytes a mixed hybrid distribution allocates while it is being built: the two
        (sparse cases placed, cut cases in window) state buffers of the weekday-split recursion,
        the largest single-weekday table, the final PMF and its tails. Computed with overflow
        checks before anything is allocated; overflow means the request cannot be represented at all. */
    struct HybridWorkspaceEstimate {
        bool overflow = false;
        size_t jointCells = 0;   // (min(B, N_S - B) + 1) * (X_max + 1), one state buffer
        size_t dayCells = 0;     // largest per-weekday table of X_d given W_d
        size_t pmfTerms = 0;     // X_max + 1, the longest possible PMF of X
        size_t bytes = 0;        // total workspace, in bytes
    };
    /** epsilon is the build's cutoff. For an exact build (0) the estimate is a strict upper bound: every row of
        the state and weekday tables at its full width. A trimmed build stores each row only over the band that
        holds probability, so its estimate uses the band widths trimming leaves - about 2 sqrt(2 ln(1/epsilon))
        standard deviations of the quantity each band spans, with a margin - and is an estimate, not a bound;
        builds record what they actually used (HybridStatistics::maxActualWorkspaceBytes). */
    static HybridWorkspaceEstimate estimateHybridWorkspace(
        const HybridPopulationMargins& population, const CountByDay_t& windowByDay, const CountByDay_t& nonSparseByDay, count_t sparseCases,
        double epsilon = 0.0
    );

    /** Cache key of a hybrid day-of-week distribution. Every field is a fixed margin of a candidate
        cut and window - T_d from the window, A_d and B from the cut's direct-node membership - so the
        number of keys is bounded by the candidate collection and does not grow with simulations.
        The realized count x is an index into the cached tails, never part of the key. The population
        margins are not in the key because they are fixed for the lookup; changing them clears the cache. */
    struct HybridMarginKey {
        Parameters::ScanRateType scanrate;
        CountByDay_t windowByDay;     // T_d
        CountByDay_t nonSparseByDay;  // A_d
        count_t sparseCases;          // B

        bool operator==(const HybridMarginKey& other) const {
            return scanrate == other.scanrate && windowByDay == other.windowByDay &&
                   nonSparseByDay == other.nonSparseByDay && sparseCases == other.sparseCases;
        }
        std::string toString() const {
            std::stringstream buffer;
            buffer << "T_d=["; for (int x : windowByDay) buffer << x << ','; buffer << "]";
            buffer << ";A_d=["; for (int x : nonSparseByDay) buffer << x << ','; buffer << "]";
            buffer << ";B=" << sparseCases;
            return buffer.str();
        }
    };
    struct HybridMarginKeyHash {
        size_t operator()(const HybridMarginKey& key) const;
    };
    /** True when these margins take the general (mixed) path of getHybridProbabilityFor rather than one of
        its exact shortcuts: the population has sparse cases, not every case is sparse, and 0 < B < N_S.
        getHybridProbabilityFor dispatches with this same test, so the two cannot disagree. */
    bool isGeneralHybridCase(count_t sparseCases) const {
        return _hybrid_population.anySparse() && !_hybrid_population.allSparse() &&
               sparseCases > 0 && sparseCases != _hybrid_population.sparseTotal;
    }
    /** Estimated seconds for one build of these margins at the given cutoff (by default 1e-30, the first level), from
        a model of the recursion's trimmed loop widths fitted to timed level-0 builds (see the definition). Other
        cutoffs scale the widths as a normal tail would, and cutoff 0 (exact) uses the full widths; those are
        extrapolations. For ordering prebuilds and estimating their progress only - never used for a result. Rough:
        within a factor of about 1.3 on the level-0 cuts it was fitted to. */
    static double estimateHybridBuildCost(
        const HybridPopulationMargins& population, const CountByDay_t& windowByDay, const CountByDay_t& nonSparseByDay, count_t sparseCases,
        double epsilon = 1e-30
    );
    /** The default workspace budget for a machine with this much physical memory (0 if unknown): a quarter of it, but
        never less than DEFAULT_HYBRID_WORKSPACE_BUDGET_BYTES. 32-bit builds always get the default, since their
        address space could not hold more. */
    static size_t recommendedHybridWorkspaceBudget(unsigned long long physicalMemoryBytes);

    /** Diagnostics for the general (mixed-branch) hybrid day-of-week path. Requests that reduce
        to an existing distribution are counted by that distribution's own statistics instead. */
    struct HybridStatistics {
        size_t requests = 0;              // general-path requests
        size_t cacheHits = 0;             // general path, distribution already cached
        size_t cacheMisses = 0;           // general path, a level built on request (not by the prebuild)
        size_t prebuilt = 0;              // first-level distributions built by prebuildHybridDistributions
        size_t entries = 0;               // distinct hybrid distributions cached
        size_t cacheBytes = 0;            // estimated bytes held by the hybrid distribution cache
        size_t cachedTailTerms = 0;
        size_t maxJointCells = 0;         // largest state buffer cells estimated for a build that ran
        size_t maxWorkspaceBytes = 0;     // largest workspace estimated (and reserved) for a build that ran
        size_t workspaceLimitBytes = 0;   // per-build limit in force
        size_t workspaceRejections = 0;   // builds refused because they exceed the limit
        unsigned long long buildNanoseconds = 0;
        unsigned long long maxBuildNanoseconds = 0;
        size_t massConservationChecks = 0;
        double maxMassDeviation = 0.0;    // |1 - (mass + removed mass)|, so it also checks the trimming account
        size_t invalidRequests = 0;
        std::vector<double> trimLadder;   // cutoff of each level, the last 0 (exact)
        std::array<size_t, HYBRID_MAX_TRIM_LEVELS> levelBuilds{};                // builds made at each level
        std::array<unsigned long long, HYBRID_MAX_TRIM_LEVELS> levelNanoseconds{};
        size_t finerLevelAnswers = 0;     // requests answered by a level past the first
        double maxRemovedMass = 0.0;      // largest mass dropped by one trimmed build
        size_t workspacePeakBytes = 0;    // most workspace reserved at once, across threads (estimates, not use)
        size_t workspaceWaits = 0;        // builds that had to wait for workspace
        unsigned long long workspaceWaitNanoseconds = 0;
        size_t maxActualWorkspaceBytes = 0;   // most workspace one build actually allocated
        size_t workspaceOverEstimate = 0;     // builds that allocated more than they reserved
        double maxWorkspaceRatio = 0.0;       // largest actual / estimated workspace of a build
    };

    /** Result of prebuildHybridDistributions. */
    struct HybridPrebuildStatistics {
        size_t keys = 0;                  // keys given
        size_t built = 0;                 // builds made (level 0, or for the finer-level prebuild every level)
        size_t alreadyCached = 0;         // keys needing no build: what they need was already cached
        size_t impossible = 0;            // keys whose margins admit no distribution
        size_t notStarted = 0;            // keys left when the prebuild stopped early (cancel or error)
        unsigned int threads = 0;
        double wallSeconds = 0.0, buildSeconds = 0.0, estimatedSeconds = 0.0;
        size_t workspacePeakBytes = 0, workspaceWaits = 0;
        double workspaceWaitSeconds = 0.0;
        std::array<size_t, HYBRID_MAX_TRIM_LEVELS> levelBuilt{}; // builds made at each level of the ladder
    };

    /** Progress of a prebuild, reported about once a second from the calling thread while the workers run, and once
        more when they finish. fractionDone weights each key by its estimated build cost, and credits builds under way
        by how long they have run against their calibrated estimate, so the largest keys - built first - do not make
        the start look stalled. remainingSeconds is negative while there is too little to go on. */
    struct HybridPrebuildProgress {
        size_t keys = 0;                  // keys to process
        size_t keysDone = 0;              // keys finished (built, or needing nothing)
        size_t builds = 0;                // builds made so far
        size_t finerBuilds = 0;           // of those, levels past the first
        unsigned int threads = 0;         // workers
        unsigned int threadsBuilding = 0; // workers building (or waiting for workspace) right now
        bool queueEmpty = false;          // nothing left to start: only the builds under way remain
        double fractionDone = 0.0;        // 0..1
        double elapsedSeconds = 0.0;
        double remainingSeconds = -1.0;   // estimate; negative when unknown
        bool finished = false;            // the final report, after every worker has stopped
    };
    typedef std::function<void(const HybridPrebuildProgress&)> HybridProgressCallback;

    /** The counts x the observed scan will ask of one key (prebuildHybridFinerLevels). */
    struct HybridAnswerRequest {
        HybridMarginKey key;
        std::vector<count_t> counts;
    };

    struct ProbabilityCacheStatistics {
        enum CacheType { NONE, SCALAR_ON_DEMAND, STRATIFIED_DAY_OF_WEEK };

        CacheType cacheType = NONE;
        size_t C = 0;
        size_t T = 0;
        size_t entries = 0;
        size_t estimatedMemoryBytes = 0;
        /** Per-tier split of estimatedMemoryBytes for the stratified path, which they sum
            to. Kept separate because the tiers scale differently: the final tail cache grows
            with the number of distinct (margins, x) pairs, while the margin set cache grows
            with both the number of margin sets and the size of each convolved distribution. */
        size_t tailCacheBytes = 0;
        size_t marginSetCacheBytes = 0;
        size_t dayPmfCacheBytes = 0;
        size_t requests = 0;
        size_t cacheHits = 0;
        size_t cacheMisses = 0;
        size_t invalidRequests = 0;
        /** Tail outcomes for the stratified path. outOfSupportRequests and
            noDistributionRequests are the two conditions that yield PROBABILITY_UNSET and
            together they sum to invalidRequests. underflowRequests is NOT invalid: those
            requests return a probability clamped to the smallest representable value because
            the true tail was too small to hold. It is tracked because every cluster clamped
            that way ties with the others and cannot be ranked against them, so a non-zero
            value is what would justify carrying an explicit log scale through the
            convolution. */
        size_t outOfSupportRequests = 0;
        size_t underflowRequests = 0;
        size_t noDistributionRequests = 0;
        size_t tailEvaluations = 0;
        size_t totalTailTerms = 0;
        size_t maxTailTerms = 0;
        size_t dayPmfRequests = 0;
        size_t dayPmfCacheEntries = 0;
        size_t dayPmfCacheHits = 0;
        size_t dayPmfCacheMisses = 0;
        size_t uniqueDayPmfMargins = 0;
        size_t dayPmfReuseOpportunities = 0;
        size_t uniqueStratifiedMarginSets = 0;
        size_t stratifiedMarginSetReuseOpportunities = 0;
        size_t totalDayPmfTerms = 0;
        size_t maxDayPmfTerms = 0;
        size_t convolutionCount = 0;
        size_t totalConvolutionInputTerms = 0;
        size_t totalCombinedPmfSize = 0;
        size_t maxCombinedPmfSize = 0;
        /** Total doubles held by each cache. The totalDayPmfTerms and totalCombinedPmfSize
            figures above are weighted by request and by convolution stage, so they describe
            the distributions being evaluated rather than the ones being stored - cached day
            PMFs run several times larger than their request-weighted average, because common
            margins are small and rare margins are large. These are entry-weighted and are
            the ones to reason about memory with. */
        size_t cachedDayPmfTerms = 0;
        size_t cachedMarginSetTailTerms = 0;
        /** Mass conservation of the convolved day-of-week PMFs. One check is recorded per
            convolution, which is the miss path, so this counts distinct margin sets except
            where concurrent threads duplicate one. maxMassDeviation is the worst observed
            |1 - total mass| and minCombinedPmfMass the smallest observed total mass; read
            those directly rather than against a fixed threshold, since the floating-point
            noise floor rises with C. */
        size_t massConservationChecks = 0;
        double maxMassDeviation = 0.0;
        double minCombinedPmfMass = 0.0;
        std::string worstMassDeviationMargins;
        /** Contention on the single mutex guarding every cache tier. lockWaitNanoseconds is
            summed across threads, so it is thread-time lost to waiting and can exceed the
            wall clock. Hold time is sampled one acquisition in
            CACHE_LOCK_HOLD_SAMPLE_INTERVAL; its mean sets the ceiling on lookups per second
            that no amount of additional threads can pass, which is what says whether
            sharding this mutex would be worth the work. */
        size_t lockAcquisitions = 0;
        size_t lockContentions = 0;
        unsigned long long lockWaitNanoseconds = 0;
        unsigned long long maxLockWaitNanoseconds = 0;
        size_t lockHoldSamples = 0;
        unsigned long long lockHoldNanoseconds = 0;
        unsigned long long maxLockHoldNanoseconds = 0;
        /** How the load actually fell across the shards. If the key hashes distribute poorly
            the busiest shard carries far more than its share and the sharding underdelivers
            while looking like it should have worked, so the imbalance has to be visible.
            With an even spread, maxShardAcquisitions is close to lockAcquisitions/shards. */
        size_t shards = 0;
        size_t maxShardAcquisitions = 0;
    };

    struct OffsetPmf {
        count_t offset = 0;
        std::vector<double> probabilities;

        bool empty() const { return probabilities.empty(); }
        size_t size() const { return probabilities.size(); }
        count_t maxX() const { return probabilities.empty() ? offset : offset + static_cast<count_t>(probabilities.size() - 1); }
    };

    /** Cumulative tail probabilities for a combined day-of-week distribution. Only the
        direction(s) the scan rate actually reads are populated: a high-rate scan never
        consults the lower tail, and storing it doubles the largest cache in the stratified
        path for nothing. Both vectors have the same length whenever they are populated. */
    struct OffsetTailProbabilities {
        count_t offset = 0;
        double expected = 0.0;
        std::vector<double> lowerTailProbabilities;
        std::vector<double> upperTailProbabilities;

        bool empty() const { return lowerTailProbabilities.empty() && upperTailProbabilities.empty(); }
        size_t size() const { return std::max(lowerTailProbabilities.size(), upperTailProbabilities.size()); }
        count_t maxX() const { return empty() ? offset : offset + static_cast<count_t>(size() - 1); }
    };
    class SpatialCases {
    public:
        typedef std::vector<std::pair<size_t, MinimalGrowthArray<double>>> SpatialCasesData_t;

    private:
        SpatialCasesData_t _probabilities_of_x_at_T;

    public:
        const SpatialCasesData_t& getProbabilitiesOfXAtT() const { return _probabilities_of_x_at_T; }
        void addNegativeProbabilitiesFor(size_t idx_T, const std::vector<double>& np);
        double getProbabilityAt(size_t idx_T, size_t x) const {
            const auto& pair = _probabilities_of_x_at_T[idx_T]; // get probabilities for T
            return pair.second.getArray()[x - pair.first]; // get probability at x, with consideration of zero base

        }
        double getProbabilityAtChecked(size_t idx_T, size_t x) const {
            if (!_probabilities_of_x_at_T.size()) {
                //std::cout << "_probabilities_of_x_at_T.size() == 0" << std::endl;
                return PROBABILITY_UNSET;
            }
            const auto& pair = _probabilities_of_x_at_T.at(idx_T);
            if (x < pair.first || x >= pair.first + pair.second.size()) {
                //std::cout << "out of range: x=" << x << ", pair.first=" << pair.first << ", pair.second.size()==" << pair.second.size() << std::endl;
                return PROBABILITY_UNSET;
            }
            return pair.second.at(x - pair.first);
        }
    };

protected:
    /** Cache key for the on-demand scalar path. The same margins can be queried
        repeatedly while scanning real and simulated clusters. */
    struct ProbabilityKey {
        Parameters::ScanRateType scanrate;
        count_t T;
        count_t S;
        count_t x;

        bool operator==(const ProbabilityKey& other) const {
            return scanrate == other.scanrate && T == other.T && S == other.S && x == other.x;
        }
    };
    struct ProbabilityKeyHash {
        size_t operator()(const ProbabilityKey& key) const;
    };
    typedef std::unordered_map<ProbabilityKey, double, ProbabilityKeyHash> ProbabilityCache_t;
    struct StratifiedProbabilityKey {
        Parameters::ScanRateType scanrate;
        CountByDay_t totalCasesByDay;
        CountByDay_t spatialCasesByDay;
        CountByDay_t windowCasesByDay;
        count_t x;

        bool operator==(const StratifiedProbabilityKey& other) const {
            return scanrate == other.scanrate &&
                   totalCasesByDay == other.totalCasesByDay &&
                   spatialCasesByDay == other.spatialCasesByDay &&
                   windowCasesByDay == other.windowCasesByDay &&
                   x == other.x;
        }
        std::string toString() const {
            std::stringstream buffer;
            buffer << "scanrate=" << scanrate;
            buffer << ";totalCasesByDay=["; for (int x : totalCasesByDay) buffer << x << ','; buffer << "]";
            buffer << ";spatialCasesByDay=["; for (int x : spatialCasesByDay) buffer << x << ','; buffer << "]";
            buffer << ";windowCasesByDay=["; for (int x : windowCasesByDay) buffer << x << ','; buffer << "]";
            buffer << ";x=" << x;
            return buffer.str();
        }
    };
    struct StratifiedProbabilityKeyHash {
        size_t operator()(const StratifiedProbabilityKey& key) const;
    };
    typedef std::unordered_map<StratifiedProbabilityKey, double, StratifiedProbabilityKeyHash> StratifiedProbabilityCache_t;
    struct StratifiedMarginSetKey {
        Parameters::ScanRateType scanrate;
        CountByDay_t totalCasesByDay;
        CountByDay_t spatialCasesByDay;
        CountByDay_t windowCasesByDay;

        bool operator==(const StratifiedMarginSetKey& other) const {
            return scanrate == other.scanrate &&
                   totalCasesByDay == other.totalCasesByDay &&
                   spatialCasesByDay == other.spatialCasesByDay &&
                   windowCasesByDay == other.windowCasesByDay;
        }
        std::string toString() const {
            std::stringstream buffer;
            buffer << "scanrate=" << scanrate;
            buffer << ";totalCasesByDay=["; for (int x : totalCasesByDay) buffer << x << ','; buffer << "]";
            buffer << ";spatialCasesByDay=["; for (int x : spatialCasesByDay) buffer << x << ','; buffer << "]";
            buffer << ";windowCasesByDay=["; for (int x : windowCasesByDay) buffer << x << ','; buffer << "]";
            return buffer.str();
        }
    };
    struct StratifiedMarginSetKeyHash {
        size_t operator()(const StratifiedMarginSetKey& key) const;
    };
    typedef std::unordered_map<StratifiedMarginSetKey, OffsetTailProbabilities, StratifiedMarginSetKeyHash> StratifiedMarginSetCache_t;
    struct DayPmfMarginKey {
        count_t C;
        count_t S;
        count_t T;

        bool operator==(const DayPmfMarginKey& other) const {
            return C == other.C && S == other.S && T == other.T;
        }
        std::string toString() const {
            std::stringstream buffer;
            buffer << "C=" << C << ", S=" << S << ", T=" << T;
            return buffer.str();
        }
    };
    struct DayPmfMarginKeyHash {
        size_t operator()(const DayPmfMarginKey& key) const;
    };
    typedef std::unordered_map<DayPmfMarginKey, OffsetPmf, DayPmfMarginKeyHash> DayPmfCache_t;
    /** One build of a hybrid distribution: its cutoff, the probability mass the cutoff removed, and the tails. */
    struct HybridDistribution {
        double epsilon = 0.0;
        double removedMass = 0.0;
        OffsetTailProbabilities tails;
    };
    /** The builds made so far for one key, in ladder order: levels[i] was built with cutoff ladder[i].
        Finer levels are added only when a request needs them, so the answer for a (key, x) is always
        the first level that accepts x - whichever thread built what, in whatever order. */
    struct HybridEntry {
        std::vector<HybridDistribution> levels;
    };
    typedef std::unordered_map<HybridMarginKey, HybridEntry, HybridMarginKeyHash> HybridCache_t;
    /** Per-shard counters of the hybrid path. */
    struct HybridCounters {
        size_t requests = 0;
        size_t cacheHits = 0;
        size_t cacheMisses = 0;
        size_t invalidRequests = 0;
        size_t maxJointCells = 0;
        size_t maxWorkspaceBytes = 0;
        size_t workspaceRejections = 0;
        unsigned long long buildNanoseconds = 0;
        unsigned long long maxBuildNanoseconds = 0;
        size_t massConservationChecks = 0;
        double maxMassDeviation = 0.0;
        std::array<size_t, HYBRID_MAX_TRIM_LEVELS> levelBuilds{};
        std::array<unsigned long long, HYBRID_MAX_TRIM_LEVELS> levelNanoseconds{};
        size_t finerLevelAnswers = 0;
        double maxRemovedMass = 0.0;
        size_t prebuilt = 0;
        size_t maxActualWorkspaceBytes = 0;
        size_t workspaceOverEstimate = 0;
        double maxWorkspaceRatio = 0.0;
    };

    /** Counters for the stratified path. One copy lives in each shard and they are summed
        when statistics are requested, so no counter is ever shared between threads working
        on different shards. Making these atomics instead would put a hundred million
        read-modify-writes on one cache line, which is the contention this design removes. */
    struct StratifiedCounters {
        size_t probabilityCacheHits = 0;
        size_t probabilityCacheMisses = 0;
        size_t invalidRequests = 0;
        size_t outOfSupportRequests = 0;
        size_t underflowRequests = 0;
        size_t noDistributionRequests = 0;
        size_t tailEvaluations = 0;
        size_t marginSetReuseOpportunities = 0;
        size_t dayPmfRequests = 0;
        size_t dayPmfCacheHits = 0;
        size_t dayPmfCacheMisses = 0;
        size_t dayPmfReuseOpportunities = 0;
        size_t dayPmfTotalTerms = 0;
        size_t dayPmfMaxTerms = 0;
        size_t convolutionCount = 0;
        size_t convolutionInputTerms = 0;
        size_t combinedPmfTotalSize = 0;
        size_t combinedPmfMaxSize = 0;
        size_t massConservationChecks = 0;
        double maxMassDeviation = 0.0;
        double minCombinedPmfMass = std::numeric_limits<double>::infinity();
        std::string worstMassDeviationMargins;
        size_t lockAcquisitions = 0;
        size_t lockContentions = 0;
        unsigned long long lockWaitNanoseconds = 0;
        unsigned long long maxLockWaitNanoseconds = 0;
        size_t lockHoldSamples = 0;
        unsigned long long lockHoldNanoseconds = 0;
        unsigned long long maxLockHoldNanoseconds = 0;
    };

    /** One independently locked slice of the stratified caches.

        A single mutex over all of these serialized every probability lookup: measured at 16
        threads it was held about 60 seconds of CPU while threads lost roughly 1,750
        thread-seconds waiting for it, and adding processors past ten made the scan slower
        rather than faster. Splitting the caches into independently locked shards divides
        both the collision rate and the time any one lock is held.

        alignas keeps each shard's mutex and counters off the cache lines of its neighbours.
        Without that the lock word of one shard shares a line with the next and the line
        still ping-pongs between cores, which silently undoes the sharding. The alignment is
        128 rather than 64 because Apple Silicon uses 128-byte cache lines where x86-64 uses
        64; over-aligning on x86 costs a few kilobytes across the whole array and under-
        aligning on arm64 would reintroduce exactly the false sharing this avoids. */
    struct alignas(CACHE_LINE_ALIGNMENT) CacheShard {
        mutable boost::mutex mutex;
        mutable StratifiedProbabilityCache_t tailCache;
        mutable StratifiedMarginSetCache_t marginSetCache;
        mutable DayPmfCache_t dayPmfCache;
        mutable StratifiedCounters counters;
        mutable HybridCache_t hybridCache;
        mutable HybridCounters hybridCounters;
    };

    /** Scoped lock over one shard's mutex that measures its own contention.

        try_lock is attempted first so an uncontended acquire costs the same single atomic
        as a plain lock, and the clock reads are paid only by a thread that actually has to
        wait. Hold time is sampled rather than always measured, because timing every
        acquisition would cost two clock reads on a path taken hundreds of millions of times
        per scan.

        Two things to keep in mind when reading the numbers. try_lock is permitted to fail
        spuriously, so the contended count is an upper bound. And because a thread can be
        descheduled while holding a lock, hold times include any period it spent off a
        processor - on a fully subscribed machine that, not the work inside, is what produces
        the occasional hold of tens of microseconds. */
    class CacheLock {
        const CacheShard& _shard;
        std::chrono::steady_clock::time_point _held_from;
        bool _sample_hold_time = false;

    public:
        explicit CacheLock(const CacheShard& shard);
        ~CacheLock();
        CacheLock(const CacheLock&) = delete;
        CacheLock& operator=(const CacheLock&) = delete;
    };

    std::vector<SpatialCases> _spatial_cases; // spatial cases dimension
    mutable std::vector<unsigned int> _T_index; // index mapping for T values
    count_t _total_cases = 0;
    size_t _case_window_count = 0;
    Parameters::ScanRateType _scanrate = Parameters::HIGHRATE;
    bool _use_lookup_table = true;
    mutable boost::mutex _probability_cache_mutex;
    mutable ProbabilityCache_t _probability_cache;
    mutable size_t _probability_cache_hits = 0;
    mutable size_t _probability_cache_misses = 0;
    mutable size_t _probability_cache_invalid_requests = 0;
    mutable size_t _probability_cache_tail_evaluations = 0;
    mutable size_t _probability_cache_total_tail_terms = 0;
    mutable size_t _probability_cache_max_tail_terms = 0;
    std::unique_ptr<CacheShard[]> _shards;
    size_t _shard_count = 0;
    unsigned int _shard_shift = 0; // how far to shift a mixed hash down to get a shard index
    unsigned int _threads = 1; // threads that may query this lookup concurrently
    HybridPopulationMargins _hybrid_population;
    mutable WorkspaceBudget _hybrid_workspace{ DEFAULT_HYBRID_WORKSPACE_BUDGET_BYTES };
    std::vector<double> _hybrid_trim_ladder = defaultHybridTrimLadder();

    CacheShard& shardForHybrid(const HybridMarginKey& key) const {
        return _shards[shardIndexFor(HybridMarginKeyHash()(key))];
    }
    /** Builds the distribution of the cut's window count for a mixed cut (general hybrid path), dropping
        probabilities below epsilon (0: exact). Allocates only after the workspace estimate has been
        checked against the per-build limit. */
    HybridDistribution buildHybridDistribution(Parameters::ScanRateType scanrate, const HybridMarginKey& key, double epsilon,
                                               size_t* workspaceBytes = nullptr) const;
    /** Reads x from one build. True when the answer may be used: the build is exact, removed nothing,
        or the tail is in its support and large enough that the removed mass is within the accuracy. */
    static bool acceptHybridAnswer(Parameters::ScanRateType scanrate, const HybridDistribution& distribution, count_t x, double& probability);
    /** Builds one ladder level of a key inside a workspace reservation, and stores it with its counters. The one
        build path, shared by on-demand requests and the prebuild, so the two cannot differ. Throws
        resolvable_error if the key's workspace exceeds the whole budget. Returns false, building nothing, if
        cancel() became true while waiting for workspace. On return `levels` is the stored entry's level list
        (or null when the margins admit no distribution); read it only under the shard lock. */
    bool buildAndStoreHybridLevel(const HybridMarginKey& key, size_t level, const std::function<bool()>& cancel,
                                  const std::vector<HybridDistribution>** levels, unsigned long long* buildNanoseconds = nullptr) const;

    /** Calculates a scalar negative tail probability without using the dense
        lookup table. This is used for large C values and memoizes each result. */
    double getOnDemandProbabilityFor(Parameters::ScanRateType scanrate, count_t T, count_t S, count_t x) const;
    /** Picks a shard from the high bits of a key's hash.

        The high bits specifically. Every key routed to a shard shares whichever bits chose
        that shard, so those bits must not be the ones the map inside the shard buckets on.
        Microsoft's unordered_map uses power-of-two bucket counts and masks the low bits, so
        sharding on the low bits there would collapse each map into a handful of buckets;
        libstdc++ and libc++ use prime bucket counts and a modulo, which tolerates it better.
        Taking the high bits is correct for the worst of the three and costs nothing on the
        others. The multiply is a standard mixing step so that keys differing only in their
        low bits still spread across shards. */
    size_t shardIndexFor(size_t hash) const {
        // Mixed and shifted in a fixed 64-bit type rather than in size_t. On a 32-bit build
        // the multiply would still promote to 64 bits while a size_t-derived shift would
        // leave far more than log2(shards) significant bits, and the truncating cast would
        // then index past the end of the array.
        const uint64_t mixed = static_cast<uint64_t>(hash) * 0x9E3779B97F4A7C15ULL;
        return static_cast<size_t>(mixed >> _shard_shift);
    }
    /** Tier 1 and tier 2 are sharded on the margins alone, excluding x, so that a margin set
        and every x asked about it land in the same shard. That keeps the existing lookup -
        check the final tail, fall through to the margin set tails - as one lock acquisition
        rather than two. */
    CacheShard& shardForMargins(const StratifiedMarginSetKey& key) const {
        return _shards[shardIndexFor(StratifiedMarginSetKeyHash()(key))];
    }
    /** Tier 3 has its own key, so a day PMF lookup may land in a different shard than the
        margin set that needed it. That is safe only because the two locks are never held at
        the same time; see the note on getStratifiedProbabilityFor. */
    CacheShard& shardForDayMargins(const DayPmfMarginKey& key) const {
        return _shards[shardIndexFor(DayPmfMarginKeyHash()(key))];
    }
    void allocateShards(unsigned int threads);

public:
    /** Shards are allocated here as well as in calculateHG, so a lookup used without a scan
        setup - as tests do - is still usable. calculateHG reallocates them once it knows how
        many threads the scan will run. */
    HypergeometricProbabilityLookup() { allocateShards(1); }
    HypergeometricProbabilityLookup(const HypergeometricProbabilityLookup& other) {
        throw prg_error("copy constructor not implemented.", "HypergeometricProbabilityLookup");
    }

    /** Initializes hypergeometric evaluation for a scan.
        For small C, this precomputes the dense table of negative tail probabilities.
        For large C, this records C and scanrate, then evaluates probabilities on demand. */
    void calculateHG(Parameters::ScanRateType scanrate, const std::set<count_t>& caseWindows, count_t C, bool use_lookup_table, unsigned int threads=1);
    /** Returns a negative tail probability for the day-of-week stratified distribution.
        Each day-of-week is treated as its own hypergeometric distribution, then the
        seven daily PMFs are convolved to obtain the total cluster count distribution. */
    double getStratifiedProbabilityFor(
        Parameters::ScanRateType scanrate,
        const CountByDay_t& totalCasesByDay,
        const CountByDay_t& spatialCasesByDay,
        const CountByDay_t& windowCasesByDay,
        count_t x
    ) const;
    /** Sets the fixed population margins of the hybrid day-of-week analysis. Changing them
        discards any cached hybrid distribution, since those were built for other margins. */
    void setHybridPopulation(const HybridPopulationMargins& population);
    const HybridPopulationMargins& getHybridPopulation() const { return _hybrid_population; }
    /** Total workspace budget for mixed hybrid builds, shared by all threads. Not while a build is running. */
    void setHybridWorkspaceBudget(size_t bytes) { _hybrid_workspace.setTotal(bytes); }
    size_t getHybridWorkspaceBudget() const { return _hybrid_workspace.total(); }
    /** The most one build may use: the whole budget, since builds now reserve from it and wait for each other. */
    size_t getHybridWorkspaceLimitPerBuild() const { return _hybrid_workspace.total(); }
    /** Builds level 0 of every key not already cached, on `threads` threads, largest estimated cost first, each
        through buildAndStoreHybridLevel - exactly as an on-demand request would, so results are identical with or
        without it. Keys that take a shortcut (not isGeneralHybridCase) are ignored. Stops early when cancel()
        returns true. If a build throws, the other workers stop and the first error is rethrown once all have. */
    HybridPrebuildStatistics prebuildHybridDistributions(std::vector<HybridMarginKey> keys, unsigned int threads,
                                                         const std::function<bool()>& cancel = std::function<bool()>(),
                                                         const HybridProgressCallback& progress = HybridProgressCallback());
    /** Builds, on `threads` threads, every level the given answers need - for each key, the levels up to the first
        that accepts each of its counts, which are exactly the levels getHybridProbabilityFor would build on request -
        so the observed scan, which runs on one thread, finds them cached. Keys without a first level get one. Results
        are identical with or without it. Stops early when cancel() returns true; rethrows the first error once all
        workers have stopped. */
    HybridPrebuildStatistics prebuildHybridFinerLevels(std::vector<HybridAnswerRequest> requests, unsigned int threads,
                                                       const std::function<bool()>& cancel = std::function<bool()>(),
                                                       const HybridProgressCallback& progress = HybridProgressCallback());
    /** Both prebuilds in one work queue: level 0 of every key, largest estimated cost first, and the finer levels the
        answers need. A key's finer levels are queued as soon as its first level is built, and are started before any
        first level still waiting, so they run alongside the rest of the prebuild instead of after it. The returned
        statistics cover `keys` (as prebuildHybridDistributions); `finerStatistics`, if given, covers `answers` (as
        prebuildHybridFinerLevels), including first levels built for answer keys that are not in `keys`. Workspace
        figures are for the whole prebuild in both. Progress covers both. */
    HybridPrebuildStatistics prebuildHybridDistributions(std::vector<HybridMarginKey> keys, std::vector<HybridAnswerRequest> answers,
                                                         unsigned int threads, const std::function<bool()>& cancel,
                                                         const HybridProgressCallback& progress, HybridPrebuildStatistics* finerStatistics);
    /** Replaces the cutoffs of the trimmed builds: strictly decreasing, at most HYBRID_MAX_TRIM_LEVELS,
        ending with 0 (exact). Discards cached hybrid distributions. Not for use while a scan is running. */
    void setHybridTrimLadder(const std::vector<double>& ladder);
    const std::vector<double>& getHybridTrimLadder() const { return _hybrid_trim_ladder; }
    /** Returns a negative tail probability for the hybrid day-of-week analysis.

        The candidate cut and window are described only by fixed margins: windowByDay (T_d),
        nonSparseByDay (A_d, the cut's non-sparse cases on each weekday) and sparseCases (B, the
        cut's sparse cases). x is the realized cut-window count, observed or simulated. Under the
        hybrid null X = U + Y, where (U_d, V_d) - non-sparse branch cases and sparse slots falling
        in the window on weekday d - are multivariate hypergeometric and independent across
        weekdays, and Y | V=v ~ Hypergeometric(N_S, B, v).

        The cases below reduce exactly to existing distributions and use them directly:
          N_S == 0 or B == 0  -> stratified with S_d = A_d,
          B == N_S            -> stratified with S_d = A_d + C^S_d,
          every case sparse   -> scalar hypergeometric with S = B, T = sum T_d.
        A mixed distribution is answered from the first build of the trim ladder whose removed mass is
        within HYBRID_TRIM_RELATIVE_ACCURACY of the requested tail; finer builds are made only as needed.
        Throws resolvable_error if a mixed distribution needs more workspace than the per-build limit. */
    double getHybridProbabilityFor(
        Parameters::ScanRateType scanrate,
        const CountByDay_t& windowByDay,
        const CountByDay_t& nonSparseByDay,
        count_t sparseCases,
        count_t x
    ) const;
    HybridStatistics getHybridStatistics() const;

    /** Returns the probability at cases windows count, spatial count, and cases in cluster. */
    double getProbabilityFor(count_t T, const SpatialCases& S, count_t x) const {
        return S.getProbabilityAt(_T_index[T], x);
    }
    /** Returns the probability at cases windows count, spatial count, and cases in cluster. */
    double getProbabilityForChecked(count_t T, const SpatialCases& S, count_t x) const {
        return S.getProbabilityAtChecked(_T_index.at(T), x);
    }
    /** Returns the probability at cases windows count, spatial count, and cases in cluster. */
    double getProbabilityForChecked(count_t T, count_t S, count_t x) const {
        if (!_use_lookup_table) return getOnDemandProbabilityFor(_scanrate, T, S, x);
        if (!_spatial_cases.size() || static_cast<size_t>(S) > _spatial_cases.size() - 1U) return PROBABILITY_UNSET;
        return _spatial_cases[S].getProbabilityAtChecked(_T_index.at(T), x);
    }
    /** Returns the probability at cases windows count, spatial count, and cases in cluster. */
    double getProbabilityFor(count_t T, count_t S, count_t x) const {
        if (!_use_lookup_table) return getOnDemandProbabilityFor(_scanrate, T, S, x);
        return _spatial_cases[S].getProbabilityAt(_T_index[T], x);
    }
    /** Returns the probability at cases windows count, spatial count, and cases in cluster. */
    double getProbabilityFor_Checked(count_t T, count_t S, count_t x) const {
        return getProbabilityForChecked(T, S, x);
    }
    /** Exposed for tests and diagnostics; false means the large-C on-demand path is active. */
    bool isUsingLookupTable() const { return _use_lookup_table; }
    /** Returns the number of memoized on-demand probabilities and an estimated cache footprint. */
    ProbabilityCacheStatistics getProbabilityCacheStatistics() const;
    /** Statistics for the day-of-week stratified caches only (sharded tail, margin set and day PMF tiers). */
    ProbabilityCacheStatistics getStratifiedCacheStatistics() const;
    /** Statistics for the scalar on-demand probability cache only. */
    ProbabilityCacheStatistics getScalarCacheStatistics() const;
    const SpatialCases& getSpatialCases(size_t S) const {
        return _spatial_cases[S];
    }
    void printHG(const std::set<count_t>& caseWindows) const;
    void clear() {
        _spatial_cases.clear();
        _T_index.clear();
        _case_window_count = 0;
        _probability_cache.clear();
        _probability_cache_hits = 0;
        _probability_cache_misses = 0;
        _probability_cache_invalid_requests = 0;
        _probability_cache_tail_evaluations = 0;
        _probability_cache_total_tail_terms = 0;
        _probability_cache_max_tail_terms = 0;
        // Empties every shard's caches and counters but keeps the shards themselves, so a
        // lookup reused across scans stays sharded as it was allocated.
        for (size_t shard = 0; shard < _shard_count; ++shard) {
            _shards[shard].tailCache.clear();
            _shards[shard].marginSetCache.clear();
            _shards[shard].dayPmfCache.clear();
            _shards[shard].counters = StratifiedCounters();
            _shards[shard].hybridCache.clear();
            _shards[shard].hybridCounters = HybridCounters();
        }
    }

    mutable bool _report_iteration_ = false;
};

std::string reportHypergeometricProbabilityCache(const HypergeometricProbabilityLookup::ProbabilityCacheStatistics& statistics);
std::string reportHypergeometricProbabilityCaches(const HypergeometricProbabilityLookup& lookup, bool dayOfWeek);
std::string reportHybridDayOfWeekStatistics(const HypergeometricProbabilityLookup::HybridStatistics& statistics);

#endif
