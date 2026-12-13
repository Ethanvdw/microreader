#include "ListMenuScreen.h"

#include <algorithm>

#include "../Application.h"
#include "../display/ui_font_header.h"
#include "../display/ui_font_large.h"
#include "../display/ui_font_medium.h"
#include "../display/ui_font_menu_small.h"

namespace microreader {

int ListMenuScreen::font_size_idx_ = 0;

static constexpr int kHeaderY = 16;
static constexpr int kContentInset = 8;
static constexpr int kRowPadding = 3;
static constexpr int kHintCenterY = 10;
static constexpr int kBottomAreaH = 24;
static constexpr std::string_view kEllipsis = "…";

static int text_width(const BitmapFont& font, std::string_view text) {
  return text.empty() ? 0 : font.word_width(text.data(), text.size(), FontStyle::Regular);
}

static size_t fitting_prefix(const BitmapFont& font, std::string_view text, int width) {
  // Snap each search probe to a UTF-8 boundary before measuring the prefix.
  size_t low = 0;
  size_t high = text.size();
  size_t fit = 0;
  while (low <= high) {
    const size_t probe = low + (high - low) / 2;
    size_t end = probe;
    while (end > 0 && end < text.size() && (static_cast<uint8_t>(text[end]) & 0xC0) == 0x80)
      --end;
    if (text_width(font, text.substr(0, end)) <= width) {
      fit = end;
      low = probe + 1;
    } else {
      high = end - 1;
    }
  }
  return fit;
}

static void draw_fitted(DrawBuffer& buf, const BitmapFont& font, int left, int right, int baseline,
                        std::string_view text, bool white = false, bool align_right = false) {
  if (text.empty() || right <= left)
    return;

  const int available = right - left;
  int width = text_width(font, text);
  int ellipsis_width = 0;
  if (width > available) {
    ellipsis_width = text_width(font, kEllipsis);
    if (ellipsis_width > available)
      return;
    text = text.substr(0, fitting_prefix(font, text, available - ellipsis_width));
    width = text_width(font, text);
  }
  const int x = align_right ? right - width - ellipsis_width : left;
  if (!text.empty())
    buf.draw_text_proportional(x, baseline, text.data(), text.size(), font, white);
  if (ellipsis_width)
    buf.draw_text_proportional(x + width, baseline, kEllipsis.data(), kEllipsis.size(), font, white);
}

void ListMenuScreen::start(DrawBuffer& buf, IRuntime& runtime) {
  buf_ = &buf;
  runtime_ = &runtime;
  // Re-init ui_font_ whenever the font_size_idx_ setting may have changed.
  ui_font_ = BitmapFont{};
  if (font_size_idx_ == 1)
    ui_font_.init(kFontData_ui_medium_mbf, kFontData_ui_medium_mbf_size);
  else if (font_size_idx_ == 2)
    ui_font_.init(kFontData_ui_large_mbf, kFontData_ui_large_mbf_size);
  else
    ui_font_.init(kFontData_ui_menu_small_mbf, kFontData_ui_menu_small_mbf_size);
  if (!header_font_.valid())
    header_font_.init(kFontData_ui_header_mbf, kFontData_ui_header_mbf_size);
  const int prev_selected = selected_;
  clear_items();
  on_start_set_selection_ = false;
  on_start();
  // Restore selection if on_start() didn't explicitly call set_selected()
  // (e.g. returning from a sub-screen after navigating away).
  if (!on_start_set_selection_ && initial_selection_ >= 0 && initial_selection_ < count()) {
    selected_ = initial_selection_;
    initial_selection_ = -1;  // Only use once
  } else if (!on_start_set_selection_ && prev_selected > 0 && prev_selected < count()) {
    selected_ = prev_selected;
  }
  while (selected_ < count() && is_separator(selected_))
    ++selected_;
  if (on_start_set_selection_ || selected_ > 0)
    center_on_selected_();
  else
    ensure_visible_();
  draw_all_(buf, runtime.battery_percentage());
}

ListMenuScreen::Layout ListMenuScreen::layout(const DrawBuffer& buf) const {
  const int width = std::min(buf.width() - 44, 560);
  const int left = (buf.width() - width) / 2;
  const int header_height = (title_.empty() ? 0 : header_font_.y_advance()) +
                            (title2_.empty() ? 0 : header_font_.y_advance());
  const int subtitle_count = !subtitle_.empty() + !subtitle2_.empty();
  const int divider_y = kHeaderY + header_height + subtitle_count * (ui_font_.y_advance() + 2) + 8;
  const int list_y = divider_y + 8;
  const int row_height = ui_font_.y_advance() + 2 * kRowPadding;
  const int visible = std::max(0, (buf.height() - kBottomAreaH - list_y) / row_height);
  return {left, left + width, divider_y, list_y, row_height, visible};
}

void ListMenuScreen::set_wrapped_title(std::string_view title, const DrawBuffer& buf) {
  title_ = title;
  title2_ = {};
  const auto menu = layout(buf);
  const int width = menu.right - menu.left - 2 * kContentInset;
  if (text_width(header_font_, title) <= width)
    return;

  size_t split = fitting_prefix(header_font_, title, width);
  if (split == 0 || split == title.size())
    return;
  const auto space = title.rfind(' ', split);
  if (space != std::string_view::npos && space > 0)
    split = space;
  title_ = title.substr(0, split);
  title.remove_prefix(split);
  while (!title.empty() && title.front() == ' ')
    title.remove_prefix(1);
  title2_ = title;
}

void ListMenuScreen::ensure_visible_() {
  if (!ui_font_.valid() || count() == 0 || !buf_)
    return;
  const int visible = layout(*buf_).visible;
  if (visible <= 0)
    return;
  const int pad = std::min(2, (visible - 1) / 2);
  scroll_offset_ = std::clamp(scroll_offset_, selected_ - visible + 1 + pad, selected_ - pad);
  scroll_offset_ = std::clamp(scroll_offset_, 0, std::max(0, count() - visible));
}

void ListMenuScreen::center_on_selected_() {
  if (!ui_font_.valid() || count() == 0 || !buf_)
    return;
  const int visible = layout(*buf_).visible;
  if (visible > 0)
    scroll_offset_ = std::clamp(selected_ - visible / 2, 0, std::max(0, count() - visible));
}

void ListMenuScreen::draw_all_(DrawBuffer& buf, std::optional<uint8_t> battery_pct) const {
  const auto menu = layout(buf);
  buf.fill(true);
  draw_header_(buf, menu);
  draw_list_(buf, menu);
  draw_bottom_(buf, buf.width(), buf.height(), battery_pct);
}

void ListMenuScreen::draw_header_(DrawBuffer& buf, const Layout& menu) const {
  const int left = menu.left + kContentInset;
  const int right = menu.right - kContentInset;
  int y = kHeaderY;
  for (const auto title : {title_, title2_}) {
    if (!title.empty() && header_font_.valid()) {
      draw_fitted(buf, header_font_, left, right, y + header_font_.baseline(), title);
      y += header_font_.y_advance();
    }
  }
  for (const std::string* subtitle : {&subtitle_, &subtitle2_}) {
    if (!subtitle->empty() && ui_font_.valid()) {
      draw_fitted(buf, ui_font_, left, right, y + ui_font_.baseline(), *subtitle);
      y += ui_font_.y_advance() + 2;
    }
  }
  buf.fill_rect(menu.left, menu.divider_y, menu.right - menu.left, 1, false);
}

void ListMenuScreen::draw_bottom_(DrawBuffer& buf, int W, int H, std::optional<uint8_t> battery_pct) const {
  if (battery_pct.has_value()) {
    const int bat_pct = battery_pct.value();
    const int kBarW = 26;
    const int kBarH = 8;
    const int kBarX = (W - kBarW) / 2;
    const int kBarY = H - kHintCenterY - kBarH / 2;  // centre the bar on the hint line

    // Outline: rounded corners.
    buf.fill_rect(kBarX + 1, kBarY, kBarW - 2, 1, false);
    buf.fill_rect(kBarX + 1, kBarY + kBarH - 1, kBarW - 2, 1, false);
    buf.fill_rect(kBarX, kBarY + 1, 1, kBarH - 2, false);
    buf.fill_rect(kBarX + kBarW - 1, kBarY + 1, 1, kBarH - 2, false);

    // Fill bar: sloped right edge (fuller = wider).
    const int max_fill = kBarW - 4;
    const int filled = (bat_pct * max_fill) / 100;
    if (filled > 0) {
      buf.fill_row(kBarY + 5, kBarX + 2, kBarX + 2 + std::min(filled + 3, max_fill), false);
      buf.fill_row(kBarY + 4, kBarX + 2, kBarX + 2 + std::min(filled + 2, max_fill), false);
      buf.fill_row(kBarY + 3, kBarX + 2, kBarX + 2 + std::min(filled + 1, max_fill), false);
      buf.fill_row(kBarY + 2, kBarX + 2, kBarX + 2 + std::min(filled, max_fill), false);
    }
  }

  draw_button_hints_(buf);
}

void ListMenuScreen::draw_list_(DrawBuffer& buf, const Layout& menu) const {
  if (!ui_font_.valid() || menu.visible == 0)
    return;

  const int left = menu.left + kContentInset;
  const int right = menu.right - kContentInset;
  const int baseline = kRowPadding + ui_font_.baseline();
  const int n = count();
  if (n == 0) {
    draw_fitted(buf, ui_font_, left, right, menu.list_y + baseline, "No items");
    return;
  }

  const int max_scroll = std::max(0, n - menu.visible);
  const int first = std::min(scroll_offset_, max_scroll);
  const int end = std::min(first + menu.visible, n);
  int y = menu.list_y;
  for (int i = first; i < end; ++i, y += menu.row_height) {
    const std::string_view label = get_item_label(i);
    if (is_separator(i)) {
      if (label.empty())
        buf.fill_rect(left, y + menu.row_height / 2, right - left, 1, false);
      else
        draw_fitted(buf, ui_font_, left, right, y + baseline, label);
      continue;
    }

    const bool selected = i == selected_;
    if (selected)
      buf.fill_rect(menu.left, y, menu.right - menu.left, menu.row_height - 1, false);

    const int indent = i < static_cast<int>(indents_.size()) ? indents_[i] : 0;
    const int label_x = left + std::clamp(indent, 0, (right - left) / 40) * 20;
    if (i < static_cast<int>(values_.size()) && !values_[i].empty()) {
      const int gap = 14;
      const int value_left = (label_x + right + gap) / 2;
      draw_fitted(buf, ui_font_, label_x, value_left - gap, y + baseline, label, selected);
      draw_fitted(buf, ui_font_, value_left, right, y + baseline, values_[i], selected, true);
    } else {
      draw_fitted(buf, ui_font_, label_x, right, y + baseline, label, selected);
    }
  }

  if (max_scroll > 0) {
    const int track_height = menu.visible * menu.row_height;
    const int thumb_height = std::clamp(track_height * menu.visible / n, std::min(16, track_height), track_height);
    const int thumb_y = menu.list_y + (track_height - thumb_height) * first / max_scroll;
    buf.fill_rect(menu.right + 5, thumb_y, 2, thumb_height, false);
  }
}

void ListMenuScreen::draw_button_hints_(DrawBuffer& buf) const {
  if (!ui_font_.valid())
    return;
  const int W = buf.width();
  const int H = buf.height();
  const bool inverted = app_ && app_->invert_menu_buttons();
  static constexpr const char* labels[] = {"◀", "▶", "▼", "▲"};
  static constexpr char32_t codepoints[] = {U'◀', U'▶', U'▼', U'▲'};

  const bool portrait = buf.rotation() == Rotation::Deg90;
  const int edge = portrait ? W : H;
  const int pair0 = edge * 163 / 550;
  const int pair1 = edge - pair0;
  const int gap = 50;
  const int positions[] = {pair0 - gap, pair0 + gap, pair1 - gap, pair1 + gap};

  for (int i = 0; i < 4; ++i) {
    const int label = inverted && i >= 2 ? 5 - i : i;
    const auto glyph = ui_font_.glyph_data(codepoints[label]);
    const int inset_x = std::max(kHintCenterY, (glyph.bitmap_width + 1) / 2 + 2);
    const int inset_y = std::max(kHintCenterY, (glyph.bitmap_height + 1) / 2 + 2);
    const int center_x = portrait ? positions[i] : W - inset_x;
    const int center_y = portrait ? H - inset_y : positions[3 - i];
    const int x = center_x - glyph.bitmap_width / 2 - glyph.x_offset;
    const int y = center_y - glyph.bitmap_height / 2 - glyph.y_offset;
    buf.draw_text_proportional(x, y, labels[label], 3, ui_font_, false);
  }
}

void ListMenuScreen::update(const ButtonState& buttons, DrawBuffer& buf, IRuntime& runtime) {
  buf_ = &buf;
  // Helper lambdas for selection movement (skip separators).
  auto move_up = [&](int n) {
    int next = selected_ > 0 ? selected_ - 1 : n - 1;
    while (next != selected_ && is_separator(next))
      next = next > 0 ? next - 1 : n - 1;
    selected_ = next;
    ensure_visible_();
  };
  auto move_down = [&](int n) {
    int next = selected_ < n - 1 ? selected_ + 1 : 0;
    while (next != selected_ && is_separator(next))
      next = next < n - 1 ? next + 1 : 0;
    selected_ = next;
    ensure_visible_();
  };

  bool moved = false;       // selection changed — needs a redraw
  bool needs_draw = false;  // on_select returned true — needs a redraw

  // Track whether a fresh press event arrived this frame for each nav direction.
  bool had_up_press = false;
  bool had_down_press = false;

  bool inv_menu = app_ && app_->invert_menu_buttons();
  // Default (inv_menu=false): Button3=up, Button2=down, Up=up, Down=down.
  Button logical_up_front = inv_menu ? Button::Button2 : Button::Button3;
  Button logical_down_front = inv_menu ? Button::Button3 : Button::Button2;
  Button logical_up_side = Button::Up;
  Button logical_down_side = Button::Down;

  Button btn;
  while (buttons.next_press(btn)) {
    const int n = count();
    if (btn == logical_up_front || btn == logical_up_side) {
      if (n > 0) {
        move_up(n);
        moved = true;
        had_up_press = true;
      }
    } else if (btn == logical_down_front || btn == logical_down_side) {
      if (n > 0) {
        move_down(n);
        moved = true;
        had_down_press = true;
      }
    } else {
      switch (btn) {
        case Button::Button0:
          // Flush any pending move before back so the screen redraws correctly
          // if on_back() decides to stay.
          if (moved) {
            draw_all_(buf, runtime.battery_percentage());
            buf.refresh();
            moved = false;
          }
          on_back();
          if (app_ && app_->has_pending_transition()) {
            return;
          }
          break;

        case Button::Button1:  // select
          if (n > 0 && selected_ < n) {
            on_select(selected_);
            if (app_ && app_->has_pending_transition()) {
              return;
            }
            ensure_visible_();
            needs_draw = true;
          }
          break;

        default:
          break;
      }
    }
  }

  // Hold-down acceleration: when a nav button is held (no fresh press this frame),
  // step size grows by 1 each frame: frame 0 = 1, frame 1 = 2, frame 2 = 3, …
  auto hold_step = [](int frames) -> int { return frames + 1; };

  const bool up_held = !had_up_press && (buttons.is_down(logical_up_front) || buttons.is_down(logical_up_side));
  const bool down_held = !had_down_press && (buttons.is_down(logical_down_front) || buttons.is_down(logical_down_side));

  const int n = count();
  if (up_held && n > 0) {
    const int step = hold_step(hold_frames_up_);
    for (int i = 0; i < step; ++i)
      move_up(n);
    ++hold_frames_up_;
    moved = true;
  } else if (!had_up_press) {
    hold_frames_up_ = 0;
  }

  if (down_held && n > 0) {
    const int step = hold_step(hold_frames_down_);
    for (int i = 0; i < step; ++i)
      move_down(n);
    ++hold_frames_down_;
    moved = true;
  } else if (!had_down_press) {
    hold_frames_down_ = 0;
  }

  if (moved || needs_draw || force_redraw_) {
    draw_all_(buf, runtime.battery_percentage());
    buf.refresh();
    force_redraw_ = false;
  }
}

void ListMenuScreen::on_back() {
  if (app_)
    app_->pop_screen();
}

}  // namespace microreader
