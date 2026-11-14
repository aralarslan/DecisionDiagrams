/**
 * @file graphrel_checks.test.cpp
 * @brief Brute-force fuzzing, precondition, I/O and paper-reproduction tests
 *
 * - graphrel_fuzz_test:          LBL and BDD vs exhaustive enumeration on
 *                                random small graphs, several input modes
 *                                and orderings.
 * - graphrel_preconditions_test: invalid graphs / orderings are rejected,
 *                                |K| = 1 semantics, regressions from the
 *                                libgraphrel audit.
 * - graphrel_io_test:            strict parsing and exact round-trips.
 * - graphrel_paper_test:         values from Wu & Sun (2024) Table 2, the
 *                                ordering quality guard and frontier limits.
 */

#include <boost/test/unit_test.hpp>
#include <boost/test/tools/floating_point_comparison.hpp>

#include <teddy/graphrel/graphrel.hpp>
#include "frontier/layer_engine.hpp"
#include "lbl/lbl_detail.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace teddy::graphrel;

// ── helpers ──────────────────────────────────────────────────────────────────

/// Exact K-terminal reliability by enumerating all 2^(V+E) states.
double brute_force(const graph& g) {
    const std::size_t V = g.num_vertices(), E = g.edges().size();
    double total = 0.0;
    std::vector<std::size_t> parent(V);
    for (std::uint64_t m = 0; m < (std::uint64_t{1} << (V + E)); ++m) {
        double p = 1.0;
        for (std::size_t i = 0; i < V; ++i)
            p *= (m >> i & 1) ? g.vertex_probs()[i] : 1.0 - g.vertex_probs()[i];
        for (std::size_t j = 0; j < E; ++j)
            p *= (m >> (V + j) & 1) ? g.edges()[j].prob : 1.0 - g.edges()[j].prob;
        if (p == 0.0)
            continue;
        bool ok = true;
        for (std::size_t t : g.terminals())
            ok = ok && (m >> t & 1);
        if (!ok)
            continue;
        std::iota(parent.begin(), parent.end(), std::size_t{0});
        auto find = [&](std::size_t x) {
            while (parent[x] != x) x = parent[x] = parent[parent[x]];
            return x;
        };
        for (std::size_t j = 0; j < E; ++j) {
            const edge& e = g.edges()[j];
            if ((m >> (V + j) & 1) && (m >> e.from & 1) && (m >> e.to & 1))
                parent[find(e.from)] = find(e.to);
        }
        const std::size_t root = find(g.terminals().front());
        for (std::size_t t : g.terminals())
            ok = ok && find(t) == root;
        if (ok)
            total += p;
    }
    return total;
}

double bdd_reliability(const graph& g) {
    auto d = build_diagram(g);
    return d.manager.calculate_probability(d.probs, d.diagram);
}

std::string dump(const graph& g) {
    std::ostringstream os;
    write_graph(os, g);
    return os.str();
}

enum class fuzz_mode {
    paper,          ///< Wu & Sun assumptions: connected simple graph, |K| >= 2, p in (0,1)
    paper_perfect,  ///< as paper, but some edges have p = 1
    any_k2,         ///< anything (disconnected, loops, multi-edges, p in {0,1}), |K| >= 2
    any             ///< anything, including |K| = 1
};

graph random_graph(std::mt19937_64& rng, fuzz_mode mode) {
    const bool paper = mode == fuzz_mode::paper || mode == fuzz_mode::paper_perfect;
    auto rand_p = [&] { return 0.1 + 0.8 * static_cast<double>(rng() % 1000) / 1000.0; };
    auto pick = [&] { const double ps[] = {0.0, 0.3, 0.5, 0.9, 1.0}; return ps[rng() % 5]; };

    const std::size_t V = paper ? 3 + rng() % 5 : 2 + rng() % 6;
    std::size_t E = 1 + rng() % 9;
    std::vector<std::pair<std::size_t, std::size_t>> ends;
    if (paper) {
        for (std::size_t v = 1; v < V; ++v)
            ends.emplace_back(rng() % v, v);  // spanning tree: connected
        E = std::min(std::max(E, V - 1), V * (V - 1) / 2);
        while (ends.size() < E) {
            std::size_t a = rng() % V, b = rng() % V;
            if (a == b) continue;
            if (a > b) std::swap(a, b);
            if (std::find(ends.begin(), ends.end(), std::make_pair(a, b)) == ends.end())
                ends.emplace_back(a, b);
        }
    } else {
        for (std::size_t j = 0; j < E; ++j)
            ends.emplace_back(rng() % V, rng() % V);
    }

    graph g(V, ends.size());
    const bool perfect_edges = mode == fuzz_mode::paper_perfect ||
                               (!paper && rng() % 3 == 0);
    for (auto [a, b] : ends)
        g.add_edge(a, b, perfect_edges && rng() % 2 ? 1.0 : rand_p());
    if (paper || rng() % 2)
        for (std::size_t v = 0; v < V; ++v)
            g.set_vertex_prob(v, paper ? rand_p() : (rng() % 3 ? pick() : 1.0));

    const std::size_t min_k = mode == fuzz_mode::any ? 1 : 2;
    const std::size_t k = min_k + rng() % std::min<std::size_t>(V - min_k + 1, 3);
    std::vector<std::size_t> ids(V);
    std::iota(ids.begin(), ids.end(), std::size_t{0});
    std::shuffle(ids.begin(), ids.end(), rng);
    g.set_terminals({ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(k)});
    return g;
}

/// Random ordering that respects vertex priority but is otherwise arbitrary.
std::vector<variable> random_vertex_priority_ordering(const graph& g, std::mt19937_64& rng) {
    std::vector<std::size_t> verts(g.num_vertices());
    std::iota(verts.begin(), verts.end(), std::size_t{0});
    std::shuffle(verts.begin(), verts.end(), rng);
    std::vector<char> placed(g.num_vertices(), 0), done(g.edges().size(), 0);
    std::vector<std::size_t> ready;
    std::vector<variable> ord;
    std::size_t next = 0;
    while (ord.size() < g.num_vertices() + g.edges().size()) {
        if (next < verts.size() && (ready.empty() || rng() % 2)) {
            const std::size_t v = verts[next++];
            placed[v] = 1;
            ord.emplace_back(variable_type::vertex, v);
            for (std::size_t e = 0; e < g.edges().size(); ++e)
                if (!done[e] && placed[g.edges()[e].from] && placed[g.edges()[e].to]) {
                    done[e] = 1;
                    ready.push_back(e);
                }
        } else {
            const std::size_t i = rng() % ready.size();
            ord.emplace_back(variable_type::edge, ready[i]);
            ready.erase(ready.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    return ord;
}

graph mesh(std::size_t rows, std::size_t cols, double p) {
    graph g(rows * cols, rows * (cols - 1) + cols * (rows - 1));
    for (std::size_t i = 0; i < rows; ++i)
        for (std::size_t j = 0; j < cols; ++j) {
            if (j + 1 < cols) g.add_edge(i * cols + j, i * cols + j + 1, p);
            if (i + 1 < rows) g.add_edge(i * cols + j, (i + 1) * cols + j, p);
        }
    g.set_all_vertex_probs(p);
    g.set_terminals({0, rows * cols - 1});
    return g;
}

graph complete(std::size_t n, double p) {
    graph g(n, n * (n - 1) / 2);
    for (std::size_t a = 0; a < n; ++a)
        for (std::size_t b = a + 1; b < n; ++b)
            g.add_edge(a, b, p);
    g.set_all_vertex_probs(p);
    g.set_terminals({0, n - 1});
    return g;
}

constexpr double exact_tol = 1e-9;

/// Layer-by-layer run with explicit settings (empty ordering = default).
reliability_result run_lbl(const graph& g, std::vector<variable> ordering = {},
                           unsigned threads = 1, double prune_threshold = 0.0,
                           detail::parallel_grain grain = {}) {
    reliability_options options;
    options.ordering = std::move(ordering);
    options.threads = threads;
    options.prune_threshold = prune_threshold;
    return detail::analyze_reliability(g, options, grain);
}

double reliability_with(const graph& g, std::vector<variable> ordering) {
    return run_lbl(g, std::move(ordering)).reliability;
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════

BOOST_AUTO_TEST_SUITE(graphrel_fuzz_test)

namespace {

void run_fuzz(fuzz_mode mode, int iterations, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    int lbl_bad = 0, bdd_bad = 0, bfs_bad = 0, dfs_bad = 0, random_bad = 0;
    for (int it = 0; it < iterations; ++it) {
        const graph g = random_graph(rng, mode);
        const double exact = brute_force(g);
        auto off = [&](double r) { return std::fabs(r - exact) > exact_tol; };

        const double lbl = calculate_reliability(g);  // default: cutwidth ordering
        const double bdd = bdd_reliability(g);
        const double bfs = reliability_with(
            g, generate_variable_ordering(g, ordering_strategy::bfs));
        const double dfs = reliability_with(
            g, generate_variable_ordering(g, ordering_strategy::dfs));
        const double rnd = reliability_with(g, random_vertex_priority_ordering(g, rng));

        lbl_bad += off(lbl);
        bdd_bad += off(bdd);
        bfs_bad += off(bfs);
        dfs_bad += off(dfs);
        random_bad += off(rnd);
        if (off(lbl) || off(bdd) || off(bfs) || off(dfs) || off(rnd)) {
            BOOST_TEST_MESSAGE("mismatch at iteration " << it << ": exact=" << exact
                               << " lbl=" << lbl << " bdd=" << bdd << " bfs=" << bfs
                               << " dfs=" << dfs << " random=" << rnd << "\n" << dump(g));
        }
    }
    BOOST_TEST(lbl_bad == 0);
    BOOST_TEST(bdd_bad == 0);
    BOOST_TEST(bfs_bad == 0);
    BOOST_TEST(dfs_bad == 0);
    BOOST_TEST(random_bad == 0);
}

} // namespace

BOOST_AUTO_TEST_CASE(fuzz_paper_assumptions)       { run_fuzz(fuzz_mode::paper, 1500, 1); }
BOOST_AUTO_TEST_CASE(fuzz_paper_with_perfect_edges) { run_fuzz(fuzz_mode::paper_perfect, 1500, 2); }
BOOST_AUTO_TEST_CASE(fuzz_anything_k2)              { run_fuzz(fuzz_mode::any_k2, 1500, 3); }
BOOST_AUTO_TEST_CASE(fuzz_anything)                 { run_fuzz(fuzz_mode::any, 1500, 4); }

// Parallel expansion. A tiny grain sends almost every layer through the
// threaded path (rounds, shard merges, order rebuild). For every thread count
// the result, and with pruning the dropped probability, must be bit-identical
// to the serial run with the same grain, and the result must match brute force.
BOOST_AUTO_TEST_CASE(fuzz_parallel_is_deterministic) {
    std::mt19937_64 rng(6);
    int wrong = 0, differs = 0;
    for (int it = 0; it < 600; ++it) {
        const graph g = random_graph(rng, fuzz_mode::any_k2);
        const double exact = brute_force(g);
        for (double threshold : {0.0, 0.01}) {
            double serial = 0.0, serial_dropped = 0.0;
            for (unsigned threads : {1u, 2u, 3u, 4u}) {
                const reliability_result res = run_lbl(g, {}, threads, threshold, {1, 1});
                const double r = res.reliability;
                if (threads == 1) {
                    serial = r;
                    serial_dropped = res.upper_bound;
                } else {
                    differs += r != serial || res.upper_bound != serial_dropped;
                }
                if (threshold == 0.0)
                    wrong += std::fabs(r - exact) > exact_tol;
            }
        }
    }
    BOOST_TEST(wrong == 0);
    BOOST_TEST(differs == 0);
}

// The engine's diagram links (child positions in the next layer) are the same
// for every thread count: a one-state grain sends every layer through the
// parallel path, including the link resolution after the order rebuild.
BOOST_AUTO_TEST_CASE(engine_links_are_thread_independent) {
    std::mt19937_64 rng(11);
    int differs = 0;
    auto run = [] (detail::frontier_plan const& plan, unsigned threads) {
        detail::engine_options o;
        o.threads = threads;
        o.keep_all_branches = true;
        o.block_size = 1;
        o.min_parallel_layer = 1;
        std::vector<std::vector<detail::state_links>> links;
        detail::layer_engine(plan, o).run([] (std::size_t) { return 1.0; }, &links);
        return links;
    };
    auto same = [] (auto const& a, auto const& b) {
        if (a.size() != b.size()) return false;
        for (std::size_t l = 0; l < a.size(); ++l) {
            if (a[l].size() != b[l].size()) return false;
            for (std::size_t i = 0; i < a[l].size(); ++i)
                if (a[l][i].low != b[l][i].low || a[l][i].high != b[l][i].high) return false;
        }
        return true;
    };
    for (int it = 0; it < 300; ++it) {
        const graph g = random_graph(rng, fuzz_mode::any_k2);
        const auto ord = generate_variable_ordering(g);
        const detail::frontier_plan plan(g, ord, g.all_vertices_perfect());
        const auto serial = run(plan, 1);
        for (unsigned threads : {2u, 3u, 4u})
            differs += !same(serial, run(plan, threads));
    }
    const graph m = mesh(6, 6, 0.9);
    const detail::frontier_plan plan(m, generate_variable_ordering(m), false);
    differs += !same(run(plan, 1), run(plan, 4));
    BOOST_TEST(differs == 0);
}

// Same on layers of thousands of states (many rounds per layer), and with the
// default grain, where only the large layers run in parallel.
BOOST_AUTO_TEST_CASE(parallel_large_layers_are_deterministic) {
    for (const graph& g : {complete(10, 0.9), mesh(7, 7, 0.9)}) {
        for (std::size_t block : {std::size_t{7}, std::size_t{4096}}) {
            double serial = 0.0;
            std::size_t serial_states = 0;
            for (unsigned threads : {1u, 2u, 4u}) {
                const detail::parallel_grain grain =
                    block != 4096 ? detail::parallel_grain{block, 1} : detail::parallel_grain{};
                const reliability_result res = run_lbl(g, {}, threads, 0.0, grain);
                const double r = res.reliability;
                if (threads == 1) {
                    serial = r;
                    serial_states = res.statistics.total_states;
                } else {
                    BOOST_TEST(r == serial); // bit-identical
                    BOOST_TEST(res.statistics.total_states == serial_states);
                }
            }
        }
    }
    const graph k10 = complete(10, 0.9);
    BOOST_TEST(run_lbl(k10, {}, 0).reliability == calculate_reliability(k10));

    // The diagram does not depend on the threads of its forward pass.
    for (const graph& g : {mesh(6, 6, 0.9), complete(8, 0.9)}) {
        diagram_options serial, parallel;
        parallel.threads = 4;
        reliability_diagram a = build_diagram(g, serial);
        reliability_diagram b = build_diagram(g, parallel);
        BOOST_TEST(a.manager.get_node_count(a.diagram) == b.manager.get_node_count(b.diagram));
        BOOST_TEST(a.manager.calculate_probability(a.probs, a.diagram) ==
                   b.manager.calculate_probability(b.probs, b.diagram));
    }
}

BOOST_AUTO_TEST_SUITE_END()

// ═════════════════════════════════════════════════════════════════════════════

BOOST_AUTO_TEST_SUITE(graphrel_preconditions_test)

BOOST_AUTO_TEST_CASE(perfect_edges_through_failed_vertex) {
    // Audit 1.1: BDD contracted p=1 edges incident to a failed vertex.
    graph g(3, 3);
    g.set_vertex_prob(1, 0.5);
    g.add_edge(0, 1, 1.0);
    g.add_edge(1, 2, 1.0);
    g.add_edge(0, 2, 0.5);
    g.set_terminals({0, 2});
    BOOST_TEST(calculate_reliability(g) == 0.75, boost::test_tools::tolerance(1e-12));
    BOOST_TEST(bdd_reliability(g) == 0.75, boost::test_tools::tolerance(1e-12));
}

BOOST_AUTO_TEST_CASE(single_terminal_is_its_own_reliability) {
    // Audit 1.2: |K| = 1 gives R = p(terminal) on both paths.
    graph g(2, 1);
    g.set_vertex_prob(0, 0.3);
    g.add_edge(0, 1, 0.5);
    g.set_terminals({0});
    BOOST_TEST(calculate_reliability(g) == 0.3, boost::test_tools::tolerance(1e-12));
    BOOST_TEST(bdd_reliability(g) == 0.3, boost::test_tools::tolerance(1e-12));
    // Any valid ordering, even one that does not start at the terminal.
    std::vector<variable> ord{{variable_type::vertex, 1}, {variable_type::vertex, 0},
                              {variable_type::edge, 0}};
    BOOST_TEST(reliability_with(g, ord) == 0.3, boost::test_tools::tolerance(1e-12));
}

// The layer engine keeps a reference to its plan: a temporary must not bind.
static_assert(!std::is_constructible_v<detail::layer_engine, detail::frontier_plan&&,
                                       const detail::engine_options&>);
static_assert(std::is_constructible_v<detail::layer_engine, const detail::frontier_plan&,
                                      const detail::engine_options&>);

BOOST_AUTO_TEST_CASE(diagram_accessors_are_checked) {
    graph g(2, 1);
    g.add_edge(0, 1, 0.5);
    g.set_terminals({0, 1});
    const reliability_diagram d = build_diagram(g);
    BOOST_TEST(d.edge_var(0) >= 0);
    BOOST_TEST(d.vertex_var(0) == -1); // all vertices perfect: no vertex variables
    BOOST_CHECK_THROW(d.edge_var(1), std::out_of_range);
    BOOST_CHECK_THROW(d.vertex_var(2), std::out_of_range);
    BOOST_CHECK_THROW(d.edge_change(5, 0, 1), std::out_of_range);
}

BOOST_AUTO_TEST_CASE(edge_and_graph_helpers) {
    graph g(3, 4);
    g.add_edge(0, 1, 0.5);
    g.add_edge(1, 1, 0.5); // self-loop
    g.add_edge(1, 2, 0.5);
    g.add_edge(0, 1, 0.5); // parallel edge
    BOOST_TEST(g.edges()[0].other(0) == 1u);
    BOOST_TEST(g.edges()[0].other(1) == 0u);
    BOOST_TEST(g.edges()[1].other(1) == 1u);
    BOOST_TEST(g.edges()[1].is_loop());
    BOOST_TEST(!g.edges()[2].is_loop());
    BOOST_TEST((g.loop_free_degrees() == std::vector<std::size_t>{2, 3, 1}));
    BOOST_TEST(g.all_vertices_perfect());
    g.set_vertex_prob(2, 0.99);
    BOOST_TEST(!g.all_vertices_perfect());
}

// The one-argument ordering uses the library default, cut-width.
BOOST_AUTO_TEST_CASE(default_ordering_is_cutwidth) {
    const graph g = mesh(4, 12, 0.9);
    const auto by_default = generate_variable_ordering(g);
    const auto cutwidth = generate_variable_ordering(g, ordering_strategy::cutwidth);
    BOOST_TEST(by_default.size() == cutwidth.size());
    bool same = true;
    for (std::size_t i = 0; i < cutwidth.size(); ++i)
        same = same && by_default[i].type == cutwidth[i].type && by_default[i].id == cutwidth[i].id;
    BOOST_TEST(same);
}

BOOST_AUTO_TEST_CASE(terminals_are_normalised) {
    // Audit 1.3: unsorted terminals used to give 0.855 instead of 0.405. The
    // terminal set can no longer be stored unsorted: set_terminals() sorts
    // and de-duplicates it.
    graph g(3, 2);
    g.set_vertex_prob(0, 0.5);
    g.add_edge(0, 1, 0.9);
    g.add_edge(1, 2, 0.9);
    g.set_terminals({2, 0, 2});
    BOOST_TEST((g.terminals() == std::vector<std::size_t>{0, 2}));
    BOOST_TEST(g.is_terminal(2));
    BOOST_TEST(!g.is_terminal(1));
    BOOST_TEST(calculate_reliability(g) == 0.405, boost::test_tools::tolerance(1e-12));
    BOOST_TEST(bdd_reliability(g) == 0.405, boost::test_tools::tolerance(1e-12));
}

BOOST_AUTO_TEST_CASE(empty_terminals_rejected) {
    graph g(2, 1);
    g.add_edge(0, 1, 0.9);
    BOOST_TEST(!g.has_terminals());
    BOOST_CHECK_THROW(calculate_reliability(g), std::invalid_argument);
    BOOST_CHECK_THROW(build_diagram(g), std::invalid_argument);
    BOOST_CHECK_THROW(g.set_terminals({}), std::invalid_argument);
    BOOST_CHECK_THROW(g.set_terminals({5}), std::out_of_range);
}

// Invalid probabilities and indices are rejected when they are set, so a
// graph cannot hold them (audit A3: they used to be caught, if at all, only
// when the algorithms validated the graph).
BOOST_AUTO_TEST_CASE(invalid_values_rejected_on_entry) {
    graph g(2, 1);
    BOOST_CHECK_THROW(g.add_edge(0, 1, std::nan("")), std::invalid_argument);
    BOOST_CHECK_THROW(g.add_edge(0, 1, 1.5), std::invalid_argument);
    BOOST_CHECK_THROW(g.add_edge(0, 2, 0.5), std::out_of_range);
    g.add_edge(0, 1, 0.5);
    BOOST_CHECK_THROW(g.set_vertex_prob(0, std::nan("")), std::invalid_argument);
    BOOST_CHECK_THROW(g.set_vertex_prob(0, -0.1), std::invalid_argument);
    BOOST_CHECK_THROW(g.set_vertex_prob(2, 0.5), std::out_of_range);
    BOOST_CHECK_THROW(g.set_all_vertex_probs(2.0), std::invalid_argument);
    BOOST_CHECK_THROW(g.set_edge_prob(0, std::nan("")), std::invalid_argument);
    BOOST_CHECK_THROW(g.set_edge_prob(1, 0.5), std::out_of_range);
    BOOST_CHECK_THROW(g.get_incident_edges(2), std::out_of_range);
    BOOST_CHECK_THROW(graph(graph::max_vertices + 1), std::length_error);
    // Nothing above changed the graph.
    BOOST_TEST(g.num_edges() == 1u);
    BOOST_TEST(g.vertex_probs()[0] == 1.0);
    BOOST_TEST(g.edges()[0].prob == 0.5);

    g.set_edge_prob(0, 0.25);
    g.set_all_vertex_probs(0.5);
    g.set_terminals({0, 1});
    BOOST_TEST(g.has_terminals());
    BOOST_TEST(calculate_reliability(g) == 0.0625, boost::test_tools::tolerance(1e-12));
}

// graph(n, m): m only reserves space; any number of edges may be added.
BOOST_AUTO_TEST_CASE(expected_edge_count_is_a_hint) {
    graph g(3, 0);
    g.add_edge(0, 1, 0.9);
    g.add_edge(1, 2, 0.9);
    g.set_terminals({0, 2});
    BOOST_TEST(g.num_edges() == 2u);
    BOOST_TEST(calculate_reliability(g) == 0.81, boost::test_tools::tolerance(1e-12));
}

BOOST_AUTO_TEST_CASE(invalid_orderings_rejected) {
    // Audit 1.4: these used to return 0.81 and 0.0 instead of 0.405.
    graph g(3, 2);
    g.set_vertex_prob(1, 0.5);
    g.add_edge(0, 1, 0.9);
    g.add_edge(1, 2, 0.9);
    g.set_terminals({0, 2});
    using vt = variable_type;

    std::vector<variable> edges_first{{vt::edge, 0}, {vt::edge, 1}, {vt::vertex, 0},
                                      {vt::vertex, 1}, {vt::vertex, 2}};
    std::vector<variable> missing{{vt::vertex, 0}, {vt::edge, 0}};
    std::vector<variable> duplicate{{vt::vertex, 0}, {vt::vertex, 1}, {vt::vertex, 1},
                                    {vt::edge, 0}, {vt::edge, 1}};
    std::vector<variable> out_of_range{{vt::vertex, 0}, {vt::vertex, 1}, {vt::vertex, 7},
                                       {vt::edge, 0}, {vt::edge, 1}};
    BOOST_CHECK_THROW(reliability_with(g, edges_first), std::invalid_argument);
    BOOST_CHECK_THROW(reliability_with(g, missing), std::invalid_argument);
    BOOST_CHECK_THROW(reliability_with(g, duplicate), std::invalid_argument);
    BOOST_CHECK_THROW(reliability_with(g, out_of_range), std::invalid_argument);

    std::vector<variable> ok{{vt::vertex, 2}, {vt::vertex, 1}, {vt::edge, 1},
                             {vt::vertex, 0}, {vt::edge, 0}};
    BOOST_TEST(reliability_with(g, ok) == 0.405, boost::test_tools::tolerance(1e-12));
}

BOOST_AUTO_TEST_CASE(small_unreliability_is_exact) {
    // Audit 1.5: the 1e-15 cutoff gave a 1.2e-6 relative error in 1-R here.
    const graph g = [] {
        graph m = mesh(5, 5, 0.9999);
        m.set_all_vertex_probs(1.0);
        return m;
    }();
    const double u_lbl = 1.0 - calculate_reliability(g);
    const double u_bdd = 1.0 - bdd_reliability(g);
    BOOST_TEST(std::fabs(u_lbl - u_bdd) / u_bdd < 1e-7);
}

BOOST_AUTO_TEST_SUITE_END()

// ═════════════════════════════════════════════════════════════════════════════

BOOST_AUTO_TEST_SUITE(graphrel_io_test)

namespace {
graph parse(const std::string& text) {
    std::istringstream in(text);
    return read_graph(in);
}
} // namespace

BOOST_AUTO_TEST_CASE(valid_file_parses) {
    graph g = parse("c comment\n"
                    "p reliability 3 2 0.9 0.8\n"
                    "t 2 0\n"
                    "e 0 1\n"
                    "e 1 2 0.5\n"
                    "v 1 0.7\n");
    BOOST_TEST(g.num_vertices() == 3u);
    BOOST_TEST(g.edges()[0].prob == 0.9);
    BOOST_TEST(g.edges()[1].prob == 0.5);
    BOOST_TEST(g.vertex_probs()[0] == 0.8);
    BOOST_TEST(g.vertex_probs()[1] == 0.7);
    BOOST_TEST((g.terminals() == std::vector<std::size_t>{0, 2}));
}

BOOST_AUTO_TEST_CASE(malformed_input_rejected) {
    const char* bad[] = {
        "p reliability 2 1\nt 0 1\ne 0 1 O.9\n",        // letter O: used to parse as 0
        "p reliability 2 1 0.9x\nt 0 1\ne 0 1\n",       // trailing junk on a number
        "p reliability 2 1\nt 0 1\ne 0 1 0.5 extra\n",  // extra token
        "p reliability -3 1\nt 0\ne 0 0\n",             // negative count
        "p reliability 2 1\nt 0 1\ne 0 1 1.5\n",        // out of range
        "p reliability 2 1\nt 0 1\ne 0 1 nan\n",        // not a number
        "p reliability 2 1\nt\ne 0 1\n",                // empty terminal set
        "p reliability 2 1\nt 0 1\nedge 0 1\n",         // unknown line type
        "p reliability 2 2\nt 0 1\ne 0 1\n",            // edge count mismatch
        "p reliability 20000000 0\nt 0\n",              // too many vertices
    };
    for (const char* text : bad)
        BOOST_CHECK_THROW(parse(text), parse_error);
}

// The number forms the reader takes as a probability: plain decimal and
// scientific notation, parsed with std::from_chars where the standard library
// has it for doubles.
BOOST_AUTO_TEST_CASE(probability_tokens) {
    auto edge_prob = [] (const std::string& token) {
        return parse("p reliability 2 1\nt 0 1\ne 0 1 " + token + "\n").edges()[0].prob;
    };
    const std::pair<const char*, double> good[] = {
        {"0.5", 0.5},   {"+0.5", 0.5},  {".5", 0.5},   {"+.5", 0.5},  {"5e-1", 0.5},
        {"00.5", 0.5},  {"1", 1.0},     {"1.0", 1.0},  {"1e0", 1.0},  {"1E-1", 0.1},
        {"0", 0.0},     {"-0", 0.0},    {"0e999", 0.0}, {"1e-300", 1e-300},
        {"0.90000000000000002", 0.9},   {"0.30000000000000004", 0.1 + 0.2},
        {"0.99999999999999999", 1.0},   // rounds to 1
    };
    for (const auto& [token, value] : good)
        BOOST_TEST(edge_prob(token) == value, token);

    for (const char* token : {"nan", "NaN", "inf", "-inf", "infinity", "0x1p-1", "0.5f", "0,5",
                              "e5", ".", "+", "1e", "1e+", "1_0", "--1", "+-1", "++1",
                              "1e999", "1e-999",                    // not representable
                              "5.", "1.0000000000000002", "-0.1", "-1e-3"}) // out of [0, 1]
        BOOST_CHECK_THROW(edge_prob(token), parse_error);
}

BOOST_AUTO_TEST_CASE(round_trip_is_exact) {
    graph g(3, 2);
    g.add_edge(0, 1, 0.1 + 0.2);       // 0.30000000000000004
    g.add_edge(1, 2, 1.0 / 3.0);
    g.set_vertex_prob(1, 2.0 / 3.0);
    g.set_terminals({0, 2});
    std::stringstream ss;
    write_graph(ss, g);
    const graph h = read_graph(ss);
    BOOST_TEST(h.edges()[0].prob == g.edges()[0].prob);
    BOOST_TEST(h.edges()[1].prob == g.edges()[1].prob);
    BOOST_TEST(h.vertex_probs()[1] == g.vertex_probs()[1]);
}

BOOST_AUTO_TEST_SUITE_END()

// ═════════════════════════════════════════════════════════════════════════════

BOOST_AUTO_TEST_SUITE(graphrel_paper_test)

// Wu & Sun (2024), Table 2: all edges and vertices 0.9, terminals at maximum
// distance. N6-N9 are meshes (identified from |V| and |E| in Table 1).
BOOST_AUTO_TEST_CASE(wu_sun_table2_meshes) {
    struct row { std::size_t r, c; double expected; };
    for (row t : {row{20, 2, 0.230160},   // N9
                  row{10, 3, 0.609632},   // N6
                  row{12, 3, 0.579399},   // N7
                  row{5, 5, 0.711988}}) { // N8
        const graph g = mesh(t.r, t.c, 0.9);
        BOOST_TEST(calculate_reliability(g) == t.expected, boost::test_tools::tolerance(1e-6));
        BOOST_TEST(bdd_reliability(g) == t.expected, boost::test_tools::tolerance(1e-6));
    }
}

// Wu & Sun's G^max (B1 in Table 2) counts the subgraphs that still contain
// the layer's variable, i.e. statistics::max_branching_layer_size. With the
// paper's ordering on these meshes (row by row, each vertex's edges by id)
// every published value is reproduced exactly. The larger rows match as well
// (10x10: 53,924; 11x11: 191,216; 12x12: 684,114; K12 and K13 with the two
// terminals first in the order: 816,465 and 5,460,095), but take seconds to
// minutes; see libgraphrel/audit/HANDOFF.md §6.4.
BOOST_AUTO_TEST_CASE(wu_sun_table2_layer_sizes) {
    auto row_major = [](const graph& g) {
        std::vector<variable> ord;
        std::vector<char> placed(g.num_vertices(), 0), done(g.num_edges(), 0);
        for (std::size_t v = 0; v < g.num_vertices(); ++v) {
            ord.emplace_back(variable_type::vertex, v);
            placed[v] = 1;
            for (std::size_t e : g.get_incident_edges(v)) {
                const std::size_t o = g.edges()[e].from == v ? g.edges()[e].to : g.edges()[e].from;
                if (!done[e] && placed[o]) {
                    done[e] = 1;
                    ord.emplace_back(variable_type::edge, e);
                }
            }
        }
        return ord;
    };
    struct row { std::size_t r, c, b1; };
    for (row t : {row{20, 2, 4},      // N9
                  row{10, 3, 12},     // N6
                  row{12, 3, 12},     // N7
                  row{5, 5, 118}}) {  // N8
        const graph g = mesh(t.r, t.c, 0.9);
        BOOST_TEST(run_lbl(g, row_major(g)).statistics.max_branching_layer_size == t.b1);
    }
}

BOOST_AUTO_TEST_CASE(wu_sun_table2_complete_graph_k12) {
    // N27: complete graph on 12 vertices, R = 0.810000. The exact run takes
    // ~100 s and 1.2 GB (1.46 M states per layer), so this uses the pruned
    // variant and checks that its rigorous interval is tight and contains the
    // published value.
    const graph g = complete(12, 0.9);
    const reliability_result r = run_lbl(g, {}, 1, 1e-15);
    BOOST_TEST(r.reliability <= r.upper_bound);
    BOOST_TEST(r.upper_bound - r.reliability < 1e-9);
    BOOST_TEST(r.reliability == 0.81, boost::test_tools::tolerance(1e-6));
}

BOOST_AUTO_TEST_CASE(pruned_bounds_contain_exact_value) {
    std::mt19937_64 rng(5);
    for (int it = 0; it < 300; ++it) {
        const graph g = random_graph(rng, fuzz_mode::any_k2);
        const double exact = brute_force(g);
        const reliability_result b0 = run_lbl(g, {}, 1, 0.0);
        BOOST_TEST(b0.reliability == exact, boost::test_tools::tolerance(exact_tol));
        BOOST_TEST(b0.exact());
        const reliability_result b = run_lbl(g, {}, 1, 0.05);  // aggressive
        BOOST_TEST(b.reliability <= exact + exact_tol);
        BOOST_TEST(b.upper_bound >= exact - exact_tol);
    }
    graph g(2, 1);
    g.add_edge(0, 1, 0.5);
    g.set_terminals({0, 1});
    BOOST_CHECK_THROW(run_lbl(g, {}, 1, -1.0), std::invalid_argument);
    BOOST_CHECK_THROW(run_lbl(g, {}, 1, std::nan("")), std::invalid_argument);
    BOOST_CHECK_THROW(run_lbl(g, {}, 1, 1.0), std::invalid_argument);
}

// The default (cutwidth) ordering must beat BFS on meshes: same result, far
// fewer states per layer. 7x7 mesh, p = 0.9: BFS 4,578 vs cutwidth 1,595.
BOOST_AUTO_TEST_CASE(cutwidth_ordering_reduces_layer_size) {
    const graph g = mesh(7, 7, 0.9);
    const reliability_result by_bfs =
        run_lbl(g, generate_variable_ordering(g, ordering_strategy::bfs));
    const reliability_result by_default = run_lbl(g);
    BOOST_TEST(by_bfs.reliability == by_default.reliability, boost::test_tools::tolerance(1e-12));
    BOOST_TEST(by_default.statistics.max_layer_size * 2 < by_bfs.statistics.max_layer_size);

    // Rectangular mesh: the sweep must go along the short side.
    const graph wide = mesh(4, 12, 0.9);
    // (Short-side sweep: boundary <= 6; a long-side sweep would reach 13.)
    BOOST_TEST(run_lbl(wide).statistics.max_front_size <= 6u);
}

// With perfect vertices the cut-width ordering picks by estimated total work:
// on a square mesh a row sweep and BFS's diagonal sweep reach the same widest
// layer, but the diagonal is only wide in the middle (7x7: 45,045 states in
// total instead of 86,888).
BOOST_AUTO_TEST_CASE(cutwidth_ordering_perfect_vertices_minimises_work) {
    graph g = mesh(7, 7, 0.9);
    g.set_all_vertex_probs(1.0);
    const reliability_result by_bfs =
        run_lbl(g, generate_variable_ordering(g, ordering_strategy::bfs));
    const reliability_result by_default = run_lbl(g);
    BOOST_TEST(by_bfs.reliability == by_default.reliability, boost::test_tools::tolerance(1e-12));
    BOOST_TEST(by_default.statistics.max_layer_size <= by_bfs.statistics.max_layer_size);
    BOOST_TEST(by_default.statistics.total_states <= by_bfs.statistics.total_states);
}

// On a complete graph every vertex order is equivalent, so the cut-width
// ordering keeps BFS's vertex order and differs only in the order of each
// vertex's edges (departing, then most recent endpoints first; BFS: by id).
// K9, p = 0.9: 7,968 states per layer by id, 6,552 departing-first.
BOOST_AUTO_TEST_CASE(cutwidth_edge_order_reduces_layer_size) {
    const graph g = complete(9, 0.9);
    const reliability_result by_bfs =
        run_lbl(g, generate_variable_ordering(g, ordering_strategy::bfs));
    const reliability_result by_default = run_lbl(g);
    BOOST_TEST(by_bfs.reliability == by_default.reliability, boost::test_tools::tolerance(1e-12));
    BOOST_TEST(by_default.statistics.max_layer_size < by_bfs.statistics.max_layer_size);
}

// Frontier-local states have no Bell-number limit: a front of 31 vertices is
// fine when few states exist. s - 30 middle vertices - t, edges s-m perfect,
// m-t at 0.5: R = 1 - 0.5^30. The ordering reaches every middle vertex
// before t, so the front holds all 30 middles plus t.
BOOST_AUTO_TEST_CASE(frontier_handles_large_fronts) {
    const std::size_t m = 30;
    graph g(m + 2, 2 * m);
    const std::size_t s = 0, t = m + 1;
    for (std::size_t i = 1; i <= m; ++i) g.add_edge(s, i, 1.0);     // edges 0..m-1
    for (std::size_t i = 1; i <= m; ++i) g.add_edge(i, t, 0.5);     // edges m..2m-1
    g.set_terminals({s, t});
    using vt = variable_type;
    std::vector<variable> ord{{vt::vertex, s}};
    for (std::size_t i = 1; i <= m; ++i) {
        ord.emplace_back(vt::vertex, i);
        ord.emplace_back(vt::edge, i - 1);
    }
    ord.emplace_back(vt::vertex, t);
    for (std::size_t i = 1; i <= m; ++i) ord.emplace_back(vt::edge, m + i - 1);

    const reliability_result r = run_lbl(g, ord);
    BOOST_TEST(r.reliability == 1.0 - std::pow(0.5, 30), boost::test_tools::tolerance(1e-15));
    BOOST_TEST(r.statistics.max_front_size == 31u);
    BOOST_TEST(r.statistics.max_layer_size <= 2u);
}

// Fronts above frontier_plan::max_front (64) are rejected with a clear error.
BOOST_AUTO_TEST_CASE(frontier_rejects_oversized_fronts) {
    const std::size_t m = 70;
    graph g(m + 2, 2 * m);
    for (std::size_t i = 1; i <= m; ++i) g.add_edge(0, i, 1.0);
    for (std::size_t i = 1; i <= m; ++i) g.add_edge(i, m + 1, 0.5);
    g.set_terminals({0, m + 1});
    using vt = variable_type;
    std::vector<variable> ord{{vt::vertex, 0}};
    for (std::size_t i = 1; i <= m; ++i) {
        ord.emplace_back(vt::vertex, i);
        ord.emplace_back(vt::edge, i - 1);
    }
    ord.emplace_back(vt::vertex, m + 1);
    for (std::size_t i = 1; i <= m; ++i) ord.emplace_back(vt::edge, m + i - 1);
    BOOST_CHECK_THROW(reliability_with(g, ord), std::length_error);
    // max_front_size() has no such limit: it says why the ordering fails.
    BOOST_TEST(max_front_size(g, ord) == m + 1);
}

// max_front_size() is the front the engine works on: the same number as the
// statistic of a run, for every ordering (the old estimate counted a vertex
// only from its first processed edge, so it was smaller).
BOOST_AUTO_TEST_CASE(max_front_size_matches_the_engine) {
    std::mt19937_64 rng(21);
    for (int it = 0; it < 400; ++it) {
        const graph g = random_graph(rng, static_cast<fuzz_mode>(it % 4));
        if (g.terminals().size() < 2) continue; // answered without a run
        for (const std::vector<variable>& ord :
             {generate_variable_ordering(g),
              generate_variable_ordering(g, ordering_strategy::bfs),
              generate_variable_ordering(g, ordering_strategy::dfs),
              random_vertex_priority_ordering(g, rng)}) {
            BOOST_REQUIRE_MESSAGE(max_front_size(g, ord) == run_lbl(g, ord).statistics.max_front_size,
                                  dump(g));
        }
    }

    // A path 0 - 1 - 2 with all vertices first: the front holds all three.
    graph path(3);
    path.add_edge(0, 1, 0.5);
    path.add_edge(1, 2, 0.5);
    path.add_edge(1, 1, 0.5); // a self-loop keeps nothing on the front
    using vt = variable_type;
    BOOST_TEST(max_front_size(path, {{vt::vertex, 0}, {vt::vertex, 1}, {vt::vertex, 2},
                                     {vt::edge, 0}, {vt::edge, 1}, {vt::edge, 2}}) == 3u);
    BOOST_TEST(max_front_size(path, {{vt::vertex, 0}, {vt::vertex, 1}, {vt::edge, 2},
                                     {vt::edge, 0}, {vt::vertex, 2}, {vt::edge, 1}}) == 2u);
    // No terminal set is needed, but the ordering must be valid.
    BOOST_TEST(!path.has_terminals());
    BOOST_CHECK_THROW(max_front_size(path, {{vt::vertex, 0}, {vt::edge, 0}}), std::invalid_argument);
    BOOST_CHECK_THROW(max_front_size(path, {{vt::edge, 0}, {vt::vertex, 0}, {vt::vertex, 1},
                                            {vt::vertex, 2}, {vt::edge, 1}, {vt::edge, 2}}),
                      std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
