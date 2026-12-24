#pragma once
#include <cstdio>
#include "esphome/core/component.h"
#include "esphome/components/smart_display/plugin_api.h"

namespace esphome::waste_overview {

class OverviewTile;
class UpcomingCard;

// Room for a whole entity id: Home Assistant allows up to 255 characters, and calendars of Waste Collection Schedule
// are often longer than 63 (calendar.waste_collection_schedule_<the service's name>).
static constexpr size_t ENTITY_ID_LEN = 256;

// A word of the inspector that renames and groups kinds (Rest: Restmüll): the word folded for comparing, and the name.
struct KindWord {
  char word[48];
  char label[48];
};

// What the card opened from a tile needs of that tile: its calendar, its words, from which hour today's collection
// makes way and how many days ahead it looks.
struct CardSource {
  char calendar[ENTITY_ID_LEN];
  KindWord words[5];
  int word_count;
  int drop_after;
  int days;
};

// A collection of today or tomorrow, as the top bar keeps it.
struct BarEvent {
  char summary[48];
  int32_t day;
};

// The plugin: a tile type ("overview"), a card with the coming collections ("upcoming") and a top bar item ("next")
// with the collection of today or tomorrow. The app's answers to the questions reach the plugin (on_message), which
// hands them to every tile on the glass, the open card and the top bar; each keeps only its own.
class WasteOverview : public Component, public tessera::Plugin {
 public:
  void setup() override;
  float get_setup_priority() const override { return setup_priority::DATA; }
  void on_message(JsonObjectConst message) override;
  void on_interval(uint32_t now_ms) override;

  void set_calendar(const char *entity) { snprintf(calendar_, sizeof calendar_, "%s", entity ? entity : ""); }
  const char *calendar() const { return calendar_; }

  void attach(OverviewTile *tile);
  void detach(OverviewTile *tile);

  // A tile hands the top bar its words and from which hour today's collection makes way: the bar has no options of
  // its own, so it names the kinds as the tile made last does.
  void bar_words(const KindWord *words, int count, int drop_after);
  // The calendar's next event changed: the top bar asks again at its next interval.
  void bar_ask_soon() { bar_asked_at_ = 0; }

  CardSource card_source{};            // set by the tile that opens the card
  UpcomingCard *open_card_ = nullptr;  // the card that is open, to hand it its answer

 protected:
  static constexpr int MAX_TILES = 8;
  static constexpr int BAR_EVENTS = 8;
  OverviewTile *tiles_[MAX_TILES]{};
  char calendar_[ENTITY_ID_LEN]{};

  // The top bar asks the plugin's calendar itself, so it shows on pages without a tile too.
  tessera::BarItem bar() const;
  void bar_ask();
  void bar_answer(JsonObjectConst message);
  BarEvent bar_events_[BAR_EVENTS]{};
  int bar_count_ = 0;
  KindWord bar_words_[5]{};
  int bar_word_count_ = 0, bar_drop_after_ = 10;
  uint32_t bar_asked_ = 0, bar_asked_at_ = 0;
  bool bar_answered_ = false, bar_failed_ = false, bar_unsent_ = false;
};

}  // namespace esphome::waste_overview
