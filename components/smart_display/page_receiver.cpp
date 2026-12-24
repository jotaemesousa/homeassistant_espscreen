// Protocol parsing: what ESP Screens sends a screen, read into the model (runtime_tiles.h declares receive()).
//
// Compiled on its own, not inline in main.cpp (firmware 0.3.3+). On Xtensa (the ESP32 and the ESP32-S3) ESP-IDF puts
// the literal pool of an object file in front of all of that file's code, and an l32r instruction reaches at most
// 256 KB back to its literal. Every header of this component lands in main.cpp, and with the 0.3.8 features its code
// grew past that range: the S3 boards failed to link with "dangerous relocation: l32r: literal target out of range",
// in this very function, and the CYD was 1.5 KB from the same error. Its own file gives it its own literal pool and
// takes some 30 KB out of main.cpp. docs/RELEASING.md tells how to recognise the limit.
//
// What is here is who reads what, and when a message may come; the readers are in receive_*.h, one function per kind of
// message. Proven by tests/test_page_delivery.py and tools/compare_glass.py, whose every tile arrives through it.
#define SD_GLOBALS_ELSEWHERE  // the globals of the headers are main.cpp's (sd_global.h)
#include "esphome/core/log.h"
#include "runtime_tiles.h"

#include <memory>

#if defined(USE_ESP32) && !defined(ESP_SCREEN_HOST)
#include <nvs.h>
#include <nvs_flash.h>
#define LAYOUT_CACHE 1
#endif

// The readers walk lists that ArduinoJson hands back from the document, and GCC 14 cannot tell such a handle apart from
// a reference into the temporary it was asked of: `for (JsonVariant v : msg["slots"].as<JsonArray>())` raises
// -Wdangling-reference. The document outlives every loop, so the warning is wrong here, and it stays on everywhere
// else.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-reference"
#define PAGE_RECEIVER
#include "receive_message.h"
#include "receive_layout.h"
#include "receive_options.h"
#include "receive_types.h"
#include "receive_tile.h"
#include "receive_events.h"
#include "receive_answers.h"
#include "receive_bench.h"
#undef PAGE_RECEIVER

namespace runtime_tiles {
// The last complete layout, kept in NVS as the messages it arrived in and played back through receive() at the start, so
// the tiles stand before Wi-Fi and Tessera answer; Tessera's begin of the same revision then changes nothing (Begin::unchanged).
// Needs PSRAM for the buffer and room in NVS; a board without either simply waits for Tessera as before.
namespace layout_cache {
#ifdef LAYOUT_CACHE
constexpr size_t MAX_BYTES = 256 * 1024, HEADROOM = 16 * 1024;
constexpr const char *NAMESPACE = "tessera", *BLOB = "layout1", *SUM = "sum1";
inline uint8_t *buffer = nullptr;
inline size_t used = 0, capacity = 0;
inline bool recording = false, replaying = false;
inline uint32_t sum(const uint8_t *data, size_t size) {
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < size; ++i) hash = (hash ^ data[i]) * 16777619u;
  return hash;
}
inline void forget() {
  if (buffer) heap_caps_free(buffer);
  buffer = nullptr;
  used = capacity = 0;
  recording = false;
}
inline bool add(const std::string &payload) {
  const size_t need = used + 4 + payload.size();
  if (need > MAX_BYTES) return false;
  if (need > capacity) {
    const size_t grown = std::min(MAX_BYTES, std::max(need, capacity ? capacity * 2 : size_t{16 * 1024}));
    auto *next = static_cast<uint8_t *>(heap_caps_realloc(buffer, grown, MALLOC_CAP_SPIRAM));
    if (!next) return false;
    buffer = next;
    capacity = grown;
  }
  const uint32_t length = payload.size();
  memcpy(buffer + used, &length, 4);
  memcpy(buffer + used + 4, payload.data(), length);
  used = need;
  return true;
}
inline void save() {
  if (!buffer || !used) return;
  const uint32_t hash = sum(buffer, used);
  nvs_handle_t handle;
  if (nvs_open(NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
  uint32_t old = 0;
  nvs_stats_t stats;
  if (nvs_get_u32(handle, SUM, &old) == ESP_OK && old == hash) {
    // Already what is stored.
  } else if (nvs_get_stats(nullptr, &stats) != ESP_OK || stats.free_entries * 32 < used * 2 + HEADROOM) {
    ESP_LOGW("layout_cache", "no room in NVS for %u B, the layout is not kept", (unsigned) used);
  } else {
    esp_err_t err = nvs_set_blob(handle, BLOB, buffer, used);
    if (err == ESP_OK) err = nvs_set_u32(handle, SUM, hash);
    if (err == ESP_OK) err = nvs_commit(handle);
    if (err == ESP_OK) ESP_LOGI("layout_cache", "layout kept in flash: %u B", (unsigned) used);
    else ESP_LOGW("layout_cache", "layout not kept: %s", esp_err_to_name(err));
  }
  nvs_close(handle);
}
inline void drop() {
  nvs_handle_t handle;
  if (nvs_open(NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
  nvs_erase_key(handle, SUM);
  nvs_commit(handle);
  nvs_close(handle);
}
// Called for every packet the screen accepted: the messages of a layout transfer are collected and kept at its commit.
inline void observe(const std::string &op, const std::string &payload, const std::string &result) {
  if (replaying) return;
  if (op == "begin") {
    forget();
    if (result == "Loading tiles") recording = add(payload);
    return;
  }
  if (!recording) return;
  if (op == "page" || op == "tile") {
    if (result != "Loading tiles" || !add(payload)) forget();
  } else if (op == "commit") {
    // The commit is kept too: without it the replay never makes the transfer active.
    if (result == "Synced" && transfer.active && add(payload)) save();
    forget();
  }
}
#else
inline void observe(const std::string &, const std::string &, const std::string &) {}
#endif
}  // namespace layout_cache

namespace receiver {

// When a message may come. Each step needs the ones before it.
enum class When : uint8_t {
  ANY,      // outside the app's session: a greeting, and what a bench sends
  SESSION,  // of the app this screen gave a session, about a revision this screen may not know yet
  LAYOUT,   // about the layout on its way here, or the one that stands
  WHOLE,    // about the layout that stands
};

struct Reader {
  const char *op;
  When when;
  bool (*read)(Message &);
};

static constexpr Reader READERS[] = {
    {"hello", When::ANY, on_hello},
#ifdef SD_MOD_CALL
    {"call_bench", When::ANY, on_call_bench},
#endif
#ifdef SWIPE_PROFILE
    {"swipe_test", When::ANY, on_swipe_test},
    {"heap_walk", When::ANY, on_heap_walk},
    {"kept_pages", When::ANY, on_kept_pages},
#endif
    // A layout.
    {"begin", When::SESSION, on_begin},
    {"appearance", When::SESSION, on_appearance},
    {"ping", When::LAYOUT, on_ping},
    {"page", When::LAYOUT, on_page},
    {"tile", When::LAYOUT, on_tile},
    {"commit", When::LAYOUT, on_commit},
    // What changes of it.
    {"state", When::WHOLE, on_tile},
    {"value", When::WHOLE, on_value},
    {"bar", When::LAYOUT, on_bar},
    {"bar_value", When::LAYOUT, on_bar_value},
#ifdef SD_MOD_SECTIONS
    {"sums", When::LAYOUT, on_sums},
#endif
#ifdef SD_MOD_VACUUM_CARD
    {"robot", When::LAYOUT, on_robot},
#endif
    // What happens in the house.
    {"call", When::WHOLE, on_call},
    {"room", When::WHOLE, on_room},
    {"contacts", When::WHOLE, on_contacts},
    {"sound", When::WHOLE, on_sound},
    {"doorbell", When::WHOLE, on_doorbell},
    {"alert", When::WHOLE, on_alert},
    {"saver", When::WHOLE, on_saver},
#ifdef SD_MOD_SAVER_MENU
    {"saver_menu", When::WHOLE, on_saver_menu},
#endif
    // Answers to what the screen asked.
    {"camera", When::WHOLE, on_camera},
    {"history", When::WHOLE, on_history},
    {"options", When::WHOLE, on_options},
    {"browse", When::WHOLE, on_browse},
    {"calendar_event", When::WHOLE, on_calendar_event},
#ifdef SD_MOD_ENERGY_HISTORY
    {"energy", When::WHOLE, on_energy},
#endif
#if defined(USE_SD_CARD) && defined(SCREEN_PICTURES)
    {"storage", When::WHOLE, on_storage},
#endif
    {"plugin", When::WHOLE, on_plugin},
};

static const Reader *reader_of(const std::string &op) {
  for (const Reader &reader : READERS)
    if (op == reader.op) return &reader;
  return nullptr;
}

// A message of another version of the protocol: the screen says so, on its glass as well, until one it reads comes.
static bool other_version(Message &msg) {
  const auto problem = is_one(msg["v"]) ? ProtocolProblem::old_addon : ProtocolProblem::unsupported;
  if (protocol_problem != problem) {
    protocol_problem = problem;
    cancel_layout_input(false);
    refresh_all(redraw_log::Why::protocol_problem);
  }
  return msg.refuse(problem == ProtocolProblem::old_addon ? "Configuration problem. Update add-on."
                                                          : "Error: protocol version");
}

// The message's place in the app's session, and what it was: kept once its reader took it, so the same message sent
// again is answered and not done twice.
struct Packet {
  uint32_t hash = 0;
  uint32_t sequence = 0;
  bool sequenced = false;
};

static bool read(Message &msg, Packet &packet) {
  if (msg["v"].as<int>() != page_protocol::VERSION) return other_version(msg);
  const Reader *reader = reader_of(msg.op);
  const When when = reader ? reader->when : When::WHOLE;
  if (when == When::ANY) return reader->read(msg);

  uint64_t session;
  if (!page_protocol::key(string(msg["session"]), session) || !page_protocol::key(string(msg["rev"]), msg.revision) ||
      !msg["seq"].is<unsigned>())
    return false;
  packet.sequence = msg["seq"].as<unsigned>();
  const auto known = transfer.packet(session, packet.sequence, packet.hash);
  if (known == page_protocol::Packet::reject) return msg.refuse("Error: obsolete message");
  if (known == page_protocol::Packet::duplicate)
    return msg.answer(transfer.whole(model.ready()) ? "Synced" : "Loading tiles");
  packet.sequenced = true;

  if (when >= When::LAYOUT && !transfer.matches(msg.revision)) return msg.refuse("Resend needed");
  if (when >= When::WHOLE && !transfer.active) return msg.refuse("Resend needed");
  return reader && reader->read(msg);
}

}  // namespace receiver

std::string receive(const std::string &payload) {
  reply_memory = false;
  if (!enabled) return "Use the Easy Setup profile";
  if (payload.size() > 4096) return "Error: message too large";
  receiver::Message msg;
  receiver::Packet packet;
  Fingerprint hash;
  hash.add(payload);
  packet.hash = hash.value;
  const bool accepted = esphome::json::parse_json(payload, [&](JsonObject root) -> bool {
    msg.root = root;
    msg.op = receiver::string(root["op"]);
    reply_memory = msg.op == "hello" || msg.op == "ping";
    return receiver::read(msg, packet);
  });
  if (accepted && packet.sequenced) {
    transfer.accepted(packet.sequence, packet.hash);
    layout_cache::observe(msg.op, payload, msg.result);
  }
  return msg.result;
}
#pragma GCC diagnostic pop

// At the start: the layout kept at the last commit goes through receive() as if Tessera sent it, under the session it
// came in. Anything that does not apply leaves the screen as if nothing was kept, and the kept copy is dropped.
void restore_layout() {
#ifdef LAYOUT_CACHE
  if (!enabled || model.configured || transfer.granted) return;
  nvs_handle_t handle;
  if (nvs_open(layout_cache::NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return;
  size_t size = 0;
  uint32_t want = 0;
  uint8_t *data = nullptr;
  if (nvs_get_u32(handle, layout_cache::SUM, &want) == ESP_OK &&
      nvs_get_blob(handle, layout_cache::BLOB, nullptr, &size) == ESP_OK && size > 4 && size <= layout_cache::MAX_BYTES)
    data = static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM));
  if (data && nvs_get_blob(handle, layout_cache::BLOB, data, &size) != ESP_OK) { heap_caps_free(data); data = nullptr; }
  nvs_close(handle);
  if (!data) return;
  size_t at = 0, count = 0;
  bool ok = layout_cache::sum(data, size) == want;
  uint32_t length = 0;
  uint64_t lease = 0;
  if (ok) {
    memcpy(&length, data, 4);
    ok = length > 0 && 4 + length <= size &&
         esphome::json::parse_json(std::string(reinterpret_cast<const char *>(data) + 4, length),
                                   [&](JsonObject root) -> bool { return page_protocol::key(receiver::string(root["session"]), lease); });
  }
  if (ok) {
    transfer = page_protocol::Transfer{};
    transfer.grant(1, lease);
    layout_cache::replaying = true;
    while (ok && at + 4 <= size) {
      memcpy(&length, data + at, 4);
      at += 4;
      if (length == 0 || at + length > size) { ok = false; break; }
      const std::string result = receive(std::string(reinterpret_cast<const char *>(data) + at, length));
      at += length;
      ++count;
      ok = result == "Loading tiles" || (at == size && result == "Synced");
    }
    layout_cache::replaying = false;
    ok = ok && at == size && model.configured && transfer.active;
  }
  heap_caps_free(data);
  if (!ok) {
    ESP_LOGW("layout_cache", "the kept layout does not apply (%u messages), dropped", (unsigned) count);
    if (transfer.granted) { abandon_layout(); transfer = page_protocol::Transfer{}; }
    layout_cache::drop();
    return;
  }
  // Nothing has been heard from Tessera yet.
  last_received = 0;
  ESP_LOGI("layout_cache", "layout from flash: %u messages", (unsigned) count);
#endif
}

void storage_boot() {
#if defined(USE_SD_CARD) && defined(SCREEN_PICTURES)
  storage_link::report = [](const char *state, uint32_t n) {
    library_event("esphome.screen_storage", {{"state", state}, {"n", std::to_string(n)}});
  };
#endif
}
}  // namespace runtime_tiles
