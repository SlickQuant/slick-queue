#pragma once

#include <gtest/gtest.h>
#include <slick/shm/shared_memory.hpp>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

/// Every slick segment keeps its layout marker at this offset.
inline constexpr uint32_t kMarkerOffset = slick::detail::header_magic_offset;

inline uint32_t raw_marker(const char* name) {
  slick::shm::shared_memory raw(name, slick::shm::open_existing,
                                slick::shm::access_mode::read_write);
  uint32_t marker = 0;
  std::memcpy(&marker, static_cast<uint8_t*>(raw.data()) + kMarkerOffset, sizeof(marker));
  return marker;
}

inline void set_raw_marker(const char* name, uint32_t marker) {
  slick::shm::shared_memory raw(name, slick::shm::open_existing,
                                slick::shm::access_mode::read_write);
  std::memcpy(static_cast<uint8_t*>(raw.data()) + kMarkerOffset, &marker, sizeof(marker));
}

/// Returns the message of the std::runtime_error `attach` is expected to throw, so a
/// rejection test can pin *why* the attach failed - every other attach-time check
/// (readiness, size, element size) throws the same type.
template <typename Fn>
std::string attach_failure_message(Fn&& attach) {
  try {
    attach();
  } catch (const std::runtime_error& e) {
    return e.what();
  }
  ADD_FAILURE() << "expected attaching to throw";
  return {};
}

/// A queue never unlinks its segment, so on POSIX every name a test uses would outlive the
/// test and hand the next run a stale segment. shm() unlinks a name the first time a test
/// uses it, clearing whatever a crashed run left behind, and TearDown() unlinks it again
/// once the test's queues are gone.
class ShmTests : public ::testing::Test {
protected:
  const char* shm(const char* name) {
    for (const auto& used : names_) {
      if (used == name) {
        return name;
      }
    }
    slick::shm::shared_memory::remove(name);
    names_.emplace_back(name);
    return name;
  }

  void TearDown() override {
    for (const auto& name : names_) {
      slick::shm::shared_memory::remove(name.c_str());
    }
  }

private:
  std::vector<std::string> names_;
};
