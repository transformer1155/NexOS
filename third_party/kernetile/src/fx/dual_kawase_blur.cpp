#include "kernetile/fx/dual_kawase_blur.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace kernetile::fx {

namespace {

inline uint32_t get_quality_levels(const BlurParams& params) {
    if (params.custom_levels > 0) {
        return std::clamp(params.custom_levels, 1u, 6u);
    }
    switch (params.quality) {
        case BlurQuality::Low:    return 1u;
        case BlurQuality::Medium: return 2u;
        case BlurQuality::High:   return 3u;
        default:                  return 2u;
    }
}

struct RowSpanY {
    int32_t cy0;
    int32_t cy1;
    uint32_t fy;   // 0..256
    uint32_t inv_fy; // 256 - fy
};

inline RowSpanY make_row_span_y(float py, int32_t max_y) noexcept {
    const int32_t y0 = static_cast<int32_t>(std::floor(py));
    const uint32_t fy = static_cast<uint32_t>(std::clamp(static_cast<int32_t>((py - static_cast<float>(y0)) * 256.0f + 0.5f), 0, 256));
    return RowSpanY{
        std::clamp(y0, 0, max_y),
        std::clamp(y0 + 1, 0, max_y),
        fy,
        256u - fy
    };
}

inline uint64_t unpack_rgba64(const uint8_t* p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, 4u);
    uint64_t v64 = static_cast<uint64_t>(v);
    v64 = (v64 | (v64 << 16)) & 0x0000FFFF0000FFFFULL;
    return (v64 | (v64 << 8)) & 0x00FF00FF00FF00FFULL;
}

inline uint64_t sample_bilinear_swar(
    const uint8_t* __restrict row0,
    const uint8_t* __restrict row1,
    int32_t cx0,
    int32_t cx1,
    uint32_t fx,
    uint32_t inv_fx,
    uint32_t fy,
    uint32_t inv_fy) noexcept
{
    constexpr uint64_t kRound8 = 0x0080008000800080ULL;
    constexpr uint64_t kMask8  = 0x00FF00FF00FF00FFULL;
    const uint64_t p00 = unpack_rgba64(row0 + static_cast<size_t>(cx0) * 4u);
    const uint64_t p10 = unpack_rgba64(row0 + static_cast<size_t>(cx1) * 4u);
    const uint64_t p01 = unpack_rgba64(row1 + static_cast<size_t>(cx0) * 4u);
    const uint64_t p11 = unpack_rgba64(row1 + static_cast<size_t>(cx1) * 4u);

    const uint64_t h0 = ((p00 * inv_fx + p10 * fx + kRound8) >> 8) & kMask8;
    const uint64_t h1 = ((p01 * inv_fx + p11 * fx + kRound8) >> 8) & kMask8;
    return ((h0 * inv_fy + h1 * fy + kRound8) >> 8) & kMask8;
}

struct UpsampleXSpan {
    RowSpanY c;
    RowSpanY p1;
    RowSpanY m1;
    RowSpanY p2;
    RowSpanY m2;
};

} // namespace

std::vector<BlurPassDesc> DualKawaseBlur::build_pass_plan(
    uint32_t width,
    uint32_t height,
    const BlurParams& params)
{
    std::vector<BlurPassDesc> passes;
    if (width == 0 || height == 0) {
        return passes;
    }

    uint32_t levels = get_quality_levels(params);

    // 金字塔各级分辨率：mip_dims[0] 为输入原图，mip_dims[k] 为第 k 级降采样纹理
    struct MipDim {
        uint32_t w{0};
        uint32_t h{0};
    };
    std::vector<MipDim> mip_dims(levels + 1);
    mip_dims[0] = {width, height};

    for (uint32_t i = 1; i <= levels; ++i) {
        mip_dims[i].w = std::max(1u, mip_dims[i - 1].w / 2);
        mip_dims[i].h = std::max(1u, mip_dims[i - 1].h / 2);
    }

    passes.reserve(levels * 2);
    uint32_t pass_index = 0;

    // 1. 降采样通道 (从原图逐步降采样至金字塔深层)
    for (uint32_t i = 0; i < levels; ++i) {
        BlurPassDesc desc{};
        desc.pass_index = pass_index++;
        desc.is_downsample = true;
        desc.input_width = mip_dims[i].w;
        desc.input_height = mip_dims[i].h;
        desc.output_width = mip_dims[i + 1].w;
        desc.output_height = mip_dims[i + 1].h;
        desc.pyramid_level = i;

        float offset = (1.0f + 0.5f * static_cast<float>(i)) * params.offset_scale;
        desc.uniforms.texel_size_x = 1.0f / static_cast<float>(desc.input_width);
        desc.uniforms.texel_size_y = 1.0f / static_cast<float>(desc.input_height);
        desc.uniforms.offset = offset;
        desc.uniforms.padding = 0.0f;

        passes.push_back(desc);
    }

    // 2. 升采样通道 (从金字塔深层逐步升采样恢复至全分辨率)
    for (int32_t i = static_cast<int32_t>(levels) - 1; i >= 0; --i) {
        uint32_t in_lvl = static_cast<uint32_t>(i + 1);
        uint32_t out_lvl = static_cast<uint32_t>(i);

        BlurPassDesc desc{};
        desc.pass_index = pass_index++;
        desc.is_downsample = false;
        desc.input_width = mip_dims[in_lvl].w;
        desc.input_height = mip_dims[in_lvl].h;
        desc.output_width = mip_dims[out_lvl].w;
        desc.output_height = mip_dims[out_lvl].h;
        desc.pyramid_level = out_lvl;

        float offset = (1.0f + 0.5f * static_cast<float>(i)) * params.offset_scale;
        desc.uniforms.texel_size_x = 1.0f / static_cast<float>(desc.input_width);
        desc.uniforms.texel_size_y = 1.0f / static_cast<float>(desc.input_height);
        desc.uniforms.offset = offset;
        desc.uniforms.padding = 0.0f;

        passes.push_back(desc);
    }

    return passes;
}

size_t DualKawaseBlur::calculate_pyramid_vram_bytes(
    uint32_t width,
    uint32_t height,
    const BlurParams& params)
{
    if (width == 0 || height == 0) return 0;

    uint32_t levels = get_quality_levels(params);
    size_t total_bytes = 0;

    uint32_t cur_w = width;
    uint32_t cur_h = height;

    // 统计各降采样中间层尺寸 (每个像素 4 字节 RGBA8)
    for (uint32_t i = 1; i <= levels; ++i) {
        cur_w = std::max(1u, cur_w / 2);
        cur_h = std::max(1u, cur_h / 2);
        total_bytes += static_cast<size_t>(cur_w) * cur_h * 4;
    }

    return total_bytes;
}

void DualKawaseBlur::sample_bilinear_rgba(
    const uint8_t* src,
    uint32_t w,
    uint32_t h,
    float u,
    float v,
    float out_color[4])
{
    // ClampToEdge 寻址模式保护
    u = std::clamp(u, 0.0f, 1.0f);
    v = std::clamp(v, 0.0f, 1.0f);

    float px = u * static_cast<float>(w) - 0.5f;
    float py = v * static_cast<float>(h) - 0.5f;

    int32_t x0 = static_cast<int32_t>(std::floor(px));
    int32_t y0 = static_cast<int32_t>(std::floor(py));
    int32_t x1 = x0 + 1;
    int32_t y1 = y0 + 1;

    float fx = px - static_cast<float>(x0);
    float fy = py - static_cast<float>(y0);

    // 边界安全 clamp
    int32_t cx0 = std::clamp(x0, 0, static_cast<int32_t>(w) - 1);
    int32_t cx1 = std::clamp(x1, 0, static_cast<int32_t>(w) - 1);
    int32_t cy0 = std::clamp(y0, 0, static_cast<int32_t>(h) - 1);
    int32_t cy1 = std::clamp(y1, 0, static_cast<int32_t>(h) - 1);

    auto get_pixel = [&](int32_t x, int32_t y, float rgba[4]) {
        size_t idx = (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4;
        rgba[0] = static_cast<float>(src[idx + 0]);
        rgba[1] = static_cast<float>(src[idx + 1]);
        rgba[2] = static_cast<float>(src[idx + 2]);
        rgba[3] = static_cast<float>(src[idx + 3]);
    };

    float p00[4], p10[4], p01[4], p11[4];
    get_pixel(cx0, cy0, p00);
    get_pixel(cx1, cy0, p10);
    get_pixel(cx0, cy1, p01);
    get_pixel(cx1, cy1, p11);

    float w00 = (1.0f - fx) * (1.0f - fy);
    float w10 = fx * (1.0f - fy);
    float w01 = (1.0f - fx) * fy;
    float w11 = fx * fy;

    for (int c = 0; c < 4; ++c) {
        out_color[c] = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
    }
}

void DualKawaseBlur::downsample_cpu(
    const uint8_t* src_rgba,
    uint32_t in_w,
    uint32_t in_h,
    uint8_t* dst_rgba,
    uint32_t out_w,
    uint32_t out_h,
    float offset)
{
    if (in_w == 0 || in_h == 0 || out_w == 0 || out_h == 0) return;

    const int32_t max_x = static_cast<int32_t>(in_w) - 1;
    const int32_t max_y = static_cast<int32_t>(in_h) - 1;
    const size_t stride = static_cast<size_t>(in_w) * 4u;

    // 预计算各偏移在 X 方向的分数权重 (px = ox * 2.0f + 0.5f + dx_off，相邻 ox 的小数部分完全恒定)
    auto x_frac = [](float p) noexcept -> std::pair<int32_t, uint32_t> {
        const float fl = std::floor(p);
        const uint32_t f = static_cast<uint32_t>(std::clamp(static_cast<int32_t>((p - fl) * 256.0f + 0.5f), 0, 256));
        return {static_cast<int32_t>(fl), f};
    };
    const auto [bx_c, fx_c] = x_frac(0.5f);
    const auto [bx_m, fx_m] = x_frac(0.5f - offset);
    const auto [bx_p, fx_p] = x_frac(0.5f + offset);
    const uint32_t inv_fx_c = 256u - fx_c;
    const uint32_t inv_fx_m = 256u - fx_m;
    const uint32_t inv_fx_p = 256u - fx_p;

    for (uint32_t oy = 0; oy < out_h; ++oy) {
        const float py_c = static_cast<float>(oy) * 2.0f + 0.5f;
        const RowSpanY ry_c = make_row_span_y(py_c, max_y);
        const RowSpanY ry_m = make_row_span_y(py_c - offset, max_y);
        const RowSpanY ry_p = make_row_span_y(py_c + offset, max_y);

        const uint8_t* rc0 = src_rgba + static_cast<size_t>(ry_c.cy0) * stride;
        const uint8_t* rc1 = src_rgba + static_cast<size_t>(ry_c.cy1) * stride;
        const uint8_t* rm0 = src_rgba + static_cast<size_t>(ry_m.cy0) * stride;
        const uint8_t* rm1 = src_rgba + static_cast<size_t>(ry_m.cy1) * stride;
        const uint8_t* rp0 = src_rgba + static_cast<size_t>(ry_p.cy0) * stride;
        const uint8_t* rp1 = src_rgba + static_cast<size_t>(ry_p.cy1) * stride;

        uint8_t* dst_row = dst_rgba + static_cast<size_t>(oy) * out_w * 4u;
        for (uint32_t ox = 0; ox < out_w; ++ox) {
            const int32_t base = static_cast<int32_t>(ox) * 2;
            const int32_t cx_c0 = std::clamp(base + bx_c, 0, max_x);
            const int32_t cx_c1 = std::clamp(base + bx_c + 1, 0, max_x);
            const int32_t cx_m0 = std::clamp(base + bx_m, 0, max_x);
            const int32_t cx_m1 = std::clamp(base + bx_m + 1, 0, max_x);
            const int32_t cx_p0 = std::clamp(base + bx_p, 0, max_x);
            const int32_t cx_p1 = std::clamp(base + bx_p + 1, 0, max_x);

            uint64_t sum = sample_bilinear_swar(rc0, rc1, cx_c0, cx_c1, fx_c, inv_fx_c, ry_c.fy, ry_c.inv_fy) << 2;
            sum += sample_bilinear_swar(rm0, rm1, cx_m0, cx_m1, fx_m, inv_fx_m, ry_m.fy, ry_m.inv_fy);
            sum += sample_bilinear_swar(rp0, rp1, cx_p0, cx_p1, fx_p, inv_fx_p, ry_p.fy, ry_p.inv_fy);
            sum += sample_bilinear_swar(rm0, rm1, cx_p0, cx_p1, fx_p, inv_fx_p, ry_m.fy, ry_m.inv_fy);
            sum += sample_bilinear_swar(rp0, rp1, cx_m0, cx_m1, fx_m, inv_fx_m, ry_p.fy, ry_p.inv_fy);

            const uint64_t avg = ((sum + 0x0004000400040004ULL) >> 3) & 0x00FF00FF00FF00FFULL;
            uint8_t* d = dst_row + static_cast<size_t>(ox) * 4u;
            d[0] = static_cast<uint8_t>(avg & 0xFFu);
            d[1] = static_cast<uint8_t>((avg >> 16) & 0xFFu);
            d[2] = static_cast<uint8_t>((avg >> 32) & 0xFFu);
            d[3] = static_cast<uint8_t>((avg >> 48) & 0xFFu);
        }
    }
}

void DualKawaseBlur::upsample_cpu(
    const uint8_t* src_rgba,
    uint32_t in_w,
    uint32_t in_h,
    uint8_t* dst_rgba,
    uint32_t out_w,
    uint32_t out_h,
    float offset)
{
    if (in_w == 0 || in_h == 0 || out_w == 0 || out_h == 0) return;

    const int32_t max_x = static_cast<int32_t>(in_w) - 1;
    const int32_t max_y = static_cast<int32_t>(in_h) - 1;
    const size_t stride = static_cast<size_t>(in_w) * 4u;
    const float off2 = offset * 2.0f;

    // 预计算 X 方向 5 组采样跨度表，消除外层每一行对 std::floor / clamp 的重复计算
    KT_THREAD_LOCAL std::vector<UpsampleXSpan> tl_x_spans;
    tl_x_spans.resize(out_w);
    for (uint32_t ox = 0; ox < out_w; ++ox) {
        const float px_c = (static_cast<float>(ox) + 0.5f) * 0.5f - 0.5f;
        tl_x_spans[ox] = UpsampleXSpan{
            make_row_span_y(px_c, max_x),
            make_row_span_y(px_c + offset, max_x),
            make_row_span_y(px_c - offset, max_x),
            make_row_span_y(px_c + off2, max_x),
            make_row_span_y(px_c - off2, max_x)
        };
    }

    for (uint32_t oy = 0; oy < out_h; ++oy) {
        const float py_c = (static_cast<float>(oy) + 0.5f) * 0.5f - 0.5f;
        const RowSpanY ry_c  = make_row_span_y(py_c, max_y);
        const RowSpanY ry_p1 = make_row_span_y(py_c + offset, max_y);
        const RowSpanY ry_m1 = make_row_span_y(py_c - offset, max_y);
        const RowSpanY ry_p2 = make_row_span_y(py_c + off2, max_y);
        const RowSpanY ry_m2 = make_row_span_y(py_c - off2, max_y);

        const uint8_t* r_c0  = src_rgba + static_cast<size_t>(ry_c.cy0) * stride;
        const uint8_t* r_c1  = src_rgba + static_cast<size_t>(ry_c.cy1) * stride;
        const uint8_t* r_p10 = src_rgba + static_cast<size_t>(ry_p1.cy0) * stride;
        const uint8_t* r_p11 = src_rgba + static_cast<size_t>(ry_p1.cy1) * stride;
        const uint8_t* r_m10 = src_rgba + static_cast<size_t>(ry_m1.cy0) * stride;
        const uint8_t* r_m11 = src_rgba + static_cast<size_t>(ry_m1.cy1) * stride;
        const uint8_t* r_p20 = src_rgba + static_cast<size_t>(ry_p2.cy0) * stride;
        const uint8_t* r_p21 = src_rgba + static_cast<size_t>(ry_p2.cy1) * stride;
        const uint8_t* r_m20 = src_rgba + static_cast<size_t>(ry_m2.cy0) * stride;
        const uint8_t* r_m21 = src_rgba + static_cast<size_t>(ry_m2.cy1) * stride;

        uint8_t* dst_row = dst_rgba + static_cast<size_t>(oy) * out_w * 4u;
        const UpsampleXSpan* x_spans = tl_x_spans.data();
        for (uint32_t ox = 0; ox < out_w; ++ox) {
            const auto& xs = x_spans[ox];

            // 4 个正交轴采样点 (权重 1)
            uint64_t sum = sample_bilinear_swar(r_c0,  r_c1,  xs.m2.cy0, xs.m2.cy1, xs.m2.fy, xs.m2.inv_fy, ry_c.fy,  ry_c.inv_fy);
            sum += sample_bilinear_swar(r_p20, r_p21, xs.c.cy0,  xs.c.cy1,  xs.c.fy,  xs.c.inv_fy,  ry_p2.fy, ry_p2.inv_fy);
            sum += sample_bilinear_swar(r_c0,  r_c1,  xs.p2.cy0, xs.p2.cy1, xs.p2.fy, xs.p2.inv_fy, ry_c.fy,  ry_c.inv_fy);
            sum += sample_bilinear_swar(r_m20, r_m21, xs.c.cy0,  xs.c.cy1,  xs.c.fy,  xs.c.inv_fy,  ry_m2.fy, ry_m2.inv_fy);
            // 4 个对角采样点 (权重 2)
            uint64_t diag = sample_bilinear_swar(r_p10, r_p11, xs.m1.cy0, xs.m1.cy1, xs.m1.fy, xs.m1.inv_fy, ry_p1.fy, ry_p1.inv_fy);
            diag += sample_bilinear_swar(r_p10, r_p11, xs.p1.cy0, xs.p1.cy1, xs.p1.fy, xs.p1.inv_fy, ry_p1.fy, ry_p1.inv_fy);
            diag += sample_bilinear_swar(r_m10, r_m11, xs.p1.cy0, xs.p1.cy1, xs.p1.fy, xs.p1.inv_fy, ry_m1.fy, ry_m1.inv_fy);
            diag += sample_bilinear_swar(r_m10, r_m11, xs.m1.cy0, xs.m1.cy1, xs.m1.fy, xs.m1.inv_fy, ry_m1.fy, ry_m1.inv_fy);
            sum += diag << 1;

            // (s + 6) / 12 精确倒数乘法：((s + 6) * 5462) >> 16，覆盖 [0..3060] 零误差
            uint8_t* d = dst_row + static_cast<size_t>(ox) * 4u;
            d[0] = static_cast<uint8_t>((((sum & 0xFFFFu) + 6u) * 5462u) >> 16);
            d[1] = static_cast<uint8_t>(((((sum >> 16) & 0xFFFFu) + 6u) * 5462u) >> 16);
            d[2] = static_cast<uint8_t>(((((sum >> 32) & 0xFFFFu) + 6u) * 5462u) >> 16);
            d[3] = static_cast<uint8_t>(((((sum >> 48) & 0xFFFFu) + 6u) * 5462u) >> 16);
        }
    }
}

void DualKawaseBlur::blur_cpu(
    const uint8_t* src_rgba,
    uint32_t width,
    uint32_t height,
    uint8_t* dst_rgba,
    const BlurParams& params)
{
    if (width == 0 || height == 0 || !src_rgba || !dst_rgba) return;

    auto passes = build_pass_plan(width, height, params);
    if (passes.empty()) {
        std::memcpy(dst_rgba, src_rgba, static_cast<size_t>(width) * height * 4);
        return;
    }

    uint32_t levels = get_quality_levels(params);

    KT_THREAD_LOCAL std::vector<std::vector<uint8_t>> tl_pyramid_buffers;
    if (tl_pyramid_buffers.size() < levels) {
        tl_pyramid_buffers.resize(levels);
    }
    uint32_t cur_w = width;
    uint32_t cur_h = height;
    for (uint32_t i = 0; i < levels; ++i) {
        cur_w = std::max(1u, cur_w / 2);
        cur_h = std::max(1u, cur_h / 2);
        tl_pyramid_buffers[i].resize(static_cast<size_t>(cur_w) * cur_h * 4);
    }

    // 1. 执行 Downsample 序列
    for (uint32_t i = 0; i < levels; ++i) {
        const auto& pass = passes[i];
        const uint8_t* in_ptr = (i == 0) ? src_rgba : tl_pyramid_buffers[i - 1].data();
        uint8_t* out_ptr = tl_pyramid_buffers[i].data();

        downsample_cpu(
            in_ptr,
            pass.input_width,
            pass.input_height,
            out_ptr,
            pass.output_width,
            pass.output_height,
            pass.uniforms.offset);
    }

    // 2. 执行 Upsample 序列
    for (uint32_t i = levels; i < passes.size(); ++i) {
        const auto& pass = passes[i];
        uint32_t in_lvl = pass.pyramid_level + 1;
        const uint8_t* in_ptr = tl_pyramid_buffers[in_lvl - 1].data();
        uint8_t* out_ptr = (pass.pyramid_level == 0) ? dst_rgba : tl_pyramid_buffers[pass.pyramid_level - 1].data();

        upsample_cpu(
            in_ptr,
            pass.input_width,
            pass.input_height,
            out_ptr,
            pass.output_width,
            pass.output_height,
            pass.uniforms.offset);
    }
}

} // namespace kernetile::fx
