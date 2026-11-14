#ifndef TEDDY_GRAPHREL_VARIABLE_ORDERING_HPP
#define TEDDY_GRAPHREL_VARIABLE_ORDERING_HPP

#include <cstddef>
#include <vector>

#include "teddy/graphrel/graph.hpp"

/**
 * @file variable_ordering.hpp
 * @brief Variable ordering for the layer-by-layer decomposition (Wu & Sun 2024)
 *
 * Declares the variable/ordering types and the BFS/DFS ordering generators.
 * Include this header when you need a custom ordering for
 * calculate_reliability().
 */

namespace teddy::graphrel
{

/**
 * @brief Type of variable in the decomposition ordering
 */
enum class variable_type
{
    vertex, ///< Vertex variable (vertex reliability)
    edge    ///< Edge variable (edge reliability)
};

/**
 * @brief A single variable in the decomposition ordering
 */
struct variable
{
    variable_type type;
    std::size_t id;

    variable(variable_type t, std::size_t i) : type(t), id(i)
    {
    }
};

/**
 * @brief Variable ordering strategy
 */
enum class ordering_strategy
{
    /// Breadth-first from the first terminal, as in Wu & Sun (2024), Fig. 4.
    bfs,
    /// Depth-first from the first terminal. Correct, but can produce far more
    /// states per layer than the other strategies; mostly for experiments.
    dfs,
    /// Greedy edge-cut minimisation: picks, among BFS and several greedy
    /// sweeps from the first terminal, the order whose largest edge cut is
    /// smallest. Usually far fewer states per layer than BFS (e.g. 10x10 mesh
    /// and random geometric graphs). Default for calculate_reliability() and
    /// build_diagram().
    cutwidth
};

/**
 * @brief Generate a variable ordering (every vertex before its edges).
 *
 * @param g        Graph with terminals set.
 * @param strategy ordering_strategy::cutwidth (the default, also used by
 *                 calculate_reliability() and build_diagram()), bfs (Wu &
 *                 Sun's setup) or dfs.
 * @return Ordered list of variables.
 * @throws std::invalid_argument if @p g has no terminal set
 */
std::vector<variable> generate_variable_ordering (
    graph const& g,
    ordering_strategy strategy = ordering_strategy::cutwidth
);

/**
 * @brief Largest front (boundary set) of an ordering.
 *
 * The front holds the vertices already listed that still have an unprocessed
 * edge (self-loops do not count). Both methods keep one state per
 * configuration of the front, so their time and memory grow exponentially
 * with this number, and they support fronts of at most 64 vertices. The value
 * equals reliability_statistics::max_front_size of a run with @p ordering
 * (a single terminal is answered without a run and reports 0); computing it
 * here takes O(V + E), needs no terminal set and has no limit.
 *
 * @param g        Graph structure.
 * @param ordering Every vertex and edge once, each vertex before its edges.
 * @throws std::invalid_argument if @p ordering is not such an ordering
 */
std::size_t max_front_size (
    graph const& g,
    std::vector<variable> const& ordering
);

} // namespace teddy::graphrel

#endif // TEDDY_GRAPHREL_VARIABLE_ORDERING_HPP
