#pragma once
#include "../../src/consumption_queue.h"
#include <algorithm>
#include <map>
#include <string>
#include <vector>

struct MemoryFiles : Consumption::Files {
  std::map<std::string, std::vector<uint8_t>> disk;
  std::string writing;
  long long remaining = -1;
  bool renameFailure = false, failureAfterRename = false, finishFailure = false, sizeFailure = false;
  unsigned compactions = 0;
  bool exists(const char* path) override { return disk.count(path) != 0; }
  size_t size(const char* path) override {
    return sizeFailure ? static_cast<size_t>(-1) : exists(path) ? disk[path].size() : 0;
  }
  bool read(const char* path, size_t offset, uint8_t* out, size_t length) override {
    if (!exists(path) || offset > size(path) || length > size(path) - offset) return false;
    std::copy(disk[path].begin() + offset, disk[path].begin() + offset + length, out);
    return true;
  }
  bool startWrite(const char* path, bool append) override {
    writing = path;
    if (!append) disk[writing].clear();
    return true;
  }
  bool write(const uint8_t* data, size_t length) override {
    size_t actual = remaining < 0 ? length : std::min(length, static_cast<size_t>(remaining));
    disk[writing].insert(disk[writing].end(), data, data + actual);
    if (remaining >= 0) remaining -= actual;
    return actual == length;
  }
  bool finishWrite() override { writing.clear(); return !finishFailure; }
  bool replace(const char* from, const char* to) override {
    if (renameFailure) return false;
    disk[to] = disk[from]; disk.erase(from); ++compactions;
    return !failureAfterRename;
  }
  bool remove(const char* path) override { return disk.erase(path) != 0; }
};
