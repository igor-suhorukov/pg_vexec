// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
// Exact k-nearest neighbors and Boruvka on a complete or bipartite block.
// No PostgreSQL calls that can longjmp while C++ objects own storage.
#include "hdbscan.h"
#include "distance.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace {
namespace engine = duckdb_hdbscan;
constexpr float inf = std::numeric_limits<float>::infinity();

struct Node {
    int first, last, left = -1, right = -1;
    int component = -1, minimum;
    float core = 0;
};

// All algorithms use the global (weight, smaller vertex, larger vertex)
// order, even when the two cells were packed in a different order.
struct Edge {
    float weight = inf;
    int a = -1, b = -1;
};

class Search {
    const int *ids;
    const float *points;
    int n, dim, split;
    double alpha;
    engine::Metric metric;
    engine::DistFn distance;
    std::vector<int> order, parent, sizes;
    std::vector<Node> nodes;
    std::vector<float> boxes, projection;
    int first, second;
    int64_t &evaluations;
    unsigned visited = 0;

    void poll() {
        if ((++visited & 1023) == 0 && vxc_cancel_pending())
            throw std::runtime_error("cancelled");
    }

    const float *point(int i) const { return points + size_t(i) * dim; }

    int build(int lo, int hi) {
        int t = int(nodes.size());
        nodes.push_back({lo, hi, -1, -1, -1, ids[order[lo]], 0});
        boxes.resize(boxes.size() + 2 * size_t(dim));
        float *low = boxes.data() + 2 * size_t(t) * dim;
        float *high = low + dim;
        std::copy_n(point(order[lo]), dim, low);
        std::copy_n(low, dim, high);
        for (int k = lo + 1; k < hi; ++k) {
            poll();
            nodes[t].minimum = std::min(nodes[t].minimum, ids[order[k]]);
            auto x = point(order[k]);
            for (int j = 0; j < dim; ++j) {
                low[j] = std::min(low[j], x[j]);
                high[j] = std::max(high[j], x[j]);
            }
        }
        if (hi - lo > 12) {
            int axis = 0, mid = lo + (hi - lo) / 2;
            for (int j = 1; j < dim; ++j)
                if (high[j] - low[j] > high[axis] - low[axis]) axis = j;
            std::nth_element(order.begin() + lo, order.begin() + mid, order.begin() + hi,
                [&](int a, int b) {
                    return std::tie(point(a)[axis], ids[a]) < std::tie(point(b)[axis], ids[b]);
                });
            // Recursion can reallocate both vectors.
            int left = build(lo, mid), right = build(mid, hi);
            nodes[t].left = left;
            nodes[t].right = right;
        }
        return t;
    }

    // Evaluate the closest point of the box using exactly the same FP32
    // reduction as a real point. Coordinate clipping is monotone for
    // Euclidean, squared Euclidean and Manhattan distances.
    float lower(int i, int t) {
        const float *low = boxes.data() + 2 * size_t(t) * dim;
        auto x = point(i);
        for (int j = 0; j < dim; ++j)
            projection[j] = std::clamp(x[j], low[j], low[dim + j]);
        return distance(x, projection.data(), dim);
    }

    // Negated distances turn a farthest search into a nearest search.
    float bound(int i, int t, bool farthest) {
        if (!farthest) return lower(i, t);
        const float *low = boxes.data() + 2 * size_t(t) * dim;
        auto x = point(i);
        for (int j = 0; j < dim; ++j)
            projection[j] = std::abs(x[j] - low[j]) > std::abs(x[j] - low[dim + j])
                ? low[j] : low[dim + j];
        return -distance(x, projection.data(), dim);
    }

    float measure(int i, int j) {
        ++evaluations;
        float d = distance(point(i), point(j), dim);
        if (!std::isfinite(d) || d < 0)
            throw std::runtime_error("invalid HDBSCAN distance");
        return d;
    }

    int root(int i) const { return i < split ? second : first; }

    void nearest(int i, int t, float *heap, int k, bool farthest) {
        poll();
        const Node &node = nodes[t];
        if (node.left < 0) {
            for (int p = node.first; p < node.last; ++p) {
                int j = order[p];
                if (i == j) continue;
                float d = measure(i, j);
                if (farthest) d = -d;
                if (d < heap[0]) {
                    std::pop_heap(heap, heap + k);
                    heap[k - 1] = d;
                    std::push_heap(heap, heap + k);
                }
            }
            return;
        }
        int a = node.left, b = node.right;
        float x = bound(i, a, farthest), y = bound(i, b, farthest);
        if (x > y) { std::swap(a, b); std::swap(x, y); }
        if (x < heap[0]) nearest(i, a, heap, k, farthest);
        if (y < heap[0]) nearest(i, b, heap, k, farthest);
    }

    int find(int x) {
        while (x != parent[x]) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    }

    void summarize(const float *core) {
        // Children appear after their parent in the array.
        for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
            poll();
            Node &node = *it;
            if (node.left >= 0) {
                auto &a = nodes[node.left], &b = nodes[node.right];
                node.component = a.component == b.component ? a.component : -1;
                node.core = std::min(a.core, b.core);
            } else {
                node.component = find(order[node.first]);
                node.core = inf;
                for (int p = node.first; p < node.last; ++p) {
                    int j = order[p];
                    if (node.component != find(j)) node.component = -1;
                    node.core = std::min(node.core, core[j]);
                }
            }
        }
    }

    float weight(float raw, float a, float b) const {
        return std::max({a, b, float(double(raw) / alpha)});
    }

    auto key(float w, int u, int v) const {
        return std::make_tuple(w, std::min(u, v), std::max(u, v));
    }

    bool improves(const Edge &e, float w, int i, int v) const {
        return e.a < 0 || key(w, ids[i], v) < key(e.weight, ids[e.a], ids[e.b]);
    }

    void outgoing(int i, int t, int component, const float *core, Edge &best) {
        poll();
        const Node &node = nodes[t];
        if (node.component == component) return;
        if (node.left < 0) {
            for (int p = node.first; p < node.last; ++p) {
                int j = order[p];
                if (find(j) == component ||
                    !improves(best, std::max(core[i], core[j]), i, ids[j])) continue;
                float d = weight(measure(i, j), core[i], core[j]);
                if (improves(best, d, i, ids[j])) best = {d, i, j};
            }
            return;
        }
        int a = node.left, b = node.right;
        float x = weight(lower(i, a), core[i], nodes[a].core);
        float y = weight(lower(i, b), core[i], nodes[b].core);
        if (x > y) { std::swap(a, b); std::swap(x, y); }
        if (improves(best, x, i, nodes[a].minimum)) outgoing(i, a, component, core, best);
        if (improves(best, y, i, nodes[b].minimum)) outgoing(i, b, component, core, best);
    }

public:
    Search(const int *ids, const float *points, int n, int dim, int split,
           const VxcOptions &opts, int64_t &evaluations)
        : ids(ids), points(points), n(n), dim(dim), split(split), alpha(opts.alpha),
          metric(engine::ParseMetric(opts.metric)), distance(engine::ResolveDist(metric)),
          order(n), parent(n), sizes(n, 1), projection(dim), evaluations(evaluations) {
        if (metric == engine::Metric::Cosine)
            throw std::invalid_argument("distributed HDBSCAN supports euclidean, sqeuclidean and l1");
        std::iota(order.begin(), order.end(), 0);
        std::iota(parent.begin(), parent.end(), 0);
        first = build(0, split ? split : n);
        second = split ? build(split, n) : first;
    }

    void neighbors(int k, bool farthest, float *out, bool only_core) {
        std::vector<float> scratch(k);
        for (int i = 0; i < n; ++i) {
            float *heap = only_core ? scratch.data() : out + size_t(i) * k;
            std::fill_n(heap, k, inf);
            nearest(i, root(i), heap, k, farthest);
            if (only_core) out[i] = farthest ? -heap[0] : heap[0];
            else std::sort_heap(heap, heap + k);
        }
    }

    std::vector<VxcEdge> tree(const float *core) {
        std::vector<Edge> best(n);
        std::vector<VxcEdge> result;
        result.reserve(n - 1);
        while (int(result.size()) < n - 1) {
            size_t start = result.size();
            summarize(core);
            std::fill(best.begin(), best.end(), Edge{});
            for (int i = 0; i < n; ++i) {
                int c = find(i);
                outgoing(i, root(i), c, core, best[c]);
            }
            for (const auto &e : best) {
                if (e.a < 0) continue;
                int a = find(e.a), b = find(e.b);
                if (a == b) continue;
                if (!std::isfinite(e.weight)) throw std::overflow_error("reachability overflow");
                if (sizes[a] < sizes[b]) std::swap(a, b);
                parent[b] = a;
                sizes[a] += sizes[b];
                result.push_back({std::min(e.a, e.b), std::max(e.a, e.b), e.weight});
            }
            if (result.size() == start) throw std::runtime_error("disconnected HDBSCAN block");
        }
        return result;
    }
};
} // namespace

extern "C" void
vxc_search_block(VxcTask task, const int *ids, const float *points, const float *core,
                 int n, int dim, int split, const VxcOptions *opts, int *edges,
                 float *weights, int64_t *evaluations, char *error, size_t size)
{
    error[0] = '\0';
    try {
        Search search(ids, points, n, dim, split, *opts, *evaluations);
        if (task == VXC_NEIGHBORS || task == VXC_FARTHEST) {
            search.neighbors(std::min(n - 1, opts->samples),
                             task == VXC_FARTHEST, weights, false);
        } else if (task == VXC_LOCAL) {
            std::vector<float> local(n);
            std::vector<int64_t> labels(n);
            if (n > 1) {
                int k = std::min(n - 1, opts->samples);
                search.neighbors(std::min(k, n - k), k > n - k, local.data(), true);
            }
            auto tree = search.tree(local.data());
            vxc_label_tree(tree.data(), n, opts, labels.data(), weights, error, size);
            if (!error[0]) std::copy(labels.begin(), labels.end(), edges);
        } else {
            auto tree = search.tree(core);
            for (size_t i = 0; i < tree.size(); ++i) {
                edges[i * 2] = ids[tree[i].u];
                edges[i * 2 + 1] = ids[tree[i].v];
                weights[i] = tree[i].weight;
            }
        }
    } catch (const std::exception &e) {
        std::snprintf(error, size, "%s", e.what());
    }
}
