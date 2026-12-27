#include "whatif/contention.hpp"
#include "whatif/dag.hpp"
#include "whatif/engine.hpp"
#include "whatif/json_stream.hpp"
#include "whatif/svg_export.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --input <file>       NDJSON or OTLP JSON trace file\n"
              << "  --baseline <file>    Baseline cohort trace file\n"
              << "  --canary <file>      Canary cohort trace file\n"
              << "  --what-if <rules>    Rules, e.g. \"db:query*=0.5,auth:verify-=20ms,cache:miss=0\"\n"
              << "  --threads <N>        Worker thread count (0 = auto)\n"
              << "  --eps <dur>          Overlap tolerance for sequential sibling edge (default 0)\n"
              << "  --contention         Run inter-trace sweep-line contention analysis\n"
              << "  --svg <out.svg>      Export Flame-Critical-Path SVG\n"
              << "  --trace-id <id>      Select specific trace ID for SVG / shadow report\n"
              << "  --json               Emit JSON summary report\n"
              << "  --help               Show this help\n";
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else out.push_back(c);
    }
    return out;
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
                        const std::vector<whatif::WhatIfRule>& rules,
                        const whatif::Trace* selected,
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

    std::cout << "Traces analyzed: " << report.before.count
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
        whatif::TraceDag dag = whatif::TraceDag::build(*selected);
        whatif::DagAnalysis da = dag.analyze(true);
        std::cout << "\nCritical Path & Shadow Ceilings (trace " << selected->trace_id
                  << ", total " << whatif::format_duration_ns(static_cast<double>(da.total_duration_ns)) << "):\n";
        for (int idx : da.critical_span_indices) {
            const auto& st = da.span_timings[idx];
            if (!st.is_leaf) {
                continue;
            }
            const auto& sp = dag.spans()[idx];
            double dur = static_cast<double>(st.effective_end_ns - st.effective_start_ns);
            std::cout << "  * " << sp.key()
                      << " dur=" << whatif::format_duration_ns(dur)
                      << " max_saving=" << whatif::format_duration_ns(static_cast<double>(st.max_saving_ns));
            if (st.shadow_limiter_span >= 0) {
                std::cout << " (capped by " << dag.spans()[st.shadow_limiter_span].key() << ")";
            }
            std::cout << "\n";
        }
    }

    if (show_contention) {
        std::cout << "\nInter-Trace Contention Analysis:\n";
        if (contention.empty()) {
            std::cout << "  (no operation met minimum sample count)\n";
        } else {
            std::cout << "  " << std::left << std::setw(26) << "Operation"
                      << std::right << std::setw(7) << "Count"
                      << std::setw(9) << "MeanC"
                      << std::setw(10) << "Spearman"
                      << std::setw(12) << "Slope(ms/C)"
                      << std::setw(8) << "Flag\n";
            for (const auto& cm : contention) {
                std::cout << "  " << std::left << std::setw(26) << cm.key
                          << std::right << std::setw(7) << cm.span_count
                          << std::setw(9) << std::fixed << std::setprecision(2) << cm.mean_concurrency
                          << std::setw(10) << std::setprecision(3) << cm.spearman_rho
                          << std::setw(12) << std::setprecision(2) << cm.ols_slope_ms_per_conc
                          << std::setw(8) << (cm.suspected_contention ? "HOT" : "ok") << "\n";
            }
        }
    }
    (void)rules;
}

void print_summary_json(const whatif::EngineReport& report,
                        const std::vector<whatif::ContentionMetric>& contention) {
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "{\n"
              << "  \"traces\": " << report.before.count << ",\n"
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
              << "  \"services\": [";
    for (std::size_t i = 0; i < report.service_deltas.size(); ++i) {
        const auto& sd = report.service_deltas[i];
        if (i > 0) std::cout << ", ";
        std::cout << "{\"service\": \"" << json_escape(sd.service)
                  << "\", \"critical_saved_ms\": " << sd.critical_saved_ms
                  << ", \"saved_total_ms\": " << sd.saved_total_ms << "}";
    }
    std::cout << "],\n  \"contention\": [";
    for (std::size_t i = 0; i < contention.size(); ++i) {
        const auto& cm = contention[i];
        if (i > 0) std::cout << ", ";
        std::cout << "{\"key\": \"" << json_escape(cm.key)
                  << "\", \"spearman_rho\": " << cm.spearman_rho
                  << ", \"slope_ms_per_conc\": " << cm.ols_slope_ms_per_conc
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
    bool run_contention = false;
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
        } else if (arg == "--threads") {
            threads = static_cast<std::size_t>(std::stoul(need_val("--threads")));
        } else if (arg == "--eps") {
            eps_spec = need_val("--eps");
        } else if (arg == "--svg") {
            svg_path = need_val("--svg");
        } else if (arg == "--trace-id") {
            trace_id = need_val("--trace-id");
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

    whatif::WhatIfEngine engine;
    whatif::EngineReport report = engine.evaluate(all_traces, rules, threads, eps_ns);

    std::vector<whatif::ContentionMetric> contention;
    if (run_contention) {
        whatif::ContentionDetector detector;
        contention = detector.analyze(all_traces, 4, 0.5);
    }

    const whatif::Trace* selected = pick_trace(all_traces, report, trace_id);
    if (!svg_path.empty() && selected) {
        if (!whatif::SvgExporter::write_trace(svg_path, *selected, rules, {}, &error)) {
            std::cerr << error << "\n";
            return 1;
        }
    }

    if (json_out) {
        print_summary_json(report, contention);
    } else {
        print_summary_text(report, rules, selected, contention, run_contention);
    }
    return 0;
}
