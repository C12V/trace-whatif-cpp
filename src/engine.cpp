#include "whatif/engine.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <random>
#include <thread>
#include <unordered_set>

namespace whatif {

namespace {

constexpr double kZ99 = 2.3263478740408408;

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

uint64_t splitmix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

double uniform01(uint64_t seed) noexcept {
    uint64_t v = splitmix64(seed);
    return static_cast<double>(v >> 11) * (1.0 / 9007199254740992.0);
}

double normal01(uint64_t seed) noexcept {
    double u1 = std::max(1e-12, uniform01(seed));
    double u2 = uniform01(seed ^ 0xA5A5A5A5A5A5A5A5ULL);
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * 3.14159265358979323846 * u2);
}

bool parse_double(std::string_view s, double& out) noexcept {
    s = trim(s);
    if (s.empty()) {
        return false;
    }
    std::string buf(s);
    char* endp = nullptr;
    double v = std::strtod(buf.c_str(), &endp);
    if (!endp || *endp != '\0' || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

bool parse_percentile(std::string_view s, double& q_out) noexcept {
    s = trim(s);
    if (s.size() < 2 || (s[0] != 'p' && s[0] != 'P')) {
        return false;
    }
    double pct = 0.0;
    if (!parse_double(s.substr(1), pct)) {
        return false;
    }
    if (pct <= 0.0 || pct >= 100.0) {
        return false;
    }
    q_out = pct / 100.0;
    return true;
}

void split_pattern(std::string_view lhs, std::string& svc, std::string& op) {
    lhs = trim(lhs);
    std::size_t colon = lhs.find(':');
    if (colon == std::string_view::npos) {
        svc = std::string(lhs);
        op = "*";
    } else {
        svc = std::string(trim(lhs.substr(0, colon)));
        op = std::string(trim(lhs.substr(colon + 1)));
        if (svc.empty()) svc = "*";
        if (op.empty()) op = "*";
    }
}

std::vector<std::string_view> split_top_level_commas(std::string_view spec) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    int depth = 0;
    for (std::size_t i = 0; i < spec.size(); ++i) {
        if (spec[i] == '(') {
            ++depth;
        } else if (spec[i] == ')' && depth > 0) {
            --depth;
        } else if (spec[i] == ',' && depth == 0) {
            parts.push_back(trim(spec.substr(start, i - start)));
            start = i + 1;
        }
    }
    parts.push_back(trim(spec.substr(start)));
    return parts;
}

struct EmpiricalDist {
    std::vector<DurationNs> samples;
    bool sorted = false;

    void finalize() {
        if (!sorted) {
            std::sort(samples.begin(), samples.end());
            sorted = true;
        }
    }

    DurationNs quantile(double q) const noexcept {
        if (samples.empty()) {
            return 0;
        }
        if (q <= 0.0) return samples.front();
        if (q >= 1.0) return samples.back();
        double pos = q * static_cast<double>(samples.size() - 1);
        std::size_t idx = static_cast<std::size_t>(std::floor(pos));
        return samples[idx];
    }

    DurationNs sample(uint64_t seed) const noexcept {
        if (samples.empty()) {
            return 0;
        }
        std::size_t idx = static_cast<std::size_t>(splitmix64(seed) % samples.size());
        return samples[idx];
    }
};

struct PrebuiltTrace {
    const Trace* trace = nullptr;
    TraceDag dag;
    DagAnalysis base;
};

}

bool WhatIfRule::matches(const Span& span) const noexcept {
    return wildcard_match(service_pattern, span.service) &&
           wildcard_match(operation_pattern, span.operation);
}

DurationNs WhatIfRule::apply_deterministic(DurationNs duration_ns) const noexcept {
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
        case RuleOp::Cap:
            return std::min(duration_ns, delta_ns);
        case RuleOp::ScaleTail:
        case RuleOp::LogNormal:
        case RuleOp::Hedge:
            return duration_ns;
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

    for (std::string_view token : split_top_level_commas(spec)) {
        if (token.empty()) {
            continue;
        }
        WhatIfRule rule;
        rule.raw_spec = std::string(token);

        std::size_t tilde = token.find('~');
        std::size_t at = token.find('@');
        std::size_t eq = token.find('=');

        if (tilde != std::string_view::npos && (at == std::string_view::npos || tilde < at) &&
            (eq == std::string_view::npos || tilde < eq)) {
            std::string_view lhs = trim(token.substr(0, tilde));
            std::string_view rhs = trim(token.substr(tilde + 1));
            if (lhs.empty() || rhs.size() < 11 ||
                lower_copy(rhs.substr(0, 10)) != "lognormal(" || rhs.back() != ')') {
                error = "Invalid lognormal rule: " + std::string(token);
                return false;
            }
            split_pattern(lhs, rule.service_pattern, rule.operation_pattern);
            std::string_view inside = rhs.substr(10, rhs.size() - 11);
            bool has_p50 = false;
            bool has_p99 = false;
            DurationNs p50_ns = 0;
            DurationNs p99_ns = 0;
            for (std::string_view kv : split_top_level_commas(inside)) {
                std::size_t kveq = kv.find('=');
                if (kveq == std::string_view::npos) {
                    error = "Invalid parameter in lognormal rule: " + std::string(kv);
                    return false;
                }
                std::string k = lower_copy(trim(kv.substr(0, kveq)));
                std::string_view v = trim(kv.substr(kveq + 1));
                DurationNs d = 0;
                if (!parse_duration_ns(v, d) || d <= 0) {
                    error = "Invalid positive duration in lognormal rule: " + std::string(kv);
                    return false;
                }
                if (k == "p50") {
                    p50_ns = d;
                    has_p50 = true;
                } else if (k == "p99") {
                    p99_ns = d;
                    has_p99 = true;
                } else {
                    error = "Unknown lognormal parameter: " + k;
                    return false;
                }
            }
            if (!has_p50 || !has_p99 || p99_ns < p50_ns) {
                error = "lognormal rule requires positive p50 and p99 >= p50: " + std::string(token);
                return false;
            }
            rule.op = RuleOp::LogNormal;
            rule.lognorm_mu = std::log(static_cast<double>(p50_ns));
            rule.lognorm_sigma = std::log(static_cast<double>(p99_ns) / static_cast<double>(p50_ns)) / kZ99;
            rules.push_back(std::move(rule));
            continue;
        }

        if (at != std::string_view::npos && (eq == std::string_view::npos || at < eq)) {
            std::string_view lhs = trim(token.substr(0, at));
            std::string_view rhs = trim(token.substr(at + 1));
            if (lhs.empty() || rhs.empty()) {
                error = "Incomplete @ rule: " + std::string(token);
                return false;
            }
            split_pattern(lhs, rule.service_pattern, rule.operation_pattern);
            std::string rhs_low = lower_copy(rhs);
            if (rhs_low.rfind("cap=", 0) == 0) {
                DurationNs d = 0;
                if (!parse_duration_ns(rhs.substr(4), d) || d < 0) {
                    error = "Invalid duration in @cap rule: " + std::string(token);
                    return false;
                }
                rule.op = RuleOp::Cap;
                rule.delta_ns = d;
                rules.push_back(std::move(rule));
                continue;
            }
            if (rhs_low.rfind("hedge=", 0) == 0) {
                std::string_view val = trim(rhs.substr(6));
                double q = 0.0;
                DurationNs d = 0;
                if (parse_percentile(val, q)) {
                    rule.op = RuleOp::Hedge;
                    rule.hedge_uses_quantile = true;
                    rule.quantile = q;
                } else if (parse_duration_ns(val, d) && d >= 0) {
                    rule.op = RuleOp::Hedge;
                    rule.hedge_uses_quantile = false;
                    rule.delta_ns = d;
                } else {
                    error = "Invalid @hedge threshold (expected pXX or duration): " + std::string(token);
                    return false;
                }
                rules.push_back(std::move(rule));
                continue;
            }
            if (rhs_low.rfind("scale_tail(", 0) == 0 && rhs.back() == ')') {
                std::string_view inside = rhs.substr(11, rhs.size() - 12);
                auto args = split_top_level_commas(inside);
                if (args.size() != 2) {
                    error = "@scale_tail requires (pXX,factor): " + std::string(token);
                    return false;
                }
                double q = 0.0;
                double f = 0.0;
                if (!parse_percentile(args[0], q) || !parse_double(args[1], f) || f < 0.0) {
                    error = "Invalid @scale_tail arguments: " + std::string(token);
                    return false;
                }
                rule.op = RuleOp::ScaleTail;
                rule.quantile = q;
                rule.factor = f;
                rules.push_back(std::move(rule));
                continue;
            }
            error = "Unknown @ directive in rule: " + std::string(token);
            return false;
        }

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
        rule.op = op;
        split_pattern(lhs, rule.service_pattern, rule.operation_pattern);

        if (op == RuleOp::Scale) {
            double f = 0.0;
            if (!parse_double(rhs, f) || f < 0.0) {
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

void WhatIfEngine::apply_deterministic_rules_to_dag(const TraceDag& dag,
                                                    const std::vector<WhatIfRule>& rules,
                                                    std::vector<std::vector<DurationNs>>& weights) {
    if (rules.empty()) {
        return;
    }
    const auto& spans = dag.spans();
    for (std::size_t si = 0; si < spans.size(); ++si) {
        const auto& sp = spans[si];
        bool matched = false;
        DurationNs cur = dag.span_self_time(si, &weights);
        for (const auto& rule : rules) {
            if (rule.matches(sp) && !rule.is_stochastic() && rule.op != RuleOp::ScaleTail) {
                cur = rule.apply_deterministic(cur);
                matched = true;
            }
        }
        if (matched) {
            dag.set_span_self_time(si, cur, weights);
        }
    }
}

EngineReport WhatIfEngine::evaluate(const std::vector<Trace>& traces,
                                    const std::vector<WhatIfRule>& rules,
                                    std::size_t num_threads,
                                    DurationNs overlap_eps_ns) const {
    EngineOptions opts;
    opts.num_threads = num_threads;
    opts.overlap_eps_ns = overlap_eps_ns;
    opts.mc_runs = 1;
    opts.seed = 42;
    return evaluate(traces, rules, opts);
}

EngineReport WhatIfEngine::evaluate(const std::vector<Trace>& traces,
                                    const std::vector<WhatIfRule>& rules,
                                    const EngineOptions& options) const {
    EngineReport report;
    const std::size_t total = traces.size();
    if (total == 0) {
        return report;
    }

    bool has_stochastic = false;
    bool has_hedge = false;
    bool needs_empirical = false;
    for (const auto& r : rules) {
        if (r.is_stochastic()) has_stochastic = true;
        if (r.op == RuleOp::Hedge) has_hedge = true;
        if (r.op == RuleOp::Hedge || r.op == RuleOp::ScaleTail) needs_empirical = true;
    }

    const std::size_t mc_runs = has_stochastic ? std::max<std::size_t>(1, options.mc_runs) : 1;
    report.mc_runs = mc_runs;
    report.seed = options.seed;

    std::size_t num_threads = options.num_threads;
    if (num_threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        num_threads = hw == 0 ? 1 : std::min<std::size_t>(hw, 16);
    }
    num_threads = std::max<std::size_t>(1, std::min(num_threads, total));
    report.threads_used = num_threads;
    report.trace_results.resize(total);

    std::vector<PrebuiltTrace> prebuilt(total);
    std::unordered_map<std::string, EmpiricalDist> op_dists;
    std::vector<DurationNs> rule_thresholds(rules.size(), 0);

    auto build_range = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            prebuilt[i].trace = &traces[i];
            prebuilt[i].dag = TraceDag::build(traces[i], options.overlap_eps_ns);
            prebuilt[i].base = prebuilt[i].dag.analyze(false);
        }
    };

    if (num_threads == 1) {
        build_range(0, total);
    } else {
        std::vector<std::jthread> threads;
        threads.reserve(num_threads);
        std::size_t chunk = (total + num_threads - 1) / num_threads;
        for (std::size_t t = 0; t < num_threads; ++t) {
            std::size_t begin = t * chunk;
            if (begin >= total) break;
            std::size_t end = std::min(total, begin + chunk);
            threads.emplace_back([&, begin, end]() { build_range(begin, end); });
        }
    }

    if (needs_empirical) {
        for (const auto& pt : prebuilt) {
            const auto& spans = pt.dag.spans();
            for (std::size_t si = 0; si < spans.size(); ++si) {
                DurationNs self_ns = pt.base.span_timings[si].self_time_ns;
                if (pt.dag.span_is_leaf(si) || self_ns > 0) {
                    op_dists[spans[si].key()].samples.push_back(self_ns);
                }
            }
        }
        for (auto& [k, d] : op_dists) {
            d.finalize();
        }
        for (std::size_t ri = 0; ri < rules.size(); ++ri) {
            const auto& rule = rules[ri];
            if (rule.op == RuleOp::ScaleTail || (rule.op == RuleOp::Hedge && rule.hedge_uses_quantile)) {
                std::vector<DurationNs> merged;
                for (const auto& pt : prebuilt) {
                    const auto& spans = pt.dag.spans();
                    for (std::size_t si = 0; si < spans.size(); ++si) {
                        if (rule.matches(spans[si])) {
                            DurationNs self_ns = pt.base.span_timings[si].self_time_ns;
                            if (pt.dag.span_is_leaf(si) || self_ns > 0) {
                                merged.push_back(self_ns);
                            }
                        }
                    }
                }
                if (!merged.empty()) {
                    std::sort(merged.begin(), merged.end());
                    double pos = rule.quantile * static_cast<double>(merged.size() - 1);
                    rule_thresholds[ri] = merged[static_cast<std::size_t>(std::floor(pos))];
                }
            } else if (rule.op == RuleOp::Hedge) {
                rule_thresholds[ri] = rule.delta_ns;
            }
        }
    }

    struct ServiceAccum {
        double before_ns = 0.0;
        double after_ns = 0.0;
        double critical_saved_ns = 0.0;
        std::size_t span_count = 0;
        std::size_t critical_span_count = 0;
    };

    struct HedgeAccum {
        uint64_t eligible = 0;
        uint64_t extra = 0;
    };

    struct WorkerState {
        DDSketch before;
        DDSketch after;
        DDSketch baseline_before;
        DDSketch baseline_after;
        DDSketch canary_before;
        DDSketch canary_after;
        std::unordered_map<std::string, ServiceAccum> services;
        std::vector<HedgeAccum> hedge_per_rule;
        std::size_t skew_corrections = 0;
        std::size_t dropped_links = 0;
    };

    std::vector<WorkerState> workers(num_threads);
    for (auto& ws : workers) {
        ws.hedge_per_rule.resize(rules.size());
    }

    auto eval_range = [&](std::size_t tid, std::size_t begin, std::size_t end) {
        auto& ws = workers[tid];
        for (std::size_t i = begin; i < end; ++i) {
            const auto& pt = prebuilt[i];
            const auto& trace = *pt.trace;
            const auto& dag = pt.dag;
            const auto& base = pt.base;
            const auto& spans = dag.spans();
            ws.skew_corrections += dag.skew_corrections();
            ws.dropped_links += dag.dropped_cyclic_links();

            double sum_after_ns = 0.0;
            std::vector<double> span_after_self_sum(spans.size(), 0.0);

            for (std::size_t run = 0; run < mc_runs; ++run) {
                auto weights = dag.extract_weights();
                bool any_mod = false;

                if (!rules.empty()) {
                    for (std::size_t si = 0; si < spans.size(); ++si) {
                        const auto& sp = spans[si];
                        const bool is_leaf = dag.span_is_leaf(si);
                        DurationNs cur = base.span_timings[si].self_time_ns;
                        if (!is_leaf && cur == 0) {
                            bool has_add_or_set = false;
                            for (const auto& rule : rules) {
                                if (rule.matches(sp) && (rule.op == RuleOp::Add || rule.op == RuleOp::Set ||
                                                         rule.op == RuleOp::LogNormal)) {
                                    has_add_or_set = true;
                                    break;
                                }
                            }
                            if (!has_add_or_set) {
                                continue;
                            }
                        }

                        bool matched = false;
                        for (std::size_t ri = 0; ri < rules.size(); ++ri) {
                            const auto& rule = rules[ri];
                            if (!rule.matches(sp)) {
                                continue;
                            }
                            matched = true;
                            if (rule.op == RuleOp::ScaleTail) {
                                DurationNs thr = rule_thresholds[ri];
                                if (cur > thr) {
                                    DurationNs scaled = static_cast<DurationNs>(
                                        std::llround(static_cast<double>(cur) * rule.factor));
                                    // Preserve monotonic ordering at the tail threshold.
                                    cur = std::max(thr, std::max<DurationNs>(0, scaled));
                                }
                            } else if (rule.op == RuleOp::LogNormal) {
                                uint64_t rseed = options.seed ^
                                                 (static_cast<uint64_t>(i) * 0x9e3779b97f4a7c15ULL) ^
                                                 (static_cast<uint64_t>(run) * 0xbf58476d1ce4e5b9ULL) ^
                                                 (static_cast<uint64_t>(si) * 0x94d049bb133111ebULL) ^
                                                 (static_cast<uint64_t>(ri) * 0x517cc1b727220a95ULL);
                                double z = normal01(rseed);
                                double val = std::exp(rule.lognorm_mu + rule.lognorm_sigma * z);
                                if (!std::isfinite(val) || val < 0.0) val = 0.0;
                                cur = static_cast<DurationNs>(std::llround(val));
                            } else if (rule.op == RuleOp::Hedge) {
                                DurationNs th = rule_thresholds[ri];
                                ++ws.hedge_per_rule[ri].eligible;
                                if (cur > th) {
                                    ++ws.hedge_per_rule[ri].extra;
                                    auto it = op_dists.find(sp.key());
                                    if (it != op_dists.end()) {
                                        uint64_t rseed = options.seed ^
                                                         (static_cast<uint64_t>(i) * 0x9e3779b97f4a7c15ULL) ^
                                                         (static_cast<uint64_t>(run) * 0xbf58476d1ce4e5b9ULL) ^
                                                         (static_cast<uint64_t>(si) * 0x94d049bb133111ebULL) ^
                                                         (static_cast<uint64_t>(ri) * 0x2545f4914f6cdd1dULL);
                                        DurationNs d2 = it->second.sample(rseed);
                                        DurationNs hedge_total = th + d2;
                                        cur = std::min(cur, hedge_total);
                                    }
                                }
                            } else {
                                cur = rule.apply_deterministic(cur);
                            }
                        }

                        if (matched) {
                            dag.set_span_self_time(si, cur, weights);
                            any_mod = true;
                        }
                    }
                }

                DagAnalysis mod = any_mod ? dag.analyze_with_weights(weights, false) : base;
                ws.before.add(static_cast<double>(base.total_duration_ns));
                ws.after.add(static_cast<double>(mod.total_duration_ns));
                sum_after_ns += static_cast<double>(mod.total_duration_ns);

                if (is_baseline_label(trace.cohort)) {
                    ws.baseline_before.add(static_cast<double>(base.total_duration_ns));
                    ws.baseline_after.add(static_cast<double>(mod.total_duration_ns));
                } else if (is_canary_label(trace.cohort)) {
                    ws.canary_before.add(static_cast<double>(base.total_duration_ns));
                    ws.canary_after.add(static_cast<double>(mod.total_duration_ns));
                }

                for (std::size_t si = 0; si < spans.size(); ++si) {
                    span_after_self_sum[si] += static_cast<double>(mod.span_timings[si].self_time_ns);
                }
            }

            const double inv_runs = 1.0 / static_cast<double>(mc_runs);
            for (std::size_t si = 0; si < spans.size(); ++si) {
                const auto& sp = spans[si];
                const auto& bt = base.span_timings[si];
                double bself = static_cast<double>(bt.self_time_ns);
                double mself = span_after_self_sum[si] * inv_runs;
                auto& acc = ws.services[sp.service];
                ++acc.span_count;
                acc.before_ns += bself;
                acc.after_ns += mself;
                if (bt.is_critical) {
                    ++acc.critical_span_count;
                    if (bself > mself) {
                        acc.critical_saved_ns += (bself - mself);
                    }
                }
            }

            report.trace_results[i] = TraceResult{
                trace.trace_id,
                trace.cohort,
                base.total_duration_ns,
                static_cast<DurationNs>(std::llround(sum_after_ns * inv_runs)),
                dag.skew_corrections()
            };
        }
    };

    if (num_threads == 1) {
        eval_range(0, 0, total);
    } else {
        std::vector<std::jthread> threads;
        threads.reserve(num_threads);
        std::size_t chunk = (total + num_threads - 1) / num_threads;
        for (std::size_t t = 0; t < num_threads; ++t) {
            std::size_t begin = t * chunk;
            if (begin >= total) break;
            std::size_t end = std::min(total, begin + chunk);
            threads.emplace_back([&, t, begin, end]() { eval_range(t, begin, end); });
        }
    }

    DDSketch merged_before;
    DDSketch merged_after;
    DDSketch merged_base_before;
    DDSketch merged_base_after;
    DDSketch merged_canary_before;
    DDSketch merged_canary_after;
    std::unordered_map<std::string, ServiceAccum> merged_services;
    std::vector<HedgeAccum> merged_hedge(rules.size());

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
        for (std::size_t ri = 0; ri < rules.size(); ++ri) {
            merged_hedge[ri].eligible += ws.hedge_per_rule[ri].eligible;
            merged_hedge[ri].extra += ws.hedge_per_rule[ri].extra;
        }
    }

    report.before = summarize(merged_before);
    report.after = summarize(merged_after);

    if (has_hedge) {
        report.hedge.active = true;
        for (std::size_t ri = 0; ri < rules.size(); ++ri) {
            if (rules[ri].op != RuleOp::Hedge) {
                continue;
            }
            RuleHedgeStats rhs;
            rhs.rule_spec = rules[ri].raw_spec;
            rhs.threshold_ns = rule_thresholds[ri];
            rhs.eligible_requests = merged_hedge[ri].eligible;
            rhs.extra_requests = merged_hedge[ri].extra;
            rhs.qps_overhead_pct = rhs.eligible_requests > 0
                                       ? (100.0 * static_cast<double>(rhs.extra_requests) /
                                          static_cast<double>(rhs.eligible_requests))
                                       : 0.0;
            report.hedge.eligible_requests += rhs.eligible_requests;
            report.hedge.extra_requests += rhs.extra_requests;
            report.hedge.per_rule.push_back(std::move(rhs));
        }
        if (report.hedge.eligible_requests > 0) {
            report.hedge.qps_overhead_pct =
                100.0 * static_cast<double>(report.hedge.extra_requests) /
                static_cast<double>(report.hedge.eligible_requests);
        }
        report.hedge.p99_gain_ms = (report.before.p99_ns - report.after.p99_ns) / 1e6;
        report.hedge.p99_gain_pct =
            report.before.p99_ns > 0.0
                ? ((report.before.p99_ns - report.after.p99_ns) / report.before.p99_ns) * 100.0
                : 0.0;
    }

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

std::vector<AttributionEntry> WhatIfEngine::compute_attribution(const std::vector<Trace>& traces,
                                                                std::size_t num_threads,
                                                                DurationNs overlap_eps_ns) const {
    const std::size_t total = traces.size();
    if (total == 0) {
        return {};
    }
    if (num_threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        num_threads = hw == 0 ? 1 : std::min<std::size_t>(hw, 16);
    }
    num_threads = std::max<std::size_t>(1, std::min(num_threads, total));

    std::vector<PrebuiltTrace> prebuilt(total);
    auto build_range = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            prebuilt[i].trace = &traces[i];
            prebuilt[i].dag = TraceDag::build(traces[i], overlap_eps_ns);
            prebuilt[i].base = prebuilt[i].dag.analyze(false);
        }
    };
    if (num_threads == 1) {
        build_range(0, total);
    } else {
        std::vector<std::jthread> threads;
        std::size_t chunk = (total + num_threads - 1) / num_threads;
        for (std::size_t t = 0; t < num_threads; ++t) {
            std::size_t begin = t * chunk;
            if (begin >= total) break;
            std::size_t end = std::min(total, begin + chunk);
            threads.emplace_back([&, begin, end]() { build_range(begin, end); });
        }
    }

    DDSketch base_sketch;
    struct KeyInfo {
        std::size_t span_count = 0;
        std::size_t critical_span_count = 0;
        std::vector<std::size_t> trace_indices;
        double crit_self_sum = 0.0;
        double crit_saved_sum = 0.0;
    };
    std::unordered_map<std::string, KeyInfo> keys;

    for (std::size_t i = 0; i < total; ++i) {
        const auto& pt = prebuilt[i];
        base_sketch.add(static_cast<double>(pt.base.total_duration_ns));
        std::unordered_set<std::string> seen_in_trace;
        const auto& spans = pt.dag.spans();
        for (std::size_t si = 0; si < spans.size(); ++si) {
            std::string k = spans[si].key();
            auto& ki = keys[k];
            ++ki.span_count;
            if (pt.base.span_timings[si].is_critical) {
                ++ki.critical_span_count;
                ki.crit_self_sum += static_cast<double>(pt.base.span_timings[si].self_time_ns);
            }
            if (seen_in_trace.insert(k).second) {
                ki.trace_indices.push_back(i);
            }
        }
    }

    const double base_p99 = base_sketch.quantile(0.99);
    std::vector<std::string> key_list;
    key_list.reserve(keys.size());
    for (const auto& [k, _] : keys) {
        key_list.push_back(k);
    }

    std::vector<AttributionEntry> entries(key_list.size());
    std::size_t k_threads = std::max<std::size_t>(1, std::min(num_threads, key_list.size()));

    auto eval_keys = [&](std::size_t begin, std::size_t end) {
        for (std::size_t idx = begin; idx < end; ++idx) {
            const std::string& k = key_list[idx];
            const auto& ki = keys.at(k);
            std::unordered_set<std::size_t> affected(ki.trace_indices.begin(), ki.trace_indices.end());

            DDSketch zero_sketch;
            DDSketch ten_sketch;
            double crit_saved = 0.0;

            for (std::size_t ti = 0; ti < total; ++ti) {
                const auto& pt = prebuilt[ti];
                if (affected.count(ti) == 0) {
                    double d = static_cast<double>(pt.base.total_duration_ns);
                    zero_sketch.add(d);
                    ten_sketch.add(d);
                    continue;
                }
                auto w_zero = pt.dag.extract_weights();
                auto w_ten = w_zero;
                const auto& spans = pt.dag.spans();
                for (std::size_t si = 0; si < spans.size(); ++si) {
                    if (spans[si].key() == k) {
                        DurationNs self_ns = pt.base.span_timings[si].self_time_ns;
                        pt.dag.set_span_self_time(si, 0, w_zero);
                        DurationNs reduced = static_cast<DurationNs>(
                            std::llround(static_cast<double>(self_ns) * 0.9));
                        pt.dag.set_span_self_time(si, reduced, w_ten);
                    }
                }
                DagAnalysis rz = pt.dag.analyze_with_weights(w_zero, false);
                DagAnalysis rt = pt.dag.analyze_with_weights(w_ten, false);
                zero_sketch.add(static_cast<double>(rz.total_duration_ns));
                ten_sketch.add(static_cast<double>(rt.total_duration_ns));
                if (pt.base.total_duration_ns > rz.total_duration_ns) {
                    crit_saved += static_cast<double>(pt.base.total_duration_ns - rz.total_duration_ns);
                }
            }

            double z_p99 = zero_sketch.quantile(0.99);
            double t_p99 = ten_sketch.quantile(0.99);
            AttributionEntry e;
            e.key = k;
            e.span_count = ki.span_count;
            e.critical_span_count = ki.critical_span_count;
            e.marginal_p99_zero_ms = (base_p99 - z_p99) / 1e6;
            e.marginal_p99_zero_pct = base_p99 > 0.0 ? ((base_p99 - z_p99) / base_p99) * 100.0 : 0.0;
            e.marginal_p99_10pct_ms = (base_p99 - t_p99) / 1e6;
            e.marginal_p99_10pct_pct = base_p99 > 0.0 ? ((base_p99 - t_p99) / base_p99) * 100.0 : 0.0;
            e.shadow_ceiling_ratio = ki.crit_self_sum > 0.0
                                         ? std::clamp(crit_saved / ki.crit_self_sum, 0.0, 1.0)
                                         : 0.0;
            entries[idx] = std::move(e);
        }
    };

    if (k_threads == 1) {
        eval_keys(0, key_list.size());
    } else {
        std::vector<std::jthread> threads;
        std::size_t chunk = (key_list.size() + k_threads - 1) / k_threads;
        for (std::size_t t = 0; t < k_threads; ++t) {
            std::size_t begin = t * chunk;
            if (begin >= key_list.size()) break;
            std::size_t end = std::min(key_list.size(), begin + chunk);
            threads.emplace_back([&, begin, end]() { eval_keys(begin, end); });
        }
    }

    std::sort(entries.begin(), entries.end(),
              [](const AttributionEntry& a, const AttributionEntry& b) {
                  if (std::fabs(a.marginal_p99_zero_ms - b.marginal_p99_zero_ms) > 1e-6) {
                      return a.marginal_p99_zero_ms > b.marginal_p99_zero_ms;
                  }
                  if (std::fabs(a.marginal_p99_10pct_ms - b.marginal_p99_10pct_ms) > 1e-6) {
                      return a.marginal_p99_10pct_ms > b.marginal_p99_10pct_ms;
                  }
                  return a.key < b.key;
              });
    return entries;
}

}
