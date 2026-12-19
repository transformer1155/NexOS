#pragma once
// L4 theme: Fluent 2 设计令牌。数值取自上游 KTUI theme/color_palette.hpp。
#include <ktui/pal/types.hpp>
#include <ktui/core/string.hpp>
#include <algorithm>

namespace ktui {

struct ThemeColors {
    Color background{0.10f,0.10f,0.11f,1};
    Color surface{0.16f,0.16f,0.18f,1};
    Color surface_alt{0.21f,0.21f,0.23f,1};
    Color border{1,1,1,0.10f};
    Color text_primary{1,1,1,0.96f};
    Color text_secondary{1,1,1,0.68f};
    Color primary{0.38f,0.65f,1.0f,1};
    Color primary_hover{0.48f,0.72f,1.0f,1};
    Color success{0.42f,0.80f,0.37f,1};
    Color warning{0.99f,0.88f,0.0f,1};
    Color error{1.0f,0.60f,0.64f,1};
    Color hover_overlay{1,1,1,0.08f};
    Color active_overlay{1,1,1,0.14f};
    Color focus_ring{0.38f,0.65f,1.0f,1};
    Color disabled{1,1,1,0.30f};
};

struct Theme {
    ThemeColors colors{};
    bool is_dark{true};
    struct { float xs{4}, sm{8}, md{12}, lg{16}, xl{24}; } spacing{};
    struct { float sm{4}, md{8}, lg{12}; } radii{};
    struct { float caption{12}, base{13.5f}, subtitle{16}, title{20}; } typography{};

    static Theme& current() noexcept { static Theme t; return t; }
    static void set_dark(bool d) noexcept { current().is_dark = d; }

    [[nodiscard]] Color text_for(Color c) const noexcept { return c; }
    [[nodiscard]] Color mix(Color a, Color b, float t) const noexcept {
        t = std::clamp(t,0.0f,1.0f);
        return {a.r+(b.r-a.r)*t, a.g+(b.g-a.g)*t, a.b+(b.b-a.b)*t, a.a+(b.a-a.a)*t};
    }
};

} // namespace ktui
