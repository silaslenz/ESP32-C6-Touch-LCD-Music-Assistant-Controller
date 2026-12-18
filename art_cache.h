#pragma once

#include <JPEGDEC.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include <cstdint>
#include <cstring>

namespace art_cache {

static constexpr int OUT = 40;
static constexpr int SLOTS = 12;
static constexpr int URL_MAX = 160;
static constexpr int JPEG_MAX = 12288;

struct Slot {
  uint8_t pixels[OUT * OUT * 2];
  lv_image_dsc_t dsc;
  char url[URL_MAX];
  volatile uint32_t url_hash;
  volatile uint32_t loaded_hash;
  volatile uint32_t generation;
};

static Slot s_slots[SLOTS];
static lv_obj_t *s_img[3] = {nullptr, nullptr, nullptr};
static int s_display[3] = {0, 1, 2};
static int s_shown_slot[3] = {-1, -1, -1};
static uint32_t s_shown_gen[3] = {0, 0, 0};
static uint8_t s_jpeg[JPEG_MAX];
static bool s_init = false;
static bool s_task_started = false;

inline uint32_t hash_url(const char *url) {
  uint32_t h = 2166136261u;
  while (*url != '\0') {
    h ^= static_cast<uint8_t>(*url++);
    h *= 16777619u;
  }
  return h == 0 ? 1 : h;
}

inline void fill_placeholder(uint8_t *pixels) {
  auto *p = reinterpret_cast<uint16_t *>(pixels);
  for (int i = 0; i < OUT * OUT; ++i) {
    p[i] = 0x10C4;
  }
}

inline void prepare_slot(int idx) {
  Slot &slot = s_slots[idx];
  slot.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  slot.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  slot.dsc.header.flags = 0;
  slot.dsc.header.w = OUT;
  slot.dsc.header.h = OUT;
  slot.dsc.header.stride = OUT * 2;
  slot.dsc.data_size = OUT * OUT * 2;
  slot.dsc.data = slot.pixels;
  slot.url[0] = '\0';
  slot.url_hash = 0;
  slot.loaded_hash = 0;
  slot.generation = 0;
  fill_placeholder(slot.pixels);
}

struct DecodeTarget {
  uint8_t *dst;
  int src_w;
  int src_h;
};

inline int jpeg_draw_cb(JPEGDRAW *draw) {
  auto *target = static_cast<DecodeTarget *>(draw->pUser);
  if (target == nullptr) {
    return 0;
  }
  auto *dst = reinterpret_cast<uint16_t *>(target->dst);
  for (int yy = 0; yy < draw->iHeight; ++yy) {
    int sy = draw->y + yy;
    if (sy < 0 || sy >= target->src_h) {
      continue;
    }
    int dy = sy * OUT / target->src_h;
    const uint16_t *row = draw->pPixels + yy * draw->iWidth;
    for (int xx = 0; xx < draw->iWidth; ++xx) {
      int sx = draw->x + xx;
      if (sx < 0 || sx >= target->src_w) {
        continue;
      }
      int dx = sx * OUT / target->src_w;
      dst[dy * OUT + dx] = row[xx];
    }
  }
  return 1;
}

inline bool decode_slot(Slot &slot, int len) {
  static JPEGDEC decoder;
  if (!decoder.openRAM(s_jpeg, len, jpeg_draw_cb)) {
    ESP_LOGW("art_cache", "openRAM failed: %d", decoder.getLastError());
    return false;
  }
  const int width = decoder.getWidth();
  const int height = decoder.getHeight();
  if (width <= 0 || height <= 0) {
    decoder.close();
    return false;
  }
  int scale = 1;
  int option = 0;
  if (width >= 160 && height >= 160) {
    scale = 4;
    option = JPEG_SCALE_QUARTER;
  } else if (width >= 80 && height >= 80) {
    scale = 2;
    option = JPEG_SCALE_HALF;
  }
  DecodeTarget target{slot.pixels, (width + scale - 1) / scale, (height + scale - 1) / scale};
  fill_placeholder(slot.pixels);
  decoder.setUserPointer(&target);
  decoder.setPixelType(RGB565_LITTLE_ENDIAN);
  const int ok = decoder.decode(0, 0, option);
  const int err = decoder.getLastError();
  decoder.close();
  if (!ok) {
    ESP_LOGW("art_cache", "decode failed: %d", err);
    return false;
  }
  return true;
}

inline bool download_and_decode(Slot &slot, const char *url) {
  esp_http_client_config_t config = {};
  config.url = url;
  config.method = HTTP_METHOD_GET;
  config.timeout_ms = 3000;
  config.buffer_size = 1024;
  config.buffer_size_tx = 512;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    return false;
  }
  bool ok = false;
  if (esp_http_client_open(client, 0) == ESP_OK) {
    const int64_t content_length = esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status == 200 && content_length > 0 && content_length <= JPEG_MAX) {
      int total = 0;
      while (total < content_length) {
        const int n = esp_http_client_read(client, reinterpret_cast<char *>(s_jpeg + total),
                                           static_cast<int>(content_length) - total);
        if (n <= 0) {
          break;
        }
        total += n;
      }
      if (total == content_length) {
        ok = decode_slot(slot, total);
      }
    } else {
      ESP_LOGW("art_cache", "HTTP %d len=%lld", status, static_cast<long long>(content_length));
    }
    esp_http_client_close(client);
  }
  esp_http_client_cleanup(client);
  return ok;
}

inline void art_task(void *) {
  while (true) {
    int target = -1;
    for (int j = 0; j < 3; ++j) {
      const int idx = s_display[j];
      if (idx >= 0 && idx < SLOTS && s_slots[idx].url_hash != 0 &&
          s_slots[idx].loaded_hash != s_slots[idx].url_hash) {
        target = idx;
        break;
      }
    }
    if (target < 0) {
      for (int i = 0; i < SLOTS; ++i) {
        if (s_slots[i].url_hash != 0 && s_slots[i].loaded_hash != s_slots[i].url_hash) {
          target = i;
          break;
        }
      }
    }
    if (target < 0) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    Slot &slot = s_slots[target];
    const uint32_t hash = slot.url_hash;
    char url[URL_MAX];
    strncpy(url, slot.url, URL_MAX - 1);
    url[URL_MAX - 1] = '\0';
    if (slot.url_hash != hash) {
      continue;
    }
    const bool ok = download_and_decode(slot, url);
    slot.loaded_hash = hash;
    if (ok) {
      slot.generation = slot.generation + 1;
      ESP_LOGD("art_cache", "slot %d loaded", target);
    } else {
      ESP_LOGW("art_cache", "slot %d failed", target);
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

inline void bind(lv_obj_t *img0, lv_obj_t *img1, lv_obj_t *img2) {
  if (s_init) {
    return;
  }
  s_img[0] = img0;
  s_img[1] = img1;
  s_img[2] = img2;
  for (int i = 0; i < SLOTS; ++i) {
    prepare_slot(i);
  }
  s_init = true;
  if (!s_task_started) {
    s_task_started = xTaskCreate(art_task, "art_cache", 10240, nullptr, 1, nullptr) == pdPASS;
  }
}

inline void set_pick(int slot, const char *url) {
  if (slot < 0 || slot >= SLOTS) {
    return;
  }
  Slot &s = s_slots[slot];
  if (url == nullptr || *url == '\0') {
    s.url_hash = 0;
    s.url[0] = '\0';
    return;
  }
  const uint32_t hash = hash_url(url);
  if (hash == s.url_hash) {
    return;
  }
  s.url_hash = 0;
  strncpy(s.url, url, URL_MAX - 1);
  s.url[URL_MAX - 1] = '\0';
  s.url_hash = hash;
}

inline void set_display(int section, int page) {
  int base = section * 6 + page * 3;
  if (base < 0) {
    base = 0;
  }
  if (base > SLOTS - 3) {
    base = SLOTS - 3;
  }
  s_display[0] = base;
  s_display[1] = base + 1;
  s_display[2] = base + 2;
}

inline void poll() {
  if (!s_init) {
    return;
  }
  for (int j = 0; j < 3; ++j) {
    if (s_img[j] == nullptr) {
      continue;
    }
    const int slot = s_display[j];
    if (slot < 0 || slot >= SLOTS) {
      continue;
    }
    Slot &s = s_slots[slot];
    if (s_shown_slot[j] != slot || s_shown_gen[j] != s.generation) {
      lv_image_set_src(s_img[j], &s.dsc);
      lv_obj_invalidate(s_img[j]);
      s_shown_slot[j] = slot;
      s_shown_gen[j] = s.generation;
    }
  }
}

}  // namespace art_cache
