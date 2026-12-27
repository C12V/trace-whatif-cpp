#include "whatif/engine.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <thread>

namespace whatif {

namespace {

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

double pct_delta(double base, double cur) noexcept {
    if (base <= 0.0) {
        return 0.0;
    }
    return ((cur - base) / base) * 100.0;
}

std::string lower_copy(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool is_canary_label(const std::string& cohort) {
    std::string c = lower_copy(cohort);
    return c == "canary" || c == "treatment" || c == "experiment" || c == "v2";
}

bool is_baseline_label(const std::string& cohort) {
    std::string c = lower_copy(cohort);
    return c == "baseline" || c == "control" || c == "prod" || c == "v1";
}

}

bool WhatIfRule::matches(const Span& span) const noexcept {
    return wildcard_match(service_pattern, span.service) &&
           wildcard_match(operation_pattern, span.operation);
}

DurationNs WhatIfRule::apply(DurationNs duration_ns) const noexcept {
    double d = static_cast<double>(duration_ns);
    double out = d;
    switch (op) {
        case RuleOp::Scale:
            out = d * factor;
            break;
        case RuleOp::Sub:
            out = d - static_cast<double>(delta_ns);
            break;
        case RuleOp::Add:
            out = d + static_cast<double>(delta_ns);
            break;
        case RuleOp::Set:
            out = static_cast<double>(delta_ns);
            break;
    }
    if (!std::isfinite(out) || out < 0.0) {
        return 0;
    }
    return static_cast<DurationNs>(std::llround(out));
}

bool parse_whatif_rules(std::string_view spec, std::vector<WhatIfRule>& rules, std::string& error) {
    rules.clear();
    error.clear();
    spec = trim(spec);
    if (spec.empty()) {
        return true;
    }

    std::size_t start = 0;
    while (start <= spec.size()) {
        std::size_t comma = spec.find(',', start);
        std::string_view token = comma == std::string_view::npos
                                     ? spec.substr(start)
                                     : spec.substr(start, comma - start);
        token = trim(token);
        if (!token.empty()) {
            std::size_t eq = token.find('=');
            if (eq == std::string_view::npos || eq == 0) {
                error = "Invalid what-if rule (expected service:op[op]=val): " + std::string(token);
                return false;
            }
            RuleOp op = RuleOp::Set;
            std::size_t lhs_end = eq;
            char prev = token[eq - 1];
            if (prev == '*') {
                op = RuleOp::Scale;
                lhs_end = eq - 1;
            } else if (prev == '-') {
                op = RuleOp::Sub;
                lhs_end = eq - 1;
            } else if (prev == '+') {
                op = RuleOp::Add;
                lhs_end = eq - 1;
            }

            std::string_view lhs = trim(token.substr(0, lhs_end));
            std::string_view rhs = trim(token.substr(eq + 1));
            if (lhs.empty() || rhs.empty()) {
                error = "Incomplete what-if rule: " + std::string(token);
                return false;
            }

            WhatIfRule rule;
            rule.op = op;
            std::size_t colon = lhs.find(':');
            if (colon == std::string_view::npos) {
                rule.service_pattern = std::string(lhs);
                rule.operation_pattern = "*";
            } else {
                rule.service_pattern = std::string(trim(lhs.substr(0, colon)));
                rule.operation_pattern = std::string(trim(lhs.substr(colon + 1)));
                if (rule.service_pattern.empty()) {
                    rule.service_pattern = "*";
                }
                if (rule.operation_pattern.empty()) {
                    rule.operation_pattern = "*";
                }
            }

            if (op == RuleOp::Scale) {
                std::string rhs_str(rhs);
                char* endp = nullptr;
                double f = std::strtod(rhs_str.c_str(), &endp);
                if (!endp || *endp != '\0' || !std::isfinite(f) || f < 0.0) {
                    error = "Invalid scale factor in rule: " + std::string(token);
                    return false;
                }
                rule.factor = f;
            } else {
                DurationNs d = 0;
                if (!parse_duration_ns(rhs, d) || d < 0) {
                    error = "Invalid duration in rule: " + std::string(token);
                    return false;
                }
                rule.delta_ns = d;
            }
            rules.push_back(std::move(rule));
        }

        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return true;
}

QuantileSummary WhatIfEngine::summarize(const DDSketch& sketch) {
    QuantileSummary qs;
    qs.count = sketch.count();
    qs.mean_ns = sketch.mean();
    qs.p50_ns = sketch.quantile(0.50);
    qs.p95_ns = sketch.quantile(0.95);
    qs.p99_ns = sketch.quantile(0.99);
    qs.p999_ns = sketch.quantile(0.999);
    qs.min_ns = sketch.min();
    qs.max_ns = sketch.max();
    qs.negative_clamped = sketch.negative_clamped_count();
    return qs;
}

EngineReport WhatIfEngine::evaluate(const std::vector<Trace>& traces,
                                    const std::vector<WhatIfRule>& rules,
                                    std::size_t num_threads,
                                    DurationNs overlap_eps_ns) const {
    EngineReport report;
    const std::size_t total = traces.size();
    if (total == 0) {
        return report;
    }

    if (num_threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        num_threads = hw == 0 ? 1 : std::min<std::size_t>(hw, 16);
    }
    num_threads = std::max<std::size_t>(1, std::min(num_threads, total));
    report.threads_used = num_threads;
    report.trace_results.resize(total);

    struct ServiceAccum {
        double before_ns = 0.0;
        double after_ns = 0.0;
        double critical_saved_ns = 0.0;
        std::size_t span_count = 0;
        std::size_t critical_span_count = 0;
    };

    struct WorkerState {
        DDSketch before;
        DDSketch after;
        DDSketch baseline_before;
        DDSketch baseline_after;
        DDSketch canary_before;
        DDSketch canary_after;
        std::unordered_map<std::string, ServiceAccum> services;
        std::size_t skew_corrections = 0;
        std::size_t dropped_links = 0;
    };

    std::vector<WorkerState> workers(num_threads);

    auto run_range = [&](std::size_t tid, std::size_t begin, std::size_t end) {
        auto& ws = workers[tid];
        for (std::size_t i = begin; i < end; ++i) {
            const auto& trace = traces[i];
            TraceDag dag = TraceDag::build(trace, overlap_eps_ns);
            ws.skew_corrections += dag.skew_corrections();
            ws.dropped_links += dag.dropped_cyclic_links();

            DagAnalysis base = dag.analyze(false);
            auto weights = dag.extract_weights();
            const auto& adj = dag.adj();
            const auto& spans = dag.spans();

            std::vector<DurationNs> span_after_dur(spans.size(), 0);
            for (std::size_t u = 0; u < adj.size(); ++u) {
                for (std::size_t ei = 0; ei < adj[u].size(); ++ei) {
                    const auto& e = adj[u][ei];
                    if (e.kind != EdgeKind::SpanDuration && e.kind != EdgeKind::SelfGap) {
                        continue;
                    }
                    if (e.span_index < 0) {
                        continue;
                    }
                    const auto& sp = spans[e.span_index];
                    DurationNs w = e.weight_ns;
                    bool matched = false;
                    for (const auto& rule : rules) {
                        if (rule.matches(sp)) {
                            w = rule.apply(w);
                            matched = true;
                        }
                    }
                    if (matched) {
                        weights[u][ei] = w;
                    }
                }
            }

            DagAnalysis mod = rules.empty() ? base : dag.analyze_with_weights(weights, false);

            ws.before.add(static_cast<double>(base.total_duration_ns));
            ws.after.add(static_cast<double>(mod.total_duration_ns));

            if (is_baseline_label(trace.cohort)) {
                ws.baseline_before.add(static_cast<double>(base.total_duration_ns));
                ws.baseline_after.add(static_cast<double>(mod.total_duration_ns));
            } else if (is_canary_label(trace.cohort)) {
                ws.canary_before.add(static_cast<double>(base.total_duration_ns));
                ws.canary_after.add(static_cast<double>(mod.total_duration_ns));
            }

            for (std::size_t si = 0; si < spans.size(); ++si) {
                const auto& sp = spans[si];
                const auto& bt = base.span_timings[si];
                const auto& mt = mod.span_timings[si];
                DurationNs bdur = bt.effective_end_ns - bt.effective_start_ns;
                DurationNs mdur = mt.effective_end_ns - mt.effective_start_ns;
                auto& acc = ws.services[sp.service];
                ++acc.span_count;
                if (bt.is_leaf) {
                    acc.before_ns += static_cast<double>(bdur);
                    acc.after_ns += static_cast<double>(mdur);
                }
                if (bt.is_critical) {
                    ++acc.critical_span_count;
                    if (bt.is_leaf && bdur > mdur) {
                        acc.critical_saved_ns += static_cast<double>(bdur - mdur);
                    }
                }
            }

            report.trace_results[i] = TraceResult{
                trace.trace_id,
                trace.cohort,
                base.total_duration_ns,
                mod.total_duration_ns,
                dag.skew_corrections()
            };
        }
    };

    if (num_threads == 1) {
        run_range(0, 0, total);
    } else {
        std::vector<std::jthread> threads;
        threads.reserve(num_threads);
        std::size_t chunk = (total + num_threads - 1) / num_threads;
        for (std::size_t t = 0; t < num_threads; ++t) {
            std::size_t begin = t * chunk;
            if (begin >= total) {
                break;
            }
            std::size_t end = std::min(total, begin + chunk);
            threads.emplace_back([&, t, begin, end]() { run_range(t, begin, end); });
        }
    }

    DDSketch merged_before;
    DDSketch merged_after;
    DDSketch merged_base_before;
    DDSketch merged_base_after;
    DDSketch merged_canary_before;
    DDSketch merged_canary_after;
    std::unordered_map<std::string, ServiceAccum> merged_services;

    for (const auto& ws : workers) {
        merged_before.merge(ws.before);
        merged_after.merge(ws.after);
        merged_base_before.merge(ws.baseline_before);
        merged_base_after.merge(ws.baseline_after);
        merged_canary_before.merge(ws.canary_before);
        merged_canary_after.merge(ws.canary_after);
        report.total_skew_corrections += ws.skew_corrections;
        report.total_dropped_links += ws.dropped_links;
        for (const auto& [svc, acc] : ws.services) {
            auto& dst = merged_services[svc];
            dst.before_ns += acc.before_ns;
            dst.after_ns += acc.after_ns;
            dst.critical_saved_ns += acc.critical_saved_ns;
            dst.span_count += acc.span_count;
            dst.critical_span_count += acc.critical_span_count;
        }
    }

    report.before = summarize(merged_before);
    report.after = summarize(merged_after);

    report.service_deltas.reserve(merged_services.size());
    for (const auto& [svc, acc] : merged_services) {
        ServiceDelta sd;
        sd.service = svc;
        sd.before_total_ms = acc.before_ns / 1e6;
        sd.after_total_ms = acc.after_ns / 1e6;
        sd.saved_total_ms = (acc.before_ns - acc.after_ns) / 1e6;
        sd.critical_saved_ms = acc.critical_saved_ns / 1e6;
        sd.span_count = acc.span_count;
        sd.critical_span_count = acc.critical_span_count;
        report.service_deltas.push_back(std::move(sd));
    }
    std::sort(report.service_deltas.begin(), report.service_deltas.end(),
              [](const ServiceDelta& a, const ServiceDelta& b) {
                  if (std::fabs(a.critical_saved_ms - b.critical_saved_ms) > 1e-9) {
                      return a.critical_saved_ms > b.critical_saved_ms;
                  }
                  if (std::fabs(a.saved_total_ms - b.saved_total_ms) > 1e-9) {
                      return a.saved_total_ms > b.saved_total_ms;
                  }
                  return a.service < b.service;
              });

    if (merged_base_before.count() > 0 && merged_canary_before.count() > 0) {
        report.cohort.available = true;
        report.cohort.baseline_before = summarize(merged_base_before);
        report.cohort.baseline_after = summarize(merged_base_after);
        report.cohort.canary_before = summarize(merged_canary_before);
        report.cohort.canary_after = summarize(merged_canary_after);
        report.cohort.delta_p50_pct =
            pct_delta(report.cohort.baseline_before.p50_ns, report.cohort.canary_before.p50_ns);
        report.cohort.delta_p95_pct =
            pct_delta(report.cohort.baseline_before.p95_ns, report.cohort.canary_before.p95_ns);
        report.cohort.delta_p99_pct =
            pct_delta(report.cohort.baseline_before.p99_ns, report.cohort.canary_before.p99_ns);
        report.cohort.delta_p999_pct =
            pct_delta(report.cohort.baseline_before.p999_ns, report.cohort.canary_before.p999_ns);
    }

    return report;
}

CohortComparison WhatIfEngine::compare_cohorts(const std::vector<Trace>& baseline_traces,
                                               const std::vector<Trace>& canary_traces,
                                               const std::vector<WhatIfRule>& rules,
                                               std::size_t num_threads,
                                               DurationNs overlap_eps_ns) const {
    EngineReport base_rep = evaluate(baseline_traces, rules, num_threads, overlap_eps_ns);
    EngineReport canary_rep = evaluate(canary_traces, rules, num_threads, overlap_eps_ns);
    CohortComparison cmp;
    cmp.available = (base_rep.before.count > 0 && canary_rep.before.count > 0);
    cmp.baseline_before = base_rep.before;
    cmp.baseline_after = base_rep.after;
    cmp.canary_before = canary_rep.before;
    cmp.canary_after = canary_rep.after;
    if (cmp.available) {
        cmp.delta_p50_pct = pct_delta(cmp.baseline_before.p50_ns, cmp.canary_before.p50_ns);
        cmp.delta_p95_pct = pct_delta(cmp.baseline_before.p95_ns, cmp.canary_before.p95_ns);
        cmp.delta_p99_pct = pct_delta(cmp.baseline_before.p99_ns, cmp.canary_before.p99_ns);
        cmp.delta_p999_pct = pct_delta(cmp.baseline_before.p999_ns, cmp.canary_before.p999_ns);
    }
    return cmp;
}

}
