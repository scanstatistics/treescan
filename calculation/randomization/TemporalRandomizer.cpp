//******************************************************************************
#include "TreeScan.h"
#pragma hdrstop
//******************************************************************************
#include "TemporalRandomizer.h"
#include <boost/random.hpp>
#include <boost/random/uniform_real_distribution.hpp>
#include <set>

using boost::mt19937;

/** Constructor */
TemporalRandomizer::TemporalRandomizer(const ScanRunner& scanner, long lInitialSeed)
:AbstractRandomizer(scanner.getParameters(), scanner.getMultiParentNodesExist(), lInitialSeed),
 _total_C(scanner.getTotalC()), _total_N(scanner.getTotalN()), _time_range_sets(scanner.getParameters().getDataTimeRangeSet()),
 _day_of_week_indexes(scanner.getDayOfWeekIndexes()), _window_exclusions(scanner.getWindowExclusions()) {
    // This will need refactoring if we ever implement multiple data time ranges.
    DataTimeRange min_max = _time_range_sets.getMinMax();
    _zero_translation_additive = (min_max.getStart() <= 0) ? std::abs(min_max.getStart()) : min_max.getStart() * -1;
    // If data is censored, store censor distibution for each node so randomizations are quicker.
    _censored_data = scanner.isCensoredData();
    if (scanner.isCensoredData()) {
        _node_censors.resize(scanner.getNodes().size());
        for (size_t t=0; t < scanner.getNodes().size(); ++t) {
            scanner.getNodes()[t]->getCensorDistribution(_node_censors[t]);
        }
    }
    _historalDataIndex = scanner.getHistoricalTemporalIndex();
}

/** Internal method to perform the randomization. */
int TemporalRandomizer::randomize(unsigned int iSimulation, const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes) {
    setSeed(iSimulation);
    // This will need refactoring if we ever implement multiple data time ranges.
    const DataTimeRange& range = _time_range_sets.getDataTimeRangeSets().front();
    DataTimeRange zeroRange(range.getStart() + _zero_translation_additive, range.getEnd() + _zero_translation_additive);
    int TotalSimC = 0;

    if (_parameters.isPerformingDayOfWeekAdjustment()) {
        for (size_t i=0; i < treeNodes.size(); ++i) {
            if (!treeNodes.randomized(i) || !treeNodes.getIntC(i)) continue; // skip if not randomized or zero node cases
            SimulationNode& simNode(treeSimNodes[i]);
            const NodeStructure::CountContainer_t & counts = treeNodes.getIntC_C(i);
            for (size_t idx = 0; idx < counts.size(); ++idx) {
                NodeStructure::count_t cases = counts[idx] - (idx + 1 == counts.size() ? 0 : counts[idx + 1]);
                for (NodeStructure::count_t c = 0; c < cases; ++c) {
                    // For the associated day of week, by this idx, get the uniformly distributed time index along all of the same week day.
                    DataTimeRange::index_t idxDay = static_cast<DataTimeRange::index_t>(Equilikely(static_cast<long>(1), static_cast<long>(_day_of_week_indexes[idx % 7].size()), _random_number_generator));
                    ++(simNode.refIntC_C()[_day_of_week_indexes[idx % 7][idxDay - 1]]);
                    ++TotalSimC;
                }
            }
        }
    } else if (_censored_data) {
        for (size_t i=0; i < treeNodes.size(); ++i) {
            NodeStructure::count_t nodeC = treeNodes.getIntC(i);
            if (!treeNodes.randomized(i) || !nodeC) continue; // skip if not randomized or zero node cases
            const NodeStructure::CensorDist_t& censor_distribution = _node_censors[i];
            SimulationNode& simNode(treeSimNodes[i]);
            int censor_count=0;
            for (NodeStructure::CensorDist_t::const_iterator itr=censor_distribution.begin(); itr != censor_distribution.end(); ++itr) {
                for (NodeStructure::count_t c=0; c < itr->second; ++c) {
                    // Distribute the censored case within the censor period -- data time range start to the censor time, inclusively.
                    DataTimeRange::index_t idx = static_cast<DataTimeRange::index_t>(Equilikely(static_cast<long>(zeroRange.getStart()), static_cast<long>(itr->first), _random_number_generator));
                    ++(simNode.refIntC_C()[idx]);
                    ++TotalSimC;
                    ++censor_count;
                }
            }
            // Now apply any of the cases that were not censored on this node -- they are distributed across entire data time range.
            for (NodeStructure::count_t c=0; c < nodeC - censor_count; ++c) {
                DataTimeRange::index_t idx = static_cast<DataTimeRange::index_t>(Equilikely(static_cast<long>(zeroRange.getStart()), static_cast<long>(zeroRange.getEnd()), _random_number_generator));
                ++(simNode.refIntC_C()[idx]);
                ++TotalSimC;
            }
        }
    } else if (_parameters.isApplyingExclusionTimeRanges()) {
        for (size_t i = 0; i < treeNodes.size(); ++i) {
            NodeStructure::count_t nodeC = treeNodes.getIntC(i);
            if (!treeNodes.randomized(i) || !nodeC) continue; // skip if not randomized or zero node cases
            SimulationNode& simNode(treeSimNodes[i]);
            for (NodeStructure::count_t c = 0; c < nodeC; ++c) {
                DataTimeRange::index_t idx;
                do {
                    idx = static_cast<DataTimeRange::index_t>(Equilikely(static_cast<long>(zeroRange.getStart()), static_cast<long>(zeroRange.getEnd()), _random_number_generator));
				} while (_window_exclusions.test(idx)); // skip trying until index is not in the exclusion set
                ++(simNode.refIntC_C()[idx]);
                ++TotalSimC;
            }
        }
    } else {
        for (size_t i=0; i < treeNodes.size(); ++i) {
            NodeStructure::count_t nodeC = treeNodes.getIntC(i);
            if (!treeNodes.randomized(i) || !nodeC) continue; // skip if not randomized or zero node cases
            SimulationNode& simNode(treeSimNodes[i]);
            for (NodeStructure::count_t c=0; c < nodeC; ++c) {
                DataTimeRange::index_t idx = static_cast<DataTimeRange::index_t>(Equilikely(static_cast<long>(zeroRange.getStart()), static_cast<long>(zeroRange.getEnd()), _random_number_generator));
                ++(simNode.refIntC_C()[idx]);
                ++TotalSimC;
            }
        }
    }
    // sanity check
    if (TotalSimC != _total_C)
        throw prg_error("Number of simulated cases does not equal total cases: %d != %d.", "TemporalRandomizer::randomize(...)", TotalSimC, _total_C);
    return _total_C;
}

/** Creates randomized data under the null hypothesis for Poisson model, assigning data to DataSet objects structures.
    Random number generator seed initialized based upon 'iSimulation' index. */
int TemporalRandomizer::RandomizeData(unsigned int iSimulation, const ScanRunner::NodeStructureContainer_t& treeNodes, boost::mutex& mutex, SimNodeContainer_t& treeSimNodes) {
    // clear simulation data
    std::for_each(treeSimNodes.begin(), treeSimNodes.end(), std::mem_fn(&SimulationNode::clear));

    int TotalSimC = 0;
    if (_read_data) {
        boost::mutex::scoped_lock lock(mutex);
        TotalSimC = read(_read_filename, iSimulation, treeNodes, treeSimNodes, mutex);
    } else { // else standard randomization
        TotalSimC = randomize(iSimulation, NodesProxy(treeNodes, _parameters.getDataOnlyOnLeaves()), treeSimNodes);
    }
    // write simulation data to file if requested
    if (_write_data) {
        boost::mutex::scoped_lock lock(mutex);
        write(_write_filename, treeSimNodes);
    }
    // now set simulation data structures as cumulative
    std::for_each(treeSimNodes.begin(), treeSimNodes.end(), std::mem_fn(&SimulationNode::setCumulative));
    //------------------------ UPDATING THE TREE -----------------------------------
    for (size_t i=0; i < treeNodes.size(); i++)
        addSimC_C(i, i, treeSimNodes[i].getIntC_C(), treeSimNodes, treeNodes);

    /*
    // TODO: Should the sparsity assignment carry over from real data or be assigned from simulated data?
    if (Parameters::isTemporalScanType(_parameters.getScanType()) && _parameters.getConditionalType() == Parameters::NODEANDTIME && _parameters.isPerformingDayOfWeekAdjustment()) {
        for (auto& pnode : treeSimNodes)
            pnode.refSparseData() = NodeStructure::isSparseDataBy(0, _historalDataIndex, pnode.getBrC_C());
    }
    */

    return TotalSimC;
}

/** Reads simulation data from file. */
int TemporalRandomizer::read(const std::string& filename, unsigned int simulation, const ScanRunner::NodeStructureContainer_t& treeNodes, SimNodeContainer_t& treeSimNodes, boost::mutex& mutex) {
    std::ifstream stream;
    if (!stream.is_open()) stream.open(filename.c_str());
    if (!stream) throw resolvable_error("Error: Could not open file '%s' to read the simulated data.\n", filename.c_str());

    int count, total=0;

    // seek line offset for reading iSimulation'th simulation data
    unsigned int skip = static_cast<unsigned int>((simulation - 1) * treeSimNodes.size());
    for (unsigned int i=0; i < skip; ++i)
        stream.ignore(std::numeric_limits<int>::max(), '\n');

    size_t checkNodes = treeSimNodes.size();
    for (size_t i=0; i < treeSimNodes.size(); ++i) {
        SimulationNode& simNode(treeSimNodes[i]);
        int branch = 0;
        size_t checkC = simNode.getIntC_C().size();
        for (size_t s=0; s < simNode.getIntC_C().size(); ++s) {
            // check for end of file yet we should have more to read
            if (!(stream >> count) && i < checkNodes && s < checkC) {
                if (stream.eof())
                    throw resolvable_error("Error: Simulated data file does not contain enough data in simulation %d. Expecting %d nodes with %d datum but could only read %d nodes with %d datum.\n", simulation, checkNodes, checkC, i+1, s);
                throw resolvable_error("Error: Simulated data file appears to contain invalid data in simulation %d. Datum could not be read as integer for element %d of node %d.\n", simulation, s, i+1);
            }

            simNode.refIntC_C()[s] = count;
            branch += count;
        }
        total += branch;
        // check that the total read count equals node branch count?
        if (branch != treeNodes[i]->getBrC())
            throw resolvable_error("Error: Simulation count (%d) for node %s in simulated data file does not equal branch count (%d).\n",
                                   branch, treeNodes[i]->getIdentifier().c_str(), treeNodes[i]->getBrC());
        treeSimNodes[i].refBrC() = 0;
    }
    stream.close();
    return total;
}

/** Writes simulation data to file. */
void TemporalRandomizer::write(const std::string& filename, const SimNodeContainer_t& treeSimNodes) {
    std::ofstream stream;

    // open output file
    stream.open(filename.c_str(), std::ios::ate|std::ios::app);
    if (!stream) throw resolvable_error("Error: Could not open the simulated data output file '%s'.\n", filename.c_str());
    for (size_t i=0; i < treeSimNodes.size(); ++i) {
        const SimulationNode& simNode(treeSimNodes[i]);
        for (size_t s=0; s < simNode.getIntC_C().size(); ++s) {
            stream << simNode.getIntC_C()[s] << " ";
        }
        stream << std::endl;
    }
    stream.close();
}

//********** ConditionalTemporalRandomizer **********

ConditionalTemporalRandomizer::ConditionalTemporalRandomizer(const ScanRunner& scanner, long lInitialSeed)
            : TemporalRandomizer(scanner, lInitialSeed), AbstractPermutedDataRandomizer(scanner.getParameters(), lInitialSeed) {

    StationaryContainerCollection_t::iterator stationaryItr = gvStationaryAttributeCollections.begin();
    PermutedContainerCollection_t::iterator permutedItr = gvOriginalPermutedAttributeCollections.begin();
    // assign stationary and permuted data from scanner nodes
    for (const auto& node: scanner.getNodes()) {
        const auto& counts = node->getIntC_C();
        for (size_t timeIdx=0; timeIdx < counts.size(); ++timeIdx) {
            if (_dayOfWeekAdjustment) {
                // Group with other weekdays, if performing day of week adjustment. Otherwise only one group.
                stationaryItr = gvStationaryAttributeCollections.begin() + static_cast<size_t>(timeIdx % 7);
                permutedItr = gvOriginalPermutedAttributeCollections.begin() + static_cast<size_t>(timeIdx % 7);
            }
            NodeStructure::count_t num_cases = counts[timeIdx] -  (timeIdx + 1 >= counts.size() ? 0 : counts[timeIdx + 1]);
            if (!num_cases) continue;
            // With DOW adjustment, a sparse node's cases are not tied to their weekday. Hold their node IDs aside to be dealt
            // into the weekday collections each simulation; their dates still go into the weekday's permuted collection as usual.
            if (_dayOfWeekAdjustment && node->isSparseData()) {
                std::fill_n(std::back_inserter(_sparse_case_nodes), num_cases, node->getID());
                if (_sparse_slots.empty()) _sparse_slots.assign(7, 0);
                _sparse_slots[timeIdx % 7] += static_cast<size_t>(num_cases);
            } else
                std::fill_n(std::back_inserter(*stationaryItr), num_cases, ConditionalTemporalStationary_t(node->getID()));
            std::fill_n(std::back_inserter(*permutedItr), num_cases, ConditionalTemporalPermuted_t(timeIdx));
        }
    }
    // If there exists sparse data, create helper structure to assist with reset on each simulation.
    if (!_sparse_case_nodes.empty()) {
        for (const auto& collection : gvStationaryAttributeCollections)
            _fixed_stationary_size.push_back(collection.size());
    }
}

/** Assigns the sparse nodes' cases to weekdays for this simulation. The sparse node IDs are shuffled and
    dealt in order into the leftover weekday slot (node totals and weekday totals kept).
    Each weekday collection is then paired with shuffled dates by SortPermutedAttribute(), as usual. */
void ConditionalTemporalRandomizer::dealSparseCases() {
    // Shuffle a copy of the original order -- starting from the same order each time keeps results independent of
    // which simulations this randomizer (thread) ran before.
    std::vector<int> nodes(_sparse_case_nodes);
    for (size_t j=nodes.size(); j > 1; --j)
        std::swap(nodes[j - 1], nodes[static_cast<size_t>(Equilikely(0L, static_cast<long>(j - 1), _random_number_generator))]);
    std::vector<int>::const_iterator itr = nodes.begin();
    for (size_t d=0; d < gvStationaryAttributeCollections.size(); ++d) {
        StationaryContainer_t& collection = gvStationaryAttributeCollections[d];
        collection.erase(collection.begin() + _fixed_stationary_size[d], collection.end()); // drop the previous simulation's sparse cases
        for (size_t c=0; c < _sparse_slots[d]; ++c, ++itr)
            collection.push_back(ConditionalTemporalStationary_t(*itr));
    }
}

/** Assigns randomized case data to tree simulation node data structures. */
void ConditionalTemporalRandomizer::AssignRandomizedData(const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes) {
    int TotalSimC = 0;
    StationaryContainerCollection_t::iterator itrSC=gvStationaryAttributeCollections.begin();
    PermutedContainerCollection_t::iterator itrPC=gvPermutedAttributeCollections.begin();
    // iterate through each separate collection of stationary/permuted collections
    for (; itrSC != gvStationaryAttributeCollections.end(); ++itrSC, ++itrPC) {
        StationaryContainer_t::iterator itrS=itrSC->begin();
        PermutedContainer_t::iterator itrP=itrPC->begin();
        // for each stationary/permutation pair, updating the number of cases for node/time
        for (; itrS != itrSC->end(); ++itrS, ++itrP) {
            ++(treeSimNodes[itrS->GetStationaryVariable()].refIntC_C()[(*itrP).GetPermutedVariable()]);
            ++TotalSimC;
        }
    }
    if (TotalSimC != _total_C) // sanity check
        throw prg_error("Number of simulated cases does not equal total cases: %d != %d.", "ConditionalTemporalRandomizer::AssignRandomizedData(...)", TotalSimC, _total_C);
}

int ConditionalTemporalRandomizer::randomize(unsigned int iSimulation, const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes) {
    setSeed(iSimulation);
    // sparse nodes are not held to their weekday counts -- redistribute their cases across weekdays first
    if (!_sparse_case_nodes.empty()) dealSparseCases();
    // assign random numbers to permuted attribute and sort
    SortPermutedAttribute(_random_number_generator);
    // re-assign dataset's simulation data
    AssignRandomizedData(treeNodes, treeSimNodes);
    return _total_C;
}

//////////////////////////////// TemporalAlternativeHypothesisRandomizer //////////////////////////////////////////

/** Constructor */
TemporalAlternativeHypothesisRandomizer::TemporalAlternativeHypothesisRandomizer(const ScanRunner& scanner, long lInitialSeed) : TemporalRandomizer(scanner, lInitialSeed) {}

/** Creates randomized under the null hypothesis for Poisson model, assigning data to DataSet objects structures.
    Random number generator seed initialized based upon 'iSimulation' index. */
int TemporalAlternativeHypothesisRandomizer::randomize(unsigned int iSimulation, const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes) {
    setSeed(iSimulation);
    // clear simulation data
    std::for_each(treeSimNodes.begin(), treeSimNodes.end(), std::mem_fn(&SimulationNode::clear));

    // This will need refactoring if we ever implement multiple data time ranges.
    const DataTimeRange& range = _time_range_sets.getDataTimeRangeSets().front();
    DataTimeRange zeroRange(range.getStart() + _zero_translation_additive, range.getEnd() + _zero_translation_additive);
    int TotalSimC = 0;

    mt19937 generator(iSimulation);
    if (_parameters.isPerformingDayOfWeekAdjustment()) {
        throw prg_error("TemporalAlternativeHypothesisRandomizer is not implemented for the day of week adjustment.", "randomize()");

        /* NOTE: Below was my best guess at this algorithm for the day of week adjustment. Martin said it wasn't correct since the process of aligning
                 the randomized index to a day of week index did not fairly work when those segments could not all be equal in length. We would have to
                 create separate measure arrays for each day of week as a pre-step. Martin decided to hold-off on this effort. */

        ///* Iterate through all nodes, randomizing the location of cases within each nodes temporal window - but keeps cases on same day of week (Monday, Tuesday, etc.). */
        //for (size_t i=0; i < treeNodes.size(); ++i) {
        //    SimulationNode& simNode(treeSimNodes[i]);
        //    const NodeStructure::CountContainer_t & counts = treeNodes.getIntC_C(i);
        //    /* Iterate through all temporal indexes and redistribute the cases within same day of week. */
        //    for (size_t idx=0; idx < counts.size(); ++idx) {
        //        NodeStructure::count_t nodeC = counts[idx] - (idx + 1 == counts.size() ? 0 : counts[idx + 1]);
        //        /* Are there cases in this interval? */
        //        if (nodeC) {
        //            /* Get the collection of temporal indexes for day of week. that idx belongs to. */
        //            const ScanRunner::TimeIntervalContainer_t dowIndexes = _day_of_week_indexes[idx % 7];
        //            /* Get adjusted values for this node -- this is the measure array we adjusted from the alternative hypothesis file. */
        //            const NodeStructure::ExpectedContainer_t& measure = treeNodes.getIntN_C(i);
        //            /* Create a distribution from zero to cumulative maximum in elevated risk array -- for current node and current day of week (idx % 7). */
        //            boost::random::uniform_real_distribution<> distribution(0.0, measure[std::min(dowIndexes.back(),static_cast<unsigned int>(zeroRange.getEnd()))]);
        //            /* For each case, distribute to other same day of week - by using the adjusted measure array. */
        //            for (NodeStructure::count_t c=0; c < nodeC; ++c) {
        //                /* Randomly generate a value between zero and cumulative maximum, then find where that value fails in measure array. */
        //                NodeStructure::ExpectedContainer_t::const_iterator itr = std::upper_bound(measure.begin(), measure.end(), distribution(generator));
        //                DataTimeRange::index_t idx = std::max(0, (itr == measure.end() ? static_cast<DataTimeRange::index_t>(measure.size()) : static_cast<DataTimeRange::index_t>(std::distance(measure.begin(), itr))) - 1);
        //                /* Now we know where the random value fails in the context of entire data time range, but need to convert that value to the day of week indexes. */
        //                ScanRunner::TimeIntervalContainer_t::const_iterator itrDOWIdx = std::upper_bound(dowIndexes.begin(), dowIndexes.end(), static_cast<unsigned int>(idx));
        //                DataTimeRange::index_t idxDOW = std::max(0, (itrDOWIdx == dowIndexes.end() ? static_cast<DataTimeRange::index_t>(dowIndexes.size()) : static_cast<DataTimeRange::index_t>(std::distance(dowIndexes.begin(), itrDOWIdx))) - 1);
        //                /* Now we can assign this randomized case and update total. */
        //                ++(simNode.refIntC_C()[dowIndexes[idxDOW]]);
        //                ++TotalSimC;
        //            }
        //        }
        //    }
        //}
    } else {
        /** Iterate through all the nodes and redistribute cases within the same node's intervals. */
        for (size_t i=0; i < treeNodes.size(); ++i) {
            NodeStructure::count_t nodeC = treeNodes.getIntC(i);
            if (!treeNodes.randomized(i) || !nodeC) continue; // skip if not randomized or zero node cases
            SimulationNode& simNode(treeSimNodes[i]);
            // Get adjusted values for this node -- this is the measure array we adjusted from the alternative hypothesis file.
            const NodeStructure::ExpectedContainer_t& measure = treeNodes.getIntN_C(i);
            // Create a distribution from zero to cumulative maximum in elevated risk array -- for current node.
            boost::random::uniform_real_distribution<> distribution(0.0, measure.back());
            // For each case, distribute to other interval - by using the adjusted measure array.
            for (NodeStructure::count_t c=0; c < nodeC; ++c) {
                // For each case, randomly generate a value between zero and cumulative maximum, then find where that value fails in measure array.
                double rv = distribution(generator);
                NodeStructure::ExpectedContainer_t::const_iterator itr = std::upper_bound(measure.begin(), measure.end(), rv);
                DataTimeRange::index_t idx = static_cast<DataTimeRange::index_t>(std::distance(measure.begin(), itr)) - 1;
                // Now we can assign this randomized case and update total.
                ++(simNode.refIntC_C()[idx]);
                ++TotalSimC;
            }
        }
    }
    // sanity check
    if (TotalSimC != _total_C)
        throw prg_error("Number of simulated cases does not equal total cases: %d != %d.", "TemporalAlternativeHypothesisRandomizer::randomize(...)", TotalSimC, _total_C);

    // now set simulation data structures as cumulative
    std::for_each(treeSimNodes.begin(), treeSimNodes.end(), std::mem_fn(&SimulationNode::setCumulative));

    return _total_C;
}
