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
#include <queue>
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

void test_parse_jaeger_json_late_processes() {
    std::string jaeger = R"({
      "data": [{
        "traceID": "j1",
        "spans": [
          {"traceID":"j1","spanID":"s1","operationName":"http_get","startTime":1000,"duration":50000,"processID":"p1","tags":[{"key":"cohort","value":"baseline"}]},
          {"traceID":"j1","spanID":"s2","operationName":"sql_select","startTime":5000,"duration":30000,"processID":"p2","references":[{"refType":"CHILD_OF","traceID":"j1","spanID":"s1"},{"refType":"FOLLOWS_FROM","traceID":"j1","spanID":"s1"}]}
        ],
        "processes": {
          "p1": {"serviceName": "frontend"},
          "p2": {"serviceName": "postgres"}
        }
      }]
    })";
    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> traces;
    std::string err;
    whatif::ParseStats stats;
    check(parser.parse_string(jaeger, traces, err, &stats), err);
    check(stats.detected_jaeger, "expected Jaeger flag");
    check(traces.size() == 1 && traces[0].spans.size() == 2, "expected 1 trace with 2 spans");
    check(traces[0].spans[0].service == "frontend", "late process p1 resolution failed");
    check(traces[0].spans[1].service == "postgres", "late process p2 resolution failed");
    check(traces[0].spans[0].start_ns == 1000000 && traces[0].spans[0].end_ns == 51000000,
          "microsecond to nanosecond conversion mismatch");
    check(traces[0].spans[1].parent_id == "s1", "CHILD_OF parent_id failed");
    check(traces[0].spans[1].links.size() == 1, "FOLLOWS_FROM link missing");
    check(traces[0].cohort == "baseline", "Jaeger tag cohort extraction failed");
}

void test_parse_zipkin_v2_json() {
    std::string zipkin = R"([
      {"traceId":"z1","id":"a1","name":"edge","timestamp":2000,"duration":40000,"localEndpoint":{"serviceName":"gateway"},"tags":{"cohort":"canary"}},
      {"traceId":"z1","id":"b2","parentId":"a1","name":"fetch","timestamp":5000,"duration":25000,"localEndpoint":{"serviceName":"orders"}}
    ])";
    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> traces;
    std::string err;
    whatif::ParseStats stats;
    check(parser.parse_string(zipkin, traces, err, &stats), err);
    check(stats.detected_zipkin, "expected Zipkin flag");
    check(traces.size() == 1 && traces[0].spans.size() == 2, "expected 1 trace with 2 spans");
    check(traces[0].spans[0].service == "gateway", "Zipkin localEndpoint serviceName failed");
    check(traces[0].spans[1].parent_id == "a1", "Zipkin parentId failed");
    check(traces[0].spans[0].start_ns == 2000000 && traces[0].spans[0].end_ns == 42000000,
          "Zipkin us->ns conversion failed");
    check(traces[0].cohort == "canary", "Zipkin cohort tag failed");
}

void test_parse_utf16_surrogate_and_orphan_rejected() {
    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> traces;
    std::string err;

    std::string valid =
        R"({"trace_id":"u1","span_id":"s1","service":"api","operation":"\uD83D\uDE00","start_ns":0,"end_ns":100})";
    check(parser.parse_string(valid, traces, err), err);
    check(traces[0].spans[0].operation == "\xF0\x9F\x98\x80", "valid surrogate pair decode failed");

    std::string orphan_hi =
        R"({"trace_id":"u2","span_id":"s1","service":"api","operation":"\uD800","start_ns":0,"end_ns":100})";
    check(!parser.parse_string(orphan_hi, traces, err), "orphan high surrogate must fail");

    std::string orphan_hi_bad_low =
        R"({"trace_id":"u3","span_id":"s1","service":"api","operation":"\uD800\u0041","start_ns":0,"end_ns":100})";
    check(!parser.parse_string(orphan_hi_bad_low, traces, err), "invalid low surrogate must fail");

    std::string orphan_lo =
        R"({"trace_id":"u4","span_id":"s1","service":"api","operation":"\uDC00","start_ns":0,"end_ns":100})";
    check(!parser.parse_string(orphan_lo, traces, err), "orphan low surrogate must fail");
}

void test_parse_erange_and_64k_streaming_boundary() {
    whatif::JsonTraceParser parser;
    std::vector<whatif::Trace> traces;
    std::string err;

    std::string overflow =
        R"({"trace_id":"ov","span_id":"s1","service":"api","operation":"x","start_ns":99999999999999999999999999,"end_ns":100})";
    check(!parser.parse_string(overflow, traces, err), "int64 ERANGE overflow must fail");

    std::string big_ndjson;
    big_ndjson.reserve(160000);
    std::string pad(90, 'x');
    for (int i = 0; i < 800; ++i) {
        big_ndjson += "{\"trace_id\":\"big-" + std::to_string(i / 4) +
                      "\",\"span_id\":\"s" + std::to_string(i) +
                      "\",\"service\":\"svc\",\"operation\":\"op_" + pad +
                      "\",\"start_ns\":0,\"end_ns\":5000000}\n";
    }
    check(big_ndjson.size() > 131072, "expected payload > 128 KiB");
    whatif::ParseStats stats;
    check(parser.parse_string(big_ndjson, traces, err, &stats), err);
    check(stats.spans_parsed == 800, "expected all 800 spans across 64 KiB boundaries");
    check(stats.traces_parsed == 200, "expected 200 traces");
}

void test_json_escape_control_chars() {
    std::string input;
    input.push_back('a');
    input.push_back('\r');
    input.push_back('\t');
    input.push_back('\n');
    input.push_back('\b');
    input.push_back('\f');
    input.push_back('\\');
    input.push_back('"');
    input.push_back('\x00');
    input.push_back('\x1f');
    std::string esc = whatif::json_escape(input);
    check(esc == "a\\r\\t\\n\\b\\f\\\\\\\"\\u0000\\u001f", "unexpected escape output: " + esc);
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

void test_dag_interval_poset_ABC_zero_A_gives_60ms() {
    whatif::Trace t{"poset", "", {
        make_span("poset", "r", "", "api", "root", ms(0), ms(100)),
        make_span("poset", "A", "r", "svc", "a", ms(0), ms(100)),
        make_span("poset", "B", "r", "svc", "b", ms(10), ms(30)),
        make_span("poset", "C", "r", "svc", "c", ms(35), ms(60))
    }};
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("svc:a=0", rules, err), err);
    whatif::WhatIfEngine engine;
    auto rep = engine.evaluate({t}, rules, 1);
    check(rep.trace_results[0].before_ns == ms(100), "baseline must be 100ms");
    check(rep.trace_results[0].after_ns == ms(60),
          "zeroing A=[0,100] with B=[10,30],C=[35,60] must give exactly 60ms");

    auto dag = whatif::TraceDag::build(t);
    auto da = dag.analyze(true);
    check(da.span_timings[1].max_saving_ns == ms(40),
          "shadow max_saving on A must be exactly 40ms");

    whatif::Trace roots{"poset_roots", "", {
        make_span("poset_roots", "A", "", "svc", "a", ms(0), ms(100)),
        make_span("poset_roots", "B", "", "svc", "b", ms(10), ms(30)),
        make_span("poset_roots", "C", "", "svc", "c", ms(35), ms(60))
    }};
    auto rep_roots = engine.evaluate({roots}, rules, 1);
    check(rep_roots.trace_results[0].after_ns == ms(60),
          "root-level A,B,C poset must also yield 60ms when A=0");
}

void test_dag_parent_sub_20ms_three_gaps_exact() {
    whatif::Trace t{"gaps3", "", {
        make_span("gaps3", "p", "", "api", "parent", ms(0), ms(100)),
        make_span("gaps3", "c1", "p", "db", "q1", ms(10), ms(30)),
        make_span("gaps3", "c2", "p", "db", "q2", ms(50), ms(70))
    }};
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("api:parent-=20ms", rules, err), err);
    whatif::WhatIfEngine engine;
    auto rep = engine.evaluate({t}, rules, 1);
    check(rep.trace_results[0].before_ns == ms(100), "baseline must be 100ms");
    check(rep.trace_results[0].after_ns == ms(80),
          "parent-=20ms across 3 gaps (10+20+30=60ms) must subtract 20ms total, not 60ms");
}

void test_dag_launch_offset_immutable_by_parent_rule() {
    whatif::Trace t{"launch", "", {
        make_span("launch", "p", "", "api", "parent", ms(0), ms(100)),
        make_span("launch", "A", "p", "svc", "a", ms(0), ms(100)),
        make_span("launch", "B", "p", "svc", "b", ms(10), ms(30)),
        make_span("launch", "C", "p", "svc", "c", ms(35), ms(60))
    }};
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("svc:a=0,api:parent-=20ms", rules, err), err);
    whatif::WhatIfEngine engine;
    auto rep = engine.evaluate({t}, rules, 1);
    // B keeps its 10ms LaunchOffset; only the 5ms B->C SelfGap shrinks to 0ms: 10+20+0+25 = 55ms.
    check(rep.trace_results[0].after_ns == ms(55),
          "LaunchOffset must remain immutable while B->C SelfGap shrinks");
}

void test_dag_shadow_effect_non_leaf_self_time() {
    whatif::Trace t{"nlsh", "", {
        make_span("nlsh", "r", "", "api", "root", ms(0), ms(100)),
        make_span("nlsh", "p", "r", "orch", "wrap", ms(0), ms(100)),
        make_span("nlsh", "c", "p", "db", "inner", ms(20), ms(80)),
        make_span("nlsh", "s", "r", "search", "side", ms(0), ms(90))
    }};
    auto dag = whatif::TraceDag::build(t);
    auto da = dag.analyze(true);
    check(da.span_timings[1].self_time_ns == ms(40), "non-leaf self-time must be 40ms");
    check(da.span_timings[1].is_critical, "wrap must be critical");
    check(da.span_timings[1].max_saving_ns == ms(10),
          "non-leaf shadow ceiling must cap at 10ms due to side=90ms");
    check(da.span_timings[1].shadow_limiter_span == 3,
          "shadow limiter must point to search:side");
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

void test_dag_shared_sync_gap_counted_once() {
    whatif::Trace t{"syncgap", "", {
        make_span("syncgap", "r", "", "api", "root", ms(0), ms(130)),
        make_span("syncgap", "a", "r", "db", "a", ms(0), ms(100)),
        make_span("syncgap", "b", "r", "db", "b", ms(0), ms(100)),
        make_span("syncgap", "c", "r", "api", "after", ms(120), ms(130))
    }};
    auto dag = whatif::TraceDag::build(t);
    auto da = dag.analyze(false);
    check(da.span_timings[0].self_time_ns == ms(20),
          "shared gap after parallel predecessors must be counted once (20ms)");
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("api:root-=10ms", rules, err), err);
    whatif::WhatIfEngine engine;
    auto rep = engine.evaluate({t}, rules, 1);
    check(rep.trace_results[0].after_ns == ms(120), "root-=10ms must reduce 130ms to 120ms");
}

void test_ddsketch_accuracy_under_1pct() {
    whatif::DDSketch sketch(0.01);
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

void test_ddsketch_auto_size_alpha_0001_no_overflow() {
    whatif::DDSketch sketch(0.001);
    check(sketch.slot_count() > 19000, "alpha=0.001 must auto-size above 19000 slots");
    std::vector<double> exact;
    exact.reserve(5000);
    std::mt19937_64 rng(99);
    std::lognormal_distribution<double> dist(20.0, 3.0);
    for (int i = 0; i < 5000; ++i) {
        double v = std::clamp(dist(rng), 1.0, 1e17);
        exact.push_back(v);
        sketch.add(v);
    }
    sketch.add(1.0);
    sketch.add(1e17);
    exact.push_back(1.0);
    exact.push_back(1e17);
    check(sketch.overflow_count() == 0, "alpha=0.001 must not overflow inside [1, 1e17]");
    std::sort(exact.begin(), exact.end());
    for (double q : {0.50, 0.95, 0.99, 0.999}) {
        double idx = q * static_cast<double>(exact.size() - 1);
        double truth = exact[static_cast<std::size_t>(std::floor(idx))];
        double est = sketch.quantile(q);
        double rel_err = std::fabs(est - truth) / truth;
        check(rel_err <= 0.002, "alpha=0.001 relative error exceeded 0.2%");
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

void test_whatif_cap_and_scale_tail() {
    std::vector<whatif::Trace> traces;
    for (int i = 1; i <= 100; ++i) {
        whatif::DurationNs dur = ms(static_cast<double>(i));
        traces.push_back({"ct-" + std::to_string(i), "", {
            make_span("ct-" + std::to_string(i), "s", "", "db", "q", 0, dur)
        }});
    }
    whatif::WhatIfEngine engine;
    std::vector<whatif::WhatIfRule> cap_rules;
    std::string err;
    check(whatif::parse_whatif_rules("db:q@cap=50ms", cap_rules, err), err);
    auto rc = engine.evaluate(traces, cap_rules, 2);
    check(rc.after.max_ns == static_cast<double>(ms(50)), "cap must clamp max at 50ms");
    for (int i = 0; i < 50; ++i) {
        check(rc.trace_results[i].after_ns == rc.trace_results[i].before_ns,
              "cap=50ms must leave every trace <=50ms unchanged");
    }
    check(std::fabs(rc.after.p50_ns - rc.before.p50_ns) / rc.before.p50_ns <= 0.015,
          "cap=50ms median must remain within DDSketch alpha bound");

    std::vector<whatif::WhatIfRule> tail_rules;
    check(whatif::parse_whatif_rules("db:q@scale_tail(p90,0.5)", tail_rules, err), err);
    auto rt = engine.evaluate(traces, tail_rules, 2);
    for (int i = 0; i < 90; ++i) {
        check(rt.trace_results[i].after_ns == rt.trace_results[i].before_ns,
              "scale_tail(p90) must leave traces <=p90 unchanged");
    }
    check(rt.after.p99_ns < rt.before.p99_ns, "scale_tail(p90,0.5) must reduce p99");
}

void test_whatif_monte_carlo_lognormal_deterministic() {
    std::vector<whatif::Trace> traces;
    for (int i = 0; i < 200; ++i) {
        traces.push_back({"mc-" + std::to_string(i), "", {
            make_span("mc-" + std::to_string(i), "s", "", "db", "q", 0, ms(30))
        }});
    }
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("db:q~lognormal(p50=15ms,p99=80ms)", rules, err), err);

    whatif::EngineOptions o1{1, 0, 20, 12345};
    whatif::EngineOptions o4{4, 0, 20, 12345};
    whatif::WhatIfEngine engine;
    auto r1 = engine.evaluate(traces, rules, o1);
    auto r4 = engine.evaluate(traces, rules, o4);
    check(r1.after.count == 4000, "expected 200 * 20 = 4000 MC samples");
    check(r1.after.p50_ns == r4.after.p50_ns, "MC p50 must be identical across 1 vs 4 threads");
    check(r1.after.p99_ns == r4.after.p99_ns, "MC p99 must be identical across 1 vs 4 threads");
    check(r1.after.p50_ns > ms(12) && r1.after.p50_ns < ms(18), "lognormal p50 should be near 15ms");
    check(r1.after.p99_ns > ms(65) && r1.after.p99_ns < ms(95), "lognormal p99 should be near 80ms");
}

void test_whatif_hedged_requests_tail_gain_and_overhead() {
    std::mt19937_64 rng(2026);
    std::uniform_real_distribution<double> u(0.0, 1.0);
    std::vector<whatif::Trace> traces;
    traces.reserve(1000);
    for (int i = 0; i < 1000; ++i) {
        whatif::DurationNs dur = (u(rng) < 0.05) ? ms(200) : ms(10);
        traces.push_back({"hd-" + std::to_string(i), "", {
            make_span("hd-" + std::to_string(i), "s", "", "rpc", "fetch", 0, dur)
        }});
    }
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("rpc:fetch@hedge=25ms", rules, err), err);

    whatif::EngineOptions o1{1, 0, 5, 77};
    whatif::EngineOptions o4{4, 0, 5, 77};
    whatif::WhatIfEngine engine;
    auto r1 = engine.evaluate(traces, rules, o1);
    auto r4 = engine.evaluate(traces, rules, o4);
    check(r1.hedge.active, "hedge stats must be active");
    check(r1.hedge.qps_overhead_pct > 2.0 && r1.hedge.qps_overhead_pct < 10.0,
          "expected ~5% QPS overhead");
    check(r1.after.p99_ns < ms(60), "hedged p99 must drop sharply from ~200ms to ~35ms");
    check(r1.hedge.p99_gain_pct > 60.0, "expected >60% p99 gain");
    check(r1.after.p99_ns == r4.after.p99_ns && r1.hedge.extra_requests == r4.hedge.extra_requests,
          "hedged evaluation must be deterministic across 1 vs 4 threads");

    std::vector<whatif::WhatIfRule> pq_rules;
    check(whatif::parse_whatif_rules("rpc:fetch@hedge=p95", pq_rules, err), err);
    auto rq = engine.evaluate(traces, pq_rules, o1);
    check(rq.hedge.qps_overhead_pct > 0.0 && rq.hedge.qps_overhead_pct <= 6.0,
          "percentile hedge overhead must stay bounded near 5%");
}

void test_attribution_marginal_p99_with_shadow() {
    std::vector<whatif::Trace> traces;
    for (int i = 0; i < 200; ++i) {
        whatif::DurationNs bottleneck = (i >= 190) ? ms(200) : ms(50);
        whatif::DurationNs fast_par = ms(20);
        whatif::DurationNs end = std::max(bottleneck, fast_par);
        traces.push_back({"at-" + std::to_string(i), "", {
            make_span("at-" + std::to_string(i), "r", "", "api", "root", 0, end),
            make_span("at-" + std::to_string(i), "b", "r", "db", "slow_q", 0, bottleneck),
            make_span("at-" + std::to_string(i), "f", "r", "cache", "warm", 0, fast_par)
        }});
    }
    whatif::WhatIfEngine engine;
    auto attr = engine.compute_attribution(traces, 2, 0);
    check(!attr.empty(), "expected attribution entries");
    check(attr[0].key == "db:slow_q", "db:slow_q must rank #1 in marginal p99 attribution");
    check(attr[0].marginal_p99_zero_ms > 150.0, "expected ~180ms marginal p99 saving for db:slow_q");
    for (const auto& e : attr) {
        if (e.key == "cache:warm") {
            check(std::fabs(e.marginal_p99_zero_ms) < 1.0,
                  "parallel non-critical op must have ~0 marginal p99 impact");
        }
    }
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
    check(samples[0].avg_concurrency == 0.0, "back-to-back span A must have avg concurrency 0");
    check(samples[1].avg_concurrency == 0.0, "back-to-back span B must have avg concurrency 0");
    check(samples[0].arrival_concurrency == 0.0, "back-to-back span A arrival concurrency 0");
    check(samples[1].arrival_concurrency == 0.0, "back-to-back span B arrival concurrency 0");
}

void test_spearman_mid_ranks_ties() {
    auto ranks = whatif::ContentionDetector::compute_mid_ranks({10.0, 20.0, 20.0, 40.0});
    check(std::fabs(ranks[0] - 1.0) < 1e-9, "rank 0");
    check(std::fabs(ranks[1] - 2.5) < 1e-9, "rank 1 tie");
    check(std::fabs(ranks[2] - 2.5) < 1e-9, "rank 2 tie");
    check(std::fabs(ranks[3] - 4.0) < 1e-9, "rank 3");
}

void test_contention_anti_bias_inspection_paradox_vs_mm1() {
    std::vector<whatif::Trace> traces;
    std::mt19937_64 rng(1337);

    // 1) Independent Poisson arrivals with heavy-tail service times (zero contention).
    std::exponential_distribution<double> iat_indep(1.0 / 20.0);
    std::lognormal_distribution<double> svc_heavy(std::log(12.0), 1.3);
    double t_cursor = 0.0;
    for (int i = 0; i < 600; ++i) {
        t_cursor += iat_indep(rng);
        double dur_ms = std::clamp(svc_heavy(rng), 1.0, 400.0);
        std::string tid = "ind-" + std::to_string(i);
        traces.push_back({tid, "", {
            make_span(tid, "s", "", "stateless", "heavy", ms(t_cursor), ms(t_cursor + dur_ms))
        }});
    }

    // 2) Real M/M/1 FIFO queue (utilization ~0.88): queueing latency grows directly with C_arrival.
    std::exponential_distribution<double> iat_mm1(1.0 / 11.4);
    std::exponential_distribution<double> svc_mm1(1.0 / 10.0);
    double arrival = 0.0;
    double server_free = 0.0;
    for (int i = 0; i < 600; ++i) {
        arrival += iat_mm1(rng);
        double start_svc = std::max(arrival, server_free);
        double finish = start_svc + std::max(0.5, svc_mm1(rng));
        server_free = finish;
        std::string tid = "mm1-" + std::to_string(i);
        traces.push_back({tid, "", {
            make_span(tid, "s", "", "queue", "fifo", ms(arrival), ms(finish))
        }});
    }

    whatif::ContentionDetector detector;
    auto metrics = detector.analyze(traces, 20, 0.5, 0.05);
    check(metrics.size() == 2, "expected 2 operations");

    const whatif::ContentionMetric* heavy = nullptr;
    const whatif::ContentionMetric* mm1 = nullptr;
    for (const auto& m : metrics) {
        if (m.key == "stateless:heavy") heavy = &m;
        if (m.key == "queue:fifo") mm1 = &m;
    }
    check(heavy && mm1, "missing expected operations");

    // Inspection Paradox inflates avg-concurrency correlation even with zero queueing.
    check(heavy->spearman_rho_avg > heavy->spearman_rho,
          "expected avg-concurrency rho to be inflated relative to C_arrival");
    check(!heavy->suspected_contention,
          "independent heavy-tail Poisson arrivals must NOT trigger HOT via C_arrival");
    check(std::fabs(heavy->spearman_rho) < 0.20,
          "C_arrival Spearman on independent arrivals must stay near 0");

    check(mm1->spearman_rho > 0.60, "real M/M/1 queue must show strong positive C_arrival Spearman");
    check(mm1->spearman_p_value < 0.001, "real M/M/1 queue must have p < 0.001");
    check(mm1->suspected_contention, "real M/M/1 queue must be flagged HOT");
    check(mm1->knee_detected, "expected saturation knee detection on M/M/1 queue");
}

void test_contention_mm1_vs_independent_noise() {
    std::vector<whatif::Trace> traces;
    std::mt19937_64 rng(7);
    std::uniform_real_distribution<double> noise(0.0, 4.0);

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
    check(hot->spearman_p_value < 0.001, "contended op p-value must be < 0.001");
    check(hot->ols_slope_ms_per_conc > 5.0, "contended op OLS slope must be strongly positive");
    check(hot->suspected_contention, "contended op must be flagged");
    check(indep->spearman_rho < 0.4, "independent op must not show strong contention");
    check(!indep->suspected_contention, "independent op must not be flagged");
}

void test_svg_export_valid_xml_and_eps() {
    whatif::Trace t{"svg-1", "", {
        make_span("svg-1", "r", "", "api", "get&post", ms(0), ms(120)),
        make_span("svg-1", "a", "r", "db", "select<1>", ms(0), ms(100)),
        make_span("svg-1", "b", "r", "cache", "warm", ms(0), ms(80)),
        make_span("svg-1", "c", "r", "api", "encode", ms(100), ms(120))
    }};
    std::vector<whatif::WhatIfRule> rules;
    std::string err;
    check(whatif::parse_whatif_rules("db:select<1>*=0.5", rules, err), err);
    whatif::SvgExportOptions opts;
    opts.overlap_eps_ns = ms(2);
    std::string svg = whatif::SvgExporter::render_trace(t, rules, opts);
    check(svg.find("<?xml version=\"1.0\"") == 0, "missing XML header");
    check(svg.find("<svg ") != std::string::npos, "missing <svg> tag");
    check(svg.find("</svg>") != std::string::npos, "missing </svg> close tag");
    check(svg.find("get&amp;post") != std::string::npos, "XML escaping failed for &");
    check(svg.find("select&lt;1&gt;") != std::string::npos, "XML escaping failed for <>");
    check(svg.find("Shadow Limiter") != std::string::npos, "missing shadow limiter legend");
    check(svg.find("eps: 2.00ms") != std::string::npos, "missing eps label in SVG subtitle");
}

}

int main() {
    run_test("parse_ndjson_basic", test_parse_ndjson_basic);
    run_test("parse_otlp_json", test_parse_otlp_json);
    run_test("parse_jaeger_json_late_processes", test_parse_jaeger_json_late_processes);
    run_test("parse_zipkin_v2_json", test_parse_zipkin_v2_json);
    run_test("parse_utf16_surrogate_and_orphan_rejected", test_parse_utf16_surrogate_and_orphan_rejected);
    run_test("parse_erange_and_64k_streaming_boundary", test_parse_erange_and_64k_streaming_boundary);
    run_test("json_escape_control_chars", test_json_escape_control_chars);
    run_test("parse_malformed_json_fails", test_parse_malformed_json_fails);
    run_test("parse_duration_and_wildcard", test_parse_duration_and_wildcard);
    run_test("dag_interval_poset_ABC_zero_A_gives_60ms", test_dag_interval_poset_ABC_zero_A_gives_60ms);
    run_test("dag_parent_sub_20ms_three_gaps_exact", test_dag_parent_sub_20ms_three_gaps_exact);
    run_test("dag_launch_offset_immutable_by_parent_rule", test_dag_launch_offset_immutable_by_parent_rule);
    run_test("dag_shadow_effect_non_leaf_self_time", test_dag_shadow_effect_non_leaf_self_time);
    run_test("dag_sequential_preserves_self_gap", test_dag_sequential_preserves_self_gap);
    run_test("dag_parallel_sync_join", test_dag_parallel_sync_join);
    run_test("dag_shadow_effect_ceiling", test_dag_shadow_effect_ceiling);
    run_test("dag_overlap_epsilon_forces_sequential", test_dag_overlap_epsilon_forces_sequential);
    run_test("dag_clock_skew_sanitization", test_dag_clock_skew_sanitization);
    run_test("dag_negative_duration_clamp", test_dag_negative_duration_clamp);
    run_test("dag_follows_from_link_and_cycle_drop", test_dag_follows_from_link_and_cycle_drop);
    run_test("dag_parent_cycle_broken", test_dag_parent_cycle_broken);
    run_test("dag_shared_sync_gap_counted_once", test_dag_shared_sync_gap_counted_once);
    run_test("ddsketch_accuracy_under_1pct", test_ddsketch_accuracy_under_1pct);
    run_test("ddsketch_auto_size_alpha_0001_no_overflow", test_ddsketch_auto_size_alpha_0001_no_overflow);
    run_test("ddsketch_zero_and_negative_clamp", test_ddsketch_zero_and_negative_clamp);
    run_test("ddsketch_merge_exact_associativity", test_ddsketch_merge_exact_associativity);
    run_test("whatif_rules_scale_sub_set_clamp", test_whatif_rules_scale_sub_set_clamp);
    run_test("whatif_cap_and_scale_tail", test_whatif_cap_and_scale_tail);
    run_test("whatif_monte_carlo_lognormal_deterministic", test_whatif_monte_carlo_lognormal_deterministic);
    run_test("whatif_hedged_requests_tail_gain_and_overhead", test_whatif_hedged_requests_tail_gain_and_overhead);
    run_test("attribution_marginal_p99_with_shadow", test_attribution_marginal_p99_with_shadow);
    run_test("engine_parallel_1_vs_4_threads_identical", test_engine_parallel_1_vs_4_threads_identical);
    run_test("baseline_vs_canary_comparison", test_baseline_vs_canary_comparison);
    run_test("sweep_line_tiebreak_back_to_back", test_sweep_line_tiebreak_back_to_back);
    run_test("spearman_mid_ranks_ties", test_spearman_mid_ranks_ties);
    run_test("contention_anti_bias_inspection_paradox_vs_mm1", test_contention_anti_bias_inspection_paradox_vs_mm1);
    run_test("contention_mm1_vs_independent_noise", test_contention_mm1_vs_independent_noise);
    run_test("svg_export_valid_xml_and_eps", test_svg_export_valid_xml_and_eps);

    std::cout << "\nSummary: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
