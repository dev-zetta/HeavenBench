#ifndef HEAVENBENCH_SRC_ENGINE_GRASS_VERTEX_COMPACTION_H_
#define HEAVENBENCH_SRC_ENGINE_GRASS_VERTEX_COMPACTION_H_

#include "engine/grass_cpu.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>

namespace heaven {

enum class GrassVertexTopology { Blade, CrossedCards };

// Preserve the already-partitioned expanded triangle stream exactly while
// allowing the GPU to reuse identical corners within one generated root.
// Validate completely before mutation. No cross-root or tolerance-based weld.
[[nodiscard]] inline Result<void> compact_grass_vertices(
        std::vector<GrassVertex>& vertices, std::vector<std::uint32_t>& indices,
        GrassVertexTopology topology) {
    // GrassVertex has twelve float members and no padding. Preserve each
    // attribute's bit pattern, including signed zero and NaN payloads.
    static_assert(sizeof(GrassVertex) == 12 * sizeof(float));
    static_assert(std::is_trivially_copyable_v<GrassVertex>);
    using VertexBytes = std::array<std::byte, sizeof(GrassVertex)>;
    if (topology != GrassVertexTopology::Blade && topology != GrassVertexTopology::CrossedCards)
        return std::unexpected(Error{"Invalid generated grass compaction topology"});
    constexpr std::array<std::uint32_t, 21> blade_points{
        0, 1, 2, 1, 2, 3, 2, 3, 4, 3, 4, 5, 4, 5, 6, 5, 6, 7, 6, 7, 8};
    constexpr std::array<std::uint32_t, 9> blade_first{0, 1, 2, 5, 8, 11, 14, 17, 20};
    constexpr std::array<std::uint32_t, 12> flower_points{0, 1, 2, 1, 3, 2, 4, 5, 6, 5, 7, 6};
    constexpr std::array<std::uint32_t, 8> flower_first{0, 1, 2, 4, 6, 7, 8, 10};
    const std::span<const std::uint32_t> point = topology == GrassVertexTopology::Blade
        ? std::span<const std::uint32_t>(blade_points)
        : std::span<const std::uint32_t>(flower_points);
    const std::span<const std::uint32_t> first = topology == GrassVertexTopology::Blade
        ? std::span<const std::uint32_t>(blade_first)
        : std::span<const std::uint32_t>(flower_first);
    if (vertices.empty() || vertices.size() % point.size() != 0 ||
            vertices.size() > std::numeric_limits<std::uint32_t>::max() ||
            indices.empty() || indices.size() % 3 != 0)
        return std::unexpected(Error{"Invalid generated grass compaction input"});
    for (const auto index : indices) {
        if (index >= vertices.size())
            return std::unexpected(Error{"Generated grass compaction index out of bounds"});
    }
    const std::size_t roots = vertices.size() / point.size();
    for (std::size_t root = 0; root < roots; ++root) {
        const auto begin = root * point.size();
        for (std::size_t corner = 0; corner < point.size(); ++corner) {
            const auto& candidate = vertices[begin + corner];
            const auto& representative = vertices[begin + first[point[corner]]];
            if (std::bit_cast<VertexBytes>(candidate) != std::bit_cast<VertexBytes>(representative))
                return std::unexpected(Error{"Generated grass corner attributes differ; retaining expanded geometry"});
        }
    }
    for (auto& index : indices) {
        index = static_cast<std::uint32_t>(
            (index / point.size()) * first.size() + point[index % point.size()]);
    }
    // Every destination precedes or equals its source representative; forward
    // traversal therefore never overwrites a record that a later copy needs.
    for (std::size_t root = 0; root < roots; ++root) {
        for (std::size_t vertex = 0; vertex < first.size(); ++vertex) {
            const auto destination = root * first.size() + vertex;
            const auto source = root * point.size() + first[vertex];
            if (destination != source)
                std::memcpy(&vertices[destination], &vertices[source], sizeof(GrassVertex));
        }
    }
    vertices.resize(roots * first.size());
    return {};
}

} // namespace heaven
#endif // HEAVENBENCH_SRC_ENGINE_GRASS_VERTEX_COMPACTION_H_
