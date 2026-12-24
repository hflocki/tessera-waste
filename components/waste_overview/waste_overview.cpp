#include "waste_overview.h"
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <climits>
#include <cstring>
#include <string>
#include <strings.h>
#include "esphome/core/log.h"

namespace esphome::waste_overview {

static const char *const TAG = "waste_overview";

using tessera::Font;
using tessera::Tone;
namespace ui = tessera::ui;

// ---- Readable colours ---------------------------------------------------------------------------------------------

// A colour's luminance and the WCAG contrast of two: amber or yellow words on the light look's white card fall under
// what a person reads, so there they take the ink instead; on the dark look they keep their colour.
static float luminance(lv_color_t c) {
  auto channel = [](uint8_t v) {
    const float s = v / 255.0f;
    return s <= 0.03928f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
  };
  return 0.2126f * channel(c.red) + 0.7152f * channel(c.green) + 0.0722f * channel(c.blue);
}
static bool reads_on_card(lv_color_t c) {
  const float a = luminance(c), b = luminance(ui::color(theme::CARD));
  return (std::max(a, b) + 0.05f) / (std::min(a, b) + 0.05f) >= 3.0f;
}
// A label (words or an icon) in a tone's or a role's colour where that reads on the card, else in the ink.
static void set_readable(lv_obj_t *label, tessera::Tone tone, theme::Role role) {
  if (reads_on_card(ui::tone_color(tone, role))) ui::set_tone(label, tone, role);
  else ui::set_color(label, theme::INK);
}

static constexpr int MAX_EVENTS = 24;  // coming collections a tile keeps
static constexpr int MAX_KINDS = 8;    // kinds a tile shows at most
static constexpr int MAX_MATCHES = 5;  // the options match1..5 / label1..5
static constexpr uint32_t ASK_EVERY = 3600;  // seconds between two questions while nothing changes
static constexpr uint32_t RETRY_AFTER = 60;  // seconds before asking again after a failure
static constexpr uint32_t SEND_AGAIN = 1;    // seconds before the top bar asks again when its question could not go out

// ---- Days ----

// Days since 1970 of a civil date, so two dates subtract to whole days (Howard Hinnant's days_from_civil).
static int32_t civil_days(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(year - era * 400);
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  return era * 146097 + static_cast<int32_t>(yoe * 365 + yoe / 4 - yoe / 100 + doy) - 719468;
}

// "2026-10-09" (a whole day) or "2026-10-09T07:00:00+02:00": the day as days since 1970, and the hour (-1 for a whole
// day). False for anything else.
static bool parse_start(const char *text, int32_t &day, int8_t &hour) {
  int y = 0, m = 0, d = 0, h = -1;
  if (!text || sscanf(text, "%4d-%2d-%2d", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31) return false;
  if (strlen(text) >= 13 && (text[10] == 'T' || text[10] == ' ')) sscanf(text + 11, "%2d", &h);
  day = civil_days(y, static_cast<unsigned>(m), static_cast<unsigned>(d));
  hour = static_cast<int8_t>(h >= 0 && h < 24 ? h : -1);
  return true;
}

// A text folded for comparing words: lowercase, umlauts as their plain vowel, written either way (one character, or a
// vowel followed by a combining diaeresis, as some calendars send them), and ß as ss. Written into a fixed buffer
// (cut at its end) instead of a std::string: smaller code, and every KB of flash counts on a 4 MB board.
static constexpr size_t FOLD_LEN = 104;
struct Folded {
  char text[FOLD_LEN]{};
  size_t len = 0;
  void add(char c) {
    if (len + 1 < FOLD_LEN) text[len++] = c;
  }
  bool has(const char *word) const { return strstr(text, word) != nullptr; }
};
static void fold_into(Folded &out, const char *text) {
  for (const char *p = text ? text : ""; *p; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (c == 0xCC && static_cast<unsigned char>(p[1]) == 0x88) {  // U+0308 combining diaeresis: drop it
      ++p;
      continue;
    }
    if (c == 0xC3 && p[1]) {
      const unsigned char n = static_cast<unsigned char>(p[1]);
      const char *plain = n == 0xA4 || n == 0x84 ? "a" : n == 0xB6 || n == 0x96 ? "o" : n == 0xBC || n == 0x9C ? "u"
                          : n == 0x9F ? "ss" : nullptr;
      if (plain) {
        for (const char *q = plain; *q; ++q) out.add(*q);
        ++p;
        continue;
      }
    }
    out.add(static_cast<char>(std::tolower(c)));
  }
}
static Folded fold(const char *text) {
  Folded out;
  fold_into(out, text);
  return out;
}

// Sorts a few items by a key, keeping the order of equal ones (insertion sort: smaller than std::stable_sort).
template<typename T, typename Less> static void sort_stable(T *items, int count, Less less) {
  for (int i = 1; i < count; ++i) {
    T item = items[i];
    int j = i;
    for (; j > 0 && less(item, items[j - 1]); --j) items[j] = items[j - 1];
    items[j] = item;
  }
}

// ---- What a kind of waste looks like ----

// Its icon and colour, by the words collection calendars use (German, English, Dutch): paper blue, packaging amber,
// organic green, hazardous purple, a Christmas tree green, the rest a grey bin.
struct Look {
  uint32_t icon;
  theme::Role colour;
};

static Look look_of(const Folded &low) {
  auto has = [&](std::initializer_list<const char *> words) {
    for (const char *word : words)
      if (low.has(word)) return true;
    return false;
  };
  if (has({"weihnacht", "tannenbaum", "christmas", "kerstboom"})) return {0xF0531, theme::MARK_GREEN};  // tree
  if (has({"papier", "paper", "pappe", "karton", "cardboard"})) return {0xF03D3, theme::MARK_BLUE};     // package
  if (has({"gelb", "plastik", "plastic", "verpackung", "wertstoff", "pmd", "packag"}))
    return {0xF044C, theme::MARK_AMBER};  // recycle
  if (has({"bio", "grun", "gruen", "organic", "garden", "garten", "kompost", "compost", "gft", "laub", "schnitt", "strauch"}))
    return {0xF032A, theme::MARK_GREEN};  // leaf
  if (has({"schadstoff", "sonder", "hazard", "chemisch", "kca"})) return {0xF05D6, theme::MARK_PURPLE};  // alert
  if (has({"glas", "glass"})) return {0xF044C, theme::MARK_PURPLE};                                      // recycle
  return {0xF0A79, theme::MUTED};                                                                        // trash can
}

// The kind an event belongs to: the first word found in its name gives that word's name (or the event's own, without a
// name); any other event is a kind of its own, under its own name.
static const char *kind_name(const char *summary, const KindWord *words, int count) {
  const Folded low = fold(summary);
  for (int m = 0; m < count; ++m)
    if (low.has(words[m].word)) return words[m].label[0] ? words[m].label : summary;
  return summary;
}

// ---- The answer of calendar.get_events ----

// The events of the calendar asked for: {"result": {"calendar.x": {"events": [...]}}}. The answer's key may not match the
// entity id letter for letter (case, how the app writes it), and only one calendar is ever asked for: without an exact
// key, take the one calendar the answer holds, or the one whose key matches ignoring case.
static JsonArrayConst events_of(JsonObjectConst message, const char *calendar) {
  JsonObjectConst result = message["result"].as<JsonObjectConst>();
  JsonArrayConst exact = result[calendar]["events"].as<JsonArrayConst>();
  if (!exact.isNull()) return exact;
  JsonArrayConst only;
  int with_events = 0;
  for (JsonPairConst kv : result) {
    JsonArrayConst events = kv.value()["events"].as<JsonArrayConst>();
    if (events.isNull()) continue;
    if (strcasecmp(kv.key().c_str(), calendar) == 0) return events;
    only = events;
    ++with_events;
  }
  if (with_events == 1) {
    ESP_LOGD(TAG, "Answer for %s came under another key; using it", calendar);
    return only;
  }
  // Nothing usable: say what came, so a log shows why the tile stays empty.
  char keys[160] = "";
  size_t used = 0;
  for (JsonPairConst kv : result) {
    const int n = snprintf(keys + used, sizeof keys - used, "%s%s", used ? ", " : "", kv.key().c_str());
    if (n < 0 || used + n >= sizeof keys) break;
    used += n;
  }
  ESP_LOGW(TAG, "No events for %s in the answer (keys: %s)", calendar, used ? keys : "none");
  return JsonArrayConst();
}

// Logs why a question failed (not_allowed, failed, ...), as the tile only says that the calendar does not answer.
static void log_failure(JsonObjectConst message, const char *calendar) {
  ESP_LOGW(TAG, "calendar.get_events for %s failed: %s", calendar, message["error"] | "no reason given");
}

// The calendar's next start as a number to compare: Home Assistant sends start_time as a text
// ("2026-11-20 00:00:00"); a number is taken as it is.
static uint32_t start_key(JsonVariantConst value) {
  if (value.is<uint32_t>()) return value.as<uint32_t>();
  int32_t day = 0;
  int8_t hour = -1;
  if (!parse_start(value | "", day, hour)) return 0;
  return static_cast<uint32_t>(day) * 32u + static_cast<uint32_t>(hour + 1);
}

// ---- The tile ----

class OverviewTile : public tessera::Tile {
 public:
  explicit OverviewTile(WasteOverview *plugin) : plugin_(plugin) { plugin_->attach(this); }
  ~OverviewTile() override { plugin_->detach(this); }

  void create(const tessera::TileContext &c) override {
    width_ = c.width;
    height_ = c.height;
    tile_ = c.tile;
    // The calendar of the inspector, or (firmware up to 0.56.0 hands a calendar tile none) the plugin's input.
    snprintf(calendar_, sizeof calendar_, "%s", c.entity && *c.entity ? c.entity : plugin_->calendar());
    days_ = c.options["days"] | 35;
    drop_after_ = c.options["drop_after"] | 10;
    match_count_ = 0;
    for (int i = 1; i <= MAX_MATCHES; ++i) {
      char key[8];
      snprintf(key, sizeof key, "match%d", i);
      const Folded word = fold(c.options[key] | "");
      if (!word.len) continue;
      snprintf(key, sizeof key, "label%d", i);
      KindWord &m = matches_[match_count_++];
      snprintf(m.word, sizeof m.word, "%s", word.text);
      snprintf(m.label, sizeof m.label, "%s", c.options[key] | "");
    }
    plugin_->bar_words(matches_, match_count_, drop_after_);
    // Side by side on a wide tile, one under the other on a tall one.
    across_ = width_ * 10 >= height_ * 14;
    // On a wide tile the icon stands above the name when the large icon fits, else the small one; on a tile too low for
    // that (a 4x1) it stands in front of the name. Only a tile too low even for that goes without.
    icon_font_ = Font::ICON_SMALL;
    icon_mode_ = IconMode::BESIDE;
    if (across_) {
      const int name_h = ui::line_height(Font::BODY_LARGE), when_h = ui::line_height(Font::BODY);
      if (ui::line_height(Font::ICON) + name_h + when_h <= height_) {
        icon_font_ = Font::ICON;
        icon_mode_ = IconMode::ABOVE;
      } else if (ui::line_height(Font::ICON_SMALL) + name_h + when_h <= height_) {
        icon_mode_ = IconMode::ABOVE;
      } else if (std::max(ui::line_height(Font::ICON_SMALL), name_h) + when_h <= height_) {
        icon_mode_ = IconMode::IN_FRONT;
      } else {
        icon_mode_ = IconMode::NONE;
      }
    }
    for (int i = 0; i < MAX_KINDS; ++i) {
      Slot &s = slots_[i];
      s.icon = ui::label(c.parent, icon_font_, theme::MUTED);
      s.name = ui::label(c.parent, across_ ? Font::BODY_LARGE : Font::TITLE, theme::INK);
      s.when = ui::label(c.parent, Font::BODY, theme::MUTED);
      if (across_) {
        lv_obj_set_style_text_align(s.icon, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_align(s.name, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_align(s.when, LV_TEXT_ALIGN_CENTER, 0);
      } else {
        lv_obj_set_style_text_align(s.when, LV_TEXT_ALIGN_RIGHT, 0);
      }
    }
    note_ = ui::label(c.parent, Font::BODY_LARGE, theme::MUTED);
    lv_obj_set_style_text_align(note_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_size(note_, width_, ui::line_height(Font::BODY_LARGE));
    lv_obj_set_pos(note_, 0, (height_ - ui::line_height(Font::BODY_LARGE)) / 2);
  }

  // The calendar's next event changed (or the tile is new): ask for the coming ones again.
  void on_state(JsonObjectConst data) override {
    const uint32_t next = start_key(data["attributes"]["start_time"]);
    if (next != next_ || (!answered_ && !asked_)) {
      // A change of a tile that showed the calendar already: the top bar asks again too. A tile that is new (a page
      // that comes back on a small screen) leaves the bar to its own hour.
      if (next_ && next != next_) plugin_->bar_ask_soon();
      next_ = next;
      ask();
    }
  }

  // The answer of calendar.get_events: {"re", "ok", "result": {"calendar.x": {"events": [{"start", "summary"}]}}}.
  void answer(JsonObjectConst message) {
    if (!asked_ || (message["re"] | 0u) != asked_) return;
    asked_ = 0;
    if (!(message["ok"] | false)) {
      log_failure(message, calendar_);
      failed_ = true;
      return;
    }
    failed_ = false;
    answered_ = true;
    event_count_ = 0;
    for (JsonObjectConst e : events_of(message, calendar_)) {
      if (event_count_ >= MAX_EVENTS) break;
      Event &ev = events_[event_count_];
      if (!parse_start(e["start"] | "", ev.day, ev.hour)) continue;
      snprintf(ev.summary, sizeof ev.summary, "%s", e["summary"] | "");
      ++event_count_;
    }
    ESP_LOGD(TAG, "%s: %d coming collections", calendar_, event_count_);
    tessera::refresh();
  }

  void on_tick(uint32_t now) override {
    now_ = now;
    // Ask again every hour, sooner after a failure, and once more when an answer never came.
    if (now) {
      const uint32_t age = asked_at_ ? now - asked_at_ : UINT32_MAX;
      if (asked_ ? age >= RETRY_AFTER : age >= (failed_ ? RETRY_AFTER : ASK_EVERY)) ask();
    }
    if (!calendar_[0]) return paint_note(plugin_->text("choose"));
    if (!answered_) return paint_note(plugin_->text(failed_ ? "failed" : "waiting"));
    if (!now) return paint_note("");
    Kind kinds[MAX_KINDS];
    const int count = gather(now, kinds);
    if (count == 0) return paint_note(plugin_->text("none"));
    ui::set_text(note_, "");
    paint(kinds, count);
  }

  void on_theme() override {
    // The kinds' colours are set while painting: paint now, as the next tick is up to a second away.
    ui::set_color(note_, theme::MUTED);
    if (now_) on_tick(now_);
  }

  // A tap opens the coming collections, named as on this tile.
  void on_tap() override {
    if (!calendar_[0]) return;
    CardSource &src = plugin_->card_source;
    snprintf(src.calendar, sizeof src.calendar, "%s", calendar_);
    src.word_count = match_count_;
    for (int i = 0; i < match_count_; ++i) src.words[i] = matches_[i];
    src.drop_after = drop_after_;
    src.days = days_;
    tessera::open_card(plugin_->plugin_id(), "upcoming", calendar_, tile_);
  }

 private:
  struct Event {
    char summary[48];
    int32_t day;
    int8_t hour;
  };
  struct Kind {
    char name[48];
    int32_t days;  // from today
    Look look;
  };
  struct Slot {
    lv_obj_t *icon{}, *name{}, *when{};
  };

  void ask() {
    asked_at_ = tessera::epoch();
    if (!calendar_[0]) return;
    JsonDocument request;
    request["ask"] = "call_service:calendar.get_events";
    request["data"]["entity_id"] = calendar_;
    request["data"]["duration"]["days"] = days_;
    asked_ = tessera::send(plugin_, request.as<JsonObjectConst>());
    failed_ = asked_ == 0;
  }

  // The next collection of each kind, soonest first. A collection of today is left out from `drop_after_` o'clock,
  // when the bin is out already, so the tile shows the one after it.
  int gather(uint32_t now, Kind *kinds) const {
    const tessera::LocalTime t = tessera::local_time(now);
    const int32_t today = civil_days(t.year, static_cast<unsigned>(t.month), static_cast<unsigned>(t.day));
    int count = 0;
    for (int i = 0; i < event_count_; ++i) {
      const Event &e = events_[i];
      if (e.day < today) continue;
      if (e.day == today && drop_after_ < 24 && t.hour >= drop_after_) continue;
      const char *name = kind_name(e.summary, matches_, match_count_);
      int k = 0;
      while (k < count && strcmp(kinds[k].name, name) != 0) ++k;
      if (k < count) {
        kinds[k].days = std::min(kinds[k].days, e.day - today);
        continue;
      }
      if (count >= MAX_KINDS) continue;
      Kind &kind = kinds[count++];
      snprintf(kind.name, sizeof kind.name, "%s", name);
      kind.days = e.day - today;
      // The look by the kind's name and the event's own words.
      Folded both = fold(name);
      both.add(' ');
      fold_into(both, e.summary);
      kind.look = look_of(both);
    }
    sort_stable(kinds, count, [](const Kind &a, const Kind &b) { return a.days < b.days; });
    return count;
  }

  std::string when_text(int32_t days) const {
    return days == 0 ? std::string(plugin_->text("today")) : tessera::days_text(days);
  }

  void paint_note(const std::string &text) {
    ui::set_text(note_, text);
    for (Slot &s : slots_) hide(s);
  }

  static void hide(Slot &s) {
    ui::set_text(s.icon, "");
    ui::set_text(s.name, "");
    ui::set_text(s.when, "");
  }

  void paint(const Kind *kinds, int count) {
    const int icon_h = ui::line_height(icon_font_);
    const int name_h = ui::line_height(across_ ? Font::BODY_LARGE : Font::TITLE);
    const int when_h = ui::line_height(Font::BODY);
    int shown;
    if (across_) {
      // As many columns as leave each at least 16 mm; the icon goes on a tile too low for it.
      shown = std::max(1, std::min(count, width_ / std::max(1, ui::mm(16))));
      const int col = width_ / shown;
      const bool above = icon_mode_ == IconMode::ABOVE;
      const int name_row = icon_mode_ == IconMode::IN_FRONT ? std::max(icon_h, name_h) : name_h;
      const int block = (above ? icon_h : 0) + name_row + when_h;
      const int top = std::max(0, (height_ - block) / 2);
      for (int i = 0; i < shown; ++i) {
        Slot &s = slots_[i];
        const int x = i * col;
        const int name_y = top + (above ? icon_h : 0);
        if (icon_mode_ == IconMode::IN_FRONT) {
          // The icon and the name as one group, centred in the column; a long name is cut, never the icon.
          const int gap = ui::px(4);
          const int room = std::max(1, col - icon_h - gap - ui::px(4));
          const int name_w = std::min(room, ui::text_width(kinds[i].name, Font::BODY_LARGE) + ui::px(2));
          const int x0 = x + std::max(0, (col - icon_h - gap - name_w) / 2);
          place(s.icon, x0, name_y + (name_row - icon_h) / 2, icon_h, icon_h);
          place(s.name, x0 + icon_h + gap, name_y + (name_row - name_h) / 2, name_w, name_h);
        } else {
          place(s.icon, x, top, col, icon_h);
          place(s.name, x + ui::px(2), name_y, col - ui::px(4), name_h);
        }
        place(s.when, x, name_y + name_row, col, when_h);
        fill(s, kinds[i], icon_mode_ != IconMode::NONE);
      }
    } else {
      // A row per kind: the icon, the name, and the days at the right.
      const int row = std::max(icon_h, name_h) + ui::px(ui::large() ? 8 : 5);
      shown = std::max(1, std::min(count, (height_ + ui::px(4)) / row));
      const int top = std::max(0, (height_ - shown * row) / 2);
      for (int i = 0; i < shown; ++i) {
        Slot &s = slots_[i];
        const std::string when = when_text(kinds[i].days);
        const int y = top + i * row;
        const int when_w = std::min(width_ / 2, ui::text_width(when, Font::BODY) + ui::px(2));
        const int icon_w = icon_h + ui::px(6);
        place(s.icon, 0, y + (row - icon_h) / 2, icon_h, icon_h);
        place(s.name, icon_w, y + (row - name_h) / 2, std::max(1, width_ - icon_w - when_w - ui::px(6)), name_h);
        place(s.when, width_ - when_w, y + (row - when_h) / 2, when_w, when_h);
        fill(s, kinds[i], true);
      }
    }
    for (int i = shown; i < MAX_KINDS; ++i) hide(slots_[i]);
  }

  void fill(Slot &s, const Kind &k, bool with_icon) {
    ui::set_text(s.icon, with_icon ? ui::icon(k.look.icon) : "");
    set_readable(s.icon, Tone::NORMAL, k.look.colour);
    ui::set_text(s.name, k.name);
    ui::set_color(s.name, theme::INK);
    ui::set_text(s.when, when_text(k.days));
    // Today and tomorrow, when the bin has to go out, in the ink of the name; later ones muted.
    ui::set_color(s.when, k.days <= 1 ? theme::INK : theme::MUTED);
  }

  static void place(lv_obj_t *obj, int x, int y, int w, int h) {
    lv_obj_set_size(obj, std::max(1, w), std::max(1, h));
    lv_obj_set_pos(obj, x, y);
  }

  WasteOverview *plugin_;
  int width_ = 0, height_ = 0;
  bool across_ = true;
  enum class IconMode { ABOVE, IN_FRONT, BESIDE, NONE };
  IconMode icon_mode_ = IconMode::BESIDE;
  Font icon_font_ = Font::ICON_SMALL;
  uint32_t now_ = 0;  // the clock of the last tick
  char calendar_[ENTITY_ID_LEN]{};
  int days_ = 35, drop_after_ = 10, tile_ = -1;
  KindWord matches_[MAX_MATCHES]{};
  int match_count_ = 0;
  Event events_[MAX_EVENTS]{};
  int event_count_ = 0;
  uint32_t asked_ = 0, asked_at_ = 0, next_ = 0;
  bool answered_ = false, failed_ = false;
  Slot slots_[MAX_KINDS];
  lv_obj_t *note_{};
};

// ---- The card: the coming collections of five weeks, one row each ----

class UpcomingCard : public tessera::Card {
 public:
  explicit UpcomingCard(WasteOverview *plugin) : plugin_(plugin), src_(plugin->card_source) {}
  ~UpcomingCard() override {
    if (plugin_->open_card_ == this) plugin_->open_card_ = nullptr;
  }

  void open(const tessera::CardContext &c) override {
    width_ = c.width;
    height_ = c.height;
    plugin_->open_card_ = this;
    // Opened without a tile of this plugin (from the settings, or a tile of another kind): the calendar it was opened
    // for, else the plugin's own, with no words and today's collection until 10 o'clock.
    if (!src_.calendar[0]) {
      snprintf(src_.calendar, sizeof src_.calendar, "%s", c.entity && *c.entity ? c.entity : plugin_->calendar());
      src_.word_count = 0;
      src_.drop_after = 10;
      src_.days = DEFAULT_DAYS;
    }
    // A row: the icon, the kind and its date under it, and how far away at the right.
    name_h_ = ui::line_height(Font::BODY_LARGE);
    body_h_ = ui::line_height(Font::BODY);
    icon_h_ = ui::line_height(Font::ICON_SMALL);
    row_h_ = name_h_ + body_h_;
    gap_ = ui::px(ui::large() ? 12 : 8);
    rows_ = std::max(1, std::min(MAX_CARD_ROWS, (height_ + gap_) / (row_h_ + gap_)));
    // How far away, measured in the screen's language ("In 32 Tagen" is longer than "In 32 days"): the widest of
    // tomorrow, two digits and today, but never more than half the card.
    int widest = ui::text_width(std::string(plugin_->text("today")), Font::BODY_LARGE);
    for (int d : {1, 2, 88}) widest = std::max(widest, ui::text_width(tessera::days_text(d), Font::BODY_LARGE));
    const int when_w = std::min(width_ / 2, widest + ui::px(8));
    const int text_x = icon_h_ + ui::px(10);
    for (int r = 0; r < rows_; ++r) {
      Row &row = row_[r];
      const int y = r * (row_h_ + gap_);
      row.icon = ui::label(c.parent, Font::ICON_SMALL, theme::MUTED);
      place(row.icon, 0, y + (row_h_ - icon_h_) / 2, icon_h_, icon_h_);
      row.name = ui::label(c.parent, Font::BODY_LARGE, theme::INK);
      place(row.name, text_x, y, width_ - text_x - when_w - ui::px(8), name_h_);
      row.date = ui::label(c.parent, Font::BODY, theme::MUTED);
      place(row.date, text_x, y + name_h_, width_ - text_x - when_w - ui::px(8), body_h_);
      row.when = ui::label(c.parent, Font::BODY_LARGE, theme::INK);
      lv_obj_set_style_text_align(row.when, LV_TEXT_ALIGN_RIGHT, 0);
      place(row.when, width_ - when_w, y + (row_h_ - name_h_) / 2, when_w, name_h_);
    }
    note_ = ui::label(c.parent, Font::BODY_LARGE, theme::MUTED);
    place(note_, 0, 0, width_, name_h_);
    ui::set_text(note_, plugin_->text("waiting"));

    JsonDocument request;
    request["ask"] = "call_service:calendar.get_events";
    request["data"]["entity_id"] = src_.calendar;
    request["data"]["duration"]["days"] = src_.days > 0 ? src_.days : DEFAULT_DAYS;
    asked_ = tessera::send(plugin_, request.as<JsonObjectConst>());
    if (!asked_) ui::set_text(note_, plugin_->text("failed"));
  }

  // The answer: {"re", "ok", "result": {"calendar.x": {"events": [{"start", "summary"}, ...]}}}.
  void answer(JsonObjectConst message) {
    if (!asked_ || (message["re"] | 0u) != asked_) return;
    asked_ = 0;
    if (!(message["ok"] | false)) {
      log_failure(message, src_.calendar);
      ui::set_text(note_, plugin_->text("failed"));
      return;
    }
    count_ = 0;
    for (JsonObjectConst e : events_of(message, src_.calendar)) {
      if (count_ >= MAX_EVENTS) break;
      Entry &en = entries_[count_];
      int8_t hour = -1;
      if (!parse_start(e["start"] | "", en.day, hour)) continue;
      snprintf(en.name, sizeof en.name, "%s", kind_name(e["summary"] | "", src_.words, src_.word_count));
      ++count_;
    }
    sort_stable(entries_, count_, [](const Entry &a, const Entry &b) { return a.day < b.day; });
    answered_ = true;
    tessera::refresh();
  }

  void on_tick(uint32_t now) override {
    now_ = now;
    if (!answered_) return;
    if (!now) return;
    const tessera::LocalTime t = tessera::local_time(now);
    const int32_t today = civil_days(t.year, static_cast<unsigned>(t.month), static_cast<unsigned>(t.day));
    int r = 0;
    for (int i = 0; i < count_ && r < rows_; ++i) {
      const Entry &en = entries_[i];
      if (en.day < today) continue;
      if (en.day == today && src_.drop_after < 24 && t.hour >= src_.drop_after) continue;
      const int32_t days = en.day - today;
      const Look look = look_of(fold(en.name));
      Row &row = row_[r++];
      ui::set_text(row.icon, ui::icon(look.icon));
      set_readable(row.icon, Tone::NORMAL, look.colour);
      ui::set_text(row.name, en.name);
      ui::set_color(row.name, theme::INK);
      ui::set_text(row.date, tessera::date_text(static_cast<uint32_t>(en.day) * 86400u + 43200u));
      ui::set_text(row.when, days == 0 ? std::string(plugin_->text("today")) : tessera::days_text(days));
      ui::set_color(row.when, days <= 1 ? theme::INK : theme::MUTED);
    }
    ui::set_text(note_, r == 0 ? plugin_->text("none") : "");
    for (; r < rows_; ++r) {
      ui::set_text(row_[r].icon, "");
      ui::set_text(row_[r].name, "");
      ui::set_text(row_[r].date, "");
      ui::set_text(row_[r].when, "");
    }
  }

  void on_theme() override {
    ui::set_color(note_, theme::MUTED);
    for (int r = 0; r < rows_; ++r) ui::set_color(row_[r].date, theme::MUTED);
    if (now_) on_tick(now_);
  }

 private:
  uint32_t now_ = 0;  // the clock of the last tick
  static constexpr int MAX_CARD_ROWS = 10;
  // As far ahead as the tile looks ("Days ahead"); 35 days when opened without a tile of this plugin.
  static constexpr int DEFAULT_DAYS = 35;
  struct Entry {
    char name[48];
    int32_t day;
  };
  struct Row {
    lv_obj_t *icon{}, *name{}, *date{}, *when{};
  };

  static void place(lv_obj_t *obj, int x, int y, int w, int h) {
    lv_obj_set_size(obj, std::max(1, w), std::max(1, h));
    lv_obj_set_pos(obj, x, y);
  }

  WasteOverview *plugin_;
  CardSource src_;
  int width_ = 0, height_ = 0, name_h_ = 0, body_h_ = 0, icon_h_ = 0, row_h_ = 0, gap_ = 0, rows_ = 0;
  uint32_t asked_ = 0;
  bool answered_ = false;
  Entry entries_[MAX_EVENTS]{};
  int count_ = 0;
  Row row_[MAX_CARD_ROWS];
  lv_obj_t *note_{};
};

// ---- The plugin ----

void WasteOverview::setup() {
  add_tile("overview", [this]() { return new OverviewTile(this); });
  add_card("upcoming", [this]() { return new UpcomingCard(this); });
  add_bar_item("next", [this]() { return bar(); });
}

void WasteOverview::on_message(JsonObjectConst message) {
  bar_answer(message);
  for (OverviewTile *tile : tiles_)
    if (tile) tile->answer(message);
  if (open_card_) open_card_->answer(message);
}

// ---- The top bar: the collection of today or tomorrow ----

void WasteOverview::bar_words(const KindWord *words, int count, int drop_after) {
  bar_word_count_ = std::min(count, MAX_MATCHES);
  for (int i = 0; i < bar_word_count_; ++i) bar_words_[i] = words[i];
  bar_drop_after_ = drop_after;
}

// Ask every hour, sooner after a failure, and once more when an answer never came; as the tile does. A question
// that could not go out at all (the clock is set before the app is there, right after a start) goes again after a
// second, so the bar does not stay empty for a minute.
void WasteOverview::on_interval(uint32_t) {
  const uint32_t now = tessera::epoch();
  if (!now || !calendar_[0]) return;
  const uint32_t age = bar_asked_at_ ? now - bar_asked_at_ : UINT32_MAX;
  const uint32_t wait = bar_unsent_ ? SEND_AGAIN : bar_failed_ ? RETRY_AFTER : ASK_EVERY;
  if (bar_asked_ ? age >= RETRY_AFTER : age >= wait) bar_ask();
}

void WasteOverview::bar_ask() {
  bar_asked_at_ = tessera::epoch();
  JsonDocument request;
  request["ask"] = "call_service:calendar.get_events";
  request["data"]["entity_id"] = calendar_;
  // Today and tomorrow, whole, also when the next question comes an hour late.
  request["data"]["duration"]["days"] = 3;
  bar_asked_ = tessera::send(this, request.as<JsonObjectConst>());
  bar_unsent_ = bar_asked_ == 0;
}

void WasteOverview::bar_answer(JsonObjectConst message) {
  if (!bar_asked_ || (message["re"] | 0u) != bar_asked_) return;
  bar_asked_ = 0;
  if (!(message["ok"] | false)) {
    log_failure(message, calendar_);
    bar_failed_ = true;
    return;
  }
  bar_failed_ = false;
  bar_answered_ = true;
  bar_count_ = 0;
  for (JsonObjectConst e : events_of(message, calendar_)) {
    if (bar_count_ >= BAR_EVENTS) break;
    BarEvent &ev = bar_events_[bar_count_];
    int8_t hour = -1;
    if (!parse_start(e["start"] | "", ev.day, hour)) continue;
    snprintf(ev.summary, sizeof ev.summary, "%s", e["summary"] | "");
    ++bar_count_;
  }
}

// "Heute: Papier" from the first moment of the day until the tile's hour, then "Morgen: Bio" for tomorrow's; nothing
// when neither day has a collection. Kinds of the same day are joined ("Morgen: Papier, Bio"), the icon is the first
// one's. Today's takes Home Assistant's amber, so the bin that has to go out now stands out.
tessera::BarItem WasteOverview::bar() const {
  tessera::BarItem item;
  const uint32_t now = tessera::epoch();
  if (!bar_answered_ || !now) return item;
  const tessera::LocalTime t = tessera::local_time(now);
  const int32_t today = civil_days(t.year, static_cast<unsigned>(t.month), static_cast<unsigned>(t.day));
  const bool today_done = bar_drop_after_ < 24 && t.hour >= bar_drop_after_;
  int32_t day = INT32_MAX;
  for (int i = 0; i < bar_count_; ++i) {
    const int32_t d = bar_events_[i].day;
    if (d < today || d > today + 1 || (d == today && today_done)) continue;
    day = std::min(day, d);
  }
  if (day == INT32_MAX) return item;
  static constexpr int MAX_NAMES = 3;
  const char *names[MAX_NAMES] = {};
  int named = 0;
  std::string what;
  for (int i = 0; i < bar_count_ && named < MAX_NAMES; ++i) {
    const BarEvent &e = bar_events_[i];
    if (e.day != day) continue;
    const char *name = kind_name(e.summary, bar_words_, bar_word_count_);
    bool seen = false;
    for (int n = 0; n < named; ++n) seen = seen || strcmp(names[n], name) == 0;
    if (seen) continue;
    if (named == 0) {
      // The look by the kind's name and the event's own words, as on the tile.
      Folded both = fold(name);
      both.add(' ');
      fold_into(both, e.summary);
      item.icon = look_of(both).icon;
    } else {
      what += ", ";
    }
    names[named++] = name;
    what += name;
  }
  item.shown = true;
  item.text = tessera::fill(text(day == today ? "bar_today" : "bar_tomorrow"), "what", what);
  item.tone = day == today ? Tone::BUSY : Tone::NORMAL;
  return item;
}

void WasteOverview::attach(OverviewTile *tile) {
  for (OverviewTile *&slot : tiles_)
    if (!slot) {
      slot = tile;
      return;
    }
}

void WasteOverview::detach(OverviewTile *tile) {
  for (OverviewTile *&slot : tiles_)
    if (slot == tile) slot = nullptr;
}

}  // namespace esphome::waste_overview
