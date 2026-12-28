#include "ui/UiRenderer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace rt_amp::ui {

namespace {

uint64_t comm_now_ms() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

struct CatPillSpec {
  const char* key;
  const char* label;
  uint32_t dot;
};

constexpr std::array<CatPillSpec, 6> kFeedCatPills = {{
    {"", "All", 0},
    {"dist", "Distortion", colors::kDotDist},
    {"crunch", "Crunch", colors::kDotCrunch},
    {"lead", "Lead", colors::kDotLead},
    {"clean", "Clean", colors::kDotClean},
    {"special", "Special", colors::kDotSpecial},
}};

constexpr std::array<CatPillSpec, 5> kModalCatPills = {{
    {"dist", "Distortion", colors::kDotDist},
    {"crunch", "Crunch", colors::kDotCrunch},
    {"lead", "Lead", colors::kDotLead},
    {"clean", "Clean", colors::kDotClean},
    {"special", "Special", colors::kDotSpecial},
}};

struct SortSpec {
  const char* key;
  const char* label;
};

constexpr std::array<SortSpec, 4> kSortOptions = {{
    {"popular", "Popular"},
    {"latest", "Latest"},
    {"saved", "Most Starred"},
    {"featured", "Featured"},
}};

constexpr std::array<const char*, 18> kAllCommTags = {{
    "High-Gain", "Metal",    "Djent",    "Crunch",   "Blues",   "Breakup",
    "Lead",      "Ambient",  "Clean",    "Fuzz",     "Vintage", "Boutique",
    "80s",       "90s",      "Modern",   "Dual Amp", "Synth",   "Experimental",
}};

constexpr std::array<std::pair<const char*, const char*>, 4> kCompatOpts = {{
    {"", "All"},
    {"native", "Native Only"},
    {"vst3", "Has VST3"},
    {"t3k", "TONE3000"},
}};

constexpr std::array<std::pair<const char*, const char*>, 4> kTypeOpts = {{
    {"", "All"},
    {"single", "Single Amp"},
    {"dual", "Dual Amp"},
    {"synth", "Synth / FX"},
}};

uint32_t cat_dot_for(const std::string& cat) noexcept {
  if (cat == "dist") return colors::kDotDist;
  if (cat == "crunch") return colors::kDotCrunch;
  if (cat == "lead") return colors::kDotLead;
  if (cat == "clean") return colors::kDotClean;
  if (cat == "special") return colors::kDotSpecial;
  return colors::kAcc2;
}

std::string sort_label_for(const std::string& key) {
  for (const auto& opt : kSortOptions) {
    if (key == opt.key) return opt.label;
  }
  return "Popular";
}

std::string to_upper_ascii(std::string s) {
  for (char& ch : s) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  return s;
}

std::string format_compact_count(int n) {
  if (n >= 1000) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1fk", static_cast<double>(n) / 1000.0);
    return buf;
  }
  return std::to_string(std::max(0, n));
}

bool contains_id(const std::vector<std::string>& ids, const std::string& target) {
  return !target.empty() && std::find(ids.begin(), ids.end(), target) != ids.end();
}

bool contains_tag_ci(const std::vector<std::string>& tags, const std::string& target) {
  const std::string lo = to_upper_ascii(target);
  for (const auto& t : tags) {
    if (to_upper_ascii(t) == lo) return true;
  }
  return false;
}

bool rig_is_dual(const assets::CommunityRigItem& rig) {
  if (contains_tag_ci(rig.tags, "Dual Amp")) return true;
  for (const auto& cs : rig.chain_summary) {
    if (cs.chain == "b") return true;
  }
  return false;
}

const char* rig_primary_badge(const assets::CommunityRigItem& rig, bool& out_is_t3k) {
  out_is_t3k = false;
  if (rig.has_external_plugins) return "VST3";
  if (!rig.tone3000_refs.empty()) {
    out_is_t3k = true;
    return "T3K";
  }
  if (rig.category == "special") return "SYNTH";
  if (rig_is_dual(rig)) return "DUAL AMP";
  return "NATIVE";
}

void draw_outline_btn(BLContext& ctx, const UiRect& r, float radius, uint32_t fill,
                      uint32_t border, float stroke_w = 1.0f) {
  ctx.fill_round_rect(BLRoundRect(r.x, r.y, r.w, r.h, radius), rgba(fill));
  ctx.set_stroke_width(stroke_w);
  ctx.stroke_round_rect(BLRoundRect(r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, radius),
                        rgba(border));
}

// Exact Tone3000 floating popover surface (UiRenderer.cpp:1363)
void draw_comm_popover_surface(BLContext& ctx, const UiRect& r, float radius = kPopRadius) {
  struct PopShadowLayer {
    float spread;
    float dy;
    uint32_t col;
  };
  constexpr PopShadowLayer kLayers[6] = {
      {13.0f, 10.0f, 0x09000000u},
      {9.5f,  7.5f,  0x0E000000u},
      {6.5f,  5.0f,  0x15000000u},
      {4.0f,  3.2f,  0x1E000000u},
      {2.2f,  1.8f,  0x2A000000u},
      {1.0f,  0.8f,  0x3A000000u},
  };
  for (const auto& sl : kLayers) {
    ctx.fill_round_rect(BLRoundRect(r.x - sl.spread * 0.5f, r.y + sl.dy - sl.spread * 0.35f,
                                    r.w + sl.spread, r.h + sl.spread,
                                    radius + sl.spread * 0.45f),
                        rgba(sl.col));
  }
  ctx.set_stroke_width(1.0);
  ctx.stroke_round_rect(BLRoundRect(r.x - 0.5f, r.y - 0.5f, r.w + 1.0f, r.h + 1.0f, radius + 0.5f),
                        rgba(0xE0000000u));
  ctx.fill_round_rect(BLRoundRect(r.x, r.y, r.w, r.h, radius), rgba(0xFA242321u));
  ctx.stroke_round_rect(BLRoundRect(r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, radius),
                        rgba(0x2EFFFFFFu));
}

// Exact Tone3000 icons (UiRenderer.cpp:556-638)
void draw_comm_star_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col, bool filled) {
  const float r_out = sz * 0.48f;
  const float r_in = sz * 0.21f;
  BLPath p;
  for (int i = 0; i < 10; ++i) {
    const double ang = -1.5707963267948966 + static_cast<double>(i) * 0.6283185307179586;
    const float r = (i % 2 == 0) ? r_out : r_in;
    const float px = cx + static_cast<float>(std::cos(ang)) * r;
    const float py = cy + static_cast<float>(std::sin(ang)) * r;
    if (i == 0) p.move_to(px, py);
    else p.line_to(px, py);
  }
  p.close();
  if (filled) {
    ctx.fill_path(p, rgba(col));
  } else {
    ctx.set_stroke_width(std::max(1.1f, sz / 10.0f));
    ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
    ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
    ctx.stroke_path(p, rgba(col));
  }
}

void draw_comm_chevron(BLContext& ctx, float cx, float cy, float sz, int dir, uint32_t col) {
  const float s = sz / 24.0f;
  ctx.set_stroke_width(std::max(1.3f, 2.2f * s));
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
  BLPath p;
  const float x = cx - sz * 0.5f;
  const float y = cy - sz * 0.5f;
  if (dir == 2) {  // up
    p.move_to(x + 6.0f * s, y + 15.0f * s);
    p.line_to(x + 12.0f * s, y + 9.0f * s);
    p.line_to(x + 18.0f * s, y + 15.0f * s);
  } else if (dir < 0) {  // left
    p.move_to(x + 15.0f * s, y + 18.0f * s);
    p.line_to(x + 9.0f * s, y + 12.0f * s);
    p.line_to(x + 15.0f * s, y + 6.0f * s);
  } else {  // down
    p.move_to(x + 6.0f * s, y + 9.0f * s);
    p.line_to(x + 12.0f * s, y + 15.0f * s);
    p.line_to(x + 18.0f * s, y + 9.0f * s);
  }
  ctx.stroke_path(p, rgba(col));
}

void draw_comm_sliders_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col,
                            uint32_t knob_fill) {
  const float s = sz / 24.0f;
  const float x = cx - sz * 0.5f;
  const float y = cy - sz * 0.5f;
  ctx.set_stroke_width(std::max(1.1f, 2.0f * s));
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.stroke_line(BLLine(x + 4.0f * s, y + 7.0f * s, x + 20.0f * s, y + 7.0f * s), rgba(col));
  ctx.stroke_line(BLLine(x + 4.0f * s, y + 17.0f * s, x + 20.0f * s, y + 17.0f * s), rgba(col));
  ctx.fill_circle(BLCircle(x + 9.0f * s, y + 7.0f * s, 2.4f * s), rgba(knob_fill));
  ctx.stroke_circle(BLCircle(x + 9.0f * s, y + 7.0f * s, 2.4f * s), rgba(col));
  ctx.fill_circle(BLCircle(x + 15.0f * s, y + 17.0f * s, 2.4f * s), rgba(knob_fill));
  ctx.stroke_circle(BLCircle(x + 15.0f * s, y + 17.0f * s, 2.4f * s), rgba(col));
}

void draw_comm_search_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col) {
  const float r = sz * 0.34f;
  ctx.set_stroke_width(1.3);
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.stroke_circle(BLCircle(cx - 1.2f, cy - 1.2f, r), rgba(col));
  ctx.stroke_line(BLLine(cx + r * 0.45f, cy + r * 0.45f, cx + sz * 0.42f, cy + sz * 0.42f),
                  rgba(col));
}

void draw_comm_close_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col) {
  const float h = sz * 0.36f;
  ctx.set_stroke_width(1.3);
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.stroke_line(BLLine(cx - h, cy - h, cx + h, cy + h), rgba(col));
  ctx.stroke_line(BLLine(cx + h, cy - h, cx - h, cy + h), rgba(col));
}

void draw_comm_bell_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col) {
  const float s = sz / 16.0f;
  const float x = cx - sz * 0.5f;
  const float y = cy - sz * 0.5f;
  ctx.set_stroke_width(std::max(1.2f, 1.4f * s));
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
  BLPath p;
  p.move_to(x + 4.3f * s, y + 6.2f * s);
  p.cubic_to(x + 4.3f * s, y + 3.4f * s, x + 5.9f * s, y + 2.2f * s, x + 8.0f * s, y + 2.2f * s);
  p.cubic_to(x + 10.1f * s, y + 2.2f * s, x + 11.7f * s, y + 3.4f * s, x + 11.7f * s, y + 6.2f * s);
  p.line_to(x + 11.7f * s, y + 8.6f * s);
  p.line_to(x + 13.0f * s, y + 10.7f * s);
  p.line_to(x + 13.0f * s, y + 11.4f * s);
  p.line_to(x + 3.0f * s, y + 11.4f * s);
  p.line_to(x + 3.0f * s, y + 10.7f * s);
  p.line_to(x + 4.3f * s, y + 8.6f * s);
  p.close();
  ctx.stroke_path(p, rgba(col));
  BLPath clapper;
  clapper.move_to(x + 6.4f * s, y + 12.6f * s);
  clapper.quad_to(x + 8.0f * s, y + 14.3f * s, x + 9.6f * s, y + 12.6f * s);
  ctx.stroke_path(clapper, rgba(col));
}

void draw_comm_chat_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col) {
  const float s = sz / 16.0f;
  const float x = cx - sz * 0.5f;
  const float y = cy - sz * 0.5f;
  ctx.set_stroke_width(std::max(1.1f, 1.35f * s));
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
  BLPath p;
  p.move_to(x + 2.6f * s, y + 4.0f * s);
  p.quad_to(x + 2.6f * s, y + 2.6f * s, x + 4.0f * s, y + 2.6f * s);
  p.line_to(x + 12.0f * s, y + 2.6f * s);
  p.quad_to(x + 13.4f * s, y + 2.6f * s, x + 13.4f * s, y + 4.0f * s);
  p.line_to(x + 13.4f * s, y + 9.6f * s);
  p.quad_to(x + 13.4f * s, y + 11.0f * s, x + 12.0f * s, y + 11.0f * s);
  p.line_to(x + 6.8f * s, y + 11.0f * s);
  p.line_to(x + 3.6f * s, y + 13.5f * s);
  p.line_to(x + 3.6f * s, y + 11.0f * s);
  p.quad_to(x + 2.6f * s, y + 11.0f * s, x + 2.6f * s, y + 9.6f * s);
  p.close();
  ctx.stroke_path(p, rgba(col));
}

void draw_comm_reply_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col) {
  const float s = sz / 16.0f;
  const float x = cx - sz * 0.5f;
  const float y = cy - sz * 0.5f;
  ctx.set_stroke_width(std::max(1.1f, 1.4f * s));
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
  BLPath p;
  p.move_to(x + 6.2f * s, y + 4.5f * s);
  p.line_to(x + 2.8f * s, y + 7.8f * s);
  p.line_to(x + 6.2f * s, y + 11.1f * s);
  ctx.stroke_path(p, rgba(col));
  BLPath tail;
  tail.move_to(x + 3.2f * s, y + 7.8f * s);
  tail.line_to(x + 9.8f * s, y + 7.8f * s);
  tail.quad_to(x + 13.0f * s, y + 7.8f * s, x + 13.0f * s, y + 11.0f * s);
  tail.line_to(x + 13.0f * s, y + 12.4f * s);
  ctx.stroke_path(tail, rgba(col));
}

std::string format_relative_time(int64_t unix_sec) {
  if (unix_sec <= 0) return "";
  const int64_t now_sec = static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  const int64_t diff = std::max<int64_t>(0, now_sec - unix_sec);
  if (diff < 60) return "Just now";
  if (diff < 3600) return std::to_string(diff / 60) + "m ago";
  if (diff < 86400) return std::to_string(diff / 3600) + "h ago";
  if (diff < 172800) return "Yesterday";
  if (diff < 86400 * 30) return std::to_string(diff / 86400) + "d ago";
  return std::to_string(diff / (86400 * 30)) + "mo ago";
}

void draw_globe_icon(BLContext& ctx, float cx, float cy, float r, uint32_t col) {
  ctx.set_stroke_width(1.15);
  ctx.stroke_circle(BLCircle(cx, cy, r), rgba(col));
  ctx.stroke_ellipse(BLEllipse(cx, cy, r * 0.48, r), rgba(col));
  ctx.stroke_line(BLLine(cx - r, cy, cx + r, cy), rgba(col));
}

void draw_pencil_icon(BLContext& ctx, float cx, float cy, float sz, uint32_t col) {
  const float r = sz * 0.42f;
  const float w = sz * 0.16f;
  BLPath p;
  p.move_to(cx - r, cy + r);
  p.line_to(cx - r + w * 0.55f, cy + r - w * 1.95f);
  p.line_to(cx + r - w * 1.0f, cy - r - w * 0.4f);
  p.line_to(cx + r + w * 0.4f, cy - r + w * 1.0f);
  p.line_to(cx - r + w * 1.95f, cy + r - w * 0.55f);
  p.close();
  ctx.set_stroke_width(1.15);
  ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.stroke_path(p, rgba(col));
  ctx.stroke_line(
      BLLine(cx + r - w * 1.85f, cy - r + w * 0.45f, cx + r - w * 0.45f, cy - r + w * 1.85f),
      rgba(col));
}

void draw_youtube_icon(BLContext& ctx, float cx, float cy, float w, uint32_t col) {
  const float h = w * 0.68f;
  ctx.set_stroke_width(1.15);
  ctx.stroke_round_rect(BLRoundRect(cx - w * 0.5f, cy - h * 0.5f, w, h, 2.3f), rgba(col));
  BLPath p;
  p.move_to(cx - w * 0.12f, cy - h * 0.22f);
  p.line_to(cx + w * 0.20f, cy);
  p.line_to(cx - w * 0.12f, cy + h * 0.22f);
  p.close();
  ctx.fill_path(p, rgba(col));
}

void draw_instagram_icon(BLContext& ctx, float cx, float cy, float s, uint32_t col) {
  ctx.set_stroke_width(1.15);
  ctx.stroke_round_rect(BLRoundRect(cx - s * 0.5f, cy - s * 0.5f, s, s, s * 0.28f), rgba(col));
  ctx.stroke_circle(BLCircle(cx, cy, s * 0.22f), rgba(col));
  ctx.fill_circle(BLCircle(cx + s * 0.28f, cy - s * 0.28f, s * 0.065f), rgba(col));
}

void draw_link_icon(BLContext& ctx, float cx, float cy, uint32_t col) {
  ctx.save();
  ctx.translate(cx, cy);
  ctx.rotate(-0.7853981633974483);  // crisp 45 deg diagonal chain link
  ctx.set_stroke_width(1.3);
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.stroke_round_rect(BLRoundRect(-6.2f, -2.5f, 7.0f, 5.0f, 2.5f), rgba(col));
  ctx.stroke_round_rect(BLRoundRect(-0.8f, -2.5f, 7.0f, 5.0f, 2.5f), rgba(col));
  ctx.restore();
}

void draw_play_icon(BLContext& ctx, float cx, float cy, float r, uint32_t col) {
  BLPath p;
  p.move_to(cx - r * 0.65f, cy - r * 0.85f);
  p.line_to(cx + r * 0.85f, cy);
  p.line_to(cx - r * 0.65f, cy + r * 0.85f);
  p.close();
  ctx.fill_path(p, rgba(col));
}

void draw_stop_icon(BLContext& ctx, float cx, float cy, float s, uint32_t col) {
  ctx.fill_round_rect(BLRoundRect(cx - s * 0.5f, cy - s * 0.5f, s, s, 1.2f), rgba(col));
}

void draw_download_icon(BLContext& ctx, float cx, float cy, float s, uint32_t col) {
  ctx.set_stroke_width(1.3);
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
  ctx.stroke_line(BLLine(cx, cy - s * 0.6f, cx, cy + s * 0.35f), rgba(col));
  ctx.stroke_line(BLLine(cx - s * 0.42f, cy - s * 0.05f, cx, cy + s * 0.38f), rgba(col));
  ctx.stroke_line(BLLine(cx + s * 0.42f, cy - s * 0.05f, cx, cy + s * 0.38f), rgba(col));
  ctx.stroke_line(BLLine(cx - s * 0.58f, cy + s * 0.65f, cx + s * 0.58f, cy + s * 0.65f),
                  rgba(col));
}

void draw_check_icon(BLContext& ctx, float cx, float cy, float s, uint32_t col) {
  ctx.set_stroke_width(1.5);
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.stroke_line(BLLine(cx - s * 0.55f, cy + s * 0.05f, cx - s * 0.12f, cy + s * 0.48f),
                  rgba(col));
  ctx.stroke_line(BLLine(cx - s * 0.12f, cy + s * 0.48f, cx + s * 0.58f, cy - s * 0.42f),
                  rgba(col));
}

BLPath make_top_rounded_path(const UiRect& r, float rad) {
  const float x0 = r.x;
  const float y0 = r.y;
  const float x1 = r.x + r.w;
  const float y1 = r.y + r.h;
  const float k = rad * 0.55228475f;
  BLPath p;
  p.move_to(x0, y1);
  p.line_to(x0, y0 + rad);
  p.cubic_to(x0, y0 + rad - k, x0 + rad - k, y0, x0 + rad, y0);
  p.line_to(x1 - rad, y0);
  p.cubic_to(x1 - rad + k, y0, x1, y0 + rad - k, x1, y0 + rad);
  p.line_to(x1, y1);
  p.close();
  return p;
}

BLPath make_round_rect_path(const UiRect& r, float rad) {
  BLPath p;
  p.add_round_rect(BLRoundRect(r.x, r.y, r.w, r.h, rad));
  return p;
}

void draw_neutral_board_fallback(BLContext& ctx, const UiRect& r,
                                 const assets::CommunityRigItem& rig) {
  BLGradient bg(BLLinearGradientValues(r.x, r.y, r.x, r.y + r.h));
  bg.add_stop(0.0, rgba(0xFF1D1C1Bu));
  bg.add_stop(1.0, rgba(0xFF131211u));
  ctx.fill_rect(BLRect(r.x, r.y, r.w, r.h), bg);

  const float head_y = r.y + r.h * 0.14f;
  const float head_h = r.h * 0.32f;
  const float amp_w = r.w * 0.44f;
  const float cab_w = r.w * 0.32f;
  const float hgap = 6.0f;
  const float hx = r.x + (r.w - (amp_w + cab_w + hgap)) * 0.5f;

  ctx.fill_round_rect(BLRoundRect(hx, head_y, amp_w, head_h, 4.0f), rgba(0xFF282724u));
  ctx.set_stroke_width(1.0);
  ctx.stroke_round_rect(BLRoundRect(hx + 0.5f, head_y + 0.5f, amp_w - 1.0f, head_h - 1.0f, 4.0f),
                        rgba(0x28FFFFFFu));
  ctx.fill_round_rect(BLRoundRect(hx + 5.0f, head_y + 5.0f, amp_w - 10.0f, head_h * 0.34f, 2.0f),
                      rgba(0xFF161514u));
  ctx.fill_circle(BLCircle(hx + amp_w - 10.0f, head_y + 5.0f + head_h * 0.17f, 1.8f),
                  rgba(colors::kAcc2));

  const float cx = hx + amp_w + hgap;
  ctx.fill_round_rect(BLRoundRect(cx, head_y, cab_w, head_h, 4.0f), rgba(0xFF252421u));
  ctx.stroke_round_rect(BLRoundRect(cx + 0.5f, head_y + 0.5f, cab_w - 1.0f, head_h - 1.0f, 4.0f),
                        rgba(0x28FFFFFFu));

  const size_t n = std::clamp<size_t>(rig.chain_summary.size(), 2, 5);
  const float py = r.y + r.h * 0.56f;
  const float ph = r.h * 0.32f;
  const float gap = 6.0f;
  const float pw =
      std::min(34.0f, (r.w - 30.0f - gap * static_cast<float>(n - 1)) / static_cast<float>(n));
  float px = r.x + (r.w - (pw * static_cast<float>(n) + gap * static_cast<float>(n - 1))) * 0.5f;
  for (size_t i = 0; i < n; ++i) {
    ctx.fill_round_rect(BLRoundRect(px, py, pw, ph, 4.0f), rgba(0xFF2B2A27u));
    ctx.stroke_round_rect(BLRoundRect(px + 0.5f, py + 0.5f, pw - 1.0f, ph - 1.0f, 4.0f),
                          rgba(0x20FFFFFFu));
    px += pw + gap;
  }
}

void draw_avatar_circle(
    BLContext& ctx, float cx, float cy, float radius, const std::string& handle,
    const std::string& avatar_url, const std::unordered_map<std::string, std::string>& paths,
    std::unordered_map<std::string, BLImage>& cache,
    std::function<void(BLContext&, float, float, const char*, float, int, uint32_t, int, float)>
        micro_text_fn) {
  auto pit = avatar_url.empty() ? paths.end() : paths.find(avatar_url);
  if (pit != paths.end() && !pit->second.empty()) {
    auto cit = cache.find(pit->second);
    if (cit == cache.end()) {
      BLImage img;
      if (img.read_from_file(pit->second.c_str()) == BL_SUCCESS && img.width() > 0 &&
          img.height() > 0) {
        cit = cache.emplace(pit->second, std::move(img)).first;
      }
    }
    if (cit != cache.end() && cit->second.width() > 0) {
      const float iw = static_cast<float>(cit->second.width());
      const float ih = static_cast<float>(cit->second.height());
      const float side = std::min(iw, ih);
      const float s = (radius * 2.0f) / side;
      BLPattern pat(cit->second);
      pat.set_extend_mode(BL_EXTEND_MODE_PAD);
      BLMatrix2D m = BLMatrix2D::make_translation((cx - radius) - ((iw - side) * 0.5f) * s,
                                                  (cy - radius) - ((ih - side) * 0.5f) * s);
      m.scale(s, s);
      pat.set_transform(m);
      ctx.fill_circle(BLCircle(cx, cy, radius), pat);
      ctx.set_stroke_width(1.0);
      ctx.stroke_circle(BLCircle(cx, cy, radius - 0.5f), rgba(0x28FFFFFFu));
      return;
    }
  }
  ctx.fill_circle(BLCircle(cx, cy, radius), rgba(colors::kSheet));
  ctx.set_stroke_width(1.0);
  ctx.stroke_circle(BLCircle(cx, cy, radius - 0.5f), rgba(colors::kBorderMid));
  const std::string initial =
      handle.empty() ? "N"
                     : std::string(1, static_cast<char>(
                                          std::toupper(static_cast<unsigned char>(handle[0]))));
  // Calm proportional initial (15px inside 48px profile, ~10px inside 20px, ~9px inside 17px)
  const float font_sz = (radius >= 20.0f) ? 15.0f : (radius >= 12.0f ? 12.0f : std::max(9.0f, radius * 1.05f));
  micro_text_fn(ctx, cx, cy, initial.c_str(), font_sz, 500, colors::kSoft, 0, radius * 2.0f);
}

void draw_card_thumbnail(BLContext& ctx, const UiRect& r, float top_radius, bool all_corners,
                         const assets::CommunityRigItem& rig,
                         std::unordered_map<std::string, BLImage>& cache) {
  const BLPath shape =
      all_corners ? make_round_rect_path(r, top_radius) : make_top_rounded_path(r, top_radius);
  if (!rig.local_board_png_path.empty()) {
    auto it = cache.find(rig.local_board_png_path);
    if (it == cache.end()) {
      BLImage img;
      if (img.read_from_file(rig.local_board_png_path.c_str()) == BL_SUCCESS && img.width() > 0 &&
          img.height() > 0) {
        it = cache.emplace(rig.local_board_png_path, std::move(img)).first;
      }
    }
    if (it != cache.end() && it->second.width() > 0) {
      const float iw = static_cast<float>(it->second.width());
      const float ih = static_cast<float>(it->second.height());
      const float s = std::max(r.w / iw, r.h / ih);
      const float draw_w = iw * s;
      const float draw_h = ih * s;
      BLPattern pat(it->second);
      pat.set_extend_mode(BL_EXTEND_MODE_PAD);
      BLMatrix2D m = BLMatrix2D::make_translation(r.x + (r.w - draw_w) * 0.5f,
                                                  r.y + (r.h - draw_h) * 0.5f);
      m.scale(s, s);
      pat.set_transform(m);
      ctx.fill_path(shape, pat);
      return;
    }
  }
  ctx.save();
  ctx.fill_path(shape, rgba(0xFF151413u));
  ctx.clip_to_rect(BLRect(r.x + 1.0f, r.y + 1.0f, r.w - 2.0f, r.h - 2.0f));
  draw_neutral_board_fallback(ctx, r, rig);
  ctx.restore();
}

// Quiet borderless PEDAL-style pill (matches screenshot 2 and UiRenderer.cpp:9564)
float draw_subtle_tag_pill(
    BLContext& ctx, float x, float cy, const std::string& label_upper, bool is_t3k,
    std::function<float(const char*, float, int)> micro_meas_fn,
    std::function<void(BLContext&, float, float, const char*, float, int, uint32_t, int, float)>
        micro_text_fn) {
  const float tw = micro_meas_fn(label_upper.c_str(), 9.2f, 650);
  const float pw = tw + 11.0f;
  const float ph = 16.5f;
  const UiRect pr{x, cy - ph * 0.5f, pw, ph};
  ctx.fill_round_rect(BLRoundRect(pr.x, pr.y, pr.w, pr.h, 4.0f),
                      rgba(is_t3k ? 0x1C7094EBu : 0x0EFFFFFFu));
  micro_text_fn(ctx, pr.x + pr.w * 0.5f, cy, label_upper.c_str(), 9.2f, 650,
                is_t3k ? 0xFF8CA6DDu : 0xFF9A9890u, 0, pw);
  return pw;
}

void draw_community_rig_card(
    BLContext& ctx, const UiRect& r, const assets::CommunityRigItem& rig,
    std::unordered_map<std::string, BLImage>& cache,
    const std::unordered_map<std::string, std::string>& avatar_paths,
    std::unordered_map<std::string, BLImage>& avatar_cache, float hx, float hy, bool is_live,
    bool is_saved, bool is_selected, std::vector<CommCardHits>& out_hits,
    std::function<float(const char*, float, int)> measure_fn,
    std::function<float(const char*, float, int)> micro_meas_fn,
    std::function<void(BLContext&, float, float, const char*, float, int, uint32_t, int, float)>
        text_fn,
    std::function<void(BLContext&, float, float, const char*, float, int, uint32_t, int, float)>
        micro_text_fn) {
  const bool hov_card = r.contains(hx, hy);
  const float card_rad = 8.0f;
  ctx.fill_round_rect(BLRoundRect(r.x, r.y, r.w, r.h, card_rad),
                      rgba((hov_card || is_selected) ? colors::kCardBot : colors::kSheet));

  // Real untinted board thumbnail with zero corner bleed
  const float thumb_h = 122.0f;
  const UiRect thumb_r{r.x + 1.0f, r.y + 1.0f, r.w - 2.0f, thumb_h};
  draw_card_thumbnail(ctx, thumb_r, card_rad - 1.0f, false, rig, cache);
  ctx.fill_rect(BLRect(r.x + 1.0f, thumb_r.y + thumb_r.h, r.w - 2.0f, 1.0f),
                rgba(colors::kBorderFaint));

  // 3 BIG overlay icon buttons on thumbnail (hover OR pinned cobalt when Live)
  const float btn_sz = 34.0f;
  const float btn_gap = 9.0f;
  const float total_bw = btn_sz * 3.0f + btn_gap * 2.0f;
  const float bx0 = thumb_r.x + (thumb_r.w - total_bw) * 0.5f;
  const float by0 = thumb_r.y + (thumb_r.h - btn_sz) * 0.5f;
  const UiRect aud_r{bx0, by0, btn_sz, btn_sz};
  const UiRect save_r{bx0 + btn_sz + btn_gap, by0, btn_sz, btn_sz};
  const UiRect link_r{bx0 + (btn_sz + btn_gap) * 2.0f, by0, btn_sz, btn_sz};

  const bool show_overlay = hov_card || is_live;
  if (show_overlay) {
    const BLPath scrim_shape = make_top_rounded_path(thumb_r, card_rad - 1.0f);
    ctx.fill_path(scrim_shape, rgba(is_live ? 0x6B0B1020u : 0x8F0E0D0Cu));

    const bool hov_aud = aud_r.contains(hx, hy);
    draw_outline_btn(ctx, aud_r, 17.0f,
                     is_live ? 0xFF3C6BE5u : (hov_aud ? 0xF034332Fu : 0xE61E1D1Bu),
                     is_live ? 0xFF7EA0FFu : (hov_aud ? 0xFFD6D3CAu : 0x29FFFFFFu));
    if (is_live) {
      draw_stop_icon(ctx, aud_r.x + btn_sz * 0.5f, aud_r.y + btn_sz * 0.5f, 10.0f, colors::kText);
    } else {
      draw_play_icon(ctx, aud_r.x + btn_sz * 0.5f + 1.0f, aud_r.y + btn_sz * 0.5f, 6.0f,
                     colors::kText);
    }

    const bool hov_save = save_r.contains(hx, hy);
    draw_outline_btn(ctx, save_r, 17.0f,
                     is_saved ? 0x993FB26Bu : (hov_save ? 0xF034332Fu : 0xE61E1D1Bu),
                     is_saved ? 0xFF3FB26Bu : (hov_save ? 0xFFD6D3CAu : 0x29FFFFFFu));
    if (is_saved) {
      draw_check_icon(ctx, save_r.x + btn_sz * 0.5f, save_r.y + btn_sz * 0.5f, 11.5f,
                      colors::kText);
    } else {
      draw_download_icon(ctx, save_r.x + btn_sz * 0.5f, save_r.y + btn_sz * 0.5f, 11.0f,
                         colors::kText);
    }

    const bool hov_link = link_r.contains(hx, hy);
    draw_outline_btn(ctx, link_r, 17.0f, hov_link ? 0xF034332Fu : 0xE61E1D1Bu,
                     hov_link ? 0xFFD6D3CAu : 0x29FFFFFFu);
    draw_link_icon(ctx, link_r.x + btn_sz * 0.5f, link_r.y + btn_sz * 0.5f, colors::kText);
  }

  // Favorite star button top-right of thumbnail (exact Tone3000 pattern)
  const UiRect star_r{thumb_r.x + thumb_r.w - 30.0f, thumb_r.y + 6.0f, 24.0f, 24.0f};
  const bool show_star = rig.favorited_by_me || hov_card;
  if (show_star) {
    const bool hov_star = star_r.contains(hx, hy);
    draw_outline_btn(ctx, star_r, 5.0f, 0xC8141312u,
                     hov_star ? colors::kBorderMid : colors::kBorderSubtle);
    draw_comm_star_icon(ctx, star_r.x + 12.0f, star_r.y + 12.0f, 11.0f,
                        rig.favorited_by_me ? colors::kAmber
                                            : (hov_star ? colors::kText : colors::kMuted),
                        rig.favorited_by_me);
  }

  // Spacious card body (10px top, 11px sides, 14px bottom padding)
  const float body_y = thumb_r.y + thumb_r.h + 1.0f;
  const float ix = r.x + 11.0f;
  const float iw = r.w - 22.0f;

  // Title row
  const float title_cy = body_y + 18.0f;
  ctx.fill_circle(BLCircle(ix + 3.0f, title_cy, 2.5f), rgba(cat_dot_for(rig.category)));
  text_fn(ctx, ix + 11.0f, title_cy, rig.title.c_str(), 12.6f, 600, colors::kText, -1,
          std::max(36.0f, iw - 12.0f));

  // Subtle PEDAL-style borderless tag pills row
  const float tags_cy = body_y + 42.0f;
  bool is_t3k = false;
  const char* badge = rig_primary_badge(rig, is_t3k);
  float tx = ix;
  tx += draw_subtle_tag_pill(ctx, tx, tags_cy, badge, is_t3k, micro_meas_fn, micro_text_fn) + 5.0f;
  if (!rig.tags.empty()) {
    const std::string t0 = to_upper_ascii(rig.tags.front());
    if (tx + micro_meas_fn(t0.c_str(), 9.2f, 650) + 11.0f <= r.x + r.w - 10.0f) {
      draw_subtle_tag_pill(ctx, tx, tags_cy, t0, false, micro_meas_fn, micro_text_fn);
    }
  }

  // Meta row: avatar + @handle left, downloads + stars + comments right
  const float meta_cy = r.y + r.h - 14.0f - 8.5f;  // exact 14px bottom padding
  draw_avatar_circle(ctx, ix + 8.5f, meta_cy, 8.5f, rig.author.handle, rig.author.avatar_url,
                     avatar_paths, avatar_cache, micro_text_fn);
  const std::string fav_txt = format_compact_count(rig.favorites_count);
  const std::string dl_txt = format_compact_count(rig.downloads_count);
  float rx = r.x + r.w - 11.0f;
  if (rig.comments_count > 0) {
    const std::string cmt_txt = format_compact_count(rig.comments_count);
    const float cmt_w = micro_meas_fn(cmt_txt.c_str(), 10.5f, 500);
    micro_text_fn(ctx, rx, meta_cy, cmt_txt.c_str(), 10.5f, 500, colors::kSoft, 1, 40.0f);
    rx -= cmt_w + 8.0f;
    draw_comm_chat_icon(ctx, rx, meta_cy, 10.0f, colors::kSoft);
    rx -= 12.0f;
  }
  const float fav_w = micro_meas_fn(fav_txt.c_str(), 10.5f, 500);
  micro_text_fn(ctx, rx, meta_cy, fav_txt.c_str(), 10.5f, 500,
                rig.favorited_by_me ? colors::kAmber : colors::kMuted, 1, 44.0f);
  rx -= fav_w + 8.0f;
  draw_comm_star_icon(ctx, rx, meta_cy, 10.0f,
                      rig.favorited_by_me ? colors::kAmber : colors::kMuted, rig.favorited_by_me);
  rx -= 12.0f;
  const float dl_w = micro_meas_fn(dl_txt.c_str(), 10.5f, 500);
  micro_text_fn(ctx, rx, meta_cy, dl_txt.c_str(), 10.5f, 500, colors::kMuted, 1, 44.0f);
  rx -= dl_w + 8.5f;
  draw_download_icon(ctx, rx, meta_cy, 8.0f, colors::kMuted);

  const float max_hw = std::max(28.0f, (rx - 8.0f) - (ix + 22.0f));
  const std::string handle_txt = "@" + rig.author.handle;
  const float hw = std::min(max_hw, measure_fn(handle_txt.c_str(), 12.0f, 400));
  const UiRect author_r{ix, meta_cy - 10.0f, hw + 24.0f, 20.0f};
  text_fn(ctx, ix + 22.0f, meta_cy, handle_txt.c_str(), 12.0f, 400,
          author_r.contains(hx, hy) ? colors::kSoft : colors::kMuted, -1, max_hw);

  // Outer rim: bright cobalt ONLY when Live auditioning; calm subtle highlight when selected in sidebar
  ctx.set_stroke_width(is_live ? 1.75 : (is_selected ? 1.25 : 1.0));
  ctx.stroke_round_rect(BLRoundRect(r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, card_rad),
                        rgba(is_live ? colors::kAcc2
                                     : (is_selected ? 0x52FFFFFFu
                                                    : (hov_card ? colors::kBorderMid
                                                                : colors::kBorderSubtle))));

  out_hits.push_back({rig.id, rig.slug, rig.author.handle, r, author_r,
                      show_star ? star_r : UiRect{},
                      show_overlay ? aud_r : UiRect{},
                      show_overlay ? save_r : UiRect{},
                      show_overlay ? link_r : UiRect{}});
}

void draw_community_list_row(
    BLContext& ctx, const UiRect& r, const assets::CommunityRigItem& rig,
    std::unordered_map<std::string, BLImage>& cache, float hx, float hy, bool is_sel, bool is_live,
    std::vector<CommCardHits>& out_hits,
    std::function<float(const char*, float, int)> micro_meas_fn,
    std::function<void(BLContext&, float, float, const char*, float, int, uint32_t, int, float)>
        text_fn,
    std::function<void(BLContext&, float, float, const char*, float, int, uint32_t, int, float)>
        micro_text_fn) {
  const bool hov = r.contains(hx, hy);
  if (is_sel) {
    // Exact Tone3000 hairline band selection (UiRenderer.cpp:9654)
    ctx.fill_rect(BLRect(r.x, r.y, r.w, r.h), rgba(0x183C6BE5u));
    ctx.fill_rect(BLRect(r.x, r.y, r.w, 1.0f), rgba(0x593C6BE5u));
    ctx.fill_rect(BLRect(r.x, r.y + r.h - 1.0f, r.w, 1.0f), rgba(0x593C6BE5u));
  } else {
    if (hov) {
      ctx.fill_rect(BLRect(r.x, r.y, r.w, r.h), rgba(colors::kHoverRow));
    }
    ctx.fill_rect(BLRect(r.x, r.y + r.h - 1.0f, r.w, 1.0f), rgba(colors::kBorderFaint));
  }

  const UiRect tr{r.x + 12.0f, r.y + 10.0f, 126.0f, 70.0f};
  draw_card_thumbnail(ctx, tr, 6.0f, true, rig, cache);
  ctx.set_stroke_width(1.0);
  ctx.stroke_round_rect(BLRoundRect(tr.x + 0.5f, tr.y + 0.5f, tr.w - 1.0f, tr.h - 1.0f, 6.0f),
                        rgba(colors::kBorderFaint));

  const UiRect star_r{tr.x + tr.w - 26.0f, tr.y + 5.0f, 21.0f, 21.0f};
  const bool show_star = rig.favorited_by_me || hov || is_sel;
  if (show_star) {
    const bool hov_star = star_r.contains(hx, hy);
    draw_outline_btn(ctx, star_r, 4.5f, 0xC8141312u,
                     hov_star ? colors::kBorderMid : colors::kBorderSubtle);
    draw_comm_star_icon(ctx, star_r.x + 10.5f, star_r.y + 10.5f, 10.0f,
                        rig.favorited_by_me ? colors::kAmber
                                            : (hov_star ? colors::kText : colors::kMuted),
                        rig.favorited_by_me);
  }

  const float tx0 = tr.x + tr.w + 14.0f;
  const float max_mid_w = std::max(80.0f, (r.x + r.w - 110.0f) - tx0);
  ctx.fill_circle(BLCircle(tx0 + 3.0f, r.y + 30.0f, 2.5f), rgba(cat_dot_for(rig.category)));
  text_fn(ctx, tx0 + 11.0f, r.y + 30.0f, rig.title.c_str(), 13.5f, 600, colors::kText, -1,
          max_mid_w - 12.0f);

  // Subtle PEDAL-style pills + @handle
  float px = tx0;
  const float sub_cy = r.y + 56.0f;
  bool is_t3k = false;
  const char* badge = rig_primary_badge(rig, is_t3k);
  px += draw_subtle_tag_pill(ctx, px, sub_cy, badge, is_t3k, micro_meas_fn, micro_text_fn) + 5.0f;
  for (size_t i = 0; i < rig.tags.size() && i < 2u; ++i) {
    const std::string up = to_upper_ascii(rig.tags[i]);
    const float pw = micro_meas_fn(up.c_str(), 9.2f, 650) + 11.0f;
    if (px + pw > tx0 + max_mid_w - 72.0f) break;
    px += draw_subtle_tag_pill(ctx, px, sub_cy, up, false, micro_meas_fn, micro_text_fn) + 5.0f;
  }
  const std::string handle_txt = "@" + rig.author.handle;
  const float max_aw = std::max(30.0f, (r.x + r.w - 108.0f) - (px + 3.0f));
  const float aw = std::min(max_aw, micro_meas_fn(handle_txt.c_str(), 12.0f, 400) + 12.0f);
  const UiRect author_r{px + 1.0f, sub_cy - 10.0f, aw, 20.0f};
  text_fn(ctx, px + 3.0f, sub_cy, handle_txt.c_str(), 12.0f, 400,
          author_r.contains(hx, hy) ? colors::kSoft : colors::kMuted, -1, max_aw);

  // Right metrics + Play/Stop button
  const std::string fav_txt = format_compact_count(rig.favorites_count);
  const std::string dl_txt = format_compact_count(rig.downloads_count);
  float mx = r.x + r.w - 14.0f;
  const float m_cy = r.y + 26.0f;
  const float fw = micro_meas_fn(fav_txt.c_str(), 10.8f, 500);
  micro_text_fn(ctx, mx, m_cy, fav_txt.c_str(), 10.8f, 500,
                rig.favorited_by_me ? colors::kAmber : colors::kMuted, 1, 44.0f);
  mx -= fw + 8.0f;
  draw_comm_star_icon(ctx, mx, m_cy, 10.0f,
                      rig.favorited_by_me ? colors::kAmber : colors::kMuted, rig.favorited_by_me);
  mx -= 12.0f;
  const float dw = micro_meas_fn(dl_txt.c_str(), 10.8f, 500);
  micro_text_fn(ctx, mx, m_cy, dl_txt.c_str(), 10.8f, 500, colors::kMuted, 1, 44.0f);
  mx -= dw + 8.5f;
  draw_download_icon(ctx, mx, m_cy, 8.0f, colors::kMuted);

  const UiRect aud_r{r.x + r.w - 42.0f, r.y + 44.0f, 28.0f, 28.0f};
  const bool hov_aud = aud_r.contains(hx, hy);
  draw_outline_btn(ctx, aud_r, 14.0f,
                   is_live ? 0xFF3C6BE5u : (hov_aud ? colors::kSel : colors::kSheet),
                   is_live ? 0xFF7EA0FFu : (hov_aud ? colors::kBorderMid : colors::kBorderSubtle));
  if (is_live) {
    draw_stop_icon(ctx, aud_r.x + 14.0f, aud_r.y + 14.0f, 9.0f, colors::kText);
  } else {
    draw_play_icon(ctx, aud_r.x + 15.0f, aud_r.y + 14.0f, 5.2f, colors::kText);
  }

  out_hits.push_back({rig.id, rig.slug, rig.author.handle, r, author_r,
                      show_star ? star_r : UiRect{}, aud_r, UiRect{}, UiRect{}});
}

size_t comm_utf8_prev(const std::string& s, size_t pos) noexcept {
  if (pos == 0) return 0;
  --pos;
  while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0u) == 0x80u) --pos;
  return pos;
}

size_t comm_utf8_next(const std::string& s, size_t pos) noexcept {
  const size_t n = s.size();
  if (pos >= n) return n;
  ++pos;
  while (pos < n && (static_cast<unsigned char>(s[pos]) & 0xC0u) == 0x80u) ++pos;
  return pos;
}

void draw_comm_scrollbar(BLContext& ctx, float x, float y, float h, float scroll_y,
                         float max_scroll) {
  if (max_scroll <= 1.0f || h < 24.0f) return;
  const float track_h = h - 8.0f;
  const float ratio = h / (h + max_scroll);
  const float thumb_h = std::clamp(track_h * ratio, 26.0f, track_h);
  const float frac = std::clamp(scroll_y / max_scroll, 0.0f, 1.0f);
  const float ty = y + 4.0f + frac * (track_h - thumb_h);
  ctx.fill_round_rect(BLRoundRect(x, ty, 4.0f, thumb_h, 2.0f), rgba(0x40FFFFFFu));
}

void draw_input_field(
    BLContext& ctx, const UiRect& r, const std::string& text, const char* placeholder, bool focused,
    size_t cursor_pos, size_t sel_anchor,
    std::function<float(const char*, float, int)> meas_fn,
    std::function<void(BLContext&, float, float, const char*, float, int, uint32_t, int, float)>
        text_fn) {
  draw_outline_btn(ctx, r, 6.0f, colors::kRecessed,
                   focused ? colors::kAccBorder : colors::kLine);
  const float pad_x = 10.0f;
  const float inner_x = r.x + pad_x;
  const float inner_w = std::max(16.0f, r.w - pad_x * 2.0f);
  const float cy = r.y + r.h * 0.5f;

  ctx.save();
  ctx.clip_to_rect(BLRect(inner_x - 1.0f, r.y + 2.0f, inner_w + 2.0f, r.h - 4.0f));
  if (text.empty()) {
    text_fn(ctx, inner_x, cy, placeholder, 12.0f, 400, colors::kDim, -1, inner_w);
    if (focused) {
      ctx.fill_rect(BLRect(inner_x, cy - 7.5f, 1.5f, 15.0f), rgba(colors::kAcc2));
    }
  } else {
    const size_t n = text.size();
    const size_t cpos = focused ? std::min(cursor_pos, n) : n;
    const size_t apos = focused ? std::min(sel_anchor, n) : n;
    const float caret_w = meas_fn(text.substr(0, cpos).c_str(), 12.0f, 400);
    float scroll_x = 0.0f;
    if (focused && caret_w > inner_w - 4.0f) {
      scroll_x = caret_w - (inner_w - 4.0f);
    }
    const float tx = inner_x - scroll_x;
    if (focused && apos != cpos) {
      const size_t sa = std::min(apos, cpos);
      const size_t sb = std::max(apos, cpos);
      const float x0 = tx + meas_fn(text.substr(0, sa).c_str(), 12.0f, 400);
      const float x1 = tx + meas_fn(text.substr(0, sb).c_str(), 12.0f, 400);
      ctx.fill_round_rect(BLRoundRect(x0, cy - 8.0f, std::max(2.0f, x1 - x0), 16.0f, 2.5f),
                          rgba(0x663C6BE5u));
    }
    text_fn(ctx, tx, cy, text.c_str(), 12.0f, 400, colors::kText, -1, 4000.0f);
    if (focused) {
      ctx.fill_rect(BLRect(tx + caret_w, cy - 7.5f, 1.5f, 15.0f), rgba(colors::kAcc2));
    }
  }
  ctx.restore();
}

std::vector<std::string> wrap_comm_lines(
    const std::string& text, float max_w, int max_lines,
    std::function<float(const char*, float, int)> meas_fn, float sz, int weight) {
  std::vector<std::string> lines;
  if (text.empty() || max_lines <= 0) return lines;
  size_t pos = 0;
  const size_t n = text.size();
  while (pos < n && static_cast<int>(lines.size()) < max_lines) {
    while (pos < n && text[pos] == ' ') ++pos;
    if (pos >= n) break;
    if (static_cast<int>(lines.size()) + 1 == max_lines) {
      lines.push_back(text.substr(pos));
      break;
    }
    const std::string rest = text.substr(pos);
    if (meas_fn(rest.c_str(), sz, weight) <= max_w) {
      lines.push_back(rest);
      break;
    }
    size_t best_sp = std::string::npos;
    for (size_t k = pos + 1; k < n; ++k) {
      if (text[k] == ' ') {
        if (meas_fn(text.substr(pos, k - pos).c_str(), sz, weight) <= max_w) {
          best_sp = k;
        } else {
          break;
        }
      }
    }
    if (best_sp != std::string::npos) {
      lines.push_back(text.substr(pos, best_sp - pos));
      pos = best_sp + 1;
    } else {
      lines.push_back(rest);
      break;
    }
  }
  return lines;
}

std::string strip_preset_cat_prefix(const std::string& name) {
  if (name.size() > 3 && name[0] == '[') {
    const size_t rb = name.find(']');
    if (rb != std::string::npos && rb <= 16u && rb + 1u < name.size()) {
      size_t start = rb + 1u;
      while (start < name.size() && name[start] == ' ') ++start;
      if (start < name.size()) return name.substr(start);
    }
  }
  return name;
}

int count_active_popover_filters(const UiSnapshot& s) noexcept {
  int n = 0;
  if (!s.community_compat.empty()) ++n;
  if (!s.community_rig_type.empty()) ++n;
  if (s.community_verified_only) ++n;
  if (s.community_featured_only) ++n;
  return n;
}

std::string build_chain_text(const assets::CommunityRigItem& rig) {
  std::string out;
  for (size_t i = 0; i < rig.chain_summary.size() && i < 6u; ++i) {
    if (i > 0) out += " \xE2\x86\x92 ";
    out += rig.chain_summary[i].label;
  }
  return out.empty() ? "Amp \xE2\x86\x92 Cab" : out;
}

}  // namespace

void UiRenderer::draw_community_header_controls(BLContext& ctx) {
  const float div_x = layout_.hdr_undo_btn.x - 9.0f;
  const float btn_w = snap_.community_open ? 104.0f : 96.0f;
  layout_.hdr_community_btn = {div_x - 8.0f - btn_w, 5.0f, btn_w, 24.0f};

  ctx.fill_rect(BLRect(div_x, 9.0f, 1.0f, 16.0f), rgba(colors::kLine));

  const UiRect& cb = layout_.hdr_community_btn;
  const bool hov = cb.contains(hover_x_, hover_y_);
  if (snap_.community_open) {
    draw_outline_btn(ctx, cb, 6.0f, colors::kAccBg, colors::kAccBorder);
    draw_text_line(ctx, cb.x + cb.w * 0.5f, cb.y + cb.h * 0.5f,
                   "\xE2\x86\x90 Back to Rig", 12.0f, 600, colors::kText, 0, cb.w - 10.0f);
  } else {
    draw_outline_btn(ctx, cb, 6.0f, hov ? colors::kSel : colors::kControlBg,
                     hov ? colors::kBorderMid : colors::kBorderSubtle);
    const float tw = measure_text("Community", 12.0f, 500);
    const float gx = cb.x + (cb.w - (tw + 16.0f)) * 0.5f;
    draw_globe_icon(ctx, gx + 5.0f, cb.y + cb.h * 0.5f, 5.0f,
                    hov ? colors::kText : colors::kMuted);
    draw_text_line(ctx, gx + 15.0f, cb.y + cb.h * 0.5f, "Community", 12.0f, 500,
                   hov ? colors::kText : colors::kSoft, -1);
  }

  // Option B: Dedicated 1-click Notifications Bell next to Community (when signed in)
  if (snap_.community_logged_in) {
    layout_.hdr_notif_btn = {cb.x - 6.0f - 26.0f, 5.0f, 26.0f, 24.0f};
    const UiRect& nb = layout_.hdr_notif_btn;
    const bool hov_n = nb.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, nb, 6.0f,
                     comm_notif_pop_open_ ? colors::kSel
                                          : (hov_n ? colors::kSel : colors::kControlBg),
                     comm_notif_pop_open_ ? colors::kAccBorder
                                          : (hov_n ? colors::kBorderMid : colors::kBorderSubtle));
    draw_comm_bell_icon(ctx, nb.x + nb.w * 0.5f, nb.y + nb.h * 0.5f, 13.5f,
                        (comm_notif_pop_open_ || hov_n) ? colors::kText : colors::kSoft);
    if (snap_.community_unread_notifications > 0) {
      const float dx = nb.x + nb.w - 5.0f;
      const float dy = nb.y + 5.0f;
      ctx.fill_circle(BLCircle(dx, dy, 4.6f), rgba(colors::kBar));
      ctx.fill_circle(BLCircle(dx, dy, 3.2f), rgba(colors::kDotDist));
    }
  } else {
    layout_.hdr_notif_btn = {};
    comm_notif_pop_open_ = false;
  }

  if (snap_.community_auditioning) {
    const float bar_w = 408.0f;
    const float bar_x = std::round((layout_.width - bar_w) * 0.5f);
    comm_aud_pill_rect_ = {bar_x, 5.0f, bar_w, 24.0f};
    comm_aud_exit_btn_ = {bar_x + bar_w - 44.0f, 7.0f, 40.0f, 20.0f};
    comm_aud_save_btn_ = {comm_aud_exit_btn_.x - 54.0f, 7.0f, 50.0f, 20.0f};

    draw_outline_btn(ctx, comm_aud_pill_rect_, 6.0f, colors::kAccSoft, colors::kAccBorder);
    ctx.fill_circle(BLCircle(bar_x + 12.0f, 17.0f, 3.0f), rgba(colors::kAcc2));

    const std::string label =
        "Previewing: " + snap_.community_audition_title + " \xC2\xB7 @" +
        snap_.community_audition_author;
    const float max_lbl_w = (comm_aud_save_btn_.x - 8.0f) - (bar_x + 21.0f);
    draw_text_line(ctx, bar_x + 21.0f, 17.0f, label.c_str(), 12.0f, 600, colors::kText, -1,
                   max_lbl_w);

    const bool is_saved = contains_id(snap_.community_saved_ids, snap_.community_audition_rig_id);
    draw_outline_btn(ctx, comm_aud_save_btn_, 5.0f,
                     is_saved ? colors::kGreenBg : colors::kControlBg,
                     is_saved ? colors::kGreenBorder : colors::kBorderSubtle);
    draw_text_line(ctx, comm_aud_save_btn_.x + comm_aud_save_btn_.w * 0.5f, 17.0f,
                   is_saved ? "Saved" : "Save", 12.0f, 600,
                   is_saved ? colors::kGreen : colors::kText, 0);

    draw_outline_btn(ctx, comm_aud_exit_btn_, 5.0f, colors::kControlBg, colors::kBorderSubtle);
    draw_text_line(ctx, comm_aud_exit_btn_.x + comm_aud_exit_btn_.w * 0.5f, 17.0f, "Exit",
                   12.0f, 600, colors::kSoft, 0);
  } else {
    comm_aud_pill_rect_ = {};
    comm_aud_save_btn_ = {};
    comm_aud_exit_btn_ = {};
  }
}

void UiRenderer::draw_community_workspace(BLContext& ctx) {
  const float top_y = kHeaderH;
  const float full_w = layout_.width;
  const float full_h = layout_.height - kHeaderH - kBottomBarH;

  ctx.save();
  ctx.clip_to_rect(BLRect(0.0f, top_y, full_w, full_h));
  ctx.fill_rect(BLRect(0.0f, top_y, full_w, full_h), rgba(colors::kChassis));

  comm_card_hits_.clear();
  comm_tag_chips_.clear();
  comm_load_more_btn_ = {};
  comm_retry_btn_ = {};
  comm_clear_all_btn_ = {};
  comm_back_btn_ = {};
  comm_detail_copy_btn_ = {};
  comm_detail_star_btn_ = {};
  comm_detail_report_btn_ = {};
  comm_detail_web_btn_ = {};
  comm_detail_author_btn_ = {};
  comm_detail_audition_btn_ = {};
  comm_detail_save_btn_ = {};
  comm_prof_copy_btn_ = {};
  comm_prof_edit_btn_ = {};
  comm_prof_signout_btn_ = {};
  comm_prof_name_rect_ = {};
  comm_prof_bio_rect_ = {};
  comm_prof_web_btn_ = {};
  comm_prof_yt_btn_ = {};
  comm_prof_ig_btn_ = {};
  comm_prof_tab_pub_ = {};
  comm_prof_tab_fav_ = {};
  comm_insp_aud_btn_ = {};
  comm_insp_save_btn_ = {};
  comm_insp_detail_btn_ = {};
  comm_insp_author_btn_ = {};
  comm_account_menu_rect_ = {};
  comm_sort_menu_rect_ = {};
  comm_filters_pop_rect_ = {};
  comm_filters_reset_btn_ = {};
  comm_search_clear_btn_ = {};
  comm_fav_filter_btn_ = {};
  comm_sidebar_rect_ = {};
  comm_sidebar_close_btn_ = {};
  comm_sidebar_tab_info_ = {};
  comm_sidebar_tab_comments_ = {};
  comm_sidebar_assets_toggle_ = {};
  comm_comment_input_rect_ = {};
  comm_comment_post_btn_ = {};
  comm_comment_cancel_reply_btn_ = {};
  comm_comment_hits_.clear();

  // Flush debounced Community search (~220 ms)
  if (comm_search_dirty_ms_ != 0u && bridge_ && comm_now_ms() - comm_search_dirty_ms_ >= 220u) {
    comm_search_dirty_ms_ = 0u;
    comm_scroll_y_ = 0.0f;
    bridge_->community_set_extended_filters(
        comm_search_query_, snap_.community_category, snap_.community_sort,
        snap_.community_fav_only, snap_.community_compat, snap_.community_rig_type,
        snap_.community_verified_only, snap_.community_featured_only, snap_.community_tags);
    sync_from_bridge();
  }

  auto text_cb = [this](BLContext& c, float x, float cy, const char* txt, float sz, int w,
                        uint32_t col, int align, float max_w) {
    draw_text_line(c, x, cy, txt, sz, w, col, align, max_w);
  };
  auto micro_text_cb = [this](BLContext& c, float x, float cy, const char* txt, float sz, int w,
                              uint32_t col, int align, float max_w) {
    draw_micro_text_line(c, x, cy, txt, sz, w, col, align, max_w);
  };
  auto meas_cb = [this](const char* txt, float sz, int w) { return measure_text(txt, sz, w); };
  auto micro_meas_cb = [this](const char* txt, float sz, int w) {
    return measure_micro_text(txt, sz, w);
  };

  if (snap_.community_view == 1u) {
    // ------------------------------------------------------------------
    // RIG DETAIL VIEW
    // ------------------------------------------------------------------
    const float bar_h = 38.0f;
    ctx.fill_rect(BLRect(0.0f, top_y, full_w, bar_h), rgba(colors::kBar));
    ctx.fill_rect(BLRect(0.0f, top_y + bar_h - 1.0f, full_w, 1.0f), rgba(colors::kLine));

    comm_back_btn_ = {14.0f, top_y + 7.0f, 104.0f, 24.0f};
    draw_outline_btn(ctx, comm_back_btn_, 6.0f,
                     comm_back_btn_.contains(hover_x_, hover_y_) ? colors::kSel : colors::kControlBg,
                     colors::kBorderSubtle);
    draw_text_line(ctx, comm_back_btn_.x + 52.0f, comm_back_btn_.y + 12.0f,
                   "\xE2\x86\x90 Community", 12.0f, 500, colors::kText, 0);

    const auto& rig = snap_.community_detail_rig;
    const bool is_own_rig =
        snap_.community_logged_in && !rig.id.empty() &&
        ((!snap_.community_user_id.empty() && snap_.community_user_id == rig.author.id) ||
         (!snap_.community_handle.empty() && snap_.community_handle == rig.author.handle) ||
         snap_.community_is_admin);

    comm_detail_edit_btn_ = {};
    comm_detail_copy_btn_ = {};
    comm_detail_web_btn_ = {};

    float right_x = full_w - 14.0f;
    comm_detail_report_btn_ = {right_x - 64.0f, top_y + 7.0f, 64.0f, 24.0f};
    right_x = comm_detail_report_btn_.x - 8.0f;
    if (is_own_rig) {
      comm_detail_edit_btn_ = {right_x - 54.0f, top_y + 7.0f, 54.0f, 24.0f};
      right_x = comm_detail_edit_btn_.x - 8.0f;
    }
    if (!rig.is_private) {
      comm_detail_copy_btn_ = {right_x - 78.0f, top_y + 7.0f, 78.0f, 24.0f};
      right_x = comm_detail_copy_btn_.x - 8.0f;
      comm_detail_web_btn_ = {right_x - 54.0f, top_y + 7.0f, 54.0f, 24.0f};
      right_x = comm_detail_web_btn_.x - 8.0f;
    }
    comm_detail_star_btn_ = {right_x - 66.0f, top_y + 7.0f, 66.0f, 24.0f};

    if (rig.is_private) {
      const UiRect pbadge{comm_back_btn_.x + comm_back_btn_.w + 10.0f, top_y + 8.0f, 58.0f, 22.0f};
      draw_outline_btn(ctx, pbadge, 5.0f, colors::kAccBg, colors::kAccBorder);
      draw_text_line(ctx, pbadge.x + pbadge.w * 0.5f, pbadge.y + 11.0f, "Private", 11.5f, 600,
                     colors::kAcc2, 0);
    }

    const bool hov_dstar = comm_detail_star_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_detail_star_btn_, 6.0f,
                     rig.favorited_by_me ? colors::kAmberBg
                                         : (hov_dstar ? colors::kSel : colors::kControlBg),
                     rig.favorited_by_me ? colors::kAmberBorder
                                         : (hov_dstar ? colors::kBorderMid : colors::kBorderSubtle));
    draw_comm_star_icon(ctx, comm_detail_star_btn_.x + 14.0f, top_y + 19.0f, 11.0f,
                        rig.favorited_by_me ? colors::kAmber
                                            : (hov_dstar ? colors::kText : colors::kMuted),
                        rig.favorited_by_me);
    draw_text_line(ctx, comm_detail_star_btn_.x + 25.0f, top_y + 19.0f,
                   rig.favorited_by_me ? "Starred" : "Star", 11.5f, 500,
                   rig.favorited_by_me ? colors::kAmber : colors::kSoft, -1);

    if (!comm_detail_web_btn_.empty()) {
      const bool hov_dweb = comm_detail_web_btn_.contains(hover_x_, hover_y_);
      draw_outline_btn(ctx, comm_detail_web_btn_, 6.0f,
                       hov_dweb ? colors::kSel : colors::kControlBg,
                       hov_dweb ? colors::kBorderMid : colors::kBorderSubtle);
      draw_text_line(ctx, comm_detail_web_btn_.x + 27.0f, top_y + 19.0f, "Web", 12.0f, 500,
                     hov_dweb ? colors::kText : colors::kSoft, 0);
    }
    if (!comm_detail_copy_btn_.empty()) {
      const bool hov_dcopy = comm_detail_copy_btn_.contains(hover_x_, hover_y_);
      draw_outline_btn(ctx, comm_detail_copy_btn_, 6.0f,
                       hov_dcopy ? colors::kSel : colors::kControlBg,
                       hov_dcopy ? colors::kBorderMid : colors::kBorderSubtle);
      draw_text_line(ctx, comm_detail_copy_btn_.x + 39.0f, top_y + 19.0f, "Copy Link", 12.0f, 500,
                     hov_dcopy ? colors::kText : colors::kSoft, 0);
    }
    if (!comm_detail_edit_btn_.empty()) {
      const bool hov_dedit = comm_detail_edit_btn_.contains(hover_x_, hover_y_);
      draw_outline_btn(ctx, comm_detail_edit_btn_, 6.0f,
                       hov_dedit ? colors::kSel : colors::kControlBg,
                       hov_dedit ? colors::kBorderMid : colors::kBorderSubtle);
      draw_text_line(ctx, comm_detail_edit_btn_.x + 27.0f, top_y + 19.0f, "Edit", 12.0f, 500,
                     hov_dedit ? colors::kText : colors::kSoft, 0);
    }
    const bool hov_drep = comm_detail_report_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_detail_report_btn_, 6.0f,
                     hov_drep ? 0x36F06A6Au : (is_own_rig ? 0x1CF06A6Au : colors::kControlBg),
                     hov_drep ? 0x99F06A6Au : (is_own_rig ? 0x54F06A6Au : colors::kBorderSubtle));
    draw_text_line(ctx, comm_detail_report_btn_.x + 32.0f, top_y + 19.0f,
                   is_own_rig ? "Delete" : "Report", 12.0f, is_own_rig ? 600 : 500,
                   (hov_drep || is_own_rig) ? colors::kRedText : colors::kMuted, 0);

    const float content_y = top_y + bar_h;
    const float content_h = full_h - bar_h;
    const float left_w = std::round(full_w * 0.59f);
    ctx.fill_rect(BLRect(left_w, content_y, 1.0f, content_h), rgba(colors::kLine));

    float left_y = content_y + 16.0f;
    if (!snap_.community_error.empty()) {
      const UiRect er{20.0f, left_y, left_w - 40.0f, 28.0f};
      draw_outline_btn(ctx, er, 6.0f, colors::kAmberBg, colors::kAmberBorder);
      draw_text_line(ctx, er.x + 10.0f, er.y + 14.0f, snap_.community_error.c_str(), 12.0f, 500,
                     colors::kAmber, -1, er.w - 20.0f);
      left_y += 36.0f;
    }

    const UiRect preview_r{20.0f, left_y, left_w - 40.0f, 204.0f};
    draw_card_thumbnail(ctx, preview_r, 8.0f, true, rig, comm_board_cache_);
    ctx.set_stroke_width(1.0);
    ctx.stroke_round_rect(BLRoundRect(preview_r.x + 0.5f, preview_r.y + 0.5f, preview_r.w - 1.0f,
                                      preview_r.h - 1.0f, 8.0f),
                          rgba(colors::kLine));

    float rail_y = preview_r.y + preview_r.h + 16.0f;
    const float rail_w = preview_r.w;
    ctx.fill_rect(BLRect(20.0f, rail_y + 19.0f, rail_w, 2.0f), rgba(colors::kLine));
    const bool has_more_slots = rig.chain_summary.size() > 6u;
    const size_t n_slots = has_more_slots ? 5u : std::min<size_t>(rig.chain_summary.size(), 6u);
    const size_t total_chips = n_slots + (has_more_slots ? 1u : 0u);
    float sx = 20.0f;
    const float chip_gap = 8.0f;
    const float chip_w =
        total_chips > 0 ? std::min(96.0f, (rail_w - chip_gap * (total_chips - 1)) / total_chips)
                        : 84.0f;
    for (size_t i = 0; i < n_slots; ++i) {
      const auto& cs = rig.chain_summary[i];
      const UiRect cr{sx, rail_y, chip_w, 40.0f};
      draw_outline_btn(ctx, cr, 6.0f, cs.is_missing_risk ? colors::kAmberBg : colors::kFaceplate,
                       cs.is_missing_risk ? colors::kAmberBorder : colors::kLine);
      draw_text_line(ctx, cr.x + 8.0f, cr.y + 13.0f, cs.label.c_str(), 12.0f, 600,
                     cs.is_missing_risk ? colors::kAmber : colors::kText, -1, cr.w - 14.0f);
      draw_text_line(ctx, cr.x + 8.0f, cr.y + 28.0f,
                     cs.is_missing_risk ? "Optional" : (cs.enabled ? "Active" : "Off"), 11.5f, 400,
                     cs.is_missing_risk ? colors::kAmber : colors::kMuted, -1, cr.w - 14.0f);
      sx += chip_w + chip_gap;
    }
    if (has_more_slots) {
      const UiRect cr{sx, rail_y, chip_w, 40.0f};
      draw_outline_btn(ctx, cr, 6.0f, colors::kControlBg, colors::kLine);
      const std::string more_lbl = "+" + std::to_string(rig.chain_summary.size() - n_slots) + " more";
      draw_text_line(ctx, cr.x + cr.w * 0.5f, cr.y + 20.0f, more_lbl.c_str(), 11.5f, 600,
                     colors::kSoft, 0, cr.w - 8.0f);
    }

    float note_y = rail_y + 56.0f;
    if (!rig.note.empty()) {
      const auto note_lines = wrap_comm_lines(rig.note, left_w - 40.0f, 6, meas_cb, 12.8f, 400);
      for (const auto& nl : note_lines) {
        draw_text_line(ctx, 20.0f, note_y, nl.c_str(), 12.8f, 400, colors::kSoft, -1,
                       left_w - 40.0f);
        note_y += 18.0f;
      }
      note_y += 8.0f;
    }
    if (!rig.tags.empty()) {
      float tag_x = 20.0f;
      for (const auto& t : rig.tags) {
        const std::string up = to_upper_ascii(t);
        const float pw = micro_meas_cb(up.c_str(), 9.2f, 650) + 11.0f;
        if (tag_x + pw > left_w - 20.0f) break;
        tag_x += draw_subtle_tag_pill(ctx, tag_x, note_y + 4.0f, up, false, micro_meas_cb,
                                      micro_text_cb) +
                 6.0f;
      }
      note_y += 22.0f;
    }
    if (!rig.gear_meta.empty()) {
      const float gw =
          std::min(left_w - 40.0f, measure_text(rig.gear_meta.c_str(), 12.0f, 500) + 18.0f);
      const UiRect gr{20.0f, note_y, gw, 24.0f};
      draw_outline_btn(ctx, gr, 5.0f, colors::kControlBg, colors::kLine);
      draw_text_line(ctx, gr.x + 9.0f, gr.y + 12.0f, rig.gear_meta.c_str(), 12.0f, 500,
                     colors::kMuted, -1, gw - 16.0f);
    }

    const float rx = left_w + 20.0f;
    const float rw = full_w - left_w - 40.0f;
    ctx.fill_circle(BLCircle(rx + 4.0f, content_y + 29.0f, 3.5f), rgba(cat_dot_for(rig.category)));
    draw_text_line(ctx, rx + 14.0f, content_y + 29.0f,
                   rig.title.empty() ? (snap_.community_detail_loading ? "Loading rig..." : "Rig unavailable")
                                     : rig.title.c_str(),
                   18.0f, 700, colors::kText, -1, rw - 16.0f);

    const std::string stats_line =
        std::to_string(rig.downloads_count) + " downloads  \xC2\xB7  " +
        std::to_string(rig.favorites_count) + " stars";
    draw_text_line(ctx, rx, content_y + 52.0f, stats_line.c_str(), 12.0f, 400, colors::kMuted, -1,
                   rw);

    comm_detail_author_btn_ = {rx, content_y + 70.0f, rw, 44.0f};
    if (comm_detail_author_btn_.contains(hover_x_, hover_y_)) {
      ctx.fill_rect(BLRect(rx, content_y + 70.0f, rw, 44.0f), rgba(colors::kHoverRow));
    }
    ctx.fill_rect(BLRect(rx, content_y + 70.0f, rw, 1.0f), rgba(colors::kLine));
    ctx.fill_rect(BLRect(rx, content_y + 114.0f, rw, 1.0f), rgba(colors::kLine));
    draw_avatar_circle(ctx, rx + 18.0f, content_y + 92.0f, 14.0f, rig.author.handle,
                       rig.author.avatar_url, snap_.community_avatar_paths, comm_avatar_cache_,
                       micro_text_cb);
    draw_text_line(ctx, rx + 40.0f, content_y + 85.0f,
                   rig.author.display_name.empty() ? rig.author.handle.c_str()
                                                   : rig.author.display_name.c_str(),
                   12.5f, 600, colors::kText, -1, rw - 110.0f);
    draw_text_line(ctx, rx + 40.0f, content_y + 100.0f, ("@" + rig.author.handle).c_str(), 12.0f,
                   400, colors::kMuted, -1, rw - 110.0f);
    draw_text_line(ctx, rx + rw, content_y + 92.0f, "Profile \xE2\x80\xBA", 12.0f, 500,
                   colors::kAcc2, 1);

    const float btn_w = (rw - 10.0f) * 0.5f;
    comm_detail_audition_btn_ = {rx, content_y + 128.0f, btn_w, 32.0f};
    comm_detail_save_btn_ = {rx + btn_w + 10.0f, content_y + 128.0f, btn_w, 32.0f};
    const bool is_live =
        snap_.community_auditioning && snap_.community_audition_rig_id == rig.id;
    const bool is_saved = contains_id(snap_.community_saved_ids, rig.id);
    const bool hov_daud = comm_detail_audition_btn_.contains(hover_x_, hover_y_);
    const bool hov_dsav = comm_detail_save_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_detail_audition_btn_, 7.0f,
                     is_live ? 0xFF3C6BE5u : (hov_daud ? 0xFF3152A4u : colors::kAccBg),
                     colors::kAccBorder);
    draw_text_line(ctx, comm_detail_audition_btn_.x + btn_w * 0.5f, content_y + 144.0f,
                   is_live ? "Live" : "Audition Live", 12.0f, 600, colors::kText, 0);
    draw_outline_btn(ctx, comm_detail_save_btn_, 7.0f,
                     is_saved ? colors::kGreenBg : (hov_dsav ? colors::kSel : colors::kControlBg),
                     is_saved ? colors::kGreenBorder
                              : (hov_dsav ? colors::kBorderMid : colors::kBorderSubtle));
    draw_text_line(ctx, comm_detail_save_btn_.x + btn_w * 0.5f, content_y + 144.0f,
                   is_saved ? "Saved" : "Save Preset", 12.0f, 600,
                   is_saved ? colors::kGreen : colors::kText, 0);

    float ay = content_y + 182.0f;
    draw_text_line(ctx, rx, ay, "Chain & Assets", 12.0f, 600, colors::kSoft, -1);
    ay += 12.0f;
    ctx.fill_rect(BLRect(rx, ay, rw, 1.0f), rgba(colors::kLine));
    ay += 18.0f;
    draw_text_line(ctx, rx, ay, "Built-in NamStage gear", 12.0f, 600, colors::kGreen, -1);
    ay += 16.0f;
    draw_text_line(ctx, rx, ay, "Native modules included directly.", 12.0f, 400, colors::kMuted, -1);
    ay += 24.0f;
    if (rig.is_private && rig.has_bundle) {
      draw_text_line(ctx, rx, ay, "Private Vault bundle (.namrig)", 12.0f, 600, colors::kAcc2, -1,
                     rw);
      ay += 16.0f;
      draw_text_line(ctx, rx, ay, "Includes custom .nam captures & IRs.", 12.0f, 400, colors::kMuted,
                     -1, rw);
      ay += 24.0f;
    }
    for (const auto& tr : rig.tone3000_refs) {
      draw_text_line(ctx, rx, ay, ("TONE3000: " + tr.title).c_str(), 12.0f, 600, colors::kAcc2, -1,
                     rw);
      ay += 16.0f;
      const std::string sub =
          (tr.creator.empty() ? "Auto-fetched capture" : ("@" + tr.creator + " (auto-fetched)"));
      draw_text_line(ctx, rx, ay, sub.c_str(), 12.0f, 400, colors::kMuted, -1, rw);
      ay += 24.0f;
    }
    if (rig.has_external_plugins) {
      std::vector<std::string> missing_names;
      std::vector<std::string> installed_names;
      for (const auto& ep : rig.external_plugins) {
        bool found = false;
        for (const auto& cat : snap_.ext_fx_catalog) {
          if ((!ep.uid.empty() && cat.uid == ep.uid) ||
              (!ep.name.empty() && cat.name == ep.name)) {
            found = true;
            break;
          }
        }
        if (found) installed_names.push_back(ep.name);
        else missing_names.push_back(ep.name);
      }
      if (!missing_names.empty() || rig.external_plugins.empty()) {
        const std::string ext_name =
            missing_names.empty() ? "External VST3/AU" : missing_names.front();
        const std::string extra =
            missing_names.size() > 1u ? (" (+" + std::to_string(missing_names.size() - 1u) + " more)")
                                      : std::string();
        const UiRect warn_r{rx, ay - 6.0f, rw, 48.0f};
        draw_outline_btn(ctx, warn_r, 7.0f, colors::kAmberBg, colors::kAmberBorder);
        draw_text_line(ctx, rx + 10.0f, ay + 9.0f,
                       ("Missing VST3/AU: " + ext_name + extra).c_str(), 12.0f, 600,
                       colors::kAmber, -1, rw - 20.0f);
        draw_text_line(ctx, rx + 10.0f, ay + 26.0f,
                       "Loads bypassed so the rest of the rig still plays.", 12.0f, 400,
                       colors::kSoft, -1, rw - 20.0f);
      } else if (!installed_names.empty()) {
        const std::string ext_name = installed_names.front();
        const std::string extra =
            installed_names.size() > 1u
                ? (" (+" + std::to_string(installed_names.size() - 1u) + " more)")
                : std::string();
        const UiRect ok_r{rx, ay - 6.0f, rw, 48.0f};
        draw_outline_btn(ctx, ok_r, 7.0f, colors::kGreenBg, colors::kGreenBorder);
        draw_text_line(ctx, rx + 10.0f, ay + 9.0f,
                       ("VST3/AU installed: " + ext_name + extra).c_str(), 12.0f, 600,
                       colors::kGreen, -1, rw - 20.0f);
        draw_text_line(ctx, rx + 10.0f, ay + 26.0f, "Ready to load automatically.", 12.0f, 400,
                       colors::kSoft, -1, rw - 20.0f);
      }
    }
  } else if (snap_.community_view == 2u) {
    // ------------------------------------------------------------------
    // CREATOR PROFILE VIEW (proportional 15px regular initial + Favorites tab)
    // ------------------------------------------------------------------
    const float bar_h = 38.0f;
    ctx.fill_rect(BLRect(0.0f, top_y, full_w, bar_h), rgba(colors::kBar));
    ctx.fill_rect(BLRect(0.0f, top_y + bar_h - 1.0f, full_w, 1.0f), rgba(colors::kLine));

    comm_back_btn_ = {14.0f, top_y + 7.0f, 104.0f, 24.0f};
    draw_outline_btn(ctx, comm_back_btn_, 6.0f, colors::kControlBg, colors::kBorderSubtle);
    draw_text_line(ctx, comm_back_btn_.x + 52.0f, top_y + 19.0f, "\xE2\x86\x90 Community", 12.0f,
                   500, colors::kText, 0);

    const auto& prof = snap_.community_profile;
    const bool is_own_prof =
        snap_.community_logged_in && !prof.handle.empty() && prof.handle == snap_.community_handle;
    float right_edge = full_w - 14.0f;
    if (is_own_prof) {
      comm_prof_signout_btn_ = {right_edge - 76.0f, top_y + 7.0f, 76.0f, 24.0f};
      const bool hov_so = comm_prof_signout_btn_.contains(hover_x_, hover_y_);
      draw_outline_btn(ctx, comm_prof_signout_btn_, 6.0f,
                       hov_so ? colors::kRedBg : colors::kControlBg,
                       hov_so ? colors::kRedBorder : colors::kBorderSubtle);
      draw_text_line(ctx, comm_prof_signout_btn_.x + 38.0f, top_y + 19.0f, "Sign Out", 12.0f, 500,
                     hov_so ? colors::kRedText : colors::kSoft, 0);
      right_edge = comm_prof_signout_btn_.x - 8.0f;
    }
    const std::string purl = "namstage.com/@" + prof.handle;
    const float pw = std::min(240.0f, measure_text(purl.c_str(), 12.0f, 500) + 24.0f);
    comm_prof_copy_btn_ = {right_edge - pw, top_y + 7.0f, pw, 24.0f};
    draw_outline_btn(ctx, comm_prof_copy_btn_, 6.0f, colors::kControlBg, colors::kBorderSubtle);
    draw_text_line(ctx, comm_prof_copy_btn_.x + pw * 0.5f, top_y + 19.0f, purl.c_str(), 12.0f, 500,
                   colors::kSoft, 0, pw - 12.0f);
    if (is_own_prof) {
      right_edge = comm_prof_copy_btn_.x - 8.0f;
      comm_prof_edit_btn_ = {right_edge - 88.0f, top_y + 7.0f, 88.0f, 24.0f};
      const bool hov_ed = comm_prof_edit_btn_.contains(hover_x_, hover_y_);
      draw_outline_btn(ctx, comm_prof_edit_btn_, 6.0f,
                       hov_ed ? colors::kSel : colors::kControlBg,
                       hov_ed ? colors::kBorderMid : colors::kBorderSubtle);
      draw_text_line(ctx, comm_prof_edit_btn_.x + 44.0f, top_y + 19.0f, "Edit Profile", 12.0f, 500,
                     hov_ed ? colors::kText : colors::kSoft, 0);
    }

    const float hy = top_y + bar_h;
    const bool has_socials = !prof.website_url.empty() || !prof.youtube_url.empty() ||
                             !prof.instagram_url.empty();
    const float hh = has_socials ? 104.0f : 86.0f;
    ctx.fill_rect(BLRect(0.0f, hy, full_w, hh), rgba(colors::kFaceplate));
    ctx.fill_rect(BLRect(0.0f, hy + hh - 1.0f, full_w, 1.0f), rgba(colors::kLine));

    comm_prof_avatar_rect_ = {18.0f, hy + (hh - 48.0f) * 0.5f, 48.0f, 48.0f};
    draw_avatar_circle(ctx, 42.0f, hy + hh * 0.5f, 24.0f, prof.handle, prof.avatar_url,
                       snap_.community_avatar_paths, comm_avatar_cache_, micro_text_cb);
    if (is_own_prof && comm_prof_avatar_rect_.contains(hover_x_, hover_y_)) {
      ctx.fill_circle(BLCircle(42.0f, hy + hh * 0.5f, 24.0f), rgba(0xA60E0D0Cu));
      draw_micro_text_line(ctx, 42.0f, hy + hh * 0.5f, "Edit", 11.0f, 600, colors::kText, 0);
    }

    const float name_y = has_socials ? (hy + 26.0f) : (hy + 30.0f);
    const std::string dname = prof.display_name.empty() ? prof.handle : prof.display_name;
    const float dname_w = std::min(360.0f, measure_text(dname.c_str(), 17.0f, 700));
    float hx_after = 82.0f + dname_w + 10.0f;
    const std::string handle_txt = "@" + prof.handle;
    const float handle_w = std::min(160.0f, measure_text(handle_txt.c_str(), 12.5f, 400));
    float name_end_x = hx_after + handle_w;
    if (prof.is_verified) {
      const float badge_w = micro_meas_cb("REAPERTIPS", 9.2f, 650) + 11.0f;
      name_end_x += 10.0f + badge_w;
    }
    if (is_own_prof) {
      comm_prof_name_rect_ = {78.0f, name_y - 12.0f, (name_end_x - 78.0f) + 28.0f, 24.0f};
    }
    const bool hov_name = is_own_prof && comm_prof_name_rect_.contains(hover_x_, hover_y_);
    draw_text_line(ctx, 82.0f, name_y, dname.c_str(), 17.0f, 700, colors::kText, -1, 360.0f);
    draw_text_line(ctx, hx_after, name_y, handle_txt.c_str(), 12.5f, 400,
                   hov_name ? colors::kSoft : colors::kMuted, -1, 160.0f);
    if (prof.is_verified) {
      hx_after += handle_w + 10.0f;
      draw_subtle_tag_pill(ctx, hx_after, name_y, "REAPERTIPS", true, micro_meas_cb,
                           micro_text_cb);
    }
    if (hov_name) {
      draw_pencil_icon(ctx, name_end_x + 14.0f, name_y, 11.0f, colors::kSoft);
    }

    const std::string bio_txt = prof.bio.empty() ? "NamStage tone creator." : prof.bio;
    const float bio_y = name_y + 22.0f;
    const float bio_w = std::min(520.0f, measure_text(bio_txt.c_str(), 12.5f, 400));
    if (is_own_prof) {
      comm_prof_bio_rect_ = {78.0f, bio_y - 10.0f, bio_w + 30.0f, 20.0f};
    }
    const bool hov_bio = is_own_prof && comm_prof_bio_rect_.contains(hover_x_, hover_y_);
    draw_text_line(ctx, 82.0f, bio_y, bio_txt.c_str(), 12.5f, 400,
                   hov_bio ? colors::kText : colors::kSoft, -1, 520.0f);
    if (hov_bio) {
      draw_pencil_icon(ctx, 82.0f + bio_w + 14.0f, bio_y, 10.5f, colors::kSoft);
    }

    if (has_socials) {
      float sx_p = 82.0f;
      const float sy_p = hy + 68.0f;
      auto draw_soc = [&](UiRect& out_r, const char* lbl, int kind) {
        const float sw = measure_text(lbl, 12.0f, 500) + 30.0f;
        out_r = {sx_p, sy_p, sw, 22.0f};
        const bool hov_s = out_r.contains(hover_x_, hover_y_);
        draw_outline_btn(ctx, out_r, 5.0f, hov_s ? colors::kSel : colors::kControlBg,
                         hov_s ? colors::kBorderMid : colors::kBorderSubtle);
        const uint32_t scol = hov_s ? colors::kText : colors::kMuted;
        if (kind == 0) draw_globe_icon(ctx, sx_p + 12.0f, sy_p + 11.0f, 5.2f, scol);
        else if (kind == 1) draw_youtube_icon(ctx, sx_p + 12.5f, sy_p + 11.0f, 12.5f, scol);
        else draw_instagram_icon(ctx, sx_p + 12.0f, sy_p + 11.0f, 10.8f, scol);
        draw_text_line(ctx, sx_p + 23.0f, sy_p + 11.0f, lbl, 12.0f, 500,
                       hov_s ? colors::kText : colors::kSoft, -1);
        sx_p += sw + 7.0f;
      };
      if (!prof.website_url.empty()) draw_soc(comm_prof_web_btn_, "Website", 0);
      if (!prof.youtube_url.empty()) draw_soc(comm_prof_yt_btn_, "YouTube", 1);
      if (!prof.instagram_url.empty()) draw_soc(comm_prof_ig_btn_, "Instagram", 2);
    }

    auto draw_stat = [&](float cx, const std::string& val, const char* lbl) {
      draw_text_line(ctx, cx, hy + 34.0f, val.c_str(), 16.0f, 700, colors::kText, 1);
      draw_text_line(ctx, cx, hy + 54.0f, lbl, 12.0f, 400, colors::kMuted, 1);
    };
    draw_stat(full_w - 22.0f, std::to_string(prof.total_favorites), "Stars");
    draw_stat(full_w - 102.0f, format_compact_count(prof.total_downloads), "Downloads");
    draw_stat(full_w - 188.0f, std::to_string(prof.rigs_count), "Rigs");

    const float ty = hy + hh;
    const std::string pub_lbl = "Published Rigs (" + std::to_string(prof.rigs_count) + ")";
    const float pub_w = measure_text(pub_lbl.c_str(), 12.5f, 600) + 8.0f;
    comm_prof_tab_pub_ = {16.0f, ty + 8.0f, pub_w, 28.0f};
    draw_text_line(ctx, comm_prof_tab_pub_.x, ty + 21.0f, pub_lbl.c_str(), 12.5f,
                   comm_prof_tab_ == 0 ? 600 : 500,
                   comm_prof_tab_ == 0 ? colors::kText : colors::kMuted, -1);
    if (comm_prof_tab_ == 0) {
      ctx.fill_rect(BLRect(comm_prof_tab_pub_.x, ty + 35.0f, pub_w - 6.0f, 2.0f),
                    rgba(colors::kAcc2));
    }
    if (is_own_prof) {
      const std::string fav_lbl =
          "Favorites (" + std::to_string(snap_.community_profile_favorites.size()) + ")";
      const float fw = measure_text(fav_lbl.c_str(), 12.5f, 600) + 8.0f;
      comm_prof_tab_fav_ = {comm_prof_tab_pub_.x + pub_w + 18.0f, ty + 8.0f, fw, 28.0f};
      draw_text_line(ctx, comm_prof_tab_fav_.x, ty + 21.0f, fav_lbl.c_str(), 12.5f,
                     comm_prof_tab_ == 1 ? 600 : 500,
                     comm_prof_tab_ == 1 ? colors::kText : colors::kMuted, -1);
      if (comm_prof_tab_ == 1) {
        ctx.fill_rect(BLRect(comm_prof_tab_fav_.x, ty + 35.0f, fw - 6.0f, 2.0f),
                      rgba(colors::kAcc2));
      }
    }
    ctx.fill_rect(BLRect(0.0f, ty + 37.0f, full_w, 1.0f), rgba(colors::kLine));

    const auto& grid_items =
        (is_own_prof && comm_prof_tab_ == 1) ? snap_.community_profile_favorites : prof.rigs.items;
    const float grid_clip_y = ty + 38.0f;
    const float grid_clip_h = std::max(40.0f, (top_y + full_h) - grid_clip_y);
    comm_prof_grid_y_ = grid_clip_y;
    const float prof_sb_w = snap_.community_sidebar_open
                                ? std::clamp(comm_sidebar_w_, 330.0f,
                                             std::min(440.0f, full_w * 0.44f))
                                : 0.0f;
    const float prof_grid_w = full_w - prof_sb_w;
    ctx.save();
    ctx.clip_to_rect(BLRect(0.0f, grid_clip_y, prof_grid_w, grid_clip_h));
    if (grid_items.empty()) {
      comm_prof_max_scroll_y_ = 0.0f;
      comm_prof_scroll_y_ = 0.0f;
      draw_text_line(ctx, prof_grid_w * 0.5f, grid_clip_y + 100.0f,
                     snap_.community_profile_loading
                         ? "Loading profile..."
                         : (comm_prof_tab_ == 1 ? "No favorites yet." : "No published rigs yet."),
                     13.5f, 500, colors::kMuted, 0);
    } else {
      const float card_gap = 14.0f;
      const size_t cols = static_cast<size_t>(
          std::clamp(static_cast<int>(std::floor((prof_grid_w - 32.0f + card_gap) / 252.0f)), 2, 7));
      const float card_w = (prof_grid_w - 32.0f - card_gap * static_cast<float>(cols - 1u)) /
                           static_cast<float>(cols);
      const float card_h = 214.0f;
      const size_t rows = (grid_items.size() + cols - 1u) / cols;
      const float total_h = 14.0f + static_cast<float>(rows) * (card_h + card_gap) + 16.0f;
      comm_prof_max_scroll_y_ = std::max(0.0f, total_h - grid_clip_h);
      comm_prof_scroll_y_ = std::clamp(comm_prof_scroll_y_, 0.0f, comm_prof_max_scroll_y_);
      const float grid_y = grid_clip_y + 14.0f - comm_prof_scroll_y_;
      for (size_t i = 0; i < grid_items.size(); ++i) {
        const size_t col = i % cols;
        const size_t row = i / cols;
        const UiRect cr{16.0f + static_cast<float>(col) * (card_w + card_gap),
                        grid_y + static_cast<float>(row) * (card_h + card_gap), card_w, card_h};
        if (cr.y + cr.h < grid_clip_y - 20.0f || cr.y > grid_clip_y + grid_clip_h + 20.0f) continue;
        const auto& item = grid_items[i];
        draw_community_rig_card(
            ctx, cr, item, comm_board_cache_, snap_.community_avatar_paths, comm_avatar_cache_,
            hover_x_, hover_y_,
            snap_.community_auditioning && snap_.community_audition_rig_id == item.id,
            contains_id(snap_.community_saved_ids, item.id),
            snap_.community_sidebar_open && snap_.community_detail_rig.id == item.id,
            comm_card_hits_, meas_cb, micro_meas_cb, text_cb, micro_text_cb);
      }
      draw_comm_scrollbar(ctx, prof_grid_w - 7.0f, grid_clip_y, grid_clip_h, comm_prof_scroll_y_,
                          comm_prof_max_scroll_y_);
    }
    ctx.restore();
    if (snap_.community_sidebar_open && prof_sb_w > 10.0f) {
      draw_community_detail_sidebar(ctx, {prof_grid_w, grid_clip_y, prof_sb_w, grid_clip_h});
    }
  } else {
    // ------------------------------------------------------------------
    // COMMUNITY FEED VIEW (Exact Tone3000 Framed Toolbar + Option A)
    // ------------------------------------------------------------------
    const float row1_h = 42.0f;
    const float pad_x = 14.0f;

    // Pre-compute Row 2 (tags) height so toolbar bottom hairline is exact
    const float tag_toggle_w = 24.0f;
    const float tag_h = 22.0f;
    const float tag_gap = 5.0f;
    const float tag_area_w = full_w - pad_x * 2.0f - tag_toggle_w - 6.0f;
    struct TagLayout {
      UiRect rect;
      std::string label;
    };
    std::vector<TagLayout> tag_layouts;
    float tx = pad_x;
    float ty = top_y + row1_h + 7.0f;
    int tag_rows = 1;
    for (const char* t : kAllCommTags) {
      const float cw = measure_text(t, 12.0f, 500) + 16.0f;
      if (comm_tags_expanded_ && tx > pad_x && tx + cw > pad_x + tag_area_w) {
        tx = pad_x;
        ty += tag_h + tag_gap;
        ++tag_rows;
      }
      tag_layouts.push_back({{tx, ty, cw, tag_h}, t});
      tx += cw + tag_gap;
    }
    const float row2_h = comm_tags_expanded_
                             ? (static_cast<float>(tag_rows) * tag_h +
                                static_cast<float>(tag_rows - 1) * tag_gap + 14.0f)
                             : 36.0f;
    const float tb_h = row1_h + row2_h;

    ctx.fill_rect(BLRect(0.0f, top_y, full_w, tb_h), rgba(colors::kBar));
    ctx.fill_rect(BLRect(0.0f, top_y + row1_h - 1.0f, full_w, 1.0f), rgba(colors::kBorderFaint));
    ctx.fill_rect(BLRect(0.0f, top_y + tb_h - 1.0f, full_w, 1.0f), rgba(colors::kBorderMid));

    // ---- Row 1 ----
    const float r1_y = top_y + 8.0f;
    const float r1_cy = r1_y + 13.0f;

    // 1. Search Box + Clear + Favorites Star
    comm_search_rect_ = {pad_x, r1_y, 166.0f, 26.0f};
    const bool s_active =
        (comm_focus_field_ == 1) || !comm_search_query_.empty() || snap_.community_fav_only;
    draw_outline_btn(ctx, comm_search_rect_, 5.5f, colors::kControlBg,
                     s_active ? colors::kAccBorder : colors::kBorderSubtle);
    draw_comm_search_icon(ctx, comm_search_rect_.x + 12.0f, r1_cy, 11.0f,
                          s_active ? colors::kSoft : colors::kMuted);
    comm_fav_filter_btn_ = {comm_search_rect_.x + comm_search_rect_.w - 23.0f, r1_y + 3.0f, 20.0f,
                            20.0f};
    const bool hov_fav_f = comm_fav_filter_btn_.contains(hover_x_, hover_y_);
    draw_comm_star_icon(ctx, comm_fav_filter_btn_.x + 10.0f, r1_cy, 11.5f,
                        snap_.community_fav_only ? colors::kAmber
                                                 : (hov_fav_f ? colors::kText : colors::kMuted),
                        snap_.community_fav_only);
    float s_right = comm_fav_filter_btn_.x - 2.0f;
    if (!comm_search_query_.empty()) {
      comm_search_clear_btn_ = {s_right - 19.0f, r1_y + 2.0f, 19.0f, 22.0f};
      const bool hov_clr = comm_search_clear_btn_.contains(hover_x_, hover_y_);
      draw_comm_close_icon(ctx, comm_search_clear_btn_.x + 9.5f, r1_cy, 8.5f,
                           hov_clr ? colors::kText : colors::kMuted);
      s_right = comm_search_clear_btn_.x - 2.0f;
    }
    const float stx = comm_search_rect_.x + 24.0f;
    const float smw = std::max(24.0f, s_right - stx);
    ctx.save();
    ctx.clip_to_rect(BLRect(stx - 1.0f, r1_y + 2.0f, smw + 2.0f, 22.0f));
    if (comm_search_query_.empty()) {
      draw_text_line(ctx, stx, r1_cy, "Search rigs...", 12.0f, 400, colors::kDim, -1, smw);
      if (comm_focus_field_ == 1) {
        ctx.fill_rect(BLRect(stx, r1_y + 5.0f, 1.5f, 16.0f), rgba(colors::kAcc2));
      }
    } else {
      const size_t sn = comm_search_query_.size();
      const size_t cpos = (comm_focus_field_ == 1) ? std::min(text_cursor_, sn) : sn;
      const size_t apos = (comm_focus_field_ == 1) ? std::min(text_sel_anchor_, sn) : sn;
      const float caret_w = measure_text(comm_search_query_.substr(0, cpos).c_str(), 12.0f, 500);
      float sx_scroll = 0.0f;
      if (comm_focus_field_ == 1 && caret_w > smw - 4.0f) {
        sx_scroll = caret_w - (smw - 4.0f);
      }
      const float draw_x = stx - sx_scroll;
      if (comm_focus_field_ == 1 && apos != cpos) {
        const size_t sa = std::min(apos, cpos);
        const size_t sb = std::max(apos, cpos);
        const float x0 = draw_x + measure_text(comm_search_query_.substr(0, sa).c_str(), 12.0f, 500);
        const float x1 = draw_x + measure_text(comm_search_query_.substr(0, sb).c_str(), 12.0f, 500);
        ctx.fill_round_rect(BLRoundRect(x0, r1_cy - 8.0f, std::max(2.0f, x1 - x0), 16.0f, 2.5f),
                            rgba(0x663C6BE5u));
      }
      draw_text_line(ctx, draw_x, r1_cy, comm_search_query_.c_str(), 12.0f, 500, colors::kText, -1,
                     2000.0f);
      if (comm_focus_field_ == 1) {
        ctx.fill_rect(BLRect(draw_x + caret_w, r1_y + 5.0f, 1.5f, 16.0f), rgba(colors::kAcc2));
      }
    }
    ctx.restore();

    // 2. Framed Recessed Segmented Style Bar (exact Tone3000)
    float seg_x = comm_search_rect_.x + comm_search_rect_.w + 7.0f;
    float seg_inner_w = 0.0f;
    std::array<float, 6> pill_ws{};
    for (size_t i = 0; i < kFeedCatPills.size(); ++i) {
      const bool active = (snap_.community_category == kFeedCatPills[i].key);
      const float lw = measure_text(kFeedCatPills[i].label, 12.0f, active ? 600 : 500);
      pill_ws[i] = lw + (kFeedCatPills[i].dot ? 23.0f : 14.0f);
      seg_inner_w += pill_ws[i] + (i > 0 ? 1.0f : 0.0f);
    }
    const UiRect seg_box{seg_x, r1_y, seg_inner_w + 4.0f, 26.0f};
    draw_outline_btn(ctx, seg_box, 6.0f, colors::kRecessed, colors::kBorderSubtle);
    float px = seg_box.x + 2.0f;
    for (size_t i = 0; i < kFeedCatPills.size(); ++i) {
      const auto& spec = kFeedCatPills[i];
      const bool active = (snap_.community_category == spec.key);
      comm_cat_pills_[i] = {px, r1_y + 2.0f, pill_ws[i], 22.0f};
      const bool hov = comm_cat_pills_[i].contains(hover_x_, hover_y_);
      if (active) {
        draw_outline_btn(ctx, comm_cat_pills_[i], 4.5f, colors::kAccBg, colors::kAccBorder);
      } else if (hov) {
        ctx.fill_round_rect(BLRoundRect(px, r1_y + 2.0f, pill_ws[i], 22.0f, 4.5f),
                            rgba(colors::kHoverRow));
      }
      float lx = px + 7.0f;
      if (spec.dot) {
        ctx.fill_circle(BLCircle(lx + 2.5f, r1_cy, 2.5f),
                        rgba(active ? spec.dot : ((spec.dot & 0x00FFFFFFu) | 0xCC000000u)));
        lx += 9.5f;
      }
      draw_text_line(ctx, lx, r1_cy, spec.label, 12.0f, active ? 600 : 500,
                     active ? colors::kText : (hov ? colors::kSoft : colors::kMuted), -1);
      px += pill_ws[i] + 1.0f;
    }

    // 3. Framed Sort Dropdown with exact Tone3000 stroked V-chevron
    const std::string sort_lbl = sort_label_for(snap_.community_sort);
    const float sort_w = std::max(80.0f, measure_text(sort_lbl.c_str(), 12.0f, 500) + 29.0f);
    comm_sort_btn_ = {seg_box.x + seg_box.w + 7.0f, r1_y, sort_w, 26.0f};
    const bool hov_sd = comm_sort_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_sort_btn_, 5.5f,
                     (hov_sd || comm_sort_menu_open_) ? colors::kSel : colors::kControlBg,
                     comm_sort_menu_open_
                         ? colors::kAccBorder
                         : (hov_sd ? colors::kBorderMid : colors::kBorderSubtle));
    draw_text_line(ctx, comm_sort_btn_.x + 9.0f, r1_cy, sort_lbl.c_str(), 12.0f, 500,
                   colors::kSoft, -1);
    draw_comm_chevron(ctx, comm_sort_btn_.x + sort_w - 11.0f, r1_cy, 9.0f, 0, colors::kMuted);

    // 4. Exact Tone3000 2-Line Sliders Filter Button
    const int fcnt = count_active_popover_filters(snap_);
    const float fb_w = (fcnt > 0) ? 38.0f : 26.0f;
    comm_filters_btn_ = {comm_sort_btn_.x + comm_sort_btn_.w + 6.0f, r1_y, fb_w, 26.0f};
    const bool f_act = comm_filters_open_ || fcnt > 0;
    const bool hov_fb = comm_filters_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_filters_btn_, 5.5f,
                     f_act ? colors::kAccBg : (hov_fb ? colors::kSel : colors::kControlBg),
                     f_act ? colors::kAccBorder
                           : (hov_fb ? colors::kBorderMid : colors::kBorderSubtle));
    const uint32_t fcol = f_act ? colors::kText : (hov_fb ? colors::kSoft : colors::kMuted);
    const uint32_t fknob_bg = f_act ? 0xFF21293Cu : colors::kControlBg;
    if (fcnt > 0) {
      draw_comm_sliders_icon(ctx, comm_filters_btn_.x + 12.0f, r1_cy, 12.5f, fcol, fknob_bg);
      draw_text_line(ctx, comm_filters_btn_.x + 24.0f, r1_cy, std::to_string(fcnt).c_str(), 12.0f,
                     600, colors::kAcc2, -1);
    } else {
      draw_comm_sliders_icon(ctx, comm_filters_btn_.x + 13.0f, r1_cy, 12.5f, fcol, fknob_bg);
    }

    // 5. Exact Tone3000 [Grid | List] Segmented Toggle
    const UiRect vseg{comm_filters_btn_.x + comm_filters_btn_.w + 6.0f, r1_y, 53.0f, 26.0f};
    draw_outline_btn(ctx, vseg, 5.5f, colors::kRecessed, colors::kBorderSubtle);
    comm_view_grid_btn_ = {vseg.x + 2.0f, r1_y + 2.0f, 24.0f, 22.0f};
    comm_view_list_btn_ = {vseg.x + 27.0f, r1_y + 2.0f, 24.0f, 22.0f};
    if (!comm_list_view_) {
      ctx.fill_round_rect(BLRoundRect(comm_view_grid_btn_.x, comm_view_grid_btn_.y, 24.0f, 22.0f, 4.0f),
                          rgba(colors::kSheet));
    } else {
      ctx.fill_round_rect(BLRoundRect(comm_view_list_btn_.x, comm_view_list_btn_.y, 24.0f, 22.0f, 4.0f),
                          rgba(colors::kSheet));
    }
    const uint32_t gcol = !comm_list_view_ ? colors::kText : colors::kMuted;
    const uint32_t lcol = comm_list_view_ ? colors::kText : colors::kMuted;
    ctx.set_stroke_style(rgba(gcol));
    ctx.set_stroke_width(1.25);
    const float gx = comm_view_grid_btn_.x;
    const float gy = comm_view_grid_btn_.y;
    ctx.stroke_round_rect(BLRoundRect(gx + 6.5f, gy + 5.5f, 4.5f, 4.5f, 1.0f));
    ctx.stroke_round_rect(BLRoundRect(gx + 13.0f, gy + 5.5f, 4.5f, 4.5f, 1.0f));
    ctx.stroke_round_rect(BLRoundRect(gx + 6.5f, gy + 12.0f, 4.5f, 4.5f, 1.0f));
    ctx.stroke_round_rect(BLRoundRect(gx + 13.0f, gy + 12.0f, 4.5f, 4.5f, 1.0f));
    ctx.set_stroke_style(rgba(lcol));
    ctx.set_stroke_width(1.35);
    ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
    const float lx0 = comm_view_list_btn_.x + 6.5f;
    const float lx1 = comm_view_list_btn_.x + 17.5f;
    ctx.stroke_line(lx0, gy + 7.0f, lx1, gy + 7.0f);
    ctx.stroke_line(lx0, gy + 11.0f, lx1, gy + 11.0f);
    ctx.stroke_line(lx0, gy + 15.0f, lx1, gy + 15.0f);

    // 6. Right: + Share Rig & @handle pill
    const std::string acct_lbl =
        snap_.community_logged_in ? ("@" + snap_.community_handle) : "Sign In";
    const float av_space = snap_.community_logged_in ? 24.0f : 0.0f;
    const float aw =
        std::clamp(measure_text(acct_lbl.c_str(), 12.0f, 500) + 18.0f + av_space, 64.0f, 128.0f);
    comm_account_btn_ = {full_w - pad_x - aw, r1_y, aw, 26.0f};
    const bool hov_ac = comm_account_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_account_btn_, 13.0f,
                     (hov_ac || comm_account_menu_open_) ? colors::kSel : colors::kControlBg,
                     hov_ac ? colors::kBorderMid : colors::kBorderSubtle);
    if (snap_.community_logged_in) {
      draw_avatar_circle(ctx, comm_account_btn_.x + 13.0f, r1_cy, 9.5f, snap_.community_handle,
                         snap_.community_avatar_url, snap_.community_avatar_paths,
                         comm_avatar_cache_, micro_text_cb);
      draw_text_line(ctx, comm_account_btn_.x + 28.0f, r1_cy, acct_lbl.c_str(), 12.0f, 500,
                     colors::kSoft, -1, aw - 35.0f);
    } else {
      draw_text_line(ctx, comm_account_btn_.x + aw * 0.5f, r1_cy, acct_lbl.c_str(), 12.0f, 500,
                     colors::kSoft, 0, aw - 10.0f);
    }

    comm_private_btn_ = {};
    comm_invite_btn_ = {};
    comm_share_btn_ = {comm_account_btn_.x - 7.0f - 86.0f, r1_y, 86.0f, 26.0f};
    draw_outline_btn(ctx, comm_share_btn_, 5.5f,
                     comm_share_btn_.contains(hover_x_, hover_y_) ? colors::kSel
                                                                  : colors::kControlBg,
                     colors::kBorderMid);
    draw_text_line(ctx, comm_share_btn_.x + 43.0f, r1_cy, "+ Share Rig", 12.0f, 600,
                   colors::kText, 0);

    if (snap_.community_in_private_circle) {
      const float priv_w = 62.0f;
      comm_private_btn_ = {comm_share_btn_.x - 6.0f - priv_w, r1_y, priv_w, 26.0f};
      const bool p_act = snap_.community_private_scope;
      const bool hov_p = comm_private_btn_.contains(hover_x_, hover_y_);
      draw_outline_btn(ctx, comm_private_btn_, 5.5f,
                       p_act ? colors::kAccBg : (hov_p ? colors::kSel : colors::kControlBg),
                       p_act ? colors::kAccBorder
                             : (hov_p ? colors::kBorderMid : colors::kBorderSubtle));
      draw_text_line(ctx, comm_private_btn_.x + priv_w * 0.5f, r1_cy, "Private", 12.0f,
                     p_act ? 600 : 500, p_act ? colors::kText : colors::kSoft, 0);

      if (snap_.community_is_admin && p_act) {
        const float inv_w = 60.0f;
        comm_invite_btn_ = {comm_private_btn_.x - 6.0f - inv_w, r1_y, inv_w, 26.0f};
        const bool hov_inv = comm_invite_btn_.contains(hover_x_, hover_y_);
        draw_outline_btn(ctx, comm_invite_btn_, 5.5f, hov_inv ? colors::kSel : colors::kControlBg,
                         hov_inv ? colors::kBorderMid : colors::kBorderSubtle);
        draw_text_line(ctx, comm_invite_btn_.x + inv_w * 0.5f, r1_cy, "+ Invite", 12.0f, 500,
                       colors::kSoft, 0);
      }
    }

    // ---- Row 2: Borderless Soft Tags + Expand Chevron ----
    comm_tags_toggle_btn_ = {full_w - pad_x - tag_toggle_w, top_y + row1_h + 7.0f, tag_toggle_w,
                             tag_h};
    const bool hov_tt = comm_tags_toggle_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_tags_toggle_btn_, 4.5f, hov_tt ? colors::kSel : colors::kControlBg,
                     hov_tt ? colors::kBorderMid : colors::kBorderSubtle);
    draw_comm_chevron(ctx, comm_tags_toggle_btn_.x + 12.0f, comm_tags_toggle_btn_.y + 11.0f, 9.0f,
                      comm_tags_expanded_ ? 2 : 0, colors::kMuted);

    const float tag_clip_w = comm_tags_toggle_btn_.x - 6.0f - pad_x;
    ctx.save();
    if (!comm_tags_expanded_) {
      ctx.clip_to_rect(BLRect(pad_x, top_y + row1_h, tag_clip_w, row2_h));
    }
    for (const auto& tl : tag_layouts) {
      const bool sel = contains_tag_ci(snap_.community_tags, tl.label);
      const bool hov =
          tl.rect.contains(hover_x_, hover_y_) &&
          (comm_tags_expanded_ || hover_x_ < comm_tags_toggle_btn_.x - 4.0f);
      ctx.fill_round_rect(BLRoundRect(tl.rect.x, tl.rect.y, tl.rect.w, tl.rect.h, 4.5f),
                          rgba(sel ? colors::kAccBg : (hov ? 0x16FFFFFFu : 0x0EFFFFFFu)));
      if (sel) {
        ctx.set_stroke_width(1.0);
        ctx.stroke_round_rect(
            BLRoundRect(tl.rect.x + 0.5f, tl.rect.y + 0.5f, tl.rect.w - 1.0f, tl.rect.h - 1.0f,
                        4.5f),
            rgba(colors::kAccBorder));
      }
      draw_text_line(ctx, tl.rect.x + tl.rect.w * 0.5f, tl.rect.y + tl.rect.h * 0.5f,
                     tl.label.c_str(), 12.0f, sel ? 600 : 500,
                     sel ? colors::kText : (hov ? colors::kText : colors::kMuted), 0);
      if (comm_tags_expanded_ || tl.rect.x < comm_tags_toggle_btn_.x - 8.0f) {
        comm_tag_chips_.push_back({tl.rect, tl.label});
      }
    }
    if (!comm_tags_expanded_) {
      const float fade_w = 34.0f;
      const float fx0 = pad_x + tag_clip_w - fade_w;
      BLGradient grad(BLLinearGradientValues(fx0, top_y + row1_h, pad_x + tag_clip_w,
                                             top_y + row1_h));
      grad.add_stop(0.0, rgba(colors::kBar & 0x00FFFFFFu));
      grad.add_stop(1.0, rgba(colors::kBar));
      ctx.fill_rect(BLRect(fx0, top_y + row1_h + 1.0f, fade_w, row2_h - 2.0f), grad);
    }
    ctx.restore();

    // ---- Main Feed Content ----
    const float area_y = top_y + tb_h;
    const float area_h = full_h - tb_h;
    comm_feed_area_y_ = area_y;
    const bool has_active_filters =
        !comm_search_query_.empty() || !snap_.community_category.empty() ||
        snap_.community_fav_only || fcnt > 0 || !snap_.community_tags.empty();

    if (comm_list_view_) {
      // Tone3000 warm gray list view + Option B Tabbed Right Sidebar when a rig is opened
      const float insp_w =
          snap_.community_sidebar_open
              ? std::clamp(comm_sidebar_w_, 330.0f, std::min(440.0f, full_w * 0.44f))
              : 276.0f;
      const float list_w = full_w - insp_w;
      ctx.fill_rect(BLRect(0.0f, area_y, list_w, area_h), rgba(colors::kSidebar));
      if (!snap_.community_sidebar_open) {
        ctx.fill_rect(BLRect(list_w, area_y, insp_w, area_h), rgba(colors::kBar));
        ctx.fill_rect(BLRect(list_w, area_y, 1.0f, area_h), rgba(colors::kBorderSubtle));
      }

      ctx.save();
      ctx.clip_to_rect(BLRect(0.0f, area_y, list_w, area_h));
      float ly = area_y + 8.0f - comm_scroll_y_;
      float err_extra_h = 0.0f;
      if (!snap_.community_error.empty()) {
        const UiRect er{14.0f, ly, list_w - 28.0f, 30.0f};
        draw_outline_btn(ctx, er, 6.0f, colors::kAmberBg, colors::kAmberBorder);
        draw_text_line(ctx, er.x + 12.0f, er.y + 15.0f, snap_.community_error.c_str(), 12.0f, 500,
                       colors::kAmber, -1, er.w - 84.0f);
        comm_retry_btn_ = {er.x + er.w - 64.0f, er.y + 4.0f, 56.0f, 22.0f};
        draw_outline_btn(ctx, comm_retry_btn_, 5.0f, colors::kControlBg, colors::kBorderSubtle);
        draw_text_line(ctx, comm_retry_btn_.x + 28.0f, comm_retry_btn_.y + 11.0f, "Retry", 12.0f,
                       600, colors::kText, 0);
        ly += 38.0f;
        err_extra_h = 38.0f;
      }
      const int shown_total =
          snap_.community_total > 0 ? snap_.community_total
                                    : static_cast<int>(snap_.community_items.size());
      std::string cnt_str =
          std::to_string(shown_total) + (shown_total == 1 ? " rig" : " rigs") +
          (snap_.community_fav_only ? " in Favorites" : "");
      if (snap_.community_loading && !snap_.community_items.empty()) {
        cnt_str += "  \xC2\xB7  Updating...";
      }
      draw_text_line(ctx, 14.0f, ly + 9.0f, cnt_str.c_str(), 12.0f, 400, colors::kMuted, -1);
      if (has_active_filters) {
        comm_clear_all_btn_ = {list_w - 92.0f, ly, 78.0f, 18.0f};
        draw_text_line(ctx, list_w - 14.0f, ly + 9.0f, "Clear filters", 12.0f, 500,
                       colors::kAcc2, 1);
      }
      ly += 24.0f;

      if (snap_.community_items.empty()) {
        const char* msg = snap_.community_loading
                              ? "Loading Community rigs..."
                              : (!snap_.community_error.empty()
                                     ? "Could not load Community rigs."
                                     : "No rigs match your filters yet.");
        draw_text_line(ctx, list_w * 0.5f, area_y + area_h * 0.45f, msg, 13.5f, 500,
                       colors::kMuted, 0);
        comm_max_scroll_y_ = 0.0f;
      } else {
        if (comm_selected_id_.empty()) comm_selected_id_ = snap_.community_items.front().id;
        const float row_h = 90.0f;
        for (const auto& item : snap_.community_items) {
          const UiRect rr{0.0f, ly, list_w, row_h};
          if (rr.y + rr.h >= area_y - 20.0f && rr.y <= area_y + area_h + 20.0f) {
            draw_community_list_row(
                ctx, rr, item, comm_board_cache_, hover_x_, hover_y_,
                comm_selected_id_ == item.id,
                snap_.community_auditioning && snap_.community_audition_rig_id == item.id,
                comm_card_hits_, micro_meas_cb, text_cb, micro_text_cb);
          }
          ly += row_h;
        }
        float total_h =
            32.0f + err_extra_h + static_cast<float>(snap_.community_items.size()) * row_h + 20.0f;
        if (snap_.community_has_more) {
          const float lmy = ly + 12.0f;
          comm_load_more_btn_ = {(list_w - 130.0f) * 0.5f, lmy, 130.0f, 30.0f};
          const bool hov_lm = comm_load_more_btn_.contains(hover_x_, hover_y_);
          draw_outline_btn(ctx, comm_load_more_btn_, 6.0f,
                           hov_lm ? colors::kSel : colors::kControlBg,
                           hov_lm ? colors::kBorderMid : colors::kLine);
          draw_text_line(ctx, list_w * 0.5f, lmy + 15.0f,
                         snap_.community_loading_more ? "Loading..." : "Load More", 12.0f, 600,
                         colors::kSoft, 0);
          total_h += 54.0f;
        }
        comm_max_scroll_y_ = std::max(0.0f, total_h - area_h);
        comm_scroll_y_ = std::clamp(comm_scroll_y_, 0.0f, comm_max_scroll_y_);
        draw_comm_scrollbar(ctx, list_w - 7.0f, area_y, area_h, comm_scroll_y_, comm_max_scroll_y_);
      }
      ctx.restore();

      // Pinned Right Inspector (buttons ALWAYS right below Notes above the fold)
      const assets::CommunityRigItem* sel_rig = nullptr;
      for (const auto& item : snap_.community_items) {
        if (item.id == comm_selected_id_) {
          sel_rig = &item;
          break;
        }
      }
      if (!sel_rig && !snap_.community_items.empty()) {
        sel_rig = &snap_.community_items.front();
        comm_selected_id_ = sel_rig->id;
      }
      if (snap_.community_sidebar_open) {
        draw_community_detail_sidebar(ctx, {list_w, area_y, insp_w, area_h});
      } else if (sel_rig) {
        const float ix = list_w + 14.0f;
        const float iw = insp_w - 28.0f;
        const UiRect ir_pv{ix, area_y + 14.0f, iw, 132.0f};
        draw_card_thumbnail(ctx, ir_pv, 7.0f, true, *sel_rig, comm_board_cache_);
        ctx.set_stroke_width(1.0);
        ctx.stroke_round_rect(BLRoundRect(ir_pv.x + 0.5f, ir_pv.y + 0.5f, ir_pv.w - 1.0f,
                                          ir_pv.h - 1.0f, 7.0f),
                              rgba(colors::kBorderSubtle));

        float iy = ir_pv.y + ir_pv.h + 18.0f;
        ctx.fill_circle(BLCircle(ix + 3.0f, iy, 2.5f), rgba(cat_dot_for(sel_rig->category)));
        draw_text_line(ctx, ix + 11.0f, iy, sel_rig->title.c_str(), 13.5f, 700, colors::kText, -1,
                       iw - 12.0f);
        iy += 22.0f;

        bool is_t3k = false;
        const char* badge = rig_primary_badge(*sel_rig, is_t3k);
        float px_i = ix;
        px_i += draw_subtle_tag_pill(ctx, px_i, iy, badge, is_t3k, micro_meas_cb, micro_text_cb) +
                5.0f;
        for (size_t i = 0; i < sel_rig->tags.size() && i < 2u; ++i) {
          const std::string up = to_upper_ascii(sel_rig->tags[i]);
          const float pw = micro_meas_cb(up.c_str(), 9.2f, 650) + 11.0f;
          if (px_i + pw > ix + iw) break;
          px_i += draw_subtle_tag_pill(ctx, px_i, iy, up, false, micro_meas_cb, micro_text_cb) +
                  5.0f;
        }
        iy += 22.0f;

        draw_avatar_circle(ctx, ix + 8.5f, iy, 8.5f, sel_rig->author.handle,
                           sel_rig->author.avatar_url, snap_.community_avatar_paths,
                           comm_avatar_cache_, micro_text_cb);
        const std::string dl_s = format_compact_count(sel_rig->downloads_count);
        const std::string fav_s = format_compact_count(sel_rig->favorites_count);
        const float dl_tw = measure_text(dl_s.c_str(), 11.5f, 500);
        const float fav_tw = measure_text(fav_s.c_str(), 11.5f, 500);
        const float fav_block_w = 13.0f + fav_tw;
        const float dl_block_w = 13.0f + dl_tw;
        const float stats_total_w = dl_block_w + 10.0f + fav_block_w;
        const float stats_x = ix + iw - stats_total_w;

        const std::string handle_s = "@" + sel_rig->author.handle;
        const float max_handle_w = std::max(40.0f, stats_x - (ix + 23.0f) - 8.0f);
        const float handle_w = std::min(max_handle_w, measure_text(handle_s.c_str(), 12.0f, 500));
        comm_insp_author_btn_ = {ix, iy - 10.0f, handle_w + 26.0f, 20.0f};
        const bool hov_ia = comm_insp_author_btn_.contains(hover_x_, hover_y_);
        draw_text_line(ctx, ix + 23.0f, iy, handle_s.c_str(), 12.0f, 500,
                       hov_ia ? colors::kText : colors::kSoft, -1, handle_w);

        draw_download_icon(ctx, stats_x + 5.0f, iy, 8.0f, colors::kMuted);
        draw_text_line(ctx, stats_x + 13.0f, iy, dl_s.c_str(), 11.5f, 500, colors::kMuted, -1);
        const float fav_x = stats_x + dl_block_w + 10.0f;
        draw_comm_star_icon(ctx, fav_x + 5.0f, iy, 10.0f,
                            sel_rig->favorited_by_me ? colors::kAmber : colors::kMuted,
                            sel_rig->favorited_by_me);
        draw_text_line(ctx, fav_x + 13.0f, iy, fav_s.c_str(), 11.5f, 500,
                       sel_rig->favorited_by_me ? colors::kAmber : colors::kMuted, -1);
        iy += 18.0f;

        ctx.fill_rect(BLRect(ix, iy, iw, 1.0f), rgba(colors::kBorderFaint));
        iy += 14.0f;
        draw_micro_text_line(ctx, ix, iy, "SIGNAL CHAIN", 9.2f, 700, colors::kDim, -1);
        iy += 16.0f;
        draw_text_line(ctx, ix, iy, build_chain_text(*sel_rig).c_str(), 12.0f, 400, colors::kSoft,
                       -1, iw);
        iy += 22.0f;

        ctx.fill_rect(BLRect(ix, iy, iw, 1.0f), rgba(colors::kBorderFaint));
        iy += 14.0f;
        draw_micro_text_line(ctx, ix, iy, "NOTES", 9.2f, 700, colors::kDim, -1);
        iy += 16.0f;
        const std::string full_note =
            sel_rig->note.empty() ? "No creator notes." : sel_rig->note;
        const auto note_lines = wrap_comm_lines(full_note, iw, 2, meas_cb, 12.0f, 400);
        for (size_t li = 0; li < note_lines.size(); ++li) {
          draw_text_line(ctx, ix, iy, note_lines[li].c_str(), 12.0f, 400, colors::kMuted, -1, iw);
          if (li + 1u < note_lines.size()) iy += 16.0f;
        }
        iy += 20.0f;

        ctx.fill_rect(BLRect(ix, iy, iw, 1.0f), rgba(colors::kBorderFaint));
        iy += 12.0f;
        const float bw = (iw - 7.0f) * 0.5f;
        comm_insp_aud_btn_ = {ix, iy, bw, 32.0f};
        comm_insp_save_btn_ = {ix + bw + 7.0f, iy, bw, 32.0f};
        const bool is_live =
            snap_.community_auditioning && snap_.community_audition_rig_id == sel_rig->id;
        const bool is_saved = contains_id(snap_.community_saved_ids, sel_rig->id);
        draw_outline_btn(ctx, comm_insp_aud_btn_, 6.0f,
                         is_live ? 0xFF3C6BE5u : colors::kAccBg,
                         is_live ? colors::kAcc2 : colors::kAccBorder);
        draw_text_line(ctx, comm_insp_aud_btn_.x + bw * 0.5f, iy + 16.0f,
                       is_live ? "Live" : "Audition", 12.0f, 600, colors::kText, 0);
        draw_outline_btn(ctx, comm_insp_save_btn_, 6.0f,
                         is_saved ? colors::kGreenBg : colors::kSheet,
                         is_saved ? colors::kGreenBorder : colors::kBorderMid);
        draw_text_line(ctx, comm_insp_save_btn_.x + bw * 0.5f, iy + 16.0f,
                       is_saved ? "Saved" : "Save", 12.0f, 600,
                       is_saved ? colors::kGreen : colors::kSoft, 0);

        comm_insp_detail_btn_ = {ix, iy + 40.0f, iw, 22.0f};
        draw_text_line(ctx, ix + iw * 0.5f, iy + 51.0f, "Details & Comments \xE2\x80\xBA",
                       12.0f, 500,
                       comm_insp_detail_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                          : colors::kMuted,
                       0);
      }
    } else {
      // Responsive Gallery on warm Tone3000 chassis gray (#1C1B1A) + Option B Docked Right Sidebar
      const float sb_w = snap_.community_sidebar_open
                             ? std::clamp(comm_sidebar_w_, 330.0f, std::min(440.0f, full_w * 0.44f))
                             : 0.0f;
      const float feed_w = full_w - sb_w;
      ctx.save();
      ctx.clip_to_rect(BLRect(0.0f, area_y, feed_w, area_h));
      float grid_start_y = area_y + 12.0f - comm_scroll_y_;
      float err_extra_h = 0.0f;
      if (!snap_.community_error.empty()) {
        const UiRect er{16.0f, grid_start_y, feed_w - 32.0f, 30.0f};
        draw_outline_btn(ctx, er, 6.0f, colors::kAmberBg, colors::kAmberBorder);
        draw_text_line(ctx, er.x + 12.0f, er.y + 15.0f, snap_.community_error.c_str(), 12.0f, 500,
                       colors::kAmber, -1, er.w - 86.0f);
        comm_retry_btn_ = {er.x + er.w - 64.0f, er.y + 4.0f, 56.0f, 22.0f};
        draw_outline_btn(ctx, comm_retry_btn_, 5.0f, colors::kControlBg, colors::kBorderSubtle);
        draw_text_line(ctx, comm_retry_btn_.x + 28.0f, comm_retry_btn_.y + 11.0f, "Retry", 12.0f,
                       600, colors::kText, 0);
        grid_start_y += 40.0f;
        err_extra_h = 40.0f;
      }

      const int shown_total =
          snap_.community_total > 0 ? snap_.community_total
                                    : static_cast<int>(snap_.community_items.size());
      std::string cnt_str =
          std::to_string(shown_total) + (shown_total == 1 ? " rig" : " rigs") +
          (snap_.community_fav_only ? " in Favorites" : "");
      if (snap_.community_loading && !snap_.community_items.empty()) {
        cnt_str += "  \xC2\xB7  Updating...";
      }
      draw_text_line(ctx, 16.0f, grid_start_y + 7.0f, cnt_str.c_str(), 12.0f, 400, colors::kMuted,
                     -1);
      if (has_active_filters) {
        comm_clear_all_btn_ = {feed_w - 94.0f, grid_start_y - 2.0f, 78.0f, 20.0f};
        draw_text_line(ctx, feed_w - 16.0f, grid_start_y + 7.0f, "Clear filters", 12.0f, 500,
                       colors::kAcc2, 1);
      }
      grid_start_y += 24.0f;

      if (snap_.community_items.empty()) {
        const float cy = area_y + area_h * 0.44f;
        const char* msg = snap_.community_loading
                              ? "Loading Community rigs..."
                              : (!snap_.community_error.empty()
                                     ? "Could not load Community rigs."
                                     : "No rigs match your filters yet.");
        draw_text_line(ctx, feed_w * 0.5f, cy, msg, 14.0f, 600, colors::kMuted, 0);
        comm_max_scroll_y_ = 0.0f;
      } else {
        const float card_gap = 14.0f;
        const size_t cols = static_cast<size_t>(
            std::clamp(static_cast<int>(std::floor((feed_w - 32.0f + card_gap) / 252.0f)), 2, 7));
        const float card_w = (feed_w - 32.0f - card_gap * static_cast<float>(cols - 1u)) /
                             static_cast<float>(cols);
        const float card_h = 214.0f;
        const size_t rows = (snap_.community_items.size() + cols - 1u) / cols;
        for (size_t i = 0; i < snap_.community_items.size(); ++i) {
          const size_t col = i % cols;
          const size_t row = i / cols;
          const UiRect cr{16.0f + static_cast<float>(col) * (card_w + card_gap),
                          grid_start_y + static_cast<float>(row) * (card_h + card_gap), card_w,
                          card_h};
          if (cr.y + cr.h < area_y - 20.0f || cr.y > area_y + area_h + 20.0f) continue;
          const auto& item = snap_.community_items[i];
          draw_community_rig_card(
              ctx, cr, item, comm_board_cache_, snap_.community_avatar_paths, comm_avatar_cache_,
              hover_x_, hover_y_,
              snap_.community_auditioning && snap_.community_audition_rig_id == item.id,
              contains_id(snap_.community_saved_ids, item.id),
              snap_.community_sidebar_open && snap_.community_detail_rig.id == item.id,
              comm_card_hits_, meas_cb, micro_meas_cb, text_cb, micro_text_cb);
        }

        float total_content_h =
            36.0f + err_extra_h + static_cast<float>(rows) * (card_h + card_gap) + 20.0f;
        if (snap_.community_has_more) {
          const float lmy = grid_start_y + static_cast<float>(rows) * (card_h + card_gap) + 12.0f;
          comm_load_more_btn_ = {(feed_w - 130.0f) * 0.5f, lmy, 130.0f, 30.0f};
          const bool hov_lm = comm_load_more_btn_.contains(hover_x_, hover_y_);
          draw_outline_btn(ctx, comm_load_more_btn_, 6.0f,
                           hov_lm ? colors::kSel : colors::kControlBg,
                           hov_lm ? colors::kBorderMid : colors::kLine);
          draw_text_line(ctx, feed_w * 0.5f, lmy + 15.0f,
                         snap_.community_loading_more ? "Loading..." : "Load More", 12.0f, 600,
                         colors::kSoft, 0);
          total_content_h += 54.0f;
        }
        comm_max_scroll_y_ = std::max(0.0f, total_content_h - area_h);
        comm_scroll_y_ = std::clamp(comm_scroll_y_, 0.0f, comm_max_scroll_y_);
        draw_comm_scrollbar(ctx, feed_w - 7.0f, area_y, area_h, comm_scroll_y_, comm_max_scroll_y_);
      }
      ctx.restore();

      if (snap_.community_sidebar_open && sb_w > 10.0f) {
        draw_community_detail_sidebar(ctx, {feed_w, area_y, sb_w, area_h});
      }
    }

    // ---- Floating Popovers (exact Tone3000 style) ----
    if (comm_sort_menu_open_) {
      comm_sort_menu_rect_ = {comm_sort_btn_.x, comm_sort_btn_.y + comm_sort_btn_.h + 5.0f, 138.0f,
                              114.0f};
      draw_comm_popover_surface(ctx, comm_sort_menu_rect_, 8.0f);
      for (size_t i = 0; i < kSortOptions.size(); ++i) {
        const UiRect ir{comm_sort_menu_rect_.x + 5.0f,
                        comm_sort_menu_rect_.y + 5.0f + static_cast<float>(i) * 26.0f, 128.0f,
                        24.0f};
        comm_sort_items_[i] = ir;
        const bool sel = (snap_.community_sort == kSortOptions[i].key);
        if (sel) {
          ctx.fill_round_rect(BLRoundRect(ir.x, ir.y, ir.w, ir.h, 5.0f), rgba(colors::kAccBg));
        } else if (ir.contains(hover_x_, hover_y_)) {
          ctx.fill_round_rect(BLRoundRect(ir.x, ir.y, ir.w, ir.h, 5.0f), rgba(colors::kHoverRow));
        }
        draw_text_line(ctx, ir.x + 10.0f, ir.y + 12.0f, kSortOptions[i].label, 12.0f,
                       sel ? 600 : 400, sel ? colors::kText : colors::kSoft, -1);
      }
    }

    if (comm_filters_open_) {
      const float pw = 356.0f;
      const float ph = 248.0f;
      const float right_anchor = comm_view_list_btn_.x + comm_view_list_btn_.w;
      const float fx = std::clamp(right_anchor - pw + 56.0f, 14.0f, full_w - 14.0f - pw);
      comm_filters_pop_rect_ = {fx, comm_filters_btn_.y + comm_filters_btn_.h + 6.0f, pw, ph};
      const UiRect& dr = comm_filters_pop_rect_;
      draw_comm_popover_surface(ctx, dr, kPopRadius);
      const float ix = dr.x + 14.0f;
      draw_text_line(ctx, ix, dr.y + 19.0f, "Filters", 12.5f, 700, colors::kText, -1);
      comm_filters_reset_btn_ = {dr.x + pw - 74.0f, dr.y + 9.0f, 60.0f, 20.0f};
      const bool hov_rst = comm_filters_reset_btn_.contains(hover_x_, hover_y_);
      draw_text_line(ctx, comm_filters_reset_btn_.x + 30.0f, dr.y + 19.0f, "Reset all", 12.0f,
                     500, hov_rst ? colors::kText : colors::kAcc2, 0);
      ctx.fill_rect(BLRect(ix, dr.y + 34.0f, pw - 28.0f, 1.0f), rgba(colors::kBorderFaint));

      auto draw_pop_chip = [&](const UiRect& r, const char* txt, bool sel) {
        const bool hov = r.contains(hover_x_, hover_y_);
        draw_outline_btn(ctx, r, 5.0f,
                         sel ? colors::kAccBg : (hov ? colors::kSel : colors::kWhiteSoft),
                         sel ? colors::kAccBorder
                             : (hov ? colors::kBorderMid : colors::kBorderSubtle));
        draw_text_line(ctx, r.x + r.w * 0.5f, r.y + r.h * 0.5f, txt, 12.0f, sel ? 600 : 400,
                       sel ? colors::kText : colors::kSoft, 0);
      };

      float gy = dr.y + 50.0f;
      draw_micro_text_line(ctx, ix, gy, "COMPATIBILITY", 9.0f, 700, colors::kDim, -1);
      float gx = ix;
      for (size_t i = 0; i < kCompatOpts.size(); ++i) {
        const float cw = measure_text(kCompatOpts[i].second, 12.0f, 500) + 18.0f;
        comm_fp_compat_[i] = {gx, gy + 9.0f, cw, 24.0f};
        draw_pop_chip(comm_fp_compat_[i], kCompatOpts[i].second,
                      snap_.community_compat == kCompatOpts[i].first);
        gx += cw + 6.0f;
      }

      gy += 50.0f;
      draw_micro_text_line(ctx, ix, gy, "RIG TYPE", 9.0f, 700, colors::kDim, -1);
      gx = ix;
      for (size_t i = 0; i < kTypeOpts.size(); ++i) {
        const float cw = measure_text(kTypeOpts[i].second, 12.0f, 500) + 18.0f;
        comm_fp_type_[i] = {gx, gy + 9.0f, cw, 24.0f};
        draw_pop_chip(comm_fp_type_[i], kTypeOpts[i].second,
                      snap_.community_rig_type == kTypeOpts[i].first);
        gx += cw + 6.0f;
      }

      gy += 50.0f;
      draw_micro_text_line(ctx, ix, gy, "CREATOR", 9.0f, 700, colors::kDim, -1);
      comm_fp_creator_[0] = {ix, gy + 9.0f, 44.0f, 24.0f};
      comm_fp_creator_[1] = {ix + 50.0f, gy + 9.0f, 72.0f, 24.0f};
      draw_pop_chip(comm_fp_creator_[0], "All", !snap_.community_verified_only);
      draw_pop_chip(comm_fp_creator_[1], "Verified", snap_.community_verified_only);

      gy += 50.0f;
      draw_micro_text_line(ctx, ix, gy, "CURATED", 9.0f, 700, colors::kDim, -1);
      comm_fp_featured_ = {ix, gy + 9.0f, 108.0f, 24.0f};
      draw_pop_chip(comm_fp_featured_, "Featured Only", snap_.community_featured_only);
    }

    if (comm_account_menu_open_ && snap_.community_logged_in) {
      const float mw = 148.0f;
      comm_account_menu_rect_ = {full_w - 14.0f - mw,
                                 comm_account_btn_.y + comm_account_btn_.h + 5.0f, mw, 62.0f};
      draw_comm_popover_surface(ctx, comm_account_menu_rect_, 8.0f);
      static const char* kAcctItems[2] = {"My Profile", "Sign Out"};
      for (size_t i = 0; i < 2; ++i) {
        const UiRect ir{comm_account_menu_rect_.x + 5.0f,
                        comm_account_menu_rect_.y + 5.0f + static_cast<float>(i) * 26.0f,
                        mw - 10.0f, 24.0f};
        comm_account_menu_items_[i] = ir;
        const bool hov = ir.contains(hover_x_, hover_y_);
        if (hov) {
          ctx.fill_round_rect(BLRoundRect(ir.x, ir.y, ir.w, ir.h, 5.0f),
                              rgba(i == 1 ? colors::kRedBg : colors::kHoverRow));
        }
        draw_text_line(ctx, ir.x + 10.0f, ir.y + 12.0f, kAcctItems[i], 12.0f, 500,
                       i == 1 ? (hov ? colors::kRedText : colors::kSoft) : colors::kSoft, -1);
      }
    }
  }

  // Right-click context menu on Community rig cards
  comm_ctx_menu_rect_ = {};
  comm_ctx_actions_.clear();
  if (comm_ctx_open_ && !comm_ctx_rig_.id.empty() && snap_.community_modal == 0u) {
    const auto& crig = comm_ctx_rig_;
    const bool is_live =
        snap_.community_auditioning && snap_.community_audition_rig_id == crig.id;
    const bool is_own =
        snap_.community_logged_in &&
        ((!snap_.community_user_id.empty() && snap_.community_user_id == crig.author.id) ||
         (!snap_.community_handle.empty() && snap_.community_handle == crig.author.handle) ||
         snap_.community_is_admin);

    struct CtxDef {
      std::string label;
      int id;
      bool danger;
    };
    std::vector<CtxDef> defs;
    defs.push_back({is_live ? "Stop Audition" : "Audition Live", 1, false});
    defs.push_back({"Save Preset", 2, false});
    defs.push_back({"Open Details", 3, false});
    defs.push_back({crig.favorited_by_me ? "Remove Star" : "Star Rig", 4, false});
    if (!crig.author.handle.empty()) {
      defs.push_back({"View @" + crig.author.handle, 5, false});
    }
    if (!crig.is_private) {
      defs.push_back({"Copy Link", 6, false});
      defs.push_back({"Open on Web", 7, false});
    }
    if (is_own) {
      defs.push_back({"Edit Rig...", 8, false});
      defs.push_back({"Delete Rig...", 9, true});
    }

    const float mw = 178.0f;
    const float row_h = 26.0f;
    const float mh = 10.0f + static_cast<float>(defs.size()) * row_h;
    float mx = std::clamp(comm_ctx_x_, 8.0f, std::max(8.0f, full_w - mw - 8.0f));
    float my = std::clamp(comm_ctx_y_, top_y + 4.0f,
                          std::max(top_y + 4.0f, layout_.bottombar.y - mh - 8.0f));
    comm_ctx_menu_rect_ = {mx, my, mw, mh};
    draw_comm_popover_surface(ctx, comm_ctx_menu_rect_, 8.0f);
    for (size_t i = 0; i < defs.size(); ++i) {
      const UiRect ir{mx + 5.0f, my + 5.0f + static_cast<float>(i) * row_h, mw - 10.0f, 24.0f};
      comm_ctx_actions_.push_back({ir, defs[i].label, defs[i].id, defs[i].danger});
      const bool hov = ir.contains(hover_x_, hover_y_);
      if (hov) {
        ctx.fill_round_rect(BLRoundRect(ir.x, ir.y, ir.w, ir.h, 5.0f),
                            rgba(defs[i].danger ? colors::kRedBg : colors::kHoverRow));
      }
      const uint32_t col =
          defs[i].danger ? (hov ? 0xFFFFB2B2u : colors::kRedText) : (hov ? colors::kText : colors::kSoft);
      draw_text_line(ctx, ir.x + 10.0f, ir.y + 12.0f, defs[i].label.c_str(), 12.0f,
                     defs[i].danger ? 600 : 500, col, -1, ir.w - 16.0f);
    }
  }

  // Auto-expiring non-blocking toast
  const uint64_t now_ms = comm_now_ms();
  if (snap_.community_toast != comm_last_snap_toast_) {
    comm_last_snap_toast_ = snap_.community_toast;
    comm_snap_toast_until_ms_ = snap_.community_toast.empty() ? 0u : (now_ms + 3000u);
  } else if (!snap_.community_toast.empty() && comm_snap_toast_until_ms_ != 0u &&
             now_ms >= comm_snap_toast_until_ms_) {
    comm_last_snap_toast_.clear();
    comm_snap_toast_until_ms_ = 0u;
    if (bridge_) bridge_->community_set_toast("");
  }
  const std::string snap_toast_vis =
      (now_ms < comm_snap_toast_until_ms_) ? snap_.community_toast : std::string();
  const std::string active_toast =
      (now_ms < comm_local_toast_until_ms_ && !comm_local_toast_.empty())
          ? comm_local_toast_
          : (snap_.community_resolving_t3k ? snap_.community_resolving_label : snap_toast_vis);
  if (!active_toast.empty()) {
    const float tw = measure_text(active_toast.c_str(), 12.0f, 600) + 28.0f;
    const UiRect tr{(full_w - tw) * 0.5f, top_y + full_h - 42.0f, tw, 28.0f};
    draw_outline_btn(ctx, tr, 7.0f, colors::kPop, colors::kAccBorder);
    draw_text_line(ctx, tr.x + tr.w * 0.5f, tr.y + 14.0f, active_toast.c_str(), 12.0f, 600,
                   colors::kText, 0);
  }

  ctx.restore();
}

void UiRenderer::draw_community_detail_sidebar(BLContext& ctx, const UiRect& sb) {
  comm_sidebar_rect_ = sb;
  const auto& rig = snap_.community_detail_rig;
  if (rig.id != comm_sidebar_last_rig_id_) {
    comm_sidebar_scroll_y_ = 0.0f;
    comm_reply_parent_id_.clear();
    comm_reply_target_handle_.clear();
    comm_sidebar_last_rig_id_ = rig.id;
    comm_sidebar_scroll_to_comments_ = !snap_.community_highlight_comment_id.empty();
    comm_sidebar_last_hl_cid_ = snap_.community_highlight_comment_id;
  } else if (!snap_.community_highlight_comment_id.empty() &&
             snap_.community_highlight_comment_id != comm_sidebar_last_hl_cid_) {
    comm_sidebar_scroll_to_comments_ = true;
    comm_sidebar_last_hl_cid_ = snap_.community_highlight_comment_id;
  }

  auto meas_cb = [this](const char* txt, float sz, int w) { return measure_text(txt, sz, w); };
  auto micro_meas_cb = [this](const char* txt, float sz, int w) {
    return measure_micro_text(txt, sz, w);
  };
  auto micro_text_cb = [this](BLContext& c, float x, float cy, const char* txt, float sz, int w,
                              uint32_t col, int align, float max_w) {
    draw_micro_text_line(c, x, cy, txt, sz, w, col, align, max_w);
  };

  ctx.save();
  ctx.clip_to_rect(BLRect(sb.x, sb.y, sb.w, sb.h));
  ctx.fill_rect(BLRect(sb.x, sb.y, sb.w, sb.h), rgba(colors::kSidebar));
  ctx.fill_rect(BLRect(sb.x, sb.y, 1.0f, sb.h), rgba(colors::kLine));

  const float pad = 14.0f;
  const float ix = sb.x + pad;
  const float iw = sb.w - pad * 2.0f;

  // ---- Top Strip (36px): [Private] + ↓ N  ☆ N | Star, Edit, Copy/Delete/Report, Close ----
  const float top_h = 36.0f;
  ctx.fill_rect(BLRect(sb.x + 1.0f, sb.y + top_h - 1.0f, sb.w - 1.0f, 1.0f),
                rgba(colors::kBorderFaint));

  float lx = ix;
  if (rig.is_private) {
    const UiRect pbadge{lx, sb.y + 8.0f, 52.0f, 20.0f};
    draw_outline_btn(ctx, pbadge, 4.5f, colors::kAccBg, colors::kAccBorder);
    draw_text_line(ctx, pbadge.x + 26.0f, pbadge.y + 10.0f, "Private", 11.0f, 600, colors::kAcc2,
                   0);
    lx += 60.0f;
  }
  {
    const float scy = sb.y + 18.0f;
    const std::string dl_s = format_compact_count(rig.downloads_count);
    const std::string fav_s = format_compact_count(rig.favorites_count);
    draw_download_icon(ctx, lx + 4.0f, scy, 8.0f, colors::kMuted);
    draw_text_line(ctx, lx + 12.0f, scy, dl_s.c_str(), 11.5f, 500, colors::kMuted, -1, 40.0f);
    lx += 12.0f + measure_text(dl_s.c_str(), 11.5f, 500) + 12.0f;
    draw_comm_star_icon(ctx, lx + 4.5f, scy, 10.0f,
                        rig.favorited_by_me ? colors::kAmber : colors::kMuted, rig.favorited_by_me);
    draw_text_line(ctx, lx + 13.0f, scy, fav_s.c_str(), 11.5f, 500,
                   rig.favorited_by_me ? colors::kAmber : colors::kMuted, -1, 40.0f);
  }

  const bool is_own_rig =
      snap_.community_logged_in && !rig.id.empty() &&
      ((!snap_.community_user_id.empty() && snap_.community_user_id == rig.author.id) ||
       (!snap_.community_handle.empty() && snap_.community_handle == rig.author.handle) ||
       snap_.community_is_admin);

  float rx = sb.x + sb.w - 10.0f;
  comm_sidebar_close_btn_ = {rx - 22.0f, sb.y + 7.0f, 22.0f, 22.0f};
  const bool hov_cls = comm_sidebar_close_btn_.contains(hover_x_, hover_y_);
  if (hov_cls) {
    ctx.fill_round_rect(BLRoundRect(comm_sidebar_close_btn_.x, comm_sidebar_close_btn_.y, 22.0f,
                                    22.0f, 5.0f),
                        rgba(colors::kHoverRow));
  }
  draw_comm_close_icon(ctx, comm_sidebar_close_btn_.x + 11.0f, comm_sidebar_close_btn_.y + 11.0f,
                       10.0f, hov_cls ? colors::kText : colors::kMuted);
  rx = comm_sidebar_close_btn_.x - 6.0f;

  comm_detail_report_btn_ = {rx - 52.0f, sb.y + 7.0f, 52.0f, 22.0f};
  const bool hov_rep = comm_detail_report_btn_.contains(hover_x_, hover_y_);
  draw_outline_btn(ctx, comm_detail_report_btn_, 5.0f,
                   hov_rep ? 0x36F06A6Au : (is_own_rig ? 0x1CF06A6Au : colors::kControlBg),
                   hov_rep ? 0x99F06A6Au : (is_own_rig ? 0x54F06A6Au : colors::kBorderSubtle));
  draw_text_line(ctx, comm_detail_report_btn_.x + 26.0f, sb.y + 18.0f,
                 is_own_rig ? "Delete" : "Report", 11.5f, is_own_rig ? 600 : 500,
                 (hov_rep || is_own_rig) ? colors::kRedText : colors::kMuted, 0);
  rx = comm_detail_report_btn_.x - 5.0f;

  comm_detail_edit_btn_ = {};
  if (is_own_rig) {
    comm_detail_edit_btn_ = {rx - 40.0f, sb.y + 7.0f, 40.0f, 22.0f};
    const bool hov_ed = comm_detail_edit_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_detail_edit_btn_, 5.0f, hov_ed ? colors::kSel : colors::kControlBg,
                     hov_ed ? colors::kBorderMid : colors::kBorderSubtle);
    draw_text_line(ctx, comm_detail_edit_btn_.x + 20.0f, sb.y + 18.0f, "Edit", 11.5f, 500,
                   hov_ed ? colors::kText : colors::kSoft, 0);
    rx = comm_detail_edit_btn_.x - 5.0f;
  }

  comm_detail_copy_btn_ = {};
  comm_detail_web_btn_ = {};
  if (!rig.is_private) {
    comm_detail_copy_btn_ = {rx - 24.0f, sb.y + 7.0f, 24.0f, 22.0f};
    const bool hov_cp = comm_detail_copy_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_detail_copy_btn_, 5.0f, hov_cp ? colors::kSel : colors::kControlBg,
                     hov_cp ? colors::kBorderMid : colors::kBorderSubtle);
    draw_link_icon(ctx, comm_detail_copy_btn_.x + 12.0f, sb.y + 18.0f,
                   hov_cp ? colors::kText : colors::kMuted);
    rx = comm_detail_copy_btn_.x - 5.0f;
  }

  const float star_w = rig.favorited_by_me ? 66.0f : 54.0f;
  comm_detail_star_btn_ = {rx - star_w, sb.y + 7.0f, star_w, 22.0f};
  const bool hov_st = comm_detail_star_btn_.contains(hover_x_, hover_y_);
  draw_outline_btn(ctx, comm_detail_star_btn_, 5.0f,
                   rig.favorited_by_me ? colors::kAmberBg
                                       : (hov_st ? colors::kSel : colors::kControlBg),
                   rig.favorited_by_me ? colors::kAmberBorder
                                       : (hov_st ? colors::kBorderMid : colors::kBorderSubtle));
  draw_comm_star_icon(ctx, comm_detail_star_btn_.x + 11.0f, sb.y + 18.0f, 10.0f,
                      rig.favorited_by_me ? colors::kAmber
                                          : (hov_st ? colors::kText : colors::kMuted),
                      rig.favorited_by_me);
  draw_text_line(ctx, comm_detail_star_btn_.x + 20.0f, sb.y + 18.0f,
                 rig.favorited_by_me ? "Starred" : "Star", 11.5f, 500,
                 rig.favorited_by_me ? colors::kAmber : colors::kSoft, -1);

  // ---- Pinned Header Block ----
  float y = sb.y + top_h + 10.0f;
  const float pv_h = std::clamp(sb.h * 0.21f, 84.0f, 128.0f);
  const UiRect pv_r{ix, y, iw, pv_h};
  draw_card_thumbnail(ctx, pv_r, 7.0f, true, rig, comm_board_cache_);
  ctx.set_stroke_width(1.0);
  ctx.stroke_round_rect(BLRoundRect(pv_r.x + 0.5f, pv_r.y + 0.5f, pv_r.w - 1.0f, pv_r.h - 1.0f,
                                    7.0f),
                        rgba(colors::kBorderSubtle));
  y += pv_r.h + 14.0f;

  // Title
  ctx.fill_circle(BLCircle(ix + 3.5f, y, 3.0f), rgba(cat_dot_for(rig.category)));
  draw_text_line(ctx, ix + 12.0f, y,
                 rig.title.empty() ? (snap_.community_detail_loading ? "Loading rig..." : "Rig")
                                   : rig.title.c_str(),
                 14.5f, 700, colors::kText, -1, iw - 14.0f);
  y += 20.0f;

  // Author row
  comm_detail_author_btn_ = {ix, y - 11.0f, iw, 24.0f};
  const bool hov_au = comm_detail_author_btn_.contains(hover_x_, hover_y_);
  if (hov_au) {
    ctx.fill_round_rect(BLRoundRect(ix - 4.0f, y - 11.0f, iw + 8.0f, 24.0f, 5.0f),
                        rgba(colors::kHoverRow));
  }
  draw_avatar_circle(ctx, ix + 9.0f, y + 1.0f, 9.0f, rig.author.handle, rig.author.avatar_url,
                     snap_.community_avatar_paths, comm_avatar_cache_, micro_text_cb);
  const std::string au_name =
      rig.author.display_name.empty() ? ("@" + rig.author.handle)
                                      : (rig.author.display_name + "  @" + rig.author.handle);
  draw_text_line(ctx, ix + 24.0f, y + 1.0f, au_name.c_str(), 12.0f, 500,
                 hov_au ? colors::kText : colors::kSoft, -1, iw - 84.0f);
  draw_text_line(ctx, ix + iw, y + 1.0f, "Profile \xE2\x80\xBA", 11.5f, 500, colors::kAcc2, 1);
  y += 20.0f;

  // Audition Live + Save Preset CTA row
  // Audition is neutral when idle and lights up solid cobalt ONLY when THIS rig is Live!
  const float bw = (iw - 8.0f) * 0.5f;
  comm_detail_audition_btn_ = {ix, y, bw, 30.0f};
  comm_detail_save_btn_ = {ix + bw + 8.0f, y, bw, 30.0f};
  const bool is_live = snap_.community_auditioning && !rig.id.empty() &&
                       snap_.community_audition_rig_id == rig.id;
  const bool is_saved = contains_id(snap_.community_saved_ids, rig.id);
  const bool hov_aud = comm_detail_audition_btn_.contains(hover_x_, hover_y_);
  const bool hov_sav = comm_detail_save_btn_.contains(hover_x_, hover_y_);

  draw_outline_btn(ctx, comm_detail_audition_btn_, 6.0f,
                   is_live ? (hov_aud ? 0xFF3152A4u : colors::kAcc)
                           : (hov_aud ? colors::kSel : colors::kSheet),
                   is_live ? colors::kAcc2
                           : (hov_aud ? colors::kBorderHi : colors::kBorderMid));
  {
    const char* aud_lbl = is_live ? "Stop Audition" : "Audition Live";
    const float lbl_w = measure_text(aud_lbl, 12.0f, 600);
    const float icon_gap = 15.0f;
    const float gx = comm_detail_audition_btn_.x + (bw - (lbl_w + icon_gap)) * 0.5f;
    const float cy_btn = y + 15.0f;
    if (is_live) {
      draw_stop_icon(ctx, gx + 4.5f, cy_btn, 8.0f, colors::kOnAccent);
    } else {
      draw_play_icon(ctx, gx + 5.0f, cy_btn, 4.5f, hov_aud ? colors::kText : colors::kSoft);
    }
    draw_text_line(ctx, gx + icon_gap, cy_btn, aud_lbl, 12.0f, 600,
                   is_live ? colors::kOnAccent : colors::kText, -1);
  }

  draw_outline_btn(ctx, comm_detail_save_btn_, 6.0f,
                   is_saved ? colors::kGreenBg : (hov_sav ? colors::kSel : colors::kSheet),
                   is_saved ? colors::kGreenBorder
                            : (hov_sav ? colors::kBorderHi : colors::kBorderMid));
  draw_text_line(ctx, comm_detail_save_btn_.x + bw * 0.5f, y + 15.0f,
                 is_saved ? "Saved" : "Save Preset", 12.0f, 600,
                 is_saved ? colors::kGreen : colors::kText, 0);
  y += 38.0f;

  // Hairline separating pinned header from unified scrollable body (Info + Comments)
  ctx.fill_rect(BLRect(sb.x + 1.0f, y, sb.w - 1.0f, 1.0f), rgba(colors::kBorderFaint));
  y += 4.0f;

  // ---- Unified Scrollable Body (Info & Chain + Comments directly below) + Sticky Composer ----
  const float composer_h = comm_reply_parent_id_.empty() ? 50.0f : 70.0f;
  const float body_top = y;
  const float body_h = std::max(40.0f, (sb.y + sb.h - composer_h) - body_top);

  ctx.save();
  ctx.clip_to_rect(BLRect(sb.x + 1.0f, body_top, sb.w - 1.0f, body_h));
  float cy = body_top + 6.0f - comm_sidebar_scroll_y_;
  const float content_start_y = cy;

  // ---- SECTION 1: SIGNAL CHAIN, NOTES, TAGS & ASSETS ----
  {
    draw_micro_text_line(ctx, ix, cy + 5.0f, "SIGNAL CHAIN", 9.5f, 700, colors::kDim, -1);
    cy += 18.0f;

    float ch_x = ix;
    for (const auto& cs : rig.chain_summary) {
      const float cw = measure_text(cs.label.c_str(), 11.8f, 500) + 22.0f;
      if (ch_x > ix && ch_x + cw > ix + iw) {
        ch_x = ix;
        cy += 27.0f;
      }
      const UiRect cr{ch_x, cy, cw, 22.0f};
      draw_outline_btn(ctx, cr, 5.0f, cs.is_missing_risk ? colors::kAmberBg : colors::kFaceplate,
                       cs.is_missing_risk ? colors::kAmberBorder : colors::kLine);
      ctx.fill_circle(BLCircle(cr.x + 8.5f, cr.y + 11.0f, 2.5f),
                      rgba(cs.is_missing_risk ? colors::kAmber
                                              : (cs.enabled ? colors::kGreen : colors::kDim)));
      draw_text_line(ctx, cr.x + 15.0f, cr.y + 11.0f, cs.label.c_str(), 11.8f, 500,
                     cs.is_missing_risk ? colors::kAmber
                                        : (cs.enabled ? colors::kText : colors::kMuted),
                     -1, cw - 18.0f);
      ch_x += cw + 5.0f;
    }
    if (!rig.chain_summary.empty()) cy += 30.0f;

    if (!rig.note.empty()) {
      const auto note_lines = wrap_comm_lines(rig.note, iw, 16, meas_cb, 12.5f, 400);
      for (const auto& nl : note_lines) {
        draw_text_line(ctx, ix, cy + 7.0f, nl.c_str(), 12.5f, 400, colors::kSoft, -1, iw);
        cy += 18.0f;
      }
      cy += 8.0f;
    }

    if (!rig.tags.empty()) {
      float tx = ix;
      for (const auto& t : rig.tags) {
        const std::string up = to_upper_ascii(t);
        const float pw = micro_meas_cb(up.c_str(), 9.2f, 650) + 11.0f;
        if (tx > ix && tx + pw > ix + iw) {
          tx = ix;
          cy += 22.0f;
        }
        tx += draw_subtle_tag_pill(ctx, tx, cy + 8.0f, up, false, micro_meas_cb, micro_text_cb) +
              5.0f;
      }
      cy += 24.0f;
    }

    if (!rig.gear_meta.empty()) {
      const float gw = std::min(iw, measure_text(rig.gear_meta.c_str(), 11.8f, 500) + 16.0f);
      const UiRect gr{ix, cy, gw, 23.0f};
      draw_outline_btn(ctx, gr, 5.0f, colors::kControlBg, colors::kLine);
      draw_text_line(ctx, gr.x + 8.0f, gr.y + 11.5f, rig.gear_meta.c_str(), 11.8f, 500,
                     colors::kMuted, -1, gw - 14.0f);
      cy += 31.0f;
    }

    // Collapsible Chain & Assets disclosure row (collapsed by default so Comments show right away)
    std::vector<std::string> missing_names;
    std::vector<std::string> installed_names;
    if (rig.has_external_plugins) {
      for (const auto& ep : rig.external_plugins) {
        bool found = false;
        for (const auto& cat : snap_.ext_fx_catalog) {
          if ((!ep.uid.empty() && cat.uid == ep.uid) ||
              (!ep.name.empty() && cat.name == ep.name)) {
            found = true;
            break;
          }
        }
        if (found) installed_names.push_back(ep.name);
        else missing_names.push_back(ep.name);
      }
    }
    const bool has_missing_vst =
        rig.has_external_plugins && (!missing_names.empty() || rig.external_plugins.empty());

    std::string assets_summary;
    if (has_missing_vst) {
      assets_summary = "Missing VST3/AU";
    } else if (rig.is_private && rig.has_bundle && !rig.tone3000_refs.empty()) {
      assets_summary = "Vault · " + std::to_string(rig.tone3000_refs.size()) + " T3K";
    } else if (rig.is_private && rig.has_bundle) {
      assets_summary = "Private Vault";
    } else if (!rig.tone3000_refs.empty()) {
      assets_summary = std::to_string(rig.tone3000_refs.size()) + " TONE3000";
    } else if (rig.has_external_plugins) {
      assets_summary = "VST3/AU ready";
    } else {
      assets_summary = "Native";
    }

    comm_sidebar_assets_toggle_ = {ix, cy, iw, 28.0f};
    const bool hov_at = comm_sidebar_assets_toggle_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_sidebar_assets_toggle_, 6.0f,
                     hov_at ? colors::kSel : colors::kFaceplate,
                     has_missing_vst ? colors::kAmberBorder
                                     : (hov_at ? colors::kBorderMid : colors::kBorderFaint));
    draw_text_line(ctx, ix + 10.0f, cy + 14.0f, "Chain & Assets", 11.8f, 600,
                   hov_at ? colors::kText : colors::kSoft, -1, 120.0f);
    draw_text_line(ctx, ix + iw - 24.0f, cy + 14.0f, assets_summary.c_str(), 11.5f, 500,
                   has_missing_vst ? colors::kAmber
                                   : (!rig.tone3000_refs.empty() ? colors::kAcc2 : colors::kMuted),
                   1, iw - 140.0f);
    draw_comm_chevron(ctx, ix + iw - 12.0f, cy + 14.0f, 9.0f,
                      comm_sidebar_assets_expanded_ ? 2 : 0, colors::kMuted);
    cy += 36.0f;

    if (comm_sidebar_assets_expanded_) {
      const float ax = ix + 4.0f;
      const float aw = iw - 8.0f;
      draw_text_line(ctx, ax, cy + 6.0f, "Built-in NamStage gear", 12.0f, 600, colors::kGreen, -1,
                     aw);
      cy += 15.0f;
      draw_text_line(ctx, ax, cy + 6.0f, "Native modules included directly.", 11.8f, 400,
                     colors::kMuted, -1, aw);
      cy += 20.0f;

      if (rig.is_private && rig.has_bundle) {
        draw_text_line(ctx, ax, cy + 6.0f, "Private Vault bundle (.namrig)", 12.0f, 600,
                       colors::kAcc2, -1, aw);
        cy += 15.0f;
        draw_text_line(ctx, ax, cy + 6.0f, "Includes custom .nam captures & IRs.", 11.8f, 400,
                       colors::kMuted, -1, aw);
        cy += 20.0f;
      }
      for (const auto& tr : rig.tone3000_refs) {
        draw_text_line(ctx, ax, cy + 6.0f, ("TONE3000: " + tr.title).c_str(), 12.0f, 600,
                       colors::kAcc2, -1, aw);
        cy += 15.0f;
        const std::string sub =
            tr.creator.empty() ? "Auto-fetched capture" : ("@" + tr.creator + " (auto-fetched)");
        draw_text_line(ctx, ax, cy + 6.0f, sub.c_str(), 11.8f, 400, colors::kMuted, -1, aw);
        cy += 20.0f;
      }
      if (rig.has_external_plugins) {
        if (has_missing_vst) {
          const std::string ext_name =
              missing_names.empty() ? "External VST3/AU" : missing_names.front();
          const UiRect warn_r{ix, cy, iw, 44.0f};
          draw_outline_btn(ctx, warn_r, 6.0f, colors::kAmberBg, colors::kAmberBorder);
          draw_text_line(ctx, ix + 9.0f, cy + 14.0f, ("Missing VST3/AU: " + ext_name).c_str(),
                         11.8f, 600, colors::kAmber, -1, iw - 18.0f);
          draw_text_line(ctx, ix + 9.0f, cy + 30.0f, "Loads bypassed so the rest plays.", 11.5f,
                         400, colors::kSoft, -1, iw - 18.0f);
          cy += 50.0f;
        } else if (!installed_names.empty()) {
          const UiRect ok_r{ix, cy, iw, 44.0f};
          draw_outline_btn(ctx, ok_r, 6.0f, colors::kGreenBg, colors::kGreenBorder);
          draw_text_line(ctx, ix + 9.0f, cy + 14.0f,
                         ("VST3/AU installed: " + installed_names.front()).c_str(), 11.8f, 600,
                         colors::kGreen, -1, iw - 18.0f);
          draw_text_line(ctx, ix + 9.0f, cy + 30.0f, "Ready to load automatically.", 11.5f, 400,
                         colors::kSoft, -1, iw - 18.0f);
          cy += 50.0f;
        }
      }
      cy += 4.0f;
    }
  }

  // ---- SECTION 2: COMMENTS THREAD (ALWAYS VISIBLE BELOW CHAIN & ASSETS) ----
  const float comments_offset = cy - content_start_y;
  if (comm_sidebar_scroll_to_comments_) {
    comm_sidebar_scroll_to_comments_ = false;
    comm_sidebar_scroll_y_ = std::max(0.0f, comments_offset - 4.0f);
  }
  {
    ctx.fill_rect(BLRect(ix, cy, iw, 1.0f), rgba(colors::kBorderFaint));
    cy += 12.0f;

    int cmt_total = rig.comments_count;
    if (cmt_total == 0 && !snap_.community_comments.empty()) {
      for (const auto& c : snap_.community_comments) {
        cmt_total += 1 + static_cast<int>(c.replies.size());
      }
    }
    const std::string cmt_hdr =
        cmt_total > 0 ? ("COMMENTS (" + format_compact_count(cmt_total) + ")") : "COMMENTS";
    draw_micro_text_line(ctx, ix, cy + 4.0f, cmt_hdr.c_str(), 9.5f, 700, colors::kDim, -1);
    cy += 18.0f;

    if (!snap_.community_comments_error.empty()) {
      const UiRect er{ix, cy, iw, 26.0f};
      draw_outline_btn(ctx, er, 5.0f, colors::kRedBg, colors::kRedBorder);
      draw_text_line(ctx, er.x + 8.0f, er.y + 13.0f, snap_.community_comments_error.c_str(), 11.5f,
                     500, colors::kRedText, -1, iw - 16.0f);
      cy += 34.0f;
    }

    if (snap_.community_comments.empty()) {
      const std::string empty_msg =
          snap_.community_comments_loading
              ? "Loading comments..."
              : ("No comments yet. Leave the first note for @" +
                 (rig.author.handle.empty() ? std::string("creator") : rig.author.handle) + ".");
      const auto elines = wrap_comm_lines(empty_msg, iw - 8.0f, 3, meas_cb, 12.0f, 400);
      cy += 6.0f;
      for (const auto& el : elines) {
        draw_text_line(ctx, ix, cy + 6.0f, el.c_str(), 12.0f, 400, colors::kMuted, -1, iw);
        cy += 17.0f;
      }
      cy += 6.0f;
    } else {
      for (const auto& c : snap_.community_comments) {
        const float body_max_w = iw - 42.0f;
        const auto c_lines = wrap_comm_lines(c.body, body_max_w, 12, meas_cb, 12.2f, 400);
        float card_h = 28.0f + static_cast<float>(c_lines.size()) * 16.5f + 22.0f;
        struct RepLayout {
          std::vector<std::string> lines;
          float h = 0.0f;
        };
        std::vector<RepLayout> rep_layouts;
        if (!c.replies.empty()) {
          card_h += 6.0f;
          for (const auto& rep : c.replies) {
            const auto r_lines =
                wrap_comm_lines(rep.body, iw - 68.0f, 8, meas_cb, 12.0f, 400);
            const float rh = 20.0f + static_cast<float>(r_lines.size()) * 16.0f + 8.0f;
            rep_layouts.push_back({r_lines, rh});
            card_h += rh;
          }
          card_h += 4.0f;
        }

        const bool is_hl = (!snap_.community_highlight_comment_id.empty() &&
                            snap_.community_highlight_comment_id == c.id);
        const UiRect card_r{ix, cy, iw, card_h};
        if (card_r.y + card_r.h >= body_top - 20.0f && card_r.y <= body_top + body_h + 20.0f) {
          draw_outline_btn(ctx, card_r, 7.0f, is_hl ? colors::kCardBot : colors::kFaceplate,
                           is_hl ? colors::kDotDist : colors::kBorderFaint);
          const float cx0 = card_r.x + 9.0f;
          float ry = card_r.y + 16.0f;
          draw_avatar_circle(ctx, cx0 + 8.5f, ry, 8.5f, c.author.handle, c.author.avatar_url,
                             snap_.community_avatar_paths, comm_avatar_cache_, micro_text_cb);
          const std::string h_lbl = "@" + c.author.handle;
          draw_text_line(ctx, cx0 + 23.0f, ry, h_lbl.c_str(), 12.0f, 600, colors::kText, -1,
                         iw - 120.0f);
          if (!rig.author.id.empty() && c.author.id == rig.author.id) {
            const float hw = std::min(iw - 120.0f, measure_text(h_lbl.c_str(), 12.0f, 600));
            const UiRect cr_pill{cx0 + 28.0f + hw, ry - 7.5f, 44.0f, 15.0f};
            ctx.fill_round_rect(BLRoundRect(cr_pill.x, cr_pill.y, cr_pill.w, cr_pill.h, 4.0f),
                                rgba(colors::kAccBg));
            draw_micro_text_line(ctx, cr_pill.x + 22.0f, ry, "Creator", 9.5f, 600, colors::kAcc2,
                                 0);
          }
          const std::string t_lbl = format_relative_time(c.created_at);
          draw_text_line(ctx, card_r.x + card_r.w - 9.0f, ry, t_lbl.c_str(), 11.0f, 400,
                         colors::kDim, 1, 72.0f);

          ry += 17.0f;
          for (const auto& ln : c_lines) {
            draw_text_line(ctx, cx0 + 23.0f, ry, ln.c_str(), 12.2f, 400, colors::kSoft, -1,
                           body_max_w);
            ry += 16.5f;
          }

          // Reply + Delete actions
          const UiRect rep_btn{cx0 + 23.0f, ry - 4.0f, 52.0f, 18.0f};
          const bool hov_rp = rep_btn.contains(hover_x_, hover_y_);
          draw_comm_reply_icon(ctx, rep_btn.x + 5.0f, rep_btn.y + 9.0f, 10.5f,
                               hov_rp ? colors::kText : colors::kMuted);
          draw_text_line(ctx, rep_btn.x + 14.0f, rep_btn.y + 9.0f, "Reply", 11.5f, 500,
                         hov_rp ? colors::kText : colors::kMuted, -1);

          UiRect del_btn{};
          const bool can_del =
              snap_.community_logged_in &&
              (snap_.community_user_id == c.author.id || snap_.community_user_id == rig.author.id ||
               snap_.community_is_admin);
          if (can_del) {
            del_btn = {rep_btn.x + 56.0f, ry - 4.0f, 44.0f, 18.0f};
            const bool hov_dl = del_btn.contains(hover_x_, hover_y_);
            draw_text_line(ctx, del_btn.x, del_btn.y + 9.0f, "Delete", 11.5f, 500,
                           hov_dl ? colors::kRedText : colors::kDim, -1);
          }
          comm_comment_hits_.push_back({rep_btn, del_btn, c.id, c.author.handle});
          ry += 20.0f;

          if (!c.replies.empty()) {
            const float rep_rail_x = cx0 + 25.0f;
            const float rep_start_y = ry;
            float rep_y = ry + 4.0f;
            for (size_t ri = 0; ri < c.replies.size(); ++ri) {
              const auto& rep = c.replies[ri];
              const auto& rl = rep_layouts[ri];
              const float rx0 = rep_rail_x + 10.0f;
              draw_avatar_circle(ctx, rx0 + 7.5f, rep_y + 4.0f, 7.5f, rep.author.handle,
                                 rep.author.avatar_url, snap_.community_avatar_paths,
                                 comm_avatar_cache_, micro_text_cb);
              const std::string rh = "@" + rep.author.handle;
              draw_text_line(ctx, rx0 + 20.0f, rep_y + 4.0f, rh.c_str(), 11.8f, 600, colors::kText,
                             -1, iw - 130.0f);
              if (!rig.author.id.empty() && rep.author.id == rig.author.id) {
                const float rhw = std::min(iw - 130.0f, measure_text(rh.c_str(), 11.8f, 600));
                const UiRect crp{rx0 + 24.0f + rhw, rep_y - 3.5f, 44.0f, 15.0f};
                ctx.fill_round_rect(BLRoundRect(crp.x, crp.y, crp.w, crp.h, 4.0f),
                                    rgba(colors::kAccBg));
                draw_micro_text_line(ctx, crp.x + 22.0f, rep_y + 4.0f, "Creator", 9.5f, 600,
                                     colors::kAcc2, 0);
              }
              const std::string rt = format_relative_time(rep.created_at);
              draw_text_line(ctx, card_r.x + card_r.w - 9.0f, rep_y + 4.0f, rt.c_str(), 10.8f, 400,
                             colors::kDim, 1, 68.0f);
              float line_y = rep_y + 19.0f;
              for (const auto& rln : rl.lines) {
                draw_text_line(ctx, rx0 + 20.0f, line_y, rln.c_str(), 12.0f, 400, colors::kSoft, -1,
                               iw - 68.0f);
                line_y += 16.0f;
              }
              const bool can_del_rep =
                  snap_.community_logged_in &&
                  (snap_.community_user_id == rep.author.id ||
                   snap_.community_user_id == rig.author.id || snap_.community_is_admin);
              if (can_del_rep) {
                const UiRect rdel{card_r.x + card_r.w - 44.0f, line_y - 16.0f, 36.0f, 16.0f};
                if (rdel.contains(hover_x_, hover_y_)) {
                  draw_text_line(ctx, rdel.x + 36.0f, rdel.y + 8.0f, "Del", 10.8f, 500,
                                 colors::kRedText, 1);
                }
                comm_comment_hits_.push_back({UiRect{}, rdel, rep.id, rep.author.handle});
              }
              rep_y += rl.h;
            }
            ctx.fill_rect(BLRect(rep_rail_x, rep_start_y, 1.0f, std::max(8.0f, rep_y - rep_start_y - 4.0f)),
                          rgba(colors::kLine));
          }
        }
        cy += card_h + 8.0f;
      }
    }
  }

  const float total_body_h = (cy - content_start_y) + 14.0f;
  comm_sidebar_max_scroll_y_ = std::max(0.0f, total_body_h - body_h);
  comm_sidebar_scroll_y_ = std::clamp(comm_sidebar_scroll_y_, 0.0f, comm_sidebar_max_scroll_y_);
  draw_comm_scrollbar(ctx, sb.x + sb.w - 6.0f, body_top, body_h, comm_sidebar_scroll_y_,
                      comm_sidebar_max_scroll_y_);
  ctx.restore();

  // ---- Sticky Bottom Comment Composer (Always accessible) ----
  {
    const float comp_y = sb.y + sb.h - composer_h;
    ctx.fill_rect(BLRect(sb.x + 1.0f, comp_y, sb.w - 1.0f, composer_h), rgba(colors::kBar));
    ctx.fill_rect(BLRect(sb.x + 1.0f, comp_y, sb.w - 1.0f, 1.0f), rgba(colors::kLine));

    float input_y = comp_y + 10.0f;
    if (!comm_reply_parent_id_.empty()) {
      const std::string rlbl = "Replying to @" + comm_reply_target_handle_;
      draw_text_line(ctx, ix, comp_y + 12.0f, rlbl.c_str(), 11.5f, 500, colors::kAcc2, -1,
                     iw - 56.0f);
      comm_comment_cancel_reply_btn_ = {ix + iw - 46.0f, comp_y + 3.0f, 46.0f, 18.0f};
      draw_text_line(ctx, ix + iw, comp_y + 12.0f, "Cancel", 11.5f, 500,
                     comm_comment_cancel_reply_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                                 : colors::kMuted,
                     1);
      input_y = comp_y + 28.0f;
    }

    const float post_w = 56.0f;
    comm_comment_input_rect_ = {ix, input_y, iw - post_w - 6.0f, 30.0f};
    comm_comment_post_btn_ = {comm_comment_input_rect_.x + comm_comment_input_rect_.w + 6.0f,
                              input_y, post_w, 30.0f};

    const bool focused = (comm_focus_field_ == 11);
    draw_outline_btn(ctx, comm_comment_input_rect_, 6.0f, colors::kControlBg,
                     focused ? colors::kAccBorder : colors::kBorderSubtle);

    const float tx0 = comm_comment_input_rect_.x + 9.0f;
    const float tw_max = std::max(24.0f, comm_comment_input_rect_.w - 18.0f);
    const float tcy = input_y + 15.0f;
    ctx.save();
    ctx.clip_to_rect(BLRect(tx0 - 1.0f, input_y + 2.0f, tw_max + 2.0f, 26.0f));
    if (comm_comment_draft_.empty()) {
      const std::string ph =
          !snap_.community_logged_in
              ? "Sign in to comment..."
              : (!comm_reply_parent_id_.empty() ? ("Reply to @" + comm_reply_target_handle_ + "...")
                                                : ("Comment on " + rig.title + "..."));
      draw_text_line(ctx, tx0, tcy, ph.c_str(), 12.0f, 400, colors::kDim, -1, tw_max);
      if (focused) {
        ctx.fill_rect(BLRect(tx0, input_y + 7.0f, 1.5f, 16.0f), rgba(colors::kAcc2));
      }
    } else {
      const size_t n = comm_comment_draft_.size();
      const size_t cpos = focused ? std::min(text_cursor_, n) : n;
      const size_t apos = focused ? std::min(text_sel_anchor_, n) : n;
      const float caret_w = measure_text(comm_comment_draft_.substr(0, cpos).c_str(), 12.0f, 400);
      float x_scroll = 0.0f;
      if (focused && caret_w > tw_max - 4.0f) x_scroll = caret_w - (tw_max - 4.0f);
      const float draw_x = tx0 - x_scroll;
      if (focused && apos != cpos) {
        const size_t sa = std::min(apos, cpos);
        const size_t sb_i = std::max(apos, cpos);
        const float sx0 = draw_x + measure_text(comm_comment_draft_.substr(0, sa).c_str(), 12.0f, 400);
        const float sx1 = draw_x + measure_text(comm_comment_draft_.substr(0, sb_i).c_str(), 12.0f, 400);
        ctx.fill_round_rect(BLRoundRect(sx0, tcy - 8.0f, std::max(2.0f, sx1 - sx0), 16.0f, 2.5f),
                            rgba(0x663C6BE5u));
      }
      draw_text_line(ctx, draw_x, tcy, comm_comment_draft_.c_str(), 12.0f, 400, colors::kText, -1,
                     4000.0f);
      if (focused) {
        ctx.fill_rect(BLRect(draw_x + caret_w, input_y + 7.0f, 1.5f, 16.0f), rgba(colors::kAcc2));
      }
    }
    ctx.restore();

    const bool can_post =
        snap_.community_logged_in && !comm_comment_draft_.empty() && !snap_.community_comment_posting;
    const bool hov_post = comm_comment_post_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_comment_post_btn_, 6.0f,
                     can_post ? (hov_post ? 0xFF3C6BE5u : colors::kAccBg) : colors::kControlBg,
                     can_post ? colors::kAccBorder : colors::kBorderSubtle);
    draw_text_line(ctx, comm_comment_post_btn_.x + post_w * 0.5f, tcy,
                   snap_.community_comment_posting ? "..." : "Post", 12.0f, 600,
                   can_post ? colors::kText : colors::kDim, 0);
  }

  ctx.restore();
}

void UiRenderer::draw_community_notifications_popover(BLContext& ctx) {
  comm_notif_pop_rect_ = {};
  comm_notif_mark_all_btn_ = {};
  comm_notif_hits_.clear();
  if (!comm_notif_pop_open_ || !snap_.community_logged_in || layout_.hdr_notif_btn.empty()) return;

  auto micro_text_cb = [this](BLContext& c, float x, float cy, const char* txt, float sz, int w,
                              uint32_t col, int align, float max_w) {
    draw_micro_text_line(c, x, cy, txt, sz, w, col, align, max_w);
  };

  const float pw = 342.0f;
  const float head_h = 36.0f;
  const float row_h = 68.0f;
  const size_t n_items = snap_.community_notifications.size();
  const float list_h =
      (n_items == 0u) ? 72.0f : std::min(308.0f, static_cast<float>(n_items) * row_h);
  const float ph = head_h + list_h;
  const float px =
      std::clamp(layout_.hdr_notif_btn.x + layout_.hdr_notif_btn.w - pw, 12.0f, layout_.width - pw - 12.0f);
  const float py = kHeaderH + 6.0f;
  comm_notif_pop_rect_ = {px, py, pw, ph};

  draw_comm_popover_surface(ctx, comm_notif_pop_rect_, 10.0f);

  // Header
  draw_text_line(ctx, px + 14.0f, py + 18.0f, "Notifications", 12.5f, 700, colors::kText, -1);
  if (snap_.community_unread_notifications > 0) {
    const std::string cnt_s = std::to_string(snap_.community_unread_notifications);
    const float nw = std::max(18.0f, measure_micro_text(cnt_s.c_str(), 10.0f, 700) + 10.0f);
    const float nx = px + 14.0f + measure_text("Notifications", 12.5f, 700) + 7.0f;
    ctx.fill_round_rect(BLRoundRect(nx, py + 10.0f, nw, 16.0f, 8.0f), rgba(0x2EC96A6Eu));
    draw_micro_text_line(ctx, nx + nw * 0.5f, py + 18.0f, cnt_s.c_str(), 10.0f, 700,
                         colors::kDotDist, 0);

    comm_notif_mark_all_btn_ = {px + pw - 96.0f, py + 7.0f, 84.0f, 22.0f};
    draw_text_line(ctx, px + pw - 12.0f, py + 18.0f, "Mark all read", 11.8f, 500,
                   comm_notif_mark_all_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                         : colors::kAcc2,
                   1);
  }
  ctx.fill_rect(BLRect(px + 1.0f, py + head_h - 1.0f, pw - 2.0f, 1.0f), rgba(colors::kBorderFaint));

  const float list_top = py + head_h;
  ctx.save();
  ctx.clip_to_rect(BLRect(px + 1.0f, list_top, pw - 2.0f, list_h));

  if (n_items == 0u) {
    comm_notif_max_scroll_y_ = 0.0f;
    comm_notif_scroll_y_ = 0.0f;
    draw_text_line(ctx, px + pw * 0.5f, list_top + 36.0f,
                   snap_.community_notifications_loading ? "Loading notifications..."
                                                         : "No notifications yet.",
                   12.2f, 400, colors::kMuted, 0);
  } else {
    const float total_h = static_cast<float>(n_items) * row_h;
    comm_notif_max_scroll_y_ = std::max(0.0f, total_h - list_h);
    comm_notif_scroll_y_ = std::clamp(comm_notif_scroll_y_, 0.0f, comm_notif_max_scroll_y_);

    float ry = list_top - comm_notif_scroll_y_;
    for (const auto& n : snap_.community_notifications) {
      const UiRect rr{px + 1.0f, ry, pw - 2.0f, row_h};
      if (rr.y + rr.h >= list_top - 10.0f && rr.y <= list_top + list_h + 10.0f) {
        const bool hov = rr.contains(hover_x_, hover_y_);
        if (hov) {
          ctx.fill_rect(BLRect(rr.x, rr.y, rr.w, rr.h), rgba(colors::kHoverRow));
        } else if (!n.is_read) {
          ctx.fill_rect(BLRect(rr.x, rr.y, rr.w, rr.h), rgba(colors::kWhiteSoft));
        }
        ctx.fill_rect(BLRect(rr.x, rr.y + rr.h - 1.0f, rr.w, 1.0f), rgba(colors::kBorderFaint));

        if (!n.is_read) {
          ctx.fill_circle(BLCircle(px + 11.0f, ry + 22.0f, 3.0f), rgba(colors::kDotDist));
        }
        draw_avatar_circle(ctx, px + 30.0f, ry + 24.0f, 10.5f, n.actor.handle, n.actor.avatar_url,
                           snap_.community_avatar_paths, comm_avatar_cache_, micro_text_cb);

        const float tx = px + 48.0f;
        const float tw = pw - 60.0f;
        const std::string verb = (n.type == "reply") ? " replied on " : " commented on ";
        const std::string line1 = "@" + n.actor.handle + verb + n.rig_title;
        draw_text_line(ctx, tx, ry + 17.0f, line1.c_str(), 12.0f, !n.is_read ? 600 : 500,
                       colors::kText, -1, tw);
        const std::string quote = "\"" + n.comment_snippet + "\"";
        draw_text_line(ctx, tx, ry + 35.0f, quote.c_str(), 11.8f, 400, colors::kMuted, -1, tw);

        const std::string t_str = format_relative_time(n.created_at);
        draw_text_line(ctx, tx, ry + 53.0f, t_str.c_str(), 11.0f, 400, colors::kDim, -1, 90.0f);
        if (n.rig_is_private) {
          const float tx_priv = tx + measure_text(t_str.c_str(), 11.0f, 400) + 8.0f;
          const UiRect pp{tx_priv, ry + 45.0f, 46.0f, 15.0f};
          draw_outline_btn(ctx, pp, 4.0f, colors::kAccBg, colors::kAccBorder);
          draw_micro_text_line(ctx, pp.x + 23.0f, pp.y + 7.5f, "Private", 9.5f, 600, colors::kAcc2,
                               0);
        }
        comm_notif_hits_.push_back({rr, n.id, n.rig_id, n.comment_id, n.rig_is_private});
      }
      ry += row_h;
    }
    draw_comm_scrollbar(ctx, px + pw - 6.0f, list_top, list_h, comm_notif_scroll_y_,
                        comm_notif_max_scroll_y_);
  }

  ctx.restore();
}

void UiRenderer::draw_community_modals(BLContext& ctx) {
  // Notifications popover works on BOTH Rig screen and Community screen
  if (comm_notif_pop_open_ && snap_.community_modal == 0u) {
    draw_community_notifications_popover(ctx);
  }
  if (snap_.community_modal == 0u) return;

  ctx.fill_rect(BLRect(0.0f, 0.0f, layout_.width, layout_.height), rgba(0x9C0A0908u));

  auto draw_comm_modal_glass = [&](const UiRect& r, float radius = 12.0f) {
    struct ModalShadowLayer {
      float spread;
      float dy;
      uint32_t col;
    };
    constexpr ModalShadowLayer kSh[6] = {
        {18.0f, 14.0f, 0x0A000000u},
        {13.0f, 10.0f, 0x10000000u},
        {9.0f,  7.0f,  0x18000000u},
        {5.5f,  4.2f,  0x22000000u},
        {3.0f,  2.2f,  0x30000000u},
        {1.2f,  1.0f,  0x42000000u},
    };
    for (const auto& sh : kSh) {
      ctx.fill_round_rect(BLRoundRect(r.x - sh.spread * 0.5f, r.y + sh.dy - sh.spread * 0.35f,
                                      r.w + sh.spread, r.h + sh.spread, radius + sh.spread * 0.45f),
                          rgba(sh.col));
    }
    ctx.set_stroke_width(1.0);
    ctx.stroke_round_rect(BLRoundRect(r.x - 0.5f, r.y - 0.5f, r.w + 1.0f, r.h + 1.0f, radius + 0.5f),
                          rgba(0xE6000000u));
    ctx.fill_round_rect(BLRoundRect(r.x, r.y, r.w, r.h, radius), rgba(0xEB1C1B1Au));
    ctx.stroke_round_rect(BLRoundRect(r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, radius),
                          rgba(0x2BFFFFFFu));
  };

  auto text_cb = [this](BLContext& c, float x, float cy, const char* txt, float sz, int w,
                        uint32_t col, int align, float max_w) {
    draw_text_line(c, x, cy, txt, sz, w, col, align, max_w);
  };
  auto meas_cb = [this](const char* txt, float sz, int w) { return measure_text(txt, sz, w); };

  comm_modal_close_btn_ = {};
  comm_modal_primary_btn_ = {};
  comm_modal_secondary_btn_ = {};
  comm_pub_title_rect_ = {};
  comm_pub_gear_rect_ = {};
  comm_pub_note_rect_ = {};
  comm_pub_upload_cover_btn_ = {};
  comm_pub_reset_cover_btn_ = {};
  comm_pub_vis_public_ = {};
  comm_pub_vis_private_ = {};
  comm_pub_tag_chips_.clear();
  comm_report_input_rect_ = {};

  if (snap_.community_modal == 1u || snap_.community_modal == 7u) {
    const bool is_edit_mode = (snap_.community_modal == 7u);
    if (!is_edit_mode && !comm_pub_initialized_) {
      comm_pub_title_ = strip_preset_cat_prefix(snap_.active_preset_name);
      comm_pub_category_ = assets::CommunityClient::folder_to_category(snap_.active_preset_folder);
      comm_pub_gear_.clear();
      comm_pub_note_.clear();
      comm_pub_tags_.clear();
      comm_pub_has_custom_cover_ = false;
      comm_pub_is_private_ = snap_.community_in_private_circle &&
                             (!snap_.community_publish_blocked_files.empty() ||
                              snap_.community_private_scope);
      comm_pub_initialized_ = true;
      text_cursor_ = comm_pub_title_.size();
      text_sel_anchor_ = text_cursor_;
      std::vector<uint8_t> real_png;
      if (render_community_board_png(real_png, comm_pub_category_) && !real_png.empty()) {
        if (bridge_) bridge_->community_set_publish_board_png(real_png);
        BLImage decoded;
        if (decoded.read_from_data(real_png.data(), real_png.size()) == BL_SUCCESS) {
          comm_pub_preview_img_ = std::move(decoded);
          comm_pub_preview_decoded_rev_ = snap_.community_publish_preview_rev;
        }
      }
    } else if (is_edit_mode && !comm_edit_rig_initialized_) {
      const auto& erig = comm_edit_rig_id_.empty() ? snap_.community_detail_rig : comm_ctx_rig_;
      const auto& src_rig = (!comm_edit_rig_id_.empty() && comm_ctx_rig_.id == comm_edit_rig_id_)
                                ? comm_ctx_rig_
                                : snap_.community_detail_rig;
      (void)erig;
      comm_edit_rig_id_ = src_rig.id;
      comm_pub_title_ = src_rig.title;
      comm_pub_category_ = src_rig.category.empty() ? "dist" : src_rig.category;
      comm_pub_gear_ = src_rig.gear_meta;
      comm_pub_note_ = src_rig.note;
      comm_pub_tags_ = src_rig.tags;
      comm_edit_rig_cover_png_.clear();
      comm_pub_has_custom_cover_ = false;
      comm_pub_preview_img_.reset();
      if (!src_rig.local_board_png_path.empty()) {
        BLImage decoded;
        if (decoded.read_from_file(src_rig.local_board_png_path.c_str()) == BL_SUCCESS) {
          comm_pub_preview_img_ = std::move(decoded);
        }
      }
      comm_edit_rig_initialized_ = true;
      text_cursor_ = comm_pub_title_.size();
      text_sel_anchor_ = text_cursor_;
    }
    const float mw = 740.0f;
    const float mh = 482.0f;
    comm_modal_rect_ = {(layout_.width - mw) * 0.5f, (layout_.height - mh) * 0.5f, mw, mh};
    draw_comm_modal_glass(comm_modal_rect_, 12.0f);

    draw_text_line(ctx, comm_modal_rect_.x + 20.0f, comm_modal_rect_.y + 24.0f,
                   is_edit_mode ? "Edit Rig" : "Share Rig to Community", 15.0f, 700, colors::kText,
                   -1);
    comm_modal_close_btn_ = {comm_modal_rect_.x + mw - 38.0f, comm_modal_rect_.y + 12.0f, 26.0f,
                             24.0f};
    draw_comm_close_icon(ctx, comm_modal_close_btn_.x + 13.0f, comm_modal_close_btn_.y + 12.0f,
                         11.0f,
                         comm_modal_close_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                            : colors::kMuted);
    ctx.fill_rect(BLRect(comm_modal_rect_.x, comm_modal_rect_.y + 46.0f, mw, 1.0f),
                  rgba(colors::kLine));

    const UiRect pv{comm_modal_rect_.x + 20.0f, comm_modal_rect_.y + 62.0f, 248.0f, 138.0f};
    if (!is_edit_mode && !comm_pub_has_custom_cover_ &&
        comm_pub_preview_decoded_rev_ != snap_.community_publish_preview_rev &&
        !snap_.community_publish_preview_png.empty()) {
      BLImage decoded;
      if (decoded.read_from_data(snap_.community_publish_preview_png.data(),
                                 snap_.community_publish_preview_png.size()) == BL_SUCCESS) {
        comm_pub_preview_img_ = std::move(decoded);
        comm_pub_preview_decoded_rev_ = snap_.community_publish_preview_rev;
      }
    }
    if (comm_pub_preview_img_.width() > 0) {
      BLPattern pat(comm_pub_preview_img_);
      pat.set_extend_mode(BL_EXTEND_MODE_PAD);
      const float sx = pv.w / static_cast<float>(comm_pub_preview_img_.width());
      const float sy = pv.h / static_cast<float>(comm_pub_preview_img_.height());
      BLMatrix2D m = BLMatrix2D::make_translation(pv.x, pv.y);
      m.scale(sx, sy);
      pat.set_transform(m);
      ctx.fill_round_rect(BLRoundRect(pv.x, pv.y, pv.w, pv.h, 7.0f), pat);
    } else {
      ctx.fill_round_rect(BLRoundRect(pv.x, pv.y, pv.w, pv.h, 7.0f), rgba(colors::kRecessed));
    }
    ctx.set_stroke_width(1.0);
    ctx.stroke_round_rect(BLRoundRect(pv.x + 0.5f, pv.y + 0.5f, pv.w - 1.0f, pv.h - 1.0f, 7.0f),
                          rgba(colors::kLine));

    float sy = pv.y + pv.h + 12.0f;
    const bool show_reset = !is_edit_mode && comm_pub_has_custom_cover_;
    const float up_w = show_reset ? 128.0f : pv.w;
    comm_pub_upload_cover_btn_ = {pv.x, sy, up_w, 26.0f};
    const bool hov_up = comm_pub_upload_cover_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_pub_upload_cover_btn_, 6.0f,
                     hov_up ? colors::kSel : colors::kControlBg,
                     hov_up ? colors::kBorderMid : colors::kBorderSubtle);
    draw_text_line(ctx, comm_pub_upload_cover_btn_.x + up_w * 0.5f, sy + 13.0f,
                   comm_pub_has_custom_cover_ ? "Change Cover..." : "Upload Cover...", 11.5f, 500,
                   colors::kSoft, 0);
    if (show_reset) {
      const float rst_w = pv.w - up_w - 6.0f;
      comm_pub_reset_cover_btn_ = {pv.x + up_w + 6.0f, sy, rst_w, 26.0f};
      const bool hov_rst = comm_pub_reset_cover_btn_.contains(hover_x_, hover_y_);
      draw_outline_btn(ctx, comm_pub_reset_cover_btn_, 6.0f,
                       hov_rst ? colors::kSel : colors::kControlBg,
                       hov_rst ? colors::kBorderMid : colors::kBorderSubtle);
      draw_text_line(ctx, comm_pub_reset_cover_btn_.x + rst_w * 0.5f, sy + 13.0f, "Use Board",
                     11.5f, 500, colors::kMuted, 0);
    }
    sy += 38.0f;
    const char* cap_lbl = comm_pub_has_custom_cover_
                              ? "Custom cover (640x360)"
                              : (is_edit_mode ? "Current cover image" : "Auto-captured board preview");
    draw_text_line(ctx, pv.x, sy, cap_lbl, 11.5f, 500, colors::kMuted, -1);
    sy += 20.0f;
    if (!is_edit_mode && !snap_.community_publish_t3k_refs.empty()) {
      const std::string t3k_lbl =
          "TONE3000 linked: " + std::to_string(snap_.community_publish_t3k_refs.size()) +
          " capture(s)";
      draw_text_line(ctx, pv.x, sy, t3k_lbl.c_str(), 12.0f, 500, colors::kAcc2, -1, pv.w);
      sy += 18.0f;
    }
    if (!is_edit_mode && !snap_.community_publish_ext_plugins.empty()) {
      const std::string ext_lbl =
          std::to_string(snap_.community_publish_ext_plugins.size()) + " VST3/AU marked optional";
      draw_text_line(ctx, pv.x, sy, ext_lbl.c_str(), 12.0f, 500, colors::kAmber, -1, pv.w);
    }

    const float rx = pv.x + pv.w + 22.0f;
    const float rw = (comm_modal_rect_.x + mw - 20.0f) - rx;
    draw_text_line(ctx, rx, comm_modal_rect_.y + 70.0f, "Title", 12.0f, 600, colors::kMuted, -1);
    comm_pub_title_rect_ = {rx + 58.0f, comm_modal_rect_.y + 56.0f, rw - 58.0f, 28.0f};
    draw_input_field(ctx, comm_pub_title_rect_, comm_pub_title_, "Rig title (3 to 60 chars)",
                     comm_focus_field_ == 2, text_cursor_, text_sel_anchor_, meas_cb, text_cb);

    draw_text_line(ctx, rx, comm_modal_rect_.y + 108.0f, "Style", 12.0f, 600, colors::kMuted, -1);
    float cx = rx + 58.0f;
    for (size_t i = 0; i < kModalCatPills.size(); ++i) {
      if (i == 4) cx = rx + 58.0f;
      const auto& p = kModalCatPills[i];
      const bool active = (comm_pub_category_ == p.key);
      const float pw = measure_text(p.label, 12.0f, 500) + 24.0f;
      const float py = (i < 4) ? (comm_modal_rect_.y + 95.0f) : (comm_modal_rect_.y + 123.0f);
      comm_pub_cat_pills_[i] = {cx, py, pw, 24.0f};
      draw_outline_btn(ctx, comm_pub_cat_pills_[i], 6.0f,
                       active ? colors::kAccBg : colors::kControlBg,
                       active ? colors::kAccBorder : colors::kLine);
      ctx.fill_circle(BLCircle(cx + 9.0f, py + 12.0f, 3.0f), rgba(p.dot));
      draw_text_line(ctx, cx + 17.0f, py + 12.0f, p.label, 12.0f, active ? 600 : 400,
                     active ? colors::kText : colors::kSoft, -1);
      cx += pw + 6.0f;
    }

    // All 18 tags selector (up to 3)
    const std::string tags_lbl = "Tags " + std::to_string(comm_pub_tags_.size()) + "/3";
    draw_text_line(ctx, rx, comm_modal_rect_.y + 166.0f, tags_lbl.c_str(), 11.5f, 600,
                   colors::kMuted, -1);
    float tx_m = rx + 58.0f;
    float ty_m = comm_modal_rect_.y + 155.0f;
    for (size_t i = 0; i < kAllCommTags.size(); ++i) {
      const char* t = kAllCommTags[i];
      const float tw = measure_text(t, 11.2f, 500) + 12.0f;
      if (tx_m > rx + 58.0f && tx_m + tw > rx + rw) {
        tx_m = rx + 58.0f;
        ty_m += 24.0f;
      }
      const UiRect tr{tx_m, ty_m, tw, 20.0f};
      const bool sel = contains_tag_ci(comm_pub_tags_, t);
      const bool hov = tr.contains(hover_x_, hover_y_);
      ctx.fill_round_rect(BLRoundRect(tr.x, tr.y, tr.w, tr.h, 4.5f),
                          rgba(sel ? colors::kAccBg : (hov ? 0x18FFFFFFu : 0x0EFFFFFFu)));
      if (sel) {
        ctx.set_stroke_width(1.0);
        ctx.stroke_round_rect(BLRoundRect(tr.x + 0.5f, tr.y + 0.5f, tr.w - 1.0f, tr.h - 1.0f, 4.5f),
                              rgba(colors::kAccBorder));
      }
      draw_text_line(ctx, tr.x + tr.w * 0.5f, tr.y + 10.0f, t, 11.2f, sel ? 600 : 400,
                     sel ? colors::kText : (hov ? colors::kSoft : colors::kMuted), 0);
      comm_pub_tag_chips_.push_back({tr, t});
      tx_m += tw + 4.5f;
    }

    const float gear_top = ty_m + 28.0f;
    draw_text_line(ctx, rx, gear_top + 14.0f, "Gear", 12.0f, 600, colors::kMuted, -1);
    comm_pub_gear_rect_ = {rx + 58.0f, gear_top, rw - 58.0f, 28.0f};
    draw_input_field(ctx, comm_pub_gear_rect_, comm_pub_gear_, "Guitar, pickups, tuning...",
                     comm_focus_field_ == 10, text_cursor_, text_sel_anchor_, meas_cb, text_cb);

    const float note_top = gear_top + 36.0f;
    draw_text_line(ctx, rx, note_top + 16.0f, "Note", 12.0f, 600, colors::kMuted, -1);
    comm_pub_note_rect_ = {rx + 58.0f, note_top, rw - 58.0f, 32.0f};
    draw_input_field(ctx, comm_pub_note_rect_, comm_pub_note_,
                     "Description, tips, signal notes (up to 500 chars)...",
                     comm_focus_field_ == 3, text_cursor_, text_sel_anchor_, meas_cb, text_cb);

    const float warn_top = note_top + 42.0f;
    const bool use_priv = !is_edit_mode && snap_.community_in_private_circle && comm_pub_is_private_;
    const bool blocked = !is_edit_mode && !use_priv && !snap_.community_publish_blocked_files.empty();
    const bool title_too_short = comm_pub_title_.size() < 3u;
    const bool disable_pub = blocked || title_too_short || snap_.community_publishing;
    if (use_priv) {
      const UiRect wr{rx, warn_top, rw, 40.0f};
      draw_outline_btn(ctx, wr, 7.0f, colors::kAccBg, colors::kAccBorder);
      draw_text_line(ctx, wr.x + 12.0f, wr.y + 20.0f,
                     "Private Vault · includes local .nam & IR files (circle only)", 12.0f, 500,
                     colors::kText, -1, rw - 24.0f);
    } else if (blocked) {
      const UiRect wr{rx, warn_top, rw, 54.0f};
      draw_outline_btn(ctx, wr, 7.0f, colors::kAmberBg, colors::kAmberBorder);
      std::string line1 = "Custom file blocked: " + snap_.community_publish_blocked_files[0];
      if (snap_.community_publish_blocked_files.size() > 1u) {
        line1 += " (+" + std::to_string(snap_.community_publish_blocked_files.size() - 1u) + " more)";
      }
      draw_text_line(ctx, wr.x + 12.0f, wr.y + 17.0f, line1.c_str(), 12.0f, 600, colors::kAmber, -1,
                     rw - 24.0f);
      draw_text_line(ctx, wr.x + 12.0f, wr.y + 36.0f,
                     "Replace or remove it. Only factory and TONE3000 assets allowed.", 12.0f, 400,
                     colors::kSoft, -1, rw - 24.0f);
    } else if (!snap_.community_publish_error.empty()) {
      draw_text_line(ctx, rx, warn_top + 14.0f, snap_.community_publish_error.c_str(), 12.0f, 500,
                     colors::kRedText, -1, rw);
    }

    ctx.fill_rect(BLRect(comm_modal_rect_.x, comm_modal_rect_.y + mh - 52.0f, mw, 1.0f),
                  rgba(colors::kLine));
    if (!is_edit_mode && snap_.community_in_private_circle) {
      const float vy = comm_modal_rect_.y + mh - 40.0f;
      const UiRect vseg{comm_modal_rect_.x + 20.0f, vy, 132.0f, 28.0f};
      draw_outline_btn(ctx, vseg, 6.0f, colors::kRecessed, colors::kBorderSubtle);
      comm_pub_vis_public_ = {vseg.x + 2.0f, vy + 2.0f, 63.0f, 24.0f};
      comm_pub_vis_private_ = {vseg.x + 67.0f, vy + 2.0f, 63.0f, 24.0f};
      if (!use_priv) {
        draw_outline_btn(ctx, comm_pub_vis_public_, 4.5f, colors::kSheet, colors::kBorderMid);
      } else {
        draw_outline_btn(ctx, comm_pub_vis_private_, 4.5f, colors::kAccBg, colors::kAccBorder);
      }
      draw_text_line(ctx, comm_pub_vis_public_.x + 31.5f, vy + 14.0f, "Public", 12.0f,
                     !use_priv ? 600 : 500, !use_priv ? colors::kText : colors::kMuted, 0);
      draw_text_line(ctx, comm_pub_vis_private_.x + 31.5f, vy + 14.0f, "Private", 12.0f,
                     use_priv ? 600 : 500, use_priv ? colors::kText : colors::kMuted, 0);
    } else {
      const std::string pub_as =
          is_edit_mode
              ? ("Editing rig by @" + snap_.community_handle)
              : (snap_.community_logged_in ? ("Publishing as @" + snap_.community_handle)
                                           : "Sign in required");
      draw_text_line(ctx, comm_modal_rect_.x + 20.0f, comm_modal_rect_.y + mh - 26.0f,
                     pub_as.c_str(), 12.0f, 400, colors::kMuted, -1);
    }

    const float prim_w = is_edit_mode ? 108.0f : (use_priv ? 114.0f : 96.0f);
    comm_modal_primary_btn_ = {comm_modal_rect_.x + mw - 20.0f - prim_w, comm_modal_rect_.y + mh - 40.0f,
                               prim_w, 28.0f};
    comm_modal_secondary_btn_ = {comm_modal_primary_btn_.x - 76.0f, comm_modal_rect_.y + mh - 40.0f,
                                 68.0f, 28.0f};
    draw_outline_btn(ctx, comm_modal_secondary_btn_, 6.0f, colors::kControlBg, colors::kLine);
    draw_text_line(ctx, comm_modal_secondary_btn_.x + 34.0f, comm_modal_secondary_btn_.y + 14.0f,
                   "Cancel", 12.0f, 500, colors::kSoft, 0);
    draw_outline_btn(ctx, comm_modal_primary_btn_, 6.0f,
                     disable_pub ? colors::kControlBg : colors::kAccBg,
                     disable_pub ? colors::kLine : colors::kAccBorder);
    const char* prim_lbl =
        snap_.community_publishing
            ? (is_edit_mode ? "Saving..." : "Publishing...")
            : (is_edit_mode ? "Save Changes" : (use_priv ? "Publish Private" : "Publish Rig"));
    draw_text_line(ctx, comm_modal_primary_btn_.x + prim_w * 0.5f, comm_modal_primary_btn_.y + 14.0f,
                   prim_lbl, 12.0f, 600, disable_pub ? colors::kDim : colors::kText, 0);
  } else if (snap_.community_modal == 2u) {
    const float mw = 392.0f;
    const float mh = 208.0f;
    comm_modal_rect_ = {(layout_.width - mw) * 0.5f, (layout_.height - mh) * 0.5f, mw, mh};
    draw_comm_modal_glass(comm_modal_rect_, 12.0f);
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 28.0f,
                   "Sign in to NamStage", 16.0f, 700, colors::kText, -1);
    comm_modal_close_btn_ = {comm_modal_rect_.x + mw - 38.0f, comm_modal_rect_.y + 14.0f, 26.0f,
                             24.0f};
    draw_comm_close_icon(ctx, comm_modal_close_btn_.x + 13.0f, comm_modal_close_btn_.y + 12.0f,
                         11.0f,
                         comm_modal_close_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                            : colors::kMuted);
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 56.0f,
                   "Use Google or a 6-digit email code in your browser.", 12.5f, 400,
                   colors::kSoft, -1, mw - 44.0f);
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 74.0f,
                   "Zero passwords stored anywhere.", 12.0f, 400, colors::kMuted, -1, mw - 44.0f);
    if (!snap_.community_auth_error.empty()) {
      draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 102.0f,
                     snap_.community_auth_error.c_str(), 12.0f, 500, colors::kRedText, -1,
                     mw - 44.0f);
    }
    comm_modal_primary_btn_ = {comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 124.0f, mw - 44.0f,
                               32.0f};
    draw_outline_btn(ctx, comm_modal_primary_btn_, 7.0f, colors::kAccBg, colors::kAccBorder);
    draw_text_line(ctx, comm_modal_primary_btn_.x + comm_modal_primary_btn_.w * 0.5f,
                   comm_modal_primary_btn_.y + 16.0f,
                   snap_.community_auth_busy ? "Waiting for browser..." : "Continue in Browser",
                   12.5f, 600, colors::kText, 0);
    comm_modal_secondary_btn_ = {comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 164.0f,
                                 mw - 44.0f, 28.0f};
    draw_outline_btn(ctx, comm_modal_secondary_btn_, 6.0f, colors::kControlBg, colors::kLine);
    draw_text_line(ctx, comm_modal_secondary_btn_.x + comm_modal_secondary_btn_.w * 0.5f,
                   comm_modal_secondary_btn_.y + 14.0f, "Cancel", 12.0f, 500, colors::kSoft, 0);
  } else if (snap_.community_modal == 3u) {
    const float mw = 392.0f;
    const float mh = 210.0f;
    comm_modal_rect_ = {(layout_.width - mw) * 0.5f, (layout_.height - mh) * 0.5f, mw, mh};
    draw_comm_modal_glass(comm_modal_rect_, 12.0f);
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 28.0f,
                   "Connect TONE3000", 16.0f, 700, colors::kText, -1);
    comm_modal_close_btn_ = {comm_modal_rect_.x + mw - 38.0f, comm_modal_rect_.y + 14.0f, 26.0f,
                             24.0f};
    draw_comm_close_icon(ctx, comm_modal_close_btn_.x + 13.0f, comm_modal_close_btn_.y + 12.0f,
                         11.0f,
                         comm_modal_close_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                            : colors::kMuted);
    const std::string p1 = "Connect your free TONE3000 account once to download";
    const std::string p2 =
        (snap_.community_t3k_prompt_title.empty() ? "this capture"
                                                  : snap_.community_t3k_prompt_title) +
        " automatically.";
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 56.0f, p1.c_str(), 12.5f,
                   400, colors::kSoft, -1, mw - 44.0f);
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 74.0f, p2.c_str(), 12.5f,
                   500, colors::kAcc2, -1, mw - 44.0f);
    comm_modal_primary_btn_ = {comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 124.0f, mw - 44.0f,
                               32.0f};
    draw_outline_btn(ctx, comm_modal_primary_btn_, 7.0f, colors::kAccBg, colors::kAccBorder);
    draw_text_line(ctx, comm_modal_primary_btn_.x + comm_modal_primary_btn_.w * 0.5f,
                   comm_modal_primary_btn_.y + 16.0f, "Connect TONE3000", 12.5f, 600, colors::kText,
                   0);
    comm_modal_secondary_btn_ = {comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 164.0f,
                                 mw - 44.0f, 28.0f};
    draw_outline_btn(ctx, comm_modal_secondary_btn_, 6.0f, colors::kControlBg, colors::kLine);
    draw_text_line(ctx, comm_modal_secondary_btn_.x + comm_modal_secondary_btn_.w * 0.5f,
                   comm_modal_secondary_btn_.y + 14.0f, "Load without capture", 12.0f, 500,
                   colors::kSoft, 0);
  } else if (snap_.community_modal == 4u) {
    const float mw = 392.0f;
    const float mh = 198.0f;
    comm_modal_rect_ = {(layout_.width - mw) * 0.5f, (layout_.height - mh) * 0.5f, mw, mh};
    draw_comm_modal_glass(comm_modal_rect_, 12.0f);
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 28.0f, "Report Rig",
                   16.0f, 700, colors::kText, -1);
    comm_modal_close_btn_ = {comm_modal_rect_.x + mw - 38.0f, comm_modal_rect_.y + 14.0f, 26.0f,
                             24.0f};
    draw_comm_close_icon(ctx, comm_modal_close_btn_.x + 13.0f, comm_modal_close_btn_.y + 12.0f,
                         11.0f,
                         comm_modal_close_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                            : colors::kMuted);
    draw_text_line(ctx, comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 54.0f,
                   "Share why this rig should be reviewed.", 12.0f, 400, colors::kMuted, -1);
    comm_report_input_rect_ = {comm_modal_rect_.x + 22.0f, comm_modal_rect_.y + 72.0f, mw - 44.0f,
                               34.0f};
    draw_input_field(ctx, comm_report_input_rect_, comm_report_reason_, "Reason for report...",
                     comm_focus_field_ == 4, text_cursor_, text_sel_anchor_, meas_cb, text_cb);
    comm_modal_primary_btn_ = {comm_modal_rect_.x + mw - 134.0f, comm_modal_rect_.y + mh - 46.0f,
                               112.0f, 28.0f};
    comm_modal_secondary_btn_ = {comm_modal_primary_btn_.x - 76.0f, comm_modal_rect_.y + mh - 46.0f,
                                 68.0f, 28.0f};
    draw_outline_btn(ctx, comm_modal_secondary_btn_, 6.0f, colors::kControlBg, colors::kLine);
    draw_text_line(ctx, comm_modal_secondary_btn_.x + 34.0f, comm_modal_secondary_btn_.y + 14.0f,
                   "Cancel", 12.0f, 500, colors::kSoft, 0);
    const bool rep_ready = comm_report_reason_.size() >= 3u;
    draw_outline_btn(ctx, comm_modal_primary_btn_, 6.0f,
                     rep_ready ? colors::kRedBg : colors::kControlBg,
                     rep_ready ? colors::kRedBorder : colors::kLine);
    draw_text_line(ctx, comm_modal_primary_btn_.x + 56.0f, comm_modal_primary_btn_.y + 14.0f,
                   "Submit Report", 12.0f, 600, rep_ready ? colors::kRedText : colors::kDim, 0);
  } else if (snap_.community_modal == 5u) {
    // Edit Profile Modal (Name, Bio, Website, YouTube, Instagram)
    if (!comm_edit_initialized_) {
      comm_edit_name_ = snap_.community_display_name;
      comm_edit_bio_ = snap_.community_bio;
      comm_edit_web_ = snap_.community_website_url;
      comm_edit_yt_ = snap_.community_youtube_url;
      comm_edit_ig_ = snap_.community_instagram_url;
      comm_edit_initialized_ = true;
      if (const std::string* f = active_community_text_field()) {
        text_cursor_ = f->size();
        text_sel_anchor_ = text_cursor_;
      }
    }
    const float mw = 480.0f;
    const float mh = 356.0f;
    comm_modal_rect_ = {(layout_.width - mw) * 0.5f, (layout_.height - mh) * 0.5f, mw, mh};
    draw_comm_modal_glass(comm_modal_rect_, 12.0f);

    draw_text_line(ctx, comm_modal_rect_.x + 20.0f, comm_modal_rect_.y + 24.0f, "Edit Profile",
                   15.0f, 700, colors::kText, -1);
    comm_modal_close_btn_ = {comm_modal_rect_.x + mw - 38.0f, comm_modal_rect_.y + 12.0f, 26.0f,
                             24.0f};
    draw_comm_close_icon(ctx, comm_modal_close_btn_.x + 13.0f, comm_modal_close_btn_.y + 12.0f,
                         11.0f,
                         comm_modal_close_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                            : colors::kMuted);
    ctx.fill_rect(BLRect(comm_modal_rect_.x, comm_modal_rect_.y + 46.0f, mw, 1.0f),
                  rgba(colors::kLine));

    const float lx = comm_modal_rect_.x + 20.0f;
    const float fx = lx + 82.0f;
    const float fw = mw - 40.0f - 82.0f;
    struct EditRowSpec {
      const char* label;
      const std::string* val;
      const char* placeholder;
    };
    const std::array<EditRowSpec, 5> rows = {{
        {"Name", &comm_edit_name_, "Display name"},
        {"Bio", &comm_edit_bio_, "Short bio (up to 160 chars)"},
        {"Website", &comm_edit_web_, "https://yoursite.com"},
        {"YouTube", &comm_edit_yt_, "https://youtube.com/@handle"},
        {"Instagram", &comm_edit_ig_, "https://instagram.com/handle"},
    }};
    float ry = comm_modal_rect_.y + 62.0f;
    for (size_t i = 0; i < rows.size(); ++i) {
      draw_text_line(ctx, lx, ry + 14.0f, rows[i].label, 12.0f, 600, colors::kMuted, -1);
      comm_edit_inputs_[i] = {fx, ry, fw, 28.0f};
      draw_input_field(ctx, comm_edit_inputs_[i], *rows[i].val, rows[i].placeholder,
                       comm_focus_field_ == static_cast<int>(5 + i), text_cursor_,
                       text_sel_anchor_, meas_cb, text_cb);
      ry += 42.0f;
    }

    if (!snap_.community_profile_error.empty()) {
      draw_text_line(ctx, lx, ry + 6.0f, snap_.community_profile_error.c_str(), 12.0f, 500,
                     colors::kRedText, -1, mw - 40.0f);
    }

    ctx.fill_rect(BLRect(comm_modal_rect_.x, comm_modal_rect_.y + mh - 52.0f, mw, 1.0f),
                  rgba(colors::kLine));
    comm_modal_primary_btn_ = {comm_modal_rect_.x + mw - 122.0f, comm_modal_rect_.y + mh - 40.0f,
                               102.0f, 28.0f};
    comm_modal_secondary_btn_ = {comm_modal_primary_btn_.x - 76.0f, comm_modal_rect_.y + mh - 40.0f,
                                 68.0f, 28.0f};
    draw_outline_btn(ctx, comm_modal_secondary_btn_, 6.0f, colors::kControlBg, colors::kLine);
    draw_text_line(ctx, comm_modal_secondary_btn_.x + 34.0f, comm_modal_secondary_btn_.y + 14.0f,
                   "Cancel", 12.0f, 500, colors::kSoft, 0);
    draw_outline_btn(ctx, comm_modal_primary_btn_, 6.0f, colors::kAccBg, colors::kAccBorder);
    draw_text_line(ctx, comm_modal_primary_btn_.x + 51.0f, comm_modal_primary_btn_.y + 14.0f,
                   snap_.community_profile_saving ? "Saving..." : "Save Changes", 12.0f, 600,
                   colors::kText, 0);
  } else if (snap_.community_modal == 6u) {
    const float mw = 416.0f;
    const float mh = 168.0f;
    comm_modal_rect_ = {(layout_.width - mw) * 0.5f, (layout_.height - mh) * 0.5f, mw, mh};
    draw_comm_modal_glass(comm_modal_rect_, 12.0f);
    draw_text_line(ctx, comm_modal_rect_.x + 20.0f, comm_modal_rect_.y + 28.0f, "Delete Rig?",
                   15.0f, 700, colors::kText, -1);
    comm_modal_close_btn_ = {comm_modal_rect_.x + mw - 38.0f, comm_modal_rect_.y + 14.0f, 24.0f,
                             24.0f};
    draw_comm_close_icon(ctx, comm_modal_close_btn_.x + 12.0f, comm_modal_close_btn_.y + 12.0f,
                         11.0f,
                         comm_modal_close_btn_.contains(hover_x_, hover_y_) ? colors::kText
                                                                            : colors::kMuted);
    const std::string rtitle = snap_.community_detail_rig.title.empty()
                                   ? std::string("this rig")
                                   : snap_.community_detail_rig.title;
    const std::string l1 = "Permanently delete \"" + rtitle + "\"?";
    draw_text_line(ctx, comm_modal_rect_.x + 20.0f, comm_modal_rect_.y + 58.0f, l1.c_str(), 12.5f,
                   500, colors::kSoft, -1, mw - 40.0f);
    draw_text_line(ctx, comm_modal_rect_.x + 20.0f, comm_modal_rect_.y + 78.0f,
                   "It will be removed from NamStage Community for everyone.", 12.0f, 400,
                   colors::kMuted, -1, mw - 40.0f);
    ctx.fill_rect(BLRect(comm_modal_rect_.x + 1.0f, comm_modal_rect_.y + mh - 56.0f, mw - 2.0f, 1.0f),
                  rgba(0x16FFFFFFu));
    const float by = comm_modal_rect_.y + mh - 43.0f;
    comm_modal_primary_btn_ = {comm_modal_rect_.x + mw - 108.0f, by, 88.0f, 30.0f};
    comm_modal_secondary_btn_ = {comm_modal_primary_btn_.x - 84.0f, by, 76.0f, 30.0f};
    const bool hov_can = comm_modal_secondary_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_modal_secondary_btn_, 7.0f, hov_can ? 0x22FFFFFFu : 0x10FFFFFFu,
                     hov_can ? 0x38FFFFFFu : 0x1FFFFFFFu);
    draw_text_line(ctx, comm_modal_secondary_btn_.x + comm_modal_secondary_btn_.w * 0.5f, by + 15.0f,
                   "Cancel", 12.0f, 500, hov_can ? colors::kText : colors::kSoft, 0);
    const bool hov_del = comm_modal_primary_btn_.contains(hover_x_, hover_y_);
    draw_outline_btn(ctx, comm_modal_primary_btn_, 7.0f, hov_del ? 0x44F06A6Au : 0x26F06A6Au,
                     hov_del ? 0xB8F06A6Au : 0x6EF06A6Au);
    draw_text_line(ctx, comm_modal_primary_btn_.x + comm_modal_primary_btn_.w * 0.5f, by + 15.0f,
                   "Delete", 12.0f, 600, hov_del ? 0xFFFFB2B2u : colors::kRedText, 0);
  }
}

std::string* UiRenderer::active_community_text_field(size_t* out_max_len) noexcept {
  if (!is_community_text_focused()) return nullptr;
  auto ret = [&](std::string& s, size_t cap) -> std::string* {
    if (out_max_len) *out_max_len = cap;
    return &s;
  };
  switch (comm_focus_field_) {
    case 1: return ret(comm_search_query_, 64u);
    case 2: return ret(comm_pub_title_, 60u);
    case 3: return ret(comm_pub_note_, 500u);
    case 4: return ret(comm_report_reason_, 240u);
    case 5: return ret(comm_edit_name_, 48u);
    case 6: return ret(comm_edit_bio_, 160u);
    case 7: return ret(comm_edit_web_, 200u);
    case 8: return ret(comm_edit_yt_, 200u);
    case 9: return ret(comm_edit_ig_, 200u);
    case 10: return ret(comm_pub_gear_, 80u);
    case 11: return ret(comm_comment_draft_, 500u);
    default: return nullptr;
  }
}

const std::string* UiRenderer::active_community_text_field_const() const noexcept {
  if (!is_community_text_focused()) return nullptr;
  switch (comm_focus_field_) {
    case 1: return &comm_search_query_;
    case 2: return &comm_pub_title_;
    case 3: return &comm_pub_note_;
    case 4: return &comm_report_reason_;
    case 5: return &comm_edit_name_;
    case 6: return &comm_edit_bio_;
    case 7: return &comm_edit_web_;
    case 8: return &comm_edit_yt_;
    case 9: return &comm_edit_ig_;
    case 10: return &comm_pub_gear_;
    case 11: return &comm_comment_draft_;
    default: return nullptr;
  }
}

bool UiRenderer::update_community_cursor_hint(float x, float y) {
  if (snap_.community_modal != 0u) {
    if ((snap_.community_modal == 1u || snap_.community_modal == 7u) &&
        (comm_pub_title_rect_.contains(x, y) || comm_pub_gear_rect_.contains(x, y) ||
         comm_pub_note_rect_.contains(x, y))) {
      cursor_hint_ = UiCursorHint::kDefault;
      return true;
    }
    if (snap_.community_modal == 4u && comm_report_input_rect_.contains(x, y)) {
      cursor_hint_ = UiCursorHint::kDefault;
      return true;
    }
    if (snap_.community_modal == 5u) {
      for (const auto& r : comm_edit_inputs_) {
        if (r.contains(x, y)) {
          cursor_hint_ = UiCursorHint::kDefault;
          return true;
        }
      }
    }
    bool hand = comm_modal_close_btn_.contains(x, y) || comm_modal_primary_btn_.contains(x, y) ||
                comm_modal_secondary_btn_.contains(x, y);
    if (!hand && snap_.community_modal == 1u) {
      for (const auto& r : comm_pub_cat_pills_) {
        if (r.contains(x, y)) { hand = true; break; }
      }
      if (!hand) {
        for (const auto& [tr, _] : comm_pub_tag_chips_) {
          if (tr.contains(x, y)) { hand = true; break; }
        }
      }
    }
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }

  if (comm_notif_pop_open_ && !comm_notif_pop_rect_.empty() && comm_notif_pop_rect_.contains(x, y)) {
    bool hand = (!comm_notif_mark_all_btn_.empty() && comm_notif_mark_all_btn_.contains(x, y));
    if (!hand) {
      for (const auto& nh : comm_notif_hits_) {
        if (nh.rect.contains(x, y)) { hand = true; break; }
      }
    }
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }

  if (layout_.hdr_community_btn.contains(x, y) ||
      (!layout_.hdr_notif_btn.empty() && layout_.hdr_notif_btn.contains(x, y))) {
    cursor_hint_ = UiCursorHint::kPointer;
    return true;
  }
  if (snap_.community_auditioning && comm_aud_pill_rect_.contains(x, y)) {
    cursor_hint_ =
        (comm_aud_exit_btn_.contains(x, y) || comm_aud_save_btn_.contains(x, y) || snap_.community_open)
            ? UiCursorHint::kPointer
            : UiCursorHint::kDefault;
    return true;
  }

  if (!snap_.community_open || y < kHeaderH || y >= layout_.bottombar.y) {
    return false;
  }

  if (comm_sort_menu_open_) {
    bool hand = false;
    for (const auto& r : comm_sort_items_) {
      if (r.contains(x, y)) { hand = true; break; }
    }
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }
  if (comm_filters_open_) {
    bool hand = comm_filters_reset_btn_.contains(x, y) || comm_fp_featured_.contains(x, y) ||
                comm_fp_creator_[0].contains(x, y) || comm_fp_creator_[1].contains(x, y);
    for (const auto& r : comm_fp_compat_) if (r.contains(x, y)) hand = true;
    for (const auto& r : comm_fp_type_) if (r.contains(x, y)) hand = true;
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }
  if (comm_account_menu_open_) {
    const bool hand =
        comm_account_menu_items_[0].contains(x, y) || comm_account_menu_items_[1].contains(x, y);
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }

  if (snap_.community_view == 0u) {
    if (comm_search_rect_.contains(x, y)) {
      if ((!comm_search_clear_btn_.empty() && comm_search_clear_btn_.contains(x, y)) ||
          comm_fav_filter_btn_.contains(x, y)) {
        cursor_hint_ = UiCursorHint::kPointer;
      } else {
        cursor_hint_ = UiCursorHint::kDefault;
      }
      return true;
    }
    bool hand = comm_sort_btn_.contains(x, y) || comm_filters_btn_.contains(x, y) ||
                comm_view_grid_btn_.contains(x, y) || comm_view_list_btn_.contains(x, y) ||
                comm_tags_toggle_btn_.contains(x, y) || comm_share_btn_.contains(x, y) ||
                comm_private_btn_.contains(x, y) || comm_invite_btn_.contains(x, y) ||
                comm_account_btn_.contains(x, y) || comm_clear_all_btn_.contains(x, y) ||
                comm_retry_btn_.contains(x, y) || comm_load_more_btn_.contains(x, y) ||
                comm_insp_aud_btn_.contains(x, y) || comm_insp_save_btn_.contains(x, y) ||
                comm_insp_detail_btn_.contains(x, y) || comm_insp_author_btn_.contains(x, y);
    for (const auto& r : comm_cat_pills_) if (r.contains(x, y)) hand = true;
    if (!hand) {
      for (const auto& [tr, _] : comm_tag_chips_) if (tr.contains(x, y)) { hand = true; break; }
    }
    if (!hand && y >= comm_feed_area_y_) {
      for (const auto& ch : comm_card_hits_) {
        if (ch.card_rect.contains(x, y)) { hand = true; break; }
      }
    }
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }

  if (snap_.community_view == 1u) {
    const bool hand = comm_back_btn_.contains(x, y) || comm_detail_star_btn_.contains(x, y) ||
                      comm_detail_web_btn_.contains(x, y) || comm_detail_copy_btn_.contains(x, y) ||
                      comm_detail_report_btn_.contains(x, y) ||
                      comm_detail_author_btn_.contains(x, y) ||
                      comm_detail_audition_btn_.contains(x, y) ||
                      comm_detail_save_btn_.contains(x, y);
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }

  if (snap_.community_view == 2u) {
    bool hand = comm_back_btn_.contains(x, y) || comm_prof_copy_btn_.contains(x, y) ||
                comm_prof_edit_btn_.contains(x, y) || comm_prof_signout_btn_.contains(x, y) ||
                comm_prof_tab_pub_.contains(x, y) || comm_prof_tab_fav_.contains(x, y) ||
                comm_prof_web_btn_.contains(x, y) || comm_prof_yt_btn_.contains(x, y) ||
                comm_prof_ig_btn_.contains(x, y) || comm_prof_name_rect_.contains(x, y) ||
                comm_prof_bio_rect_.contains(x, y);
    const bool is_own_prof = snap_.community_logged_in && !snap_.community_profile.handle.empty() &&
                             snap_.community_profile.handle == snap_.community_handle;
    if (is_own_prof && comm_prof_avatar_rect_.contains(x, y)) hand = true;
    if (!hand && y >= comm_prof_grid_y_) {
      for (const auto& ch : comm_card_hits_) {
        if (ch.card_rect.contains(x, y)) { hand = true; break; }
      }
    }
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }

  if (snap_.community_sidebar_open && !comm_sidebar_rect_.empty() &&
      comm_sidebar_rect_.contains(x, y)) {
    if (!comm_comment_input_rect_.empty() && comm_comment_input_rect_.contains(x, y)) {
      cursor_hint_ = UiCursorHint::kDefault;
      return true;
    }
    bool hand = comm_sidebar_close_btn_.contains(x, y) ||
                comm_sidebar_tab_info_.contains(x, y) ||
                comm_sidebar_tab_comments_.contains(x, y) ||
                (!comm_sidebar_assets_toggle_.empty() &&
                 comm_sidebar_assets_toggle_.contains(x, y)) ||
                comm_detail_star_btn_.contains(x, y) ||
                (!comm_detail_edit_btn_.empty() && comm_detail_edit_btn_.contains(x, y)) ||
                (!comm_detail_copy_btn_.empty() && comm_detail_copy_btn_.contains(x, y)) ||
                comm_detail_report_btn_.contains(x, y) ||
                comm_detail_author_btn_.contains(x, y) ||
                comm_detail_audition_btn_.contains(x, y) ||
                comm_detail_save_btn_.contains(x, y) ||
                (!comm_comment_post_btn_.empty() && comm_comment_post_btn_.contains(x, y)) ||
                (!comm_comment_cancel_reply_btn_.empty() &&
                 comm_comment_cancel_reply_btn_.contains(x, y));
    if (!hand) {
      for (const auto& ch : comm_comment_hits_) {
        if ((!ch.reply_btn.empty() && ch.reply_btn.contains(x, y)) ||
            (!ch.delete_btn.empty() && ch.delete_btn.contains(x, y))) {
          hand = true;
          break;
        }
      }
    }
    cursor_hint_ = hand ? UiCursorHint::kPointer : UiCursorHint::kDefault;
    return true;
  }

  cursor_hint_ = UiCursorHint::kDefault;
  return true;
}

bool UiRenderer::handle_community_pointer_down(float x, float y, uint32_t button, uint32_t) {
  if (!bridge_) return false;

  // Right-click on any Community rig card opens context menu
  if (button == 2u) {
    if (snap_.community_modal != 0u) return true;
    comm_ctx_open_ = false;
    comm_sort_menu_open_ = false;
    comm_filters_open_ = false;
    comm_account_menu_open_ = false;
    if (snap_.community_open && (snap_.community_view == 0u || snap_.community_view == 2u)) {
      const float card_min_y = (snap_.community_view == 2u) ? comm_prof_grid_y_ : comm_feed_area_y_;
      if (y >= card_min_y) {
        for (const auto& ch : comm_card_hits_) {
          if (ch.card_rect.contains(x, y)) {
            auto find_rig = [&](const std::vector<assets::CommunityRigItem>& vec) -> bool {
              for (const auto& item : vec) {
                if (item.id == ch.id) {
                  comm_ctx_rig_ = item;
                  return true;
                }
              }
              return false;
            };
            bool found = find_rig(snap_.community_items);
            if (!found) found = find_rig(snap_.community_profile.rigs.items);
            if (!found) found = find_rig(snap_.community_profile_favorites);
            if (found) {
              comm_ctx_x_ = x;
              comm_ctx_y_ = y;
              comm_ctx_open_ = true;
              return true;
            }
          }
        }
      }
    }
    if (snap_.community_open && y >= kHeaderH && y < layout_.bottombar.y) return true;
    return false;
  }

  // Block other non-primary clicks from leaking through Community modals or workspace
  if (button != 1u) {
    if (snap_.community_modal != 0u) return true;
    if (snap_.community_open && y >= kHeaderH && y < layout_.bottombar.y) return true;
    return false;
  }

  // Handle clicks on open right-click context menu first
  if (comm_ctx_open_) {
    const auto target_rig = comm_ctx_rig_;
    int chosen_action = 0;
    for (const auto& act : comm_ctx_actions_) {
      if (act.rect.contains(x, y)) {
        chosen_action = act.action_id;
        break;
      }
    }
    comm_ctx_open_ = false;
    if (chosen_action == 0) {
      return true;
    }
    switch (chosen_action) {
      case 1:
        if (snap_.community_auditioning && snap_.community_audition_rig_id == target_rig.id) {
          bridge_->community_exit_audition();
        } else {
          bridge_->community_audition_rig(target_rig.id);
        }
        sync_from_bridge();
        return true;
      case 2:
        bridge_->community_save_rig_to_presets(target_rig.id);
        sync_from_bridge();
        return true;
      case 3:
        bridge_->community_open_detail(target_rig.id);
        sync_from_bridge();
        return true;
      case 4:
        bridge_->community_toggle_favorite(target_rig.id, !target_rig.favorited_by_me);
        sync_from_bridge();
        return true;
      case 5:
        if (!target_rig.author.handle.empty()) {
          comm_prof_tab_ = 0;
          comm_prof_scroll_y_ = 0.0f;
          bridge_->community_open_profile(target_rig.author.handle);
          sync_from_bridge();
        }
        return true;
      case 6:
        if (!target_rig.is_private && bridge_->community_copy_rig_link(target_rig.slug)) {
          comm_local_toast_ = "Link copied";
          comm_local_toast_until_ms_ = comm_now_ms() + 1800u;
        }
        return true;
      case 7:
        if (!target_rig.is_private) {
          bridge_->community_open_rig_in_browser(target_rig.slug);
        }
        return true;
      case 8:
        comm_ctx_rig_ = target_rig;
        comm_edit_rig_id_ = target_rig.id;
        comm_edit_rig_initialized_ = false;
        bridge_->community_set_modal(7);
        sync_from_bridge();
        if (snap_.community_modal == 7u) {
          comm_focus_field_ = 2;
        }
        return true;
      case 9:
        bridge_->community_open_detail(target_rig.id);
        bridge_->community_set_modal(6);
        sync_from_bridge();
        return true;
      default:
        return true;
    }
  }

  auto focus_field = [&](int fid) {
    comm_focus_field_ = fid;
    if (const std::string* s = active_community_text_field()) {
      text_cursor_ = s->size();
      text_sel_anchor_ = text_cursor_;
    } else {
      text_cursor_ = 0;
      text_sel_anchor_ = 0;
    }
  };

  auto apply_ext_filters = [&](const std::string& q, const std::string& cat,
                               const std::string& sort, bool fav_only, const std::string& compat,
                               const std::string& rtype, bool ver_only, bool feat_only,
                               const std::vector<std::string>& tags) {
    comm_search_dirty_ms_ = 0u;
    comm_scroll_y_ = 0.0f;
    bridge_->community_set_extended_filters(q, cat, sort, fav_only, compat, rtype, ver_only,
                                            feat_only, tags);
    sync_from_bridge();
  };

  // Check Community modals FIRST so clicks on header buttons behind a modal are properly consumed
  if (snap_.community_modal != 0u) {
    if (comm_modal_close_btn_.contains(x, y) || !comm_modal_rect_.contains(x, y)) {
      if (snap_.community_modal == 2u && snap_.community_auth_busy) {
        bridge_->community_cancel_sign_in();
      }
      comm_focus_field_ = 0;
      comm_pub_initialized_ = false;
      comm_edit_rig_initialized_ = false;
      comm_edit_initialized_ = false;
      bridge_->community_set_modal(0);
      sync_from_bridge();
      return true;
    }
    if (snap_.community_modal == 1u || snap_.community_modal == 7u) {
      const bool is_edit_mode = (snap_.community_modal == 7u);
      if (comm_pub_title_rect_.contains(x, y)) {
        focus_field(2);
        return true;
      }
      if (comm_pub_gear_rect_.contains(x, y)) {
        focus_field(10);
        return true;
      }
      if (comm_pub_note_rect_.contains(x, y)) {
        focus_field(3);
        return true;
      }
      if (!comm_pub_upload_cover_btn_.empty() && comm_pub_upload_cover_btn_.contains(x, y)) {
        std::vector<uint8_t> custom_png;
        if (bridge_->community_pick_cover_image(custom_png) && !custom_png.empty()) {
          BLImage decoded;
          if (decoded.read_from_data(custom_png.data(), custom_png.size()) == BL_SUCCESS) {
            comm_pub_preview_img_ = std::move(decoded);
            comm_pub_has_custom_cover_ = true;
            if (is_edit_mode) {
              comm_edit_rig_cover_png_ = std::move(custom_png);
            } else {
              bridge_->community_set_publish_board_png(custom_png);
            }
          }
        }
        sync_from_bridge();
        return true;
      }
      if (!is_edit_mode && !comm_pub_reset_cover_btn_.empty() &&
          comm_pub_reset_cover_btn_.contains(x, y)) {
        comm_pub_has_custom_cover_ = false;
        std::vector<uint8_t> real_png;
        if (render_community_board_png(real_png, comm_pub_category_) && !real_png.empty()) {
          bridge_->community_set_publish_board_png(real_png);
          BLImage decoded;
          if (decoded.read_from_data(real_png.data(), real_png.size()) == BL_SUCCESS) {
            comm_pub_preview_img_ = std::move(decoded);
          }
        }
        sync_from_bridge();
        return true;
      }
      for (size_t i = 0; i < kModalCatPills.size(); ++i) {
        if (comm_pub_cat_pills_[i].contains(x, y)) {
          comm_pub_category_ = kModalCatPills[i].key;
          if (!is_edit_mode && !comm_pub_has_custom_cover_) {
            std::vector<uint8_t> real_png;
            if (render_community_board_png(real_png, comm_pub_category_) && !real_png.empty()) {
              bridge_->community_set_publish_board_png(real_png);
              BLImage decoded;
              if (decoded.read_from_data(real_png.data(), real_png.size()) == BL_SUCCESS) {
                comm_pub_preview_img_ = std::move(decoded);
              }
            }
          }
          return true;
        }
      }
      for (const auto& [tr, lbl] : comm_pub_tag_chips_) {
        if (tr.contains(x, y)) {
          auto it = std::find(comm_pub_tags_.begin(), comm_pub_tags_.end(), lbl);
          if (it != comm_pub_tags_.end()) {
            comm_pub_tags_.erase(it);
          } else if (comm_pub_tags_.size() < 3u) {
            comm_pub_tags_.push_back(lbl);
          }
          if (!is_edit_mode) bridge_->community_set_publish_tags(comm_pub_tags_);
          return true;
        }
      }
      if (!is_edit_mode && snap_.community_in_private_circle && comm_pub_vis_public_.contains(x, y)) {
        comm_pub_is_private_ = false;
        return true;
      }
      if (!is_edit_mode && snap_.community_in_private_circle && comm_pub_vis_private_.contains(x, y)) {
        comm_pub_is_private_ = true;
        return true;
      }
      if (comm_modal_secondary_btn_.contains(x, y)) {
        comm_focus_field_ = 0;
        comm_pub_initialized_ = false;
        comm_edit_rig_initialized_ = false;
        bridge_->community_set_modal(0);
        sync_from_bridge();
        return true;
      }
      const bool use_priv = !is_edit_mode && snap_.community_in_private_circle && comm_pub_is_private_;
      if (comm_modal_primary_btn_.contains(x, y) &&
          (is_edit_mode || use_priv || snap_.community_publish_blocked_files.empty()) &&
          comm_pub_title_.size() >= 3u && !snap_.community_publishing) {
        if (is_edit_mode) {
          bridge_->community_update_rig(comm_edit_rig_id_, comm_pub_title_, comm_pub_category_,
                                        comm_pub_note_, comm_pub_gear_, comm_pub_tags_,
                                        comm_edit_rig_cover_png_);
        } else {
          bridge_->community_set_publish_tags(comm_pub_tags_);
          bridge_->community_publish_current_rig(comm_pub_title_, comm_pub_category_, comm_pub_note_,
                                                 comm_pub_gear_, use_priv);
        }
        sync_from_bridge();
        return true;
      }
    } else if (snap_.community_modal == 2u) {
      if (comm_modal_primary_btn_.contains(x, y)) {
        bridge_->community_sign_in();
        sync_from_bridge();
        return true;
      }
      if (comm_modal_secondary_btn_.contains(x, y)) {
        bridge_->community_cancel_sign_in();
        bridge_->community_set_modal(0);
        sync_from_bridge();
        return true;
      }
    } else if (snap_.community_modal == 3u) {
      if (comm_modal_primary_btn_.contains(x, y)) {
        bridge_->community_set_modal(0);
        bridge_->t3k_sign_in();
        sync_from_bridge();
        return true;
      }
      if (comm_modal_secondary_btn_.contains(x, y)) {
        bridge_->community_resume_pending_t3k(true);
        sync_from_bridge();
        return true;
      }
    } else if (snap_.community_modal == 4u) {
      if (comm_report_input_rect_.contains(x, y)) {
        focus_field(4);
        return true;
      }
      if (comm_modal_secondary_btn_.contains(x, y)) {
        comm_focus_field_ = 0;
        bridge_->community_set_modal(0);
        sync_from_bridge();
        return true;
      }
      if (comm_modal_primary_btn_.contains(x, y) && comm_report_reason_.size() >= 3u) {
        bridge_->community_report_rig(snap_.community_detail_rig.id, comm_report_reason_);
        comm_report_reason_.clear();
        comm_focus_field_ = 0;
        sync_from_bridge();
        return true;
      }
    } else if (snap_.community_modal == 5u) {
      for (size_t i = 0; i < comm_edit_inputs_.size(); ++i) {
        if (comm_edit_inputs_[i].contains(x, y)) {
          focus_field(static_cast<int>(5 + i));
          return true;
        }
      }
      if (comm_modal_secondary_btn_.contains(x, y)) {
        comm_focus_field_ = 0;
        comm_edit_initialized_ = false;
        bridge_->community_set_modal(0);
        sync_from_bridge();
        return true;
      }
      if (comm_modal_primary_btn_.contains(x, y)) {
        bridge_->community_update_profile(comm_edit_name_, comm_edit_bio_, comm_edit_web_,
                                          comm_edit_yt_, comm_edit_ig_);
        sync_from_bridge();
        return true;
      }
    } else if (snap_.community_modal == 6u) {
      if (comm_modal_secondary_btn_.contains(x, y)) {
        bridge_->community_set_modal(0);
        sync_from_bridge();
        return true;
      }
      if (comm_modal_primary_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
        bridge_->community_delete_rig(snap_.community_detail_rig.id);
        bridge_->community_set_modal(0);
        sync_from_bridge();
        return true;
      }
    }
    return true;
  }

  if (!layout_.hdr_notif_btn.empty() && layout_.hdr_notif_btn.contains(x, y)) {
    comm_sort_menu_open_ = false;
    comm_filters_open_ = false;
    comm_account_menu_open_ = false;
    comm_notif_pop_open_ = !comm_notif_pop_open_;
    comm_notif_scroll_y_ = 0.0f;
    if (comm_notif_pop_open_) {
      bridge_->community_refresh_notifications();
      sync_from_bridge();
    }
    return true;
  }

  if (comm_notif_pop_open_) {
    if (!comm_notif_mark_all_btn_.empty() && comm_notif_mark_all_btn_.contains(x, y)) {
      bridge_->community_mark_all_notifications_read();
      sync_from_bridge();
      return true;
    }
    for (const auto& nh : comm_notif_hits_) {
      if (nh.rect.contains(x, y)) {
        comm_notif_pop_open_ = false;
        comm_focus_field_ = 0;
        bridge_->community_mark_notification_read(nh.id);
        bridge_->community_open_detail_tab(nh.rig_id, 1u, nh.comment_id, nh.is_private ? 1 : 0);
        sync_from_bridge();
        return true;
      }
    }
    if (comm_notif_pop_rect_.contains(x, y)) {
      return true;
    }
    comm_notif_pop_open_ = false;
    // Allow click outside popover to close it cleanly without triggering controls behind it
    return true;
  }

  if (layout_.hdr_community_btn.contains(x, y)) {
    comm_sort_menu_open_ = false;
    comm_filters_open_ = false;
    comm_account_menu_open_ = false;
    comm_notif_pop_open_ = false;
    comm_focus_field_ = 0;
    bridge_->community_set_open(!snap_.community_open);
    sync_from_bridge();
    return true;
  }

  if (snap_.community_auditioning && comm_aud_pill_rect_.contains(x, y)) {
    if (comm_aud_exit_btn_.contains(x, y)) {
      bridge_->community_exit_audition();
      sync_from_bridge();
      return true;
    }
    if (comm_aud_save_btn_.contains(x, y)) {
      bridge_->community_save_rig_to_presets(snap_.community_audition_rig_id);
      sync_from_bridge();
      return true;
    }
    if (snap_.community_open) {
      bridge_->community_set_open(false);
      sync_from_bridge();
    }
    return true;
  }

  if (!snap_.community_open) return false;
  if (y >= layout_.bottombar.y || y < kHeaderH) return false;

  if (comm_sort_menu_open_) {
    for (size_t i = 0; i < kSortOptions.size(); ++i) {
      if (comm_sort_items_[i].contains(x, y)) {
        comm_sort_menu_open_ = false;
        apply_ext_filters(comm_search_query_, snap_.community_category, kSortOptions[i].key,
                          snap_.community_fav_only, snap_.community_compat,
                          snap_.community_rig_type, snap_.community_verified_only,
                          snap_.community_featured_only, snap_.community_tags);
        return true;
      }
    }
    comm_sort_menu_open_ = false;
    return true;
  }

  if (comm_filters_open_) {
    if (comm_filters_reset_btn_.contains(x, y)) {
      apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                        snap_.community_fav_only, "", "", false, false, snap_.community_tags);
      return true;
    }
    for (size_t i = 0; i < kCompatOpts.size(); ++i) {
      if (comm_fp_compat_[i].contains(x, y)) {
        apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                          snap_.community_fav_only, kCompatOpts[i].first, snap_.community_rig_type,
                          snap_.community_verified_only, snap_.community_featured_only,
                          snap_.community_tags);
        return true;
      }
    }
    for (size_t i = 0; i < kTypeOpts.size(); ++i) {
      if (comm_fp_type_[i].contains(x, y)) {
        apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                          snap_.community_fav_only, snap_.community_compat, kTypeOpts[i].first,
                          snap_.community_verified_only, snap_.community_featured_only,
                          snap_.community_tags);
        return true;
      }
    }
    if (comm_fp_creator_[0].contains(x, y)) {
      apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                        snap_.community_fav_only, snap_.community_compat, snap_.community_rig_type,
                        false, snap_.community_featured_only, snap_.community_tags);
      return true;
    }
    if (comm_fp_creator_[1].contains(x, y)) {
      apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                        snap_.community_fav_only, snap_.community_compat, snap_.community_rig_type,
                        true, snap_.community_featured_only, snap_.community_tags);
      return true;
    }
    if (comm_fp_featured_.contains(x, y)) {
      apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                        snap_.community_fav_only, snap_.community_compat, snap_.community_rig_type,
                        snap_.community_verified_only, !snap_.community_featured_only,
                        snap_.community_tags);
      return true;
    }
    if (comm_filters_pop_rect_.contains(x, y)) {
      return true;
    }
    comm_filters_open_ = false;
    return true;
  }

  if (comm_account_menu_open_) {
    if (comm_account_menu_items_[0].contains(x, y)) {
      comm_account_menu_open_ = false;
      comm_prof_tab_ = 0;
      comm_prof_scroll_y_ = 0.0f;
      bridge_->community_open_profile(snap_.community_handle);
      bridge_->community_fetch_profile_favorites();
      sync_from_bridge();
      return true;
    }
    if (comm_account_menu_items_[1].contains(x, y)) {
      comm_account_menu_open_ = false;
      bridge_->community_sign_out();
      sync_from_bridge();
      return true;
    }
    comm_account_menu_open_ = false;
    return true;
  }

  if (comm_back_btn_.contains(x, y)) {
    comm_prof_scroll_y_ = 0.0f;
    bridge_->community_set_view(0);
    sync_from_bridge();
    return true;
  }

  // Option B: Docked Right Detail Sidebar clicks (works on Feed Grid and Profile views)
  if (snap_.community_sidebar_open && !comm_sidebar_rect_.empty() &&
      comm_sidebar_rect_.contains(x, y)) {
    if (comm_sidebar_close_btn_.contains(x, y)) {
      comm_focus_field_ = 0;
      comm_reply_parent_id_.clear();
      comm_reply_target_handle_.clear();
      bridge_->community_close_detail();
      sync_from_bridge();
      return true;
    }
    if (comm_sidebar_tab_info_.contains(x, y)) {
      comm_focus_field_ = 0;
      bridge_->community_set_sidebar_tab(0u);
      sync_from_bridge();
      return true;
    }
    if (comm_sidebar_tab_comments_.contains(x, y)) {
      bridge_->community_set_sidebar_tab(1u);
      sync_from_bridge();
      return true;
    }
    if (!comm_sidebar_assets_toggle_.empty() && comm_sidebar_assets_toggle_.contains(x, y)) {
      comm_sidebar_assets_expanded_ = !comm_sidebar_assets_expanded_;
      return true;
    }
    if (comm_detail_star_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      bridge_->community_toggle_favorite(snap_.community_detail_rig.id,
                                         !snap_.community_detail_rig.favorited_by_me);
      sync_from_bridge();
      return true;
    }
    if (!comm_detail_edit_btn_.empty() && comm_detail_edit_btn_.contains(x, y) &&
        !snap_.community_detail_rig.id.empty()) {
      comm_ctx_rig_ = snap_.community_detail_rig;
      comm_edit_rig_id_ = snap_.community_detail_rig.id;
      comm_edit_rig_initialized_ = false;
      bridge_->community_set_modal(7);
      sync_from_bridge();
      if (snap_.community_modal == 7u) focus_field(2);
      return true;
    }
    if (!comm_detail_copy_btn_.empty() && comm_detail_copy_btn_.contains(x, y)) {
      if (bridge_->community_copy_rig_link(snap_.community_detail_rig.slug)) {
        comm_local_toast_ = "Link copied";
        comm_local_toast_until_ms_ = comm_now_ms() + 1800u;
      }
      return true;
    }
    if (comm_detail_report_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      const auto& drig = snap_.community_detail_rig;
      const bool is_own_rig =
          snap_.community_logged_in &&
          ((!snap_.community_user_id.empty() && snap_.community_user_id == drig.author.id) ||
           (!snap_.community_handle.empty() && snap_.community_handle == drig.author.handle) ||
           snap_.community_is_admin);
      if (is_own_rig) {
        bridge_->community_set_modal(6);
        sync_from_bridge();
        return true;
      }
      if (!snap_.community_logged_in) {
        bridge_->community_set_modal(2);
        sync_from_bridge();
        return true;
      }
      comm_report_reason_.clear();
      bridge_->community_set_modal(4);
      sync_from_bridge();
      if (snap_.community_modal == 4u) focus_field(4);
      return true;
    }
    if (comm_detail_author_btn_.contains(x, y) && !snap_.community_detail_rig.author.handle.empty()) {
      comm_prof_tab_ = 0;
      comm_prof_scroll_y_ = 0.0f;
      bridge_->community_open_profile(snap_.community_detail_rig.author.handle);
      sync_from_bridge();
      return true;
    }
    if (comm_detail_audition_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      if (snap_.community_auditioning &&
          snap_.community_audition_rig_id == snap_.community_detail_rig.id) {
        bridge_->community_exit_audition();
      } else {
        bridge_->community_audition_rig(snap_.community_detail_rig.id);
      }
      sync_from_bridge();
      return true;
    }
    if (comm_detail_save_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      bridge_->community_save_rig_to_presets(snap_.community_detail_rig.id);
      sync_from_bridge();
      return true;
    }
    // Comment composer + reply/delete actions (always visible in unified sidebar)
    {
      if (!comm_comment_cancel_reply_btn_.empty() &&
          comm_comment_cancel_reply_btn_.contains(x, y)) {
        comm_reply_parent_id_.clear();
        comm_reply_target_handle_.clear();
        return true;
      }
      if (!comm_comment_input_rect_.empty() && comm_comment_input_rect_.contains(x, y)) {
        if (!snap_.community_logged_in) {
          bridge_->community_set_modal(2);
          sync_from_bridge();
          return true;
        }
        focus_field(11);
        return true;
      }
      if (!comm_comment_post_btn_.empty() && comm_comment_post_btn_.contains(x, y)) {
        if (!snap_.community_logged_in) {
          bridge_->community_set_modal(2);
          sync_from_bridge();
          return true;
        }
        if (!comm_comment_draft_.empty() && !snap_.community_detail_rig.id.empty() &&
            !snap_.community_comment_posting) {
          bridge_->community_post_comment(snap_.community_detail_rig.id, comm_comment_draft_,
                                          comm_reply_parent_id_);
          comm_comment_draft_.clear();
          comm_reply_parent_id_.clear();
          comm_reply_target_handle_.clear();
          text_cursor_ = 0;
          text_sel_anchor_ = 0;
          sync_from_bridge();
        }
        return true;
      }
      for (const auto& ch : comm_comment_hits_) {
        if (!ch.reply_btn.empty() && ch.reply_btn.contains(x, y)) {
          if (!snap_.community_logged_in) {
            bridge_->community_set_modal(2);
            sync_from_bridge();
            return true;
          }
          comm_reply_parent_id_ = ch.comment_id;
          comm_reply_target_handle_ = ch.author_handle;
          focus_field(11);
          return true;
        }
        if (!ch.delete_btn.empty() && ch.delete_btn.contains(x, y) &&
            !snap_.community_detail_rig.id.empty()) {
          bridge_->community_delete_comment(snap_.community_detail_rig.id, ch.comment_id);
          sync_from_bridge();
          return true;
        }
      }
    }
    return true;
  }

  if (snap_.community_view == 1u) {
    if (!comm_sidebar_assets_toggle_.empty() && comm_sidebar_assets_toggle_.contains(x, y)) {
      comm_sidebar_assets_expanded_ = !comm_sidebar_assets_expanded_;
      return true;
    }
    if (comm_detail_star_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      bridge_->community_toggle_favorite(snap_.community_detail_rig.id,
                                         !snap_.community_detail_rig.favorited_by_me);
      sync_from_bridge();
      return true;
    }
    if (!comm_detail_edit_btn_.empty() && comm_detail_edit_btn_.contains(x, y) &&
        !snap_.community_detail_rig.id.empty()) {
      comm_ctx_rig_ = snap_.community_detail_rig;
      comm_edit_rig_id_ = snap_.community_detail_rig.id;
      comm_edit_rig_initialized_ = false;
      bridge_->community_set_modal(7);
      sync_from_bridge();
      if (snap_.community_modal == 7u) focus_field(2);
      return true;
    }
    if (!comm_detail_copy_btn_.empty() && comm_detail_copy_btn_.contains(x, y)) {
      if (bridge_->community_copy_rig_link(snap_.community_detail_rig.slug)) {
        comm_local_toast_ = "Link copied";
        comm_local_toast_until_ms_ = comm_now_ms() + 1800u;
      }
      return true;
    }
    if (!comm_detail_web_btn_.empty() && comm_detail_web_btn_.contains(x, y)) {
      bridge_->community_open_rig_in_browser(snap_.community_detail_rig.slug);
      return true;
    }
    if (comm_detail_report_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      const auto& drig = snap_.community_detail_rig;
      const bool is_own_rig =
          snap_.community_logged_in &&
          ((!snap_.community_user_id.empty() && snap_.community_user_id == drig.author.id) ||
           (!snap_.community_handle.empty() && snap_.community_handle == drig.author.handle) ||
           snap_.community_is_admin);
      if (is_own_rig) {
        bridge_->community_set_modal(6);
        sync_from_bridge();
        return true;
      }
      if (!snap_.community_logged_in) {
        bridge_->community_set_modal(2);
        sync_from_bridge();
        return true;
      }
      comm_report_reason_.clear();
      bridge_->community_set_modal(4);
      sync_from_bridge();
      if (snap_.community_modal == 4u) focus_field(4);
      return true;
    }
    if (comm_detail_author_btn_.contains(x, y) && !snap_.community_detail_rig.author.handle.empty()) {
      comm_prof_tab_ = 0;
      comm_prof_scroll_y_ = 0.0f;
      bridge_->community_open_profile(snap_.community_detail_rig.author.handle);
      sync_from_bridge();
      return true;
    }
    if (comm_detail_audition_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      if (snap_.community_auditioning &&
          snap_.community_audition_rig_id == snap_.community_detail_rig.id) {
        bridge_->community_exit_audition();
      } else {
        bridge_->community_audition_rig(snap_.community_detail_rig.id);
      }
      sync_from_bridge();
      return true;
    }
    if (comm_detail_save_btn_.contains(x, y) && !snap_.community_detail_rig.id.empty()) {
      bridge_->community_save_rig_to_presets(snap_.community_detail_rig.id);
      sync_from_bridge();
      return true;
    }
    return true;
  }

  if (snap_.community_view == 2u) {
    const bool is_own_prof = snap_.community_logged_in && !snap_.community_profile.handle.empty() &&
                             snap_.community_profile.handle == snap_.community_handle;
    if (is_own_prof && comm_prof_avatar_rect_.contains(x, y)) {
      bridge_->community_upload_avatar();
      return true;
    }
    if (comm_prof_tab_pub_.contains(x, y)) {
      comm_prof_tab_ = 0;
      comm_prof_scroll_y_ = 0.0f;
      return true;
    }
    if (is_own_prof && comm_prof_tab_fav_.contains(x, y)) {
      comm_prof_tab_ = 1;
      comm_prof_scroll_y_ = 0.0f;
      bridge_->community_fetch_profile_favorites();
      return true;
    }
    if (is_own_prof && (comm_prof_edit_btn_.contains(x, y) ||
                        comm_prof_name_rect_.contains(x, y) ||
                        comm_prof_bio_rect_.contains(x, y))) {
      comm_edit_initialized_ = false;
      const int target_f = comm_prof_bio_rect_.contains(x, y) ? 6 : 5;
      bridge_->community_set_modal(5);
      sync_from_bridge();
      if (snap_.community_modal == 5u) focus_field(target_f);
      return true;
    }
    if (!comm_prof_web_btn_.empty() && comm_prof_web_btn_.contains(x, y)) {
      bridge_->community_open_external_url(snap_.community_profile.website_url);
      return true;
    }
    if (!comm_prof_yt_btn_.empty() && comm_prof_yt_btn_.contains(x, y)) {
      bridge_->community_open_external_url(snap_.community_profile.youtube_url);
      return true;
    }
    if (!comm_prof_ig_btn_.empty() && comm_prof_ig_btn_.contains(x, y)) {
      bridge_->community_open_external_url(snap_.community_profile.instagram_url);
      return true;
    }
    if (comm_prof_signout_btn_.contains(x, y)) {
      bridge_->community_sign_out();
      bridge_->community_set_view(0);
      sync_from_bridge();
      return true;
    }
    if (comm_prof_copy_btn_.contains(x, y)) {
      if (bridge_->community_copy_profile_link(snap_.community_profile.handle)) {
        comm_local_toast_ = "Profile link copied";
        comm_local_toast_until_ms_ = comm_now_ms() + 1800u;
      }
      return true;
    }
  } else {
    // Feed toolbar
    if (!comm_search_clear_btn_.empty() && comm_search_clear_btn_.contains(x, y)) {
      comm_search_query_.clear();
      text_cursor_ = 0;
      text_sel_anchor_ = 0;
      apply_ext_filters("", snap_.community_category, snap_.community_sort,
                        snap_.community_fav_only, snap_.community_compat, snap_.community_rig_type,
                        snap_.community_verified_only, snap_.community_featured_only,
                        snap_.community_tags);
      return true;
    }
    if (comm_fav_filter_btn_.contains(x, y)) {
      if (!snap_.community_logged_in) {
        bridge_->community_set_modal(2);
        sync_from_bridge();
        return true;
      }
      apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                        !snap_.community_fav_only, snap_.community_compat, snap_.community_rig_type,
                        snap_.community_verified_only, snap_.community_featured_only,
                        snap_.community_tags);
      return true;
    }
    if (comm_search_rect_.contains(x, y)) {
      focus_field(1);
      return true;
    }
    comm_focus_field_ = 0;

    for (size_t i = 0; i < kFeedCatPills.size(); ++i) {
      if (comm_cat_pills_[i].contains(x, y)) {
        apply_ext_filters(comm_search_query_, kFeedCatPills[i].key, snap_.community_sort,
                          snap_.community_fav_only, snap_.community_compat,
                          snap_.community_rig_type, snap_.community_verified_only,
                          snap_.community_featured_only, snap_.community_tags);
        return true;
      }
    }
    if (comm_sort_btn_.contains(x, y)) {
      comm_sort_menu_open_ = !comm_sort_menu_open_;
      comm_filters_open_ = false;
      comm_account_menu_open_ = false;
      return true;
    }
    if (comm_filters_btn_.contains(x, y)) {
      comm_filters_open_ = !comm_filters_open_;
      comm_sort_menu_open_ = false;
      comm_account_menu_open_ = false;
      return true;
    }
    if (comm_view_grid_btn_.contains(x, y)) {
      comm_list_view_ = false;
      comm_scroll_y_ = 0.0f;
      return true;
    }
    if (comm_view_list_btn_.contains(x, y)) {
      comm_list_view_ = true;
      comm_scroll_y_ = 0.0f;
      return true;
    }
    if (comm_tags_toggle_btn_.contains(x, y)) {
      comm_tags_expanded_ = !comm_tags_expanded_;
      return true;
    }
    for (const auto& [tr, lbl] : comm_tag_chips_) {
      if (tr.contains(x, y)) {
        auto next_tags = snap_.community_tags;
        auto it = std::find(next_tags.begin(), next_tags.end(), lbl);
        if (it != next_tags.end()) next_tags.erase(it);
        else next_tags.push_back(lbl);
        apply_ext_filters(comm_search_query_, snap_.community_category, snap_.community_sort,
                          snap_.community_fav_only, snap_.community_compat,
                          snap_.community_rig_type, snap_.community_verified_only,
                          snap_.community_featured_only, next_tags);
        return true;
      }
    }
    if (!comm_clear_all_btn_.empty() && comm_clear_all_btn_.contains(x, y)) {
      comm_search_query_.clear();
      apply_ext_filters("", "", snap_.community_sort, false, "", "", false, false, {});
      return true;
    }
    if (!comm_private_btn_.empty() && comm_private_btn_.contains(x, y)) {
      bridge_->community_set_private_scope(!snap_.community_private_scope);
      sync_from_bridge();
      return true;
    }
    if (!comm_invite_btn_.empty() && comm_invite_btn_.contains(x, y)) {
      bridge_->community_create_circle_invite();
      sync_from_bridge();
      return true;
    }
    if (comm_share_btn_.contains(x, y)) {
      comm_pub_initialized_ = false;
      bridge_->community_open_publish_modal();
      sync_from_bridge();
      if (snap_.community_modal == 1u) {
        focus_field(2);
      } else {
        comm_focus_field_ = 0;
      }
      return true;
    }
    if (comm_account_btn_.contains(x, y)) {
      if (snap_.community_logged_in) {
        comm_account_menu_open_ = !comm_account_menu_open_;
        comm_sort_menu_open_ = false;
        comm_filters_open_ = false;
      } else {
        bridge_->community_set_modal(2);
      }
      sync_from_bridge();
      return true;
    }
    if (comm_retry_btn_.contains(x, y)) {
      bridge_->community_refresh_feed();
      sync_from_bridge();
      return true;
    }
    if (comm_load_more_btn_.contains(x, y)) {
      bridge_->community_load_more();
      sync_from_bridge();
      return true;
    }

    // Inspector buttons (in List view)
    if (comm_list_view_ && !comm_selected_id_.empty()) {
      if (!comm_insp_author_btn_.empty() && comm_insp_author_btn_.contains(x, y)) {
        for (const auto& item : snap_.community_items) {
          if (item.id == comm_selected_id_ && !item.author.handle.empty()) {
            comm_prof_tab_ = 0;
            comm_prof_scroll_y_ = 0.0f;
            bridge_->community_open_profile(item.author.handle);
            sync_from_bridge();
            return true;
          }
        }
      }
      if (comm_insp_aud_btn_.contains(x, y)) {
        if (snap_.community_auditioning && snap_.community_audition_rig_id == comm_selected_id_) {
          bridge_->community_exit_audition();
        } else {
          bridge_->community_audition_rig(comm_selected_id_);
        }
        sync_from_bridge();
        return true;
      }
      if (comm_insp_save_btn_.contains(x, y)) {
        bridge_->community_save_rig_to_presets(comm_selected_id_);
        sync_from_bridge();
        return true;
      }
      if (comm_insp_detail_btn_.contains(x, y)) {
        bridge_->community_open_detail(comm_selected_id_);
        sync_from_bridge();
        return true;
      }
    }
  }

  // Gate card hit-testing by scroll viewport top so scrolled-under cards cannot intercept toolbar clicks
  const float card_min_y = (snap_.community_view == 2u) ? comm_prof_grid_y_ : comm_feed_area_y_;
  if (y >= card_min_y) {
    for (const auto& ch : comm_card_hits_) {
      if (!ch.star_btn.empty() && ch.star_btn.contains(x, y)) {
        bool cur_fav = false;
        bool found = false;
        auto find_fav = [&](const std::vector<assets::CommunityRigItem>& vec) {
          if (found) return;
          for (const auto& item : vec) {
            if (item.id == ch.id) {
              cur_fav = item.favorited_by_me;
              found = true;
              return;
            }
          }
        };
        if (snap_.community_view == 2u && comm_prof_tab_ == 1u) {
          find_fav(snap_.community_profile_favorites);
        }
        find_fav(snap_.community_items);
        find_fav(snap_.community_profile.rigs.items);
        find_fav(snap_.community_profile_favorites);
        if (!found && snap_.community_detail_rig.id == ch.id) {
          cur_fav = snap_.community_detail_rig.favorited_by_me;
        }
        bridge_->community_toggle_favorite(ch.id, !cur_fav);
        sync_from_bridge();
        return true;
      }
      if (!ch.audition_btn.empty() && ch.audition_btn.contains(x, y)) {
        if (snap_.community_auditioning && snap_.community_audition_rig_id == ch.id) {
          bridge_->community_exit_audition();
        } else {
          bridge_->community_audition_rig(ch.id);
        }
        sync_from_bridge();
        return true;
      }
      if (!ch.save_btn.empty() && ch.save_btn.contains(x, y)) {
        bridge_->community_save_rig_to_presets(ch.id);
        sync_from_bridge();
        return true;
      }
      if (!ch.link_btn.empty() && ch.link_btn.contains(x, y)) {
        if (bridge_->community_copy_rig_link(ch.slug)) {
          comm_local_toast_ = "Link copied";
          comm_local_toast_until_ms_ = comm_now_ms() + 1800u;
        }
        return true;
      }
      if (!ch.author_rect.empty() && ch.author_rect.contains(x, y)) {
        comm_prof_tab_ = 0;
        comm_prof_scroll_y_ = 0.0f;
        bridge_->community_open_profile(ch.author_handle);
        sync_from_bridge();
        return true;
      }
      if (ch.card_rect.contains(x, y)) {
        if (comm_list_view_ && snap_.community_view == 0u && !snap_.community_sidebar_open) {
          comm_selected_id_ = ch.id;
        } else {
          comm_selected_id_ = ch.id;
          bridge_->community_open_detail(ch.id);
          sync_from_bridge();
        }
        return true;
      }
    }
  }

  return true;
}

bool UiRenderer::handle_community_scroll(float x, float y, float dy) {
  // Always swallow scroll behind any active Community modal so Pedalboard/knobs never scroll
  if (snap_.community_modal != 0u) return true;
  if (comm_notif_pop_open_ && !comm_notif_pop_rect_.empty() && comm_notif_pop_rect_.contains(x, y)) {
    comm_notif_scroll_y_ =
        std::clamp(comm_notif_scroll_y_ - dy * 28.0f, 0.0f, comm_notif_max_scroll_y_);
    return true;
  }
  if (!snap_.community_open) return false;
  if (y < kHeaderH || y >= layout_.bottombar.y) return false;
  if (comm_sort_menu_open_ || comm_filters_open_ || comm_account_menu_open_) return true;
  if (snap_.community_sidebar_open && !comm_sidebar_rect_.empty() &&
      comm_sidebar_rect_.contains(x, y)) {
    comm_sidebar_scroll_y_ =
        std::clamp(comm_sidebar_scroll_y_ - dy * 28.0f, 0.0f, comm_sidebar_max_scroll_y_);
    return true;
  }
  if (snap_.community_view == 0u) {
    comm_scroll_y_ = std::clamp(comm_scroll_y_ - dy * 28.0f, 0.0f, comm_max_scroll_y_);
  } else if (snap_.community_view == 2u) {
    comm_prof_scroll_y_ =
        std::clamp(comm_prof_scroll_y_ - dy * 28.0f, 0.0f, comm_prof_max_scroll_y_);
  }
  return true;
}

bool UiRenderer::handle_community_key_down(uint32_t key, uint32_t mods) {
  if (!bridge_) return false;
  const bool shift = (mods & kModShift) != 0u;
  const bool cmd = (mods & kModCmd) != 0u || (mods & kModCtrl) != 0u;
  const bool opt = (mods & kModAlt) != 0u;

  if (key == 27u || key == 0xE01Bu) {
    if (comm_notif_pop_open_) {
      comm_notif_pop_open_ = false;
      return true;
    }
    if (comm_sort_menu_open_ || comm_filters_open_ || comm_account_menu_open_) {
      comm_sort_menu_open_ = false;
      comm_filters_open_ = false;
      comm_account_menu_open_ = false;
      return true;
    }
    if (snap_.community_modal != 0u) {
      if (snap_.community_modal == 2u && snap_.community_auth_busy) {
        bridge_->community_cancel_sign_in();
      }
      comm_focus_field_ = 0;
      comm_pub_initialized_ = false;
      comm_edit_initialized_ = false;
      bridge_->community_set_modal(0);
      sync_from_bridge();
      return true;
    }
    if (snap_.community_open) {
      if (comm_focus_field_ == 11) {
        if (!comm_reply_parent_id_.empty()) {
          comm_reply_parent_id_.clear();
          comm_reply_target_handle_.clear();
        }
        comm_focus_field_ = 0;
        return true;
      }
      if (comm_focus_field_ == 1) {
        if (!comm_search_query_.empty()) {
          comm_search_query_.clear();
          text_cursor_ = 0;
          text_sel_anchor_ = 0;
          comm_search_dirty_ms_ = 0u;
          comm_scroll_y_ = 0.0f;
          bridge_->community_set_extended_filters(
              "", snap_.community_category, snap_.community_sort, snap_.community_fav_only,
              snap_.community_compat, snap_.community_rig_type, snap_.community_verified_only,
              snap_.community_featured_only, snap_.community_tags);
          sync_from_bridge();
          return true;
        }
        comm_focus_field_ = 0;
        return true;
      }
      if (snap_.community_sidebar_open) {
        comm_reply_parent_id_.clear();
        comm_reply_target_handle_.clear();
        bridge_->community_close_detail();
        sync_from_bridge();
        return true;
      }
      if (snap_.community_view == 1u || snap_.community_view == 2u) {
        comm_prof_scroll_y_ = 0.0f;
        bridge_->community_set_view(0);
        sync_from_bridge();
        return true;
      }
      comm_focus_field_ = 0;
      bridge_->community_set_open(false);
      sync_from_bridge();
      return true;
    }
    return false;
  }

  // Cmd+F inside Community Feed focuses Search and selects all
  if (cmd && (key == 'f' || key == 'F') && snap_.community_open && snap_.community_modal == 0u) {
    if (snap_.community_view != 0u) {
      bridge_->community_set_view(0);
      sync_from_bridge();
    }
    comm_focus_field_ = 1;
    text_sel_anchor_ = 0;
    text_cursor_ = comm_search_query_.size();
    return true;
  }

  if (std::string* fp = active_community_text_field()) {
    std::string& s = *fp;
    auto sync_search_dirty = [&]() {
      if (comm_focus_field_ == 1) {
        comm_scroll_y_ = 0.0f;
        comm_search_dirty_ms_ = comm_now_ms();
      }
    };
    if (key == 9u || key == 0xE009u) {
      // Tab / Shift+Tab cycles fields in Publish (2 <-> 3) and Edit Profile (5..9)
      if (comm_focus_field_ == 2 || comm_focus_field_ == 3) {
        comm_focus_field_ = (comm_focus_field_ == 2) ? 3 : 2;
      } else if (comm_focus_field_ >= 5 && comm_focus_field_ <= 9) {
        const int idx = comm_focus_field_ - 5;
        const int next = shift ? ((idx + 4) % 5) : ((idx + 1) % 5);
        comm_focus_field_ = 5 + next;
      }
      if (const std::string* nf = active_community_text_field()) {
        text_sel_anchor_ = 0;
        text_cursor_ = nf->size();
      }
      return true;
    }
    if (key == 8u || key == 0xE008u) {  // Backspace
      const auto [a, b] = ordered_text_selection();
      if (b > a) {
        replace_text_selection(s, "");
      } else if (text_cursor_ > 0) {
        const size_t prev = comm_utf8_prev(s, std::min(text_cursor_, s.size()));
        s.erase(prev, std::min(text_cursor_, s.size()) - prev);
        text_cursor_ = prev;
        text_sel_anchor_ = prev;
      }
      sync_search_dirty();
      return true;
    }
    if (key == 127u || key == 0xE07Fu) {  // Forward Delete
      const auto [a, b] = ordered_text_selection();
      if (b > a) {
        replace_text_selection(s, "");
      } else if (text_cursor_ < s.size()) {
        const size_t next = comm_utf8_next(s, text_cursor_);
        s.erase(text_cursor_, next - text_cursor_);
        text_sel_anchor_ = text_cursor_;
      }
      sync_search_dirty();
      return true;
    }
    if (key == 0xE035u) {  // Left
      text_cursor_ = std::min(text_cursor_, s.size());
      if (!shift && text_sel_anchor_ != text_cursor_) {
        text_cursor_ = ordered_text_selection().first;
        text_sel_anchor_ = text_cursor_;
      } else if (cmd) {
        text_cursor_ = 0;
        if (!shift) text_sel_anchor_ = 0;
      } else if (opt) {
        size_t pos = text_cursor_;
        while (pos > 0 && s[pos - 1] == ' ') --pos;
        while (pos > 0 && s[pos - 1] != ' ') --pos;
        text_cursor_ = pos;
        if (!shift) text_sel_anchor_ = pos;
      } else if (text_cursor_ > 0) {
        text_cursor_ = comm_utf8_prev(s, text_cursor_);
        if (!shift) text_sel_anchor_ = text_cursor_;
      }
      return true;
    }
    if (key == 0xE037u) {  // Right
      text_cursor_ = std::min(text_cursor_, s.size());
      if (!shift && text_sel_anchor_ != text_cursor_) {
        text_cursor_ = ordered_text_selection().second;
        text_sel_anchor_ = text_cursor_;
      } else if (cmd) {
        text_cursor_ = s.size();
        if (!shift) text_sel_anchor_ = text_cursor_;
      } else if (opt) {
        size_t pos = text_cursor_;
        while (pos < s.size() && s[pos] == ' ') ++pos;
        while (pos < s.size() && s[pos] != ' ') ++pos;
        text_cursor_ = pos;
        if (!shift) text_sel_anchor_ = pos;
      } else if (text_cursor_ < s.size()) {
        text_cursor_ = comm_utf8_next(s, text_cursor_);
        if (!shift) text_sel_anchor_ = text_cursor_;
      }
      return true;
    }
    if (key == 0xE034u) {  // Home
      text_cursor_ = 0;
      if (!shift) text_sel_anchor_ = 0;
      return true;
    }
    if (key == 0xE033u) {  // End
      text_cursor_ = s.size();
      if (!shift) text_sel_anchor_ = text_cursor_;
      return true;
    }
    if (key == 13u || key == 10u || key == 0xE00Du) {
      if (comm_focus_field_ == 1) {
        comm_search_dirty_ms_ = 0u;
        comm_scroll_y_ = 0.0f;
        bridge_->community_set_extended_filters(
            comm_search_query_, snap_.community_category, snap_.community_sort,
            snap_.community_fav_only, snap_.community_compat, snap_.community_rig_type,
            snap_.community_verified_only, snap_.community_featured_only, snap_.community_tags);
        sync_from_bridge();
      } else if (comm_focus_field_ == 2 || comm_focus_field_ == 3) {
        if (snap_.community_publish_blocked_files.empty() && comm_pub_title_.size() >= 3u &&
            !snap_.community_publishing) {
          bridge_->community_set_publish_tags(comm_pub_tags_);
          bridge_->community_publish_current_rig(comm_pub_title_, comm_pub_category_,
                                                 comm_pub_note_, "");
          sync_from_bridge();
        }
      } else if (comm_focus_field_ == 4 && comm_report_reason_.size() >= 3u) {
        bridge_->community_report_rig(snap_.community_detail_rig.id, comm_report_reason_);
        comm_report_reason_.clear();
        comm_focus_field_ = 0;
        sync_from_bridge();
      } else if (comm_focus_field_ >= 5 && comm_focus_field_ <= 9) {
        bridge_->community_update_profile(comm_edit_name_, comm_edit_bio_, comm_edit_web_,
                                          comm_edit_yt_, comm_edit_ig_);
        sync_from_bridge();
      } else if (comm_focus_field_ == 11 && !comm_comment_draft_.empty() &&
                 !snap_.community_detail_rig.id.empty() && !snap_.community_comment_posting) {
        bridge_->community_post_comment(snap_.community_detail_rig.id, comm_comment_draft_,
                                        comm_reply_parent_id_);
        comm_comment_draft_.clear();
        comm_reply_parent_id_.clear();
        comm_reply_target_handle_.clear();
        text_cursor_ = 0;
        text_sel_anchor_ = 0;
        sync_from_bridge();
      }
      return true;
    }
    return true;
  }
  return false;
}

bool UiRenderer::handle_community_text_input(const char* utf8) {
  if (!utf8 || !*utf8 || !is_community_text_focused()) return false;
  return text_paste(utf8);
}

bool UiRenderer::render_community_board_png(std::vector<uint8_t>& out_png, const std::string&) {
  out_png.clear();
  const bool saved_comm_open = snap_.community_open;
  const bool saved_sidebar_open = sidebar_open_;
  const StageZone saved_zone = active_zone_;
  const float saved_hx = hover_x_;
  const float saved_hy = hover_y_;
  const float saved_w = viewport_w_;
  const float saved_h = viewport_h_;
  const auto saved_sel = selected_uids_;
  const SpotlightTarget saved_spot = spotlight_target_;

  snap_.community_open = false;
  sidebar_open_ = false;
  hover_x_ = -9999.0f;
  hover_y_ = -9999.0f;
  selected_uids_.clear();
  spotlight_target_ = SpotlightTarget::kNone;
  viewport_w_ = static_cast<float>(kWinWidth);
  viewport_h_ = static_cast<float>(kWinHeight);

  struct CapturedCard {
    BLImage img;
    float w = 0.0f;
    float h = 0.0f;
    int32_t uid = 0;
  };
  constexpr float kCapScale = 1.6f;
  constexpr float kPad = 14.0f;

  auto capture_zone = [&](StageZone z, std::vector<CapturedCard>& out, bool deduplicate) {
    active_zone_ = z;
    build_layout();
    for (const auto& card : layout_.visible_cards) {
      if (card.rect.empty() || card.rect.w < 10.0f || card.rect.h < 10.0f) continue;
      if (deduplicate) {
        bool seen = false;
        for (const auto& prev : out) {
          if (prev.uid == card.slot_uid) {
            seen = true;
            break;
          }
        }
        if (seen) continue;
      }
      const float lw = card.rect.w + kPad * 2.0f;
      const float lh = card.rect.h + kPad * 2.0f;
      const int pw = std::max(1, static_cast<int>(std::ceil(lw * kCapScale)));
      const int ph = std::max(1, static_cast<int>(std::ceil(lh * kCapScale)));
      BLImage ci(pw, ph, BL_FORMAT_PRGB32);
      {
        BLContext cctx(ci);
        cctx.clear_all();
        cctx.scale(kCapScale);
        cctx.translate(-card.rect.x + kPad, -card.rect.y + kPad);
        draw_pedal_card(cctx, card, kCapScale, false);
        cctx.end();
      }
      out.push_back({std::move(ci), card.rect.w, card.rect.h, card.slot_uid});
    }
  };

  std::vector<CapturedCard> top_cards;
  std::vector<CapturedCard> bot_cards;
  capture_zone(StageZone::kAmp, top_cards, true);
  capture_zone(StageZone::kCab, top_cards, true);
  capture_zone(StageZone::kPreFx, bot_cards, true);
  capture_zone(StageZone::kFxLoop, bot_cards, true);
  capture_zone(StageZone::kPostFx, bot_cards, true);
  bot_cards.erase(std::remove_if(bot_cards.begin(), bot_cards.end(),
                                 [&](const CapturedCard& bc) {
                                   for (const auto& tc : top_cards) {
                                     if (tc.uid == bc.uid) return true;
                                   }
                                   return false;
                                 }),
                  bot_cards.end());
  if (bot_cards.size() > 6u) bot_cards.resize(6u);

  snap_.community_open = saved_comm_open;
  sidebar_open_ = saved_sidebar_open;
  active_zone_ = saved_zone;
  hover_x_ = saved_hx;
  hover_y_ = saved_hy;
  layout_.width = saved_w;
  viewport_w_ = saved_w;
  viewport_h_ = saved_h;
  selected_uids_ = saved_sel;
  spotlight_target_ = saved_spot;
  build_layout();

  if (top_cards.empty() && bot_cards.empty()) return false;

  constexpr int kCompW = 1280;
  constexpr int kCompH = 720;
  BLImage comp(kCompW, kCompH, BL_FORMAT_PRGB32);
  {
    BLContext ctx(comp);
    // Clean neutral studio dark well behind untouched real NamStage hardware (zero tint glow)
    BLGradient bg(BLLinearGradientValues(0, 0, 0, kCompH));
    bg.add_stop(0.0, BLRgba32(0xFF1B1A19u));
    bg.add_stop(1.0, BLRgba32(0xFF121110u));
    ctx.fill_all(bg);

    BLGradient rim(BLLinearGradientValues(0, 0, 0, kCompH));
    rim.add_stop(0.0, BLRgba32(0x14FFFFFFu));
    rim.add_stop(0.18, BLRgba32(0x00000000u));
    rim.add_stop(1.0, BLRgba32(0x24000000u));
    ctx.fill_all(rim);

    auto draw_row = [&](const std::vector<CapturedCard>& cards, float cy, float max_row_h,
                        float max_row_w, float gap) {
      if (cards.empty()) return;
      float raw_w = 0.0f;
      float raw_h = 0.0f;
      for (size_t i = 0; i < cards.size(); ++i) {
        raw_w += cards[i].w;
        if (i + 1 < cards.size()) raw_w += gap;
        raw_h = std::max(raw_h, cards[i].h);
      }
      const float s = std::min(max_row_w / std::max(1.0f, raw_w),
                               max_row_h / std::max(1.0f, raw_h));
      const float total_w = raw_w * s;
      float x = (static_cast<float>(kCompW) - total_w) * 0.5f;
      for (const auto& cc : cards) {
        const float dw = cc.w * s;
        const float dh = cc.h * s;
        const float dy = cy - dh * 0.5f;
        const float dp = kPad * s;
        ctx.blit_image(BLRect(x - dp, dy - dp, dw + dp * 2.0f, dh + dp * 2.0f), cc.img);
        x += dw + gap * s;
      }
    };

    const bool two_rows = !top_cards.empty() && !bot_cards.empty();
    if (two_rows) {
      draw_row(top_cards, 202.0f, 272.0f, 1140.0f, 26.0f);
      draw_row(bot_cards, 514.0f, 304.0f, 1160.0f, 22.0f);
    } else if (!top_cards.empty()) {
      draw_row(top_cards, 360.0f, 440.0f, 1120.0f, 32.0f);
    } else {
      draw_row(bot_cards, 360.0f, 420.0f, 1160.0f, 24.0f);
    }
    ctx.end();
  }

  BLImage out_img(640, 360, BL_FORMAT_PRGB32);
  {
    BLContext octx(out_img);
    octx.set_rendering_quality(BL_RENDERING_QUALITY_ANTIALIAS);
    octx.blit_image(BLRect(0.0, 0.0, 640.0, 360.0), comp);
    octx.end();
  }

  BLImageCodec codec;
  if (codec.find_by_name("PNG") != BL_SUCCESS) return false;
  BLArray<uint8_t> encoded;
  if (out_img.write_to_data(encoded, codec) != BL_SUCCESS || encoded.size() == 0) return false;
  if (encoded.size() > assets::kCommunityMaxBoardPngBytes) return false;
  out_png.assign(encoded.data(), encoded.data() + encoded.size());
  return true;
}

}  // namespace rt_amp::ui
