// 描画の共通部品の実装。
#include "draw.h"

#include <cairo-ft.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <fontconfig/fontconfig.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_map>

namespace {

using FontPattern = std::unique_ptr<FcPattern, decltype(&FcPatternDestroy)>;
using CairoFace = std::unique_ptr<cairo_font_face_t, decltype(&cairo_font_face_destroy)>;
using ScaledFont = std::unique_ptr<cairo_scaled_font_t, decltype(&cairo_scaled_font_destroy)>;

FontPattern fontRequest(const char* family, const char* lang, bool bold) {
    return {FcPatternBuild(nullptr, FC_FAMILY, FcTypeString, family, FC_LANG, FcTypeString, lang,
                           FC_WEIGHT, FcTypeInteger, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR,
                           FC_SCALABLE, FcTypeBool, FcTrue, nullptr),
            FcPatternDestroy};
}

CairoFace loadFace(const std::string& path, int index, const char* family, FcPattern* request) {
    FontPattern local {FcFreeTypeQuery(reinterpret_cast<const FcChar8*>(path.c_str()), index, nullptr, nullptr),
                       FcPatternDestroy};
    FcChar8* localFamily = nullptr;
    if (local && FcPatternGetString(local.get(), FC_FAMILY, 0, &localFamily) == FcResultMatch &&
        FcStrCmp(localFamily, reinterpret_cast<const FcChar8*>(family)) == 0) {
        return {cairo_ft_font_face_create_for_pattern(local.get()), cairo_font_face_destroy};
    }
    return {cairo_ft_font_face_create_for_pattern(request), cairo_font_face_destroy};
}

// Keep one scaled font per face for cmap lookups. Drawing uses the caller's size and transform.
ScaledFont fontForLookup(cairo_font_face_t* face) {
    cairo_matrix_t identity;
    cairo_matrix_init_identity(&identity);
    cairo_font_options_t* options = cairo_font_options_create();
    ScaledFont scaled {cairo_scaled_font_create(face, &identity, &identity, options), cairo_scaled_font_destroy};
    cairo_font_options_destroy(options);
    return scaled;
}

unsigned long glyphIndex(cairo_scaled_font_t* font, unsigned long codepoint) {
    if (cairo_scaled_font_get_type(font) != CAIRO_FONT_TYPE_FT) return 0;
    FT_Face face = cairo_ft_scaled_font_lock_face(font);
    if (!face) return 0;
    const FT_UInt index = FT_Get_Char_Index(face, codepoint);
    cairo_ft_scaled_font_unlock_face(font);
    return index;
}

struct FontGlyph {
    cairo_font_face_t* face;
    unsigned long index;
};

// A Cairo user font lets the shared UI measure and draw with the same fallback glyphs.
class FallbackFont {
public:
    FallbackFont(const std::string& path, int index, const char* family, const char* lang, bool bold)
        : request_(fontRequest(family, lang, bold)),
          primary_(loadFace(path, index, family, request_.get())),
          primaryLookup_(fontForLookup(primary_.get())) {}

    cairo_font_face_t* primary() const { return primary_.get(); }

    FontGlyph glyph(unsigned long codepoint) {
        const auto known = glyphs_.find(codepoint);
        if (known != glyphs_.end()) return known->second;
        const FontGlyph resolved = findGlyph(codepoint);
        glyphs_.emplace(codepoint, resolved);
        return resolved;
    }

private:
    FontGlyph findGlyph(unsigned long codepoint) {
        const unsigned long index = glyphIndex(primaryLookup_.get(), codepoint);
        if (index != 0) return {primary_.get(), index};

        if (!searched_) {
            searched_ = true;
            FcResult result;
            FcConfigSubstitute(nullptr, request_.get(), FcMatchPattern);
            FcDefaultSubstitute(request_.get());
            candidates_.reset(FcFontSort(nullptr, request_.get(), FcFalse, nullptr, &result));
        }
        for (int i = 0; candidates_ && i < candidates_->nfont; ++i) {
            FcPattern* candidate = candidates_->fonts[i];
            FcCharSet* charset = nullptr;
            if (FcPatternGetCharSet(candidate, FC_CHARSET, 0, &charset) != FcResultMatch ||
                !FcCharSetHasChar(charset, codepoint)) continue;

            auto font = lookupFonts_.find(i);
            if (font == lookupFonts_.end()) {
                FontPattern match {FcFontRenderPrepare(nullptr, request_.get(), candidate), FcPatternDestroy};
                if (!match) continue;
                CairoFace face {cairo_ft_font_face_create_for_pattern(match.get()), cairo_font_face_destroy};
                font = lookupFonts_.emplace(i, fontForLookup(face.get())).first;
            }
            const unsigned long fallback = glyphIndex(font->second.get(), codepoint);
            if (fallback != 0) return {cairo_scaled_font_get_font_face(font->second.get()), fallback};
        }
        return {primary_.get(), 0};
    }

    FontPattern request_;
    CairoFace primary_;
    ScaledFont primaryLookup_;
    bool searched_ = false;
    std::unique_ptr<FcFontSet, decltype(&FcFontSetDestroy)> candidates_ {nullptr, FcFontSetDestroy};
    std::unordered_map<int, ScaledFont> lookupFonts_;
    std::unordered_map<unsigned long, FontGlyph> glyphs_;
};

const cairo_user_data_key_t kFallbackFontKey {};

FallbackFont& fallbackFont(cairo_scaled_font_t* font) {
    return *static_cast<FallbackFont*>(
        cairo_font_face_get_user_data(cairo_scaled_font_get_font_face(font), &kFallbackFontKey));
}

cairo_status_t fontExtents(cairo_scaled_font_t* font, cairo_t* cr, cairo_font_extents_t* extents) {
    cairo_set_font_face(cr, fallbackFont(font).primary());
    cairo_font_extents(cr, extents);
    return cairo_status(cr);
}

cairo_status_t renderGlyph(cairo_scaled_font_t* font, unsigned long codepoint, cairo_t* cr,
                           cairo_text_extents_t* extents) {
    const FontGlyph glyph = fallbackFont(font).glyph(codepoint);
    cairo_set_font_face(cr, glyph.face);
    const cairo_glyph_t atBaseline {glyph.index, 0, 0};
    cairo_glyph_extents(cr, &atBaseline, 1, extents);
    cairo_show_glyphs(cr, &atBaseline, 1);
    return cairo_status(cr);
}

cairo_font_face_t* createFallbackFace(const std::string& path, int index, const char* family,
                                      const char* lang, bool bold) {
    auto font = std::make_unique<FallbackFont>(path, index, family, lang, bold);
    CairoFace face {cairo_user_font_face_create(), cairo_font_face_destroy};
    if (cairo_font_face_set_user_data(face.get(), &kFallbackFontKey, font.get(), [](void* data) {
            delete static_cast<FallbackFont*>(data);
        }) != CAIRO_STATUS_SUCCESS) {
        return cairo_font_face_reference(font->primary());
    }
    font.release();
    // Without a unicode_to_glyph callback, Cairo passes the Unicode code point to renderGlyph.
    cairo_user_font_face_set_init_func(face.get(), fontExtents);
    cairo_user_font_face_set_render_glyph_func(face.get(), renderGlyph);
    return face.release();
}

}  // namespace

FontSet::~FontSet() {
    release();
}

void FontSet::release() {
    // Cairo retains the fallback data until the face's last reference is gone.
    for (cairo_font_face_t** face : {&regular_, &bold_, &regularSc_, &boldSc_, &mono_}) {
        if (*face) cairo_font_face_destroy(*face);
        *face = nullptr;
    }
}

void FontSet::load(const std::string& regularPath, const std::string& boldPath) {
    if (regular_ != nullptr && regularPath == regularPath_ && boldPath == boldPath_) return;
    release();
    regular_ = createFallbackFace(regularPath, 0, "Noto Sans CJK JP", "ja", false);
    bold_ = createFallbackFace(boldPath, 0, "Noto Sans CJK JP", "ja", true);
    regularSc_ = createFallbackFace(regularPath, 2, "Noto Sans CJK SC", "zh-cn", false);
    boldSc_ = createFallbackFace(boldPath, 2, "Noto Sans CJK SC", "zh-cn", true);
    const char* monoFamily = "Noto Sans Mono CJK JP";
    mono_ = loadFace(regularPath, 5, monoFamily, fontRequest(monoFamily, "ja", false).get()).release();
    regularPath_ = regularPath;
    boldPath_ = boldPath;
}

double Pen::measure(const std::string& text, double size, bool isBold) const {
    cairo_set_font_face(cr, isBold ? fonts->bold() : fonts->regular());
    cairo_set_font_size(cr, size);
    cairo_text_extents_t extents;
    cairo_text_extents(cr, text.c_str(), &extents);
    return extents.x_advance;
}

double Pen::text(double x, double y, const std::string& text, double size, Color c, bool isBold,
                 bool alignRight) const {
    color(c);
    if (alignRight) {
        const double width = measure(text, size, isBold);
        cairo_move_to(cr, x - width, y);
        cairo_show_text(cr, text.c_str());
        return width;
    }
    // 左揃えは先に幅を測らず、描いたあとの現在位置から幅を出す（文字の組み立てを 1 回で済ませる）
    cairo_set_font_face(cr, isBold ? fonts->bold() : fonts->regular());
    cairo_set_font_size(cr, size);
    cairo_move_to(cr, x, y);
    cairo_show_text(cr, text.c_str());
    double endX = x;
    double endY = y;
    cairo_get_current_point(cr, &endX, &endY);
    return endX - x;
}

void Pen::roundedRect(double x, double y, double w, double h, double r) const {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

void Pen::dot(double x, double y, Color c) const {
    color(c);
    cairo_arc(cr, x, y, 4.0, 0, 2 * M_PI);
    cairo_fill(cr);
}

void surfaceToRgba(cairo_surface_t* surface, std::vector<uint8_t>& out) {
    // 乗算済みを戻す計算（c * 255 / a）を前もって表にしておく（割り算を画素ごとにしない）。a = 0 の行は 0 のまま
    static const auto table = [] {
        std::vector<uint8_t> values(256 * 256);
        for (unsigned a = 1; a < 256; ++a)
            for (unsigned c = 0; c < 256; ++c)
                values[a * 256 + c] = static_cast<uint8_t>(std::min(255u, (c * 255 + a / 2) / a));
        return values;
    }();

    cairo_surface_flush(surface);
    const int width = cairo_image_surface_get_width(surface);
    const int height = cairo_image_surface_get_height(surface);
    const int stride = cairo_image_surface_get_stride(surface);
    const uint8_t* data = cairo_image_surface_get_data(surface);
    out.resize(static_cast<size_t>(width) * height * 4);
    uint8_t* dst = out.data();

    for (int y = 0; y < height; ++y) {
        const auto* row = reinterpret_cast<const uint32_t*>(data + static_cast<size_t>(y) * stride);
        int x = 0;
        // cairo は乗算済みの ARGB（ネイティブエンディアンの 32bit）なので、戻して RGBA に並べ替える。
        // 4 画素ずつ α を見て、4 つとも不透明・4 つとも透明なら表を引かずにそのまま書く
        for (; x <= width - 4; x += 4) {
            const uint32_t p0 = row[x], p1 = row[x + 1], p2 = row[x + 2], p3 = row[x + 3];
            if (((p0 & p1 & p2 & p3) >> 24) == 255) {
                dst[0] = static_cast<uint8_t>(p0 >> 16);
                dst[1] = static_cast<uint8_t>(p0 >> 8);
                dst[2] = static_cast<uint8_t>(p0);
                dst[3] = 255;
                dst[4] = static_cast<uint8_t>(p1 >> 16);
                dst[5] = static_cast<uint8_t>(p1 >> 8);
                dst[6] = static_cast<uint8_t>(p1);
                dst[7] = 255;
                dst[8] = static_cast<uint8_t>(p2 >> 16);
                dst[9] = static_cast<uint8_t>(p2 >> 8);
                dst[10] = static_cast<uint8_t>(p2);
                dst[11] = 255;
                dst[12] = static_cast<uint8_t>(p3 >> 16);
                dst[13] = static_cast<uint8_t>(p3 >> 8);
                dst[14] = static_cast<uint8_t>(p3);
                dst[15] = 255;
            } else if (((p0 | p1 | p2 | p3) >> 24) == 0) {
                std::fill_n(dst, 16, uint8_t{0});
            } else {
                const uint8_t* line0 = table.data() + (p0 >> 24) * 256;
                dst[0] = line0[(p0 >> 16) & 255];
                dst[1] = line0[(p0 >> 8) & 255];
                dst[2] = line0[p0 & 255];
                dst[3] = static_cast<uint8_t>(p0 >> 24);
                const uint8_t* line1 = table.data() + (p1 >> 24) * 256;
                dst[4] = line1[(p1 >> 16) & 255];
                dst[5] = line1[(p1 >> 8) & 255];
                dst[6] = line1[p1 & 255];
                dst[7] = static_cast<uint8_t>(p1 >> 24);
                const uint8_t* line2 = table.data() + (p2 >> 24) * 256;
                dst[8] = line2[(p2 >> 16) & 255];
                dst[9] = line2[(p2 >> 8) & 255];
                dst[10] = line2[p2 & 255];
                dst[11] = static_cast<uint8_t>(p2 >> 24);
                const uint8_t* line3 = table.data() + (p3 >> 24) * 256;
                dst[12] = line3[(p3 >> 16) & 255];
                dst[13] = line3[(p3 >> 8) & 255];
                dst[14] = line3[p3 & 255];
                dst[15] = static_cast<uint8_t>(p3 >> 24);
            }
            dst += 16;
        }
        for (; x < width; ++x) {
            const uint32_t p = row[x], a = p >> 24;
            const uint8_t* line = table.data() + a * 256;
            dst[0] = line[(p >> 16) & 255];
            dst[1] = line[(p >> 8) & 255];
            dst[2] = line[p & 255];
            dst[3] = static_cast<uint8_t>(a);
            dst += 4;
        }
    }
}
