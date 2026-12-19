#pragma once
// L2 paint: 字体引擎抽象。上游依赖 dwrite/coretext/pango，NexOS 用 ttf_render。
#include <ktui/pal/types.hpp>
#include <ktui/core/string.hpp>

namespace ktui {

struct GlyphMetrics { float advance{0}, width{0}, height{0}; };

class IFontEngine {
public:
    virtual ~IFontEngine() = default;
    virtual bool ready() const noexcept = 0;
    virtual GlyphMetrics measure_utf8(const char* text, float size, FontWeight weight) const noexcept = 0;
    // 把 UTF-8 文本光栅化成 alpha mask（8bpp）。返回 false 表示字形不可用，
    // PaintContext 会画空心框兜底。
    virtual bool rasterize_utf8(const char* text, float size, FontWeight weight,
                                uint8_t* out, uint32_t out_w, uint32_t out_h,
                                uint32_t& out_advance) const noexcept = 0;
};

IFontEngine* font_engine() noexcept;
void set_font_engine(IFontEngine* e) noexcept;

} // namespace ktui
