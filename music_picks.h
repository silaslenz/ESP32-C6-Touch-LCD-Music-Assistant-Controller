#pragma once

#include <ArduinoJson.h>
#include <esp_http_client.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstring>
#include <string>
#include <utility>

namespace music_picks {

static constexpr size_t MAX_PICKS = 6;
static constexpr size_t MAX_PODCASTS = 6;

struct Pick {
  std::string name;
  std::string uri;
  std::string type;
  std::string image;
};

inline std::string recommendations_payload() {
  return "{\"message_id\":\"1\",\"command\":\"music/recommendations\",\"args\":{}}";
}

inline std::string items_payload(const std::string &provider, const std::string &item_id) {
  JsonDocument doc;
  doc["message_id"] = "1";
  doc["command"] = "music/recommendations/items";
  doc["args"]["provider"] = provider;
  doc["args"]["item_id"] = item_id;
  std::string payload;
  serializeJson(doc, payload);
  return payload;
}

inline std::string image_proxy_url(JsonObjectConst item, const std::string &api_base) {
  auto from_image = [&](JsonObjectConst img) -> std::string {
    const char *proxy_id = img["proxy_id"] | "";
    if (*proxy_id == '\0') {
      return "";
    }
    return api_base + "/imageproxy/" + proxy_id + "?size=80&fmt=jpeg";
  };
  JsonVariantConst top = item["image"];
  if (top.is<JsonObjectConst>()) {
    std::string url = from_image(top.as<JsonObjectConst>());
    if (!url.empty()) {
      return url;
    }
  }
  JsonVariantConst meta = item["metadata"];
  if (meta.is<JsonObjectConst>()) {
    JsonArrayConst images = meta["images"];
    for (JsonObjectConst img : images) {
      std::string url = from_image(img);
      if (!url.empty()) {
        return url;
      }
    }
  }
  return "";
}

class HttpJsonReader {
 public:
  HttpJsonReader(esp_http_client_handle_t client, size_t max_items, size_t max_bytes)
      : client_(client), max_items_(max_items), max_bytes_(max_bytes) {}

  int read() {
    if (done_) {
      return -1;
    }
    if (pending_close_) {
      pending_close_ = false;
      done_ = true;
      return ']';
    }
    while (true) {
      if (buf_pos_ >= buf_len_) {
        buf_len_ = esp_http_client_read(client_, buf_, sizeof(buf_));
        buf_pos_ = 0;
        if (buf_len_ <= 0) {
          done_ = true;
          return -1;
        }
      }
      char c = buf_[buf_pos_++];
      total_++;
      if (total_ > max_bytes_) {
        failed_ = true;
        done_ = true;
        return -1;
      }
      if (max_items_ == 0) {
        return static_cast<unsigned char>(c);
      }
      if (!started_) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
          continue;
        }
        if (c != '[') {
          failed_ = true;
          done_ = true;
          return -1;
        }
        started_ = true;
        depth_ = 1;
        return c;
      }
      if (in_string_) {
        if (escape_) {
          escape_ = false;
        } else if (c == '\\') {
          escape_ = true;
        } else if (c == '"') {
          in_string_ = false;
        }
        return static_cast<unsigned char>(c);
      }
      if (c == '"') {
        in_string_ = true;
        return static_cast<unsigned char>(c);
      }
      if (c == '{' || c == '[') {
        depth_++;
        return static_cast<unsigned char>(c);
      }
      if (c == '}' || c == ']') {
        depth_--;
        if (depth_ == 0) {
          done_ = true;
          return static_cast<unsigned char>(c);
        }
        if (c == '}' && depth_ == 1) {
          items_++;
          if (items_ >= max_items_) {
            pending_close_ = true;
          }
        }
        return static_cast<unsigned char>(c);
      }
      return static_cast<unsigned char>(c);
    }
  }

  bool failed() const { return failed_; }

 private:
  esp_http_client_handle_t client_;
  size_t max_items_;
  size_t max_bytes_;
  char buf_[512];
  int buf_len_ = 0;
  int buf_pos_ = 0;
  size_t total_ = 0;
  int depth_ = 0;
  size_t items_ = 0;
  bool started_ = false;
  bool in_string_ = false;
  bool escape_ = false;
  bool done_ = false;
  bool pending_close_ = false;
  bool failed_ = false;
};

inline bool fetch_json_doc(const char *url, const char *token, const std::string &payload,
                           size_t limit, JsonDocument &doc) {
  esp_http_client_config_t config = {};
  config.url = url;
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 2000;
  config.buffer_size = 2048;
  config.buffer_size_tx = 512;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    return false;
  }
  std::string auth = std::string("Bearer ") + token;
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  if (esp_http_client_open(client, static_cast<int>(payload.size())) != ESP_OK ||
      esp_http_client_write(client, payload.data(), static_cast<int>(payload.size())) !=
          static_cast<int>(payload.size())) {
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return false;
  }
  esp_http_client_fetch_headers(client);
  const int status = esp_http_client_get_status_code(client);
  if (status < 200 || status >= 300) {
    ESP_LOGW("music_picks", "HTTP %d", status);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return false;
  }
  HttpJsonReader reader(client, limit, 32768);
  DeserializationError err = deserializeJson(doc, reader);
  esp_http_client_close(client);
  esp_http_client_cleanup(client);
  if (reader.failed() || err) {
    ESP_LOGW("music_picks", "JSON parse failed: %s", err.c_str());
    return false;
  }
  return true;
}

inline bool fill_row(const char *url, const char *token, const std::string &api_base,
                     const std::string &provider, const std::string &item_id,
                     size_t limit, Pick out[MAX_PICKS]) {
  JsonDocument doc;
  if (!fetch_json_doc(url, token, items_payload(provider, item_id), limit, doc)) {
    return false;
  }
  size_t n = 0;
  for (JsonObject item : doc.as<JsonArray>()) {
    const char *name = item["name"] | "";
    const char *uri = item["uri"] | "";
    const char *type = item["media_type"] | "track";
    if (*name == '\0' || *uri == '\0') {
      continue;
    }
    out[n] = Pick{name, uri, type, image_proxy_url(item, api_base)};
    n++;
    if (n >= limit || n >= MAX_PICKS) {
      break;
    }
  }
  return n > 0;
}

inline bool do_fetch(const char *url, const char *token,
                     Pick music[MAX_PICKS], Pick podcasts[MAX_PICKS]) {
  for (size_t i = 0; i < MAX_PICKS; ++i) {
    music[i] = Pick{};
    podcasts[i] = Pick{};
  }

  std::string api_base(url);
  const size_t api_pos = api_base.rfind("/api");
  if (api_pos != std::string::npos) {
    api_base.resize(api_pos);
  }

  JsonDocument rows_doc;
  if (!fetch_json_doc(url, token, recommendations_payload(), 0, rows_doc)) {
    ESP_LOGW("music_picks", "recommendations fetch failed");
    return false;
  }

  bool got_music = false;
  bool got_podcasts = false;
  for (JsonObject row : rows_doc.as<JsonArray>()) {
    if (!row["enabled_by_default"].as<bool>()) {
      continue;
    }
    const char *provider = row["provider"] | "";
    const char *item_id = row["item_id"] | "";
    if (*provider == '\0' || *item_id == '\0') {
      continue;
    }
    if (!got_music && std::strcmp(item_id, "made_for_you") == 0) {
      got_music = fill_row(url, token, api_base, provider, item_id, MAX_PICKS, music);
    } else if (!got_podcasts && std::strcmp(item_id, "latest_episodes") == 0) {
      got_podcasts = fill_row(url, token, api_base, provider, item_id, MAX_PODCASTS, podcasts);
    }
    if (got_music && got_podcasts) {
      break;
    }
  }

  if (!got_music && !got_podcasts) {
    ESP_LOGW("music_picks", "no recommendation picks returned");
    return false;
  }

  return true;
}

struct SharedState {
  std::atomic<bool> busy{false};
  std::atomic<bool> done{false};
  bool success{false};
  Pick music[MAX_PICKS];
  Pick podcasts[MAX_PICKS];
};

inline SharedState &state() {
  static SharedState shared;
  return shared;
}

struct Job {
  std::string url;
  std::string token;
};

inline void fetch_task_impl(void *pv) {
  auto *job = static_cast<Job *>(pv);
  Pick music[MAX_PICKS];
  Pick podcasts[MAX_PICKS];
  bool ok = do_fetch(job->url.c_str(), job->token.c_str(), music, podcasts);
  auto &s = state();
  for (size_t i = 0; i < MAX_PICKS; ++i) {
    s.music[i] = std::move(music[i]);
    s.podcasts[i] = std::move(podcasts[i]);
  }
  s.success = ok;
  ESP_LOGI("music_picks", "task done ok=%d free_heap=%u music=%s / %s podcasts=%s / %s", ok ? 1 : 0,
           static_cast<unsigned>(esp_get_free_heap_size()),
           s.music[0].name.c_str(), s.music[1].name.c_str(),
           s.podcasts[0].name.c_str(), s.podcasts[1].name.c_str());
  delete job;
  s.done.store(true, std::memory_order_release);
  vTaskDelete(nullptr);
}

inline bool start(const char *url, const char *token) {
  auto &s = state();
  if (s.busy.exchange(true)) {
    return false;
  }
  s.done.store(false, std::memory_order_relaxed);
  auto *job = new Job{url, token};
  BaseType_t ok = xTaskCreate(fetch_task_impl, "music_picks", 10240, job, 1, nullptr);
  if (ok != pdPASS) {
    delete job;
    s.busy.store(false);
    s.success = false;
    s.done.store(true);
    return false;
  }
  return true;
}

inline bool poll() {
  auto &s = state();
  if (!s.done.exchange(false, std::memory_order_acquire)) {
    return false;
  }
  s.busy.store(false);
  return true;
}

inline int count(int section) {
  auto &s = state();
  const Pick *picks = section == 1 ? s.podcasts : s.music;
  if (!s.success) {
    return 0;
  }
  int count = 0;
  for (size_t i = 0; i < MAX_PICKS; ++i) {
    if (!picks[i].name.empty()) {
      count = static_cast<int>(i) + 1;
    }
  }
  return count;
}

inline const Pick *get_pick(int section, int idx) {
  auto &s = state();
  if (idx < 0 || idx >= static_cast<int>(MAX_PICKS)) {
    return nullptr;
  }
  const Pick *picks = section == 1 ? s.podcasts : s.music;
  if (picks[idx].name.empty()) {
    return nullptr;
  }
  return &picks[idx];
}

inline std::string pick_name(int section, int idx) {
  const Pick *pick = get_pick(section, idx);
  return pick ? pick->name : std::string();
}

inline std::string pick_uri(int section, int idx) {
  const Pick *pick = get_pick(section, idx);
  return pick ? pick->uri : std::string();
}

inline std::string pick_image(int section, int idx) {
  const Pick *pick = get_pick(section, idx);
  return pick ? pick->image : std::string();
}

}  // namespace music_picks
