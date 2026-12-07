#include "AnkiActivity.h"

#include <ArduinoJson.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/ReaderUtils.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/PluginHttp.h"

namespace {
constexpr const char* DIR = "/.anki";
constexpr const char* LOG_PATH = "/.anki/log.jsonl";
constexpr const char* PART_PATH = "/.anki/batch.part";
constexpr const char* OLD_PATH = "/.anki/batch.old";
constexpr const char* TITLE_PREFIX = "AnkInk ";
constexpr const char* PORT = "8766";
constexpr unsigned long FRONT_BACK_GUARD_MS = 600;
constexpr size_t MAX_LOG = 64 * 1024;
constexpr size_t MAX_BATCH = 16 * 1024 * 1024;
// A dozing phone can take seconds to answer the first packet (3 s missed it on 2026-12-07).
constexpr uint32_t PING_TIMEOUT_MS = 8000;
// The phone renders cards it hasn't cached before replying: ~1.2 s each, so up to ~2 min at 100.
constexpr uint32_t BATCH_TIMEOUT_MS = 300000;
constexpr int ROW_BYTES = 480 / 8;
constexpr int PAGE_H = 800;

void wifiOff() {
  WiFi.disconnect(false);
  WiFi.mode(WIFI_OFF);
}
}  // namespace

AnkiActivity::AnkiActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Xtc> xtc)
    : Activity("Anki", renderer, mappedInput), xtc(std::move(xtc)) {}

bool AnkiActivity::isAnkiBatch(const Xtc& x) {
  return x.getPath() == BATCH_PATH && x.getBitDepth() == 1 && x.getTitle().rfind(TITLE_PREFIX, 0) == 0;
}

bool AnkiActivity::openBatch() {
  auto next = makeUniqueNoThrow<Xtc>(BATCH_PATH, "/.crosspoint");
  if (next && next->load() && isAnkiBatch(*next)) {
    xtc = std::move(next);
  } else {
    xtc.reset();
  }
  loadBatchState();
  return xtc != nullptr;
}

void AnkiActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Portrait);
  // Waking from sleep reopens the open "book" with readerActivityLoadCount raised (main.cpp's
  // crash guard); only a deliberate open syncs.
  const bool wokeFromSleep = APP_STATE.readerActivityLoadCount > 0;
  APP_STATE.readerActivityLoadCount = 0;
  if (xtc)
    loadBatchState();
  else if (Storage.exists(BATCH_PATH))
    openBatch();
  APP_STATE.openEpubPath = xtc ? BATCH_PATH : "";
  APP_STATE.saveToFile();
  if (wokeFromSleep && xtc)
    showNextCard();
  else
    startSync();
}

void AnkiActivity::onExit() {
  Activity::onExit();
  if (usedWifi) {
#ifndef SIMULATOR
    // Same as the network catalogs: clear Wi-Fi heap fragmentation before normal reading.
    silentRestart();
#endif
  }
}

// ------------------------------------------------------------------ queue and answers

void AnkiActivity::loadBatchState() {
  queue.clear();
  answers = 0;
  kinds.clear();
  if (!xtc) return;
  const std::string rest = xtc->getTitle().substr(strlen(TITLE_PREFIX));  // "<id>" or "<id> <kinds>"
  const size_t space = rest.find(' ');
  batchId = rest.substr(0, space);
  const uint32_t cards = xtc->getPageCount() / 2;
  if (space != std::string::npos && rest.size() - space - 1 == cards) kinds = rest.substr(space + 1);
  for (uint32_t i = 0; i < cards; i++) queue.push_back(static_cast<uint16_t>(i));
  std::string log;
  if (!Storage.exists(LOG_PATH) || !Storage.readFileToString("ANKI", LOG_PATH, MAX_LOG, log)) return;
  // Replay this batch's answers: the queue's front is always the card answered next.
  size_t start = 0;
  while (start < log.size()) {
    size_t end = log.find('\n', start);
    if (end == std::string::npos) end = log.size();
    const std::string line = log.substr(start, end - start);
    start = end + 1;
    char id[32] = {};
    unsigned k = 0, i = 0, ease = 0;
    if (sscanf(line.c_str(), "{\"batch\":\"%31[^\"]\",\"k\":%u,\"i\":%u,\"ease\":%u", id, &k, &i, &ease) != 4 ||
        batchId != id)
      continue;
    answers++;
    const auto it = std::find(queue.begin(), queue.end(), static_cast<uint16_t>(i));
    if (it == queue.end()) continue;
    queue.erase(it);
    if (ease == 1) {
      queue.push_back(static_cast<uint16_t>(i));
      if (i < kinds.size()) kinds[i] = 'l';  // Again puts a card into (re)learning
    }
  }
}

void AnkiActivity::answer(const uint8_t ease) {
  if (queue.empty()) return;
  const uint16_t card = queue.front();
  char line[112];
  const int len = snprintf(line, sizeof(line), "{\"batch\":\"%s\",\"k\":%lu,\"i\":%u,\"ease\":%u,\"ms\":%lu}\n",
                           batchId.c_str(), static_cast<unsigned long>(answers + 1), card, ease,
                           static_cast<unsigned long>(millis() - shownAtMs));
  Storage.ensureDirectoryExists(DIR);
  HalFile file = Storage.open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND);
  const bool ok = file && file.write(line, len) == static_cast<size_t>(len);
  if (file) file.close();
  if (!ok) {
    showMessage("Couldn't save the answer", "The SD card write failed.");
    return;
  }
  answers++;
  queue.erase(queue.begin());
  if (ease == 1) {
    queue.push_back(card);
    if (card < kinds.size()) kinds[card] = 'l';
  }
  if (queue.empty())
    promptSync();
  else
    showNextCard();
}

void AnkiActivity::promptSync() {
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(
      renderer, mappedInput, "All cards answered", "Sync now to send your answers and get more cards?");
  if (!dialog) {
    showNextCard();
    return;
  }
  dialog->setOptionLabels(std::string("Later"), std::string("Sync"));
  state = State::Prompt;
  startActivityForResult(std::move(dialog), [this](const ActivityResult& result) {
    RenderLock lock;
    if (result.isCancelled) {
      showNextCard();
    } else {
      state = State::Syncing;  // loop() starts it once the dialog is gone
      message = "Syncing";
      detail = "Connecting";
      requestUpdate();
    }
  });
}

void AnkiActivity::goHome() {
  // Unsent answers go to the phone first; offline or on failure it still goes home, and the
  // answers stay in the log for the next sync.
  if (Storage.exists(LOG_PATH)) {
    HalFile log = Storage.open(LOG_PATH);
    const bool pending = log && log.fileSize() > 0;
    if (log) log.close();
    if (pending) {
      homeAfterSync = true;
      startSync();
      return;
    }
  }
  onGoHome();
}

void AnkiActivity::showNextCard() {
  if (homeAfterSync) {  // every sync outcome ends here or in showMessage
    onGoHome();
    return;
  }
  if (queue.empty()) {
    state = State::Done;
    message = xtc ? "All cards answered" : "No cards yet";
    detail = "Sync to send your answers and get the next cards from the AnkInk app.";
  } else {
    state = State::Front;
    shownAtMs = millis();
  }
  requestUpdate();
}

void AnkiActivity::showMessage(const std::string& title, const std::string& text) {
  if (homeAfterSync) {
    onGoHome();
    return;
  }
  state = State::Message;
  message = title;
  detail = text;
  requestUpdate();
}

// ------------------------------------------------------------------ sync

void AnkiActivity::startSync() {
  usedWifi = true;
  message = "Syncing";
  detail = "Connecting";
  if (WiFi.status() == WL_CONNECTED) {
    state = State::Syncing;
    requestUpdate();
    return;
  }
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    showMessage("Out of memory", "Couldn't open the Wi-Fi screen.");
    return;
  }
  state = State::Connecting;
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    RenderLock lock;
    if (result.isCancelled) {
      wifiOff();
      showNextCard();  // offline: review what's on the card
    } else {
      state = State::Syncing;
      requestUpdate();
    }
  });
}

void AnkiActivity::runSync() {
  // The dialog's Sync choice lands here without Wi-Fi; join it first.
  if (WiFi.status() != WL_CONNECTED) {
    startSync();
    return;
  }
  auto fail = [this](const std::string& title, const std::string& why) {
    wifiOff();
    showMessage(title, why);
  };
  auto progress = [this](const char* text) {
    message = "Syncing";
    detail = text;
    requestUpdateAndWait();
  };

  std::string json;
  JsonDocument config;
  if (!Storage.readFileToString("ANKI", CONFIG_PATH, 2048, json) || deserializeJson(config, json)) {
    fail("No AnkInk config", "Copy the config line from the AnkInk app to /.anki/config.json.");
    return;
  }
  const std::string token = config["token"] | "";
  const std::string home = config["home"] | "";
  const pluginhttp::Headers auth{{"Authorization", "Bearer " + token}};

  // On the phone's hotspot the phone is the gateway; at home use its saved address. Two
  // rounds, since a dozing phone can miss the first.
  progress("Looking for the phone");
  std::vector<std::string> hosts{WiFi.gatewayIP().toString().c_str()};
  if (!home.empty() && home != hosts[0]) hosts.push_back(home);
  std::string base;
  for (int round = 0; round < 2 && base.empty(); round++) {
    for (const auto& host : hosts) {
      String out;
      const std::string url = "http://" + host + ":" + PORT;
      const int code = pluginhttp::request(nullptr, url + "/ping", "GET", "", auth, out, 64, nullptr, nullptr,
                                           PING_TIMEOUT_MS);
      if (code == 401) {
        fail("Wrong token", "The token in /.anki/config.json doesn't match the AnkInk app.");
        return;
      }
      if (code == 200) {
        base = url;
        break;
      }
    }
  }
  if (base.empty()) {
    std::string tried;
    for (const auto& h : hosts) tried += (tried.empty() ? "" : ", ") + h;
    fail("Phone not found", "Is the AnkInk server on? Tried " + tried + ".");
    return;
  }

  std::string log;
  if (Storage.exists(LOG_PATH) && Storage.readFileToString("ANKI", LOG_PATH, MAX_LOG, log) && !log.empty()) {
    progress("Sending answers");
    pluginhttp::Headers headers = auth;
    headers.emplace_back("Content-Type", "application/x-ndjson");
    String out;
    const int code = pluginhttp::request(nullptr, base + "/log", "POST", log, headers, out, 512);
    if (code != 200) {
      fail("Couldn't send answers", "HTTP " + std::to_string(code) + ". They stay saved for the next sync.");
      return;
    }
    LOG_INF("ANKI", "Answers sent: %s", out.c_str());
  }
  if (homeAfterSync) {  // leaving: the answers are what matters; the next open gets new cards
    wifiOff();
    onGoHome();
    return;
  }

  progress("Getting cards");
  Storage.remove(PART_PATH);
  const int code = pluginhttp::requestToFile(nullptr, base + "/batch", "GET", "", auth, PART_PATH, MAX_BATCH,
                                             nullptr, BATCH_TIMEOUT_MS);
  wifiOff();
  if (code == 204) {
    // Nothing due. Keep the old batch and its log, so it still opens as "all answered";
    // the phone skips answers it already applied.
    queue.clear();
    showMessage("Nothing due", "All caught up. Come back later.");
    return;
  }
  if (code != 200) {
    Storage.remove(PART_PATH);
    showMessage("Couldn't get cards", "HTTP " + std::to_string(code) + ". Your saved cards are still here.");
    return;
  }

  // Swap the new batch in, keeping the old one until the new one is in place.
  xtc.reset();
  Storage.remove(OLD_PATH);
  const bool hadOld = Storage.exists(BATCH_PATH);
  const bool swapped =
      (!hadOld || Storage.rename(BATCH_PATH, OLD_PATH)) && Storage.rename(PART_PATH, BATCH_PATH);
  if (!swapped && hadOld && !Storage.exists(BATCH_PATH)) Storage.rename(OLD_PATH, BATCH_PATH);
  if (!openBatch()) {
    LOG_ERR("ANKI", "New batch failed to open (swapped=%d)", swapped);
    showMessage("Couldn't open the cards", "The downloaded batch didn't open.");
    return;
  }
  if (swapped) {
    Storage.remove(OLD_PATH);
    Storage.remove(LOG_PATH);  // its answers are on the phone now
    xtc->clearCache();         // the thumbnail belongs to the old batch
    loadBatchState();
  }
  APP_STATE.openEpubPath = BATCH_PATH;
  APP_STATE.saveToFile();
  showNextCard();
}

// ------------------------------------------------------------------ input and drawing

void AnkiActivity::loop() {
  using B = MappedInputManager::Button;
  if (state == State::Syncing) {
    runSync();
    return;
  }
  if (state == State::Connecting || state == State::Prompt) return;

  const bool back = mappedInput.wasReleased(B::Back), confirm = mappedInput.wasReleased(B::Confirm),
             left = mappedInput.wasReleased(B::Left), right = mappedInput.wasReleased(B::Right),
             sideBack = mappedInput.wasReleased(B::PageBack), sideNext = mappedInput.wasReleased(B::PageForward);
  switch (state) {
    case State::Front:
      // Back right after answering Again (also Back) would be a double press: ignore it briefly.
      if (back && millis() - shownAtMs >= FRONT_BACK_GUARD_MS) {
        goHome();
      } else if (right || sideBack || sideNext) {
        state = State::Back;
        requestUpdate();
      }
      break;
    case State::Back:
      if (back || sideBack)
        answer(1);
      else if (confirm)
        answer(2);
      else if (left || sideNext)
        answer(3);
      else if (right)
        answer(4);
      break;
    case State::Done:
      if (confirm)
        startSync();
      else if (back)
        goHome();
      break;
    case State::Message:
      if (confirm)
        startSync();
      else if (back && queue.empty())
        onGoHome();
      else if (back)
        showNextCard();  // review the saved cards offline
      break;
    default:
      break;
  }
}

void AnkiActivity::drawPage(const uint32_t page) {
  renderer.clearScreen();
  // Streamed in 4 KB chunks: no 48 KB page buffer, which a Wi-Fi-fragmented heap may not have.
  const auto error = xtc->loadPageStreaming(
      page,
      [&](const uint8_t* data, const size_t size, const size_t offset) {
        for (size_t i = 0; i < size; i++) {
          const uint8_t b = data[i];
          if (b == 0xFF) continue;  // all white
          const size_t pos = offset + i;
          const int y = static_cast<int>(pos / ROW_BYTES);
          if (y >= PAGE_H) return;
          const int x = static_cast<int>(pos % ROW_BYTES) * 8;
          for (int bit = 0; bit < 8; bit++) {
            if (!(b & (0x80 >> bit))) renderer.drawPixel(x + bit, y, true);  // XTG: 0 = black
          }
        }
      },
      4096);
  if (error != xtc::XtcError::OK) {
    LOG_ERR("ANKI", "Page %lu failed: %s", static_cast<unsigned long>(page), xtc::errorToString(error));
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, 300, "Couldn't read this card", true, EpdFontFamily::BOLD);
  }
  const auto labels = (page % 2 == 0) ? mappedInput.mapLabels(mappedInput.withBackArrow("Home"), "", "", "Show")
                                      : mappedInput.mapLabels("Again", "Hard", "Good", "Easy");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  drawCounts();
  ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
}

// One line at the top, where the reader's status bar goes: "New 3  Learning 1  Review 20",
// with the current card's kind in bold (Anki marks it with color; the X4 has none).
void AnkiActivity::drawCounts() {
  if (kinds.empty() || queue.empty()) return;
  int counts[3] = {0, 0, 0};  // new, learning, review
  for (const uint16_t i : queue) {
    const char k = kinds[i];
    counts[k == 'n' ? 0 : k == 'l' ? 1 : 2]++;
  }
  const char current = kinds[queue.front()];
  const char* names[3] = {"New", "Learning", "Review"};
  const char letters[3] = {'n', 'l', 'r'};
  char parts[3][24];
  int total = 0;
  constexpr int GAP = 24;
  for (int i = 0; i < 3; i++) {
    snprintf(parts[i], sizeof(parts[i]), "%s %d", names[i], counts[i]);
    total += renderer.getTextWidth(UI_10_FONT_ID, parts[i], current == letters[i] ? EpdFontFamily::BOLD
                                                                                  : EpdFontFamily::REGULAR);
  }
  int x = (renderer.getScreenWidth() - total - 2 * GAP) / 2;
  const int y = UITheme::getTopStatusBarY(renderer);
  for (int i = 0; i < 3; i++) {
    const auto style = current == letters[i] ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
    renderer.drawText(UI_10_FONT_ID, x, y, parts[i], true, style);
    x += renderer.getTextWidth(UI_10_FONT_ID, parts[i], style) + GAP;
  }
}

void AnkiActivity::render(RenderLock&&) {
  if (state == State::Front || state == State::Back) {
    if (xtc && !queue.empty()) drawPage(queue.front() * 2u + (state == State::Back ? 1u : 0u));
    return;
  }
  if (state == State::Connecting || state == State::Prompt) return;  // the child screen draws itself

  // Same layout as AlertActivity: header, wrapped body, button hints.
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int x = safe.x + metrics.contentSidePadding;
  const int contentWidth = safe.width - 2 * metrics.contentSidePadding;
  const auto lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const Rect header = UITheme::getHeaderRect(renderer, metrics.headerHeight);
  GUI.drawHeader(renderer, header, message.c_str());
  int y = header.y + header.height + metrics.verticalSpacing;
  std::string body = detail;
  if (state != State::Syncing && !queue.empty()) {
    body += "\n\n" + std::to_string(queue.size()) + (queue.size() == 1 ? " card" : " cards") + " left to review.";
  }
  size_t start = 0;
  while (start <= body.size()) {  // paragraphs, each wrapped
    size_t end = body.find('\n', start);
    if (end == std::string::npos) end = body.size();
    const std::string para = body.substr(start, end - start);
    start = end + 1;
    if (para.empty()) {
      y += lineHeight / 2;
      continue;
    }
    for (const auto& line : renderer.wrappedText(UI_10_FONT_ID, para.c_str(), contentWidth, 6)) {
      renderer.drawText(UI_10_FONT_ID, x, y, line.c_str());
      y += lineHeight;
    }
  }
  if (state == State::Done) {
    const auto labels = mappedInput.mapLabels(mappedInput.withBackArrow("Home"), "Sync", "", "");  // Home syncs too
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else if (state == State::Message) {
    const auto labels =
        mappedInput.mapLabels(mappedInput.withBackArrow(queue.empty() ? "Home" : "Cards"), "Retry", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
