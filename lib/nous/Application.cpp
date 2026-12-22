#include "Application.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "HeapLog.h"
#include "version.h"
#include "content/Book.h"
#include "content/BookIndex.h"
#include "content/BmpSleepConverter.h"
#include "content/ImageDecoder.h"
#include "screens/ListMenuScreen.h"

#ifdef ESP_PLATFORM
#include <dirent.h>
#include <sys/stat.h>

#include "esp_random.h"
#include "esp_system.h"
#else
#include <filesystem>
#endif

#ifndef ESP_PLATFORM
namespace fs = std::filesystem;
#endif

#ifdef ESP_PLATFORM
bool g_conv_log_enabled = false;
#endif

namespace microreader {

void Application::start(DrawBuffer& buf, IRuntime& runtime) {
  ticks_ = 0;
  uptime_ms_ = 0;
  buttons_ = ButtonState{};
  started_ = true;
  running_ = true;

#ifdef ESP_PLATFORM
  std::srand(esp_random());
#else
  std::srand(static_cast<unsigned>(std::time(nullptr)));
#endif

  if (reader_font_)
    reader_.set_fonts(reader_font_);

  bento_.set_app(this);
  lyra_.set_app(this);
  lyra_ext_.set_app(this);
  recent_books_.set_app(this);
  menu_.set_app(this);
  reader_.set_app(this);
  settings_.set_app(this);
  reader_options_.set_app(this);
  chapter_select_.set_app(this);
  links_screen_.set_app(this);
  convert_all_.set_app(this);
  stats_.set_app(this);
  global_stats_.set_app(this);
  hidden_books_.set_app(this);
  series_list_.set_app(this);
  series_book_list_.set_app(this);
  whats_new_.set_app(this);

#ifdef MICROREADER_ENABLE_DEMOS
  bouncing_ball_.set_app(this);
  grayscale_demo_.set_app(this);
#endif

  // Set up settings file path if data_dir_ is set
  if (data_dir_)
    settings_path_ = std::string(data_dir_) + "/settings";

  // Load settings first so initial_selection_ and reader settings are ready
  // before the menu's on_start() (directory scan + selection restore) runs.
  load_settings_();

  // Apply persisted menu font size and theme to all list screens.
  ListMenuScreen::set_font_size(menu_font_size_);
  ListMenuScreen::set_font_face(ui_font_face_);
  ListMenuScreen::set_theme(static_cast<ListMenuScreen::MenuTheme>(menu_theme_));
  ListMenuScreen::set_selector_style(static_cast<ListMenuScreen::SelectorStyle>(selector_style_));

  // Apply persisted display rotation.
  buf.set_rotation(rotation_from_setting(rotate_display_));

  if (menu_theme_ == static_cast<uint8_t>(ListMenuScreen::MenuTheme::Lyra))
    screen_mgr_.push(&lyra_, buf, runtime);
  else if (menu_theme_ == static_cast<uint8_t>(ListMenuScreen::MenuTheme::LyraExt))
    screen_mgr_.push(&lyra_ext_, buf, runtime);
  else if (menu_theme_ == static_cast<uint8_t>(ListMenuScreen::MenuTheme::BentoCover) ||
           menu_theme_ == static_cast<uint8_t>(ListMenuScreen::MenuTheme::BentoText))
    screen_mgr_.push(&bento_, buf, runtime);
  else
    screen_mgr_.push(&menu_, buf, runtime);

  // Don't auto-open books from the hidden folder — they're meant to stay private.
  if (!pending_book_path_.empty() && pending_book_path_.find("/.hidden/") != std::string::npos)
    pending_book_path_.clear();

#ifdef ESP_PLATFORM
  // If the last boot crashed, the open book may be the cause — start at the
  // library instead of reopening it and crashing again.
  {
    const esp_reset_reason_t rr = esp_reset_reason();
    if (!pending_book_path_.empty() &&
        (rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT)) {
      MR_LOGI("app", "skipping auto-open after crash reset (reason=%d)", (int)rr);
      pending_book_path_.clear();
    }
  }
#endif

  // Auto-open last book if one was active at shutdown — but only if the font
  // is valid. cache_only=true tells the reader not to convert if the MRB is
  // missing; it will pop back to the book list instead of blocking the UI.
  if (!pending_book_path_.empty()) {
    MR_LOGI("app", "auto-open: '%s'", pending_book_path_.c_str());
    if (reader_font_ && reader_font_->valid()) {
      reader_.set_cache_only(true);
      auto_open_book(pending_book_path_.c_str(), buf, runtime);
    } else {
      MR_LOGI("app", "skipping auto-open (no valid font) — starting from book list");
    }
    pending_book_path_.clear();
  }

  // Restore settings screen if it was active
  if (pending_screen_ == "settings") {
    screen_mgr_.push(&settings_, buf, runtime);
  }
  pending_screen_.clear();

  // Update last seen version silently (What's New screen removed).
  if (last_seen_version_ != MICROREADER_VERSION) {
    last_seen_version_ = MICROREADER_VERSION;
    save_settings_();
  }

  buf.full_refresh();
}

void Application::auto_open_book(const char* epub_path, DrawBuffer& buf, IRuntime& runtime) {
  reader_.set_path(epub_path);
  if (reader_font_)
    reader_.set_fonts(reader_font_);

  ensure_cover_bin(epub_path, buf, true);
  screen_mgr_.push(&reader_, buf, runtime);
}

// Scale-to-fit the most recent book's cover onto the sleep screen (white letterbox).
// Returns true and does a full refresh if successful.
static bool show_book_cover_sleep_(DrawBuffer& buf, const char* data_dir) {
  if (!data_dir) return false;

  // Find most recently opened book in the index.
  std::string best_path;
  uint32_t best_order = 0;
  BookIndex::instance().load(std::string(data_dir) + "/book_index.dat");
  const StringPool& pool = BookIndex::instance().pool();
  for (const auto& e : BookIndex::instance().entries()) {
    if (e.last_open_order > best_order) {
      best_order = e.last_open_order;
      best_path  = e.path.to_string(pool);
    }
  }
  if (best_path.empty()) return false;

  // Load full-res cover if available, otherwise fall back to the thumbnail.
  // Both files share the same binary format (uint16 w, uint16 h, 1-bit data)
  // and the scale-to-fit logic below handles any source dimensions.
  const std::string cpath = cover_sleep_bin_path(best_path.c_str(), data_dir);
  FILE* f = std::fopen(cpath.c_str(), "rb");
  if (!f) return false;

  uint16_t hdr[2] = {};
  if (std::fread(hdr, 2, 2, f) != 2) { std::fclose(f); return false; }
  const int cw = static_cast<int>(hdr[0]);
  const int ch = static_cast<int>(hdr[1]);
  const size_t stride  = (static_cast<size_t>(cw) + 7) / 8;
  const size_t data_sz = stride * static_cast<size_t>(ch);
  if (cw <= 0 || ch <= 0 || data_sz == 0 || data_sz > 65536) { std::fclose(f); return false; }

  std::vector<uint8_t> data(data_sz);
  const bool ok = (std::fread(data.data(), 1, data_sz, f) == data_sz);
  std::fclose(f);
  if (!ok) return false;

  // Scale-to-fit within W×H, preserving aspect ratio, white letterbox.
  const int W = buf.width();
  const int H = buf.height();
  buf.fill(true);  // white background

  int dst_w = W;
  int dst_h = W * ch / cw;
  if (dst_h > H) {
    dst_h = H;
    dst_w = H * cw / ch;
  }
  const int ox = (W - dst_w) / 2;
  const int oy = (H - dst_h) / 2;

  // Nearest-neighbour blit row-by-row.
  std::vector<uint8_t> row_buf((static_cast<size_t>(dst_w) + 7) / 8);
  for (int dy = 0; dy < dst_h; ++dy) {
    const int sy = dy * ch / dst_h;
    const uint8_t* src_row = data.data() + static_cast<size_t>(sy) * stride;
    std::fill(row_buf.begin(), row_buf.end(), 0xFF);  // 1 = white
    for (int dx = 0; dx < dst_w; ++dx) {
      const int sx  = dx * cw / dst_w;
      const int bit = (src_row[sx >> 3] >> (7 - (sx & 7))) & 1;
      if (bit == 0)  // 0 = black pixel
        row_buf[dx >> 3] &= static_cast<uint8_t>(~(0x80u >> (dx & 7)));
    }
    buf.blit_1bit_row(ox, oy + dy, row_buf.data(), dst_w);
  }

  buf.full_refresh(RefreshMode::Full, /*turnOffScreen=*/true);
  buf.deep_sleep();
  return true;
}

// Convert/cache a BMP sleep image and display it. Returns true if shown.
static bool show_bmp_sleep(const char* bmp_path, const char* data_dir, DrawBuffer& buf, bool show_text = true) {
  if (!data_dir) return false;
  const char* slash = std::strrchr(bmp_path, '/');
  const char* back  = std::strrchr(bmp_path, '\\');
  if (back > slash) slash = back;
  const char* bname = slash ? slash + 1 : bmp_path;
  const char* dot   = std::strrchr(bname, '.');
  int nlen = dot ? (int)(dot - bname) : (int)std::strlen(bname);
  char cache_dir[256];
  std::snprintf(cache_dir, sizeof(cache_dir), "%s/cache/sleep", data_dir);
  char cache_path[384];
  std::snprintf(cache_path, sizeof(cache_path), "%s/%.*s.mgr", cache_dir, nlen, bname);
  bool cached = false;
  { std::FILE* cf = std::fopen(cache_path, "rb"); if (cf) { std::fclose(cf); cached = true; } }
  if (!cached) {
#ifdef ESP_PLATFORM
    char parent[256];
    std::snprintf(parent, sizeof(parent), "%s/cache", data_dir);
    mkdir(parent, 0775);
    mkdir(cache_dir, 0775);
#else
    try { fs::create_directories(cache_dir); } catch (...) {}
#endif
    MR_LOGI("sleep", "converting BMP: %s", bmp_path);
    cached = convert_bmp_to_mgr2(bmp_path, cache_path);
    MR_LOGI("sleep", "BMP convert result: %d cache=%s", (int)cached, cache_path);
  }
  if (!cached) return false;
  if (buf.show_sleep_image(cache_path, show_text)) return true;
  std::remove(cache_path);  // cache is corrupt; next sleep will reconvert
  return false;
}

void Application::prepare_book_stats_for_sleep_() {
  // Capture live stats from the reader while the book is open (mrb_ valid, chapter info accurate).
  const std::string& rpath = reader_.get_path();
  if (!rpath.empty() && reader_.is_open()) {
    std::string author;
    const StringPool& pool = BookIndex::instance().pool();
    for (const auto& e : BookIndex::instance().entries()) {
      if (e.path.view(pool) == rpath) {
        author = e.author.to_string(pool);
        break;
      }
    }
    stats_.set_book_stats(
        reader_.book_title(), author, "",
        static_cast<int>(reader_.chapter_index()),
        static_cast<int>(reader_.chapter_count()),
        reader_.times_opened(), reader_.reading_ms_total(),
        reader_.progress_pct(), reader_.chapter_progress_pct(),
        reader_.estimated_time_left_ms(), reader_.page_turn_count(),
        rpath);
    return;
  }

  // Fallback: no book open this session — use most recently opened from BookIndex.
  if (!data_dir_) return;
  std::string best_path, best_title, best_author;
  uint64_t best_read_ms = 0, best_time_left_ms = 0;
  uint32_t best_order = 0, best_times_opened = 0, best_page_turns = 0;
  uint16_t best_progress_pct = 0, best_chapter_count = 0;
  BookIndex::instance().load(std::string(data_dir_) + "/book_index.dat");
  const StringPool& pool = BookIndex::instance().pool();
  for (const auto& e : BookIndex::instance().entries()) {
    if (e.last_open_order > best_order) {
      best_order        = e.last_open_order;
      best_path         = e.path.to_string(pool);
      best_title        = e.title.to_string(pool);
      best_author       = e.author.to_string(pool);
      best_read_ms      = e.read_time_ms;
      best_times_opened = e.times_opened;
      best_page_turns   = e.page_turns;
      best_progress_pct = e.progress_pct;
      best_chapter_count= e.chapter_count;
      best_time_left_ms = e.time_left_ms;
    }
  }
  if (best_path.empty()) return;
  stats_.set_book_stats(best_title, best_author, "", 0,
                        static_cast<int>(best_chapter_count ? best_chapter_count : 1),
                        best_times_opened, best_read_ms,
                        static_cast<int>(best_progress_pct), 0,
                        best_time_left_ms, best_page_turns, best_path);
}

// "Show Last Page": put the open book's page on screen with a small tag, so it
// stays readable while asleep. Must run before the reader is stopped.
// Returns false when it doesn't apply and the normal sleep image should be used.
bool Application::draw_last_page_for_sleep_(DrawBuffer& buf) {
  if (!show_last_page_ || !screen_mgr_.contains(&reader_) || !reader_.is_open())
    return false;
  // Books in the hidden folder are private: never leave their text on screen.
  if (reader_.get_path().find("/.hidden/") != std::string::npos)
    return false;

  // Reader Options and friends may have switched to the menu rotation.
  buf.set_rotation(rotation_from_setting(rotate_reader_));
  if (!reader_.render_for_sleep(buf))
    return false;

  if (show_sleep_text_) {
    BitmapFont font;
    ListMenuScreen::init_tag_font(font);
    if (font.valid()) {
      static const char kText[] = "sleeping";
      static constexpr size_t kLen = sizeof(kText) - 1;
      static constexpr int kPadX = 12, kPadY = 3, kMargin = 4;
      const int tw = static_cast<int>(font.word_width(kText, kLen, FontStyle::Regular));
      const int w = tw + kPadX * 2;
      const int h = font.y_advance() + kPadY * 2;
      const int x = (buf.width() - w) / 2;
      const int y = buf.height() - h - kMargin;
      buf.fill_rect(x - 2, y - 2, w + 4, h + 4, true);  // white outline to separate it from text
      buf.fill_rect(x, y, w, h, false);
      buf.draw_text_proportional(x + kPadX, y + kPadY + font.baseline(), kText, kLen, font, true);
    }
  }
  buf.full_refresh(RefreshMode::Full, /*turnOffScreen=*/true);
  return true;
}

void Application::do_sleep_(DrawBuffer& buf) {
  if (draw_last_page_for_sleep_(buf)) {
    MR_LOGI("sleep", "do_sleep_: showing last page");
    if (IScreen* top = screen_mgr_.top())
      top->stop();
    save_settings_();
    buf.deep_sleep();
    running_ = false;
    return;
  }

  // Pre-capture book stats before stop() so live progress/chapter data is available.
  if (sleep_image_path_ == "book-stats:")
    prepare_book_stats_for_sleep_();

  // Stop the active screen so it can save state (e.g. reading position).
  if (IScreen* top = screen_mgr_.top())
    top->stop();

  // If a specific image is pinned, always show it. Otherwise auto-cycle.
  MR_LOGI("sleep", "do_sleep_: pinned='%s' idx=%d", sleep_image_path_.c_str(), sleep_image_idx_);
  if (!sleep_image_path_.empty()) {
    save_settings_();
    bool shown = false;
    if (sleep_image_path_ == "book-stats:") {
      stats_.draw_for_sleep(buf);
      shown = true;
    } else {
      buf.set_rotation(Rotation::Deg90);
      if (sleep_image_path_ == "book-cover:") {
        shown = show_book_cover_sleep_(buf, data_dir_);
      } else if (sleep_image_path_.rfind("embedded:", 0) == 0) {
        shown = buf.show_sleep_image_embedded(std::atoi(sleep_image_path_.c_str() + 9), show_sleep_text_);
      } else if (sleep_image_path_.rfind("bmp:", 0) == 0) {
        shown = show_bmp_sleep(sleep_image_path_.c_str() + 4, data_dir_, buf, show_sleep_text_);
      } else {
        shown = buf.show_sleep_image(sleep_image_path_.c_str(), show_sleep_text_);
      }
    }
    MR_LOGI("sleep", "show result: %d", (int)shown);
    if (!shown && !buf.show_sleep_image_embedded(0, show_sleep_text_))
      buf.deep_sleep();
    running_ = false;
    return;
  }

  // Auto-cycle: build list. Custom SD images take priority over embedded ones.
  std::vector<std::string> images;
#ifdef ESP_PLATFORM
  DIR* d = opendir("/sdcard/.sleep");
  if (d) {
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
      if (ent->d_name[0] == '.')
        continue;
      const char* ext = std::strrchr(ent->d_name, '.');
      if (!ext) continue;
      if (std::strcmp(ext, ".mgr") == 0) {
        images.push_back(std::string("/sdcard/.sleep/") + ent->d_name);
      } else if (std::strcmp(ext, ".bmp") == 0 && data_dir_) {
        images.push_back(std::string("bmp:/sdcard/.sleep/") + ent->d_name);
      }
    }
    closedir(d);
  }
#else
  try {
    for (const auto& entry : fs::directory_iterator("sd/.sleep")) {
      const auto& p = entry.path();
      if (p.extension() == ".mgr")
        images.push_back(p.string());
      else if (p.extension() == ".bmp" && data_dir_)
        images.push_back("bmp:" + p.string());
    }
  } catch (...) {}
#endif
  if (images.empty())
    images.push_back("embedded:0");

  // Pick current image, then advance index for next sleep.
  int idx = sleep_image_idx_ % static_cast<int>(images.size());
  sleep_image_idx_ = (idx + 1) % static_cast<int>(images.size());

  MR_LOGI("sleep", "auto-cycle: %d images, showing idx=%d path='%s'", (int)images.size(), idx, images[idx].c_str());

  // Save state (includes updated sleep_image_idx_).
  save_settings_();

  // Reset rotation before drawing the sleeping screen.
  buf.set_rotation(Rotation::Deg90);

  const std::string& path = images[idx];
  bool sleep_shown = false;
  if (path.rfind("embedded:", 0) == 0) {
    sleep_shown = buf.show_sleep_image_embedded(std::atoi(path.c_str() + 9), show_sleep_text_);
  } else if (path.rfind("bmp:", 0) == 0) {
    sleep_shown = show_bmp_sleep(path.c_str() + 4, data_dir_, buf, show_sleep_text_);
  } else {
    sleep_shown = buf.show_sleep_image(path.c_str(), show_sleep_text_);
  }

  MR_LOGI("sleep", "show result: %d", (int)sleep_shown);
  if (!sleep_shown && !buf.show_sleep_image_embedded(0, show_sleep_text_))
    buf.deep_sleep();

  running_ = false;
}

bool Application::handle_power_button_(uint32_t dt_ms, DrawBuffer& buf) {
  if (power_short_press_ == PowerShortPress::TurnOff) {
    if (!buttons_.is_pressed(Button::Power))
      return false;
    do_sleep_(buf);
    return true;
  }

  // Every other mode: hold to sleep. A tap counts on release, so holding never
  // turns a page first. Presses are counted from the history because a tap can
  // start and end while a page refresh is blocking this loop.
  uint8_t new_presses = 0;
  for (uint8_t i = 0; i < buttons_.press_history_count; ++i)
    if (static_cast<Button>(buttons_.press_history[i]) == Button::Power)
      ++new_presses;
  if (new_presses > 0)
    power_held_ms_ = 0;
  power_presses_ = static_cast<uint8_t>(power_presses_ + new_presses);

  uint8_t taps = 0;
  if (buttons_.is_down(Button::Power)) {
    if (power_presses_ > 1) {  // the last press is still held
      taps = static_cast<uint8_t>(power_presses_ - 1);
      power_presses_ = 1;
    }
    power_held_ms_ += dt_ms;
    if (!power_long_triggered_ && power_held_ms_ >= 800u) {
      power_long_triggered_ = true;
      do_sleep_(buf);
      return true;
    }
  } else {
    taps = power_presses_;
    power_presses_ = 0;
    power_held_ms_ = 0;
    power_long_triggered_ = false;
  }

  if (taps == 0 || power_short_press_ == PowerShortPress::Disabled)
    return false;
  if (screen_mgr_.top() == &reader_ && reader_.is_open()) {
    reader_.queue_page_turns(taps * (power_short_press_ == PowerShortPress::SkipPage ? 2 : 1));
    return false;
  }
  do_sleep_(buf);
  return true;
}

void Application::update(const ButtonState& buttons, uint32_t dt_ms, DrawBuffer& buf, IRuntime& runtime) {
  if (!started_)
    start(buf, runtime);
  if (!running_)
    return;

  ++ticks_;
  uptime_ms_ += dt_ms;
  buttons_ = buttons;
  buf.set_sunlight_fading_fix(sunlight_fading_fix_);

  // Periodic full refresh: once enough screen-on time has passed, the next
  // screen update (page turn or menu move) is a full refresh that clears ghosting.
  if (full_refresh_min_ > 0) {
    full_refresh_elapsed_ms_ += dt_ms;
    if (full_refresh_elapsed_ms_ >= static_cast<uint32_t>(full_refresh_min_) * 60u * 1000u) {
      full_refresh_elapsed_ms_ = 0;
      buf.request_full_refresh();
    }
  }

  // Inactivity / auto-sleep tracking
  if (buttons_.current != 0 || buttons_.pressed_latch != 0) {
    inactivity_ms_ = 0;
  } else {
    inactivity_ms_ += dt_ms;
    if (sleep_timeout_min_ > 0) {
      const uint32_t timeout_ms = static_cast<uint32_t>(sleep_timeout_min_) * 60u * 1000u;
      if (inactivity_ms_ >= timeout_ms) {
        MR_LOGI("app", "auto-sleep after %u ms idle", inactivity_ms_);
        do_sleep_(buf);
        return;
      }
    }
  }

  if (handle_power_button_(dt_ms, buf))
    return;

  IScreen* top = screen_mgr_.top();
  if (top) {
    top->update(buttons_, buf, runtime);

    if (!font_warning_shown_ && font_manager_ && font_manager_->any_corrupt()) {
      font_warning_shown_ = true;
      alert_.set_message("Font Error",
                         "One or more font glyphs are out of bounds. "
                         "The font file may be corrupt. "
                         "Some characters may not display correctly.");
      pending_push_ = ScreenId::Alert;
    }

    // Process pending navigation (queued by screens via push_screen/replace_screen).
    if (pending_replace_ != ScreenId::None) {
      ScreenId id = pending_replace_;
      pending_replace_ = ScreenId::None;
      screen_mgr_.pop(buf, runtime);
      screen_mgr_.push(screen_for_(id), buf, runtime);
      buf.refresh();
    } else if (pending_push_ != ScreenId::None) {
      ScreenId id = pending_push_;
      pending_push_ = ScreenId::None;
      screen_mgr_.push(screen_for_(id), buf, runtime);
      buf.refresh();
    } else if (pending_pop_count_ > 0) {
      int count = pending_pop_count_;
      pending_pop_count_ = 0;
      if (top == &reader_ || top == &reader_options_)
        save_settings_();
      screen_mgr_.pop(count, buf, runtime);
      buf.refresh();
    }
  }
}  // namespace microreader

IScreen* microreader::Application::screen_for_(ScreenId id) {
  switch (id) {
    case ScreenId::MainMenu:
      return &menu_;
    case ScreenId::Reader:
      reader_.set_cache_only(false);
      return &reader_;
    case ScreenId::Settings:
      return &settings_;
    case ScreenId::ReaderOptions:
      return &reader_options_;
    case ScreenId::ChapterSelect:
      return &chapter_select_;
    case ScreenId::Links:
      return &links_screen_;
    case ScreenId::ConvertAll:
      return &convert_all_;
    case ScreenId::Stats:
      return &stats_;
    case ScreenId::HiddenBooks:
      return &hidden_books_;
    case ScreenId::GlobalStats:
      return &global_stats_;
    case ScreenId::Lyra:
      return &lyra_;
    case ScreenId::LyraExt:
      return &lyra_ext_;
    case ScreenId::Bento:
      return &bento_;
    case ScreenId::RecentBooks:
      return &recent_books_;
    case ScreenId::WhatsNew:
      return &whats_new_;
    case ScreenId::Alert:
      return &alert_;
    case ScreenId::SeriesList:
      return &series_list_;
    case ScreenId::SeriesBookList:
      return &series_book_list_;

#ifdef MICROREADER_ENABLE_DEMOS
    case ScreenId::BouncingBall:
      return &bouncing_ball_;
    case ScreenId::GrayscaleDemo:
      return &grayscale_demo_;
#endif

    default:
      return nullptr;
  }
}
void microreader::Application::save_settings_() {
  if (settings_path_.empty())
    return;
  const std::string tmp_path = settings_path_ + ".tmp";
  FILE* f = std::fopen(tmp_path.c_str(), "w");
  if (!f)
    return;

  // Version tag
  std::fprintf(f, "v=1\n");

  // Last screen / book — treat reader-is-anywhere-in-stack as "reader" so
  // shutting down from ReaderOptionsScreen still boots back into the reader.
  ReaderScreen* reader = &reader_;
  const bool settings_active = screen_mgr_.contains(&settings_);
  const bool reader_active = screen_mgr_.contains(reader);

  if (settings_active) {
    std::fprintf(f, "screen=settings\n");
    std::fprintf(f, "setting_sel=%d\n", settings_.selected_index());
  } else if (reader_active) {
    std::fprintf(f, "screen=reader\n");
  } else {
    std::fprintf(f, "screen=menu\n");
  }

  if (reader_active && reader->has_path() && reader->get_path().find("/.hidden/") == std::string::npos)
    std::fprintf(f, "book_path=%s\n", reader->get_path().c_str());

  // Last book-list selection: prefer the currently highlighted entry so
  // power-off while browsing still saves position; fall back to last opened.
  const std::string& sel =
      !menu_.current_book_path().empty() ? menu_.current_book_path() : menu_.last_selected_book_path();
  if (!sel.empty())
    std::fprintf(f, "book_sel=%s\n", sel.c_str());

  // Reader display settings
  const ReaderSettings& rs = reader->reader_settings();
  std::fprintf(f, "align_override=%u\n", static_cast<unsigned>(rs.align_override));
  std::fprintf(f, "padding_h=%u\n", static_cast<unsigned>(rs.padding_h_idx));
  std::fprintf(f, "padding_v=%u\n", static_cast<unsigned>(rs.padding_v_idx));
  std::fprintf(f, "spacing_override=%u\n", static_cast<unsigned>(rs.spacing_override));
  std::fprintf(f, "progress=%u\n", static_cast<unsigned>(rs.progress_style));
  std::fprintf(f, "progress_scope=%u\n", static_cast<unsigned>(rs.progress_scope));
  std::fprintf(f, "override_pub_fonts=%u\n", rs.override_publisher_fonts ? 1u : 0u);
  std::fprintf(f, "hyphenation=%u\n", rs.hyphenation_enabled ? 1u : 0u);
  std::fprintf(f, "font_size=%u\n", static_cast<unsigned>(rs.font_size_idx));

  // Menu list format
  std::fprintf(f, "list_format=%u\n", static_cast<unsigned>(menu_.list_format()));
  std::fprintf(f, "sort_order=%u\n", static_cast<unsigned>(menu_.sort_order()));
  std::fprintf(f, "open_counter=%u\n", static_cast<unsigned>(open_counter_));
  std::fprintf(f, "inv_menu=%u\n", invert_menu_buttons_ ? 1u : 0u);
  std::fprintf(f, "inv_bpage=%u\n", invert_bottom_paging_ ? 1u : 0u);
  std::fprintf(f, "inv_side=%u\n", invert_side_buttons_ ? 1u : 0u);
  std::fprintf(f, "inv_side_menu=%u\n", invert_side_menu_ ? 1u : 0u);
  std::fprintf(f, "pwr_short=%u\n", static_cast<unsigned>(power_short_press_));
  std::fprintf(f, "series_view=%u\n", series_view_enabled_ ? 1u : 0u);
  std::fprintf(f, "rotate_display=%u\n", static_cast<unsigned>(rotate_display_));
  std::fprintf(f, "rotate_reader=%u\n", static_cast<unsigned>(rotate_reader_));
  std::fprintf(f, "menu_font_size=%d\n", menu_font_size_);
  std::fprintf(f, "ui_font_face=%d\n", ui_font_face_);

  if (!custom_font_path_.empty())
    std::fprintf(f, "custom_font=%s\n", custom_font_path_.c_str());
  if (!installed_font_path_.empty())
    std::fprintf(f, "inst_font=%s\n", installed_font_path_.c_str());
  if (!sleep_image_path_.empty())
    std::fprintf(f, "sleep_image=%s\n", sleep_image_path_.c_str());
  std::fprintf(f, "sleep_image_idx=%d\n", sleep_image_idx_);
  std::fprintf(f, "sunlight_fix=%u\n", sunlight_fading_fix_ ? 1u : 0u);
  std::fprintf(f, "show_reader_images=%u\n", show_reader_images_ ? 1u : 0u);
  std::fprintf(f, "battery_display=%u\n", static_cast<unsigned>(battery_display_));
  std::fprintf(f, "sleep_timeout_min=%u\n", static_cast<unsigned>(sleep_timeout_min_));
  std::fprintf(f, "full_refresh_min=%u\n", static_cast<unsigned>(full_refresh_min_));
  std::fprintf(f, "menu_theme=%u\n", static_cast<unsigned>(menu_theme_));
  std::fprintf(f, "selector_style=%u\n", static_cast<unsigned>(selector_style_));
  std::fprintf(f, "sleep_text=%u\n", show_sleep_text_ ? 1u : 0u);
  std::fprintf(f, "last_page=%u\n", show_last_page_ ? 1u : 0u);
  std::fprintf(f, "conv_log=%u\n", conv_log_enabled_ ? 1u : 0u);
  if (!last_seen_version_.empty())
    std::fprintf(f, "last_version=%s\n", last_seen_version_.c_str());

  if (std::fclose(f) != 0) {
    std::remove(tmp_path.c_str());
    return;
  }

  // Rotate the .bak chain once per boot (keeping one known-good copy per
  // session); later saves in the same session just swap the new file in.
  // Load falls back to .tmp, then .bak.1, if a power cut lands between steps.
  static constexpr int kMaxBackups = 5;
  static bool rotated_this_boot = false;
  if (!rotated_this_boot) {
    std::remove((settings_path_ + ".bak." + std::to_string(kMaxBackups)).c_str());
    for (int i = kMaxBackups - 1; i >= 1; --i)
      std::rename((settings_path_ + ".bak." + std::to_string(i)).c_str(),
                  (settings_path_ + ".bak." + std::to_string(i + 1)).c_str());
    std::rename(settings_path_.c_str(), (settings_path_ + ".bak.1").c_str());
    rotated_this_boot = true;
  } else {
    std::remove(settings_path_.c_str());  // FAT rename won't overwrite
  }
  std::rename(tmp_path.c_str(), settings_path_.c_str());
}

void microreader::Application::set_menu_theme(uint8_t v) {
  menu_theme_ = v <= 7u ? v : 0u;
  ListMenuScreen::set_theme(static_cast<ListMenuScreen::MenuTheme>(menu_theme_));
  save_settings_();
}

void microreader::Application::set_selector_style(uint8_t v) {
  selector_style_ = v <= 2u ? v : 0u;
  ListMenuScreen::set_selector_style(static_cast<ListMenuScreen::SelectorStyle>(selector_style_));
  save_settings_();
}

void microreader::Application::set_show_reader_images(bool v) {
  show_reader_images_ = v;
  save_settings_();
}

void microreader::Application::set_conv_log_enabled(bool v) {
  conv_log_enabled_ = v;
#ifdef ESP_PLATFORM
  g_conv_log_enabled = v;
#endif
  save_settings_();
}

void microreader::Application::update_book_read_time(const std::string& path, uint64_t ms,
                                                     uint32_t times_opened, uint32_t page_turns,
                                                     int progress_pct, uint64_t time_left_ms,
                                                     uint16_t chapter_count, uint32_t total_chars) {
  if (!data_dir_) return;
  const std::string index_path = std::string(data_dir_) + "/book_index.dat";
  BookIndex::instance().update_reading_stats(path, ms, times_opened, page_turns,
      static_cast<uint16_t>(progress_pct), chapter_count, time_left_ms, index_path, total_chars);
}

void microreader::Application::record_book_opened(const std::string& path) {
  BookIndex::instance().set_last_opened(path, ++open_counter_);
  if (data_dir_) {
    std::string index_path = std::string(data_dir_) + "/book_index.dat";
    BookIndex::instance().save(index_path);
  }
  save_settings_();
}
void Application::ensure_cover_bin(const std::string& epub_path, DrawBuffer& buf, bool generate_sleep) {
  if (!data_dir_) return;
  uint8_t* scratch1 = buf.scratch_buf1();
  uint8_t* scratch2 = buf.scratch_buf2();
  const size_t scratch_size = DrawBuffer::kBufSize;
  const int sleep_w = buf.portrait_width();
  const int sleep_h = buf.portrait_height();
  const std::string cpath  = cover_bin_path(epub_path.c_str(), data_dir_);
  const std::string spath  = cover_sleep_bin_path(epub_path.c_str(), data_dir_);

  // cover.bin: small thumbnail (≤160×240). Stale if width > 200 (old 480px extract).
  bool need_thumb = true;
  FILE* chk = std::fopen(cpath.c_str(), "rb");
  if (chk) {
    uint16_t hdr[2] = {};
    need_thumb = (std::fread(hdr, 2, 2, chk) != 2 || hdr[0] > 200);
    std::fclose(chk);
  }

  // cover_sleep.bin: full-screen (≤ portrait panel size). Only generated when requested.
  // Width below ~5/6 of the panel means an old small extract.
  bool need_sleep = false;
  if (generate_sleep) {
    FILE* schk = std::fopen(spath.c_str(), "rb");
    if (schk) {
      uint16_t hdr[2] = {};
      need_sleep = (std::fread(hdr, 2, 2, schk) != 2 || hdr[0] < sleep_w * 5 / 6);
      std::fclose(schk);
    } else {
      need_sleep = true;
    }
  }

  if (!need_thumb && !need_sleep) return;

  // Create data_dir/cache/ and data_dir/cache/STEM/ before writing.
  const std::string cache_base = std::string(data_dir_) + "/cache";
  const size_t last_slash = cpath.rfind('/');
  const std::string stem_dir = (last_slash != std::string::npos) ? cpath.substr(0, last_slash) : cache_base;
#ifdef ESP_PLATFORM
  mkdir(cache_base.c_str(), 0775);
  mkdir(stem_dir.c_str(), 0775);
#else
  try { fs::create_directories(stem_dir); } catch (...) {}
#endif

  Book book;
  if (book.open(epub_path.c_str(), scratch1, scratch2) != EpubError::Ok) return;
  if (need_thumb) book.write_cover_bin(cpath.c_str(),  160, 240, scratch1, scratch_size);
  if (need_sleep) book.write_cover_bin(spath.c_str(), sleep_w, sleep_h, scratch1, scratch_size);
}

void microreader::Application::load_settings_() {
  if (settings_path_.empty())
    return;
  // A power loss between save's two renames leaves no main file; the complete
  // .tmp (newest) or .bak.1 is then the latest good copy.
  FILE* f = std::fopen(settings_path_.c_str(), "r");
  if (!f)
    f = std::fopen((settings_path_ + ".tmp").c_str(), "r");
  if (!f)
    f = std::fopen((settings_path_ + ".bak.1").c_str(), "r");
  if (!f)
    return;

  char line[512];
  std::string last_screen, last_book_path, book_sel;
  int setting_sel = 0;
  ReaderSettings& rs = reader_.reader_settings();

  while (std::fgets(line, sizeof(line), f)) {
    line[std::strcspn(line, "\r\n")] = 0;

    char sval[512];
    unsigned uval = 0;
    if (std::sscanf(line, "screen=%511s", sval) == 1)
      last_screen = sval;
    else if (std::sscanf(line, "setting_sel=%d", &setting_sel) == 1)
      ;
    else if (std::sscanf(line, "book_path=%511[^\n]", sval) == 1)
      last_book_path = sval;
    else if (std::sscanf(line, "book_sel=%511[^\n]", sval) == 1)
      book_sel = sval;
    else if (std::sscanf(line, "align_override=%u", &uval) == 1)
      rs.align_override =
          uval < ReaderSettings::kNumAlignPresets ? static_cast<AlignOverride>(uval) : AlignOverride::Book;
    else if (std::sscanf(line, "justify=%u", &uval) == 1)  // Backwards compatibility
      rs.align_override = uval != 0 ? AlignOverride::Justify : AlignOverride::Left;
    else if (std::sscanf(line, "padding_h=%u", &uval) == 1)
      rs.padding_h_idx = uval < ReaderSettings::kNumPresets ? static_cast<uint8_t>(uval) : 1;
    else if (std::sscanf(line, "padding_v=%u", &uval) == 1)
      rs.padding_v_idx = uval < ReaderSettings::kNumPresets ? static_cast<uint8_t>(uval) : 1;
    else if (std::sscanf(line, "spacing_override=%u", &uval) == 1)
      rs.spacing_override = uval < ReaderSettings::kNumSpacingPresets ? static_cast<SpacingOverride>(uval)
                                                                      : SpacingOverride::Spacing_1_0x;
    else if (std::sscanf(line, "line_spacing=%u", &uval) == 1)  // Backwards compatibility
      rs.spacing_override = SpacingOverride::Book;
    else if (std::sscanf(line, "progress=%u", &uval) == 1)
      rs.progress_style = uval <= 2 ? static_cast<ProgressStyle>(uval) : ProgressStyle::Bar;
    else if (std::sscanf(line, "progress_scope=%u", &uval) == 1)
      rs.progress_scope = uval <= 1 ? static_cast<ProgressScope>(uval) : ProgressScope::Book;
    else if (std::sscanf(line, "override_pub_fonts=%u", &uval) == 1)
      rs.override_publisher_fonts = (uval != 0);
    else if (std::sscanf(line, "hyphenation=%u", &uval) == 1)
      rs.hyphenation_enabled = (uval != 0);
    else if (std::sscanf(line, "font_size=%u", &uval) == 1)
      rs.font_size_idx = uval < kMaxFontSizes ? static_cast<uint8_t>(uval) : 1;
    else if (std::sscanf(line, "list_format=%u", &uval) == 1)
      menu_.set_list_format(uval <= 2 ? static_cast<BookListFormat>(uval) : BookListFormat::TitleAndAuthor);
    else if (std::sscanf(line, "sort_order=%u", &uval) == 1)
      menu_.set_sort_order(uval == 1 ? BookSortOrder::LastOpened : BookSortOrder::Alphabetical);
    else if (std::sscanf(line, "open_counter=%u", &uval) == 1)
      open_counter_ = uval;
    else if (std::sscanf(line, "inv_menu=%u", &uval) == 1)
      invert_menu_buttons_ = (uval != 0);
    else if (std::sscanf(line, "inv_bpage=%u", &uval) == 1)
      invert_bottom_paging_ = (uval != 0);
    else if (std::sscanf(line, "inv_side=%u", &uval) == 1)
      invert_side_buttons_ = (uval != 0);
    else if (std::sscanf(line, "inv_side_menu=%u", &uval) == 1)
      invert_side_menu_ = (uval != 0);
    else if (std::sscanf(line, "pwr_short=%u", &uval) == 1)
      power_short_press_ = (uval <= 3) ? static_cast<PowerShortPress>(uval) : PowerShortPress::TurnOff;
    else if (std::sscanf(line, "series_view=%u", &uval) == 1)
      series_view_enabled_ = (uval != 0);
    else if (std::sscanf(line, "rotate_display=%u", &uval) == 1)
      rotate_display_ = static_cast<uint8_t>(uval <= 3 ? uval : 0);
    else if (std::sscanf(line, "rotate_reader=%u", &uval) == 1)
      rotate_reader_ = static_cast<uint8_t>(uval <= 3 ? uval : 0);
    else if (std::sscanf(line, "menu_font_size=%u", &uval) == 1)
      menu_font_size_ = static_cast<int>(uval > 3 ? 3 : uval);
    else if (std::sscanf(line, "ui_font_face=%u", &uval) == 1)
      ui_font_face_ = static_cast<int>(uval > 1 ? 1 : uval);
    else if (std::sscanf(line, "custom_font=%511[^\n]", sval) == 1)
      custom_font_path_ = sval;
    else if (std::sscanf(line, "inst_font=%511[^\n]", sval) == 1)
      installed_font_path_ = sval;
    else if (std::sscanf(line, "sleep_image=%511[^\n]", sval) == 1)
      sleep_image_path_ = sval;
    else if (std::sscanf(line, "sleep_image_idx=%u", &uval) == 1)
      sleep_image_idx_ = static_cast<int>(uval);
    else if (std::sscanf(line, "sunlight_fix=%u", &uval) == 1)
      sunlight_fading_fix_ = (uval != 0);
    else if (std::sscanf(line, "show_reader_images=%u", &uval) == 1)
      show_reader_images_ = (uval != 0);
    else if (std::sscanf(line, "battery_display=%u", &uval) == 1)
      battery_display_ = static_cast<uint8_t>(uval <= 2 ? uval : 0);
    else if (std::sscanf(line, "sleep_timeout_min=%u", &uval) == 1)
      sleep_timeout_min_ = static_cast<uint8_t>(uval <= 60 ? uval : 10);
    else if (std::sscanf(line, "full_refresh_min=%u", &uval) == 1)
      full_refresh_min_ = static_cast<uint8_t>(uval <= 30 && uval % 5 == 0 ? uval : 0);
    else if (std::sscanf(line, "menu_theme=%u", &uval) == 1)
      menu_theme_ = static_cast<uint8_t>(uval <= 7 ? uval : 0);
    else if (std::sscanf(line, "selector_style=%u", &uval) == 1)
      selector_style_ = static_cast<uint8_t>(uval <= 2 ? uval : 0);
    else if (std::sscanf(line, "sleep_text=%u", &uval) == 1)
      show_sleep_text_ = (uval != 0);
    else if (std::sscanf(line, "last_page=%u", &uval) == 1)
      show_last_page_ = (uval != 0);
    else if (std::sscanf(line, "conv_log=%u", &uval) == 1)
      conv_log_enabled_ = (uval != 0);
    else if (std::sscanf(line, "last_version=%511[^\n]", sval) == 1)
      last_seen_version_ = sval;
  }
  std::fclose(f);

#ifdef ESP_PLATFORM
  g_conv_log_enabled = conv_log_enabled_;
#endif

  MR_LOGI("app", "Loaded settings: align=%u ph=%u pv=%u ls=%u prog=%u sel=%s", static_cast<unsigned>(rs.align_override),
          rs.padding_h_idx, rs.padding_v_idx, static_cast<unsigned>(rs.spacing_override),
          static_cast<unsigned>(rs.progress_style), book_sel.c_str());

  // Restore book list selection highlight
  if (!book_sel.empty())
    menu_.set_initial_selection(book_sel.c_str());

  // Restore settings menu selection
  settings_.set_initial_selection(setting_sel);

  // Store the book to auto-open; actual push happens in start() after buf is ready.
  if (last_screen == "reader" && !last_book_path.empty())
    pending_book_path_ = last_book_path;

  pending_screen_ = last_screen;
}

bool Application::running() const {
  return running_;
}
uint64_t Application::tick_count() const {
  return ticks_;
}
uint32_t Application::uptime_ms() const {
  return uptime_ms_;
}

}  // namespace microreader
