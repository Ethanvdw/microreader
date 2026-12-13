#pragma once

#include <cstdio>
#include <cerrno>
#ifdef ESP_PLATFORM
#include <dirent.h>
#endif
#include <string>
#include <string_view>
#include <sys/stat.h>

#include "BookIndex.h"

namespace microreader {

// Fixed-length cache names also work for long filenames and nested folders.
inline std::string cache_key(std::string_view path) {
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : path)
    hash = (hash ^ c) * 1099511628211ULL;
  char key[20];
  std::snprintf(key, sizeof(key), "v2-%08x%08x", unsigned(hash >> 32), unsigned(hash));
  return key;
}

inline bool invalidate_book(const std::string& path) {
  if (!BookIndex::is_book_path(path.c_str())) return true;
  const auto dir = "/sdcard/.microreader/cache/" + cache_key(path);
#ifdef ESP_PLATFORM
  DIR* d = opendir(dir.c_str());
  if (!d) return errno == ENOENT;
  bool ok = true;
  while (auto* e = readdir(d)) {
    std::string_view name(e->d_name);
    if (name == "book.mrb" || name.substr(0, 4) == "img_")
      ok &= std::remove((dir + "/" + e->d_name).c_str()) == 0;
  }
  closedir(d);
  return ok;
#else
  return std::remove((dir + "/book.mrb").c_str()) == 0 || errno == ENOENT;
#endif
}

inline bool allowed_component(std::string_view name) {
  if (name.empty() || name.size() > 255 || name.front() == '.' || name.front() == ' ' ||
      name.back() == '.' || name.back() == ' ') return false;
  std::string lower;
  for (unsigned char c : name) {
    if (c < 32 || c == 127 || std::string_view("/\\:\"*?<>|").find(c) != std::string_view::npos)
      return false;
    lower += char(c >= 'A' && c <= 'Z' ? c + 32 : c);
  }
  return lower != "fonts" && lower != "sleep" && lower != "system volume information" &&
         lower != "$recycle.bin" && lower != "lost.dir";
}

// Browser paths are absolute within the SD root. Never accept filesystem prefixes.
inline bool allowed_path(std::string_view path) {
  if (path == "/") return true;
  if (path.empty() || path.size() > 247 || path.front() != '/') return false;
  while (!path.empty()) {
    path.remove_prefix(1);
    auto end = path.find('/');
    if (!allowed_component(path.substr(0, end))) return false;
    if (end == path.npos) break;
    path.remove_prefix(end);
  }
  return true;
}

inline bool move_file(const std::string& from, const std::string& to) {
  return invalidate_book(from) && invalidate_book(to) && std::rename(from.c_str(), to.c_str()) == 0;
}

inline bool delete_file(const std::string& path) {
  return invalidate_book(path) && std::remove(path.c_str()) == 0;
}

}  // namespace microreader
