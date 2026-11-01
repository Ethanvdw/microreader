#pragma once

#include <cerrno>
#include <cstdio>
#include <string>
#include <sys/stat.h>

namespace microreader {

inline bool recover_file(const std::string& path) {
  const std::string backup = path + ".mr-bak";
  struct stat info {};
  if (stat(backup.c_str(), &info) != 0)
    return errno == ENOENT;
  if (!S_ISREG(info.st_mode))
    return false;
  if (stat(path.c_str(), &info) == 0)
    return S_ISREG(info.st_mode) && std::remove(backup.c_str()) == 0;
  return errno == ENOENT && std::rename(backup.c_str(), path.c_str()) == 0;
}

// FAT may reject renaming over an existing destination.
inline bool commit_file(const std::string& staged, const std::string& path) {
  if (!recover_file(path))
    return false;
  struct stat info {};
  if (stat(path.c_str(), &info) == 0 && !S_ISREG(info.st_mode))
    return false;
  const std::string backup = path + ".mr-bak";
  if (std::rename(path.c_str(), backup.c_str()) != 0 && errno != ENOENT)
    return false;
  if (std::rename(staged.c_str(), path.c_str()) != 0) {
    recover_file(path);
    return false;
  }
  std::remove(backup.c_str());
  return true;
}

inline bool close_written_file(FILE* file) {
  const bool written = !std::ferror(file);
  return std::fclose(file) == 0 && written;
}

}  // namespace microreader
