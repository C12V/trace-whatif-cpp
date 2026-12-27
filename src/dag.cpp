#include "whatif/dag.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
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
    dag.overlap_eps_ns_ = std::max<DurationNs>(0, overlap_eps_ns);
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
        std::size_t ei = dag.adj_[u].size();
        dag.adj_[u].push_back(DagEdge{v, clamped, clamped, span_idx, kind});
        dag.radj_[v].push_back(DagEdge{u, clamped, clamped, span_idx, kind});
        if (span_idx >= 0 && (kind == EdgeKind::SpanDuration || kind == EdgeKind::SelfGap)) {
            dag.span_self_edges_[span_idx].emplace_back(u, ei);
        }
    };

    dag.source_ = add_node(DagNode{-1, false, false, true});
    dag.sink_ = add_node(DagNode{-1, false, false, true});
    dag.span_self_edges_.resize(n);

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

    // Transitively reduced interval-order poset (Hasse diagram) among sibling spans.
    // A covering edge p -> b exists iff end(p) <= start(b) + eps with no k between them.
    auto wire_interval_poset = [&](int entry_node,
                                   int exit_node,
                                   int owner_idx,
                                   TimestampNs container_start,
                                   TimestampNs container_end,
                                   std::vector<std::size_t>& members) {
        std::sort(members.begin(), members.end(), [&](std::size_t a, std::size_t b) {
            if (dag.spans_[a].start_ns != dag.spans_[b].start_ns) {
                return dag.spans_[a].start_ns < dag.spans_[b].start_ns;
            }
            if (dag.spans_[a].end_ns != dag.spans_[b].end_ns) {
                return dag.spans_[a].end_ns < dag.spans_[b].end_ns;
            }
            return dag.spans_[a].span_id < dag.spans_[b].span_id;
        });

        TimestampNs min_child_start = members.empty() ? container_start : dag.spans_[members.front()].start_ns;
        TimestampNs max_child_end = container_start;
        for (std::size_t m : members) {
            max_child_end = std::max(max_child_end, dag.spans_[m].end_ns);
        }

        DurationNs head_gap = min_child_start > container_start ? (min_child_start - container_start) : 0;
        DurationNs tail_gap = container_end > max_child_end ? (container_end - max_child_end) : 0;

        EdgeKind gap_kind = owner_idx >= 0 ? EdgeKind::SelfGap : EdgeKind::Virtual;
        EdgeKind launch_kind = owner_idx >= 0 ? EdgeKind::LaunchOffset : EdgeKind::Virtual;

        int fork_node = entry_node;
        if (owner_idx >= 0 && head_gap > 0) {
            fork_node = add_node(DagNode{owner_idx, false, false, true});
            add_edge(entry_node, fork_node, head_gap, owner_idx, gap_kind);
        }

        const std::size_t m = members.size();
        std::vector<uint8_t> has_outgoing(m, 0);
        std::vector<std::size_t> covering_preds;
        covering_preds.reserve(8);

        for (std::size_t bi = 0; bi < m; ++bi) {
            std::size_t b = members[bi];
            covering_preds.clear();
            bool has_k = false;
            TimestampNs best_k_start = 0;

            for (std::size_t ai = bi; ai-- > 0;) {
                std::size_t a = members[ai];
                if (dag.spans_[a].end_ns <= dag.spans_[b].start_ns + dag.overlap_eps_ns_) {
                    if (!has_k || dag.spans_[a].end_ns > best_k_start + dag.overlap_eps_ns_) {
                        covering_preds.push_back(ai);
                    }
                    if (!has_k || dag.spans_[a].start_ns > best_k_start) {
                        best_k_start = dag.spans_[a].start_ns;
                        has_k = true;
                    }
                }
            }

            if (covering_preds.empty()) {
                DurationNs offset = dag.spans_[b].start_ns > min_child_start
                                        ? (dag.spans_[b].start_ns - min_child_start)
                                        : 0;
                add_edge(fork_node, dag.span_start_[b], offset, owner_idx, launch_kind);
            } else if (covering_preds.size() == 1) {
                std::size_t pi = covering_preds.front();
                std::size_t p = members[pi];
                has_outgoing[pi] = 1;
                DurationNs gap = dag.spans_[b].start_ns > dag.spans_[p].end_ns
                                     ? (dag.spans_[b].start_ns - dag.spans_[p].end_ns)
                                     : 0;
                add_edge(dag.span_end_[p], dag.span_start_[b], gap, owner_idx, gap_kind);
            } else {
                // Single sync node avoids double-counting the shared gap across parallel predecessors.
                int sync_node = add_node(DagNode{owner_idx, false, false, true});
                TimestampNs max_pred_end = std::numeric_limits<TimestampNs>::min();
                for (std::size_t pi : covering_preds) {
                    std::size_t p = members[pi];
                    has_outgoing[pi] = 1;
                    max_pred_end = std::max(max_pred_end, dag.spans_[p].end_ns);
                    add_edge(dag.span_end_[p], sync_node, 0, owner_idx, EdgeKind::SyncJoin);
                }
                DurationNs gap = dag.spans_[b].start_ns > max_pred_end
                                     ? (dag.spans_[b].start_ns - max_pred_end)
                                     : 0;
                add_edge(sync_node, dag.span_start_[b], gap, owner_idx, gap_kind);
            }
        }

        std::size_t max_count = 0;
        for (std::size_t ai = 0; ai < m; ++ai) {
            if (!has_outgoing[ai]) {
                ++max_count;
            }
        }

        int join_node = exit_node;
        if (owner_idx >= 0 && (tail_gap > 0 || max_count > 1)) {
            join_node = add_node(DagNode{owner_idx, false, false, true});
            add_edge(join_node, exit_node, tail_gap, owner_idx, gap_kind);
        }

        for (std::size_t ai = 0; ai < m; ++ai) {
            if (!has_outgoing[ai]) {
                add_edge(dag.span_end_[members[ai]], join_node, 0, owner_idx, EdgeKind::SyncJoin);
            }
        }
    };

    TimestampNs min_root_start = std::numeric_limits<TimestampNs>::max();
    TimestampNs max_root_end = std::numeric_limits<TimestampNs>::min();
    for (std::size_t r : roots) {
        min_root_start = std::min(min_root_start, dag.spans_[r].start_ns);
        max_root_end = std::max(max_root_end, dag.spans_[r].end_ns);
    }
    wire_interval_poset(dag.source_, dag.sink_, -1, min_root_start, max_root_end, roots);

    for (std::size_t i = 0; i < n; ++i) {
        auto& kids = children[i];
        if (kids.empty()) {
            add_edge(dag.span_start_[i], dag.span_end_[i],
                     dag.spans_[i].end_ns - dag.spans_[i].start_ns,
                     static_cast<int>(i), EdgeKind::SpanDuration);
            continue;
        }
        wire_interval_poset(dag.span_start_[i], dag.span_end_[i], static_cast<int>(i),
                            dag.spans_[i].start_ns, dag.spans_[i].end_ns, kids);
    }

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

DurationNs TraceDag::span_self_time(std::size_t idx,
                                    const std::vector<std::vector<DurationNs>>* weights) const noexcept {
    DurationNs total = 0;
    for (const auto& [u, ei] : span_self_edges_[idx]) {
        total += weights ? (*weights)[u][ei] : adj_[u][ei].weight_ns;
    }
    return total;
}

void TraceDag::set_span_self_time(std::size_t idx,
                                  DurationNs new_total_ns,
                                  std::vector<std::vector<DurationNs>>& weights) const {
    const auto& edges = span_self_edges_[idx];
    if (edges.empty()) {
        return;
    }
    DurationNs clamped_total = new_total_ns < 0 ? 0 : new_total_ns;
    if (edges.size() == 1) {
        weights[edges[0].first][edges[0].second] = clamped_total;
        return;
    }

    DurationNs old_total = 0;
    for (const auto& [u, ei] : edges) {
        old_total += weights[u][ei];
    }
    if (old_total == 0) {
        for (const auto& [u, ei] : edges) {
            weights[u][ei] = 0;
        }
        weights[edges.back().first][edges.back().second] = clamped_total;
        return;
    }

    struct Share {
        std::size_t pos;
        DurationNs floor_val;
        double remainder;
    };
    std::vector<Share> shares;
    shares.reserve(edges.size());
    DurationNs assigned = 0;
    const double scale = static_cast<double>(clamped_total) / static_cast<double>(old_total);

    for (std::size_t k = 0; k < edges.size(); ++k) {
        DurationNs cur = weights[edges[k].first][edges[k].second];
        if (cur == 0) {
            weights[edges[k].first][edges[k].second] = 0;
            continue;
        }
        double exact = static_cast<double>(cur) * scale;
        double fl = std::floor(exact);
        DurationNs fv = static_cast<DurationNs>(fl);
        shares.push_back(Share{k, fv, exact - fl});
        assigned += fv;
    }

    DurationNs rem = clamped_total - assigned;
    if (rem > 0 && !shares.empty()) {
        std::sort(shares.begin(), shares.end(), [](const Share& a, const Share& b) {
            if (a.remainder != b.remainder) {
                return a.remainder > b.remainder;
            }
            return a.pos < b.pos;
        });
        for (std::size_t i = 0; i < shares.size() && rem > 0; ++i) {
            ++shares[i].floor_val;
            --rem;
        }
    }
    for (const auto& sh : shares) {
        const auto& [u, ei] = edges[sh.pos];
        weights[u][ei] = sh.floor_val;
    }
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
        st.self_time_ns = span_self_time(i, override_weights);
        st.depth = span_depth_[i];
        st.is_leaf = span_is_leaf_[i];
        st.skew_adjusted = span_skew_adjusted_[i];

        int u = span_start_[i];
        int v = span_end_[i];
        if (st.is_leaf) {
            DurationNs dur = st.self_time_ns;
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
            DurationNs orig_self = res.span_timings[idx].self_time_ns;
            if (orig_self == 0) {
                continue;
            }
            const bool is_leaf = span_is_leaf_[idx];
            const EdgeKind target_kind = is_leaf ? EdgeKind::SpanDuration : EdgeKind::SelfGap;

            std::fill(mod_earliest.begin(), mod_earliest.end(), 0);
            for (int u : topo_) {
                for (std::size_t ei = 0; ei < adj_[u].size(); ++ei) {
                    const auto& e = adj_[u][ei];
                    DurationNs w = weight_of(u, ei);
                    if (e.span_index == idx && e.kind == target_kind) {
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

            if (max_saving < orig_self) {
                std::fill(mod_latest.begin(), mod_latest.end(), new_total);
                for (auto it = topo_.rbegin(); it != topo_.rend(); ++it) {
                    int u = *it;
                    for (std::size_t ei = 0; ei < adj_[u].size(); ++ei) {
                        const auto& e = adj_[u][ei];
                        DurationNs w = weight_of(u, ei);
                        if (e.span_index == idx && e.kind == target_kind) {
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
                    DurationNs jdur = res.span_timings[j].self_time_ns;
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
