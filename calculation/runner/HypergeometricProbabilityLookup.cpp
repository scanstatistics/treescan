//***************************************************************************
#include "TreeScan.h"
#pragma hdrstop
//***************************************************************************

#include "HypergeometricProbabilityLookup.h"
#include <cassert>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <unordered_map>
#include <iterator>
#include <memory>
#include <thread>
#include <boost/thread/thread.hpp>
#include <fstream>
#include <numeric>
#include <utility>

// Macro for accessing natural log calculations from precomputed vector or standard log function
#define STD_LOG(c) caseLog[(unsigned int)c] // STD_LOG(c) log(static_cast<double>(c))

namespace {
    // Returns log(gamma(x)). glibc's lgamma() also stores the sign of gamma(x) in
    // the global variable signgam, so every thread writes the same memory on every
    // call; with many build threads that contended write costs real time.
    // lgamma_r() returns the sign through a local instead. It is the same glibc
    // routine (lgamma() itself calls it with &signgam), so the values are
    // identical. MSVC's lgamma keeps no global, so Windows is unchanged.
    inline double logGamma(double x) {
#if defined(__GLIBC__) || defined(__APPLE__)
        int sign;
        return ::lgamma_r(x, &sign);
#else
        return std::lgamma(x);
#endif
    }

    // Returns log(choose(n, k)). We use log-combinations so large factorials are
    // never formed directly; lgamma(n + 1) is log(n!).
    double logChoose(count_t n, count_t k) {
        if (k < 0 || k > n) return -std::numeric_limits<double>::infinity();
        return logGamma(static_cast<double>(n) + 1.0) -
               logGamma(static_cast<double>(k) + 1.0) -
               logGamma(static_cast<double>(n - k) + 1.0);
    }
    // Hypergeometric PMF (probability mass function):
    //   P(X=x) = choose(S, x) * choose(C-S, T-x) / choose(C, T)
    // where C is all cases, S is spatial cases, T is window cases, and x is
    // cases that are both spatial and in the time window.
    double logHypergeometricPmf(count_t C, count_t S, count_t T, count_t x) {
        return logChoose(S, x) + logChoose(C - S, T - x) - logChoose(C, T);
    }
    // Index of the largest probability, clamped into [from, to]. The hypergeometric PMF is
    // log-concave and therefore unimodal, so the biggest term in any contiguous range sits
    // either at the distribution's mode or at whichever end of the range is nearer to it.
    count_t hypergeometricMode(count_t C, count_t S, count_t T, count_t from, count_t to) {
        count_t mode = static_cast<count_t>((static_cast<double>(S) + 1.0) *
            (static_cast<double>(T) + 1.0) / (static_cast<double>(C) + 2.0));
        return mode < from ? from : (mode > to ? to : mode);
    }
    // Sums probabilities from X=from through X=to, carrying every term in units of the largest
    // one so nothing overflows and the final logarithm stays well conditioned.
    //
    // Consecutive masses differ by an exact rational factor:
    //     P(k) / P(k-1) = (S-k+1)(T-k+1) / ( k (C-S-T+k) )
    // which is the same recurrence calculateHG() walks to fill the dense table, written here in
    // ordinary rather than log space. Stepping with it costs a few flops per term, where
    // evaluating each PMF independently costs nine lgamma() calls per term.
    //
    // Anchoring at the mode means the terms decrease away from the start in both directions, so
    // a term that underflows to zero guarantees every term beyond it is zero as well. Stopping
    // there discards nothing.
    double logSumExpHypergeometricTail(count_t C, count_t S, count_t T, count_t from, count_t to) {
        if (from > to) return -std::numeric_limits<double>::infinity();
        count_t peak = hypergeometricMode(C, S, T, from, to);
        double logPeak = logHypergeometricPmf(C, S, T, peak);
        if (!std::isfinite(logPeak)) return logPeak;

        double scaledSum = 1.0; // the peak term, expressed in units of itself
        double term = 1.0;
        for (count_t k = peak + 1; k <= to; ++k) { // walk up: P(k) from P(k-1)
            double denominator = static_cast<double>(k) * static_cast<double>(C - S - T + k);
            if (denominator <= 0.0) break;
            term *= (static_cast<double>(S - k + 1) * static_cast<double>(T - k + 1)) / denominator;
            if (term <= 0.0) break;
            scaledSum += term;
        }
        term = 1.0;
        for (count_t k = peak; k > from; --k) { // walk down: P(k-1) from P(k)
            double denominator = static_cast<double>(S - k + 1) * static_cast<double>(T - k + 1);
            if (denominator <= 0.0) break;
            term *= (static_cast<double>(k) * static_cast<double>(C - S - T + k)) / denominator;
            if (term <= 0.0) break;
            scaledSum += term;
        }
        return logPeak + std::log(scaledSum);
    }
    // Adds two log-probabilities and returns log(exp(left) + exp(right)). Used
    // by the dense table so the cumulative tail is accurate before clamping.
    double logAddExp(double left, double right) {
        if (!std::isfinite(left)) return right;
        if (!std::isfinite(right)) return left;
        double maxLogP = std::max(left, right);
        return maxLogP + std::log(std::exp(left - maxLogP) + std::exp(right - maxLogP));
    }
    // Converts a finite log-probability to probability. If the true probability
    // is smaller than double can represent, clamp to denorm_min() so callers see
    // a tiny non-zero probability instead of losing the cluster as zero/unset.
    double probabilityFromLog(double logProbability) {
        if (!std::isfinite(logProbability)) return 0.0;
        double probability = std::exp(logProbability);
        return probability == 0.0 ? std::numeric_limits<double>::denorm_min() : probability;
    }
    // TreeScan stores hypergeometric tail probabilities as negative values.
    // The clamp belongs here, after the complete tail probability is known.
    double negativeProbabilityFromLogTail(double logTail) {
        if (!std::isfinite(logTail)) return HypergeometricProbabilityLookup::PROBABILITY_UNSET;
        return -probabilityFromLog(logTail);
    }
    // Builds the ordinary PMF array used by the day-of-week convolution. The
    // scalar non-DOW tails use log-space directly and do not need this array.
    HypergeometricProbabilityLookup::OffsetPmf calculateHypergeometricPmf(count_t C, count_t S, count_t T) {
        if (C == 0) {
            return (S == 0 && T == 0) ?
                HypergeometricProbabilityLookup::OffsetPmf{ 0, std::vector<double>(1, 1.0) } :
                HypergeometricProbabilityLookup::OffsetPmf();
        }
        if (S > C || T > C) return HypergeometricProbabilityLookup::OffsetPmf();

        count_t min_x = std::max(static_cast<count_t>(0), S + T - C);
        count_t max_x = std::min(S, T);
        HypergeometricProbabilityLookup::OffsetPmf pmf;
        pmf.offset = min_x;
        pmf.probabilities.resize(max_x - min_x + 1, 0.0);
        for (count_t x = min_x; x <= max_x; ++x) {
            pmf.probabilities[x - min_x] = probabilityFromLog(logHypergeometricPmf(C, S, T, x));
        }
        return pmf;
    }
    // Convolution combines independent daily PMFs. Offsets let us store only
    // possible x values, so impossible leading zeroes do not inflate each multiply.
    HypergeometricProbabilityLookup::OffsetPmf convolve(
        const HypergeometricProbabilityLookup::OffsetPmf& left,
        const HypergeometricProbabilityLookup::OffsetPmf& right
    ) {
        if (left.empty() || right.empty()) return HypergeometricProbabilityLookup::OffsetPmf();

        HypergeometricProbabilityLookup::OffsetPmf result;
        result.offset = left.offset + right.offset;
        result.probabilities.assign(left.size() + right.size() - 1, 0.0);
        for (size_t i = 0; i < left.size(); ++i) {
            if (left.probabilities[i] == 0.0) continue;
            for (size_t j = 0; j < right.size(); ++j) {
                if (right.probabilities[j] != 0.0)
                    result.probabilities[i + j] += left.probabilities[i] * right.probabilities[j];
            }
        }
        return result;
    }

    // Does this scan rate ever read the lower / upper cumulative direction? These must stay
    // in step with the tail selection in getProbabilityFromTailProbabilities below, including
    // its default case, or a scan will look for a direction that was never stored.
    bool scanRateReadsLowerTail(Parameters::ScanRateType scanrate) {
        return scanrate == Parameters::LOWRATE || scanrate == Parameters::HIGHORLOWRATE;
    }
    bool scanRateReadsUpperTail(Parameters::ScanRateType scanrate) {
        return scanrate != Parameters::LOWRATE; // HIGHRATE, HIGHORLOWRATE, and the default
    }

    // Stores the cumulative direction(s) this scan rate reads for a combined DOW
    // distribution. That lets later requests with the same margins but a different x answer
    // the requested tail by one array lookup instead of reconvolving seven PMFs. Only one
    // direction is built for a single-sided scan rate, which halves what is by a wide margin
    // the largest cache here.
    HypergeometricProbabilityLookup::OffsetTailProbabilities buildTailProbabilities(
        Parameters::ScanRateType scanrate, const HypergeometricProbabilityLookup::OffsetPmf& pmf, double expected
    ) {
        if (pmf.empty()) return HypergeometricProbabilityLookup::OffsetTailProbabilities();

        HypergeometricProbabilityLookup::OffsetTailProbabilities tails;
        tails.offset = pmf.offset;
        tails.expected = expected;

        if (scanRateReadsLowerTail(scanrate)) {
            tails.lowerTailProbabilities.resize(pmf.size(), 0.0);
            double lowerTail = 0.0;
            for (size_t i = 0; i < pmf.size(); ++i) {
                lowerTail += pmf.probabilities[i];
                tails.lowerTailProbabilities[i] = lowerTail;
            }
        }
        if (scanRateReadsUpperTail(scanrate)) {
            tails.upperTailProbabilities.resize(pmf.size(), 0.0);
            double upperTail = 0.0;
            for (size_t i = pmf.size(); i > 0; --i) {
                upperTail += pmf.probabilities[i - 1];
                tails.upperTailProbabilities[i - 1] = upperTail;
            }
        }
        return tails;
    }

    // Total probability mass of the convolved distribution as the stored tails see it. Each
    // direction accumulates the same total from its own extreme, so either end serves.
    // Returns a negative value when there is nothing to measure.
    double observedCombinedPmfMass(const HypergeometricProbabilityLookup::OffsetTailProbabilities& tails) {
        if (!tails.lowerTailProbabilities.empty()) return tails.lowerTailProbabilities.back();
        if (!tails.upperTailProbabilities.empty()) return tails.upperTailProbabilities.front();
        return -1.0;
    }

    // The convolved day-of-week PMF is a probability distribution, so it must sum to one.
    // calculateHypergeometricPmf leaves log space before the convolution runs, so any
    // combined bin below ~1e-308 collapses to exactly zero and that mass disappears from the
    // total. Measuring the shortfall says whether the loss is theoretical or active at real
    // case counts. When the scan rate stores both directions this also cross-checks them
    // against each other, since they sum the same distribution in opposite orders. Returns a
    // negative value when there is nothing to measure.
    //
    // Note this is a weak test for the far-tail underflow that discards extreme clusters:
    // the bins at risk hold a negligible share of the mass by definition, so a clean result
    // here does not by itself mean no cluster was lost. The underflow request counter is
    // what answers that.
    double massConservationDeviation(const HypergeometricProbabilityLookup::OffsetTailProbabilities& tails) {
        double deviation = -1.0;
        if (!tails.lowerTailProbabilities.empty())
            deviation = std::max(deviation, std::fabs(1.0 - tails.lowerTailProbabilities.back()));
        if (!tails.upperTailProbabilities.empty())
            deviation = std::max(deviation, std::fabs(1.0 - tails.upperTailProbabilities.front()));
        return deviation;
    }

    /** How a tail request resolved. UNDERFLOWED still returns a usable probability - clamped
        to the smallest representable value - so it is not an invalid request; it is recorded
        because it marks a cluster too extreme to rank against its peers. OUT_OF_SUPPORT and
        NO_DISTRIBUTION return PROBABILITY_UNSET: the first is correct and expected, the
        second means the margins yielded no distribution to evaluate. */
    // UNDERFLOWED, not UNDERFLOW: <math.h> defines UNDERFLOW as a matherr constant.
    enum class TailOutcome { VALID, NO_DISTRIBUTION, OUT_OF_SUPPORT, UNDERFLOWED };

    double getProbabilityFromTailProbabilities(
        Parameters::ScanRateType scanrate,
        const HypergeometricProbabilityLookup::OffsetTailProbabilities& tails,
        count_t x,
        TailOutcome& outcome
    ) {
        if (tails.empty()) {
            outcome = TailOutcome::NO_DISTRIBUTION;
            return HypergeometricProbabilityLookup::PROBABILITY_UNSET;
        }

        // One flag, not a pair: the two tails are complementary, so a pair invites a state
        // where neither is set and x selects no tail at all. That is what happened for
        // HIGHORLOWRATE when x landed exactly on the expectation, which is reachable whenever
        // the expectation is integral - the cluster then fell through and was discarded.
        //
        // Ties go to the high tail. For integer x and real e, x >= ceil(e) and x >= e are the
        // same predicate, so comparing against the raw expectation reproduces the
        // x >= ceil(S*T/C) convention that the scalar and dense-table paths already use,
        // without needing the ceil. Note the expectation itself legitimately differs between
        // paths - pooled S*T/C is not sum_d S_d*T_d/C_d - only the convention is shared.
        bool useHighTail = true;
        switch (scanrate) {
            case Parameters::LOWRATE:
                useHighTail = false;
                break;
            case Parameters::HIGHORLOWRATE:
                useHighTail = static_cast<double>(x) >= tails.expected;
                break;
            case Parameters::HIGHRATE:
            default:
                break;
        }

        // A cached entry is keyed on scanrate, so the direction this scan rate reads is
        // always the direction that was built. Check rather than trust it: indexing a
        // never-populated tail would silently return zero, which reads as a lost cluster.
        if (useHighTail ? tails.upperTailProbabilities.empty() : tails.lowerTailProbabilities.empty())
            throw prg_error("Tail probabilities missing for scan rate %d.", "getProbabilityFromTailProbabilities", static_cast<int>(scanrate));

        double tail = 0.0;
        bool inSupport = false;
        if (useHighTail) {
            if (x <= tails.maxX()) {
                size_t start = x <= tails.offset ? 0 : static_cast<size_t>(x - tails.offset);
                tail = tails.upperTailProbabilities[start];
                inSupport = true;
            }
        } else if (x >= tails.offset) {
            size_t end = std::min(static_cast<size_t>(x - tails.offset), tails.size() - 1);
            tail = tails.lowerTailProbabilities[end];
            inSupport = true;
        }
        if (tail > 0.0) {
            outcome = TailOutcome::VALID;
            return -tail;
        }
        // Reaching a tail array entry and finding zero is underflow, not an impossible x:
        // the entry exists because x is inside the convolved support. Not reaching one at
        // all means x lies outside the tail being evaluated.
        if (inSupport) {
            // The true tail is smaller than a double can hold, which makes this the most
            // extreme cluster the scan has found - exactly the one that must not be thrown
            // away. Clamp to the smallest representable probability so it survives and ranks
            // at the ceiling, matching what the scalar path already does through
            // negativeProbabilityFromLogTail. Every cluster clamped this way ties with the
            // others, so they cannot be ordered among themselves; carrying an explicit log
            // scale through the convolution is what would separate them.
            outcome = TailOutcome::UNDERFLOWED;
            return -std::numeric_limits<double>::denorm_min();
        }
        outcome = TailOutcome::OUT_OF_SUPPORT;
        return HypergeometricProbabilityLookup::PROBABILITY_UNSET;
    }
}

/** Acquires the cache mutex, recording whether the thread had to wait for it.
    The uncontended path is a single try_lock, the same atomic a plain lock would do, and
    reads no clock at all. A thread that loses the race pays one extra failed compare-and-swap
    plus two clock reads, which slightly inflates the measurement in exactly the case being
    measured; that is acceptable for telling a contended mutex from an idle one.

    Two things to keep in mind when reading the numbers. try_lock is permitted to fail
    spuriously, so the contended count is an upper bound. And because a thread can be
    descheduled while holding the lock, the hold times include any time it spent off a
    processor - on a fully subscribed machine that, not the work inside, is what produces the
    occasional hold of a hundred microseconds or more. */
HypergeometricProbabilityLookup::CacheLock::CacheLock(const CacheShard& shard) : _shard(shard) {
    StratifiedCounters& counters = _shard.counters;
    if (!_shard.mutex.try_lock()) {
        const std::chrono::steady_clock::time_point waitFrom = std::chrono::steady_clock::now();
        _shard.mutex.lock();
        const unsigned long long waited = static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitFrom).count());
        ++counters.lockContentions;
        counters.lockWaitNanoseconds += waited;
        counters.maxLockWaitNanoseconds = std::max(counters.maxLockWaitNanoseconds, waited);
    }
    // Safe to touch the counters unsynchronized only because this shard's mutex is now held.
    ++counters.lockAcquisitions;
    _sample_hold_time = (counters.lockAcquisitions % CACHE_LOCK_HOLD_SAMPLE_INTERVAL) == 0;
    if (_sample_hold_time) _held_from = std::chrono::steady_clock::now();
}

/** Releases the shard mutex, closing out a hold-time sample when this acquisition was one. */
HypergeometricProbabilityLookup::CacheLock::~CacheLock() {
    if (_sample_hold_time) {
        StratifiedCounters& counters = _shard.counters;
        const unsigned long long held = static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - _held_from).count());
        ++counters.lockHoldSamples;
        counters.lockHoldNanoseconds += held;
        counters.maxLockHoldNanoseconds = std::max(counters.maxLockHoldNanoseconds, held);
    }
    _shard.mutex.unlock();
}

/** Sizes the shard array from the thread count the user asked for.

    Collision probability on any one shard falls roughly as utilization divided by the shard
    count, so eight shards per thread keeps it well under one percent at any thread count
    while the array stays small - each shard is a mutex, three empty maps and a block of
    counters, and the maps allocate their buckets lazily. A power of two so the index is a
    shift of a mixed hash rather than a division. The floor keeps single-threaded runs from
    degenerating to one lock; the ceiling bounds the fixed cost on very large machines. */
void HypergeometricProbabilityLookup::allocateShards(unsigned int threads) {
    size_t requested = static_cast<size_t>(std::max(1u, threads)) * 8U;
    size_t count = 64;
    while (count < requested && count < 1024) count <<= 1;

    _shard_count = count;
    _threads = std::max(1u, threads);
    unsigned int log2Count = 0;
    while ((static_cast<size_t>(1) << log2Count) < count) ++log2Count;
    // 64, not sizeof(size_t)*8: shardIndexFor mixes in a fixed 64-bit type so that the index
    // is correct whether size_t is 32 or 64 bits wide.
    _shard_shift = 64U - log2Count;
    _shards = std::unique_ptr<CacheShard[]>(new CacheShard[count]);
}

/** Hashes the four values that uniquely identify an on-demand probability result.
    The unordered_map still uses ProbabilityKey::operator== to confirm exact matches;
    this function only needs to spread keys well enough that repeated requests for
    common (scanrate, T, S, x) combinations do not pile into the same buckets. The
    combine expression is the usual boost-style hash_combine step. */
size_t HypergeometricProbabilityLookup::ProbabilityKeyHash::operator()(const ProbabilityKey& key) const {
    size_t seed = 0;
    auto combine = [&seed](size_t value) {
        seed ^= value + 0x9e3779b9 + (seed << 6) + (seed >> 2);
    };
    combine(std::hash<int>()(static_cast<int>(key.scanrate)));
    combine(std::hash<count_t>()(key.T));
    combine(std::hash<count_t>()(key.S));
    combine(std::hash<count_t>()(key.x));
    return seed;
}

/** Hashes the final day-of-week adjusted probability key. The key is deliberately
    wide because the stratified tail depends on all seven C_d, S_d, and T_d margins,
    not just scalar C, S, and T values. */
size_t HypergeometricProbabilityLookup::StratifiedProbabilityKeyHash::operator()(const StratifiedProbabilityKey& key) const {
    size_t seed = 0;
    auto combine = [&seed](size_t value) {
        seed ^= value + 0x9e3779b9 + (seed << 6) + (seed >> 2);
    };
    auto combineCounts = [&combine](const CountByDay_t& counts) {
        for (count_t count : counts) combine(std::hash<count_t>()(count));
    };
    combine(std::hash<int>()(static_cast<int>(key.scanrate)));
    combineCounts(key.totalCasesByDay);
    combineCounts(key.spatialCasesByDay);
    combineCounts(key.windowCasesByDay);
    combine(std::hash<count_t>()(key.x));
    return seed;
}

/** Hashes a day-of-week adjusted margin set without x. If this key repeats while
    the full tail key misses, then the same convolved distribution is being reused
    with different observed cluster counts. */
size_t HypergeometricProbabilityLookup::StratifiedMarginSetKeyHash::operator()(const StratifiedMarginSetKey& key) const {
    size_t seed = 0;
    auto combine = [&seed](size_t value) {
        seed ^= value + 0x9e3779b9 + (seed << 6) + (seed >> 2);
    };
    auto combineCounts = [&combine](const CountByDay_t& counts) {
        for (count_t count : counts) combine(std::hash<count_t>()(count));
    };
    combine(std::hash<int>()(static_cast<int>(key.scanrate)));
    combineCounts(key.totalCasesByDay);
    combineCounts(key.spatialCasesByDay);
    combineCounts(key.windowCasesByDay);
    return seed;
}

/** Hashes one weekday hypergeometric margin triple. These keys are diagnostics for
    reusing the same per-day PMF across final-tail cache misses. */
size_t HypergeometricProbabilityLookup::DayPmfMarginKeyHash::operator()(const DayPmfMarginKey& key) const {
    size_t seed = 0;
    auto combine = [&seed](size_t value) {
        seed ^= value + 0x9e3779b9 + (seed << 6) + (seed >> 2);
    };
    combine(std::hash<count_t>()(key.C));
    combine(std::hash<count_t>()(key.S));
    combine(std::hash<count_t>()(key.T));
    return seed;
}

/** Hashes the fixed margins of a hybrid day-of-week distribution. */
size_t HypergeometricProbabilityLookup::HybridMarginKeyHash::operator()(const HybridMarginKey& key) const {
    size_t seed = 0;
    auto combine = [&seed](size_t value) {
        seed ^= value + 0x9e3779b9 + (seed << 6) + (seed >> 2);
    };
    auto combineCounts = [&combine](const CountByDay_t& counts) {
        for (count_t count : counts) combine(std::hash<count_t>()(count));
    };
    combine(std::hash<int>()(static_cast<int>(key.scanrate)));
    combineCounts(key.windowByDay);
    combineCounts(key.nonSparseByDay);
    combine(std::hash<count_t>()(key.sparseCases));
    return seed;
}

/** Reports on-demand probability cache usage for diagnostics.
    The entry count is exact. The byte count is an estimate because std::unordered_map
    node and allocator overhead are implementation-dependent; it includes the map
    object, bucket array, stored key/value payload, and a small per-node pointer estimate. */
HypergeometricProbabilityLookup::ProbabilityCacheStatistics HypergeometricProbabilityLookup::getProbabilityCacheStatistics() const {
    // Reports whichever cache was used: the stratified caches if only they saw activity, otherwise the scalar cache.
    ProbabilityCacheStatistics stratified = getStratifiedCacheStatistics();
    const bool hasStratifiedActivity = stratified.entries || stratified.cacheHits ||
        stratified.cacheMisses || stratified.invalidRequests || stratified.tailEvaluations;
    ProbabilityCacheStatistics scalar = getScalarCacheStatistics();
    if (hasStratifiedActivity && scalar.cacheType == ProbabilityCacheStatistics::NONE)
        return stratified;
    return scalar;
}

/** Reports the day-of-week stratified cache usage for diagnostics, summed across shards. */
HypergeometricProbabilityLookup::ProbabilityCacheStatistics HypergeometricProbabilityLookup::getStratifiedCacheStatistics() const {
    ProbabilityCacheStatistics statistics;
    statistics.C = _total_cases;
    statistics.T = _case_window_count;
    statistics.shards = _shard_count;

    // Each shard is locked only long enough to read its own state. The totals are therefore
    // a composite of moments rather than one instant, which is fine for diagnostics and is
    // the price of not stopping every thread to take a consistent snapshot.
    double minCombinedPmfMass = std::numeric_limits<double>::infinity();
    for (size_t index = 0; index < _shard_count; ++index) {
        const CacheShard& shard = _shards[index];
        // Deliberately not a CacheLock: reading the statistics would otherwise add one
        // acquisition per shard to the very counters being reported.
        boost::mutex::scoped_lock lock(shard.mutex);
        const StratifiedCounters& counters = shard.counters;

        statistics.entries += shard.tailCache.size();
        statistics.uniqueStratifiedMarginSets += shard.marginSetCache.size();
        statistics.dayPmfCacheEntries += shard.dayPmfCache.size();

        // Tracked per tier because they scale differently and the totals alone hide which
        // one is growing. Tail arrays and day PMFs are heap allocated, so sizeof(value_type)
        // accounts for the vector objects but none of the doubles they own; that payload
        // dominates the margin set cache and has to be walked to be counted.
        statistics.tailCacheBytes += sizeof(shard.tailCache) +
            shard.tailCache.bucket_count() * sizeof(void*) +
            shard.tailCache.size() * (sizeof(StratifiedProbabilityCache_t::value_type) + 2U * sizeof(void*));
        statistics.marginSetCacheBytes += sizeof(shard.marginSetCache) +
            shard.marginSetCache.bucket_count() * sizeof(void*);
        for (const StratifiedMarginSetCache_t::value_type& cachedTails : shard.marginSetCache) {
            const size_t tailTerms = cachedTails.second.lowerTailProbabilities.capacity() +
                                     cachedTails.second.upperTailProbabilities.capacity();
            statistics.cachedMarginSetTailTerms += tailTerms;
            statistics.marginSetCacheBytes += sizeof(StratifiedMarginSetCache_t::value_type) +
                2U * sizeof(void*) + tailTerms * sizeof(double);
        }
        statistics.dayPmfCacheBytes += sizeof(shard.dayPmfCache) +
            shard.dayPmfCache.bucket_count() * sizeof(void*);
        for (const DayPmfCache_t::value_type& cachedPmf : shard.dayPmfCache) {
            statistics.cachedDayPmfTerms += cachedPmf.second.probabilities.capacity();
            statistics.dayPmfCacheBytes += sizeof(DayPmfCache_t::value_type) + 2U * sizeof(void*) +
                cachedPmf.second.probabilities.capacity() * sizeof(double);
        }

        statistics.cacheHits += counters.probabilityCacheHits;
        statistics.cacheMisses += counters.probabilityCacheMisses;
        statistics.invalidRequests += counters.invalidRequests;
        statistics.outOfSupportRequests += counters.outOfSupportRequests;
        statistics.underflowRequests += counters.underflowRequests;
        statistics.noDistributionRequests += counters.noDistributionRequests;
        statistics.tailEvaluations += counters.tailEvaluations;
        statistics.stratifiedMarginSetReuseOpportunities += counters.marginSetReuseOpportunities;
        statistics.dayPmfRequests += counters.dayPmfRequests;
        statistics.dayPmfCacheHits += counters.dayPmfCacheHits;
        statistics.dayPmfCacheMisses += counters.dayPmfCacheMisses;
        statistics.dayPmfReuseOpportunities += counters.dayPmfReuseOpportunities;
        statistics.totalDayPmfTerms += counters.dayPmfTotalTerms;
        statistics.maxDayPmfTerms = std::max(statistics.maxDayPmfTerms, counters.dayPmfMaxTerms);
        statistics.convolutionCount += counters.convolutionCount;
        statistics.totalConvolutionInputTerms += counters.convolutionInputTerms;
        statistics.totalCombinedPmfSize += counters.combinedPmfTotalSize;
        statistics.maxCombinedPmfSize = std::max(statistics.maxCombinedPmfSize, counters.combinedPmfMaxSize);
        statistics.massConservationChecks += counters.massConservationChecks;
        if (counters.massConservationChecks)
            minCombinedPmfMass = std::min(minCombinedPmfMass, counters.minCombinedPmfMass);
        // The worst deviation and the margins that produced it have to travel together.
        if (counters.maxMassDeviation > statistics.maxMassDeviation) {
            statistics.maxMassDeviation = counters.maxMassDeviation;
            statistics.worstMassDeviationMargins = counters.worstMassDeviationMargins;
        }
        statistics.lockAcquisitions += counters.lockAcquisitions;
        statistics.lockContentions += counters.lockContentions;
        statistics.lockWaitNanoseconds += counters.lockWaitNanoseconds;
        statistics.maxLockWaitNanoseconds = std::max(statistics.maxLockWaitNanoseconds, counters.maxLockWaitNanoseconds);
        statistics.lockHoldSamples += counters.lockHoldSamples;
        statistics.lockHoldNanoseconds += counters.lockHoldNanoseconds;
        statistics.maxLockHoldNanoseconds = std::max(statistics.maxLockHoldNanoseconds, counters.maxLockHoldNanoseconds);
        statistics.maxShardAcquisitions = std::max(statistics.maxShardAcquisitions, counters.lockAcquisitions);
    }
    statistics.uniqueDayPmfMargins = statistics.dayPmfCacheEntries;
    statistics.estimatedMemoryBytes = statistics.tailCacheBytes + statistics.marginSetCacheBytes + statistics.dayPmfCacheBytes;
    // Leave the minimum mass at its default rather than reporting infinity when nothing
    // has been convolved yet.
    if (statistics.massConservationChecks) statistics.minCombinedPmfMass = minCombinedPmfMass;
    statistics.cacheType = ProbabilityCacheStatistics::STRATIFIED_DAY_OF_WEEK;
    statistics.requests = statistics.cacheHits + statistics.cacheMisses;
    return statistics;
}

/** Reports the scalar on-demand cache usage for diagnostics. The scalar path has its own unsharded mutex and its own counters. */
HypergeometricProbabilityLookup::ProbabilityCacheStatistics HypergeometricProbabilityLookup::getScalarCacheStatistics() const {
    ProbabilityCacheStatistics statistics;
    boost::mutex::scoped_lock scalarLock(_probability_cache_mutex);
    const bool hasScalarActivity = _probability_cache.size() ||
        _probability_cache_hits || _probability_cache_misses ||
        _probability_cache_invalid_requests || _probability_cache_tail_evaluations;
    statistics.C = _total_cases;
    statistics.T = _case_window_count;
    if (hasScalarActivity) statistics.cacheType = ProbabilityCacheStatistics::SCALAR_ON_DEMAND;
    statistics.entries = _probability_cache.size();
    statistics.estimatedMemoryBytes = sizeof(_probability_cache) +
        _probability_cache.bucket_count() * sizeof(void*) +
        _probability_cache.size() * (sizeof(ProbabilityCache_t::value_type) + 2U * sizeof(void*));
    statistics.cacheHits = _probability_cache_hits;
    statistics.cacheMisses = _probability_cache_misses;
    statistics.invalidRequests = _probability_cache_invalid_requests;
    statistics.requests = statistics.cacheHits + statistics.cacheMisses + statistics.invalidRequests;
    statistics.tailEvaluations = _probability_cache_tail_evaluations;
    statistics.totalTailTerms = _probability_cache_total_tail_terms;
    statistics.maxTailTerms = _probability_cache_max_tail_terms;
    return statistics;
}

/** Calculates the negative tail probability for one observed scalar cluster.
    This path is used when C is too large for the dense lookup table. It keeps the
    calculation in log-space until the final return value, then caches the result.

    High-rate tail: P(X >= x)
    Low-rate tail:  P(X <= x)
    High-or-low chooses the side of the expected value S*T/C. */
double HypergeometricProbabilityLookup::getOnDemandProbabilityFor(Parameters::ScanRateType scanrate, count_t T, count_t S, count_t x) const {
    if (!_total_cases || S > _total_cases || T > _total_cases) {
        boost::mutex::scoped_lock lock(_probability_cache_mutex);
        ++_probability_cache_invalid_requests;
        return PROBABILITY_UNSET;
    }

    count_t min = std::max(static_cast<count_t>(0), S + T - _total_cases);
    count_t max = std::min(S, T);
    if (x < min || x > max) {
        boost::mutex::scoped_lock lock(_probability_cache_mutex);
        ++_probability_cache_invalid_requests;
        return PROBABILITY_UNSET;
    }

    ProbabilityKey key = { scanrate, T, S, x };
    {   // Check existence in a critical section.
        boost::mutex::scoped_lock lock(_probability_cache_mutex);
        auto found = _probability_cache.find(key);
        if (found != _probability_cache.end()) {
            ++_probability_cache_hits;
            return found->second;
        }
        ++_probability_cache_misses;
    }

    count_t mean = static_cast<count_t>(ceil(static_cast<double>(S) * static_cast<double>(T) / static_cast<double>(_total_cases)));
    bool useHighTail = false;
    bool useLowTail = false;
    switch (scanrate) {
        case Parameters::LOWRATE:
            useLowTail = true;
            break;
        case Parameters::HIGHORLOWRATE:
            useHighTail = x >= mean;
            useLowTail = x < mean;
            break;
        case Parameters::HIGHRATE:
        default:
            useHighTail = true;
            break;
    }

    double logTail = -std::numeric_limits<double>::infinity();
    size_t tailTerms = 0;
    if (useHighTail) {
        tailTerms = static_cast<size_t>(max - x + 1);
        logTail = logSumExpHypergeometricTail(_total_cases, S, T, x, max);
    } else if (useLowTail) {
        tailTerms = static_cast<size_t>(x - min + 1);
        logTail = logSumExpHypergeometricTail(_total_cases, S, T, min, x);
    } else {
        boost::mutex::scoped_lock lock(_probability_cache_mutex);
        ++_probability_cache_invalid_requests;
        return PROBABILITY_UNSET;
    }

    double probability = negativeProbabilityFromLogTail(logTail);
    {   // Add to cache in a critical section and record the miss-side work.
        boost::mutex::scoped_lock lock(_probability_cache_mutex);
        _probability_cache.emplace(key, probability);
        ++_probability_cache_tail_evaluations;
        _probability_cache_total_tail_terms += tailTerms;
        _probability_cache_max_tail_terms = std::max(_probability_cache_max_tail_terms, tailTerms);
    }
    return probability;
}

/** Initializes the hypergeometric lookup machinery for a scan.
    Option 1: precompute dense negative tails for every evaluated S and T.
    :option 2 skip the dense table and memoize individual tail probabilities.

    The dense table still computes cumulative tails in log-space. We only convert
    to negative probability when storing the finished tail for a particular x. */
void HypergeometricProbabilityLookup::calculateHG(Parameters::ScanRateType scanrate, const std::set<count_t>& caseWindows, count_t C, bool use_lookup_table, unsigned int threads) {
    // Before clear(), which walks the shards that this allocates.++
    allocateShards(threads);
    clear();
    _total_cases = C;
    _case_window_count = caseWindows.size();
    _scanrate = scanrate;
    _use_lookup_table = use_lookup_table;
    if (!_use_lookup_table) {
        std::cout << "Using memoized on-demand Hypergeometric probabilities for C=" << C << ", T=" << caseWindows.size() << std::endl;
        return;
    }
    std::cout << "Calculating Hypergeometric probabilities for C=" << C << ", T=" << caseWindows.size() << std::endl;
	// Precompute natural logarithm values for 0..C to avoid repeated calls to log() function.
    std::vector<double> caseLog(C + 1, 0.0);
    for (size_t t = 1; t < caseLog.size(); ++t) caseLog[t] = log(t);

    auto calc_hg_0 = [&caseLog](count_t C, count_t T, count_t S) { // probability of 0 cases in cylinder, based on hypergeometric distribution
        double hg = STD_LOG(C - S) - STD_LOG(C);
        for (count_t i = 1; i <= T - 1; ++i)
            hg += STD_LOG(C - S - i) - STD_LOG(C - i);
        return hg;
    };
    auto calc_hg_t = [&caseLog](count_t C, count_t T, count_t S) { // probability of x cases in cylinder, based on hypergeometric distribution
        double hg = STD_LOG(T) - STD_LOG(C);
        for (count_t i = 1; i <= C - S - 1; ++i) {
            hg += STD_LOG(T - i) - STD_LOG(C - i);
            if (hg == 0) break;
        }
        return hg;
    };
    if (caseWindows.empty()) return; // What do we do here, which might happen with multiple data sets?
    // Find the largest case window value - so we know how large to allocate translation array.
    _T_index.resize(*caseWindows.rbegin() + 1);
    _spatial_cases.resize(C + 1); // create SpatialCases vector for all C
    std::vector<double> negativeProbabilities(C + 1, PROBABILITY_UNSET); // temporary storage for negative probabilities
    size_t i = 0;
    for (auto T : caseWindows) {
        if (!T) continue; // skip T=0, which shouldn't be here anyway
        //std::cout << "Calculating HG for T=" << T << " (" << i + 1 << " of " << vT.size() << ")" << std::endl;
        for (count_t S = 2; S <= C - 2; ++S) {
            std::fill(negativeProbabilities.begin(), negativeProbabilities.end(), PROBABILITY_UNSET);
            count_t min = std::max((count_t)0, S + T - C);
            count_t max = std::min(S, T);
            count_t mean = static_cast<count_t>(ceil((double)S * (double)T / (double)C));
            // hgp[x] is log(P(X=x)); later loops accumulate log tail probabilities.
            std::vector<double> hgp(max + 1, 0);
            if (S + T - C <= 0)
                hgp.front() = calc_hg_0(C, T, S);
            else
                hgp[S + T - C] = calc_hg_t(C, T, S);
            for (count_t x = min + 1; x <= max; ++x)
                hgp[x] = hgp[x - 1] + (STD_LOG(S - x + 1) - STD_LOG(x)) + (STD_LOG(T - x + 1) - STD_LOG(C - S - T + x));
            // hgp[x] stores log(P(X=x)). logAddExp is the log-space version of
            // adding one PMF value to the running tail probability; this keeps
            // extremely small tail probabilities from underflowing to zero.
            if (scanrate == Parameters::HIGHRATE || scanrate == Parameters::HIGHORLOWRATE) {
                // For high rates nHG(x|S,T) = negative of the cumulative probability of x or more cases, x>=2.
                double logTail = hgp[max];
                negativeProbabilities[max] = negativeProbabilityFromLogTail(logTail);
                for (count_t x = max - 1; x >= mean; --x) {
                    logTail = logAddExp(logTail, hgp[x]);
                    negativeProbabilities[x] = negativeProbabilityFromLogTail(logTail);
                }
            }
            if (scanrate == Parameters::LOWRATE || scanrate == Parameters::HIGHORLOWRATE) {
                // For low rates nHG(x|S,T) = negative of the cumulative probability of x or less cases, x >= 0.
                double logTail = hgp[min];
                negativeProbabilities[min] = negativeProbabilityFromLogTail(logTail);
                for (count_t x = min + 1; x <= mean - 1; ++x) {
                    logTail = logAddExp(logTail, hgp[x]);
                    negativeProbabilities[x] = negativeProbabilityFromLogTail(logTail);
                }
            }
            _spatial_cases[S].addNegativeProbabilitiesFor(i, negativeProbabilities);
        }
        _T_index[T] = static_cast<unsigned int>(i); // map T to index in HG table
        ++i;
    }
}

/** Returns negative tail probability for the day-of-week stratified hypergeometric distribution.
    Each weekday contributes X_d ~ Hypergeometric(C_d, S_d, T_d), and this calculates
    the tail probability for X = sum_d X_d. The final tail is memoized by x, while
    the combined DOW tail arrays are memoized by margins without x. */
double HypergeometricProbabilityLookup::getStratifiedProbabilityFor(
    Parameters::ScanRateType scanrate, const CountByDay_t& totalCasesByDay, const CountByDay_t& spatialCasesByDay, const CountByDay_t& windowCasesByDay, count_t x
) const {
    StratifiedProbabilityKey key = { scanrate, totalCasesByDay, spatialCasesByDay, windowCasesByDay, x };
    //std::cout << "key=" << key.toString() << std::endl;
    StratifiedMarginSetKey marginSetKey = { scanrate, totalCasesByDay, spatialCasesByDay, windowCasesByDay };
    //std::cout << "marginSetKey=" << marginSetKey.toString() << std::endl;
    // Tier 1 and tier 2 share a shard because both are keyed on these margins, so the whole
    // lookup below stays a single lock acquisition. The per-day PMF lookups further down take
    // a different shard's lock, which is safe only because that lock is never held at the same
    // time as this one. Nesting two shard locks would make deadlock possible; do not.
    CacheShard& marginShard = shardForMargins(marginSetKey);
    // Both paths that evaluate a tail classify the result the same way. Only the two
    // conditions that yield no probability count as invalid; a clamped underflow is a usable
    // answer and is tracked separately. Callers must already hold the shard's mutex.
    auto recordTailOutcome = [&marginShard](TailOutcome outcome) {
        StratifiedCounters& counters = marginShard.counters;
        switch (outcome) {
            case TailOutcome::VALID:
                break;
            case TailOutcome::UNDERFLOWED:
                ++counters.underflowRequests;
                break;
            case TailOutcome::OUT_OF_SUPPORT:
                ++counters.outOfSupportRequests;
                ++counters.invalidRequests;
                break;
            default:
                ++counters.noDistributionRequests;
                ++counters.invalidRequests;
                break;
        }
    };
    {
        CacheLock lock(marginShard);
        auto found = marginShard.tailCache.find(key);
        if (found != marginShard.tailCache.end()) {
            ++marginShard.counters.probabilityCacheHits;
            return found->second;
        }
        ++marginShard.counters.probabilityCacheMisses;

        auto foundTails = marginShard.marginSetCache.find(marginSetKey);
        if (foundTails != marginShard.marginSetCache.end()) {
            ++marginShard.counters.marginSetReuseOpportunities;
            TailOutcome outcome = TailOutcome::NO_DISTRIBUTION;
            double probability = getProbabilityFromTailProbabilities(scanrate, foundTails->second, x, outcome);
            recordTailOutcome(outcome);
            if (probability != PROBABILITY_UNSET) {
                marginShard.tailCache.emplace(key, probability);
                ++marginShard.counters.tailEvaluations;
            }
            return probability;
        }
    }

    std::vector<OffsetPmf> dayPmfs;
    dayPmfs.reserve(totalCasesByDay.size());
    size_t totalDayPmfTerms = 0;
    size_t maxDayPmfTerms = 0;
    size_t convolutionCount = 0;
    size_t totalConvolutionInputTerms = 0;
    size_t totalCombinedPmfSize = 0;
    size_t maxCombinedPmfSize = 0;
    double expected = 0.0;
    double probability = PROBABILITY_UNSET;
    double massDeviation = -1.0; // negative until a convolved distribution exists to measure
    TailOutcome outcome = TailOutcome::NO_DISTRIBUTION; // stays this way if no day PMF survives
    OffsetTailProbabilities tails;

    for (size_t d = 0; d < totalCasesByDay.size(); ++d) {
        count_t C = totalCasesByDay[d], S = spatialCasesByDay[d], T = windowCasesByDay[d];
        if (C) expected += static_cast<double>(S) * static_cast<double>(T) / static_cast<double>(C);

        DayPmfMarginKey dayPmfKey = { C, S, T };
        //std::cout << "dayPmfKey=" << dayPmfKey.toString() << std::endl;
        // Hold a pointer to the cached PMF rather than copying it out. Inserting into an
        // unordered_map never invalidates references to existing elements, and nothing here
        // erases - clear() only runs between scans - so the pointer stays good after the
        // lock is released. Copying instead would put a multi-kilobyte memcpy plus an
        // allocation inside the critical section on every cache hit, and this cache is hit
        // over a million times per scan.
        CacheShard& dayShard = shardForDayMargins(dayPmfKey);
        const OffsetPmf* cachedDayPmf = nullptr;
        {
            CacheLock lock(dayShard);
            ++dayShard.counters.dayPmfRequests;
            auto found = dayShard.dayPmfCache.find(dayPmfKey);
            if (found != dayShard.dayPmfCache.end()) {
                ++dayShard.counters.dayPmfCacheHits;
                ++dayShard.counters.dayPmfReuseOpportunities;
                cachedDayPmf = &found->second;
            } else {
                ++dayShard.counters.dayPmfCacheMisses;
            }
        }
        OffsetPmf computedDayPmf;
        if (!cachedDayPmf) {
            computedDayPmf = calculateHypergeometricPmf(C, S, T);
            // Build the cache's own copy before taking the lock, then move it in, so neither
            // the allocation nor the copy lands in the critical section. Two threads that
            // miss on the same margins both compute; the second emplace is discarded and
            // each thread goes on using its own copy, which is equivalent.
            OffsetPmf pmfToCache = computedDayPmf;
            CacheLock lock(dayShard);
            dayShard.dayPmfCache.emplace(dayPmfKey, std::move(pmfToCache));
        }
        const OffsetPmf& dayPmf = cachedDayPmf ? *cachedDayPmf : computedDayPmf;

        totalDayPmfTerms += dayPmf.size();
        maxDayPmfTerms = std::max(maxDayPmfTerms, dayPmf.size());
        if (dayPmf.empty()) {
            dayPmfs.clear();
            break;
        }
        dayPmfs.push_back(dayPmf);
    }

    if (!dayPmfs.empty()) {
        std::sort(dayPmfs.begin(), dayPmfs.end(), [](const OffsetPmf& left, const OffsetPmf& right) {
            return left.size() < right.size();
        });

        OffsetPmf pmf = dayPmfs.front();
        for (size_t i = 1; i < dayPmfs.size(); ++i) {
            ++convolutionCount;
            totalConvolutionInputTerms += pmf.size() * dayPmfs[i].size();
            pmf = convolve(pmf, dayPmfs[i]);
            totalCombinedPmfSize += pmf.size();
            maxCombinedPmfSize = std::max(maxCombinedPmfSize, pmf.size());
            if (pmf.empty()) break;
        }

        tails = buildTailProbabilities(scanrate, pmf, expected);
        massDeviation = massConservationDeviation(tails);
        probability = getProbabilityFromTailProbabilities(scanrate, tails, x, outcome);
    }

    {
        CacheLock lock(marginShard);
        StratifiedCounters& counters = marginShard.counters;
        if (massDeviation >= 0.0) {
            // Checked once per convolution rather than once per request, since this branch
            // only runs when the margin set cache missed. That is one check per distinct
            // margin set, except where two threads miss on the same margins and duplicate
            // the convolution.
            ++counters.massConservationChecks;
            counters.minCombinedPmfMass = std::min(counters.minCombinedPmfMass, observedCombinedPmfMass(tails));
            if (massDeviation > counters.maxMassDeviation) {
                counters.maxMassDeviation = massDeviation;
                counters.worstMassDeviationMargins = marginSetKey.toString();
            }
        }
        counters.dayPmfTotalTerms += totalDayPmfTerms;
        counters.dayPmfMaxTerms = std::max(counters.dayPmfMaxTerms, maxDayPmfTerms);
        counters.convolutionCount += convolutionCount;
        counters.convolutionInputTerms += totalConvolutionInputTerms;
        counters.combinedPmfTotalSize += totalCombinedPmfSize;
        counters.combinedPmfMaxSize = std::max(counters.combinedPmfMaxSize, maxCombinedPmfSize);
        // Moved, not copied: tails is a local with no use after this point, and its arrays
        // run to tens of thousands of doubles on the largest margin sets. Copying one in
        // here is a several-hundred-kilobyte memcpy plus an allocation held against every
        // other thread, which is what produces the longest holds on this mutex.
        if (!tails.empty())
            marginShard.marginSetCache.emplace(marginSetKey, std::move(tails));
        recordTailOutcome(outcome);
        if (probability != PROBABILITY_UNSET) {
            marginShard.tailCache.emplace(key, probability);
            ++counters.tailEvaluations;
        }
    }
    return probability;
}

//********** Hybrid day-of-week distribution **********
//
// Notation (see the PD's hybrid day-of-week specification):
//   C_d   all cases on weekday d                   A_d  the cut's non-sparse cases on weekday d
//   C^S_d sparse cases on weekday d                 B    the cut's sparse cases
//   N_S   all sparse cases                          T_d  all cases in the window on weekday d
// On weekday d the window holds T_d of the C_d slots. Each slot carries one of three labels: a non-sparse
// case of the cut (A_d of them), a sparse slot (C^S_d) or a non-sparse case outside the cut (the rest).
// U_d and V_d - cut non-sparse cases and sparse slots inside the window - are multivariate hypergeometric,
// independent across weekdays. The sparse cases are then dealt uniformly over all N_S sparse slots, so the
// cut's sparse cases inside the window are Y | V=v ~ Hypergeometric(N_S, B, v), and X = U + Y.

namespace {
    bool checkedAdd(size_t a, size_t b, size_t& out) {
        if (a > std::numeric_limits<size_t>::max() - b) return false;
        out = a + b;
        return true;
    }
    bool checkedMul(size_t a, size_t b, size_t& out) {
        if (a != 0 && b > std::numeric_limits<size_t>::max() / a) return false;
        out = a * b;
        return true;
    }
    size_t nonNegative(count_t value) { return value > 0 ? static_cast<size_t>(value) : 0; }
}

/** Sizes shared by buildHybridDistribution and estimateHybridWorkspace for one weekday of the recursion. */
namespace {
    struct HybridDayBounds {
        size_t wMax = 0; // largest number of tracked sparse cases this weekday can take
        size_t xMax = 0; // largest number of cut cases this weekday can put in the window
    };
    HybridDayBounds hybridDayBounds(count_t C, count_t S, count_t A, count_t T, count_t K, bool complement) {
        HybridDayBounds bounds;
        bounds.wMax = nonNegative(std::min(S, K));
        const count_t largestCut = complement ? A + S : A + std::min(S, K);
        bounds.xMax = nonNegative(std::min(std::min(largestCut, T), C));
        return bounds;
    }
    /** Columns of the recursion's state buffers: one more than the largest X, which is at most the sum over
        weekdays of each day's own bound and at most sum A_d + B (every case the cut has). 0 on overflow. */
    size_t hybridColumns(const HypergeometricProbabilityLookup::HybridPopulationMargins& population,
                         const HypergeometricProbabilityLookup::CountByDay_t& windowByDay,
                         const HypergeometricProbabilityLookup::CountByDay_t& nonSparseByDay, count_t B, count_t K, bool complement) {
        size_t byDay = 0, cutCases = nonNegative(B);
        for (size_t d = 0; d < windowByDay.size(); ++d) {
            const HybridDayBounds bounds = hybridDayBounds(population.totalByDay[d], population.sparseByDay[d], nonSparseByDay[d], windowByDay[d], K, complement);
            if (!checkedAdd(byDay, bounds.xMax, byDay) || !checkedAdd(cutCases, nonNegative(nonSparseByDay[d]), cutCases)) return 0;
        }
        const size_t largest = std::min(byDay, cutCases);
        return largest == std::numeric_limits<size_t>::max() ? 0 : largest + 1;
    }
}

namespace {
    /** Widths the recursion's loops and bands span after trimming, each the smaller of its full range and Z standard
        deviations of the quantity it spans (+1): the state rows holding mass, the columns of X, and per weekday the
        placements of W_d and the columns of X_d given W_d. For the cost model only. */
    struct HybridTrimmedWidths {
        double rows = 0.0, cols = 0.0;
        std::array<double, 7> placements{}, dayWidths{};
    };
    HybridTrimmedWidths hybridTrimmedWidths(const HypergeometricProbabilityLookup::HybridPopulationMargins& population,
                                            const HypergeometricProbabilityLookup::CountByDay_t& windowByDay,
                                            const HypergeometricProbabilityLookup::CountByDay_t& nonSparseByDay,
                                            count_t sparseCases, count_t K, bool complement, double Z) {
        HybridTrimmedWidths widths;
        const double k = static_cast<double>(K), ns = static_cast<double>(population.sparseTotal), b = static_cast<double>(sparseCases);
        const double finite = ns > 1.0 ? (ns - k) / (ns - 1.0) : 0.0; // finite-population correction for the K tracked cases
        auto width = [Z](double full, double sd) { return std::isinf(Z) ? full : std::min(full, Z * sd + 1.0); }; // infinite Z: exact
        const double cols = static_cast<double>(hybridColumns(population, windowByDay, nonSparseByDay, sparseCases, K, complement));
        widths.rows = width(k + 1.0, std::sqrt(std::max(0.0, k * 0.25 * finite)));
        double varianceX = 0.0;
        for (size_t d = 0; d < windowByDay.size(); ++d) {
            const HybridDayBounds bounds = hybridDayBounds(
                population.totalByDay[d], population.sparseByDay[d], nonSparseByDay[d], windowByDay[d], K, complement
            );
            const double C = static_cast<double>(population.totalByDay[d]), T = static_cast<double>(windowByDay[d]);
            const double share = ns > 0.0 ? static_cast<double>(population.sparseByDay[d]) / ns : 0.0; // a sparse case's chance of weekday d
            const double placed = k * share * (1.0 - share) * finite;                                  // variance of W_d
            double dayVariance = 0.0;
            if (C > 0.0) {
                const double p = (static_cast<double>(nonSparseByDay[d]) + b * share) / C;      // cut's share of weekday d
                dayVariance = T * p * (1.0 - p) * (C > 1.0 ? (C - T) / (C - 1.0) : 0.0);       // X_d given W_d
                varianceX += dayVariance + placed * (T / C) * (T / C);                           // plus the spread W_d adds
            }
            widths.placements[d] = width(static_cast<double>(bounds.wMax) + 1.0, std::sqrt(std::max(0.0, placed)));
            widths.dayWidths[d] = width(static_cast<double>(bounds.xMax) + 1.0, std::sqrt(std::max(0.0, dayVariance)));
        }
        widths.cols = width(cols, std::sqrt(varianceX));
        return widths;
    }
    size_t ceilingSize(double value) { return value <= 0.0 ? 0 : static_cast<size_t>(std::ceil(value)); }

    /** Width of the range outside which every value of a count with variance v has probability below epsilon.
        Bernstein's inequality bounds each tail of a hypergeometric count (or a sum of independent ones) by
        exp(-t^2 / (2 (v + t/3))), so no value more than t = L/3 + sqrt(L^2/9 + 2 L v) from the mean, L = ln(1/epsilon),
        reaches epsilon, and a cutoff at epsilon keeps none of them: at most 2t + 1 values remain. For a large variance
        this is about sqrt(2 L) standard deviations either side, as for a normal; the L/3 term covers counts with a
        small mean, whose skewed tails reach much further than their standard deviation suggests. */
    double hybridKeptWidth(double variance, double epsilon) {
        const double L = std::log(1.0 / epsilon);
        return 2.0 * (L / 3.0 + std::sqrt(L * L / 9.0 + 2.0 * L * std::max(0.0, variance))) + 1.0;
    }

    /** Sizes of a trimmed build's banded buffers, following the recursion one weekday at a time.
        After trimming, the state kept holds only cells whose probability reaches epsilon, so its rows lie within the
        kept range of W so far (hypergeometric, variance K P (1-P) (N_S-K)/(N_S-1), P the share of sparse slots on the
        weekdays done) and every row's band within the kept range of X so far. The next state is laid out before
        trimming: its rows are the kept rows plus the placements of W_d (variance at most K q (1-q), q the share of the
        remaining sparse slots on weekday d), and its bands the kept band plus the weekday table's bands, which for
        different placements j sit up to (T_d / C_d) per placement apart. The state buffers are the largest of these
        over the weekdays, since each is laid out as some weekday's next state. Each weekday table row's band is within
        the kept range of X_d given W_d, at the largest variance over the placements. */
    struct HybridBandSizes {
        double stateCells = 0.0;  // one state buffer
        double dayBandCols = 0.0; // widest weekday table band
        double finalCols = 0.0;   // band of the final row: the PMF of X and its tails
    };
    HybridBandSizes hybridBandSizes(const HypergeometricProbabilityLookup::HybridPopulationMargins& population,
                                    const HypergeometricProbabilityLookup::CountByDay_t& windowByDay,
                                    const HypergeometricProbabilityLookup::CountByDay_t& nonSparseByDay,
                                    count_t K, bool complement, double rows, double cols, double epsilon) {
        HybridBandSizes sizes;
        const double k = static_cast<double>(K), ns = static_cast<double>(population.sparseTotal);
        const double finite = ns > 1.0 ? (ns - k) / (ns - 1.0) : 0.0;
        double doneShare = 0.0, varianceX = 0.0;
        double keptRows = 1.0, keptCols = 1.0; // before the first weekday the state is one cell
        double pool = ns;                       // sparse slots on this and later weekdays
        for (size_t d = 0; d < windowByDay.size(); ++d) {
            const count_t Cd = population.totalByDay[d], Sd = population.sparseByDay[d], Ad = nonSparseByDay[d], Td = windowByDay[d];
            const HybridDayBounds bounds = hybridDayBounds(Cd, Sd, Ad, Td, K, complement);
            const double C = static_cast<double>(Cd), S = static_cast<double>(Sd), A = static_cast<double>(Ad), T = static_cast<double>(Td);
            const double q = pool > 0.0 ? std::min(1.0, S / pool) : 0.0;
            const double placements = std::min(static_cast<double>(bounds.wMax) + 1.0, hybridKeptWidth(k * q * (1.0 - q), epsilon));
            double dayVariance = 0.0, rate = 0.0;
            if (C > 0.0) {
                // The cut's share of the weekday over the placements j = 0..w_max; p (1 - p) is largest nearest 1/2.
                const double wMax = static_cast<double>(bounds.wMax);
                const double pA = std::max(0.0, std::min(1.0, (complement ? A + S : A) / C));
                const double pB = std::max(0.0, std::min(1.0, (complement ? A + S - wMax : A + wMax) / C));
                const double pLow = std::min(pA, pB), pHigh = std::max(pA, pB);
                const double spread = (pLow <= 0.5 && pHigh >= 0.5) ? 0.25 : std::max(pLow * (1.0 - pLow), pHigh * (1.0 - pHigh));
                dayVariance = T * spread * (C > 1.0 ? (C - T) / (C - 1.0) : 0.0);
                rate = T / C;
            }
            const double dayWidth = std::min(static_cast<double>(bounds.xMax) + 1.0, hybridKeptWidth(dayVariance, epsilon));
            sizes.dayBandCols = std::max(sizes.dayBandCols, dayWidth);
            // The next state, before trimming.
            const double nextRows = std::min(rows, keptRows + placements - 1.0);
            const double nextCols = std::min(cols, keptCols + dayWidth + std::ceil(rate * (placements - 1.0)) - 1.0);
            sizes.stateCells = std::max(sizes.stateCells, nextRows * nextCols);
            // The state kept after trimming this weekday.
            const double share = ns > 0.0 ? S / ns : 0.0;
            doneShare = std::min(1.0, doneShare + share);
            varianceX += dayVariance + k * share * (1.0 - share) * finite * rate * rate;
            keptRows = std::min(rows, hybridKeptWidth(k * doneShare * (1.0 - doneShare) * finite, epsilon));
            keptCols = std::min(cols, hybridKeptWidth(varianceX, epsilon));
            pool -= S;
        }
        sizes.finalCols = keptCols;
        return sizes;
    }
}

/** Workspace of buildHybridDistribution, in bytes: every vector it allocates, at the largest capacity it reaches
    (the build only ever grows a vector to the exact size asked). The two must change together.
      - Exact build (epsilon 0): a strict upper bound, each state row and weekday table row at its full width.
      - Trimmed build: each row is stored only over its band, and the bands are sized by hybridBandSizes from
        Bernstein tail bounds - rigorous for each weekday table and for the rows of W, an approximation for the
        bands of X (a mixture over W). Builds record their actual use, and the statistics report the largest
        actual / estimate and how many builds went over. */
HypergeometricProbabilityLookup::HybridWorkspaceEstimate HypergeometricProbabilityLookup::estimateHybridWorkspace(
    const HybridPopulationMargins& population, const CountByDay_t& windowByDay, const CountByDay_t& nonSparseByDay, count_t sparseCases,
    double epsilon
) {
    HybridWorkspaceEstimate estimate;
    const count_t NS = population.sparseTotal;
    const bool complement = NS - sparseCases < sparseCases;
    const count_t K = std::max(static_cast<count_t>(0), complement ? NS - sparseCases : sparseCases);
    bool ok = true;
    const size_t rows = nonNegative(K) + 1;
    const size_t cols = hybridColumns(population, windowByDay, nonSparseByDay, sparseCases, K, complement);
    ok = cols != 0;
    size_t dayRows = 0, dayCols = 0;
    for (size_t d = 0; d < windowByDay.size(); ++d) {
        const HybridDayBounds bounds = hybridDayBounds(population.totalByDay[d], population.sparseByDay[d], nonSparseByDay[d], windowByDay[d], K, complement);
        dayRows = std::max(dayRows, bounds.wMax + 1);
        dayCols = std::max(dayCols, bounds.xMax + 1);
    }
    size_t states = 0, dayCells = 0, doubles = 0, indexes = 0, bytes = 0, doubleBytes = 0, indexBytes = 0;
    size_t bandCols = cols, dayBandCols = dayCols;
    if (ok && epsilon > 0.0) {
        const HybridBandSizes sizes = hybridBandSizes(
            population, windowByDay, nonSparseByDay, K, complement, static_cast<double>(rows), static_cast<double>(cols), epsilon
        );
        const double largest = static_cast<double>(std::numeric_limits<size_t>::max()) / 4.0;
        ok = sizes.stateCells < largest;
        states = ok ? ceilingSize(sizes.stateCells) : 0;
        bandCols = std::min(cols, ceilingSize(sizes.finalCols));
        dayBandCols = std::min(dayCols, ceilingSize(sizes.dayBandCols));
    } else {
        ok = ok && checkedMul(rows, cols, states);
    }
    ok = ok && checkedMul(dayRows, dayBandCols, dayCells);
    // doubles: the current and next state bands, the weekday table bands and the one full-width row each is
    // computed in, the mass trimmed from each table row, the three log-combination vectors, the PMF of X and
    // both tail arrays.
    const size_t pmf = std::min(cols, bandCols);
    const size_t doubleParts[] = { states, states, dayCells, dayCols, dayRows, dayRows, rows, rows, pmf, pmf, pmf };
    for (size_t part : doubleParts) ok = ok && checkedAdd(doubles, part, doubles);
    // indexes: the support bounds, band offsets and band starts of the current and next states, and the support
    // bounds of the weekday table.
    const size_t indexParts[] = { rows, rows, rows, rows, rows, rows, rows, rows, dayRows, dayRows };
    for (size_t part : indexParts) ok = ok && checkedAdd(indexes, part, indexes);
    ok = ok && checkedMul(doubles, sizeof(double), doubleBytes) && checkedMul(indexes, sizeof(size_t), indexBytes) &&
         checkedAdd(doubleBytes, indexBytes, bytes);

    estimate.overflow = !ok;
    estimate.jointCells = states;
    estimate.dayCells = dayCells;
    estimate.pmfTerms = cols;
    estimate.bytes = ok ? bytes : std::numeric_limits<size_t>::max();
    return estimate;
}

/** Estimated seconds for one level-0 (cutoff 1e-30) build. The recursion's loops run over the ranges trimming keeps,
    which for a 1e-30 cutoff are about +-11.7 standard deviations wide (Z below) wherever that is narrower than the
    full range. So the cost is taken as
        a * sum_d rows * cols * placements_d * dayWidth_d   (the inner loops of the recursion, on trimmed widths)
      + b * sum_d (w_max,d + 1) * (x_max,d + 1)              (filling each weekday table, which is not trimmed)
    with each width the smaller of its full range and Z standard deviations of the quantity it spans. a and b were
    fitted to timed builds of the large data set's cuts (B = 33 to 640); every one is predicted within a factor of
    1.3. For ordering prebuilds and estimating their total only - never used for a result. */
double HypergeometricProbabilityLookup::estimateHybridBuildCost(
    const HybridPopulationMargins& population, const CountByDay_t& windowByDay, const CountByDay_t& nonSparseByDay, count_t sparseCases,
    double epsilon
) {
    // Z = 23.5 was fitted to level-0 builds (cutoff 1e-30). A normal tail reaches epsilon about sqrt(2 ln(1/epsilon))
    // standard deviations out, so other cutoffs scale Z by sqrt(ln(1/epsilon) / ln(1e30)); exact builds span the full
    // widths, which an infinite Z gives.
    static const double Z_FITTED = 23.5, FITTED_LOG = std::log(1e30), SECONDS_PER_STEP = 5.0e-11, SECONDS_PER_TABLE_CELL = 1.6e-7;
    const double Z = epsilon > 0.0 ? Z_FITTED * std::sqrt(std::log(1.0 / epsilon) / FITTED_LOG) : std::numeric_limits<double>::infinity();
    const count_t NS = population.sparseTotal;
    if (NS <= 0) return 0.0;
    const bool complement = NS - sparseCases < sparseCases;
    const count_t K = std::max(static_cast<count_t>(0), complement ? NS - sparseCases : sparseCases);
    const HybridTrimmedWidths widths = hybridTrimmedWidths(population, windowByDay, nonSparseByDay, sparseCases, K, complement, Z);
    double steps = 0.0, tableCells = 0.0;
    for (size_t d = 0; d < windowByDay.size(); ++d) {
        const HybridDayBounds bounds = hybridDayBounds(
            population.totalByDay[d], population.sparseByDay[d], nonSparseByDay[d], windowByDay[d], K, complement
        );
        tableCells += (static_cast<double>(bounds.wMax) + 1.0) * (static_cast<double>(bounds.xMax) + 1.0);
        steps += widths.rows * widths.cols * widths.placements[d] * widths.dayWidths[d];
    }
    return SECONDS_PER_STEP * steps + SECONDS_PER_TABLE_CELL * tableCells;
}

size_t HypergeometricProbabilityLookup::recommendedHybridWorkspaceBudget(unsigned long long physicalMemoryBytes) {
    if (sizeof(size_t) < 8) return DEFAULT_HYBRID_WORKSPACE_BUDGET_BYTES;
    const unsigned long long quarter = physicalMemoryBytes / 4;
    return quarter > DEFAULT_HYBRID_WORKSPACE_BUDGET_BYTES ? static_cast<size_t>(quarter) : DEFAULT_HYBRID_WORKSPACE_BUDGET_BYTES;
}

void HypergeometricProbabilityLookup::setHybridPopulation(const HybridPopulationMargins& population) {
    if (population != _hybrid_population) {
        // Distributions cached so far were built against the previous margins.
        for (size_t shard = 0; shard < _shard_count; ++shard) {
            boost::mutex::scoped_lock lock(_shards[shard].mutex);
            _shards[shard].hybridCache.clear();
        }
    }
    _hybrid_population = population;
    std::cout << "Hybrid Population = " << _hybrid_population.toString() << std::endl;
}

double HypergeometricProbabilityLookup::getHybridProbabilityFor(
    Parameters::ScanRateType scanrate, const CountByDay_t& windowByDay, const CountByDay_t& nonSparseByDay, count_t sparseCases, count_t x
) const {
    const HybridPopulationMargins& population = _hybrid_population;
    // Exact reductions to distributions that already exist. Each keeps fixed margins, so none of them
    // creates simulation-dependent cache keys either.
    if (!population.anySparse() || sparseCases == 0) // Y = 0, so X = U: one stratum per weekday with S_d = A_d.
        return getStratifiedProbabilityFor(scanrate, population.totalByDay, nonSparseByDay, windowByDay, x);
    if (population.allSparse()) { // no weekday conditioning at all: the DOW-off hypergeometric
        count_t T = std::accumulate(windowByDay.begin(), windowByDay.end(), static_cast<count_t>(0));
        return getProbabilityForChecked(T, sparseCases, x);
    }
    if (sparseCases == population.sparseTotal) { // Y = V, so X = U + V: one stratum per weekday with S_d = A_d + C^S_d.
        CountByDay_t combined;
        for (size_t d = 0; d < combined.size(); ++d) combined[d] = nonSparseByDay[d] + population.sparseByDay[d];
        return getStratifiedProbabilityFor(scanrate, population.totalByDay, combined, windowByDay, x);
    }
    // The shortcuts above are exactly the cases isGeneralHybridCase rejects; the key census relies on it.
    assert(isGeneralHybridCase(sparseCases));

    _report_iteration_ = true;

    // General (mixed) case.
    HybridMarginKey key = { scanrate, windowByDay, nonSparseByDay, sparseCases };
    CacheShard& shard = shardForHybrid(key);
    // The ladder level to start from: the first one not yet built, or the first one built that rejects x.
    size_t level = 0;
    {
        CacheLock lock(shard);
        ++shard.hybridCounters.requests;
        auto found = shard.hybridCache.find(key);
        if (found != shard.hybridCache.end()) {
            const std::vector<HybridDistribution>& levels = found->second.levels;
            for (; level < levels.size(); ++level) {
                double probability = PROBABILITY_UNSET;
                if (acceptHybridAnswer(scanrate, levels[level], x, probability)) {
                    ++shard.hybridCounters.cacheHits;
                    if (level > 0) ++shard.hybridCounters.finerLevelAnswers;
                    //std::cout << "General (mixed) case - hit." << std::endl;
                    return probability;
                }
            }
        }
        ++shard.hybridCounters.cacheMisses;
    }

    //std::cout << "General (mixed) case - miss." << std::endl;

    bool valid = sparseCases > 0 && sparseCases < population.sparseTotal && x >= 0;
    for (size_t d = 0; d < windowByDay.size() && valid; ++d) {
        valid = nonSparseByDay[d] >= 0 && windowByDay[d] >= 0 && windowByDay[d] <= population.totalByDay[d] &&
                nonSparseByDay[d] + population.sparseByDay[d] <= population.totalByDay[d];
    }
    if (!valid) {
        CacheLock lock(shard);
        ++shard.hybridCounters.invalidRequests;
        return PROBABILITY_UNSET;
    }

    // Build each missing level in turn until one accepts x. The last level is exact and always accepts.
    // Builds run outside the lock and reserve their workspace from the shared budget first; another thread may
    // add the same level meanwhile, in which case its copy is kept and this one discarded, so every thread reads
    // the same distribution for a level.
    const std::vector<double>& ladder = _hybrid_trim_ladder;
    for (; level < ladder.size(); ++level) {
        const std::vector<HybridDistribution>* levels = nullptr;
        try {
            buildAndStoreHybridLevel(key, level, std::function<bool()>(), &levels);
        } catch (resolvable_error&) {
            CacheLock lock(shard);
            ++shard.hybridCounters.workspaceRejections;
            throw;
        }
        CacheLock lock(shard);
        if (!levels) { // no arrangement of these margins is possible
            ++shard.hybridCounters.invalidRequests;
            return PROBABILITY_UNSET;
        }
        // Read the stored copy of this level, which is the same for every thread.
        double probability = PROBABILITY_UNSET;
        if (acceptHybridAnswer(scanrate, (*levels)[level], x, probability) || level + 1 == ladder.size()) {
            if (level > 0) ++shard.hybridCounters.finerLevelAnswers;
            return probability;
        }
    }
    return PROBABILITY_UNSET; // not reached: the ladder ends with an exact level
}

bool HypergeometricProbabilityLookup::buildAndStoreHybridLevel(
    const HybridMarginKey& key, size_t level, const std::function<bool()>& cancel, const std::vector<HybridDistribution>** levels,
    unsigned long long* buildNanoseconds
) const {
    const HybridPopulationMargins& population = _hybrid_population;
    CacheShard& shard = shardForHybrid(key);
    const double epsilon = _hybrid_trim_ladder.at(level);
    const HybridWorkspaceEstimate estimate = estimateHybridWorkspace(population, key.windowByDay, key.nonSparseByDay, key.sparseCases, epsilon);
    if (estimate.overflow || estimate.bytes > _hybrid_workspace.total()) {
        const double megabyte = 1024.0 * 1024.0;
        throw resolvable_error(
            "Error: The day-of-week adjusted probability of a candidate cluster mixing sparse and non-sparse nodes needs %s%.1f MB of\n"
            "       temporary memory, but only %.1f MB is allowed for day-of-week calculations in total.\n"
            "       Reducing the maximum temporal window may avoid this.\n"
            "       Cluster margins: %s\n",
            estimate.overflow ? "more than " : "", estimate.overflow ? static_cast<double>(std::numeric_limits<size_t>::max()) / megabyte : static_cast<double>(estimate.bytes) / megabyte,
            static_cast<double>(_hybrid_workspace.total()) / megabyte, key.toString().c_str()
        );
    }
    HybridDistribution built;
    unsigned long long elapsed = 0;
    size_t actualBytes = 0;
    {
        // Stage B: wait for the workspace, then build. The reservation is released before the shard lock is
        // taken, so no thread ever holds one while waiting for the other.
        WorkspaceReservation reservation(_hybrid_workspace, estimate.bytes, cancel);
        if (!reservation.held()) return false; // cancelled while waiting
        const auto started = std::chrono::steady_clock::now();
        built = buildHybridDistribution(key.scanrate, key, epsilon, &actualBytes);
        elapsed = static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()
        );
    }
    if (buildNanoseconds) *buildNanoseconds = elapsed; // the build alone, not the wait for workspace


    //if (elapsed > 10000000000ULL) // only the slowest builds, about 0.1% of them on the large data set
    //    std::cout << "  slow day-of-week build: " << (static_cast<double>(elapsed) / 1e9) << " s, cutoff " << epsilon << ", " << key.toString() << std::endl;


    // The stored tails plus what the cutoff removed must account for all of the probability.
    double massDeviation = -1.0;
    if (!built.tails.empty()) {
        const double mass = built.tails.lowerTailProbabilities.empty() ? built.tails.upperTailProbabilities.front() : built.tails.lowerTailProbabilities.back();
        massDeviation = std::fabs(1.0 - (mass + built.removedMass));
    }

    CacheLock lock(shard);
    HybridCounters& counters = shard.hybridCounters;
    counters.maxJointCells = std::max(counters.maxJointCells, estimate.jointCells);
    counters.maxWorkspaceBytes = std::max(counters.maxWorkspaceBytes, estimate.bytes);
    counters.buildNanoseconds += elapsed;
    counters.maxBuildNanoseconds = std::max(counters.maxBuildNanoseconds, elapsed);
    if (level < counters.levelBuilds.size()) {
        ++counters.levelBuilds[level];
        counters.levelNanoseconds[level] += elapsed;
    }
    counters.maxRemovedMass = std::max(counters.maxRemovedMass, built.removedMass);
    counters.maxActualWorkspaceBytes = std::max(counters.maxActualWorkspaceBytes, actualBytes);
    if (actualBytes > estimate.bytes) ++counters.workspaceOverEstimate;
    if (estimate.bytes > 0)
        counters.maxWorkspaceRatio = std::max(counters.maxWorkspaceRatio, static_cast<double>(actualBytes) / static_cast<double>(estimate.bytes));
    if (massDeviation >= 0.0) {
        ++counters.massConservationChecks;
        counters.maxMassDeviation = std::max(counters.maxMassDeviation, massDeviation);
    }
    if (built.tails.empty()) {
        if (levels) *levels = nullptr;
        return true;
    }
    std::vector<HybridDistribution>& stored = shard.hybridCache[key].levels;
    if (stored.size() == level) stored.push_back(std::move(built));
    if (levels) *levels = &stored;
    return true;
}

namespace {
    /** What one prebuild worker is building right now, for crediting builds under way in the progress. */
    struct HybridInFlight {
        std::atomic<long long> startedNanoseconds{ -1 }; // since the prebuild started; -1: not building
        std::atomic<double> estimatedSeconds{ 0.0 };
    };
    long long nanosecondsSince(std::chrono::steady_clock::time_point started) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    }
    /** Runs `worker` on `threads` threads and, while they run, calls `report` from the calling thread about once a
        second, then once more after they have all stopped. A report that throws is ignored: progress output must
        never strand the workers. */
    void runPrebuildWorkers(unsigned int threads, const std::function<void(unsigned int)>& worker, const std::function<void(bool)>& report) {
        std::atomic<unsigned int> running(threads);
        boost::thread_group workers;
        for (unsigned int t = 0; t < threads; ++t)
            workers.create_thread([&worker, &running, t]() { worker(t); --running; });
        auto last = std::chrono::steady_clock::now();
        while (running.load() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const auto now = std::chrono::steady_clock::now();
            if (report && now - last >= std::chrono::seconds(1)) {
                try { report(false); } catch (...) {}
                last = now;
            }
        }
        workers.join_all();
        if (report) { try { report(true); } catch (...) {} }
    }
}

HypergeometricProbabilityLookup::HybridPrebuildStatistics HypergeometricProbabilityLookup::prebuildHybridDistributions(
    std::vector<HybridMarginKey> keys, unsigned int threads, const std::function<bool()>& cancel, const HybridProgressCallback& progress
) {
    return prebuildHybridDistributions(std::move(keys), std::vector<HybridAnswerRequest>(), threads, cancel, progress, nullptr);
}

HypergeometricProbabilityLookup::HybridPrebuildStatistics HypergeometricProbabilityLookup::prebuildHybridFinerLevels(
    std::vector<HybridAnswerRequest> requests, unsigned int threads, const std::function<bool()>& cancel, const HybridProgressCallback& progress
) {
    HybridPrebuildStatistics finer;
    prebuildHybridDistributions(std::vector<HybridMarginKey>(), std::move(requests), threads, cancel, progress, &finer);
    return finer;
}

namespace {
    /** One key of a prebuild: its first level, then any finer levels the observed scan's answers need. */
    struct HybridPrebuildItem {
        bool inKeys = false;         // given as a key: its first level counts toward the main statistics
        bool hasAnswers = false;     // the observed scan asks counts of it
        bool answerBuilt = false;    // a build was counted toward the answers' statistics
        double estimate = 0.0;       // estimated seconds of its first level
        std::vector<count_t> counts; // answers no level built so far accepts; only the worker holding the item touches it
    };
    unsigned long long toMicroseconds(double seconds) { return static_cast<unsigned long long>(seconds * 1e6); }
}

HypergeometricProbabilityLookup::HybridPrebuildStatistics HypergeometricProbabilityLookup::prebuildHybridDistributions(
    std::vector<HybridMarginKey> keys, std::vector<HybridAnswerRequest> answers, unsigned int threads,
    const std::function<bool()>& cancel, const HybridProgressCallback& progress, HybridPrebuildStatistics* finerStatistics
) {
    HybridPrebuildStatistics statistics, finer;
    statistics.keys = keys.size();
    finer.keys = answers.size();
    statistics.threads = finer.threads = std::max(1u, threads);
    const size_t ladderSize = _hybrid_trim_ladder.size();

    // One item per key that does not take a shortcut, then one per answer key not among them; answers attach to
    // their key's first item.
    std::vector<HybridPrebuildItem> items;
    std::vector<HybridMarginKey> itemKeys;
    std::unordered_map<HybridMarginKey, size_t, HybridMarginKeyHash> itemOf;
    size_t keyItems = 0, answerItems = 0;
    for (HybridMarginKey& key : keys) {
        if (!isGeneralHybridCase(key.sparseCases)) continue;
        HybridPrebuildItem item;
        item.inKeys = true;
        itemOf.emplace(key, items.size()); // a repeated key keeps its first item
        itemKeys.push_back(std::move(key));
        items.push_back(std::move(item));
        ++keyItems;
    }
    for (HybridAnswerRequest& answer : answers) {
        if (!isGeneralHybridCase(answer.key.sparseCases) || answer.counts.empty()) continue;
        auto found = itemOf.find(answer.key);
        size_t index = found == itemOf.end() ? items.size() : found->second;
        if (found == itemOf.end()) {
            itemOf.emplace(answer.key, index);
            itemKeys.push_back(answer.key);
            items.push_back(HybridPrebuildItem());
        }
        HybridPrebuildItem& item = items[index];
        if (!item.hasAnswers) ++answerItems;
        item.hasAnswers = true;
        item.counts.insert(item.counts.end(), answer.counts.begin(), answer.counts.end());
    }
    // First levels largest first, so the slowest builds start at once rather than finishing last; ties keep the given
    // order, so the order (and therefore which thread builds what) is reproducible - though results never depend on it.
    std::vector<std::pair<double, size_t>> order;
    order.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const HybridMarginKey& key = itemKeys[i];
        items[i].estimate = estimateHybridBuildCost(_hybrid_population, key.windowByDay, key.nonSparseByDay, key.sparseCases);
        (items[i].inKeys ? statistics : finer).estimatedSeconds += items[i].estimate;
        order.emplace_back(items[i].estimate, i);
    }
    std::stable_sort(order.begin(), order.end(), [](const std::pair<double, size_t>& a, const std::pair<double, size_t>& b) { return a.first > b.first; });

    const size_t peakBefore = _hybrid_workspace.peak(), waitsBefore = _hybrid_workspace.waits();
    const unsigned long long waitedBefore = _hybrid_workspace.waitedNanoseconds();
    // The queue: first levels in `order`, and items whose answers need a finer level, largest first. Finer levels go
    // first: they come from the largest keys, and would otherwise be left until every first level had started.
    std::mutex queueMutex;
    std::condition_variable queueChanged;
    size_t nextFirst = 0, active = 0;
    std::vector<std::pair<double, size_t>> finerQueue; // a max-heap on estimated seconds
    // Main statistics (first levels of keys) and answer statistics (every build made for answers, and their outcome).
    std::atomic<size_t> built(0), cached(0), impossible(0), keysDone(0);
    std::atomic<size_t> answerBuilds(0), satisfied(0), answerImpossible(0), answersDone(0);
    std::array<std::atomic<size_t>, HYBRID_MAX_TRIM_LEVELS> answerLevelBuilt;
    for (auto& count : answerLevelBuilt) count = 0;
    std::atomic<unsigned long long> keyNanoseconds(0), answerNanoseconds(0);
    // Progress: every build, weighted by estimated seconds (in microseconds). The total grows as finer levels start.
    std::atomic<size_t> itemsDone(0), builds(0), finerBuilds(0);
    std::atomic<unsigned long long> totalEstimateMicro(0), doneEstimateMicro(0), builtEstimateMicro(0), buildNanoseconds(0);
    for (const HybridPrebuildItem& item : items) totalEstimateMicro += toMicroseconds(item.estimate);
    std::unique_ptr<HybridInFlight[]> inFlight(new HybridInFlight[statistics.threads]);
    std::atomic<bool> stop(false);
    std::mutex errorMutex;
    std::exception_ptr error;
    auto stopping = [&]() { return stop.load() || (cancel && cancel()); };
    const auto started = std::chrono::steady_clock::now();
    const size_t NONE = static_cast<size_t>(-1);

    // Takes the next item to work on, or returns false when there is nothing left (or the prebuild is stopping). Waits
    // while the queue is empty but builds under way may still queue finer levels.
    auto take = [&](size_t& index, bool& finerTask) -> bool {
        std::unique_lock<std::mutex> lock(queueMutex);
        for (;;) {
            if (stopping()) return false;
            if (!finerQueue.empty()) {
                std::pop_heap(finerQueue.begin(), finerQueue.end());
                index = finerQueue.back().second;
                finerQueue.pop_back();
                finerTask = true;
                ++active;
                return true;
            }
            if (nextFirst < order.size()) {
                index = order[nextFirst++].second;
                finerTask = false;
                ++active;
                return true;
            }
            if (active == 0) return false;
            queueChanged.wait_for(lock, std::chrono::milliseconds(WorkspaceBudget::CANCEL_POLL_MILLISECONDS));
        }
    };
    auto finish = [&](size_t queueFiner) {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            --active;
            if (queueFiner != NONE) {
                finerQueue.emplace_back(items[queueFiner].estimate, queueFiner);
                std::push_heap(finerQueue.begin(), finerQueue.end());
            }
        }
        queueChanged.notify_all();
    };
    // Builds one level of an item, as an on-demand request would. False if cancelled while waiting for workspace.
    auto build = [&](unsigned int slot, size_t index, size_t level, const std::vector<HybridDistribution>** levels, unsigned long long& elapsed) {
        const HybridMarginKey& key = itemKeys[index];
        const double estimate = level == 0 ? items[index].estimate :
            estimateHybridBuildCost(_hybrid_population, key.windowByDay, key.nonSparseByDay, key.sparseCases, _hybrid_trim_ladder[level]);
        if (level > 0) totalEstimateMicro += toMicroseconds(estimate);
        inFlight[slot].estimatedSeconds = estimate;
        inFlight[slot].startedNanoseconds = nanosecondsSince(started);
        const bool finished = buildAndStoreHybridLevel(key, level, stopping, levels, &elapsed);
        inFlight[slot].startedNanoseconds = -1;
        if (!finished) return false;
        buildNanoseconds += elapsed;
        builtEstimateMicro += toMicroseconds(estimate);
        doneEstimateMicro += toMicroseconds(estimate);
        ++builds;
        if (level > 0) ++finerBuilds;
        CacheShard& shard = shardForHybrid(key);
        CacheLock lock(shard);
        ++shard.hybridCounters.prebuilt;
        return true;
    };
    auto countAnswerBuild = [&](HybridPrebuildItem& item, size_t level, unsigned long long elapsed) {
        answerNanoseconds += elapsed;
        ++answerLevelBuilt[level];
        ++answerBuilds;
        item.answerBuilt = true;
    };
    // Drops the counts this level accepts, as an on-demand request reading it would. Under the shard lock.
    auto acceptAt = [&](size_t index, const std::vector<HybridDistribution>& levels, size_t level) {
        const HybridMarginKey& key = itemKeys[index];
        const HybridDistribution& distribution = levels[level];
        std::vector<count_t>& counts = items[index].counts;
        counts.erase(std::remove_if(counts.begin(), counts.end(), [&](count_t x) {
            double probability = PROBABILITY_UNSET;
            return acceptHybridAnswer(key.scanrate, distribution, x, probability);
        }), counts.end());
    };
    auto answersFinished = [&](const HybridPrebuildItem& item, bool possible) {
        if (!possible) ++answerImpossible;
        else if (!item.answerBuilt) ++satisfied;
        ++answersDone;
    };
    // The first level of an item, then - if its answers need more - queues it for the finer levels.
    auto firstLevel = [&](unsigned int slot, size_t index) {
        HybridPrebuildItem& item = items[index];
        const HybridMarginKey& key = itemKeys[index];
        CacheShard& shard = shardForHybrid(key);
        const std::vector<HybridDistribution>* levels = nullptr;
        {
            CacheLock lock(shard);
            auto found = shard.hybridCache.find(key);
            if (found != shard.hybridCache.end() && !found->second.levels.empty()) levels = &found->second.levels;
        }
        if (levels) {
            if (item.inKeys) ++cached;
            doneEstimateMicro += toMicroseconds(item.estimate);
        } else {
            unsigned long long elapsed = 0; // building only: time waiting for workspace is reported apart
            if (!build(slot, index, 0, &levels, elapsed)) return false;
            if (item.inKeys) {
                keyNanoseconds += elapsed;
                if (levels) ++built; else ++impossible;
            } else countAnswerBuild(item, 0, elapsed);
        }
        if (item.inKeys) ++keysDone;
        bool needsFiner = false;
        if (item.hasAnswers) {
            if (levels) {
                CacheLock lock(shard);
                acceptAt(index, *levels, 0);
                needsFiner = !item.counts.empty() && ladderSize > 1;
            }
            if (!needsFiner) answersFinished(item, levels != nullptr);
        }
        if (!needsFiner) ++itemsDone;
        finish(needsFiner ? index : NONE);
        return true;
    };
    // Each finer level in turn while some count is still unanswered, as on request.
    auto finerLevels = [&](unsigned int slot, size_t index) {
        HybridPrebuildItem& item = items[index];
        const HybridMarginKey& key = itemKeys[index];
        CacheShard& shard = shardForHybrid(key);
        bool possible = true;
        for (size_t level = 1; level < ladderSize && !item.counts.empty(); ++level) {
            const std::vector<HybridDistribution>* levels = nullptr;
            {
                CacheLock lock(shard);
                auto found = shard.hybridCache.find(key);
                if (found != shard.hybridCache.end() && found->second.levels.size() > level) levels = &found->second.levels;
            }
            if (!levels) {
                unsigned long long elapsed = 0;
                if (!build(slot, index, level, &levels, elapsed)) return false;
                countAnswerBuild(item, level, elapsed);
                if (!levels) { possible = false; break; } // no arrangement of these margins is possible
            }
            CacheLock lock(shard);
            acceptAt(index, *levels, level);
        }
        answersFinished(item, possible);
        ++itemsDone;
        finish(NONE);
        return true;
    };
    auto worker = [&](unsigned int slot) {
        try {
            size_t index = 0;
            bool finerTask = false;
            while (take(index, finerTask))
                if (!(finerTask ? finerLevels(slot, index) : firstLevel(slot, index))) return; // cancelled while waiting
        } catch (...) {
            inFlight[slot].startedNanoseconds = -1;
            {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (!error) error = std::current_exception();
                stop = true;
            }
            queueChanged.notify_all();
        }
    };
    double lastFraction = 0.0; // reports never go backwards, though the total grows as finer levels start
    auto report = [&](bool finished) {
        if (!progress) return;
        HybridPrebuildProgress now;
        now.keys = items.size();
        now.keysDone = itemsDone;
        now.builds = builds;
        now.finerBuilds = finerBuilds;
        now.threads = statistics.threads;
        now.finished = finished;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            now.queueEmpty = finerQueue.empty() && nextFirst >= order.size();
        }
        const long long elapsedNanoseconds = nanosecondsSince(started);
        now.elapsedSeconds = static_cast<double>(elapsedNanoseconds) / 1e9;
        // Actual seconds per estimated second, from the builds finished so far (the estimate is in single-threaded
        // desktop seconds; this machine and its load set the ratio).
        const double builtEstimate = static_cast<double>(builtEstimateMicro.load()) / 1e6;
        const double ratio = builtEstimate > 0.0 ? (static_cast<double>(buildNanoseconds.load()) / 1e9) / builtEstimate : 1.0;
        double credit = 0.0, longestLeft = 0.0;
        for (unsigned int t = 0; t < statistics.threads; ++t) {
            const long long since = inFlight[t].startedNanoseconds.load();
            if (since < 0) continue;
            ++now.threadsBuilding;
            const double estimate = inFlight[t].estimatedSeconds.load();
            const double expected = estimate * ratio;
            const double running = static_cast<double>(elapsedNanoseconds - since) / 1e9;
            credit += estimate * (expected > 0.0 ? std::min(0.95, running / expected) : 0.0);
            longestLeft = std::max(longestLeft, expected - running);
        }
        const double doneEstimate = static_cast<double>(doneEstimateMicro.load()) / 1e6;
        const double totalEstimate = static_cast<double>(totalEstimateMicro.load()) / 1e6;
        if (finished && now.keysDone == now.keys) now.fractionDone = 1.0;
        else if (totalEstimate > 0.0) now.fractionDone = std::min(1.0, (doneEstimate + credit) / totalEstimate);
        else if (now.keys > 0) now.fractionDone = static_cast<double>(now.keysDone) / static_cast<double>(now.keys);
        now.fractionDone = std::max(now.fractionDone, lastFraction);
        lastFraction = now.fractionDone;
        // Time remaining: at the rate so far - but never less than the longest build under way still needs, and once
        // nothing is left to start, just that, since the remaining builds no longer share out across the threads.
        if (finished) now.remainingSeconds = 0.0;
        else if (now.fractionDone >= 0.005 && now.elapsedSeconds >= 5.0) {
            const double atRate = now.elapsedSeconds * (1.0 - now.fractionDone) / now.fractionDone;
            now.remainingSeconds = now.queueEmpty ? longestLeft : std::max(atRate, longestLeft);
            now.remainingSeconds = std::max(0.0, now.remainingSeconds);
        }
        progress(now);
    };
    runPrebuildWorkers(statistics.threads, worker, report);

    const double wallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    for (HybridPrebuildStatistics* s : { &statistics, &finer }) {
        s->wallSeconds = wallSeconds;
        s->workspacePeakBytes = std::max(peakBefore, _hybrid_workspace.peak());
        s->workspaceWaits = _hybrid_workspace.waits() - waitsBefore;
        s->workspaceWaitSeconds = static_cast<double>(_hybrid_workspace.waitedNanoseconds() - waitedBefore) / 1e9;
    }
    statistics.built = built;
    statistics.levelBuilt[0] = built + impossible;
    statistics.alreadyCached = cached;
    statistics.impossible = impossible;
    statistics.notStarted = keyItems - std::min(keyItems, static_cast<size_t>(keysDone));
    statistics.buildSeconds = static_cast<double>(keyNanoseconds.load()) / 1e9;
    for (size_t level = 0; level < answerLevelBuilt.size(); ++level) finer.levelBuilt[level] = answerLevelBuilt[level];
    finer.built = answerBuilds;
    finer.alreadyCached = satisfied;
    finer.impossible = answerImpossible;
    finer.notStarted = answerItems - std::min(answerItems, static_cast<size_t>(answersDone));
    finer.buildSeconds = static_cast<double>(answerNanoseconds.load()) / 1e9;
    if (finerStatistics) *finerStatistics = finer;
    if (error) std::rethrow_exception(error);
    return statistics;
}

bool HypergeometricProbabilityLookup::WorkspaceBudget::acquire(size_t bytes, const std::function<bool()>& cancel) {
    boost::mutex::scoped_lock lock(_mutex);
    if (bytes > _total) return false; // could never fit
    auto fits = [&]() { return _inUse + bytes <= _total; };
    if (_queue.empty() && fits()) {
        _inUse += bytes;
        _peak = std::max(_peak, _inUse);
        return true;
    }
    // Wait in arrival order: only the oldest waiter may take workspace, so a large request isn't overtaken forever.
    const unsigned long long ticket = _nextTicket++;
    _queue.push_back(ticket);
    ++_waits;
    const auto started = std::chrono::steady_clock::now();
    bool acquired = false;
    for (;;) {
        if (_queue.front() == ticket && fits()) { acquired = true; break; }
        if (cancel && cancel()) break;
        _changed.timed_wait(lock, boost::posix_time::milliseconds(CANCEL_POLL_MILLISECONDS));
    }
    _queue.erase(std::find(_queue.begin(), _queue.end(), ticket));
    _waited += static_cast<unsigned long long>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()
    );
    if (acquired) {
        _inUse += bytes;
        _peak = std::max(_peak, _inUse);
    }
    _changed.notify_all(); // the next waiter is now at the front
    return acquired;
}
void HypergeometricProbabilityLookup::WorkspaceBudget::release(size_t bytes) {
    {
        boost::mutex::scoped_lock lock(_mutex);
        _inUse -= std::min(bytes, _inUse);
    }
    _changed.notify_all();
}
void HypergeometricProbabilityLookup::WorkspaceBudget::setTotal(size_t bytes) {
    boost::mutex::scoped_lock lock(_mutex);
    _total = bytes;
}
size_t HypergeometricProbabilityLookup::WorkspaceBudget::total() const { boost::mutex::scoped_lock lock(_mutex); return _total; }
size_t HypergeometricProbabilityLookup::WorkspaceBudget::inUse() const { boost::mutex::scoped_lock lock(_mutex); return _inUse; }
size_t HypergeometricProbabilityLookup::WorkspaceBudget::peak() const { boost::mutex::scoped_lock lock(_mutex); return _peak; }
size_t HypergeometricProbabilityLookup::WorkspaceBudget::waits() const { boost::mutex::scoped_lock lock(_mutex); return _waits; }
unsigned long long HypergeometricProbabilityLookup::WorkspaceBudget::waitedNanoseconds() const { boost::mutex::scoped_lock lock(_mutex); return _waited; }

bool HypergeometricProbabilityLookup::acceptHybridAnswer(
    Parameters::ScanRateType scanrate, const HybridDistribution& distribution, count_t x, double& probability
) {
    TailOutcome outcome = TailOutcome::NO_DISTRIBUTION;
    probability = getProbabilityFromTailProbabilities(scanrate, distribution.tails, x, outcome);
    if (distribution.epsilon <= 0.0 || distribution.removedMass <= 0.0) return true; // nothing was removed
    // A trimmed build only ever loses mass, so its tail is at most removedMass below the true tail. That is
    // within the accuracy when the tail is at least removedMass / accuracy. Outside the trimmed support, or
    // underflowed, the true tail may be anything up to removedMass, so a finer level must answer.
    if (outcome != TailOutcome::VALID) return false;
    return distribution.removedMass <= HYBRID_TRIM_RELATIVE_ACCURACY * -probability;
}

void HypergeometricProbabilityLookup::setHybridTrimLadder(const std::vector<double>& ladder) {
    bool valid = !ladder.empty() && ladder.size() <= HYBRID_MAX_TRIM_LEVELS && ladder.back() == 0.0;
    for (size_t i = 1; i < ladder.size() && valid; ++i) valid = ladder[i] < ladder[i - 1];
    for (double epsilon : ladder) valid = valid && epsilon >= 0.0 && epsilon < 1.0;
    if (!valid)
        throw prg_error("Hybrid trim ladder must be strictly decreasing cutoffs in [0, 1), at most %u, ending with 0.",
                        "setHybridTrimLadder()", static_cast<unsigned int>(HYBRID_MAX_TRIM_LEVELS));
    _hybrid_trim_ladder = ladder;
    for (size_t shard = 0; shard < _shard_count; ++shard) {
        boost::mutex::scoped_lock lock(_shards[shard].mutex);
        _shards[shard].hybridCache.clear();
    }
}

namespace {
    /** Sets v to n copies of value, reallocating to exactly n only when it must grow - so a vector's capacity is
        always the largest size it was given, which is what estimateHybridWorkspace counts. */
    template <typename T> void assignExact(std::vector<T>& v, size_t n, const T& value) {
        if (n > v.capacity()) std::vector<T>(n, value).swap(v);
        else v.assign(n, value);
    }
    template <typename It> void assignExactRange(std::vector<double>& v, It first, It last) {
        if (static_cast<size_t>(std::distance(first, last)) > v.capacity()) std::vector<double>(first, last).swap(v);
        else v.assign(first, last);
    }
    /** The recursion's state, each row w stored only over its band: x in [base[w], base[w] + width) is at
        values[offset[w] + x - base[w]]. Rows with no band take no space. */
    struct HybridBandedRows {
        std::vector<double> values;
        std::vector<size_t> offset, base;
        explicit HybridBandedRows(size_t rows) : offset(rows, 0), base(rows, 0) {}
        /** Lays the rows out over the bands [first[w], last[w]] (first > last: none), all zero. */
        void layout(const std::vector<size_t>& first, const std::vector<size_t>& last) {
            size_t total = 0;
            for (size_t w = 0; w < offset.size(); ++w) {
                offset[w] = total;
                base[w] = first[w];
                if (first[w] <= last[w]) total += last[w] - first[w] + 1;
            }
            assignExact(values, total, 0.0);
        }
        double* row(size_t w) { return values.data() + offset[w]; }
        size_t bytes() const { return values.capacity() * sizeof(double) + (offset.capacity() + base.capacity()) * sizeof(size_t); }
    };
    template <typename T> size_t capacityBytes(const std::vector<T>& v) { return v.capacity() * sizeof(T); }
}

/** Builds the distribution of X, the cut's cases in the window, for a mixed cut (0 < B < N_S).

    Weekday-split recursion. Let W_d be how many of the cut's B sparse cases fall on weekday d. Under the
    hybrid null the sparse cases fill the C^S_d sparse weekday slots uniformly at random, so W is
    multivariate hypergeometric: P(W = w) = prod_d C(C^S_d, w_d) / C(N_S, B). Given W, each weekday is an
    independent hypergeometric draw of T_d window cases from C_d, of which A_d + W_d belong to the cut:
        X_d | W_d ~ Hypergeometric(C_d, A_d + W_d, T_d),   X = sum_d X_d.
    The state after each weekday is (w = sparse cases of the cut placed so far, x = cut cases in the window
    so far), so the work grows with B rather than with the sparse slots in the window.

    W is drawn one weekday at a time: given r cases still to place among the R sparse slots of this and the
    remaining weekdays, W_d ~ Hypergeometric(R, C^S_d, r). Every state therefore holds a true probability,
    the states always sum to one, and only states with probability below the smallest double are lost.

    When N_S - B < B the cut's sparse cases are replaced by the other N_S - B sparse cases (W'_d = C^S_d - W_d,
    cut share A_d + C^S_d - W'_d), so the w dimension is min(B, N_S - B) + 1.

    Trimming (epsilon > 0). Almost all the work of a large cut goes into states far out in the tails, with
    probabilities like 1e-150. With a cutoff, three things below epsilon are dropped: the cells at either end
    of each weekday table row, the placement weights of W_d, and the cells at either end of each state row
    after each weekday. The mass dropped is added to removedMass where it is dropped:
      - a dropped state cell adds its own probability,
      - a skipped placement weight adds (state row mass) x weight,
      - a trimmed table row adds (state row mass) x weight x (the row's trimmed mass).
    Every term of the recursion is non-negative, so each computed tail is in [true tail - removedMass,
    true tail], up to rounding. With epsilon == 0 nothing is dropped and the build is exact.

    Storage. Every row - of the state and of each weekday table - is stored only over its band, the range of x
    that can hold probability, so a trimmed build allocates a few standard deviations per row rather than the
    whole range of X. Each weekday first works out the next state's bands (the same reachability test the
    accumulation uses), lays them out, then accumulates into them. Every addition is the one a full-width
    table would make, in the same order, so the result does not depend on the layout.

    Vector sizes must match estimateHybridWorkspace. workspaceBytes, if given, receives the most this build
    actually held at once. */
HypergeometricProbabilityLookup::HybridDistribution HypergeometricProbabilityLookup::buildHybridDistribution(
    Parameters::ScanRateType scanrate, const HybridMarginKey& key, double epsilon, size_t* workspaceBytes
) const {
    const HybridPopulationMargins& population = _hybrid_population;
    const CountByDay_t& windowByDay = key.windowByDay;
    const CountByDay_t& nonSparseByDay = key.nonSparseByDay;
    const count_t B = key.sparseCases, NS = population.sparseTotal;
    const bool complement = NS - B < B;
    const count_t K = complement ? NS - B : B; // sparse cases tracked by the recursion
    const bool trimming = epsilon > 0.0;
    HybridDistribution result;
    result.epsilon = epsilon;
    double removed = 0.0;
    size_t peakBytes = 0;

    const size_t rows = static_cast<size_t>(K) + 1;
    const size_t cols = hybridColumns(population, windowByDay, nonSparseByDay, B, K, complement);

    // State probabilities by row; [lo[w], hi[w]] is the range of x with nonzero mass (lo > hi: none).
    HybridBandedRows current(rows), next(rows);
    std::vector<size_t> lo(rows, 1), hi(rows, 0), nextLo(rows), nextHi(rows);
    lo[0] = 0; hi[0] = 0;
    current.layout(lo, hi);
    current.row(0)[0] = 1.0;

    // Per weekday: X_d | W_d = j, nonzero over [dayLo[j], dayHi[j]], stored in dayBand[j] from dayLo[j] on;
    // dayRemoved[j] is the mass the cutoff trimmed from that row. fullRow is where a row is computed in full.
    std::vector<std::vector<double>> dayBand;
    std::vector<double> fullRow, dayRemoved, logSparse, logRest, logPool;
    std::vector<size_t> dayLo, dayHi;
    auto heldBytes = [&]() {
        size_t bytes = current.bytes() + next.bytes() + capacityBytes(fullRow) + capacityBytes(dayRemoved) + capacityBytes(logSparse) +
                       capacityBytes(logRest) + capacityBytes(logPool) + capacityBytes(dayLo) + capacityBytes(dayHi) +
                       capacityBytes(lo) + capacityBytes(hi) + capacityBytes(nextLo) + capacityBytes(nextHi);
        for (const std::vector<double>& band : dayBand) bytes += capacityBytes(band);
        return bytes;
    };
    count_t pool = NS; // sparse slots on this and all later weekdays
    for (size_t d = 0; d < windowByDay.size(); ++d) {
        const count_t C = population.totalByDay[d], A = nonSparseByDay[d], S = population.sparseByDay[d], T = windowByDay[d];
        const HybridDayBounds bounds = hybridDayBounds(C, S, A, T, K, complement);
        const size_t dayRows = bounds.wMax + 1;

        if (dayBand.size() < dayRows) dayBand.resize(dayRows);
        assignExact(dayRemoved, dayRows, 0.0);
        assignExact(dayLo, dayRows, static_cast<size_t>(1)); assignExact(dayHi, dayRows, static_cast<size_t>(0));
        const double logDenominator = logChoose(C, T);
        for (size_t j = 0; j <= bounds.wMax; ++j) {
            const count_t cut = complement ? A + S - static_cast<count_t>(j) : A + static_cast<count_t>(j);
            const count_t xLow = std::max(static_cast<count_t>(0), cut + T - C), xHigh = std::min(cut, T);
            if (xLow > xHigh) { dayBand[j].clear(); continue; }
            const size_t first = static_cast<size_t>(xLow);
            assignExact(fullRow, static_cast<size_t>(xHigh - xLow) + 1, 0.0);
            double* row = fullRow.data(); // x is at row[x - first]
            for (count_t x = xLow; x <= xHigh; ++x) {
                const double p = std::exp(logChoose(cut, x) + logChoose(C - cut, T - x) - logDenominator);
                if (p == 0.0) continue;
                const size_t xi = static_cast<size_t>(x);
                row[xi - first] = p;
                if (dayLo[j] > dayHi[j]) dayLo[j] = xi;
                dayHi[j] = xi;
            }
            // Each row is a whole hypergeometric PMF; dividing by its computed sum removes the rounding of the
            // log-combinations (about 1e-10 relative once C_d reaches tens of thousands).
            double rowSum = 0.0;
            for (size_t xi = dayLo[j]; xi <= dayHi[j] && dayLo[j] <= dayHi[j]; ++xi) rowSum += row[xi - first];
            if (rowSum > 0.0) for (size_t xi = dayLo[j]; xi <= dayHi[j]; ++xi) row[xi - first] /= rowSum;
            if (trimming) {
                while (dayLo[j] <= dayHi[j] && row[dayLo[j] - first] < epsilon) { dayRemoved[j] += row[dayLo[j] - first]; row[dayLo[j]++ - first] = 0.0; }
                while (dayLo[j] <= dayHi[j] && row[dayHi[j] - first] < epsilon) {
                    dayRemoved[j] += row[dayHi[j] - first]; row[dayHi[j] - first] = 0.0;
                    if (dayHi[j] == 0) { dayLo[j] = 1; break; }
                    --dayHi[j];
                }
            }
            if (dayLo[j] <= dayHi[j]) assignExactRange(dayBand[j], fullRow.begin() + (dayLo[j] - first), fullRow.begin() + (dayHi[j] - first) + 1);
            else dayBand[j].clear();
        }

        // W_d | r still to place ~ Hypergeometric(pool, S, r).
        const count_t rest = pool - S;
        assignExact(logSparse, dayRows, 0.0); assignExact(logRest, rows, 0.0); assignExact(logPool, rows, 0.0);
        for (size_t j = 0; j <= bounds.wMax; ++j) logSparse[j] = logChoose(S, static_cast<count_t>(j));
        for (size_t i = 0; i < rows; ++i) {
            logRest[i] = logChoose(rest, static_cast<count_t>(i));
            logPool[i] = logChoose(pool, static_cast<count_t>(i));
        }

        // Pass 1: the band of each next row - every (w, j) the accumulation below adds from, whatever it adds.
        std::fill(nextLo.begin(), nextLo.end(), cols); std::fill(nextHi.begin(), nextHi.end(), 0);
        for (size_t w = 0; w < rows; ++w) {
            if (lo[w] > hi[w]) continue;
            const size_t r = rows - 1 - w; // still to place
            const size_t jLow = r > static_cast<size_t>(rest) ? r - static_cast<size_t>(rest) : 0, jHigh = std::min(bounds.wMax, r);
            double weightSum = 0.0;
            for (size_t j = jLow; j <= jHigh; ++j) weightSum += std::exp(logSparse[j] + logRest[r - j] - logPool[r]);
            if (!(weightSum > 0.0)) continue;
            for (size_t j = jLow; j <= jHigh; ++j) {
                const double weight = std::exp(logSparse[j] + logRest[r - j] - logPool[r]) / weightSum;
                if (weight == 0.0 || (trimming && weight < epsilon) || dayLo[j] > dayHi[j]) continue;
                const size_t target = w + j;
                nextLo[target] = std::min(nextLo[target], lo[w] + dayLo[j]);
                nextHi[target] = std::min(cols - 1, std::max(nextHi[target], hi[w] + dayHi[j]));
            }
        }
        next.layout(nextLo, nextHi);

        // Pass 2: accumulate, exactly as into a full-width table.
        for (size_t w = 0; w < rows; ++w) {
            if (lo[w] > hi[w]) continue;
            const double* currentRow = current.row(w);
            const size_t currentBase = current.base[w];
            double rowMass = 0.0; // needed only to account for what the cutoff drops
            if (trimming) for (size_t x = lo[w]; x <= hi[w]; ++x) rowMass += currentRow[x - currentBase];
            const size_t r = rows - 1 - w; // still to place
            const size_t jLow = r > static_cast<size_t>(rest) ? r - static_cast<size_t>(rest) : 0, jHigh = std::min(bounds.wMax, r);
            // The weights of W_d given r form a whole hypergeometric PMF over j; normalised for the same reason as the rows.
            double weightSum = 0.0;
            for (size_t j = jLow; j <= jHigh; ++j) weightSum += std::exp(logSparse[j] + logRest[r - j] - logPool[r]);
            if (!(weightSum > 0.0)) continue;
            for (size_t j = jLow; j <= jHigh; ++j) {
                const double weight = std::exp(logSparse[j] + logRest[r - j] - logPool[r]) / weightSum;
                if (weight == 0.0) continue;
                if (trimming) {
                    if (weight < epsilon) { removed += rowMass * weight; continue; }
                    removed += rowMass * weight * dayRemoved[j];
                }
                if (dayLo[j] > dayHi[j]) continue;
                const size_t target = w + j;
                const double* dayRow = dayBand[j].data(); // x_d is at dayRow[x_d - dayLo[j]]
                double* nextRow = next.row(target);
                const size_t nextBase = next.base[target];
                for (size_t x = lo[w]; x <= hi[w]; ++x) {
                    const double c = currentRow[x - currentBase] * weight;
                    if (c == 0.0) continue;
                    // x + x_d <= sum A + B for every reachable state; the clamp only guards the buffer.
                    const size_t xdHigh = std::min(dayHi[j], cols - 1 - x);
                    if (xdHigh < dayLo[j]) continue;
                    double* out = nextRow + (x + dayLo[j] - nextBase);
                    const size_t count = xdHigh - dayLo[j] + 1;
                    for (size_t k = 0; k < count; ++k) out[k] += c * dayRow[k];
                }
            }
        }
        peakBytes = std::max(peakBytes, heldBytes());
        std::swap(current, next);
        for (size_t w = 0; w < rows; ++w) {
            lo[w] = nextLo[w]; hi[w] = nextHi[w];
            if (lo[w] > hi[w]) { lo[w] = 1; hi[w] = 0; continue; }
            if (!trimming) continue;
            double* row = current.row(w);
            const size_t rowBase = current.base[w]; // x is at row[x - rowBase]
            while (lo[w] <= hi[w] && row[lo[w] - rowBase] < epsilon) { removed += row[lo[w] - rowBase]; row[lo[w]++ - rowBase] = 0.0; }
            while (lo[w] <= hi[w] && row[hi[w] - rowBase] < epsilon) {
                removed += row[hi[w] - rowBase]; row[hi[w] - rowBase] = 0.0;
                if (hi[w] == 0) { lo[w] = 1; break; }
                --hi[w];
            }
            if (lo[w] > hi[w]) { lo[w] = 1; hi[w] = 0; }
        }
        pool = rest;
    }
    if (workspaceBytes) *workspaceBytes = peakBytes; // updated below once the PMF and its tails exist

    // Every tracked sparse case has now been placed: the distribution of X is row K.
    const size_t last = rows - 1;
    const double* lastRow = current.row(last);
    const size_t lastBase = current.base[last];
    size_t first = cols, end = 0;
    for (size_t x = lo[last]; x <= hi[last] && lo[last] <= hi[last]; ++x) {
        if (lastRow[x - lastBase] > 0.0) { first = std::min(first, x); end = x; }
    }
    if (first == cols) return result;
    OffsetPmf distribution;
    distribution.offset = static_cast<count_t>(first);
    distribution.probabilities.assign(lastRow + (first - lastBase), lastRow + (end - lastBase) + 1);

    //std::cout << "hybrid expected count of the cut in the window" << std::endl;

    // E[X] = sum_d A_d T_d / C_d + (B / N_S) sum_d C^S_d T_d / C_d - the hybrid expected count of the cut in the window.
    // It is computed from the margins, not from the trimmed PMF, so every level of the ladder picks the same tail.
    double expectedU = 0.0, expectedV = 0.0;
    for (size_t d = 0; d < windowByDay.size(); ++d) {
        const count_t C = population.totalByDay[d];
        if (!C) continue;
        expectedU += static_cast<double>(nonSparseByDay[d]) * static_cast<double>(windowByDay[d]) / static_cast<double>(C);
        expectedV += static_cast<double>(population.sparseByDay[d]) * static_cast<double>(windowByDay[d]) / static_cast<double>(C);
    }
    const double expected = expectedU + static_cast<double>(B) / static_cast<double>(NS) * expectedV;

    //std::cout << "return buildTailProbabilities" << std::endl;
    result.removedMass = removed;
    result.tails = buildTailProbabilities(scanrate, distribution, expected);
    if (workspaceBytes)
        *workspaceBytes = std::max(peakBytes, heldBytes() + capacityBytes(distribution.probabilities) +
                                              capacityBytes(result.tails.lowerTailProbabilities) + capacityBytes(result.tails.upperTailProbabilities));
    return result;
}

HypergeometricProbabilityLookup::HybridStatistics HypergeometricProbabilityLookup::getHybridStatistics() const {
    HybridStatistics statistics;
    statistics.workspaceLimitBytes = getHybridWorkspaceLimitPerBuild();
    statistics.workspacePeakBytes = _hybrid_workspace.peak();
    statistics.workspaceWaits = _hybrid_workspace.waits();
    statistics.workspaceWaitNanoseconds = _hybrid_workspace.waitedNanoseconds();
    statistics.trimLadder = _hybrid_trim_ladder;
    for (size_t index = 0; index < _shard_count; ++index) {
        const CacheShard& shard = _shards[index];
        boost::mutex::scoped_lock lock(shard.mutex);
        const HybridCounters& counters = shard.hybridCounters;
        statistics.requests += counters.requests;
        statistics.cacheHits += counters.cacheHits;
        statistics.cacheMisses += counters.cacheMisses;
        statistics.prebuilt += counters.prebuilt;
        statistics.invalidRequests += counters.invalidRequests;
        statistics.entries += shard.hybridCache.size();
        statistics.cacheBytes += sizeof(shard.hybridCache) + shard.hybridCache.bucket_count() * sizeof(void*);
        for (const HybridCache_t::value_type& cached : shard.hybridCache) {
            statistics.cacheBytes += sizeof(HybridCache_t::value_type) + 2U * sizeof(void*) +
                                     cached.second.levels.capacity() * sizeof(HybridDistribution);
            for (const HybridDistribution& built : cached.second.levels) {
                const size_t terms = built.tails.lowerTailProbabilities.capacity() + built.tails.upperTailProbabilities.capacity();
                statistics.cachedTailTerms += terms;
                statistics.cacheBytes += terms * sizeof(double);
            }
        }
        statistics.maxJointCells = std::max(statistics.maxJointCells, counters.maxJointCells);
        statistics.maxWorkspaceBytes = std::max(statistics.maxWorkspaceBytes, counters.maxWorkspaceBytes);
        statistics.workspaceRejections += counters.workspaceRejections;
        statistics.buildNanoseconds += counters.buildNanoseconds;
        statistics.maxBuildNanoseconds = std::max(statistics.maxBuildNanoseconds, counters.maxBuildNanoseconds);
        statistics.massConservationChecks += counters.massConservationChecks;
        statistics.maxMassDeviation = std::max(statistics.maxMassDeviation, counters.maxMassDeviation);
        for (size_t level = 0; level < counters.levelBuilds.size(); ++level) {
            statistics.levelBuilds[level] += counters.levelBuilds[level];
            statistics.levelNanoseconds[level] += counters.levelNanoseconds[level];
        }
        statistics.finerLevelAnswers += counters.finerLevelAnswers;
        statistics.maxRemovedMass = std::max(statistics.maxRemovedMass, counters.maxRemovedMass);
        statistics.maxActualWorkspaceBytes = std::max(statistics.maxActualWorkspaceBytes, counters.maxActualWorkspaceBytes);
        statistics.workspaceOverEstimate += counters.workspaceOverEstimate;
        statistics.maxWorkspaceRatio = std::max(statistics.maxWorkspaceRatio, counters.maxWorkspaceRatio);
    }
    return statistics;
}

/** Adds negative probabilities for a given index T, reducing the storage by removing PROBABILITY_UNSET values. */
void HypergeometricProbabilityLookup::SpatialCases::addNegativeProbabilitiesFor(size_t idx_T, const std::vector<double>& np) {
    // We're expecting idx_T to be added in order, so we can just check the size.
    if (_probabilities_of_x_at_T.size() != idx_T)
        throw prg_error("SpatialCases::addFor: idx_T out of order.", "HypergeometricProbabilityLookup::SpatialCases");
    // Figure out what will be the zero-based index for x.
    size_t zero_base = std::distance(np.begin(), std::find_if_not(np.begin(), np.end(), [](double d) {return d == PROBABILITY_UNSET; }));
    // Figure out how big the array will be after removing PROBABILITY_UNSET values.
    auto setnp_front = np.begin();
    for (; setnp_front != np.end(); ) {
        if (*setnp_front != PROBABILITY_UNSET) break;
        ++setnp_front;
    }
    auto in_front = std::distance(np.begin(), setnp_front);
    auto setnp_back = np.rbegin();
    for (; setnp_back != np.rend(); ) {
        if (*setnp_back != PROBABILITY_UNSET) break;
        ++setnp_back;
    }
    auto in_back = std::distance(setnp_back.base(), np.rbegin().base());
    // Emplace the data to the back of vector - which is at index idx_T.
    _probabilities_of_x_at_T.emplace_back(zero_base, MinimalGrowthArray<double>(np.size() - in_front - in_back, PROBABILITY_UNSET));
    auto& data = _probabilities_of_x_at_T.back().second;
    int i = 0;
    for (std::vector<double>::const_iterator it = setnp_front; it != (setnp_front + data.size()); ++it, ++i)
        data[i] = *it;
}

/** Prints HG lookup table to file. */
void HypergeometricProbabilityLookup::printHG(const std::set<count_t>& caseWindows) const {
    std::ofstream outfile("HG_lookup.txt");
    for (auto T : caseWindows) {
        if (!T) continue;
        outfile << std::endl;
        for (unsigned int S = 2; S < _spatial_cases.size(); ++S) {
            for (unsigned int x = 0; x < _spatial_cases.size(); ++x) {
                double probability = getProbabilityFor_Checked(T, S, x);
                outfile << std::fixed << std::setprecision(std::numeric_limits<double>::max_digits10);
                if (probability == PROBABILITY_UNSET) {
                    outfile << "T = " << T << ", S = " << S << ", x = " << x << ", HG = " << PROBABILITY_UNSET << " (unset)" << std::endl;
                } else {
                    outfile << "T = " << T << ", S = " << S << ", x = " << x << ", HG = " << probability << " : ";
                    outfile << std::scientific << probability << std::endl;
                }
            }
            outfile << std::endl;
        }
        outfile << std::endl << std::endl;
    }
}

std::string reportHypergeometricProbabilityCache(const HypergeometricProbabilityLookup::ProbabilityCacheStatistics& statistics) {
    const size_t cacheLookups = statistics.cacheHits + statistics.cacheMisses;
    const char* cacheDescription = "Hypergeometric probability cache";
    if (statistics.cacheType == HypergeometricProbabilityLookup::ProbabilityCacheStatistics::STRATIFIED_DAY_OF_WEEK)
        cacheDescription = "DOW hypergeometric tail cache";
    else if (statistics.cacheType == HypergeometricProbabilityLookup::ProbabilityCacheStatistics::SCALAR_ON_DEMAND)
        cacheDescription = "Hypergeometric probability cache";

    const bool isStratified =
        statistics.cacheType == HypergeometricProbabilityLookup::ProbabilityCacheStatistics::STRATIFIED_DAY_OF_WEEK;

    std::stringstream buffer;
    buffer << "C=" << statistics.C << ", T=" << statistics.T << std::endl;
    buffer << cacheDescription << ": "
        << statistics.entries << " entries, "
        << (static_cast<double>(statistics.estimatedMemoryBytes) / 1000000.0) << " MB, "
        << statistics.requests << " requests, "
        << statistics.cacheHits << " hits, "
        << statistics.cacheMisses << " misses, "
        << statistics.invalidRequests << " invalid, "
        << (cacheLookups ? static_cast<double>(statistics.cacheHits) / static_cast<double>(cacheLookups) : 0.0) << " hit rate, "
        << statistics.tailEvaluations << " tail evaluations";
    // Tail term counts belong to the scalar path, which sums one tail at a time. The
    // stratified path convolves instead and never sets them, so printing them there is just
    // two zeros that read as real measurements.
    if (!isStratified)
        buffer << ", "
        << (statistics.tailEvaluations ? static_cast<double>(statistics.totalTailTerms) / static_cast<double>(statistics.tailEvaluations) : 0.0) << " avg tail terms, "
        << statistics.maxTailTerms << " max tail terms";
    buffer << std::endl;

    // One mutex guards every cache tier, so it serializes all probability lookups. Mean hold
    // time sets the ceiling on lookups per second that adding threads cannot pass; the
    // contended share and total wait say how close the scan is running to it. Total wait is
    // summed across threads, so it is thread-time lost and may exceed the wall clock.
    if (statistics.lockAcquisitions) {
        buffer << "Probability cache lock: "
            << statistics.shards << " shards, "
            // An even spread puts the busiest shard near acquisitions/shards. Well above that
            // means the key hashes are clustering and the sharding is underdelivering.
            << (statistics.shards ? static_cast<double>(statistics.maxShardAcquisitions) /
                (static_cast<double>(statistics.lockAcquisitions) / static_cast<double>(statistics.shards)) : 0.0)
            << "x busiest shard vs even, "
            << statistics.lockAcquisitions << " acquisitions, "
            << statistics.lockContentions << " contended, "
            << (static_cast<double>(statistics.lockContentions) / static_cast<double>(statistics.lockAcquisitions)) << " contended rate, "
            << (static_cast<double>(statistics.lockWaitNanoseconds) / 1000000000.0) << " s total wait across threads, "
            << (statistics.lockContentions ? static_cast<double>(statistics.lockWaitNanoseconds) / static_cast<double>(statistics.lockContentions) : 0.0) << " ns mean wait when contended, "
            << statistics.maxLockWaitNanoseconds << " ns max wait, "
            << (statistics.lockHoldSamples ? static_cast<double>(statistics.lockHoldNanoseconds) / static_cast<double>(statistics.lockHoldSamples) : 0.0) << " ns mean hold over "
            << statistics.lockHoldSamples << " samples, "
            << statistics.maxLockHoldNanoseconds << " ns max sampled hold"
            << std::endl;
    }

    if (isStratified) {
        const double toMB = 1.0 / 1000000.0;
        buffer << "DOW cache memory: "
            << (static_cast<double>(statistics.tailCacheBytes) * toMB) << " MB final tails, "
            << (static_cast<double>(statistics.marginSetCacheBytes) * toMB) << " MB margin sets, "
            << (static_cast<double>(statistics.dayPmfCacheBytes) * toMB) << " MB day PMFs"
            << std::endl;

        // Out of support and no distribution are the two conditions behind the invalid count
        // above; out of support is expected and harmless. Clamped tails are not invalid -
        // they returned the smallest representable probability because the true tail could
        // not be held in a double - but they all tie at that floor and so cannot be ranked
        // against each other.
        buffer << "DOW tail outcomes: "
            << statistics.underflowRequests << " clamped to smallest representable, "
            << statistics.outOfSupportRequests << " out of support, "
            << statistics.noDistributionRequests << " no distribution"
            << std::endl;

        const size_t dayPmfCacheLookups = statistics.dayPmfCacheHits + statistics.dayPmfCacheMisses;
        buffer << "DOW PMF diagnostics: "
            << statistics.dayPmfRequests << " day PMF requests, "
            << statistics.dayPmfCacheEntries << " day PMF cache entries, "
            << statistics.dayPmfCacheHits << " day PMF cache hits, "
            << statistics.dayPmfCacheMisses << " day PMF cache misses, "
            << (dayPmfCacheLookups ? static_cast<double>(statistics.dayPmfCacheHits) / static_cast<double>(dayPmfCacheLookups) : 0.0) << " day PMF hit rate, "
            << statistics.uniqueDayPmfMargins << " unique day margins, "
            << statistics.dayPmfReuseOpportunities << " reusable day margins, "
            << statistics.uniqueStratifiedMarginSets << " unique DOW margin sets, "
            << statistics.stratifiedMarginSetReuseOpportunities << " reusable DOW margin sets, "
            << (statistics.dayPmfRequests ? static_cast<double>(statistics.totalDayPmfTerms) / static_cast<double>(statistics.dayPmfRequests) : 0.0) << " avg day PMF terms, "
            << statistics.maxDayPmfTerms << " max day PMF terms, "
            << statistics.convolutionCount << " convolutions, "
            << (statistics.convolutionCount ? static_cast<double>(statistics.totalConvolutionInputTerms) / static_cast<double>(statistics.convolutionCount) : 0.0) << " avg convolution input terms, "
            << (statistics.convolutionCount ? static_cast<double>(statistics.totalCombinedPmfSize) / static_cast<double>(statistics.convolutionCount) : 0.0) << " avg combined PMF size, "
            << statistics.maxCombinedPmfSize << " max combined PMF size"
            << std::endl;

        // The two averages above are weighted by request and by convolution stage, so they
        // describe what is being evaluated. These are weighted per cache entry and describe
        // what is being stored, which is what the memory figures follow from. They run well
        // above their request-weighted counterparts because common margins are small and
        // rare margins are large.
        buffer << "DOW cached sizes: "
            << (statistics.dayPmfCacheEntries ? static_cast<double>(statistics.cachedDayPmfTerms) / static_cast<double>(statistics.dayPmfCacheEntries) : 0.0) << " avg terms per cached day PMF, "
            << (statistics.uniqueStratifiedMarginSets ? static_cast<double>(statistics.cachedMarginSetTailTerms) / static_cast<double>(statistics.uniqueStratifiedMarginSets) : 0.0) << " avg terms per cached margin set"
            << std::endl;

        // A convolved PMF must sum to one. Read the worst deviation directly rather than
        // against a fixed threshold: the floating-point noise floor rises with C, so what
        // counts as acceptable is a judgment. Genuine mass loss would be orders of magnitude
        // larger than the precision noise.
        buffer << "DOW mass conservation: "
            << statistics.massConservationChecks << " margin sets checked, "
            << std::scientific << statistics.maxMassDeviation << " worst deviation, "
            // Enough digits to actually resolve a mass a few parts per billion short of one;
            // the default 6 renders every near-miss as an indistinguishable 1.000000e+00.
            << std::setprecision(12) << statistics.minCombinedPmfMass << " smallest total mass"
            << std::defaultfloat << std::setprecision(6);
        if (!statistics.worstMassDeviationMargins.empty())
            buffer << ", worst at " << statistics.worstMassDeviationMargins;
        buffer << std::endl;
    }

    std::cout << buffer.str();
    return buffer.str();
}

/** Reports the hypergeometric probability caches. With the day of week adjustment, both the stratified (DOW) caches
    and the scalar cache are reported; otherwise only the cache that was used. */
std::string reportHypergeometricProbabilityCaches(const HypergeometricProbabilityLookup& lookup, bool dayOfWeek) {
    if (!dayOfWeek)
        return reportHypergeometricProbabilityCache(lookup.getProbabilityCacheStatistics());
    std::string report = reportHypergeometricProbabilityCache(lookup.getStratifiedCacheStatistics());
    report += reportHypergeometricProbabilityCache(lookup.getScalarCacheStatistics());
    if (lookup.getHybridPopulation().anySparse())
        report += reportHybridDayOfWeekStatistics(lookup.getHybridStatistics());
    return report;
}

std::string reportHybridDayOfWeekStatistics(const HypergeometricProbabilityLookup::HybridStatistics& statistics) {
    const double megabyte = 1024.0 * 1024.0;
    std::stringstream buffer;
    buffer << "Hybrid day-of-week probabilities (mixed sparse/non-sparse clusters):" << std::endl
           << "  requests=" << statistics.requests << ", cache hits=" << statistics.cacheHits
           << ", prebuilt=" << statistics.prebuilt << ", built on request=" << statistics.cacheMisses
           << ", invalid=" << statistics.invalidRequests << std::endl
           << "  cached distributions=" << statistics.entries << ", cached tail terms=" << statistics.cachedTailTerms
           << ", cache MB=" << std::fixed << std::setprecision(2) << static_cast<double>(statistics.cacheBytes) / megabyte << std::endl
           << "  workspace estimates: largest state buffer cells=" << statistics.maxJointCells
           << ", largest build MB=" << static_cast<double>(statistics.maxWorkspaceBytes) / megabyte
           << ", most reserved at once MB=" << static_cast<double>(statistics.workspacePeakBytes) / megabyte
           << ", budget MB=" << static_cast<double>(statistics.workspaceLimitBytes) / megabyte
           << ", rejected builds=" << statistics.workspaceRejections << std::endl
           << "  workspace actually used: largest build MB=" << static_cast<double>(statistics.maxActualWorkspaceBytes) / megabyte
           << ", largest actual/estimate=" << statistics.maxWorkspaceRatio
           << ", builds over their estimate=" << statistics.workspaceOverEstimate << std::endl
           << "  builds that waited for workspace=" << statistics.workspaceWaits
           << ", seconds waited (summed over threads)=" << static_cast<double>(statistics.workspaceWaitNanoseconds) / 1e9 << std::endl
           << "  build seconds total=" << static_cast<double>(statistics.buildNanoseconds) / 1e9
           << ", max=" << static_cast<double>(statistics.maxBuildNanoseconds) / 1e9 << std::endl
           << "  mass checks=" << statistics.massConservationChecks << ", max mass deviation=" << std::scientific << statistics.maxMassDeviation << std::endl;
    buffer << "  trimmed builds (cutoff: builds, seconds):";
    for (size_t level = 0; level < statistics.trimLadder.size() && level < statistics.levelBuilds.size(); ++level)
        buffer << (level ? "; " : " ") << std::scientific << std::setprecision(0) << statistics.trimLadder[level] << ": "
               << statistics.levelBuilds[level] << ", " << std::fixed << std::setprecision(2) << static_cast<double>(statistics.levelNanoseconds[level]) / 1e9;
    buffer << std::endl << "  answers needing a finer build=" << statistics.finerLevelAnswers
           << ", largest removed mass=" << std::scientific << std::setprecision(2) << statistics.maxRemovedMass << std::endl;
    std::cout << buffer.str();
    return buffer.str();
}
