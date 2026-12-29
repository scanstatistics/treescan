
#include <numeric>
#include <boost/tokenizer.hpp>
#include <boost/regex.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <filesystem>
#include <locale>

#include "ScanRunner.h"
#include "UtilityFunctions.h"
#include "FileName.h"
#include "MonteCarloSimFunctor.h"
#include "MCSimJobSource.h"
#include "contractor.h"
#include "Randomization.h"
#include "ParametersPrint.h"
#include "DataFileWriter.h"
#include "DataSource.h"
#include "ResultsFileWriter.h"
#include "AlternativeHypothesisRandomizer.h"
#include "RelativeRiskAdjustment.h"
#include "BernoulliRandomizer.h"
#include "TemporalRandomizer.h"
#include "Toolkit.h"
#include "ParameterFileAccess.h"
#include "ChartGenerator.h"
#include "ZipUtils.h"

/**
 * Calculate one day-of-week-adjusted Mantel--Haenszel
 * odds ratio for a tree-temporal scan conditioned on node and time.
 *
 * For weekday stratum s, construct:
 *
 *                         Inside window      Outside window
 *     Inside branch          a_s                 b_s
 *     Outside branch         c_s                 d_s
 *
 * with:
 *
 *     a_s = cases inside both the candidate branch and candidate window
 *     b_s = cases inside the branch but outside the window
 *     c_s = cases outside the branch but inside the window
 *     d_s = cases outside both the branch and the window
 *
 * The returned common ratio is:
 *
 *                    sum_s (a_s d_s / N_s)
 *     RR_DOW = -----------------------------------
 *                    sum_s (b_s c_s / N_s)
 *
 * where:
 *
 *     N_s = a_s + b_s + c_s + d_s.
 *
 * This is the stratified Mantel--Haenszel common odds ratio. It is the
 * direct stratified extension of TreeScan's node-and-time cross-product
 * measure, which TreeScan labels "relative risk".
 */
double getDayOfWeekAdjustedNodeAndTimeRR(
    const ScanRunner& scanner, int nodeID, DataTimeRange::index_t start_idx, DataTimeRange::index_t end_idx
) {
    constexpr std::size_t kWeekdayStrata = 7U;
    using WeekdayCounts = std::array<double, kWeekdayStrata>;

    /*
     * Candidate-branch marginals by weekday.
     *
     * branch_in_window[s] = a_s
     * branch_all_time[s]  = a_s + b_s
     */
    WeekdayCounts branch_in_window{};
    WeekdayCounts branch_all_time{};

    const auto& nodes = scanner.getNodes();

    if (nodeID < 0 || static_cast<std::size_t>(nodeID) >= nodes.size() || nodes[static_cast<std::size_t>(nodeID)] == nullptr)
        throw prg_error("Invalid nodeID %d", __func__, nodeID);

    const auto* candidate_node = nodes[static_cast<std::size_t>(nodeID)];

    /*
     * A TreeScan cut represents the selected node and its descendants,
     * so use branch cumulative counts for the candidate cluster.
     */
    const auto& branch_cumulative = candidate_node->getBrC_C();
    const std::size_t number_of_times = branch_cumulative.size() - 1U;

    /*
     * Reject an invalid window rather than silently returning a misleading
     * value. The caller may choose a different error-handling convention.
     */
    if (start_idx < 0 || end_idx < start_idx || static_cast<std::size_t>(end_idx) >= number_of_times)
        throw prg_error("Window indexes out of range", __func__);

    /*
     * Iterate through each exact time index once.
     *
     * The weekday stratum follows TreeScan's existing convention:
     *
     *     weekday = zero_based_time_index % 7.
     */
    for (std::size_t t = 0U; t < number_of_times; ++t) {
        const std::size_t weekday = t % kWeekdayStrata;
        const auto time_idx = static_cast<DataTimeRange::index_t>(t);
        // Candidate branch count at this exact time.
        const double branch_cases_t = static_cast<double>(branch_cumulative[t]) - static_cast<double>(branch_cumulative[t + 1U]);
        branch_all_time[weekday] += branch_cases_t;
        if (start_idx <= time_idx && time_idx <= end_idx) // inside cluster window
            branch_in_window[weekday] += branch_cases_t;
    }

    double mh_numerator = 0.0;
    double mh_denominator = 0.0;
    /*
     * Whole-tree marginals by weekday.
     *
     * tree_in_window[s] = a_s + c_s
     * tree_all_time[s]  = N_s
     */
    WeekdayCounts tree_in_window{};
    for (size_t t = static_cast<size_t>(start_idx); t <= static_cast<size_t>(end_idx); ++t)
        tree_in_window[t % 7] += static_cast<double>(scanner.getTotalCasesByTimeInterval()[t]);
    const auto& tree_all_time = scanner.getTotalCasesByDayOfWeek();

    for (std::size_t weekday = 0U; weekday < kWeekdayStrata; ++weekday) {
        const double a = branch_in_window[weekday];
        const double branch_total = branch_all_time[weekday]; // a + b
        const double window_total = tree_in_window[weekday]; // a + c
        const double stratum_total = static_cast<double>(tree_all_time[weekday]); // N_s

        /*
         * A stratum with no cases contributes no information and would
         * otherwise require division by zero.
         */
        if (stratum_total <= 0.0) {
            continue;
        }

        /*
         * Derive the remaining cells of the weekday-specific 2 x 2 table.
         */
        const double b = branch_total - a;
        const double c = window_total - a;
        const double d = stratum_total - branch_total - window_total + a;

        /*
         * With integer counts these cells should be non-negative.
         * A negative value indicates inconsistent marginals, overlapping
         * counting, or use of the wrong count container.
         */
        if (a < 0.0 || b < 0.0 || c < 0.0 || d < 0.0)
            throw prg_error("Negative values found in 2 x 2 cells.", __func__);

        mh_numerator += (a * d) / stratum_total;
        mh_denominator += (b * c) / stratum_total;
    }

    /*
     * Handle zero-denominator cases explicitly.
     *
     * Positive numerator / zero denominator corresponds to an infinite
     * estimated common ratio. A 0/0 result is undefined.
     */
    if (mh_denominator == 0.0) {
        return mh_numerator > 0.0 ? std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN();
    }

    return mh_numerator / mh_denominator;
}




double getExcessCasesFor(const ScanRunner& scanner, int nodeID, int _C, double _N, const MatchedSets& ms, DataTimeRange::index_t _start_idx, DataTimeRange::index_t _end_idx) {
    const Parameters& parameters = scanner.getParameters();
    if (parameters.getModelType() == Parameters::SIGNED_RANK)
        throw prg_error("Cannot calculate excess cases for signed-rank model.", "getExcessCasesFor()");
    double C = static_cast<double>(_C), totalC = static_cast<double>(scanner.getTotalC());
    switch (parameters.getScanType()) {
        case Parameters::TREEONLY: {
            switch (parameters.getConditionalType()) {
                case Parameters::UNCONDITIONAL:
                    if (parameters.getModelType() == Parameters::POISSON)
                        return C - _N;
                    if (parameters.getModelType() == Parameters::BERNOULLI_TREE) {
                        if (parameters.getVariableCaseProbability()) {
                            if (parameters.getSelfControlDesign()) {
                                double rr = getRelativeRiskFor(scanner, nodeID, _C, _N, ms, _start_idx, _end_idx);
                                return rr && rr != std::numeric_limits<double>::infinity() ? _C * (rr - 1.0) / rr : 0.0;
                            }
                            return C - _N;
                        }
                        if (parameters.getSelfControlDesign())
                            return C - scanner.getParameters().getProbability() * (_N - C) / (1.0 - scanner.getParameters().getProbability());
                        return C - _N * scanner.getParameters().getProbability();
                    }
                    throw prg_error("Cannot calculate excess cases: tree-only, unconditonal, model (%d).", "getExcessCases()", parameters.getModelType());
                case Parameters::TOTALCASES:
                    if (parameters.getModelType() == Parameters::POISSON) {
                        if (!(scanner.getTotalN() - _N)) throw prg_error("Program error detected: model=%d, totalN=%lf, n=%lf.", "getExcessCases()", parameters.getModelType(), scanner.getTotalN(), _N);
                        return C - _N * (totalC - C) / (scanner.getTotalN() - _N);
                    }
                    if (parameters.getModelType() == Parameters::BERNOULLI_TREE) {
                        if (!(scanner.getTotalN() - _N)) throw prg_error("Program error detected: model=%d, totalN=%lf, n=%lf.", "getExcessCases()", parameters.getModelType(), scanner.getTotalN(), _N);
                        return C - _N * (totalC - C) / (scanner.getTotalN() - _N);
                    }
                    throw prg_error("Cannot calculate excess cases: tree-only, total-cases, model (%d).", "getExcessCases()", parameters.getModelType());
                default: throw prg_error("Cannot calculate excess cases: tree-only, condition type (%d).", "getExcessCases()", parameters.getConditionalType());
            }
        }
        case Parameters::TIMEONLY: // time-only, conditioned on total cases, is a special case of tree-time, conditioned on the node with only one node
        case Parameters::TREETIME: {
            switch (parameters.getConditionalType()) {
                case Parameters::TOTALCASES: // this option is really only for time-only
                case Parameters::NODE:       // this option is really only for tree-time
                    if (parameters.getModelType() == Parameters::UNIFORM) {
                        if (parameters.isPerformingDayOfWeekAdjustment() || scanner.isCensoredData()) {
                            // Obs - Exp * [ (NodeCases-Obs) / (NodeCases-Exp) ]
                            double exp = getExpectedFor(scanner, nodeID, _C, _N, _start_idx, _end_idx);
                            double NodeCases = static_cast<double>(scanner.getNodes()[nodeID]->getBrC());
                            return C - exp * ((NodeCases - C) / (NodeCases - exp));
                        }
                        if (parameters.isApplyingExclusionTimeRanges()) {
                            double W = static_cast<double>(_end_idx - _start_idx + 1.0) - scanner.getNumExclusionsInWindow(_start_idx, _end_idx);
                            double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                            for (const auto& excluded : parameters.getExclusionTimeRangeSet().getDataTimeRangeSets())
                                T -= excluded.getEnd() - excluded.getStart() + 1;
                            if (!(T - W)) throw prg_error("Program error detected: model=%d, T=%lf, W=%lf.", "getExcessCases()", parameters.getModelType(), T, W);
                            return C - W * (_N - C) / (T - W);
                        }
                        double W = static_cast<double>(_end_idx - _start_idx + 1.0);
                        double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                        if (!(T - W)) throw prg_error("Program error detected: model=%d, T=%lf, W=%lf.", "getExcessCases()", parameters.getModelType(), T, W);
                        return C - W * (_N - C) / (T - W);
                    } if (parameters.getModelType() == Parameters::BERNOULLI_TIME) {
                        double casesInNode = static_cast<double>(scanner.getNodes()[nodeID]->getBrC());
                        double totalInNode = scanner.getNodes()[nodeID]->getBrN();
                        return (totalInNode && (totalInNode - _N)) ? C - _N * (casesInNode - C) / (totalInNode - _N) : 0.0;
                    }
                    throw prg_error("Cannot calculate excess cases: tree-time/time-only, total-cases/node, model (%d).", "getExcessCases()", parameters.getModelType());
                case Parameters::NODEANDTIME: {
					return static_cast<double>(_C) - _N; // observed - expected for node-and-time conditioning
                }
                default: throw prg_error("Cannot calculate excess cases: tree-time/time-only, condition type (%d).", "getExcessCases()", parameters.getConditionalType());
            }
        }
        default: throw prg_error("Unknown scan type (%d).", "getExcessCases()", parameters.getScanType());
    }
}

double getExpectedFor(const ScanRunner& scanner, int nodeID, int _C, double _N, DataTimeRange::index_t _start_idx, DataTimeRange::index_t _end_idx) {
    const Parameters& parameters = scanner.getParameters();
    if (parameters.getModelType() == Parameters::SIGNED_RANK)
        throw prg_error("Cannot calculate expected for signed-rank model.", "getExpectedFor()");
    double totalC = static_cast<double>(scanner.getTotalC());
    switch (parameters.getScanType()) {
        case Parameters::TREEONLY: {
            switch (parameters.getConditionalType()) {
            case Parameters::UNCONDITIONAL:
                if (parameters.getModelType() == Parameters::POISSON)
                    return _N;
                if (parameters.getModelType() == Parameters::BERNOULLI_TREE) {
                    if (scanner.getParameters().getVariableCaseProbability())
                        return _N;
                    return _N * scanner.getParameters().getProbability();
                }
                throw prg_error("Cannot determine expected cases: tree-only, unconditonal, model (%d).", "getExpected()", parameters.getModelType());
            case Parameters::TOTALCASES:
                if (parameters.getModelType() == Parameters::POISSON)
                    return _N * totalC / scanner.getTotalN();
                if (parameters.getModelType() == Parameters::BERNOULLI_TREE)
                    return _N * (scanner.getTotalC() / scanner.getTotalN());
                throw prg_error("Cannot determine expected cases: tree-only, total-cases, model (%d).", "getExpected()", parameters.getModelType());
            default: throw prg_error("Cannot determine expected cases: tree-only, condition type (%d).", "getExpected()", parameters.getConditionalType());
            }
        }
        case Parameters::TREETIME: {
            switch (parameters.getConditionalType()) {
                case Parameters::NODE:
                    if (parameters.getModelType() == Parameters::UNIFORM) {
                        if (parameters.isPerformingDayOfWeekAdjustment() || scanner.isCensoredData()) {
                            return _N;
                        } else if (parameters.isApplyingExclusionTimeRanges()) {
                            DataTimeRange::index_t W = _end_idx - _start_idx + 1 - scanner.getNumExclusionsInWindow(_start_idx, _end_idx);
                            double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                            for (const auto& excluded : parameters.getExclusionTimeRangeSet().getDataTimeRangeSets())
                                T -= excluded.getEnd() - excluded.getStart() + 1;
                            return _N * static_cast<double>(W) / T;
                        } else {
                            /** (N*W/T)
                                N = number of cases in the node, through the whole time period (below, all 0604 cases)
                                W = number of days in the temporal cluster (below, 11-6=5)
                                T = number of days for which cases were recorded (e.g. D=56 if a 1-56 time interval was used) */
                            double W = static_cast<double>(_end_idx - _start_idx + 1.0);
                            double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                            return _N * W / T;
                        }
                    } else if (parameters.getModelType() == Parameters::BERNOULLI_TIME) {
                        double cases = static_cast<double>(static_cast<double>(scanner.getNodes()[nodeID]->getBrC()));
                        double total = scanner.getNodes()[nodeID]->getBrN();
                        return total ? cases / total * _N : 0.0;
                    }
                    throw prg_error("Cannot determine expected cases: tree-time, total-cases, model (%d).", "getExpected()", parameters.getModelType());
                case Parameters::NODEANDTIME:
                    if (parameters.getModelType() == Parameters::MODEL_NOT_APPLICABLE)
                        return _N;
                    throw prg_error("Cannot determine expected cases: tree-time, node-time, model (%d).", "getExpected()", parameters.getModelType());
                default: throw prg_error("Cannot determine expected cases: tree-time, condition type (%d).", "getExpected()", parameters.getConditionalType());
            }
        }
        case Parameters::TIMEONLY: { // time-only, conditioned on total cases, is a special case of tree-time, conditioned on the node with only one node
            switch (parameters.getConditionalType()) {
                case Parameters::TOTALCASES:
                    if (parameters.getModelType() == Parameters::UNIFORM) {
                        if (parameters.isPerformingDayOfWeekAdjustment() || scanner.isCensoredData()) {
                            return _N;
                        } else if (parameters.isApplyingExclusionTimeRanges()) {
                            DataTimeRange::index_t W = _end_idx - _start_idx + 1 - scanner.getNumExclusionsInWindow(_start_idx, _end_idx);
                            double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                            for (const auto& excluded : parameters.getExclusionTimeRangeSet().getDataTimeRangeSets())
                                T -= excluded.getEnd() - excluded.getStart() + 1;
                            return _N * static_cast<double>(W) / T;
                        } else {
                            /** (N*W/T)
                                N = number of cases in the node, through the whole time period (below, all 0604 cases)
                                W = number of days in the temporal cluster (below, 11-6=5)
                                T = number of days for which cases were recorded (e.g. D=56 if a 1-56 time interval was used) */
                            double W = static_cast<double>(_end_idx - _start_idx + 1.0);
                            double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                            return _N * W / T;
                        }
                    } else if (parameters.getModelType() == Parameters::BERNOULLI_TIME) {
                        double cases = static_cast<double>(static_cast<double>(scanner.getNodes()[nodeID]->getBrC()));
                        double total = scanner.getNodes()[nodeID]->getBrN();
                        return total ? cases / total * _N : 0.0;
                    }
                    throw prg_error("Cannot determine expected cases: tree-time, total-cases, model (%d).", "getExpected()", parameters.getModelType());
                default: throw prg_error("Cannot determine expected cases: tree-time, condition type (%d).", "getExpected()", parameters.getConditionalType());
            }
       }
       default: throw prg_error("Unknown scan type (%d).", "getExpected()", parameters.getScanType());
    }
}

/** Calculates the attributable risk per person for cut. */
double getAttributableRiskFor(const ScanRunner& scanner, int nodeID, int _C, double _N, const MatchedSets& ms, DataTimeRange::index_t _start_idx, DataTimeRange::index_t _end_idx) {
    const Parameters& parameters = scanner.getParameters();
    if (parameters.getModelType() == Parameters::SIGNED_RANK)
        throw prg_error("Cannot calculate attributable risk for signed-rank model.", "getAttributableRiskFor()");
    double C = static_cast<double>(_C);
    switch (parameters.getScanType()) {
        case Parameters::TREEONLY: {
            switch (parameters.getConditionalType()) {
                case Parameters::UNCONDITIONAL:
                case Parameters::TOTALCASES: return getExcessCasesFor(scanner, nodeID, _C, _N, ms, _start_idx, _end_idx) / static_cast<double>(parameters.getAttributableRiskExposed());
                default: throw prg_error("Cannot calculate attributable risk: tree-only, condition type (%d).", "getAttributableRiskFor()", parameters.getConditionalType());
            }
        }
        case Parameters::TIMEONLY: // time-only, conditioned on total cases, is a special case of tree-time, conditioned on the node with only one node
        case Parameters::TREETIME: {
            switch (parameters.getConditionalType()) {
                case Parameters::TOTALCASES: // this option is really only for time-only
                case Parameters::NODE:       // this option is really only for tree-time
                    return getExcessCasesFor(scanner, nodeID, _C, _N, ms, _start_idx, _end_idx) / static_cast<double>(parameters.getAttributableRiskExposed());
                case Parameters::NODEANDTIME: {
                    double exp = getExpectedFor(scanner, nodeID, _C, _N, _start_idx, _end_idx);
                    double NodeCases = static_cast<double>(scanner.getNodes()[nodeID]->getBrC());
                    // O/Eout = (NodeCases – CasesInWindow) / (NodeCases-  - Expected)
                    double o_eout = (NodeCases - C) / (NodeCases - exp);
                    // EHA = Expected * O/Eout
                    double eha = exp * o_eout;
                    // RR = CasesInWindow / EHA
                    //double rr = C / eha;
                    // EC = CasesInWindow – EHA 
                    double ec = C - eha;
                    return ec / static_cast<double>(parameters.getAttributableRiskExposed());
                }
                default: throw prg_error("Cannot calculate excess cases: tree-time/time-only, condition type (%d).", "getAttributableRiskFor()", parameters.getConditionalType());
            }
        }
        default: throw prg_error("Unknown scan type (%d).", "getAttributableRiskFor()", parameters.getScanType());
    }
}

/** Returns cut's relative risk. See user guide for formula explanation. */
double getRelativeRiskFor(const ScanRunner& scanner, int nodeID, int _C, double _N, const MatchedSets& ms, DataTimeRange::index_t _start_idx, DataTimeRange::index_t _end_idx) {
    const Parameters& parameters = scanner.getParameters();
    if (parameters.getModelType() == Parameters::SIGNED_RANK)
        throw prg_error("Cannot calculate relative risk for signed-rank model.", "getRelativeRisk()");
    double relative_risk = 0;
    double C = static_cast<double>(_C), totalC = static_cast<double>(scanner.getTotalC());
    switch (parameters.getScanType()) {
    case Parameters::TREEONLY: {
        switch (parameters.getConditionalType()) {
        case Parameters::UNCONDITIONAL:
            if (parameters.getModelType() == Parameters::POISSON) {
                relative_risk = C / _N;
                return relative_risk ? relative_risk : std::numeric_limits<double>::infinity();
            }
            if (parameters.getModelType() == Parameters::BERNOULLI_TREE) {
                if (parameters.getVariableCaseProbability()) {
                    if (parameters.getSelfControlDesign()) {
                        relative_risk = getRelativeRiskFor(scanner, nodeID, _C, ms, 0.00001);
                        return relative_risk;
                    } else
                        relative_risk = C / _N;
                } else {
                    if (parameters.getSelfControlDesign())
                        relative_risk = (C / parameters.getProbability()) / ((_N - C) / (1.0 - parameters.getProbability()));
                    else
                        relative_risk = C / (_N * parameters.getProbability());
                }
                return relative_risk ? relative_risk : std::numeric_limits<double>::infinity();
            }
            throw prg_error("Cannot calculate relative risk: tree-only, unconditonal, model (%d).", "getRelativeRisk()", parameters.getModelType());
        case Parameters::TOTALCASES:
            if (parameters.getModelType() == Parameters::POISSON) {
                double NN = scanner.getTotalN() - _N;
                if (!NN) throw prg_error("Program error detected: model=%d, totalN=%lf, n=%lf.", "getRelativeRisk()", parameters.getModelType(), scanner.getTotalN(), _N);
                double CC = totalC - C;
                relative_risk = CC ? (C / _N) / (CC / NN) : 0;
                return relative_risk ? relative_risk : std::numeric_limits<double>::infinity();
            }
            if (parameters.getModelType() == Parameters::BERNOULLI_TREE) {
                double NN = scanner.getTotalN() - _N;
                if (!NN) throw prg_error("Program error detected: model=%d, totalN=%lf, n=%lf.", "getRelativeRisk()", parameters.getModelType(), scanner.getTotalN(), _N);
                double CC = totalC - C;
                relative_risk = CC ? (C / _N) / (CC / NN) : 0;
                return relative_risk ? relative_risk : std::numeric_limits<double>::infinity();
            }
            throw prg_error("Cannot calculate relative risk: tree-only, total-cases, model (%d).", "getRelativeRisk()", parameters.getModelType());
        default: throw prg_error("Cannot calculate relative risk: tree-only, condition type (%d).", "getRelativeRisk()", parameters.getConditionalType());
        }
    }
    case Parameters::TIMEONLY: // time-only, conditioned on total cases, is a special case of tree-time, conditioned on the node with only one node
    case Parameters::TREETIME: {
        switch (parameters.getConditionalType()) {
        case Parameters::TOTALCASES: // this option is really only for time-only
        case Parameters::NODE:       // this option is really only for tree-time
            if (parameters.getModelType() == Parameters::UNIFORM) {
                if (parameters.isPerformingDayOfWeekAdjustment() || scanner.isCensoredData()) {
                    // (Obs/Exp) / [ (NodeCases-Obs) / (NodeCases-Exp) ]
                    double exp = getExpectedFor(scanner, nodeID, _C, _N, _start_idx, _end_idx);
                    double NodeCases = static_cast<double>(scanner.getNodes()[nodeID]->getBrC());
                    if (C == NodeCases)
                        relative_risk = std::numeric_limits<double>::infinity();
                    else
                        relative_risk = (C / exp) / ((NodeCases - C) / (NodeCases - exp));
                    return relative_risk ? relative_risk : std::numeric_limits<double>::infinity();
                }
                if (parameters.isApplyingExclusionTimeRanges()) {
                    DataTimeRange::index_t W = _end_idx - _start_idx + 1 - scanner.getNumExclusionsInWindow(_start_idx, _end_idx);
                    double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                    for (const auto& excluded : parameters.getExclusionTimeRangeSet().getDataTimeRangeSets())
                        T -= excluded.getEnd() - excluded.getStart() + 1;
                    double CC = _N - static_cast<double>(_C);
                    relative_risk = (CC && (T - W)) ? (static_cast<double>(_C) / W) / (CC / (T - W)) : 0.0;
                    return relative_risk ? relative_risk : std::numeric_limits<double>::infinity();
                }
                double W = static_cast<double>(_end_idx - _start_idx + 1.0);
                double T = static_cast<double>(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
                if (!(T - W)) throw prg_error("Program error detected: model=%d, T=%lf, W=%lf.", "getRelativeRisk()", parameters.getModelType(), T, W);
                double CC = _N - static_cast<double>(_C);
                relative_risk = CC ? (static_cast<double>(_C) / W) / (CC / (T - W)) : 0.0;
                return relative_risk ? relative_risk : std::numeric_limits<double>::infinity();
            } else if (parameters.getModelType() == Parameters::BERNOULLI_TIME) {
                double casesInNode = static_cast<double>(scanner.getNodes()[nodeID]->getBrC());
                // when all cases are inside cluster, relative risk goes to infinity
                if (casesInNode == static_cast<double>(_C)) return std::numeric_limits<double>::infinity();
                double totalInNode = scanner.getNodes()[nodeID]->getBrN();
                // RR = (c / n) / ((C - c) / (N - n))
                if (_N && totalInNode - _N && ((casesInNode - _C) / (totalInNode - _N)))
                    return (_C / _N) / ((casesInNode - _C) / (totalInNode - _N));
                return 0.0;
            }
            throw prg_error("Cannot calculate excess cases: tree-time/time-only, total-cases/node, model (%d).", "getRelativeRisk()", parameters.getModelType());
        case Parameters::NODEANDTIME: {
            if (parameters.isPerformingDayOfWeekAdjustment())
                return getDayOfWeekAdjustedNodeAndTimeRR(scanner, nodeID, _start_idx, _end_idx);
            else {
                /** c = cases in detected cluster
                    C = total cases in the whole tree
                    C(n)=total cases in the cluster node, summed over the whole study time period
                    C(t)=total cases in the cluster time window, summed over all the nodes
                    Let E2 = (C(n)-c)*(C(t)-c) / (C-C(n)-C(t)+c) -- this is an alternative method for calculating expected counts
                    RR = c/E2 */
                double Cn = static_cast<double>(scanner.getNodes()[nodeID]->getBrC());
                double Ct = scanner.get_node_n_time_total_cases(_start_idx, _end_idx);
                double denominator = totalC - Cn - Ct + C;
                if (denominator == 0.0) // This will never happen when looking for clusters with high rates.
                    return std::numeric_limits<double>::quiet_NaN();
                double e2 = (Cn - C) * (Ct - C) / denominator;
                if (e2 == 0.0) // C == 0.0 will never happen when looking for clusters with high rates.
                    return C == 0.0 ? std::numeric_limits<double>::quiet_NaN() : std::numeric_limits<double>::infinity(); // This will happen now and then.
                return C / e2;
            }
        }
        default: throw prg_error("Cannot calculate excess cases: tree-time/time-only, condition type (%d).", "getRelativeRisk()", parameters.getConditionalType());
        }
    }
    default: throw prg_error("Unknown scan type (%d).", "getRelativeRisk()", parameters.getScanType());
    }
}

/** Iterative calculation of relative risk for variable case probability Bernoulli with self control design. */
double getRelativeRiskFor(const ScanRunner& scanner, int nodeID, int _C, const MatchedSets& matchedsets, double converge) {
    // check base conditions
    if (_C == static_cast<int>(matchedsets.get().size()))
        return std::numeric_limits<double>::infinity();
    if (_C == 0)
        return 0.0;
    auto calcExpected = [&matchedsets](double RR) {
        double e = 0.0;
        for (auto pi : matchedsets.get()) {
            e += 1.0 / (1.0 + ((1.0 - pi)/pi)/RR );
        }
        return e;
    };
    // Find the relative risk RR such that E(RR)=c
    double R2 = 0.0, R1 = 1.0, c = _C, RR = 0.0;
    double ER1 = calcExpected(R1);
    if (c > ER1) { // high rate
        R2 = 2.0;
    } else if (c < ER1) { // low rate
        R2 = 0.1;
        while (calcExpected(R2) > c) {
            R2 = R2 / 10.0;
        }
    } else return 0.0;
    double a, b, ER2 = calcExpected(R2);
    unsigned int iterations = 1, maxiterations = 30;
    while (std::abs(ER1 - ER2) > converge && iterations < maxiterations) {
        a = (ER2 - ER1 * R2 / R1) / (1.0 - R2 / R1);
        b = (ER1 - a) / R1;
        RR = (c - a) / b; // next candidate for the relative risk
        R1 = R2; R2 = RR;
        ER1 = calcExpected(R1); ER2 = calcExpected(R2);
        ++iterations;
    }
    if (iterations >= maxiterations)
        throw prg_error("Unable to calculate relative risk for node '%s' since convergence did not occur after %u iterations.\n", 
            "getRelativeRiskFor()", iterations
        );
    return RR;
}

/** Returns the attributable risk as formatted string. */
std::string & AttributableRiskAsString(double ar, std::string& s) {
    std::stringstream ss;
    if (ar >= 0.001) {
        ss << getRoundAsString(ar * 1000.0, s, 1, true).c_str() << " per 1,000";
    } else {
        ss << getRoundAsString(ar * 1000000.0, s, 1, true).c_str() << " per 1,000,000";
    }
    s = ss.str().c_str();
    return s;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////

/** Calculates the attributable risk per person for cut. */
double CutStructure::getAttributableRisk(const ScanRunner& scanner) const {
    if (scanner.getParameters().getIsVariableBerounlli(true)) {// Specialize for this situation.
        double excess = getExcessCases(scanner);
        return excess / static_cast<double>(scanner.getParameters().getAttributableRiskExposed());
    }
    return getAttributableRiskFor(scanner, _ID, _C, _N, _matched_sets, _start_idx, _end_idx);
}

/** Returns the attributable risk as formatted string. */
std::string & CutStructure::getAttributableRiskAsString(const ScanRunner& scanner, std::string& s) const {
    std::stringstream ss;
    double ar = getAttributableRisk(scanner);
    if (ar >= 0.001) {
        ss << getRoundAsString(ar * 1000.0, s, 1, true).c_str() << " per 1,000";
    } else {
        ss << getRoundAsString(ar * 1000000.0, s, 1, true).c_str() << " per 1,000,000";
    }
    s = ss.str().c_str();
    return s;
}

/** Calculates the excess number of cases. See user guide for formula explanation. */
double CutStructure::getExcessCases(const ScanRunner& scanner) const {
    // The relative risk calculation is a iterative process in this situation, so use cached value here.
    if (scanner.getParameters().getIsVariableBerounlli(true)) {
        double rr = getRelativeRisk(scanner);
        return rr && rr != std::numeric_limits<double>::infinity() ? _C * (rr - 1.0) / rr : 0.0;
    }
    return getExcessCasesFor(scanner, _ID, _C, _N, _matched_sets, _start_idx, _end_idx);
}

/** Returns cut's expected count. See user guide for formula explanation. */
double CutStructure::getExpected(const ScanRunner& scanner) const {
    return getExpectedFor(scanner, _ID, _C, _N, _start_idx, _end_idx);
}

/* Returns nodes parent(s) as csv list. */
std::string& CutStructure::getParentIndentifiers(const ScanRunner& scanner, std::string& parents, bool asIdentifier) const {
    std::stringstream buffer;
    const NodeStructure * node = scanner.getNodes().at(getID());
    for (auto itr = node->getParents().begin(); itr != node->getParents().end(); ++itr)
        buffer << (itr != node->getParents().begin() ? "," : "") << (asIdentifier ? itr->first->getIdentifier() : itr->first->getOutputLabel());
    parents = buffer.str();
    return parents;
}

/** Returns the cuts p-value - taking into account it's rank and possible early termination. */
double CutStructure::getPValue(const ScanRunner& scanner) const {
    const auto& parameters = scanner.getParameters();
    const auto& sim_vars = scanner.getSimulationVariables();
    // If early terminated, return p-value in the contact of actual number of simulations performed.
    if (parameters.getTerminateSimulationsEarly() && sim_vars.get_sim_count() < parameters.getNumReplicationsRequested()) {
        if (_report_order == 1) // report most likely p-value
            return static_cast<double>(parameters.getExecuteEarlyTermThreshold()) / static_cast<double>(sim_vars.get_sim_count());
        return static_cast<double>(_rank - 1) / static_cast<double>(sim_vars.get_sim_count());
    }
    return (double)_rank / (parameters.getNumReplicationsRequested() + 1);
}

/** Returns cut's relative risk. See user guide for formula explanation. */
double CutStructure::getRelativeRisk(const ScanRunner& scanner) const {
    // The relative risk calculation is a iterative process in this situation, so use short cut here.
    if (!_relative_risk) _relative_risk = getRelativeRiskFor(scanner, _ID, _C, _N, _matched_sets, _start_idx, _end_idx);
    return *_relative_risk;
}

/* Returns whether cut is high or low rate. */
Parameters::ScanRateType CutStructure::getRate(const ScanRunner& scanner) const {
    switch (scanner.getParameters().getScanRateType()) {
    case Parameters::LOWRATE:
    case Parameters::HIGHRATE:
        return scanner.getParameters().getScanRateType();
    default:
    case Parameters::HIGHORLOWRATE:
        if (scanner.getParameters().getModelType() == Parameters::SIGNED_RANK) {
            auto proportions = getAverage(getSampleSiteData());
            return proportions.second < proportions.first ? Parameters::LOWRATE : Parameters::HIGHRATE;
        }
        return static_cast<double>(getC()) > getExpected(scanner) ? Parameters::HIGHRATE : Parameters::LOWRATE;
    };
}

////////////////////////// NodeStructure //////////////////////////////////////

/* Adds sample site data to node, skipping add and returning false when data already exists for sample site. */
bool NodeStructure::addSampleSiteData(size_t ssIdx, double baseline_proportion, double current_proportion) {
    if (_sample_site_data.find(ssIdx) != _sample_site_data.end())
        return false;
    _sample_site_data.emplace(ssIdx, SampleSiteData(baseline_proportion, current_proportion));
    return true;
}

/** Returns whether branch array is sparse in cases within stop and end interval indexes.
    Branch array is assumed to be cumulative.
 */
bool NodeStructure::isSparseDataBy(int start, int end, const CountContainer_t& branchC) {
    if (start > end || end > branchC.size() || branchC.empty()) throw prg_error("Illegal parameters passed.", __func__);
    // sparse is indicated by there being any cases on the branch and fewer historical cases than threshold.
    return branchC.front() > 0 && isSparseCount(branchC[start] - branchC[end]);
}

////////////////////////// SequentialStatistic ///////////////////////////////

const char * SequentialStatistic::_file_suffix = "_sequential";
const char * SequentialStatistic::_accumulated_case_ext = ".casedata";
const char * SequentialStatistic::_accumulated_control_ext = ".controldata";
const char * SequentialStatistic::_accumulated_sim_ext = ".simulationdata";
const char * SequentialStatistic::_settings_ext = ".xml";
const char * SequentialStatistic::_period = ".";
const char * SequentialStatistic::_period_replace = "-period-";

std::string SequentialStatistic::getAlphaSpentToDateStr(const std::string &output_filename) {
    std::string filename, buffer;
    getDerivedFilename(output_filename, _file_suffix, _settings_ext, filename);
    using boost::property_tree::ptree;
    ptree pt;

    if (!validateFileAccess(filename))
        return "";

    read_xml(filename, pt);

    // Read alpha spendings from last looks.
    return pt.get<std::string>("accumulation.alpha-spending", "0.0");
}

double SequentialStatistic::getAlphaSpentToDate(const std::string &output_filename) {
    // Read alpha spendings from last looks.
    std::string buffer = getAlphaSpentToDateStr(output_filename);
    if (buffer.empty()) return 0.0;
    std::vector<double> spending;
    csv_string_to_typelist<double>(buffer.c_str(), spending);
    return std::accumulate(spending.begin(), spending.end(), 0.0);
}

SequentialStatistic::SequentialStatistic(const Parameters& parameters, const ScanRunner & scanner) : _parameters(parameters), _scanner(scanner) {
    std::string buffer1, buffer2;
    // Expected filenames are derived from output filename.
    getDerivedFilename(_parameters.getOutputFileName(), _file_suffix, _accumulated_case_ext, _counts_filename);
	if (_parameters.isSequentialScanBernoulli())
		getDerivedFilename(_parameters.getOutputFileName(), _file_suffix, _accumulated_control_ext, _controls_filename);
    getDerivedFilename(_parameters.getOutputFileName(), _file_suffix, _accumulated_sim_ext, _simulations_filename);
    GetTemporaryFilename(_write_simulations_filename, _parameters.getOutputFileName().c_str());
    getDerivedFilename(_parameters.getOutputFileName(), _file_suffix, _settings_ext, _settings_filename);
    // If case file doesn't exist yet, this is the first look of sequential statistic.
    _look_idx = validateFileAccess(_counts_filename) == true ? 2 : 1; // store look count in settings?
    parameters.setCurrentLook(_look_idx);
    // Get alpha spending for this look via user parameter setting.
    _alpha_spending = _parameters.getSequentialAlphaSpending();
    if (!isFirstLook()) {
		scanner.getPrint().Printf("Reading sequential scan data from cache files ...\n", BasePrint::P_STDOUT);
        readSettings(_settings_filename);
        parameters.setCurrentLook(_look_idx);
        // Read the look index.
        _alpha_spending += _statistic_parameters.getSequentialAlphaSpending();
        if (_parameters.getNumReplicationsRequested() != _statistic_parameters.getNumReplicationsRequested())
            throw resolvable_error("Error: Number of replications requested (%u) does match setting in previous sequential scan (%u).",
                                   _parameters.getNumReplicationsRequested(), 
                                   _statistic_parameters.getNumReplicationsRequested());
        if (_parameters.isSequentialScanBernoulli() && _parameters.getProbability() != _statistic_parameters.getProbability())
            throw resolvable_error("Error: Event probability requested (%s) does match setting in previous sequential scan (%s).",
                                    AbtractParameterFileAccess::AsString(buffer1, _parameters.getProbabilityRatio()).c_str(),
                                    AbtractParameterFileAccess::AsString(buffer2, _statistic_parameters.getProbabilityRatio()).c_str());
        if (_parameters.getRestrictTreeLevels() != _statistic_parameters.getRestrictTreeLevels())
            throw resolvable_error("Error: Restricted tree levels (requested=%s) does match setting in previous sequential scan (requested=%s).",
                                   (_parameters.getRestrictTreeLevels() ? "y" : "n"),
                                   (_statistic_parameters.getRestrictTreeLevels() ? "y" : "n"));
        if (_parameters.getRestrictTreeLevels() && _parameters.getRestrictedTreeLevels() != _statistic_parameters.getRestrictedTreeLevels()) {
            typelist_csv_string<unsigned int>(_parameters.getRestrictedTreeLevels(), buffer1);
            typelist_csv_string<unsigned int>(_statistic_parameters.getRestrictedTreeLevels(), buffer2);
            throw resolvable_error("Error: Restricted tree levels (%s) does match setting in previous sequential scan (%s).", buffer1.c_str(), buffer2.c_str());
        }
        if (_parameters.getSequentialAlphaOverall() != _statistic_parameters.getSequentialAlphaOverall())
            throw resolvable_error("Error: Alpha overall specified for sequential analysis (%s) does match setting in previous alpha overall (%s).",
                AbtractParameterFileAccess::AsString(buffer1, _parameters.getSequentialAlphaOverall()).c_str(),
                AbtractParameterFileAccess::AsString(buffer2, _statistic_parameters.getSequentialAlphaOverall()).c_str());
        if (getTreeHash(buffer1) != _tree_hash)
            throw resolvable_error("Error: The tree file and/or cut file are not the same as prior sequential scan(s). The tree structure must remain the same for each look.");
        if (_parameters.getScanType() != _statistic_parameters.getScanType())
            throw resolvable_error("Error: The scan type (%d) does match setting in previous sequential scan (%d).",
                (int)_parameters.getScanType(), (int)_statistic_parameters.getScanType()
            );
        if (_parameters.getModelType() != _statistic_parameters.getModelType())
            throw resolvable_error("Error: The probability model type (%d) does match setting in previous sequential scan (%d).",
                (int)_parameters.getModelType(), (int)_statistic_parameters.getModelType()
            );
        if (_parameters.getConditionalType() != _statistic_parameters.getConditionalType())
            throw resolvable_error("Error: The condition type type (%d) does match setting in previous sequential scan (%d).",
                (int)_parameters.getConditionalType(), (int)_statistic_parameters.getConditionalType()
            );
        if (_parameters.getScanRateType() != _statistic_parameters.getScanRateType())
            throw resolvable_error("Error: The scan rate (%d) does match setting in previous sequential scan (%d).",
                (int)_parameters.getScanRateType(), (int)_statistic_parameters.getScanRateType()
            );
        if (_parameters.getDataOnlyOnLeaves() != _statistic_parameters.getDataOnlyOnLeaves())
            throw resolvable_error("Error: The data on leaves only setting (%s) does match setting in previous sequential scan (%s).",
                (_parameters.getDataOnlyOnLeaves() ? "y" : "n"), (_statistic_parameters.getDataOnlyOnLeaves() ? "y" : "n")
            );
        if (_parameters.getScanRateType() != Parameters::LOWRATE && _parameters.getMinimumHighRateNodeCases() != _statistic_parameters.getMinimumHighRateNodeCases())
            throw resolvable_error("Error: The minimum high rates cases setting (%u) does match setting in previous sequential scan (%u).",
                _parameters.getMinimumHighRateNodeCases(), _statistic_parameters.getMinimumHighRateNodeCases()
            );
        // Calculate the size of _llr_sims based upon this looks alpha spending.
        for (boost::dynamic_bitset<>::size_type i = 0; i < _alpha_simulations.size(); ++i) {
            // Test whether simulation was marked in last look as being within previous alpha spending.
            if (_alpha_simulations.test(i))
                // Once a simulation is marked, it remains marked. So add to list with max double as LLR.
                _llr_sims.push_back(std::make_pair(std::numeric_limits<double>::max(), static_cast<unsigned int>(i) + 1));
        }
    }
    _alpha_simulations.resize(_parameters.getNumReplicationsRequested());
    size_t alpha_spending_size = static_cast<size_t>(ceil(static_cast<double>(_parameters.getNumReplicationsRequested() + 1) * _alpha_spending));
    _llr_sims.resize(alpha_spending_size, std::make_pair(0,0));
    _alpha_spendings.push_back(_parameters.getSequentialAlphaSpending());
    // Now rename primary results file to include look number.
    remove(_parameters.getOutputFileName().c_str()); // remove the initial parameter filename, which might have been created during parameters validation
    const_cast<Parameters&>(_parameters).setOutputFileName(getDerivedFilename(_parameters.getOutputFileName(), printString(buffer1, "_look%u", _look_idx), "", buffer2).c_str());
}

bool SequentialStatistic::addSimulationLLR(double llr, unsigned int simIdx) {
    // Skip this simulation if already marked in previous look. This llr is already in _llr_sims but assigned as max double.
    if (isMarkedSimulation(simIdx))
        return true;

    // Attempt to insert current simulation llr into top ranking while maintaining the alpha spending limit.
    llr_sim_t add_llr_sim(llr, simIdx);
    llr_sim_container_t::iterator itr = std::upper_bound(_llr_sims.begin(), _llr_sims.end(), add_llr_sim, compare_llr_sim_t());
    if (itr != _llr_sims.end()) {
        _llr_sims.insert(itr, add_llr_sim);
        _llr_sims.pop_back();
        return true;
    } return false;
}

std::string& SequentialStatistic::keyEscapeXML(std::string& key, const std::string& to, const std::string& from) const {
	boost::replace_all(key, from, to);
	return key;
}

/** Creates a hash of the structure -- does not include data. */
std::string & SequentialStatistic::getTreeHash(std::string& treehash) const {
    md5 hash;
    md5::digest_type digest;
    std::stringstream identifiers;
    std::string buffer;

    ScanRunner::NodeStructureContainer_t::const_iterator itr = _scanner.getNodes().begin(), itrend = _scanner.getNodes().end();
    for (; itr != itrend; ++itr) {
        identifiers.str("");
        const NodeStructure& node = *(*itr);
        identifiers << "n:" <<node.getIdentifier() << ":c" << node.getCutType();
        for (size_t i = 0; i < node.getChildren().size(); ++i) {
            const NodeStructure& child = *(node.getChildren()[i]);
            identifiers << "n:" << child.getIdentifier() << ":c" << child.getCutType();
        }
        buffer = identifiers.str();
        lowerString(buffer);
        hash.process_bytes(buffer.data(), buffer.size());
    }
    hash.get_digest(digest);    
    treehash = toString(digest);
    return treehash;
}

void SequentialStatistic::readSettings(const std::string &filename) {
    using boost::property_tree::ptree;
    ptree pt;
    std::string buffer;

    // Read configuration file into tree.
    read_xml(filename, pt);

    // Read parameters section and store in _statistic_parameters class variable.
    _statistic_parameters.setNumReplications(static_cast<unsigned int>(pt.get<unsigned int>("parameters.replications", _parameters.getNumReplicationsRequested())));
    if (_parameters.isSequentialScanBernoulli())
		_statistic_parameters.setProbabilityRatio(
			Parameters::ratio_t(
                pt.get<std::string>("parameters.event-probability-numerator", _parameters.getProbabilityRatio().first),
                pt.get<std::string>("parameters.event-probability-denominator", _parameters.getProbabilityRatio().second)
            )
        );
    _statistic_parameters.setScanType((Parameters::ScanType)pt.get<unsigned int>("parameters.scan-type", static_cast<unsigned int>(_parameters.getScanType())));
    _statistic_parameters.setModelType((Parameters::ModelType)pt.get<unsigned int>("parameters.probability-model-type", static_cast<unsigned int>(_parameters.getModelType())));
    _statistic_parameters.setConditionalType((Parameters::ConditionalType)pt.get<unsigned int>("parameters.conditional-type", static_cast<unsigned int>(_parameters.getConditionalType())));
    _statistic_parameters.setScanRateType((Parameters::ScanRateType)pt.get<unsigned int>("parameters.scan-rate", static_cast<unsigned int>(Parameters::HIGHRATE)));
    _statistic_parameters.setDataOnlyOnLeaves(pt.get<bool>("parameters.data-leaves-only", _parameters.getDataOnlyOnLeaves()));
    _statistic_parameters.setMinimumHighRateNodeCases(pt.get<unsigned int>("parameters.minimum-high-rate-cases", _parameters.getMinimumHighRateNodeCases()));
    _statistic_parameters.setRestrictTreeLevels(pt.get<bool>("parameters.restrict-tree-levels", false));
    buffer = pt.get<std::string>("parameters.restricted-tree-levels", "");
    Parameters::RestrictTreeLevels_t restricted_tree_levels;
    csv_string_to_typelist<unsigned int>(buffer.c_str(), restricted_tree_levels);
    _statistic_parameters.setRestrictedTreeLevels(restricted_tree_levels);
    _statistic_parameters.setSequentialAlphaOverall(static_cast<double>(pt.get<double>("parameters.sequential-alpha-overall", _parameters.getSequentialAlphaOverall())));
    _tree_hash = pt.get<std::string>("parameters.tree-hash", "");

    // Read alpha spendings from last looks.
    buffer = pt.get<std::string>("accumulation.alpha-spending", "0.0");
    csv_string_to_typelist<double>(buffer.c_str(), _alpha_spendings);
    _statistic_parameters.setSequentialAlphaSpending(std::accumulate(_alpha_spendings.begin(), _alpha_spendings.end(), 0.0));

    // better determination of look iteration through alpha spending collection
    _look_idx = static_cast<unsigned int>(_alpha_spendings.size()) + 1;

    // Read collection of simulation indexes that were in alpha spending from previous looks and store in class variable.
    std::vector<unsigned int> indexes;
    buffer = pt.get<std::string>("accumulation.alpha-simulations", "");
    csv_string_to_typelist<unsigned int>(buffer.c_str(), indexes);
    _alpha_simulations.resize(_parameters.getNumReplicationsRequested());
    for (std::vector<unsigned int>::const_iterator itr = indexes.begin(); itr != indexes.end(); ++itr)
        _alpha_simulations.set(*itr - 1);

    // Read collection of cuts that signalled in previous looks and store in class variable.
    ptree & cuts = pt.get_child("accumulation.signalled-cuts");
    for (ptree::iterator it = cuts.begin(); it != cuts.end(); ++it) {
		buffer = it->first;
        ScanRunner::Index_t index = _scanner.getNodeIndex(keyEscapeXML(buffer, _period, _period_replace));
        if (!index.first)
            throw resolvable_error("Unknown node identifier in sequential configuration file: '%s'", buffer.c_str());
        _cuts_signaled.insert(std::make_pair(static_cast<unsigned int>(index.second), it->second.get_value<unsigned int>()));
    }
}

void SequentialStatistic::writeSettings(const std::string &filename) {
    using boost::property_tree::ptree;
    ptree pt;
    std::string buffer;
    std::stringstream streambuffer;

    // Write parameter settings.
    pt.put("parameters.replications", _parameters.getNumReplicationsRequested());
	if (_parameters.isSequentialScanBernoulli()) {
		pt.put("parameters.event-probability-numerator", _parameters.getProbabilityRatio().first);
		pt.put("parameters.event-probability-denominator", _parameters.getProbabilityRatio().second);
	}
    pt.put("parameters.scan-type", static_cast<unsigned int>(_parameters.getScanType()));
    pt.put("parameters.probability-model-type", static_cast<unsigned int>(_parameters.getModelType()));
    pt.put("parameters.conditional-type", static_cast<unsigned int>(_parameters.getConditionalType()));
    pt.put("parameters.scan-rate", static_cast<unsigned int>(_parameters.getScanRateType()));
    pt.put("parameters.data-leaves-only", _parameters.getDataOnlyOnLeaves());
    pt.put("parameters.minimum-high-rate-cases", _parameters.getMinimumHighRateNodeCases());
    pt.put("parameters.restrict-tree-levels", _parameters.getRestrictTreeLevels());
    typelist_csv_string<unsigned int>(_parameters.getRestrictedTreeLevels(), buffer);
    pt.put("parameters.restricted-tree-levels", buffer);
    streambuffer << _parameters.getSequentialAlphaOverall();
    pt.put("parameters.sequential-alpha-overall", streambuffer.str().c_str());
    if (_tree_hash.size() == 0) getTreeHash(_tree_hash);
    pt.put("parameters.tree-hash", _tree_hash);

    // Write alpha spending for all looks.
    typelist_csv_string<double>(_alpha_spendings, buffer);
    pt.put("accumulation.alpha-spending", buffer);

    // Write simulation indexes that were in alpha spending for this and previous looks.
    std::vector<size_t> indexes;
    for (size_t t = 0; t < _alpha_simulations.size(); ++t) if (_alpha_simulations.test(t)) indexes.push_back(t + 1);
    typelist_csv_string<size_t>(indexes, buffer);
    pt.put("accumulation.alpha-simulations", buffer);

    // Write collection of cuts that signalled in this and previous looks.
    ptree signalled_cuts_node;
    for (signalled_cuts_container_t::iterator itr=_cuts_signaled.begin(); itr != _cuts_signaled.end(); ++itr) {
        buffer = _scanner.getNodes().at(itr->first)->getIdentifier().c_str();
		keyEscapeXML(buffer, _period_replace, _period);
        signalled_cuts_node.put(buffer, itr->second);
    }
    pt.add_child("accumulation.signalled-cuts", signalled_cuts_node);

    // Write to xml file.
    write_xml(filename, pt, std::locale(), boost::property_tree::xml_parser::xml_writer_settings<boost::property_tree::ptree::key_type>('\t', 1));
}

void SequentialStatistic::write(const std::string &casefilename, const std::string &controlfilename) {
    _alpha_simulations.reset();
    for (llr_sim_container_t::iterator itr=_llr_sims.begin(); itr != _llr_sims.end(); ++itr) {
        if (itr->second == 0)
            break;
        _alpha_simulations.set(itr->second - 1);
    }

    writeSettings(_settings_filename);
    // add case data to case file accumulation.
    std::string delimiter(","), groupby("\"");
    if (_parameters.getModelType() == Parameters::POISSON) {
        // When conditioning on the total cases, the population (expected) have been conditioned based on totals in the look.
        // We're preserving that conditioned data during this write to the accumulated cases.
        std::ofstream accumulated_cases(_counts_filename.c_str(), std::ios_base::trunc | std::ios_base::binary);
        int cases; double population; size_t index;
        for (auto node : _scanner.getNodes()) {
            cases = node->refIntC_C().front();
            population = node->refIntN_C().front();
            if (cases || population) {
                index = node->getIdentifier().find(groupby.front());
                if (index != std::string::npos) accumulated_cases << groupby;
                accumulated_cases << node->getIdentifier();
                if (index != std::string::npos) accumulated_cases << groupby;
                accumulated_cases << delimiter << cases << delimiter << std::fixed << std::setprecision(12) << population << accumulated_cases.widen('\n');
            }
        }
        accumulated_cases.close();
    } else if (_parameters.getModelType() == Parameters::BERNOULLI_TREE) {
		// add control file to control accumulation.
        std::ofstream accumulated_cases(_counts_filename.c_str(), std::ios_base::trunc | std::ios_base::binary);
		std::ofstream accumulated_controls(_controls_filename.c_str(), std::ios_base::trunc | std::ios_base::binary);
        int cases, controls; size_t index;
        for (auto node : _scanner.getNodes()) {
            cases = node->refIntC_C().front();
            controls = static_cast<int>(node->refIntN_C().front()) - cases;
            index = node->getIdentifier().find(groupby.front());
            if (cases) {
                if (index != std::string::npos) accumulated_cases << groupby;
                accumulated_cases << node->getIdentifier();
                if (index != std::string::npos) accumulated_cases << groupby;
                accumulated_cases << delimiter << cases << accumulated_cases.widen('\n');
            }
            if (controls) {
                if (index != std::string::npos) accumulated_controls << groupby;
                accumulated_controls << node->getIdentifier();
                if (index != std::string::npos) accumulated_controls << groupby;
                accumulated_controls << delimiter << controls << accumulated_controls.widen('\n');
            }
        }
        accumulated_cases.close();
        accumulated_controls.close();
	}
    // Overwrite the current simulation data cache file.
    std::filesystem::remove(_simulations_filename.c_str()); // delete current
    std::filesystem::rename(_write_simulations_filename, _simulations_filename); // rename temp file
    // Compress the simulation data cache file into archive.
    std::filesystem::remove(getSimulationDataArchiveName());
    addZip(getSimulationDataArchiveName(), _simulations_filename, false);
    std::filesystem::remove(_simulations_filename.c_str()); // delete the file that was just added to zip
}

////////////////////////// ScanRunner ////////////////////////////////////////

/** Constructor */
ScanRunner::ScanRunner(const Parameters& parameters, BasePrint& print) : 
    _print(print), _TotalC(0), _TotalControls(0), _TotalN(0), _parameters(parameters), _has_multi_parent_nodes(false),
    _censored_data(false), _has_node_descriptions(false), _num_censored_cases(0), _avg_censor_time(0),
    _num_cases_excluded(0), _num_controls_excluded(0){
    // TODO: Eventually this will need refactoring once we implement multiple data time ranges.
    DataTimeRange min_max = Parameters::isTemporalScanType(_parameters.getScanType()) ? _parameters.getDataTimeRangeSet().getMinMax() : DataTimeRange(0,0);
    // translate to ensure zero based additive
    _zero_translation_additive = (min_max.getStart() <= 0) ? std::abs(min_max.getStart()) : min_max.getStart() * -1;

    if (parameters.isPerformingDayOfWeekAdjustment()) {
        _day_of_week_indexes.resize(7);
        size_t daysInDataTimeRange = _parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets() + 1;
        for (size_t idx=0; idx < daysInDataTimeRange; ++idx) {
            _day_of_week_indexes[idx % 7].push_back(static_cast<unsigned int>(idx));
        }
    }
    // Potentially force censored execution.
    _censored_data = parameters.isForcedCensoredAlgorithm();
    // Determine the minimum numbers of cases in a branch as a short cut when evaluating a node.
    switch (_parameters.getScanRateType()) {
        case Parameters::LOWRATE: _node_evaluation_minimum = _parameters.getMinimumLowRateNodeCases(); break;
        case Parameters::HIGHORLOWRATE: _node_evaluation_minimum = std::min(_parameters.getMinimumLowRateNodeCases(), parameters.getMinimumHighRateNodeCases()); break;
        case Parameters::HIGHRATE: _node_evaluation_minimum = _parameters.getMinimumHighRateNodeCases(); break;
        default: throw prg_error("Unknown scan rate type'%d'.", "ScanRunner()", _parameters.getScanRateType());
    }
    // If applying window exclusions with the uniform time model, compile set of window indexes which are excluded.
    if (_parameters.isApplyingExclusionTimeRanges() && _parameters.getModelType() == Parameters::UNIFORM) {
        _window_exclusions.resize(parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets());
        for (const auto& excluded : _parameters.getExclusionTimeRangeSet().getDataTimeRangeSets()) {
            for (auto i = excluded.getStart(); i <= excluded.getEnd(); ++i) {
                //_window_exclusions.emplace(i + _zero_translation_additive);
				_window_exclusions.set(i + _zero_translation_additive);
            }
        }
    }
}

std::shared_ptr<AbstractWindowLength> ScanRunner::getNewWindowLength() const {
    if (isCensoredData() && _parameters.isApplyingRiskWindowRestrictionCensored())
        return std::shared_ptr<AbstractWindowLength>(new CensoredRiskPercentageWindowLength(_parameters, 
                                                                                              static_cast<int>(_parameters.getMinimumWindowLength()) - 1, 
                                                                                              static_cast<int>(_parameters.getMaximumWindowInTimeUnits()) - 1, 
                                                                                              _zero_translation_additive,
                                                                                              _parameters.getRiskWindowAltCensorDenominator()
                                                                                             ));
    if (_parameters.isApplyingRiskWindowRestriction())
        return std::shared_ptr<AbstractWindowLength>(new RiskPercentageWindowLength(_parameters, static_cast<int>(_parameters.getMinimumWindowLength()) - 1, static_cast<int>(_parameters.getMaximumWindowInTimeUnits()) - 1, _zero_translation_additive));
    return std::shared_ptr<AbstractWindowLength>(new WindowLength(_parameters, static_cast<int>(_parameters.getMinimumWindowLength()) - 1, static_cast<int>(_parameters.getMaximumWindowInTimeUnits()) - 1));
}

/** Returns the number if window indexes in range which are excluded. */
unsigned int ScanRunner::getNumExclusionsInWindow(DataTimeRange::index_t start, DataTimeRange::index_t end) const {
	unsigned int count = 0;
    for (DataTimeRange::index_t idx = start; idx <= end; ++idx) {
        if (_window_exclusions.test(idx))
            ++count;
    }
    return count;
}


/** Adds cases and measure through the tree from each node through the tree to all its parents, and so on, to all its ancestors as well.
    If a node is a decendant to an ancestor in more than one way, the cases and measure is only added once to that ancestor. */
unsigned int ScanRunner::addCN_C(const NodeStructure& sourceNode, NodeStructure& destinationNode, boost::dynamic_bitset<>& ancestor_nodes) {
    unsigned int source_count=(sourceNode.getID() == destinationNode.getID() ? 1 : 0);

    // Test corresponding bit set to see if destination node already includes data from the source node. Sets it if wasn't previously.
    if (_has_multi_parent_nodes && ancestor_nodes.test_set(destinationNode.getID())) {
        //printf("'%s' already has data from '%s'\n", destinationNode.getIdentifier().c_str(), sourceNode.getIdentifier().c_str());
        return source_count;
    }

    // add source node's data to destination nodes branch totals
    if (_parameters.getModelType() == Parameters::SIGNED_RANK)
        destinationNode.addSampleSiteDataToBranch(sourceNode.getSampleSiteData());
    else {
        std::transform(sourceNode.getIntC_C().begin(), sourceNode.getIntC_C().end(), destinationNode.refBrC_C().begin(), destinationNode.refBrC_C().begin(), std::plus<NodeStructure::count_t>());
        std::transform(sourceNode.getIntN_C().begin(), sourceNode.getIntN_C().end(), destinationNode.refBrN_C().begin(), destinationNode.refBrN_C().begin(), std::plus<NodeStructure::expected_t>());
        std::transform(sourceNode.getIntN_Seq_New_C().begin(), sourceNode.getIntN_Seq_New_C().end(), destinationNode.refBrN_Seq_New_C().begin(), destinationNode.refBrN_Seq_New_C().begin(), std::plus<NodeStructure::expected_t>());
        destinationNode.setMinCensoredBr(std::min(sourceNode.getMinCensoredBr(), destinationNode.getMinCensoredBr()));

    }

    // continue walking up the tree
    for (auto& parent: destinationNode.getParents())
        source_count += addCN_C(sourceNode, *(parent.first), ancestor_nodes);
    return source_count;
}

/** Adds one direct node's hybrid margins to destinationNode and all of its ancestors - the same walk as addCN_C,
    so a node reached through more than one parent is still counted once in each ancestor. */
void ScanRunner::addHybridMargins(const HypergeometricProbabilityLookup::CountByDay_t& nonSparseByDay, NodeStructure::count_t sparseCases,
                                  NodeStructure& destinationNode, boost::dynamic_bitset<>& ancestor_nodes) {
    if (_has_multi_parent_nodes && ancestor_nodes.test_set(destinationNode.getID())) return;
    auto& branchByDay = destinationNode.refHybridNonSparseByDay();
    for (size_t d = 0; d < branchByDay.size(); ++d) branchByDay[d] += nonSparseByDay[d];
    destinationNode.refHybridSparseCases() += sparseCases;
    for (auto& parent : destinationNode.getParents())
        addHybridMargins(nonSparseByDay, sparseCases, *(parent.first), ancestor_nodes);
}

/** Computes the fixed margins of the hybrid day-of-week hypergeometric analysis, in which only non-sparse nodes keep
    their weekday counts under randomization. Must run while the case arrays are still non-cumulative and after the
    branch totals (addCN_C) exist.

    Population: C_d (all cases by weekday), C^S_d (sparse cases by weekday) and N_S (all sparse cases), given to the
    probability lookup. Branch: A_bd (non-sparse cases by weekday) and B_b (sparse cases) on every node, summed over
    each direct node in the branch once. Nothing here depends on simulated data. */
bool ScanRunner::setupHybridDayOfWeekMargins() {
    for (auto node : _Nodes) {
        node->refHybridNonSparseByDay().fill(0);
        node->refHybridSparseCases() = 0;
    }
    if (!(_parameters.isHypergeometric() && _parameters.isPerformingDayOfWeekAdjustment()))
        return true;

    HypergeometricProbabilityLookup::HybridPopulationMargins population;
    unsigned int sparseNodes = 0;
    boost::dynamic_bitset<> ancestor_nodes(_has_multi_parent_nodes ? _Nodes.size() : 0);
    for (auto node : _Nodes) {
        HypergeometricProbabilityLookup::CountByDay_t nonSparseByDay = { 0, 0, 0, 0, 0, 0, 0 };
        NodeStructure::count_t sparseCases = 0;
        const auto& cases = node->getIntC_C(); // direct, non-cumulative cases by time interval
        for (size_t t = 0; t < cases.size(); ++t) {
            const size_t d = t % nonSparseByDay.size();
            population.totalByDay[d] += cases[t];
            if (node->isSparseData()) {
                population.sparseByDay[d] += cases[t];
                sparseCases += cases[t];
            } else
                nonSparseByDay[d] += cases[t];
        }
        if (node->isSparseData()) ++sparseNodes;
        population.sparseTotal += sparseCases;
        if (sparseCases == 0 && std::all_of(nonSparseByDay.begin(), nonSparseByDay.end(), [](NodeStructure::count_t c) { return c == 0; }))
            continue;
        ancestor_nodes.reset();
        addHybridMargins(nonSparseByDay, sparseCases, *node, ancestor_nodes);
    }

    // Every branch's margins must account for exactly its cases: sum_d A_bd + B_b == branch total.
    for (auto node : _Nodes) {
        const auto& nonSparseByDay = node->getHybridNonSparseByDay();
        NodeStructure::count_t marginTotal = std::accumulate(nonSparseByDay.begin(), nonSparseByDay.end(), node->getHybridSparseCases());
        NodeStructure::count_t branchTotal = std::accumulate(node->getBrC_C().begin(), node->getBrC_C().end(), static_cast<NodeStructure::count_t>(0));
        if (marginTotal != branchTotal)
            throw prg_error("Hybrid margins of node '%s' total %d but the branch has %d cases.", "setupHybridDayOfWeekMargins()",
                            node->getIdentifier().c_str(), marginTotal, branchTotal);
    }
    if (std::accumulate(population.totalByDay.begin(), population.totalByDay.end(), static_cast<NodeStructure::count_t>(0)) != _TotalC ||
        std::accumulate(population.sparseByDay.begin(), population.sparseByDay.end(), static_cast<NodeStructure::count_t>(0)) != population.sparseTotal)
        throw prg_error("Hybrid population margins do not total the study cases.", "setupHybridDayOfWeekMargins()");

    _hypergeometric_probability_lookup.setHybridPopulation(population);
    // Workspace for the mixed builds: a quarter of physical memory, at least 4 GiB (1 GiB on 32-bit builds).
    // TREESCAN_HYBRID_WORKSPACE_MB sets it directly, for testing.
    size_t budget = HypergeometricProbabilityLookup::recommendedHybridWorkspaceBudget(GetPhysicalMemoryBytes());
    if (const char* setting = std::getenv("TREESCAN_HYBRID_WORKSPACE_MB")) {
        const double megabytes = std::atof(setting);
        if (megabytes > 0.0 && megabytes * 1048576.0 < static_cast<double>(std::numeric_limits<size_t>::max()))
            budget = static_cast<size_t>(megabytes * 1048576.0);
    }
    _hypergeometric_probability_lookup.setHybridWorkspaceBudget(budget);
    if (population.anySparse()) {
        _print.Printf("Day-of-week adjustment applied to non-sparse nodes only: %u sparse nodes hold %d of %d cases.\n",
                      BasePrint::P_STDOUT, sparseNodes, population.sparseTotal, _TotalC);
        // Combination cuts whose children share a descendant would count that descendant's cases twice, which the
        // hybrid probability cannot represent. Such configurations are rejected rather than scored incorrectly.
        if (_has_multi_parent_nodes && !checkHybridCutChildrenDisjoint())
            return false;
    }
    return true;
}

/** Returns false, after reporting the first offending node, if any node evaluated with an ORDINAL, PAIRS or TRIPLETS
    cut has two children whose branches share a descendant with cases. Only possible when nodes have multiple parents. */
bool ScanRunner::checkHybridCutChildrenDisjoint() const {
    std::vector<size_t> parentStamp(_Nodes.size(), 0), childStamp(_Nodes.size(), 0), ownerChild(_Nodes.size(), 0);
    size_t parentGeneration = 0, childGeneration = 0;
    std::vector<const NodeStructure*> stack;
    for (auto node : _Nodes) {
        if (node->getChildren().size() < 2 || node->getCutType() == Parameters::SIMPLE) continue;
        ++parentGeneration;
        for (size_t c = 0; c < node->getChildren().size(); ++c) {
            ++childGeneration;
            stack.assign(1, node->getChildren()[c]);
            while (!stack.empty()) {
                const NodeStructure* current = stack.back();
                stack.pop_back();
                const size_t id = static_cast<size_t>(current->getID());
                if (childStamp[id] == childGeneration) continue; // already reached from this child by another path
                childStamp[id] = childGeneration;
                if (parentStamp[id] == parentGeneration) {
                    // Reached from an earlier child as well. Only cases matter - a shared node without direct cases
                    // double counts nothing, and its descendants are checked in turn.
                    if (std::accumulate(current->getIntC_C().begin(), current->getIntC_C().end(), static_cast<NodeStructure::count_t>(0)) > 0) {
                        _print.Printf(
                            "Error: Node '%s' is evaluated with a combination cut, but its children '%s' and '%s' both contain node '%s'.\n"
                            "       The day-of-week adjustment with sparse nodes cannot count that node's cases twice in one cluster.\n"
                            "       Use the simple cut for node '%s', or a tree in which these children do not share descendants.\n",
                            BasePrint::P_ERROR, node->getIdentifier().c_str(), node->getChildren()[ownerChild[id]]->getIdentifier().c_str(),
                            node->getChildren()[c]->getIdentifier().c_str(), current->getIdentifier().c_str(), node->getIdentifier().c_str()
                        );
                        return false;
                    }
                } else {
                    parentStamp[id] = parentGeneration;
                    ownerChild[id] = c;
                }
                for (auto child : current->getChildren()) stack.push_back(child);
            }
        }
    }
    return true;
}

/** Returns historal data temporal index for a prospective scan. */
int ScanRunner::getHistoricalTemporalIndex() const {
    DataTimeRange startWindow(
        temporalStartRange().getStart() + _zero_translation_additive, temporalStartRange().getEnd() + _zero_translation_additive
    ),
    endWindow(
        temporalEndRange().getStart() + _zero_translation_additive, temporalEndRange().getEnd() + _zero_translation_additive
    );

    std::shared_ptr<AbstractWindowLength> window(getNewWindowLength());
    int  iWindowStart, iMinWindowStart;
    int iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
    window->windowstart(startWindow, endWindow.getStart(), iMinWindowStart, iWindowStart);

    return iMinWindowStart;
}

/** Returns pair<bool,size_t> - first value indicates node existence, second is index into class vector _Nodes. */
ScanRunner::Index_t ScanRunner::getNodeIndex(const std::string& identifier) const {
    std::unique_ptr<NodeStructure> node(new NodeStructure(identifier));
    auto itr = std::lower_bound(_Nodes.begin(), _Nodes.end(), node.get(), CompareNodeStructureByIdentifier());
    if (itr != _Nodes.end() && (*itr)->getIdentifier() == node.get()->getIdentifier()) {
        size_t tt = std::distance(_Nodes.begin(), itr);
        // sanity check
        if (tt != static_cast<size_t>((*itr)->getID()))
            throw prg_error("Calculated index (%u) does not match node ID (%u).", "RelativeRiskAdjustmentHandler::getAsProbabilities()", tt, (*itr)->getID());
        return std::make_pair(true, std::distance(_Nodes.begin(), itr));
    } else
        return std::make_pair(false, 0);
}

/** Returns tree statistics information. */
const TreeStatistics& ScanRunner::getTreeStatistics() const {
    if (_tree_statistics.get()) return *_tree_statistics.get();
    _tree_statistics.reset(new TreeStatistics());
    _tree_statistics->_num_nodes = static_cast<unsigned int>(_Nodes.size());
    NodeStructureContainer_t::const_iterator itr=_Nodes.begin();
    for (; itr != _Nodes.end(); ++itr) {
        const NodeStructure& node = *(*itr);
        if (node.getChildren().empty()) 
            ++_tree_statistics->_num_leaf;
        else
            ++_tree_statistics->_num_parent;
        if (node.getParents().empty()) ++_tree_statistics->_num_root;
        unsigned int level = node.getLevel();
        if (_tree_statistics->_nodes_per_level.find(level) == _tree_statistics->_nodes_per_level.end())
            _tree_statistics->_nodes_per_level.insert(std::make_pair(level, static_cast<unsigned int>(1)));
        else
            _tree_statistics->_nodes_per_level[level] += static_cast<unsigned int>(1);
        // record number of nodes evaluated per restrictions, node and tree level
        if (node.isEvaluated())
            ++_tree_statistics->_num_nodes_evaluated;
    }
    _tree_statistics->_levels_included.resize(_tree_statistics->_nodes_per_level.size(), true);
    _tree_statistics->_levels_excluded.resize(_tree_statistics->_nodes_per_level.size(), false);
    if (_parameters.getRestrictTreeLevels()) {
        for (auto& level : _parameters.getRestrictedTreeLevels()) {
            _tree_statistics->_levels_included.set(level - 1, false);
            _tree_statistics->_levels_excluded.set(level - 1, true);
        }
    }

    return *_tree_statistics.get();
}

/** Returns true if NodeStructure is evaluated in scanning processing. */
bool ScanRunner::isEvaluated(const NodeStructure& node) const {
    // If the node branch does not have the minimum number of cases in branch, it is not evaluated.
    if (_parameters.getModelType() == Parameters::SIGNED_RANK && node.getLevel() == 1)
        return false; // skip root nodes for signed rank
    if (_parameters.getModelType() != Parameters::SIGNED_RANK && static_cast<unsigned int>(node.getBrC()) < _node_evaluation_minimum)
        return false; // skip nodes with insufficient cases in branch
    return node.isEvaluated();
}

/** Read the relative risks file
    -- unlike other input files of system, records read from relative risks
       file are applied directly to the measure structure, just post calculation
       of measure and prior to temporal adjustments and making cumulative. */
bool ScanRunner::readRelativeRisksAdjustments(const std::string& srcfilename, RiskAdjustmentsContainer_t& rrAdjustments, bool consolidate) {
    _print.Printf("Reading alternative hypothesis file ...\n", BasePrint::P_STDOUT);

    bool bValid=true, bEmpty=true;
    ScanRunner::Index_t nodeIndex;
    const long nodeIdIdx=0, 
        uAdjustmentIndex = _parameters.getScanType() != Parameters::TIMEONLY ? 1 : 0, 
        startidx = _parameters.getScanType() != Parameters::TIMEONLY ? 2 : 1, 
        endidx = _parameters.getScanType() != Parameters::TIMEONLY ? 3 : 2;
    boost::dynamic_bitset<> nodeSet;
    std::unique_ptr<DataSource> dataSource(DataSource::getNewDataSourceObject(srcfilename, _parameters.getInputSource(Parameters::POWER_EVALUATIONS_FILE)));
    bool testMultipleNodeRecords(_parameters.getModelType() == Parameters::BERNOULLI_TREE);
    std::string nodeId("all"), filename("alternative hypothesis");
    std::string time_columnname(_parameters.getDatePrecisionType() == DataTimeRange::GENERIC ? "day since incidence" : "occurance date");

    // if unconditional/conditional Bernoulli, limit this file to a single entry for each node
    if (testMultipleNodeRecords)
        nodeSet.resize(_Nodes.size());

    // start with one collection of adjustments
    rrAdjustments.clear();
    rrAdjustments.push_back(RiskAdjustments_t(new RelativeRiskAdjustmentHandler()));
    RiskAdjustments_t adjustments = rrAdjustments.front();
    while (dataSource->readRecord()) {
        // if not consolidating adjustments, then we'll use blank record as trigger to create new adjustment collection
        if (!consolidate && dataSource->detectBlankRecordFlag()) {
            if (adjustments->get().size()) { // create new collection of adjustments
                rrAdjustments.push_back(RiskAdjustments_t(new RelativeRiskAdjustmentHandler()));
                adjustments = rrAdjustments.back();
                nodeSet.reset();
            }
            dataSource->clearBlankRecordFlag();
        }
        bEmpty=false;
        // read node identifier
        if (_parameters.getScanType() != Parameters::TIMEONLY) {
            nodeId = dataSource->getValueAt(nodeIdIdx);
            if (lowerString(nodeId) != "all") {
                nodeIndex = getNodeIndex(dataSource->getValueAt(nodeIdIdx));
                if (!nodeIndex.first) {
                    bValid = false;
                    _print.Printf("Error: Record %ld in alternative hypothesis file references unknown node (%s).\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), dataSource->getValueAt(nodeIdIdx).c_str());
                    continue;
                }
            }
        }
        // read alternative hypothesis value
        double alternative_hypothesis;
        if (dataSource->getValueAt(uAdjustmentIndex).size() < 1) {
            _print.Printf("Error: Record %ld of alternative hypothesis file missing %s.\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(),
                          _parameters.getModelType() == Parameters::BERNOULLI_TREE ? "event probability" : "relative risk");
            bValid = false;
            continue;
        }
        if (_parameters.getModelType() == Parameters::BERNOULLI_TREE) {
            if (!string_to_numeric_type<double>(dataSource->getValueAt(uAdjustmentIndex).c_str(), alternative_hypothesis) || alternative_hypothesis < 0.0 || alternative_hypothesis > 1.0) {
                bValid = false;
                _print.Printf("Error: Record %ld in alternative hypothesis file references an invalid case probability for node '%s'.\n"
                              "The event probability must be a numeric value between zero and one (inclusive).\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), dataSource->getValueAt(nodeIdIdx).c_str());
                continue;
            } else if (_parameters.getConditionalType() == Parameters::UNCONDITIONAL && alternative_hypothesis < _parameters.getProbability()) {
                _print.Printf("%s: Record %ld in alternative hypothesis file references a case probability of %g, which is less than standard case probability of %g.\n",
                              BasePrint::P_READERROR, (_parameters.getConditionalType() == Parameters::UNCONDITIONAL ? "Warning" : "Error"),
                              dataSource->getCurrentRecordIndex(), alternative_hypothesis, _parameters.getProbability());
                bValid &= _parameters.getConditionalType() == Parameters::UNCONDITIONAL;
            }
        } else {
            if (!string_to_numeric_type<double>(dataSource->getValueAt(uAdjustmentIndex).c_str(), alternative_hypothesis) || alternative_hypothesis < 0) {
                bValid = false;
                _print.Printf("Error: Record %ld in alternative hypothesis file references an invalid relative risk for node '%s'.\n"
                              "The relative risk must be a numeric value greater than or equal to zero.\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), dataSource->getValueAt(nodeIdIdx).c_str());
                continue;
            }
        }
        DataTimeRange::index_t start=0, end=0;
        if (_parameters.getScanType() == Parameters::TIMEONLY || _parameters.getScanType() == Parameters::TREETIME) {
            if (!readDateColumn(*dataSource, startidx, start, filename, time_columnname)) {
                bValid = false;
                continue;
            }
            if (_parameters.getDataTimeRangeSet().getDataTimeRangeIndex(start).first == false) {
                bValid = false;
                _print.Printf("Error: Record %ld in alternative hypothesis file references an invalid start range index for node '%s'.\n"
                              "Value must be within the defined data time range.", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), dataSource->getValueAt(nodeIdIdx).c_str());
                continue;
            }
            if (!readDateColumn(*dataSource, endidx, end, filename, time_columnname)) {
                bValid = false;
                continue;
            }
            if (_parameters.getDataTimeRangeSet().getDataTimeRangeIndex(end).first == false) {
                bValid = false;
                _print.Printf("Error: Record %ld in alternative hypothesis file references an invalid end range index for node '%s'.\n"
                              "Value must be within the defined data time range.", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), dataSource->getValueAt(nodeIdIdx).c_str());
                continue;
            }
            // translate index to zero index
            start = start + _zero_translation_additive;
            end = end + _zero_translation_additive;
        }

        size_t iNumWords = dataSource->getNumValues();
        if (iNumWords > static_cast<size_t>(_parameters.getScanType() == Parameters::TREEONLY ? 2 : 4)) {
            _print.Printf("Error: Record %i of alternative hypothesis file contains extra columns of data.\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex());
            bValid = false;
            continue;
        }
        size_t nodeIdx = (nodeId == "all" ? 0 : nodeIndex.second);
        size_t nodeIdxStop = (nodeId == "all" ? _Nodes.size() : nodeIndex.second + 1);
        for (; nodeIdx < nodeIdxStop; ++nodeIdx) {
            if (testMultipleNodeRecords) {
                if (nodeSet.test(nodeIdx)) {
                    _print.Printf("Error: Multiple records specified for node '%s' in alternative hypothesis file. Each node is limited to one entry.\n", BasePrint::P_READERROR, getNodes()[nodeIdx]->getIdentifier().c_str());
                    bValid = false;
                    continue;
                } else {
                    nodeSet.set(nodeIdx);
                }
            }
            adjustments->add(nodeIdx, alternative_hypothesis, start, end);
        }
    }

    // if invalid at this point then read encountered problems with data format,
    // inform user of section to refer to in user guide for assistance
    if (!bValid)
      _print.Printf("Please see the 'Alternative Hypothesis File' section in the user guide for help.\n", BasePrint::P_ERROR);
    // print indication if file contained no data
    else if (bEmpty) {
      _print.Printf("Error: Alternative hypothesis file contains no data.\n", BasePrint::P_ERROR);
      bValid = false;
    } else {
        // safety check - remove any collections that have no adjustments
        for (RiskAdjustmentsContainer_t::iterator itr=rrAdjustments.begin(); itr != rrAdjustments.end(); ++itr) {
            if (itr->get()->get().size() == 0) itr = rrAdjustments.erase(itr);
        }
    }
    return bValid;
}

/** Reads count, control and population data from passed file. */
bool ScanRunner::readCounts(const std::string& srcfilename, bool sequence_new_data) {
    // Special Case: We won't actually read the counts file in this situation but define the total from user specificied value.
    if (_parameters.getScanType() == Parameters::TIMEONLY && _parameters.getConditionalType() == Parameters::TOTALCASES && 
        _parameters.getPerformPowerEvaluations() && _parameters.getPowerEvaluationType() == Parameters::PE_ONLY_SPECIFIED_CASES) {
        _Nodes.front()->refIntC_C().front() = _parameters.getPowerEvaluationTotalCases();
        return true;
    }

    if (!sequence_new_data)
        _print.Printf("Reading count data from prior analyses ...\n", BasePrint::P_STDOUT);
    else
        _print.Printf("Reading count file ...\n", BasePrint::P_STDOUT);
    bool readSuccess=true, countDateWarningDisplayed = false, censorDateWarningDisplayed = false;
    double population = 0;
    int count = 0, controls = 0, daysSinceIncidence = 0, censortime = 0;
    long identifierIdx = _parameters.getScanType() == Parameters::TIMEONLY ? -1 : 0;
    long countIdx = _parameters.getScanType() == Parameters::TIMEONLY ? 0 : 1;
    DataTimeRange::index_t censortimetotal = 0;
    std::string filename("count"), time_columnname(_parameters.getDatePrecisionType() == DataTimeRange::GENERIC ? "day since incidence" : "occurance date");
    // Determine the InputSource for this count file. Typically we just want that defined through the Parameters, but when we're
    // reading accumulated case data in a sequentual scan, the format of the stored data is fixed as CSV.
    Parameters::InputSource csvSource(CSV, FieldMapContainer_t());
    std::unique_ptr<DataSource> dataSource(DataSource::getNewDataSourceObject(
        srcfilename, (_parameters.isSequentialScanTreeOnly() && !sequence_new_data ? &csvSource : _parameters.getInputSource(Parameters::COUNT_FILE))
    ));

    /** In TreeScan version 2.0, we switched to a separate control data file and removed the control column from counts file.
       But to keep backwards compatibility, expect controls in count file if user has not specified a control file with a 
       tree-only scan (not including sequential). */
    bool bernoulliExpectingControl = _parameters.getControlFileName().empty();

    // Determine number of expected columns based on user settings.
    std::string col_id("<identifier>"), col_count("<count>"), col_pop("<population>"), col_controls("<controls>"), 
        col_time("<time>"), col_numerator("<number exposed>"), col_denominator("<total number>"), 
        col_baseline_prop("<baseline percentage>"), col_current_prop("<current percentage>"), col_sample_site("<sample site>");
    std::vector<std::string> expectedColumns;
    if (_parameters.getModelType() == Parameters::POISSON)
        expectedColumns = {col_id, col_count, col_pop};
    else if (_parameters.getModelType() == Parameters::BERNOULLI_TREE) {
        expectedColumns = {col_id, col_count};
        if (bernoulliExpectingControl) expectedColumns.push_back(col_controls);
        if (_parameters.getConditionalType() == Parameters::UNCONDITIONAL && _parameters.getVariableCaseProbability()) {
            expectedColumns.push_back(col_numerator);
            expectedColumns.push_back(col_denominator);
        }
    } else if (_parameters.getModelType() == Parameters::BERNOULLI_TIME) {
        if (_parameters.getScanType() == Parameters::TREETIME) expectedColumns = {col_id, col_count, col_time};
        else expectedColumns = {col_count, col_time};
    } else if (_parameters.getModelType() == Parameters::SIGNED_RANK) {
        expectedColumns = {col_id, col_baseline_prop, col_current_prop, col_sample_site};
    } else {
        if (_parameters.getScanType() != Parameters::TIMEONLY) expectedColumns = {col_id, col_count, col_time};
        else expectedColumns = {col_count, col_time};
    }
    auto checkNonLeafWithData = [&readSuccess, &dataSource, this](const NodeStructure* node, bool hasData) {
        if (_parameters.getDataOnlyOnLeaves() && !node->isLeaf() && hasData) {
            readSuccess = false;
            _print.Printf(
                "Error: Record %ld in count file references a tree node that is not a leaf.\n"
                "Unset 'Only Allow Data on Leaves of Tree' in advanced input parameters if this is intended.\n",
                BasePrint::P_READERROR, dataSource->getCurrentRecordIndex()
            );
            return true;
        } return false;
    };
    // Initialize bitset which is used to track data time range days with cases (or controls).
    _caselessWindows.resize(Parameters::isTemporalScanType(_parameters.getScanType()) ? _parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets() : 1);
    // Read records of control file, verifying the expected columns and data type then adding to data structures.
    while (dataSource->readRecord()) {
        // Note: The uniform model has an optional column - censor time.
        if (!(dataSource->getNumValues() == expectedColumns.size() || 
            (_parameters.getModelType() == Parameters::UNIFORM && dataSource->getNumValues() == (expectedColumns.size() + 1)))) {
            readSuccess = false;
            std::string buffer;
            typelist_csv_string<std::string>(expectedColumns, buffer);
            _print.Printf(
                "Error: Record %ld in count file %s. Expecting %s%s but found %ld value%s.\n",
                BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(),
                (dataSource->getNumValues() > expectedColumns.size()) ? "has extra data" : "is missing data",
                buffer.c_str(),
                (_parameters.getModelType() == Parameters::UNIFORM ? ", <censor time>" : ""),
                dataSource->getNumValues(), 
                (dataSource->getNumValues() == 1 ? "" : "s")
            );
            continue;
        }
        // Read and verifiy identifier column - if not time-only scan type.
        ScanRunner::Index_t index(true, 0);
        if (_parameters.getScanType() != Parameters::TIMEONLY) {
            index = getNodeIndex(dataSource->getValueAt(identifierIdx));
            if (!index.first) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file references unknown node (%s).\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex(), 
                    dataSource->getValueAt(identifierIdx).c_str()
                );
                continue;
            }
        }
        // Read and verify number of cases column.
        if (_parameters.getModelType() != Parameters::SIGNED_RANK) {
            if  (!string_to_numeric_type<int>(dataSource->getValueAt(countIdx).c_str(), count) || count < 0) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file references an invalid number of cases.\n"
                    "The number of cases must be an integer value greater than or equal to zero.\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex()
                );
                continue;
            }
        }
        // Now read model specific columns from data source.
        NodeStructure * node = _Nodes[index.second];
        if (_parameters.getModelType() == Parameters::POISSON) {
            node->refIntC_C().front() += count;
            if  (!string_to_numeric_type<double>(dataSource->getValueAt(static_cast<long>(expectedColumns.size()) - 1).c_str(), population) || population < 0) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file references an invalid population.\n"
                    "The population must be a numeric value greater than or equal to zero.\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex()
                );
                continue;
            }
            if (checkNonLeafWithData(node, count > 0 || population > 0)) continue;
            node->refIntN_C().front() += population;
			if (sequence_new_data) node->refIntN_C_Seq_New().front() += population;
        } else if (_parameters.getModelType() == Parameters::BERNOULLI_TREE) {
            if (_parameters.getConditionalType() == Parameters::UNCONDITIONAL && _parameters.getVariableCaseProbability()) {
                // Read probability from record if this is a variable probability analysis.
                double probability;
                if (!readProbability(*dataSource, 2, probability, "count")) {
                    readSuccess = false;
                    continue;
                }
                if (probability == 0 || probability == 1.0) {
                    _print.Printf(
                        "Warning: Record %ld in count file references a case probability which is either zero or one.\n"
                        "         This record is uninformative and will be ignored by the analysis.\n",
                        BasePrint::P_READERROR, dataSource->getCurrentRecordIndex()
                    );
                    continue;
                }
                // add match set for each case - each matched set has one count
                if (node->addMatchedSet(probability, static_cast<unsigned int>(count)))
                    node->refIntC_C().front() += count;
            } else {
                node->refIntN_C().front() += count;
                node->refIntC_C().front() += count;
                if (sequence_new_data) node->refIntN_C_Seq_New().front() += count;
            }
            // Skip to the next record in data source if not expecting controls column in this file.
            if (!bernoulliExpectingControl) {
                checkNonLeafWithData(node, count > 0);
                continue;
            }
            // Otherwise read and verify data from controls column.
            if  (!string_to_numeric_type<int>(dataSource->getValueAt(2).c_str(), controls) || controls < 0) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file references an invalid number of controls.\n"
                    "The controls must be an integer value greater than or equal to zero.\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex()
                );
                continue;
            }
            if (checkNonLeafWithData(node, count > 0 || controls > 0)) continue;
            node->refIntN_C().front() += controls;
        } else if (_parameters.getModelType() == Parameters::BERNOULLI_TIME) {
            // First read and verify the days since incidence column - we might not be reading controls from this file.
            if (!readDateColumn(*dataSource, expectedColumns.size() - 1, daysSinceIncidence, filename, time_columnname)) {
                readSuccess = false;
                continue;
            }
            DataTimeRangeSet::rangeset_index_t rangeIdx = _parameters.getDataTimeRangeSet().getDataTimeRangeIndex(daysSinceIncidence);
            if (rangeIdx.first == false) {
                if (_parameters.getRelaxedStudyDataPeriodChecking()) {
                    if (!countDateWarningDisplayed) {
                        _print.Printf(
                            "Warning: Some records in the count file are outside the specified study period.\n"
                            "These will be ignored in the analysis.\n",
                            BasePrint::P_WARNING,
                            dataSource->getCurrentRecordIndex(),
                            time_columnname.c_str()
                        );
                        countDateWarningDisplayed = true;
                    }
                } else {
                    readSuccess = false;
                    _print.Printf(
                        "Error: Record %ld in count file references an invalid '%s' value.\n"
                        "The specified value is not within any of the data time ranges you have defined.\n",
                        BasePrint::P_READERROR,
                        dataSource->getCurrentRecordIndex(),
                        time_columnname.c_str()
                    );
                }  
                continue;
            }
            // If applying exclusion time range and this event is in one of the exclusion ranges, skip this record (TreeTime conditioned on Node/Time only).
            if (_parameters.isApplyingExclusionTimeRanges()) {
                DataTimeRangeSet::rangeset_index_t rangeIdxExclusion = _parameters.getExclusionTimeRangeSet().getDataTimeRangeIndex(daysSinceIncidence);
                if (rangeIdxExclusion.first == true) {
                    _num_cases_excluded += count;
                    continue;
                }
            }
            if (checkNonLeafWithData(node, count > 0)) continue;
            node->refIntC_C()[daysSinceIncidence + _zero_translation_additive] += count;
            node->refIntN_C()[daysSinceIncidence + _zero_translation_additive] += count;
            if (count) _caselessWindows.set(daysSinceIncidence + _zero_translation_additive);
        } else if (_parameters.getModelType() == Parameters::SIGNED_RANK) {
            double baseline = 0.0, current = 0.0;
            std::string sample_site = "";
            // Read and verify baseline.
            if (!string_to_numeric_type<double>(dataSource->getValueAt(1).c_str(), baseline)) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file references an invalid baseline proportion.\n"
                    "The baseline proportion must be a numeric value.\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex()
                );
                continue;
            }
            // Read and verify current.
            if (!string_to_numeric_type<double>(dataSource->getValueAt(2).c_str(), current)) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file references an invalid current proportion.\n"
                    "The current proportion must be a numeric value.\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex()
                );
                continue;
            }
            // Read sample site identifier.
            sample_site = dataSource->getValueAt(3);
            if (sample_site.empty()) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file is missing a sample site identifier.\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex()
                );
                continue;
            }
            if (checkNonLeafWithData(node, true)) continue;
            auto itr = std::find(_sample_site_identifiers.begin(), _sample_site_identifiers.end(), sample_site);
            if (itr == _sample_site_identifiers.end()) {
                _sample_site_identifiers.push_back(sample_site);
                itr = _sample_site_identifiers.end() - 1;
            }
            if (!node->addSampleSiteData(std::distance(_sample_site_identifiers.begin(), itr), baseline, current)) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in count file duplicates sample site '%s' for node '%s'.\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex(),
                    sample_site.c_str(),
                    node->getIdentifier().c_str()
                );
                continue;
            }
        } else if (Parameters::isTemporalScanType(_parameters.getScanType())) {
            // First check the data on leaves restriction.
            if (checkNonLeafWithData(node, count > 0)) continue;
            // Other temporal scan type.
            if (!readDateColumn(*dataSource, expectedColumns.size() - 1, daysSinceIncidence, filename, time_columnname)) {
                readSuccess = false;
                continue;
            }
            // check that the 'daysSinceIncidence' is within a defined data time range
            DataTimeRangeSet::rangeset_index_t rangeIdx = _parameters.getDataTimeRangeSet().getDataTimeRangeIndex(daysSinceIncidence);
            if (rangeIdx.first == false) {
              if (_parameters.getRelaxedStudyDataPeriodChecking()) {
                  if (!countDateWarningDisplayed) {
                      _print.Printf(
                          "Warning: Some records in the count file are outside the specified study period.\n"
                          "These will be ignored in the analysis.\n",
                          BasePrint::P_WARNING,
                          dataSource->getCurrentRecordIndex(),
                          time_columnname.c_str()
                      );
                      countDateWarningDisplayed = true;
                  }
                } else {
                    readSuccess = false;
                    _print.Printf(
                        "Error: Record %ld in count file references an invalid '%s' value.\n"
                        "The specified value is not within any of the data time ranges you have defined.\n",
                        BasePrint::P_READERROR,
                        dataSource->getCurrentRecordIndex(),
                        time_columnname.c_str()
                    );
                }
                continue;
            }
            // If applying exclusion time range and this event is in one of the exclusion ranges, skip this record (TreeTime conditioned on Node/Time only).
            if (_parameters.isApplyingExclusionTimeRanges()) {
                DataTimeRangeSet::rangeset_index_t rangeIdxExclusion = _parameters.getExclusionTimeRangeSet().getDataTimeRangeIndex(daysSinceIncidence);
                if (rangeIdxExclusion.first == true) {
                    _num_cases_excluded += count;
                    continue;
                }
            }
            // If the probably model is uniform, there is possibly another column - censored time.
            if (_parameters.getModelType() == Parameters::UNIFORM) {
                // If this column is missing or blank, just ignore the column in this record.
                if ((dataSource->getNumValues() == expectedColumns.size() + 1) && dataSource->getValueAt(static_cast<long>(expectedColumns.size())).size() != 0) {
                    if (!readDateColumn(*dataSource, expectedColumns.size(), censortime, filename, "censoring time")) {
                        readSuccess = false;
                        continue;
                    }
                    rangeIdx = _parameters.getDataTimeRangeSet().getDataTimeRangeIndex(censortime);
                    if (rangeIdx.first == false) {
                        if (_parameters.getRelaxedStudyDataPeriodChecking()) {
                            if (!censorDateWarningDisplayed) {
                                _print.Printf(
                                    "Warning: Some records in the count file have a 'censoring time' value outside the specified study period.\n"
                                    "These will be ignored in the analysis.\n",
                                    BasePrint::P_WARNING,
                                    dataSource->getCurrentRecordIndex()
                                );

                            }
                            censorDateWarningDisplayed = true;
                        } else {
                            readSuccess = false;
                            _print.Printf(
                                "Error: Record %ld in count file references an invalid 'censoring time' value.\n"
                                "The specified value is not within any of the data time ranges you have defined.\n",
                                BasePrint::P_READERROR,
                                dataSource->getCurrentRecordIndex()
                            );
                        }
                        continue;
                    }
                    if (censortime < static_cast<int>(_parameters.getMinimumCensorTime())) {
                        _print.Printf(
                            "Warning: Record %ld in count file references an invalid 'censoring time' value.\n"
                            "The censoring time is less than user specified minimum of %u. This observation will be ignored.",
                            BasePrint::P_WARNING, 
                            dataSource->getCurrentRecordIndex(), 
                            _parameters.getMinimumCensorTime()
                        );
                        continue;
                    }
                    DataTimeRange minmax = _parameters.getDataTimeRangeSet().getMinMax();
                    if (censortime == minmax.getStart()) {
                        _print.Printf(
                            "Warning: Record %ld in count file references an invalid 'censoring time' value.\n"
                            "The censoring time is not allowed to equal the data time range start. This observation will be ignored.",
                            BasePrint::P_WARNING, 
                            dataSource->getCurrentRecordIndex()
                        );
                        continue;
                    }
                    DataTimeRange::index_t positive_range_days = static_cast<DataTimeRange::index_t>(minmax.numDaysInPositiveRange());
                    if (censortime < positive_range_days * (static_cast<double>(_parameters.getMinimumCensorPercentage()) / 100.0)) {
                        _print.Printf(
                            "Warning: Record %ld in count file references an invalid 'censoring time' value.\n"
                            "The censoring time is less than %u percent of the positive data time range - which is %d units long. This observation will be ignored.\n",
                            BasePrint::P_WARNING, 
                            dataSource->getCurrentRecordIndex(), 
                            _parameters.getMinimumCensorPercentage(), 
                            positive_range_days
                        );
                        continue;
                    }
                    if (censortime < daysSinceIncidence) {
                        _print.Printf(
                            "Warning: Record %ld in count file references an invalid 'censoring time' value.\n"
                            "The censoring time is less than the 'day since incidence' value. This observation will be ignored.\n",
                            BasePrint::P_WARNING, 
                            dataSource->getCurrentRecordIndex()
                        );
                        continue;
                    }
                    // Skip this record now if the number of cases is zero -- otherwise we might falsely indicate that this data set is censoring data.
                    if (count == 0) continue;
                    // If the censor time equals the data time range end, then this record isn't really censoring.
                    if (censortime < minmax.getEnd()) {
                        // Now that we know there is censored data, check parameter settings are valid.
                        if (_parameters.isPerformingDayOfWeekAdjustment())
                            throw resolvable_error("Error: The day of week adjustment is not implemented for censored data.");
                        if (_parameters.getSequentialScan())
                            throw resolvable_error("Error: The sequential scan is not implemented for censored data.");
                        if (_parameters.getPerformPowerEvaluations())
                            throw resolvable_error("Error: The power evaluations option is not implemented for censored data.");
                        if (_parameters.isApplyingExclusionTimeRanges())
                            throw resolvable_error("Error: For the uniform model, censored data and data time range exclusion options cannot be used together.");
                        // Now mark the parameter settings to say that this data set has censored data.
                        _censored_data = true;
                        // Note the censored case in the censored data array for this node.
                        node->refIntC_Censored()[censortime + _zero_translation_additive] += count;
                        // Assign expected counts up to time of censoring.
                        for (size_t t = 0; t <= static_cast<size_t>(censortime + _zero_translation_additive); ++t)
                            node->refIntN_C()[t] += static_cast<double>(count) / static_cast<double>(censortime + _zero_translation_additive + 1);
                        // Keep track of totals for summary information.
                        censortimetotal += censortime * count;
                        _num_censored_cases += count;
                    }
                }
            }

            // Since we might have skipped adding this record for censored times equal to data time range start, wait until now to add cases.
            node->refIntC_C()[daysSinceIncidence + _zero_translation_additive] += count;
            _caselessWindows.set(daysSinceIncidence + _zero_translation_additive);

        } else throw prg_error("Unknown condition encountered: scan (%d), model (%d).", "readCounts()", _parameters.getScanType(), _parameters.getModelType());
    }

    // Report to user if any days in the data time range do not contains cases (or controls).
    if (readSuccess && Parameters::isTemporalScanType(_parameters.getScanType()) && !((_parameters.getModelType() == Parameters::BERNOULLI_TIME) && bernoulliExpectingControl == false)) {
        _caselessWindows.flip(); // flip so that windows without cases are on instead of off
        if (_caselessWindows.count() > 0) {
            std::string buffer, buffer2;
            _print.Printf(
                "Warning: The following %s in the data time range do not have cases%s:\n%s", BasePrint::P_WARNING,
                (_parameters.getDatePrecisionType() == DataTimeRange::GENERIC ? "days" : "dates"),
                (_parameters.getModelType() == Parameters::BERNOULLI_TIME ? " or controls" : ""),
                getWrappedText(getCaselessWindowsAsString(buffer), 0, 80, "\n", buffer2).c_str()
            );
        }
    }

    // Now that all case data has been read, calculate the average censor time for censored data.
    if (_censored_data) _avg_censor_time = censortimetotal / std::max(1, _num_censored_cases);

    return readSuccess;
}

/** Reads input column from source based on user date precision. */
bool ScanRunner::readDateColumn(DataSource& source, size_t columnIdx, int& dateIdx, const std::string& file_name, const std::string& column_name) const {
    if (_parameters.getDatePrecisionType() == DataTimeRange::NONE)
        throw prg_error("readDateColumn() should nor be called with date precision of NONE.", "readControls()");

    DateStringParser::ParserStatus eStatus = DateStringParser(_parameters.getDatePrecisionType()).Parse(
        source.getValueAt(static_cast<long>(columnIdx)).c_str(), dateIdx, _parameters.getDataTimeRangeSet().getDataTimeRangeSets().front().getDateStart()
    );
    switch (eStatus) {
        case  DateStringParser::LESSER_PRECISION:
            _print.Printf(
                "Error: Record %ld in %s file references an invalid '%s' value.\n       The value must match precision setting 'Time Precision' setting.\n",
                BasePrint::P_READERROR, source.getCurrentRecordIndex(), file_name.c_str(), column_name.c_str()
            ); return false;
        case  DateStringParser::INVALID_DATE:
            _print.Printf(
                "Error: Record %ld in %s file references an invalid '%s' value.\n       The value must be %s.\n",
                BasePrint::P_READERROR, source.getCurrentRecordIndex(), file_name.c_str(), column_name.c_str(),
                _parameters.getDatePrecisionType() == DataTimeRange::GENERIC ? "an integer" : "a date"
            ); return false;
        case DateStringParser::VALID_DATE:
        default: break;
    }
    return true;
}

/** Reads probability columns from source. */
bool ScanRunner::readProbability(DataSource& source, size_t columnIdx, double& probability, const std::string& file_name) const {
    double numerator, denominator;
    if (!string_to_numeric_type<double>(source.getValueAt(columnIdx).c_str(), numerator) || numerator < 0) {
        _print.Printf(
            "Error: Record %ld in %s file references an invalid value for the number of exposed.\nExpecting a positive integer or decimal number.\n",
            BasePrint::P_READERROR, source.getCurrentRecordIndex(), file_name.c_str()
        );
        return false;
    }
    if (!string_to_numeric_type<double>(source.getValueAt(columnIdx + 1).c_str(), denominator) || denominator <= 0) {
        _print.Printf(
            "Error: Record %ld in %s file references an invalid value for the total number.\nExpecting an integer or decimal number greater than zero.\n",
            BasePrint::P_READERROR, source.getCurrentRecordIndex(), file_name.c_str()
        );
        return false;
    }
    if (numerator > denominator) {
        _print.Printf(
            "Error: Record %ld in %s file references an invalid case probability.\nThe ratio of exposed to total number exceeds one.\n",
            BasePrint::P_READERROR, source.getCurrentRecordIndex(), file_name.c_str()
        );
        return false;
    }
    probability = numerator / denominator;
    return true;
}

/** Ranks cuts then removes those with lesser LLR values, then reports most likely. */
void ScanRunner::rankCutsAndReportMostLikely() {
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));
    if (_Cut.size()) {
        if (_parameters.getModelType() == Parameters::SIGNED_RANK) {
            switch (_parameters.getScanRateType()) {
                case Parameters::LOWRATE:
                case Parameters::HIGHORLOWRATE:
                    for (auto cut: _Cut) cut->setLogLikelihood(std::abs(cut->getLogLikelihood()));
                case Parameters::HIGHRATE:
                default: 
                    std::sort(_Cut.begin(), _Cut.end(), CompareCutsByLoglikelihood(_parameters));
            }
        } else {
            // Sort collection of cuts by log-likelihood.
            std::sort(_Cut.begin(), _Cut.end(), CompareCutsByLoglikelihood(_parameters));
            // Retain only cuts with a log-likelihood ratio >= the minimum LLR of interest or those which previously signalled (if tree sequential).
            for (size_t t = 0; t < _Cut.size();) {
                if (!(macro_less_than(MIN_CUT_LLR, calcLogLikelihood->LogLikelihoodRatio(_Cut[t]->getLogLikelihood()), DBL_CMP_TOLERANCE) ||
                    (_parameters.isSequentialScanTreeOnly() && getSequentialStatistic().testCutSignaled(static_cast<int>(_Cut[t]->getID())))))
                    _Cut.kill(_Cut.begin() + t);
                else ++t;
            }
        }
    }
    if (_Cut.size()) {
        if (_parameters.getModelType() == Parameters::SIGNED_RANK)
            _print.Printf("The log likelihood ratio of the most likely cut is %g.\n", BasePrint::P_STDOUT, calcLogLikelihood->LogLikelihoodRatio(_Cut.front()->getLogLikelihood()));
        else
            _print.Printf("The log likelihood ratio of the most likely cut is %lf.\n", BasePrint::P_STDOUT, calcLogLikelihood->LogLikelihoodRatio(_Cut.front()->getLogLikelihood()));
    }
}

/** If cut at parent node is identical to cut at child node, removes the parent node cut. */
void ScanRunner::removeIdenticalParentCuts() {
    if (_Cut.size()) {
        // create map of node ID to CutStructure
        std::map<int, const CutStructure*> nodeCuts;
        for (const auto& cut : _Cut) nodeCuts[cut->getID()] = cut;
        // sort by tree level ascending so that we delete grandparents before parents before children
        std::sort(_Cut.begin(), _Cut.end(), [this](CutStructure* a, CutStructure* b) { return _Nodes[a->getID()]->getLevel() < _Nodes[b->getID()]->getLevel(); });
        // compare parent cut to child cuts, if any
        auto identicalCuts = [this](const CutStructure* a, const CutStructure* b) {
            if (_parameters.getModelType() == Parameters::SIGNED_RANK)
                return a->getSampleSiteData() == b->getSampleSiteData();
            return a->getC() == b->getC() && a->getExpected(*this) == b->getExpected(*this) && a->getStartIdx() == b->getStartIdx() && a->getEndIdx() == b->getEndIdx();
        };
        for (size_t t = 0; t < _Cut.size();) {
            bool matchFound = false;
            for (auto child : getCutChildNodes(*_Cut[t])) {
                if (nodeCuts.count(child->getID())) {
                    // delete cuts with at least one child that has matching cases, expected, and time window
                    if (identicalCuts(nodeCuts[child->getID()], _Cut[t])) {
                        _Cut.kill(_Cut.begin() + t);
                        matchFound = true;
                        break;
                    }
                }               
            }
            if (!matchFound) ++t;
        }
        // Restore sort order by log-likelihood
        std::sort(_Cut.begin(), _Cut.end(), CompareCutsByLoglikelihood(_parameters));
    }
}

/** Reads control data from passed file for Bernoulli models. 
    We currently have two ways for control data to be read from data files. Earlier versions of TreeScan had the case and control data is the
    count file only. With the addition of the Bernoulli Time model, it became apparent breaking cases and controls into two files made more sense.
    To keep backward compatibility, we're maintaining both options. */
bool ScanRunner::readControls(const std::string& srcfilename, bool sequence_new_data) {
    if (!sequence_new_data)
        _print.Printf("Reading control data from prior analyses ...\n", BasePrint::P_STDOUT);
    else
        _print.Printf("Reading control file ...\n", BasePrint::P_STDOUT);
    bool readSuccess = true, controlDateWarningDisplayed = false;
    std::string filename("control"), time_columnname(_parameters.getDatePrecisionType() == DataTimeRange::GENERIC ? "day since incidence" : "occurance date");
    // Determine the InputSource for this control file. Typically we just want that defined through the Parameters, but when we're
    // reading accumulated control data in a sequential scan, the format of the stored data is fixed as CSV.
    Parameters::InputSource csvSource(CSV, FieldMapContainer_t());
    std::unique_ptr<DataSource> dataSource(DataSource::getNewDataSourceObject(
        srcfilename, (_parameters.isSequentialScanTreeOnly() && !sequence_new_data ? &csvSource : _parameters.getInputSource(Parameters::CONTROL_FILE))
    ));
    int controls = 0, daysSinceIncidence = 0; size_t expectedColumns = (_parameters.getScanType() == Parameters::TREETIME ? 3 : 2);
    long identifierIdx = _parameters.getScanType() == Parameters::TIMEONLY ? -1 : 0;
    long controlIdx = _parameters.getScanType() == Parameters::TIMEONLY ? 0 : 1;
    if (_parameters.getScanType() == Parameters::TREEONLY && _parameters.getConditionalType() == Parameters::UNCONDITIONAL && _parameters.getVariableCaseProbability())
        expectedColumns += 2;
    // Read records of control file, verifying the expected columns and data type then adding to data structures.
    while (dataSource->readRecord()) {
        if (!(dataSource->getNumValues() == expectedColumns)) {
            readSuccess = false;
            _print.Printf(
                "Error: Record %ld in control file %s. Expecting %s<controls>%s%s but found %ld value%s.\n",
                BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(),
                (dataSource->getNumValues() > expectedColumns) ? "has extra data" : "is missing data",
                (_parameters.getScanType() == Parameters::TIMEONLY ? "" : "<identifier>,"),
                (Parameters::isTemporalScanType(_parameters.getScanType()) ? ",<time>" : ""),
                (_parameters.getScanType() == Parameters::TREEONLY && _parameters.getConditionalType() == Parameters::UNCONDITIONAL && _parameters.getVariableCaseProbability() ? ",<number exposed>,<total number>" : ""),
                dataSource->getNumValues(), 
                (dataSource->getNumValues() == 1 ? "" : "s")
            );
            continue;
        }

        ScanRunner::Index_t index(true, 0);
        if (_parameters.getScanType() != Parameters::TIMEONLY) {
            index = getNodeIndex(dataSource->getValueAt(identifierIdx));
            if (!index.first) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in control file references unknown node (%s).\n", 
                    BasePrint::P_READERROR, 
                    dataSource->getCurrentRecordIndex(), 
                    dataSource->getValueAt(identifierIdx).c_str()
                );
                continue;
            }
        }
        if (!string_to_numeric_type<int>(dataSource->getValueAt(controlIdx).c_str(), controls) || controls < 0) {
            readSuccess = false;
            _print.Printf(
                "Error: Record %ld in control file references an invalid number of controls.\n"
                "The controls must be an integer value greater than or equal to zero.\n",
                BasePrint::P_READERROR,
                dataSource->getCurrentRecordIndex()
            );
            continue;
        }
        // Skip record if number of controls is zero - record not important.
        if (controls == 0) continue;
        // Now read remainder of data as expected for specific Bernoulli model type.
        NodeStructure * node = _Nodes[index.second];
        if (_parameters.getDataOnlyOnLeaves() && !node->isLeaf()) {
            readSuccess = false;
            _print.Printf(
                "Error: Record %ld in control file references a tree node that is not a leaf.\n"
                "Unset 'Only Allow Data on Leaves of Tree' in advanced input parameters if this is intended.\n",
                BasePrint::P_READERROR, dataSource->getCurrentRecordIndex()
            );
            continue;
        }
        if (_parameters.getModelType() == Parameters::BERNOULLI_TREE) {
            if (_parameters.getConditionalType() == Parameters::UNCONDITIONAL && _parameters.getVariableCaseProbability()) {
                // Read probability from record if this is a variable probability analysis.
                double probability;
                if (!readProbability(*dataSource, 2, probability, "control")) {
                    readSuccess = false;
                    continue;
                }
                if (probability == 0 || probability == 1.0) {
                    _print.Printf(
                        "Warning: Record %ld in control file references a case probability which is either zero or one.\n"
                        "         This record is uninformative and will be ignored by the analysis.\n",
                        BasePrint::P_READERROR, dataSource->getCurrentRecordIndex()
                    );
                    continue;
                }
                // add match set for each control - each matched set has one count
                node->addMatchedSet(probability, static_cast<unsigned int>(controls));
            } else {
                node->refIntN_C().front() += controls;
                if (sequence_new_data) node->refIntN_C_Seq_New().front() += controls;
            }
        } else if (_parameters.getModelType() == Parameters::BERNOULLI_TIME) {
            if (!readDateColumn(*dataSource, controlIdx + 1, daysSinceIncidence, filename, time_columnname)) {
                readSuccess = false;
                continue;
            }
            // Check that the 'daysSinceIncidence' is within a defined data time range.
            DataTimeRangeSet::rangeset_index_t rangeIdx = _parameters.getDataTimeRangeSet().getDataTimeRangeIndex(daysSinceIncidence);
            if (rangeIdx.first == false) {
                if (_parameters.getRelaxedStudyDataPeriodChecking()) {
                    if (!controlDateWarningDisplayed) {
                        _print.Printf(
                            "Warning: Some records in control file are outside the specified study period.\n"
                            "These will be ignored in the analysis.\n",
                            BasePrint::P_WARNING,
                            dataSource->getCurrentRecordIndex(),
                            time_columnname.c_str()
                        );
                        controlDateWarningDisplayed = true;
                    }      
                }
                else {
                    readSuccess = false;
                    _print.Printf(
                        "Error: Record %ld in control file references an invalid '%s' value.\n"
                        "The specified value is not within any of the data time ranges you have defined.\n",
                        BasePrint::P_READERROR,
                        dataSource->getCurrentRecordIndex(),
                        time_columnname.c_str()
                    );
                }    
                continue;
            }
            // If applying exclusion time range and this event is in one of the exclusion ranges, skip this record (TreeTime conditioned on Node/Time only).
            if (_parameters.isApplyingExclusionTimeRanges()) {
                DataTimeRangeSet::rangeset_index_t rangeIdxExclusion = _parameters.getExclusionTimeRangeSet().getDataTimeRangeIndex(daysSinceIncidence);
                if (rangeIdxExclusion.first == true) {
                    _num_controls_excluded += controls;
                    continue;
                }
            }
            node->refIntN_C()[daysSinceIncidence + _zero_translation_additive] += controls;
            if (controls) _caselessWindows.set(daysSinceIncidence + _zero_translation_additive);
        } else throw prg_error("Unknown condition encountered: scan (%d), model (%d).", "readControls()", _parameters.getScanType(), _parameters.getModelType());
    }

    // Report to user if any days in the data time range do not contains cases or controls.
    _caselessWindows.flip(); // flip so that windows without cases/controls are on instead of off
    if (readSuccess && Parameters::isTemporalScanType(_parameters.getScanType()) && _caselessWindows.count() > 0) {
        std::string buffer;
        _print.Printf(
            "Warning: The following %s in the data time range do not have cases or controls:\n%s\n",
            BasePrint::P_WARNING, 
            (_parameters.getDatePrecisionType() == DataTimeRange::GENERIC ? "days" : "dates"),
            getCaselessWindowsAsString(buffer).c_str()
        );
    }

    return readSuccess;
}

/** Creates string detailing indexes and range of indexes which do not have cases. */
std::string & ScanRunner::getCaselessWindowsAsString(std::string& s) const {
    std::stringstream buffer;
    s.clear();

    boost::dynamic_bitset<>::size_type p = _caselessWindows.find_first();
    if (p == boost::dynamic_bitset<>::npos) return s;

    boost::dynamic_bitset<>::size_type pS=p, pE=p;
    do {
        p = _caselessWindows.find_next(p);
        if (p == boost::dynamic_bitset<>::npos || p > pE + 1) {
            // print range if at end of bit set or gap in range found
            if (pS == pE) {
                if (_parameters.getDatePrecisionType() == DataTimeRange::GENERIC)
                    buffer << (static_cast<int>(pS) - getZeroTranslationAdditive());
                else
                    buffer << _parameters.getDataTimeRangeSet().getDataTimeRangeSets().front().rangeIdxToGregorianString(
                        static_cast<int>(pS) - getZeroTranslationAdditive(), _parameters.getDatePrecisionType()
                    );
            } else {
                if (_parameters.getDatePrecisionType() == DataTimeRange::GENERIC)
                    buffer << (static_cast<int>(pS) - getZeroTranslationAdditive()) << " to " << (static_cast<int>(pE) - getZeroTranslationAdditive());
                else {
                    std::pair<std::string, std::string> rangeDates = _parameters.getDataTimeRangeSet().getDataTimeRangeSets().front().rangeToGregorianStrings(
                        static_cast<int>(pS) - getZeroTranslationAdditive(),
                        static_cast<int>(pE) - getZeroTranslationAdditive(),
                        _parameters.getDatePrecisionType()
                    );
                    buffer << rangeDates.first << " to " << rangeDates.second;
                }
            }
            if (p != boost::dynamic_bitset<>::npos) {
                buffer << ", ";
            }
            pS=p;
            pE=p;
        } else {
            pE = p; // increase end point of range
        }
    } while (p != boost::dynamic_bitset<>::npos);

    s = buffer.str().c_str();
    return s;
}

/** Reads tree structure from passed file. */
bool ScanRunner::readTree(const std::string& filename, unsigned int treeOrdinal) {
    size_t daysInDataTimeRange = Parameters::isTemporalScanType(_parameters.getScanType()) ? _parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets() + 1 : 1;
    // tree only does not read the tree structure file, aggregate all data into one node
    if (_parameters.getScanType() == Parameters::TIMEONLY) {
        std::unique_ptr<NodeStructure> node(new NodeStructure("All", _parameters, daysInDataTimeRange));
        _Nodes.insert(_Nodes.begin(), node.release());
        return true;
    }

    if (_parameters.getTreeFileNames().size() == 1)
        _print.Printf("Reading tree file ...\n", BasePrint::P_STDOUT);
    else
        _print.Printf("Reading %u%s tree file ...\n", BasePrint::P_STDOUT, treeOrdinal, getOrdinalSuffix(treeOrdinal));
    bool readSuccess=true;
    std::unique_ptr<DataSource> dataSource(DataSource::getNewDataSourceObject(filename, _parameters.getInputSource(Parameters::TREE_FILE)));

    // first collect all nodes -- this will allow the referencing of parent nodes not yet encountered
    while (dataSource->readRecord()) {
        if (dataSource->getNumValues() > 5) {
            readSuccess = false;
            _print.Printf(
                "Error: Record %ld in tree file has %ld values but expecting 1 to 4:\n"
                "<node id>,<parent node id>(optional),<distance between>(optional),<node label>,<do not evaluate>(optional).\n", 
                BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), dataSource->getNumValues()
            );
            continue;
        }
        std::string identifier = dataSource->getValueAt(0);
        std::unique_ptr<NodeStructure> node(new NodeStructure(trimString(identifier), _parameters, daysInDataTimeRange));
        NodeStructureContainer_t::iterator itr = std::lower_bound(_Nodes.begin(), _Nodes.end(), node.get(), CompareNodeStructureByIdentifier());
        if (itr == _Nodes.end() || (*itr)->getIdentifier() != node.get()->getIdentifier())
            _Nodes.insert(itr, node.release());
    }

    // stop reading tree file if we've already determined there are problems in the file.
    if (!readSuccess) return readSuccess;

    // reset node identifiers to ordinal position in vector -- this is to keep the original algorithm intact since it uses vector indexes heavily
    for (size_t i=0; i < _Nodes.size(); ++i) _Nodes[i]->setID(static_cast<int>(i));

    // create bitset which will help determine if there exists at least one root node
    boost::dynamic_bitset<> nodesWithParents(_Nodes.size());

    // now set parent/children nodes
    dataSource->gotoFirstRecord();
    while (dataSource->readRecord()) {
        std::string record_value;
        ScanRunner::Index_t index = getNodeIndex(dataSource->getValueAt(0));
        NodeStructure * node = _Nodes[index.second];
        // Read optional node name in fourth column.
        if (dataSource->getNumValues() >= 4) {
            record_value = dataSource->getValueAt(3);
			// Check that this node has not already been set to a conflicting value in a previous record.
			// We're not doing to be concerned about blank node names (e.g. one record gives name, another has blank).
            if (!record_value.empty()) {
                if (!node->getName().empty() && record_value != node->getName()) {
                    readSuccess = false;
                    _print.Printf(
                        "Error: Record %ld in tree file references a conflicting 'node label' for the node '%s'.\n",
                        BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), node->getIdentifier().c_str()
                    );
                    continue;
                }
                node->setName(record_value);
                _has_node_descriptions = true;
            }
        }
        // Read optional node name in fifth column.
		boost::logic::tribool evaluated(true);
        if (dataSource->getNumValues() == 5) {
            record_value = dataSource->getValueAt(4);
            // treat no value as true (i.e., evaluated), this maintains backward compatibility
			if (!record_value.empty()) {
				auto not_evaluated = toBool(record_value);
                if (!not_evaluated || boost::logic::indeterminate(not_evaluated)) {
                    readSuccess = false;
                    _print.Printf(
                        "Error: Unable to read 'do not evaluate' column value (%s) as positive boolean in record %ld of tree file.\n"
                        "       Column value must be either positive boolean or no value at all.\n",
                        BasePrint::P_READERROR,record_value.c_str(), dataSource->getCurrentRecordIndex()
                    );
                    continue;
                }
                evaluated = false;
            }
        }
		// Check that this node has not already been set to a conflicting value in a previous record.
        if (!boost::logic::indeterminate(node->getIsEvaluatedTriBool()) && node->getIsEvaluatedTriBool() != evaluated) {
            readSuccess = false;
            _print.Printf(
                "Error: Record %ld in tree file references a conflicting 'not evaluated' indication for the node '%s'.\n",
				BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), node->getIdentifier().c_str()
            );
            continue;
        }
        node->setIsEvaluated(static_cast<bool>(evaluated));
        // Read optional parent node.
        record_value = dataSource->getValueAt(1);
        if (dataSource->getNumValues() == 1 || record_value.empty())
            continue;
        index = getNodeIndex(record_value);
        if (!index.first) {
            readSuccess = false;
            _print.Printf("Error: Record %ld in tree file has unknown parent node (%s).\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), record_value.c_str());
        }
        // test that node does not reference itself as parent
        if (node->getID() == static_cast<int>(index.second)) {
            readSuccess = false;
            _print.Printf("Error: Record %ld in tree file has node referencing self as parent (%s).\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), record_value.c_str());
            continue;
        }
        // Read optional distance column or assign default.
        record_value = "1";
        if (dataSource->getNumValues() >= 3) {
            record_value = dataSource->getValueAt(2);
            double distanceBetween = 1.0;
            if (!record_value.empty() && (!string_to_numeric_type<double>(record_value.c_str(), distanceBetween) || distanceBetween < 0.0)) {
                readSuccess = false;
                _print.Printf(
                    "Error: Record %ld in tree file references an invalid distance between nodes.\n"
                    "The distance must be a value greater than zero.\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex()
                );
                continue;
            }
        }
        // Add node as parent.
        if (!node->addAsParent(*_Nodes[index.second], record_value.empty() ? "1" : record_value)) {
            readSuccess = false;
            _print.Printf(
                "Error: Record %ld in tree file references a conflicting distance to parent node '%s'.\n",
                BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), _Nodes[index.second]->getIdentifier().c_str()
            );
            continue;
        }
        nodesWithParents.set(node->getID());
        // Detect nodes with multiple parents.
        if (node->getParents().size() > 1) {
            _has_multi_parent_nodes = true;
            if (!_parameters.getAllowMultiParentNodes()) {
                readSuccess = false;
                _print.Printf("Error: Record %ld in tree file defines a node that is already defined with a different parent.\n"
                              "Set 'Allow Multiple Parents for the Same Node' in advanced input parameters if this is intended.\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex());
                continue;
            }
        }
    }

    // confirm that there exists exactly one root node
    size_t rootCount = nodesWithParents.size() - nodesWithParents.count();
    if (rootCount == 0) {
        readSuccess = false;
        _print.Printf("Error: The tree file must contain at least one node which does not have a parent.\n", BasePrint::P_READERROR);
    }
    if (!_parameters.getAllowMultipleRoots() && rootCount > 1) {
        readSuccess = false;
        _print.Printf("Error: The tree file contains more than one node which does not have a parent.\n"
                      "Set 'Allow Multiple Root Nodes' in advanced input parameters if this is intended.\n", BasePrint::P_READERROR);
    }

    return readSuccess;
}

/** Reads tree node cuts from passed file. The file format is: <node identifier>, <parent node identifier 1>, <parent node identifier 2>, ... <parent node identifier N> */
bool ScanRunner::readCuts(const std::string& filename) {
    if (_parameters.getScanType() == Parameters::TIMEONLY) return true; // time only does not read the tree structure file

    _print.Printf("Reading cuts file ...\n", BasePrint::P_STDOUT);
    bool readSuccess=true;
    std::unique_ptr<DataSource> dataSource(DataSource::getNewDataSourceObject(filename, _parameters.getInputSource(Parameters::CUT_FILE)));
    Parameters::cut_maps_t cut_type_maps = Parameters::getCutTypeMap();

    while (dataSource->readRecord()) {
        if (dataSource->getNumValues() != 2) {
            readSuccess = false;
            _print.Printf("Error: Record %ld in cuts file %s. Expecting <identifier>, <cut type [simple,pairs,triplets,ordinal]> but found %ld value%s.\n",
                          BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), (static_cast<int>(dataSource->getNumValues()) > 2) ? "has extra data" : "is missing data",
                          dataSource->getNumValues(), (dataSource->getNumValues() == 1 ? "" : "s"));
            continue;
        }
        std::string identifier = dataSource->getValueAt(static_cast<long>(0));
        ScanRunner::Index_t index = getNodeIndex(identifier);
        if (!index.first) {
            readSuccess = false;
            _print.Printf("Error: Record %ld in cut file has unknown node (%s).\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), identifier.c_str());
        } else {
            NodeStructure * node = _Nodes[index.second];
            std::string cut_type_string = lowerString(trimString(dataSource->getValueAt(static_cast<long>(1))));

            Parameters::cut_map_t::iterator itr_abbr = cut_type_maps.first.find(cut_type_string);
            Parameters::cut_map_t::iterator itr_full = cut_type_maps.second.find(cut_type_string);
            if (itr_abbr == cut_type_maps.first.end() && itr_full == cut_type_maps.second.end()) {
                readSuccess = false;
                _print.Printf("Error: Record %ld in cut file has unknown cut type (%s). Choices are simple, pairs, triplets and ordinal.\n", BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), dataSource->getValueAt(static_cast<long>(1)).c_str());
            } else {
                node->setCutType(itr_abbr == cut_type_maps.first.end() ? itr_full->second : itr_abbr->second);
            }
        }
    }
    return readSuccess;
}

/** Reads file which identifies nodes which should not be evaluated. */
bool ScanRunner::readNodesNotEvaluated(const std::string& filename) {
    if (_parameters.getScanType() == Parameters::TIMEONLY) return true; // time only does not read the tree structure file

    _print.Printf("Reading the not evaluated nodes file ...\n", BasePrint::P_STDOUT);
    bool readSuccess=true;
    std::unique_ptr<DataSource> dataSource(DataSource::getNewDataSourceObject(filename, _parameters.getInputSource(Parameters::NOT_EVALUATED_NODES_FILE)));
    std::vector<char> escape_characters = { '\\', '^', '$', '?', '.', '+', '{', '}', '(', ')', '[', ']', '|' };
    const char asterisk = '*', period = '.', plus = '+';

    while (dataSource->readRecord()) {
        if (dataSource->getNumValues() != 1) {
            readSuccess = false;
            _print.Printf("Error: Record %ld in the not evaluated nodes file %s. Expecting <identifier> but found %ld value%s.\n",
                          BasePrint::P_READERROR, dataSource->getCurrentRecordIndex(), (static_cast<int>(dataSource->getNumValues()) > 2) ? "has extra data" : "is missing data",
                          dataSource->getNumValues(), (dataSource->getNumValues() == 1 ? "" : "s"));
            continue;
        }
        std::string matchId = dataSource->getValueAt(static_cast<long>(0));
        if (matchId.find(asterisk) != std::string::npos) { // Identifier contains wildcard character, regex search list of nodes.
            std::vector<NodeStructure*> appliedTo;
            for (auto escape_ch: escape_characters) { // escape reserved characters
                auto pos = matchId.find(escape_ch);
                while (pos != std::string::npos) {
                    matchId.insert(pos, "\\"); // escape character
                    pos = matchId.find(escape_ch, pos + 2); // find next instance of character
                }
            }
            // change asterisk character to one or more character match and greedy regex
            auto pos = matchId.find(asterisk);
            while (pos != std::string::npos) {
                matchId[pos] = plus; // switch asterisk to plus
                matchId.insert(pos, 1, period); // period matches any character
                pos = matchId.find(asterisk, pos + 2); // find next instance of character
            }
            boost::match_results<std::string::const_iterator> what;
            boost::regex re_wildcard(matchId);
            for (auto node : _Nodes) {
                if (boost::regex_match(node->getIdentifier(), what, re_wildcard, boost::match_default)) {
                    if (what[0].matched) {
                        node->setIsEvaluated(false);
                        appliedTo.push_back(node);
                    }
                }
            }
            _print.Printf("Notice: Record %ld in the not evaluated nodes file applies to %u node%s%s\n", 
                BasePrint::P_NOTICE, dataSource->getCurrentRecordIndex(), appliedTo.size(), 
                appliedTo.size() == 1 ? "" : "s", appliedTo.size() ? ":" : "."
            );
            for (auto at: appliedTo)
                _print.Printf("%s\n", BasePrint::P_NOTICE, at->getIdentifier().c_str());
        } else { // Identifier is named exactly
            ScanRunner::Index_t index = getNodeIndex(matchId);
            if (index.first) {
                _Nodes[index.second]->setIsEvaluated(false);
                _print.Printf("Notice: Record %ld in the not evaluated nodes file applies exactly to node:\n%s\n",
                    BasePrint::P_NOTICE, dataSource->getCurrentRecordIndex(), _Nodes[index.second]->getIdentifier().c_str()
                );
            } else
                _print.Printf("Notice: Record %ld in the not evaluated nodes file references an unknown node '%s'.\n", 
                    BasePrint::P_NOTICE, dataSource->getCurrentRecordIndex(), matchId.c_str());
        }
    }
    return readSuccess;
}

/** Returns whether cut is reportable. */
bool ScanRunner::reportableCut(const CutStructure& cut) const {
    return /* Does the top cut rank among replications? */
        (_parameters.getNumReplicationsRequested() > 0 && cut.getRank() <= _simVars.get_sim_count()) ||
        /* If not performing replications at all */
        _parameters.getNumReplicationsRequested() == 0 ||
        /* If tree-only sequential scan -- a cut reported in previous look is always reportable. */
        (_parameters.isSequentialScanTreeOnly() && getSequentialStatistic().testCutSignaled(static_cast<size_t>(cut.getID())) != 0);
}

bool ScanRunner::reportablePValue(const CutStructure& cut) const {
    return _parameters.getNumReplicationsRequested() > MIN_REPLICA_RPT_PVALUE && !_parameters.isSequentialScanTreeOnly();
}

bool ScanRunner::reportableRecurrenceInterval(const CutStructure& cut) const {
    return _parameters.getIsProspectiveAnalysis() && _parameters.getNumReplicationsRequested() > MIN_REPLICA_RPT_PVALUE;
}

/** Reports the recurrence interval for CutStructure - must be a prospective analysis. */
RecurrenceInterval_t ScanRunner::getRecurrenceInterval(const CutStructure& cut) const {
    if (!_parameters.getIsProspectiveAnalysis())
       throw prg_error("getRecurrenceInterval() called for non-prospective analysis.", "getRecurrenceInterval()");
    // Determine the number of units in occurrence per user selection.
    double dUnitsInOccurrence = std::max(static_cast<double>(_parameters.getProspectiveFrequency()) / cut.getPValue(*this), 1.0);
    // Now calculate recurrence interval as years and days based on frequency.
    switch (_parameters.getProspectiveFrequencyType()) {
        case Parameters::YEARLY: return std::make_pair(dUnitsInOccurrence, std::max(dUnitsInOccurrence * AVERAGE_DAYS_IN_YEAR, 1.0));
        case Parameters::QUARTERLY: return std::make_pair(dUnitsInOccurrence / 4.0, std::max((dUnitsInOccurrence / 4.0) * AVERAGE_DAYS_IN_YEAR, 1.0));
        case Parameters::MONTHLY: return std::make_pair(dUnitsInOccurrence / 12.0, std::max((dUnitsInOccurrence / 12.0) * AVERAGE_DAYS_IN_YEAR, 1.0));
        case Parameters::WEEKLY:  return std::make_pair(dUnitsInOccurrence / 52.0, std::max((dUnitsInOccurrence / 52.0) * AVERAGE_DAYS_IN_YEAR, 1.0));
        case Parameters::DAILY: return std::make_pair(dUnitsInOccurrence / AVERAGE_DAYS_IN_YEAR, std::max(dUnitsInOccurrence, 1.0));
        default: throw prg_error("Invalid enum '%d' for prospective analysis frequency type.", "getRecurrenceInterval()", _parameters.getProspectiveFrequencyType());
    }
}

/** Returns whether cut is significant. */
boost::logic::tribool ScanRunner::isSignificant(const CutStructure& cut) const {
    boost::logic::tribool significance(boost::logic::indeterminate);
    if (reportableRecurrenceInterval(cut)) {
        significance = isSignificant(getRecurrenceInterval(cut), _parameters);
    } else if (reportablePValue(cut)) {
        // p-value less than 0.05 is significant
        significance = cut.getPValue(*this) < 0.05;
    } //else {// If both recurrence interval and p-value are not reportable, so we do not have information to say whether this cluster is significant or not.}
    return significance;
}

bool ScanRunner::isSignificant(const RecurrenceInterval_t& ri, const Parameters& parameters) {
    const double SIGNIFICANCE_MULTIPLIER = 100.0; // I'm not sure how Martin picked this number.
    double frequency_length = static_cast<double>(parameters.getProspectiveFrequency()); // defaulted to one.
    switch (parameters.getProspectiveFrequencyType()) {
        case Parameters::YEARLY: return (ri.first > SIGNIFICANCE_MULTIPLIER * frequency_length);
        case Parameters::QUARTERLY: return (ri.first * 4.0 > SIGNIFICANCE_MULTIPLIER * frequency_length);
        case Parameters::MONTHLY: return (ri.first * 12.0 > SIGNIFICANCE_MULTIPLIER * frequency_length);
        case Parameters::WEEKLY: return (ri.first * 52.0 > SIGNIFICANCE_MULTIPLIER * frequency_length);
        case Parameters::DAILY: return (ri.second > std::max(365.0, SIGNIFICANCE_MULTIPLIER * frequency_length));
        default: throw prg_error("Invalid enum '%d' for prospective analysis frequency type.", "isSignificant()", parameters.getProspectiveFrequencyType());
    }
}

/** REPORT RESULTS */
bool ScanRunner::reportResults(time_t start, time_t end) {
    // Potentially remove cuts which are ancestors of other cuts and are identical in terms of observed, expected, etc.
    if (!_parameters.getIncludeIdenticalParentCuts()) removeIdenticalParentCuts();
    // Assign the report order for each cut -- this allows user to sort in different ways during reporting, yet return to the
    // order reported in the main results file. 
    unsigned int i = 1;
    for (CutStructureContainer_t::iterator itr = _Cut.begin(); itr != _Cut.end(); ++itr, ++i) {
        (*itr)->setReportOrder(i);
        if (_parameters.getIsVariableBerounlli(false) && (*itr)->getMatchedSets().get().empty()) {
            MatchedSets ms;
            (*itr)->setMatchedSets(getCutMatchSets(**itr, ms));
        }
    }
    ResultsFileWriter resultsWriter(*this);
    // Create the main text output file.
    if (!resultsWriter.writeASCII(start, end))
        return false;

    // Debug code only.
    if (_parameters.isHypergeometric()) {
        std::ofstream outfile(_parameters.getOutputFileName().c_str(), std::ios::app);
        outfile << std::endl << std::endl << reportHypergeometricProbabilityCaches(getHypergeometricProbabilityLookup(), _parameters.isPerformingDayOfWeekAdjustment());
        outfile.close();
    }

    if (_parameters.isGeneratingHtmlResults() || _parameters.isGeneratingTableResults()) {
        /* First whittle the cut list down to those that are reportable. */
        CutStructureContainer_t::iterator itr = _Cut.begin();
        for (; itr != _Cut.end(); ++itr) {
            if (!reportableCut(*(*itr))) {
                break; // Found first cut that is not reportable. Remove cuts here and after.
            }
        }
        // Move non-reportable cuts to separate vector. We'll need to reference these trimmed cuts in a different way in the html output.
        if (itr != _Cut.end()) {
            CutStructureContainer_t::iterator itrTemp = itr;
            for (; itr != _Cut.end(); ++itr) {
                _trimmed_cuts.push_back(*itr);
                *itr = 0;
            }
            _Cut.erase(itrTemp, _Cut.end()); // Erase, not kill, the elements from this vector.
        }
        if (_parameters.getScanType() != Parameters::TIMEONLY) {
            // Sort by ancestry string and update cuts.
            std::sort(_Cut.begin(), _Cut.end(), CompareCutsByAncestoryString(*this));
            i = 1;
            for (itr = _Cut.begin(); itr != _Cut.end(); ++itr, ++i)
                (*itr)->setBranchOrder(i);
            // Now return to report order.
            std::sort(_Cut.begin(), _Cut.end(), CompareCutsByReportOrder());
        }
    }
    // write cuts to html file
    if (_parameters.isGeneratingHtmlResults()) {
        if (!resultsWriter.writeHTML(start, end))
            return false;
    }
    // write newick file
    if (_parameters.isGeneratingNewickFile()) {
        if (!resultsWriter.writeNewick())
            return false;
    }
    // write ASN file
    if (_parameters.isGeneratingNCBIAsnResults()) {
        if (!resultsWriter.writeNCBIAsn())
            return false;
    }
    // generate temporal chart - if requested
    if (_parameters.getOutputTemporalGraphFile())
        TemporalChartGenerator(*this).generateChart();
    if (_parameters.getOutputClusterWindowGraphFile())
        ClusterWindowChartGenerator(*this).generateChart();
    // write cuts to csv file
    if (_parameters.isGeneratingTableResults()) {
        CutsRecordWriter cutsWriter(*this);
        bool reportCutCSV = true;
        if (_parameters.isSequentialScanPurelyTemporal())
            // This is a sequential scan and we haven't reached the maximum cases, we will report cuts.
            reportCutCSV &= !(static_cast<unsigned int>(getTotalC()) > _parameters.getSequentialMaximumSignal());
        if (_parameters.getPerformPowerEvaluations())
            // If this is a power evaluation with an analysis, we will report cuts.
            reportCutCSV &= _parameters.getPowerEvaluationType() == Parameters::PE_WITH_ANALYSIS;
        for (CutStructureContainer_t::iterator itr = _Cut.begin(); itr != _Cut.end() && reportCutCSV; ++itr)
            cutsWriter.write(*(*itr));
    }
    // write power evaluation results to separate file
    if (_parameters.getPerformPowerEvaluations()) {
        PowerEstimationRecordWriter(*this).write();
    }
    return true;
}

/** Run Scan. */
bool ScanRunner::run() {
    time_t gStartTime, gEndTime;
    time(&gStartTime); //get start time

    for (Parameters::FileNameContainer_t::const_iterator itr=_parameters.getTreeFileNames().begin(); itr != _parameters.getTreeFileNames().end(); ++itr) {
        if (!readTree(*itr, static_cast<unsigned int>(std::distance(_parameters.getTreeFileNames().begin(), itr) + 1)))
            throw resolvable_error("\nProblem encountered when reading the data from the tree file: \n%s.", itr->c_str());
        if (_print.GetIsCanceled()) return false;
    }
    if (_print.GetIsCanceled()) return false;

    if (_parameters.getRestrictEvaluatedTreeNodes() && !readNodesNotEvaluated(_parameters.getNotEvaluatedNodesFileName()))
        throw resolvable_error("\nProblem encountered when reading the data from the non-evaluated nodes file.");

    if (_parameters.getCutsFileName().length() && !readCuts(_parameters.getCutsFileName()))
        throw resolvable_error("\nProblem encountered when reading the data from the cut file.");

    if (_print.GetIsCanceled()) return false;

    // create SequentialStatistic object if tree only sequential scan
    if (_parameters.isSequentialScanTreeOnly()) {
        _sequential_statistic.reset(new SequentialStatistic(_parameters, *this));
        if (macro_less_than(_parameters.getSequentialAlphaOverall(), _sequential_statistic->getAlphaSpending(), DBL_CMP_TOLERANCE)) {
            std::stringstream buffer;
            double remaining = _parameters.getSequentialAlphaOverall() - (_sequential_statistic->getAlphaSpending() - _parameters.getSequentialAlphaSpending());
            if (macro_less_than(0.0, remaining, DBL_CMP_TOLERANCE)) {
                buffer << "\nThe overall alpha has only " << remaining << " remaining to be spent but user settings are requesting " << _parameters.getSequentialAlphaSpending() << " in current look.";
                throw resolvable_error(buffer.str().c_str());
            }
            buffer << "The alpha spending for sequential scan reached the specified alpha overall and the analysis is over.\n";
            _print.Printf(buffer.str().c_str(), BasePrint::P_STDOUT);
            return false;
        }
    }

    if (!readCounts(_parameters.getCountFileName(), true))
        throw resolvable_error("\nProblem encountered when reading the data from the case file.");
    if (_print.GetIsCanceled()) return false;

    if (!_parameters.getControlFileName().empty() && (_parameters.getModelType() == Parameters::BERNOULLI_TREE || _parameters.getModelType() == Parameters::BERNOULLI_TIME))
        if (!readControls(_parameters.getControlFileName(), true))
            throw resolvable_error("\nProblem encountered when reading the data from the control file.");
    if (_parameters.isSequentialScanTreeOnly()) {
        // Record the total cases and expected for the current look - we'll need this to condition expected, during randomization, and summary data.
        for (NodeStructureContainer_t::iterator itr = _Nodes.begin(); itr != _Nodes.end(); ++itr) {
            _totals_in_look.first += (*itr)->refIntC_C().front();
            _totals_in_look.second += (*itr)->refIntN_C().front();
        }
        if (_parameters.getModelType() == Parameters::POISSON && _parameters.getConditionalType() == Parameters::TOTALCASES) {
            // Now condition the expected on the values from this look.
            double ratio = static_cast<double>(_totals_in_look.first) / _totals_in_look.second;
            _totals_in_look.second = 0.0;
            for (NodeStructureContainer_t::iterator itr = _Nodes.begin(); itr != _Nodes.end(); ++itr) {
                (*itr)->refIntN_C().front() *= ratio;
                (*itr)->refIntN_C_Seq_New().front() *= ratio;
                _totals_in_look.second += (*itr)->refIntN_C().front();
            }
        }
        // Read the count data from previous looks if this is not the first.
        if (!_sequential_statistic->isFirstLook()) {
            if (!readCounts(_sequential_statistic->getCountDataFilename(), false))
                throw resolvable_error("\nProblem encountered when reading the sequential case data file.");
            if (_parameters.isSequentialScanBernoulli() && !readControls(_sequential_statistic->getControlDataFilename(), false))
                throw resolvable_error("\nProblem encountered when reading the sequential control data file.");
            if (_print.GetIsCanceled()) return false;
        }
    }
    if (!setupTree())
        throw resolvable_error("\nProblem encountered when setting up tree.");
    if (_print.GetIsCanceled()) return false;
    if (_parameters.isSequentialScanPurelyTemporal() && static_cast<unsigned int>(_TotalC) > _parameters.getSequentialMaximumSignal()) {
        // The sequential scan reached target number of cases. Don't continue analysis - instead report such in results file.
        _parameters.setReportCriticalValues(false);
        time(&gEndTime); //get end time
        if (!reportResults(gStartTime, gEndTime)) return false;
        return true;
    }
    // Track critical values if requested or we're performing power evaluations and we're actually calculating the critical values.
    if (_parameters.getReportCriticalValues() || (_parameters.getPerformPowerEvaluations() && _parameters.getCriticalValuesType() == Parameters::CV_MONTECARLO)) {
        _critical_values.reset(new CriticalValues(_parameters.getNumReplicationsRequested()));
    }
    // Scan real data.
    if (!_parameters.getPerformPowerEvaluations() || (_parameters.getPerformPowerEvaluations() && _parameters.getPowerEvaluationType() == Parameters::PE_WITH_ANALYSIS)) {
        bool scan_success=false;
        if (_parameters.isHypergeometric())
            scan_success = scanTreeTemporalConditionNodeTimeHypergeometric();
		else if ((_parameters.getScanType() == Parameters::TREETIME && _parameters.getConditionalType() == Parameters::NODEANDTIME) ||
            (_parameters.getScanType() == Parameters::TIMEONLY && _parameters.isPerformingDayOfWeekAdjustment()) ||
            (_parameters.getScanType() == Parameters::TREETIME && _parameters.getConditionalType() == Parameters::NODE && _parameters.isPerformingDayOfWeekAdjustment()))
            scan_success = scanTreeTemporalConditionNodeTime();
        else if (_parameters.getModelType() == Parameters::UNIFORM) {
            if (_censored_data)
                scan_success = scanTreeTemporalConditionNodeCensored();
            else
                scan_success = scanTreeTemporalConditionNode();
        } else if (_parameters.getModelType() == Parameters::BERNOULLI_TIME)
            scan_success = scanTreeTemporalConditionNodeCensored();
        else if (_parameters.getModelType() == Parameters::SIGNED_RANK) {
            //checkSewerShedDataConsistency(*this, false);
            scan_success = scanTreeSignedRank();
        } else
            scan_success = scanTree();
        // Perform simulations if cuts were found in real data or if this is a tree sequential analysis - in which case we need the simulated data for the following looks.
        if (scan_success || _parameters.isSequentialScanTreeOnly()) {
            if (_print.GetIsCanceled()) return false;
            if (_parameters.getNumReplicationsRequested()) {
                _print.Printf("Doing the %d Monte Carlo simulations ...\n", BasePrint::P_STDOUT, _parameters.getNumReplicationsRequested());
                std::shared_ptr<AbstractRandomizer> randomizer(AbstractRandomizer::getNewRandomizer(*this));
                if (_parameters.isReadingSimulationData())
                    randomizer->setReading(_parameters.getInputSimulationsFilename());
                if (_parameters.isWritingSimulationData()) {
                    remove(_parameters.getOutputSimulationsFilename().c_str());
                    randomizer->setWriting(_parameters.getOutputSimulationsFilename());
                }
                Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));
                _simVars.reset(calcLogLikelihood->LogLikelihoodRatio(_Cut.front()->getLogLikelihood()));
                if (_parameters.isSequentialScanPurelyTemporal()) {
                    if (!runsequentialsimulations(_parameters.getNumReplicationsRequested())) return false;
                } else if (!runsimulations(randomizer, _parameters.getNumReplicationsRequested(), false)) return false;
            }
        }
    }

    if (_print.GetIsCanceled()) return false;
    if (_parameters.getPerformPowerEvaluations()) {
        if (!runPowerEvaluations()) return false;
    }
    if (_print.GetIsCanceled()) return false;
    // if tree-only sequential scan, identify now which cuts signalled in current look
    if (_parameters.isSequentialScanTreeOnly()) {
        Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));
        for (auto cut : getCuts()) {
            // If this cut hasn't signalled in previous looks but is now, mark as signalling in this look.
            if (reportableCut(*cut) &&
                _sequential_statistic->testCutSignaled(static_cast<size_t>(cut->getID())) == 0 &&
                _sequential_statistic->testSignallingLLR(calcLogLikelihood->LogLikelihoodRatio(cut->getLogLikelihood())))
                _sequential_statistic->setCutSignaled(static_cast<size_t>(cut->getID()));
        }
    }
    time(&gEndTime); // get end time
    if (!reportResults(gStartTime, gEndTime)) return false;
    // create SequentialStatistic object if tree-only sequential scan
	if (_parameters.isSequentialScanTreeOnly()) {
		_print.Printf("Writing sequential scan data to cache files ...\n", BasePrint::P_STDOUT);
		_sequential_statistic->write(_parameters.getCountFileName(), _parameters.getControlFileName());
	}
    return true;
}

/** Runs power evaluations. */
bool ScanRunner::runPowerEvaluations() {
    SimulationVariables storeSimVarsCopy(_simVars);
    switch (_parameters.getCriticalValuesType()) {
        case Parameters::CV_MONTECARLO:
            // if simulations not already done in analysis stage, perform them now
            if (!_simVars.get_sim_count()) {
                _print.Printf("Doing the %d Monte Carlo simulations ...\n", BasePrint::P_STDOUT, _parameters.getNumReplicationsRequested());
                std::shared_ptr<AbstractRandomizer> randomizer(AbstractRandomizer::getNewRandomizer(*this));
                if (_parameters.isReadingSimulationData())
                    randomizer->setReading(_parameters.getInputSimulationsFilename());
                if (_parameters.isWritingSimulationData()) {
                    remove(_parameters.getOutputSimulationsFilename().c_str());
                    randomizer->setWriting(_parameters.getOutputSimulationsFilename());
                }
                if (!runsimulations(randomizer, _parameters.getNumReplicationsRequested(), false)) return false;
            }
            // sim vars to track those LLRs
            _simVars.reset(_critical_values->getAlpha05().second);
            _simVars.add_additional_mlc(_critical_values->getAlpha01().second);
            _simVars.add_additional_mlc(_critical_values->getAlpha001().second);
            break;
        case Parameters::CV_POWER_VALUES:
            // sim vars to track those LLRs
            _simVars.reset(_parameters.getCriticalValue05());
            _simVars.add_additional_mlc(_parameters.getCriticalValue01());
            _simVars.add_additional_mlc(_parameters.getCriticalValue001());
            break;
        default: throw prg_error("Unknown type '%d'.", "runPowerEvaluations()", _parameters.getCriticalValuesType());
    };
    if (_print.GetIsCanceled()) return false;
    // read power evaluation adjustments
    RiskAdjustmentsContainer_t riskAdjustments;
    if (!readRelativeRisksAdjustments(_parameters.getPowerEvaluationAltHypothesisFilename(), riskAdjustments, false))
        throw resolvable_error("There were problems reading the alternative hypothesis file.", "runPowerEvaluations()");
    if (!riskAdjustments.size())
        throw resolvable_error("Power evaluations can not be performed. No adjustments found in the alternative hypothesis file.");
    SimulationVariables simVarsCopy(_simVars);
    for (size_t t=0; t < riskAdjustments.size(); ++t) {
        _print.Printf("\nDoing the alternative replications for power set %d\n", BasePrint::P_STDOUT, t+1);
        std::shared_ptr<AbstractRandomizer> core_randomizer;
        if (_parameters.getModelType() == Parameters::BERNOULLI_TREE && _parameters.getConditionalType() == Parameters::TOTALCASES) {
            // Randomization is specialized for the conditional Bernoulli and power evaluations.
            // calculate the number of individuals in the nodes with an excess risk
            unsigned int n1=0;
            const AdjustmentsContainer_t& adj = riskAdjustments[t]->get();
            double rsk_adjustment = adj.begin()->second.begin()->getRelativeRisk();
            for (AdjustmentsContainer_t::const_iterator itr=adj.begin(); itr != adj.end(); ++itr) {
                n1 += static_cast<unsigned int>(_Nodes[itr->first]->getIntN());
                if (!macro_equal(itr->second.begin()->getRelativeRisk(), rsk_adjustment, DBL_CMP_TOLERANCE))
                    throw resolvable_error("For the conditional Bernoulli model, the relative risks must be the same for all nodes in each power set in the alternative hypothesis file.");
            }
            // Verify that event probability is less than the alternative hypothesis.
            if (macro_less_than(adj.begin()->second.begin()->getRelativeRisk(), _parameters.getPowerBaselineProbability(), DBL_CMP_TOLERANCE))
                throw resolvable_error("The relative risks in power set %d, of the alternative hypothesis file, is less than the baseline event probability.", t+1);

            // Check that values for p0, p1 and total cases is reasonable in terms of actual data.
            double z = _parameters.getPowerZ();
            double C = getTotalC();
            double N = static_cast<double>(getTotalC() + getTotalControls());
            double p0 = _parameters.getPowerBaselineProbability();
            double p1 = riskAdjustments[t]->get().begin()->second.begin()->getRelativeRisk();
            double p = (n1*p1+(N-n1)*p0)/N;
            BinomialGenerator bg;
            double z_check = bg.getBinomialDistributionProbability(static_cast<unsigned int>(C), static_cast<unsigned int>(N), p);
            if (!(z < z_check && z_check < 1.0 - z)) {
                double X = (n1 * p1 + (N - n1) * p0);
                throw resolvable_error("\nWith the specified null and alternative hypotheses in power set %d, the expected number of cases is %.1lf,\n"
                                       "but the observed number of cases is %d, which is unrealistic for the null and alternative hypotheses specified.\n"
                                       "Please specify either a total number of observed cases to be approximately %.1lf, or, change the null and/or\n"
                                       "alternative hypothesis so that the expected number of cases, n1 * p1 + (N - n1) * p0 is approximately %d.\n"
                                       "Current values are: n1 = %d, p1 = %g, N = %d, p0 = %g.\n",
                                       t+1, X, getTotalC(), X, getTotalC(), n1, p1, static_cast<unsigned int>(N), p0);
            }
            core_randomizer.reset(new ConditionalBernoulliAlternativeHypothesisRandomizer(getNodes(), *riskAdjustments[t],
                                                                                          getTotalC(), getTotalControls(),
                                                                                          _parameters.getPowerBaselineProbability(), 
                                                                                          riskAdjustments[t]->get().begin()->second.begin()->getRelativeRisk()/*risk is required to be same for all nodes*/,
                                                                                          n1, *this, _parameters.getRandomizationSeed()));
        } else if (Parameters::isTemporalScanType(_parameters.getScanType())) {
            // Randomization is specialized for the tree-time/time-only scans and power evaluations.
            core_randomizer.reset(new TemporalAlternativeHypothesisRandomizer(*this, _parameters.getRandomizationSeed()));
        } else {
            // Use the same randomizer as the null hypothesis randomization.
            core_randomizer.reset(AbstractRandomizer::getNewRandomizer(*this));
        }
        std::shared_ptr<AbstractRandomizer> randomizer(new AlternativeHypothesisRandomizater(getNodes(), core_randomizer, *riskAdjustments[t], _parameters, _TotalC, _has_multi_parent_nodes, _parameters.getRandomizationSeed()));
        if (_parameters.isWritingSimulationData()) {
            if (t == 0 && _parameters.getCriticalValuesType() == Parameters::CV_POWER_VALUES)
                // if we didn't perform monte carlo simulations, truncate simulations write file on first power simulation
                remove(_parameters.getOutputSimulationsFilename().c_str());
            randomizer->setWriting(_parameters.getOutputSimulationsFilename());
        }
        if (!runsimulations(randomizer, _parameters.getPowerEvaluationReplications(), true, static_cast<unsigned int>(t))) return false;
        _power_estimations.push_back(PowerEstimationSet_t(static_cast<double>(_simVars.get_llr_counters().at(0).second)/static_cast<double>(_parameters.getPowerEvaluationReplications()),
                                                          static_cast<double>(_simVars.get_llr_counters().at(1).second)/static_cast<double>(_parameters.getPowerEvaluationReplications()),
                                                          static_cast<double>(_simVars.get_llr_counters().at(2).second)/static_cast<double>(_parameters.getPowerEvaluationReplications())));
        // reset simulation variables for next power estimation iteration
        _simVars = simVarsCopy;
    }
    _simVars = storeSimVarsCopy;
    return true;
}

/** DOING THE MONTE CARLO SIMULATIONS */
bool ScanRunner::runsimulations(std::shared_ptr<AbstractRandomizer> randomizer, unsigned int num_relica, bool isPowerStep, unsigned int iteration) {
    const char* sReplicationFormatString;
    if (_parameters.getModelType() == Parameters::SIGNED_RANK)
        sReplicationFormatString = "The result of Monte Carlo replica #%u of %u replications is: %.0lf\n";
    else 
        sReplicationFormatString = "The result of Monte Carlo replica #%u of %u replications is: %lf\n";
    unsigned long ulParallelProcessCount = std::min(_parameters.getNumParallelProcessesToExecute(), num_relica);

    try {
        PrintQueue lclPrintDirection(_print, false);
        MCSimJobSource jobSource(::GetCurrentTime_HighResolution(), lclPrintDirection, sReplicationFormatString, *this, num_relica, isPowerStep, iteration);
        typedef contractor<MCSimJobSource> contractor_type;
        contractor_type theContractor(jobSource);

        std::deque<std::shared_ptr<AbstractRandomizer> > _randomizers;
        _randomizers.push_back(randomizer);
        for (unsigned u=1; u < ulParallelProcessCount; ++u) {
            _randomizers.push_back(std::shared_ptr<AbstractRandomizer>(randomizer->clone()));
        }

        // run threads:
        boost::thread_group tg;
        boost::mutex        thread_mutex;
        for (unsigned u=0; u < ulParallelProcessCount; ++u) {
            try {
                MCSimSuccessiveFunctor mcsf(thread_mutex, _randomizers.at(u), *this);
                tg.create_thread(subcontractor<contractor_type,MCSimSuccessiveFunctor>(theContractor,mcsf));
            } catch (std::bad_alloc &) {
                if (u == 0) throw; // if this is the first thread, re-throw exception
                _print.Printf("Notice: Insufficient memory to create %u%s parallel simulation ... continuing analysis with %u parallel simulations.\n", BasePrint::P_NOTICE, u + 1, (u == 1 ? "nd" : (u == 2 ? "rd" : "th")), u);
                break;
            } catch (prg_exception& x) {
                if (u == 0) throw; // if this is the first thread, re-throw exception
                _print.Printf("Error: Program exception occurred creating %u%s parallel simulation ... continuing analysis with %u parallel simulations.\nException:%s\n", BasePrint::P_ERROR, u + 1, (u == 1 ? "nd" : (u == 2 ? "rd" : "th")), u, x.what());
                break;
            } catch (...) {
                if (u == 0) throw prg_error("Unknown program error occurred.\n","runsimulations()"); // if this is the first thread, throw exception
                _print.Printf("Error: Unknown program exception occurred creating %u%s parallel simulation ... continuing analysis with %u parallel simulations.\n", BasePrint::P_ERROR, u + 1, (u == 1 ? "nd" : (u == 2 ? "rd" : "th")), u);
                break;
            }
        }
        tg.join_all();

        // propagate exceptions if needed
        theContractor.throw_unhandled_exception();
        jobSource.Assert_NoExceptionsCaught();
        if (jobSource.GetUnregisteredJobCount() > 0)
            throw prg_error("At least %d jobs remain uncompleted.", "ScanRunner", jobSource.GetUnregisteredJobCount());
    } catch (prg_exception& x) {
        x.addTrace("runsimulations()","ScanRunner");
        throw;
    }
    return true;
}

/** DOING THE MONTE CARLO SIMULATIONS */
bool ScanRunner::runsequentialsimulations(unsigned int num_relica) {
    const char * sReplicationFormatString = "The result of Monte Carlo replica #%u of %u replications is: %lf\n";
    unsigned long ulParallelProcessCount = std::min(_parameters.getNumParallelProcessesToExecute(), num_relica);

    try {
        PrintQueue lclPrintDirection(_print, false);
        MCSimJobSource jobSource(::GetCurrentTime_HighResolution(), lclPrintDirection, sReplicationFormatString, *this, num_relica, false);
        typedef contractor<MCSimJobSource> contractor_type;
        contractor_type theContractor(jobSource);

        std::shared_ptr<SequentialFileDataSource> source;
        std::shared_ptr<SequentialScanLoglikelihoodRatioWriter> sequential_writer;
        std::string buffer;
        if (validateFileAccess(SequentialScanLoglikelihoodRatioWriter::getFilename(_parameters, buffer), false)) {
            source.reset(new SequentialFileDataSource(buffer, _parameters));
            source->gotoFirstRecord();
            // If reading sequential LLR values from file data source, limit to one thread to simply reading file.
            ulParallelProcessCount = 1;
        } else {
            sequential_writer.reset(new SequentialScanLoglikelihoodRatioWriter(*this));
        }

        // run threads:
        boost::thread_group tg;
        boost::mutex thread_mutex;
        for (unsigned u=0; u < ulParallelProcessCount; ++u) {
            try {
                if (source.get()) {
                    SequentialReadMCSimSuccessiveFunctor mcsf(thread_mutex, *this, source);
                    tg.create_thread(subcontractor<contractor_type,SequentialReadMCSimSuccessiveFunctor>(theContractor,mcsf));
                } else {
                    SequentialMCSimSuccessiveFunctor mcsf(thread_mutex, *this, sequential_writer);
                    tg.create_thread(subcontractor<contractor_type,SequentialMCSimSuccessiveFunctor>(theContractor,mcsf));
                }
            } catch (std::bad_alloc &) {
                if (u == 0) throw; // if this is the first thread, re-throw exception
                _print.Printf("Notice: Insufficient memory to create %u%s parallel simulation ... continuing analysis with %u parallel simulations.\n", BasePrint::P_NOTICE, u + 1, (u == 1 ? "nd" : (u == 2 ? "rd" : "th")), u);
                break;
            } catch (prg_exception& x) {
                if (u == 0) throw; // if this is the first thread, re-throw exception
                _print.Printf("Error: Program exception occurred creating %u%s parallel simulation ... continuing analysis with %u parallel simulations.\nException:%s\n", BasePrint::P_ERROR, u + 1, (u == 1 ? "nd" : (u == 2 ? "rd" : "th")), u, x.what());
                break;
            } catch (...) {
                if (u == 0) throw prg_error("Unknown program error occurred.\n","runsimulations()"); // if this is the first thread, throw exception
                _print.Printf("Error: Unknown program exception occurred creating %u%s parallel simulation ... continuing analysis with %u parallel simulations.\n", BasePrint::P_ERROR, u + 1, (u == 1 ? "nd" : (u == 2 ? "rd" : "th")), u);
                break;
            }
        }
        tg.join_all();

        // propagate exceptions if needed
        theContractor.throw_unhandled_exception();
        jobSource.Assert_NoExceptionsCaught();
        if (jobSource.GetUnregisteredJobCount() > 0)
            throw prg_error("At least %d jobs remain uncompleted.", "ScanRunner", jobSource.GetUnregisteredJobCount());
    } catch (prg_exception& x) {
        x.addTrace("runsequentialsimulations()","ScanRunner");
        throw;
    }
    return true;
}

/** Determines number of cuts in all nodes, given each node's cut type. */
size_t ScanRunner::calculateCutsCount() const {
    size_t cuts = 0;
    for (NodeStructureContainer_t::const_iterator itr=_Nodes.begin(); itr != _Nodes.end(); ++itr) {
        if ((*itr)->getParents().size() == 0) // skip root nodes
            continue;
        Parameters::CutType cutType = (*itr)->getChildren().size() >= 2 ? (*itr)->getCutType() : Parameters::SIMPLE;
        size_t z = (*itr)->getChildren().size();
        switch (cutType) {
            case Parameters::SIMPLE : ++cuts; break;
            case Parameters::ORDINAL: cuts += z * (z - 1)/2 - 1; break;
            case Parameters::PAIRS: cuts += z * (z - 1)/2; break;
            case Parameters::TRIPLETS: cuts += z * (z - 1)/2 + static_cast<size_t>(getNumCombinations(static_cast<unsigned int>(z), 3)); break;
            //case Parameters::COMBINATORIAL: cuts += std::pow(2.0,z) - z - 2.0; break;
            default: throw prg_error("Unknown cut type (%d).", "scanTree()", cutType);
        };
    }
    //for(unsigned int k=0; k < cuts; k++) _Cut.push_back(new CutStructure());
    return cuts;
}

/** SCANNING THE TREE */
bool ScanRunner::scanTree() {
    _print.Printf("Scanning the tree ...\n", BasePrint::P_STDOUT);
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));

    for (size_t n=0; n < _Nodes.size(); ++n) {
        const NodeStructure& thisNode(*_Nodes[n]);
        if (isEvaluated(thisNode)) {
            // Always do simple cut for each node
            calculateCut(n, thisNode.getBrC(), thisNode.getBrN(), calcLogLikelihood);
            //if (thisNode.getChildren().size() == 0) continue;
            Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
            switch (cutType) {
                case Parameters::SIMPLE: break; // already done, regardless of specified node cut
                case Parameters::ORDINAL: {
                    CutStructure::CutChildContainer_t currentChildren;
                    // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                    for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                        const NodeStructure& firstChildNode(*(thisNode.getChildren()[i]));
                        currentChildren.clear();
                        currentChildren.push_back(firstChildNode.getID());
                        int sumBranchC=firstChildNode.getBrC();
                        double sumBranchN=firstChildNode.getBrN();
                        for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                            const NodeStructure& childNode(*(thisNode.getChildren()[j]));
                            currentChildren.push_back(childNode.getID());
                            sumBranchC += childNode.getBrC();
                            sumBranchN += childNode.getBrN();
                            CutStructure * cut = calculateCut(n, sumBranchC, sumBranchN, calcLogLikelihood);
                            if (cut) {
                                cut->setCutChildren(currentChildren);
                            }
                        }
                    }
                } break;
                case Parameters::PAIRS:
                    // Pair cuts: ABCD -> AB, AC, AD, BC, BD, CD
                    for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                        const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                        for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                            const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                            CutStructure * cut = calculateCut(n, startChildNode.getBrC() + stopChildNode.getBrC(), startChildNode.getBrN() + stopChildNode.getBrN(), calcLogLikelihood);
                            if (cut) {
                                cut->addCutChild(startChildNode.getID(), true);
                                cut->addCutChild(stopChildNode.getID());
                            }                            //++hits; printf("hits %d\n", hits);
                        }
                    } break;
                case Parameters::TRIPLETS:
                    // Triple cuts: ABCD -> AB, AC, ABC, AD, ABD, ACD, BC, BD, BCD, CD
                    for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                        const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                        for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                            const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                            CutStructure * cut = calculateCut(n, startChildNode.getBrC() + stopChildNode.getBrC(), startChildNode.getBrN() + stopChildNode.getBrN(), calcLogLikelihood);
                            if (cut) {
                                cut->addCutChild(startChildNode.getID(), true);
                                cut->addCutChild(stopChildNode.getID());
                            }
                            for (size_t k=i+1; k < j; ++k) {
                                const NodeStructure& middleChildNode(*(thisNode.getChildren()[k]));
                                //printf("Evaluating cut [%s,%s,%s]\n", startChildNode.getIdentifier().c_str(), middleChildNode.getIdentifier().c_str(), stopChildNode.getIdentifier().c_str());
                                cut = calculateCut(n, startChildNode.getBrC() + middleChildNode.getBrC() + stopChildNode.getBrC(), startChildNode.getBrN() + middleChildNode.getBrN() + stopChildNode.getBrN(), calcLogLikelihood);
                                if (cut) {
                                    cut->addCutChild(startChildNode.getID(), true);
                                    cut->addCutChild(middleChildNode.getID());
                                    cut->addCutChild(stopChildNode.getID());
                                }
                            }
                        }
                    } break;
                case Parameters::COMBINATORIAL:
                default: throw prg_error("Unknown cut type (%d).", "scanTree()", cutType);
            }
        }
    }
    rankCutsAndReportMostLikely();   
    return _Cut.size() != 0;
}

/** Scan the tree using the signed-rank model and produce candidate cuts. */
bool ScanRunner::scanTreeSignedRank() {
    _print.Printf("Scanning the tree ...\n", BasePrint::P_STDOUT);
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));

    for (size_t n = 0; n < _Nodes.size(); ++n) {
        const NodeStructure& thisNode(*_Nodes[n]);
        if (isEvaluated(thisNode)) {
            // Always do simple cut for each node
            calculateCut(n, thisNode.getSampleSiteDataBr(), calcLogLikelihood);
            //if (thisNode.getChildren().size() == 0) continue;
            Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
            switch (cutType) {
            case Parameters::SIMPLE: break; // already done, regardless of specified node cut
            case Parameters::ORDINAL: { // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                CutStructure::CutChildContainer_t currentChildren;
                // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                for (size_t i = 0; i < thisNode.getChildren().size() - 1; ++i) {
                    const NodeStructure& firstChildNode(*(thisNode.getChildren()[i]));
                    currentChildren.clear();
                    currentChildren.push_back(firstChildNode.getID());
                    SampleSiteMap_t accumulation = firstChildNode.getSampleSiteDataBr();
                    for (size_t j = i + 1; j < thisNode.getChildren().size(); ++j) {
                        const NodeStructure& childNode(*(thisNode.getChildren()[j]));
                        currentChildren.push_back(childNode.getID());
                        CutStructure* cut = calculateCut(n, combine(accumulation, childNode.getSampleSiteDataBr()), calcLogLikelihood);
                        if (cut) cut->setCutChildren(currentChildren);
                    }
                }
            } break;
            case Parameters::PAIRS: {// Pair cuts: ABCD -> AB, AC, AD, BC, BD, CD
                for (size_t i = 0; i < thisNode.getChildren().size() - 1; ++i) {
                    const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                    for (size_t j = i + 1; j < thisNode.getChildren().size(); ++j) {
                        SampleSiteMap_t accumulation = startChildNode.getSampleSiteDataBr();
                        const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                        CutStructure* cut = calculateCut(n, combine(accumulation, stopChildNode.getSampleSiteDataBr()), calcLogLikelihood);
                        if (cut) {
                            cut->addCutChild(startChildNode.getID(), true);
                            cut->addCutChild(stopChildNode.getID());
                        }
                    }
                }
            } break;
            case Parameters::TRIPLETS: {// Triple cuts: ABCD -> AB, AC, ABC, AD, ABD, ACD, BC, BD, BCD, CD
                for (size_t i = 0; i < thisNode.getChildren().size() - 1; ++i) {
                    const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                    for (size_t j = i + 1; j < thisNode.getChildren().size(); ++j) {
                        SampleSiteMap_t accumulation = startChildNode.getSampleSiteDataBr();
                        const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                        CutStructure* cut = calculateCut(n, combine(accumulation, stopChildNode.getSampleSiteDataBr()), calcLogLikelihood);
                        if (cut) {
                            cut->addCutChild(startChildNode.getID(), true);
                            cut->addCutChild(stopChildNode.getID());
                        }
                        for (size_t k = i + 1; k < j; ++k) {
                            const NodeStructure& middleChildNode(*(thisNode.getChildren()[k]));
                            SampleSiteMap_t accumulationStartStop = accumulation;
                            //printf("Evaluating cut [%s,%s,%s]\n", startChildNode.getIdentifier().c_str(), middleChildNode.getIdentifier().c_str(), stopChildNode.getIdentifier().c_str());
                            cut = calculateCut(n, combine(accumulationStartStop, middleChildNode.getSampleSiteDataBr()), calcLogLikelihood);
                            if (cut) {
                                cut->addCutChild(startChildNode.getID(), true);
                                cut->addCutChild(middleChildNode.getID());
                                cut->addCutChild(stopChildNode.getID());
                            }
                        }
                    }
                }
            } break;
            case Parameters::COMBINATORIAL:
                default: throw prg_error("Unknown cut type (%d).", "scanTreeSignedRank()", cutType);
            }
        }
    }
    rankCutsAndReportMostLikely();
    return _Cut.size() != 0;
}

/** SCANNING THE TREE for temporal model */
bool ScanRunner::scanTreeTemporalConditionNode() {
    _print.Printf("Scanning the tree ...\n", BasePrint::P_STDOUT);
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));

    // Define the start and end windows with the zero index offset already incorporated.
    DataTimeRange startWindow(temporalStartRange().getStart() + _zero_translation_additive, temporalStartRange().getEnd() + _zero_translation_additive),
                  endWindow(temporalEndRange().getStart() + _zero_translation_additive, temporalEndRange().getEnd() + _zero_translation_additive);
    // Define the minimum and maximum window lengths.
    std::shared_ptr<AbstractWindowLength> window(getNewWindowLength());
    int iWindowStart, iMinWindowStart, iWindowEnd, iMaxEndWindow;

    for (size_t n=0; n < _Nodes.size(); ++n) {
        if (isEvaluated(*_Nodes[n])) {
            const NodeStructure& thisNode(*(_Nodes[n]));
            // always do simple cut
            iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
            for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                    //_print.Printf("%d to %d\n", BasePrint::P_STDOUT,iWindowStart, iWindowEnd);
                    calculateCut(n, thisNode.getBrC_C()[iWindowStart] - thisNode.getBrC_C()[iWindowEnd + 1], static_cast<NodeStructure::expected_t>(thisNode.getBrC()), calcLogLikelihood, iWindowStart, iWindowEnd);
                }
            }
            //if (thisNode.getChildren().size() == 0) continue;
            Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
            switch (cutType) {
                case Parameters::SIMPLE: break; // already done, regardless of specified node cut
                case Parameters::ORDINAL: {
                    // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                    CutStructure::CutChildContainer_t currentChildren;
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& firstChildNode(*(thisNode.getChildren()[i]));
                                currentChildren.clear();
                                currentChildren.push_back(firstChildNode.getID());
                                NodeStructure::count_t branchWindow = firstChildNode.getBrC_C()[iWindowStart] - firstChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t branchSum = static_cast<NodeStructure::expected_t>(firstChildNode.getBrC());
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& childNode(*(thisNode.getChildren()[j]));
                                    currentChildren.push_back(childNode.getID());
                                    branchWindow += childNode.getBrC_C()[iWindowStart] - childNode.getBrC_C()[iWindowEnd + 1];
                                    branchSum += static_cast<NodeStructure::expected_t>(childNode.getBrC());
                                    CutStructure * cut = calculateCut(n, branchWindow, branchSum, calcLogLikelihood, iWindowStart, iWindowEnd);
                                    if (cut) {
                                        cut->setCutChildren(currentChildren);
                                    }
                                }
                            }
                        }
                    }
                } break;
                case Parameters::PAIRS:
                    // Pair cuts: ABCD -> AB, AC, AD, BC, BD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                NodeStructure::count_t startBranchWindow = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t startBranchSum = static_cast<NodeStructure::expected_t>(startChildNode.getBrC());
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t stopBranchWindow = stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                    NodeStructure::expected_t stopBranchSum = static_cast<NodeStructure::expected_t>(stopChildNode.getBrC());
                                    CutStructure * cut = calculateCut(n, startBranchWindow + stopBranchWindow, startBranchSum + stopBranchSum, calcLogLikelihood, iWindowStart, iWindowEnd);
                                    if (cut) {
                                        cut->addCutChild(startChildNode.getID(), true);
                                        cut->addCutChild(stopChildNode.getID());
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::TRIPLETS:
                    // Triple cuts: ABCD -> AB, AC, ABC, AD, ABD, ACD, BC, BD, BCD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                NodeStructure::count_t startBranchWindow = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t startBranchSum = static_cast<NodeStructure::expected_t>(startChildNode.getBrC());
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t stopBranchWindow = stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                    NodeStructure::expected_t stopBranchSum = static_cast<NodeStructure::expected_t>(stopChildNode.getBrC());
                                    CutStructure * cut = calculateCut(n, startBranchWindow + stopBranchWindow, startBranchSum + stopBranchSum, calcLogLikelihood, iWindowStart, iWindowEnd);
                                    if (cut) {
                                        cut->addCutChild(startChildNode.getID(), true);
                                        cut->addCutChild(stopChildNode.getID());
                                    }
                                    for (size_t k=i+1; k < j; ++k) {
                                        const NodeStructure& middleChildNode(*(thisNode.getChildren()[k]));
                                        NodeStructure::count_t middleBranchWindow = middleChildNode.getBrC_C()[iWindowStart] - middleChildNode.getBrC_C()[iWindowEnd + 1];
                                        NodeStructure::expected_t middleBranchSum = static_cast<NodeStructure::expected_t>(middleChildNode.getBrC());
                                        CutStructure * cut = calculateCut(n, startBranchWindow + middleBranchWindow + stopBranchWindow, startBranchSum + middleBranchSum + stopBranchSum, calcLogLikelihood, iWindowStart, iWindowEnd);
                                        if (cut) {
                                            cut->addCutChild(startChildNode.getID(), true);
                                            cut->addCutChild(middleChildNode.getID());
                                            cut->addCutChild(stopChildNode.getID());
                                        }
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::COMBINATORIAL:
                default: throw prg_error("Unknown cut type (%d).", __func__, cutType);
            }
        }
    }   
    rankCutsAndReportMostLikely();
    return _Cut.size() != 0;
}


/** SCANNING THE TREE for temporal model conditioned on node and censored. */
bool ScanRunner::scanTreeTemporalConditionNodeCensored() {
    _print.Printf("Scanning the tree ...\n", BasePrint::P_STDOUT);
   Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));

    // Define the start and end windows with the zero index offset already incorporated.
    DataTimeRange startWindow(temporalStartRange().getStart() + _zero_translation_additive, temporalStartRange().getEnd() + _zero_translation_additive),
                  endWindow(temporalEndRange().getStart() + _zero_translation_additive, temporalEndRange().getEnd() + _zero_translation_additive);
    // Define the minimum and maximum window lengths.
    std::shared_ptr<AbstractWindowLength> window(getNewWindowLength());
    int iWindowStart, iMinWindowStart, iWindowEnd, iMaxEndWindow;
    for (size_t n = 0; n < _Nodes.size(); ++n) {
        if (isEvaluated(*_Nodes[n])) {
            const NodeStructure& thisNode(*(_Nodes[n]));
            // always do simple cut
            iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
            for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart, thisNode.getMinCensoredBr());
                for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                    calculateCut(n, thisNode.getBrC_C()[iWindowStart] - thisNode.getBrC_C()[iWindowEnd + 1], 
                                    thisNode.getBrN_C()[iWindowStart] - thisNode.getBrN_C()[iWindowEnd + 1], 
                                    thisNode.getBrC(), thisNode.getBrN(), calcLogLikelihood, iWindowStart, iWindowEnd);
                }
            }
            //if (thisNode.getChildren().size() == 0) continue;
            Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
            switch (cutType) {
            case Parameters::SIMPLE: break; // already done, regardless of specified node cut
            case Parameters::ORDINAL: {
                // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                CutStructure::CutChildContainer_t currentChildren;
                iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                    window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart, thisNode.getMinCensoredBr());
                    for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                        for (size_t i = 0; i < thisNode.getChildren().size() - 1; ++i) {
                            const NodeStructure& firstChildNode(*(thisNode.getChildren()[i]));
                            currentChildren.clear();
                            currentChildren.push_back(firstChildNode.getID());
                            NodeStructure::count_t branchWindow = firstChildNode.getBrC_C()[iWindowStart] - firstChildNode.getBrC_C()[iWindowEnd + 1];
                            NodeStructure::expected_t branchSum = firstChildNode.getBrN_C()[iWindowStart] - firstChildNode.getBrN_C()[iWindowEnd + 1];
                            NodeStructure::count_t branchCTotal = firstChildNode.getBrC();
                            NodeStructure::expected_t branchNTotal = firstChildNode.getBrN();
                            for (size_t j = i + 1; j < thisNode.getChildren().size(); ++j) {
                                const NodeStructure& childNode(*(thisNode.getChildren()[j]));
                                currentChildren.push_back(childNode.getID());
                                branchWindow += childNode.getBrC_C()[iWindowStart] - childNode.getBrC_C()[iWindowEnd + 1];
                                branchSum += childNode.getBrN_C()[iWindowStart] - childNode.getBrN_C()[iWindowEnd + 1];
                                branchCTotal += childNode.getBrC();
                                branchNTotal += childNode.getBrN();
                                CutStructure * cut = calculateCut(n, branchWindow, branchSum, branchCTotal, branchNTotal, calcLogLikelihood, iWindowStart, iWindowEnd);
                                if (cut) {
                                    cut->setCutChildren(currentChildren);
                                }
                            }
                        }
                    }
                }
            } break;
            case Parameters::PAIRS:
                // Pair cuts: ABCD -> AB, AC, AD, BC, BD, CD
                iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                    window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart, thisNode.getMinCensoredBr());
                    for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                        for (size_t i = 0; i < thisNode.getChildren().size() - 1; ++i) {
                            const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                            NodeStructure::count_t startBranchWindow = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                            NodeStructure::expected_t startBranchSum = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                            NodeStructure::count_t startBranchTotalC = startChildNode.getBrC();
                            NodeStructure::expected_t startBranchTotalN = startChildNode.getBrN();
                            for (size_t j = i + 1; j < thisNode.getChildren().size(); ++j) {
                                const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                NodeStructure::count_t stopBranchWindow = stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t stopBranchSum = stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1];
                                CutStructure * cut = calculateCut(n, startBranchWindow + stopBranchWindow, startBranchSum + stopBranchSum, 
                                                                  startBranchTotalC + stopChildNode.getBrC(), startBranchTotalN + stopChildNode.getBrN(),
                                                                  calcLogLikelihood, iWindowStart, iWindowEnd);
                                if (cut) {
                                    cut->addCutChild(startChildNode.getID(), true);
                                    cut->addCutChild(stopChildNode.getID());
                                }
                            }
                        }
                    }
                } break;
            case Parameters::TRIPLETS:
                // Triple cuts: ABCD -> AB, AC, ABC, AD, ABD, ACD, BC, BD, BCD, CD
                iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                    window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart, thisNode.getMinCensoredBr());
                    for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                        for (size_t i = 0; i < thisNode.getChildren().size() - 1; ++i) {
                            const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                            NodeStructure::count_t startBranchWindow = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                            NodeStructure::expected_t startBranchSum = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                            NodeStructure::count_t startBranchTotalC = startChildNode.getBrC();
                            NodeStructure::expected_t startBranchTotalN = startChildNode.getBrN();
                            for (size_t j = i + 1; j < thisNode.getChildren().size(); ++j) {
                                const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                NodeStructure::count_t stopBranchWindow = stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t stopBranchSum = stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1];
                                NodeStructure::count_t stopBranchTotalC = stopChildNode.getBrC();
                                NodeStructure::expected_t stopBranchTotalN = stopChildNode.getBrN();
                                CutStructure * cut = calculateCut(n, startBranchWindow + stopBranchWindow, startBranchSum + stopBranchSum, 
                                                                  startBranchTotalC + stopBranchTotalC, startBranchTotalN + stopBranchTotalN,
                                                                  calcLogLikelihood, iWindowStart, iWindowEnd);
                                if (cut) {
                                    cut->addCutChild(startChildNode.getID(), true);
                                    cut->addCutChild(stopChildNode.getID());
                                }
                                for (size_t k = i + 1; k < j; ++k) {
                                    const NodeStructure& middleChildNode(*(thisNode.getChildren()[k]));
                                    NodeStructure::count_t middleBranchWindow = middleChildNode.getBrC_C()[iWindowStart] - middleChildNode.getBrC_C()[iWindowEnd + 1];
                                    NodeStructure::expected_t middleBranchSum = middleChildNode.getBrN_C()[iWindowStart] - middleChildNode.getBrN_C()[iWindowEnd + 1];
                                    NodeStructure::count_t middleBranchTotalC = middleChildNode.getBrC();
                                    NodeStructure::expected_t middleBranchTotalN = middleChildNode.getBrN();
                                    CutStructure * cut = calculateCut(n, startBranchWindow + middleBranchWindow + stopBranchWindow, startBranchSum + middleBranchSum + stopBranchSum, 
                                                                      startBranchTotalC + middleBranchTotalC + stopBranchTotalC, startBranchTotalN + middleBranchTotalN + stopBranchTotalN,
                                                                      calcLogLikelihood, iWindowStart, iWindowEnd);
                                    if (cut) {
                                        cut->addCutChild(startChildNode.getID(), true);
                                        cut->addCutChild(middleChildNode.getID());
                                        cut->addCutChild(stopChildNode.getID());
                                    }
                                }
                            }
                        }
                    }
                } break;
            case Parameters::COMBINATORIAL:
            default: throw prg_error("Unknown cut type (%d).", __func__, cutType);
            }
        }
    }

    rankCutsAndReportMostLikely();
    return _Cut.size() != 0;
}

/** SCANNING THE TREE for tree-temporal model -- conditioned on the total cases across nodes and time, using hypergeometric distribution. */
bool ScanRunner::scanTreeTemporalConditionNodeTimeHypergeometric() {
    bool response = true;
    if (_parameters.isPerformingDayOfWeekAdjustment())
        response = scanTreeTemporalConditionNodeTimeHypergeometricDayOfWeek();
    else
        response = scanTreeTemporalConditionNodeTimeHypergeometricStandard();
    reportHypergeometricProbabilityCaches(getHypergeometricProbabilityLookup(), _parameters.isPerformingDayOfWeekAdjustment());
    return response;
}
/** SCANNING THE TREE for tree-temporal model -- conditioned on total cases, using scalar hypergeometric distribution. */
bool ScanRunner::scanTreeTemporalConditionNodeTimeHypergeometricStandard() {
    _print.Printf("Scanning the tree ...\n", BasePrint::P_STDOUT);
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));

    // Define the start and end windows with the zero index offset already incorporated.
    DataTimeRange startWindow(temporalStartRange().getStart() + _zero_translation_additive,
                              temporalStartRange().getEnd() + _zero_translation_additive),
                  endWindow(temporalEndRange().getStart() + _zero_translation_additive,
                            temporalEndRange().getEnd() + _zero_translation_additive);

    std::shared_ptr<AbstractWindowLength> window(getNewWindowLength());
    int  iWindowStart, iMinWindowStart, iWindowEnd, iMaxEndWindow;
    // First compile collection of cases in time window, over the whole geographical region. 
	TimeIntervalContainer_t casesByTime = _totalcases_by_timeinterval; // create cumulative cases by time interval data
    TreeScan::cumulative_backward(casesByTime);
    count_t cases_in_window = 0;
    std::set<count_t> cases_collection;
    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
    for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
            cases_in_window = static_cast<int>(casesByTime[iWindowStart] - casesByTime[iWindowEnd + 1]);
            if (cases_in_window) cases_collection.emplace(cases_in_window);
        }
    }
    window->reset();
    auto casesEvaluated=[&](NodeStructure::count_t spatialAreaCases) {
		// spatialAreaCases is the number of cases in the spatial area of the cluster, over all time.
        // Nothing to evaluate if fewer than 2 cases or if greater than total cases - 2.
        return spatialAreaCases >= 2 && spatialAreaCases <= _TotalC - 2;
    };
    // Initialize hypergeometric probability evaluation. Small C builds the dense
    // lookup; large C records scan state and evaluates requested tails on demand.
	_hypergeometric_probability_lookup.calculateHG(_parameters.getScanRateType(), cases_collection, _TotalC, !_parameters.getMemoizedHypergeometric(), _parameters.getNumParallelProcessesToExecute());

    const boost::posix_time::ptime constructionTime;
    const TreeStatistics& treestats = getTreeStatistics();
    unsigned int evaluated_nodes = 0;
    unsigned int estimateAt = std::max(static_cast<unsigned int>(static_cast<double>(treestats._num_nodes_evaluated) * 0.1), 10U);
    // Define the minimum and maximum window lengths.
    for (size_t n=0; n < _Nodes.size(); ++n) {
        if (isEvaluated(*_Nodes[n])) {
            const NodeStructure& thisNode(*(_Nodes[n]));
            int CB = thisNode.getBrC(); // the total number of cases assigned to branch B, over all time
            if (!casesEvaluated(CB)) continue;
            if (_print.GetIsCanceled()) return false;

            //_print.Printf("node %u evaluated_nodes = %u\n", BasePrint::P_STDOUT, n, evaluated_nodes);

            if (evaluated_nodes == 1 || evaluated_nodes % estimateAt)
                ::ReportTimeEstimate(constructionTime, treestats._num_nodes_evaluated, evaluated_nodes, &_print, true);

            // always do simple cut
            iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
            for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                    //_print.Printf("%d to %d\n", BasePrint::P_STDOUT,iWindowStart, iWindowEnd);
                    NodeStructure::count_t CWB = thisNode.getBrC_C()[iWindowStart] - thisNode.getBrC_C()[iWindowEnd + 1];
                    NodeStructure::expected_t NWB = thisNode.getBrN_C()[iWindowStart] - thisNode.getBrN_C()[iWindowEnd + 1];
                    calculateHypergeometricCut(n, 
                        CWB, NWB, calcLogLikelihood, iWindowStart, iWindowEnd, CB, casesByTime[iWindowStart] - casesByTime[iWindowEnd + 1]
                    );
                }
            }
            Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
            NodeStructure::count_t cutCWB = 0, cutCWB_2 = 0;
            NodeStructure::expected_t cutNWB = 0, cutNWB_2 = 0;
            switch (cutType) {
                case Parameters::SIMPLE: break; // already done, regardless of specified node cut
                case Parameters::ORDINAL: {
                    // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                    CutStructure::CutChildContainer_t currentChildren;
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            NodeStructure::count_t CW = casesByTime[iWindowStart] - casesByTime[iWindowEnd + 1];
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& firstChildNode(*(thisNode.getChildren()[i]));
                                int CB = firstChildNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                currentChildren.clear();
                                currentChildren.push_back(firstChildNode.getID());
                                NodeStructure::count_t CWB = firstChildNode.getBrC_C()[iWindowStart] - firstChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t NWB = firstChildNode.getBrN_C()[iWindowStart] - firstChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& childNode(*(thisNode.getChildren()[j]));
                                    currentChildren.push_back(childNode.getID());
									CB += childNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                    CWB += childNode.getBrC_C()[iWindowStart] - childNode.getBrC_C()[iWindowEnd + 1];
                                    NWB += childNode.getBrN_C()[iWindowStart] - childNode.getBrN_C()[iWindowEnd + 1];
                                    if (!casesEvaluated(CB)) continue;
                                    CutStructure * cut = calculateHypergeometricCut(n, CWB, NWB, calcLogLikelihood, iWindowStart, iWindowEnd, CB, CW);
                                    if (cut) cut->setCutChildren(currentChildren);
                                }
                            }
                        }
                    }
                } break;
                case Parameters::PAIRS:
                    // Pair cuts: ABCD -> AB, AC, AD, BC, BD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            NodeStructure::count_t CW = casesByTime[iWindowStart] - casesByTime[iWindowEnd + 1];
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                int CB = startChildNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                NodeStructure::count_t CWB = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t NWB = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t pairCB = CB + stopChildNode.getBrC();
                                    if (!casesEvaluated(pairCB)) continue;
                                    CutStructure * cut = calculateHypergeometricCut(n, 
                                        CWB + stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1],
                                        NWB + stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1],
                                        calcLogLikelihood, iWindowStart, iWindowEnd, pairCB, CW
                                    );
                                    if (cut) {
                                        cut->addCutChild(startChildNode.getID(), true);
                                        cut->addCutChild(stopChildNode.getID());
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::TRIPLETS:
                    // Triple cuts: ABCD -> AB, AC, ABC, AD, ABD, ACD, BC, BD, BCD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            NodeStructure::count_t CW = casesByTime[iWindowStart] - casesByTime[iWindowEnd + 1];
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                int CB = startChildNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                NodeStructure::count_t CWB = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t NWB = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t pairCB = CB + stopChildNode.getBrC();
                                    cutCWB = CWB + stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                    cutNWB = NWB + stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1];
                                    if (casesEvaluated(pairCB)) {
                                        CutStructure* cut = calculateHypergeometricCut(n, cutCWB, cutNWB,
                                            calcLogLikelihood, iWindowStart, iWindowEnd, pairCB, CW
                                        );
                                        if (cut) {
                                            cut->addCutChild(startChildNode.getID(), true);
                                            cut->addCutChild(stopChildNode.getID());
                                        }
                                    }
                                    for (size_t k=i+1; k < j; ++k) {
                                        const NodeStructure& middleChildNode(*(thisNode.getChildren()[k]));
                                        NodeStructure::count_t tripleCB = pairCB + middleChildNode.getBrC();
                                        //printf("Evaluating cut [%s,%s,%s]\n", startChildNode.getIdentifier().c_str(), middleChildNode.getIdentifier().c_str(), stopChildNode.getIdentifier().c_str());
                                        if (casesEvaluated(tripleCB)) {
                                            CutStructure* cut = calculateHypergeometricCut(n, cutCWB + middleChildNode.getBrC_C()[iWindowStart] - middleChildNode.getBrC_C()[iWindowEnd + 1],
                                                cutNWB + middleChildNode.getBrN_C()[iWindowStart] - middleChildNode.getBrN_C()[iWindowEnd + 1],
                                                calcLogLikelihood, iWindowStart, iWindowEnd, tripleCB, CW
                                            );
                                            if (cut) {
                                                cut->addCutChild(startChildNode.getID(), true);
                                                cut->addCutChild(middleChildNode.getID());
                                                cut->addCutChild(stopChildNode.getID());
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::COMBINATORIAL:
                default: throw prg_error("Unknown cut type (%d).", __func__, cutType);
            }
            ++evaluated_nodes;
        }
    }
    rankCutsAndReportMostLikely();
    return _Cut.size() != 0;
}


namespace {
    /** Elapsed time as m:ss, or h:mm:ss from an hour on. */
    std::string describeClock(double seconds) {
        const long long total = static_cast<long long>(std::max(0.0, seconds));
        char text[32];
        if (total >= 3600) std::snprintf(text, sizeof(text), "%lld:%02lld:%02lld", total / 3600, (total / 60) % 60, total % 60);
        else std::snprintf(text, sizeof(text), "%lld:%02lld", total / 60, total % 60);
        return text;
    }
    /** An estimate of time remaining in words, rounded up to the minute. */
    std::string describeTimeRemaining(double seconds) {
        if (seconds < 60.0) return "less than a minute remaining";
        const long long minutes = static_cast<long long>(std::ceil(seconds / 60.0));
        char text[64];
        if (minutes < 60) std::snprintf(text, sizeof(text), "about %lld minute%s remaining", minutes, minutes == 1 ? "" : "s");
        else std::snprintf(text, sizeof(text), "about %lld hour%s %lld minute%s remaining", minutes / 60, minutes / 60 == 1 ? "" : "s",
                           minutes % 60, minutes % 60 == 1 ? "" : "s");
        return text;
    }
}

/** Key census (step 1 of the prebuild plan): a read-only walk over every candidate cut x window of the hybrid
    day-of-week scan, collecting the distinct hybrid margin keys that would take the general (mixed) path, with no
    distribution built and no result changed.

    The walk follows scanTreeTemporalConditionNodeTimeHypergeometricDayOfWeek candidate for candidate - the same
    nodes, cut types, child combinations and windows, in the same order - and sorts each candidate into up to three
    nested sets of keys:
      requested  - passes every filter the observed scan applies, including the rate check on the realized window
                   count: exactly the keys the observed scan requests, so its size must equal the observed scan's
                   hybrid build count;
      realFilter - passes the observed scan's branch-case filters (node evaluation minimum, casesEvaluated), with no
                   rate check: every key a replica could request if it had the real data's branch cases;
      superset   - no branch-case filter at all, since a replica's branch cases differ from the real ones: every key
                   any simulation could request. This is what a prebuild would build.
    Node-level checks that depend only on the tree (node.isEvaluated(), two or more children for a combination cut)
    apply to all three. Must be kept in step with the observed scan and with MCSimSuccessiveFunctor's hybrid scan. */
ScanRunner::HybridKeyCensus ScanRunner::collectHybridKeys() const {
    typedef HypergeometricProbabilityLookup::HybridMarginKey Key;
    typedef std::unordered_set<Key, HypergeometricProbabilityLookup::HybridMarginKeyHash> KeySet;
    const HypergeometricProbabilityLookup& lookup = _hypergeometric_probability_lookup;
    const HypergeometricProbabilityLookup::HybridPopulationMargins& population = lookup.getHybridPopulation();
    const Parameters::ScanRateType scanrate = _parameters.getScanRateType();
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));
    AbstractLoglikelihood::SCANRATE_UNCOND_FUNCPTR pRateCheck = calcLogLikelihood->_uncond_of_interest;

    HybridKeyCensus census;
    KeySet realFilter, superset;
    // requested: each key the observed scan asks for, with the distinct window counts x it asks of it.
    std::unordered_map<Key, std::vector<count_t>, HypergeometricProbabilityLookup::HybridMarginKeyHash> requested;
    const auto started = std::chrono::steady_clock::now();

    DataTimeRange startWindow(
        temporalStartRange().getStart() + _zero_translation_additive, temporalStartRange().getEnd() + _zero_translation_additive
    ), endWindow(
        temporalEndRange().getStart() + _zero_translation_additive, temporalEndRange().getEnd() + _zero_translation_additive
    );
    std::shared_ptr<AbstractWindowLength> window(getNewWindowLength());
    auto casesEvaluated = [&](NodeStructure::count_t spatialAreaCases) {
        return spatialAreaCases >= 2 && spatialAreaCases <= _TotalC - 2; // as in the observed scan
    };
    auto addCasesByDay = [](HypergeometricProbabilityLookup::CountByDay_t& target, const HypergeometricProbabilityLookup::CountByDay_t& source) {
        for (size_t d = 0; d < target.size(); ++d) target[d] += source[d];
    };
    auto getWindowCasesByDay = [&](DataTimeRange::index_t startIdx, DataTimeRange::index_t endIdx) {
        HypergeometricProbabilityLookup::CountByDay_t counts = { 0, 0, 0, 0, 0, 0, 0 };
        for (DataTimeRange::index_t t = startIdx; t <= endIdx; ++t)
            counts[static_cast<size_t>(t) % counts.size()] += _totalcases_by_timeinterval[t];
        return counts;
    };
    // One candidate: CB is the cut's branch cases, nodeCB the scanned node's (for the evaluation minimum), CWB / NWB
    // the observed window count and expectation, which only the "requested" set uses.
    auto visit = [&](NodeStructure::count_t nodeCB, NodeStructure::count_t CB, NodeStructure::count_t CWB, double NWB,
                     const HypergeometricProbabilityLookup::CountByDay_t& windowByDay,
                     const HypergeometricProbabilityLookup::CountByDay_t& nonSparseByDay, NodeStructure::count_t sparseCases) {
        ++census.candidates;
        if (!lookup.isGeneralHybridCase(sparseCases)) { ++census.shortcutCandidates; return; }
        const Key key = { scanrate, windowByDay, nonSparseByDay, sparseCases };
        superset.insert(key);
        const bool realBranch = static_cast<unsigned int>(nodeCB) >= _node_evaluation_minimum && casesEvaluated(CB);
        if (!realBranch) return;
        realFilter.insert(key);
        // calculateHypergeometricCutHybrid: the evaluation minimum on the window count, then the rate check.
        if (CWB >= static_cast<NodeStructure::count_t>(_node_evaluation_minimum) && ((*calcLogLikelihood).*pRateCheck)(CWB, NWB)) {
            std::vector<count_t>& counts = requested[key];
            const count_t x = static_cast<count_t>(CWB);
            if (std::find(counts.begin(), counts.end(), x) == counts.end()) counts.push_back(x);
        }
    };

    int iWindowStart, iMinWindowStart, iWindowEnd, iMaxEndWindow;
    for (size_t n = 0; n < _Nodes.size(); ++n) {
        const NodeStructure& thisNode(*(_Nodes[n]));
        if (!thisNode.isEvaluated()) continue;      // fixed for every replica (ScanRunner::isEvaluated less the branch minimum)
        if (_parameters.getModelType() == Parameters::SIGNED_RANK) continue; // not a hybrid analysis
        const NodeStructure::count_t nodeCB = thisNode.getBrC();
        // The observed scan skips the whole node unless its own branch passes casesEvaluated; a replica decides that
        // from its own branch cases, so only the real-filter and requested sets apply it, through realBranch below.
        const bool nodeCasesEvaluated = casesEvaluated(nodeCB);
        auto visitNode = [&](NodeStructure::count_t CB, NodeStructure::count_t CWB, double NWB,
                             const HypergeometricProbabilityLookup::CountByDay_t& windowByDay,
                             const HypergeometricProbabilityLookup::CountByDay_t& nonSparseByDay, NodeStructure::count_t sparseCases) {
            // A failing node-level casesEvaluated rejects every candidate of the node in the observed scan.
            visit(nodeCasesEvaluated ? nodeCB : 0, nodeCasesEvaluated ? CB : 0, CWB, NWB, windowByDay, nonSparseByDay, sparseCases);
        };

        // simple cut
        iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
        for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
            window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
            for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                NodeStructure::count_t CWB = thisNode.getBrC_C()[iWindowStart] - thisNode.getBrC_C()[iWindowEnd + 1];
                double NWB = thisNode.getBrN_C()[iWindowStart] - thisNode.getBrN_C()[iWindowEnd + 1];
                visitNode(nodeCB, CWB, NWB, getWindowCasesByDay(iWindowStart, iWindowEnd), thisNode.getHybridNonSparseByDay(), thisNode.getHybridSparseCases());
            }
        }
        const Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
        const auto& children = thisNode.getChildren();
        switch (cutType) {
            case Parameters::SIMPLE: break;
            case Parameters::ORDINAL:
                iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                    window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                    for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                        const HypergeometricProbabilityLookup::CountByDay_t windowByDay = getWindowCasesByDay(iWindowStart, iWindowEnd);
                        for (size_t i = 0; i < children.size() - 1; ++i) {
                            const NodeStructure& first(*children[i]);
                            NodeStructure::count_t CB = first.getBrC();
                            HypergeometricProbabilityLookup::CountByDay_t A = first.getHybridNonSparseByDay();
                            NodeStructure::count_t B = first.getHybridSparseCases();
                            NodeStructure::count_t CWB = first.getBrC_C()[iWindowStart] - first.getBrC_C()[iWindowEnd + 1];
                            double NWB = first.getBrN_C()[iWindowStart] - first.getBrN_C()[iWindowEnd + 1];
                            for (size_t j = i + 1; j < children.size(); ++j) {
                                const NodeStructure& child(*children[j]);
                                CB += child.getBrC();
                                addCasesByDay(A, child.getHybridNonSparseByDay());
                                B += child.getHybridSparseCases();
                                CWB += child.getBrC_C()[iWindowStart] - child.getBrC_C()[iWindowEnd + 1];
                                NWB += child.getBrN_C()[iWindowStart] - child.getBrN_C()[iWindowEnd + 1];
                                visitNode(CB, CWB, NWB, windowByDay, A, B);
                            }
                        }
                    }
                } break;
            case Parameters::PAIRS:
                iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                    window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                    for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                        const HypergeometricProbabilityLookup::CountByDay_t windowByDay = getWindowCasesByDay(iWindowStart, iWindowEnd);
                        for (size_t i = 0; i < children.size() - 1; ++i) {
                            const NodeStructure& start(*children[i]);
                            NodeStructure::count_t CWB = start.getBrC_C()[iWindowStart] - start.getBrC_C()[iWindowEnd + 1];
                            double NWB = start.getBrN_C()[iWindowStart] - start.getBrN_C()[iWindowEnd + 1];
                            for (size_t j = i + 1; j < children.size(); ++j) {
                                const NodeStructure& stop(*children[j]);
                                HypergeometricProbabilityLookup::CountByDay_t A = start.getHybridNonSparseByDay();
                                addCasesByDay(A, stop.getHybridNonSparseByDay());
                                visitNode(start.getBrC() + stop.getBrC(),
                                          CWB + stop.getBrC_C()[iWindowStart] - stop.getBrC_C()[iWindowEnd + 1],
                                          NWB + stop.getBrN_C()[iWindowStart] - stop.getBrN_C()[iWindowEnd + 1],
                                          windowByDay, A, start.getHybridSparseCases() + stop.getHybridSparseCases());
                            }
                        }
                    }
                } break;
            case Parameters::TRIPLETS:
                iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                    window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                    for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                        const HypergeometricProbabilityLookup::CountByDay_t windowByDay = getWindowCasesByDay(iWindowStart, iWindowEnd);
                        for (size_t i = 0; i < children.size() - 1; ++i) {
                            const NodeStructure& start(*children[i]);
                            NodeStructure::count_t CWB = start.getBrC_C()[iWindowStart] - start.getBrC_C()[iWindowEnd + 1];
                            double NWB = start.getBrN_C()[iWindowStart] - start.getBrN_C()[iWindowEnd + 1];
                            for (size_t j = i + 1; j < children.size(); ++j) {
                                const NodeStructure& stop(*children[j]);
                                const NodeStructure::count_t pairCB = start.getBrC() + stop.getBrC();
                                const NodeStructure::count_t pairCWB = CWB + stop.getBrC_C()[iWindowStart] - stop.getBrC_C()[iWindowEnd + 1];
                                const double pairNWB = NWB + stop.getBrN_C()[iWindowStart] - stop.getBrN_C()[iWindowEnd + 1];
                                HypergeometricProbabilityLookup::CountByDay_t pairA = start.getHybridNonSparseByDay();
                                addCasesByDay(pairA, stop.getHybridNonSparseByDay());
                                const NodeStructure::count_t pairB = start.getHybridSparseCases() + stop.getHybridSparseCases();
                                visitNode(pairCB, pairCWB, pairNWB, windowByDay, pairA, pairB);
                                for (size_t k = i + 1; k < j; ++k) {
                                    const NodeStructure& middle(*children[k]);
                                    HypergeometricProbabilityLookup::CountByDay_t tripleA = pairA;
                                    addCasesByDay(tripleA, middle.getHybridNonSparseByDay());
                                    visitNode(pairCB + middle.getBrC(),
                                              pairCWB + middle.getBrC_C()[iWindowStart] - middle.getBrC_C()[iWindowEnd + 1],
                                              pairNWB + middle.getBrN_C()[iWindowStart] - middle.getBrN_C()[iWindowEnd + 1],
                                              windowByDay, tripleA, pairB + middle.getHybridSparseCases());
                                }
                            }
                        }
                    }
                } break;
            case Parameters::COMBINATORIAL:
            default: throw prg_error("Unknown cut type (%d).", __func__, cutType);
        }
    }

    census.requestedKeys = requested.size();
    census.realFilterKeys = realFilter.size();
    census.supersetKeys = superset.size();
    // Cost and memory of building every key of each set, from the fitted model; one pass over the superset.
    const double firstCutoff = lookup.getHybridTrimLadder().front(); // what a first build of each key reserves
    auto account = [&](const Key& key, HybridKeyCensus::Totals& totals) {
        const double seconds = HypergeometricProbabilityLookup::estimateHybridBuildCost(population, key.windowByDay, key.nonSparseByDay, key.sparseCases);
        const auto workspace = HypergeometricProbabilityLookup::estimateHybridWorkspace(population, key.windowByDay, key.nonSparseByDay, key.sparseCases, firstCutoff);
        totals.seconds += seconds;
        if (seconds > totals.largestSeconds) { totals.largestSeconds = seconds; totals.largestKey = key.toString(); }
        totals.largestWorkspaceBytes = std::max(totals.largestWorkspaceBytes, workspace.overflow ? std::numeric_limits<size_t>::max() : workspace.bytes);
        if (workspace.bytes > (static_cast<size_t>(100) << 20)) ++totals.keysOver100MB;
    };
    for (const Key& key : superset) {
        account(key, census.superset);
        if (realFilter.count(key)) account(key, census.realFilter);
        if (requested.count(key)) account(key, census.requested);
    }
    census.supersetKeyList.assign(superset.begin(), superset.end());
    census.observedAnswers.reserve(requested.size());
    for (auto& entry : requested) {
        census.observedAnswerCount += entry.second.size();
        census.observedAnswers.push_back({ entry.first, std::move(entry.second) });
    }
    census.walkSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return census;
}

/** Builds level 0 of every census key, and every finer level the observed scan's answers need, on all threads before
    the observed scan, so the scan and the simulations find them cached instead of building them, the observed scan on
    one thread. Both run in one work queue, so a key's finer levels start as soon as its first level is built. Results
    are identical with or without it: each key goes through the lookup's one build path. Set the environment variable
    TREESCAN_NO_HYBRID_PREBUILD to skip it (for timing comparisons). */
void ScanRunner::prebuildHybridDistributions(HybridKeyCensus& census) {
    if (std::getenv("TREESCAN_NO_HYBRID_PREBUILD")) {
        _print.Printf("Hybrid day-of-week prebuild skipped (TREESCAN_NO_HYBRID_PREBUILD is set).\n", BasePrint::P_STDOUT);
        return;
    }
    const unsigned int threads = std::max(1u, _parameters.getNumParallelProcessesToExecute());
    const double megabyte = 1024.0 * 1024.0;
    _print.Printf("Building %u day-of-week probability distributions on %u threads, with up to %.1f GB of workspace ...\n", BasePrint::P_STDOUT,
                  static_cast<unsigned int>(census.supersetKeyList.size()), threads,
                  static_cast<double>(_hypergeometric_probability_lookup.getHybridWorkspaceBudget()) / (1024.0 * megabyte));
    // A line after 15 seconds - enough for a first estimate of the time remaining - then one a minute, so a long
    // prebuild never looks hung. Progress is weighted by estimated build cost: the largest keys are built first, so a
    // count of distributions would say little. Once nothing is left to start, the line says how many builds remain.
    double nextReport = 15.0;
    auto progress = [&](const HypergeometricProbabilityLookup::HybridPrebuildProgress& now) {
        if (now.finished || now.elapsedSeconds < nextReport) return;
        nextReport = now.elapsedSeconds + 60.0;
        std::string remaining = now.remainingSeconds < 0.0 ? "estimating the time remaining" : describeTimeRemaining(now.remainingSeconds);
        std::string running;
        if (now.queueEmpty && now.threadsBuilding > 0)
            running = std::string(", ") + std::to_string(now.threadsBuilding) + (now.threadsBuilding == 1 ? " build" : " builds") + " still running";
        _print.Printf("  %.0f%% done, %s elapsed%s, %s\n", BasePrint::P_STDOUT, std::floor(100.0 * now.fractionDone),
                      describeClock(now.elapsedSeconds).c_str(), running.c_str(), remaining.c_str());
    };
    const size_t answerKeys = census.observedAnswers.size();
    HypergeometricProbabilityLookup::HybridPrebuildStatistics finer;
    const HypergeometricProbabilityLookup::HybridPrebuildStatistics statistics = _hypergeometric_probability_lookup.prebuildHybridDistributions(
        std::move(census.supersetKeyList), std::move(census.observedAnswers), threads, [&] { return _print.GetIsCanceled(); }, progress, &finer
    );
    census.supersetKeyList.clear();
    census.observedAnswers.clear();
    const double buildSeconds = statistics.buildSeconds + finer.buildSeconds;
    std::stringstream buffer;
    buffer << "Hybrid day-of-week prebuild: keys=" << statistics.keys << ", built=" << statistics.built
           << ", already cached=" << statistics.alreadyCached << ", impossible=" << statistics.impossible
           << ", not started=" << statistics.notStarted << std::endl
           << "  wall seconds=" << std::fixed << std::setprecision(1) << statistics.wallSeconds
           << ", build seconds=" << buildSeconds << " (first levels " << statistics.buildSeconds << ", estimated "
           << statistics.estimatedSeconds << " single-threaded; finer levels " << finer.buildSeconds << ")"
           << ", threads building on average=" << std::setprecision(2) << (statistics.wallSeconds > 0.0 ? buildSeconds / statistics.wallSeconds : 0.0)
           << " on " << statistics.threads << " threads" << std::endl
           << "  workspace estimates reserved at once, most MB=" << std::setprecision(1) << static_cast<double>(statistics.workspacePeakBytes) / megabyte
           << " of " << static_cast<double>(_hypergeometric_probability_lookup.getHybridWorkspaceBudget()) / megabyte
           << ", builds that waited for workspace=" << statistics.workspaceWaits
           << ", seconds waited (summed over threads)=" << statistics.workspaceWaitSeconds << std::endl;
    if (answerKeys) {
        const std::vector<double> ladder = _hypergeometric_probability_lookup.getHybridTrimLadder();
        buffer << "  finer levels for the observed scan: keys=" << answerKeys << " (" << census.observedAnswerCount
               << " answers), needing nothing more=" << finer.alreadyCached << ", not finished=" << finer.notStarted
               << ", builds=" << finer.built << " (cutoff: builds";
        for (size_t level = 0; level < ladder.size() && level < finer.levelBuilt.size(); ++level)
            buffer << (level ? "; " : " ") << std::scientific << std::setprecision(0) << ladder[level] << ": " << finer.levelBuilt[level];
        buffer << ")" << std::endl;
    }
    _print.Printf("%s", BasePrint::P_STDOUT, buffer.str().c_str());
}

/** Prints the key census. Diagnostic only. */
void ScanRunner::reportHybridKeyCensus(const HybridKeyCensus& census) const {
    const unsigned int threads = std::max(1u, _parameters.getNumParallelProcessesToExecute());
    const double megabyte = 1024.0 * 1024.0;
    std::stringstream buffer;
    buffer << "Hybrid day-of-week key census (no distributions built):" << std::endl
           << "  candidates=" << census.candidates << ", taking a shortcut=" << census.shortcutCandidates
           << ", walk seconds=" << std::fixed << std::setprecision(2) << census.walkSeconds << std::endl;
    auto line = [&](const char* name, size_t keys, const HybridKeyCensus::Totals& totals) {
        buffer << "  " << name << ": keys=" << keys << ", estimated build seconds=" << std::fixed << std::setprecision(0) << totals.seconds
               << " (" << std::setprecision(1) << totals.seconds / threads << " on " << threads << " threads)"
               << ", largest=" << std::setprecision(2) << totals.largestSeconds << " s"
               << ", largest estimated workspace MB=" << static_cast<double>(totals.largestWorkspaceBytes) / megabyte
               << ", keys over 100 MB=" << totals.keysOver100MB << std::endl;
    };
    line("requested by the observed scan", census.requestedKeys, census.requested);
    line("real branch filters, no rate check", census.realFilterKeys, census.realFilter);
    line("superset, no branch filters", census.supersetKeys, census.superset);
    if (!census.superset.largestKey.empty())
        buffer << "  largest key: " << census.superset.largestKey << std::endl;
    _print.Printf("%s", BasePrint::P_STDOUT, buffer.str().c_str());
}

/** SCANNING THE TREE for tree-temporal model -- conditioned on total cases, using DOW-adjusted hypergeometric distribution. */
bool ScanRunner::scanTreeTemporalConditionNodeTimeHypergeometricDayOfWeek() {
    _print.Printf("Scanning the tree ....\n", BasePrint::P_STDOUT);
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));
    // Define the start and end windows with the zero index offset already incorporated.
    DataTimeRange startWindow(
        temporalStartRange().getStart() + _zero_translation_additive, temporalStartRange().getEnd() + _zero_translation_additive
    ), endWindow(
        temporalEndRange().getStart() + _zero_translation_additive, temporalEndRange().getEnd() + _zero_translation_additive
    );
    // compile collection of cases in time window, over the whole geographical region. 
	TimeIntervalContainer_t casesByTime = _totalcases_by_timeinterval;
    TreeScan::cumulative_backward(casesByTime); // set to cumulative by time interval
    std::shared_ptr<AbstractWindowLength> window(getNewWindowLength());
    // compile collection of evaluated cases in time period - hypergeometric value T
    int  iWindowStart, iMinWindowStart, iWindowEnd, iMaxEndWindow;
    std::set<count_t> cases_collection;
    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
    for (iWindowEnd = endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
            count_t cases_in_window = static_cast<int>(casesByTime[iWindowStart] - casesByTime[iWindowEnd + 1]);
            if (cases_in_window) cases_collection.emplace(cases_in_window);
        }
    }
    window->reset(); // reset for actual cluster scan
    auto casesEvaluated=[&](NodeStructure::count_t spatialAreaCases) {
		// spatialAreaCases is the number of cases in the spatial area of the cluster, over all time.
        // Nothing to evaluate if fewer than 2 cases or if greater than total cases - 2.
        return spatialAreaCases >= 2 && spatialAreaCases <= _TotalC - 2;
    };
    // Initialize hypergeometric probability lookup structures.
	_hypergeometric_probability_lookup.calculateHG(_parameters.getScanRateType(), cases_collection, _TotalC, 
        !_parameters.getMemoizedHypergeometric(), _parameters.getNumParallelProcessesToExecute()
    );
    // Count the hybrid keys the scans can request, then build them all in parallel before the observed scan.
    if (_hypergeometric_probability_lookup.getHybridPopulation().anySparse()) {
        HybridKeyCensus census = collectHybridKeys();
        reportHybridKeyCensus(census);
        prebuildHybridDistributions(census);
        if (_print.GetIsCanceled()) return false;
    }
    // A cut is scored from its fixed hybrid margins (setupHybridDayOfWeekMargins), summed over the children that
    // make up the cut, exactly as the cut's case counts are summed. They are never derived from realized weekday counts.
    auto addCasesByDay = [](HypergeometricProbabilityLookup::CountByDay_t& target, const HypergeometricProbabilityLookup::CountByDay_t& source) {
        for (size_t d = 0; d < target.size(); ++d) target[d] += source[d];
    };
    // Converts a candidate time window into T_d values: total cases in the window on each day-of-week, summed over all spatial branches.
    auto getWindowCasesByDay = [&](DataTimeRange::index_t startIdx, DataTimeRange::index_t endIdx) {
        HypergeometricProbabilityLookup::CountByDay_t counts = { 0, 0, 0, 0, 0, 0, 0 };
        for (DataTimeRange::index_t t = startIdx; t <= endIdx; ++t)
            counts[static_cast<size_t>(t) % counts.size()] += _totalcases_by_timeinterval[t];
        return counts;
    };
    // scan each node
    const boost::posix_time::ptime constructionTime;
    const TreeStatistics& treestats = getTreeStatistics();
    unsigned int evaluated_nodes = 0;
    unsigned int estimateAt = std::max(static_cast<unsigned int>(static_cast<double>(treestats._num_nodes_evaluated) * 0.1), 10U);
    // Define the minimum and maximum window lengths.
    for (size_t n=0; n < _Nodes.size(); ++n) {

        //if ((n % 10000) == 0 || (_hypergeometric_probability_lookup._report_iteration_ /* && (n % 100) == 0*/))
        //    std::cout << "Scanning node " << (n + 1) << " of " << _Nodes.size() << std::endl;

        if (isEvaluated(*_Nodes[n])) {
            const NodeStructure& thisNode(*(_Nodes[n]));
            int CB = thisNode.getBrC(); // the total number of cases assigned to branch B, over all time
            if (!casesEvaluated(CB)) continue;
            if (_print.GetIsCanceled()) return false;
            if (evaluated_nodes == 1 || evaluated_nodes % estimateAt)
                ::ReportTimeEstimate(constructionTime, treestats._num_nodes_evaluated, evaluated_nodes, &_print, true);
            // always do simple cut
            iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
            for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                    //_print.Printf("%d to %d\n", BasePrint::P_STDOUT,iWindowStart, iWindowEnd);
                    NodeStructure::count_t CWB = thisNode.getBrC_C()[iWindowStart] - thisNode.getBrC_C()[iWindowEnd + 1];
                    NodeStructure::expected_t NWB = thisNode.getBrN_C()[iWindowStart] - thisNode.getBrN_C()[iWindowEnd + 1];
                    calculateHypergeometricCutHybrid(n, CWB, NWB, calcLogLikelihood, iWindowStart, iWindowEnd,
                        thisNode.getHybridNonSparseByDay(), thisNode.getHybridSparseCases(), getWindowCasesByDay(iWindowStart, iWindowEnd)
                    );
                }
            }
            // now scan node by specified cut, if any.
            Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
            NodeStructure::count_t cutCWB = 0, cutCWB_2 = 0;
            NodeStructure::expected_t cutNWB = 0, cutNWB_2 = 0;
            switch (cutType) {
                case Parameters::SIMPLE: break; // already done, regardless of specified node cut
                case Parameters::ORDINAL: {
                    // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                    CutStructure::CutChildContainer_t currentChildren;
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = getWindowCasesByDay(iWindowStart, iWindowEnd);
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& firstChildNode(*(thisNode.getChildren()[i]));
                                int CB = firstChildNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                HypergeometricProbabilityLookup::CountByDay_t cutNonSparseByDay = firstChildNode.getHybridNonSparseByDay();
                                NodeStructure::count_t cutSparseCases = firstChildNode.getHybridSparseCases();
                                currentChildren.clear();
                                currentChildren.push_back(firstChildNode.getID());
                                NodeStructure::count_t CWB = firstChildNode.getBrC_C()[iWindowStart] - firstChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t NWB = firstChildNode.getBrN_C()[iWindowStart] - firstChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& childNode(*(thisNode.getChildren()[j]));
                                    currentChildren.push_back(childNode.getID());
                                    CB += childNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                    addCasesByDay(cutNonSparseByDay, childNode.getHybridNonSparseByDay());
                                    cutSparseCases += childNode.getHybridSparseCases();
                                    CWB += childNode.getBrC_C()[iWindowStart] - childNode.getBrC_C()[iWindowEnd + 1];
                                    NWB += childNode.getBrN_C()[iWindowStart] - childNode.getBrN_C()[iWindowEnd + 1];
                                    if (!casesEvaluated(CB)) continue;
                                    CutStructure* cut = calculateHypergeometricCutHybrid(n,
                                        CWB, NWB, calcLogLikelihood, iWindowStart, iWindowEnd, cutNonSparseByDay, cutSparseCases, windowCasesByDay
                                    );
                                    if (cut) cut->setCutChildren(currentChildren);
                                }
                            }
                        }
                    }
                } break;
                case Parameters::PAIRS:
                    // Pair cuts: ABCD -> AB, AC, AD, BC, BD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = getWindowCasesByDay(iWindowStart, iWindowEnd);
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                int CB = startChildNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                NodeStructure::count_t CWB = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t NWB = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t pairCB = CB + stopChildNode.getBrC();
                                    if (!casesEvaluated(pairCB)) continue;
                                    HypergeometricProbabilityLookup::CountByDay_t pairNonSparseByDay = startChildNode.getHybridNonSparseByDay();
                                    addCasesByDay(pairNonSparseByDay, stopChildNode.getHybridNonSparseByDay());
                                    NodeStructure::count_t pairSparseCases = startChildNode.getHybridSparseCases() + stopChildNode.getHybridSparseCases();
                                    CutStructure* cut = calculateHypergeometricCutHybrid(n,
                                        CWB + stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1],
                                        NWB + stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1],
                                        calcLogLikelihood, iWindowStart, iWindowEnd, pairNonSparseByDay, pairSparseCases, windowCasesByDay
                                    );
                                    if (cut) {
                                        cut->addCutChild(startChildNode.getID(), true);
                                        cut->addCutChild(stopChildNode.getID());
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::TRIPLETS:
                    // Triple cuts: ABCD -> AB, AC, ABC, AD, ABD, ACD, BC, BD, BCD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            HypergeometricProbabilityLookup::CountByDay_t windowCasesByDay = getWindowCasesByDay(iWindowStart, iWindowEnd);
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                int CB = startChildNode.getBrC(); // the total number of cases assigned to branch B, over all time
                                NodeStructure::count_t CWB = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t NWB = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t pairCB = CB + stopChildNode.getBrC();
                                    cutCWB = CWB + stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                    cutNWB = NWB + stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1];
                                    HypergeometricProbabilityLookup::CountByDay_t pairNonSparseByDay = startChildNode.getHybridNonSparseByDay();
                                    addCasesByDay(pairNonSparseByDay, stopChildNode.getHybridNonSparseByDay());
                                    NodeStructure::count_t pairSparseCases = startChildNode.getHybridSparseCases() + stopChildNode.getHybridSparseCases();
                                    if (casesEvaluated(pairCB)) {
                                        CutStructure* cut = calculateHypergeometricCutHybrid(n, cutCWB, cutNWB,
                                            calcLogLikelihood, iWindowStart, iWindowEnd, pairNonSparseByDay, pairSparseCases, windowCasesByDay
                                        );
                                        if (cut) {
                                            cut->addCutChild(startChildNode.getID(), true);
                                            cut->addCutChild(stopChildNode.getID());
                                        }
                                    }
                                    for (size_t k=i+1; k < j; ++k) {
                                        const NodeStructure& middleChildNode(*(thisNode.getChildren()[k]));
                                        NodeStructure::count_t tripleCB = pairCB + middleChildNode.getBrC();
                                        if (casesEvaluated(tripleCB)) {
                                            HypergeometricProbabilityLookup::CountByDay_t tripleNonSparseByDay = pairNonSparseByDay;
                                            addCasesByDay(tripleNonSparseByDay, middleChildNode.getHybridNonSparseByDay());
                                            NodeStructure::count_t tripleSparseCases = pairSparseCases + middleChildNode.getHybridSparseCases();
                                            CutStructure* cut = calculateHypergeometricCutHybrid(n,
                                                cutCWB + middleChildNode.getBrC_C()[iWindowStart] - middleChildNode.getBrC_C()[iWindowEnd + 1],
                                                cutNWB + middleChildNode.getBrN_C()[iWindowStart] - middleChildNode.getBrN_C()[iWindowEnd + 1],
                                                calcLogLikelihood, iWindowStart, iWindowEnd, tripleNonSparseByDay, tripleSparseCases, windowCasesByDay
                                            );
                                            if (cut) {
                                                cut->addCutChild(startChildNode.getID(), true);
                                                cut->addCutChild(middleChildNode.getID());
                                                cut->addCutChild(stopChildNode.getID());
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::COMBINATORIAL:
                default: throw prg_error("Unknown cut type (%d).", __func__, cutType);
            }
            ++evaluated_nodes;
        }        
    }
    rankCutsAndReportMostLikely();
    return _Cut.size() != 0;
}


/** SCANNING THE TREE for temporal model -- conditioned on the total cases across nodes and time. */
bool ScanRunner::scanTreeTemporalConditionNodeTime() {
    _print.Printf("Scanning the tree ...\n", BasePrint::P_STDOUT);
    Loglikelihood_t calcLogLikelihood(AbstractLoglikelihood::getNewLoglikelihood(*this));

    // Define the start and end windows with the zero index offset already incorporated.
    DataTimeRange startWindow(temporalStartRange().getStart() + _zero_translation_additive,
                              temporalStartRange().getEnd() + _zero_translation_additive),
                  endWindow(temporalEndRange().getStart() + _zero_translation_additive,
                            temporalEndRange().getEnd() + _zero_translation_additive);
    // Define the minimum and maximum window lengths.
    std::shared_ptr<AbstractWindowLength> window(getNewWindowLength());
    int  iWindowStart, iMinWindowStart, iWindowEnd, iMaxEndWindow;
    for (size_t n=0; n < _Nodes.size(); ++n) {
        if (isEvaluated(*_Nodes[n])) {
            const NodeStructure& thisNode(*(_Nodes[n]));
            // always do simple cut
            iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
            for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                    //_print.Printf("%d to %d\n", BasePrint::P_STDOUT,iWindowStart, iWindowEnd);
                    calculateCut(n, thisNode.getBrC_C()[iWindowStart] - thisNode.getBrC_C()[iWindowEnd + 1],
                                  thisNode.getBrN_C()[iWindowStart] - thisNode.getBrN_C()[iWindowEnd + 1],
                                  calcLogLikelihood, iWindowStart, iWindowEnd);
                }
            }
            //if (thisNode.getChildren().size() == 0) continue;
            Parameters::CutType cutType = thisNode.getChildren().size() >= 2 ? thisNode.getCutType() : Parameters::SIMPLE;
            switch (cutType) {
                case Parameters::SIMPLE: break; // already done, regardless of specified node cut
                case Parameters::ORDINAL: {
                    // Ordinal cuts: ABCD -> AB, ABC, ABCD, BC, BCD, CD
                    CutStructure::CutChildContainer_t currentChildren;
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& firstChildNode(*(thisNode.getChildren()[i]));
                                currentChildren.clear();
                                currentChildren.push_back(firstChildNode.getID());
                                NodeStructure::count_t branchWindow = firstChildNode.getBrC_C()[iWindowStart] - firstChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t branchExpected = firstChildNode.getBrN_C()[iWindowStart] - firstChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& childNode(*(thisNode.getChildren()[j]));
                                    currentChildren.push_back(childNode.getID());
                                    branchWindow += childNode.getBrC_C()[iWindowStart] - childNode.getBrC_C()[iWindowEnd + 1];
                                    branchExpected += childNode.getBrN_C()[iWindowStart] - childNode.getBrN_C()[iWindowEnd + 1];
                                    CutStructure * cut = calculateCut(n, branchWindow, branchExpected, calcLogLikelihood, iWindowStart, iWindowEnd);
                                    if (cut) {
                                        cut->setCutChildren(currentChildren);
                                    }
                                }
                            }
                        }
                    }
                } break;
                case Parameters::PAIRS:
                    // Pair cuts: ABCD -> AB, AC, AD, BC, BD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                NodeStructure::count_t startBranchWindow = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t startBranchExpected = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t stopBranchWindow = stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                    NodeStructure::expected_t stopBranchExpected = stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1];
                                    CutStructure * cut = calculateCut(n, startBranchWindow + stopBranchWindow, startBranchExpected + stopBranchExpected, calcLogLikelihood, iWindowStart, iWindowEnd);
                                    if (cut) {
                                        cut->addCutChild(startChildNode.getID(), true);
                                        cut->addCutChild(stopChildNode.getID());
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::TRIPLETS:
                    // Triple cuts: ABCD -> AB, AC, ABC, AD, ABD, ACD, BC, BD, BCD, CD
                    iMaxEndWindow = std::min(endWindow.getEnd(), startWindow.getEnd() + window->maximum());
                    for (iWindowEnd=endWindow.getStart(); iWindowEnd <= iMaxEndWindow; ++iWindowEnd) {
                        window->windowstart(startWindow, iWindowEnd, iMinWindowStart, iWindowStart);
                        for (; iWindowStart >= iMinWindowStart; --iWindowStart) {
                            for (size_t i=0; i < thisNode.getChildren().size() - 1; ++i) {
                                const NodeStructure& startChildNode(*(thisNode.getChildren()[i]));
                                NodeStructure::count_t startBranchWindow = startChildNode.getBrC_C()[iWindowStart] - startChildNode.getBrC_C()[iWindowEnd + 1];
                                NodeStructure::expected_t startBranchExpected = startChildNode.getBrN_C()[iWindowStart] - startChildNode.getBrN_C()[iWindowEnd + 1];
                                for (size_t j=i+1; j < thisNode.getChildren().size(); ++j) {
                                    const NodeStructure& stopChildNode(*(thisNode.getChildren()[j]));
                                    NodeStructure::count_t stopBranchWindow = stopChildNode.getBrC_C()[iWindowStart] - stopChildNode.getBrC_C()[iWindowEnd + 1];
                                    NodeStructure::expected_t stopBranchExpected = stopChildNode.getBrN_C()[iWindowStart] - stopChildNode.getBrN_C()[iWindowEnd + 1];
                                    CutStructure * cut = calculateCut(n, startBranchWindow + stopBranchWindow, startBranchExpected + stopBranchExpected, calcLogLikelihood, iWindowStart, iWindowEnd);
                                    if (cut) {
                                        cut->addCutChild(startChildNode.getID(), true);
                                        cut->addCutChild(stopChildNode.getID());
                                    }
                                    for (size_t k=i+1; k < j; ++k) {
                                        const NodeStructure& middleChildNode(*(thisNode.getChildren()[k]));
                                        NodeStructure::count_t middleBranchWindow = middleChildNode.getBrC_C()[iWindowStart] - middleChildNode.getBrC_C()[iWindowEnd + 1];
                                        NodeStructure::expected_t middleBranchExpected = middleChildNode.getBrN_C()[iWindowStart] - middleChildNode.getBrN_C()[iWindowEnd + 1];
                                        //printf("Evaluating cut [%s,%s,%s]\n", startChildNode.getIdentifier().c_str(), middleChildNode.getIdentifier().c_str(), stopChildNode.getIdentifier().c_str());
                                        cut = calculateCut(n, startBranchWindow + middleBranchWindow + stopBranchWindow, startBranchExpected + middleBranchExpected + stopBranchExpected, calcLogLikelihood, iWindowStart, iWindowEnd);
                                        if (cut) {
                                            cut->addCutChild(startChildNode.getID(), true);
                                            cut->addCutChild(middleChildNode.getID());
                                            cut->addCutChild(stopChildNode.getID());
                                        }
                                    }
                                }
                            }
                        }
                    } break;
                case Parameters::COMBINATORIAL:
                default: throw prg_error("Unknown cut type (%d).", __func__, cutType);
            }
        }
    } 
    rankCutsAndReportMostLikely();
    return _Cut.size() != 0;
}

/** Calculates the log likelihood of the cut over evaluation currently, then updates collection of best cuts by node. */
CutStructure* ScanRunner::calculateCut(size_t node_index, const SampleSiteMap_t& samplesiteData, const Loglikelihood_t& logCalculator) {
    double loglikelihood = logCalculator->LogLikelihoodRatio(SampleSiteMapDifferenceProxy(samplesiteData));
    // Apply scan rate type filtering to exclude cuts that do not meet criteria.
    switch (_parameters.getScanRateType()) {
        case Parameters::LOWRATE:
            if (loglikelihood >= 0.0 || loglikelihood == logCalculator->UNSET_LOGLIKELIHOOD)
                return 0;
            break;
        case Parameters::HIGHORLOWRATE:
            if (loglikelihood == 0.0 || loglikelihood == logCalculator->UNSET_LOGLIKELIHOOD)
                return 0;
            break;
        case Parameters::HIGHRATE:
        default:
            if (loglikelihood <= 0.0 || loglikelihood == logCalculator->UNSET_LOGLIKELIHOOD)
                return 0;
    }
    // If we reach this point, the cut is valid.
    std::unique_ptr<CutStructure> cut(new CutStructure());
    cut->setLogLikelihood(loglikelihood);
    cut->setID(static_cast<int>(node_index));
    cut->setSampleSiteData(samplesiteData);
    // Now add the cut to the collection of best cuts, possibly replacing an existing cut for this node.
    return updateCut(cut);
}

/** Calculates the log likelihood of the cut over evaluation currently, then updates collection of best cuts by node. */
CutStructure * ScanRunner::calculateCut(size_t node_index, int BrC, double BrN, const Loglikelihood_t& logCalculator, DataTimeRange::index_t startIdx, DataTimeRange::index_t endIdx, int BrC_All, double BrN_All) {
    // Skip calculation if branch count does not meet evaluation minimum.
    if (BrC < static_cast<int>(_node_evaluation_minimum)) return 0;

    double loglikelihood = 0;
    if ((_parameters.getScanType() == Parameters::TREETIME && _parameters.getConditionalType() == Parameters::NODEANDTIME) ||
        (_parameters.getScanType() == Parameters::TIMEONLY && _parameters.isPerformingDayOfWeekAdjustment()) ||
        (_parameters.getScanType() == Parameters::TREETIME && _parameters.getConditionalType() == Parameters::NODE && _parameters.isPerformingDayOfWeekAdjustment()))
        loglikelihood = logCalculator->LogLikelihood(BrC, BrN);
    else if (_parameters.getModelType() == Parameters::UNIFORM) {
        if (_parameters.isApplyingExclusionTimeRanges()) {
            // When applying window exclusions, we need to subtract those excluded windows from the window length passed to LLR function.
            size_t window_length = endIdx - startIdx + 1 - getNumExclusionsInWindow(startIdx, endIdx);
            if (window_length)
                loglikelihood = logCalculator->LogLikelihood(BrC, BrN, window_length);
        } else
            loglikelihood = logCalculator->LogLikelihood(BrC, BrN, endIdx - startIdx + 1);
    } else if (_parameters.getModelType() == Parameters::BERNOULLI_TIME)
        loglikelihood = logCalculator->LogLikelihood(BrC, BrN, BrC_All, BrN_All);
    else
        loglikelihood = logCalculator->LogLikelihood(BrC, BrN);
    if (loglikelihood == logCalculator->UNSET_LOGLIKELIHOOD &&
        !(_parameters.isSequentialScanTreeOnly() && getSequentialStatistic().testCutSignaled(static_cast<int>(node_index)) != 0))
        // Exclude this cut if log likelihood is unset -- unless we're tree sequential scanning and this cut has signalled in prior looks.
        return 0;

    std::unique_ptr<CutStructure> cut(new CutStructure());
    cut->setLogLikelihood(loglikelihood);
    cut->setID(static_cast<int>(node_index));
    cut->setC(BrC);
    cut->setN(BrN);
    cut->setStartIdx(startIdx);
    cut->setEndIdx(endIdx);

    return updateCut(cut);
}

/** Calculates the hypergeometric maximizing value of current evaluation, then updates collection of best cuts for node. */
CutStructure* ScanRunner::calculateHypergeometricCut(
    size_t node_index, int BrC, double BrN, const Loglikelihood_t& logCalculator,
    DataTimeRange::index_t startIdx, DataTimeRange::index_t endIdx,
    int SpatialCases, int WindowCases) {
    // Skip calculation if branch count does not meet evaluation minimum.
    if (BrC < static_cast<int>(_node_evaluation_minimum)) return 0;
    double loglikelihood = AbstractLoglikelihood::UNSET_LOGLIKELIHOOD;
    AbstractLoglikelihood::SCANRATE_UNCOND_FUNCPTR pRateCheck = logCalculator->_uncond_of_interest;
    if (((*logCalculator).*pRateCheck)(BrC, BrN))
        loglikelihood = _hypergeometric_probability_lookup.getProbabilityForChecked(WindowCases, SpatialCases, BrC);
    if (loglikelihood == logCalculator->UNSET_LOGLIKELIHOOD || loglikelihood == HypergeometricProbabilityLookup::PROBABILITY_UNSET)
        return 0;
    std::unique_ptr<CutStructure> cut(new CutStructure());
    cut->setLogLikelihood(loglikelihood);
    cut->setID(static_cast<int>(node_index));
    cut->setC(BrC);
    cut->setN(BrN);
    cut->setStartIdx(startIdx);
    cut->setEndIdx(endIdx);

    return updateCut(cut);
}

/** Calculates the hybrid day-of-week hypergeometric maximizing value of current evaluation, then updates
    collection of best cuts for node. The cut is described by its fixed hybrid margins - non-sparse cases by
    weekday and sparse cases, summed over its direct-node membership - and BrC is its realized window count. */
CutStructure* ScanRunner::calculateHypergeometricCutHybrid(
    size_t node_index, int BrC, double BrN, const Loglikelihood_t& logCalculator,
    DataTimeRange::index_t startIdx, DataTimeRange::index_t endIdx,
    const HypergeometricProbabilityLookup::CountByDay_t& nonSparseByDay,
    NodeStructure::count_t sparseCases,
    const HypergeometricProbabilityLookup::CountByDay_t& windowCasesByDay) {
    // Skip calculation if branch count does not meet evaluation minimum.
    if (BrC < static_cast<int>(_node_evaluation_minimum)) return 0;
    double loglikelihood = AbstractLoglikelihood::UNSET_LOGLIKELIHOOD;
    AbstractLoglikelihood::SCANRATE_UNCOND_FUNCPTR pRateCheck = logCalculator->_uncond_of_interest;
    if (((*logCalculator).*pRateCheck)(BrC, BrN)) {
        try {
            /*if (node_index == 98598) {
                std::cout << "(BrC,BrN)==(" << BrC << "," << BrN << ") (windowCasesByDay)=";
                for (auto z : windowCasesByDay) std::cout << z << ",";
                std::cout << ") (nonSparseByDay)=";
                for (auto z : nonSparseByDay) std::cout << z << ",";
                std::cout << ") (sparseCases)=" << sparseCases << std::endl;
            }*/
            loglikelihood = _hypergeometric_probability_lookup.getHybridProbabilityFor(
                _parameters.getScanRateType(), windowCasesByDay, nonSparseByDay, sparseCases, BrC
            );
        } catch (resolvable_error& e) {
            throw resolvable_error("%s       Candidate cluster: node '%s', time window index %d to %d.\n",
                e.what(), _Nodes[node_index]->getIdentifier().c_str(), static_cast<int>(startIdx), static_cast<int>(endIdx));
        }
    }
    if (loglikelihood == logCalculator->UNSET_LOGLIKELIHOOD || loglikelihood == HypergeometricProbabilityLookup::PROBABILITY_UNSET)
        return 0;

    std::unique_ptr<CutStructure> cut(new CutStructure());
    cut->setLogLikelihood(loglikelihood);
    cut->setID(static_cast<int>(node_index));
    cut->setC(BrC);
    cut->setN(BrN);
    cut->setStartIdx(startIdx);
    cut->setEndIdx(endIdx);

    return updateCut(cut);
}

/** Calculates the log likelihood of the cut over evaluation currently, then updates collection of best cuts by node. */
CutStructure * ScanRunner::calculateCut(size_t node_index, int C, double N, int BrC, double BrN, const Loglikelihood_t& logCalculator, DataTimeRange::index_t startIdx, DataTimeRange::index_t endIdx) {
    // Skip calculation if branch count does not meet evaluation minimum.
    if (BrC < static_cast<int>(_node_evaluation_minimum)) return 0;
    double loglikelihood = logCalculator->LogLikelihood(C, N, BrC, BrN);
    if (loglikelihood == logCalculator->UNSET_LOGLIKELIHOOD) return 0;
    std::unique_ptr<CutStructure> cut(new CutStructure());
    cut->setLogLikelihood(loglikelihood);
    cut->setID(static_cast<int>(node_index));
    cut->setC(C);
    cut->setN(N);
    cut->setStartIdx(startIdx);
    cut->setEndIdx(endIdx);

    return updateCut(cut);
}

CutStructure * ScanRunner::updateCut(std::unique_ptr<CutStructure>& cut) {
    CutStructureContainer_t::iterator itr;
    if (_parameters.getScanType() == Parameters::TIMEONLY) {
        // for time-only scans, we want to keep secondary clusters -- possibly one for each end date
        itr = std::lower_bound(_Cut.begin(), _Cut.end(), cut.get(), CompareCutsByEndIdx());
        if (!(itr != _Cut.end() && (*itr)->getEndIdx() == cut->getEndIdx()))
            return *(_Cut.insert(itr, cut.release()));
    } else {
        // we're keeping the best cut for each node
        itr = std::lower_bound(_Cut.begin(), _Cut.end(), cut.get(), CompareCutsById());
        if (!(itr != _Cut.end() && (*itr)->getID() == cut->getID()))
            return *(_Cut.insert(itr, cut.release()));
    }
    // at this point, we're replacing a cut with better log likelihood cut
    if (_parameters.getModelType() == Parameters::SIGNED_RANK) {
        switch (_parameters.getScanRateType()) {
            case Parameters::LOWRATE:
                if (cut->getLogLikelihood() < (*itr)->getLogLikelihood()) {
                    size_t idx = std::distance(_Cut.begin(), itr);
                    delete _Cut[idx]; _Cut[idx] = 0;
                    _Cut[idx] = cut.release();
                    return _Cut[idx];
                } break;
            case Parameters::HIGHORLOWRATE:
                if (std::abs(cut->getLogLikelihood()) > std::abs((*itr)->getLogLikelihood())) {
                    size_t idx = std::distance(_Cut.begin(), itr);
                    delete _Cut[idx]; _Cut[idx] = 0;
                    _Cut[idx] = cut.release();
                    return _Cut[idx];
                } break;
            case Parameters::HIGHRATE:
            default:
                if (cut->getLogLikelihood() > (*itr)->getLogLikelihood()) {
                    size_t idx = std::distance(_Cut.begin(), itr);
                    delete _Cut[idx]; _Cut[idx] = 0;
                    _Cut[idx] = cut.release();
                    return _Cut[idx];
                } break;
        }
    } else if (cut->getLogLikelihood() > (*itr)->getLogLikelihood()) { // for other models, higher log likelihood is always better
        size_t idx = std::distance(_Cut.begin(), itr);
        delete _Cut[idx]; _Cut[idx] = 0;
        _Cut[idx] = cut.release();
        return _Cut[idx];
    }
    return 0;
}

/** SETTING UP THE TREE */
bool ScanRunner::setupTree() {
    _print.Printf("Setting up the tree ...\n", BasePrint::P_STDOUT);

    // Initialize variables and calculate the total number of cases
    _TotalC = 0; _TotalN = 0;
    if (_parameters.getModelType() == Parameters::SIGNED_RANK) {
        size_t min_sample_sites = _parameters.getScanRateType() == Parameters::HIGHORLOWRATE ? MIN_SAMPLE_SITES_BOTH : MIN_SAMPLE_SITES;
        if (getSampleSiteIdentifiers().size() < min_sample_sites) {
            _print.Printf("Error: The trend model requires at least %u sample sites to perform this analysis.\n"
                          "The count file defines only %u sample sites.\n", BasePrint::P_ERROR, min_sample_sites, getSampleSiteIdentifiers().size());
            return false;
        }
        bool success = true;
        for (auto node : _Nodes)
            success &= static_cast<int>(node->ensureSampleSiteDataExists(_sample_site_identifiers.size(), false, _print));
        if (!success) return false;
        _TotalC = static_cast<NodeStructure::count_t>(getSampleSiteIdentifiers().size() * _Nodes.size());
    } else {
        for (auto node : _Nodes) {
            std::fill(node->refBrC_C().begin(), node->refBrC_C().end(), 0);
            std::fill(node->refBrN_C().begin(), node->refBrN_C().end(), 0);
            _TotalC = std::accumulate(node->refIntC_C().begin(), node->refIntC_C().end(), _TotalC);
        }
    }

    // If executing sequential scan and the number of cases in counts file is less than user specified total sequential cases.
    if (_parameters.isSequentialScanPurelyTemporal() && static_cast<unsigned int>(_TotalC) > _parameters.getSequentialMaximumSignal()) {
        /** abort this analysis -- return true so that returned to function won't think that an error occurred. */

        //_print.Printf("Error: For the sequential scan, the number of cases in the count file must be less than or equal to the total sequential cases.\n"
        //              "       The count file defines %i cases while the specified number of sequential cases is %u.", BasePrint::P_ERROR, _TotalC, _parameters.getSequentialMaximumSignal());
        return true;
    }
    // Check for minimum number of cases.
    if (!_parameters.getPerformPowerEvaluations() || !(_parameters.getPerformPowerEvaluations() && _parameters.getPowerEvaluationType() == Parameters::PE_ONLY_SPECIFIED_CASES)) {
        // The conditional Poisson should not be performed with less than cases.
        if (_parameters.getModelType() == Parameters::POISSON && _parameters.getConditionalType() == Parameters::TOTALCASES && _TotalC < 2/* minimum number of cases */) {
            _print.Printf("Error: The conditional Poisson model requires at least 2 cases to perform analysis. %d counts defined in count file.\n", BasePrint::P_ERROR, _TotalC);
            return false;
        }
    }

    // calculate the number of expected cases
    if (Parameters::isTemporalScanType(_parameters.getScanType())) {
        // Calculate total cases by node as an intermediate step.
        NodeStructure::CountContainer_t totalcases_by_node(_Nodes.size(), 0);
        for (size_t n = 0; n < _Nodes.size(); ++n)
            totalcases_by_node[n] = std::accumulate(_Nodes[n]->getIntC_C().begin(), _Nodes[n]->getIntC_C().end(), 0);
        if (_parameters.isPerformingDayOfWeekAdjustment()) {
            if (_parameters.getConditionalType() == Parameters::NODEANDTIME) {
                // Determine each nodes sparity attribute.
                int historalDataIndex = getHistoricalTemporalIndex();
                unsigned int nodes_zero_sparse_cases = 0, nodes_zero_cases = 0, sparse_nodes_count = 0;
                NodeStructure::count_t sparse_cases_count = 0;
                for (auto node : _Nodes) {                    
                    NodeStructure::count_t historicalCases = std::accumulate(node->getIntC_C().begin(), node->getIntC_C().begin() + historalDataIndex, static_cast<NodeStructure::count_t>(0));
                    NodeStructure::count_t nodeCases = std::accumulate(node->getIntC_C().begin(), node->getIntC_C().end(), static_cast<NodeStructure::count_t>(0));
                    if (nodeCases == 0) ++nodes_zero_cases;
                    if (nodeCases > 0 && historicalCases == 0) ++nodes_zero_sparse_cases;
                    // Sparsity is a property of the node's own direct cases, decided once here from the observed data. The
                    // expected counts, the randomizer and the hybrid scoring margins all read this same flag, and it is never
                    // reassigned afterwards - not from branch counts and not from simulated data.
                    if (node->setSparseData(nodeCases > 0 && NodeStructure::isSparseCount(historicalCases))) {
                        ++sparse_nodes_count;
                        sparse_cases_count += historicalCases;
                    }
                }
                _print.Printf(
                    "%u of %u are sparse nodes for expected calculation (sparse == fewer than %d cases in historical period yet cases exist on node).\n"
                    "%u nodes with cases yet zero historical cases\n%u non-sparse nodes with cases\n",
                    BasePrint::P_STDOUT, sparse_nodes_count, _Nodes.size(), NodeStructure::SPARSE_NODE_CASE_THRESHOLD, 
                    nodes_zero_sparse_cases, (_Nodes.size() - sparse_nodes_count - nodes_zero_cases)
                );
            }
            // calculate the total number of cases for each day of the week
            _totalcases_by_dayofweek.resize(7, 0);
            for (auto node : _Nodes) {
                for (size_t idx=0; idx < node->getIntC_C().size(); ++idx) 
                    _totalcases_by_dayofweek[idx % 7] += node->getIntC_C()[idx];
            }
        }
        // calculate expected number of cases for tree-time scan
        switch (_parameters.getConditionalType()) {
            case Parameters::NODEANDTIME : {
                // calculate total cases by time interval for conditional tree-temporal scan
                size_t daysInDataTimeRange = _parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets() + 1;
                _totalcases_by_timeinterval.resize(daysInDataTimeRange, 0);
                for (auto node : _Nodes) {
                    for (size_t t=0; t < node->getIntC_C().size(); ++t) 
                        _totalcases_by_timeinterval[t] += node->getIntC_C()[t];
                }
                // expected number of cases is calculated slightly different when performing day of week adjustment
                if (_parameters.isPerformingDayOfWeekAdjustment()) {
                    // Sparse nodes keep only their case totals, not their weekday counts. As a group they fill the weekday slots
                    // the non-sparse nodes leave over (C^S_d), so each sparse node's expected weekday count is R_n * C^S_d / N_S.
                    std::vector<double> sparse_cases_by_dayofweek(7, 0.0);
                    double sparse_cases_total = 0.0;
                    for (size_t n=0; n < _Nodes.size(); ++n) {
                        NodeStructure * node = _Nodes[n];
                        if (!node->isSparseData()) continue;
                        for (size_t idx=0; idx < node->getIntC_C().size(); ++idx)
                            sparse_cases_by_dayofweek[idx % 7] += static_cast<double>(node->getIntC_C()[idx]);
                        sparse_cases_total += static_cast<double>(totalcases_by_node[n]);
                    }
                    for (size_t n=0; n < _Nodes.size(); ++n) {
                        NodeStructure* node = _Nodes[n];
                        const auto& cases = node->getIntC_C();
                        // first calculate the total number of cases for this node, for each day of the week
                        std::vector<double> node_cases_by_dayofweek(7, 0.0);
                        if (node->isSparseData()) {
                            for (size_t d=0; d < 7; ++d)
                                node_cases_by_dayofweek[d] = static_cast<double>(totalcases_by_node[n]) * sparse_cases_by_dayofweek[d] / sparse_cases_total;
                        } else {
                            for (size_t idx=0; idx < cases.size(); ++idx)
                                node_cases_by_dayofweek[idx % 7] += static_cast<double>(cases[idx]);
                        }
                        // now we can calculate the expected number of cases for this node
                        auto& nodeExpected = node->refIntN_C();
                        for (size_t t=0; t < _totalcases_by_timeinterval.size(); ++t) {
                            double cases_day_of_week = static_cast<double>(_totalcases_by_dayofweek[t % 7]);
                            if (cases_day_of_week) 
                                nodeExpected[t] += static_cast<double>(_totalcases_by_timeinterval[t]) * node_cases_by_dayofweek[t % 7] / cases_day_of_week;
                        }
                    }
                } else {
                    // now we can calculate the expected number of cases
                    for (size_t n=0; n < _Nodes.size(); ++n) {
                        auto& nodeExpected = _Nodes[n]->refIntN_C();
                        for (size_t t=0; t < _totalcases_by_timeinterval.size(); ++t) {
                            nodeExpected[t] += static_cast<double>(_totalcases_by_timeinterval[t]) * static_cast<double>(totalcases_by_node[n]) / static_cast<double>(_TotalC);
                        }
                    }
                }
            } break;
            case Parameters::TOTALCASES :
            case Parameters::NODE :
                if (_censored_data) {
                    // If there exists censored data, the expected counts were added during the case file read. Now we need to add expected counts for cases that are not censored.
                    size_t daysInDataTimeRange = _parameters.getDataTimeRangeSet().getTotalDaysAcrossRangeSets();
                    for (size_t n=0; n < _Nodes.size(); ++n) {
                        NodeStructure::count_t nodeCount=0, nodeNonCensored=0, nodeCensored=0;
                        NodeStructure& node = *(_Nodes[n]);
                        nodeCount = std::accumulate(node.getIntC_C().begin(), node.getIntC_C().end(), nodeCount);
                        nodeCensored = std::accumulate(node.getIntC_Censored().begin(), node.getIntC_Censored().end(), nodeCensored);
                        node.calcMinCensored();
                        nodeNonCensored = nodeCount - nodeCensored;
                        for (size_t t=0; t < daysInDataTimeRange && nodeNonCensored != 0; ++t)
                            node.refIntN_C()[t] += static_cast<double>(nodeNonCensored) / static_cast<double>(daysInDataTimeRange);
                    }
                }
                if (_parameters.isPerformingDayOfWeekAdjustment()) {
                    for (size_t n=0; n < _Nodes.size(); ++n) {
                        if (totalcases_by_node[n]) {
                            NodeStructure::ExpectedContainer_t& nodeExpected = _Nodes[n]->refIntN_C();
                            for (size_t t=0; t < nodeExpected.size(); ++t) {
                                nodeExpected[t] += static_cast<double>(totalcases_by_node[n]) * (static_cast<double>(_totalcases_by_dayofweek[t % 7])/static_cast<double>(_TotalC) / static_cast<double>(_day_of_week_indexes[t % 7].size()));
                            }
                        }
                    }
                } break;
            case Parameters::UNCONDITIONAL :
            default : throw prg_error("Unknown conditional type (%d) for temporal scan type.", "setupTree()", _parameters.getConditionalType());
        }
    }

    // Calculates the total population at risk or total measure
    for (auto node : _Nodes) {
        _TotalN = std::accumulate(node->refIntN_C().begin(), node->refIntN_C().end(), _TotalN);
    }

    if (_parameters.getModelType() == Parameters::BERNOULLI_TIME) {
        _TotalControls = static_cast<int>(_TotalN) - _TotalC;
    } else if (_parameters.getModelType() == Parameters::BERNOULLI_TREE) {
        // controls are read with population for Bernoulli -- so calculate total controls now
        if (_parameters.getPerformPowerEvaluations() && _parameters.getConditionalType() == Parameters::TOTALCASES &&_parameters.getPowerEvaluationType() == Parameters::PE_ONLY_SPECIFIED_CASES) {
            // check that the user specifed number of power cases is not greater than the total population (cases + controls)
            if (static_cast<double>(_parameters.getPowerEvaluationTotalCases()) > _TotalN) {
                _print.Printf("Error: The user specified number of total cases is greater than the total population defined in case file.\n", BasePrint::P_ERROR);
                return false;
            }
            _TotalC = _parameters.getPowerEvaluationTotalCases();
            _TotalControls = static_cast<int>(_TotalN) - _TotalC;
        } else if (_parameters.getVariableCaseProbability()) {
            for (const auto& node : _Nodes) {
                _TotalControls += static_cast<int>(node->getMatchedSets().get().size()) - node->getIntC();
            }
        } else {
            _TotalControls = std::max(static_cast<int>(_TotalN) - _TotalC, 0);
        }
    }

    // Calculates the expected counts for each node and the total.
    if (_parameters.getModelType() == Parameters::POISSON && _parameters.getConditionalType() == Parameters::TOTALCASES && !_parameters.isSequentialScanTreeOnly()) {
        // If performing power calculations with user specified number of cases, override number of cases read from case file.
        // This is ok since this option cannot be peformed in conjunction with analysis - so the cases in tree are not used.
        // Skip this step for tree sequential scan since we are already conditioning in read process at the look level.
        if (_parameters.getPerformPowerEvaluations() && _parameters.getPowerEvaluationType() == Parameters::PE_ONLY_SPECIFIED_CASES)
            _TotalC = _parameters.getPowerEvaluationTotalCases();
        double adjustN = _TotalC/_TotalN;
        for (NodeStructureContainer_t::iterator itr=_Nodes.begin(); itr != _Nodes.end(); ++itr)
            std::transform((*itr)->getIntN_C().begin(), (*itr)->getIntN_C().end(), (*itr)->refIntN_C().begin(), [adjustN](auto x) { return adjustN * x; }); // (*itr)->refIntN() *= adjustN;
        _TotalN = _TotalC;
    }
    // For each node, calculate the observed and expected number of cases for that node together with all of its children, grandchildren, etc.
    boost::dynamic_bitset<> ancestor_nodes(_has_multi_parent_nodes ? _Nodes.size() : 0);
    for (auto node : _Nodes) {
        ancestor_nodes.reset();
        if (addCN_C(*node, *node, ancestor_nodes) > 1) {
            _print.Printf("Error: Node '%s' has itself as an ancestor.\n", BasePrint::P_ERROR, node->getIdentifier().c_str());
            return false;
        }
        // If we're do replications and there exist nodes with multiple parents, set ancestor indexes for this node.
        if (_parameters.getNumReplicationsRequested() > 0 && _has_multi_parent_nodes)
            node->setAncestors(ancestor_nodes);
    }

    if (_parameters.getModelType() == Parameters::POISSON ||
        _parameters.getModelType() == Parameters::BERNOULLI_TREE ||
        (_parameters.getScanType() == Parameters::TREETIME && _parameters.getConditionalType() == Parameters::NODEANDTIME) ||
        (_parameters.getScanType() == Parameters::TIMEONLY && _parameters.isPerformingDayOfWeekAdjustment()) ||
        (_parameters.getScanType() == Parameters::TREETIME && _parameters.getConditionalType() == Parameters::NODE && _parameters.isPerformingDayOfWeekAdjustment())) {
        // Check that no node has negative expected cases or that a node with zero expected has observed cases.
        for (auto node : _Nodes) {
            // cout << "Node=" << i << ", BrC=" << Node[i].BrC << ", BrN=" << Node[i].BrN << endl;
            if (node->getBrN() < 0 ) {
                _print.Printf("Error: Node '%s' has negative expected cases.\n", BasePrint::P_ERROR, node->getIdentifier().c_str());
                return false;
            }
            if (node->getBrN() == 0 && node->getBrC() > 0) {
                _print.Printf("Error: Node '%s' has observed cases but zero expected.\n", BasePrint::P_ERROR, node->getIdentifier().c_str());
                return false;
            }
        } // for i
    }
    // Hybrid day-of-week margins: needs the branch totals above and the still non-cumulative case arrays.
    if (!setupHybridDayOfWeekMargins()) return false;

    Parameters::RestrictTreeLevels_t notEvaluatedLevels;
    if (_parameters.getScanType() != Parameters::TIMEONLY && _parameters.getRestrictTreeLevels())
        notEvaluatedLevels = _parameters.getRestrictedTreeLevels();

    // Now we can set the data structures of NodeStructure to cumulative -- only relevant for temporal model since other models have one element arrays.
    bool setSparsity = (
        Parameters::isTemporalScanType(_parameters.getScanType()) && _parameters.getConditionalType() == Parameters::NODEANDTIME && _parameters.isPerformingDayOfWeekAdjustment()
    );
    int historalDataIndex = getHistoricalTemporalIndex();

    unsigned int sparse_nodes_count = 0, nodes_zero_sparse = 0, nodes_zero_cases = 0, 
        evaluated_nodes = 0, not_evaluated_nodes = 0, sparse_and_evaluated = 0, sparse_and_not_evaluated = 0;
    NodeStructure::count_t sparse_cases_count = 0;

    for (auto node: _Nodes) {
        node->setCumulative();
        if (node->assignLevel(notEvaluatedLevels) == 1) // assign node tree level and whether evaluated
            _rootNodes.push_back(node);
        
        bool evaluated = isEvaluated(*node) && (node->getBrC() >= 2 && node->getBrC() <= _TotalC - 2);
        if (evaluated) ++evaluated_nodes; else ++not_evaluated_nodes;
        if (setSparsity) {
            if (node->getBrC() == 0) 
                ++nodes_zero_cases;
            if (node->getBrC() > 0 && (node->getBrC_C()[0] - node->getBrC_C()[historalDataIndex]) == 0) 
                ++nodes_zero_sparse;
            // Diagnostic only: counts branches that would look sparse from their summed counts. This deliberately does not
            // touch the node's sparse flag, which stays the direct-node classification made before the expected counts.
            if (NodeStructure::isSparseDataBy(0, historalDataIndex, node->getBrC_C())) {
                ++sparse_nodes_count;
                sparse_cases_count += node->getBrC();
                if (evaluated) ++sparse_and_evaluated; else ++sparse_and_not_evaluated;
            }
        }
    }
    /*_print.Printf(
        "%u of %u are sparse nodes in summed branches (sparse == fewer than %d cases in historical period yet cases exist on node).\n"
        "%u non-sparse nodes with cases\n%u nodes with cases yet zero historical cases\n%u total sparse node cases.\n"
        "%u evaluated nodes\n%u not evaluated nodes\n%u sparse evaluated nodes\n",
        BasePrint::P_STDOUT, sparse_nodes_count, _Nodes.size(), NodeStructure::SPARSE_NODE_CASE_THRESHOLD,
        _Nodes.size() - sparse_nodes_count - nodes_zero_cases, nodes_zero_sparse, sparse_cases_count,
        evaluated_nodes, not_evaluated_nodes, sparse_and_evaluated
    );*/


    // If tree sequential scan, determine which nodes are read from and/or written to the simulation data cache.
    if (_parameters.isSequentialScanTreeOnly()) {
        if (!_sequential_statistic->isFirstLook()) _sequential_read_nodes.resize(_Nodes.size()); // nothing to read on first look
        _sequential_write_nodes.resize(_Nodes.size());
        for (size_t i = 0; i < _Nodes.size(); ++i) {
            const auto& node = _Nodes[i];
            // reading node if any previous look(s) had expected (branch count minus current looks branch data)
            if (_sequential_read_nodes.size()) _sequential_read_nodes.set(i, (node->getBrN() - node->getBrN_Seq_New()) > 0);
            // writing node if any look(s) have expected
            _sequential_write_nodes.set(i, node->getBrN() > 0);
        }
    }
    return true;
}





