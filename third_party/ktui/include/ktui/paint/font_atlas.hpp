#pragma once
// =============================================================================
//  KTUI L2 paint —— 字形 R8 图集打包器（shelf 布局）+ 稳定 UV 映射（M-072）
//
//  目的（docs/KTUI_LAYERS.md §6 第一项）：让文字走 KerneTile IsGlyph 图元，
//  真正进入 TileBinner / DirtyTracker / CpuTileRasterizer 的 16x16 脏瓦片路径
//  —— 文字变化与普通图形一样只重绘脏瓦片，删掉 L7 的"直写真字形 + 清上一帧
//  字形"补丁。
//
//  为什么 UV 跨帧稳定（DirtyTracker 正确性的关键）：
//    DirtyTracker 对完整 80B UiPrimitive 做 FNV 内容哈希，IsGlyph 图元的
//    atlas_u0..v1 必须逐帧不变，"图元不变"的帧才能拿到零脏瓦片。本打包器把
//    text 内容哈希成 64-bit key，key -> 固定 slot，slot 拥有一个终身固定的
//    atlas 矩形（shelf 布局，分配后绝不移动、绝不复用给别的 key）。同一
//    text+px 永远命中同一 slot -> 同一 UV -> 帧间稳定。
//
//  布局算法：最简 shelf —— 从图集顶部一排排水平推进，每排高度取该排首个字形
//  的高度；当前排放不下就另起新排；图集物理空间或槽表用尽即拒绝新 key
//  （draw_text 退回半透明占用带兜底）。不重排、不压缩、不做 LRU 逐出 ——
//  逐出/搬移都会破坏"slot 矩形终身固定"这一 UV 稳定性前提（取舍见报告）。
//
//  内存（.bss 红线）：内核 __bss_end 距链接断言 0x854000 只剩 80 B（M-071 后）。
//  本层**所有**状态（atlas 像素缓冲 128 KiB、slot 表 ~3 KiB）都走 kt_alloc
//  （kmalloc，16B 对齐）；静态新增 = 一个函数内 static 指针（8 B）。
//
//  约束：单线程；mask 光栅化走 IFontEngine::rasterize_utf8（L6 glue 的
//  NexosFontEngine -> ttf_raster_mask），8bpp 语义与旧直写路径完全一致。
// =============================================================================
#include <ktui/paint/font_engine.hpp>
#include <ktui/pal/types.hpp>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <new>

// NexOS 胶水分配器（third_party/kernetile/shim/kt_alloc.cpp，16B 对齐，
// 失败返回 nullptr —— 不走 kt_oom 停机语义，图集失败只降级为占用带）。
extern "C" {
    void* kt_alloc(size_t bytes) noexcept;
    void  kt_free(void* p) noexcept;
}

namespace ktui {
namespace font_atlas {

// ---- 常量 -------------------------------------------------------------------
constexpr uint32_t kAtlasW = 512;            // R8 图集宽
constexpr uint32_t kAtlasH = 256;            // R8 图集高（512x256 = 128 KiB 堆）
constexpr uint32_t kMaxSlots = 128;          // 槽位上限（~3 KiB 堆表）
constexpr uint32_t kPad = 1;                 // 槽内容四周防渗色边距
constexpr uint32_t kMaxGlyphW = 96;          // 单槽内容宽上限（保护图集）
constexpr uint32_t kMaxGlyphH = 64;          // 单槽内容高上限

// 一次打包的结果：UV（归一化）+ 内容像素尺寸（= IsGlyph 图元几何）。
struct GlyphRegion {
    float u0, v0, u1, v1;
    int   content_w;
    int   content_h;
};

struct Slot {
    uint64_t key{0};        // 64-bit text+px 指纹；0 = 空槽
    int16_t  px{0};
    uint16_t x{0}, y{0};    // 内容矩形左上（含 kPad 偏移后）
    uint16_t w{0}, h{0};    // 内容尺寸
    uint32_t gen{0};        // 最近使用代次（诊断用）
};

// 控制块 + 像素缓冲都在堆上（.bss 红线）。
struct Atlas {
    uint8_t* pixels{nullptr};
    Slot     slots[kMaxSlots];
    uint32_t shelf_y{0}, shelf_h{0}, shelf_x{0};
    uint32_t gen{0};
    uint32_t used{0};
    uint32_t misses{0};     // 累计新打包次数
    uint32_t rejects{0};    // 累计图集装不下次数
};

// ---- FNV-1a 64（与 DirtyTracker 同族指纹）-----------------------------------
inline uint64_t fnv64(const char* s) noexcept {
    uint64_t h = 0xcbf29ce484222325ULL;
    if (s) for (; *s; ++s) { h ^= static_cast<unsigned char>(*s); h *= 0x100000001b3ULL; }
    return h;
}
inline uint64_t slot_key(const char* text, int px) noexcept {
    return fnv64(text) ^ (static_cast<uint64_t>(static_cast<uint32_t>(px)) * 0x9E3779B97F4A7C15ULL);
}

// 静态足迹：一个指针（8 B）。控制块本体在堆上。
inline Atlas*& atlas_ref() noexcept {
    static Atlas* s_atlas = nullptr;    // 唯一的静态新增（8 B）
    return s_atlas;
}

inline Atlas* atlas_ptr() noexcept { return atlas_ref(); }

// 就绪并按需分配（幂等）。分配失败返回 nullptr（调用方降级）。
inline Atlas* ensure_atlas() noexcept {
    Atlas*& a = atlas_ref();
    if (a) return a;
    void* mem = kt_alloc(sizeof(Atlas));
    if (!mem) return nullptr;
    a = new (mem) Atlas();              // POD，零初始化即可
    a->pixels = static_cast<uint8_t*>(kt_alloc(static_cast<size_t>(kAtlasW) * kAtlasH));
    if (!a->pixels) { a->~Atlas(); kt_free(a); a = nullptr; return nullptr; }
    std::memset(a->pixels, 0, static_cast<size_t>(kAtlasW) * kAtlasH);
    return a;
}

// shelf 分配一个 (w,h) 内容矩形（外扩 2*kPad），失败 false。
inline bool shelf_alloc(Atlas& a, uint32_t w, uint32_t h,
                        uint32_t& ox, uint32_t& oy) noexcept {
    const uint32_t tw = w + 2 * kPad;
    const uint32_t th = h + 2 * kPad;
    if (tw > kAtlasW || th > kAtlasH) return false;
    if (a.shelf_h == 0 || a.shelf_x + tw <= kAtlasW) {
        if (a.shelf_h == 0) {
            if (a.shelf_y + th > kAtlasH) return false;
            a.shelf_h = th;
        }
        ox = a.shelf_x + kPad;
        oy = a.shelf_y + kPad;
        a.shelf_x += tw;
        return true;
    }
    const uint32_t ny = a.shelf_y + a.shelf_h;
    if (ny + th > kAtlasH) return false;
    a.shelf_y = ny; a.shelf_h = th; a.shelf_x = 0;
    ox = a.shelf_x + kPad;
    oy = a.shelf_y + kPad;
    a.shelf_x += tw;
    return true;
}

// 把 (cw x ch) 的 8bpp mask 写进槽内容矩形（槽矩形与 mask 尺寸一致）。
inline void slot_upload(Atlas& a, Slot& s, const uint8_t* mask) noexcept {
    const size_t cw = s.w, ch = s.h;
    for (size_t r = 0; r < ch; ++r) {
        std::memcpy(a.pixels + (static_cast<size_t>(s.y + r) * kAtlasW + s.x),
                    mask + r * cw, cw);
    }
}

inline void region_of(const Slot& s, GlyphRegion& out) noexcept {
    const float iw = 1.0f / static_cast<float>(kAtlasW);
    const float ih = 1.0f / static_cast<float>(kAtlasH);
    out.u0 = static_cast<float>(s.x) * iw;
    out.v0 = static_cast<float>(s.y) * ih;
    out.u1 = static_cast<float>(s.x + s.w) * iw;
    out.v1 = static_cast<float>(s.y + s.h) * ih;
    out.content_w = s.w;
    out.content_h = s.h;
}

// 主入口：保证 (text,px) 的字形位图已打包进图集并返回 UV/内容尺寸。
// 未就绪 / 装不下 / 光栅化失败返回 false（draw_text 退占用带兜底）。
inline bool ensure_glyph(const char* text, int px, GlyphRegion& out) noexcept {
    if (!text || !text[0] || px <= 0) return false;
    Atlas* a = ensure_atlas();
    if (!a) return false;
    ++a->gen;
    const uint64_t key = slot_key(text, px);

    for (uint32_t i = 0; i < kMaxSlots; ++i) {
        if (a->slots[i].key == key) {
            a->slots[i].gen = a->gen;
            region_of(a->slots[i], out);
            return true;
        }
    }

    IFontEngine* fe = font_engine();
    if (!fe || !fe->ready()) return false;
    const float size = static_cast<float>(px);
    const GlyphMetrics gm = fe->measure_utf8(text, size, FontWeight::Regular);
    if (gm.advance <= 0.0f) return false;

    // mask 内容尺寸：advance + 左右各 2 px；高 px*1.4 + 4 容纳上伸/下探。
    int cw = static_cast<int>(gm.advance) + 4;
    int ch = static_cast<int>(static_cast<float>(px) * 1.4f) + 4;
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    if (static_cast<uint32_t>(cw) > kMaxGlyphW) return false;   // 过长：拒绝，退占用带
    if (static_cast<uint32_t>(ch) > kMaxGlyphH) return false;

    int idx = -1;
    for (uint32_t i = 0; i < kMaxSlots; ++i) {
        if (a->slots[i].key == 0) { idx = static_cast<int>(i); break; }
    }
    if (idx < 0) { ++a->rejects; return false; }               // 槽表满

    uint32_t ox = 0, oy = 0;
    if (!shelf_alloc(*a, static_cast<uint32_t>(cw), static_cast<uint32_t>(ch), ox, oy)) {
        ++a->rejects;                                          // 图集物理空间满
        return false;
    }

    uint8_t* tmp = static_cast<uint8_t*>(kt_alloc(static_cast<size_t>(cw) * static_cast<size_t>(ch)));
    if (!tmp) return false;                                    // OOM：退占用带
    std::memset(tmp, 0, static_cast<size_t>(cw) * static_cast<size_t>(ch));
    uint32_t adv = 0;
    const bool ok = fe->rasterize_utf8(text, size, FontWeight::Regular, tmp,
                                       static_cast<uint32_t>(cw),
                                       static_cast<uint32_t>(ch), adv);
    if (!ok) { kt_free(tmp); return false; }

    Slot& s = a->slots[idx];
    s.key = key;
    s.px = static_cast<int16_t>(px);
    s.x = static_cast<uint16_t>(ox);
    s.y = static_cast<uint16_t>(oy);
    s.w = static_cast<uint16_t>(cw);
    s.h = static_cast<uint16_t>(ch);
    s.gen = a->gen;
    ++a->used;
    ++a->misses;
    slot_upload(*a, s, tmp);
    kt_free(tmp);

    region_of(s, out);
    return true;
}

// ---- L7 侧只读访问（交给 CpuTileRasterizer 的 atlas_pixels/宽/高）------------
inline const uint8_t* pixels() noexcept {
    const Atlas* a = atlas_ptr();
    return a ? a->pixels : nullptr;
}
inline uint32_t width() noexcept { return kAtlasW; }
inline uint32_t height() noexcept { return kAtlasH; }

} // namespace font_atlas
} // namespace ktui
