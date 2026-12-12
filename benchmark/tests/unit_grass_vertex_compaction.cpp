#include "engine/grass_spatial_partition.h"
#include "engine/grass_vertex_compaction.h"
#include "rhi/grass_tangent_frame.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <functional>
#include <numeric>
#include <span>
#include <utility>

namespace heaven::testing {
using TestFn = std::function<bool()>;
std::vector<TestFn>& registry();
struct Register { explicit Register(TestFn fn) { registry().push_back(std::move(fn)); } };
} // namespace heaven::testing

namespace {

template<typename T>
bool identical(const T& a, const T& b) {
    return std::ranges::equal(std::as_bytes(std::span(&a, 1)),
                              std::as_bytes(std::span(&b, 1)));
}

bool same_expanded_stream(std::span<const heaven::GrassVertex> old_vertices,
        std::span<const std::uint32_t> old_indices,
        std::span<const heaven::GrassVertex> vertices,
        std::span<const std::uint32_t> indices) {
    if (indices.size() != old_indices.size()) return false;
    for (std::size_t corner = 0; corner < indices.size(); ++corner) {
        if (old_indices[corner] >= old_vertices.size() || indices[corner] >= vertices.size()) return false;
        const auto& expected = old_vertices[old_indices[corner]];
        const auto& actual = vertices[indices[corner]];
        if (!identical(expected, actual) ||
                !identical(heaven::grass_tangent_frame(expected), heaven::grass_tangent_frame(actual)))
            return false;
    }
    return true;
}

bool check_generated_stream(const std::vector<heaven::GrassRoot>& roots,
        heaven::GrassVertexTopology topology, float time, bool spatial) {
    const bool flowers = topology == heaven::GrassVertexTopology::CrossedCards;
    const auto original = flowers ? heaven::generate_flower_cards(roots)
                                  : heaven::generate_grass_blades(roots, time);
    const std::size_t stride = flowers ? heaven::FLOWER_VERTS_PER_CARD : heaven::GRASS_VERTS_PER_BLADE;
    auto partition = heaven::partition_grass_geometry(original, stride, 2, 4);
    if (!partition) return false;
    if (!spatial) {
        // The existing allocation/bounds-failure fallback retains one identity
        // draw; vertex reuse must preserve that route too.
        std::iota(partition->indices.begin(), partition->indices.end(), 0u);
        partition->ranges = {{0, static_cast<std::uint32_t>(original.size()),
                              heaven::grass_geometry_bounds(original)}};
    }
    const auto old_indices = partition->indices;
    const auto old_ranges = partition->ranges;
    auto vertices = original;
    if (!heaven::compact_grass_vertices(vertices, partition->indices, topology) ||
            vertices.size() != roots.size() * (flowers ? 8 : 9) ||
            !same_expanded_stream(original, old_indices, vertices, partition->indices)) return false;
    for (std::size_t leaf = 0; leaf < old_ranges.size(); ++leaf) {
        const auto& range = partition->ranges[leaf];
        const auto& before = old_ranges[leaf];
        if (range.index_offset != before.index_offset || range.index_count != before.index_count)
            return false;
        std::vector<heaven::GrassVertex> expanded;
        for (std::size_t corner = range.index_offset;
                corner < static_cast<std::size_t>(range.index_offset) + range.index_count; ++corner)
            expanded.push_back(vertices[partition->indices[corner]]);
        const auto bounds = heaven::grass_geometry_bounds(expanded);
        if (bounds.min != before.geometry.min || bounds.max != before.geometry.max ||
                bounds.max_wind_height_squared != before.geometry.max_wind_height_squared ||
                bounds.valid != before.geometry.valid) return false;
    }
    // Independent stream comparison must notice changed triangle winding and
    // attributes; the expected stream is never derived from the compact map.
    auto wrong_indices = partition->indices;
    std::swap(wrong_indices[0], wrong_indices[1]);
    if (same_expanded_stream(original, old_indices, vertices, wrong_indices)) return false;
    auto wrong_vertices = vertices;
    wrong_vertices[partition->indices[0]].a -= 0.25f;
    return !same_expanded_stream(original, old_indices, wrong_vertices, partition->indices);
}

bool unit_grass_compaction_preserves_full_expanded_gpu_stream() {
    const std::vector<heaven::GrassRoot> roots{
        {{9, 0, 1}}, {{-8, 1, 0}}, {{7, 2, -1}}, {{-6, 3, 2}},
        {{5, 4, 0}}, {{-4, 5, 1}}, {{3, 6, -1}}, {{-2, 7, 0}}};
    for (const float time : {0.0f, 0.73f, -2.35f}) {
        for (const bool spatial : {false, true}) {
            if (!check_generated_stream(roots, heaven::GrassVertexTopology::Blade, time, spatial) ||
                !check_generated_stream(roots, heaven::GrassVertexTopology::CrossedCards, time, spatial))
                return false;
        }
    }
    // Identical roots still own separate point blocks: there is no global weld
    // across blades, source categories or the two flower-card planes.
    const std::vector<heaven::GrassRoot> coincident(8, {{1, 2, 3}});
    return check_generated_stream(coincident, heaven::GrassVertexTopology::Blade, 0, true) &&
           check_generated_stream(coincident, heaven::GrassVertexTopology::CrossedCards, 0, true);
}

bool unit_grass_compaction_rejection_is_transactional() {
    const std::vector<heaven::GrassRoot> roots{{{0, 0, 0}}, {{4, 2, -1}}};
    const auto original = heaven::generate_grass_blades(roots, 0);
    std::vector<std::uint32_t> original_indices(original.size());
    std::iota(original_indices.begin(), original_indices.end(), 0u);
    const auto rejected_unchanged = [](std::vector<heaven::GrassVertex> vertices,
            std::vector<std::uint32_t> indices, heaven::GrassVertexTopology topology) {
        const auto before_vertices = vertices;
        const auto before_indices = indices;
        const auto result = heaven::compact_grass_vertices(vertices, indices, topology);
        return !result && indices == before_indices && std::ranges::equal(
            std::as_bytes(std::span(vertices)), std::as_bytes(std::span(before_vertices)));
    };
    for (int mutation = 0; mutation < 4; ++mutation) {
        auto changed = original;
        // Corners one and three represent the same original point. Any
        // corner-specific attribute, including a signed-zero bit, forbids reuse.
        switch (mutation) {
            case 0: changed[3].u += 0.125f; break;
            case 1: changed[3].nx += 0.125f; break;
            case 2: changed[3].a -= 0.125f; break;
            case 3: changed[3].v = std::bit_cast<float>(
                std::bit_cast<std::uint32_t>(changed[3].v) ^ 0x80000000u); break;
        }
        if (!rejected_unchanged(changed, original_indices, heaven::GrassVertexTopology::Blade)) return false;
    }
    auto invalid_indices = original_indices;
    invalid_indices.back() = static_cast<std::uint32_t>(original.size());
    auto incomplete = original;
    incomplete.pop_back();
    return rejected_unchanged(original, invalid_indices, heaven::GrassVertexTopology::Blade) &&
           rejected_unchanged(incomplete, original_indices, heaven::GrassVertexTopology::Blade) &&
           rejected_unchanged(original, {}, heaven::GrassVertexTopology::Blade) &&
           rejected_unchanged({}, {}, heaven::GrassVertexTopology::Blade) &&
           rejected_unchanged(original, original_indices, static_cast<heaven::GrassVertexTopology>(99));
}

const heaven::testing::Register g_grass_compact_stream{unit_grass_compaction_preserves_full_expanded_gpu_stream};
const heaven::testing::Register g_grass_compact_rejection{unit_grass_compaction_rejection_is_transactional};

} // namespace
