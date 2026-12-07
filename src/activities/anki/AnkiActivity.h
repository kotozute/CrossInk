#pragma once

#include <Xtc.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"

// Fork feature (AnkInk): reviews flashcards served by the AnkInk phone app. Opened from the
// Home "Anki" row (shown once /.anki/config.json exists). A batch is a 1-bit XTC titled
// "AnkInk <id>" at /.anki/batch.xtc; card i's front is page 2i and its back page 2i+1.
// ReaderActivity also routes that file here, which is how waking from sleep comes back.
//
// Opening it syncs: join saved Wi-Fi (home or the phone's hotspot), POST /.anki/log.jsonl to
// the phone, GET the next batch. Waking from sleep skips the sync. Reviewing is offline. Each
// answer is appended to the log, and the review queue is rebuilt from the log, so no other
// state is kept. Config: {"token": "...", "home": "<phone's home-Wi-Fi IP>"}.
// The title can carry one kind letter per card after the id ("AnkInk <id> nnlr...": new,
// learning, review); the top line then counts what's left of each. Buttons on a front: Back =
// Home, Next or a side button = show the back. On a back: Back/Confirm/Left/Right =
// Again/Hard/Good/Easy, side buttons Again/Good. Home first sends unsent answers (no batch download).
// The phone's default margins leave room for the counts (top) and button hints (bottom).
class AnkiActivity final : public Activity {
 public:
  static constexpr const char* CONFIG_PATH = "/.anki/config.json";
  static constexpr const char* BATCH_PATH = "/.anki/batch.xtc";

  AnkiActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Xtc> xtc = nullptr);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state == State::Connecting || state == State::Syncing; }
  // A reader to the sleep/wake logic, so waking reopens the cards (without syncing).
  bool isReaderActivity() const override { return true; }
  std::string getCurrentBookPath() const override { return xtc ? BATCH_PATH : ""; }

  static bool isAnkiBatch(const Xtc& xtc);

 private:
  enum class State { Connecting, Syncing, Front, Back, Done, Message, Prompt };

  std::unique_ptr<Xtc> xtc;     // null until a batch exists
  std::string batchId;          // from the title
  std::string kinds;            // per card: 'n' new, 'l' learning, 'r' review; empty if untagged
  std::vector<uint16_t> queue;  // card indexes still to answer; Again moves a card to the end
  uint32_t answers = 0;         // log lines for this batch so far (k of the next one is answers + 1)
  State state = State::Front;
  std::string message, detail;
  unsigned long shownAtMs = 0;
  int pagesUntilFullRefresh = 0;
  bool usedWifi = false;
  bool homeAfterSync = false;  // Home was pressed with unsent answers: send them, then go home

  bool openBatch();
  void startSync();
  void runSync();
  void loadBatchState();
  void answer(uint8_t ease);
  void promptSync();
  void goHome();
  void drawCounts();
  void showNextCard();
  void showMessage(const std::string& title, const std::string& text);
  void drawPage(uint32_t page);
};
