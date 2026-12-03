//******************************************************************************
#ifndef __TemporalRandomizer_H
#define __TemporalRandomizer_H
//******************************************************************************
#include "Randomization.h"
#include "RandomDistribution.h"
#include "PermutationDataRandomizer.h"
#include <boost/dynamic_bitset.hpp>

/** Data randomizer for uniform tree-time scan. */
class TemporalRandomizer : public AbstractRandomizer {
protected:
    typedef std::list<std::pair<int, NodeStructure::count_t> > censor_distribution_t;
    typedef std::vector<censor_distribution_t> node_censor_container_t;

    int                         _total_C;
    double                      _total_N;
    const DataTimeRangeSet    & _time_range_sets;
    DataTimeRange::index_t      _zero_translation_additive;
    const ScanRunner::DayOfWeekIndexes_t  & _day_of_week_indexes;
    bool                        _censored_data;
    node_censor_container_t     _node_censors;
    const boost::dynamic_bitset<>& _window_exclusions;
    int _historalDataIndex=0;

    virtual int randomize(unsigned int iSimulation, const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes);
    virtual int read(const std::string& filename, unsigned int simulation, const ScanRunner::NodeStructureContainer_t& treeNodes, SimNodeContainer_t& treeSimNodes, boost::mutex& mutex);
    virtual void write(const std::string& filename, const SimNodeContainer_t& treeSimNodes);

public:
    TemporalRandomizer(const ScanRunner& scanner, long lInitialSeed=RandomNumberGenerator::glDefaultSeed);
    virtual ~TemporalRandomizer() {}

    virtual TemporalRandomizer * clone() const {return new TemporalRandomizer(*this);}
    virtual int RandomizeData(unsigned int iSimulation, const ScanRunner::NodeStructureContainer_t& treeNodes, boost::mutex& mutex, SimNodeContainer_t& treeSimNodes);
};

typedef StationaryAttribute<int> ConditionalTemporalStationary_t; // node Id
typedef PermutedAttribute<size_t> ConditionalTemporalPermuted_t;  // time index

/** Data randomizer for tree-time scan that conditions on the number of cases on each branch and on the total number of cases on each day summed over all the leaves */
class ConditionalTemporalRandomizer : public TemporalRandomizer, public AbstractPermutedDataRandomizer<ConditionalTemporalStationary_t, ConditionalTemporalPermuted_t> {
    protected:
        // *****************************************
        // Exploratory: DOW adjustment applied only to non-sparse nodes.
        // The stationary collection for each weekday is [non-sparse node IDs (fixed)] + [sparse node IDs dealt this simulation].
        std::vector<int>    _sparse_case_nodes;    // node ID of every case belonging to a sparse node, in original order
        std::vector<size_t> _fixed_stationary_size; // per weekday: number of non-sparse cases at the front of the stationary collection
        std::vector<size_t> _sparse_slots;          // per weekday: number of sparse cases (C^S_d) -- fixed by conditioning on time

        void dealSparseCases();
        // *****************************************

        virtual void AssignRandomizedData(const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes);
        virtual int randomize(unsigned int iSimulation, const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes);

    public:
        ConditionalTemporalRandomizer(const ScanRunner& scanner, long lInitialSeed=RandomNumberGenerator::glDefaultSeed);
        virtual ~ConditionalTemporalRandomizer() {}
        virtual ConditionalTemporalRandomizer * clone() const {return new ConditionalTemporalRandomizer(*this);}
};

/** Data randomizer for time-only and tree-time scans in power evaluations. */
class TemporalAlternativeHypothesisRandomizer : public TemporalRandomizer {
    protected:
        virtual int randomize(unsigned int iSimulation, const AbstractNodesProxy& treeNodes, SimNodeContainer_t& treeSimNodes);

    public:
        TemporalAlternativeHypothesisRandomizer(const ScanRunner& scanner, long lInitialSeed=RandomNumberGenerator::glDefaultSeed);
        virtual ~TemporalAlternativeHypothesisRandomizer() {}

        virtual TemporalAlternativeHypothesisRandomizer * clone() const {return new TemporalAlternativeHypothesisRandomizer(*this);}
};
//******************************************************************************
#endif
