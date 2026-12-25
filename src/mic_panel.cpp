// マイクのパネルの実装。配置は見本（1200×788）を横に広げた 1400×788。部品は frame-ui、色は theme.h（frame-ui と同じ）だけを使う。
#include "mic_panel.h"

#include "app_icon_png.h"
#include "draw.h"
#include "i18n.h"
#include "outputs.h"
#include "theme.h"

#include "project_repository.h"

#include <cairo.h>
#include <fontconfig/fontconfig.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string_view>
#include <utility>

namespace {

using frame_ui::Rect;

// 16:9 に近い横長（2026-10-18 に 1200×788 から広げた。高さと縦の位置はそのまま）
constexpr int kWidth = 1400;
constexpr int kHeight = 788;
constexpr double kPadX = frame_ui::kPanelPadX;      ///< パネルの左右の余白（28）
constexpr double kContentRight = kWidth - kPadX;   ///< 中身の右端（1372）
constexpr double kLeftW = 660;                      ///< 左の列（音の出口・マイクの欄と左のカード）の幅
constexpr double kRightX = kPadX + kLeftW + 16;     ///< 右の列の左端（704。列の間 16）
constexpr double kRightW = kContentRight - kRightX; ///< 右の列の幅（668）

// ---- 見出し（状態ラベルとミュートのボタンは幅を決めてあるので、ミュートしても動かない） ----
// 見出しが縮めても入らない言語（スペイン語・イタリア語）だけ、2 つとも見出しの後ろへずらす（drawHeader）
constexpr Rect kChipRect {140, 28, 168, 44};
constexpr Rect kMuteRect {324, 22, 220, 56};
constexpr Rect kUpdatesRect {kContentRight - 208, 22, 208, 56};  ///< 右端は中身の右端（1164, 22）
constexpr int kAppIconSize = 64;
// ---- マイクの設定 ----
constexpr Rect kMicSelect {kPadX + kLeftW - 216, 92, 216, 60};          ///< 「マイク」の欄（472。右端は左の列の右端）
constexpr Rect kOutputSelect {kPadX, 92, kMicSelect.x - 12 - kPadX, 60};  ///< 「音の出口」の欄（幅 432）
constexpr Rect kSettingsCard {kPadX, 168, kLeftW, 492};
constexpr double kInnerX = kPadX + 22;               ///< 左のカードの中身の左端（50）
constexpr double kInnerRight = kPadX + kLeftW - 22;  ///< 左のカードの中身の右端（666）
constexpr double kInnerW = kInnerRight - kInnerX;
constexpr Rect kTabsRect {kInnerX, 188, kInnerW, 56};
constexpr Rect kNoiseSelect {kInnerX, 356, kInnerW, 56};
constexpr Rect kPipelineRect {kInnerX, 564, kInnerW, 82};
constexpr double kFineToggleX = 200;   ///< 細かく調整: エコー除去のオン / オフの切り替えの左端（左は見出し、右は自動音量調整）
constexpr double kFineToggleW = 170;   ///< オン / オフの切り替えの幅（エコー除去・自動音量調整とも。「✓ Oui」が縮まない幅）
constexpr double kFineLabelSize = 17;
constexpr double kSliderLabelW = 170;  ///< 細かく調整: バーの見出しと説明の幅
constexpr Rect kVoiceCard {kRightX, 92, kRightW, 568};
constexpr double kClipWaveW = 80;
// ---- 更新 ----
constexpr Rect kUpdateCard {(kWidth - kLeftW) / 2.0, 92, kLeftW, 512};
constexpr Rect kUpdateBox {kUpdateCard.x + frame_ui::kCardPadX, 244, kInnerW, 112};
constexpr double kUpdateToggleX = kUpdateCard.x + 242;  ///< 「新しい版の確認」のオン / オフの左端（左は見出し）
// ---- 一番下の行（部品の行は y 676〜732、注意書きはその下） ----
constexpr Rect kFooterRect {kPadX, 674, kWidth - 2 * kPadX, 88};
// ---- 重ねた画面 ----
constexpr Rect kOutputModal {56, 56, kWidth - 112, 676};
constexpr Rect kOutputList {84, 148, kWidth - 168, 484};
constexpr Rect kMicModal {(kWidth - 880) / 2.0, 140, 880, 440};  ///< 真ん中
constexpr Rect kMicList {kMicModal.x + 28, 240, kMicModal.w - 56, 312};
constexpr double kRowH = 76;        ///< 一覧の行の高さ
constexpr double kRowGap = 8;       ///< 一覧の行の間
constexpr double kRowButtonW = 196; ///< 行の右のボタン・札の幅（文字が入らない言語は rowButtonW で 260 まで広げる）

/**
 * 色を frame-ui の色にする（Canvas::text に渡す）。
 * @param c 色
 * @return frame-ui の色
 */
frame_ui::Rgb rgb(Color c) {
    return {c.r, c.g, c.b};
}

/**
 * 色を設定する。
 * @param cr cairo
 * @param c 色
 * @param alpha 不透明度
 */
void setColor(cairo_t* cr, Color c, double alpha = 1.0) {
    cairo_set_source_rgba(cr, c.r, c.g, c.b, alpha);
}

/**
 * 角丸の四角を塗る。
 * @param cr cairo
 * @param r 矩形
 * @param radius 角の半径
 * @param c 色
 */
void fillRounded(cairo_t* cr, Rect r, double radius, Color c) {
    setColor(cr, c);
    frame_ui::roundedRect(cr, r, radius);
    cairo_fill(cr);
}

/**
 * 内側に収まる角丸の枠線を引く。
 * @param cr cairo
 * @param r 矩形
 * @param radius 角の半径
 * @param c 色
 * @param width 線の太さ
 * @param dashed 点線にするか
 */
void strokeRounded(cairo_t* cr, Rect r, double radius, Color c, double width, bool dashed = false) {
    setColor(cr, c);
    cairo_set_line_width(cr, width);
    if (dashed) {
        const double dash[] = {6, 4};
        cairo_set_dash(cr, dash, 2, 0);
    }
    frame_ui::roundedRect(cr, {r.x + width / 2, r.y + width / 2, r.w - width, r.h - width},
                          std::max(0.0, radius - width / 2));
    cairo_stroke(cr);
    cairo_set_dash(cr, nullptr, 0, 0);
}

/**
 * 塗りの丸。
 * @param cr cairo
 * @param cx 真ん中の x
 * @param cy 真ん中の y
 * @param r 半径
 * @param c 色
 */
void fillCircle(cairo_t* cr, double cx, double cy, double r, Color c) {
    setColor(cr, c);
    cairo_new_sub_path(cr);
    cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
    cairo_fill(cr);
}

/**
 * 描いたものを薄くする（使えない部品・前に使った出口）。alpha が 1 ならそのまま描く。
 * @param cr cairo
 * @param alpha 不透明度
 * @param draw 描く処理
 */
void withAlpha(cairo_t* cr, double alpha, const std::function<void()>& draw) {
    if (alpha >= 1.0) {
        draw();
        return;
    }
    cairo_push_group(cr);
    draw();
    cairo_pop_group_to_source(cr);
    cairo_paint_with_alpha(cr, alpha);
}

/**
 * 2 つの矩形の重なり（一覧の見えている枠で、行のボタンの当たり判定を切る）。
 * @param a 矩形
 * @param b 矩形
 * @return 重なり（無ければ空）
 */
Rect intersect(Rect a, Rect b) {
    const double x0 = std::max(a.x, b.x);
    const double y0 = std::max(a.y, b.y);
    const double x1 = std::min(a.right(), b.right());
    const double y1 = std::min(a.bottom(), b.bottom());
    if (x1 - x0 < 8 || y1 - y0 < 8) return {};
    return {x0, y0, x1 - x0, y1 - y0};
}

// ---- 絵（見本の SVG と同じ線。viewBox の座標で描く） ----

/**
 * 絵を描く準備: (x, y) に一辺 size で置き、viewBox の 1 を size / box にする。線の太さは viewBox の単位。
 * @param cr cairo
 * @param x 左
 * @param y 上
 * @param size 一辺（px）
 * @param box viewBox の一辺
 * @param c 色
 * @param strokeWidth 線の太さ（viewBox の単位）
 */
void beginIcon(cairo_t* cr, double x, double y, double size, double box, Color c, double strokeWidth) {
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, size / box, size / box);
    setColor(cr, c);
    cairo_set_line_width(cr, strokeWidth);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_new_path(cr);
}

// assets/heroicons-language-16-solid.svg の d（実行時に取りに行かない。evenodd で塗る）。
constexpr const char* kLanguageIconPath =
    "M11 5a.75.75 0 0 1 .688.452l3.25 7.5a.75.75 0 1 1-1.376.596L12.89 12H9.109l-.67 1.548a.75.75 0 1 1-1.377-.596l3.25-7.5A.75.75 0 0 1 11 5m-1.24 5.5h2.48L11 7.636zM5 1a.75.75 0 0 1 .75.75v1.261a25 25 0 0 1 2.598.211a.75.75 0 1 1-.2 1.487q-.33-.045-.662-.08A13 13 0 0 1 5.92 8.058q.356.456.752.873a.75.75 0 0 1-1.086 1.035A13 13 0 0 1 5 9.307a13 13 0 0 1-2.841 2.546a.75.75 0 0 1-.827-1.251A11.6 11.6 0 0 0 4.08 8.057a13 13 0 0 1-.554-.938a.75.75 0 1 1 1.323-.707l.15.271c.388-.68.708-1.405.952-2.164a24 24 0 0 0-4.1.19a.75.75 0 0 1-.2-1.487q1.28-.171 2.598-.211V1.75A.75.75 0 0 1 5 1";

bool readSvgNumber(const char*& p, double& out) {
    while (*p == ' ' || *p == ',') ++p;
    if (*p == '\0') return false;
    char* end = nullptr;
    out = std::strtod(p, &end);
    if (end == p) return false;
    p = end;
    return true;
}

/**
 * SVG の円弧を 3 次ベジェにする（viewBox の単位。現在位置を更新する）。
 */
void svgArc(cairo_t* cr, double& cx, double& cy, double rx, double ry, double phiDeg, bool large, bool sweep, double x2, double y2) {
    if (rx == 0.0 || ry == 0.0 || (cx == x2 && cy == y2)) {
        cairo_line_to(cr, x2, y2);
        cx = x2;
        cy = y2;
        return;
    }
    const double phi = phiDeg * M_PI / 180.0;
    const double sinPhi = std::sin(phi);
    const double cosPhi = std::cos(phi);
    const double dx = (cx - x2) / 2.0;
    const double dy = (cy - y2) / 2.0;
    const double x1p = cosPhi * dx + sinPhi * dy;
    const double y1p = -sinPhi * dx + cosPhi * dy;
    rx = std::fabs(rx);
    ry = std::fabs(ry);
    const double lambda = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lambda > 1.0) {
        const double scale = std::sqrt(lambda);
        rx *= scale;
        ry *= scale;
    }
    const double rx2 = rx * rx;
    const double ry2 = ry * ry;
    const double num = rx2 * ry2 - rx2 * y1p * y1p - ry2 * x1p * x1p;
    const double den = rx2 * y1p * y1p + ry2 * x1p * x1p;
    double coef = den == 0.0 ? 0.0 : std::sqrt(std::max(0.0, num / den));
    if (large == sweep) coef = -coef;
    const double cxp = coef * rx * y1p / ry;
    const double cyp = coef * -ry * x1p / rx;
    const double centerX = cosPhi * cxp - sinPhi * cyp + (cx + x2) / 2.0;
    const double centerY = sinPhi * cxp + cosPhi * cyp + (cy + y2) / 2.0;
    const auto angleBetween = [](double ux, double uy, double vx, double vy) {
        const double dot = ux * vx + uy * vy;
        const double len = std::sqrt((ux * ux + uy * uy) * (vx * vx + vy * vy));
        double ang = len == 0.0 ? 0.0 : std::acos(std::clamp(dot / len, -1.0, 1.0));
        if (ux * vy - uy * vx < 0.0) ang = -ang;
        return ang;
    };
    const double theta1 = angleBetween(1.0, 0.0, (x1p - cxp) / rx, (y1p - cyp) / ry);
    double dtheta = angleBetween((x1p - cxp) / rx, (y1p - cyp) / ry, (-x1p - cxp) / rx, (-y1p - cyp) / ry);
    if (!sweep && dtheta > 0.0) dtheta -= 2.0 * M_PI;
    if (sweep && dtheta < 0.0) dtheta += 2.0 * M_PI;
    const int segments = std::max(1, static_cast<int>(std::ceil(std::fabs(dtheta) / (M_PI / 2.0))));
    const double delta = dtheta / segments;
    const double t = std::tan(delta / 4.0) * 4.0 / 3.0;
    double theta = theta1;
    const auto mapPoint = [&](double ux, double uy, double& ox, double& oy) {
        ox = centerX + rx * ux * cosPhi - ry * uy * sinPhi;
        oy = centerY + rx * ux * sinPhi + ry * uy * cosPhi;
    };
    for (int i = 0; i < segments; ++i) {
        const double cos1 = std::cos(theta);
        const double sin1 = std::sin(theta);
        theta += delta;
        const double cos2 = std::cos(theta);
        const double sin2 = std::sin(theta);
        double p1x = 0.0, p1y = 0.0, p2x = 0.0, p2y = 0.0, ex = 0.0, ey = 0.0;
        mapPoint(cos1 - t * sin1, sin1 + t * cos1, p1x, p1y);
        mapPoint(cos2 + t * sin2, sin2 - t * cos2, p2x, p2y);
        mapPoint(cos2, sin2, ex, ey);
        cairo_curve_to(cr, p1x, p1y, p2x, p2y, ex, ey);
    }
    cx = x2;
    cy = y2;
}

/**
 * SVG の path（M L H V C Q A Z と小文字）を cairo の道筋にする。
 */
void appendSvgPath(cairo_t* cr, const char* d) {
    const char* p = d;
    double cx = 0.0;
    double cy = 0.0;
    double sx = 0.0;
    double sy = 0.0;
    char command = 0;
    while (*p != '\0') {
        while (*p == ' ' || *p == ',') ++p;
        if (*p == '\0') break;
        if (std::isalpha(static_cast<unsigned char>(*p))) {
            command = *p++;
        } else if (command == 'M') {
            command = 'L';
        } else if (command == 'm') {
            command = 'l';
        } else if (command == 0) {
            break;
        }
        switch (command) {
            case 'M':
            case 'm': {
                double x = 0.0;
                double y = 0.0;
                if (!readSvgNumber(p, x) || !readSvgNumber(p, y)) return;
                if (command == 'm') {
                    x += cx;
                    y += cy;
                }
                cairo_move_to(cr, x, y);
                cx = sx = x;
                cy = sy = y;
                break;
            }
            case 'L':
            case 'l': {
                double x = 0.0;
                double y = 0.0;
                if (!readSvgNumber(p, x) || !readSvgNumber(p, y)) return;
                if (command == 'l') {
                    x += cx;
                    y += cy;
                }
                cairo_line_to(cr, x, y);
                cx = x;
                cy = y;
                break;
            }
            case 'H':
            case 'h': {
                double x = 0.0;
                if (!readSvgNumber(p, x)) return;
                if (command == 'h') x += cx;
                cairo_line_to(cr, x, cy);
                cx = x;
                break;
            }
            case 'V':
            case 'v': {
                double y = 0.0;
                if (!readSvgNumber(p, y)) return;
                if (command == 'v') y += cy;
                cairo_line_to(cr, cx, y);
                cy = y;
                break;
            }
            case 'C':
            case 'c': {
                double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0, x = 0.0, y = 0.0;
                if (!readSvgNumber(p, x1) || !readSvgNumber(p, y1) || !readSvgNumber(p, x2) || !readSvgNumber(p, y2) ||
                    !readSvgNumber(p, x) || !readSvgNumber(p, y)) {
                    return;
                }
                if (command == 'c') {
                    x1 += cx;
                    y1 += cy;
                    x2 += cx;
                    y2 += cy;
                    x += cx;
                    y += cy;
                }
                cairo_curve_to(cr, x1, y1, x2, y2, x, y);
                cx = x;
                cy = y;
                break;
            }
            case 'Q':
            case 'q': {
                double x1 = 0.0, y1 = 0.0, x = 0.0, y = 0.0;
                if (!readSvgNumber(p, x1) || !readSvgNumber(p, y1) || !readSvgNumber(p, x) || !readSvgNumber(p, y)) return;
                if (command == 'q') {
                    x1 += cx;
                    y1 += cy;
                    x += cx;
                    y += cy;
                }
                const double c1x = cx + (2.0 / 3.0) * (x1 - cx);
                const double c1y = cy + (2.0 / 3.0) * (y1 - cy);
                const double c2x = x + (2.0 / 3.0) * (x1 - x);
                const double c2y = y + (2.0 / 3.0) * (y1 - y);
                cairo_curve_to(cr, c1x, c1y, c2x, c2y, x, y);
                cx = x;
                cy = y;
                break;
            }
            case 'A':
            case 'a': {
                double rx = 0.0, ry = 0.0, angle = 0.0, large = 0.0, sweep = 0.0, x = 0.0, y = 0.0;
                if (!readSvgNumber(p, rx) || !readSvgNumber(p, ry) || !readSvgNumber(p, angle) || !readSvgNumber(p, large) ||
                    !readSvgNumber(p, sweep) || !readSvgNumber(p, x) || !readSvgNumber(p, y)) {
                    return;
                }
                if (command == 'a') {
                    x += cx;
                    y += cy;
                }
                svgArc(cr, cx, cy, rx, ry, angle, large != 0.0, sweep != 0.0, x, y);
                break;
            }
            case 'Z':
            case 'z':
                cairo_close_path(cr);
                cx = sx;
                cy = sy;
                break;
            default: return;
        }
    }
}

/**
 * 言語の絵（heroicons language-16-solid。viewBox 16）。
 */
void drawLanguageIcon(cairo_t* cr, double x, double y, double size, Color c) {
    beginIcon(cr, x, y, size, 16, c, 1);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    appendSvgPath(cr, kLanguageIconPath);
    cairo_fill(cr);
    cairo_restore(cr);
}

/**
 * スピーカーの絵（箱・コーンと音の波 2 本。viewBox 40）。
 * @param cr cairo
 * @param x 左
 * @param y 上
 * @param size 一辺（px）
 * @param c 色
 * @param strokeWidth 線の太さ（viewBox の単位）
 */
void drawSpeakerIcon(cairo_t* cr, double x, double y, double size, Color c, double strokeWidth = 3.4) {
    beginIcon(cr, x, y, size, 40, c, strokeWidth);
    cairo_move_to(cr, 6, 15);
    cairo_line_to(cr, 13, 15);
    cairo_line_to(cr, 22, 8);
    cairo_line_to(cr, 22, 32);
    cairo_line_to(cr, 13, 25);
    cairo_line_to(cr, 6, 25);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_move_to(cr, 28, 14);
    cairo_curve_to(cr, 30, 16, 31, 18, 31, 20);
    cairo_curve_to(cr, 31, 22, 30, 24, 28, 26);
    cairo_stroke(cr);
    cairo_move_to(cr, 32, 9);
    cairo_curve_to(cr, 35.5, 12, 37, 16, 37, 20);
    cairo_curve_to(cr, 37, 24, 35.5, 28, 32, 31);
    cairo_stroke(cr);
    cairo_restore(cr);
}

/**
 * イヤホンの絵（左右のイヤーピースと、合わさるケーブル。viewBox 40）。
 * @param cr cairo
 * @param x 左
 * @param y 上
 * @param size 一辺（px）
 * @param c 色
 * @param strokeWidth 線の太さ（viewBox の単位）
 */
void drawEarphonesIcon(cairo_t* cr, double x, double y, double size, Color c, double strokeWidth = 3.4) {
    beginIcon(cr, x, y, size, 40, c, strokeWidth);
    cairo_new_sub_path(cr);
    cairo_arc(cr, 11, 12, 6, 0, 2 * M_PI);
    cairo_new_sub_path(cr);
    cairo_arc(cr, 29, 12, 6, 0, 2 * M_PI);
    cairo_stroke(cr);
    cairo_move_to(cr, 11, 18);
    cairo_line_to(cr, 11, 24);
    cairo_curve_to(cr, 11, 28, 15, 30, 20, 30);
    cairo_curve_to(cr, 25, 30, 29, 28, 29, 24);
    cairo_line_to(cr, 29, 18);
    cairo_move_to(cr, 20, 30);
    cairo_line_to(cr, 20, 36);
    cairo_stroke(cr);
    cairo_restore(cr);
}

/**
 * 出口の種類の絵（スピーカーかイヤホン）。
 * @param cr cairo
 * @param speaker Frame のスピーカーなら true
 * @param x 左
 * @param y 上
 * @param size 一辺（px）
 * @param c 色
 * @param strokeWidth 線の太さ（viewBox の単位）
 */
void drawOutputIcon(cairo_t* cr, bool speaker, double x, double y, double size, Color c, double strokeWidth = 3.4) {
    if (speaker) {
        drawSpeakerIcon(cr, x, y, size, c, strokeWidth);
    } else {
        drawEarphonesIcon(cr, x, y, size, c, strokeWidth);
    }
}

/**
 * マイクの絵（viewBox 24）。muted なら斜線を入れる（ミュート中の印。色だけで伝えない）。
 * @param cr cairo
 * @param x 左
 * @param y 上
 * @param size 一辺（px）
 * @param c 色
 * @param muted 斜線を入れるか
 */
void drawMicIcon(cairo_t* cr, double x, double y, double size, Color c, bool muted) {
    beginIcon(cr, x, y, size, 24, c, muted ? 2.2 : 2.0);
    const double top = muted ? 3 : 2;
    frame_ui::roundedRect(cr, {9, top, 6, 11}, 3);
    cairo_stroke(cr);
    cairo_new_sub_path(cr);
    cairo_arc_negative(cr, 12, top + 8, 7, M_PI, 0);
    cairo_stroke(cr);
    cairo_move_to(cr, 12, top + 15);
    cairo_line_to(cr, 12, muted ? 21 : 22);
    cairo_stroke(cr);
    if (muted) {
        cairo_move_to(cr, 4, 4);
        cairo_line_to(cr, 20, 20);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

/**
 * 線の折れ線（山かっこ・✕・入れ替えの矢印など）を描く。
 * @param cr cairo
 * @param x 左
 * @param y 上
 * @param size 一辺（px）
 * @param box viewBox の一辺
 * @param c 色
 * @param strokeWidth 線の太さ（viewBox の単位）
 * @param points 点（x, y の並び）。NAN の組で線を切る
 */
void drawPolyline(cairo_t* cr, double x, double y, double size, double box, Color c, double strokeWidth,
                  std::initializer_list<double> points) {
    beginIcon(cr, x, y, size, box, c, strokeWidth);
    bool start = true;
    for (auto it = points.begin(); it != points.end() && it + 1 != points.end(); it += 2) {
        if (std::isnan(*it)) {
            start = true;
            continue;
        }
        if (start) {
            cairo_move_to(cr, *it, *(it + 1));
        } else {
            cairo_line_to(cr, *it, *(it + 1));
        }
        start = false;
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

/**
 * ▶（再生）を描く。
 * @param cr cairo
 * @param cx 真ん中の x
 * @param cy 真ん中の y
 * @param s 大きさ（px）
 * @param c 色
 */
void drawPlayIcon(cairo_t* cr, double cx, double cy, double s, Color c) {
    setColor(cr, c);
    cairo_move_to(cr, cx - s * 0.32, cy - s * 0.42);
    cairo_line_to(cr, cx + s * 0.44, cy);
    cairo_line_to(cr, cx - s * 0.32, cy + s * 0.42);
    cairo_close_path(cr);
    cairo_fill(cr);
}

/**
 * ■（停止）を描く。
 * @param cr cairo
 * @param cx 真ん中の x
 * @param cy 真ん中の y
 * @param s 一辺（px）
 * @param c 色
 */
void drawStopIcon(cairo_t* cr, double cx, double cy, double s, Color c) {
    fillRounded(cr, {cx - s / 2, cy - s / 2, s, s}, s * 0.15, c);
}

// ---- 文字 ----

/**
 * 文言の %s を 1 つ埋める（printf の書式。表の文言は自分の表のものだけ）。
 * @param format 書式
 * @param arg 入れる文字列
 * @return 文字列
 */
std::string format1(const char* format, const std::string& arg) {
    char text[640];
    std::snprintf(text, sizeof(text), format, arg.c_str());
    return text;
}

std::string pathForDisplay(const std::string& path) {
    std::string display;
    size_t first = 0;
    if (const char* homeEnv = std::getenv("HOME"); homeEnv != nullptr && homeEnv[0] == '/') {
        std::string_view home(homeEnv);
        while (home.size() > 1 && home.back() == '/') home.remove_suffix(1);
        if (path.compare(0, home.size(), home) == 0 &&
            (path.size() == home.size() || home == "/" || path[home.size()] == '/')) {
            display = '~';
            first = path.find_first_not_of('/', home.size());
            if (first == std::string::npos) return display;
            display += '/';
        }
    }

    // Linux paths can contain bytes that Cairo cannot render as UTF-8.
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = first; i < path.size();) {
        const auto* bytes = reinterpret_cast<const FcChar8*>(path.data() + i);
        FcChar32 codepoint = 0;
        const int length = FcUtf8ToUcs4(bytes, &codepoint, static_cast<int>(path.size() - i));
        FcChar8 canonical[FC_UTF8_MAX_LEN];
        if (length > 0 && codepoint >= 0x20 && (codepoint < 0x7f || codepoint > 0x9f) &&
            (codepoint < 0xd800 || codepoint > 0xdfff) && codepoint <= 0x10ffff &&
            length == FcUcs4ToUtf8(codepoint, canonical) && std::memcmp(bytes, canonical, length) == 0) {
            display.append(path, i, length);
            i += length;
        } else {
            display += "\\x";
            display += hex[*bytes >> 4];
            display += hex[*bytes & 0xf];
            ++i;
        }
    }
    return display;
}

void drawWavSaved(const frame_ui::Canvas& ui, const UiText& t, const std::string& directory,
                  double x, double baseline, double width) {
    const auto withPath = [&](const std::string& path) {
        std::string message = t.exportedWavFormat;
        message.replace(message.find("%s"), 2, path);
        return message;
    };
    const std::string path = pathForDisplay(directory);
    std::string message = withPath(path);
    const double size = ui.fit(message, 15, 12, width - 2, true);
    const size_t split = path.rfind('/');
    if (split != std::string::npos && ui.measure(message, size, true) > width - 2) {
        const std::string folder = path.substr(split);
        const double room = width - 2 - ui.measure(withPath(folder), size, true);
        message = withPath(ui.ellipsize(path.substr(0, split), size, room, true) + folder);
    }
    cairo_save(ui.cr);
    cairo_rectangle(ui.cr, x, baseline - 18, width, 23);
    cairo_clip(ui.cr);
    ui.text(x, baseline, ui.ellipsize(message, size, width - 2, true), size, rgb(kTextSoft), true);
    cairo_restore(ui.cr);
}

/**
 * 文言の %1$s・%2$s を埋める（言語で順番が違ってよい）。
 * @param format 書式
 * @param a 1 つ目
 * @param b 2 つ目
 * @return 文字列
 */
std::string format2(const char* format, const std::string& a, const std::string& b) {
    char text[640];
    std::snprintf(text, sizeof(text), format, a.c_str(), b.c_str());
    return text;
}

/**
 * 文言の %d を埋める。
 * @param format 書式
 * @param n 数
 * @return 文字列
 */
std::string formatInt(const char* format, int n) {
    char text[160];
    std::snprintf(text, sizeof(text), format, n);
    return text;
}

/**
 * 行の頭に来てはいけない記号か（禁則。前の行に残す）。
 * @param token 1 文字ぶん
 * @return そうなら true
 */
bool closesLine(const std::string& token) {
    static const char* const kClosing[] = {"、", "。", "，", "．", "）", "」", "』", "】", "・", "…", "：", "；", "！", "？",
                                          ",", ".", ")", ":", ";", "!", "?"};
    for (const char* c : kClosing) {
        if (token.rfind(c, 0) == 0) return true;
    }
    return false;
}

/**
 * 幅に収まるよう行に分ける（英語・ドイツ語・フランス語・スペイン語・イタリア語は語の切れ目、日本語・中国語は文字ごと。
 * 句読点は行頭に来ないようにする）。入りきらない分は最後の行の末尾を「…」にする。
 * @param ui 描く先（文字を測る）
 * @param text 文字列
 * @param size 大きさ
 * @param bold 太字か
 * @param width 幅
 * @param maxLines 行の上限
 * @return 行
 */
std::vector<std::string> wrapText(const frame_ui::Canvas& ui, const std::string& text, double size, bool bold,
                                  double width, int maxLines) {
    // 区切り: 語の続き（後ろの空白ごと）か、それ以外の 1 文字。
    // 語の字は、空白以外の ASCII と、アクセント付きのラテン文字（U+00C0〜U+024F。UTF-8 の先頭のバイトが 0xC3〜0xC9）。
    // 「d'écho」「più」のような語を途中で切らない。日本語・中国語の字や「·」「«」は今までどおり 1 文字ずつ
    const auto inWord = [&text](size_t at) {
        const unsigned char c = static_cast<unsigned char>(text[at]);
        return (c < 0x80 && c != ' ') || (c >= 0xC3 && c <= 0xC9);
    };
    const auto charEnd = [&text](size_t at) {
        size_t end = at + 1;
        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;
        return end;
    };
    std::vector<std::string> tokens;
    for (size_t i = 0; i < text.size();) {
        size_t end = charEnd(i);
        if (inWord(i)) {
            while (end < text.size() && inWord(end)) end = charEnd(end);
        }
        while (end < text.size() && text[end] == ' ') ++end;  // 後ろの空白はその語に付ける
        tokens.push_back(text.substr(i, end - i));
        i = end;
    }
    const auto trimRight = [](std::string s) {
        while (!s.empty() && s.back() == ' ') s.pop_back();
        return s;
    };
    std::vector<std::string> lines;
    std::string line;
    for (const std::string& token : tokens) {
        if (line.empty()) {
            line = token;
        } else if (ui.measure(trimRight(line + token), size, bold) <= width || closesLine(token)) {
            line += token;
        } else {
            lines.push_back(trimRight(line));
            line = token;
        }
    }
    if (!line.empty()) lines.push_back(trimRight(line));
    if (static_cast<int>(lines.size()) > maxLines) {
        std::string rest;
        for (size_t i = maxLines - 1; i < lines.size(); ++i) rest += lines[i] + (i + 1 < lines.size() ? " " : "");
        lines.resize(maxLines);
        lines.back() = ui.ellipsize(rest, size, width, bold);
    }
    for (std::string& l : lines) l = ui.ellipsize(l, size, width, bold);
    return lines;
}

/**
 * 短い見出し・説明を空白のところで 2 行に分ける。長いほうの行がいちばん短くなるところで分ける（「Vérifier les / mises à jour」。
 * 前から詰める wrapText だと「Vérifier les mises à / jour」になる）。1 行に入れば 1 行のまま。
 * どこで分けても入らなければ wrapText と同じ（入りきらない分は「…」）。
 * @param ui 描く先（文字を測る）
 * @param text 文字列
 * @param size 大きさ
 * @param bold 太字か
 * @param width 幅
 * @return 行（1 か 2 行）
 */
std::vector<std::string> wrapBalanced(const frame_ui::Canvas& ui, const std::string& text, double size, bool bold,
                                      double width) {
    if (ui.measure(text, size, bold) <= width) return {text};
    std::vector<std::string> best;
    double bestW = 0.0;
    for (size_t at = text.find(' '); at != std::string::npos; at = text.find(' ', at + 1)) {
        const std::string first = text.substr(0, at);
        const std::string second = text.substr(at + 1);
        const double w = std::max(ui.measure(first, size, bold), ui.measure(second, size, bold));
        if (w <= width && (best.empty() || w < bestW)) {
            best = {first, second};
            bestW = w;
        }
    }
    return best.empty() ? wrapText(ui, text, size, bold, width, 2) : best;
}

/**
 * 行に分けて描く。
 * @param ui 描く先
 * @param x 左
 * @param firstBaseline 1 行目のベースライン
 * @param lineH 行の高さ
 * @param lines 行
 * @param size 大きさ
 * @param c 色
 * @param bold 太字か
 */
void drawLines(const frame_ui::Canvas& ui, double x, double firstBaseline, double lineH,
               const std::vector<std::string>& lines, double size, Color c, bool bold = false) {
    for (size_t i = 0; i < lines.size(); ++i) ui.text(x, firstBaseline + lineH * i, lines[i], size, rgb(c), bold);
}

/**
 * 重ねた画面の一覧の、行の右のボタン・札の幅（ふだんは kRowButtonW。どれかの文字が入らない言語だけ 260 まで広げる）。
 * @param ui 描く先（文字を測る）
 * @param labels その一覧のボタン・札の文字
 * @return 幅
 */
double rowButtonW(const frame_ui::Canvas& ui, std::initializer_list<const char*> labels) {
    double w = kRowButtonW;
    for (const char* label : labels) w = std::max(w, ui.measure(label, frame_ui::kControlSize, true) + 40);
    return std::min(w, 260.0);
}

/**
 * 「2026-10-08」を「10/8」にする。
 * @param date YYYY-MM-DD
 * @return M/D（読めなければ空）
 */
std::string monthDay(const std::string& date) {
    int year = 0;
    int month = 0;
    int day = 0;
    if (std::sscanf(date.c_str(), "%d-%d-%d", &year, &month, &day) != 3 || month < 1 || day < 1) return "";
    return std::to_string(month) + "/" + std::to_string(day);
}

void drawSelect(const frame_ui::Canvas& ui, Rect drop, const std::string& label, int dropLook, bool open) {
    cairo_t* cr = ui.cr;
    const Color dropFill = dropLook == 2 ? kControlDown : (dropLook == 1 || open ? kControlHover : kControl);
    fillRounded(cr, drop, 16, dropFill);
    strokeRounded(cr, drop, 16, open ? kAccent : kBorder, 2);
    const double nameSize = ui.fit(label, 18, 13, drop.w - 18 - 38, true);
    ui.text(drop.x + 18, frame_ui::centerBaseline(drop.y, drop.h, nameSize), label, nameSize, rgb(kText), true);
    cairo_save(cr);
    setColor(cr, kTextMuted);
    cairo_set_line_width(cr, 2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    const double chevronX = drop.right() - 26;
    const double chevronY = drop.y + drop.h / 2 - 3;
    if (open) {
        cairo_move_to(cr, chevronX, chevronY + 5);
        cairo_line_to(cr, chevronX + 5, chevronY);
        cairo_line_to(cr, chevronX + 10, chevronY + 5);
    } else {
        cairo_move_to(cr, chevronX, chevronY);
        cairo_line_to(cr, chevronX + 5, chevronY + 5);
        cairo_line_to(cr, chevronX + 10, chevronY);
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

const char* noiseModeLabel(NoiseMode mode, const UiText& t) {
    switch (mode) {
        case NoiseMode::Valve: return t.nsModeValve;
        case NoiseMode::FftLegacy: return t.nsModeSteady;
        case NoiseMode::FftV2: return t.nsModeFftV2;
        case NoiseMode::FftV3: return t.nsModeFftV3;
        case NoiseMode::XiphRnn: return t.nsModeXiphRnn;
        case NoiseMode::Off: return t.off;
    }
    return t.clipNoiseUnknown;
}

/**
 * 設定のまとめ（「エコー除去オン・ノイズ除去オン」「エコー除去オン・自動音量オフ」「エコー除去オフ・一定の雑音を消す」）。
 * @param echo エコー除去
 * @param gain エコー除去の自動音量調整（エコー除去がオフなら見ない）
 * @param mode ノイズ除去の種類
 * @param t 言語の表
 * @return 文字列
 */
std::string summaryText(bool echo, bool gain, NoiseMode mode, const UiText& t) {
    std::string text = echo ? t.sumEchoOn : t.sumEchoOff;
    if (echo && !gain) text += t.sumGainOff;
    if (mode == NoiseMode::Valve) text += t.sumNsOn;
    if (mode == NoiseMode::FftLegacy) text += t.sumSteadyOn;
    if (checksNoiseRoute(mode)) text += std::string(t.labelSeparator) + noiseModeLabel(mode, t);
    return text;
}

const char* clipNoiseLabel(NoiseMode mode, const UiText& t) {
    return mode == NoiseMode::Off ? t.chipNsOff : noiseModeLabel(mode, t);
}

/** 音の出口の一覧の 1 行（つながっている出口と、覚えているがつながっていない出口）。 */
struct OutputEntry {
    std::string key;
    std::string name;        ///< 表示名
    bool connected = false;
    bool active = false;     ///< 今の出口
    OutputProfile profile;   ///< 覚えている設定（無ければ初めての設定）
};

/**
 * 音の出口の一覧を作る（つながっているもの → 前に使ったもの（最後に使った日の新しい順））。
 * @param config 設定（出口ごとの設定）
 * @param devices 今の一覧
 * @param activeKey 今の出口
 * @param t 言語の表
 * @return 一覧
 */
std::vector<OutputEntry> outputEntries(const Config& config, const AudioDevices& devices, const std::string& activeKey,
                                       const UiText& t) {
    std::vector<OutputEntry> entries;
    const auto profileOf = [&](const std::string& key, const std::string& name) {
        const auto it = config.outputs.find(key);
        return it != config.outputs.end() ? it->second : firstProfile(key, name);
    };
    for (const AudioEndpoint& e : devices.outputs) {
        entries.push_back({e.key, outputDisplayName(e.key, e.name, t), true, e.key == activeKey, profileOf(e.key, e.name)});
    }
    if (!activeKey.empty() && devices.findOutput(activeKey) == nullptr) {
        // 一覧をまだ読めていないとき: 今の出口だけは、つながっている出口として出す
        const OutputProfile profile = profileOf(activeKey, "");
        entries.insert(entries.begin(), {activeKey, outputDisplayName(activeKey, profile.name, t), true, true, profile});
    }
    std::vector<OutputEntry> past;
    for (const auto& entry : config.outputs) {
        const bool listed = std::any_of(entries.begin(), entries.end(), [&](const OutputEntry& e) { return e.key == entry.first; });
        if (listed) continue;
        past.push_back({entry.first, outputDisplayName(entry.first, entry.second.name, t), false, false, entry.second});
    }
    std::stable_sort(past.begin(), past.end(),
                     [](const OutputEntry& a, const OutputEntry& b) { return a.profile.lastUsed > b.profile.lastUsed; });
    entries.insert(entries.end(), past.begin(), past.end());
    return entries;
}

}  // namespace

std::string errorText(MicError error, const UiText& text) {
    switch (error) {
        case MicError::None: break;
        case MicError::ReadSettings: return text.errReadSettings;
        case MicError::NotInstalled: return text.errNotInstalled;
        case MicError::FirstInstallNeedsRestart: return text.firstInstallNeedsRestart;
        case MicError::ReadLinks: return text.errReadLinks;
        case MicError::WriteSettings: return text.errWriteSettings;
        case MicError::WriteAutostart: return text.errWriteAutostart;
        case MicError::WriteNsParams: return text.errWriteNsParams;
        case MicError::WriteEcho: return text.errWriteEcho;
        case MicError::WriteNs: return text.errWriteNs;
        case MicError::WriteXiphRnn:
        case MicError::WriteXiphRnnUnavailable: return text.xiphRouteFailed;
        case MicError::WriteFftUnavailable:
        case MicError::WriteNoiseSchemaUnavailable: return text.steadyStopped;
        case MicError::WriteNoiseNeedsRestart: return text.steadyNeedsReboot;
        case MicError::WriteSteady: return text.errWriteSteady;
        case MicError::WriteGain: return text.errWriteGain;
        case MicError::WriteSteadyDb: return text.errWriteSteadyDb;
        case MicError::WriteMute: return text.errWriteMute;
        case MicError::WriteMuteOn: return text.errWriteMuteOn;
        case MicError::WriteOutput: return text.errWriteOutput;
        case MicError::WriteInput: return text.errWriteInput;
    }
    return "";
}

frame_ui::Lang uiLang(Language language) {
    // 更新の帯は frame-ui（日本語・英語・簡体字中国語）。それ以外は英語に戻す。
    if (language == Language::Sc) return frame_ui::Lang::Sc;
    return frame_ui::Lang::En;
}

std::string outputDisplayName(const std::string& key, const std::string& name, const UiText& t) {
    if (isBuiltinSpeaker(key)) return t.speakerName;
    return name.empty() ? key : name;
}

namespace {

cairo_status_t readAppIcon(void* closure, unsigned char* bytes, unsigned int count) {
    auto& offset = *static_cast<size_t*>(closure);
    if (count > sizeof(kAppIconPng) - offset) return CAIRO_STATUS_READ_ERROR;
    std::memcpy(bytes, kAppIconPng + offset, count);
    offset += count;
    return CAIRO_STATUS_SUCCESS;
}

cairo_surface_t* createAppIcon(int size) {
    size_t offset = 0;
    cairo_surface_t* source = cairo_image_surface_create_from_png_stream(readAppIcon, &offset);
    if (cairo_surface_status(source) == CAIRO_STATUS_SUCCESS && cairo_image_surface_get_width(source) == size) {
        return source;
    }
    cairo_surface_t* icon = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    if (cairo_surface_status(source) == CAIRO_STATUS_SUCCESS) {
        cairo_t* cr = cairo_create(icon);
        const double scale = static_cast<double>(size) / cairo_image_surface_get_width(source);
        cairo_scale(cr, scale, scale);
        cairo_set_source_surface(cr, source, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
        cairo_paint(cr);
        cairo_destroy(cr);
    }
    cairo_surface_destroy(source);
    return icon;
}

void paintAppIcon(cairo_t* cr, cairo_surface_t* icon, double x, double y) {
    cairo_save(cr);
    cairo_set_source_surface(cr, icon, x, y);
    cairo_rectangle(cr, x, y, kAppIconSize, kAppIconSize);
    cairo_fill(cr);
    cairo_restore(cr);
}

}  // namespace

MicPanel::MicPanel(const FontSet& fonts) : fonts_(fonts) {
    surface_ = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, kWidth, kHeight);
    cr_ = cairo_create(surface_);
    cairo_font_options_t* options = cairo_font_options_create();
    cairo_font_options_set_antialias(options, CAIRO_ANTIALIAS_GRAY);
    cairo_font_options_set_hint_style(options, CAIRO_HINT_STYLE_SLIGHT);
    cairo_set_font_options(cr_, options);
    cairo_font_options_destroy(options);
    appIcon_ = createAppIcon(kAppIconSize);
}

MicPanel::~MicPanel() {
    cairo_surface_destroy(appIcon_);
    cairo_destroy(cr_);
    cairo_surface_destroy(surface_);
}

void MicPanel::addButton(const PanelHit& hit, Rect rect, bool inList) {
    if (rect.w <= 0 || rect.h <= 0) return;
    buttons_.push_back({hit, rect, inList});
}

int MicPanel::look(Rect rect) const {
    // 重ねた画面を出している間は、後ろを描くあいだ pointer_.inside を外しておく（render）ので、後ろは乗っている見た目にならない
    if (!pointer_.inside || listDragging_ || !rect.contains(pointer_.x, pointer_.y)) return 0;
    return pointer_.down ? 2 : 1;
}

PanelHit MicPanel::hitTest(double x, double y, bool* inList) const {
    for (auto it = buttons_.rbegin(); it != buttons_.rend(); ++it) {
        if (noiseMenuOpen_ && it->hit.action != PanelAction::NoiseModePick && it->hit.action != PanelAction::NoiseModeMenu)
            continue;
        if (!it->rect.contains(x, y)) continue;
        if (inList != nullptr) *inList = it->inList;
        return it->hit;
    }
    if (inList != nullptr) *inList = false;
    return {};
}

double MicPanel::trackValue(const Track& track, double x) {
    const double fraction = std::clamp((x - track.x0) / std::max(1.0, track.x1 - track.x0), 0.0, 1.0);
    const double value = track.min + (track.max - track.min) * fraction;
    if (track.action == PanelAction::SteadySlider) return clampSteadyDb(value);
    return track.action == PanelAction::NsVadSlider ? clampNsVad(value) : clampNsGrace(value);
}

void MicPanel::applyLocal(const PanelHit& hit) {
    switch (hit.action) {
        case PanelAction::ShowUpdates:
            view_ = PanelView::Updates;
            overlay_ = PanelOverlay::None;
            break;
        case PanelAction::ShowSettings: view_ = PanelView::Settings; break;
        case PanelAction::OpenOutputPicker:
            overlay_ = PanelOverlay::OutputPicker;
            listScroll_ = 0;
            break;
        case PanelAction::OpenMicPicker:
            overlay_ = PanelOverlay::MicPicker;
            listScroll_ = 0;
            break;
        case PanelAction::CloseOverlay: overlay_ = PanelOverlay::None; break;
        case PanelAction::OutputView:
            viewKey_ = hit.key;
            overlay_ = PanelOverlay::None;
            break;
        case PanelAction::OutputUse: viewKey_ = hit.key; break;  // 一覧は開いたまま（「いま使用中」に変わるのを見せる）
        case PanelAction::OutputForget:
            if (viewKey_ == hit.key) viewKey_.clear();
            break;
        case PanelAction::MicUse: overlay_ = PanelOverlay::None; break;
        default: break;
    }
}

bool MicPanel::pointerMove(double x, double y) {
    pointer_.x = x;
    pointer_.y = y;
    pointer_.inside = true;
    if (dragAction_ != PanelAction::None) {
        // ドラッグ中は、ポインターが溝の上下に外れても横の位置で値を決める
        for (const Track& track : tracks_) {
            if (track.action != dragAction_) continue;
            const double value = trackValue(track, x);
            if (value == dragValue_) return false;
            dragValue_ = value;
            return true;
        }
        return false;
    }
    if (listTracking_) {
        // 一覧を押したまま 8px 以上動かしたら、押した行は取り消してスクロールにする
        if (!listDragging_ && std::fabs(y - listStartY_) > 8) {
            listDragging_ = true;
            listPress_ = {};
        }
        if (!listDragging_) return false;
        const double next = std::clamp(listStartScroll_ + (listStartY_ - y), 0.0, listMaxScroll_);
        if (next == listScroll_) return false;
        listScroll_ = next;
        return true;
    }
    const PanelHit now = hitTest(x, y);
    if (now == hover_) return false;
    hover_ = now;
    return true;
}

PanelHit MicPanel::pointerDown(double x, double y, double now) {
    pointer_ = {x, y, true, true};
    bool inList = false;
    PanelHit hit = hitTest(x, y, &inList);
    hover_ = hit;
    // An open menu consumes outside clicks, including clicks on the other selector.
    if (noiseMenuOpen_ || languageOpen_) {
        quitArmed_ = false;
        updateArmed_ = false;
        const bool pick = noiseMenuOpen_ ? hit.action == PanelAction::NoiseModePick
                                         : hit.action == PanelAction::LanguagePick;
        noiseMenuOpen_ = false;
        languageOpen_ = false;
        if (!pick) return {};
        applyLocal(hit);
        return hit;
    }
    if (hit.action == PanelAction::NoiseModeMenu || hit.action == PanelAction::LanguageMenu) {
        quitArmed_ = false;
        updateArmed_ = false;
        noiseMenuOpen_ = hit.action == PanelAction::NoiseModeMenu;
        languageOpen_ = hit.action == PanelAction::LanguageMenu;
        return {};
    }
    if (inList || (overlay_ != PanelOverlay::None && listRect_.contains(x, y) && hit.action == PanelAction::None)) {
        // 一覧の中: 離したときに返す（そのまま動かせばスクロール）
        listTracking_ = true;
        listDragging_ = false;
        listPress_ = hit;
        listStartY_ = y;
        listStartScroll_ = listScroll_;
        return {};
    }
    if (hit.action == PanelAction::NsVadSlider || hit.action == PanelAction::NsGraceSlider ||
        hit.action == PanelAction::SteadySlider) {
        // バーは押したところへ飛び、そのままドラッグ
        for (const Track& track : tracks_) {
            if (track.action != hit.action) continue;
            dragAction_ = track.action;
            dragValue_ = trackValue(track, x);
        }
    }
    if (hit.action == PanelAction::Quit) {
        // 誤って押しても終わらないよう、1 回目は確認の表示にするだけ
        updateArmed_ = false;
        if (quitArmed_ && now <= quitArmedUntil_) return hit;
        quitArmed_ = true;
        quitArmedUntil_ = now + kQuitConfirmSec;
        return {};
    }
    quitArmed_ = false;  // 別のボタンを押したら確認は取り消す
    if (hit.action == PanelAction::UpdateInstall) {
        // 1 回目は確認の表示（やめる・更新する）にするだけ
        updateArmed_ = true;
        updateArmedUntil_ = now + kQuitConfirmSec;
        return {};
    }
    const bool confirmed = hit.action == PanelAction::UpdateConfirmYes && updateArmed_;
    updateArmed_ = false;
    if (hit.action == PanelAction::UpdateConfirmNo) return {};
    if (hit.action == PanelAction::UpdateConfirmYes && !confirmed) return {};
    applyLocal(hit);
    return hit;
}

PanelHit MicPanel::pointerUp() {
    pointer_.down = false;
    dragAction_ = PanelAction::None;
    PanelHit result;
    if (listTracking_) {
        if (!listDragging_ && listPress_.action != PanelAction::None && hitTest(pointer_.x, pointer_.y) == listPress_) {
            result = listPress_;
        }
        listTracking_ = false;
        listDragging_ = false;
        listPress_ = {};
        applyLocal(result);
    }
    return result;
}

bool MicPanel::pointerLeave() {
    const bool changed = pointer_.inside || hover_.action != PanelAction::None || listTracking_;
    pointer_.inside = false;
    pointer_.down = false;
    hover_ = {};
    dragAction_ = PanelAction::None;
    listTracking_ = false;
    listDragging_ = false;
    listPress_ = {};
    return changed;
}

bool MicPanel::scroll(double dy) {
    if (dy == 0.0 || overlay_ == PanelOverlay::None) return false;
    const double next = std::clamp(listScroll_ - dy * kScrollPxPerUnit, 0.0, listMaxScroll_);
    if (next == listScroll_) return false;
    listScroll_ = next;
    return true;
}

bool MicPanel::tick(double now) {
    const bool holdExpired = (holdUntil_ >= 0 && now_ <= holdUntil_ && now > holdUntil_) ||
                             (holdSteadyUntil_ >= 0 && now_ <= holdSteadyUntil_ && now > holdSteadyUntil_);
    now_ = now;
    bool changed = holdExpired;  // 書いた値の表示をやめて、読んだ値に戻す
    if (quitArmed_ && now > quitArmedUntil_) {
        quitArmed_ = false;
        changed = true;
    }
    if (updateArmed_ && now > updateArmedUntil_) {
        updateArmed_ = false;
        changed = true;
    }
    return changed;
}

void MicPanel::resetView() {
    view_ = PanelView::Settings;
    overlay_ = PanelOverlay::None;
    viewKey_.clear();
    listScroll_ = 0;
    listTracking_ = false;
    listDragging_ = false;
    listPress_ = {};
    updateArmed_ = false;
    quitArmed_ = false;
    languageOpen_ = false;
    noiseMenuOpen_ = false;
}

void MicPanel::followActiveOutput() {
    viewKey_.clear();
    noiseMenuOpen_ = false;
    pointerLeave();
    holdUntil_ = -1.0;
    holdSteadyUntil_ = -1.0;
    clearPresetHold();
}

void MicPanel::holdPreset(PanelAction action, double until) {
    presetHold_ = action;
    presetHoldUntil_ = until;
}

void MicPanel::holdNsValues(double vad, double grace, double until) {
    holdVad_ = clampNsVad(vad);
    holdGrace_ = clampNsGrace(grace);
    holdUntil_ = until;
}

void MicPanel::holdSteadyDb(double db, double until) {
    holdSteadyDb_ = clampSteadyDb(db);
    holdSteadyUntil_ = until;
}

double MicPanel::displayedSteadyDb() const {
    if (dragAction_ == PanelAction::SteadySlider) return dragValue_;
    return now_ <= holdSteadyUntil_ ? holdSteadyDb_ : baseSteadyDb_;
}

void MicPanel::displayedNsValues(double& vad, double& grace) const {
    const bool held = now_ <= holdUntil_;
    vad = held ? holdVad_ : baseVad_;
    grace = held ? holdGrace_ : baseGrace_;
    if (dragAction_ == PanelAction::NsVadSlider) vad = dragValue_;
    if (dragAction_ == PanelAction::NsGraceSlider) grace = dragValue_;
}

bool MicPanel::endDrag() {
    if (dragAction_ == PanelAction::None) return false;
    dragAction_ = PanelAction::None;
    pointer_.down = false;
    return true;
}

void MicPanel::setDragForPreview(PanelAction action, double value) {
    dragAction_ = action;
    dragValue_ = action == PanelAction::SteadySlider  ? clampSteadyDb(value)
                 : action == PanelAction::NsVadSlider ? clampNsVad(value)
                                                      : clampNsGrace(value);
}

void MicPanel::armQuitForPreview() {
    quitArmed_ = true;
    quitArmedUntil_ = 1e300;
}

void MicPanel::armUpdateForPreview() {
    updateArmed_ = true;
    updateArmedUntil_ = 1e300;
}

void MicPanel::setPointerForPreview(double x, double y, bool down) {
    pointer_ = {x, y, true, down};
    hover_ = hitTest(x, y);
}

void MicPanel::showForPreview(PanelView view, PanelOverlay overlay) {
    view_ = view;
    overlay_ = overlay;
}

// ============================================================================
// 見出し
// ============================================================================

void MicPanel::drawHeader(const frame_ui::Canvas& ui, const UiText& t, const PanelModel& model) {
    cairo_t* cr = ui.cr;
    const MicState& state = model.state;
    const double titleSize = ui.fit(t.title, frame_ui::kTitleSize, 22, kChipRect.x - frame_ui::kPanelPadX - 12, true);
    const double titleW = ui.text(frame_ui::kPanelPadX, frame_ui::centerBaseline(24, frame_ui::kHeaderH, titleSize), t.title,
                                  titleSize, rgb(kText), true);
    // 一番小さくしても入らない見出し（Micrófono・Microfono）は、状態ラベルとミュートのボタンを見出しの後ろ（間 12）へずらす。
    // 入る言語では 0 なので、日本語・英語・簡体字中国語などは今までと同じ位置
    const double shift = std::max(0.0, frame_ui::kPanelPadX + titleW + 12 - kChipRect.x);
    const Rect chipRect {kChipRect.x + shift, kChipRect.y, kChipRect.w, kChipRect.h};
    const Rect muteRect {kMuteRect.x + shift, kMuteRect.y, kMuteRect.w, kMuteRect.h};

    // 状態ラベル（幅 168 で固定。ミュート中は赤い地にマイクに斜線の絵、使用中は緑の ●、未使用・読み込み中は灰の ○）
    const bool muted = state.muteKnown && state.muted;
    std::string label;
    Color fill = kIdleFill;
    Color fg = kIdleText;
    int mark = 0;  // 0 = ○、1 = ●、2 = マイクに斜線、3 = なし
    if (muted) {
        label = t.micMuted;
        fill = kMuteFill;
        fg = kMuteText;
        mark = 2;
    } else if (!state.loaded) {
        label = t.loading;
        mark = 3;
    } else if (!state.linksKnown) {
        label = t.chipUnknown;
    } else if (state.inUse) {
        label = t.micInUse;
        fill = kSuccessTint;
        fg = kSuccess;
        mark = 1;
    } else {
        label = t.micIdle;
    }
    fillRounded(cr, chipRect, chipRect.h / 2, fill);
    const double markW = mark == 2 ? 20 : (mark == 3 ? 0 : 12);
    const double gap = markW > 0 ? 8 : 0;
    const double size = ui.fit(label, frame_ui::kControlSize, 13, chipRect.w - 32 - markW - gap, true);
    const double textW = ui.measure(label, size, true);
    const double left = chipRect.x + (chipRect.w - markW - gap - textW) / 2;
    const double cy = chipRect.y + chipRect.h / 2;
    if (mark == 1) {
        fillCircle(cr, left + 6, cy, 6, fg);
    } else if (mark == 0) {
        setColor(cr, fg);
        cairo_set_line_width(cr, 2);
        cairo_new_sub_path(cr);
        cairo_arc(cr, left + 6, cy, 5, 0, 2 * M_PI);
        cairo_stroke(cr);
    } else if (mark == 2) {
        drawMicIcon(cr, left, cy - 10, 20, fg, true);
    }
    ui.text(left + markW + gap, frame_ui::centerBaseline(chipRect.y, chipRect.h, size), label, size, rgb(fg), true);

    // ミュートする / ミュートを解除（幅 220 で固定。読めていない間は押せない）
    const bool canMute = state.muteKnown;
    const Rect muteHit = frame_ui::drawButton(ui, muteRect, "", frame_ui::ButtonKind::Normal, canMute);
    withAlpha(cr, canMute ? 1.0 : frame_ui::kDisabledAlpha, [&] {
        const std::string text = muted ? t.unmute : t.mute;
        const double iconW = muted ? 0 : 20;
        const double iconGap = muted ? 0 : 8;
        const double textSize = ui.fit(text, frame_ui::kControlSize, 13, muteRect.w - 28 - iconW - iconGap, true);
        const double w = iconW + iconGap + ui.measure(text, textSize, true);
        const double x = muteRect.x + (muteRect.w - w) / 2;
        if (!muted) drawMicIcon(cr, x, muteRect.y + muteRect.h / 2 - 10, 20, kText, true);
        ui.text(x + iconW + iconGap, frame_ui::centerBaseline(muteRect.y, muteRect.h, textSize), text, textSize,
                rgb(kText), true);
    });
    addButton({PanelAction::MuteToggle, 0, muted ? "unmute" : "mute"}, muteHit);

    // 右: 「更新」（新しい版があるときはピンクの点）/ 更新の画面では「← マイクの設定へ」
    const bool showingUpdates = view_ == PanelView::Updates;
    const std::string text = showingUpdates ? t.backToSettings : t.updatesButton;
    const double iconW = showingUpdates ? 18 : 20;
    // 幅 208 では 16px に入らない言語（スペイン語・イタリア語など）は、16px で入る幅まで左へ広げる。
    // 点の分も見込んで、点が付いたり消えたりしても幅は変わらない。入る言語は今までと同じ 964, 22, 208×56
    const double need = 32 + iconW + 8 + ui.measure(text, 16, true) + 10 + 8;
    const double updateButtonW = std::min(std::max(kUpdatesRect.w, need), kUpdatesRect.right() - (muteRect.right() + 16));
    const Rect updateButton {kUpdatesRect.right() - updateButtonW, kUpdatesRect.y, updateButtonW, kUpdatesRect.h};
    const Rect updateHit = frame_ui::drawButton(ui, updateButton, "", frame_ui::ButtonKind::Normal);
    {
        using frame_updater::UpdateState;
        // ピンクの点: 新しい版があるか、更新が完了または失敗した。
        const UpdateState s = model.update.state;
        const bool attention = !showingUpdates && (model.updateNeedsRestart || s == UpdateState::Available ||
                                                   s == UpdateState::Installed || s == UpdateState::InstallFailed);
        const double dotW = attention ? 10 + 8 : 0;
        const double textSize = ui.fit(text, frame_ui::kControlSize, 13, updateButton.w - 32 - iconW - 8 - dotW, true);
        const double w = iconW + 8 + ui.measure(text, textSize, true) + dotW;
        const double x = updateButton.x + (updateButton.w - w) / 2;
        const double acy = updateButton.y + updateButton.h / 2;
        if (showingUpdates) {
            drawPolyline(cr, x, acy - 9, 18, 18, kText, 2.4, {11, 3, 5, 9, 11, 15});
        } else {
            drawPolyline(cr, x, acy - 10, 20, 20, kText, 2,
                         {10, 3, 10, 12, NAN, NAN, 6.5, 8.5, 10, 12, 13.5, 8.5,
                          NAN, NAN, 3, 12, 3, 16, 17, 16, 17, 12});
        }
        const double textEnd = x + iconW + 8 + ui.text(x + iconW + 8, frame_ui::centerBaseline(updateButton.y, updateButton.h, textSize),
                                                       text, textSize, rgb(kText), true);
        if (attention) fillCircle(cr, textEnd + 8 + 5, acy, 5, kAccent);
    }
    addButton({showingUpdates ? PanelAction::ShowSettings : PanelAction::ShowUpdates}, updateHit);

    if (showingUpdates || overlay_ != PanelOverlay::None) return;

    // Keep the edition mark between the two control groups without moving either group.
    const double brandLeft = muteRect.right() + 16;
    const double brandRight = updateButton.x - 16;
    constexpr double labelSize = 20;
    constexpr double labelGap = 8;
    const double labelW = ui.measure(t.editionName, labelSize, true);
    const bool showLabel = kAppIconSize + labelGap + labelW <= brandRight - brandLeft;
    const double brandW = kAppIconSize + (showLabel ? labelGap + labelW : 0);
    if (brandW <= brandRight - brandLeft) {
        const double x = std::round((brandLeft + brandRight - brandW) / 2);
        const double cy = kUpdatesRect.y + kUpdatesRect.h / 2;
        paintAppIcon(cr, appIcon_, x, cy - kAppIconSize / 2);
        if (showLabel) {
            ui.text(x + kAppIconSize + labelGap,
                    frame_ui::centerBaseline(kUpdatesRect.y, kUpdatesRect.h, labelSize),
                    t.editionName, labelSize, rgb(kTextSoft), true);
        }
    }
}

// ============================================================================
// マイクの設定
// ============================================================================

void MicPanel::drawSelectors(const frame_ui::Canvas& ui, const UiText& t, const Config& config, const PanelModel& model) {
    cairo_t* cr = ui.cr;
    const AudioDevices& devices = model.state.devices;
    /**
     * 欄の地・枠・絵の箱・▾ を描き、文字を置ける幅を返す。
     */
    const auto selectBase = [&](Rect r, PanelAction action) {
        const int l = look(r);
        fillRounded(cr, r, 18, l == 2 ? kControlDown : (l == 1 ? kControlHover : kCard));
        strokeRounded(cr, r, 18, kBorder, 2);
        fillRounded(cr, {r.x + 10, r.y + 10, 40, 40}, 11, kIconBox);
        drawPolyline(cr, r.right() - 14 - 18, r.y + r.h / 2 - 9, 18, 18, kText, 2.4, {4, 7, 9, 12, 14, 7});
        addButton({action}, r);
    };
    /**
     * 欄の 2 行（小さな見出しと名前）を描く。
     */
    const auto selectText = [&](Rect r, double right, const std::string& label, const std::string& name) {
        const double x = r.x + 62;
        const double w = right - x;
        ui.text(x, r.y + 22, ui.ellipsize(label, 12, w), 12, rgb(kTextMuted));
        const double size = ui.fit(name, 18, 15, w, true);
        ui.text(x, r.y + 45, ui.ellipsize(name, size, w, true), size, rgb(kText), true);
    };

    // 音の出口（表示している出口。何個つながっても 1 つの欄）
    const std::string activeKey = model.activeOutputKey.empty() ? devices.defaultOutputKey : model.activeOutputKey;
    const std::vector<OutputEntry> entries = outputEntries(config, devices, activeKey, t);
    selectBase(kOutputSelect, PanelAction::OpenOutputPicker);
    drawOutputIcon(cr, isBuiltinSpeaker(viewedKey_), kOutputSelect.x + 10 + 9, kOutputSelect.y + 10 + 9, 22, kText);
    const std::string count = entries.empty() ? std::string() : formatInt(t.countFormat, static_cast<int>(entries.size()));
    const double countRight = kOutputSelect.right() - 14 - 18 - 12;
    const double countW = count.empty() ? 0 : ui.text(countRight, kOutputSelect.y + 36, count, 14, rgb(kTextMuted), false, true);
    std::string viewedName = t.loading;
    for (const OutputEntry& e : entries) {
        if (e.key == viewedKey_) viewedName = e.name;
    }
    selectText(kOutputSelect, countRight - countW - 12, t.outputLabel, viewedName);

    // 使うマイク（短い名前）
    selectBase(kMicSelect, PanelAction::OpenMicPicker);
    drawMicIcon(cr, kMicSelect.x + 10 + 9, kMicSelect.y + 10 + 9, 22, kText, false);
    std::string micName = "—";
    if (!devices.defaultInputKey.empty()) {
        const AudioEndpoint* input = devices.findInput(devices.defaultInputKey);
        micName = isBuiltinMic(devices.defaultInputKey) ? t.builtinMicShort
                                                         : shortDeviceName(input != nullptr ? input->name : devices.defaultInputKey);
    }
    selectText(kMicSelect, kMicSelect.right() - 14 - 18 - 8, t.micLabel, micName);
}

void MicPanel::drawSettings(const frame_ui::Canvas& ui, const UiText& t, const Config& config, const PanelModel& model) {
    const MicState& state = model.state;
    const AudioDevices& devices = state.devices;

    // 設定を表示する出口: 選んだ出口（まだあれば）、無ければ今の出口
    const std::string activeKey = model.activeOutputKey.empty() ? devices.defaultOutputKey : model.activeOutputKey;
    const bool viewKnown = !viewKey_.empty() && (devices.findOutput(viewKey_) != nullptr || config.outputs.count(viewKey_) != 0);
    const auto& outputKey = viewKnown ? viewKey_ : activeKey;
    if (viewedKey_ != outputKey) noiseMenuOpen_ = false;
    viewedKey_ = outputKey;
    viewingActive_ = viewedKey_ == activeKey;
    const AudioEndpoint* endpoint = devices.findOutput(viewedKey_);
    const auto saved = config.outputs.find(viewedKey_);
    const OutputProfile profile =
        saved != config.outputs.end() ? saved->second : firstProfile(viewedKey_, endpoint != nullptr ? endpoint->name : "");
    const std::string outputName =
        viewedKey_.empty() ? std::string(t.loading)
                           : outputDisplayName(viewedKey_, endpoint != nullptr ? endpoint->name : profile.name, t);
    // 今の出口は今かかっている値、ほかの出口は覚えている値を出す
    bool echo = profile.echo;
    bool gain = profile.autoGain;
    NoiseMode mode = profile.noiseMode();
    bool known = true;
    bool nsParamsKnown = true;
    bool steadyParamsKnown = true;
    baseVad_ = profile.nsVad;
    baseGrace_ = profile.nsGrace;
    baseSteadyDb_ = profile.steadyDb;
    if (viewingActive_) {
        known = state.echoKnown && state.nsKnown;
        echo = state.echo;
        gain = !state.gainKnown || state.gain;  // 設定がまだ無い（Frame を再起動していない）間は Valve の = オン
        // 一定の雑音を消すの設定がまだ無い（Frame を再起動していない）ときは、Valve のノイズ除去だけで決める
        mode = state.noiseMode();
        const NsParams& p = state.nsParams;
        nsParamsKnown = p.nodeKnown && p.vadKnown && p.graceKnown;
        if (nsParamsKnown) {
            baseVad_ = p.vad;
            baseGrace_ = p.grace;
        }
        const SteadyParams& sp = state.steadyParams;
        steadyParamsKnown = sp.nodeKnown && sp.dbKnown;
        if (steadyParamsKnown) baseSteadyDb_ = sp.db;
    }
    // 自動音量調整はエコー除去の中にあるので、エコー除去がオフの間は押せない
    const bool gainEnabled = known && echo && (!viewingActive_ || state.gainKnown);

    drawSelectors(ui, t, config, model);
    frame_ui::drawCard(ui, kSettingsCard);
    const bool external = !devices.defaultInputKey.empty() && !isBuiltinMic(devices.defaultInputKey);
    if (external || config.tab != PanelTab::Fine) noiseMenuOpen_ = false;
    const std::vector<Rect> tabs = frame_ui::drawSegmented(ui, kTabsRect, {t.tabQuick, t.fineTune},
                                                           config.tab == PanelTab::Quick ? 0 : 1, !external);
    addButton({PanelAction::TabQuick}, tabs[0]);
    addButton({PanelAction::TabFine}, tabs[1]);
    if (external) {
        drawExternal(ui, t, model, echo, gain, mode, outputName);
    } else if (config.tab == PanelTab::Quick) {
        drawQuick(ui, t, config, model, echo, gain, mode, known, outputName);
    } else {
        drawFine(ui, t, model, echo, gain, gainEnabled, mode, known, nsParamsKnown, steadyParamsKnown);
    }
    drawPipeline(ui, t, state, external);
    drawVoice(ui, t, model.voice, model.recordWaiting);
    if (noiseMenuOpen_) drawNoiseModeMenu(ui, t, state, mode, known);
}

void MicPanel::drawQuick(const frame_ui::Canvas& ui, const UiText& t, const Config& config, const PanelModel& model,
                         bool echo, bool gain, NoiseMode mode, bool known, const std::string& outputName) {
    const bool ns = mode != NoiseMode::Off;  // プリセットはどちらもノイズ除去オフ（Valve のも、一定の雑音を消すも使わない）
    cairo_t* cr = ui.cr;
    const std::string heading = format1(t.listeningFormat, outputName);
    ui.text(kInnerX, frame_ui::centerBaseline(262, 26, 18), ui.ellipsize(heading, 18, kInnerW, true), 18, rgb(kText), true);

    // プリセット（ユーザーと決めたもの）: イヤホン = エコー除去オフ・ノイズ除去オフ、スピーカー = エコー除去オン（自動音量調整オン）・
    // ノイズ除去オフ。一致はこれだけで見る（バーの値はノイズ除去がオフなら効かない。一定の雑音を消すがオンなら、どちらとも一致しない。
    // 自動音量調整はエコー除去がオフなら効かないので、イヤホンでは見ない）
    bool matches[2] = {known && !echo && !ns, known && echo && gain && !ns};
    // プリセットを書き込んでいる間は、押したカードを選択中の見た目で保つ（途中の値で選択が外れない）
    if (viewingActive_ && presetHold_ != PanelAction::None && now_ <= presetHoldUntil_) {
        matches[0] = presetHold_ == PanelAction::Earphone;
        matches[1] = presetHold_ == PanelAction::Speaker;
    }
    for (int i = 0; i < 2; ++i) {
        const Rect r {kInnerX, 296.0 + i * 106, kInnerW, 96};
        const bool selected = matches[i];
        const int l = look(r);
        const Color fill = selected ? (l == 2 ? kAccentPressed : (l == 1 ? kAccentHover : kAccent))
                                    : (l == 2 ? kControlDown : (l == 1 ? kControlHover : kControl));
        fillRounded(cr, r, 16, fill);
        strokeRounded(cr, r, 16, selected ? fill : (l == 2 ? kAccent : kBorder), 2);
        const Color fg = selected ? kOnAccent : kText;
        const double cy = r.y + r.h / 2;
        drawOutputIcon(cr, i == 1, r.x + 20, cy - 22, 44, fg, 3);

        // 右に「押すと何になるか」の札 2 つ（縦に並べる）
        const std::string tags[2] = {i == 0 ? t.chipEchoOff : t.chipEchoOn, t.chipNsOff};
        double tagW = 0;
        for (const std::string& tag : tags) tagW = std::max(tagW, ui.measure(tag, 13, true) + 22);
        const double tagX = r.right() - 16 - tagW;
        for (int c = 0; c < 2; ++c) {
            const Rect tag {tagX, cy - 27 + c * 30, tagW, 24};
            fillRounded(cr, tag, 12, selected ? kOnAccent : kBg);
            if (!selected) strokeRounded(cr, tag, 12, kBorder, 2);
            const bool centerLabel = c == 1 && config.language == Language::Sc;
            const double labelX = centerLabel ? tag.x + (tag.w - ui.measure(tags[c], 13, true)) / 2 : tag.x + 11;
            ui.text(labelX, frame_ui::centerBaseline(tag.y, tag.h, 13), tags[c], 13,
                    rgb(selected ? kAccentText : kText), true);
        }

        // 真ん中: 名前（選択中は前に ✓ の丸）と、何のためか。
        // 何のためかが 15px の 1 行に入らない言語（フランス語・スペイン語・イタリア語）は、長さをそろえた 14px の 2 行にして、名前を 8px 上げる
        double tx = r.x + 80;
        const double textRight = tagX - 14;
        const std::string effect = i == 0 ? t.earphoneHint : t.speakerHint;
        const double effectW = textRight - r.x - 80;
        const bool effectWraps = ui.measure(effect, 15) > effectW;
        const double titleBaseline = effectWraps ? cy - 14 : cy - 6;
        if (selected) {
            fillCircle(cr, tx + 11, titleBaseline - 7, 11, kOnAccent);
            frame_ui::drawCheck(cr, tx + 11, titleBaseline - 7, 14, frame_ui::kAccent);
            tx += 30;
        }
        const std::string title = i == 0 ? t.earphoneCard : t.speakerCard;
        const double titleSize = ui.fit(title, 22, 16, textRight - tx, true);
        ui.text(tx, titleBaseline, ui.ellipsize(title, titleSize, textRight - tx, true), titleSize, rgb(fg), true);
        const Color effectColor = selected ? kOnAccentSoft : kTextMuted;
        if (effectWraps) {
            drawLines(ui, r.x + 80, cy + 13, 18, wrapBalanced(ui, effect, 14, false, effectW), 14, effectColor);
        } else {
            ui.text(r.x + 80, cy + 23, effect, 15, rgb(effectColor));
        }
        addButton({i == 0 ? PanelAction::Earphone : PanelAction::Speaker}, r);
    }

    // カードの下: 自動で切り替えた直後は知らせ（元に戻す）、ふだんは説明
    if (model.switchNotice && model.switchKey == viewedKey_ && viewingActive_) {
        const Rect box {kInnerX, 502, kInnerW, 56};
        strokeRounded(cr, box, 14, kAccent, 2);
        drawPolyline(cr, box.x + 14, box.y + 18, 20, 24, kAccent, 2.2, {4, 8, 17, 8, 14, 5, NAN, NAN, 20, 16, 7, 16, 10, 19});
        const double buttonW = std::max(96.0, ui.measure(t.undo, frame_ui::kControlSize, true) + 32);
        const Rect undo {box.right() - 6 - buttonW, box.y + 6, buttonW, 44};
        addButton({PanelAction::UndoSwitch}, frame_ui::drawButton(ui, undo, t.undo));
        const double textX = box.x + 14 + 20 + 10;
        const std::vector<std::string> lines =
            wrapText(ui, format1(t.switchedFormat, outputName), 14, false, undo.x - 10 - textX, 2);
        drawLines(ui, textX, box.y + 28 - (static_cast<double>(lines.size()) - 1) * 9.5 + 5, 19, lines, 14, kText);
    } else {
        std::string note = (matches[0] || matches[1] || !known) ? format1(t.quickNoteFormat, outputName) : t.quickCustom;
        if (viewingActive_ && model.noiseSwitching) note = t.noiseSwitching;
        else if (viewingActive_ && model.state.noiseRoute == NoiseRoute::Deferred) note = t.noiseDeferred;
        drawLines(ui, kInnerX, 510 + 15, 20, wrapText(ui, note, 14, false, kInnerW, 2), 14, kTextMuted);
    }
}

void MicPanel::drawSlider(const frame_ui::Canvas& ui, double top, PanelAction action, double min, double max, double value,
                          const std::string& title, const std::string& hint, const std::string& valueText, bool active,
                          bool known) {
    cairo_t* cr = ui.cr;
    const double trackX0 = kInnerX + kSliderLabelW + 2 + 14 + 12;
    const double trackX1 = kInnerRight - 70 - 14 - 12;
    const double cy = top + 24;
    const double titleSize = ui.fit(title, 17, 13, kSliderLabelW, true);
    ui.text(kInnerX, top + 21, title, titleSize, rgb(kText), true);
    // 説明は 12px（入らなければ 11px まで縮める）の 1 行。11px でも入らない言語は 11px の 2 行にする（下の行・標準の説明とは離れる）
    const double hintSize = ui.fit(hint, 12, 11, kSliderLabelW);
    if (ui.measure(hint, hintSize) <= kSliderLabelW) {
        ui.text(kInnerX, top + 40, hint, hintSize, rgb(kTextMuted));
    } else {
        drawLines(ui, kInnerX, top + 37, 13, wrapText(ui, hint, 11, false, kSliderLabelW, 2), 11, kTextMuted);
    }

    // 溝・今の値までの塗り・つまみ
    fillRounded(cr, {trackX0, cy - 3, trackX1 - trackX0, 6}, 3, kDivider);
    const double fraction = known ? std::clamp((value - min) / (max - min), 0.0, 1.0) : 0.0;
    const double thumbX = trackX0 + (trackX1 - trackX0) * fraction;
    const Color fill = active ? kAccent : kTextMuted;
    if (known && thumbX > trackX0 + 1) fillRounded(cr, {trackX0, cy - 3, thumbX - trackX0, 6}, 3, fill);
    if (known) {
        const bool dragged = dragAction_ == action;
        const int l = look({trackX0 - 12, top, trackX1 - trackX0 + 24, 48});
        const double r = dragged ? 14 : (l > 0 ? 13 : 12);
        if (dragged && active) {
            setColor(cr, kAccent, 0.3);
            cairo_new_sub_path(cr);
            cairo_arc(cr, thumbX, cy, r + 6, 0, 2 * M_PI);
            cairo_fill(cr);
        }
        fillCircle(cr, thumbX, cy, r + 2, kCard);  // 塗りと見分けるための縁
        fillCircle(cr, thumbX, cy, r, active ? kText : kTextMuted);
    }
    tracks_.push_back({action, trackX0, trackX1, min, max, cy});
    if (known) addButton({action}, {trackX0 - 12, top, trackX1 - trackX0 + 24, 48});
    ui.text(kInnerRight, frame_ui::centerBaseline(top, 48, 20), known ? valueText : std::string("--"), 20,
            rgb(active ? kText : kTextMuted), true, true);
}

void MicPanel::drawFine(const frame_ui::Canvas& ui, const UiText& t, const PanelModel& model, bool echo, bool gain,
                        bool gainEnabled, NoiseMode mode, bool known, bool nsParamsKnown, bool steadyParamsKnown) {
    const MicState& state = model.state;

    // エコー除去のオン / オフと、その右に自動音量調整のオン / オフ。下に、自動音量調整がエコー除去の中にある説明
    {
        const double top = 252;
        const double titleRoom = kFineToggleX - kInnerX - 8;
        const auto titleLines = wrapBalanced(ui, t.rowEcho, kFineLabelSize, true, titleRoom);
        const double titleBaseline = frame_ui::centerBaseline(top, 56, kFineLabelSize) - (titleLines.size() > 1 ? 10 : 0);
        drawLines(ui, kInnerX, titleBaseline, 20, titleLines, kFineLabelSize, kText, true);
        const std::vector<Rect> hits =
            frame_ui::drawSegmented(ui, {kFineToggleX, top, kFineToggleW, 56}, {t.on, t.off}, known ? (echo ? 0 : 1) : -1);
        addButton({PanelAction::EchoOn}, hits[0]);
        addButton({PanelAction::EchoOff}, hits[1]);

        // 自動音量調整（Valve のエコー除去の中の AGC）。見出しは 17px（14px まで縮める）の 1 行、入らなければ 15px の 2 行
        const Rect gainRect {kInnerRight - kFineToggleW, top, kFineToggleW, 56};
        const double gainX = kFineToggleX + kFineToggleW + 14;
        const double gainRoom = gainRect.x - 10 - gainX;
        const Color gainColor = gainEnabled ? kText : kTextMuted;
        const double gainSize = ui.fit(t.rowGain, kFineLabelSize, 14, gainRoom, true);
        if (ui.measure(t.rowGain, gainSize, true) <= gainRoom) {
            ui.text(gainX, frame_ui::centerBaseline(top, 56, gainSize), t.rowGain, gainSize, rgb(gainColor), true);
        } else {
            const std::vector<std::string> lines = wrapBalanced(ui, t.rowGain, 15, true, gainRoom);
            drawLines(ui, gainX, frame_ui::centerBaseline(top, 56, 15) - 9, 18, lines, 15, gainColor, true);
        }
        // エコー除去がオフの間は自動音量調整もかかっていないので、覚えている値ではなくオフを出す
        const std::vector<Rect> gainHits =
            frame_ui::drawSegmented(ui, gainRect, {t.on, t.off}, known ? (echo && gain ? 0 : 1) : -1, gainEnabled);
        addButton({PanelAction::GainOn}, gainHits[0]);
        addButton({PanelAction::GainOff}, gainHits[1]);

        // 使えない理由は一番下の行に出す（この行には場所が無い）
        if (viewingActive_ && state.loaded) {
            if (state.gainMissing) {
                gainNote_ = t.gainNeedsReboot;
            } else if (state.gainKnown && !state.gain && state.echoKnown && state.echo && !state.ownEchoKnown) {
                gainNote_ = t.gainStopped;  // 自動音量調整なしの方が動いていないので、Valve の（自動音量調整あり）のまま
                gainNoteDanger_ = true;
            }
        }
        const double hintSize = ui.fit(t.gainHint, 12, 10, kInnerW);
        ui.text(kInnerX, top + 56 + 15, ui.ellipsize(t.gainHint, hintSize, kInnerW), hintSize, rgb(kTextMuted));
    }

    // Noise filter title, availability and selector.
    // 一定の雑音を消すは、設定がまだ無い（入れたあと Frame を再起動していない）間は押せない
    const bool steadyDisabled = state.steadyMissing;
    const bool advancedDisabled = !state.hasNoiseSelector;
    const NoiseSchema fftV3Schema = state.noiseSchemaFor(NoiseMode::FftV3);
    const bool pluginStopped = viewingActive_ && state.loaded &&
        (checksNoiseRoute(mode) ? state.noiseRoute == NoiseRoute::Unavailable
                                : isFft(mode) && !state.steadyParams.nodeKnown);
    {
        const double headTop = 330;
        const double headH = kNoiseSelect.y - headTop - 8;
        const double titleSize = ui.fit(t.rowNs, kFineLabelSize, 15, kInnerW * 0.45, true);
        const double titleW =
            ui.text(kInnerX, frame_ui::centerBaseline(headTop, headH, titleSize), t.rowNs, titleSize, rgb(kText), true);
        std::string note;
        Color noteColor = kTextMuted;
        if (steadyDisabled || (state.loaded && advancedDisabled)) {
            note = t.steadyNeedsReboot;
            noteColor = kTextSoft;
        } else if (viewingActive_ && model.noiseSwitching) {
            note = t.noiseSwitching;
            noteColor = kTextSoft;
        } else if (viewingActive_ && state.noiseRoute == NoiseRoute::Deferred) {
            note = t.noiseDeferred;
            noteColor = kTextSoft;
        } else if (pluginStopped) {
            note = t.steadyStopped;
            noteColor = kDangerText;
        } else if (viewingActive_ && checksNoiseRoute(mode) && state.noiseRoute == NoiseRoute::Unfiltered) {
            note = mode == NoiseMode::XiphRnn ? t.xiphRouteFailed : t.steadyStopped;
            noteColor = kDangerText;
        } else if (noiseMenuOpen_ && fftV3Schema != NoiseSchema::Supported) {
            note = fftV3Schema == NoiseSchema::Outdated ? t.steadyNeedsReboot : t.loading;
        } else if (mode == NoiseMode::Valve) {
            note = t.nsHint;
        }
        if (!note.empty()) {
            const double room = kInnerW - titleW - 16;
            const double size = ui.fit(note, 14, 11, room);
            const std::string shown = ui.ellipsize(note, size, room);
            cairo_set_font_face(ui.cr, ui.regular);
            cairo_set_font_size(ui.cr, size);
            cairo_text_extents_t ink;
            cairo_text_extents(ui.cr, shown.c_str(), &ink);
            // Center the text using its ink bounds, including descenders.
            const double baseline = headTop + (headH - ink.height) / 2 - ink.y_bearing;
            ui.text(kInnerRight, baseline, shown, size, rgb(noteColor), false, true);
        }
    }
    drawSelect(ui, kNoiseSelect, known ? noiseModeLabel(mode, t) : t.loading, look(kNoiseSelect), noiseMenuOpen_);
    addButton({PanelAction::NoiseModeMenu}, kNoiseSelect);
    if (noiseMenuOpen_) return;

    if (mode == NoiseMode::XiphRnn) {
        drawLines(ui, kInnerX, 445, 22, wrapText(ui, t.xiphDescription, 16, false, kInnerW, 2), 16, kTextSoft);
        return;
    }
    if (isFft(mode)) {
        // 一定の雑音を消す: 消す強さのバー 1 本と、何を残して何を下げるかの説明
        const double db = displayedSteadyDb();
        char text[32];
        std::snprintf(text, sizeof(text), "%.0f dB", db);
        drawSlider(ui, 416, PanelAction::SteadySlider, kSteadyDbMin, kSteadyDbMax, db, t.steadyDb, t.steadyDbHint, text, true,
                   steadyParamsKnown);
        const char* description = t.fftLegacyNote;
        if (mode == NoiseMode::FftV2) {
            description = t.fftV2Note;
        } else if (mode == NoiseMode::FftV3) {
            description = t.fftExperimentalNote;
        }
        drawLines(ui, kInnerX, 470 + 15, 20, wrapText(ui, description, 14, false, kInnerW, 2), 14, kTextSoft);

        // 標準に戻す（20 dB）と、標準の値の説明
        const double resetW = std::clamp(ui.measure(t.nsReset, frame_ui::kControlSize, true) + 40, 158.0, 240.0);
        const Rect reset {kInnerRight - resetW, 514, resetW, 44};
        const double noteSize = ui.fit(t.steadyDefaultNote, 14, 11, reset.x - kInnerX - 12);
        ui.text(kInnerX, frame_ui::centerBaseline(reset.y, reset.h, noteSize), t.steadyDefaultNote, noteSize, rgb(kTextMuted));
        addButton({PanelAction::SteadyReset},
                  frame_ui::drawButton(ui, reset, t.nsReset, frame_ui::ButtonKind::Normal, steadyParamsKnown));
        return;
    }

    // Valve のノイズ除去の強さのバー 2 本。オフの間は効かないので、塗りとつまみを灰色にして説明を替える（押せるまま）
    const bool ns = mode == NoiseMode::Valve;
    double vad = 0.0;
    double grace = 0.0;
    displayedNsValues(vad, grace);
    char vadText[32];
    std::snprintf(vadText, sizeof(vadText), "%.0f%%", vad);
    char graceText[32];
    std::snprintf(graceText, sizeof(graceText), "%.0fms", grace);
    drawSlider(ui, 416, PanelAction::NsVadSlider, kNsVadMin, kNsVadMax, vad, t.nsVad, ns ? t.nsVadHint : t.nsInactive,
               vadText, ns, nsParamsKnown);
    drawSlider(ui, 466, PanelAction::NsGraceSlider, kNsGraceMin, kNsGraceMax, grace, t.nsGrace, t.nsGraceHint, graceText, ns,
               nsParamsKnown);

    // 標準に戻す（SteamOS の既定 23% / 500ms）と、標準の値の説明
    // ボタンは幅 158。文字が入らない言語（スペイン語など）だけ、入る幅（240 まで）に広げる
    const double resetW = std::clamp(ui.measure(t.nsReset, frame_ui::kControlSize, true) + 40, 158.0, 240.0);
    const Rect reset {kInnerRight - resetW, 514, resetW, 44};
    const double noteSize = ui.fit(t.nsDefaultNote, 14, 11, reset.x - kInnerX - 12);
    ui.text(kInnerX, frame_ui::centerBaseline(reset.y, reset.h, noteSize), t.nsDefaultNote, noteSize, rgb(kTextMuted));
    addButton({PanelAction::NsReset}, frame_ui::drawButton(ui, reset, t.nsReset, frame_ui::ButtonKind::Normal, nsParamsKnown));
}

void MicPanel::drawExternal(const frame_ui::Canvas& ui, const UiText& t, const PanelModel& model, bool echo, bool gain,
                            NoiseMode mode, const std::string& outputName) {
    const AudioDevices& devices = model.state.devices;
    const AudioEndpoint* input = devices.findInput(devices.defaultInputKey);
    const std::string micName = format1(t.micOfFormat, input != nullptr ? input->name : devices.defaultInputKey);
    const std::string now = format1(t.externalNowFormat, micName);
    const double size = ui.fit(now, 21, 16, kInnerW, true);
    ui.text(kInnerX, 268 + 23, ui.ellipsize(now, size, kInnerW, true), size, rgb(kText), true);
    drawLines(ui, kInnerX, 306 + 19, 26, wrapText(ui, t.externalExplain, 16, false, kInnerW, 3), 16, kTextSoft);
    drawLines(ui, kInnerX, 392 + 15, 21,
              wrapText(ui, format2(t.externalSavedFormat, outputName, summaryText(echo, gain, mode, t)), 14, false, kInnerW, 2), 14,
              kTextMuted);
    // 内蔵マイクに戻す（内蔵マイクが一覧にあるときだけ押せる）
    bool builtinAvailable = false;
    for (const AudioEndpoint& e : devices.inputs) builtinAvailable |= isBuiltinMic(e.key);
    const Rect button {kInnerX, 452, std::max(300.0, ui.measure(t.useBuiltinMic, frame_ui::kControlSize, true) + 48), 56};
    addButton({PanelAction::UseBuiltinMic},
              frame_ui::drawButton(ui, button, t.useBuiltinMic, frame_ui::ButtonKind::Normal, builtinAvailable));
}

void MicPanel::drawPipeline(const frame_ui::Canvas& ui, const UiText& t, const MicState& state, bool external) {
    cairo_t* cr = ui.cr;
    const Rect box = kPipelineRect;
    fillRounded(cr, box, 14, kInset);
    const double labelBaseline = box.y + 6 + 13;
    const double labelW = ui.text(box.x + 14, labelBaseline, t.rowChain, 13, rgb(kTextMuted), true);
    std::string note;
    if (!state.loaded) {
        note = t.loading;
    } else if (!state.linksKnown) {
        note = t.chainUnknown;
    } else if (!state.inUse && !external) {
        note = t.chainIdle;
    }
    if (!note.empty()) {
        const double room = box.w - 28 - labelW - 16;
        const double size = ui.fit(note, 13, 11, room);
        ui.text(box.right() - 14, labelBaseline, ui.ellipsize(note, size, room), size, rgb(kTextMuted), false, true);
    }

    // 5 つの段: マイク ─ 音質補正 ─ エコー除去 ─ ノイズ除去 ─ アプリへ。通っている段だけピンク。
    // ノイズ除去の段は、Valve のノイズ除去と一定の雑音を消すの通っている方（両方通っていれば 2 つ並べて 6 段。
    // どちらも通っていなければ、選んでいる種類の名前を点線で）。
    // 自動音量調整はエコー除去の中にあるので、左右（通る順）には並べず、エコー除去の段の真下に小さな札で出す
    // （Valve のエコー除去が通っていればピンク）
    std::string micLabel = t.stageMic;
    if (external) {
        const AudioEndpoint* input = state.devices.findInput(state.devices.defaultInputKey);
        micLabel = shortDeviceName(input != nullptr ? input->name : state.devices.defaultInputKey);
    }
    const bool ends = external || state.linksKnown;
    bool eqOn = false;
    bool echoOn = false;
    bool gainOn = false;
    bool nsOn = false;
    bool steadyOn = false;
    NoiseMode chainNoiseMode = state.noiseMode();
    if (!external) {
        for (const ChainStage& stage : state.chain) {
            if (stage.kind == ChainStage::Kind::Eq) eqOn = true;
            if (stage.kind == ChainStage::Kind::EchoCancel) {
                echoOn = true;
                gainOn = stage.name != kOwnEchoStagePrefix;
            }
            if (stage.kind == ChainStage::Kind::NoiseSuppression) nsOn = true;
            if (stage.kind == ChainStage::Kind::SteadyNoise) {
                if (stage.name == "frame_mic_live_noise") {
                    chainNoiseMode = state.activeLiveNoise.value_or(NoiseMode::Off);
                    nsOn = chainNoiseMode == NoiseMode::Valve;
                    steadyOn = isFft(chainNoiseMode) || chainNoiseMode == NoiseMode::XiphRnn;
                    continue;
                }
                chainNoiseMode = customNoiseStageMode(stage.name);
                steadyOn = !checksNoiseRoute(chainNoiseMode) || state.noiseRoute == NoiseRoute::Deferred ||
                           (state.noiseMode() == chainNoiseMode && state.noiseRoute == NoiseRoute::Active);
            }
        }
    }
    constexpr int echoIndex = 2;
    std::vector<std::string> labels = {micLabel, t.stageEq, t.stageEcho};
    std::vector<bool> active = {ends, eqOn, echoOn};
    const bool steadyChosen = isFft(chainNoiseMode) || chainNoiseMode == NoiseMode::XiphRnn;
    if (nsOn || (!steadyOn && !steadyChosen)) {
        labels.push_back(t.stageNs);
        active.push_back(nsOn);
    }
    if (steadyOn || (!nsOn && steadyChosen)) {
        labels.push_back(chainNoiseMode == NoiseMode::FftLegacy ? t.stageSteady : noiseModeLabel(chainNoiseMode, t));
        active.push_back(steadyOn);
    }
    labels.push_back(t.stageOut);
    active.push_back(ends);
    const int count = static_cast<int>(labels.size());
    const double inner = box.w - 28;
    const double minWire = 6;
    double size = 15;
    double chipSize = 12;
    double chipW = 0;
    std::vector<double> widths(labels.size(), 0.0);   // 段の幅
    std::vector<double> columns(labels.size(), 0.0);  // 段が占める幅（エコー除去は、下の札と広い方）
    double total = 0;
    for (; size >= 11; size -= 1) {
        chipSize = size - 3;
        chipW = ui.measure(t.rowGain, chipSize, gainOn) + 16;
        total = 0;
        for (int i = 0; i < count; ++i) {
            widths[i] = ui.measure(labels[i], size, active[i]) + 24;
            columns[i] = i == echoIndex ? std::max(widths[i], chipW) : widths[i];
            total += columns[i];
        }
        if (total + (count - 1) * minWire <= inner) break;
    }
    const double wire = std::max(minWire, (inner - total) / (count - 1));
    const double nodeH = 28;
    const double chipH = 18;
    const double top = box.y + 26;
    const double cy = top + nodeH / 2;
    double x = box.x + 14;
    for (int i = 0; i < count; ++i) {
        const Rect node {x + (columns[i] - widths[i]) / 2, top, widths[i], nodeH};
        if (active[i]) {
            fillRounded(cr, node, nodeH / 2, kAccentTint);
            strokeRounded(cr, node, nodeH / 2, kAccent, 2);
        } else {
            strokeRounded(cr, node, nodeH / 2, kBorder, 2, true);
        }
        ui.text(node.x + 12, frame_ui::centerBaseline(node.y, node.h, size), labels[i], size,
                rgb(active[i] ? kText : kTextMuted), active[i]);
        if (i == echoIndex) {
            // 段の下から短い縦の線でつなぐ
            const Rect chip {x + (columns[i] - chipW) / 2, node.bottom() + 4, chipW, chipH};
            setColor(cr, gainOn ? kAccent : kBorder);
            cairo_set_line_width(cr, 2);
            cairo_move_to(cr, node.x + node.w / 2, node.bottom());
            cairo_line_to(cr, node.x + node.w / 2, chip.y);
            cairo_stroke(cr);
            if (gainOn) {
                fillRounded(cr, chip, chipH / 2, kAccentTint);
                strokeRounded(cr, chip, chipH / 2, kAccent, 1.5);
            } else {
                strokeRounded(cr, chip, chipH / 2, kBorder, 1.5, true);
            }
            ui.text(chip.x + 8, frame_ui::centerBaseline(chip.y, chip.h, chipSize), t.rowGain, chipSize,
                    rgb(gainOn ? kText : kTextMuted), gainOn);
        }
        x += columns[i];
        if (i == count - 1) break;
        // 段と段の線: 両側が通っていればピンクの実線、ほかは点線
        const bool on = active[i] && active[i + 1];
        setColor(cr, on ? kAccent : kBorder);
        cairo_set_line_width(cr, 3);
        if (!on) {
            const double dash[] = {6, 5};
            cairo_set_dash(cr, dash, 2, 0);
        }
        cairo_move_to(cr, node.right(), cy);
        cairo_line_to(cr, x + wire + (columns[i + 1] - widths[i + 1]) / 2, cy);
        cairo_stroke(cr);
        cairo_set_dash(cr, nullptr, 0, 0);
        x += wire;
    }
}

void MicPanel::drawVoice(const frame_ui::Canvas& ui, const UiText& t, const VoiceView& voice, bool recordWaiting) {
    cairo_t* cr = ui.cr;
    const Rect card = kVoiceCard;
    frame_ui::drawCard(ui, card);
    const double x = card.x + frame_ui::kCardPadX;
    const double right = card.right() - frame_ui::kCardPadX;
    // 録音のボタンは幅 150。「録音」「停止」が 21px で入らない言語だけ、入る幅（200 まで）に広げる（録音中も同じ幅）
    const double recordW = std::clamp(std::max(ui.measure(t.record, 21, true), ui.measure(t.stop, 21, true)) + 60, 150.0, 200.0);
    const Rect record {right - recordW, 110, recordW, 56};
    ui.text(x, frame_ui::centerBaseline(110, 32, frame_ui::kCardTitleSize), t.voiceTitle,
            ui.fit(t.voiceTitle, frame_ui::kCardTitleSize, 16, record.x - x - 12, true), rgb(kText), true);
    const double hintSize = ui.fit(t.voiceHint, 14, 11, record.x - x - 12);
    ui.text(x, 142 + 15, ui.ellipsize(t.voiceHint, hintSize, record.x - x - 12), hintSize, rgb(kTextMuted));

    // 録音のボタン: 待機中は赤い枠に「● 録音」、録音中は赤い塗りに「■ 停止」
    if (recordWaiting && !voice.recording) {
        const Rect recordHit = frame_ui::drawButton(ui, record, t.loading, frame_ui::ButtonKind::Danger);
        addButton({PanelAction::Record, 0, "start"}, recordHit);
    } else {
        const Rect recordHit = frame_ui::drawButton(ui, record, "", voice.recording ? frame_ui::ButtonKind::DangerArmed
                                                                                 : frame_ui::ButtonKind::Danger);
        const std::string label = voice.recording ? t.stop : t.record;
        const double size = ui.fit(label, 21, 14, record.w - 60, true);
        const double w = 16 + 8 + ui.measure(label, size, true);
        const double bx = record.x + (record.w - w) / 2;
        const double cy = record.y + record.h / 2;
        if (voice.recording) {
            drawStopIcon(cr, bx + 8, cy, 14, kOnAccent);
        } else {
            fillCircle(cr, bx + 8, cy, 8, kDanger);
        }
        ui.text(bx + 24, frame_ui::centerBaseline(record.y, record.h, size), label, size,
                rgb(voice.recording ? kOnAccent : kText), true);
        addButton({PanelAction::Record, 0, voice.recording ? "stop" : "start"}, recordHit);
    }

    // 録音のボタンの下の行: 録音中は「● 録音中」・経過と残り・ピークのメーター、失敗は赤、ほかは説明
    const bool hasNotice = voice.error != VoiceError::None || !voice.exportedDirectory.empty();
    const double lineTop = voice.recording && hasNotice ? 168 : 180;
    const double lineH = 28;
    const double lineBaseline = frame_ui::centerBaseline(lineTop, lineH, 14);
    if (voice.recording) {
        fillCircle(cr, x + 6, lineTop + lineH / 2, 6, kDanger);
        double cursor = x + 18 + ui.text(x + 18, lineBaseline, t.recording, 15, rgb(kDangerText), true);
        char elapsed[64];
        std::snprintf(elapsed, sizeof(elapsed), t.elapsedFormat, voice.recordSec,
                      std::max(0.0, kVoiceMaxSec - voice.recordSec));
        cursor += 12;
        cursor += ui.text(cursor, lineBaseline, elapsed, 14, rgb(kText));
        char level[32];
        std::snprintf(level, sizeof(level), "%.1f dBFS", std::max(-60.0f, voice.levelDb));
        const double levelW = ui.measure("-60.0 dBFS", 14);
        ui.text(right, lineBaseline, level, 14, rgb(kText), false, true);
        const double barX = cursor + 14;
        const double barW = right - levelW - 12 - barX;
        if (barW > 30) {
            const Rect bar {barX, lineTop + lineH / 2 - 7, barW, 14};
            fillRounded(cr, bar, 7, kBg);
            const double fraction = std::clamp((voice.levelDb + 60.0) / 60.0, 0.0, 1.0);
            if (fraction > 0) fillRounded(cr, {bar.x, bar.y, std::max(bar.h, bar.w * fraction), bar.h}, 7, kAccent);
            strokeRounded(cr, bar, 7, kBorder, 1.5);
        }
    }
    const double noticeBaseline = voice.recording ? 209 : lineBaseline;
    if (voice.error != VoiceError::None) {
        const std::string message = voice.error == VoiceError::Record ? t.errRecord :
                                    voice.error == VoiceError::Play ? t.errPlay : t.errExportWav;
        const double size = ui.fit(message, 15, 11, right - x, true);
        ui.text(x, noticeBaseline, ui.ellipsize(message, size, right - x, true), size, rgb(kDangerText), true);
    } else if (!voice.exportedDirectory.empty()) {
        drawWavSaved(ui, t, voice.exportedDirectory, x, noticeBaseline, right - x);
    } else if (!voice.recording) {
        char hint[256];
        std::snprintf(hint, sizeof(hint), t.voiceIdleFormat, static_cast<int>(kVoiceMaxSec), kVoiceHistory);
        const double size = ui.fit(hint, 14, 11, right - x);
        ui.text(x, lineBaseline, ui.ellipsize(hint, size, right - x), size, rgb(kTextMuted));
    }

    // 履歴（新しい順に 5 件まで）
    fillRounded(cr, {x, 216, right - x, 1}, 0, kDivider);
    if (voice.clips.empty()) ui.text(x, 226 + 40, t.noClips, 16, rgb(kTextMuted));
    const double deleteW = frame_ui::buttonWidth(ui, t.deleteRecording, 82);
    const double exportW = frame_ui::buttonWidth(ui, t.exportRecording, 82);
    for (size_t i = 0; i < voice.clips.size() && i < kVoiceHistory; ++i) {
        const VoiceClip& clip = *voice.clips[i];
        const double top = 226 + i * 84.0;
        const double cy = top + 36;
        const bool playing = voice.playing && voice.playingId == clip.id;
        const int index = static_cast<int>(i);
        const std::string clipKey = std::to_string(clip.id);
        // ▶ / ■ のボタン（丸）
        const Rect play {x, cy - 26, 52, 52};
        const int l = look(play);
        if (playing) {
            fillCircle(cr, play.x + 26, cy, 26, l == 2 ? kAccentPressed : (l == 1 ? kAccentHover : kAccent));
            drawStopIcon(cr, play.x + 26, cy, 14, kOnAccent);
        } else {
            if (l > 0) fillCircle(cr, play.x + 26, cy, 26, l == 2 ? kControlDown : kControlHover);
            setColor(cr, kBorder);
            cairo_set_line_width(cr, 2);
            cairo_new_sub_path(cr);
            cairo_arc(cr, play.x + 26, cy, 25, 0, 2 * M_PI);
            cairo_stroke(cr);
            drawPlayIcon(cr, play.x + 27, cy, 16, kText);
        }
        addButton({PanelAction::Play, index, clipKey}, play);

        // 録音番号と長さ（1 行目）、ノイズ除去を先頭にした設定（2 行目）。
        const double tx = play.right() + 14;
        const Rect deleteButton {right - deleteW, cy - 24, deleteW, 48};
        const Rect exportButton {deleteButton.x - 8 - exportW, cy - 24, exportW, 48};
        constexpr double gap = 14;
        const double textW = exportButton.x - tx - 2 * gap - kClipWaveW;
        char length[32];
        std::snprintf(length, sizeof(length), "%.1f %s", clip.seconds(), t.seconds);
        const double titleW = textW - ui.measure(length, 13) - 8;
        const std::string title = format1(t.clipTitleFormat, std::to_string(clip.number));
        const double titleSize = ui.fit(title, 18, 14, titleW, true);
        const double nameW = ui.text(tx, top + 31, ui.ellipsize(title, titleSize, titleW, true),
                                     titleSize, rgb(kText), true);
        ui.text(tx + nameW + 8, top + 31, length, 13, rgb(kTextMuted));
        std::string label = t.clipNoiseUnknown;
        if (clip.externalMic) {
            label = t.clipUnprocessed;
        } else if (clip.noiseKnown) {
            label = clipNoiseLabel(clip.noiseMode, t);
        } else if (clip.selectedNoiseMode) {
            label = format1(t.clipNoiseSelectedFormat, clipNoiseLabel(*clip.selectedNoiseMode, t));
        }
        double labelSize = ui.fit(label, 13, 11, textW);
        const auto appendDetail = [&](const std::string& detail, bool shrink = false) {
            if (detail.empty()) return;
            const std::string expanded = label + t.labelSeparator + detail;
            const double size = shrink ? ui.fit(expanded, labelSize, 11, textW) : labelSize;
            if (ui.measure(expanded, size) <= textW) {
                label = expanded;
                labelSize = size;
            }
        };
        if (clip.quickMode) appendDetail(t.tabQuick, true);
        if (clip.externalMic) {
            appendDetail(shortDeviceName(clip.micName));
        } else {
            if (clip.echoKnown) {
                appendDetail(clip.echo ? t.rowEcho : t.sumEchoOff, true);
                if (clip.echo) appendDetail(clip.gain ? t.rowGain : std::string(t.rowGain) + " " + t.off, true);
            }
            if (clip.outputKnown) appendDetail(clip.outputSpeaker ? t.speaker : shortDeviceName(clip.outputName));
        }
        ui.text(tx, top + 54, ui.ellipsize(label, labelSize, textW), labelSize, rgb(kTextSoft));

        // 波形（3px の棒を 2px おき）。再生中は再生済みの部分をピンクに
        const double waveX = tx + textW + gap;
        const double waveW = exportButton.x - gap - waveX;
        const int bars = std::max(1, static_cast<int>((waveW + 2) / 5));
        const double playedX = playing ? waveX + waveW * std::clamp(voice.playSec / std::max(0.01, clip.seconds()), 0.0, 1.0)
                                       : waveX;
        const int bins = static_cast<int>(clip.wave.size());
        for (int b = 0; b < bars && bins > 0; ++b) {
            float peak = 0.0f;
            for (int k = b * bins / bars; k < std::max(b * bins / bars + 1, (b + 1) * bins / bars) && k < bins; ++k) {
                peak = std::max(peak, clip.wave[k]);
            }
            const double bx = waveX + b * 5;
            const double amplitude = std::sqrt(std::clamp(static_cast<double>(peak), 0.0, 1.0));  // 小さい音も見えるように
            const double bh = std::max(6.0, amplitude * 44);
            fillRounded(cr, {bx, cy - bh / 2, 3, bh}, 1.5, playing && bx < playedX ? kAccent : kTextMuted);
        }
        addButton({PanelAction::ExportRecording, index, clipKey},
                  frame_ui::drawButton(ui, exportButton, t.exportRecording));
        addButton({PanelAction::DeleteRecording, index, clipKey},
                  frame_ui::drawButton(ui, deleteButton, t.deleteRecording, frame_ui::ButtonKind::Danger));
    }
}

// ============================================================================
// 更新
// ============================================================================

void MicPanel::drawUpdateBox(const frame_ui::Canvas& ui, const UiText& t, frame_ui::Lang lang, const Config& config,
                             const PanelModel& model, Rect box) {
    using frame_updater::UpdateState;
    const auto& update = model.update;
    cairo_t* cr = ui.cr;
    const frame_ui::Strings& s = frame_ui::strings(lang);
    const auto fill = [](const char* format, const std::string& arg) { return format1(format, arg); };

    /** 箱の右に並べるボタン 1 つ。 */
    struct BoxButton {
        PanelAction action;
        std::string label;
        frame_ui::ButtonKind kind;
        bool enabled;
    };
    std::string line;
    std::string hint = config.updateCheck ? t.updateAutoHint : t.updateOffHint;
    Color lineColor = kTextSoft;
    bool lineBold = false;
    Color edge = kInset;
    bool hasEdge = false;
    std::vector<BoxButton> buttons;
    const BoxButton checkNow {PanelAction::UpdateCheckNow, s.updateCheckNow, frame_ui::ButtonKind::Normal, !update.checking};
    switch (model.updateNeedsRestart ? UpdateState::Installed : update.state) {
        case UpdateState::Installing:
            line = fill(s.updateInstallingFormat, frame_ui::updateStepText(lang, update.step) + "…");
            hint = t.updateConfirmHint;  // 確認のときと同じ補足（終わったら起動し直す）
            break;
        case UpdateState::Installed:
            line = model.updateNeedsRestart ? t.updateNeedsRestart : fill(t.updateInstalledFormat, update.version);
            lineColor = kText;
            lineBold = true;
            edge = kAccent;
            hasEdge = true;
            hint = model.updateNeedsRestart ? "" : t.updateInstalledHint;
            break;
        case UpdateState::InstallFailed:
            line = std::string(s.updateInstallFailed) + " " + frame_ui::updateErrorText(lang, update.error);
            lineColor = kDangerText;
            lineBold = true;
            edge = kDanger;
            hasEdge = true;
            hint.clear();
            buttons.push_back({PanelAction::UpdateRetry, s.updateRetry, frame_ui::ButtonKind::Normal, true});
            buttons.push_back({PanelAction::UpdateDismiss, s.updateDismiss, frame_ui::ButtonKind::Normal, true});
            break;
        case UpdateState::Available:
            edge = kAccent;
            hasEdge = true;
            lineBold = true;
            if (update.installable && updateArmed_) {
                line = fill(s.updateConfirmFormat, update.latest);
                lineColor = kText;
                hint = t.updateConfirmHint;
                buttons.push_back({PanelAction::UpdateConfirmNo, s.updateConfirmNo, frame_ui::ButtonKind::Normal, true});
                buttons.push_back({PanelAction::UpdateConfirmYes, s.updateConfirmYes, frame_ui::ButtonKind::Primary, true});
            } else if (update.installable) {
                // 箱の幅に合わせて、ボタンは「更新する」だけ（新しい版はもう分かっているので「今すぐ確かめる」は出さない）
                line = fill(s.updateAvailableFormat, update.latest);
                lineColor = kAccentText;
                hint.clear();
                buttons.push_back({PanelAction::UpdateInstall, s.updateButton, frame_ui::ButtonKind::Primary, true});
            } else {
                line = fill(s.updateAvailableFormat, update.latest);
                lineColor = kAccentText;
                hint = s.updateManual;
                if (!update.url.empty()) hint += std::string("  ") + t.updateReleasePage + update.url;
                buttons.push_back(checkNow);
            }
            break;
        case UpdateState::UpToDate:
            line = update.checking ? s.updateChecking : fill(s.updateUpToDateFormat, update.current);
            buttons.push_back(checkNow);
            break;
        case UpdateState::CheckFailed:
            if (update.checking) {
                line = s.updateChecking;
            } else {
                line = std::string(s.updateCheckFailed) + " " + frame_ui::updateErrorText(lang, update.error);
                lineColor = kDangerText;
            }
            buttons.push_back(checkNow);
            break;
        case UpdateState::Unknown:
            line = update.checking ? s.updateChecking : fill(s.updateCurrentFormat, update.current);
            buttons.push_back(checkNow);
            break;
    }

    fillRounded(cr, box, 14, kInset);
    if (hasEdge) strokeRounded(cr, box, 14, edge, 2);
    // ボタンは右から（右の余白 18、間 10、縦は真ん中）
    double left = box.right() - 18;
    for (auto it = buttons.rbegin(); it != buttons.rend(); ++it) {
        const double w = std::max(110.0, ui.measure(it->label, frame_ui::kControlSize, true) + 40);
        left -= w;
        const Rect hit = frame_ui::drawButton(ui, {left, box.y + (box.h - 56) / 2, w, 56}, it->label, it->kind, it->enabled);
        addButton({it->action}, hit);
        left -= 10;
    }
    const double textX = box.x + 20;
    const double room = (buttons.empty() ? box.right() - 20 : left - 6) - textX;
    // 文は 2 行まで（補足が無ければ 4 行まで）折り返し、補足は箱の高さに入るだけ（3 行まで）出す
    const double lineSize = ui.fit(line, frame_ui::kControlSize, 15, room, lineBold);
    const double rowH = lineSize + 7;
    const double hintH = 19;
    const std::vector<std::string> lineRows = wrapText(ui, line, lineSize, lineBold, room, hint.empty() ? 4 : 2);
    const int hintRoom = static_cast<int>((box.h - 16 - lineRows.size() * rowH - 6) / hintH);
    const std::vector<std::string> hintRows =
        hint.empty() || hintRoom < 1 ? std::vector<std::string>() : wrapText(ui, hint, 14, false, room, std::min(3, hintRoom));
    const double blockH = lineRows.size() * rowH + (hintRows.empty() ? 0 : 6 + hintRows.size() * hintH);
    double y = box.y + (box.h - blockH) / 2;
    for (const std::string& row : lineRows) {
        ui.text(textX, y + lineSize, row, lineSize, rgb(lineColor), lineBold);
        y += rowH;
    }
    if (!hintRows.empty()) drawLines(ui, textX, y + 6 + 14, hintH, hintRows, 14, kTextMuted);
}

void MicPanel::drawUpdates(const frame_ui::Canvas& ui, const UiText& t, const Config& config, const PanelModel& model) {
    cairo_t* cr = ui.cr;
    const frame_ui::Lang lang = uiLang(config.language);
    frame_ui::drawCard(ui, kUpdateCard);
    const double x = kUpdateCard.x + frame_ui::kCardPadX;
    const double right = kUpdateCard.right() - frame_ui::kCardPadX;
    const double headingW = ui.text(x, frame_ui::centerBaseline(110, 32, frame_ui::kCardTitleSize),
                                    t.thisApp, frame_ui::kCardTitleSize, rgb(kText), true);
    constexpr double editionSize = 20;
    const std::string edition = ui.ellipsize(t.editionName, editionSize, right - x - headingW - 16, true);
    ui.text(right, frame_ui::centerBaseline(110, 32, editionSize), edition, editionSize, rgb(kTextSoft), true, true);

    // アイコン（サムネイルと同じ絵）・名前・版・説明
    paintAppIcon(cr, appIcon_, x, 156);
    const double infoX = x + 82;
    const double nameW = ui.text(infoX, 160 + 24, "Frame Mic Tuner", 22, rgb(kText), true);
    ui.text(infoX + nameW + 8, 160 + 24, model.update.current, 16, rgb(kTextMuted));
    const double descSize = ui.fit(t.thisAppDesc, 14, 11, right - infoX);
    ui.text(infoX, 194 + 15, ui.ellipsize(t.thisAppDesc, descSize, right - infoX), descSize, rgb(kTextMuted));

    drawUpdateBox(ui, t, lang, config, model, kUpdateBox);

    // 新しい版の確認（オン / オフ）
    // 見出しは 16px まで縮めて 1 行。それでも入らない言語（ドイツ語・フランス語・スペイン語・イタリア語）は、長さをそろえた 16px の 2 行
    const double labelRoom = kUpdateToggleX - x - 10;
    const double labelSize = ui.fit(t.rowUpdateCheck, 18, 16, labelRoom, true);
    if (ui.measure(t.rowUpdateCheck, labelSize, true) <= labelRoom) {
        ui.text(x, frame_ui::centerBaseline(380, 56, labelSize), t.rowUpdateCheck, labelSize, rgb(kText), true);
    } else {
        const std::vector<std::string> lines = wrapBalanced(ui, t.rowUpdateCheck, 16, true, labelRoom);
        drawLines(ui, x, frame_ui::centerBaseline(380, 56, 16) - 9.5, 19, lines, 16, kText, true);
    }
    const std::vector<Rect> toggle = frame_ui::drawSegmented(ui, {kUpdateToggleX, 380, 180, 56}, {t.on, t.off}, config.updateCheck ? 0 : 1);
    addButton({PanelAction::UpdateCheckOn}, toggle[0]);
    addButton({PanelAction::UpdateCheckOff}, toggle[1]);
    drawLines(ui, x, 446 + 15, 21, wrapText(ui, t.updateCheckNote, 14, false, right - x, 2), 14, kTextMuted);

    fillRounded(cr, {x, 508, right - x, 1}, 0, kDivider);
    ui.text(x, 526 + 15, t.helpTitle, 14, rgb(kTextMuted));
    ui.text(x, 548 + 15, std::string("github.com/") + kProjectRepository, 14, rgb(kTextSoft));
}

// ============================================================================
// 一番下の行
// ============================================================================

void MicPanel::drawFooter(const frame_ui::Canvas& ui, const UiText& t, const Config& config, const PanelModel& model) {
    const MicState& state = model.state;
    cairo_t* cr = ui.cr;
    const Rect r = kFooterRect;
    const double controlY = r.y + (frame_ui::kFooterRowH - frame_ui::kControlH) / 2;
    const double icon = 22;
    // 言語の絵は足の文字色。ドロップダウンはその右。frame-ui の drawFooter は 3 言語の切り替えなので、ここでは使わない。
    drawLanguageIcon(cr, r.x, controlY + (frame_ui::kControlH - icon) / 2, icon, kLabelSoft);
    const Rect drop {r.x + icon + 10, controlY, 220, frame_ui::kControlH};
    drawSelect(ui, drop, languageEndonym(config.language), look(drop), languageOpen_);
    addButton({PanelAction::LanguageMenu}, drop);

    const bool autoEnabled = state.autostart == Autostart::Enabled || state.autostart == Autostart::Disabled;
    const std::string quitLabel = quitArmed_ ? t.footerQuitConfirm : t.footerQuit;
    const double quitW = quitArmed_ ? frame_ui::buttonWidth(ui, quitLabel, 160) : 160;
    const Rect quitRect {r.right() - quitW, controlY, quitW, frame_ui::kControlH};
    addButton({PanelAction::Quit},
              frame_ui::drawButton(ui, quitRect, quitLabel, quitArmed_ ? frame_ui::ButtonKind::DangerArmed : frame_ui::ButtonKind::Danger));
    const double autoW = 180;
    const double autoX = quitRect.x - 18 - autoW;
    const int autostart = state.autostart == Autostart::Enabled ? 0 : state.autostart == Autostart::Disabled ? 1 : -1;
    const std::vector<Rect> onOff =
        frame_ui::drawSegmented(ui, {autoX, controlY, autoW, frame_ui::kControlH}, {t.on, t.off}, autostart, autoEnabled);
    addButton({PanelAction::AutostartOn}, onOff[0]);
    addButton({PanelAction::AutostartOff}, onOff[1]);
    // 「SteamVR と一緒に起動」は言語の横ではなく、オン・オフのすぐ左。
    const double labelRight = autoX - 14;
    const double labelRoom = std::max(1.0, labelRight - (drop.right() + 18));
    const double labelSize = ui.fit(t.footerStart, frame_ui::kFooterLabelSize, 12, labelRoom);
    const std::string startLabel = ui.ellipsize(t.footerStart, labelSize, labelRoom);
    ui.text(labelRight - ui.measure(startLabel, labelSize), frame_ui::centerBaseline(r.y, frame_ui::kFooterRowH, labelSize),
            startLabel, labelSize, rgb(kLabelSoft));

    // 注意書き（1 行だけ）: 失敗（赤）があればそれ、無ければ細かく調整の自動音量調整の説明、自動起動が使えない理由、
    // どれも無ければ説明
    std::string note = t.footer;
    bool noteIsError = false;
    const MicError error = state.writeError != MicError::None ? state.writeError : state.readError;
    if (error != MicError::None) {
        note = errorText(error, t);
        noteIsError = true;
    } else if (gainNote_ != nullptr) {
        note = gainNote_;
        noteIsError = gainNoteDanger_;
    } else if (state.loaded && !autoEnabled) {
        note = state.autostart == Autostart::Missing ? t.autostartMissing : t.autostartUnknown;
    }
    const double noteBaseline = r.y + frame_ui::kFooterRowH + 8 + 15;
    const auto drawNote = [&](const std::string& text, double baseline, bool danger) {
        const double size = ui.fit(text, frame_ui::kHintSize, 12, r.w, danger);
        ui.text(r.x, baseline, ui.ellipsize(text, size, r.w, danger), size,
                rgb(danger ? kDangerText : kTextMuted), danger);
    };
    if (model.updateNeedsRestart && view_ != PanelView::Updates) {
        drawNote(t.updateNeedsRestart, noteBaseline, true);
        if (noteIsError) drawNote(note, noteBaseline + 20, true);
    } else if (!note.empty()) {
        drawNote(note, noteBaseline, noteIsError);
    }
}

void MicPanel::drawLanguageMenu(const frame_ui::Canvas& ui, Language current) {
    Rect drop {};
    for (const auto& button : buttons_) {
        if (button.hit.action == PanelAction::LanguageMenu) drop = button.rect;
    }
    if (drop.w <= 0) return;
    cairo_t* cr = ui.cr;
    constexpr int count = static_cast<int>(sizeof(kLanguages) / sizeof(kLanguages[0]));
    const double rowH = 44;
    const double pad = 6;
    const double listH = pad * 2 + count * rowH;
    const Rect box {drop.x, drop.y - 8 - listH, drop.w, listH};
    fillRounded(cr, box, 16, kCard);
    strokeRounded(cr, box, 16, kBorder, 2);
    for (int i = 0; i < count; ++i) {
        const Language language = kLanguages[i];
        const Rect row {box.x + 4, box.y + pad + i * rowH, box.w - 8, rowH};
        const bool selected = language == current;
        const int hover = look(row);
        if (selected) {
            fillRounded(cr, row, 10, kAccentTint);
        } else if (hover > 0) {
            fillRounded(cr, row, 10, hover == 2 ? kControlDown : kControlHover);
        }
        // 言語の名前は閉じたボタンの名前と同じ左端（row.x + 14 = drop.x + 18）。右はチェックの分を空ける
        const char* name = languageEndonym(language);
        const frame_ui::Canvas labelUi {cr, fonts_.regular(language), fonts_.bold(language), ui.pointer};
        const double size = labelUi.fit(name, 18, 13, row.w - 14 - 36, true);
        labelUi.text(row.x + 14, frame_ui::centerBaseline(row.y, row.h, size), name, size,
                     rgb(selected ? kAccentText : kText), true);
        if (selected) frame_ui::drawCheck(cr, row.right() - 16, row.y + row.h / 2, 14, frame_ui::kAccent);
        addButton({PanelAction::LanguagePick, static_cast<int>(language), languageCode(language)}, row);
    }
}

void MicPanel::drawNoiseModeMenu(const frame_ui::Canvas& ui, const UiText& t, const MicState& state,
                                 NoiseMode mode, bool known) {
    constexpr double rowH = 40;
    constexpr double pad = 6;
    const Rect box {kNoiseSelect.x, kNoiseSelect.bottom() + 8, kNoiseSelect.w,
                    2 * pad + std::size(kNoiseModes) * rowH};
    fillRounded(ui.cr, box, 16, kCard);
    strokeRounded(ui.cr, box, 16, kBorder, 2);
    double y = box.y + pad;
    for (const NoiseMode choice : kNoiseModes) {
        const Rect row {box.x + 4, y, box.w - 8, rowH};
        y += rowH;
        const bool enabled = (choice != NoiseMode::FftLegacy || !state.steadyMissing) &&
                             (!checksNoiseRoute(choice) ||
                              (state.hasNoiseSelector && state.noiseSchemaFor(choice) == NoiseSchema::Supported));
        const bool selected = known && mode == choice;
        const int hover = enabled ? look(row) : 0;
        if (selected) fillRounded(ui.cr, row, 10, kAccentTint);
        else if (hover > 0) fillRounded(ui.cr, row, 10, hover == 2 ? kControlDown : kControlHover);
        const Color label = !enabled ? kTextMuted : selected ? kAccentText : kText;
        ui.text(row.x + 14, frame_ui::centerBaseline(row.y, row.h, 18), noiseModeLabel(choice, t), 18, rgb(label), true);
        if (selected) frame_ui::drawCheck(ui.cr, row.right() - 22, row.y + row.h / 2, 14, frame_ui::kAccent);
        if (enabled) addButton({PanelAction::NoiseModePick, static_cast<int>(choice), noiseModeName(choice)}, row);
    }
}

// ============================================================================
// 重ねた画面
// ============================================================================

double MicPanel::drawModal(const frame_ui::Canvas& ui, Rect r, const std::string& title, const std::string& sub) {
    cairo_t* cr = ui.cr;
    setColor(cr, kBackdrop, kBackdropAlpha);
    frame_ui::roundedRect(cr, {0, 0, static_cast<double>(kWidth), static_cast<double>(kHeight)}, 24);
    cairo_fill(cr);
    fillRounded(cr, r, 18, kCard);
    strokeRounded(cr, r, 18, kBorder, 2);
    const Rect close {r.right() - 28 - 56, r.y + 20, 56, 56};
    const double textRight = close.x - 16;
    const double titleSize = ui.fit(title, 24, 16, textRight - (r.x + 28), true);
    ui.text(r.x + 28, r.y + 24 + 26, title, titleSize, rgb(kText), true);
    const double subSize = ui.fit(sub, 14, 11, textRight - (r.x + 28));
    ui.text(r.x + 28, r.y + 60 + 15, ui.ellipsize(sub, subSize, textRight - (r.x + 28)), subSize, rgb(kTextMuted));
    addButton({PanelAction::CloseOverlay}, frame_ui::drawButton(ui, close, ""));
    drawPolyline(cr, close.x + 19, close.y + 19, 18, 18, kText, 2.4, {4, 4, 14, 14, NAN, NAN, 14, 4, 4, 14});
    return r.y + 92;
}

void MicPanel::beginList(Rect box, double contentH) {
    listRect_ = box;
    listMaxScroll_ = std::max(0.0, contentH - box.h);
    listScroll_ = std::clamp(listScroll_, 0.0, listMaxScroll_);
}

void MicPanel::endList(const frame_ui::Canvas& ui, double contentH, double barX) {
    if (listMaxScroll_ <= 0) return;
    cairo_t* cr = ui.cr;
    const Rect box = listRect_;
    // 下に続きがあるときは、下の端をカードの色へぼかす
    if (listScroll_ < listMaxScroll_ - 0.5) {
        cairo_pattern_t* fade = cairo_pattern_create_linear(0, box.bottom() - 28, 0, box.bottom());
        cairo_pattern_add_color_stop_rgba(fade, 0, kCard.r, kCard.g, kCard.b, 0);
        cairo_pattern_add_color_stop_rgba(fade, 1, kCard.r, kCard.g, kCard.b, 1);
        cairo_set_source(cr, fade);
        cairo_rectangle(cr, box.x - 2, box.bottom() - 28, box.w + 4, 28);
        cairo_fill(cr);
        cairo_pattern_destroy(fade);
    }
    // 細いスクロールバー（溝とつまみ）
    fillRounded(cr, {barX, box.y, 6, box.h}, 3, kIconBox);
    const double thumbH = std::max(40.0, box.h * box.h / contentH);
    const double thumbY = box.y + (box.h - thumbH) * (listScroll_ / listMaxScroll_);
    fillRounded(cr, {barX, thumbY, 6, thumbH}, 3, kBorder);
}

void MicPanel::drawOutputPicker(const frame_ui::Canvas& ui, const UiText& t, const Config& config, const PanelModel& model) {
    cairo_t* cr = ui.cr;
    drawModal(ui, kOutputModal, t.outPickerTitle, t.outPickerSub);
    const AudioDevices& devices = model.state.devices;
    const std::string activeKey = model.activeOutputKey.empty() ? devices.defaultOutputKey : model.activeOutputKey;
    const std::vector<OutputEntry> entries = outputEntries(config, devices, activeKey, t);

    // 並び: 「つながっている出口」の見出し・行 → 「前に使った出口」の見出し・行（どれも間 8）
    /** 一覧の 1 項目（見出しか行）。 */
    struct Item {
        bool header;
        bool firstHeader;
        const OutputEntry* entry;
    };
    std::vector<Item> items;
    bool pastStarted = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i == 0 && entries[i].connected) items.push_back({true, true, nullptr});
        if (!entries[i].connected && !pastStarted) {
            items.push_back({true, false, nullptr});
            pastStarted = true;
        }
        items.push_back({false, false, &entries[i]});
    }
    const auto itemH = [](const Item& item) { return item.header ? (item.firstHeader ? 30.0 : 38.0) : kRowH; };
    const double buttonW = rowButtonW(ui, {t.useOutput, t.forget});
    // 頭切れを防ぐのオン / オフ（Frame のスピーカー以外の行。右のボタンの左）。どれかの行に出すときは、
    // スピーカーの行も同じ幅をあけて、要約の列をそろえる。見出しは 13px の太字で、入らない言語は 2 行
    const bool anyKeepAwake =
        std::any_of(entries.begin(), entries.end(), [](const OutputEntry& e) { return !isBuiltinSpeaker(e.key); });
    const double keepToggleW = 180;  // 選んだ側の「✓ オン」が縮まない幅（一番下の行のオン / オフと同じ）
    const double keepLabelW = std::min(130.0, ui.measure(t.outKeepAwake, 13, true));
    const std::vector<std::string> keepLabel = wrapBalanced(ui, t.outKeepAwake, 13, true, keepLabelW);
    const double keepGroupW = anyKeepAwake ? keepLabelW + 10 + keepToggleW + 16 : 0;
    double contentH = 0;
    for (const Item& item : items) contentH += itemH(item) + kRowGap;
    if (!items.empty()) contentH -= kRowGap;
    beginList(kOutputList, contentH);

    cairo_save(cr);
    cairo_rectangle(cr, kOutputList.x - 2, kOutputList.y, kOutputList.w + 4, kOutputList.h);
    cairo_clip(cr);
    double y = kOutputList.y - listScroll_;
    for (const Item& item : items) {
        const double h = itemH(item);
        if (y + h < kOutputList.y || y > kOutputList.bottom()) {
            y += h + kRowGap;
            continue;
        }
        if (item.header) {
            const std::string text = item.firstHeader ? t.outConnected : t.outPast;
            ui.text(kOutputList.x, y + h - 10, text, 15, rgb(kLabelSoft), true);
            y += h + kRowGap;
            continue;
        }
        const OutputEntry& e = *item.entry;
        const Rect row {kOutputList.x, y, kOutputList.w, kRowH};
        const bool viewing = e.key == viewedKey_;
        const Rect button {row.right() - 12 - buttonW, y + (kRowH - 56) / 2, buttonW, 56};
        const Rect rowArea {row.x, row.y, button.x - 12 - row.x, row.h};
        const bool keepShown = !isBuiltinSpeaker(e.key);
        const Rect keepToggle {button.x - 16 - keepToggleW, y + (kRowH - 44) / 2, keepToggleW, 44};
        // 頭切れを防ぐのスイッチに乗っている間は、行は乗っている見た目にしない（押しても設定の表示には切り替えない）
        const bool overKeep = keepShown && pointer_.inside && keepToggle.contains(pointer_.x, pointer_.y);
        const int l = overKeep ? 0 : look(rowArea);
        fillRounded(cr, row, 16, viewing ? kRowSelected : (l == 2 ? kControlDown : (l == 1 ? kControl : kInset)));
        if (viewing) strokeRounded(cr, row, 16, kAccent, 2);
        // 右: ここから音を出す / いま使用中 / 忘れる
        if (e.active) {
            const Rect chip {button.x, y + (kRowH - 44) / 2, buttonW, 44};
            fillRounded(cr, chip, 22, kSuccessTint);
            const double size = ui.fit(t.statusActive, 16, 12, chip.w - 48, true);
            const double w = 12 + 8 + ui.measure(t.statusActive, size, true);
            const double cx = chip.x + (chip.w - w) / 2;
            fillCircle(cr, cx + 6, chip.y + chip.h / 2, 6, kSuccess);
            ui.text(cx + 20, frame_ui::centerBaseline(chip.y, chip.h, size), t.statusActive, size, rgb(kSuccess), true);
        } else {
            const PanelAction action = e.connected ? PanelAction::OutputUse : PanelAction::OutputForget;
            const Rect hit = frame_ui::drawButton(ui, button, e.connected ? t.useOutput : t.forget);
            addButton({action, 0, e.key}, intersect(hit, kOutputList), true);
        }
        // 左: 絵・名前（設定を表示中の札）・状態（前に使った出口は絵と名前を少し薄く）
        const double cy = y + kRowH / 2;
        const double nameX = row.x + 14 + 44 + 14;
        const std::string summary = summaryText(e.profile.echo, e.profile.autoGain, e.profile.noiseMode(), t);
        const double summaryRight = button.x - keepGroupW - 20;
        // 要約は 14px の 1 行。名前に 220 を残せないときは 13px の 2 行にする
        const double summaryRoom = summaryRight - nameX - 220;
        double summarySize = 14;
        std::vector<std::string> summaryLines = {summary};
        if (ui.measure(summary, summarySize) > summaryRoom) {
            summarySize = 13;
            summaryLines = wrapBalanced(ui, summary, summarySize, false, summaryRoom);
        }
        double summaryW = 0;
        for (const std::string& line : summaryLines) summaryW = std::max(summaryW, ui.measure(line, summarySize));
        const double nameRight = summaryRight - summaryW - 20;
        withAlpha(cr, e.connected ? 1.0 : 0.7, [&] {
            fillRounded(cr, {row.x + 14, cy - 22, 44, 44}, 11, kIconBox);
            drawOutputIcon(cr, isBuiltinSpeaker(e.key), row.x + 14 + 10, cy - 12, 24, kText);
        });
        double tagW = 0;
        if (viewing) tagW = ui.measure(t.viewingTag, 13, true) + 20 + 10;
        const double nameRoom = std::max(60.0, nameRight - nameX - tagW);
        const double nameSize = ui.fit(e.name, 19, 15, nameRoom, true);
        const std::string name = ui.ellipsize(e.name, nameSize, nameRoom, true);
        double nameW = 0;
        withAlpha(cr, e.connected ? 1.0 : 0.7,
                  [&] { nameW = ui.text(nameX, cy - 4, name, nameSize, rgb(kText), true); });
        if (viewing) {
            const Rect tag {nameX + nameW + 10, cy - 4 - 17, tagW - 10, 24};
            fillRounded(cr, tag, 12, kAccentTint);
            ui.text(tag.x + 10, frame_ui::centerBaseline(tag.y, tag.h, 13), t.viewingTag, 13, rgb(kAccentText), true);
        }
        std::string status;
        Color statusColor = kTextMuted;
        if (e.connected) {
            status = e.active ? t.statusActive : t.statusConnected;
            if (e.active) statusColor = kSuccess;
            fillCircle(cr, nameX + 4, cy + 17, 4, statusColor);
            ui.text(nameX + 14, cy + 22, status, 14, rgb(statusColor));
        } else {
            const std::string date = monthDay(e.profile.lastUsed);
            status = date.empty() ? std::string(t.lastUsedUnknown) : format1(t.lastUsedFormat, date);
            ui.text(nameX, cy + 22, status, 14, rgb(kTextMuted));
        }
        const double summaryTop = frame_ui::centerBaseline(row.y, row.h, summarySize) -
                                  (static_cast<double>(summaryLines.size()) - 1) * 9;
        for (size_t i = 0; i < summaryLines.size(); ++i) {
            ui.text(summaryRight, summaryTop + 18 * i, summaryLines[i], summarySize, rgb(kTextMuted), false, true);
        }
        addButton({PanelAction::OutputView, 0, e.key}, intersect(rowArea, kOutputList), true);
        if (keepShown) {
            // 見出し（スイッチの左に右寄せ）とオン / オフ。行の上に重ねて登録するので、押すとこちらが先に当たる
            const double labelBaseline = frame_ui::centerBaseline(keepToggle.y, keepToggle.h, 13) -
                                         (static_cast<double>(keepLabel.size()) - 1) * 8;
            for (size_t i = 0; i < keepLabel.size(); ++i) {
                ui.text(keepToggle.x - 10, labelBaseline + 16 * i, keepLabel[i], 13, rgb(kLabelSoft), true, true);
            }
            const std::vector<Rect> hits =
                frame_ui::drawSegmented(ui, keepToggle, {t.on, t.off}, e.profile.keepAwake ? 0 : 1);
            addButton({PanelAction::KeepAwakeOn, 0, e.key}, intersect(hits[0], kOutputList), true);
            addButton({PanelAction::KeepAwakeOff, 0, e.key}, intersect(hits[1], kOutputList), true);
        }
        y += kRowH + kRowGap;
    }
    cairo_restore(cr);
    endList(ui, contentH, kOutputList.right() + 8);

    if (!anyKeepAwake) {
        drawLines(ui, kOutputList.x, 650 + 14, 20, wrapText(ui, t.outPickerNote, 13, false, kOutputList.w, 2), 13, kTextMuted);
        return;
    }
    // 頭切れを防ぐのスイッチを出すときは、その説明を続けて出す（どちらも 2 行まで。行の間を 18 に詰める）
    const std::vector<std::string> note = wrapText(ui, t.outPickerNote, 13, false, kOutputList.w, 2);
    drawLines(ui, kOutputList.x, 652, 18, note, 13, kTextMuted);
    drawLines(ui, kOutputList.x, 652 + 18 * static_cast<double>(note.size()) + 4, 18,
              wrapText(ui, t.outKeepAwakeNote, 13, false, kOutputList.w, 2), 13, kTextMuted);
}

void MicPanel::drawMicPicker(const frame_ui::Canvas& ui, const UiText& t, const PanelModel& model) {
    cairo_t* cr = ui.cr;
    drawModal(ui, kMicModal, t.micPickerTitle, t.micPickerSub);
    const AudioDevices& devices = model.state.devices;
    const double contentH = devices.inputs.empty() ? 0 : devices.inputs.size() * (kRowH + kRowGap) - kRowGap;
    const double buttonW = rowButtonW(ui, {t.useMic});
    beginList(kMicList, contentH);
    if (devices.inputs.empty()) ui.text(kMicList.x, kMicList.y + 30, t.loading, 16, rgb(kTextMuted));
    cairo_save(cr);
    cairo_rectangle(cr, kMicList.x - 2, kMicList.y, kMicList.w + 4, kMicList.h);
    cairo_clip(cr);
    double y = kMicList.y - listScroll_;
    for (const AudioEndpoint& e : devices.inputs) {
        if (y + kRowH >= kMicList.y && y <= kMicList.bottom()) {
            const Rect row {kMicList.x, y, kMicList.w, kRowH};
            fillRounded(cr, row, 16, kInset);
            const double cy = y + kRowH / 2;
            fillRounded(cr, {row.x + 14, cy - 22, 44, 44}, 11, kIconBox);
            drawMicIcon(cr, row.x + 14 + 11, cy - 11, 22, kText, false);
            const bool builtin = isBuiltinMic(e.key);
            const Rect button {row.right() - 12 - buttonW, y + (kRowH - 56) / 2, buttonW, 56};
            const double textX = row.x + 14 + 44 + 14;
            const double room = button.x - 16 - textX;
            const std::string name = builtin ? std::string(t.builtinMicName) : format1(t.micOfFormat, e.name);
            const double nameSize = ui.fit(name, 19, 15, room, true);
            ui.text(textX, cy - 4, ui.ellipsize(name, nameSize, room, true), nameSize, rgb(kText), true);
            const std::string note = builtin ? t.micNoteBuiltin : t.micNoteExternal;
            ui.text(textX, cy + 22, ui.ellipsize(note, 14, room), 14, rgb(kTextMuted));
            if (e.key == devices.defaultInputKey) {
                const Rect chip {button.x, y + (kRowH - 44) / 2, buttonW, 44};
                fillRounded(cr, chip, 22, kSuccessTint);
                const double size = ui.fit(t.statusActive, 16, 12, chip.w - 48, true);
                const double w = 12 + 8 + ui.measure(t.statusActive, size, true);
                const double cx = chip.x + (chip.w - w) / 2;
                fillCircle(cr, cx + 6, chip.y + chip.h / 2, 6, kSuccess);
                ui.text(cx + 20, frame_ui::centerBaseline(chip.y, chip.h, size), t.statusActive, size, rgb(kSuccess), true);
            } else {
                addButton({PanelAction::MicUse, 0, e.key}, intersect(frame_ui::drawButton(ui, button, t.useMic), kMicList), true);
            }
        }
        y += kRowH + kRowGap;
    }
    cairo_restore(cr);
    endList(ui, contentH, kMicList.right() + 8);
}

// ============================================================================
// 全体
// ============================================================================

void MicPanel::render(const Config& config, const PanelModel& model) {
    const UiText& t = uiText(config.language);
    buttons_.clear();
    tracks_.clear();
    gainNote_ = nullptr;
    gainNoteDanger_ = false;

    // 地（不透明。コントラスト比は不透明な地で計算している）
    cairo_save(cr_);
    cairo_set_operator(cr_, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr_);
    cairo_restore(cr_);

    // 重ねた画面を出している間は、後ろの部品は乗っている・押している見た目にしない（押せない）
    const bool modal = overlay_ != PanelOverlay::None;
    const frame_ui::Pointer live = pointer_;
    frame_ui::Pointer shown = pointer_;
    if (listDragging_) shown.inside = false;
    if (modal) pointer_.inside = false;  // look() と frame-ui の部品が後ろでポインターを見ないように
    const auto regular = fonts_.regular(config.language);
    const auto bold = fonts_.bold(config.language);
    const frame_ui::Canvas back {cr_, regular, bold, modal ? frame_ui::Pointer {} : shown};
    frame_ui::drawPanelBackground(back, kWidth, kHeight);
    if (view_ == PanelView::Settings) {
        drawSettings(back, t, config, model);
    } else {
        drawUpdates(back, t, config, model);
    }
    drawHeader(back, t, model);
    drawFooter(back, t, config, model);

    if (modal) {
        languageOpen_ = false;
    } else if (languageOpen_) {
        drawLanguageMenu(back, config.language);
    }

    if (modal) {
        pointer_ = live;
        buttons_.clear();  // 後ろのボタンは押せない
        tracks_.clear();
        const frame_ui::Canvas top {cr_, regular, bold, shown};
        switch (overlay_) {
            case PanelOverlay::OutputPicker: drawOutputPicker(top, t, config, model); break;
            case PanelOverlay::MicPicker: drawMicPicker(top, t, model); break;
            case PanelOverlay::None: break;
        }
    } else {
        listRect_ = {};
        listMaxScroll_ = 0;
    }

    // 押せなくなったボタンに乗っていた印は外す
    bool hoverFound = false;
    for (const auto& b : buttons_) hoverFound |= b.hit == hover_;
    if (!hoverFound) hover_ = {};
    cairo_surface_flush(surface_);
}

const std::vector<uint8_t>& MicPanel::toRgba() {
    surfaceToRgba(surface_, rgba_);
    return rgba_;
}

void MicPanel::submitInputLayout() {
    submittedInput_ = InputLayout{buttons_, view_, overlay_, viewKey_, viewedKey_, languageOpen_, noiseMenuOpen_};
}

void MicPanel::presentInputLayout(double now) {
    if (!presentedInput_ || !submittedInput_ || !(*presentedInput_ == *submittedInput_)) presentedInputSince_ = now;
    presentedInput_ = std::move(submittedInput_);
    submittedInput_.reset();
}

void MicPanel::clearPresentedInput() {
    submittedInput_.reset();
    presentedInput_.reset();
}

bool MicPanel::inputMatchesPresented(double occurredAt) const {
    return presentedInput_ && occurredAt >= presentedInputSince_ &&
           view_ == presentedInput_->view && overlay_ == presentedInput_->overlay &&
           viewKey_ == presentedInput_->selectedOutput && viewedKey_ == presentedInput_->viewedOutput &&
           languageOpen_ == presentedInput_->languageOpen && noiseMenuOpen_ == presentedInput_->noiseMenuOpen &&
           buttons_ == presentedInput_->buttons;
}

bool MicPanel::writePng(const std::string& path) const {
    return cairo_surface_write_to_png(surface_, path.c_str()) == CAIRO_STATUS_SUCCESS;
}

bool MicPanel::trackCenter(PanelAction action, double& x, double& y) const {
    for (const Track& track : tracks_) {
        if (track.action != action) continue;
        x = (track.x0 + track.x1) / 2;
        y = track.cy;
        return true;
    }
    return false;
}

bool MicPanel::buttonCenter(PanelAction action, double& x, double& y, const std::string& key) const {
    for (const auto& b : buttons_) {
        if (b.hit.action != action || (!key.empty() && b.hit.key != key)) continue;
        x = b.rect.x + b.rect.w / 2;
        y = b.rect.y + b.rect.h / 2;
        return true;
    }
    return false;
}

Rect MicPanel::buttonRect(PanelAction action, const std::string& key) const {
    for (const auto& b : buttons_) {
        if (b.hit.action == action && (key.empty() || b.hit.key == key)) return b.rect;
    }
    return {};
}

int MicPanel::width() const {
    return kWidth;
}

int MicPanel::height() const {
    return kHeight;
}

void renderThumbnail(int size, std::vector<uint8_t>& rgba, const std::string& pngPath) {
    cairo_surface_t* surface = createAppIcon(size);
    surfaceToRgba(surface, rgba);
    if (!pngPath.empty()) cairo_surface_write_to_png(surface, pngPath.c_str());
    cairo_surface_destroy(surface);
}
