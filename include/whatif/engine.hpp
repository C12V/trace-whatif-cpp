#pragma once

#include "whatif/dag.hpp"
#include "whatif/ddsketch.hpp"
#include "whatif/span.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace whatif {

enum class RuleOp {
    Scale,
    Sub,
    Add,
    Set,
    Cap,
    ScaleTail,
    LogNormal,
    Hedge
};

struct WhatIfRule {
    std::string raw_spec;
    std::string service_pattern;
    std::string operation_pattern;
    RuleOp op = RuleOp::Scale;
    double factor = 1.0;
    DurationNs delta_ns = 0;
    double quantile = 0.95;
    bool hedge_uses_quantile = false;
    double lognorm_mu = 0.0;
    double lognorm_sigma = 0.0;

    bool matches(const Span& span) const noexcept;
    bool is_stochastic() const noexcept {
        return op == RuleOp::LogNormal || op == RuleOp::Hedge;
    }
    DurationNs apply_deterministic(DurationNs duration_ns) const noexcept;
};

bool parse_whatif_rules(std::string_view spec, std::vector<WhatIfRule>& rules, std::string& error);

struct QuantileSummary {
    uint64_t count = 0;
    double mean_ns = 0.0;
    double p50_ns = 0.0;
    double p95_ns = 0.0;
    double p99_ns = 0.0;
    double p999_ns = 0.0;
    double min_ns = 0.0;
    double max_ns = 0.0;
    uint64_t negative_clamped = 0;
};

struct ServiceDelta {
    std::string service;
    double before_total_ms = 0.0;
    double after_total_ms = 0.0;
    double saved_total_ms = 0.0;
    double critical_saved_ms = 0.0;
    std::size_t span_count = 0;
    std::size_t critical_span_count = 0;
};

struct CohortComparison {
    bool available = false;
    std::string baseline_label = "baseline";
    std::string canary_label = "canary";
    QuantileSummary baseline_before;
    QuantileSummary baseline_after;
    QuantileSummary canary_before;
    QuantileSummary canary_after;
    double delta_p50_pct = 0.0;
    double delta_p95_pct = 0.0;
    double delta_p99_pct = 0.0;
    double delta_p999_pct = 0.0;
};

struct RuleHedgeStats {
    std::string rule_spec;
    DurationNs threshold_ns = 0;
    uint64_t eligible_requests = 0;
    uint64_t extra_requests = 0;
    double qps_overhead_pct = 0.0;
};

struct HedgeStats {
    bool active = false;
    uint64_t eligible_requests = 0;
    uint64_t extra_requests = 0;
    double qps_overhead_pct = 0.0;
    double p99_gain_ms = 0.0;
    double p99_gain_pct = 0.0;
    std::vector<RuleHedgeStats> per_rule;
};

struct AttributionEntry {
    std::string key;
    std::size_t span_count = 0;
    std::size_t critical_span_count = 0;
    double marginal_p99_zero_ms = 0.0;
    double marginal_p99_zero_pct = 0.0;
    double marginal_p99_10pct_ms = 0.0;
    double marginal_p99_10pct_pct = 0.0;
    double shadow_ceiling_ratio = 0.0;
};

struct TraceResult {
    std::string trace_id;
    std::string cohort;
    DurationNs before_ns = 0;
    DurationNs after_ns = 0;
    std::size_t skew_corrections = 0;
};

struct EngineOptions {
    std::size_t num_threads = 0;
    DurationNs overlap_eps_ns = 0;
    std::size_t mc_runs = 1;
    uint64_t seed = 42;
};

struct EngineReport {
    QuantileSummary before;
    QuantileSummary after;
    std::vector<ServiceDelta> service_deltas;
    CohortComparison cohort;
    HedgeStats hedge;
    std::vector<TraceResult> trace_results;
    std::size_t threads_used = 1;
    std::size_t mc_runs = 1;
    uint64_t seed = 42;
    std::size_t total_skew_corrections = 0;
    std::size_t total_dropped_links = 0;
};

class WhatIfEngine {
public:
    static QuantileSummary summarize(const DDSketch& sketch);

    static void apply_deterministic_rules_to_dag(const TraceDag& dag,
                                                 const std::vector<WhatIfRule>& rules,
                                                 std::vector<std::vector<DurationNs>>& weights);

    EngineReport evaluate(const std::vector<Trace>& traces,
                          const std::vector<WhatIfRule>& rules,
                          const EngineOptions& options) const;

    EngineReport evaluate(const std::vector<Trace>& traces,
                          const std::vector<WhatIfRule>& rules,
                          std::size_t num_threads = 0,
                          DurationNs overlap_eps_ns = 0) const;

    CohortComparison compare_cohorts(const std::vector<Trace>& baseline_traces,
                                     const std::vector<Trace>& canary_traces,
                                     const std::vector<WhatIfRule>& rules,
                                     std::size_t num_threads = 0,
                                     DurationNs overlap_eps_ns = 0) const;

    std::vector<AttributionEntry> compute_attribution(const std::vector<Trace>& traces,
                                                      std::size_t num_threads = 0,
                                                      DurationNs overlap_eps_ns = 0) const;
};

}
