#include "tc/eventlog.hpp"

#include <cstring>
#include <stdexcept>

namespace tc {

EventLogWriter::EventLogWriter(const std::string& path, uint64_t seed, uint64_t flags) : iobuf_(1 << 20) {
  f_ = std::fopen(path.c_str(), "wb");
  if (!f_) throw std::runtime_error("cannot open log for writing: " + path);
  std::setvbuf(f_, iobuf_.data(), _IOFBF, iobuf_.size());
  LogHeader h{}; std::memcpy(h.magic, "TCLOG\0\0\1", 8); h.seed = seed; h.flags = flags;
  ok_ = std::fwrite(&h, sizeof h, 1, f_) == 1;
}
EventLogWriter::~EventLogWriter() { if (f_) std::fclose(f_); }

void EventLogWriter::append(EventType t, uint64_t ts, const void* payload, uint16_t len) noexcept {
  uint8_t hdr[11];
  hdr[0] = uint8_t(t); std::memcpy(hdr + 1, &len, 2); std::memcpy(hdr + 3, &ts, 8);
  if (std::fwrite(hdr, 1, sizeof hdr, f_) != sizeof hdr) ok_ = false;
  if (len && std::fwrite(payload, 1, len, f_) != len) ok_ = false;
  ++records_;
}
bool EventLogWriter::flush() {
  if (std::fflush(f_) != 0) ok_ = false;
  return ok_;
}

EventLogReader::EventLogReader(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) throw std::runtime_error("cannot open log: " + path);
  std::fseek(f, 0, SEEK_END); const long sz = std::ftell(f); std::fseek(f, 0, SEEK_SET);
  data_.resize(size_t(sz));
  if (sz > 0 && std::fread(data_.data(), 1, size_t(sz), f) != size_t(sz)) { std::fclose(f); throw std::runtime_error("short read: " + path); }
  std::fclose(f);
  if (data_.size() < sizeof(LogHeader)) throw std::runtime_error("log too short");
  std::memcpy(&hdr_, data_.data(), sizeof hdr_);
  if (std::memcmp(hdr_.magic, "TCLOG\0\0\1", 8) != 0) throw std::runtime_error("bad log magic");
}

}  // namespace tc
