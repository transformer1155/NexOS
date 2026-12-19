#include "kernetile/cpu/cpu_rasterizer.hpp"
#include "kernetile/fx/dual_kawase_blur.hpp"
#include "kernetile/math/color_space.hpp"
#include "kernetile/text/stem_darkening.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#if !defined(NEXOS_KT_NO_THREADS)
#include <condition_variable>
#include <mutex>
#include <thread>
#endif
#include <vector>

#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define KT_CPU_HAS_SSE2 1
#include <emmintrin.h>
#else
#define KT_CPU_HAS_SSE2 0
#endif

namespace kernetile::cpu {

namespace {

// 预计算高精度 sRGB <-> Linear LUT，彻底消除暗色主题文字边缘每像素 6-9 次 std::pow()
struct ColorSpaceLuts {
    std::array<float, 257> srgb_to_lin{};
    std::array<float, 1025> lin_to_srgb{};

    ColorSpaceLuts() noexcept {
        for (uint32_t i = 0; i <= 256u; ++i) {
            const float x = static_cast<float>(i) * (1.0f / 256.0f);
            srgb_to_lin[i] = math::srgb_to_linear(x);
        }
        for (uint32_t i = 0; i <= 1024u; ++i) {
            const float x = static_cast<float>(i) * (1.0f / 1024.0f);
            lin_to_srgb[i] = math::linear_to_srgb(x);
        }
    }
};

inline const ColorSpaceLuts& color_luts() noexcept {
    static const ColorSpaceLuts s_luts;
    return s_luts;
}

inline float srgb_to_linear_fast(float c) noexcept {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    const float f = c * 256.0f;
    const uint32_t idx = static_cast<uint32_t>(f);
    const float t = f - static_cast<float>(idx);
    const auto& tbl = color_luts().srgb_to_lin;
    return tbl[idx] + (tbl[idx + 1u] - tbl[idx]) * t;
}

inline float linear_to_srgb_fast(float c) noexcept {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    if (c <= math::SRGB_THRESHOLD_LIN) return c * 12.92f;
    const float f = c * 1024.0f;
    const uint32_t idx = static_cast<uint32_t>(f);
    const float t = f - static_cast<float>(idx);
    const auto& tbl = color_luts().lin_to_srgb;
    return tbl[idx] + (tbl[idx + 1u] - tbl[idx]) * t;
}

// 单位区间 x in (0, 1) 快速幂近似 (误差 < 0.0008，零 std::pow 调用)
inline float fast_pow_unit(float x, float p) noexcept {
    if (x <= 1e-5f) return 0.0f;
    if (x >= 0.9999f) return 1.0f;
    uint32_t bits = 0u;
    std::memcpy(&bits, &x, sizeof(bits));
    const int32_t exp_i = static_cast<int32_t>((bits >> 23u) & 0xFFu) - 127;
    const uint32_t mant_bits = (bits & 0x007FFFFFu) | 0x3F800000u;
    float m = 1.0f;
    std::memcpy(&m, &mant_bits, sizeof(m));
    // log2(m) for m in [1, 2) via 3rd-order minimax polynomial
    const float log2_m = ((-0.34484843f * m + 2.02466578f) * m - 0.67487759f) + (-1.00493976f);
    const float y = p * (static_cast<float>(exp_i) + log2_m);
    const int32_t yi = static_cast<int32_t>(std::floor(y));
    if (yi < -24) return 0.0f;
    if (yi >= 0) return 1.0f;
    const float yf = y - static_cast<float>(yi);
    // 2^yf for yf in [0, 1) via 3rd-order minimax polynomial
    const float pow2_f = ((0.07944154f * yf + 0.22741128f) * yf + 0.69314718f) * yf + 1.0f;
    uint32_t scale_bits = static_cast<uint32_t>(yi + 127) << 23u;
    float scale = 1.0f;
    std::memcpy(&scale, &scale_bits, sizeof(scale));
    return std::clamp(pow2_f * scale, 0.0f, 1.0f);
}

#if (!defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)) \
    && !defined(NEXOS_KT_NO_THREADS)
// 持久化轻量化瓦片渲染线程池：
// 1. 零每帧 std::thread 创建/销毁内核开销
// 2. 调用线程自身作为 Worker 0 协同参与计算，零主线程空转等待
// 3. 动态 16-tile 块抢占调度 (Work Stealing)，避免阴影/文本密集瓦片拖慢整体帧时间
class CpuTileThreadPool {
public:
    static CpuTileThreadPool& instance() {
        static CpuTileThreadPool s_pool;
        return s_pool;
    }

    template <typename Fn>
    void parallel_for_tiles(uint32_t tile_count, uint32_t requested_threads, Fn&& fn) {
        if (tile_count == 0) return;
        const uint32_t max_workers = static_cast<uint32_t>(m_workers.size()) + 1u;
        // 局部悬停/光影/行刷新通常只有 20~128 个脏瓦片，单线程 <0.3ms 即可完成；
        // 避免 <=128 瓦片时 notify_all 唤醒全部后台线程引发锁争抢与内核调度高 CPU 占用
        if (requested_threads <= 1u || tile_count <= 128u) {
            for (uint32_t i = 0; i < tile_count; ++i) {
                fn(i);
            }
            return;
        }
        const uint32_t scaled_threads = std::max(1u, tile_count / 64u);
        const uint32_t active_threads = std::min({requested_threads, max_workers, scaled_threads});
        if (active_threads <= 1u) {
            for (uint32_t i = 0; i < tile_count; ++i) {
                fn(i);
            }
            return;
        }

        std::lock_guard<std::mutex> submit_lock(m_submit_mutex);

        using RawFn = std::remove_reference_t<Fn>;
        auto thunk = [](void* ctx, uint32_t idx) {
            (*static_cast<RawFn*>(ctx))(idx);
        };

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_task_ctx = &fn;
            m_task_fn = thunk;
            m_total_tiles = tile_count;
            m_next_tile.store(0u, std::memory_order_relaxed);
            m_active_workers = active_threads - 1u;
            m_remaining_workers.store(active_threads - 1u, std::memory_order_relaxed);
            ++m_generation;
        }
        m_cv.notify_all();

        // 主线程作为 Worker 0 立即参与动态抢占
        run_work_loop(tile_count, thunk, &fn);

        // 等待后台工作线程完成当前帧
        if (m_remaining_workers.load(std::memory_order_acquire) > 0u) {
            std::unique_lock<std::mutex> lock(m_done_mutex);
            m_done_cv.wait(lock, [this]() {
                return m_remaining_workers.load(std::memory_order_acquire) == 0u;
            });
        }
    }

private:
    CpuTileThreadPool() {
        uint32_t hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        uint32_t bg_count = std::clamp(hw, 2u, 8u) - 1u;
        m_workers.reserve(bg_count);
        for (uint32_t id = 0; id < bg_count; ++id) {
            m_workers.emplace_back([this, id]() { worker_main(id); });
        }
    }

    ~CpuTileThreadPool() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
            ++m_generation;
        }
        m_cv.notify_all();
        for (auto& t : m_workers) {
            if (t.joinable()) t.join();
        }
    }

    static constexpr uint32_t kChunkSize = 16u;

    void run_work_loop(uint32_t total, void (*fn)(void*, uint32_t), void* ctx) {
        while (true) {
            uint32_t start = m_next_tile.fetch_add(kChunkSize, std::memory_order_relaxed);
            if (start >= total) break;
            uint32_t end = std::min(start + kChunkSize, total);
            for (uint32_t i = start; i < end; ++i) {
                fn(ctx, i);
            }
        }
    }

    void worker_main(uint32_t worker_id) {
        uint64_t seen_gen = 0;
        while (true) {
            void* ctx = nullptr;
            void (*fn)(void*, uint32_t) = nullptr;
            uint32_t total = 0;
            bool participate = false;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this, seen_gen]() {
                    return m_stop || m_generation != seen_gen;
                });
                if (m_stop) return;
                seen_gen = m_generation;
                if (worker_id < m_active_workers) {
                    participate = true;
                    ctx = m_task_ctx;
                    fn = m_task_fn;
                    total = m_total_tiles;
                }
            }
            if (participate) {
                run_work_loop(total, fn, ctx);
                if (m_remaining_workers.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                    std::lock_guard<std::mutex> lock(m_done_mutex);
                    m_done_cv.notify_one();
                }
            }
        }
    }

    std::vector<std::thread> m_workers;
    std::mutex m_submit_mutex;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::mutex m_done_mutex;
    std::condition_variable m_done_cv;
    bool m_stop{false};
    uint64_t m_generation{0};
    void* m_task_ctx{nullptr};
    void (*m_task_fn)(void*, uint32_t){nullptr};
    uint32_t m_total_tiles{0};
    uint32_t m_active_workers{0};
    std::atomic<uint32_t> m_next_tile{0};
    std::atomic<uint32_t> m_remaining_workers{0};
};
#endif

// 极速无 libm 函数调用的整数向下取整 (比 MSVC std::floor 快 ~5x)
inline int32_t fast_floor_i32(float x) noexcept {
    int32_t i = static_cast<int32_t>(x);
    return i - (x < static_cast<float>(i) ? 1 : 0);
}

// 精确欧氏圆角矩形 SDF (|grad| == 1.0，与 HLSL/WGSL/Metal box_distance 及 Windows 11 DWM DWMWCP_ROUND 严格一致)
inline float eval_squircle_box_distance(float abs_dx, float abs_dy,
                                        float half_w, float half_h,
                                        float raw_r) noexcept {
    const float min_half = std::min(half_w, half_h);
    const float r = std::clamp(raw_r, 0.0f, min_half);
    const float qx2 = abs_dx - half_w + r;
    const float qy2 = abs_dy - half_h + r;
    const float out2 = (qx2 > 0.0f && qy2 > 0.0f)
        ? std::sqrt(qx2 * qx2 + qy2 * qy2)
        : std::max(0.0f, std::max(qx2, qy2));
    return std::min(std::max(qx2, qy2), 0.0f) + out2 - r;
}

// 单点级联裁剪与渐隐羽化系数计算 (0.0 = 剔除, 0..1 = 列表边缘平滑衰减系数)
inline float eval_clip_alpha(float p_x, float p_y, uint16_t first_clip,
                             std::span<const core::ClipRect> clip_rects) noexcept {
    uint32_t curr_clip = first_clip;
    uint32_t safety = 0;
    float alpha = 1.0f;
    while (curr_clip != core::INVALID_INDEX_U32 && curr_clip < clip_rects.size() && safety < 64) {
        ++safety;
        const auto& clip = clip_rects[curr_clip];
        if (p_x < clip.min_x || p_x > clip.max_x || p_y < clip.min_y || p_y > clip.max_y) {
            return 0.0f;
        }
        if (clip.corner_radius > 0.001f) {
            float ccx = (clip.min_x + clip.max_x) * 0.5f;
            float ccy = (clip.min_y + clip.max_y) * 0.5f;
            float chx = (clip.max_x - clip.min_x) * 0.5f;
            float chy = (clip.max_y - clip.min_y) * 0.5f;
            const float cd = eval_squircle_box_distance(std::abs(p_x - ccx), std::abs(p_y - ccy), chx, chy, clip.corner_radius);
            if (cd >= 0.5f) {
                return 0.0f;
            }
            alpha *= std::clamp(0.5f - cd, 0.0f, 1.0f);
        }
        if ((clip.flags & core::kClipFlagFeatherMask) != 0u) {
            const bool has_h = (clip.flags & (core::kClipFlagFeatherLeft | core::kClipFlagFeatherRight)) != 0u;
            if (!has_h) {
                if ((clip.flags & core::kClipFlagFeatherTop) != 0u) {
                    const float top_f = static_cast<float>(clip.reserved & 0xFFFFu) * (1.0f / 16.0f);
                    if (top_f > 0.05f) {
                        const float u = std::clamp((p_y - clip.min_y) / top_f, 0.0f, 1.0f);
                        alpha *= u * u * (3.0f - 2.0f * u);
                    }
                }
                if ((clip.flags & core::kClipFlagFeatherBottom) != 0u) {
                    const float bot_f = static_cast<float>((clip.reserved >> 16u) & 0xFFFFu) * (1.0f / 16.0f);
                    if (bot_f > 0.05f) {
                        const float u = std::clamp((clip.max_y - p_y) / bot_f, 0.0f, 1.0f);
                        alpha *= u * u * (3.0f - 2.0f * u);
                    }
                }
            } else {
                if ((clip.flags & core::kClipFlagFeatherTop) != 0u) {
                    const float top_f = static_cast<float>(clip.reserved & 0xFFu) * 0.5f;
                    if (top_f > 0.05f) {
                        const float u = std::clamp((p_y - clip.min_y) / top_f, 0.0f, 1.0f);
                        alpha *= u * u * (3.0f - 2.0f * u);
                    }
                }
                if ((clip.flags & core::kClipFlagFeatherBottom) != 0u) {
                    const float bot_f = static_cast<float>((clip.reserved >> 8u) & 0xFFu) * 0.5f;
                    if (bot_f > 0.05f) {
                        const float u = std::clamp((clip.max_y - p_y) / bot_f, 0.0f, 1.0f);
                        alpha *= u * u * (3.0f - 2.0f * u);
                    }
                }
                if ((clip.flags & core::kClipFlagFeatherLeft) != 0u) {
                    const float left_f = static_cast<float>((clip.reserved >> 16u) & 0xFFu) * 0.5f;
                    if (left_f > 0.05f) {
                        const float u = std::clamp((p_x - clip.min_x) / left_f, 0.0f, 1.0f);
                        alpha *= u * u * (3.0f - 2.0f * u);
                    }
                }
                if ((clip.flags & core::kClipFlagFeatherRight) != 0u) {
                    const float right_f = static_cast<float>((clip.reserved >> 24u) & 0xFFu) * 0.5f;
                    if (right_f > 0.05f) {
                        const float u = std::clamp((clip.max_x - p_x) / right_f, 0.0f, 1.0f);
                        alpha *= u * u * (3.0f - 2.0f * u);
                    }
                }
            }
        }
        curr_clip = clip.parent_index;
    }
    return alpha;
}

inline void sample_mica_corner(float p_x, float p_y, float inv_w, float inv_h,
                               const std::array<uint32_t, 16>& mica_grid,
                               float& r, float& g, float& b, float& a) noexcept {
    float u = std::clamp(p_x * inv_w, 0.0f, 1.0f) * 3.0f;
    float v = std::clamp(p_y * inv_h, 0.0f, 1.0f) * 3.0f;
    uint32_t ix = std::min<uint32_t>(static_cast<uint32_t>(u), 2u);
    uint32_t iy = std::min<uint32_t>(static_cast<uint32_t>(v), 2u);
    float fx = u - static_cast<float>(ix);
    float fy = v - static_cast<float>(iy);
    auto unpack = [&](uint32_t x, uint32_t y, float& cr, float& cg, float& cb, float& ca) noexcept {
        uint32_t pk = mica_grid[y * 4u + x];
        cr = static_cast<float>(pk & 255u) * (1.0f / 255.0f);
        cg = static_cast<float>((pk >> 8u) & 255u) * (1.0f / 255.0f);
        cb = static_cast<float>((pk >> 16u) & 255u) * (1.0f / 255.0f);
        ca = static_cast<float>((pk >> 24u) & 255u) * (1.0f / 255.0f);
    };
    float r00, g00, b00, a00, r10, g10, b10, a10, r01, g01, b01, a01, r11, g11, b11, a11;
    unpack(ix, iy, r00, g00, b00, a00);
    unpack(ix + 1u, iy, r10, g10, b10, a10);
    unpack(ix, iy + 1u, r01, g01, b01, a01);
    unpack(ix + 1u, iy + 1u, r11, g11, b11, a11);
    float r0 = r00 + (r10 - r00) * fx, r1 = r01 + (r11 - r01) * fx;
    float g0 = g00 + (g10 - g00) * fx, g1 = g01 + (g11 - g01) * fx;
    float b0 = b00 + (b10 - b00) * fx, b1 = b01 + (b11 - b01) * fx;
    float a0 = a00 + (a10 - a00) * fx, a1 = a01 + (a11 - a01) * fx;
    r = r0 + (r1 - r0) * fy;
    g = g0 + (g1 - g0) * fy;
    b = b0 + (b1 - b0) * fy;
    a = a0 + (a1 - a0) * fy;
}

inline float eval_ign(uint32_t px, uint32_t py) noexcept {
    const float d = static_cast<float>(px) * 0.06711056f + static_cast<float>(py) * 0.00583715f;
    const float f1 = d - std::floor(d);
    const float t = 52.9829189f * f1;
    return t - std::floor(t);
}

inline float eval_acrylic_grain(float p_x, float p_y, float scale) noexcept {
    const float sc = std::max(scale, 1.0f);
    const uint32_t gx = static_cast<uint32_t>(std::max(0, static_cast<int32_t>(std::floor(p_x / sc))));
    const uint32_t gy = static_cast<uint32_t>(std::max(0, static_cast<int32_t>(std::floor(p_y / sc))));
    uint32_t h = gx * 747796405u + gy * 2891336453u + 277803737u;
    h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
    h = (h >> 22u) ^ h;
    const float u0 = static_cast<float>(h & 65535u) * (1.0f / 65535.0f);
    const float u1 = static_cast<float>((h >> 16u) & 65535u) * (1.0f / 65535.0f);
    return (u0 + u1) - 1.0f;
}

} // namespace

uint32_t CpuTileRasterizer::calculate_worker_threads(uint32_t dirty_tile_count, uint32_t cpu_cores) noexcept {
    if (cpu_cores == 0) cpu_cores = 1;
    if (dirty_tile_count <= 8) {
        return 1; // 极小局部重绘 (<= 8 瓦片，如光标闪烁): 纯单线程执行，零同步开销
    } else if (dirty_tile_count <= 64) {
        return std::clamp(cpu_cores / 4, 2u, 3u); // 中小交互 (按钮悬停/下拉菜单): 2-3 线程节能调度
    } else if (dirty_tile_count <= 400) {
        return std::clamp(cpu_cores / 2, 2u, 4u); // 局部滚动边缘/图表区域: 最多 4 线程，避免惊动全核
    } else {
        return std::clamp(cpu_cores / 2, 4u, 6u); // 全屏重绘: 上限 6 线程，兼顾高帧与低总 CPU 占用
    }
}

float CpuTileRasterizer::erf_approx(float x) noexcept {
    float x_abs = std::abs(x);
    float x2 = x_abs * x_abs;
    float t = 1.0f / (1.0f + 0.278393f * x_abs + 0.230389f * x2 +
                      0.000972f * x2 * x_abs + 0.078108f * x2 * x2);
    float t2 = t * t;
    float res = 1.0f - t2 * t2;
    return (x >= 0.0f) ? res : -res;
}

float CpuTileRasterizer::evaluate_coverage(float d) noexcept {
    return std::clamp(0.5f - d, 0.0f, 1.0f);
}

namespace {
inline float evaluate_coverage(float d) noexcept { return CpuTileRasterizer::evaluate_coverage(d); }
inline float erf_approx(float x) noexcept { return CpuTileRasterizer::erf_approx(x); }

struct FramePrim {
    const core::UiPrimitive* prim{nullptr};
    float center_x{0.0f}, center_y{0.0f};
    float half_w{0.0f}, half_h{0.0f};
    float r_tl{0.0f}, r_tr{0.0f}, r_br{0.0f}, r_bl{0.0f};
    float max_r{0.0f};
    float corner_reach{0.0f};
    bool has_shadow{false};
    float s_min_x{0.0f}, s_min_y{0.0f}, s_max_x{0.0f}, s_max_y{0.0f};
    float inv_sigma{0.0f};
    bool is_glyph{false};
    bool is_subpixel_glyph{false};
    bool is_icon{false};
    bool is_gradient{false};
    bool is_oklab_gradient{false};
    bool is_reveal{false};
    bool is_rim{false};
    bool is_acrylic{false};
    bool is_inset{false};
    bool apply_font_gamma{false};
    bool has_border{false};
    float inv_pw{0.0f}, inv_ph{0.0f};
    float ax0{0.0f}, ay0{0.0f}, dax{0.0f}, day{0.0f};
    const uint8_t* icon_pixels{nullptr};
    uint32_t icon_w{0};
    uint32_t icon_h{0};
    float font_px{13.0f};
    float fg_luma{0.0f};
    math::OkLab lab0{};
    math::OkLab lab1{};
};

inline void prepare_frame_prim(
    FramePrim& p,
    const core::UiPrimitive& prim,
    const uint8_t* atlas_pixels,
    uint32_t atlas_width,
    uint32_t atlas_height,
    const uint8_t* color_atlas_pixels,
    uint32_t color_atlas_width,
    uint32_t color_atlas_height,
    bool enable_font_gamma,
    std::span<const CpuTileRasterizer::DirectImageRef> direct_images = {}) noexcept
{
    p = FramePrim{};
    p.prim = &prim;
    p.center_x = (prim.min_x + prim.max_x) * 0.5f;
    p.center_y = (prim.min_y + prim.max_y) * 0.5f;
    p.half_w = (prim.max_x - prim.min_x) * 0.5f;
    p.half_h = (prim.max_y - prim.min_y) * 0.5f;

    const float cap_r = std::min(p.half_w, p.half_h);
    p.r_tl = std::clamp(prim.radius_top_left, 0.0f, cap_r);
    p.r_tr = std::clamp(prim.radius_top_right, 0.0f, cap_r);
    p.r_br = std::clamp(prim.radius_bottom_right, 0.0f, cap_r);
    p.r_bl = std::clamp(prim.radius_bottom_left, 0.0f, cap_r);
    p.max_r = std::max({p.r_tl, p.r_tr, p.r_br, p.r_bl});
    p.corner_reach = std::min(cap_r, p.max_r * 1.36f);
    p.has_border = (prim.border_width > 0.0f);

    const bool is_glyph = (prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::IsGlyph)) != 0;
    const bool is_subpixel_glyph = is_glyph && ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::IsSubpixelGlyph)) != 0);
    const bool is_icon = (prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::IsIcon)) != 0;
    const bool is_reveal = (prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::IsPointerReveal)) != 0;
    const bool is_rim = (prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::HasDirectionalRim)) != 0;
    const bool is_acrylic = ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::HasAcrylicGrain)) != 0) &&
                            !is_glyph && !is_icon;
    const bool is_backdrop = ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::IsBackdropFilter)) != 0) &&
                             !is_glyph && !is_icon;
    const bool is_inset = ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::HasInsetShadow)) != 0) &&
                          !is_glyph && !is_icon;
    const bool is_gradient = ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::HasLinearGradient)) != 0) &&
                             !is_glyph && !is_icon && !is_reveal && !is_rim &&
                             !is_acrylic && !is_backdrop && !is_inset;
    p.is_glyph = is_glyph;
    p.is_subpixel_glyph = is_subpixel_glyph;
    p.is_icon = is_icon;
    p.is_reveal = is_reveal;
    p.is_rim = is_rim;
    p.is_acrylic = is_acrylic;
    p.is_inset = is_inset;
    p.is_gradient = is_gradient;
    p.is_oklab_gradient = is_gradient &&
                          ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::OkLabGradient)) != 0);

    if (p.is_oklab_gradient) {
        const math::Color s0 = (prim.color_a > 1e-4f)
            ? math::Color{std::clamp(prim.color_r / prim.color_a, 0.0f, 1.0f),
                          std::clamp(prim.color_g / prim.color_a, 0.0f, 1.0f),
                          std::clamp(prim.color_b / prim.color_a, 0.0f, 1.0f), prim.color_a}
            : math::Color{0.0f, 0.0f, 0.0f, 0.0f};
        const float c1r_p = static_cast<float>(prim.atlas_u0) * (1.0f / 65535.0f);
        const float c1g_p = static_cast<float>(prim.atlas_v0) * (1.0f / 65535.0f);
        const float c1b_p = static_cast<float>(prim.atlas_u1) * (1.0f / 65535.0f);
        const float c1a_p = static_cast<float>(prim.atlas_v1) * (1.0f / 65535.0f);
        const math::Color s1 = (c1a_p > 1e-4f)
            ? math::Color{std::clamp(c1r_p / c1a_p, 0.0f, 1.0f),
                          std::clamp(c1g_p / c1a_p, 0.0f, 1.0f),
                          std::clamp(c1b_p / c1a_p, 0.0f, 1.0f), c1a_p}
            : math::Color{0.0f, 0.0f, 0.0f, 0.0f};
        const math::Color eff0 = (s0.a <= 1e-4f && s1.a > 1e-4f) ? s1 : s0;
        const math::Color eff1 = (s1.a <= 1e-4f && s0.a > 1e-4f) ? s0 : s1;
        p.lab0 = math::srgb_to_oklab(eff0);
        p.lab1 = math::srgb_to_oklab(eff1);
    }

    if (!is_gradient && !is_reveal && !is_glyph && !is_icon && !is_rim &&
        !is_acrylic && !is_backdrop && !is_inset && prim.shadow_blur > 0.0f) {
        p.has_shadow = true;
        p.s_min_x = prim.min_x - prim.shadow_spread + prim.shadow_offset_x;
        p.s_min_y = prim.min_y - prim.shadow_spread + prim.shadow_offset_y;
        p.s_max_x = prim.max_x + prim.shadow_spread + prim.shadow_offset_x;
        p.s_max_y = prim.max_y + prim.shadow_spread + prim.shadow_offset_y;
        p.inv_sigma = 1.0f / (prim.shadow_blur * 1.41421356f);
    }

    if (is_glyph || is_icon) {
        if (is_glyph) {
            p.apply_font_gamma = enable_font_gamma &&
                ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::StemDarkening)) != 0);
            p.font_px = (prim.border_width > 0.5f) ? prim.border_width : 13.0f;
            const float inv_a = (prim.color_a > 1e-4f) ? (1.0f / prim.color_a) : 0.0f;
            p.fg_luma = std::clamp(
                (0.2126f * prim.color_r + 0.7152f * prim.color_g + 0.7152f * 0.0f + 0.0722f * prim.color_b) * inv_a,
                0.0f, 1.0f);
        }
        const float pw = prim.max_x - prim.min_x;
        const float ph = prim.max_y - prim.min_y;
        const uint8_t* src_atlas = (is_icon || is_subpixel_glyph) ? color_atlas_pixels : atlas_pixels;
        uint32_t src_w = (is_icon || is_subpixel_glyph) ? color_atlas_width : atlas_width;
        uint32_t src_h = (is_icon || is_subpixel_glyph) ? color_atlas_height : atlas_height;
        if (is_icon && prim.shadow_spread == -2.0f) {
            const uint32_t dir_idx = static_cast<uint32_t>(std::max(0, static_cast<int>(prim.shadow_offset_x + 0.5f)));
            if (dir_idx < direct_images.size() && direct_images[dir_idx].rgba8_pixels) {
                src_atlas = direct_images[dir_idx].rgba8_pixels;
                src_w = direct_images[dir_idx].width;
                src_h = direct_images[dir_idx].height;
            } else {
                src_atlas = nullptr;
                src_w = src_h = 0u;
            }
        }
        if (is_icon) {
            p.icon_pixels = src_atlas;
            p.icon_w = src_w;
            p.icon_h = src_h;
        }
        if (pw > 0.001f && ph > 0.001f && src_atlas && src_w > 0 && src_h > 0) {
            p.inv_pw = 1.0f / pw;
            p.inv_ph = 1.0f / ph;
            p.ax0 = (static_cast<float>(prim.atlas_u0) * (1.0f / 65535.0f)) * static_cast<float>(src_w);
            p.ay0 = (static_cast<float>(prim.atlas_v0) * (1.0f / 65535.0f)) * static_cast<float>(src_h);
            const float ax1 = (static_cast<float>(prim.atlas_u1) * (1.0f / 65535.0f)) * static_cast<float>(src_w);
            const float ay1 = (static_cast<float>(prim.atlas_v1) * (1.0f / 65535.0f)) * static_cast<float>(src_h);
            p.dax = ax1 - p.ax0;
            p.day = ay1 - p.ay0;
        }
    }
}

void render_tile_range(
    uint32_t tile_x,
    uint32_t tile_y,
    uint32_t tile_id,
    uint32_t width,
    uint32_t height,
    std::span<const core::UiPrimitive> primitives,
    std::span<const uint32_t>          tile_indices,
    std::span<const core::TileHeader>  tile_headers,
    std::span<const core::ClipRect>    clip_rects,
    uint8_t* dst_framebuffer,
    const uint8_t* atlas_pixels,
    uint32_t atlas_width,
    uint32_t atlas_height,
    bool mica_enabled,
    const std::array<uint32_t, 16>* mica_grid,
    const uint8_t* color_atlas_pixels,
    uint32_t color_atlas_width,
    uint32_t color_atlas_height,
    bool enable_dithering,
    bool enable_font_gamma,
    bool enable_acrylic_grain,
    uint32_t min_prim_id,
    uint32_t max_prim_id,
    bool load_from_dst,
    const FramePrim* frame_prims = nullptr,
    bool output_bgra8 = false)
{
    if (tile_id >= tile_headers.size()) return;
    const uint32_t ch_r = output_bgra8 ? 2u : 0u;
    const uint32_t ch_b = output_bgra8 ? 0u : 2u;

    const bool use_mica = mica_enabled && (mica_grid != nullptr);
    const core::TileHeader header = tile_headers[tile_id];
    const uint32_t prim_count = header.primitive_count;
    const uint32_t prim_offset = header.primitive_offset;

    const uint32_t start_x = tile_x * 16;
    const uint32_t start_y = tile_y * 16;
    const uint32_t end_x = std::min(start_x + 16, width);
    const uint32_t end_y = std::min(start_y + 16, height);
    const uint32_t tile_w = end_x - start_x;
    const uint32_t tile_h = end_y - start_y;
    if (tile_w == 0 || tile_h == 0) return;

    const float tile_f_start_x = static_cast<float>(start_x);
    const float tile_f_start_y = static_cast<float>(start_y);
    const float tile_f_end_x   = static_cast<float>(end_x);
    const float tile_f_end_y   = static_cast<float>(end_y);

    // 辅助：直接用 4 角双线性步进写满整个瓦片的云母背景到 framebuffer (比逐像素解包快 ~10x)
    auto fill_mica_to_fb = [&]() {
        const float inv_w = 1.0f / std::max(1.0f, static_cast<float>(width));
        const float inv_h = 1.0f / std::max(1.0f, static_cast<float>(height));
        float r00, g00, b00, a00, r10, g10, b10, a10, r01, g01, b01, a01, r11, g11, b11, a11;
        sample_mica_corner(tile_f_start_x + 0.5f, tile_f_start_y + 0.5f, inv_w, inv_h, *mica_grid, r00, g00, b00, a00);
        sample_mica_corner(tile_f_end_x - 0.5f,   tile_f_start_y + 0.5f, inv_w, inv_h, *mica_grid, r10, g10, b10, a10);
        sample_mica_corner(tile_f_start_x + 0.5f, tile_f_end_y - 0.5f,   inv_w, inv_h, *mica_grid, r01, g01, b01, a01);
        sample_mica_corner(tile_f_end_x - 0.5f,   tile_f_end_y - 0.5f,   inv_w, inv_h, *mica_grid, r11, g11, b11, a11);
        const float inv_tw = (tile_w > 1) ? (1.0f / static_cast<float>(tile_w - 1)) : 0.0f;
        const float inv_th = (tile_h > 1) ? (1.0f / static_cast<float>(tile_h - 1)) : 0.0f;
        for (uint32_t ly = 0; ly < tile_h; ++ly) {
            float ty = static_cast<float>(ly) * inv_th;
            float rl = r00 + (r01 - r00) * ty, rr = r10 + (r11 - r10) * ty;
            float gl = g00 + (g01 - g00) * ty, gr = g10 + (g11 - g10) * ty;
            float bl = b00 + (b01 - b00) * ty, br = b10 + (b11 - b10) * ty;
            float al = a00 + (a01 - a00) * ty, ar = a10 + (a11 - a10) * ty;
            float dr = (rr - rl) * inv_tw, dg = (gr - gl) * inv_tw, db = (br - bl) * inv_tw, da = (ar - al) * inv_tw;
            uint8_t* row_dst = dst_framebuffer + (static_cast<size_t>(start_y + ly) * width + start_x) * 4;
            if (enable_dithering || enable_acrylic_grain) {
                const uint32_t py = start_y + ly;
                constexpr float kInv255 = 1.0f / 255.0f;
                for (uint32_t lx = 0; lx < tile_w; ++lx) {
                    const float g_off = enable_acrylic_grain
                        ? (eval_acrylic_grain(static_cast<float>(start_x + lx) + 0.5f, static_cast<float>(py) + 0.5f, 1.0f) * 0.018f * al)
                        : 0.0f;
                    const float dither = (enable_dithering && al > 0.0f) ? ((eval_ign(start_x + lx, py) - 0.5f) * kInv255) : 0.0f;
                    const float base_r = std::clamp(rl + g_off, 0.0f, al);
                    const float base_g = std::clamp(gl + g_off, 0.0f, al);
                    const float base_b = std::clamp(bl + g_off, 0.0f, al);
                    row_dst[ch_r] = static_cast<uint8_t>(std::clamp(base_r + dither, 0.0f, 1.0f) * 255.0f + 0.5f);
                    row_dst[1]    = static_cast<uint8_t>(std::clamp(base_g + dither, 0.0f, 1.0f) * 255.0f + 0.5f);
                    row_dst[ch_b] = static_cast<uint8_t>(std::clamp(base_b + dither, 0.0f, 1.0f) * 255.0f + 0.5f);
                    row_dst[3]    = static_cast<uint8_t>(std::clamp(al, 0.0f, 1.0f) * 255.0f + 0.5f);
                    rl += dr; gl += dg; bl += db; al += da;
                    row_dst += 4;
                }
            } else {
                for (uint32_t lx = 0; lx < tile_w; ++lx) {
                    row_dst[ch_r] = static_cast<uint8_t>(std::clamp(rl * 255.0f + 0.5f, 0.0f, 255.0f));
                    row_dst[1]    = static_cast<uint8_t>(std::clamp(gl * 255.0f + 0.5f, 0.0f, 255.0f));
                    row_dst[ch_b] = static_cast<uint8_t>(std::clamp(bl * 255.0f + 0.5f, 0.0f, 255.0f));
                    row_dst[3]    = static_cast<uint8_t>(std::clamp(al * 255.0f + 0.5f, 0.0f, 255.0f));
                    rl += dr; gl += dg; bl += db; al += da;
                    row_dst += 4;
                }
            }
        }
    };

    // 0. 空瓦片极速早出
    if (prim_count == 0) {
        if (load_from_dst) return;
        if (!use_mica) {
            for (uint32_t py = start_y; py < end_y; ++py) {
                uint32_t* row_dst = reinterpret_cast<uint32_t*>(dst_framebuffer + (static_cast<size_t>(py) * width + start_x) * 4);
                std::fill_n(row_dst, tile_w, 0u);
            }
            return;
        }
        fill_mica_to_fb();
        return;
    }

    // 1. 瓦片级图元引用表 (复用帧级预计算 FramePrim + 裁剪粗判 + 空心边框剔除 + 不透明覆盖早出)
    struct TilePrimRef {
        const FramePrim* fp{nullptr};
        uint8_t clip_mode{0}; // 0: 无裁剪/全在内; 1: 纯整像素轴对齐矩形裁剪(可走 Fast-8bit); 2: 圆角/羽化/亚像素裁剪
        uint8_t full_tile_cover{0};
        uint8_t clip_x0{0};
        uint8_t clip_y0{0};
        uint8_t clip_x1{16};
        uint8_t clip_y1{16};
    };

    TilePrimRef stack_refs[64];
    TilePrimRef* tile_refs = stack_refs;
    if (prim_count > 64u) {
        KT_THREAD_LOCAL std::vector<TilePrimRef> overflow_refs;
        if (overflow_refs.size() < prim_count) {
            overflow_refs.resize(prim_count);
        }
        tile_refs = overflow_refs.data();
    }
    KT_THREAD_LOCAL std::vector<FramePrim> tl_fallback_prims;
    if (!frame_prims && tl_fallback_prims.size() < prim_count) {
        tl_fallback_prims.resize(prim_count);
    }

    uint32_t active_prim_count = 0;
    int32_t last_opaque_cover = -1;

    for (uint32_t i = 0; i < prim_count; ++i) {
        uint32_t prim_idx = tile_indices[prim_offset + i];
        if (prim_idx < min_prim_id || prim_idx >= max_prim_id) continue;
        const auto& prim = primitives[prim_idx];
        if (load_from_dst && (prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::IsBackdropFilter)) != 0) continue;

        const FramePrim* fp = nullptr;
        if (frame_prims) {
            fp = &frame_prims[prim_idx];
        } else {
            prepare_frame_prim(tl_fallback_prims[active_prim_count], prim,
                               atlas_pixels, atlas_width, atlas_height,
                               color_atlas_pixels, color_atlas_width, color_atlas_height,
                               enable_font_gamma);
            fp = &tl_fallback_prims[active_prim_count];
        }

        // 空心描边整瓦片剔除：当瓦片严格落在描边内接空心矩形内时 100% 不可见，零像素计算
        if (fp->has_border && !fp->has_shadow && !fp->is_reveal && !fp->is_rim &&
            !fp->is_glyph && !fp->is_icon && !fp->is_inset) {
            const float inner_inset = prim.border_width + fp->corner_reach + 1.0f;
            if (prim.min_x + inner_inset <= tile_f_start_x &&
                prim.max_x - inner_inset >= tile_f_end_x &&
                prim.min_y + inner_inset <= tile_f_start_y &&
                prim.max_y - inner_inset >= tile_f_end_y) {
                continue;
            }
        }

        // 指针光影 (IsPointerReveal) 整瓦片圆外剔除与空心描边内部剔除：零像素计算，且不破坏 Fast-8bit 资格
        if (fp->is_reveal) {
            const float reveal_radius = prim.shadow_blur;
            if (reveal_radius <= 0.001f) continue;
            const float near_rx = std::clamp(prim.shadow_offset_x, tile_f_start_x, tile_f_end_x);
            const float near_ry = std::clamp(prim.shadow_offset_y, tile_f_start_y, tile_f_end_y);
            const float dnx = near_rx - prim.shadow_offset_x;
            const float dny = near_ry - prim.shadow_offset_y;
            if (dnx * dnx + dny * dny >= reveal_radius * reveal_radius) {
                continue;
            }
            const bool is_edge = (prim.border_width > 0.0f) ||
                                 ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::HasBorder)) != 0);
            if (is_edge) {
                bool has_reveal_clip_bounds = false;
                if (prim.clip_index != core::INVALID_INDEX_U16 && prim.clip_index < clip_rects.size()) {
                    has_reveal_clip_bounds = ((clip_rects[prim.clip_index].flags & core::kClipFlagRevealBounds) != 0u);
                }
                if (!has_reveal_clip_bounds) {
                    const float bw = (prim.border_width > 0.0f) ? prim.border_width : 1.0f;
                    const float inner_inset = bw + fp->corner_reach + 1.0f;
                    if (prim.min_x + inner_inset <= tile_f_start_x &&
                        prim.max_x - inner_inset >= tile_f_end_x &&
                        prim.min_y + inner_inset <= tile_f_start_y &&
                        prim.max_y - inner_inset >= tile_f_end_y) {
                        continue;
                    }
                }
            }
        }

        uint8_t clip_mode = 0;
        int32_t rect_cx0 = 0;
        int32_t rect_cy0 = 0;
        int32_t rect_cx1 = static_cast<int32_t>(tile_w);
        int32_t rect_cy1 = static_cast<int32_t>(tile_h);
        if (prim.clip_index != core::INVALID_INDEX_U16 && prim.clip_index < clip_rects.size()) {
            uint32_t curr_clip = prim.clip_index;
            bool culled_away = false;
            uint32_t safety = 0;
            while (curr_clip != core::INVALID_INDEX_U32 && curr_clip < clip_rects.size() && safety < 64) {
                ++safety;
                const auto& clip = clip_rects[curr_clip];
                if (tile_f_end_x <= clip.min_x || tile_f_start_x >= clip.max_x ||
                    tile_f_end_y <= clip.min_y || tile_f_start_y >= clip.max_y)
                {
                    culled_away = true;
                    break;
                }
                bool tile_fully_inside = false;
                if (clip.corner_radius > 0.001f) {
                    const float ccx = (clip.min_x + clip.max_x) * 0.5f;
                    const float ccy = (clip.min_y + clip.max_y) * 0.5f;
                    const float chw = (clip.max_x - clip.min_x) * 0.5f;
                    const float chh = (clip.max_y - clip.min_y) * 0.5f;
                    const float cr_c = std::min(clip.corner_radius, std::min(chw, chh));
                    // 凸集最近点在圆角外 -> 整瓦片 100% 剔除
                    const float near_x = std::clamp(ccx, tile_f_start_x, tile_f_end_x);
                    const float near_y = std::clamp(ccy, tile_f_start_y, tile_f_end_y);
                    const float d_near = eval_squircle_box_distance(std::abs(near_x - ccx), std::abs(near_y - ccy), chw, chh, cr_c);
                    if (d_near >= 0.5f) {
                        culled_away = true;
                        break;
                    }
                    // 凸集最远点在圆角内且距边界 >= 0.5px -> 整瓦片 100% 在圆角内 (免每像素 eval_clip_alpha)
                    if ((clip.flags & 6u) == 0u &&
                        tile_f_start_x >= clip.min_x && tile_f_end_x <= clip.max_x &&
                        tile_f_start_y >= clip.min_y && tile_f_end_y <= clip.max_y) {
                        const float far_dx = std::max(std::abs(tile_f_start_x - ccx), std::abs(tile_f_end_x - ccx));
                        const float far_dy = std::max(std::abs(tile_f_start_y - ccy), std::abs(tile_f_end_y - ccy));
                        const float d_far = eval_squircle_box_distance(far_dx, far_dy, chw, chh, cr_c);
                        tile_fully_inside = (d_far <= -0.5f);
                    }
                    if (!tile_fully_inside) {
                        clip_mode = 2;
                    }
                } else {
                    tile_fully_inside = (tile_f_start_x >= clip.min_x &&
                                         tile_f_end_x <= clip.max_x &&
                                         tile_f_start_y >= clip.min_y &&
                                         tile_f_end_y <= clip.max_y &&
                                         (clip.flags & 6u) == 0u);
                    if (!tile_fully_inside) {
                        if ((clip.flags & 6u) == 0u && clip_mode < 2) {
                            const float r_x0 = std::round(clip.min_x);
                            const float r_y0 = std::round(clip.min_y);
                            const float r_x1 = std::round(clip.max_x);
                            const float r_y1 = std::round(clip.max_y);
                            if (std::abs(clip.min_x - r_x0) < 0.02f && std::abs(clip.min_y - r_y0) < 0.02f &&
                                std::abs(clip.max_x - r_x1) < 0.02f && std::abs(clip.max_y - r_y1) < 0.02f) {
                                rect_cx0 = std::max<int32_t>(rect_cx0, static_cast<int32_t>(r_x0) - static_cast<int32_t>(start_x));
                                rect_cy0 = std::max<int32_t>(rect_cy0, static_cast<int32_t>(r_y0) - static_cast<int32_t>(start_y));
                                rect_cx1 = std::min<int32_t>(rect_cx1, static_cast<int32_t>(r_x1) - static_cast<int32_t>(start_x));
                                rect_cy1 = std::min<int32_t>(rect_cy1, static_cast<int32_t>(r_y1) - static_cast<int32_t>(start_y));
                                if (rect_cx0 >= rect_cx1 || rect_cy0 >= rect_cy1) {
                                    culled_away = true;
                                    break;
                                }
                                clip_mode = 1;
                            } else {
                                clip_mode = 2;
                            }
                        } else {
                            clip_mode = 2;
                        }
                    }
                }
                curr_clip = clip.parent_index;
            }
            if (culled_away) continue;
        }

        uint8_t full_cover = 0;
        if (!fp->is_glyph && !fp->is_icon && !fp->is_gradient && !fp->is_reveal && !fp->is_rim &&
            !fp->is_acrylic && !fp->is_inset && clip_mode == 0 && !fp->has_border &&
            (!fp->has_shadow || prim.color_a >= 0.999f)) {
            // 判定是否完全覆盖本 16x16 瓦片 (带阴影但不透明的卡片内部同样 100% 盖住底层与自身阴影)
            const float margin = fp->max_r + 0.5f;
            if (prim.min_x + margin <= tile_f_start_x + 0.5f &&
                prim.max_x - margin >= tile_f_end_x - 0.5f &&
                prim.min_y + margin <= tile_f_start_y + 0.5f &&
                prim.max_y - margin >= tile_f_end_y - 0.5f)
            {
                full_cover = 1;
                if (prim.color_a >= 0.999f) {
                    last_opaque_cover = static_cast<int32_t>(active_prim_count);
                }
            }
        }

        tile_refs[active_prim_count++] = TilePrimRef{
            fp, clip_mode, full_cover,
            static_cast<uint8_t>(rect_cx0), static_cast<uint8_t>(rect_cy0),
            static_cast<uint8_t>(rect_cx1), static_cast<uint8_t>(rect_cy1)
        };
    }

    if (active_prim_count == 0) {
        if (load_from_dst) return;
        if (!use_mica) {
            for (uint32_t py = start_y; py < end_y; ++py) {
                uint32_t* row_dst = reinterpret_cast<uint32_t*>(dst_framebuffer + (static_cast<size_t>(py) * width + start_x) * 4);
                std::fill_n(row_dst, tile_w, 0u);
            }
            return;
        }
        fill_mica_to_fb();
        return;
    }

    // 1.5 若最后一个有效图元就是完全覆盖本瓦片的实心不透明矩形，直接 memset 级填充早出
    // (开启抖动时，仅当三通道均接近精确 8-bit 整数值时才走快路径，保证亚量化半色阶仍受 IGN 抖动保护)
    if (last_opaque_cover == static_cast<int32_t>(active_prim_count - 1)) {
        const auto& prim = *tile_refs[last_opaque_cover].fp->prim;
        const float rf = prim.color_r * 255.0f;
        const float gf = prim.color_g * 255.0f;
        const float bf = prim.color_b * 255.0f;
        const bool exact_u8 = !enable_dithering ||
            (std::abs(rf - std::round(rf)) < 0.01f &&
             std::abs(gf - std::round(gf)) < 0.01f &&
             std::abs(bf - std::round(bf)) < 0.01f);
        if (exact_u8) {
            uint32_t r = static_cast<uint32_t>(std::clamp(rf + 0.5f, 0.0f, 255.0f));
            uint32_t g = static_cast<uint32_t>(std::clamp(gf + 0.5f, 0.0f, 255.0f));
            uint32_t b = static_cast<uint32_t>(std::clamp(bf + 0.5f, 0.0f, 255.0f));
            uint32_t pixel_val = output_bgra8
                ? (b | (g << 8) | (r << 16) | (255u << 24))
                : (r | (g << 8) | (b << 16) | (255u << 24));
            for (uint32_t py = start_y; py < end_y; ++py) {
                uint32_t* row_dst = reinterpret_cast<uint32_t*>(dst_framebuffer + (static_cast<size_t>(py) * width + start_x) * 4);
                std::fill_n(row_dst, tile_w, pixel_val);
            }
            return;
        }
    }

    // 1.8 Fast-8bit 整数 SIMD 瓦片快速通道 (1 KB uint32_t[256] 驻留 L1，零浮点混合、零打包，直接 memcpy 写回 BGRA8)
    // 全面覆盖 Mica 背景、常规实色/半透明矩形、全覆盖层、1:1 清晰文字与 1:1 彩色图集/直通图表，大幅降低 CPU 占用
    if (output_bgra8 && !load_from_dst && (!use_mica || !enable_acrylic_grain)) {
        const uint32_t fast_start = (last_opaque_cover >= 0) ? static_cast<uint32_t>(last_opaque_cover + 1) : 0u;
        bool can_fast8 = true;
        for (uint32_t i = fast_start; i < active_prim_count; ++i) {
            const auto& ref = tile_refs[i];
            const auto& fp = *ref.fp;
            constexpr uint16_t kFast8AllowedFlags =
                static_cast<uint16_t>(core::PrimitiveFlags::IsIcon) |
                static_cast<uint16_t>(core::PrimitiveFlags::IsGlyph) |
                static_cast<uint16_t>(core::PrimitiveFlags::IsSubpixelGlyph) |
                static_cast<uint16_t>(core::PrimitiveFlags::StemDarkening) |
                static_cast<uint16_t>(core::PrimitiveFlags::IsPointerReveal) |
                static_cast<uint16_t>(core::PrimitiveFlags::HasBorder);
            if (ref.clip_mode > 1 || fp.is_gradient || fp.is_rim ||
                fp.is_acrylic || fp.is_inset || fp.has_shadow ||
                (fp.prim->flags & ~kFast8AllowedFlags) != 0u) {
                can_fast8 = false;
                break;
            }
            if (fp.is_reveal) {
                const auto& pr = *fp.prim;
                const bool is_edge = (pr.border_width > 0.0f) ||
                                     ((pr.flags & static_cast<uint16_t>(core::PrimitiveFlags::HasBorder)) != 0);
                bool has_reveal_clip_bounds = false;
                if (pr.clip_index != core::INVALID_INDEX_U16 && pr.clip_index < clip_rects.size()) {
                    has_reveal_clip_bounds = ((clip_rects[pr.clip_index].flags & core::kClipFlagRevealBounds) != 0u);
                }
                const float inset = fp.corner_reach + 1.0f;
                const bool tile_strictly_inside =
                    !is_edge && !has_reveal_clip_bounds &&
                    pr.min_x + inset <= tile_f_start_x &&
                    pr.max_x - inset >= tile_f_end_x &&
                    pr.min_y + inset <= tile_f_start_y &&
                    pr.max_y - inset >= tile_f_end_y;
                if (!tile_strictly_inside) {
                    can_fast8 = false;
                    break;
                }
            } else if (fp.is_glyph) {
                const uint8_t* g_pix = fp.is_subpixel_glyph ? color_atlas_pixels : atlas_pixels;
                const uint32_t g_w = fp.is_subpixel_glyph ? color_atlas_width : atlas_width;
                const uint32_t g_h = fp.is_subpixel_glyph ? color_atlas_height : atlas_height;
                if (!g_pix || g_w == 0 || g_h == 0 || fp.inv_pw <= 0.0f) {
                    can_fast8 = false;
                    break;
                }
                const float step_x = fp.inv_pw * fp.dax;
                const float step_y = fp.inv_ph * fp.day;
                if (std::abs(step_x - 1.0f) >= 0.002f || std::abs(step_y - 1.0f) >= 0.002f) {
                    can_fast8 = false;
                    break;
                }
            } else if (fp.is_icon) {
                if (!fp.icon_pixels || fp.icon_w == 0 || fp.icon_h == 0 ||
                    fp.max_r > 0.001f || fp.inv_pw <= 0.0f) {
                    can_fast8 = false;
                    break;
                }
                const float step_x = fp.inv_pw * fp.dax;
                const float step_y = fp.inv_ph * fp.day;
                const auto& pr = *fp.prim;
                if (std::abs(step_x - 1.0f) >= 0.002f || std::abs(step_y - 1.0f) >= 0.002f ||
                    pr.color_r < 0.999f || pr.color_g < 0.999f || pr.color_b < 0.999f || pr.color_a < 0.999f) {
                    can_fast8 = false;
                    break;
                }
            }
        }

        if (can_fast8) {
            alignas(16) uint32_t tile_px[256];
            auto pack_bgra = [](float r, float g, float b, float a) noexcept -> uint32_t {
                const uint32_t ur = static_cast<uint32_t>(std::clamp(r * 255.0f + 0.5f, 0.0f, 255.0f));
                const uint32_t ug = static_cast<uint32_t>(std::clamp(g * 255.0f + 0.5f, 0.0f, 255.0f));
                const uint32_t ub = static_cast<uint32_t>(std::clamp(b * 255.0f + 0.5f, 0.0f, 255.0f));
                const uint32_t ua = static_cast<uint32_t>(std::clamp(a * 255.0f + 0.5f, 0.0f, 255.0f));
                return ub | (ug << 8) | (ur << 16) | (ua << 24);
            };
            auto blend_u32_premul = [](uint32_t dst, uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa) noexcept -> uint32_t {
                if (sa >= 255u) return sb | (sg << 8) | (sr << 16) | (255u << 24);
                if (sa == 0u) return dst;
                const uint32_t inv_a = 255u - sa;
                const uint32_t db = dst & 0xFFu;
                const uint32_t dg = (dst >> 8) & 0xFFu;
                const uint32_t dr = (dst >> 16) & 0xFFu;
                const uint32_t da = (dst >> 24) & 0xFFu;
                const uint32_t ob = std::min<uint32_t>(255u, sb + ((db * inv_a + 128u) * 257u >> 16));
                const uint32_t og = std::min<uint32_t>(255u, sg + ((dg * inv_a + 128u) * 257u >> 16));
                const uint32_t or_ = std::min<uint32_t>(255u, sr + ((dr * inv_a + 128u) * 257u >> 16));
                const uint32_t oa = std::min<uint32_t>(255u, sa + ((da * inv_a + 128u) * 257u >> 16));
                return ob | (og << 8) | (or_ << 16) | (oa << 24);
            };

            const uint32_t total_px = tile_h * 16u;
            if (last_opaque_cover >= 0) {
                const auto& base = *tile_refs[last_opaque_cover].fp->prim;
                const uint32_t base_px = pack_bgra(base.color_r, base.color_g, base.color_b, base.color_a);
#if KT_CPU_HAS_SSE2
                const __m128i vbase = _mm_set1_epi32(static_cast<int>(base_px));
                for (uint32_t k = 0; k < total_px; k += 4u) {
                    _mm_store_si128(reinterpret_cast<__m128i*>(tile_px + k), vbase);
                }
#else
                std::fill_n(tile_px, total_px, base_px);
#endif
            } else if (use_mica) {
                // 16.16 定点整数双线性 Mica 初始化 (BGRA8，免除 4KB 浮点缓冲与写回打包)
                const float inv_w = 1.0f / std::max(1.0f, static_cast<float>(width));
                const float inv_h = 1.0f / std::max(1.0f, static_cast<float>(height));
                float r00, g00, b00, a00, r10, g10, b10, a10, r01, g01, b01, a01, r11, g11, b11, a11;
                sample_mica_corner(tile_f_start_x + 0.5f, tile_f_start_y + 0.5f, inv_w, inv_h, *mica_grid, r00, g00, b00, a00);
                sample_mica_corner(tile_f_end_x - 0.5f,   tile_f_start_y + 0.5f, inv_w, inv_h, *mica_grid, r10, g10, b10, a10);
                sample_mica_corner(tile_f_start_x + 0.5f, tile_f_end_y - 0.5f,   inv_w, inv_h, *mica_grid, r01, g01, b01, a01);
                sample_mica_corner(tile_f_end_x - 0.5f,   tile_f_end_y - 0.5f,   inv_w, inv_h, *mica_grid, r11, g11, b11, a11);
                const float inv_tw = (tile_w > 1) ? (1.0f / static_cast<float>(tile_w - 1)) : 0.0f;
                const float inv_th = (tile_h > 1) ? (1.0f / static_cast<float>(tile_h - 1)) : 0.0f;
                for (uint32_t ly = 0; ly < tile_h; ++ly) {
                    const float ty = static_cast<float>(ly) * inv_th;
                    const float rl = (r00 + (r01 - r00) * ty) * 255.0f;
                    const float rr = (r10 + (r11 - r10) * ty) * 255.0f;
                    const float gl = (g00 + (g01 - g00) * ty) * 255.0f;
                    const float gr = (g10 + (g11 - g10) * ty) * 255.0f;
                    const float bl = (b00 + (b01 - b00) * ty) * 255.0f;
                    const float br = (b10 + (b11 - b10) * ty) * 255.0f;
                    const float al = (a00 + (a01 - a00) * ty) * 255.0f;
                    const float ar = (a10 + (a11 - a10) * ty) * 255.0f;
                    int32_t cr = static_cast<int32_t>(rl * 65536.0f + 32768.0f);
                    int32_t cg = static_cast<int32_t>(gl * 65536.0f + 32768.0f);
                    int32_t cb = static_cast<int32_t>(bl * 65536.0f + 32768.0f);
                    int32_t ca = static_cast<int32_t>(al * 65536.0f + 32768.0f);
                    const int32_t dr = static_cast<int32_t>((rr - rl) * inv_tw * 65536.0f);
                    const int32_t dg = static_cast<int32_t>((gr - gl) * inv_tw * 65536.0f);
                    const int32_t db = static_cast<int32_t>((br - bl) * inv_tw * 65536.0f);
                    const int32_t da = static_cast<int32_t>((ar - al) * inv_tw * 65536.0f);
                    uint32_t* row = tile_px + ly * 16u;
                    for (uint32_t lx = 0; lx < tile_w; ++lx) {
                        const uint32_t ub = static_cast<uint32_t>(std::clamp(cb >> 16, 0, 255));
                        const uint32_t ug = static_cast<uint32_t>(std::clamp(cg >> 16, 0, 255));
                        const uint32_t ur = static_cast<uint32_t>(std::clamp(cr >> 16, 0, 255));
                        const uint32_t ua = static_cast<uint32_t>(std::clamp(ca >> 16, 0, 255));
                        row[lx] = ub | (ug << 8) | (ur << 16) | (ua << 24);
                        cr += dr; cg += dg; cb += db; ca += da;
                    }
                }
            } else {
                std::memset(tile_px, 0, static_cast<size_t>(total_px) * 4u);
            }

            // 预计算 256 项深/浅色字形 StemDarkening 整数 Gamma LUT (零 pow、零 sRGB/Linear 互转)
            struct FastGlyphLuts {
                uint8_t dark_on_light[256]{};
                uint8_t light_on_dark[256]{};
                FastGlyphLuts() {
                    for (int i = 0; i < 256; ++i) {
                        const float c = static_cast<float>(i) / 255.0f;
                        dark_on_light[i] = static_cast<uint8_t>(std::clamp(std::pow(c, 0.78f) * 255.0f + 0.5f, 0.0f, 255.0f));
                        light_on_dark[i] = static_cast<uint8_t>(std::clamp(std::pow(c, 1.08f) * 255.0f + 0.5f, 0.0f, 255.0f));
                    }
                }
            };
            static const FastGlyphLuts kFastGlyphLuts{};

#if KT_CPU_HAS_SSE2
            const __m128i v_zero_i = _mm_setzero_si128();
            const __m128i v_128_i  = _mm_set1_epi16(128);
            auto blend_span_sse2 = [&](uint32_t* dst, uint32_t count, uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa) noexcept {
                if (sa >= 255u) {
                    const uint32_t px = sb | (sg << 8) | (sr << 16) | (255u << 24);
                    const __m128i vpx = _mm_set1_epi32(static_cast<int>(px));
                    uint32_t x = 0;
                    for (; x + 4u <= count; x += 4u) {
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), vpx);
                    }
                    for (; x < count; ++x) dst[x] = px;
                    return;
                }
                if (sa == 0u) return;
                const uint32_t src_px = sb | (sg << 8) | (sr << 16) | (sa << 24);
                const __m128i vsrc_lo = _mm_unpacklo_epi8(_mm_set1_epi32(static_cast<int>(src_px)), v_zero_i);
                const __m128i vinv_a  = _mm_set1_epi16(static_cast<short>(255u - sa));
                uint32_t x = 0;
                for (; x + 2u <= count; x += 2u) {
                    __m128i d2 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(dst + x));
                    __m128i d16 = _mm_unpacklo_epi8(d2, v_zero_i);
                    __m128i mul = _mm_add_epi16(_mm_mullo_epi16(d16, vinv_a), v_128_i);
                    __m128i div = _mm_srli_epi16(_mm_add_epi16(mul, _mm_srli_epi16(mul, 8)), 8);
                    __m128i sum = _mm_add_epi16(vsrc_lo, div);
                    __m128i packed = _mm_packus_epi16(sum, v_zero_i);
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + x), packed);
                }
                if (x < count) {
                    dst[x] = blend_u32_premul(dst[x], sr, sg, sb, sa);
                }
            };
#endif

            for (uint32_t i = fast_start; i < active_prim_count; ++i) {
                const auto& ref = tile_refs[i];
                const auto& fp = *ref.fp;
                const auto& prim = *fp.prim;
                if (fp.is_reveal) {
                    const float reveal_radius = prim.shadow_blur;
                    const float r_sq = reveal_radius * reveal_radius;
                    const float inv_radius = 1.0f / reveal_radius;
                    const float cursor_x = prim.shadow_offset_x;
                    const float cursor_y = prim.shadow_offset_y;
                    const float intensity = (prim.shadow_spread > 0.0f) ? prim.shadow_spread : 1.0f;
                    const float cr255 = prim.color_r * 255.0f;
                    const float cg255 = prim.color_g * 255.0f;
                    const float cb255 = prim.color_b * 255.0f;
                    const float ca255 = prim.color_a * 255.0f;
                    for (uint32_t ly = ref.clip_y0; ly < ref.clip_y1; ++ly) {
                        const float dy_r = (tile_f_start_y + static_cast<float>(ly) + 0.5f) - cursor_y;
                        const float dy2 = dy_r * dy_r;
                        if (dy2 >= r_sq) continue;
                        uint32_t* row = tile_px + ly * 16u;
                        for (uint32_t lx = ref.clip_x0; lx < ref.clip_x1; ++lx) {
                            const float dx_r = (tile_f_start_x + static_cast<float>(lx) + 0.5f) - cursor_x;
                            const float d2 = dx_r * dx_r + dy2;
                            if (d2 >= r_sq) continue;
                            const float u = 1.0f - std::sqrt(d2) * inv_radius;
                            const float cov = std::min(1.0f, u * u * intensity);
                            const uint32_t sa = static_cast<uint32_t>(ca255 * cov + 0.5f);
                            if (sa == 0u) continue;
                            const uint32_t sr = static_cast<uint32_t>(cr255 * cov + 0.5f);
                            const uint32_t sg = static_cast<uint32_t>(cg255 * cov + 0.5f);
                            const uint32_t sb = static_cast<uint32_t>(cb255 * cov + 0.5f);
                            row[lx] = blend_u32_premul(row[lx], sr, sg, sb, sa);
                        }
                    }
                    continue;
                }
                if (ref.full_tile_cover) {
                    const uint32_t sr = static_cast<uint32_t>(std::clamp(prim.color_r * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t sg = static_cast<uint32_t>(std::clamp(prim.color_g * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t sb = static_cast<uint32_t>(std::clamp(prim.color_b * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t sa = static_cast<uint32_t>(std::clamp(prim.color_a * 255.0f + 0.5f, 0.0f, 255.0f));
#if KT_CPU_HAS_SSE2
                    if (tile_w == 16u) {
                        blend_span_sse2(tile_px, total_px, sr, sg, sb, sa);
                    } else {
                        for (uint32_t ly = 0; ly < tile_h; ++ly) {
                            blend_span_sse2(tile_px + ly * 16u, tile_w, sr, sg, sb, sa);
                        }
                    }
#else
                    for (uint32_t ly = 0; ly < tile_h; ++ly) {
                        uint32_t* row = tile_px + ly * 16u;
                        for (uint32_t lx = 0; lx < tile_w; ++lx) {
                            row[lx] = blend_u32_premul(row[lx], sr, sg, sb, sa);
                        }
                    }
#endif
                    continue;
                }

                const int32_t ix0 = std::max<int32_t>(static_cast<int32_t>(ref.clip_x0), static_cast<int32_t>(std::floor(prim.min_x - tile_f_start_x)));
                const int32_t iy0 = std::max<int32_t>(static_cast<int32_t>(ref.clip_y0), static_cast<int32_t>(std::floor(prim.min_y - tile_f_start_y)));
                const int32_t ix1 = std::min<int32_t>(static_cast<int32_t>(ref.clip_x1), static_cast<int32_t>(std::ceil(prim.max_x - tile_f_start_x)));
                const int32_t iy1 = std::min<int32_t>(static_cast<int32_t>(ref.clip_y1), static_cast<int32_t>(std::ceil(prim.max_y - tile_f_start_y)));
                if (ix0 >= ix1 || iy0 >= iy1) continue;

                if (fp.is_subpixel_glyph) {
                    // Direct2D / Skia 标准 Gamma 1.8 + Enhanced Contrast ClearType 查找表 (常驻 L1，无双重 Gamma)
                    struct CtGamma18Luts {
                        uint16_t to_lin[256];
                        uint8_t to_srgb[4096];
                        uint8_t contrast_dark[256];
                        CtGamma18Luts() noexcept {
                            for (int i = 0; i < 256; ++i) {
                                const double u = static_cast<double>(i) / 255.0;
                                to_lin[i] = static_cast<uint16_t>(std::lround(std::pow(u, 1.8) * 4095.0));
                                const double ec = (u * 1.5) / (u * 0.5 + 1.0);
                                contrast_dark[i] = static_cast<uint8_t>(std::clamp<long>(std::lround(ec * 255.0), 0, 255));
                            }
                            for (int i = 0; i < 4096; ++i) {
                                const double u = static_cast<double>(i) / 4095.0;
                                to_srgb[i] = static_cast<uint8_t>(std::clamp<long>(std::lround(std::pow(u, 1.0 / 1.8) * 255.0), 0, 255));
                            }
                        }
                    };
                    static const CtGamma18Luts kCt18;

                    const int32_t aw_m1 = static_cast<int32_t>(color_atlas_width) - 1;
                    const int32_t ah_m1 = static_cast<int32_t>(color_atlas_height) - 1;
                    const int32_t base_sx = static_cast<int32_t>(std::lround(fp.ax0 + (tile_f_start_x + static_cast<float>(ix0) + 0.5f - prim.min_x) - 0.5f));
                    const int32_t base_sy = static_cast<int32_t>(std::lround(fp.ay0 + (tile_f_start_y + static_cast<float>(iy0) + 0.5f - prim.min_y) - 0.5f));
                    const float inv_fa = (prim.color_a > 1e-4f) ? (1.0f / prim.color_a) : 0.0f;
                    const uint32_t fg_r_s = static_cast<uint32_t>(std::clamp(prim.color_r * inv_fa * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t fg_g_s = static_cast<uint32_t>(std::clamp(prim.color_g * inv_fa * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t fg_b_s = static_cast<uint32_t>(std::clamp(prim.color_b * inv_fa * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t fg_r_lin = kCt18.to_lin[fg_r_s];
                    const uint32_t fg_g_lin = kCt18.to_lin[fg_g_s];
                    const uint32_t fg_b_lin = kCt18.to_lin[fg_b_s];
                    const uint32_t fg_a = static_cast<uint32_t>(std::clamp(prim.color_a * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t fg_luma_u8 = static_cast<uint32_t>(std::clamp(fp.fg_luma * 255.0f + 0.5f, 0.0f, 255.0f));
                    for (int32_t ly = iy0; ly < iy1; ++ly) {
                        const int32_t sy = std::clamp(base_sy + (ly - iy0), 0, ah_m1);
                        const uint8_t* arow = color_atlas_pixels + static_cast<size_t>(sy) * color_atlas_width * 4u;
                        uint32_t* drow = tile_px + static_cast<uint32_t>(ly) * 16u;
                        for (int32_t lx = ix0; lx < ix1; ++lx) {
                            const int32_t sx = std::clamp(base_sx + (lx - ix0), 0, aw_m1);
                            const uint8_t* cp = arow + static_cast<size_t>(sx) * 4u;
                            uint32_t mr = cp[0], mg = cp[1], mb = cp[2];
                            if ((mr | mg | mb) == 0u) continue;
                            const uint32_t dst = drow[lx];
                            const uint32_t db = dst & 255u;
                            const uint32_t dg = (dst >> 8) & 255u;
                            const uint32_t dr = (dst >> 16) & 255u;
                            const uint32_t da = (dst >> 24) & 255u;
                            if (fp.apply_font_gamma) {
                                const uint32_t bg_luma_u8 = (dr * 54u + dg * 183u + db * 19u) >> 8;
                                if (fg_luma_u8 < bg_luma_u8) {
                                    mr = kCt18.contrast_dark[mr];
                                    mg = kCt18.contrast_dark[mg];
                                    mb = kCt18.contrast_dark[mb];
                                }
                            }
                            const uint32_t ar = (fg_a * mr + 128u) * 257u >> 16;
                            const uint32_t ag = (fg_a * mg + 128u) * 257u >> 16;
                            const uint32_t ab = (fg_a * mb + 128u) * 257u >> 16;
                            const uint32_t out_r_lin = (fg_r_lin * ar + kCt18.to_lin[dr] * (255u - ar) + 128u) * 257u >> 16;
                            const uint32_t out_g_lin = (fg_g_lin * ag + kCt18.to_lin[dg] * (255u - ag) + 128u) * 257u >> 16;
                            const uint32_t out_b_lin = (fg_b_lin * ab + kCt18.to_lin[db] * (255u - ab) + 128u) * 257u >> 16;
                            const uint32_t or_ = kCt18.to_srgb[std::min(out_r_lin, 4095u)];
                            const uint32_t og_ = kCt18.to_srgb[std::min(out_g_lin, 4095u)];
                            const uint32_t ob_ = kCt18.to_srgb[std::min(out_b_lin, 4095u)];
                            const uint32_t amax = std::max(ar, std::max(ag, ab));
                            const uint32_t oa_ = amax + (((da * (255u - amax) + 128u) * 257u) >> 16);
                            drow[lx] = ob_ | (og_ << 8) | (or_ << 16) | (std::min(oa_, 255u) << 24);
                        }
                    }
                    continue;
                }

                if (fp.is_glyph) {
                    const int32_t aw_m1 = static_cast<int32_t>(atlas_width) - 1;
                    const int32_t ah_m1 = static_cast<int32_t>(atlas_height) - 1;
                    const int32_t base_sx = static_cast<int32_t>(std::lround(fp.ax0 + (tile_f_start_x + static_cast<float>(ix0) + 0.5f - prim.min_x) - 0.5f));
                    const int32_t base_sy = static_cast<int32_t>(std::lround(fp.ay0 + (tile_f_start_y + static_cast<float>(iy0) + 0.5f - prim.min_y) - 0.5f));
                    const uint32_t fg_r = static_cast<uint32_t>(std::clamp(prim.color_r * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t fg_g = static_cast<uint32_t>(std::clamp(prim.color_g * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t fg_b = static_cast<uint32_t>(std::clamp(prim.color_b * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t fg_a = static_cast<uint32_t>(std::clamp(prim.color_a * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t solid_bgra = fg_b | (fg_g << 8) | (fg_r << 16) | (255u << 24);
                    const uint8_t* gamma_lut = fp.apply_font_gamma
                        ? ((fp.fg_luma >= 0.5f) ? kFastGlyphLuts.light_on_dark : kFastGlyphLuts.dark_on_light)
                        : nullptr;
                    for (int32_t ly = iy0; ly < iy1; ++ly) {
                        const int32_t sy = std::clamp(base_sy + (ly - iy0), 0, ah_m1);
                        const uint8_t* arow = atlas_pixels + static_cast<size_t>(sy) * atlas_width;
                        uint32_t* drow = tile_px + static_cast<uint32_t>(ly) * 16u;
                        for (int32_t lx = ix0; lx < ix1; ++lx) {
                            const int32_t sx = std::clamp(base_sx + (lx - ix0), 0, aw_m1);
                            uint32_t ma = arow[sx];
                            if (ma == 0u) continue;
                            if (ma == 255u && fg_a == 255u) {
                                drow[lx] = solid_bgra;
                                continue;
                            }
                            if (gamma_lut) ma = gamma_lut[ma];
                            const uint32_t pr = (fg_r * ma + 128u) * 257u >> 16;
                            const uint32_t pg = (fg_g * ma + 128u) * 257u >> 16;
                            const uint32_t pb = (fg_b * ma + 128u) * 257u >> 16;
                            const uint32_t pa = (fg_a * ma + 128u) * 257u >> 16;
                            drow[lx] = blend_u32_premul(drow[lx], pr, pg, pb, pa);
                        }
                    }
                    continue;
                }

                if (fp.is_icon) {
                    const uint8_t* ipix = fp.icon_pixels;
                    const uint32_t iw = fp.icon_w;
                    const uint32_t ih = fp.icon_h;
                    const int32_t aw_m1 = static_cast<int32_t>(iw) - 1;
                    const int32_t ah_m1 = static_cast<int32_t>(ih) - 1;
                    const int32_t base_sx = static_cast<int32_t>(std::lround(fp.ax0 + (tile_f_start_x + static_cast<float>(ix0) + 0.5f - prim.min_x) - 0.5f));
                    const int32_t base_sy = static_cast<int32_t>(std::lround(fp.ay0 + (tile_f_start_y + static_cast<float>(iy0) + 0.5f - prim.min_y) - 0.5f));
                    for (int32_t ly = iy0; ly < iy1; ++ly) {
                        const int32_t sy = std::clamp(base_sy + (ly - iy0), 0, ah_m1);
                        const uint8_t* arow = ipix + static_cast<size_t>(sy) * iw * 4u;
                        uint32_t* drow = tile_px + static_cast<uint32_t>(ly) * 16u;
                        for (int32_t lx = ix0; lx < ix1; ++lx) {
                            const int32_t sx = std::clamp(base_sx + (lx - ix0), 0, aw_m1);
                            const uint8_t* sp = arow + static_cast<size_t>(sx) * 4u;
                            const uint32_t sa = sp[3];
                            if (sa == 0u) continue;
                            if (sa == 255u) {
                                drow[lx] = static_cast<uint32_t>(sp[2]) |
                                           (static_cast<uint32_t>(sp[1]) << 8) |
                                           (static_cast<uint32_t>(sp[0]) << 16) |
                                           (255u << 24);
                            } else {
                                // 直通 RGBA8 转换为预乘后整数混合
                                const uint32_t pr = (static_cast<uint32_t>(sp[0]) * sa + 128u) * 257u >> 16;
                                const uint32_t pg = (static_cast<uint32_t>(sp[1]) * sa + 128u) * 257u >> 16;
                                const uint32_t pb = (static_cast<uint32_t>(sp[2]) * sa + 128u) * 257u >> 16;
                                drow[lx] = blend_u32_premul(drow[lx], pr, pg, pb, sa);
                            }
                        }
                    }
                    continue;
                }

                // 圆角矩形与 1px 描边直接纳入 Fast-8bit 整数通道（使 Button/Card/NavItem/DataGrid 全部免退化到 4KB float32）
                if (fp.has_border || fp.max_r > 0.001f) {
                    const uint32_t sr = static_cast<uint32_t>(std::clamp(prim.color_r * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t sg = static_cast<uint32_t>(std::clamp(prim.color_g * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t sb = static_cast<uint32_t>(std::clamp(prim.color_b * 255.0f + 0.5f, 0.0f, 255.0f));
                    const uint32_t sa = static_cast<uint32_t>(std::clamp(prim.color_a * 255.0f + 0.5f, 0.0f, 255.0f));
                    const float half_b = fp.has_border ? (prim.border_width * 0.5f) : 0.0f;
                    const float cx_p = fp.center_x;
                    const float cy_p = fp.center_y;
                    const float hx_p = fp.half_w;
                    const float hy_p = fp.half_h;
                    const float inner_x0 = prim.min_x + fp.corner_reach + 0.5f;
                    const float inner_x1 = prim.max_x - fp.corner_reach - 0.5f;
                    const float inner_y0 = prim.min_y + fp.corner_reach + 0.5f;
                    const float inner_y1 = prim.max_y - fp.corner_reach - 0.5f;
                    for (int32_t ly = iy0; ly < iy1; ++ly) {
                        const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                        const float abs_dy = std::abs(p_y - cy_p);
                        uint32_t* drow = tile_px + static_cast<uint32_t>(ly) * 16u;
                        if (!fp.has_border && p_y >= inner_y0 && p_y <= inner_y1) {
                            // 位于圆角之外的平直行：直接用 SSE2 Span 填满整段，零 SDF 计算！
                            const int32_t sx0 = std::clamp<int32_t>(static_cast<int32_t>(std::ceil(prim.min_x - tile_f_start_x)), ix0, ix1);
                            const int32_t sx1 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(prim.max_x - tile_f_start_x)), sx0, ix1);
                            if (ix0 < sx0) {
                                const float cov_l = std::clamp(tile_f_start_x + static_cast<float>(ix0) + 1.0f - prim.min_x, 0.0f, 1.0f);
                                const uint32_t c = static_cast<uint32_t>(cov_l * 256.0f + 0.5f);
                                drow[ix0] = blend_u32_premul(drow[ix0], (sr * c) >> 8, (sg * c) >> 8, (sb * c) >> 8, (sa * c) >> 8);
                            }
                            if (sx0 < sx1) {
#if KT_CPU_HAS_SSE2
                                blend_span_sse2(drow + sx0, static_cast<uint32_t>(sx1 - sx0), sr, sg, sb, sa);
#else
                                for (int32_t lx = sx0; lx < sx1; ++lx) drow[lx] = blend_u32_premul(drow[lx], sr, sg, sb, sa);
#endif
                            }
                            if (sx1 < ix1) {
                                const float cov_r = std::clamp(prim.max_x - (tile_f_start_x + static_cast<float>(sx1)), 0.0f, 1.0f);
                                const uint32_t c = static_cast<uint32_t>(cov_r * 256.0f + 0.5f);
                                drow[sx1] = blend_u32_premul(drow[sx1], (sr * c) >> 8, (sg * c) >> 8, (sb * c) >> 8, (sa * c) >> 8);
                            }
                            continue;
                        }
                        const bool bottom_half = (p_y > cy_p);
                        const float r_left = bottom_half ? prim.radius_bottom_left : prim.radius_top_left;
                        const float r_right = bottom_half ? prim.radius_bottom_right : prim.radius_top_right;
                        for (int32_t lx = ix0; lx < ix1; ++lx) {
                            const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                            if (!fp.has_border && p_x >= inner_x0 && p_x <= inner_x1 && p_y >= prim.min_y + 0.5f && p_y <= prim.max_y - 0.5f) {
                                drow[lx] = blend_u32_premul(drow[lx], sr, sg, sb, sa);
                                continue;
                            }
                            const float r_q = (p_x > cx_p) ? r_right : r_left;
                            float dist = eval_squircle_box_distance(std::abs(p_x - cx_p), abs_dy, hx_p, hy_p, r_q);
                            if (fp.has_border) {
                                dist = std::abs(dist + half_b) - half_b;
                            }
                            const float cov = evaluate_coverage(dist);
                            if (cov <= 0.001f) continue;
                            if (cov >= 0.999f) {
                                drow[lx] = blend_u32_premul(drow[lx], sr, sg, sb, sa);
                            } else {
                                const uint32_t c = static_cast<uint32_t>(cov * 256.0f + 0.5f);
                                drow[lx] = blend_u32_premul(drow[lx], (sr * c) >> 8, (sg * c) >> 8, (sb * c) >> 8, (sa * c) >> 8);
                            }
                        }
                    }
                    continue;
                }

                // 轴对齐直角矩形快速 Span 填充
                const uint32_t sr = static_cast<uint32_t>(std::clamp(prim.color_r * 255.0f + 0.5f, 0.0f, 255.0f));
                const uint32_t sg = static_cast<uint32_t>(std::clamp(prim.color_g * 255.0f + 0.5f, 0.0f, 255.0f));
                const uint32_t sb = static_cast<uint32_t>(std::clamp(prim.color_b * 255.0f + 0.5f, 0.0f, 255.0f));
                const uint32_t sa = static_cast<uint32_t>(std::clamp(prim.color_a * 255.0f + 0.5f, 0.0f, 255.0f));
                const int32_t in_x0 = std::clamp<int32_t>(static_cast<int32_t>(std::ceil(prim.min_x - tile_f_start_x)), ix0, ix1);
                const int32_t in_x1 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(prim.max_x - tile_f_start_x)), in_x0, ix1);
                const int32_t in_y0 = std::clamp<int32_t>(static_cast<int32_t>(std::ceil(prim.min_y - tile_f_start_y)), iy0, iy1);
                const int32_t in_y1 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(prim.max_y - tile_f_start_y)), in_y0, iy1);
                for (int32_t ly = iy0; ly < iy1; ++ly) {
                    uint32_t* drow = tile_px + static_cast<uint32_t>(ly) * 16u;
                    const bool full_y = (ly >= in_y0 && ly < in_y1);
                    if (full_y && in_x0 < in_x1) {
                        if (ix0 < in_x0) {
                            const float cov_l = std::clamp(tile_f_start_x + static_cast<float>(ix0) + 1.0f - prim.min_x, 0.0f, 1.0f);
                            const uint32_t c = static_cast<uint32_t>(cov_l * 256.0f + 0.5f);
                            drow[ix0] = blend_u32_premul(drow[ix0], (sr * c) >> 8, (sg * c) >> 8, (sb * c) >> 8, (sa * c) >> 8);
                        }
#if KT_CPU_HAS_SSE2
                        blend_span_sse2(drow + in_x0, static_cast<uint32_t>(in_x1 - in_x0), sr, sg, sb, sa);
#else
                        for (int32_t lx = in_x0; lx < in_x1; ++lx) {
                            drow[lx] = blend_u32_premul(drow[lx], sr, sg, sb, sa);
                        }
#endif
                        if (in_x1 < ix1) {
                            const float cov_r = std::clamp(prim.max_x - (tile_f_start_x + static_cast<float>(in_x1)), 0.0f, 1.0f);
                            const uint32_t c = static_cast<uint32_t>(cov_r * 256.0f + 0.5f);
                            drow[in_x1] = blend_u32_premul(drow[in_x1], (sr * c) >> 8, (sg * c) >> 8, (sb * c) >> 8, (sa * c) >> 8);
                        }
                    } else {
                        const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                        const float dy_cov = std::clamp(0.5f - (std::abs(p_y - fp.center_y) - fp.half_h), 0.0f, 1.0f);
                        for (int32_t lx = ix0; lx < ix1; ++lx) {
                            const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                            const float dx_cov = std::clamp(0.5f - (std::abs(p_x - fp.center_x) - fp.half_w), 0.0f, 1.0f);
                            const float cov = std::min(dx_cov, dy_cov);
                            if (cov <= 0.001f) continue;
                            const uint32_t c = static_cast<uint32_t>(cov * 256.0f + 0.5f);
                            drow[lx] = blend_u32_premul(drow[lx], (sr * c) >> 8, (sg * c) >> 8, (sb * c) >> 8, (sa * c) >> 8);
                        }
                    }
                }
            }

            // 直接 memcpy 写回 BGRA8 帧缓冲 (零浮点转换与打包)
            const size_t copy_bytes = static_cast<size_t>(tile_w) * 4u;
            for (uint32_t ly = 0; ly < tile_h; ++ly) {
                uint8_t* row_dst = dst_framebuffer + (static_cast<size_t>(start_y + ly) * width + start_x) * 4u;
                std::memcpy(row_dst, tile_px + ly * 16u, copy_bytes);
            }
            return;
        }
    }

    // 2. L1 缓存驻留的 16x16 瓦片 SoA 累加器 (4 KB，完美适配 AVX2/SSE2/NEON 自动向量化)
    alignas(32) float tile_r[256];
    alignas(32) float tile_g[256];
    alignas(32) float tile_b[256];
    alignas(32) float tile_a[256];

    uint32_t first_prim_idx = 0;
    if (load_from_dst) {
        constexpr float kInv255 = 1.0f / 255.0f;
        for (uint32_t ly = 0; ly < tile_h; ++ly) {
            const uint32_t row_off = ly * 16u;
            const uint8_t* row_src = dst_framebuffer + (static_cast<size_t>(start_y + ly) * width + start_x) * 4u;
            for (uint32_t lx = 0; lx < tile_w; ++lx) {
                tile_r[row_off + lx] = static_cast<float>(row_src[lx * 4u + ch_r]) * kInv255;
                tile_g[row_off + lx] = static_cast<float>(row_src[lx * 4u + 1u])   * kInv255;
                tile_b[row_off + lx] = static_cast<float>(row_src[lx * 4u + ch_b]) * kInv255;
                tile_a[row_off + lx] = static_cast<float>(row_src[lx * 4u + 3u])   * kInv255;
            }
        }
    } else if (last_opaque_cover >= 0) {
        const auto& base = *tile_refs[last_opaque_cover].fp->prim;
        const float br = base.color_r, bg = base.color_g, bb = base.color_b, ba = base.color_a;
        const uint32_t total_px = tile_h * 16u;
#if KT_CPU_HAS_SSE2
        const __m128 vr = _mm_set1_ps(br);
        const __m128 vg = _mm_set1_ps(bg);
        const __m128 vb = _mm_set1_ps(bb);
        const __m128 va = _mm_set1_ps(ba);
        for (uint32_t k = 0; k < total_px; k += 4u) {
            _mm_store_ps(tile_r + k, vr);
            _mm_store_ps(tile_g + k, vg);
            _mm_store_ps(tile_b + k, vb);
            _mm_store_ps(tile_a + k, va);
        }
#else
        for (uint32_t k = 0; k < total_px; ++k) {
            tile_r[k] = br;
            tile_g[k] = bg;
            tile_b[k] = bb;
            tile_a[k] = ba;
        }
#endif
        first_prim_idx = static_cast<uint32_t>(last_opaque_cover + 1);
    } else if (use_mica) {
        const float inv_w = 1.0f / std::max(1.0f, static_cast<float>(width));
        const float inv_h = 1.0f / std::max(1.0f, static_cast<float>(height));
        float r00, g00, b00, a00, r10, g10, b10, a10, r01, g01, b01, a01, r11, g11, b11, a11;
        sample_mica_corner(tile_f_start_x + 0.5f, tile_f_start_y + 0.5f, inv_w, inv_h, *mica_grid, r00, g00, b00, a00);
        sample_mica_corner(tile_f_end_x - 0.5f,   tile_f_start_y + 0.5f, inv_w, inv_h, *mica_grid, r10, g10, b10, a10);
        sample_mica_corner(tile_f_start_x + 0.5f, tile_f_end_y - 0.5f,   inv_w, inv_h, *mica_grid, r01, g01, b01, a01);
        sample_mica_corner(tile_f_end_x - 0.5f,   tile_f_end_y - 0.5f,   inv_w, inv_h, *mica_grid, r11, g11, b11, a11);
        const float inv_tw = (tile_w > 1) ? (1.0f / static_cast<float>(tile_w - 1)) : 0.0f;
        const float inv_th = (tile_h > 1) ? (1.0f / static_cast<float>(tile_h - 1)) : 0.0f;
        for (uint32_t ly = 0; ly < tile_h; ++ly) {
            float ty = static_cast<float>(ly) * inv_th;
            float rl = r00 + (r01 - r00) * ty, rr = r10 + (r11 - r10) * ty;
            float gl = g00 + (g01 - g00) * ty, gr = g10 + (g11 - g10) * ty;
            float bl = b00 + (b01 - b00) * ty, br = b10 + (b11 - b10) * ty;
            float al = a00 + (a01 - a00) * ty, ar = a10 + (a11 - a10) * ty;
            float dr = (rr - rl) * inv_tw, dg = (gr - gl) * inv_tw, db = (br - bl) * inv_tw, da = (ar - al) * inv_tw;
            const uint32_t row_off = ly * 16u;
            const float py_c = tile_f_start_y + static_cast<float>(ly) + 0.5f;
            uint32_t lx = 0;
#if KT_CPU_HAS_SSE2
            if (!enable_acrylic_grain) {
                const __m128 v_step = _mm_set_ps(3.0f, 2.0f, 1.0f, 0.0f);
                __m128 vr = _mm_add_ps(_mm_set1_ps(rl), _mm_mul_ps(_mm_set1_ps(dr), v_step));
                __m128 vg = _mm_add_ps(_mm_set1_ps(gl), _mm_mul_ps(_mm_set1_ps(dg), v_step));
                __m128 vb = _mm_add_ps(_mm_set1_ps(bl), _mm_mul_ps(_mm_set1_ps(db), v_step));
                __m128 va = _mm_add_ps(_mm_set1_ps(al), _mm_mul_ps(_mm_set1_ps(da), v_step));
                const __m128 vdr4 = _mm_set1_ps(dr * 4.0f);
                const __m128 vdg4 = _mm_set1_ps(dg * 4.0f);
                const __m128 vdb4 = _mm_set1_ps(db * 4.0f);
                const __m128 vda4 = _mm_set1_ps(da * 4.0f);
                for (; lx + 4u <= tile_w; lx += 4u) {
                    const uint32_t idx = row_off + lx;
                    _mm_store_ps(tile_r + idx, vr);
                    _mm_store_ps(tile_g + idx, vg);
                    _mm_store_ps(tile_b + idx, vb);
                    _mm_store_ps(tile_a + idx, va);
                    vr = _mm_add_ps(vr, vdr4);
                    vg = _mm_add_ps(vg, vdg4);
                    vb = _mm_add_ps(vb, vdb4);
                    va = _mm_add_ps(va, vda4);
                }
                rl += dr * static_cast<float>(lx);
                gl += dg * static_cast<float>(lx);
                bl += db * static_cast<float>(lx);
                al += da * static_cast<float>(lx);
            }
#endif
            for (; lx < tile_w; ++lx) {
                float mr = rl, mg = gl, mb = bl;
                if (enable_acrylic_grain) {
                    const float g_off = eval_acrylic_grain(tile_f_start_x + static_cast<float>(lx) + 0.5f, py_c, 1.0f) * 0.018f * al;
                    mr = std::clamp(mr + g_off, 0.0f, al);
                    mg = std::clamp(mg + g_off, 0.0f, al);
                    mb = std::clamp(mb + g_off, 0.0f, al);
                }
                tile_r[row_off + lx] = mr;
                tile_g[row_off + lx] = mg;
                tile_b[row_off + lx] = mb;
                tile_a[row_off + lx] = al;
                rl += dr; gl += dg; bl += db; al += da;
            }
        }
    } else {
        const uint32_t total_px = tile_h * 16u;
#if KT_CPU_HAS_SSE2
        const __m128 vz = _mm_setzero_ps();
        for (uint32_t k = 0; k < total_px; k += 4u) {
            _mm_store_ps(tile_r + k, vz);
            _mm_store_ps(tile_g + k, vz);
            _mm_store_ps(tile_b + k, vz);
            _mm_store_ps(tile_a + k, vz);
        }
#else
        for (uint32_t k = 0; k < total_px; ++k) {
            tile_r[k] = 0.0f;
            tile_g[k] = 0.0f;
            tile_b[k] = 0.0f;
            tile_a[k] = 0.0f;
        }
#endif
    }

    // 3. 图元主序 (Primitive-Major) 分特化紧致循环合成
    // 彻底消除内层像素循环中的分支预测失败、重复裁剪/元数据读取与无效包围盒外像素计算
    for (uint32_t i = first_prim_idx; i < active_prim_count; ++i) {
        const auto& ref = tile_refs[i];
        const auto& prep = *ref.fp;
        const auto& prim = *prep.prim;

        // 通道 A: 全瓦片无圆角覆盖极速 SIMD 混合 (零 SDF 计算)
        if (ref.full_tile_cover) {
            const float sr = prim.color_r, sg = prim.color_g, sb = prim.color_b, sa = prim.color_a;
            const float one_minus_sa = 1.0f - sa;
#if KT_CPU_HAS_SSE2
            const __m128 vsr = _mm_set1_ps(sr);
            const __m128 vsg = _mm_set1_ps(sg);
            const __m128 vsb = _mm_set1_ps(sb);
            const __m128 vsa = _mm_set1_ps(sa);
            const __m128 vomsa = _mm_set1_ps(one_minus_sa);
            if (tile_w == 16u) {
                const uint32_t total_px = tile_h * 16u;
                for (uint32_t k = 0; k < total_px; k += 4u) {
                    _mm_store_ps(tile_r + k, _mm_add_ps(vsr, _mm_mul_ps(_mm_load_ps(tile_r + k), vomsa)));
                    _mm_store_ps(tile_g + k, _mm_add_ps(vsg, _mm_mul_ps(_mm_load_ps(tile_g + k), vomsa)));
                    _mm_store_ps(tile_b + k, _mm_add_ps(vsb, _mm_mul_ps(_mm_load_ps(tile_b + k), vomsa)));
                    _mm_store_ps(tile_a + k, _mm_add_ps(vsa, _mm_mul_ps(_mm_load_ps(tile_a + k), vomsa)));
                }
            } else {
                for (uint32_t ly = 0; ly < tile_h; ++ly) {
                    const uint32_t row_off = ly * 16u;
                    uint32_t lx = 0;
                    for (; lx + 4u <= tile_w; lx += 4u) {
                        const uint32_t idx = row_off + lx;
                        _mm_store_ps(tile_r + idx, _mm_add_ps(vsr, _mm_mul_ps(_mm_load_ps(tile_r + idx), vomsa)));
                        _mm_store_ps(tile_g + idx, _mm_add_ps(vsg, _mm_mul_ps(_mm_load_ps(tile_g + idx), vomsa)));
                        _mm_store_ps(tile_b + idx, _mm_add_ps(vsb, _mm_mul_ps(_mm_load_ps(tile_b + idx), vomsa)));
                        _mm_store_ps(tile_a + idx, _mm_add_ps(vsa, _mm_mul_ps(_mm_load_ps(tile_a + idx), vomsa)));
                    }
                    for (; lx < tile_w; ++lx) {
                        const uint32_t idx = row_off + lx;
                        tile_r[idx] = sr + tile_r[idx] * one_minus_sa;
                        tile_g[idx] = sg + tile_g[idx] * one_minus_sa;
                        tile_b[idx] = sb + tile_b[idx] * one_minus_sa;
                        tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                    }
                }
            }
#else
            for (uint32_t ly = 0; ly < tile_h; ++ly) {
                const uint32_t row_off = ly * 16u;
                for (uint32_t lx = 0; lx < tile_w; ++lx) {
                    const uint32_t idx = row_off + lx;
                    tile_r[idx] = sr + tile_r[idx] * one_minus_sa;
                    tile_g[idx] = sg + tile_g[idx] * one_minus_sa;
                    tile_b[idx] = sb + tile_b[idx] * one_minus_sa;
                    tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                }
            }
#endif
            continue;
        }

        // 计算图元在本 16x16 瓦片内的精确局部包围盒 [lx0, lx1) x [ly0, ly1)
        float bmin_x = prim.min_x - 1.0f;
        float bmin_y = prim.min_y - 1.0f;
        float bmax_x = prim.max_x + 1.0f;
        float bmax_y = prim.max_y + 1.0f;
        if (prep.has_shadow) {
            float pad = prim.shadow_blur * 3.0f + 1.0f;
            bmin_x = std::min(bmin_x, prep.s_min_x - pad);
            bmin_y = std::min(bmin_y, prep.s_min_y - pad);
            bmax_x = std::max(bmax_x, prep.s_max_x + pad);
            bmax_y = std::max(bmax_y, prep.s_max_y + pad);
        }
        int32_t ix0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(bmin_x - tile_f_start_x)));
        int32_t iy0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(bmin_y - tile_f_start_y)));
        int32_t ix1 = std::min<int32_t>(static_cast<int32_t>(tile_w), static_cast<int32_t>(std::ceil(bmax_x - tile_f_start_x)));
        int32_t iy1 = std::min<int32_t>(static_cast<int32_t>(tile_h), static_cast<int32_t>(std::ceil(bmax_y - tile_f_start_y)));
        if (ix0 >= ix1 || iy0 >= iy1) continue;

        const uint32_t lx0 = static_cast<uint32_t>(ix0);
        const uint32_t ly0 = static_cast<uint32_t>(iy0);
        const uint32_t lx1 = static_cast<uint32_t>(ix1);
        const uint32_t ly1 = static_cast<uint32_t>(iy1);
        const bool need_clip = (ref.clip_mode != 0);

        // 通道 B-CT: ClearType 3x1 RGB LCD 次像素字形光栅化 (存储于 color_atlas RGBA8)
        if (prep.is_subpixel_glyph) {
            if (prep.inv_pw <= 0.0f || !color_atlas_pixels || color_atlas_width == 0 || color_atlas_height == 0) continue;
            const float step_x = prep.inv_pw * prep.dax;
            const float step_y = prep.inv_ph * prep.day;
            const float cr = prim.color_r, cg = prim.color_g, cb = prim.color_b, ca = prim.color_a;
            const int32_t aw_m1 = static_cast<int32_t>(color_atlas_width) - 1;
            const int32_t ah_m1 = static_cast<int32_t>(color_atlas_height) - 1;

            auto blend_ct_px = [&](uint32_t idx, float cov_r, float cov_g, float cov_b, float clip_a) noexcept {
                const float dst_a = std::clamp(tile_a[idx], 0.0f, 1.0f);
                const float inv_da = (dst_a > 1e-4f) ? (1.0f / dst_a) : 0.0f;
                const float bg_rs = std::clamp(tile_r[idx] * inv_da, 0.0f, 1.0f);
                const float bg_gs = std::clamp(tile_g[idx] * inv_da, 0.0f, 1.0f);
                const float bg_bs = std::clamp(tile_b[idx] * inv_da, 0.0f, 1.0f);
                if (prep.apply_font_gamma) {
                    const float bg_luma = (dst_a > 1e-4f)
                        ? (0.2126f * bg_rs + 0.7152f * bg_gs + 0.0722f * bg_bs)
                        : 0.5f;
                    if (prep.fg_luma < bg_luma) {
                        cov_r = (cov_r * 1.5f) / (cov_r * 0.5f + 1.0f);
                        cov_g = (cov_g * 1.5f) / (cov_g * 0.5f + 1.0f);
                        cov_b = (cov_b * 1.5f) / (cov_b * 0.5f + 1.0f);
                    }
                }
                cov_r *= clip_a;
                cov_g *= clip_a;
                cov_b *= clip_a;
                const float sa_r = std::clamp(ca * cov_r, 0.0f, 1.0f);
                const float sa_g = std::clamp(ca * cov_g, 0.0f, 1.0f);
                const float sa_b = std::clamp(ca * cov_b, 0.0f, 1.0f);
                const float inv_fa = (ca > 1e-4f) ? (1.0f / ca) : 0.0f;
                const float fg_rs = std::clamp(cr * inv_fa, 0.0f, 1.0f);
                const float fg_gs = std::clamp(cg * inv_fa, 0.0f, 1.0f);
                const float fg_bs = std::clamp(cb * inv_fa, 0.0f, 1.0f);
                const float or_pm = fast_pow_unit(fg_rs, 1.8f) * sa_r + fast_pow_unit(bg_rs, 1.8f) * (dst_a * (1.0f - sa_r));
                const float og_pm = fast_pow_unit(fg_gs, 1.8f) * sa_g + fast_pow_unit(bg_gs, 1.8f) * (dst_a * (1.0f - sa_g));
                const float ob_pm = fast_pow_unit(fg_bs, 1.8f) * sa_b + fast_pow_unit(bg_bs, 1.8f) * (dst_a * (1.0f - sa_b));
                const float sa_max = std::max(sa_r, std::max(sa_g, sa_b));
                const float sa_avg = (sa_r + sa_g + sa_b) * (1.0f / 3.0f);
                const float eff_sa = sa_avg + (sa_max - sa_avg) * prep.fg_luma;
                const float out_a = std::clamp(std::max(eff_sa + dst_a * (1.0f - eff_sa), std::max(or_pm, std::max(og_pm, ob_pm))), 0.0f, 1.0f);
                if (out_a <= 1e-5f) return;
                const float inv_oa = 1.0f / out_a;
                tile_r[idx] = fast_pow_unit(std::clamp(or_pm * inv_oa, 0.0f, 1.0f), 1.0f / 1.8f) * out_a;
                tile_g[idx] = fast_pow_unit(std::clamp(og_pm * inv_oa, 0.0f, 1.0f), 1.0f / 1.8f) * out_a;
                tile_b[idx] = fast_pow_unit(std::clamp(ob_pm * inv_oa, 0.0f, 1.0f), 1.0f / 1.8f) * out_a;
                tile_a[idx] = out_a;
            };

            for (uint32_t ly = ly0; ly < ly1; ++ly) {
                const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                if (p_y < prim.min_y || p_y > prim.max_y) continue;
                const uint32_t row_off = ly * 16u;
                const int32_t sy = std::clamp(static_cast<int32_t>(std::lround(prep.ay0 + (p_y - prim.min_y) * step_y - 0.5f)), 0, ah_m1);
                const uint8_t* arow = color_atlas_pixels + static_cast<size_t>(sy) * color_atlas_width * 4u;
                for (uint32_t lx = lx0; lx < lx1; ++lx) {
                    const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                    if (p_x < prim.min_x || p_x > prim.max_x) continue;
                    const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                    if (clip_a <= 0.0001f) continue;
                    const int32_t sx = std::clamp(static_cast<int32_t>(std::lround(prep.ax0 + (p_x - prim.min_x) * step_x - 0.5f)), 0, aw_m1);
                    const uint8_t* cp = arow + static_cast<size_t>(sx) * 4u;
                    if ((cp[0] | cp[1] | cp[2]) == 0u) continue;
                    blend_ct_px(row_off + lx,
                                static_cast<float>(cp[0]) * (1.0f / 255.0f),
                                static_cast<float>(cp[1]) * (1.0f / 255.0f),
                                static_cast<float>(cp[2]) * (1.0f / 255.0f),
                                clip_a);
                }
            }
            continue;
        }

        // 通道 B: 字形 R8 蒙版极速光栅化 (完全跳过 SDF 计算，外提行级 fy 与 1:1 极速采样路径)
        if (prep.is_glyph) {
            if (prep.inv_pw <= 0.0f || !atlas_pixels || atlas_width == 0 || atlas_height == 0) continue;
            const float step_x = prep.inv_pw * prep.dax;
            const float step_y = prep.inv_ph * prep.day;
            const float cr = prim.color_r, cg = prim.color_g, cb = prim.color_b, ca = prim.color_a;
            const int32_t aw_m1 = static_cast<int32_t>(atlas_width) - 1;
            const int32_t ah_m1 = static_cast<int32_t>(atlas_height) - 1;

            // 检测 1:1 整数对齐字形 (桌面清晰文字常见情形，单字节直读免 4 点双线性插值)
            const float first_px = tile_f_start_x + static_cast<float>(lx0) + 0.5f;
            const float first_py = tile_f_start_y + static_cast<float>(ly0) + 0.5f;
            const float fx0_test = prep.ax0 + (first_px - prim.min_x) * step_x - 0.5f;
            const float fy0_test = prep.ay0 + (first_py - prim.min_y) * step_y - 0.5f;
            const bool is_1to1 = (std::abs(step_x - 1.0f) < 0.002f && std::abs(step_y - 1.0f) < 0.002f &&
                                  std::abs(fx0_test - std::round(fx0_test)) < 0.03f &&
                                  std::abs(fy0_test - std::round(fy0_test)) < 0.03f);

            const float size_w = prep.apply_font_gamma ? std::clamp((28.0f - prep.font_px) * (1.0f / 16.0f), 0.0f, 1.0f) : 0.0f;

            const auto blend_glyph_px = [&](uint32_t idx, float raw_cov, float clip_a) noexcept {
                if (prep.apply_font_gamma) {
                    const float dst_a = std::clamp(tile_a[idx], 0.0f, 1.0f);
                    const float inv_da = (dst_a > 1e-4f) ? (1.0f / dst_a) : 0.0f;
                    const float bg_luma = (dst_a > 1e-4f)
                        ? std::clamp((0.2126f * tile_r[idx] + 0.7152f * tile_g[idx] + 0.0722f * tile_b[idx]) * inv_da, 0.0f, 1.0f)
                        : 0.5f;
                    const float polarity = std::clamp(prep.fg_luma - bg_luma, -1.0f, 1.0f) * dst_a;
                    float cov = raw_cov;
                    if (size_w > 0.001f && cov > 0.0001f && cov < 0.9999f) {
                        const float gamma = (polarity >= 0.0f)
                            ? (1.0f + 0.12f * size_w * polarity)
                            : (1.0f / (1.0f + 0.48f * size_w * (-polarity)));
                        if (std::abs(gamma - 1.0f) > 0.001f) {
                            cov = fast_pow_unit(cov, gamma);
                        }
                    }
                    cov *= clip_a;
                    const float sa = std::clamp(ca * cov, 0.0f, 1.0f);
                    if (sa >= 0.9999f) {
                        tile_r[idx] = cr;
                        tile_g[idx] = cg;
                        tile_b[idx] = cb;
                        tile_a[idx] = 1.0f;
                        return;
                    }
                    const float one_minus_sa = 1.0f - sa;
                    const float out_a = sa + dst_a * one_minus_sa;
                    if (out_a <= 1e-5f) {
                        tile_r[idx] = 0.0f;
                        tile_g[idx] = 0.0f;
                        tile_b[idx] = 0.0f;
                        tile_a[idx] = 0.0f;
                        return;
                    }
                    // 统一采用 sRGB 预乘混合（与 Fast-8bit 路径、Direct2D/WinUI 3 严格一致），
                    // 避免半透明禁用/次级文字 (如 alpha=0.36) 在跨越 16x16 瓦片边界时因 linear_to_srgb 产生亮度跳变与接缝
                    tile_r[idx] = cr * cov + tile_r[idx] * one_minus_sa;
                    tile_g[idx] = cg * cov + tile_g[idx] * one_minus_sa;
                    tile_b[idx] = cb * cov + tile_b[idx] * one_minus_sa;
                    tile_a[idx] = out_a;
                    return;
                }
                const float cov = raw_cov * clip_a;
                const float sa = ca * cov;
                const float one_minus_sa = 1.0f - sa;
                tile_r[idx] = cr * cov + tile_r[idx] * one_minus_sa;
                tile_g[idx] = cg * cov + tile_g[idx] * one_minus_sa;
                tile_b[idx] = cb * cov + tile_b[idx] * one_minus_sa;
                tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
            };

            for (uint32_t ly = ly0; ly < ly1; ++ly) {
                const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                if (p_y < prim.min_y || p_y > prim.max_y) continue;
                const uint32_t row_off = ly * 16u;

                if (is_1to1) {
                    int32_t sy = std::clamp(static_cast<int32_t>(std::lround(prep.ay0 + (p_y - prim.min_y) * step_y - 0.5f)), 0, ah_m1);
                    const uint8_t* arow = atlas_pixels + static_cast<size_t>(sy) * atlas_width;
                    int32_t sx_base = static_cast<int32_t>(std::lround(prep.ax0 + (tile_f_start_x + 0.5f - prim.min_x) * step_x - 0.5f));
                    for (uint32_t lx = lx0; lx < lx1; ++lx) {
                        const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                        if (p_x < prim.min_x || p_x > prim.max_x) continue;
                        const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                        if (clip_a <= 0.0001f) continue;
                        int32_t sx = std::clamp(sx_base + static_cast<int32_t>(lx), 0, aw_m1);
                        uint8_t cov_u8 = arow[sx];
                        if (cov_u8 == 0) continue;
                        blend_glyph_px(row_off + lx, static_cast<float>(cov_u8) * (1.0f / 255.0f), clip_a);
                    }
                } else {
                    const float fy = prep.ay0 + (p_y - prim.min_y) * step_y - 0.5f;
                    const int32_t ay0_i = fast_floor_i32(fy);
                    const float ty = fy - static_cast<float>(ay0_i);
                    const int32_t sy0 = std::clamp(ay0_i, 0, ah_m1);
                    const int32_t sy1 = std::clamp(ay0_i + 1, 0, ah_m1);
                    const uint8_t* arow0 = atlas_pixels + static_cast<size_t>(sy0) * atlas_width;
                    const uint8_t* arow1 = atlas_pixels + static_cast<size_t>(sy1) * atlas_width;
                    float fx = prep.ax0 + (tile_f_start_x + static_cast<float>(lx0) + 0.5f - prim.min_x) * step_x - 0.5f;
                    for (uint32_t lx = lx0; lx < lx1; ++lx, fx += step_x) {
                        const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                        if (p_x < prim.min_x || p_x > prim.max_x) continue;
                        const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                        if (clip_a <= 0.0001f) continue;
                        const int32_t ax0_i = fast_floor_i32(fx);
                        const float tx = fx - static_cast<float>(ax0_i);
                        const int32_t sx0 = std::clamp(ax0_i, 0, aw_m1);
                        const int32_t sx1 = std::clamp(ax0_i + 1, 0, aw_m1);
                        float c0 = static_cast<float>(arow0[sx0]) + tx * static_cast<float>(static_cast<int32_t>(arow0[sx1]) - static_cast<int32_t>(arow0[sx0]));
                        float c1 = static_cast<float>(arow1[sx0]) + tx * static_cast<float>(static_cast<int32_t>(arow1[sx1]) - static_cast<int32_t>(arow1[sx0]));
                        float raw_cov = (c0 + ty * (c1 - c0)) * (1.0f / 255.0f);
                        if (raw_cov <= 0.0001f) continue;
                        blend_glyph_px(row_off + lx, raw_cov, clip_a);
                    }
                }
            }
            continue;
        }

        // 通道 C: 彩色 RGBA8 位图采样 (支持直通外部图像与 color_atlas，1:1 整数对齐直读 + 透明像素早出)
        if (prep.is_icon) {
            const uint8_t* icon_src = prep.icon_pixels ? prep.icon_pixels : color_atlas_pixels;
            const uint32_t icon_src_w = prep.icon_pixels ? prep.icon_w : color_atlas_width;
            const uint32_t icon_src_h = prep.icon_pixels ? prep.icon_h : color_atlas_height;
            if (prep.inv_pw <= 0.0f || !icon_src || icon_src_w == 0 || icon_src_h == 0) continue;
            const float step_x = prep.inv_pw * prep.dax;
            const float step_y = prep.inv_ph * prep.day;
            const int32_t aw_m1 = static_cast<int32_t>(icon_src_w) - 1;
            const int32_t ah_m1 = static_cast<int32_t>(icon_src_h) - 1;
            const bool has_radius = (prep.max_r > 0.0f);
            const float first_px = tile_f_start_x + static_cast<float>(lx0) + 0.5f;
            const float first_py = tile_f_start_y + static_cast<float>(ly0) + 0.5f;
            const float fx0_test = prep.ax0 + (first_px - prim.min_x) * step_x - 0.5f;
            const float fy0_test = prep.ay0 + (first_py - prim.min_y) * step_y - 0.5f;
            const bool is_1to1 = (std::abs(step_x - 1.0f) < 0.002f && std::abs(step_y - 1.0f) < 0.002f &&
                                  std::abs(fx0_test - std::round(fx0_test)) < 0.03f &&
                                  std::abs(fy0_test - std::round(fy0_test)) < 0.03f);
            constexpr float kInv255 = 1.0f / 255.0f;

            for (uint32_t ly = ly0; ly < ly1; ++ly) {
                const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                if (p_y < prim.min_y || p_y > prim.max_y) continue;
                const uint32_t row_off = ly * 16u;

                if (is_1to1) {
                    const int32_t sy = std::clamp(static_cast<int32_t>(std::lround(prep.ay0 + (p_y - prim.min_y) * step_y - 0.5f)), 0, ah_m1);
                    const uint8_t* crow = icon_src + static_cast<size_t>(sy) * icon_src_w * 4u;
                    const int32_t sx_base = static_cast<int32_t>(std::lround(prep.ax0 + (tile_f_start_x + 0.5f - prim.min_x) * step_x - 0.5f));
                    for (uint32_t lx = lx0; lx < lx1; ++lx) {
                        const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                        if (p_x < prim.min_x || p_x > prim.max_x) continue;
                        const int32_t sx = std::clamp(sx_base + static_cast<int32_t>(lx), 0, aw_m1);
                        const uint8_t* px = crow + static_cast<size_t>(sx) * 4u;
                        if (px[3] == 0) continue; // 透明像素直接跳过 (图表/图标 80%+ 区域)
                        const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                        if (clip_a <= 0.0001f) continue;
                        float geom_cov = 1.0f;
                        if (has_radius) {
                            float r = (p_x > prep.center_x)
                                ? ((p_y > prep.center_y) ? prep.r_br : prep.r_tr)
                                : ((p_y > prep.center_y) ? prep.r_bl : prep.r_tl);
                            float dist = eval_squircle_box_distance(
                                std::abs(p_x - prep.center_x), std::abs(p_y - prep.center_y),
                                prep.half_w, prep.half_h, r);
                            geom_cov = evaluate_coverage(dist);
                            if (geom_cov <= 0.0001f) continue;
                        }
                        const float ta = static_cast<float>(px[3]) * kInv255;
                        const float factor = ta * geom_cov * clip_a;
                        const float src_r = (static_cast<float>(px[0]) * kInv255) * factor * prim.color_r;
                        const float src_g = (static_cast<float>(px[1]) * kInv255) * factor * prim.color_g;
                        const float src_b = (static_cast<float>(px[2]) * kInv255) * factor * prim.color_b;
                        const float src_a = factor * prim.color_a;
                        const float one_minus_sa = 1.0f - src_a;
                        const uint32_t idx = row_off + lx;
                        tile_r[idx] = src_r + tile_r[idx] * one_minus_sa;
                        tile_g[idx] = src_g + tile_g[idx] * one_minus_sa;
                        tile_b[idx] = src_b + tile_b[idx] * one_minus_sa;
                        tile_a[idx] = src_a + tile_a[idx] * one_minus_sa;
                    }
                    continue;
                }

                const float fy = prep.ay0 + (p_y - prim.min_y) * step_y - 0.5f;
                const int32_t ay0_i = fast_floor_i32(fy);
                const float ty = fy - static_cast<float>(ay0_i);
                const float omt = 1.0f - ty;
                const int32_t sy0 = std::clamp(ay0_i, 0, ah_m1);
                const int32_t sy1 = std::clamp(ay0_i + 1, 0, ah_m1);
                const uint8_t* crow0 = icon_src + static_cast<size_t>(sy0) * icon_src_w * 4u;
                const uint8_t* crow1 = icon_src + static_cast<size_t>(sy1) * icon_src_w * 4u;
                float fx = prep.ax0 + (tile_f_start_x + static_cast<float>(lx0) + 0.5f - prim.min_x) * step_x - 0.5f;

                for (uint32_t lx = lx0; lx < lx1; ++lx, fx += step_x) {
                    const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                    if (p_x < prim.min_x || p_x > prim.max_x) continue;
                    const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                    if (clip_a <= 0.0001f) continue;

                    float geom_cov = 1.0f;
                    if (has_radius) {
                        float r = (p_x > prep.center_x)
                            ? ((p_y > prep.center_y) ? prep.r_br : prep.r_tr)
                            : ((p_y > prep.center_y) ? prep.r_bl : prep.r_tl);
                        float dist = eval_squircle_box_distance(
                            std::abs(p_x - prep.center_x), std::abs(p_y - prep.center_y),
                            prep.half_w, prep.half_h, r);
                        geom_cov = evaluate_coverage(dist);
                        if (geom_cov <= 0.0001f) continue;
                    }

                    const int32_t ax0_i = fast_floor_i32(fx);
                    const float tx = fx - static_cast<float>(ax0_i);
                    const int32_t sx0 = std::clamp(ax0_i, 0, aw_m1);
                    const int32_t sx1 = std::clamp(ax0_i + 1, 0, aw_m1);
                    const uint8_t* p00 = crow0 + static_cast<size_t>(sx0) * 4u;
                    const uint8_t* p10 = crow0 + static_cast<size_t>(sx1) * 4u;
                    const uint8_t* p01 = crow1 + static_cast<size_t>(sx0) * 4u;
                    const uint8_t* p11 = crow1 + static_cast<size_t>(sx1) * 4u;
                    if ((p00[3] | p10[3] | p01[3] | p11[3]) == 0) continue;

                    float tr = ((p00[0] + tx * (p10[0] - p00[0])) * omt + (p01[0] + tx * (p11[0] - p01[0])) * ty) * kInv255;
                    float tg = ((p00[1] + tx * (p10[1] - p00[1])) * omt + (p01[1] + tx * (p11[1] - p01[1])) * ty) * kInv255;
                    float tb = ((p00[2] + tx * (p10[2] - p00[2])) * omt + (p01[2] + tx * (p11[2] - p01[2])) * ty) * kInv255;
                    float ta = ((p00[3] + tx * (p10[3] - p00[3])) * omt + (p01[3] + tx * (p11[3] - p01[3])) * ty) * kInv255;

                    const float factor = ta * geom_cov * clip_a;
                    const float src_r = tr * factor * prim.color_r;
                    const float src_g = tg * factor * prim.color_g;
                    const float src_b = tb * factor * prim.color_b;
                    const float src_a = factor * prim.color_a;
                    const float one_minus_sa = 1.0f - src_a;
                    const uint32_t idx = row_off + lx;
                    tile_r[idx] = src_r + tile_r[idx] * one_minus_sa;
                    tile_g[idx] = src_g + tile_g[idx] * one_minus_sa;
                    tile_b[idx] = src_b + tile_b[idx] * one_minus_sa;
                    tile_a[idx] = src_a + tile_a[idx] * one_minus_sa;
                }
            }
            continue;
        }

        // 通道 D: 无圆角无描边无阴影轴对齐矩形极速通道 (零 sqrt、零四象限分支)
        if (!prep.is_gradient && !prep.is_reveal && !prep.is_rim &&
            !prep.is_acrylic && !prep.is_inset &&
            prep.max_r <= 0.0f && prim.border_width <= 0.0f && !prep.has_shadow) {
            const float cr = prim.color_r, cg = prim.color_g, cb = prim.color_b, ca = prim.color_a;
            for (uint32_t ly = ly0; ly < ly1; ++ly) {
                const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                const float dy = std::abs(p_y - prep.center_y) - prep.half_h;
                const float cov_y = std::clamp(0.5f - dy, 0.0f, 1.0f);
                if (cov_y <= 0.0001f) continue;
                const uint32_t row_off = ly * 16u;
                for (uint32_t lx = lx0; lx < lx1; ++lx) {
                    const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                    const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                    if (clip_a <= 0.0001f) continue;
                    const float dx = std::abs(p_x - prep.center_x) - prep.half_w;
                    const float cov = std::min(cov_y, std::clamp(0.5f - dx, 0.0f, 1.0f)) * clip_a;
                    if (cov <= 0.0001f) continue;
                    const float sa = ca * cov;
                    const float one_minus_sa = 1.0f - sa;
                    const uint32_t idx = row_off + lx;
                    tile_r[idx] = cr * cov + tile_r[idx] * one_minus_sa;
                    tile_g[idx] = cg * cov + tile_g[idx] * one_minus_sa;
                    tile_b[idx] = cb * cov + tile_b[idx] * one_minus_sa;
                    tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                }
            }
            continue;
        }

        // 通道 R3: 指针跟随径向高光 / 边缘揭示通道
        if (prep.is_reveal) {
            const float reveal_radius = prim.shadow_blur;
            if (reveal_radius <= 0.001f) continue;
            const float cursor_x = prim.shadow_offset_x;
            const float cursor_y = prim.shadow_offset_y;
            const float inv_radius = 1.0f / reveal_radius;
            const float intensity = (prim.shadow_spread > 0.0f) ? prim.shadow_spread : 1.0f;
            const bool is_edge = (prim.border_width > 0.0f) ||
                                 ((prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::HasBorder)) != 0);
            const float bw = (prim.border_width > 0.0f) ? prim.border_width : 1.0f;
            const float half_b = bw * 0.5f;

            bool use_clip_bounds = false;
            float clip_cx = 0.0f, clip_cy = 0.0f, clip_hx = 0.0f, clip_hy = 0.0f, clip_r = 0.0f;
            if (prim.clip_index != core::INVALID_INDEX_U16 && prim.clip_index < clip_rects.size()) {
                const auto& cl = clip_rects[prim.clip_index];
                if ((cl.flags & core::kClipFlagRevealBounds) != 0u) {
                    use_clip_bounds = true;
                    clip_cx = (cl.min_x + cl.max_x) * 0.5f;
                    clip_cy = (cl.min_y + cl.max_y) * 0.5f;
                    clip_hx = (cl.max_x - cl.min_x) * 0.5f;
                    clip_hy = (cl.max_y - cl.min_y) * 0.5f;
                    clip_r = cl.corner_radius;
                }
            }

            const float r_sq = reveal_radius * reveal_radius;
            const float eval_cy = use_clip_bounds ? clip_cy : prep.center_y;
            const float eval_cx = use_clip_bounds ? clip_cx : prep.center_x;
            const float eval_hx = use_clip_bounds ? clip_hx : prep.half_w;
            const float eval_hy = use_clip_bounds ? clip_hy : prep.half_h;
            const float max_eval_r = use_clip_bounds ? clip_r : prep.corner_reach;
            const bool tile_strictly_inside =
                !is_edge &&
                (eval_cx - eval_hx + max_eval_r + 1.0f <= tile_f_start_x) &&
                (eval_cx + eval_hx - max_eval_r - 1.0f >= tile_f_end_x) &&
                (eval_cy - eval_hy + max_eval_r + 1.0f <= tile_f_start_y) &&
                (eval_cy + eval_hy - max_eval_r - 1.0f >= tile_f_end_y);

            const float cr = prim.color_r, cg = prim.color_g, cb = prim.color_b, ca = prim.color_a;
            for (uint32_t ly = ly0; ly < ly1; ++ly) {
                const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                if (p_y < prim.min_y || p_y > prim.max_y) continue;
                const float dy_r = p_y - cursor_y;
                const float dy2 = dy_r * dy_r;
                if (dy2 >= r_sq) continue;
                const uint32_t row_off = ly * 16u;
                const float abs_dy = std::abs(p_y - eval_cy);

                for (uint32_t lx = lx0; lx < lx1; ++lx) {
                    const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                    if (p_x < prim.min_x || p_x > prim.max_x) continue;
                    const float dx_r = p_x - cursor_x;
                    const float d2 = dx_r * dx_r + dy2;
                    if (d2 >= r_sq) continue;
                    const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                    if (clip_a <= 0.0001f) continue;
                    const float dist_r = std::sqrt(d2);
                    const float u = std::clamp(1.0f - dist_r * inv_radius, 0.0f, 1.0f);
                    const float radial = u * u;
                    float geom_cov = 1.0f;
                    if (!tile_strictly_inside) {
                        const float eval_r = (p_y > eval_cy)
                            ? ((p_x > eval_cx) ? prim.radius_bottom_right : prim.radius_bottom_left)
                            : ((p_x > eval_cx) ? prim.radius_top_right : prim.radius_top_left);
                        float dist = eval_squircle_box_distance(std::abs(p_x - eval_cx), abs_dy, eval_hx, eval_hy, eval_r);
                        if (is_edge) {
                            dist = std::abs(dist + half_b) - half_b;
                        }
                        geom_cov = evaluate_coverage(dist);
                    }
                    const float cov = std::clamp(geom_cov * radial * intensity, 0.0f, 1.0f) * clip_a;
                    if (cov > 0.0001f) {
                        const float sa = ca * cov;
                        const float one_minus_sa = 1.0f - sa;
                        const uint32_t idx = row_off + lx;
                        tile_r[idx] = cr * cov + tile_r[idx] * one_minus_sa;
                        tile_g[idx] = cg * cov + tile_g[idx] * one_minus_sa;
                        tile_b[idx] = cb * cov + tile_b[idx] * one_minus_sa;
                        tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                    }
                }
            }
            continue;
        }

        // 通道 Rim: 方向性玻璃高光内描边 (Directional Fresnel Rim Highlight)
        if (prep.is_rim) {
            const float rim_w = std::max(prim.border_width, 1.0f);
            const float half_rim = rim_w * 0.5f;
            const float fresnel_glow = std::max(prim.shadow_spread, 0.0f);
            float lx_dir = prim.shadow_offset_x;
            float ly_dir = prim.shadow_offset_y;
            const float l_len = std::hypot(lx_dir, ly_dir);
            if (l_len > 1e-4f) {
                lx_dir /= l_len;
                ly_dir /= l_len;
            } else {
                lx_dir = 0.0f;
                ly_dir = -1.0f;
            }
            const float tr = prim.color_r, tg = prim.color_g, tb = prim.color_b, ta = prim.color_a;
            const float br = static_cast<float>(prim.atlas_u0) * (1.0f / 65535.0f);
            const float bg = static_cast<float>(prim.atlas_v0) * (1.0f / 65535.0f);
            const float bb = static_cast<float>(prim.atlas_u1) * (1.0f / 65535.0f);
            const float ba = static_cast<float>(prim.atlas_v1) * (1.0f / 65535.0f);

            auto sample_dist = [&](float px, float py) noexcept -> float {
                const float r = (px > prep.center_x)
                    ? ((py > prep.center_y) ? prep.r_br : prep.r_tr)
                    : ((py > prep.center_y) ? prep.r_bl : prep.r_tl);
                return eval_squircle_box_distance(
                    std::abs(px - prep.center_x), std::abs(py - prep.center_y),
                    prep.half_w, prep.half_h, r);
            };

            for (uint32_t ly = ly0; ly < ly1; ++ly) {
                const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                const uint32_t row_off = ly * 16u;
                for (uint32_t lx = lx0; lx < lx1; ++lx) {
                    const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                    const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                    if (clip_a <= 0.0001f) continue;

                    const float d = sample_dist(p_x, p_y);
                    const float d_rim = std::abs(d + half_rim) - half_rim;
                    const float stroke_cov = evaluate_coverage(d_rim);
                    const float glow_cov = (d <= 0.0f && fresnel_glow > 0.001f)
                        ? std::exp(d * 0.55f) * fresnel_glow * 0.35f
                        : 0.0f;
                    if (stroke_cov <= 0.0001f && glow_cov <= 0.0001f) continue;

                    const float nx_raw = sample_dist(p_x + 0.5f, p_y) - sample_dist(p_x - 0.5f, p_y);
                    const float ny_raw = sample_dist(p_x, p_y + 0.5f) - sample_dist(p_x, p_y - 0.5f);
                    const float n_len = std::hypot(nx_raw, ny_raw);
                    const float nx = (n_len > 1e-5f) ? (nx_raw / n_len) : 0.0f;
                    const float ny = (n_len > 1e-5f) ? (ny_raw / n_len) : -1.0f;

                    const float ndotl = std::clamp(nx * lx_dir + ny * ly_dir, -1.0f, 1.0f);
                    const float top_factor = std::pow(std::clamp(ndotl * 0.5f + 0.5f, 0.0f, 1.0f), 1.8f);
                    const float grazing = 1.0f - std::abs(ndotl);
                    const float top_w = std::clamp(top_factor + 0.22f * grazing * std::clamp(ndotl + 0.35f, 0.0f, 1.0f), 0.0f, 1.0f);
                    const float bot_w = std::pow(std::clamp(-ndotl, 0.0f, 1.0f), 1.4f);

                    const float rim_a = std::clamp(ta * top_w + ba * bot_w, 0.0f, 1.0f);
                    const float rim_r = std::clamp(tr * top_w + br * bot_w, 0.0f, rim_a);
                    const float rim_g = std::clamp(tg * top_w + bg * bot_w, 0.0f, rim_a);
                    const float rim_b = std::clamp(tb * top_w + bb * bot_w, 0.0f, rim_a);

                    const float st_r = rim_r * stroke_cov;
                    const float st_g = rim_g * stroke_cov;
                    const float st_b = rim_b * stroke_cov;
                    const float st_a = rim_a * stroke_cov;

                    const float gl_f = std::clamp(ndotl, 0.0f, 1.0f) * glow_cov;
                    const float gl_a = std::clamp(ta * gl_f, 0.0f, 1.0f);
                    const float gl_r = std::clamp(tr * gl_f, 0.0f, gl_a);
                    const float gl_g = std::clamp(tg * gl_f, 0.0f, gl_a);
                    const float gl_b = std::clamp(tb * gl_f, 0.0f, gl_a);

                    const float oma_st = 1.0f - st_a;
                    const float base_a = std::clamp(st_a + gl_a * oma_st, 0.0f, 1.0f);
                    const float base_r = std::clamp(st_r + gl_r * oma_st, 0.0f, base_a);
                    const float base_g = std::clamp(st_g + gl_g * oma_st, 0.0f, base_a);
                    const float base_b = std::clamp(st_b + gl_b * oma_st, 0.0f, base_a);
                    const float src_a = base_a * clip_a;
                    const float src_r = base_r * clip_a;
                    const float src_g = base_g * clip_a;
                    const float src_b = base_b * clip_a;

                    const float one_minus_sa = 1.0f - src_a;
                    const uint32_t idx = row_off + lx;
                    tile_r[idx] = src_r + tile_r[idx] * one_minus_sa;
                    tile_g[idx] = src_g + tile_g[idx] * one_minus_sa;
                    tile_b[idx] = src_b + tile_b[idx] * one_minus_sa;
                    tile_a[idx] = src_a + tile_a[idx] * one_minus_sa;
                }
            }
            continue;
        }

        // 通道 InsetShadow: 解析高斯内阴影 (Analytic SDF Inset Shadow)
        if (prep.is_inset) {
            const float cr = prim.color_r, cg = prim.color_g, cb = prim.color_b, ca = prim.color_a;
            const float ox = prim.shadow_offset_x;
            const float oy = prim.shadow_offset_y;
            const float spread = prim.shadow_spread;
            const float inv_s = 1.0f / (std::max(prim.shadow_blur, 0.25f) * 1.41421356f);

            auto sample_dist = [&](float px, float py) noexcept -> float {
                const float r = (px > prep.center_x)
                    ? ((py > prep.center_y) ? prep.r_br : prep.r_tr)
                    : ((py > prep.center_y) ? prep.r_bl : prep.r_tl);
                return eval_squircle_box_distance(
                    std::abs(px - prep.center_x), std::abs(py - prep.center_y),
                    prep.half_w, prep.half_h, r);
            };
            auto sample_shifted = [&](float px, float py) noexcept -> float {
                const float dx = px - ox - prep.center_x;
                const float dy = py - oy - prep.center_y;
                const float r = (dx > 0.0f)
                    ? ((dy > 0.0f) ? prep.r_br : prep.r_tr)
                    : ((dy > 0.0f) ? prep.r_bl : prep.r_tl);
                return eval_squircle_box_distance(
                    std::abs(dx), std::abs(dy), prep.half_w, prep.half_h, r);
            };

            for (uint32_t ly = ly0; ly < ly1; ++ly) {
                const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                const uint32_t row_off = ly * 16u;
                for (uint32_t lx = lx0; lx < lx1; ++lx) {
                    const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                    const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                    if (clip_a <= 0.0001f) continue;

                    const float cov_outer = evaluate_coverage(sample_dist(p_x, p_y));
                    if (cov_outer <= 0.0001f) continue;

                    const float d_in = sample_shifted(p_x, p_y) + spread;
                    const float erfv = erf_approx(d_in * inv_s);
                    const float inset_a = std::clamp(0.5f * (1.0f + erfv), 0.0f, 1.0f) * cov_outer * clip_a;
                    if (inset_a <= 0.0001f) continue;

                    const float sa = ca * inset_a;
                    const float one_minus_sa = 1.0f - sa;
                    const uint32_t idx = row_off + lx;
                    tile_r[idx] = cr * inset_a + tile_r[idx] * one_minus_sa;
                    tile_g[idx] = cg * inset_a + tile_g[idx] * one_minus_sa;
                    tile_b[idx] = cb * inset_a + tile_b[idx] * one_minus_sa;
                    tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                }
            }
            continue;
        }

        // 通道 E: 通用圆角 SDF / 描边 / 解析高斯阴影 / 线性渐变 / 亚克力微颗粒通道 (仅遍历包围盒内有效像素)
        const bool has_border = (prim.border_width > 0.0f);
        const float half_border = prim.border_width * 0.5f;
        const float cr = prim.color_r, cg = prim.color_g, cb = prim.color_b, ca = prim.color_a;
        const float acrylic_scale = prep.is_acrylic ? std::max(prim.shadow_blur, 1.0f) : 1.0f;
        const float acrylic_amp = prep.is_acrylic ? std::clamp(prim.shadow_spread, 0.0f, 0.25f) : 0.0f;

        float gx0 = prim.shadow_offset_x, gy0 = prim.shadow_offset_y;
        float dx_g = prim.shadow_blur - gx0;
        float dy_g = prim.shadow_spread - gy0;
        float len2_g = dx_g * dx_g + dy_g * dy_g;
        if (prep.is_gradient && len2_g <= 1e-6f) {
            gx0 = prim.min_x;
            gy0 = prim.min_y;
            dx_g = 0.0f;
            dy_g = prim.max_y - prim.min_y;
            len2_g = dy_g * dy_g;
        }
        const float inv_len2_g = (len2_g > 1e-6f) ? (1.0f / len2_g) : 0.0f;
        const float c1r = static_cast<float>(prim.atlas_u0) * (1.0f / 65535.0f);
        const float c1g = static_cast<float>(prim.atlas_v0) * (1.0f / 65535.0f);
        const float c1b = static_cast<float>(prim.atlas_u1) * (1.0f / 65535.0f);
        const float c1a = static_cast<float>(prim.atlas_v1) * (1.0f / 65535.0f);

        // 预计算列级阴影 fx (每列仅算 1 次，免除 16 行重复计算 erf)
        alignas(16) float col_shadow_fx[16]{};
        if (prep.has_shadow) {
            for (uint32_t lx = lx0; lx < lx1; ++lx) {
                float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                col_shadow_fx[lx] = 0.5f * (erf_approx((p_x - prep.s_min_x) * prep.inv_sigma) -
                                            erf_approx((p_x - prep.s_max_x) * prep.inv_sigma));
            }
            // 纯阴影瓦片极速路径：若本瓦片完全在卡片本体外接框之外，跳过全部 SDF 计算，仅执行 SSE2 阴影混合
            if (tile_f_end_x <= prim.min_x - 1.0f || tile_f_start_x >= prim.max_x + 1.0f ||
                tile_f_end_y <= prim.min_y - 1.0f || tile_f_start_y >= prim.max_y + 1.0f)
            {
                for (uint32_t ly = ly0; ly < ly1; ++ly) {
                    const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
                    const float row_sy = 0.5f * (erf_approx((p_y - prep.s_min_y) * prep.inv_sigma) -
                                                 erf_approx((p_y - prep.s_max_y) * prep.inv_sigma));
                    if (row_sy <= 0.0005f) continue;
                    const uint32_t row_off = ly * 16u;
                    const float row_scale = ca * row_sy;
                    uint32_t lx = lx0;
#if KT_CPU_HAS_SSE2
                    if (!need_clip) {
                        const __m128 v_scale = _mm_set1_ps(row_scale);
                        const __m128 v_one = _mm_set1_ps(1.0f);
                        for (; lx + 4u <= lx1; lx += 4u) {
                            const uint32_t idx = row_off + lx;
                            const __m128 v_sa = _mm_mul_ps(_mm_loadu_ps(col_shadow_fx + lx), v_scale);
                            const __m128 v_omsa = _mm_sub_ps(v_one, v_sa);
                            _mm_storeu_ps(tile_r + idx, _mm_mul_ps(_mm_loadu_ps(tile_r + idx), v_omsa));
                            _mm_storeu_ps(tile_g + idx, _mm_mul_ps(_mm_loadu_ps(tile_g + idx), v_omsa));
                            _mm_storeu_ps(tile_b + idx, _mm_mul_ps(_mm_loadu_ps(tile_b + idx), v_omsa));
                            _mm_storeu_ps(tile_a + idx, _mm_add_ps(v_sa, _mm_mul_ps(_mm_loadu_ps(tile_a + idx), v_omsa)));
                        }
                    }
#endif
                    for (; lx < lx1; ++lx) {
                        const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                        const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                        if (clip_a <= 0.0001f) continue;
                        const float shadow_intensity = col_shadow_fx[lx] * row_sy;
                        if (shadow_intensity > 0.0005f) {
                            const float src_a = ca * shadow_intensity * clip_a;
                            const float one_minus_sa = 1.0f - src_a;
                            const uint32_t idx = row_off + lx;
                            tile_r[idx] *= one_minus_sa;
                            tile_g[idx] *= one_minus_sa;
                            tile_b[idx] *= one_minus_sa;
                            tile_a[idx] = src_a + tile_a[idx] * one_minus_sa;
                        }
                    }
                }
                continue;
            }
        }

        for (uint32_t ly = ly0; ly < ly1; ++ly) {
            const float p_y = tile_f_start_y + static_cast<float>(ly) + 0.5f;
            const uint32_t row_off = ly * 16u;
            const float row_sy = prep.has_shadow
                ? 0.5f * (erf_approx((p_y - prep.s_min_y) * prep.inv_sigma) -
                          erf_approx((p_y - prep.s_max_y) * prep.inv_sigma))
                : 0.0f;
            const bool y_gt = (p_y > prep.center_y);
            const float r_left = y_gt ? prep.r_bl : prep.r_tl;
            const float r_right = y_gt ? prep.r_br : prep.r_tr;
            const float abs_dy = std::abs(p_y - prep.center_y);

            // 圆角矩形中部直边带极速路径：留足 1.36x 超椭圆延伸过渡带，远离上下圆角区时直接退化为 1D 水平覆盖率 + SSE2 内段批量混合
            const float corner_reach = std::min(std::min(prep.half_w, prep.half_h), prep.max_r * 1.36f);
            if (!prep.is_gradient && !prep.is_acrylic && !prep.has_shadow && !has_border &&
                p_y >= prim.min_y + corner_reach + 0.5f && p_y <= prim.max_y - corner_reach - 0.5f)
            {
#if KT_CPU_HAS_SSE2
                if (!need_clip) {
                    const uint32_t in_x0 = static_cast<uint32_t>(std::clamp<int32_t>(
                        static_cast<int32_t>(std::ceil(prim.min_x - tile_f_start_x)), static_cast<int32_t>(lx0), static_cast<int32_t>(lx1)));
                    const uint32_t in_x1 = static_cast<uint32_t>(std::clamp<int32_t>(
                        static_cast<int32_t>(std::floor(prim.max_x - tile_f_start_x)), static_cast<int32_t>(in_x0), static_cast<int32_t>(lx1)));
                    auto blend_edge = [&](uint32_t lx) noexcept {
                        const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                        const float geom_cov = std::clamp(0.5f - (std::abs(p_x - prep.center_x) - prep.half_w), 0.0f, 1.0f);
                        if (geom_cov <= 0.0001f) return;
                        const float sa = ca * geom_cov;
                        const float one_minus_sa = 1.0f - sa;
                        const uint32_t idx = row_off + lx;
                        tile_r[idx] = cr * geom_cov + tile_r[idx] * one_minus_sa;
                        tile_g[idx] = cg * geom_cov + tile_g[idx] * one_minus_sa;
                        tile_b[idx] = cb * geom_cov + tile_b[idx] * one_minus_sa;
                        tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                    };
                    for (uint32_t lx = lx0; lx < in_x0; ++lx) blend_edge(lx);
                    uint32_t lx = in_x0;
                    if (ca >= 0.9999f) {
                        const __m128 vcr = _mm_set1_ps(cr);
                        const __m128 vcg = _mm_set1_ps(cg);
                        const __m128 vcb = _mm_set1_ps(cb);
                        const __m128 vca = _mm_set1_ps(ca);
                        for (; lx + 4u <= in_x1; lx += 4u) {
                            const uint32_t idx = row_off + lx;
                            _mm_storeu_ps(tile_r + idx, vcr);
                            _mm_storeu_ps(tile_g + idx, vcg);
                            _mm_storeu_ps(tile_b + idx, vcb);
                            _mm_storeu_ps(tile_a + idx, vca);
                        }
                        for (; lx < in_x1; ++lx) {
                            const uint32_t idx = row_off + lx;
                            tile_r[idx] = cr; tile_g[idx] = cg; tile_b[idx] = cb; tile_a[idx] = ca;
                        }
                    } else {
                        const float one_minus_ca = 1.0f - ca;
                        const __m128 vcr = _mm_set1_ps(cr);
                        const __m128 vcg = _mm_set1_ps(cg);
                        const __m128 vcb = _mm_set1_ps(cb);
                        const __m128 vca = _mm_set1_ps(ca);
                        const __m128 vomsa = _mm_set1_ps(one_minus_ca);
                        for (; lx + 4u <= in_x1; lx += 4u) {
                            const uint32_t idx = row_off + lx;
                            _mm_storeu_ps(tile_r + idx, _mm_add_ps(vcr, _mm_mul_ps(_mm_loadu_ps(tile_r + idx), vomsa)));
                            _mm_storeu_ps(tile_g + idx, _mm_add_ps(vcg, _mm_mul_ps(_mm_loadu_ps(tile_g + idx), vomsa)));
                            _mm_storeu_ps(tile_b + idx, _mm_add_ps(vcb, _mm_mul_ps(_mm_loadu_ps(tile_b + idx), vomsa)));
                            _mm_storeu_ps(tile_a + idx, _mm_add_ps(vca, _mm_mul_ps(_mm_loadu_ps(tile_a + idx), vomsa)));
                        }
                        for (; lx < in_x1; ++lx) {
                            const uint32_t idx = row_off + lx;
                            tile_r[idx] = cr + tile_r[idx] * one_minus_ca;
                            tile_g[idx] = cg + tile_g[idx] * one_minus_ca;
                            tile_b[idx] = cb + tile_b[idx] * one_minus_ca;
                            tile_a[idx] = ca + tile_a[idx] * one_minus_ca;
                        }
                    }
                    for (uint32_t rx = in_x1; rx < lx1; ++rx) blend_edge(rx);
                    continue;
                }
#endif
                for (uint32_t lx = lx0; lx < lx1; ++lx) {
                    const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                    const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                    if (clip_a <= 0.0001f) continue;
                    const float geom_cov = std::clamp(0.5f - (std::abs(p_x - prep.center_x) - prep.half_w), 0.0f, 1.0f) * clip_a;
                    if (geom_cov <= 0.0001f) continue;
                    const float sa = ca * geom_cov;
                    const float one_minus_sa = 1.0f - sa;
                    const uint32_t idx = row_off + lx;
                    tile_r[idx] = cr * geom_cov + tile_r[idx] * one_minus_sa;
                    tile_g[idx] = cg * geom_cov + tile_g[idx] * one_minus_sa;
                    tile_b[idx] = cb * geom_cov + tile_b[idx] * one_minus_sa;
                    tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                }
                continue;
            }

            for (uint32_t lx = lx0; lx < lx1; ++lx) {
                const float p_x = tile_f_start_x + static_cast<float>(lx) + 0.5f;
                const float clip_a = need_clip ? eval_clip_alpha(p_x, p_y, prim.clip_index, clip_rects) : 1.0f;
                if (clip_a <= 0.0001f) continue;
                const uint32_t idx = row_off + lx;

                if (prep.has_shadow) {
                    float shadow_intensity = col_shadow_fx[lx] * row_sy;
                    if (shadow_intensity > 0.0005f) {
                        float src_a = ca * shadow_intensity * clip_a;
                        float one_minus_sa = 1.0f - src_a;
                        tile_r[idx] *= one_minus_sa;
                        tile_g[idx] *= one_minus_sa;
                        tile_b[idx] *= one_minus_sa;
                        tile_a[idx] = src_a + tile_a[idx] * one_minus_sa;
                    }
                }

                float r = (p_x > prep.center_x) ? r_right : r_left;
                float dist = eval_squircle_box_distance(
                    std::abs(p_x - prep.center_x), abs_dy, prep.half_w, prep.half_h, r);
                if (has_border) {
                    dist = std::abs(dist + half_border) - half_border;
                }
                float geom_cov = evaluate_coverage(dist) * clip_a;
                if (geom_cov > 0.0001f) {
                    if (prep.is_acrylic) {
                        const float g_off = eval_acrylic_grain(p_x, p_y, acrylic_scale) * acrylic_amp * ca;
                        const float br = std::clamp(cr + g_off, 0.0f, ca);
                        const float bg = std::clamp(cg + g_off, 0.0f, ca);
                        const float bb = std::clamp(cb + g_off, 0.0f, ca);
                        const float sa = ca * geom_cov;
                        const float one_minus_sa = 1.0f - sa;
                        tile_r[idx] = br * geom_cov + tile_r[idx] * one_minus_sa;
                        tile_g[idx] = bg * geom_cov + tile_g[idx] * one_minus_sa;
                        tile_b[idx] = bb * geom_cov + tile_b[idx] * one_minus_sa;
                        tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                    } else if (prep.is_gradient) {
                        const float t = (inv_len2_g > 0.0f)
                            ? std::clamp(((p_x - gx0) * dx_g + (p_y - gy0) * dy_g) * inv_len2_g, 0.0f, 1.0f)
                            : 0.0f;
                        float gr, gg, gb, ga;
                        if (prep.is_oklab_gradient) {
                            ga = std::clamp(ca + (c1a - ca) * t, 0.0f, 1.0f);
                            const math::OkLab mid_lab{
                                prep.lab0.L + (prep.lab1.L - prep.lab0.L) * t,
                                prep.lab0.a + (prep.lab1.a - prep.lab0.a) * t,
                                prep.lab0.b + (prep.lab1.b - prep.lab0.b) * t
                            };
                            const math::Color mid_srgb = math::oklab_to_srgb(mid_lab, ga);
                            gr = mid_srgb.r * ga;
                            gg = mid_srgb.g * ga;
                            gb = mid_srgb.b * ga;
                        } else {
                            gr = cr + (c1r - cr) * t;
                            gg = cg + (c1g - cg) * t;
                            gb = cb + (c1b - cb) * t;
                            ga = ca + (c1a - ca) * t;
                        }
                        const float sa = ga * geom_cov;
                        const float one_minus_sa = 1.0f - sa;
                        tile_r[idx] = gr * geom_cov + tile_r[idx] * one_minus_sa;
                        tile_g[idx] = gg * geom_cov + tile_g[idx] * one_minus_sa;
                        tile_b[idx] = gb * geom_cov + tile_b[idx] * one_minus_sa;
                        tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                    } else {
                        float sa = ca * geom_cov;
                        float one_minus_sa = 1.0f - sa;
                        tile_r[idx] = cr * geom_cov + tile_r[idx] * one_minus_sa;
                        tile_g[idx] = cg * geom_cov + tile_g[idx] * one_minus_sa;
                        tile_b[idx] = cb * geom_cov + tile_b[idx] * one_minus_sa;
                        tile_a[idx] = sa + tile_a[idx] * one_minus_sa;
                    }
                }
            }
        }
    }

    // 4. 紧凑单遍 32-bit 打包写回目标 RGBA8 帧缓冲 (SSE2 4 像素向量化打包)
#if KT_CPU_HAS_SSE2
    const __m128 v_zero = _mm_setzero_ps();
    const __m128 v_one = _mm_set1_ps(1.0f);
    const __m128 v_255 = _mm_set1_ps(255.0f);
    auto store_4px_sse2 = [&](uint32_t* dst4, __m128 vr, __m128 vg, __m128 vb, __m128 va) noexcept {
        __m128i ir = _mm_cvtps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(vr, v_zero), v_one), v_255));
        __m128i ig = _mm_cvtps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(vg, v_zero), v_one), v_255));
        __m128i ib = _mm_cvtps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(vb, v_zero), v_one), v_255));
        __m128i ia = _mm_cvtps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(va, v_zero), v_one), v_255));
        __m128i packed = output_bgra8
            ? _mm_or_si128(_mm_or_si128(ib, _mm_slli_epi32(ig, 8)),
                           _mm_or_si128(_mm_slli_epi32(ir, 16), _mm_slli_epi32(ia, 24)))
            : _mm_or_si128(_mm_or_si128(ir, _mm_slli_epi32(ig, 8)),
                           _mm_or_si128(_mm_slli_epi32(ib, 16), _mm_slli_epi32(ia, 24)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst4), packed);
    };
#endif
    if (enable_dithering) {
        constexpr float kInv255 = 1.0f / 255.0f;
        for (uint32_t ly = 0; ly < tile_h; ++ly) {
            const uint32_t row_off = ly * 16u;
            const uint32_t py = start_y + ly;
            uint32_t* row_dst = reinterpret_cast<uint32_t*>(dst_framebuffer + (static_cast<size_t>(py) * width + start_x) * 4);
            uint32_t lx = 0;
#if KT_CPU_HAS_SSE2
            for (; lx + 4u <= tile_w; lx += 4u) {
                const uint32_t idx = row_off + lx;
                const __m128 va = _mm_load_ps(tile_a + idx);
                const __m128 d0 = _mm_set_ps(
                    (tile_a[idx + 3u] > 0.0f) ? ((eval_ign(start_x + lx + 3u, py) - 0.5f) * kInv255) : 0.0f,
                    (tile_a[idx + 2u] > 0.0f) ? ((eval_ign(start_x + lx + 2u, py) - 0.5f) * kInv255) : 0.0f,
                    (tile_a[idx + 1u] > 0.0f) ? ((eval_ign(start_x + lx + 1u, py) - 0.5f) * kInv255) : 0.0f,
                    (tile_a[idx + 0u] > 0.0f) ? ((eval_ign(start_x + lx + 0u, py) - 0.5f) * kInv255) : 0.0f);
                store_4px_sse2(row_dst + lx,
                               _mm_add_ps(_mm_load_ps(tile_r + idx), d0),
                               _mm_add_ps(_mm_load_ps(tile_g + idx), d0),
                               _mm_add_ps(_mm_load_ps(tile_b + idx), d0),
                               va);
            }
#endif
            for (; lx < tile_w; ++lx) {
                const uint32_t idx = row_off + lx;
                const float dither = (tile_a[idx] > 0.0f) ? ((eval_ign(start_x + lx, py) - 0.5f) * kInv255) : 0.0f;
                uint32_t r = static_cast<uint32_t>(std::clamp(tile_r[idx] + dither, 0.0f, 1.0f) * 255.0f + 0.5f);
                uint32_t g = static_cast<uint32_t>(std::clamp(tile_g[idx] + dither, 0.0f, 1.0f) * 255.0f + 0.5f);
                uint32_t b = static_cast<uint32_t>(std::clamp(tile_b[idx] + dither, 0.0f, 1.0f) * 255.0f + 0.5f);
                uint32_t a = static_cast<uint32_t>(std::clamp(tile_a[idx], 0.0f, 1.0f) * 255.0f + 0.5f);
                row_dst[lx] = output_bgra8
                    ? (b | (g << 8) | (r << 16) | (a << 24))
                    : (r | (g << 8) | (b << 16) | (a << 24));
            }
        }
    } else {
        for (uint32_t ly = 0; ly < tile_h; ++ly) {
            const uint32_t row_off = ly * 16u;
            uint32_t* row_dst = reinterpret_cast<uint32_t*>(dst_framebuffer + (static_cast<size_t>(start_y + ly) * width + start_x) * 4);
            uint32_t lx = 0;
#if KT_CPU_HAS_SSE2
            for (; lx + 4u <= tile_w; lx += 4u) {
                const uint32_t idx = row_off + lx;
                store_4px_sse2(row_dst + lx,
                               _mm_load_ps(tile_r + idx),
                               _mm_load_ps(tile_g + idx),
                               _mm_load_ps(tile_b + idx),
                               _mm_load_ps(tile_a + idx));
            }
#endif
            for (; lx < tile_w; ++lx) {
                const uint32_t idx = row_off + lx;
                uint32_t r = static_cast<uint32_t>(std::clamp(tile_r[idx], 0.0f, 1.0f) * 255.0f + 0.5f);
                uint32_t g = static_cast<uint32_t>(std::clamp(tile_g[idx], 0.0f, 1.0f) * 255.0f + 0.5f);
                uint32_t b = static_cast<uint32_t>(std::clamp(tile_b[idx], 0.0f, 1.0f) * 255.0f + 0.5f);
                uint32_t a = static_cast<uint32_t>(std::clamp(tile_a[idx], 0.0f, 1.0f) * 255.0f + 0.5f);
                row_dst[lx] = output_bgra8
                    ? (b | (g << 8) | (r << 16) | (a << 24))
                    : (r | (g << 8) | (b << 16) | (a << 24));
            }
        }
    }
}

inline uint32_t avg2_rgba8(uint32_t a, uint32_t b) noexcept {
    return (a & b) + (((a ^ b) & 0xFEFEFEFEu) >> 1);
}

inline uint64_t unpack_rgba64_fast(const uint8_t* p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, 4u);
    uint64_t v64 = static_cast<uint64_t>(v);
    v64 = (v64 | (v64 << 16)) & 0x0000FFFF0000FFFFULL;
    return (v64 | (v64 << 8)) & 0x00FF00FF00FF00FFULL;
}

struct BackdropCompX {
    int32_t x0;
    int32_t x1;
    uint32_t fx;
    uint32_t inv_fx;
};

void apply_backdrop_blur_prim(
    const core::UiPrimitive& prim,
    std::span<const core::ClipRect> clip_rects,
    uint32_t width,
    uint32_t height,
    uint8_t* dst_framebuffer,
    bool enable_acrylic_grain,
    uint32_t thread_count,
    bool output_bgra8 = false)
{
    const uint32_t ch_r = output_bgra8 ? 2u : 0u;
    const uint32_t ch_b = output_bgra8 ? 0u : 2u;
    const int bx0 = std::clamp(static_cast<int>(std::floor(prim.min_x)), 0, static_cast<int>(width));
    const int by0 = std::clamp(static_cast<int>(std::floor(prim.min_y)), 0, static_cast<int>(height));
    const int bx1 = std::clamp(static_cast<int>(std::ceil(prim.max_x)), 0, static_cast<int>(width));
    const int by1 = std::clamp(static_cast<int>(std::ceil(prim.max_y)), 0, static_cast<int>(height));
    if (bx1 <= bx0 || by1 <= by0) return;

    const int pad = std::clamp(static_cast<int>(std::ceil(prim.shadow_blur * 1.0f)), 24, 56);
    const int rx0 = std::max(0, bx0 - pad);
    const int ry0 = std::max(0, by0 - pad);
    const int rx1 = std::min(static_cast<int>(width), bx1 + pad);
    const int ry1 = std::min(static_cast<int>(height), by1 + pad);
    const uint32_t rw = static_cast<uint32_t>(rx1 - rx0);
    const uint32_t rh = static_cast<uint32_t>(ry1 - ry0);
    if (rw == 0 || rh == 0) return;

    // 对重度背景毛玻璃 (>=32x32) 直接以 2x2 SWAR 盒滤波降采样到半分辨率进行哈希、缓存与 3 层 Kawase 模糊：
    // 1. 等效 4 层金字塔扩散半径，视觉无损
    // 2. 拷贝、哈希、模糊与缓存内存均降至 1/4，彻底消除全分辨率最后一级 8-tap Upsample 瓶颈
    const bool half_res = (rw >= 32u && rh >= 32u);
    const uint32_t sw = half_res ? ((rw + 1u) >> 1) : rw;
    const uint32_t sh = half_res ? ((rh + 1u) >> 1) : rh;

    KT_THREAD_LOCAL std::vector<uint8_t> tl_crop;
    const size_t crop_bytes = static_cast<size_t>(sw) * sh * 4u;
    tl_crop.resize(crop_bytes);

    uint64_t crop_hash = 0xcbf29ce484222325ULL;
    auto fnv_step = [](uint64_t h, uint64_t v) noexcept -> uint64_t {
        return (h ^ v) * 0x100000001b3ULL;
    };
    crop_hash = fnv_step(crop_hash, (static_cast<uint64_t>(sw) << 32u) | sh);

    if (half_res) {
        const size_t fb_stride = static_cast<size_t>(width) * 4u;
        const size_t dst_stride = static_cast<size_t>(sw) * 4u;
        for (uint32_t sy = 0; sy < sh; ++sy) {
            const uint32_t y0 = sy * 2u;
            const uint32_t y1 = std::min(y0 + 1u, rh - 1u);
            const uint8_t* src0 = dst_framebuffer + (static_cast<size_t>(ry0 + y0) * width + rx0) * 4u;
            const uint8_t* src1 = dst_framebuffer + (static_cast<size_t>(ry0 + y1) * width + rx0) * 4u;
            uint8_t* dst_row = tl_crop.data() + static_cast<size_t>(sy) * dst_stride;
            (void)fb_stride;

            uint32_t sx = 0;
            const uint32_t full_pairs = rw >> 1;
            for (; sx < full_pairs; ++sx) {
                const size_t off = static_cast<size_t>(sx) * 8u;
                uint32_t p00, p10, p01, p11;
                std::memcpy(&p00, src0 + off, 4u);
                std::memcpy(&p10, src0 + off + 4u, 4u);
                std::memcpy(&p01, src1 + off, 4u);
                std::memcpy(&p11, src1 + off + 4u, 4u);
                const uint32_t avg = avg2_rgba8(avg2_rgba8(p00, p10), avg2_rgba8(p01, p11));
                std::memcpy(dst_row + static_cast<size_t>(sx) * 4u, &avg, 4u);
                crop_hash = fnv_step(crop_hash, avg);
            }
            if (sx < sw) {
                const size_t off = static_cast<size_t>(rw - 1u) * 4u;
                uint32_t p0, p1;
                std::memcpy(&p0, src0 + off, 4u);
                std::memcpy(&p1, src1 + off, 4u);
                const uint32_t avg = avg2_rgba8(p0, p1);
                std::memcpy(dst_row + static_cast<size_t>(sx) * 4u, &avg, 4u);
                crop_hash = fnv_step(crop_hash, avg);
            }
        }
    } else {
        const size_t row_bytes = static_cast<size_t>(rw) * 4u;
        const size_t row_qwords = row_bytes / 8u;
        for (uint32_t y = 0; y < rh; ++y) {
            const uint8_t* src = dst_framebuffer + (static_cast<size_t>(ry0 + y) * width + rx0) * 4u;
            uint8_t* dst = tl_crop.data() + static_cast<size_t>(y) * row_bytes;
            std::memcpy(dst, src, row_bytes);
            for (size_t q = 0; q < row_qwords; ++q) {
                uint64_t w;
                std::memcpy(&w, src + q * 8u, 8u);
                crop_hash = fnv_step(crop_hash, w);
            }
            if ((row_bytes & 4u) != 0u) {
                uint32_t tail = 0;
                std::memcpy(&tail, src + row_qwords * 8u, 4u);
                crop_hash = fnv_step(crop_hash, tail);
            }
        }
    }

    struct BackdropCacheSlot {
        uint32_t sw{0};
        uint32_t sh{0};
        float radius{0.0f};
        uint64_t hash{0};
        uint64_t last_used{0};
        std::vector<uint8_t> blurred;
    };
    static constexpr size_t kBlurCacheSlots = 16u;
    KT_THREAD_LOCAL std::array<BackdropCacheSlot, kBlurCacheSlots> tl_blur_cache{};
    KT_THREAD_LOCAL uint64_t tl_cache_tick{0};
    const uint64_t now_tick = ++tl_cache_tick;

    const float blur_radius = std::max(28.0f, prim.shadow_blur);
    BackdropCacheSlot* hit = nullptr;
    BackdropCacheSlot* lru_slot = &tl_blur_cache[0];
    for (auto& slot : tl_blur_cache) {
        if (slot.sw == sw && slot.sh == sh && slot.radius == blur_radius &&
            slot.hash == crop_hash && slot.blurred.size() == crop_bytes) {
            hit = &slot;
            slot.last_used = now_tick;
            break;
        }
        if (slot.last_used < lru_slot->last_used) {
            lru_slot = &slot;
        }
    }

    if (!hit) {
        hit = lru_slot;
        hit->sw = sw;
        hit->sh = sh;
        hit->radius = blur_radius;
        hit->hash = crop_hash;
        hit->last_used = now_tick;
        hit->blurred.resize(crop_bytes);

        fx::BlurParams bp{};
        bp.quality = fx::BlurQuality::High;
        bp.radius = blur_radius;
        bp.offset_scale = 1.6f;
        bp.custom_levels = half_res ? 3u : 4u;
        fx::DualKawaseBlur::blur_cpu(tl_crop.data(), sw, sh, hit->blurred.data(), bp);
    }
    const uint8_t* blurred_data = hit->blurred.data();

    const float cx = (prim.min_x + prim.max_x) * 0.5f;
    const float cy = (prim.min_y + prim.max_y) * 0.5f;
    const float hw = (prim.max_x - prim.min_x) * 0.5f;
    const float hh = (prim.max_y - prim.min_y) * 0.5f;
    const float cap_r = std::min(hw, hh);
    const float rtl = std::clamp(prim.radius_top_left, 0.0f, cap_r);
    const float rtr = std::clamp(prim.radius_top_right, 0.0f, cap_r);
    const float rbr = std::clamp(prim.radius_bottom_right, 0.0f, cap_r);
    const float rbl = std::clamp(prim.radius_bottom_left, 0.0f, cap_r);
    const float max_r = std::max({rtl, rtr, rbr, rbl});
    const float inv_tint_a = 1.0f - prim.color_a;
    const float inv_ta_safe = (prim.color_a > 0.001f) ? (1.0f / prim.color_a) : 0.0f;
    const float tint_luma = (prim.color_r * 0.299f + prim.color_g * 0.587f + prim.color_b * 0.114f) * inv_ta_safe;
    constexpr float kInv255 = 1.0f / 255.0f;
    const bool need_clip = (prim.clip_index != core::INVALID_INDEX_U16 && !clip_rects.empty());

    // 无圆角裁切影响的内区包围盒：内部像素 cov 恒等于 1.0，跳过 squircle SDF 与 dst 读取混合
    const int ix0 = need_clip ? bx1 : std::clamp(static_cast<int>(std::ceil(prim.min_x + max_r + 1.0f)), bx0, bx1);
    const int ix1 = need_clip ? bx0 : std::clamp(static_cast<int>(std::floor(prim.max_x - max_r - 1.0f)), bx0, bx1);
    const int iy0 = need_clip ? by1 : std::clamp(static_cast<int>(std::ceil(prim.min_y + max_r + 1.0f)), by0, by1);
    const int iy1 = need_clip ? by0 : std::clamp(static_cast<int>(std::floor(prim.max_y - max_r - 1.0f)), by0, by1);

    const uint32_t box_w = static_cast<uint32_t>(bx1 - bx0);
    const uint32_t box_h = static_cast<uint32_t>(by1 - by0);
    const int32_t max_sx = static_cast<int32_t>(sw) - 1;
    const int32_t max_sy = static_cast<int32_t>(sh) - 1;

    KT_THREAD_LOCAL std::vector<BackdropCompX> tl_comp_x;
    if (half_res) {
        tl_comp_x.resize(box_w);
        for (uint32_t i = 0; i < box_w; ++i) {
            const float sx_f = (static_cast<float>((bx0 + static_cast<int>(i)) - rx0) + 0.5f) * 0.5f - 0.5f;
            const int32_t sx0 = static_cast<int32_t>(std::floor(sx_f));
            const uint32_t fx = static_cast<uint32_t>(std::clamp(static_cast<int32_t>((sx_f - static_cast<float>(sx0)) * 256.0f + 0.5f), 0, 256));
            tl_comp_x[i] = BackdropCompX{
                std::clamp(sx0, 0, max_sx),
                std::clamp(sx0 + 1, 0, max_sx),
                fx,
                256u - fx
            };
        }
    }
    const BackdropCompX* comp_x_ptr = half_res ? tl_comp_x.data() : nullptr;

    auto composite_row = [&](uint32_t row_idx) {
        const int py = by0 + static_cast<int>(row_idx);
        const float py_c = static_cast<float>(py) + 0.5f;
        const float dy = py_c - cy;
        const float ady = std::abs(dy);
        uint8_t* dst_row = dst_framebuffer + (static_cast<size_t>(py) * width + bx0) * 4u;
        const bool row_interior_y = (py >= iy0 && py < iy1 && ix0 < ix1);

        const uint8_t* b_row0 = nullptr;
        const uint8_t* b_row1 = nullptr;
        uint32_t fy = 0u, inv_fy = 256u;
        if (half_res) {
            const float sy_f = (static_cast<float>(py - ry0) + 0.5f) * 0.5f - 0.5f;
            const int32_t sy0 = static_cast<int32_t>(std::floor(sy_f));
            fy = static_cast<uint32_t>(std::clamp(static_cast<int32_t>((sy_f - static_cast<float>(sy0)) * 256.0f + 0.5f), 0, 256));
            inv_fy = 256u - fy;
            const int32_t csy0 = std::clamp(sy0, 0, max_sy);
            const int32_t csy1 = std::clamp(sy0 + 1, 0, max_sy);
            b_row0 = blurred_data + static_cast<size_t>(csy0) * sw * 4u;
            b_row1 = blurred_data + static_cast<size_t>(csy1) * sw * 4u;
        } else {
            b_row0 = blurred_data + (static_cast<size_t>(py - ry0) * sw + (bx0 - rx0)) * 4u;
        }

        auto sample_blurred = [&](uint32_t xi, float& br, float& bg, float& bb, float& ba) noexcept {
            if (half_res) {
                constexpr uint64_t kRound8 = 0x0080008000800080ULL;
                constexpr uint64_t kMask8  = 0x00FF00FF00FF00FFULL;
                const auto& cx_s = comp_x_ptr[xi];
                const uint64_t p00 = unpack_rgba64_fast(b_row0 + static_cast<size_t>(cx_s.x0) * 4u);
                const uint64_t p10 = unpack_rgba64_fast(b_row0 + static_cast<size_t>(cx_s.x1) * 4u);
                const uint64_t p01 = unpack_rgba64_fast(b_row1 + static_cast<size_t>(cx_s.x0) * 4u);
                const uint64_t p11 = unpack_rgba64_fast(b_row1 + static_cast<size_t>(cx_s.x1) * 4u);
                const uint64_t h0 = ((p00 * cx_s.inv_fx + p10 * cx_s.fx + kRound8) >> 8) & kMask8;
                const uint64_t h1 = ((p01 * cx_s.inv_fx + p11 * cx_s.fx + kRound8) >> 8) & kMask8;
                const uint64_t b = ((h0 * inv_fy + h1 * fy + kRound8) >> 8) & kMask8;
                const float c0 = static_cast<float>(b & 0xFFu) * kInv255;
                const float c1 = static_cast<float>((b >> 16) & 0xFFu) * kInv255;
                const float c2 = static_cast<float>((b >> 32) & 0xFFu) * kInv255;
                br = output_bgra8 ? c2 : c0;
                bg = c1;
                bb = output_bgra8 ? c0 : c2;
                ba = static_cast<float>((b >> 48) & 0xFFu) * kInv255;
            } else {
                const uint8_t* p = b_row0 + static_cast<size_t>(xi) * 4u;
                br = static_cast<float>(p[ch_r]) * kInv255;
                bg = static_cast<float>(p[1])    * kInv255;
                bb = static_cast<float>(p[ch_b]) * kInv255;
                ba = static_cast<float>(p[3])    * kInv255;
            }
        };

        auto shade_pixel = [&](uint32_t xi, float px_c, float cov, uint8_t* out_px) noexcept {
            float br, bg, bb, ba;
            sample_blurred(xi, br, bg, bb, ba);
            const float bg_luma = (ba > 0.001f) ? ((br * 0.299f + bg * 0.587f + bb * 0.114f) / ba) : 0.0f;
            const float lshift = (tint_luma - bg_luma) * 0.55f * ba;
            const float lr = std::clamp(br + lshift, 0.0f, ba);
            const float lg = std::clamp(bg + lshift, 0.0f, ba);
            const float lb = std::clamp(bb + lshift, 0.0f, ba);
            const float fa = std::clamp(prim.color_a + ba * inv_tint_a, 0.0f, 1.0f);
            const float grain = enable_acrylic_grain ? (eval_acrylic_grain(px_c, py_c, 1.0f) * 0.015f * fa) : 0.0f;
            const float fr = std::clamp(prim.color_r + lr * inv_tint_a + grain, 0.0f, fa);
            const float fg = std::clamp(prim.color_g + lg * inv_tint_a + grain, 0.0f, fa);
            const float fb = std::clamp(prim.color_b + lb * inv_tint_a + grain, 0.0f, fa);
            if (cov >= 0.999f) {
                out_px[ch_r] = static_cast<uint8_t>(fr * 255.0f + 0.5f);
                out_px[1]    = static_cast<uint8_t>(fg * 255.0f + 0.5f);
                out_px[ch_b] = static_cast<uint8_t>(fb * 255.0f + 0.5f);
                out_px[3]    = static_cast<uint8_t>(fa * 255.0f + 0.5f);
            } else {
                const float inv_c = 1.0f - cov;
                const float dr = static_cast<float>(out_px[ch_r]) * kInv255;
                const float dg = static_cast<float>(out_px[1])    * kInv255;
                const float db = static_cast<float>(out_px[ch_b]) * kInv255;
                const float da = static_cast<float>(out_px[3])    * kInv255;
                out_px[ch_r] = static_cast<uint8_t>(std::clamp(fr * cov + dr * inv_c, 0.0f, 1.0f) * 255.0f + 0.5f);
                out_px[1]    = static_cast<uint8_t>(std::clamp(fg * cov + dg * inv_c, 0.0f, 1.0f) * 255.0f + 0.5f);
                out_px[ch_b] = static_cast<uint8_t>(std::clamp(fb * cov + db * inv_c, 0.0f, 1.0f) * 255.0f + 0.5f);
                out_px[3]    = static_cast<uint8_t>(std::clamp(fa * cov + da * inv_c, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        };

        auto run_edge_span = [&](int x_start, int x_end) {
            uint8_t* p_dst = dst_row + static_cast<size_t>(x_start - bx0) * 4u;
            for (int px = x_start; px < x_end; ++px, p_dst += 4) {
                const float px_c = static_cast<float>(px) + 0.5f;
                const float dx = px_c - cx;
                const float raw_r = (dx >= 0.0f) ? ((dy >= 0.0f) ? rbr : rtr) : ((dy >= 0.0f) ? rbl : rtl);
                float cov = std::clamp(0.5f - eval_squircle_box_distance(std::abs(dx), ady, hw, hh, raw_r), 0.0f, 1.0f);
                if (need_clip && cov > 0.001f) {
                    cov *= eval_clip_alpha(px_c, py_c, prim.clip_index, clip_rects);
                }
                if (cov > 0.001f) {
                    shade_pixel(static_cast<uint32_t>(px - bx0), px_c, cov, p_dst);
                }
            }
        };

        if (!row_interior_y) {
            run_edge_span(bx0, bx1);
        } else {
            run_edge_span(bx0, ix0);
            uint8_t* p_dst = dst_row + static_cast<size_t>(ix0 - bx0) * 4u;
            for (int px = ix0; px < ix1; ++px, p_dst += 4) {
                shade_pixel(static_cast<uint32_t>(px - bx0), static_cast<float>(px) + 0.5f, 1.0f, p_dst);
            }
            run_edge_span(ix1, bx1);
        }
    };

#if (defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)) \
    || defined(NEXOS_KT_NO_THREADS)
    for (uint32_t r = 0; r < box_h; ++r) {
        composite_row(r);
    }
#else
    const uint32_t cpu_cores = std::thread::hardware_concurrency();
    const uint32_t threads = (thread_count > 0) ? thread_count : std::clamp(cpu_cores, 1u, 8u);
    if (threads <= 1u || box_h < 32u || static_cast<uint64_t>(box_w) * box_h < 16384u) {
        for (uint32_t r = 0; r < box_h; ++r) {
            composite_row(r);
        }
    } else {
        CpuTileThreadPool::instance().parallel_for_tiles(box_h, threads, composite_row);
    }
#endif
}
} // namespace

void CpuTileRasterizer::render_tile(
    uint32_t tile_x,
    uint32_t tile_y,
    uint32_t tile_id,
    uint32_t width,
    uint32_t height,
    std::span<const core::UiPrimitive> primitives,
    std::span<const uint32_t>          tile_indices,
    std::span<const core::TileHeader>  tile_headers,
    std::span<const core::ClipRect>    clip_rects,
    uint8_t* dst_framebuffer,
    const uint8_t* atlas_pixels,
    uint32_t atlas_width,
    uint32_t atlas_height,
    bool mica_enabled,
    const std::array<uint32_t, 16>* mica_grid,
    const uint8_t* color_atlas_pixels,
    uint32_t color_atlas_width,
    uint32_t color_atlas_height,
    bool enable_dithering,
    bool enable_font_gamma,
    bool enable_acrylic_grain)
{
    render_tile_range(
        tile_x, tile_y, tile_id, width, height,
        primitives, tile_indices, tile_headers, clip_rects, dst_framebuffer,
        atlas_pixels, atlas_width, atlas_height, mica_enabled, mica_grid,
        color_atlas_pixels, color_atlas_width, color_atlas_height,
        enable_dithering, enable_font_gamma, enable_acrylic_grain,
        0u, UINT32_MAX, false);
}

void CpuTileRasterizer::render(
    const RenderParams& params,
    uint8_t* dst_framebuffer)
{
    if (params.width == 0 || params.height == 0 || !dst_framebuffer) return;

    const uint32_t dirty_count = static_cast<uint32_t>(params.dirty_tiles.size());
    if (dirty_count == 0) return;

    const uint32_t tiles_x = (params.width + 15) / 16;

    // 帧级图元预处理缓存：
    // - 局部刷新（dirty_count <= 256 且远小于总图元数）：仅对脏瓦片实际引用的图元按需 prepare，跳过 95%+ 无关图元！
    // - 大面积/全屏刷新：一次性顺序预处理全部图元，消除跨数千瓦片的重复计算
    const uint32_t total_prim_count = static_cast<uint32_t>(params.primitives.size());
    KT_THREAD_LOCAL std::vector<FramePrim> tl_frame_prims;
    if (tl_frame_prims.size() < total_prim_count) {
        tl_frame_prims.resize(total_prim_count);
    }
    uint32_t first_backdrop_id = UINT32_MAX;
    if (dirty_count <= 256u && dirty_count * 4u < total_prim_count) {
        for (uint32_t i = 0; i < total_prim_count; ++i) {
            if ((params.primitives[i].flags & static_cast<uint16_t>(core::PrimitiveFlags::IsBackdropFilter)) != 0u) {
                first_backdrop_id = i;
                break;
            }
        }
        KT_THREAD_LOCAL std::vector<uint32_t> tl_prim_gen;
        KT_THREAD_LOCAL uint32_t tl_cur_gen = 0u;
        if (tl_prim_gen.size() < total_prim_count) {
            tl_prim_gen.resize(total_prim_count, 0u);
        }
        if (++tl_cur_gen == 0u) {
            std::fill(tl_prim_gen.begin(), tl_prim_gen.end(), 0u);
            tl_cur_gen = 1u;
        }
        const uint32_t gen = tl_cur_gen;
        for (uint32_t tid : params.dirty_tiles) {
            if (tid >= params.tile_headers.size()) continue;
            const auto& hdr = params.tile_headers[tid];
            const uint32_t end_idx = hdr.primitive_offset + hdr.primitive_count;
            for (uint32_t k = hdr.primitive_offset; k < end_idx; ++k) {
                const uint32_t pi = params.tile_indices[k];
                if (pi < total_prim_count && tl_prim_gen[pi] != gen) {
                    tl_prim_gen[pi] = gen;
                    prepare_frame_prim(tl_frame_prims[pi], params.primitives[pi],
                                       params.atlas_pixels, params.atlas_width, params.atlas_height,
                                       params.color_atlas_pixels, params.color_atlas_width, params.color_atlas_height,
                                       params.enable_font_gamma, params.direct_images);
                }
            }
        }
    } else {
        for (uint32_t i = 0; i < total_prim_count; ++i) {
            const auto& prim = params.primitives[i];
            if (first_backdrop_id == UINT32_MAX &&
                (prim.flags & static_cast<uint16_t>(core::PrimitiveFlags::IsBackdropFilter)) != 0) {
                first_backdrop_id = i;
            }
            prepare_frame_prim(tl_frame_prims[i], prim,
                               params.atlas_pixels, params.atlas_width, params.atlas_height,
                               params.color_atlas_pixels, params.color_atlas_width, params.color_atlas_height,
                               params.enable_font_gamma, params.direct_images);
        }
    }
    const FramePrim* frame_prims_ptr = (total_prim_count > 0u) ? tl_frame_prims.data() : nullptr;

    auto dispatch_tile_list = [&](std::span<const uint32_t> tile_list, uint32_t min_p, uint32_t max_p, bool load_dst) {
        const uint32_t list_count = static_cast<uint32_t>(tile_list.size());
        if (list_count == 0u) return;
        auto run_tile = [&](uint32_t i) {
            const uint32_t tile_id = tile_list[i];
            const uint32_t tx = tile_id % tiles_x;
            const uint32_t ty = tile_id / tiles_x;
            render_tile_range(tx, ty, tile_id, params.width, params.height,
                              params.primitives, params.tile_indices,
                              params.tile_headers, params.clip_rects,
                              dst_framebuffer,
                              params.atlas_pixels, params.atlas_width, params.atlas_height,
                              params.mica_enabled, &params.mica_grid,
                              params.color_atlas_pixels, params.color_atlas_width, params.color_atlas_height,
                              params.enable_dithering, params.enable_font_gamma, params.enable_acrylic_grain,
                              min_p, max_p, load_dst, frame_prims_ptr, params.output_bgra8);
        };
#if (defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)) \
    || defined(NEXOS_KT_NO_THREADS)
        for (uint32_t i = 0; i < list_count; ++i) {
            run_tile(i);
        }
#else
        const uint32_t cpu_cores = std::thread::hardware_concurrency();
        const uint32_t threads = (params.thread_count > 0)
            ? params.thread_count
            : calculate_worker_threads(list_count, cpu_cores);
        if (threads <= 1u || list_count <= 8u) {
            for (uint32_t i = 0; i < list_count; ++i) {
                run_tile(i);
            }
            return;
        }
        CpuTileThreadPool::instance().parallel_for_tiles(list_count, threads, run_tile);
#endif
    };

    if (first_backdrop_id == UINT32_MAX) {
        dispatch_tile_list(params.dirty_tiles, 0u, UINT32_MAX, false);
        return;
    }

    // 预筛与当前脏瓦片集合相交的 IsBackdropFilter，未触碰脏区的静止弹窗跳过模糊计算
    const uint32_t tiles_y = (params.height + 15u) / 16u;
    const uint32_t total_tiles = tiles_x * tiles_y;
    KT_THREAD_LOCAL std::vector<uint8_t> tl_dirty_mask;
    tl_dirty_mask.assign(total_tiles, 0u);
    for (uint32_t tid : params.dirty_tiles) {
        if (tid < total_tiles) tl_dirty_mask[tid] = 1u;
    }

    auto backdrop_touches_dirty = [&](const core::UiPrimitive& prim) noexcept -> bool {
        const int bx0 = std::clamp(static_cast<int>(std::floor(prim.min_x)), 0, static_cast<int>(params.width));
        const int by0 = std::clamp(static_cast<int>(std::floor(prim.min_y)), 0, static_cast<int>(params.height));
        const int bx1 = std::clamp(static_cast<int>(std::ceil(prim.max_x)), 0, static_cast<int>(params.width));
        const int by1 = std::clamp(static_cast<int>(std::ceil(prim.max_y)), 0, static_cast<int>(params.height));
        if (bx1 <= bx0 || by1 <= by0 || tiles_x == 0 || tiles_y == 0) return false;
        const uint32_t tx0 = static_cast<uint32_t>(bx0) / 16u;
        const uint32_t ty0 = static_cast<uint32_t>(by0) / 16u;
        const uint32_t tx1 = std::min(tiles_x - 1u, static_cast<uint32_t>(bx1 - 1) / 16u);
        const uint32_t ty1 = std::min(tiles_y - 1u, static_cast<uint32_t>(by1 - 1) / 16u);
        for (uint32_t ty = ty0; ty <= ty1; ++ty) {
            const uint32_t row_base = ty * tiles_x;
            for (uint32_t tx = tx0; tx <= tx1; ++tx) {
                if (tl_dirty_mask[row_base + tx] != 0u) return true;
            }
        }
        return false;
    };

    KT_THREAD_LOCAL std::vector<uint32_t> tl_seg_tiles;
    auto dispatch_segment = [&](uint32_t min_p, uint32_t max_p, bool load_dst) {
        if (!load_dst) {
            dispatch_tile_list(params.dirty_tiles, min_p, max_p, false);
            return;
        }
        // tile_indices 在每个瓦片内按 prim_idx 严格递增，O(1) 边界判断即可滤除该段无图元的瓦片
        tl_seg_tiles.clear();
        for (uint32_t tid : params.dirty_tiles) {
            if (tid >= params.tile_headers.size()) continue;
            const auto& hdr = params.tile_headers[tid];
            if (hdr.primitive_count == 0u) continue;
            const uint32_t first_p = params.tile_indices[hdr.primitive_offset];
            const uint32_t last_p = params.tile_indices[hdr.primitive_offset + hdr.primitive_count - 1u];
            if (last_p < min_p || first_p >= max_p) continue;
            tl_seg_tiles.push_back(tid);
        }
        dispatch_tile_list(tl_seg_tiles, min_p, max_p, true);
    };

    // 多层背景模糊依次分段合成：在每个活跃 IsBackdropFilter 图元前落盘先序背景，再执行局部模糊并继续后续层
    uint32_t seg_start = 0u;
    bool load_dst = false;
    const uint32_t prim_count = static_cast<uint32_t>(params.primitives.size());
    for (uint32_t i = first_backdrop_id; i < prim_count; ++i) {
        if ((params.primitives[i].flags & static_cast<uint16_t>(core::PrimitiveFlags::IsBackdropFilter)) != 0) {
            if (!backdrop_touches_dirty(params.primitives[i])) {
                continue;
            }
            if (i > seg_start) {
                dispatch_segment(seg_start, i, load_dst);
                load_dst = true;
            }
            apply_backdrop_blur_prim(
                params.primitives[i], params.clip_rects, params.width, params.height,
                dst_framebuffer, params.enable_acrylic_grain, params.thread_count, params.output_bgra8);
            load_dst = true;
            seg_start = i + 1u;
        }
    }
    if (seg_start < prim_count) {
        dispatch_segment(seg_start, UINT32_MAX, load_dst);
    }
}

} // namespace kernetile::cpu
