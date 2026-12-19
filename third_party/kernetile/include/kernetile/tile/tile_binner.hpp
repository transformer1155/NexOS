#pragma once

#include "kernetile/core/primitives.hpp"
#include "kernetile/core/tile_header.hpp"
#include "kernetile/tile/tile_grid.hpp"
#include <span>
#include <vector>

namespace kernetile::tile {

struct BinningResult {
    std::vector<core::TileHeader> headers;
    std::vector<uint32_t> indices;
    uint32_t max_primitives_per_tile{0};
    size_t total_indices_count{0};
};

class TileBinner {
public:
    explicit TileBinner(size_t initial_tile_capacity = 32400) {
        m_tile_counts.reserve(initial_tile_capacity);
        m_tile_occluded_from.reserve(initial_tile_capacity);
        m_write_cursors.reserve(initial_tile_capacity);
    }

    [[nodiscard]] const BinningResult& bin_primitives(
        const TileGrid& grid,
        std::span<const core::UiPrimitive> primitives,
        bool enable_early_occlusion_culling = true,
        std::span<const core::ClipRect> clips = {});

    [[nodiscard]] const BinningResult& get_result() const noexcept {
        return m_result;
    }

private:
    struct PrimBinMeta {
        uint16_t tx0{0};
        uint16_t ty0{0};
        uint16_t tx1{0};
        uint16_t ty1{0};
        uint16_t h_tx0{0};
        uint16_t h_ty0{0};
        uint16_t h_tx1{0};
        uint16_t h_ty1{0};
        uint8_t  visible{0};
        uint8_t  solid{0};
        uint8_t  hollow{0};
    };

    struct ResolvedClip {
        float min_x{0.0f};
        float min_y{0.0f};
        float max_x{0.0f};
        float max_y{0.0f};
        uint8_t has_radius{0};
    };

    std::vector<ResolvedClip> m_resolved_clips;
    std::vector<PrimBinMeta> m_prim_meta;
    std::vector<uint32_t> m_tile_counts;
    std::vector<uint32_t> m_tile_occluded_from;
    std::vector<uint32_t> m_write_cursors;
    BinningResult m_result;
};

} // namespace kernetile::tile
