#include "whatif/dag.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <queue>
#include <unordered_map>

namespace whatif {

namespace {

void shift_subtree(std::size_t idx,
                   DurationNs delta,
                   const std::vector<std::vector<std::size_t>>& children,
                   std::vector<Span>& spans,
                   std::vector<bool>& adjusted) {
    spans[idx].start_ns += delta;
    spans[idx].end_ns += delta;
    adjusted[idx] = true;
    for (std::size_t c : children[idx]) {
        shift_subtree(c, delta, children, spans, adjusted);
    }
}

void sanitize_skew(std::size_t idx,
                   int depth,
                   const std::vector<std::vector<std::size_t>>& children,
                   std::vector<Span>& spans,
                   std::vector<int>& depths,
                   std::vector<bool>& adjusted,
                   std::size_t& skew_count) {
    depths[idx] = depth;
    for (std::size_t c : children[idx]) {
        if (spans[c].start_ns < spans[idx].start_ns) {
            DurationNs shift = spans[idx].start_ns - spans[c].start_ns;
            shift_subtree(c, shift, children, spans, adjusted);
            ++skew_count;
        }
        sanitize_skew(c, depth + 1, children, spans, depths, adjusted, skew_count);
        if (spans[c].end_ns > spans[idx].end_ns) {
            spans[idx].end_ns = spans[c].end_ns;
            adjusted[idx] = true;
        }
    }
}

}

bool TraceDag::has_path(int from, int to) const {
    if (from == to) {
        return true;
    }
    std::vector<uint8_t> visited(nodes_.size(), 0);
    std::vector<int> stack;
    stack.push_back(from);
    visited[from] = 1;
    while (!stack.empty()) {
        int u = stack.back();
        stack.pop_back();
        for (const auto& e : adj_[u]) {
            if (e.to == to) {
                return true;
            }
            if (!visited[e.to]) {
                visited[e.to] = 1;
                stack.push_back(e.to);
            }
        }
    }
    return false;
}

void TraceDag::compute_topo_order() {
    std::size_t n = nodes_.size();
    std::vector<int> indeg(n, 0);
    for (std::size_t u = 0; u < n; ++u) {
        for (const auto& e : adj_[u]) {
            ++indeg[e.to];
        }
    }
    std::queue<int> q;
    for (std::size_t u = 0; u < n; ++u) {
        if (indeg[u] == 0) {
            q.push(static_cast<int>(u));
        }
    }
    topo_.clear();
    topo_.reserve(n);
    while (!q.empty()) {
        int u = q.front();
        q.pop();
        topo_.push_back(u);
        for (const auto& e : adj_[u]) {
            if (--indeg[e.to] == 0) {
                q.push(e.to);
            }
        }
    }
    acyclic_ = (topo_.size() == n);
}

TraceDag TraceDag::build(const Trace& trace, DurationNs overlap_eps_ns) {
    TraceDag dag;
    dag.spans_ = trace.spans;
    const std::size_t n = dag.spans_.size();

    auto add_node = [&](DagNode node) -> int {
        int id = static_cast<int>(dag.nodes_.size());
        dag.nodes_.push_back(node);
        dag.adj_.emplace_back();
        dag.radj_.emplace_back();
        return id;
    };

    auto add_edge = [&](int u, int v, DurationNs w, int span_idx, EdgeKind kind) {
        DurationNs clamped = w < 0 ? 0 : w;
        dag.adj_[u].push_back(DagEdge{v, clamped, clamped, span_idx, kind});
        dag.radj_[v].push_back(DagEdge{u, clamped, clamped, span_idx, kind});
    };

    dag.source_ = add_node(DagNode{-1, false, false, true});
    dag.sink_ = add_node(DagNode{-1, false, false, true});

    if (n == 0) {
        add_edge(dag.source_, dag.sink_, 0, -1, EdgeKind::Virtual);
        dag.compute_topo_order();
        return dag;
    }

    for (auto& s : dag.spans_) {
        if (s.end_ns < s.start_ns) {
            s.end_ns = s.start_ns;
            ++dag.neg_clamps_;
        }
    }

    std::unordered_map<std::string, std::size_t> id_to_idx;
    id_to_idx.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        id_to_idx.emplace(dag.spans_[i].span_id, i);
    }

    std::vector<int> parent(n, -1);
    for (std::size_t i = 0; i < n; ++i) {
        if (!dag.spans_[i].parent_id.empty() && dag.spans_[i].parent_id != dag.spans_[i].span_id) {
            auto it = id_to_idx.find(dag.spans_[i].parent_id);
            if (it != id_to_idx.end()) {
                parent[i] = static_cast<int>(it->second);
            }
        }
    }

    // Break malformed cycles in parent_id references before building the tree.
    for (std::size_t i = 0; i < n; ++i) {
        std::vector<uint8_t> seen(n, 0);
        int cur = static_cast<int>(i);
        while (cur != -1) {
            if (seen[cur]) {
                parent[cur] = -1;
                break;
            }
            seen[cur] = 1;
            cur = parent[cur];
        }
    }

    std::vector<std::vector<std::size_t>> children(n);
    std::vector<std::size_t> roots;
    for (std::size_t i = 0; i < n; ++i) {
        if (parent[i] == -1) {
            roots.push_back(i);
        } else {
            children[parent[i]].push_back(i);
        }
    }

    dag.span_depth_.assign(n, 0);
    dag.span_is_leaf_.assign(n, true);
    dag.span_skew_adjusted_.assign(n, false);
    for (std::size_t r : roots) {
        sanitize_skew(r, 0, children, dag.spans_, dag.span_depth_,
                      dag.span_skew_adjusted_, dag.skew_corrections_);
    }

    dag.span_start_.resize(n);
    dag.span_end_.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        dag.span_start_[i] = add_node(DagNode{static_cast<int>(i), true, false, false});
        dag.span_end_[i] = add_node(DagNode{static_cast<int>(i), false, true, false});
        dag.span_is_leaf_[i] = children[i].empty();
    }

    TimestampNs min_start = std::numeric_limits<TimestampNs>::max();
    for (std::size_t r : roots) {
        min_start = std::min(min_start, dag.spans_[r].start_ns);
    }

    for (std::size_t r : roots) {
        DurationNs offset = dag.spans_[r].start_ns - min_start;
        add_edge(dag.source_, dag.span_start_[r], offset, -1, EdgeKind::Virtual);
        add_edge(dag.span_end_[r], dag.sink_, 0, -1, EdgeKind::Virtual);
    }

    for (std::size_t i = 0; i < n; ++i) {
        auto& kids = children[i];
        if (kids.empty()) {
            add_edge(dag.span_start_[i], dag.span_end_[i],
                     dag.spans_[i].end_ns - dag.spans_[i].start_ns,
                     static_cast<int>(i), EdgeKind::SpanDuration);
            continue;
        }

        std::sort(kids.begin(), kids.end(), [&](std::size_t a, std::size_t b) {
            if (dag.spans_[a].start_ns != dag.spans_[b].start_ns) {
                return dag.spans_[a].start_ns < dag.spans_[b].start_ns;
            }
            if (dag.spans_[a].end_ns != dag.spans_[b].end_ns) {
                return dag.spans_[a].end_ns < dag.spans_[b].end_ns;
            }
            return dag.spans_[a].span_id < dag.spans_[b].span_id;
        });

        struct Wave {
            TimestampNs start_ns = 0;
            TimestampNs end_ns = 0;
            std::vector<std::size_t> members;
        };

        std::vector<Wave> waves;
        for (std::size_t c : kids) {
            const auto& sp = dag.spans_[c];
            if (waves.empty() || sp.start_ns >= waves.back().end_ns - overlap_eps_ns) {
                waves.push_back(Wave{sp.start_ns, sp.end_ns, {c}});
            } else {
                waves.back().members.push_back(c);
                waves.back().end_ns = std::max(waves.back().end_ns, sp.end_ns);
            }
        }

        int cursor_node = dag.span_start_[i];
        TimestampNs cursor_ts = dag.spans_[i].start_ns;

        for (const auto& w : waves) {
            DurationNs gap = w.start_ns > cursor_ts ? (w.start_ns - cursor_ts) : 0;
            if (w.members.size() == 1) {
                std::size_t c = w.members.front();
                add_edge(cursor_node, dag.span_start_[c], gap,
                         static_cast<int>(i), EdgeKind::SelfGap);
                cursor_node = dag.span_end_[c];
                cursor_ts = dag.spans_[c].end_ns;
            } else {
                int fork_node = add_node(DagNode{static_cast<int>(i), false, false, true});
                int join_node = add_node(DagNode{static_cast<int>(i), false, false, true});
                add_edge(cursor_node, fork_node, gap,
                         static_cast<int>(i), EdgeKind::SelfGap);
                for (std::size_t c : w.members) {
                    DurationNs offset = dag.spans_[c].start_ns > w.start_ns
                                            ? (dag.spans_[c].start_ns - w.start_ns)
                                            : 0;
                    add_edge(fork_node, dag.span_start_[c], offset,
                             static_cast<int>(i), EdgeKind::SelfGap);
                    add_edge(dag.span_end_[c], join_node, 0,
                             static_cast<int>(i), EdgeKind::SyncJoin);
                }
                cursor_node = join_node;
                cursor_ts = w.end_ns;
            }
        }

        DurationNs tail_gap = dag.spans_[i].end_ns > cursor_ts
                                  ? (dag.spans_[i].end_ns - cursor_ts)
                                  : 0;
        add_edge(cursor_node, dag.span_end_[i], tail_gap,
                 static_cast<int>(i), EdgeKind::SelfGap);
    }

    // Add causal follows_from edges (referenced producer -> linking consumer) when acyclic.
    for (std::size_t i = 0; i < n; ++i) {
        for (const auto& link : dag.spans_[i].links) {
            if (!link.trace_id.empty() && link.trace_id != trace.trace_id) {
                continue;
            }
            auto it = id_to_idx.find(link.span_id);
            if (it == id_to_idx.end() || it->second == i) {
                continue;
            }
            std::size_t pred = it->second;
            int from_node = dag.span_end_[pred];
            int to_node = dag.span_start_[i];
            if (dag.has_path(to_node, from_node)) {
                ++dag.dropped_links_;
                continue;
            }
            DurationNs gap = dag.spans_[i].start_ns > dag.spans_[pred].end_ns
                                 ? (dag.spans_[i].start_ns - dag.spans_[pred].end_ns)
                                 : 0;
            add_edge(from_node, to_node, gap, static_cast<int>(i), EdgeKind::FollowsFrom);
        }
    }

    dag.compute_topo_order();
    return dag;
}

std::vector<std::vector<DurationNs>> TraceDag::extract_weights() const {
    std::vector<std::vector<DurationNs>> w(adj_.size());
    for (std::size_t u = 0; u < adj_.size(); ++u) {
        w[u].reserve(adj_[u].size());
        for (const auto& e : adj_[u]) {
            w[u].push_back(e.weight_ns);
        }
    }
    return w;
}

DagAnalysis TraceDag::run_pass(const std::vector<std::vector<DurationNs>>* override_weights,
                               bool compute_shadow) const {
    const std::size_t V = nodes_.size();
    const std::size_t n = spans_.size();
    DagAnalysis res;
    res.earliest_ns.assign(V, 0);
    res.latest_ns.assign(V, 0);
    res.span_timings.resize(n);

    if (V == 0 || !acyclic_) {
        return res;
    }

    auto weight_of = [&](std::size_t u, std::size_t ei) -> DurationNs {
        return override_weights ? (*override_weights)[u][ei] : adj_[u][ei].weight_ns;
    };

    for (int u : topo_) {
        for (std::size_t ei = 0; ei < adj_[u].size(); ++ei) {
            const auto& e = adj_[u][ei];
            DurationNs cand = res.earliest_ns[u] + weight_of(u, ei);
            if (cand > res.earliest_ns[e.to]) {
                res.earliest_ns[e.to] = cand;
            }
        }
    }

    res.total_duration_ns = res.earliest_ns[sink_];
    res.latest_ns.assign(V, res.total_duration_ns);

    for (auto it = topo_.rbegin(); it != topo_.rend(); ++it) {
        int u = *it;
        for (std::size_t ei = 0; ei < adj_[u].size(); ++ei) {
            const auto& e = adj_[u][ei];
            DurationNs cand = res.latest_ns[e.to] - weight_of(u, ei);
            if (cand < res.latest_ns[u]) {
                res.latest_ns[u] = cand;
            }
        }
    }

    for (std::size_t i = 0; i < n; ++i) {
        SpanTiming st;
        st.span_index = static_cast<int>(i);
        st.sanitized_start_ns = spans_[i].start_ns;
        st.sanitized_end_ns = spans_[i].end_ns;
        st.effective_start_ns = res.earliest_ns[span_start_[i]];
        st.effective_end_ns = res.earliest_ns[span_end_[i]];
        st.depth = span_depth_[i];
        st.is_leaf = span_is_leaf_[i];
        st.skew_adjusted = span_skew_adjusted_[i];

        int u = span_start_[i];
        int v = span_end_[i];
        if (st.is_leaf) {
            DurationNs dur = 0;
            for (std::size_t ei = 0; ei < adj_[u].size(); ++ei) {
                if (adj_[u][ei].to == v && adj_[u][ei].kind == EdgeKind::SpanDuration) {
                    dur = weight_of(u, ei);
                    break;
                }
            }
            st.slack_ns = std::max<DurationNs>(0, res.latest_ns[v] - res.earliest_ns[u] - dur);
            st.is_critical = (st.slack_ns == 0 &&
                              res.earliest_ns[u] == res.latest_ns[u] &&
                              res.earliest_ns[v] == res.latest_ns[v]);
        } else {
            DurationNs s_start = std::max<DurationNs>(0, res.latest_ns[u] - res.earliest_ns[u]);
            DurationNs s_end = std::max<DurationNs>(0, res.latest_ns[v] - res.earliest_ns[v]);
            st.slack_ns = std::min(s_start, s_end);
            st.is_critical = (s_start == 0 && s_end == 0);
        }
        if (st.is_critical) {
            res.critical_span_indices.push_back(static_cast<int>(i));
        }
        res.span_timings[i] = st;
    }

    if (compute_shadow && res.total_duration_ns > 0) {
        std::vector<DurationNs> mod_earliest(V, 0);
        std::vector<DurationNs> mod_latest(V, 0);

        for (int idx : res.critical_span_indices) {
            if (!span_is_leaf_[idx]) {
                continue;
            }
            int su = span_start_[idx];
            int sv = span_end_[idx];
            DurationNs orig_dur = res.span_timings[idx].effective_end_ns -
                                  res.span_timings[idx].effective_start_ns;

            std::fill(mod_earliest.begin(), mod_earliest.end(), 0);
            for (int u : topo_) {
                for (std::size_t ei = 0; ei < adj_[u].size(); ++ei) {
                    const auto& e = adj_[u][ei];
                    DurationNs w = weight_of(u, ei);
                    if (u == su && e.to == sv && e.kind == EdgeKind::SpanDuration) {
                        w = 0;
                    }
                    DurationNs cand = mod_earliest[u] + w;
                    if (cand > mod_earliest[e.to]) {
                        mod_earliest[e.to] = cand;
                    }
                }
            }

            DurationNs new_total = mod_earliest[sink_];
            DurationNs max_saving = res.total_duration_ns > new_total
                                        ? (res.total_duration_ns - new_total)
                                        : 0;
            res.span_timings[idx].max_saving_ns = max_saving;

            if (max_saving < orig_dur) {
                std::fill(mod_latest.begin(), mod_latest.end(), new_total);
                for (auto it = topo_.rbegin(); it != topo_.rend(); ++it) {
                    int u = *it;
                    for (std::size_t ei = 0; ei < adj_[u].size(); ++ei) {
                        const auto& e = adj_[u][ei];
                        DurationNs w = weight_of(u, ei);
                        if (u == su && e.to == sv && e.kind == EdgeKind::SpanDuration) {
                            w = 0;
                        }
                        DurationNs cand = mod_latest[e.to] - w;
                        if (cand < mod_latest[u]) {
                            mod_latest[u] = cand;
                        }
                    }
                }

                int best_limiter = -1;
                DurationNs best_orig_slack = std::numeric_limits<DurationNs>::max();
                for (std::size_t j = 0; j < n; ++j) {
                    if (static_cast<int>(j) == idx || !span_is_leaf_[j]) {
                        continue;
                    }
                    if (res.span_timings[j].is_critical) {
                        continue;
                    }
                    int ju = span_start_[j];
                    int jv = span_end_[j];
                    DurationNs jdur = 0;
                    for (std::size_t ei = 0; ei < adj_[ju].size(); ++ei) {
                        if (adj_[ju][ei].to == jv && adj_[ju][ei].kind == EdgeKind::SpanDuration) {
                            jdur = weight_of(ju, ei);
                            break;
                        }
                    }
                    DurationNs mod_slack = mod_latest[jv] - mod_earliest[ju] - jdur;
                    if (mod_slack == 0 && res.span_timings[j].slack_ns < best_orig_slack) {
                        best_orig_slack = res.span_timings[j].slack_ns;
                        best_limiter = static_cast<int>(j);
                    }
                }
                res.span_timings[idx].shadow_limiter_span = best_limiter;
            }
        }
    }

    return res;
}

DagAnalysis TraceDag::analyze(bool compute_shadow) const {
    return run_pass(nullptr, compute_shadow);
}

DagAnalysis TraceDag::analyze_with_weights(
    const std::vector<std::vector<DurationNs>>& edge_weights,
    bool compute_shadow) const {
    return run_pass(&edge_weights, compute_shadow);
}

}
