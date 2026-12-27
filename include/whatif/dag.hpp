#pragma once

#include "whatif/span.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace whatif {

enum class EdgeKind : uint8_t {
    SpanDuration,
    SelfGap,
    LaunchOffset,
    SyncJoin,
    FollowsFrom,
    Virtual
};

struct DagEdge {
    int to = -1;
    DurationNs weight_ns = 0;
    DurationNs baseline_weight_ns = 0;
    int span_index = -1;
    EdgeKind kind = EdgeKind::Virtual;
};

struct DagNode {
    int span_index = -1;
    bool is_start = false;
    bool is_end = false;
    bool is_virtual = true;
};

struct SpanTiming {
    int span_index = -1;
    DurationNs sanitized_start_ns = 0;
    DurationNs sanitized_end_ns = 0;
    DurationNs effective_start_ns = 0;
    DurationNs effective_end_ns = 0;
    DurationNs self_time_ns = 0;
    DurationNs slack_ns = 0;
    DurationNs max_saving_ns = 0;
    int shadow_limiter_span = -1;
    int depth = 0;
    bool is_leaf = true;
    bool is_critical = false;
    bool skew_adjusted = false;
};

struct DagAnalysis {
    DurationNs total_duration_ns = 0;
    std::vector<DurationNs> earliest_ns;
    std::vector<DurationNs> latest_ns;
    std::vector<SpanTiming> span_timings;
    std::vector<int> critical_span_indices;
};

class TraceDag {
public:
    static TraceDag build(const Trace& trace, DurationNs overlap_eps_ns = 0);

    const std::vector<Span>& spans() const noexcept { return spans_; }
    const std::vector<DagNode>& nodes() const noexcept { return nodes_; }
    const std::vector<std::vector<DagEdge>>& adj() const noexcept { return adj_; }
    const std::vector<int>& topo_order() const noexcept { return topo_; }

    int source_node() const noexcept { return source_; }
    int sink_node() const noexcept { return sink_; }
    int span_start_node(std::size_t idx) const noexcept { return span_start_[idx]; }
    int span_end_node(std::size_t idx) const noexcept { return span_end_[idx]; }
    bool span_is_leaf(std::size_t idx) const noexcept { return span_is_leaf_[idx]; }
    DurationNs overlap_eps_ns() const noexcept { return overlap_eps_ns_; }
    std::size_t skew_corrections() const noexcept { return skew_corrections_; }
    std::size_t negative_duration_clamps() const noexcept { return neg_clamps_; }
    std::size_t dropped_cyclic_links() const noexcept { return dropped_links_; }
    bool is_acyclic() const noexcept { return acyclic_; }

    DurationNs span_self_time(std::size_t idx,
                              const std::vector<std::vector<DurationNs>>* weights = nullptr) const noexcept;

    void set_span_self_time(std::size_t idx,
                            DurationNs new_total_ns,
                            std::vector<std::vector<DurationNs>>& weights) const;

    DagAnalysis analyze(bool compute_shadow = true) const;
    DagAnalysis analyze_with_weights(const std::vector<std::vector<DurationNs>>& edge_weights,
                                     bool compute_shadow = false) const;

    std::vector<std::vector<DurationNs>> extract_weights() const;

private:
    std::vector<Span> spans_;
    std::vector<int> span_start_;
    std::vector<int> span_end_;
    std::vector<int> span_depth_;
    std::vector<bool> span_is_leaf_;
    std::vector<bool> span_skew_adjusted_;
    std::vector<std::vector<std::pair<int, std::size_t>>> span_self_edges_;
    std::vector<DagNode> nodes_;
    std::vector<std::vector<DagEdge>> adj_;
    std::vector<std::vector<DagEdge>> radj_;
    std::vector<int> topo_;
    int source_ = 0;
    int sink_ = 1;
    DurationNs overlap_eps_ns_ = 0;
    std::size_t skew_corrections_ = 0;
    std::size_t neg_clamps_ = 0;
    std::size_t dropped_links_ = 0;
    bool acyclic_ = true;

    bool has_path(int from, int to) const;
    void compute_topo_order();
    DagAnalysis run_pass(const std::vector<std::vector<DurationNs>>* override_weights,
                         bool compute_shadow) const;
};

}
