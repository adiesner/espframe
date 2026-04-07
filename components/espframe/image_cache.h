#pragma once
#include <string>
#include <vector>
#include <cstdio>
#include <cstdint>
#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esphome/core/log.h"

#ifdef USE_JSON
#include "esphome/components/json/json_util.h"
#endif

static const char *const TAG_CACHE = "image_cache";

// =============================================================================
// SD image cache — offline fallback for Immich images
// =============================================================================
// Cache layout on SD:
//   <cache_root>/<asset_id>.img   — display-resized raw pixel buffer
//   <cache_root>/<asset_id>.json  — PhotoMeta fields only
//
// Cache is used ONLY when the Immich server is unreachable (network timeout).
// HTTP 4xx/5xx responses do NOT trigger cache fallback.
// A cache entry is valid only when both .img and .json exist and parse correctly.
// Invalid pairs are deleted immediately with a warning log.
// Eviction: oldest entries (by mtime) are removed when max_cached_files is exceeded.
// =============================================================================

static constexpr int DEFAULT_MAX_CACHED_FILES = 500;
static constexpr const char *DEFAULT_CACHE_ROOT = "/sdcard/cache";

namespace espframe {
namespace cache {

// ── Helpers ──────────────────────────────────────────────────────────────────

inline bool file_exists(const std::string &path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

inline std::string img_path(const std::string &root, const std::string &asset_id) {
  return root + "/" + asset_id + ".img";
}

inline std::string json_path(const std::string &root, const std::string &asset_id) {
  return root + "/" + asset_id + ".json";
}

inline void ensure_directory(const std::string &path) {
  struct stat st;
  if (stat(path.c_str(), &st) != 0) {
    mkdir(path.c_str(), 0755);
  }
}

// ── Delete pair ──────────────────────────────────────────────────────────────

inline void delete_pair(const std::string &root, const std::string &asset_id, const char *reason) {
  std::string ip = img_path(root, asset_id);
  std::string jp = json_path(root, asset_id);
  bool had_img = file_exists(ip);
  bool had_json = file_exists(jp);
  if (had_img) ::remove(ip.c_str());
  if (had_json) ::remove(jp.c_str());
  ESP_LOGW(TAG_CACHE, "Deleted cache entry '%s': %s (img=%d, json=%d)",
           asset_id.c_str(), reason, had_img, had_json);
}

// ── Serialize PhotoMeta to JSON string ───────────────────────────────────────

inline std::string photo_meta_to_json(const PhotoMeta &meta) {
  std::string j = "{";
  j += "\"v\":1";
  j += ",\"asset_id\":\"" + meta.asset_id + "\"";
  j += ",\"image_url\":\"" + meta.image_url + "\"";
  j += ",\"date\":\"" + meta.date + "\"";
  j += ",\"location\":\"" + meta.location + "\"";
  j += ",\"person\":\"" + meta.person + "\"";
  j += ",\"year\":" + std::to_string(meta.year);
  j += ",\"month\":" + std::to_string(meta.month);
  j += ",\"zoom\":" + std::to_string(meta.zoom);
  j += "}";
  return j;
}

// ── Deserialize PhotoMeta from JSON string ───────────────────────────────────

#ifdef USE_JSON
inline bool json_to_photo_meta(const std::string &json_str, PhotoMeta &meta) {
  auto doc = esphome::json::parse_json(json_str);
  if (doc.isNull() || !doc.is<JsonObject>()) return false;
  JsonObject obj = doc.as<JsonObject>();
  if (!obj["asset_id"].is<const char *>()) return false;

  meta.asset_id = obj["asset_id"].as<std::string>();
  if (obj["image_url"].is<const char *>()) meta.image_url = obj["image_url"].as<std::string>();
  if (obj["date"].is<const char *>()) meta.date = obj["date"].as<std::string>();
  if (obj["location"].is<const char *>()) meta.location = obj["location"].as<std::string>();
  if (obj["person"].is<const char *>()) meta.person = obj["person"].as<std::string>();
  if (obj["year"].is<int>()) meta.year = obj["year"].as<int>();
  if (obj["month"].is<int>()) meta.month = obj["month"].as<int>();
  if (obj["zoom"].is<int>()) meta.zoom = static_cast<uint16_t>(obj["zoom"].as<int>());
  return true;
}
#endif

// ── Write cache entry ────────────────────────────────────────────────────────
// Writes resized image buffer and PhotoMeta JSON atomically (temp + rename).
// Returns true on success.

inline bool write_entry(const std::string &root, const std::string &asset_id,
                        const uint8_t *img_data, size_t img_size,
                        const PhotoMeta &meta) {
  ensure_directory(root);

  // Write image file (temp then rename)
  std::string ip = img_path(root, asset_id);
  std::string ip_tmp = ip + ".tmp";
  FILE *f = fopen(ip_tmp.c_str(), "wb");
  if (!f) {
    ESP_LOGE(TAG_CACHE, "Failed to open %s for writing", ip_tmp.c_str());
    return false;
  }
  size_t written = fwrite(img_data, 1, img_size, f);
  fclose(f);
  if (written != img_size) {
    ESP_LOGE(TAG_CACHE, "Image write incomplete: %zu / %zu", written, img_size);
    ::remove(ip_tmp.c_str());
    return false;
  }
  if (rename(ip_tmp.c_str(), ip.c_str()) != 0) {
    ESP_LOGE(TAG_CACHE, "Failed to rename %s -> %s", ip_tmp.c_str(), ip.c_str());
    ::remove(ip_tmp.c_str());
    return false;
  }

  // Write JSON sidecar (temp then rename)
  std::string jp = json_path(root, asset_id);
  std::string jp_tmp = jp + ".tmp";
  std::string json_str = photo_meta_to_json(meta);
  f = fopen(jp_tmp.c_str(), "w");
  if (!f) {
    ESP_LOGE(TAG_CACHE, "Failed to open %s for writing", jp_tmp.c_str());
    ::remove(ip.c_str());
    return false;
  }
  fputs(json_str.c_str(), f);
  fclose(f);
  if (rename(jp_tmp.c_str(), jp.c_str()) != 0) {
    ESP_LOGE(TAG_CACHE, "Failed to rename %s -> %s", jp_tmp.c_str(), jp.c_str());
    ::remove(jp_tmp.c_str());
    ::remove(ip.c_str());
    return false;
  }

  ESP_LOGI(TAG_CACHE, "Cached '%s' (%zu bytes image)", asset_id.c_str(), img_size);
  return true;
}

// ── Read cache entry ─────────────────────────────────────────────────────────
// Reads image buffer (caller must free with delete[]) and PhotoMeta.
// Returns true only if both files exist and parse correctly; deletes pair on failure.

#ifdef USE_JSON
inline bool read_entry(const std::string &root, const std::string &asset_id,
                       uint8_t **out_img, size_t *out_img_size,
                       PhotoMeta &out_meta) {
  std::string ip = img_path(root, asset_id);
  std::string jp = json_path(root, asset_id);

  // Both files must exist
  if (!file_exists(ip) || !file_exists(jp)) {
    delete_pair(root, asset_id, "missing file in pair");
    return false;
  }

  // Read JSON sidecar
  FILE *f = fopen(jp.c_str(), "r");
  if (!f) {
    delete_pair(root, asset_id, "cannot open JSON");
    return false;
  }
  fseek(f, 0, SEEK_END);
  long json_len = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (json_len <= 0 || json_len > 4096) {
    fclose(f);
    delete_pair(root, asset_id, "JSON size invalid");
    return false;
  }
  std::string json_str(json_len, '\0');
  fread(&json_str[0], 1, json_len, f);
  fclose(f);

  if (!json_to_photo_meta(json_str, out_meta)) {
    delete_pair(root, asset_id, "JSON parse failed");
    return false;
  }

  // Read image file
  f = fopen(ip.c_str(), "rb");
  if (!f) {
    delete_pair(root, asset_id, "cannot open image");
    return false;
  }
  fseek(f, 0, SEEK_END);
  long img_len = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (img_len <= 0) {
    fclose(f);
    delete_pair(root, asset_id, "image file empty");
    return false;
  }
  uint8_t *buf = new (std::nothrow) uint8_t[img_len];
  if (!buf) {
    fclose(f);
    ESP_LOGE(TAG_CACHE, "Failed to allocate %ld bytes for cached image", img_len);
    return false;
  }
  size_t read_bytes = fread(buf, 1, img_len, f);
  fclose(f);
  if ((long)read_bytes != img_len) {
    delete[] buf;
    delete_pair(root, asset_id, "image read incomplete");
    return false;
  }

  *out_img = buf;
  *out_img_size = (size_t)img_len;
  return true;
}
#endif

// ── List cached asset IDs sorted by mtime (oldest first) ────────────────────

struct CacheFileInfo {
  std::string asset_id;
  time_t mtime;
};

inline std::vector<CacheFileInfo> list_cached_entries(const std::string &root) {
  std::vector<CacheFileInfo> entries;
  DIR *dir = opendir(root.c_str());
  if (!dir) return entries;

  struct dirent *ent;
  while ((ent = readdir(dir)) != nullptr) {
    std::string name = ent->d_name;
    // Only look at .img files; .json is implied
    if (name.size() < 5) continue;
    if (name.substr(name.size() - 4) != ".img") continue;
    std::string aid = name.substr(0, name.size() - 4);

    std::string ip = img_path(root, aid);
    std::string jp = json_path(root, aid);
    struct stat st;
    if (stat(ip.c_str(), &st) != 0) continue;

    // Validate pair: if .json missing, delete both
    if (!file_exists(jp)) {
      delete_pair(root, aid, "orphan .img without .json");
      continue;
    }

    CacheFileInfo info;
    info.asset_id = aid;
    info.mtime = st.st_mtime;
    entries.push_back(info);
  }
  closedir(dir);

  // Also check for orphan .json files without .img
  dir = opendir(root.c_str());
  if (dir) {
    while ((ent = readdir(dir)) != nullptr) {
      std::string name = ent->d_name;
      if (name.size() < 6) continue;
      if (name.substr(name.size() - 5) != ".json") continue;
      std::string aid = name.substr(0, name.size() - 5);
      if (!file_exists(img_path(root, aid))) {
        delete_pair(root, aid, "orphan .json without .img");
      }
    }
    closedir(dir);
  }

  // Sort oldest first
  std::sort(entries.begin(), entries.end(),
            [](const CacheFileInfo &a, const CacheFileInfo &b) { return a.mtime < b.mtime; });
  return entries;
}

// ── Evict oldest entries to stay within max_files ────────────────────────────

inline void evict_if_needed(const std::string &root, int max_files) {
  auto entries = list_cached_entries(root);
  int count = (int)entries.size();
  if (count <= max_files) return;

  int to_remove = count - max_files;
  ESP_LOGI(TAG_CACHE, "Evicting %d oldest cache entries (have %d, max %d)",
           to_remove, count, max_files);
  for (int i = 0; i < to_remove; i++) {
    delete_pair(root, entries[i].asset_id, "eviction (max file count)");
  }
}

// ── Pick a random cached asset ID ────────────────────────────────────────────

inline std::string pick_random_cached(const std::string &root) {
  auto entries = list_cached_entries(root);
  if (entries.empty()) return "";
  int idx = rand() % entries.size();
  return entries[idx].asset_id;
}

// ── Check if SD cache is available (mount point exists) ──────────────────────

inline bool is_cache_available(const std::string &root = DEFAULT_CACHE_ROOT) {
  // Extract the mount point (first path component, e.g. "/sdcard" from "/sdcard/cache")
  std::string mount_point = root;
  if (!root.empty() && root[0] == '/') {
    size_t second_slash = root.find('/', 1);
    if (second_slash != std::string::npos) {
      mount_point = root.substr(0, second_slash);
    }
  }
  struct stat st;
  return stat(mount_point.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

}  // namespace cache
}  // namespace espframe

