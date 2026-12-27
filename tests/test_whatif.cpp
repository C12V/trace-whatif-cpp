#include "whatif/contention.hpp"
#include "whatif/dag.hpp"
#include "whatif/ddsketch.hpp"
#include "whatif/engine.hpp"
#include "whatif/json_stream.hpp"
#include "whatif/svg_export.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "  FAIL: " << msg << "\n";
        throw std::runtime_error(msg);
    }
}

void run_test(const std::string& name, const std::function<void()>& fn) {
    try {
        fn();
        ++g_passed;
        std::cout << "[PASS] " << name << "\n";
    } catch (const std::exception&) {
        ++g_failed;
        std::cout << "[FAIL] " << name << "\n";
    }
}

constexpr whatif::DurationNs ms(double v) {
    return static_cast<whatif::DurationNs>(std::llround(v * 1e6));
}

whatif::Span make_span(const std::string& tid,
                       const std::string& sid,
                       const std::string& pid,
                       const std::string& svc,
                       const std::string& op,
                       whatif::TimestampNs start,
                       whatif::TimestampNs end,
                       const std::string& cohort = "") {
    whatif::Span s;
    s.trace_id = tid;
    s.span_id = sid;
    s.parent_id = pid;
    s.service = svc;
    s.operation = op;
    s.cohort = cohort;
    s.start_ns = start;
    s.end_ns = end;
    return s;
}

void test_parse_ndjson_basic() {
    std::string ndjson =
        R"({"trace_id":"t1","span_id":"a","parent_id":"","service":"api","operation":"get","start_ns":0,"end_ns":100000000})" "\n"
        R"({"trace_id":"t1","span_id":"b","parent_id":"a","service":"db","operation":"query","start_ns":10000000,"end_ns":80000000,"links":[{"trace_id":"t1","span_id":"a","kind":"follows_from"}]})" "\n";
    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> traces;
    std::string err;
    whatif::ParseStats stats;
    check(parser.parse_string(ndjson, traces, err, &stats), err);
    check(traces.size() == 1, "expected 1 trace");
    check(stats.spans_parsed == 2, "expected 2 spans");
    check(!stats.detected_otlp, "should not flag OTLP");
    check(traces[0].spans[1].links.size() == 1, "expected 1 link");
}

void test_parse_otlp_json() {
    std::string otlp = R"({
      "resourceSpans": [{
        "resource": {"attributes": [
          {"key": "service.name", "value": {"stringValue": "billing"}},
          {"key": "deployment.cohort", "value": {"stringValue": "canary"}}
        ]},
        "scopeSpans": [{
          "spans": [
            {"traceId":"ot1","spanId":"p1","parentSpanId":"","name":"charge","startTimeUnixNano":"1000000","endTimeUnixNano":"51000000"},
            {"traceId":"ot1","spanId":"p2","parentSpanId":"p1","name":"ledger","startTimeUnixNano":"11000000","endTimeUnixNano":"41000000","links":[{"traceId":"ot1","spanId":"p1"}]}
          ]
        }]
      }]
    })";
    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> traces;
    std::string err;
    whatif::ParseStats stats;
    check(parser.parse_string(otlp, traces, err, &stats), err);
    check(stats.detected_otlp, "expected OTLP flag");
    check(traces.size() == 1 && traces[0].spans.size() == 2, "expected 1 trace with 2 spans");
    check(traces[0].spans[0].service == "billing", "service.name extraction failed");
    check(traces[0].cohort == "canary", "cohort extraction failed");
    check(traces[0].spans[1].links.size() == 1, "OTLP link missing");
}

void test_parse_malformed_json_fails() {
    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> traces;
    std::string err;
    check(!parser.parse_string("{bad json", traces, err), "expected parse failure");
    check(!err.empty(), "expected error message");
}

void test_parse_duration_and_wildcard() {
    whatif::DurationNs d = 0;
    check(whatif::parse_duration_ns("20ms", d) && d == ms(20), "20ms parse");
    check(whatif::parse_duration_ns("1.5s", d) && d == ms(1500), "1.5s parse");
    check(whatif::parse_duration_ns("250us", d) && d == 250000, "250us parse");
    check(whatif::parse_duration_ns("0", d) && d == 0, "0 parse");
    check(whatif::wildcard_match("query*", "query_cart"), "wildcard prefix");
    check(!whatif::wildcard_match("query*", "insert_row"), "wildcard mismatch");
}

void test_dag_sequential_preserves_self_gap() {
    whatif::Trace t{"seq", "", {
        make_span("seq", "r", "", "api", "root", ms(0), ms(100)),
        make_span("seq", "c1", "r", "auth", "a", ms(10), ms(30)),
        make_span("seq", "c2", "r", "db", "b", ms(50), ms(80))
    }};
    auto dag = whatif::TraceDag::build(t);
    auto da = dag.analyze(true);
    check(dag.is_acyclic(), "DAG must be acyclic");
    check(da.total_duration_ns == ms(100), "expected total 100ms");
    check(da.span_timings[1].is_critical && da.span_timings[2].is_critical,
          "sequential spans must both be critical");
    check(da.span_timings[1].max_saving_ns == ms(20), "c1 full saving should be 20ms");
}

void test_dag_parallel_sync_join() {
    whatif::Trace t{"par", "", {
        make_span("par", "r", "", "api", "root", ms(0), ms(120)),
        make_span("par", "a", "r", "db", "branch_a", ms(0), ms(100)),
        make_span("par", "b", "r", "svc", "branch_b", ms(0), ms(80)),
        make_span("par", "c", "r", "cache", "tail", ms(100), ms(120))
    }};
    auto dag = whatif::TraceDag::build(t);
    auto da = dag.analyze(true);
    check(da.total_duration_ns == ms(120), "expected 120ms");
    check(da.span_timings[1].is_critical, "branch_a must be critical");
    check(!da.span_timings[2].is_critical, "branch_b must not be critical");
    check(da.span_timings[2].slack_ns == ms(20), "branch_b slack must be 20ms");
    check(da.span_timings[3].effective_start_ns == ms(100), "tail must start after sync join");
}

void test_dag_shadow_effect_ceiling() {
    whatif::Trace t{"sh", "", {
        make_span("sh", "r", "", "api", "root", ms(0), ms(120)),
        make_span("sh", "a", "r", "db", "branch_a", ms(0), ms(100)),
        make_span("sh", "b", "r", "search", "branch_b", ms(0), ms(80)),
        make_span("sh", "tail", "r", "api", "serialize", ms(100), ms(120))
    }};
    auto dag = whatif::TraceDag::build(t);
    auto da = dag.analyze(true);
    check(da.span_timings[1].max_saving_ns == ms(20),
          "shadow ceiling on branch_a must stop at 20ms when branch_b takes over");
    check(da.span_timings[1].shadow_limiter_span == 2,
          "shadow limiter must point to branch_b");
    check(da.span_timings[3].max_saving_ns == ms(20),
          "serial tail span has no shadow ceiling");
}

void test_dag_overlap_epsilon_forces_sequential() {
    whatif::Trace t{"eps", "", {
        make_span("eps", "r", "", "api", "root", ms(0), ms(50)),
        make_span("eps", "c1", "r", "s", "one", ms(0), ms(25)),
        make_span("eps", "c2", "r", "s", "two", ms(24), ms(50))
    }};
    auto dag_par = whatif::TraceDag::build(t, 0);
    auto da_par = dag_par.analyze(false);
    auto dag_seq = whatif::TraceDag::build(t, ms(2));
    auto da_seq = dag_seq.analyze(false);
    check(da_par.total_duration_ns == ms(50), "parallel baseline 50ms");
    check(da_seq.span_timings[2].effective_start_ns == ms(25), "eps barrier should serialize c2");
    check(da_seq.total_duration_ns == ms(51), "serialized duration becomes 51ms");
}

void test_dag_clock_skew_sanitization() {
    whatif::Trace t{"skew", "", {
        make_span("skew", "r", "", "api", "root", ms(100), ms(200)),
        make_span("skew", "c", "r", "db", "child", ms(80), ms(130)),
        make_span("skew", "g", "c", "io", "grandchild", ms(70), ms(95))
    }};
    auto dag = whatif::TraceDag::build(t);
    check(dag.is_acyclic(), "skewed trace must produce acyclic DAG");
    check(dag.skew_corrections() >= 2, "expected skew corrections for child and grandchild");
    auto da = dag.analyze(false);
    check(da.span_timings[1].sanitized_start_ns >= da.span_timings[0].sanitized_start_ns,
          "child start must be >= parent start after sanitization");
    check(da.span_timings[2].sanitized_start_ns >= da.span_timings[1].sanitized_start_ns,
          "grandchild start must be >= child start after sanitization");
}

void test_dag_negative_duration_clamp() {
    whatif::Trace t{"neg", "", {
        make_span("neg", "r", "", "api", "root", ms(50), ms(10))
    }};
    auto dag = whatif::TraceDag::build(t);
    check(dag.negative_duration_clamps() == 1, "expected 1 negative duration clamp");
    check(dag.analyze(false).total_duration_ns == 0, "clamped duration must be 0");
}

void test_dag_follows_from_link_and_cycle_drop() {
    whatif::Trace t{"lnk", "", {
        make_span("lnk", "r", "", "api", "root", ms(0), ms(100)),
        make_span("lnk", "a", "r", "pub", "send", ms(0), ms(30)),
        make_span("lnk", "b", "r", "sub", "recv", ms(40), ms(90))
    }};
    t.spans[2].links.push_back({"lnk", "a", "follows_from"});
    t.spans[1].links.push_back({"lnk", "b", "follows_from"});
    auto dag = whatif::TraceDag::build(t);
    check(dag.is_acyclic(), "DAG must remain acyclic");
    check(dag.dropped_cyclic_links() == 1, "cyclic reverse link must be dropped");
    auto da = dag.analyze(false);
    check(da.span_timings[2].effective_start_ns >= da.span_timings[1].effective_end_ns,
          "follows_from link must enforce ordering");
}

void test_dag_parent_cycle_broken() {
    whatif::Trace t{"pcyc", "", {
        make_span("pcyc", "a", "b", "s", "op1", ms(0), ms(20)),
        make_span("pcyc", "b", "a", "s", "op2", ms(10), ms(30))
    }};
    auto dag = whatif::TraceDag::build(t);
    check(dag.is_acyclic(), "parent cycle must be broken safely");
    check(dag.analyze(false).total_duration_ns > 0, "duration must be positive");
}

void test_ddsketch_accuracy_under_1pct() {
    whatif::DDSketch sketch(0.01, 2048);
    std::vector<double> exact;
    exact.reserve(10000);
    std::mt19937_64 rng(42);
    std::lognormal_distribution<double> dist(14.0, 2.2);
    for (int i = 0; i < 10000; ++i) {
        double v = std::clamp(dist(rng), 1.0, 1e16);
        exact.push_back(v);
        sketch.add(v);
    }
    std::sort(exact.begin(), exact.end());
    for (double q : {0.50, 0.90, 0.95, 0.99, 0.999}) {
        double idx = q * static_cast<double>(exact.size() - 1);
        double truth = exact[static_cast<std::size_t>(std::floor(idx))];
        double est = sketch.quantile(q);
        double rel_err = std::fabs(est - truth) / truth;
        check(rel_err <= 0.015, "DDSketch relative error exceeded bound");
    }
}

void test_ddsketch_zero_and_negative_clamp() {
    whatif::DDSketch sketch;
    sketch.add(-50.0);
    sketch.add(-1.0);
    sketch.add(0.0);
    sketch.add(1e9);
    sketch.add(1e16);
    check(sketch.negative_clamped_count() == 2, "expected 2 negative clamps");
    check(sketch.zero_count() == 3, "expected 3 zero-bucket entries");
    check(sketch.quantile(0.50) == 0.0, "median should be 0");
    double hi = sketch.quantile(1.0);
    check(std::fabs(hi - 1e16) / 1e16 < 0.01, "max should reach 1e16");
}

void test_ddsketch_merge_exact_associativity() {
    whatif::DDSketch single;
    whatif::DDSketch a;
    whatif::DDSketch b;
    for (int i = 1; i <= 500; ++i) {
        double v = static_cast<double>(i) * 100000.0;
        single.add(v);
        if (i % 2 == 0) a.add(v);
        else b.add(v);
    }
    a.merge(b);
    check(a.count() == single.count(), "merged count mismatch");
    for (double q : {0.5, 0.95, 0.99}) {
        check(std::fabs(a.quantile(q) - single.quantile(q)) < 1e-6,
              "merged quantile must match single sketch");
    }
}

void test_whatif_rules_scale_sub_set_clamp() {
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("db:query**=0.5,auth:verify-=20ms,cache:miss=0", rules, err), err);
    check(rules.size() == 3, "expected 3 rules");

    whatif::Trace t{"wi", "", {
        make_span("wi", "r", "", "api", "req", ms(0), ms(140)),
        make_span("wi", "a", "r", "db", "query_users", ms(0), ms(80)),
        make_span("wi", "b", "r", "auth", "verify", ms(80), ms(90)),
        make_span("wi", "c", "r", "cache", "miss", ms(90), ms(140))
    }};
    whatif::WhatIfEngine engine;
    auto rep = engine.evaluate({t}, rules, 1);
    check(rep.trace_results[0].before_ns == ms(140), "before should be 140ms");
    // db: 80->40, auth: max(0,10-20)=0, cache: 50->0
    check(rep.trace_results[0].after_ns == ms(40), "after should be 40ms");

    std::vector<whatif::WhatIfRule> exact_rules;
    check(whatif::parse_whatif_rules("db:query*=0.5", exact_rules, err), err);
    whatif::Trace t2{"wi2", "", {
        make_span("wi2", "r", "", "api", "req", ms(0), ms(80)),
        make_span("wi2", "a", "r", "db", "query", ms(0), ms(80))
    }};
    auto rep2 = engine.evaluate({t2}, exact_rules, 1);
    check(rep2.trace_results[0].after_ns == ms(40), "exact db:query*=0.5 should halve 80ms to 40ms");
}

void test_engine_parallel_1_vs_4_threads_identical() {
    std::vector<whatif::Trace> traces;
    for (int i = 0; i < 400; ++i) {
        whatif::DurationNs db_dur = ms(20 + (i % 80));
        whatif::DurationNs s_dur = ms(30 + (i % 40));
        whatif::DurationNs tail = ms(10);
        whatif::DurationNs end = std::max(db_dur, s_dur) + tail;
        traces.push_back(whatif::Trace{"t" + std::to_string(i), i % 2 == 0 ? "baseline" : "canary", {
            make_span("t" + std::to_string(i), "r", "", "api", "root", 0, end),
            make_span("t" + std::to_string(i), "db", "r", "db", "query", 0, db_dur),
            make_span("t" + std::to_string(i), "sv", "r", "search", "find", 0, s_dur),
            make_span("t" + std::to_string(i), "tl", "r", "api", "end", std::max(db_dur, s_dur), end)
        }});
    }
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("db:query*=0.5", rules, err), err);

    whatif::WhatIfEngine engine;
    auto r1 = engine.evaluate(traces, rules, 1);
    auto r4 = engine.evaluate(traces, rules, 4);
    check(r4.threads_used == 4, "expected 4 threads used");
    check(r1.before.p50_ns == r4.before.p50_ns, "p50 before mismatch 1 vs 4 threads");
    check(r1.before.p99_ns == r4.before.p99_ns, "p99 before mismatch 1 vs 4 threads");
    check(r1.after.p95_ns == r4.after.p95_ns, "p95 after mismatch 1 vs 4 threads");
    check(r1.after.p999_ns == r4.after.p999_ns, "p999 after mismatch 1 vs 4 threads");
}

void test_baseline_vs_canary_comparison() {
    std::vector<whatif::Trace> base;
    std::vector<whatif::Trace> canary;
    for (int i = 0; i < 100; ++i) {
        base.push_back({"b" + std::to_string(i), "baseline", {
            make_span("b" + std::to_string(i), "r", "", "api", "op", 0, ms(50))
        }});
        canary.push_back({"c" + std::to_string(i), "canary", {
            make_span("c" + std::to_string(i), "r", "", "api", "op", 0, ms(100))
        }});
    }
    whatif::WhatIfEngine engine;
    auto cmp = engine.compare_cohorts(base, canary, {}, 2);
    check(cmp.available, "cohort comparison should be available");
    check(cmp.delta_p50_pct > 95.0 && cmp.delta_p50_pct < 105.0,
          "canary p50 should be ~+100% slower than baseline");
}

void test_sweep_line_tiebreak_back_to_back() {
    whatif::Span a = make_span("1", "a", "", "db", "q", ms(0), ms(10));
    whatif::Span b = make_span("2", "b", "", "db", "q", ms(10), ms(20));
    auto samples = whatif::ContentionDetector::compute_concurrency_samples({&a, &b});
    check(samples[0].avg_concurrency == 0.0, "back-to-back span A must have concurrency 0");
    check(samples[1].avg_concurrency == 0.0, "back-to-back span B must have concurrency 0");
}

void test_spearman_mid_ranks_ties() {
    auto ranks = whatif::ContentionDetector::compute_mid_ranks({10.0, 20.0, 20.0, 40.0});
    check(std::fabs(ranks[0] - 1.0) < 1e-9, "rank 0");
    check(std::fabs(ranks[1] - 2.5) < 1e-9, "rank 1 tie");
    check(std::fabs(ranks[2] - 2.5) < 1e-9, "rank 2 tie");
    check(std::fabs(ranks[3] - 4.0) < 1e-9, "rank 3");
}

void test_contention_mm1_vs_independent_noise() {
    std::vector<whatif::Trace> traces;
    std::mt19937_64 rng(7);
    std::uniform_real_distribution<double> noise(0.0, 4.0);

    // Queueing burst: higher overlap directly drives higher latency.
    whatif::TimestampNs cursor = 0;
    for (int level = 1; level <= 8; ++level) {
        for (int b = 0; b < 3; ++b) {
            whatif::DurationNs dur = ms(10.0 + 12.0 * level);
            for (int k = 0; k < level; ++k) {
                std::string tid = "q-" + std::to_string(level) + "-" + std::to_string(b) + "-" + std::to_string(k);
                traces.push_back({tid, "", {
                    make_span(tid, "s", "", "db", "hot_query", cursor, cursor + dur)
                }});
            }
            cursor += dur + ms(5);
        }
    }

    // Independent operation: latency unrelated to concurrency.
    cursor = ms(10000);
    for (int level = 1; level <= 8; ++level) {
        for (int b = 0; b < 3; ++b) {
            whatif::DurationNs base_dur = ms(20.0 + noise(rng));
            for (int k = 0; k < level; ++k) {
                std::string tid = "i-" + std::to_string(level) + "-" + std::to_string(b) + "-" + std::to_string(k);
                traces.push_back({tid, "", {
                    make_span(tid, "s", "", "stateless", "hash", cursor, cursor + base_dur + ms(noise(rng)))
                }});
            }
            cursor += ms(60);
        }
    }

    whatif::ContentionDetector detector;
    auto metrics = detector.analyze(traces, 5, 0.7);
    check(metrics.size() == 2, "expected 2 grouped operations");
    const whatif::ContentionMetric* hot = nullptr;
    const whatif::ContentionMetric* indep = nullptr;
    for (const auto& m : metrics) {
        if (m.key == "db:hot_query") hot = &m;
        if (m.key == "stateless:hash") indep = &m;
    }
    check(hot && indep, "missing expected operations");
    check(hot->spearman_rho > 0.7, "contended op Spearman rho must exceed 0.7");
    check(hot->ols_slope_ms_per_conc > 5.0, "contended op OLS slope must be strongly positive");
    check(hot->suspected_contention, "contended op must be flagged");
    check(indep->spearman_rho < 0.4, "independent op must not show strong contention");
    check(!indep->suspected_contention, "independent op must not be flagged");
}

void test_svg_export_valid_xml() {
    whatif::Trace t{"svg-1", "", {
        make_span("svg-1", "r", "", "api", "get&post", ms(0), ms(120)),
        make_span("svg-1", "a", "r", "db", "select<1>", ms(0), ms(100)),
        make_span("svg-1", "b", "r", "cache", "warm", ms(0), ms(80)),
        make_span("svg-1", "c", "r", "api", "encode", ms(100), ms(120))
    }};
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("db:select<1>*=0.5", rules, err), err);
    std::string svg = whatif::SvgExporter::render_trace(t, rules);
    check(svg.find("<?xml version=\"1.0\"") == 0, "missing XML header");
    check(svg.find("<svg ") != std::string::npos, "missing <svg> tag");
    check(svg.find("</svg>") != std::string::npos, "missing </svg> close tag");
    check(svg.find("get&amp;post") != std::string::npos, "XML escaping failed for &");
    check(svg.find("select&lt;1&gt;") != std::string::npos, "XML escaping failed for <>");
    check(svg.find("Shadow Limiter") != std::string::npos, "missing shadow limiter legend");
}

}

int main() {
    run_test("parse_ndjson_basic", test_parse_ndjson_basic);
    run_test("parse_otlp_json", test_parse_otlp_json);
    run_test("parse_malformed_json_fails", test_parse_malformed_json_fails);
    run_test("parse_duration_and_wildcard", test_parse_duration_and_wildcard);
    run_test("dag_sequential_preserves_self_gap", test_dag_sequential_preserves_self_gap);
    run_test("dag_parallel_sync_join", test_dag_parallel_sync_join);
    run_test("dag_shadow_effect_ceiling", test_dag_shadow_effect_ceiling);
    run_test("dag_overlap_epsilon_forces_sequential", test_dag_overlap_epsilon_forces_sequential);
    run_test("dag_clock_skew_sanitization", test_dag_clock_skew_sanitization);
    run_test("dag_negative_duration_clamp", test_dag_negative_duration_clamp);
    run_test("dag_follows_from_link_and_cycle_drop", test_dag_follows_from_link_and_cycle_drop);
    run_test("dag_parent_cycle_broken", test_dag_parent_cycle_broken);
    run_test("ddsketch_accuracy_under_1pct", test_ddsketch_accuracy_under_1pct);
    run_test("ddsketch_zero_and_negative_clamp", test_ddsketch_zero_and_negative_clamp);
    run_test("ddsketch_merge_exact_associativity", test_ddsketch_merge_exact_associativity);
    run_test("whatif_rules_scale_sub_set_clamp", test_whatif_rules_scale_sub_set_clamp);
    run_test("engine_parallel_1_vs_4_threads_identical", test_engine_parallel_1_vs_4_threads_identical);
    run_test("baseline_vs_canary_comparison", test_baseline_vs_canary_comparison);
    run_test("sweep_line_tiebreak_back_to_back", test_sweep_line_tiebreak_back_to_back);
    run_test("spearman_mid_ranks_ties", test_spearman_mid_ranks_ties);
    run_test("contention_mm1_vs_independent_noise", test_contention_mm1_vs_independent_noise);
    run_test("svg_export_valid_xml", test_svg_export_valid_xml);

    std::cout << "\nSummary: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
