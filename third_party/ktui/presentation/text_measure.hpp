#pragma once

#include <ktui/pal/font_resolver.hpp>
#include <ktui/pal/platform_types.hpp>
#include <kernetile/text/font_engine.hpp>
#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#if defined(_MSC_VER)
#define KTUI_TM_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define KTUI_TM_NOINLINE __attribute__((noinline))
#else
#define KTUI_TM_NOINLINE
#endif

namespace ktui {

class TextMeasure {
public:
    KTUI_TM_NOINLINE static Vec2 measure(std::string_view text, float font_size,
                        FontWeight weight = FontWeight::Regular, bool italic = false,
                        std::string_view font_family = "", bool tabular_nums = false) {
        font_size = kernetile::text::adjust_font_size(font_size);
        weight = static_cast<FontWeight>(kernetile::text::adjust_font_weight(static_cast<uint16_t>(weight)));
        const auto layout = kernetile::text::layout_text(
            text, font_size, static_cast<uint16_t>(weight), italic, font_family, tabular_nums);
        return {layout->total_width, layout->total_height};
    }

    KTUI_TM_NOINLINE static float measure_width(std::string_view text, float font_size,
                               FontWeight weight = FontWeight::Regular, bool italic = false,
                               std::string_view font_family = "", bool tabular_nums = false) {
        return measure(text, font_size, weight, italic, font_family, tabular_nums).x;
    }

    KTUI_TM_NOINLINE static float cursor_x(std::string_view text, float font_size, size_t byte,
                                           FontWeight weight = FontWeight::Regular, bool italic = false,
                                           std::string_view font_family = "", bool tabular_nums = false) {
        font_size = kernetile::text::adjust_font_size(font_size);
        weight = static_cast<FontWeight>(kernetile::text::adjust_font_weight(static_cast<uint16_t>(weight)));
        const auto layout = kernetile::text::layout_text(
            text, font_size, static_cast<uint16_t>(weight), italic, font_family, tabular_nums);
        const auto it = std::upper_bound(layout->carets.begin(), layout->carets.end(), byte,
            [](size_t offset, const kernetile::text::CaretStop& stop) { return offset < stop.byte; });
        return it == layout->carets.begin() ? 0.0f : std::prev(it)->x;
    }

    KTUI_TM_NOINLINE static size_t hit_test_cursor(std::string_view text, float font_size, float x,
                                                   FontWeight weight = FontWeight::Regular, bool italic = false,
                                                   std::string_view font_family = "", bool tabular_nums = false) {
        font_size = kernetile::text::adjust_font_size(font_size);
        weight = static_cast<FontWeight>(kernetile::text::adjust_font_weight(static_cast<uint16_t>(weight)));
        const auto layout = kernetile::text::layout_text(
            text, font_size, static_cast<uint16_t>(weight), italic, font_family, tabular_nums);
        const auto it = std::min_element(layout->carets.begin(), layout->carets.end(), [x](auto a, auto b) {
            return std::abs(a.x - x) < std::abs(b.x - x);
        });
        return it == layout->carets.end() ? 0 : it->byte;
    }

    KTUI_TM_NOINLINE static std::vector<std::string> wrap_lines(
        std::string_view text, float font_size, float max_width,
        FontWeight weight = FontWeight::Regular, bool italic = false,
        std::string_view font_family = "", bool tabular_nums = false)
    {
        font_size = kernetile::text::adjust_font_size(font_size);
        weight = static_cast<FontWeight>(kernetile::text::adjust_font_weight(static_cast<uint16_t>(weight)));
        std::vector<std::string> lines;
        if (text.empty()) return lines;
        if (!(max_width > 0.0f) || !std::isfinite(max_width)) {
            lines.emplace_back(text);
            return lines;
        }

        // UTF-8 单码点解码辅助
        auto decode_cp = [](std::string_view sv, size_t byte_pos) noexcept -> uint32_t {
            if (byte_pos >= sv.size()) return 0;
            const uint8_t b0 = static_cast<uint8_t>(sv[byte_pos]);
            if (b0 < 0x80u) return b0;
            if ((b0 & 0xE0u) == 0xC0u && byte_pos + 1 < sv.size()) {
                return ((b0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(sv[byte_pos + 1]) & 0x3Fu);
            }
            if ((b0 & 0xF0u) == 0xE0u && byte_pos + 2 < sv.size()) {
                return ((b0 & 0x0Fu) << 12u) |
                       ((static_cast<uint8_t>(sv[byte_pos + 1]) & 0x3Fu) << 6u) |
                       (static_cast<uint8_t>(sv[byte_pos + 2]) & 0x3Fu);
            }
            if ((b0 & 0xF8u) == 0xF0u && byte_pos + 3 < sv.size()) {
                return ((b0 & 0x07u) << 18u) |
                       ((static_cast<uint8_t>(sv[byte_pos + 1]) & 0x3Fu) << 12u) |
                       ((static_cast<uint8_t>(sv[byte_pos + 2]) & 0x3Fu) << 6u) |
                       (static_cast<uint8_t>(sv[byte_pos + 3]) & 0x3Fu);
            }
            return b0;
        };

        auto is_space = [](uint32_t cp) noexcept -> bool {
            return cp == ' ' || cp == '\t' || cp == 0x3000u; // ASCII space/tab & CJK fullwidth space
        };

        // CJK / 宽字符判定 (UAX #14 ID 类别：字间允许自然折行)
        auto is_cjk_ideograph = [](uint32_t cp) noexcept -> bool {
            return (cp >= 0x2E80u && cp <= 0x9FFFu) ||
                   (cp >= 0xAC00u && cp <= 0xD7AFu) ||
                   (cp >= 0xF900u && cp <= 0xFAFFu) ||
                   (cp >= 0xFF00u && cp <= 0xFFEFu) ||
                   (cp >= 0x20000u && cp <= 0x2FA1Fu);
        };

        // 避头标点 (Line-Start Prohibited / Kinsoku End)：禁止出现在新行行首
        auto is_prohibited_line_start = [](uint32_t cp) noexcept -> bool {
            switch (cp) {
                case ',': case '.': case '!': case '?': case ';': case ':':
                case ')': case ']': case '}': case '%':
                case 0x3001u: // 、
                case 0x3002u: // 。
                case 0xFF0Cu: // ，
                case 0xFF0Eu: // ．
                case 0xFF01u: // ！
                case 0xFF1Fu: // ？
                case 0xFF1Bu: // ；
                case 0xFF1Au: // ：
                case 0xFF09u: // ）
                case 0x300Bu: // 》
                case 0x3011u: // 】
                case 0x300Du: // 」
                case 0x300Fu: // 』
                case 0x201Du: // ”
                case 0x2019u: // ’
                case 0x2026u: // …
                case 0x2014u: // —
                case 0x3015u: // 〕
                case 0xFF3Du: // ］
                case 0xFF5Du: // ｝
                    return true;
                default:
                    return false;
            }
        };

        // 避尾标点 (Line-End Prohibited / Kinsoku Start)：禁止孤立留在行尾
        auto is_prohibited_line_end = [](uint32_t cp) noexcept -> bool {
            switch (cp) {
                case '(': case '[': case '{':
                case 0xFF08u: // （
                case 0x300Au: // 《
                case 0x3010u: // 【
                case 0x300Cu: // 「
                case 0x300Eu: // 『
                case 0x201Cu: // “
                case 0x2018u: // ‘
                case 0x3014u: // 〔
                case 0xFF3Bu: // ［
                case 0xFF5Bu: // ｛
                    return true;
                default:
                    return false;
            }
        };

        // 判断在 prev_cp -> next_cp 之间是否允许 UAX #14 软断点
        auto is_break_opportunity = [&](uint32_t prev_cp, uint32_t next_cp) noexcept -> bool {
            if (is_prohibited_line_start(next_cp) || is_prohibited_line_end(prev_cp)) {
                return false;
            }
            if (is_space(prev_cp)) return true;
            if (prev_cp == '-' || prev_cp == '/' || prev_cp == '\\' || prev_cp == 0x2014u) return true;
            if (is_cjk_ideograph(prev_cp) || is_cjk_ideograph(next_cp)) return true;
            return false;
        };

        // 按段落单次调用 layout_text() 获取全部 carets x 坐标，线性折行，
        // 支持 UAX #14 英文按词折行 + CJK 避头尾标点（Kinsoku）规则
        size_t para_start = 0;
        while (para_start <= text.size()) {
            const size_t nl = text.find_first_of("\r\n", para_start);
            const size_t para_end = (nl == std::string_view::npos) ? text.size() : nl;
            const std::string_view para = text.substr(para_start, para_end - para_start);
            if (para.empty()) {
                if (nl != std::string_view::npos) {
                    lines.emplace_back();
                }
            } else {
                const auto layout = kernetile::text::layout_text(
                    para, font_size, static_cast<uint16_t>(weight), italic, font_family, tabular_nums);
                if (layout->total_width <= max_width || layout->carets.size() <= 1) {
                    lines.emplace_back(para);
                } else {
                    const auto& carets = layout->carets;
                    size_t line_start_idx = 0;
                    while (line_start_idx + 1 < carets.size()) {
                        const float origin_x = carets[line_start_idx].x;
                        size_t fit_idx = line_start_idx + 1;
                        while (fit_idx < carets.size() && (carets[fit_idx].x - origin_x) <= max_width + 0.01f) {
                            ++fit_idx;
                        }
                        // fit_idx 是第一个超出 max_width 的 caret；fit_idx - 1 是能放下的最大位置
                        if (fit_idx >= carets.size()) {
                            // 剩余全部放得下
                            const size_t b0 = carets[line_start_idx].byte;
                            lines.emplace_back(para.substr(b0));
                            break;
                        }

                        size_t max_fit = (fit_idx > line_start_idx + 1) ? (fit_idx - 1) : (line_start_idx + 1);

                        // 1. 在 [line_start_idx + 1, max_fit] 范围内从右往左寻找最佳 UAX #14 + Kinsoku 断点
                        size_t break_idx = 0;
                        for (size_t k = max_fit; k > line_start_idx; --k) {
                            const uint32_t prev_cp = decode_cp(para, carets[k - 1].byte);
                            const uint32_t next_cp = decode_cp(para, carets[k].byte);
                            if (is_break_opportunity(prev_cp, next_cp)) {
                                break_idx = k;
                                break;
                            }
                        }

                        // 2. 若整行找不到词断点（如超长 URL/单词），回退到字符级硬切，并尽量避开单字避尾标点
                        if (break_idx == 0) {
                            break_idx = max_fit;
                            if (break_idx > line_start_idx + 1 &&
                                is_prohibited_line_end(decode_cp(para, carets[break_idx - 1].byte))) {
                                --break_idx;
                            }
                        }

                        const size_t b0 = carets[line_start_idx].byte;
                        size_t b1 = carets[break_idx].byte;
                        // 去除行尾由于按空格折行产生的多余 ASCII 尾随空格
                        size_t trim_b1 = b1;
                        while (trim_b1 > b0 && (para[trim_b1 - 1] == ' ' || para[trim_b1 - 1] == '\t')) {
                            --trim_b1;
                        }
                        lines.emplace_back(para.substr(b0, trim_b1 - b0));

                        // 跳过新行行首由于折行留下的空白字符
                        line_start_idx = break_idx;
                        while (line_start_idx + 1 < carets.size()) {
                            const size_t cb = carets[line_start_idx].byte;
                            if (cb < para.size() && (para[cb] == ' ' || para[cb] == '\t')) {
                                ++line_start_idx;
                            } else {
                                break;
                            }
                        }
                    }
                }
            }
            if (nl == std::string_view::npos) break;
            para_start = nl + 1;
            if (text[nl] == '\r' && para_start < text.size() && text[para_start] == '\n') {
                ++para_start;
            }
            if (para_start == text.size()) break;
        }
        return lines;
    }
};

} // namespace ktui
