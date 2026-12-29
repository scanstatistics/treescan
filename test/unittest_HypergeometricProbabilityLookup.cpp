// Boost unit test header
#include <boost/test/unit_test.hpp>

#include <iostream>

#include "HypergeometricProbabilityLookup.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <boost/thread/thread.hpp>
#include <cmath>
#include <map>
#include <numeric>
#include <set>
#include <vector>

BOOST_AUTO_TEST_SUITE( test_hypergeometric_probability_lookup )

namespace {
    const double TOLERANCE = 0.000001;

    void check_probability(double actual, double expected) {
        BOOST_CHECK_CLOSE(actual, expected, TOLERANCE);
    }
    // Small direct combination helpers for hand-checking the expected values in
    // the C=10000 test. They avoid pulling the production probability code into
    // the expected-value side of the test.
    double choose4(double n) {
        return n * (n - 1.0) * (n - 2.0) * (n - 3.0) / 24.0;
    }

    double choose3(double n) {
        return n * (n - 1.0) * (n - 2.0) / 6.0;
    }
}

BOOST_AUTO_TEST_CASE( high_rate_lookup_returns_negative_upper_tail_probabilities ) {
    HypergeometricProbabilityLookup lookup;
    std::set<count_t> caseWindows;
    caseWindows.insert(4);

    lookup.calculateHG(Parameters::HIGHRATE, caseWindows, 10, true);

    // This exercises the dense lookup path, where all probabilities are
    // precomputed for a small total case count C.
    // hypergeometric formula: P(X=x) = choose(S, x) * choose(C - S, T - x) / choose(C, T)
    // With C=10 total cases, S=5 spatial cases, and T=4 window cases:    
    //   P(X=x) = choose(5, x) * choose(5, 4 - x) / choose(10, 4)
    // The denominator is choose(10, 4) = 210. For x=0..4 the numerators are:
    //   5, 50, 100, 50, 5
    // Reducing by 5 gives probabilities:
    //   1/42, 10/42, 20/42, 10/42, 1/42
    // High-rate lookups store negative upper tails: -P(X >= x).
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 2), -31.0 / 42.0);
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 3), -11.0 / 42.0);
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 4), -1.0 / 42.0);
}

BOOST_AUTO_TEST_CASE( low_rate_lookup_returns_negative_lower_tail_probabilities ) {
    HypergeometricProbabilityLookup lookup;
    std::set<count_t> caseWindows;
    caseWindows.insert(4);

    lookup.calculateHG(Parameters::LOWRATE, caseWindows, 10, true);

    // This uses the same dense distribution as the high-rate test, but verifies
    // that the low-rate scan reads the opposite tail of the distribution.
    // Low-rate lookups use the same distribution and store negative lower
    // tails: -P(X <= x), so x=1 is -(1/42 + 10/42) = -11/42.
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 0), -1.0 / 42.0);
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 1), -11.0 / 42.0);
}

BOOST_AUTO_TEST_CASE( high_or_low_rate_lookup_keeps_both_tails_in_one_range ) {
    HypergeometricProbabilityLookup lookup;
    std::set<count_t> caseWindows;
    caseWindows.insert(4);

    lookup.calculateHG(Parameters::HIGHORLOWRATE, caseWindows, 10, true);

    // HIGHORLOWRATE is the case where both tails can be queried for the same S
    // and T. This protects the trimmed storage range from dropping either side.
    // Combined-rate lookup keeps both negative tails in the same trimmed range.
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 0), -1.0 / 42.0);
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 1), -11.0 / 42.0);
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 2), -31.0 / 42.0);
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 3), -11.0 / 42.0);
    check_probability(lookup.getProbabilityFor_Checked(4, 5, 4), -1.0 / 42.0);
}


BOOST_AUTO_TEST_CASE( large_case_count_uses_on_demand_probability_cache ) {
    HypergeometricProbabilityLookup lookup;
    std::set<count_t> caseWindows;
    caseWindows.insert(4);

    lookup.calculateHG(Parameters::HIGHRATE, caseWindows, 10000, false);

    // C=10000 is above the dense table threshold, so the lookup should switch
    // to the memoized on-demand path instead of allocating a full S/T/x table.
    BOOST_CHECK(!lookup.isUsingLookupTable());

    // With T=4 and S=5000, the upper tail for x=2 is P(2)+P(3)+P(4).
    // These direct formulas independently compute the expected tail values.
    double denominator = choose4(10000.0);
    double p2 = (5000.0 * 4999.0 / 2.0) * (5000.0 * 4999.0 / 2.0) / denominator;
    double p3 = choose3(5000.0) * 5000.0 / denominator;
    double p4 = choose4(5000.0) / denominator;

    check_probability(lookup.getProbabilityFor_Checked(4, 5000, 2), -(p2 + p3 + p4));
    check_probability(lookup.getProbabilityFor_Checked(4, 5000, 4), -p4);
}

BOOST_AUTO_TEST_CASE( on_demand_probability_handles_extreme_upper_tail_without_zero_underflow ) {
    HypergeometricProbabilityLookup lookup;
    std::set<count_t> caseWindows;
    caseWindows.insert(4372);

    lookup.calculateHG(Parameters::HIGHRATE, caseWindows, 7000, false);

    // Regression case from a very concentrated cluster. The true upper-tail
    // probability is smaller than ordinary double arithmetic can represent, so
    // the on-demand log-space calculation should clamp to a tiny negative value
    // instead of returning zero or PROBABILITY_UNSET.
    double probability = lookup.getProbabilityFor_Checked(4372, 4200, 3800);
    BOOST_CHECK(!lookup.isUsingLookupTable());
    BOOST_CHECK(probability < 0.0);
    BOOST_CHECK(probability != HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    BOOST_CHECK(std::isfinite(-std::log(-probability)));
}

BOOST_AUTO_TEST_CASE( on_demand_probability_cache_statistics_report_entries_and_memory ) {
    HypergeometricProbabilityLookup lookup;
    std::set<count_t> caseWindows;
    caseWindows.insert(4);

    lookup.calculateHG(Parameters::HIGHRATE, caseWindows, 10000, false);

    // The on-demand cache starts empty after initialization. It should grow only
    // when a probability is actually requested.
    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.cacheType, HypergeometricProbabilityLookup::ProbabilityCacheStatistics::NONE);
    BOOST_CHECK_EQUAL(statistics.entries, 0U);
    BOOST_CHECK_EQUAL(statistics.requests, 0U);
    BOOST_CHECK_EQUAL(statistics.cacheHits, 0U);
    BOOST_CHECK_EQUAL(statistics.cacheMisses, 0U);
    BOOST_CHECK_EQUAL(statistics.invalidRequests, 0U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 0U);
    BOOST_CHECK_EQUAL(statistics.totalTailTerms, 0U);
    BOOST_CHECK_EQUAL(statistics.maxTailTerms, 0U);
    BOOST_CHECK(statistics.estimatedMemoryBytes >= sizeof(void*));

    lookup.getProbabilityFor_Checked(4, 5000, 2);
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.cacheType, HypergeometricProbabilityLookup::ProbabilityCacheStatistics::SCALAR_ON_DEMAND);
    BOOST_CHECK_EQUAL(statistics.entries, 1U);
    BOOST_CHECK_EQUAL(statistics.requests, 1U);
    BOOST_CHECK_EQUAL(statistics.cacheHits, 0U);
    BOOST_CHECK_EQUAL(statistics.cacheMisses, 1U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 1U);
    BOOST_CHECK_EQUAL(statistics.totalTailTerms, 3U);
    BOOST_CHECK_EQUAL(statistics.maxTailTerms, 3U);
    BOOST_CHECK(statistics.estimatedMemoryBytes > sizeof(double));

    // Repeating the same request should hit the memoized result, not add a
    // second entry or another tail evaluation for the same (scanrate, T, S, x) key.
    lookup.getProbabilityFor_Checked(4, 5000, 2);
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.cacheType, HypergeometricProbabilityLookup::ProbabilityCacheStatistics::SCALAR_ON_DEMAND);
    BOOST_CHECK_EQUAL(statistics.entries, 1U);
    BOOST_CHECK_EQUAL(statistics.requests, 2U);
    BOOST_CHECK_EQUAL(statistics.cacheHits, 1U);
    BOOST_CHECK_EQUAL(statistics.cacheMisses, 1U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 1U);
    BOOST_CHECK_EQUAL(statistics.totalTailTerms, 3U);

    lookup.getProbabilityFor_Checked(4, 5000, 4);
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.cacheType, HypergeometricProbabilityLookup::ProbabilityCacheStatistics::SCALAR_ON_DEMAND);
    BOOST_CHECK_EQUAL(statistics.entries, 2U);
    BOOST_CHECK_EQUAL(statistics.requests, 3U);
    BOOST_CHECK_EQUAL(statistics.cacheHits, 1U);
    BOOST_CHECK_EQUAL(statistics.cacheMisses, 2U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 2U);
    BOOST_CHECK_EQUAL(statistics.totalTailTerms, 4U);
    BOOST_CHECK_EQUAL(statistics.maxTailTerms, 3U);
}
BOOST_AUTO_TEST_CASE( stratified_probability_cache_statistics_report_entries_and_hits ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 5, 5, 5, 5, 5, 5, 5 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 4, 4, 4, 4, 4, 4, 4 };

    // This asks for the final day-of-week adjusted upper tail. The first request
    // must convolve the seven daily PMFs and store the finished tail probability.
    double firstProbability = lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 15
    );
    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK(firstProbability < 0.0);
    BOOST_CHECK_EQUAL(statistics.cacheType, HypergeometricProbabilityLookup::ProbabilityCacheStatistics::STRATIFIED_DAY_OF_WEEK);
    BOOST_CHECK_EQUAL(statistics.entries, 1U);
    BOOST_CHECK_EQUAL(statistics.requests, 1U);
    BOOST_CHECK_EQUAL(statistics.cacheHits, 0U);
    BOOST_CHECK_EQUAL(statistics.cacheMisses, 1U);
    BOOST_CHECK_EQUAL(statistics.invalidRequests, 0U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 1U);
    BOOST_CHECK_EQUAL(statistics.dayPmfRequests, 7U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheEntries, 1U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheHits, 6U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheMisses, 1U);
    BOOST_CHECK_EQUAL(statistics.uniqueDayPmfMargins, 1U);
    BOOST_CHECK_EQUAL(statistics.dayPmfReuseOpportunities, 6U);
    BOOST_CHECK_EQUAL(statistics.uniqueStratifiedMarginSets, 1U);
    BOOST_CHECK_EQUAL(statistics.stratifiedMarginSetReuseOpportunities, 0U);
    BOOST_CHECK_EQUAL(statistics.totalDayPmfTerms, 35U);
    BOOST_CHECK_EQUAL(statistics.maxDayPmfTerms, 5U);
    BOOST_CHECK_EQUAL(statistics.convolutionCount, 6U);
    BOOST_CHECK_EQUAL(statistics.totalConvolutionInputTerms, 450U);
    BOOST_CHECK_EQUAL(statistics.totalCombinedPmfSize, 114U);
    BOOST_CHECK_EQUAL(statistics.maxCombinedPmfSize, 29U);
    BOOST_CHECK(statistics.estimatedMemoryBytes > sizeof(double));

    // Repeating the exact same DOW margins and x should reuse the cached final
    // tail value instead of rebuilding and reconvolving the weekday PMFs.
    double secondProbability = lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 15
    );
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(firstProbability, secondProbability);
    BOOST_CHECK_EQUAL(statistics.cacheType, HypergeometricProbabilityLookup::ProbabilityCacheStatistics::STRATIFIED_DAY_OF_WEEK);
    BOOST_CHECK_EQUAL(statistics.entries, 1U);
    BOOST_CHECK_EQUAL(statistics.requests, 2U);
    BOOST_CHECK_EQUAL(statistics.cacheHits, 1U);
    BOOST_CHECK_EQUAL(statistics.cacheMisses, 1U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 1U);
    BOOST_CHECK_EQUAL(statistics.dayPmfRequests, 7U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheEntries, 1U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheHits, 6U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheMisses, 1U);
    BOOST_CHECK_EQUAL(statistics.uniqueDayPmfMargins, 1U);
    BOOST_CHECK_EQUAL(statistics.dayPmfReuseOpportunities, 6U);
    BOOST_CHECK_EQUAL(statistics.uniqueStratifiedMarginSets, 1U);
    BOOST_CHECK_EQUAL(statistics.stratifiedMarginSetReuseOpportunities, 0U);
    BOOST_CHECK_EQUAL(statistics.convolutionCount, 6U);

    // Changing only x misses the final tail cache, but it reuses the same seven
    // day-of-week margins. This is the diagnostic that tells us whether a future
    // combined PMF/CDF cache could answer several x values from one distribution.
    lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 16
    );
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.entries, 2U);
    BOOST_CHECK_EQUAL(statistics.requests, 3U);
    BOOST_CHECK_EQUAL(statistics.cacheHits, 1U);
    BOOST_CHECK_EQUAL(statistics.cacheMisses, 2U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 2U);
    BOOST_CHECK_EQUAL(statistics.dayPmfRequests, 7U);
    BOOST_CHECK_EQUAL(statistics.uniqueStratifiedMarginSets, 1U);
    BOOST_CHECK_EQUAL(statistics.stratifiedMarginSetReuseOpportunities, 1U);
    BOOST_CHECK_EQUAL(statistics.convolutionCount, 6U);
}
BOOST_AUTO_TEST_CASE( stratified_probability_reports_convolved_pmf_mass_conservation ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 5, 5, 5, 5, 5, 5, 5 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 4, 4, 4, 4, 4, 4, 4 };

    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.massConservationChecks, 0U);
    BOOST_CHECK_EQUAL(statistics.minCombinedPmfMass, 0.0);
    BOOST_CHECK(statistics.worstMassDeviationMargins.empty());

    // These margins are small enough that no bin of the convolved distribution underflows,
    // so the combined PMF must still sum to one within summation noise.
    lookup.getStratifiedProbabilityFor(Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 15);
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.massConservationChecks, 1U);
    BOOST_CHECK(statistics.maxMassDeviation <= HypergeometricProbabilityLookup::MASS_CONSERVATION_TOLERANCE);
    BOOST_CHECK_CLOSE(statistics.minCombinedPmfMass, 1.0, 1e-6);

    // Repeating the same margins with a different x answers from the margin set cache, so
    // no convolution runs and no additional check is recorded.
    lookup.getStratifiedProbabilityFor(Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 16);
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.massConservationChecks, 1U);

    // A new margin set convolves again and is checked in its turn.
    windowCasesByDay = { 3, 3, 3, 3, 3, 3, 3 };
    lookup.getStratifiedProbabilityFor(Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 12);
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.massConservationChecks, 2U);
    BOOST_CHECK(statistics.maxMassDeviation <= HypergeometricProbabilityLookup::MASS_CONSERVATION_TOLERANCE);
    BOOST_CHECK_CLOSE(statistics.minCombinedPmfMass, 1.0, 1e-6);
}
BOOST_AUTO_TEST_CASE( stratified_probability_classifies_out_of_support_requests ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 8, 8, 8, 8, 8, 8, 8 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 7, 7, 7, 7, 7, 7, 7 };

    // Support is 35..49, so x=50 cannot occur. The sentinel is the correct answer here and
    // must be attributed to the support check rather than to underflow.
    double probability = lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 50
    );
    BOOST_CHECK_EQUAL(probability, HypergeometricProbabilityLookup::PROBABILITY_UNSET);

    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.invalidRequests, 1U);
    BOOST_CHECK_EQUAL(statistics.outOfSupportRequests, 1U);
    BOOST_CHECK_EQUAL(statistics.underflowRequests, 0U);
    BOOST_CHECK_EQUAL(statistics.noDistributionRequests, 0U);
}
BOOST_AUTO_TEST_CASE( stratified_probability_clamps_underflowed_tail_instead_of_discarding_cluster ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 1000, 1000, 1000, 1000, 1000, 1000, 1000 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 200, 200, 200, 200, 200, 200, 200 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 200, 200, 200, 200, 200, 200, 200 };

    // Each day can contribute x_d=0..200, so x=1400 is the top of the support and is a
    // legitimate, maximally extreme cluster. Its true probability is about 1e-1521: each
    // day contributes about 1e-217, which is representable, but the convolution multiplies
    // them in ordinary space and the product collapses to exactly zero.
    double probability = lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 1400
    );
    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();

    // The cluster must survive at the representable floor rather than being dropped, which
    // is the same contract the scalar path gets from negativeProbabilityFromLogTail. It is
    // still counted as a clamped tail, because ranking it against other clamped clusters is
    // not possible without carrying a log scale through the convolution.
    BOOST_CHECK_EQUAL(probability, -std::numeric_limits<double>::denorm_min());
    BOOST_CHECK(probability != HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    BOOST_CHECK_EQUAL(statistics.underflowRequests, 1U);
    BOOST_CHECK_EQUAL(statistics.invalidRequests, 0U);
    BOOST_CHECK_EQUAL(statistics.outOfSupportRequests, 0U);
    BOOST_CHECK_EQUAL(statistics.noDistributionRequests, 0U);
    // A clamped result is a real answer, so it is cached and counted like any other.
    BOOST_CHECK_EQUAL(statistics.entries, 1U);
    BOOST_CHECK_EQUAL(statistics.tailEvaluations, 1U);

    // Mass conservation stays clean even though the far tail underflowed, which is exactly
    // why it cannot be used on its own to decide whether underflow is happening.
    BOOST_CHECK_EQUAL(statistics.massConservationChecks, 1U);
    BOOST_CHECK(statistics.maxMassDeviation <= HypergeometricProbabilityLookup::MASS_CONSERVATION_TOLERANCE);
}
BOOST_AUTO_TEST_CASE( stratified_cache_memory_estimate_includes_tail_array_payload ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 500, 500, 500, 500, 500, 500, 500 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 100, 100, 100, 100, 100, 100, 100 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 100, 100, 100, 100, 100, 100, 100 };

    lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 300
    );
    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();

    // The margin set cache holds one entry whose tail array spans the 0..700 support. Those
    // doubles live on the heap, so counting only sizeof(value_type) would miss them and
    // understate the cache that dominates this path.
    const size_t oneTailArrayBytes = 701U * sizeof(double);
    BOOST_CHECK_EQUAL(statistics.uniqueStratifiedMarginSets, 1U);
    BOOST_CHECK(statistics.marginSetCacheBytes > oneTailArrayBytes);
    // The tiers must account for the whole estimate between them.
    BOOST_CHECK_EQUAL(statistics.estimatedMemoryBytes,
        statistics.tailCacheBytes + statistics.marginSetCacheBytes + statistics.dayPmfCacheBytes);

    // Entry-weighted term counts describe what is stored: one high tail over the 0..700
    // support, and one cached day PMF over each day's 0..100 support. The request-weighted
    // averages alongside them count the same day PMF once per request instead of once per
    // entry, so only these two track the memory.
    BOOST_CHECK_EQUAL(statistics.cachedMarginSetTailTerms, 701U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheEntries, 1U);
    BOOST_CHECK_EQUAL(statistics.cachedDayPmfTerms, 101U);
}
BOOST_AUTO_TEST_CASE( stratified_margin_set_cache_entry_survives_being_moved_in ) {
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 5, 5, 5, 5, 5, 5, 5 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 4, 4, 4, 4, 4, 4, 4 };

    // The tail arrays are moved into the margin set cache instead of copied, so the entry
    // must still hold them afterwards. A moved-out entry would leave an empty array behind
    // and every later x for these margins would come back wrong or unset.
    HypergeometricProbabilityLookup cachingLookup;
    cachingLookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 20
    );
    double fromCache = cachingLookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 21
    );

    // A fresh lookup convolves from scratch for the same x and must agree exactly.
    HypergeometricProbabilityLookup freshLookup;
    double fromConvolution = freshLookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 21
    );

    BOOST_CHECK(fromCache < 0.0);
    BOOST_CHECK(fromCache != HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    BOOST_CHECK_EQUAL(fromCache, fromConvolution);

    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = cachingLookup.getProbabilityCacheStatistics();
    // Each day spans x_d=0..4, so the combined support is 0..28 and the one stored high tail
    // holds 29 terms. Reading zero here would mean the entry was left moved-out.
    BOOST_CHECK_EQUAL(statistics.uniqueStratifiedMarginSets, 1U);
    BOOST_CHECK_EQUAL(statistics.cachedMarginSetTailTerms, 29U);
    BOOST_CHECK_EQUAL(statistics.stratifiedMarginSetReuseOpportunities, 1U);
    BOOST_CHECK_EQUAL(statistics.convolutionCount, 6U); // the second x reused the cached tails
}
BOOST_AUTO_TEST_CASE( stratified_day_pmf_cache_serves_shared_day_margins_across_margin_sets ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 4, 4, 4, 4, 4, 4, 4 };

    // Two different margin sets built from the same multiset of day margins: the odd day is
    // last in one and first in the other. The day PMF keys are (C_d, S_d, T_d) with no day
    // index, so the second set hits the day PMF cache for all seven days, which is the path
    // that now reads the cached PMF through a pointer after releasing the lock rather than
    // copying it out. Both sets convolve the same seven distributions, so the tails must
    // agree.
    //
    // They agree to within rounding rather than exactly. Both day margins here have support
    // 0..4, since min(S_d, T_d) is 4 either way, so all seven PMFs are the same length and
    // the sort by size leaves them in whatever order std::sort happens to produce for that
    // input - it is not stable. The two sets therefore multiply and add the same values in
    // different orders, and floating point is not associative. The result stays
    // deterministic for a given margin set, which is what the caches depend on.
    HypergeometricProbabilityLookup::CountByDay_t oddDayLast = { 5, 5, 5, 5, 5, 5, 6 };
    HypergeometricProbabilityLookup::CountByDay_t oddDayFirst = { 6, 5, 5, 5, 5, 5, 5 };

    double first = lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, oddDayLast, windowCasesByDay, 21
    );
    double second = lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, oddDayFirst, windowCasesByDay, 21
    );
    BOOST_CHECK(first < 0.0);
    BOOST_CHECK(first != HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    check_probability(second, first);

    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.uniqueStratifiedMarginSets, 2U);
    // Only two distinct day margins exist: (10,5,4) and (10,6,4).
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheEntries, 2U);
    BOOST_CHECK_EQUAL(statistics.dayPmfRequests, 14U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheMisses, 2U);
    BOOST_CHECK_EQUAL(statistics.dayPmfCacheHits, 12U);
}
BOOST_AUTO_TEST_CASE( probability_cache_lock_records_acquisitions_without_contention ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 5, 5, 5, 5, 5, 5, 5 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 4, 4, 4, 4, 4, 4, 4 };

    // Reading the statistics locks every shard but must not count those acquisitions, or the
    // report would inflate the numbers it exists to report - once per shard, every call.
    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.lockAcquisitions, 0U);
    BOOST_CHECK_EQUAL(statistics.lockContentions, 0U);

    // One miss takes a shard lock to check the caches, one per weekday to look up the day
    // PMF, one to store the day PMF that missed, and one to record the result. Nothing else
    // is running, so every acquisition must be uncontended and no wait time can accrue.
    lookup.getStratifiedProbabilityFor(Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 15);
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK(statistics.lockAcquisitions > 0U);
    BOOST_CHECK_EQUAL(statistics.lockContentions, 0U);
    BOOST_CHECK_EQUAL(statistics.lockWaitNanoseconds, 0U);
    BOOST_CHECK_EQUAL(statistics.maxLockWaitNanoseconds, 0U);

    // Hold time is sampled sparsely, so a handful of acquisitions should produce none.
    BOOST_CHECK(statistics.lockAcquisitions < HypergeometricProbabilityLookup::CACHE_LOCK_HOLD_SAMPLE_INTERVAL);
    BOOST_CHECK_EQUAL(statistics.lockHoldSamples, 0U);

    // clear() has to reset the lock counters along with everything else, or a second scan
    // reports the first scan's contention.
    lookup.clear();
    statistics = lookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.lockAcquisitions, 0U);
    BOOST_CHECK_EQUAL(statistics.lockContentions, 0U);
    BOOST_CHECK_EQUAL(statistics.lockHoldSamples, 0U);
}
BOOST_AUTO_TEST_CASE( stratified_caches_spread_across_shards_and_still_total_correctly ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 40, 40, 40, 40, 40, 40, 40 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 8, 8, 8, 8, 8, 8, 8 };

    // Enough distinct margin sets to land in more than one shard, so the aggregation over
    // shards is actually exercised rather than reading a single populated one.
    const count_t marginSets = 40;
    for (count_t s = 1; s <= marginSets; ++s) {
        HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { s, s, s, s, s, s, s };
        lookup.getStratifiedProbabilityFor(Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 7);
    }
    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = lookup.getProbabilityCacheStatistics();

    // Every margin set was distinct and asked about once, so the totals summed back out of
    // the shards have to match exactly what went in.
    BOOST_CHECK_EQUAL(statistics.uniqueStratifiedMarginSets, static_cast<size_t>(marginSets));
    BOOST_CHECK_EQUAL(statistics.requests, static_cast<size_t>(marginSets));
    BOOST_CHECK_EQUAL(statistics.cacheMisses, static_cast<size_t>(marginSets));
    BOOST_CHECK_EQUAL(statistics.cacheHits, 0U);
    BOOST_CHECK_EQUAL(statistics.massConservationChecks, static_cast<size_t>(marginSets));
    BOOST_CHECK_EQUAL(statistics.convolutionCount, static_cast<size_t>(marginSets) * 6U);
    BOOST_CHECK_EQUAL(statistics.dayPmfRequests, static_cast<size_t>(marginSets) * 7U);
    BOOST_CHECK_EQUAL(statistics.estimatedMemoryBytes,
        statistics.tailCacheBytes + statistics.marginSetCacheBytes + statistics.dayPmfCacheBytes);

    // The shard count is a power of two, and the work genuinely reached several shards
    // rather than piling into one.
    BOOST_CHECK(statistics.shards >= 64U);
    BOOST_CHECK_EQUAL(statistics.shards & (statistics.shards - 1U), 0U);
    BOOST_CHECK(statistics.maxShardAcquisitions < statistics.lockAcquisitions);
}
BOOST_AUTO_TEST_CASE( stratified_margin_set_cache_stores_only_the_tail_the_scan_rate_reads ) {
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 500, 500, 500, 500, 500, 500, 500 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 100, 100, 100, 100, 100, 100, 100 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 100, 100, 100, 100, 100, 100, 100 };

    // A single-sided scan rate never consults the opposite cumulative direction, so storing
    // it doubles the largest cache for nothing. Both one-sided rates should cache about half
    // of what the two-sided rate needs, for the same margins and the same support.
    HypergeometricProbabilityLookup highRateLookup, lowRateLookup, bothTailsLookup;
    highRateLookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 300
    );
    lowRateLookup.getStratifiedProbabilityFor(
        Parameters::LOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 100
    );
    bothTailsLookup.getStratifiedProbabilityFor(
        Parameters::HIGHORLOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 300
    );

    const size_t highRateBytes = highRateLookup.getProbabilityCacheStatistics().marginSetCacheBytes;
    const size_t lowRateBytes = lowRateLookup.getProbabilityCacheStatistics().marginSetCacheBytes;
    const size_t bothTailsBytes = bothTailsLookup.getProbabilityCacheStatistics().marginSetCacheBytes;
    const size_t oneTailArrayBytes = 701U * sizeof(double);

    BOOST_CHECK_EQUAL(highRateBytes, lowRateBytes);
    BOOST_CHECK(bothTailsBytes >= highRateBytes + oneTailArrayBytes);
}
BOOST_AUTO_TEST_CASE( stratified_probability_agrees_across_scan_rates_storing_one_or_both_tails ) {
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 5, 5, 5, 5, 5, 5, 5 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 4, 4, 4, 4, 4, 4, 4 };

    // Dropping the unread direction must not change any answer. The high-or-low rate stores
    // both tails and picks by side of the expectation, so for an x above the mean it has to
    // return exactly what the high rate returns from its single stored tail, and likewise
    // below the mean against the low rate.
    HypergeometricProbabilityLookup highRateLookup, lowRateLookup, bothTailsLookup;
    double high = highRateLookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 20
    );
    double low = lowRateLookup.getStratifiedProbabilityFor(
        Parameters::LOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 5
    );
    double bothHigh = bothTailsLookup.getStratifiedProbabilityFor(
        Parameters::HIGHORLOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 20
    );
    double bothLow = bothTailsLookup.getStratifiedProbabilityFor(
        Parameters::HIGHORLOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 5
    );

    BOOST_CHECK(high < 0.0);
    BOOST_CHECK(low < 0.0);
    BOOST_CHECK_EQUAL(high, bothHigh);
    BOOST_CHECK_EQUAL(low, bothLow);
}
BOOST_AUTO_TEST_CASE( stratified_high_or_low_rate_covers_x_at_the_expected_value ) {
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 5, 5, 5, 5, 5, 5, 5 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 4, 4, 4, 4, 4, 4, 4 };

    // Each day expects 5*4/10 = 2 cases exactly, so the stratified expectation is exactly
    // 14.0 and x=14 lands precisely on it. Strict comparisons against the expectation
    // selected neither tail for that x, so a legitimate cluster fell through the tail
    // selection and was reported as unset. x at the mode has a large tail probability either
    // way, so this was quietly discarding an entirely ordinary result.
    HypergeometricProbabilityLookup bothTailsLookup;
    double atExpectation = bothTailsLookup.getStratifiedProbabilityFor(
        Parameters::HIGHORLOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 14
    );
    BOOST_CHECK(atExpectation != HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    BOOST_CHECK(atExpectation < 0.0);

    HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = bothTailsLookup.getProbabilityCacheStatistics();
    BOOST_CHECK_EQUAL(statistics.invalidRequests, 0U);
    BOOST_CHECK_EQUAL(statistics.outOfSupportRequests, 0U);

    // A tie goes to the high tail, matching the x >= ceil(S*T/C) convention the scalar and
    // dense-table paths use, and one below the expectation must still take the low tail.
    HypergeometricProbabilityLookup highRateLookup, lowRateLookup;
    double highRateAt14 = highRateLookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 14
    );
    double lowRateAt13 = lowRateLookup.getStratifiedProbabilityFor(
        Parameters::LOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 13
    );
    double belowExpectation = bothTailsLookup.getStratifiedProbabilityFor(
        Parameters::HIGHORLOWRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 13
    );
    BOOST_CHECK_EQUAL(atExpectation, highRateAt14);
    BOOST_CHECK_EQUAL(belowExpectation, lowRateAt13);
}
BOOST_AUTO_TEST_CASE( stratified_probability_uses_positive_support_offsets ) {
    HypergeometricProbabilityLookup lookup;
    HypergeometricProbabilityLookup::CountByDay_t totalCasesByDay = { 10, 10, 10, 10, 10, 10, 10 };
    HypergeometricProbabilityLookup::CountByDay_t spatialCasesByDay = { 8, 8, 8, 8, 8, 8, 8 };
    HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = { 7, 7, 7, 7, 7, 7, 7 };

    // Each day has support x_d=5..7, so the seven-day total has support 35..49.
    // Asking for P(X>=35) should return the whole distribution, not treat 35 as
    // an out-of-range vector index after trimming impossible leading values.
    double probability = lookup.getStratifiedProbabilityFor(
        Parameters::HIGHRATE, totalCasesByDay, spatialCasesByDay, windowCasesByDay, 35
    );
    check_probability(probability, -1.0);
}
BOOST_AUTO_TEST_CASE( spatial_cases_trim_unset_values_and_preserve_x_offset ) {
    HypergeometricProbabilityLookup::SpatialCases spatialCases;
    std::vector<double> probabilities;
    probabilities.push_back(HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    probabilities.push_back(HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    probabilities.push_back(-0.25);
    probabilities.push_back(-0.75);
    probabilities.push_back(HypergeometricProbabilityLookup::PROBABILITY_UNSET);

    // Dense lookup storage trims leading/trailing unset values. The first saved
    // x value must be remembered so later requests for x=2 and x=3 map back to
    // array indexes 0 and 1, not to negative or shifted indexes.
    spatialCases.addNegativeProbabilitiesFor(0, probabilities);

    const auto& data = spatialCases.getProbabilitiesOfXAtT();
    BOOST_REQUIRE_EQUAL(data.size(), 1);
    BOOST_CHECK_EQUAL(data[0].first, 2);
    BOOST_REQUIRE_EQUAL(data[0].second.size(), 2);
    BOOST_CHECK_EQUAL(spatialCases.getProbabilityAtChecked(0, 2), -0.25);
    BOOST_CHECK_EQUAL(spatialCases.getProbabilityAtChecked(0, 3), -0.75);
}

BOOST_AUTO_TEST_CASE( spatial_cases_require_probabilities_to_be_added_in_order ) {
    HypergeometricProbabilityLookup::SpatialCases spatialCases;
    std::vector<double> probabilities;
    probabilities.push_back(-0.5);

    // SpatialCases stores one probability vector per T index. Adding T=1 first
    // would leave a gap at T=0, so this should fail fast instead of creating a
    // sparse structure that getProbabilityAtChecked cannot index safely.
    BOOST_REQUIRE_THROW(spatialCases.addNegativeProbabilitiesFor(1, probabilities), prg_error);
}

//********** Hybrid day-of-week distribution **********

namespace {
    typedef HypergeometricProbabilityLookup::CountByDay_t Days_t;

    unsigned int bitCount(unsigned int mask) {
        unsigned int bits = 0;
        for (; mask; mask >>= 1) bits += mask & 1U;
        return bits;
    }

    /** Distribution of X for a cut under the hybrid null, by brute-force enumeration of the label assignments the
        randomizer makes - no hypergeometric formula is used. On weekday d, C_d slots of which the first T_d are inside
        the window; every placement of the cut's A_d non-sparse cases and of the C^S_d sparse slots is equally likely.
        The N_S sparse slots are then dealt the sparse cases, every choice of which B of them belong to the cut equally
        likely. Returns P(X = k) for k = 0..max. Only usable for small margins (each C_d and N_S at most ~12). */
    std::vector<double> enumerateHybridPmf(const Days_t& C, const Days_t& CS, const Days_t& A, const Days_t& T, int B) {
        // joint weights of (U, V) across weekdays, as a map from u*1000+v
        std::map<int, double> joint;
        joint[0] = 1.0;
        int NS = 0;
        for (size_t d = 0; d < C.size(); ++d) {
            NS += CS[d];
            const unsigned int full = (1U << C[d]), window = (1U << T[d]) - 1U;
            std::map<int, double> day;
            for (unsigned int maskA = 0; maskA < full; ++maskA) {
                if (static_cast<int>(bitCount(maskA)) != A[d]) continue;
                for (unsigned int maskS = 0; maskS < full; ++maskS) {
                    if ((maskS & maskA) || static_cast<int>(bitCount(maskS)) != CS[d]) continue;
                    day[static_cast<int>(bitCount(maskA & window)) * 1000 + static_cast<int>(bitCount(maskS & window))] += 1.0;
                }
            }
            std::map<int, double> combined;
            for (const auto& left : joint)
                for (const auto& right : day)
                    combined[left.first + right.first] += left.second * right.second;
            joint.swap(combined);
        }
        std::map<int, double> xWeights;
        double total = 0.0;
        for (const auto& cell : joint) {
            const int u = cell.first / 1000, v = cell.first % 1000;
            const unsigned int inWindow = (1U << v) - 1U; // which V of the N_S sparse slots are inside the window is immaterial
            for (unsigned int maskB = 0; maskB < (1U << NS); ++maskB) {
                if (static_cast<int>(bitCount(maskB)) != B) continue;
                xWeights[u + static_cast<int>(bitCount(maskB & inWindow))] += cell.second;
                total += cell.second;
            }
        }
        std::vector<double> pmf(static_cast<size_t>(xWeights.rbegin()->first) + 1, 0.0);
        for (const auto& w : xWeights) pmf[static_cast<size_t>(w.first)] = w.second / total;
        return pmf;
    }

    double upperTail(const std::vector<double>& pmf, int x) {
        double tail = 0.0;
        for (size_t k = static_cast<size_t>(std::max(x, 0)); k < pmf.size(); ++k) tail += pmf[k];
        return tail;
    }
    double lowerTail(const std::vector<double>& pmf, int x) {
        double tail = 0.0;
        for (size_t k = 0; k < pmf.size() && static_cast<int>(k) <= x; ++k) tail += pmf[k];
        return tail;
    }
    double mean(const std::vector<double>& pmf) {
        double m = 0.0;
        for (size_t k = 0; k < pmf.size(); ++k) m += static_cast<double>(k) * pmf[k];
        return m;
    }

    HypergeometricProbabilityLookup::HybridPopulationMargins makePopulation(const Days_t& C, const Days_t& CS) {
        HypergeometricProbabilityLookup::HybridPopulationMargins population;
        population.totalByDay = C;
        population.sparseByDay = CS;
        population.sparseTotal = std::accumulate(CS.begin(), CS.end(), 0);
        return population;
    }

    /** Checks every x with a nonzero tail against the enumerated distribution, for the given scan rate. */
    void checkHybridAgainstEnumeration(Parameters::ScanRateType scanrate, const Days_t& C, const Days_t& CS, const Days_t& A, const Days_t& T, int B,
                                       HypergeometricProbabilityLookup& lookup) {
        lookup.setHybridPopulation(makePopulation(C, CS));
        const std::vector<double> pmf = enumerateHybridPmf(C, CS, A, T, B);
        const double expected = mean(pmf);
        for (int x = 0; x < static_cast<int>(pmf.size()); ++x) {
            // At x equal to the expectation the tail direction is decided by rounding in two different sums.
            if (scanrate == Parameters::HIGHORLOWRATE && std::fabs(static_cast<double>(x) - expected) < 1e-9) continue;
            bool high = scanrate == Parameters::HIGHRATE || (scanrate == Parameters::HIGHORLOWRATE && static_cast<double>(x) >= expected);
            const double tail = high ? upperTail(pmf, x) : lowerTail(pmf, x);
            const double actual = lookup.getHybridProbabilityFor(scanrate, T, A, B, x);
            if (tail <= 0.0) continue;
            BOOST_TEST_CONTEXT("scanrate=" << scanrate << " x=" << x)
            check_probability(actual, -tail);
        }
    }

    // A small population: 21 cases, 6 of them sparse.
    const Days_t SMALL_C  = { 4, 3, 5, 0, 2, 3, 4 };
    const Days_t SMALL_CS = { 1, 1, 2, 0, 0, 1, 1 };
    const Days_t SMALL_T  = { 2, 1, 3, 0, 1, 2, 2 };
}

BOOST_AUTO_TEST_CASE( hybrid_enumeration_helper_is_a_distribution ) {
    // Guards the reference itself: a tiny case checked by hand. One weekday with 2 slots, one in the window;
    // the cut owns the single non-sparse case and the one sparse slot belongs to N_S=1 sparse case outside the cut.
    // X = U, which is 1 when the cut's case takes the window slot: probability 1/2.
    const std::vector<double> pmf = enumerateHybridPmf({ 2, 0, 0, 0, 0, 0, 0 }, { 1, 0, 0, 0, 0, 0, 0 }, { 1, 0, 0, 0, 0, 0, 0 }, { 1, 0, 0, 0, 0, 0, 0 }, 0);
    BOOST_REQUIRE_EQUAL(pmf.size(), 2U);
    check_probability(pmf[0], 0.5);
    check_probability(pmf[1], 0.5);
    const std::vector<double> mixed = enumerateHybridPmf(SMALL_C, SMALL_CS, { 1, 1, 1, 0, 1, 0, 2 }, SMALL_T, 2);
    check_probability(std::accumulate(mixed.begin(), mixed.end(), 0.0), 1.0);
}

BOOST_AUTO_TEST_CASE( hybrid_mixed_cut_matches_enumeration_for_every_scan_rate ) {
    // The general path: the cut has both non-sparse cases (A_d) and sparse cases (0 < B < N_S).
    const Days_t A = { 1, 1, 1, 0, 1, 0, 2 };
    for (Parameters::ScanRateType scanrate : { Parameters::HIGHRATE, Parameters::LOWRATE, Parameters::HIGHORLOWRATE }) {
        HypergeometricProbabilityLookup lookup;
        checkHybridAgainstEnumeration(scanrate, SMALL_C, SMALL_CS, A, SMALL_T, 2, lookup);
        BOOST_CHECK_EQUAL(lookup.getHybridStatistics().cacheMisses, 1U); // one distribution served every x
    }
}

BOOST_AUTO_TEST_CASE( hybrid_cut_with_most_sparse_cases_matches_enumeration ) {
    // N_S - B < B: the recursion tracks the sparse cases outside the cut instead of the cut's own.
    const Days_t A = { 1, 1, 1, 0, 1, 0, 2 };
    for (int B : { 4, 5 }) {
        BOOST_TEST_CONTEXT("B=" << B) {
            HypergeometricProbabilityLookup lookup;
            checkHybridAgainstEnumeration(Parameters::HIGHRATE, SMALL_C, SMALL_CS, A, SMALL_T, B, lookup);
            checkHybridAgainstEnumeration(Parameters::LOWRATE, SMALL_C, SMALL_CS, A, SMALL_T, B, lookup);
        }
    }
}

BOOST_AUTO_TEST_CASE( hybrid_large_population_small_cut_is_fast_and_exact_in_mass_and_mean ) {
    // Margins like a large study: about 11,000 window cases and many more sparse slots per weekday, but a cut
    // with few non-sparse cases and B = 33 sparse ones. The (U,V) grid would need 50 x 77,000 cells per weekday;
    // the recursion needs 34 x 83 states.
    const Days_t C  = { 41000, 39000, 37000, 33000, 34000, 38000, 41000 };
    const Days_t CS = { 15000, 14000, 13500, 12000, 12500, 14500, 15200 };
    const Days_t T  = { 11679, 11109, 10496,  9225,  9458, 10878, 11672 };
    const Days_t A  = {    11,     6,    10,     3,     9,     4,     6 };
    const int B = 33;
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(C, CS));
    const auto estimate = HypergeometricProbabilityLookup::estimateHybridWorkspace(lookup.getHybridPopulation(), T, A, B);
    BOOST_CHECK_EQUAL(estimate.jointCells, static_cast<size_t>((B + 1) * (49 + 33 + 1)));

    // E[X] = sum over x >= 1 of P(X >= x); the upper tails come back negated.
    double tailSum = 0.0;
    for (int x = 1; x <= 49 + B; ++x) tailSum -= lookup.getHybridProbabilityFor(Parameters::HIGHRATE, T, A, B, x);
    double expectedU = 0.0, expectedV = 0.0;
    const double NS = std::accumulate(CS.begin(), CS.end(), 0.0);
    for (size_t d = 0; d < 7; ++d) {
        expectedU += static_cast<double>(A[d]) * T[d] / C[d];
        expectedV += static_cast<double>(CS[d]) * T[d] / C[d];
    }
    BOOST_CHECK_CLOSE(tailSum, expectedU + B / NS * expectedV, 1e-7);
    check_probability(-lookup.getHybridProbabilityFor(Parameters::HIGHRATE, T, A, B, 0), 1.0);

    // The far tail (x up to every case the cut has) needs finer builds than the first, but each level is built once.
    const auto stats = lookup.getHybridStatistics();
    size_t levelsBuilt = 0;
    for (size_t level = 0; level < stats.trimLadder.size(); ++level) {
        BOOST_CHECK_EQUAL(stats.levelBuilds[level], level == 0 ? 1U : stats.levelBuilds[level]);
        BOOST_CHECK(stats.levelBuilds[level] <= 1U);
        levelsBuilt += stats.levelBuilds[level];
    }
    BOOST_CHECK_EQUAL(stats.cacheMisses, levelsBuilt);
    BOOST_CHECK_MESSAGE(stats.maxMassDeviation < 1e-12, "mass deviation " << stats.maxMassDeviation);
    BOOST_CHECK(stats.maxBuildNanoseconds < 1000000000ULL); // well under a second (was 16-25 s per build)
}

BOOST_AUTO_TEST_CASE( hybrid_pure_sparse_cut_matches_enumeration ) {
    // A cut of sparse nodes only, with non-sparse cases elsewhere in the tree - not the unstratified hypergeometric.
    HypergeometricProbabilityLookup lookup;
    checkHybridAgainstEnumeration(Parameters::HIGHRATE, SMALL_C, SMALL_CS, { 0, 0, 0, 0, 0, 0, 0 }, SMALL_T, 3, lookup);
    checkHybridAgainstEnumeration(Parameters::LOWRATE, SMALL_C, SMALL_CS, { 0, 0, 0, 0, 0, 0, 0 }, SMALL_T, 1, lookup);
}

BOOST_AUTO_TEST_CASE( hybrid_cut_without_sparse_cases_matches_enumeration_and_stratified_path ) {
    // B == 0 reduces exactly to the stratified distribution with S_d = A_d.
    const Days_t A = { 2, 1, 2, 0, 1, 1, 2 };
    HypergeometricProbabilityLookup lookup;
    checkHybridAgainstEnumeration(Parameters::HIGHRATE, SMALL_C, SMALL_CS, A, SMALL_T, 0, lookup);
    for (int x = 0; x <= 8; ++x)
        BOOST_CHECK_EQUAL(lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, A, 0, x),
                          lookup.getStratifiedProbabilityFor(Parameters::HIGHRATE, SMALL_C, A, SMALL_T, x));
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().requests, 0U); // never reached the general path
}

BOOST_AUTO_TEST_CASE( hybrid_cut_with_every_sparse_case_matches_enumeration ) {
    // B == N_S reduces exactly to the stratified distribution with S_d = A_d + C^S_d.
    HypergeometricProbabilityLookup lookup;
    checkHybridAgainstEnumeration(Parameters::HIGHRATE, SMALL_C, SMALL_CS, { 1, 0, 1, 0, 1, 1, 0 }, SMALL_T, 6, lookup);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().requests, 0U);
}

BOOST_AUTO_TEST_CASE( hybrid_without_sparse_population_is_the_existing_day_of_week_path ) {
    // N_S == 0: the analysis is the existing DOW-on analysis, so results must be identical, not merely close.
    const Days_t CS = { 0, 0, 0, 0, 0, 0, 0 }, A = { 2, 1, 2, 0, 1, 1, 2 };
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, CS));
    for (int x = 0; x <= 8; ++x)
        BOOST_CHECK_EQUAL(lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, A, 0, x),
                          lookup.getStratifiedProbabilityFor(Parameters::HIGHRATE, SMALL_C, A, SMALL_T, x));
}

BOOST_AUTO_TEST_CASE( hybrid_with_every_case_sparse_matches_enumeration ) {
    // Every case sparse: no weekday conditioning remains, which is the DOW-off scalar hypergeometric.
    const Days_t C = { 3, 2, 2, 0, 1, 2, 2 }; // 12 cases
    const Days_t T = { 1, 1, 2, 0, 0, 1, 1 }; // 6 in the window
    HypergeometricProbabilityLookup lookup;
    lookup.calculateHG(Parameters::HIGHRATE, std::set<count_t>{ 6 }, 12, true);
    lookup.setHybridPopulation(makePopulation(C, C));
    const std::vector<double> pmf = enumerateHybridPmf(C, C, { 0, 0, 0, 0, 0, 0, 0 }, T, 5);
    for (int x = 0; x < static_cast<int>(pmf.size()); ++x) {
        const double actual = lookup.getHybridProbabilityFor(Parameters::HIGHRATE, T, { 0, 0, 0, 0, 0, 0, 0 }, 5, x);
        if (actual == HypergeometricProbabilityLookup::PROBABILITY_UNSET) continue; // dense table stores x >= mean only
        BOOST_TEST_CONTEXT("x=" << x)
        check_probability(actual, -upperTail(pmf, x));
    }
}

BOOST_AUTO_TEST_CASE( hybrid_population_change_discards_cached_distributions ) {
    const Days_t A = { 1, 1, 1, 0, 1, 0, 2 };
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, A, 2, 4);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().entries, 1U);
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS)); // same margins: kept
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().entries, 1U);
    lookup.setHybridPopulation(makePopulation(SMALL_C, { 1, 1, 1, 0, 0, 1, 1 })); // different margins: discarded
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().entries, 0U);
}

BOOST_AUTO_TEST_CASE( hybrid_rejects_margins_inconsistent_with_population ) {
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    // A_0 + C^S_0 = 4 + 1 exceeds C_0 = 4.
    BOOST_CHECK_EQUAL(lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, { 4, 0, 0, 0, 0, 0, 0 }, 2, 2),
                      HypergeometricProbabilityLookup::PROBABILITY_UNSET);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().invalidRequests, 1U);
}

BOOST_AUTO_TEST_CASE( hybrid_workspace_over_limit_is_refused_before_building ) {
    const Days_t A = { 1, 1, 1, 0, 1, 0, 2 };
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    // The first build is at the ladder's first cutoff, and reserves that build's estimate.
    const auto estimate = HypergeometricProbabilityLookup::estimateHybridWorkspace(
        lookup.getHybridPopulation(), SMALL_T, A, 2, lookup.getHybridTrimLadder().front()
    );
    BOOST_REQUIRE(!estimate.overflow);
    BOOST_CHECK(estimate.bytes > 0U);

    lookup.setHybridWorkspaceBudget(estimate.bytes - 1);
    BOOST_CHECK_THROW(lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, A, 2, 4), resolvable_error);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().workspaceRejections, 1U);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().entries, 0U);

    lookup.setHybridWorkspaceBudget(estimate.bytes); // exactly enough
    BOOST_CHECK_NO_THROW(lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, A, 2, 4));
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().maxWorkspaceBytes, estimate.bytes);
}

BOOST_AUTO_TEST_CASE( hybrid_workspace_limit_is_the_whole_budget_whatever_the_threads ) {
    // Builds reserve from the shared budget and wait for each other, so one build may use all of it.
    HypergeometricProbabilityLookup lookup;
    lookup.calculateHG(Parameters::HIGHRATE, std::set<count_t>{ 4 }, 21, true, 4);
    lookup.setHybridWorkspaceBudget(4000);
    BOOST_CHECK_EQUAL(lookup.getHybridWorkspaceLimitPerBuild(), 4000U);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().workspaceLimitBytes, 4000U);
}

BOOST_AUTO_TEST_CASE( workspace_budget_refuses_only_what_could_never_fit ) {
    HypergeometricProbabilityLookup::WorkspaceBudget budget(1000);
    BOOST_CHECK(!budget.acquire(1001));
    BOOST_CHECK_EQUAL(budget.inUse(), 0U);
    BOOST_CHECK(budget.acquire(600));
    BOOST_CHECK(budget.acquire(400)); // exactly full
    BOOST_CHECK_EQUAL(budget.inUse(), 1000U);
    budget.release(600);
    budget.release(400);
    BOOST_CHECK_EQUAL(budget.inUse(), 0U);
    BOOST_CHECK_EQUAL(budget.peak(), 1000U);
    BOOST_CHECK_EQUAL(budget.waits(), 0U);
}

BOOST_AUTO_TEST_CASE( workspace_budget_waits_until_released ) {
    HypergeometricProbabilityLookup::WorkspaceBudget budget(1000);
    BOOST_REQUIRE(budget.acquire(800));
    std::atomic<bool> acquired(false);
    boost::thread waiter([&] { if (budget.acquire(500)) acquired = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    BOOST_CHECK(!acquired.load());  // 800 + 500 does not fit
    budget.release(800);
    waiter.join();
    BOOST_CHECK(acquired.load());
    BOOST_CHECK_EQUAL(budget.inUse(), 500U);
    BOOST_CHECK_EQUAL(budget.waits(), 1U);
    BOOST_CHECK(budget.waitedNanoseconds() > 0U);
    budget.release(500);
}

BOOST_AUTO_TEST_CASE( workspace_budget_serves_waiters_in_arrival_order ) {
    // A large request that arrived first is not overtaken by a small one that would fit sooner.
    HypergeometricProbabilityLookup::WorkspaceBudget budget(1000);
    BOOST_REQUIRE(budget.acquire(600));
    std::vector<int> order;
    boost::mutex orderMutex;
    boost::thread largeWaiter([&] { if (budget.acquire(900)) { boost::mutex::scoped_lock l(orderMutex); order.push_back(900); } });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    boost::thread smallWaiter([&] { if (budget.acquire(100)) { boost::mutex::scoped_lock l(orderMutex); order.push_back(100); } });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    { boost::mutex::scoped_lock l(orderMutex); BOOST_CHECK(order.empty()); } // 100 would fit now, but 900 is first in line
    budget.release(600);
    largeWaiter.join();
    budget.release(900);
    smallWaiter.join();
    BOOST_REQUIRE_EQUAL(order.size(), 2U);
    BOOST_CHECK_EQUAL(order[0], 900);
    BOOST_CHECK_EQUAL(order[1], 100);
    budget.release(100);
}

BOOST_AUTO_TEST_CASE( workspace_budget_wait_ends_on_cancel ) {
    HypergeometricProbabilityLookup::WorkspaceBudget budget(1000);
    BOOST_REQUIRE(budget.acquire(1000));
    std::atomic<bool> cancelled(false);
    bool result = true;
    boost::thread waiter([&] { result = budget.acquire(10, [&] { return cancelled.load(); }); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    cancelled = true;
    waiter.join(); // within CANCEL_POLL_MILLISECONDS
    BOOST_CHECK(!result);
    BOOST_CHECK_EQUAL(budget.inUse(), 1000U);
    budget.release(1000);
}

BOOST_AUTO_TEST_CASE( workspace_reservation_releases_on_exception ) {
    HypergeometricProbabilityLookup::WorkspaceBudget budget(1000);
    try {
        HypergeometricProbabilityLookup::WorkspaceReservation reservation(budget, 700);
        BOOST_CHECK(reservation.held());
        BOOST_CHECK_EQUAL(budget.inUse(), 700U);
        throw std::runtime_error("build failed");
    } catch (std::runtime_error&) {}
    BOOST_CHECK_EQUAL(budget.inUse(), 0U);
}

BOOST_AUTO_TEST_CASE( hybrid_default_workspace_budget_is_4_gib_on_64_bit ) {
    HypergeometricProbabilityLookup lookup;
    if (sizeof(size_t) >= 8)
        BOOST_CHECK_EQUAL(lookup.getHybridWorkspaceBudget(), static_cast<size_t>(4) << 30);
    else
        BOOST_CHECK_EQUAL(lookup.getHybridWorkspaceBudget(), static_cast<size_t>(1) << 30);
}

namespace {
    // A mid-sized mixed cut on SMALL_C: wide enough that a coarse cutoff trims something, small enough to enumerate.
    const Days_t TRIM_A = { 1, 1, 1, 0, 1, 0, 2 };
    const int TRIM_B = 2;

    std::vector<double> allUpperTails(HypergeometricProbabilityLookup& lookup, int xMax) {
        std::vector<double> tails;
        for (int x = 0; x <= xMax; ++x) tails.push_back(lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, TRIM_A, TRIM_B, x));
        return tails;
    }
}

BOOST_AUTO_TEST_CASE( hybrid_default_trim_ladder_ends_exact ) {
    HypergeometricProbabilityLookup lookup;
    const std::vector<double>& ladder = lookup.getHybridTrimLadder();
    BOOST_REQUIRE(!ladder.empty());
    BOOST_CHECK_EQUAL(ladder.back(), 0.0);
    for (size_t i = 1; i < ladder.size(); ++i) BOOST_CHECK(ladder[i] < ladder[i - 1]);
    BOOST_CHECK(ladder.size() <= HypergeometricProbabilityLookup::HYBRID_MAX_TRIM_LEVELS);
    // A deep trimmed level before the exact one, so the full-width exact build is left for the tiniest tails.
    BOOST_REQUIRE(ladder.size() >= 2);
    BOOST_CHECK_EQUAL(ladder[ladder.size() - 2], 1e-200);
}

BOOST_AUTO_TEST_CASE( hybrid_trim_ladder_rejects_ladders_that_are_not_exact_at_the_end ) {
    HypergeometricProbabilityLookup lookup;
    BOOST_CHECK_THROW(lookup.setHybridTrimLadder({}), prg_error);
    BOOST_CHECK_THROW(lookup.setHybridTrimLadder({ 1e-30 }), prg_error);             // never exact
    BOOST_CHECK_THROW(lookup.setHybridTrimLadder({ 1e-80, 1e-30, 0.0 }), prg_error); // not decreasing
    BOOST_CHECK_THROW(lookup.setHybridTrimLadder({ 1e-3, 1e-6, 1e-9, 1e-12, 0.0 }), prg_error); // too many
    BOOST_CHECK_NO_THROW(lookup.setHybridTrimLadder({ 0.0 }));
}

BOOST_AUTO_TEST_CASE( hybrid_exact_only_ladder_matches_enumeration_and_never_falls_back ) {
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridTrimLadder({ 0.0 });
    checkHybridAgainstEnumeration(Parameters::HIGHRATE, SMALL_C, SMALL_CS, TRIM_A, SMALL_T, TRIM_B, lookup);
    const auto stats = lookup.getHybridStatistics();
    BOOST_CHECK_EQUAL(stats.levelBuilds[0], 1U);
    BOOST_CHECK_EQUAL(stats.finerLevelAnswers, 0U);
    BOOST_CHECK_EQUAL(stats.maxRemovedMass, 0.0);
}

BOOST_AUTO_TEST_CASE( hybrid_coarse_cutoff_falls_back_and_still_matches_enumeration ) {
    // A cutoff of 1e-2 on this tiny population trims real mass, so the tails it can answer are few and the rest
    // must come from the exact level. Every answer must still match brute force, for both tail directions.
    for (Parameters::ScanRateType scanrate : { Parameters::HIGHRATE, Parameters::LOWRATE, Parameters::HIGHORLOWRATE }) {
        BOOST_TEST_CONTEXT("scanrate=" << scanrate) {
            HypergeometricProbabilityLookup lookup;
            lookup.setHybridTrimLadder({ 1e-2, 0.0 });
            checkHybridAgainstEnumeration(scanrate, SMALL_C, SMALL_CS, TRIM_A, SMALL_T, TRIM_B, lookup);
            const auto stats = lookup.getHybridStatistics();
            BOOST_CHECK_EQUAL(stats.levelBuilds[0], 1U);
            BOOST_CHECK_EQUAL(stats.levelBuilds[1], 1U); // the exact level was needed, and built once
            BOOST_CHECK(stats.finerLevelAnswers > 0U);
            BOOST_CHECK(stats.maxRemovedMass > 0.0);
            BOOST_CHECK_MESSAGE(stats.maxMassDeviation < 1e-12, "tails + removed mass must total 1: " << stats.maxMassDeviation);
        }
    }
}

BOOST_AUTO_TEST_CASE( hybrid_trimmed_tails_are_within_removed_mass_of_exact ) {
    // The bound behind the ladder: exact - removedMass <= trimmed <= exact, for every x, read from one level
    // directly (a one-level ladder cannot fall back, so the last level is answered whatever its accuracy).
    const int xMax = 12;
    HypergeometricProbabilityLookup exact;
    exact.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    exact.setHybridTrimLadder({ 0.0 });
    const std::vector<double> reference = allUpperTails(exact, xMax);
    for (double epsilon : { 1e-1, 1e-2, 1e-3 }) {
        BOOST_TEST_CONTEXT("epsilon=" << epsilon) {
            HypergeometricProbabilityLookup trimmed;
            trimmed.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
            trimmed.setHybridTrimLadder({ epsilon, 0.0 });
            trimmed.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, TRIM_A, TRIM_B, 0); // builds level 0 only
            const double removed = trimmed.getHybridStatistics().maxRemovedMass;
            BOOST_REQUIRE_EQUAL(trimmed.getHybridStatistics().levelBuilds[0], 1U);
            BOOST_CHECK(removed > 0.0);
            // Every answer either comes from level 0 within the bound, or from the exact level identically.
            const std::vector<double> answers = allUpperTails(trimmed, xMax);
            for (int x = 0; x <= xMax; ++x) {
                BOOST_TEST_CONTEXT("x=" << x) {
                    if (reference[x] == HypergeometricProbabilityLookup::PROBABILITY_UNSET) {
                        BOOST_CHECK_EQUAL(answers[x], reference[x]);
                        continue;
                    }
                    const double exactTail = -reference[x], answer = -answers[x];
                    BOOST_CHECK(answer <= exactTail * (1.0 + 1e-12));
                    BOOST_CHECK(answer >= exactTail * (1.0 - HypergeometricProbabilityLookup::HYBRID_TRIM_RELATIVE_ACCURACY) - 1e-15);
                }
            }
        }
    }
}

BOOST_AUTO_TEST_CASE( hybrid_answers_do_not_depend_on_request_order ) {
    // Finer levels are built on demand, so the answer for x must not depend on which x came first.
    const int xMax = 12;
    HypergeometricProbabilityLookup forward, backward;
    for (HypergeometricProbabilityLookup* lookup : { &forward, &backward }) {
        lookup->setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
        lookup->setHybridTrimLadder({ 1e-2, 1e-4, 0.0 });
    }
    const std::vector<double> ascending = allUpperTails(forward, xMax);
    std::vector<double> descending(xMax + 1);
    for (int x = xMax; x >= 0; --x) descending[x] = backward.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, TRIM_A, TRIM_B, x);
    for (int x = 0; x <= xMax; ++x) BOOST_CHECK_EQUAL(ascending[x], descending[x]);
    // And asking again, once every level exists, gives the same answers.
    BOOST_CHECK(allUpperTails(backward, xMax) == descending);
}

BOOST_AUTO_TEST_CASE( hybrid_trim_ladder_change_discards_cached_distributions ) {
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, TRIM_A, TRIM_B, 4);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().entries, 1U);
    lookup.setHybridTrimLadder({ 1e-3, 0.0 });
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().entries, 0U);
}

BOOST_AUTO_TEST_CASE( hybrid_general_case_test_matches_the_dispatch ) {
    // The key census counts a candidate as a hybrid build exactly when isGeneralHybridCase says so. Check that against
    // what getHybridProbabilityFor actually does: a general-path request shows in the hybrid statistics, a shortcut does not.
    const Days_t A = { 1, 1, 1, 0, 1, 0, 2 };
    struct Population { Days_t CS; const char* name; };
    const Population populations[] = {
        { SMALL_CS, "mixed" }, { { 0, 0, 0, 0, 0, 0, 0 }, "no sparse" },
    };
    for (const Population& p : populations) {
        const int NS = std::accumulate(p.CS.begin(), p.CS.end(), 0);
        for (int B = 0; B <= NS; ++B) {
            BOOST_TEST_CONTEXT(p.name << " B=" << B) {
                HypergeometricProbabilityLookup lookup;
                lookup.setHybridPopulation(makePopulation(SMALL_C, p.CS));
                lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, A, B, 3);
                BOOST_CHECK_EQUAL(lookup.isGeneralHybridCase(B), lookup.getHybridStatistics().requests == 1U);
            }
        }
    }
    // Every case sparse: always a shortcut.
    HypergeometricProbabilityLookup allSparse;
    allSparse.setHybridPopulation(makePopulation(SMALL_C, SMALL_C));
    for (int B = 0; B <= 21; ++B) BOOST_CHECK(!allSparse.isGeneralHybridCase(B));
}

BOOST_AUTO_TEST_CASE( hybrid_build_cost_estimate_tracks_measured_builds ) {
    // The census estimates build time from a fitted model. It is only for ordering and totals, so check it loosely:
    // within a factor of 3 of a measured build on large margins, and growing with the cut.
    const Days_t C  = { 41000, 39000, 37000, 33000, 34000, 38000, 41000 };
    const Days_t CS = { 15000, 14000, 13500, 12000, 12500, 14500, 15200 };
    const Days_t T  = { 11679, 11109, 10496,  9225,  9458, 10878, 11672 };
    const Days_t smallA = { 11, 6, 10, 3, 9, 4, 6 }, largeA = { 150, 150, 150, 150, 150, 150, 150 };
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(C, CS));
    const auto& population = lookup.getHybridPopulation();
    const double smallCost = HypergeometricProbabilityLookup::estimateHybridBuildCost(population, T, smallA, 33);
    const double largeCost = HypergeometricProbabilityLookup::estimateHybridBuildCost(population, T, largeA, 150);
    BOOST_CHECK(smallCost > 0.0);
    BOOST_CHECK(largeCost > 10.0 * smallCost);
    lookup.getHybridProbabilityFor(Parameters::HIGHRATE, T, largeA, 150, 0);
    const double measured = static_cast<double>(lookup.getHybridStatistics().maxBuildNanoseconds) / 1e9;
    BOOST_TEST_MESSAGE("estimated " << largeCost << " s, measured " << measured << " s");
    BOOST_CHECK(largeCost < 3.0 * measured && largeCost > measured / 3.0);
}

namespace {
    // Every mixed key on SMALL_C with these A_d, over all windows inside SMALL_T and B from 1 to N_S - 1.
    std::vector<HypergeometricProbabilityLookup::HybridMarginKey> smallKeys(Parameters::ScanRateType scanrate) {
        std::vector<HypergeometricProbabilityLookup::HybridMarginKey> keys;
        const int NS = std::accumulate(SMALL_CS.begin(), SMALL_CS.end(), 0);
        for (int drop = 0; drop < 7; ++drop) {
            Days_t T = SMALL_T;
            T[drop] = 0;
            for (int B = 1; B < NS; ++B) keys.push_back({ scanrate, T, TRIM_A, B });
            keys.push_back({ scanrate, T, { 0, 0, 0, 0, 0, 0, 0 }, 2 });
        }
        return keys;
    }
    std::vector<double> allAnswers(HypergeometricProbabilityLookup& lookup, const std::vector<HypergeometricProbabilityLookup::HybridMarginKey>& keys) {
        std::vector<double> answers;
        for (const auto& key : keys)
            for (int x = 0; x <= 14; ++x)
                answers.push_back(lookup.getHybridProbabilityFor(key.scanrate, key.windowByDay, key.nonSparseByDay, key.sparseCases, x));
        return answers;
    }
}

BOOST_AUTO_TEST_CASE( hybrid_prebuild_gives_identical_answers_to_building_on_demand ) {
    for (Parameters::ScanRateType scanrate : { Parameters::HIGHRATE, Parameters::LOWRATE, Parameters::HIGHORLOWRATE }) {
        BOOST_TEST_CONTEXT("scanrate=" << scanrate) {
            const auto keys = smallKeys(scanrate);
            HypergeometricProbabilityLookup onDemand, prebuilt;
            for (HypergeometricProbabilityLookup* lookup : { &onDemand, &prebuilt }) {
                lookup->calculateHG(scanrate, std::set<count_t>{ 4 }, 21, true, 4);
                lookup->setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
                lookup->setHybridTrimLadder({ 1e-2, 0.0 }); // coarse, so some answers need the exact level
            }
            const auto statistics = prebuilt.prebuildHybridDistributions(keys, 4);
            BOOST_CHECK_EQUAL(statistics.keys, keys.size());
            BOOST_CHECK_EQUAL(statistics.built + statistics.alreadyCached + statistics.impossible, keys.size());
            BOOST_CHECK_EQUAL(statistics.notStarted, 0U);
            const size_t prebuiltLevel0 = prebuilt.getHybridStatistics().levelBuilds[0];
            BOOST_CHECK(allAnswers(onDemand, keys) == allAnswers(prebuilt, keys)); // bit for bit
            // Reading every x built no further level 0 after the prebuild.
            BOOST_CHECK_EQUAL(prebuilt.getHybridStatistics().levelBuilds[0], prebuiltLevel0);
        }
    }
}

BOOST_AUTO_TEST_CASE( hybrid_prebuild_skips_cached_keys_and_shortcut_keys ) {
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    const HypergeometricProbabilityLookup::HybridMarginKey mixed = { Parameters::HIGHRATE, SMALL_T, TRIM_A, TRIM_B };
    const HypergeometricProbabilityLookup::HybridMarginKey shortcut = { Parameters::HIGHRATE, SMALL_T, TRIM_A, 0 };
    lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, TRIM_A, TRIM_B, 3); // caches the mixed key
    const auto statistics = lookup.prebuildHybridDistributions({ mixed, shortcut }, 2);
    BOOST_CHECK_EQUAL(statistics.keys, 2U);
    BOOST_CHECK_EQUAL(statistics.alreadyCached, 1U);
    BOOST_CHECK_EQUAL(statistics.built, 0U);
    BOOST_CHECK_EQUAL(lookup.getHybridStatistics().levelBuilds[0], 1U);
}

BOOST_AUTO_TEST_CASE( hybrid_prebuild_under_a_tight_budget_serializes_without_changing_answers ) {
    // A budget that fits one build at a time: every worker waits its turn, nothing deadlocks, answers are the same.
    const auto keys = smallKeys(Parameters::HIGHRATE);
    size_t largest = 0;
    HypergeometricProbabilityLookup reference, tight;
    for (HypergeometricProbabilityLookup* lookup : { &reference, &tight }) {
        lookup->calculateHG(Parameters::HIGHRATE, std::set<count_t>{ 4 }, 21, true, 8);
        lookup->setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    }
    for (const auto& key : keys)
        largest = std::max(largest, HypergeometricProbabilityLookup::estimateHybridWorkspace(tight.getHybridPopulation(), key.windowByDay, key.nonSparseByDay, key.sparseCases).bytes);
    tight.setHybridWorkspaceBudget(largest);
    reference.prebuildHybridDistributions(keys, 1);
    const auto statistics = tight.prebuildHybridDistributions(keys, 8);
    BOOST_CHECK(statistics.workspacePeakBytes <= largest);
    BOOST_CHECK(allAnswers(reference, keys) == allAnswers(tight, keys));
}

BOOST_AUTO_TEST_CASE( hybrid_prebuild_rethrows_a_key_larger_than_the_budget_and_releases_everything ) {
    const auto keys = smallKeys(Parameters::HIGHRATE);
    HypergeometricProbabilityLookup lookup;
    lookup.calculateHG(Parameters::HIGHRATE, std::set<count_t>{ 4 }, 21, true, 4);
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    lookup.setHybridWorkspaceBudget(16); // smaller than any build
    BOOST_CHECK_THROW(lookup.prebuildHybridDistributions(keys, 4), resolvable_error);
    lookup.setHybridWorkspaceBudget(static_cast<size_t>(1) << 30);
    // Nothing left reserved: a build that needs the workspace still runs.
    BOOST_CHECK_NO_THROW(lookup.getHybridProbabilityFor(Parameters::HIGHRATE, SMALL_T, TRIM_A, TRIM_B, 3));
}

BOOST_AUTO_TEST_CASE( hybrid_prebuild_stops_when_cancelled ) {
    const auto keys = smallKeys(Parameters::HIGHRATE);
    HypergeometricProbabilityLookup lookup;
    lookup.calculateHG(Parameters::HIGHRATE, std::set<count_t>{ 4 }, 21, true, 4);
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    const auto statistics = lookup.prebuildHybridDistributions(keys, 4, [] { return true; });
    BOOST_CHECK_EQUAL(statistics.built, 0U);
    BOOST_CHECK_EQUAL(statistics.notStarted, statistics.keys);
}

BOOST_AUTO_TEST_CASE( hybrid_exact_builds_never_use_more_than_their_estimate ) {
    // For an exact build the estimate is a strict upper bound on what the banded build allocates.
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    lookup.setHybridTrimLadder({ 0.0 });
    allAnswers(lookup, smallKeys(Parameters::HIGHRATE));
    const auto stats = lookup.getHybridStatistics();
    BOOST_CHECK(stats.levelBuilds[0] > 0U);
    BOOST_CHECK_EQUAL(stats.workspaceOverEstimate, 0U);
    BOOST_CHECK(stats.maxWorkspaceRatio > 0.0);
    BOOST_CHECK(stats.maxWorkspaceRatio <= 1.0);
}

BOOST_AUTO_TEST_CASE( hybrid_trimmed_build_stores_only_the_bands ) {
    // A trimmed build keeps each row over a few standard deviations, so it needs less than the full-width
    // (exact) workspace, and no more than its own estimate.
    const Days_t C  = { 41000, 39000, 37000, 33000, 34000, 38000, 41000 };
    const Days_t CS = { 15000, 14000, 13500, 12000, 12500, 14500, 15200 };
    const Days_t T  = { 11679, 11109, 10496,  9225,  9458, 10878, 11672 };
    const Days_t A  = { 300, 250, 200, 150, 180, 220, 260 };
    const int B = 90;
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(C, CS));
    const double cutoff = lookup.getHybridTrimLadder().front();
    const auto exact = HypergeometricProbabilityLookup::estimateHybridWorkspace(lookup.getHybridPopulation(), T, A, B);
    const auto trimmed = HypergeometricProbabilityLookup::estimateHybridWorkspace(lookup.getHybridPopulation(), T, A, B, cutoff);
    BOOST_CHECK(trimmed.bytes < exact.bytes);
    lookup.getHybridProbabilityFor(Parameters::HIGHRATE, T, A, B, 60); // near the mean: the first level answers
    const auto stats = lookup.getHybridStatistics();
    BOOST_REQUIRE_EQUAL(stats.levelBuilds[0], 1U);
    BOOST_CHECK_EQUAL(stats.cacheMisses, 1U);
    BOOST_TEST_MESSAGE("actual " << stats.maxActualWorkspaceBytes << ", trimmed estimate " << trimmed.bytes << ", exact estimate " << exact.bytes);
    BOOST_CHECK(stats.maxActualWorkspaceBytes <= trimmed.bytes);
    BOOST_CHECK(stats.maxActualWorkspaceBytes < exact.bytes * 3 / 4);
    BOOST_CHECK_EQUAL(stats.workspaceOverEstimate, 0U);
}

BOOST_AUTO_TEST_CASE( hybrid_trimmed_estimate_covers_what_builds_use ) {
    // Trimmed builds over a spread of margins - counts so small their tails are skewed, large counts, the complement
    // case, short and long windows - on a small and a large population, at both trimmed cutoffs: none may allocate
    // more than it reserved.
    struct Population { Days_t C, CS; };
    const Population populations[] = {
        { { 41000, 39000, 37000, 33000, 34000, 38000, 41000 }, { 15000, 14000, 13500, 12000, 12500, 14500, 15200 } },
        { { 537352, 481568, 432361, 435282, 441282, 467339, 478201 }, { 41335, 37043, 33258, 33483, 33944, 35949, 36784 } },
    };
    for (double cutoff : { 1e-30, 1e-80 }) {
        for (const Population& population : populations) {
            HypergeometricProbabilityLookup lookup;
            lookup.setHybridPopulation(makePopulation(population.C, population.CS));
            lookup.setHybridTrimLadder({ cutoff, 0.0 });
            const int NS = std::accumulate(population.CS.begin(), population.CS.end(), 0);
            std::vector<HypergeometricProbabilityLookup::HybridMarginKey> keys;
            for (double fraction : { 0.02, 0.3, 0.6 }) {
                Days_t T;
                for (size_t d = 0; d < 7; ++d) T[d] = static_cast<int>(population.C[d] * fraction);
                for (int a : { 0, 3, 300 }) {
                    const Days_t A = { a, a, a, a, a, a, a };
                    for (int B : { 1, 3, 30, 90, NS - 40 }) {
                        if (a == 300 && B == 90 && fraction > 0.1) continue; // slow, and covered by the smaller ones
                        keys.push_back({ Parameters::HIGHRATE, T, A, B });
                    }
                }
            }
            lookup.prebuildHybridDistributions(keys, 8);
            const auto stats = lookup.getHybridStatistics();
            BOOST_TEST_CONTEXT("cutoff=" << cutoff << ", C_0=" << population.C[0]) {
                BOOST_TEST_MESSAGE("cutoff " << cutoff << ", C_0 " << population.C[0] << ": largest actual/estimate " << stats.maxWorkspaceRatio
                                   << ", largest actual MB " << stats.maxActualWorkspaceBytes / 1048576.0);
                BOOST_CHECK_EQUAL(stats.prebuilt, keys.size());
                BOOST_CHECK_EQUAL(stats.workspaceOverEstimate, 0U);
                BOOST_CHECK(stats.maxWorkspaceRatio <= 1.0);
            }
        }
    }
}

namespace {
    // Requests every x of every small key, as the observed scan would ask them.
    std::vector<HypergeometricProbabilityLookup::HybridAnswerRequest> smallRequests(Parameters::ScanRateType scanrate) {
        std::vector<HypergeometricProbabilityLookup::HybridAnswerRequest> requests;
        for (const auto& key : smallKeys(scanrate)) {
            HypergeometricProbabilityLookup::HybridAnswerRequest request{ key, {} };
            for (int x = 0; x <= 14; ++x) request.counts.push_back(x);
            requests.push_back(request);
        }
        return requests;
    }
}

BOOST_AUTO_TEST_CASE( hybrid_finer_prebuild_builds_exactly_the_levels_requests_would ) {
    // A coarse ladder, so many answers need a finer level. After both prebuilds, reading every answer builds
    // nothing, the answers are bit-identical to on-demand ones, and the same levels were built.
    for (Parameters::ScanRateType scanrate : { Parameters::HIGHRATE, Parameters::LOWRATE, Parameters::HIGHORLOWRATE }) {
        BOOST_TEST_CONTEXT("scanrate=" << scanrate) {
            const auto keys = smallKeys(scanrate);
            HypergeometricProbabilityLookup onDemand, prebuilt;
            for (HypergeometricProbabilityLookup* lookup : { &onDemand, &prebuilt }) {
                lookup->setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
                lookup->setHybridTrimLadder({ 1e-2, 1e-6, 0.0 });
            }
            const std::vector<double> onDemandAnswers = allAnswers(onDemand, keys);
            prebuilt.prebuildHybridDistributions(keys, 4);
            const auto finer = prebuilt.prebuildHybridFinerLevels(smallRequests(scanrate), 4);
            BOOST_CHECK_EQUAL(finer.notStarted, 0U);
            BOOST_CHECK(finer.levelBuilt[1] + finer.levelBuilt[2] > 0U); // the coarse ladder needed finer levels
            BOOST_CHECK_EQUAL(finer.levelBuilt[0], 0U);                    // the first pass built every first level
            const auto before = prebuilt.getHybridStatistics();
            BOOST_CHECK(allAnswers(prebuilt, keys) == onDemandAnswers); // bit for bit
            const auto after = prebuilt.getHybridStatistics();
            const auto reference = onDemand.getHybridStatistics();
            for (size_t level = 0; level < 3; ++level) {
                BOOST_CHECK_EQUAL(after.levelBuilds[level], before.levelBuilds[level]);    // reading built nothing
                BOOST_CHECK_EQUAL(after.levelBuilds[level], reference.levelBuilds[level]); // and the same levels exist
            }
            BOOST_CHECK_EQUAL(after.cacheMisses, 0U);
            BOOST_CHECK_EQUAL(after.prebuilt, before.prebuilt);
        }
    }
}

BOOST_AUTO_TEST_CASE( hybrid_finer_prebuild_builds_first_levels_too_and_stops_when_cancelled ) {
    const auto requests = smallRequests(Parameters::HIGHRATE);
    HypergeometricProbabilityLookup cancelled, alone;
    for (HypergeometricProbabilityLookup* lookup : { &cancelled, &alone }) lookup->setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    const auto stopped = cancelled.prebuildHybridFinerLevels(requests, 4, [] { return true; });
    BOOST_CHECK_EQUAL(stopped.built, 0U);
    BOOST_CHECK(stopped.notStarted > 0U);
    // Without the first-level prebuild, it builds the first levels itself.
    const auto finer = alone.prebuildHybridFinerLevels(requests, 4);
    BOOST_CHECK(finer.levelBuilt[0] > 0U);
    BOOST_CHECK_EQUAL(alone.getHybridStatistics().levelBuilds[0], finer.levelBuilt[0]);
}

BOOST_AUTO_TEST_CASE( hybrid_combined_prebuild_builds_exactly_the_levels_requests_would ) {
    // First and finer levels in one queue: the same levels as on demand, bit-identical answers, nothing left to build.
    for (Parameters::ScanRateType scanrate : { Parameters::HIGHRATE, Parameters::LOWRATE, Parameters::HIGHORLOWRATE }) {
        BOOST_TEST_CONTEXT("scanrate=" << scanrate) {
            const auto keys = smallKeys(scanrate);
            HypergeometricProbabilityLookup onDemand, prebuilt;
            for (HypergeometricProbabilityLookup* lookup : { &onDemand, &prebuilt }) {
                lookup->setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
                lookup->setHybridTrimLadder({ 1e-2, 1e-6, 0.0 });
            }
            const std::vector<double> onDemandAnswers = allAnswers(onDemand, keys);
            HypergeometricProbabilityLookup::HybridPrebuildStatistics finer;
            std::vector<HypergeometricProbabilityLookup::HybridPrebuildProgress> reports;
            const auto statistics = prebuilt.prebuildHybridDistributions(keys, smallRequests(scanrate), 4, std::function<bool()>(),
                [&](const HypergeometricProbabilityLookup::HybridPrebuildProgress& now) { reports.push_back(now); }, &finer);
            BOOST_CHECK_EQUAL(statistics.notStarted, 0U);
            BOOST_CHECK_EQUAL(finer.notStarted, 0U);
            BOOST_CHECK_EQUAL(statistics.built + statistics.alreadyCached + statistics.impossible, keys.size());
            BOOST_CHECK_EQUAL(finer.levelBuilt[0], 0U); // every answer key is among the keys
            BOOST_CHECK(finer.levelBuilt[1] + finer.levelBuilt[2] > 0U);
            BOOST_REQUIRE(!reports.empty());
            BOOST_CHECK(reports.back().finished);
            BOOST_CHECK_EQUAL(reports.back().finerBuilds, finer.built);
            BOOST_CHECK_EQUAL(reports.back().builds, statistics.built + statistics.impossible + finer.built);
            BOOST_CHECK(reports.back().queueEmpty);
            const auto before = prebuilt.getHybridStatistics();
            BOOST_CHECK(allAnswers(prebuilt, keys) == onDemandAnswers); // bit for bit
            const auto after = prebuilt.getHybridStatistics();
            const auto reference = onDemand.getHybridStatistics();
            for (size_t level = 0; level < 3; ++level) {
                BOOST_CHECK_EQUAL(after.levelBuilds[level], before.levelBuilds[level]);
                BOOST_CHECK_EQUAL(after.levelBuilds[level], reference.levelBuilds[level]);
            }
            BOOST_CHECK_EQUAL(after.cacheMisses, 0U);
        }
    }
}

BOOST_AUTO_TEST_CASE( hybrid_combined_prebuild_stops_when_cancelled ) {
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    const auto keys = smallKeys(Parameters::HIGHRATE);
    HypergeometricProbabilityLookup::HybridPrebuildStatistics finer;
    const auto statistics = lookup.prebuildHybridDistributions(keys, smallRequests(Parameters::HIGHRATE), 4, [] { return true; },
                                                               HypergeometricProbabilityLookup::HybridProgressCallback(), &finer);
    BOOST_CHECK_EQUAL(statistics.built, 0U);
    BOOST_CHECK_EQUAL(statistics.notStarted, keys.size());
    BOOST_CHECK_EQUAL(finer.built, 0U);
    BOOST_CHECK(finer.notStarted > 0U);
}

BOOST_AUTO_TEST_CASE( hybrid_recommended_workspace_budget_is_a_quarter_of_memory_at_least_the_default ) {
    const size_t fallback = HypergeometricProbabilityLookup::DEFAULT_HYBRID_WORKSPACE_BUDGET_BYTES;
    const unsigned long long gib = 1ULL << 30;
    BOOST_CHECK_EQUAL(HypergeometricProbabilityLookup::recommendedHybridWorkspaceBudget(0), fallback);       // unknown
    BOOST_CHECK_EQUAL(HypergeometricProbabilityLookup::recommendedHybridWorkspaceBudget(8 * gib), fallback); // small machine
    if (sizeof(size_t) >= 8) {
        BOOST_CHECK_EQUAL(HypergeometricProbabilityLookup::recommendedHybridWorkspaceBudget(32 * gib), static_cast<size_t>(8 * gib));
        BOOST_CHECK_EQUAL(HypergeometricProbabilityLookup::recommendedHybridWorkspaceBudget(512 * gib), static_cast<size_t>(128 * gib));
    } else {
        BOOST_CHECK_EQUAL(HypergeometricProbabilityLookup::recommendedHybridWorkspaceBudget(512 * gib), fallback);
    }
}

BOOST_AUTO_TEST_CASE( hybrid_build_cost_grows_with_finer_cutoffs ) {
    const auto population = makePopulation(SMALL_C, SMALL_CS);
    for (const auto& key : smallKeys(Parameters::HIGHRATE)) {
        const double first = HypergeometricProbabilityLookup::estimateHybridBuildCost(population, key.windowByDay, key.nonSparseByDay, key.sparseCases);
        BOOST_CHECK_EQUAL(first, HypergeometricProbabilityLookup::estimateHybridBuildCost(population, key.windowByDay, key.nonSparseByDay, key.sparseCases, 1e-30));
        double previous = first;
        for (double cutoff : { 1e-80, 1e-200, 0.0 }) {
            const double cost = HypergeometricProbabilityLookup::estimateHybridBuildCost(population, key.windowByDay, key.nonSparseByDay, key.sparseCases, cutoff);
            BOOST_CHECK(std::isfinite(cost));
            BOOST_CHECK(cost >= previous);
            previous = cost;
        }
    }
}

BOOST_AUTO_TEST_CASE( hybrid_prebuild_reports_progress_ending_complete ) {
    // Both prebuilds end with one report marked finished, with every key done.
    const auto keys = smallKeys(Parameters::HIGHRATE);
    HypergeometricProbabilityLookup lookup;
    lookup.setHybridPopulation(makePopulation(SMALL_C, SMALL_CS));
    std::vector<HypergeometricProbabilityLookup::HybridPrebuildProgress> reports, finerReports;
    const auto statistics = lookup.prebuildHybridDistributions(keys, 4, std::function<bool()>(),
        [&](const HypergeometricProbabilityLookup::HybridPrebuildProgress& now) { reports.push_back(now); });
    BOOST_REQUIRE(!reports.empty());
    const auto& last = reports.back();
    BOOST_CHECK(last.finished);
    BOOST_CHECK_EQUAL(std::count_if(reports.begin(), reports.end(), [](const HypergeometricProbabilityLookup::HybridPrebuildProgress& r) { return r.finished; }), 1);
    BOOST_CHECK_EQUAL(last.keysDone, last.keys);
    BOOST_CHECK_EQUAL(last.builds, statistics.built + statistics.impossible);
    BOOST_CHECK_EQUAL(last.fractionDone, 1.0);
    BOOST_CHECK_EQUAL(last.remainingSeconds, 0.0);
    BOOST_CHECK_EQUAL(last.threadsBuilding, 0U);
    for (const auto& report : reports) BOOST_CHECK(report.fractionDone >= 0.0 && report.fractionDone <= 1.0);

    lookup.prebuildHybridFinerLevels(smallRequests(Parameters::HIGHRATE), 4, std::function<bool()>(),
        [&](const HypergeometricProbabilityLookup::HybridPrebuildProgress& now) { finerReports.push_back(now); });
    BOOST_REQUIRE(!finerReports.empty());
    BOOST_CHECK(finerReports.back().finished);
    BOOST_CHECK_EQUAL(finerReports.back().keysDone, finerReports.back().keys);
    BOOST_CHECK_EQUAL(finerReports.back().fractionDone, 1.0);
}

BOOST_AUTO_TEST_CASE( hybrid_workspace_estimate_detects_overflow ) {
    // Margins far beyond any real study: the joint buffer size cannot be represented, which must be reported
    // as overflow rather than wrapping around to a small number that would pass the limit.
    const count_t big = 2000000000;
    HypergeometricProbabilityLookup::HybridPopulationMargins population;
    population.totalByDay.fill(big);
    population.sparseByDay.fill(big / 2);
    population.sparseTotal = big; // inconsistent with the days, but irrelevant to sizing
    Days_t window, nonSparse;
    window.fill(big);
    nonSparse.fill(big / 2);
    BOOST_CHECK(HypergeometricProbabilityLookup::estimateHybridWorkspace(population, window, nonSparse, big / 4).overflow);
}

BOOST_AUTO_TEST_SUITE_END()


