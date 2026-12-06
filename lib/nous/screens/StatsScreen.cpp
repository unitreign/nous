#include "StatsScreen.h"
#include "GlobalStatsScreen.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "../Application.h"
#include "../content/Book.h"
#include "../content/BookIndex.h"
#include "../display/DrawBuffer.h"
#include "../display/ui_font_header.h"
#include "../display/ui_font_large.h"
#include "../display/ui_font_small.h"

namespace microreader {

// Book-stats cover thumbnail width: 1/6 of the panel (80 px on X4, 88 px on X3).
static int stats_cover_w(int screen_w) {
  return screen_w / 6;
}

// Scale src to fit dst_w × dst_h exactly (blit_cover already handles crop/scale).
static void blit_cover(DrawBuffer& buf, int dst_x, int dst_y,
                       const uint8_t* data, int src_w, int src_h,
                       int dst_w, int dst_h) {
  if (dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0) return;
  const int src_stride = (src_w + 7) / 8;
  const int dst_stride = (dst_w + 7) / 8;
  uint8_t row_buf[100];  // one full panel row on X4 (800 px) or X3 (792 px)
  if (dst_stride > static_cast<int>(sizeof(row_buf))) return;
  const bool wd = (dst_w * src_h >= dst_h * src_w);
  const int crop_y = wd ? ((src_h * dst_w / src_w) - dst_h) / 2 : 0;
  const int crop_x = wd ? 0 : ((src_w * dst_h / src_h) - dst_w) / 2;
  for (int dy = 0; dy < dst_h; ++dy) {
    const int sy = wd
        ? std::min((dy + crop_y) * src_w / dst_w, src_h - 1)
        : std::min(dy * src_h / dst_h, src_h - 1);
    const uint8_t* src_row = data + sy * src_stride;
    std::memset(row_buf, 0xFF, static_cast<size_t>(dst_stride));
    for (int dx = 0; dx < dst_w; ++dx) {
      const int sx = wd
          ? std::min(dx * src_w / dst_w, src_w - 1)
          : std::min((dx + crop_x) * src_h / dst_h, src_w - 1);
      const int bit = (src_row[sx >> 3] >> (7 - (sx & 7))) & 1;
      if (bit == 0)
        row_buf[dx >> 3] &= static_cast<uint8_t>(~(1u << (7 - (dx & 7))));
    }
    buf.blit_1bit_row(dst_x, dst_y + dy, row_buf, dst_w);
  }
}

// Word-wrap text into lines that fit within max_w pixels.
static std::vector<std::string> wrap_text(const std::string& text, const BitmapFont& font,
                                          int max_w, FontStyle style) {
  std::vector<std::string> lines;
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    const size_t line_start = i;
    size_t line_end = i;
    bool first_word = true;
    while (i < n) {
      while (i < n && text[i] == ' ') ++i;
      if (i >= n) break;
      size_t word_end = i;
      while (word_end < n && text[word_end] != ' ') ++word_end;
      const int w = static_cast<int>(font.word_width(text.c_str() + line_start,
                                                      word_end - line_start, style));
      if (w <= max_w || first_word) {
        line_end   = word_end;
        i          = word_end;
        first_word = false;
      } else {
        break;
      }
    }
    lines.push_back(text.substr(line_start, line_end - line_start));
  }
  return lines;
}

// ── Ledger layout helpers (shared by both stats screens) ─────────────────────
// Label left, value right, dotted separators, section names in capitals on a
// rule. Every row is one line of ui_font_, so it scales with the font setting.

static constexpr int kLedgerM = 20;  // side margin

static int text_w(const BitmapFont& f, const char* s) {
  return static_cast<int>(f.word_width(s, std::strlen(s), FontStyle::Regular));
}

// Cut s with "..." until it fits max_w (UTF-8 safe).
static std::string fit_text(std::string s, const BitmapFont& f, int max_w) {
  if (text_w(f, s.c_str()) <= max_w) return s;
  while (!s.empty()) {
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
    if (!s.empty()) s.pop_back();
    while (!s.empty() && s.back() == ' ') s.pop_back();
    if (text_w(f, (s + "...").c_str()) <= max_w) break;
  }
  return s + "...";
}

static void fmt_duration(uint64_t ms, char* out, size_t sz, const char* prefix = "") {
  const uint64_t mins = ms / 60000ULL;
  if (mins >= 60)
    std::snprintf(out, sz, "%s%uh %02um", prefix, static_cast<unsigned>(mins / 60),
                  static_cast<unsigned>(mins % 60));
  else
    std::snprintf(out, sz, "%s%um", prefix, static_cast<unsigned>(mins));
}

// Title font: 24px, or 32px when the row font is already 24px or larger,
// so the title always stands above the rows.
static const BitmapFont& pick_title_font(const BitmapFont& title24, const BitmapFont& header32,
                                         const BitmapFont& rows) {
  const BitmapFont& t = title24.valid() ? title24 : rows;
  if (t.y_advance() <= rows.y_advance() && header32.valid()) return header32;
  return t;
}

// Page title ("Stats" / "Library") + 2px rule.
static void ledger_title(DrawBuffer& buf, const BitmapFont& tf, int& y, const char* title) {
  buf.draw_text_proportional(kLedgerM - 4, y + tf.baseline(), title, tf, false);
  y += tf.y_advance() + 4;
  buf.fill_rect(0, y, buf.width(), 2, false);
  y += 2 + 18;
}

// "READING NOW ─────────"
static void ledger_section(DrawBuffer& buf, const BitmapFont& f, int& y, const char* label) {
  const int W = buf.width();
  buf.draw_text_proportional(kLedgerM, y + f.baseline(), label, f, false);
  const int rx = kLedgerM + text_w(f, label) + 10;
  const int ry = y + f.baseline() - f.baseline() / 3;
  if (rx < W - kLedgerM) buf.fill_rect(rx, ry, W - kLedgerM - rx, 1, false);
  y += f.y_advance() + 10;
}

static void ledger_dots(DrawBuffer& buf, int y) {
  for (int x = kLedgerM; x < buf.width() - kLedgerM; x += 3) buf.set_pixel(x, y, false);
}

// One "label ........ value" row. Skipped (returns false) when it would run
// into `bottom` (e.g. the tooltip bar at the largest font sizes).
static bool ledger_row(DrawBuffer& buf, const BitmapFont& f, int& y, int bottom,
                       const char* label, const char* value, bool dots_above) {
  const int W     = buf.width();
  const int row_h = f.y_advance() + 14;
  if (y + row_h > bottom) return false;
  if (dots_above) ledger_dots(buf, y);
  const int base = y + 7 + f.baseline();
  const int vw   = text_w(f, value);
  const std::string l = fit_text(label, f, W - 2 * kLedgerM - vw - 16);
  buf.draw_text_proportional(kLedgerM, base, l.c_str(), l.size(), f, false);
  buf.draw_text_proportional(W - kLedgerM - vw, base, value, std::strlen(value), f, false);
  y += row_h;
  return true;
}

static void ledger_bar(DrawBuffer& buf, int y, int pct) {
  static constexpr int kBarH = 10;
  const int w = buf.width() - 2 * kLedgerM;
  buf.fill_rect(kLedgerM, y, w, kBarH, false);
  buf.fill_rect(kLedgerM + 1, y + 1, w - 2, kBarH - 2, true);
  pct = std::max(0, std::min(100, pct));
  const int filled = (w - 2) * pct / 100;
  if (filled > 0) buf.fill_rect(kLedgerM + 1, y + 1, filled, kBarH - 2, false);
}

// Height reserved at the bottom for the Lyra tooltip bar.
static int tooltip_reserve(const BitmapFont& sf) {
  return 1 + 5 + sf.y_advance() + 5 + 10 + 8;
}

void StatsScreen::load_cover_() {
  cover_loaded_ = false;
  cover_data_.clear();
  cover_w_ = cover_h_ = 0;
  if (book_path_.empty() || !app_ || !app_->data_dir_) return;
  const std::string cpath = cover_bin_path(book_path_.c_str(), app_->data_dir_);
  FILE* f = std::fopen(cpath.c_str(), "rb");
  if (!f) return;
  uint16_t hdr[2] = {};
  if (std::fread(hdr, 2, 2, f) == 2) {
    const int src_w = hdr[0], src_h = hdr[1];
    if (src_w > 0 && src_h > 0) {
      const int dst_w = std::min(src_w, stats_cover_w(portrait_width_()));
      const int dst_h = dst_w * src_h / src_w;
      const int src_stride = (src_w + 7) / 8;
      const int dst_stride = (dst_w + 7) / 8;
      cover_data_.assign(static_cast<size_t>(dst_stride) * dst_h, 0xFF);
      std::vector<uint8_t> src_row(src_stride);
      int prev_sy = -1;
      bool ok = true;
      for (int dy = 0; dy < dst_h; ++dy) {
        const int sy = dy * src_h / dst_h;
        if (sy != prev_sy) {
          std::fseek(f, 4 + static_cast<long>(sy) * src_stride, SEEK_SET);
          if (std::fread(src_row.data(), 1, src_stride, f) != static_cast<size_t>(src_stride))
            { ok = false; break; }
          prev_sy = sy;
        }
        uint8_t* dr = cover_data_.data() + static_cast<size_t>(dy) * dst_stride;
        for (int dx = 0; dx < dst_w; ++dx) {
          const int sx = dx * src_w / dst_w;
          if (!((src_row[sx >> 3] >> (7 - (sx & 7))) & 1))
            dr[dx >> 3] &= static_cast<uint8_t>(~(1u << (7 - (dx & 7))));
        }
      }
      if (ok) {
        cover_w_ = static_cast<uint16_t>(dst_w);
        cover_h_ = static_cast<uint16_t>(dst_h);
        cover_loaded_ = true;
      } else {
        cover_data_.clear();
      }
    }
  }
  std::fclose(f);
}

void StatsScreen::on_start() {
  // Portrait-only: clamp landscape to portrait.
  const Rotation rot = current_rotation_();
  if (rot == Rotation::Deg0 || rot == Rotation::Deg180) {
    set_buf_rotation_(Rotation::Deg90);
    if (app_) app_->set_rotate_display(0);
  }
  title_font_ = BitmapFont{};
  title_font_.init(kFontData_ui_large_mbf, kFontData_ui_large_mbf_size);
  load_cover_();
}

void StatsScreen::draw_content_(DrawBuffer& buf) const {
  const int W = buf.width();
  const int H = buf.height();
  buf.fill(true);

  if (!ui_font_.valid()) return;

  // tf = 24px title font, f = ui_font_ (18px at the default size, follows the setting).
  const BitmapFont& f  = ui_font_;
  const BitmapFont& tf = pick_title_font(title_font_, header_font_, f);
  const BitmapFont& sf = section_font_.valid() ? section_font_
                       : (subtitle_font_.valid() ? subtitle_font_ : ui_font_);
  const int bottom = H - tooltip_reserve(sf);
  const int inner_w = W - 2 * kLedgerM;

  int y = 14;
  ledger_title(buf, tf, y, "Stats");
  ledger_section(buf, f, y, "READING NOW");

  // ── Cover (if any) + title / author ───────────────────────────────────────
  {
    static constexpr int kCoverGap = 14;
    int cov_w = 0, cov_h = 0;
    if (cover_loaded_ && cover_w_ > 0 && cover_h_ > 0) {
      cov_w = std::min(static_cast<int>(cover_w_), stats_cover_w(W));
      cov_h = cov_w * static_cast<int>(cover_h_) / static_cast<int>(cover_w_);
    }
    const int text_x = kLedgerM + (cov_w > 0 ? cov_w + kCoverGap : 0);
    const int text_w_max = W - kLedgerM - text_x;

    auto title_lines = wrap_text(book_title_, tf, text_w_max, FontStyle::Regular);
    if (title_lines.size() > 3) {
      title_lines.resize(3);
      title_lines[2] = fit_text(title_lines[2] + "...", tf, text_w_max);
    }
    auto auth_lines = wrap_text(author_, f, text_w_max, FontStyle::Regular);
    if (auth_lines.size() > 2) {
      auth_lines.resize(2);
      auth_lines[1] = fit_text(auth_lines[1] + "...", f, text_w_max);
    }

    const int text_h = static_cast<int>(title_lines.size()) * tf.y_advance() +
                       (auth_lines.empty() ? 0 : 4 + static_cast<int>(auth_lines.size()) * f.y_advance());
    const int block_h = std::max(text_h, cov_h);

    if (cov_w > 0)
      blit_cover(buf, kLedgerM, y, cover_data_.data(), cover_w_, cover_h_, cov_w, cov_h);

    int ty = y + (block_h - text_h) / 2;
    for (const auto& l : title_lines) {
      buf.draw_text_proportional(text_x, ty + tf.baseline(), l.c_str(), l.size(), tf, false);
      ty += tf.y_advance();
    }
    if (!auth_lines.empty()) ty += 4;
    for (const auto& l : auth_lines) {
      buf.draw_text_proportional(text_x, ty + f.baseline(), l.c_str(), l.size(), f, false);
      ty += f.y_advance();
    }
    y += block_h + 16;
  }

  // ── Book progress bar, "34%" left / "~2h 10m left" right ───────────────────
  ledger_bar(buf, y, progress_pct_);
  y += 10 + 6;
  {
    char pct_buf[8], tl_buf[32];
    std::snprintf(pct_buf, sizeof(pct_buf), "%d%%", progress_pct_);
    buf.draw_text_proportional(kLedgerM, y + f.baseline(), pct_buf, f, false);
    if (progress_pct_ >= 100) {
      std::snprintf(tl_buf, sizeof(tl_buf), "Finished");
    } else if (time_left_ms_ > 0) {
      fmt_duration(time_left_ms_, tl_buf, sizeof(tl_buf), "~");
      std::strncat(tl_buf, " left", sizeof(tl_buf) - std::strlen(tl_buf) - 1);
    } else {
      tl_buf[0] = '\0';
    }
    if (tl_buf[0]) {
      const int tw = text_w(f, tl_buf);
      if (tw < inner_w - text_w(f, pct_buf) - 16)
        buf.draw_text_proportional(W - kLedgerM - tw, y + f.baseline(), tl_buf, f, false);
    }
    y += f.y_advance() + 18;
  }

  // ── Rows ──────────────────────────────────────────────────────────────────
  char ch_buf[32], rt_buf[24], to_buf[12], avg_buf[24], pt_buf[12], ppm_buf[20];
  if (chapter_count_ > 1)
    std::snprintf(ch_buf, sizeof(ch_buf), "%d of %d \xc2\xb7 %d%%", chapter_idx_ + 1, chapter_count_,
                  chapter_progress_pct_);
  else
    std::snprintf(ch_buf, sizeof(ch_buf), "%d%%", chapter_progress_pct_);
  fmt_duration(reading_ms_, rt_buf, sizeof(rt_buf));
  std::snprintf(to_buf, sizeof(to_buf), "%u", static_cast<unsigned>(times_opened_));
  if (times_opened_ > 0)
    fmt_duration(reading_ms_ / times_opened_, avg_buf, sizeof(avg_buf));
  else
    std::snprintf(avg_buf, sizeof(avg_buf), "\xe2\x80\x94");
  std::snprintf(pt_buf, sizeof(pt_buf), "%u", static_cast<unsigned>(page_turns_));
  if (page_turns_ > 0 && reading_ms_ > 0) {
    const uint64_t x10 = (static_cast<uint64_t>(page_turns_) * 600000ULL) / reading_ms_;
    std::snprintf(ppm_buf, sizeof(ppm_buf), "%llu.%llu", static_cast<unsigned long long>(x10 / 10),
                  static_cast<unsigned long long>(x10 % 10));
  } else {
    std::snprintf(ppm_buf, sizeof(ppm_buf), "\xe2\x80\x94");
  }

  (void)(ledger_row(buf, f, y, bottom, "Chapter", ch_buf, false) &&
  ledger_row(buf, f, y, bottom, "Reading time", rt_buf, true) &&
  ledger_row(buf, f, y, bottom, "Sessions", to_buf, true) &&
  ledger_row(buf, f, y, bottom, "Avg. session", avg_buf, true) &&
  ledger_row(buf, f, y, bottom, "Pages turned", pt_buf, true) &&
  ledger_row(buf, f, y, bottom, "Pages / min", ppm_buf, true));
}

void StatsScreen::draw_all_(DrawBuffer& buf, std::optional<uint8_t>) const {
  draw_content_(buf);

  const int H = buf.height();
  const BitmapFont& sf14 = subtitle_font_;

  // ── Bottom tooltip boxes (Lyra-identical, no divider above) ─────────────
  {
    const BitmapFont& sf = section_font_.valid() ? section_font_ : sf14;

    static constexpr int kBotPad    = 5;
    static constexpr int kBotMargin = 10;

    const int box_y = H - (1 + kBotPad + sf.y_advance() + kBotPad + kBotMargin);
    const char* labels[4];
    get_button_labels(labels);
    draw_lyra_tooltip_bar(buf, sf, buf.width(), box_y, labels);
  }
}

void StatsScreen::draw_for_sleep(DrawBuffer& buf) {
  // Init all fonts needed by draw_content_ (mirrors start() + on_start()).
  ListMenuScreen::apply_ui_font(ui_font_);
  if (!header_font_.valid())
    header_font_.init(kFontData_ui_header_mbf, kFontData_ui_header_mbf_size);
  subtitle_font_.init(kFontData_ui_small_mbf, kFontData_ui_small_mbf_size);
  title_font_ = BitmapFont{};
  title_font_.init(kFontData_ui_large_mbf, kFontData_ui_large_mbf_size);

  load_cover_();

  buf.set_rotation(Rotation::Deg90);
  draw_content_(buf);
  buf.full_refresh(RefreshMode::Full, /*turnOffScreen=*/true);
  buf.deep_sleep();
}

// ── GlobalStatsScreen implementation ─────────────────────────────────────────

void GlobalStatsScreen::on_start() {
  const Rotation rot = current_rotation_();
  if (rot == Rotation::Deg0 || rot == Rotation::Deg180) {
    set_buf_rotation_(Rotation::Deg90);
    if (app_) app_->set_rotate_display(0);
  }

  title_font_ = BitmapFont{};
  title_font_.init(kFontData_ui_large_mbf, kFontData_ui_large_mbf_size);

  if (app_ && app_->data_dir_) {
    const std::string idx = std::string(app_->data_dir_) + "/book_index.dat";
    BookIndex::instance().load(idx);
  }

  total_books_ = 0; started_books_ = 0; finished_books_ = 0;
  total_read_ms_ = 0; total_page_turns_ = 0; total_sessions_ = 0;
  now_title_.clear(); now_author_.clear();
  now_ms_ = 0; now_left_ms_ = 0; now_opens_ = 0; now_turns_ = 0; now_pct_ = 0;
  uint32_t now_order = 0;

  const StringPool& pool = BookIndex::instance().pool();
  for (const auto& e : BookIndex::instance().entries()) {
    total_books_++;
    if (e.times_opened > 0) started_books_++;
    if (e.progress_pct >= 100) finished_books_++;
    total_read_ms_    += e.read_time_ms;
    total_page_turns_ += e.page_turns;
    total_sessions_   += e.times_opened;
    if (e.last_open_order > now_order) {
      now_order    = e.last_open_order;
      now_ms_      = e.read_time_ms;
      now_left_ms_ = e.time_left_ms;
      now_opens_   = e.times_opened;
      now_turns_   = e.page_turns;
      now_pct_     = e.progress_pct;
      now_title_   = e.title.to_string(pool);
      now_author_  = e.author.to_string(pool);
    }
  }
}

void GlobalStatsScreen::on_back() {
  if (app_) app_->pop_screen();
}

void GlobalStatsScreen::draw_all_(DrawBuffer& buf, std::optional<uint8_t> battery_pct) const {
  if (!ui_font_.valid()) return;

  const int W = buf.width();
  const int H = buf.height();
  buf.fill(true);

  const BitmapFont& f  = ui_font_;
  const BitmapFont& tf = pick_title_font(title_font_, header_font_, f);
  const BitmapFont& sf = section_font_.valid() ? section_font_
                       : (subtitle_font_.valid() ? subtitle_font_ : ui_font_);
  const int bottom = H - tooltip_reserve(sf);

  int y = 14;
  if (is_lyra_family()) {
    // Lyra-style statusbar: "nous" brand + battery%, then rule — matching Lyra/LyraExt height.
    const int hf_adv = header_font_.valid() ? header_font_.y_advance() : ui_font_.y_advance();
    const BitmapFont& brand_f = brand_font_.valid() ? brand_font_ : ui_font_;
    static constexpr int kPad = 12;

    const int nous_y = 10 + (hf_adv - brand_f.y_advance()) / 2 + brand_f.baseline();
    buf.draw_text_proportional(kPad, nous_y, "nous", 4, brand_f, false);

    if (battery_pct) {
      char pbuf[8];
      std::snprintf(pbuf, sizeof(pbuf), "%u%%", static_cast<unsigned>(*battery_pct));
      const int pw = text_w(sf, pbuf);
      const int bat_y = 10 + (hf_adv - sf.y_advance()) / 2 + sf.baseline();
      buf.draw_text_proportional(W - kPad - pw, bat_y, pbuf, std::strlen(pbuf), sf, false);
    }
    const int rule_y = 10 + hf_adv + 8;
    buf.fill_rect(0, rule_y, W, 1, false);
    y = rule_y + 1 + 12;
  }

  ledger_title(buf, tf, y, "Stats");

  // ── READING NOW (most recently opened book) ────────────────────────────────
  if (!now_title_.empty()) {
    ledger_section(buf, f, y, "READING NOW");
    const int inner_w = W - 2 * kLedgerM;
    auto lines = wrap_text(now_title_, tf, inner_w, FontStyle::Regular);
    if (lines.size() > 2) {
      lines.resize(2);
      lines[1] = fit_text(lines[1] + "...", tf, inner_w);
    }
    for (const auto& l : lines) {
      buf.draw_text_proportional(kLedgerM, y + tf.baseline(), l.c_str(), l.size(), tf, false);
      y += tf.y_advance();
    }
    if (!now_author_.empty()) {
      const std::string a = fit_text(now_author_, f, inner_w);
      buf.draw_text_proportional(kLedgerM, y + f.baseline(), a.c_str(), a.size(), f, false);
      y += f.y_advance();
    }
    y += 12;
    ledger_bar(buf, y, now_pct_);
    y += 10 + 6;
    char pct[8], left[32];
    std::snprintf(pct, sizeof(pct), "%u%%", static_cast<unsigned>(now_pct_));
    buf.draw_text_proportional(kLedgerM, y + f.baseline(), pct, f, false);
    left[0] = '\0';
    if (now_pct_ >= 100) {
      std::snprintf(left, sizeof(left), "Finished");
    } else if (now_left_ms_ > 0) {
      fmt_duration(now_left_ms_, left, sizeof(left));
      std::strncat(left, " left", sizeof(left) - std::strlen(left) - 1);
    }
    if (left[0])
      buf.draw_text_proportional(W - kLedgerM - text_w(f, left), y + f.baseline(), left, f, false);
    y += f.y_advance() + 10;

    char rt[24], opens[16], turns[16];
    fmt_duration(now_ms_, rt, sizeof(rt));
    std::snprintf(opens, sizeof(opens), "%u", static_cast<unsigned>(now_opens_));
    std::snprintf(turns, sizeof(turns), "%u", static_cast<unsigned>(now_turns_));
    (void)(ledger_row(buf, f, y, bottom, "Reading time", rt, false) &&
    ledger_row(buf, f, y, bottom, "Sessions", opens, true) &&
    ledger_row(buf, f, y, bottom, "Pages turned", turns, true));
    y += 18;
  }

  // ── LIBRARY ────────────────────────────────────────────────────────────────
  if (y + f.y_advance() + 10 + f.y_advance() + 14 <= bottom) {
    ledger_section(buf, f, y, "LIBRARY");
    char books[16], sf_buf[32], rt[24], avg[24], pps[16];
    std::snprintf(books, sizeof(books), "%d", total_books_);
    std::snprintf(sf_buf, sizeof(sf_buf), "%d \xc2\xb7 %d", started_books_, finished_books_);
    fmt_duration(total_read_ms_, rt, sizeof(rt));
    if (total_sessions_ > 0) {
      fmt_duration(total_read_ms_ / total_sessions_, avg, sizeof(avg));
      std::snprintf(pps, sizeof(pps), "%u", static_cast<unsigned>(total_page_turns_ / total_sessions_));
    } else {
      std::snprintf(avg, sizeof(avg), "\xe2\x80\x94");
      std::snprintf(pps, sizeof(pps), "\xe2\x80\x94");
    }
    (void)(ledger_row(buf, f, y, bottom, "Books", books, false) &&
    ledger_row(buf, f, y, bottom, "Started \xc2\xb7 Finished", sf_buf, true) &&
    ledger_row(buf, f, y, bottom, "Reading time", rt, true) &&
    ledger_row(buf, f, y, bottom, "Avg. session", avg, true) &&
    ledger_row(buf, f, y, bottom, "Pages / session", pps, true));
  }

  // ── Bottom tooltip ──────────────────────────────────────────────────────────
  {
    static constexpr int kBotPad    = 5;
    static constexpr int kBotMargin = 10;
    const int box_y = H - (1 + kBotPad + sf.y_advance() + kBotPad + kBotMargin);
    const char* labels[4];
    get_button_labels(labels);
    draw_lyra_tooltip_bar(buf, sf, W, box_y, labels);
  }
}

void GlobalStatsScreen::get_button_labels(const char* out[4]) const {
  out[0] = "Back";
  out[1] = "";
  out[2] = "";
  out[3] = "";
}

void StatsScreen::get_button_labels(const char* out[4]) const {
  const bool inv = app_ && app_->invert_menu_buttons();
  out[0] = "Back";
  out[1] = "\xe2\x80\x94";
  out[2] = inv ? "Up" : "Down";
  out[3] = inv ? "Down" : "Up";
}

}  // namespace microreader
