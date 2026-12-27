#include "whatif/contention.hpp"
#include "whatif/dag.hpp"
#include "whatif/engine.hpp"
#include "whatif/json_stream.hpp"
#include "whatif/svg_export.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

namespace {

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --input <file>       NDJSON, OTLP JSON, Jaeger JSON, or Zipkin v2 trace file\n"
              << "  --baseline <file>    Baseline cohort trace file\n"
              << "  --canary <file>      Canary cohort trace file\n"
              << "  --what-if <rules>    Rules, e.g. \"db:query*=0.5,db:query@cap=50ms,db:query@hedge=p95\"\n"
              << "                       Also: @scale_tail(p90,0.5), ~lognormal(p50=15ms,p99=80ms)\n"
              << "  --mc-runs <K>        Monte Carlo runs for stochastic rules (default 1)\n"
              << "  --seed <S>           Deterministic PRNG seed (default 42)\n"
              << "  --threads <N>        Worker thread count (0 = auto)\n"
              << "  --eps <dur>          Overlap tolerance for sequential sibling edge (default 0)\n"
              << "  --attribution        Compute marginal p99 attribution per service:operation\n"
              << "  --contention         Run causal arrival-concurrency contention analysis\n"
              << "  --bench <N>          Run built-in benchmark on N synthetic spans (1 vs 4 threads)\n"
              << "  --svg <out.svg>      Export Flame-Critical-Path SVG\n"
              << "  --trace-id <id>      Select specific trace ID for SVG / shadow report\n"
              << "  --json               Emit JSON summary report\n"
              << "  --help               Show this help\n";
}

std::vector<whatif::Trace> generate_bench_traces(std::size_t target_spans, uint64_t seed) {
    constexpr std::size_t kSpansPerTrace = 10;
    const std::size_t trace_count = std::max<std::size_t>(1, target_spans / kSpansPerTrace);
    std::mt19937_64 rng(seed);
    std::lognormal_distribution<double> db_dist(std::log(25e6), 0.75);
    std::lognormal_distribution<double> search_dist(std::log(18e6), 0.6);
    std::uniform_int_distribution<int64_t> small_dist(1000000, 6000000);

    std::vector<whatif::Trace> traces;
    traces.reserve(trace_count);
    for (std::size_t i = 0; i < trace_count; ++i) {
        std::string tid = "bench-" + std::to_string(i);
        std::string cohort = (i % 5 == 0) ? "canary" : "baseline";
        int64_t auth = small_dist(rng);
        int64_t db_a = static_cast<int64_t>(std::clamp(db_dist(rng), 2e6, 5e8));
        int64_t db_b = static_cast<int64_t>(std::clamp(db_dist(rng) * 0.6, 1e6, 3e8));
        int64_t search = static_cast<int64_t>(std::clamp(search_dist(rng), 2e6, 4e8));
        int64_t cache = small_dist(rng);
        int64_t pricing = small_dist(rng) * 2;
        int64_t ser = small_dist(rng);

        int64_t t1 = 2000000 + auth;
        int64_t t_db_end = t1 + 1000000 + db_a;
        int64_t t_b_start = t1 + 3000000;
        int64_t t_b_end = t_b_start + db_b;
        int64_t t_s_end = t1 + 1000000 + search;
        int64_t t_p_start = t_b_end + 1000000;
        int64_t t_p_end = t_p_start + pricing;
        int64_t t_join = std::max({t_db_end, t_s_end, t_p_end});
        int64_t t_c_end = t_join + 1000000 + cache;
        int64_t t_end = t_c_end + ser + 1000000;

        auto mk = [&](const char* sid, const char* pid, const char* svc, const char* op,
                      int64_t s, int64_t e) {
            whatif::Span sp;
            sp.trace_id = tid;
            sp.span_id = sid;
            sp.parent_id = pid;
            sp.service = svc;
            sp.operation = op;
            sp.cohort = cohort;
            sp.start_ns = s;
            sp.end_ns = e;
            return sp;
        };

        whatif::Trace tr;
        tr.trace_id = tid;
        tr.cohort = cohort;
        tr.spans.reserve(kSpansPerTrace);
        tr.spans.push_back(mk("s0", "", "gateway", "request", 0, t_end));
        tr.spans.push_back(mk("s1", "s0", "auth", "verify", 2000000, t1));
        tr.spans.push_back(mk("s2", "s0", "fanout", "dispatch", t1 + 1000000, t_join));
        tr.spans.push_back(mk("s3", "s2", "db", "query", t1 + 1000000, t_db_end));
        tr.spans.push_back(mk("s4", "s2", "search", "find", t1 + 1000000, t_s_end));
        tr.spans.push_back(mk("s5", "s2", "db", "lookup", t_b_start, t_b_end));
        tr.spans.push_back(mk("s6", "s2", "pricing", "quote", t_p_start, t_p_end));
        tr.spans.push_back(mk("s7", "s0", "cache", "write", t_join + 1000000, t_c_end));
        tr.spans.push_back(mk("s8", "s0", "gateway", "serialize", t_c_end, t_c_end + ser));
        tr.spans.push_back(mk("s9", "s7", "redis", "set", t_join + 1500000, t_c_end - 200000));
        traces.push_back(std::move(tr));
    }
    return traces;
}

int run_benchmark(std::size_t target_spans, uint64_t seed, bool json_out) {
    auto traces = generate_bench_traces(target_spans, seed);
    std::size_t total_spans = 0;
    for (const auto& t : traces) {
        total_spans += t.spans.size();
    }
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    whatif::parse_whatif_rules("db:query*=0.5,search:find@cap=40ms", rules, err);

    whatif::WhatIfEngine engine;
    auto t0 = std::chrono::steady_clock::now();
    auto r1 = engine.evaluate(traces, rules, 1, 0);
    auto t1 = std::chrono::steady_clock::now();
    auto r4 = engine.evaluate(traces, rules, 4, 0);
    auto t2 = std::chrono::steady_clock::now();

    double ms1 = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double ms4 = std::chrono::duration<double, std::milli>(t2 - t1).count();
    double sps1 = ms1 > 0.0 ? (static_cast<double>(total_spans) / (ms1 / 1000.0)) : 0.0;
    double sps4 = ms4 > 0.0 ? (static_cast<double>(total_spans) / (ms4 / 1000.0)) : 0.0;
    double speedup = ms4 > 0.0 ? (ms1 / ms4) : 0.0;
    bool deterministic = (r1.before.p50_ns == r4.before.p50_ns &&
                          r1.before.p99_ns == r4.before.p99_ns &&
                          r1.after.p99_ns == r4.after.p99_ns);

    if (json_out) {
        std::cout << std::fixed << std::setprecision(2)
                  << "{\n"
                  << "  \"traces\": " << traces.size() << ",\n"
                  << "  \"spans\": " << total_spans << ",\n"
                  << "  \"t1_ms\": " << ms1 << ",\n"
                  << "  \"t4_ms\": " << ms4 << ",\n"
                  << "  \"t1_spans_per_sec\": " << sps1 << ",\n"
                  << "  \"t4_spans_per_sec\": " << sps4 << ",\n"
                  << "  \"speedup\": " << speedup << ",\n"
                  << "  \"deterministic\": " << (deterministic ? "true" : "false") << ",\n"
                  << "  \"before_p99_ms\": " << r1.before.p99_ns / 1e6 << ",\n"
                  << "  \"after_p99_ms\": " << r1.after.p99_ns / 1e6 << "\n"
                  << "}\n";
    } else {
        std::cout << "Benchmark: " << total_spans << " spans (" << traces.size() << " traces)\n";
        std::cout << std::fixed << std::setprecision(2)
                  << "  1 thread : " << ms1 << " ms (" << (sps1 / 1e3) << " k spans/s)\n"
                  << "  4 threads: " << ms4 << " ms (" << (sps4 / 1e3) << " k spans/s)\n"
                  << "  Speedup  : " << speedup << "x\n"
                  << "  p50/p99  : " << whatif::format_duration_ns(r1.before.p50_ns)
                  << " / " << whatif::format_duration_ns(r1.before.p99_ns)
                  << " -> " << whatif::format_duration_ns(r1.after.p50_ns)
                  << " / " << whatif::format_duration_ns(r1.after.p99_ns) << "\n"
                  << "  Deterministic (1 vs 4 threads): " << (deterministic ? "YES" : "NO") << "\n";
    }
    return deterministic ? 0 : 1;
}

const whatif::Trace* pick_trace(const std::vector<whatif::Trace>& traces,
                                const whatif::EngineReport& report,
                                const std::string& trace_id) {
    if (traces.empty()) {
        return nullptr;
    }
    if (!trace_id.empty()) {
        for (const auto& t : traces) {
            if (t.trace_id == trace_id) {
                return &t;
            }
        }
    }
    std::size_t best = 0;
    for (std::size_t i = 1; i < report.trace_results.size(); ++i) {
        if (report.trace_results[i].before_ns > report.trace_results[best].before_ns) {
            best = i;
        }
    }
    return &traces[best];
}

void print_summary_text(const whatif::EngineReport& report,
                        const whatif::Trace* selected,
                        whatif::DurationNs eps_ns,
                        const std::vector<whatif::AttributionEntry>& attribution,
                        bool show_attribution,
                        const std::vector<whatif::ContentionMetric>& contention,
                        bool show_contention) {
    auto row = [](const char* label, double b, double a) {
        double delta = a - b;
        double pct = b > 0.0 ? (delta / b) * 100.0 : 0.0;
        std::cout << "  " << std::left << std::setw(8) << label
                  << std::right << std::setw(12) << whatif::format_duration_ns(b)
                  << std::setw(12) << whatif::format_duration_ns(a)
                  << std::setw(11) << std::fixed << std::setprecision(1) << pct << "%\n";
    };

    std::cout << "Traces analyzed: " << report.trace_results.size()
              << " | Samples: " << report.before.count
              << " | MC runs: " << report.mc_runs
              << " | Threads: " << report.threads_used
              << " | Skew fixes: " << report.total_skew_corrections
              << " | Dropped cyclic links: " << report.total_dropped_links << "\n";
    std::cout << "\nLatency Distribution (Before vs After):\n";
    std::cout << "  " << std::left << std::setw(8) << "Metric"
              << std::right << std::setw(12) << "Before"
              << std::setw(12) << "After"
              << std::setw(12) << "Delta\n";
    row("mean", report.before.mean_ns, report.after.mean_ns);
    row("p50", report.before.p50_ns, report.after.p50_ns);
    row("p95", report.before.p95_ns, report.after.p95_ns);
    row("p99", report.before.p99_ns, report.after.p99_ns);
    row("p99.9", report.before.p999_ns, report.after.p999_ns);

    if (report.hedge.active) {
        std::cout << "\nHedged Requests Summary:\n"
                  << std::fixed << std::setprecision(2)
                  << "  QPS overhead: +" << report.hedge.qps_overhead_pct << "% ("
                  << report.hedge.extra_requests << " / " << report.hedge.eligible_requests << ")\n"
                  << "  p99 gain    : " << report.hedge.p99_gain_ms << " ms ("
                  << report.hedge.p99_gain_pct << "%)\n";
        for (const auto& rh : report.hedge.per_rule) {
            std::cout << "  - " << rh.rule_spec
                      << " thr=" << whatif::format_duration_ns(static_cast<double>(rh.threshold_ns))
                      << " overhead=+" << rh.qps_overhead_pct << "%\n";
        }
    }

    if (!report.service_deltas.empty()) {
        std::cout << "\nService Breakdown:\n";
        std::cout << "  " << std::left << std::setw(20) << "Service"
                  << std::right << std::setw(10) << "Spans"
                  << std::setw(12) << "Before(ms)"
                  << std::setw(12) << "After(ms)"
                  << std::setw(16) << "CritSaved(ms)\n";
        for (const auto& sd : report.service_deltas) {
            std::cout << "  " << std::left << std::setw(20) << sd.service
                      << std::right << std::setw(10) << sd.span_count
                      << std::setw(12) << std::fixed << std::setprecision(2) << sd.before_total_ms
                      << std::setw(12) << sd.after_total_ms
                      << std::setw(16) << sd.critical_saved_ms << "\n";
        }
    }

    if (report.cohort.available) {
        std::cout << "\nCohort Comparison (Baseline vs Canary):\n";
        std::cout << "  baseline p50=" << whatif::format_duration_ns(report.cohort.baseline_before.p50_ns)
                  << " p95=" << whatif::format_duration_ns(report.cohort.baseline_before.p95_ns)
                  << " p99=" << whatif::format_duration_ns(report.cohort.baseline_before.p99_ns) << "\n";
        std::cout << "  canary   p50=" << whatif::format_duration_ns(report.cohort.canary_before.p50_ns)
                  << " (" << std::showpos << std::fixed << std::setprecision(1) << report.cohort.delta_p50_pct << "%)"
                  << " p95=" << std::noshowpos << whatif::format_duration_ns(report.cohort.canary_before.p95_ns)
                  << " (" << std::showpos << report.cohort.delta_p95_pct << "%)"
                  << " p99=" << std::noshowpos << whatif::format_duration_ns(report.cohort.canary_before.p99_ns)
                  << " (" << std::showpos << report.cohort.delta_p99_pct << "%)\n" << std::noshowpos;
    }

    if (selected) {
        whatif::TraceDag dag = whatif::TraceDag::build(*selected, eps_ns);
        whatif::DagAnalysis da = dag.analyze(true);
        std::cout << "\nCritical Path & Shadow Ceilings (trace " << selected->trace_id
                  << ", total " << whatif::format_duration_ns(static_cast<double>(da.total_duration_ns)) << "):\n";
        for (int idx : da.critical_span_indices) {
            const auto& st = da.span_timings[idx];
            if (st.self_time_ns == 0) {
                continue;
            }
            const auto& sp = dag.spans()[idx];
            std::cout << "  * " << sp.key()
                      << (st.is_leaf ? " [leaf]" : " [self]")
                      << " self=" << whatif::format_duration_ns(static_cast<double>(st.self_time_ns))
                      << " max_saving=" << whatif::format_duration_ns(static_cast<double>(st.max_saving_ns));
            if (st.shadow_limiter_span >= 0) {
                std::cout << " (capped by " << dag.spans()[st.shadow_limiter_span].key() << ")";
            }
            std::cout << "\n";
        }
    }

    if (show_attribution) {
        std::cout << "\nMarginal p99 Attribution (Shadow-Adjusted):\n";
        if (attribution.empty()) {
            std::cout << "  (no operations)\n";
        } else {
            std::cout << "  " << std::left << std::setw(26) << "Operation"
                      << std::right << std::setw(7) << "Spans"
                      << std::setw(13) << "Zero p99(ms)"
                      << std::setw(12) << "-10% p99(ms)"
                      << std::setw(10) << "Unshadow\n";
            for (const auto& a : attribution) {
                std::cout << "  " << std::left << std::setw(26) << a.key
                          << std::right << std::setw(7) << a.span_count
                          << std::setw(13) << std::fixed << std::setprecision(2) << a.marginal_p99_zero_ms
                          << std::setw(12) << a.marginal_p99_10pct_ms
                          << std::setw(9) << std::setprecision(1) << (a.shadow_ceiling_ratio * 100.0) << "%\n";
            }
        }
    }

    if (show_contention) {
        std::cout << "\nCausal Arrival-Concurrency Contention Analysis:\n";
        if (contention.empty()) {
            std::cout << "  (no operation met minimum sample count)\n";
        } else {
            std::cout << "  " << std::left << std::setw(24) << "Operation"
                      << std::right << std::setw(6) << "Count"
                      << std::setw(8) << "MeanC"
                      << std::setw(9) << "RhoArr"
                      << std::setw(10) << "p-val"
                      << std::setw(10) << "Slope"
                      << std::setw(9) << "KneeC*"
                      << std::setw(7) << "Flag\n";
            for (const auto& cm : contention) {
                std::cout << "  " << std::left << std::setw(24) << cm.key
                          << std::right << std::setw(6) << cm.span_count
                          << std::setw(8) << std::fixed << std::setprecision(2) << cm.mean_concurrency
                          << std::setw(9) << std::setprecision(3) << cm.spearman_rho
                          << std::setw(10) << std::setprecision(4) << cm.spearman_p_value
                          << std::setw(10) << std::setprecision(2) << cm.ols_slope_ms_per_conc
                          << std::setw(9);
                if (cm.knee_detected) {
                    std::cout << std::setprecision(1) << cm.saturation_knee_c;
                } else {
                    std::cout << "-";
                }
                std::cout << std::setw(7) << (cm.suspected_contention ? "HOT" : "ok") << "\n";
            }
        }
    }
}

void print_summary_json(const whatif::EngineReport& report,
                        const std::vector<whatif::AttributionEntry>& attribution,
                        const std::vector<whatif::ContentionMetric>& contention) {
    std::cout << std::fixed << std::setprecision(4);
    std::cout << "{\n"
              << "  \"traces\": " << report.trace_results.size() << ",\n"
              << "  \"samples\": " << report.before.count << ",\n"
              << "  \"mc_runs\": " << report.mc_runs << ",\n"
              << "  \"seed\": " << report.seed << ",\n"
              << "  \"threads\": " << report.threads_used << ",\n"
              << "  \"skew_corrections\": " << report.total_skew_corrections << ",\n"
              << "  \"before\": {\"mean_ms\": " << report.before.mean_ns / 1e6
              << ", \"p50_ms\": " << report.before.p50_ns / 1e6
              << ", \"p95_ms\": " << report.before.p95_ns / 1e6
              << ", \"p99_ms\": " << report.before.p99_ns / 1e6
              << ", \"p999_ms\": " << report.before.p999_ns / 1e6 << "},\n"
              << "  \"after\": {\"mean_ms\": " << report.after.mean_ns / 1e6
              << ", \"p50_ms\": " << report.after.p50_ns / 1e6
              << ", \"p95_ms\": " << report.after.p95_ns / 1e6
              << ", \"p99_ms\": " << report.after.p99_ns / 1e6
              << ", \"p999_ms\": " << report.after.p999_ns / 1e6 << "},\n"
              << "  \"hedge\": {\"active\": " << (report.hedge.active ? "true" : "false")
              << ", \"qps_overhead_pct\": " << report.hedge.qps_overhead_pct
              << ", \"p99_gain_ms\": " << report.hedge.p99_gain_ms
              << ", \"p99_gain_pct\": " << report.hedge.p99_gain_pct << "},\n"
              << "  \"services\": [";
    for (std::size_t i = 0; i < report.service_deltas.size(); ++i) {
        const auto& sd = report.service_deltas[i];
        if (i > 0) std::cout << ", ";
        std::cout << "{\"service\": \"" << whatif::json_escape(sd.service)
                  << "\", \"critical_saved_ms\": " << sd.critical_saved_ms
                  << ", \"saved_total_ms\": " << sd.saved_total_ms << "}";
    }
    std::cout << "],\n  \"attribution\": [";
    for (std::size_t i = 0; i < attribution.size(); ++i) {
        const auto& a = attribution[i];
        if (i > 0) std::cout << ", ";
        std::cout << "{\"key\": \"" << whatif::json_escape(a.key)
                  << "\", \"marginal_p99_zero_ms\": " << a.marginal_p99_zero_ms
                  << ", \"marginal_p99_10pct_ms\": " << a.marginal_p99_10pct_ms
                  << ", \"shadow_ceiling_ratio\": " << a.shadow_ceiling_ratio << "}";
    }
    std::cout << "],\n  \"contention\": [";
    for (std::size_t i = 0; i < contention.size(); ++i) {
        const auto& cm = contention[i];
        if (i > 0) std::cout << ", ";
        std::cout << "{\"key\": \"" << whatif::json_escape(cm.key)
                  << "\", \"spearman_rho\": " << cm.spearman_rho
                  << ", \"spearman_rho_avg\": " << cm.spearman_rho_avg
                  << ", \"t_stat\": " << cm.spearman_t_stat
                  << ", \"p_value\": " << cm.spearman_p_value
                  << ", \"slope_ms_per_conc\": " << cm.ols_slope_ms_per_conc
                  << ", \"knee_detected\": " << (cm.knee_detected ? "true" : "false")
                  << ", \"knee_c\": " << cm.saturation_knee_c
                  << ", \"suspected\": " << (cm.suspected_contention ? "true" : "false") << "}";
    }
    std::cout << "]\n}\n";
}

}

int main(int argc, char** argv) {
    std::string input_path;
    std::string baseline_path;
    std::string canary_path;
    std::string rules_spec;
    std::string svg_path;
    std::string trace_id;
    std::string eps_spec = "0";
    std::size_t threads = 0;
    std::size_t mc_runs = 1;
    uint64_t seed = 42;
    std::size_t bench_spans = 0;
    bool run_contention = false;
    bool run_attribution = false;
    bool json_out = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_val = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--input" || arg == "-i") {
            input_path = need_val("--input");
        } else if (arg == "--baseline") {
            baseline_path = need_val("--baseline");
        } else if (arg == "--canary") {
            canary_path = need_val("--canary");
        } else if (arg == "--what-if") {
            rules_spec = need_val("--what-if");
        } else if (arg == "--mc-runs") {
            mc_runs = static_cast<std::size_t>(std::stoul(need_val("--mc-runs")));
        } else if (arg == "--seed") {
            seed = static_cast<uint64_t>(std::stoull(need_val("--seed")));
        } else if (arg == "--threads") {
            threads = static_cast<std::size_t>(std::stoul(need_val("--threads")));
        } else if (arg == "--eps") {
            eps_spec = need_val("--eps");
        } else if (arg == "--bench") {
            bench_spans = static_cast<std::size_t>(std::stoul(need_val("--bench")));
        } else if (arg == "--svg") {
            svg_path = need_val("--svg");
        } else if (arg == "--trace-id") {
            trace_id = need_val("--trace-id");
        } else if (arg == "--attribution") {
            run_attribution = true;
        } else if (arg == "--contention") {
            run_contention = true;
        } else if (arg == "--json") {
            json_out = true;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (bench_spans > 0) {
        return run_benchmark(bench_spans, seed, json_out);
    }

    whatif::DurationNs eps_ns = 0;
    if (!whatif::parse_duration_ns(eps_spec, eps_ns) || eps_ns < 0) {
        std::cerr << "Invalid --eps duration: " << eps_spec << "\n";
        return 2;
    }

    std::vector<whatif::WhatIfRule> rules;
    std::string error;
    if (!whatif::parse_whatif_rules(rules_spec, rules, error)) {
        std::cerr << "Error parsing rules: " << error << "\n";
        return 2;
    }

    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> all_traces;
    std::vector<whatif::Trace> baseline_traces;
    std::vector<whatif::Trace> canary_traces;

    if (!baseline_path.empty() && !canary_path.empty()) {
        if (!parser.parse_file(baseline_path, baseline_traces, error)) {
            std::cerr << error << "\n";
            return 1;
        }
        if (!parser.parse_file(canary_path, canary_traces, error)) {
            std::cerr << error << "\n";
            return 1;
        }
        for (auto t : baseline_traces) {
            t.cohort = "baseline";
            all_traces.push_back(std::move(t));
        }
        for (auto t : canary_traces) {
            t.cohort = "canary";
            all_traces.push_back(std::move(t));
        }
    } else if (!input_path.empty()) {
        if (!parser.parse_file(input_path, all_traces, error)) {
            std::cerr << error << "\n";
            return 1;
        }
    } else {
        print_usage(argv[0]);
        return 2;
    }

    if (all_traces.empty()) {
        std::cerr << "No valid traces found in input.\n";
        return 1;
    }

    whatif::EngineOptions opts;
    opts.num_threads = threads;
    opts.overlap_eps_ns = eps_ns;
    opts.mc_runs = std::max<std::size_t>(1, mc_runs);
    opts.seed = seed;

    whatif::WhatIfEngine engine;
    whatif::EngineReport report = engine.evaluate(all_traces, rules, opts);

    std::vector<whatif::AttributionEntry> attribution;
    if (run_attribution) {
        attribution = engine.compute_attribution(all_traces, threads, eps_ns);
    }

    std::vector<whatif::ContentionMetric> contention;
    if (run_contention) {
        whatif::ContentionDetector detector;
        contention = detector.analyze(all_traces, 4, 0.5, 0.05);
    }

    const whatif::Trace* selected = pick_trace(all_traces, report, trace_id);
    if (!svg_path.empty() && selected) {
        whatif::SvgExportOptions svg_opts;
        svg_opts.overlap_eps_ns = eps_ns;
        if (!whatif::SvgExporter::write_trace(svg_path, *selected, rules, svg_opts, &error)) {
            std::cerr << error << "\n";
            return 1;
        }
    }

    if (json_out) {
        print_summary_json(report, attribution, contention);
    } else {
        print_summary_text(report, selected, eps_ns, attribution, run_attribution,
                           contention, run_contention);
    }
    return 0;
}
