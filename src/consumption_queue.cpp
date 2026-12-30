#include "consumption_queue.h"
#include <algorithm>
#include <limits>

namespace {
constexpr uint32_t MAGIC = 0x314A5143; // CQJ1, little endian.
constexpr size_t HEADER = 24, MAX_BODY = 8192, MAX_RECORDS = 10000;
constexpr uint16_t UPSERT = 1, ERASE = 2, STATE = 3;
constexpr uint32_t READY = 1, UNKNOWN_TIME = 2;
const char* LOG = "/godrej-consumption.log";
const char* TEMP = "/godrej-consumption.next";
void number(std::vector<uint8_t>& out, uint64_t value, size_t count) {
  for (size_t i = 0; i < count; ++i) out.push_back(static_cast<uint8_t>(value >> (i * 8)));
}
uint64_t number(const uint8_t* data, size_t count) {
  uint64_t value = 0;
  for (size_t i = 0; i < count; ++i) value |= uint64_t(data[i]) << (i * 8);
  return value;
}
uint32_t checksum(const uint8_t* data, size_t length, uint32_t value = 2166136261u) {
  for (size_t i = 0; i < length; ++i) value = (value ^ data[i]) * 16777619u;
  return value;
}
std::vector<uint8_t> frame(uint16_t type, uint64_t id, const std::vector<uint8_t>& body) {
  std::vector<uint8_t> out;
  out.reserve(HEADER + body.size());
  number(out, MAGIC, 4); number(out, 1, 2); number(out, type, 2);
  number(out, body.size(), 4); number(out, id, 8);
  uint32_t sum = checksum(out.data(), out.size());
  sum = checksum(body.data(), body.size(), sum);
  number(out, sum, 4); out.insert(out.end(), body.begin(), body.end());
  return out;
}
std::vector<uint8_t> encode(const Consumption::Record& r) {
  std::vector<uint8_t> out;
  if (r.uniqueCode.size() + r.payload.size() > MAX_BODY - 40) return out;
  out.reserve(40 + r.uniqueCode.size() + r.payload.size());
  number(out, static_cast<uint64_t>(r.epoch), 8); number(out, r.boot, 8);
  number(out, r.uptime, 4); number(out, static_cast<uint32_t>(r.machineId), 4);
  number(out, r.button, 4); number(out, r.ready ? READY : 0, 4);
  number(out, r.uniqueCode.size(), 4); number(out, r.payload.size(), 4);
  out.insert(out.end(), r.uniqueCode.begin(), r.uniqueCode.end());
  out.insert(out.end(), r.payload.begin(), r.payload.end());
  return out;
}
bool decode(uint64_t id, const std::vector<uint8_t>& body, Consumption::Record& r) {
  if (!id || body.size() < 40) return false;
  const uint8_t* p = body.data();
  size_t unique = number(p + 32, 4), payload = number(p + 36, 4);
  if (unique + payload != body.size() - 40 || number(p + 28, 4) > READY) return false;
  r.id = id; r.epoch = static_cast<int64_t>(number(p, 8)); r.boot = number(p + 8, 8);
  r.uptime = number(p + 16, 4); r.machineId = static_cast<int32_t>(number(p + 20, 4));
  r.button = number(p + 24, 4); r.ready = number(p + 28, 4) == READY;
  if (!r.button || r.epoch < 0) return false;
  r.uniqueCode.assign(reinterpret_cast<const char*>(p + 40), unique);
  r.payload.assign(reinterpret_cast<const char*>(p + 40 + unique), payload);
  return true;
}
}

namespace Consumption {
const char* Queue::logPath() { return LOG; }
const char* Queue::temporaryPath() { return TEMP; }
bool Queue::fail() { healthy_ = false; return false; }
bool Queue::contains(uint64_t id) const {
  return std::find_if(index_.begin(), index_.end(), [id](const Entry& e) { return e.id == id; }) != index_.end();
}
bool Queue::readFrame(const char* path, size_t offset, uint16_t& type, uint64_t& id,
                      std::vector<uint8_t>& body, size_t& length) {
  uint8_t header[HEADER];
  if (!files_->read(path, offset, header, HEADER)) return false;
  if (number(header, 4) != MAGIC || number(header + 4, 2) != 1) return false;
  size_t count = number(header + 8, 4);
  if (count > MAX_BODY) return false;
  body.resize(count);
  if (count && !files_->read(path, offset + HEADER, body.data(), count)) return false;
  uint32_t sum = checksum(header, 20);
  if (checksum(body.data(), count, sum) != number(header + 20, 4)) return false;
  type = number(header + 6, 2); id = number(header + 12, 8); length = HEADER + count;
  return true;
}
bool Queue::apply(uint16_t type, uint64_t id, const std::vector<uint8_t>& body, size_t offset) {
  if (!id || id == std::numeric_limits<uint64_t>::max()) return false;
  auto it = std::find_if(index_.begin(), index_.end(), [id](const Entry& e) { return e.id == id; });
  if (type == UPSERT) {
    Record r;
    if (!decode(id, body, r)) return false;
    uint32_t flags = (r.ready ? READY : 0) | (!r.epoch ? UNKNOWN_TIME : 0);
    if (it == index_.end()) {
      if (index_.size() >= MAX_RECORDS) return false;
      index_.push_back({id, static_cast<uint32_t>(offset), flags});
    } else { it->offset = offset; it->flags = flags; }
    nextId_ = std::max(nextId_, id + 1);
  } else if (type == ERASE) {
    if (!body.empty()) return false;
    if (it != index_.end()) index_.erase(it);
    nextId_ = std::max(nextId_, id + 1);
  } else if (type == STATE) {
    if (body.size() != 1 || body[0] > 1) return false;
    suppressed_ = body[0] != 0; nextId_ = std::max(nextId_, id);
  } else return false;
  return true;
}
bool Queue::begin(Files& files, size_t capacity, size_t journalBudget) {
  files_ = &files; capacity_ = capacity; budget_ = journalBudget;
  index_.clear(); nextId_ = 1; suppressed_ = false; bytes_ = 0; healthy_ = true;
  if (!capacity || capacity > MAX_RECORDS || budget_ < 1024 || budget_ > UINT32_MAX) return fail();
  if (!files.exists(LOG)) {
    // An abandoned compaction is never authoritative until its atomic rename.
    if (files.exists(TEMP) && !files.remove(TEMP)) return fail();
    size_t offset;
    return append(STATE, nextId_, {0}, offset);
  }
  const size_t end = files.size(LOG);
  if (end >= UINT32_MAX) return fail(); // Includes size/read errors on 32-bit ESP32.
  bool tornTail = false;
  while (bytes_ < end) {
    uint16_t type; uint64_t id; size_t length = 0; std::vector<uint8_t> body;
    if (!readFrame(LOG, bytes_, type, id, body, length)) {
      // Only an incomplete final frame is recoverable. Complete checksum-invalid
      // frames (including the last one) are preserved and fail closed.
      uint8_t header[HEADER];
      if (end - bytes_ < HEADER) tornTail = true;
      else if (files.read(LOG, bytes_, header, HEADER) && number(header, 4) == MAGIC &&
               number(header + 4, 2) == 1 && number(header + 8, 4) <= MAX_BODY &&
               HEADER + number(header + 8, 4) > end - bytes_) tornTail = true;
      if (!tornTail) return fail();
      break;
    }
    if (!apply(type, id, body, bytes_)) return fail();
    bytes_ += length; files.service();
  }
  std::sort(index_.begin(), index_.end(), [](const Entry& a, const Entry& b) { return a.id < b.id; });
  if (tornTail || bytes_ > budget_) return compact();
  if (files.exists(TEMP) && !files.remove(TEMP)) return fail();
  return true;
}
bool Queue::compact() {
  if (!healthy_ || !files_->startWrite(TEMP, false)) return fail();
  std::vector<uint32_t> offsets;
  offsets.reserve(index_.size());
  size_t total = 0;
  bool ok = true;
  for (const Entry& e : index_) {
    uint16_t type; uint64_t id; size_t length; std::vector<uint8_t> body;
    if (!readFrame(LOG, e.offset, type, id, body, length) || type != UPSERT || id != e.id) { ok = false; break; }
    auto bytes = frame(type, id, body);
    if (total + bytes.size() + HEADER + 1 > budget_ || !files_->write(bytes.data(), bytes.size())) { ok = false; break; }
    offsets.push_back(total); total += bytes.size(); files_->service();
  }
  auto state = frame(STATE, nextId_, {static_cast<uint8_t>(suppressed_)});
  if (ok) ok = files_->write(state.data(), state.size());
  if (!files_->finishWrite()) ok = false;
  if (!ok) return fail();
  total += state.size();
  // Check the complete new snapshot before replacing the authoritative journal.
  size_t verified = 0;
  while (verified < total) {
    uint16_t type; uint64_t id; size_t length; std::vector<uint8_t> body;
    if (!readFrame(TEMP, verified, type, id, body, length)) return fail();
    verified += length; files_->service();
  }
  if (verified != total || files_->size(TEMP) != total || !files_->replace(TEMP, LOG)) return fail();
  for (size_t i = 0; i < index_.size(); ++i) index_[i].offset = offsets[i];
  bytes_ = total;
  return true;
}
bool Queue::append(uint16_t type, uint64_t id, const std::vector<uint8_t>& body, size_t& offset) {
  if (!healthy_ || body.size() > MAX_BODY) return fail();
  auto bytes = frame(type, id, body);
  if (bytes_ + bytes.size() > budget_ && !compact()) return false;
  if (bytes_ + bytes.size() > budget_) return fail();
  offset = bytes_;
  if (!files_->startWrite(LOG, true)) return fail();
  bool ok = files_->write(bytes.data(), bytes.size());
  if (!files_->finishWrite()) ok = false;
  uint16_t checkType; uint64_t checkId; size_t length; std::vector<uint8_t> checkBody;
  if (!ok || files_->size(LOG) != offset + bytes.size() ||
      !readFrame(LOG, offset, checkType, checkId, checkBody, length) ||
      checkType != type || checkId != id || checkBody != body) return fail();
  bytes_ += bytes.size();
  return true;
}
bool Queue::create(Record& record) {
  if (!healthy_ || full()) return false;
  record.id = nextId_;
  return put(record);
}
bool Queue::put(const Record& record) {
  if (!healthy_) return false;
  if (record.id == std::numeric_limits<uint64_t>::max()) return fail();
  auto body = encode(record); Record decoded;
  if (!decode(record.id, body, decoded)) return fail();
  if (!contains(record.id) && index_.size() >= MAX_RECORDS) return fail();
  size_t offset;
  if (!append(UPSERT, record.id, body, offset)) return false;
  return apply(UPSERT, record.id, body, offset) ? true : fail();
}
bool Queue::get(uint64_t id, Record& record) {
  if (!healthy_) return false;
  auto it = std::find_if(index_.begin(), index_.end(), [id](const Entry& e) { return e.id == id; });
  if (it == index_.end()) return false;
  uint16_t type; uint64_t found; size_t length; std::vector<uint8_t> body;
  if (!readFrame(LOG, it->offset, type, found, body, length) || type != UPSERT || found != id || !decode(id, body, record)) return fail();
  return true;
}
bool Queue::erase(uint64_t id) {
  if (!healthy_ || !contains(id)) return false;
  size_t offset;
  if (!append(ERASE, id, {}, offset)) return false;
  return apply(ERASE, id, {}, offset) ? true : fail();
}
bool Queue::setSuppressed(bool value) {
  if (!healthy_) return false;
  if (suppressed_ == value) return true;
  size_t offset;
  if (!append(STATE, nextId_, {static_cast<uint8_t>(value)}, offset)) return false;
  suppressed_ = value; return true;
}
size_t Queue::blocked() const {
  return std::count_if(index_.begin(), index_.end(), [](const Entry& e) { return e.flags & UNKNOWN_TIME; });
}
size_t Queue::ready() const {
  return std::count_if(index_.begin(), index_.end(), [](const Entry& e) { return e.flags & READY; });
}
uint64_t Queue::firstReady() const {
  auto it = std::find_if(index_.begin(), index_.end(), [](const Entry& e) { return e.flags == READY; });
  return it == index_.end() ? 0 : it->id;
}
std::vector<uint64_t> Queue::ids() const {
  std::vector<uint64_t> result;
  result.reserve(index_.size());
  for (const Entry& e : index_) result.push_back(e.id);
  return result;
}
}
