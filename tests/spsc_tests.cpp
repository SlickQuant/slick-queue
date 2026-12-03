#include <gtest/gtest.h>
#include <slick/queue.hpp>
#include <slick/spsc_queue.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include "shm_fixture.hpp"

namespace {

using int_queue = slick::spsc_queue<int>;
constexpr uint64_t kInvalid = int_queue::invalid_index;

template <typename Q, typename V>
void push(Q& q, V value) {
  auto index = q.reserve();
  *q[index] = value;
  q.publish(index);
}

/// The value the consumer was handed, or -1 when read returned nullptr.
int value_of(const int* p) { return p ? *p : -1; }

/// Producer pushes 0..count-1 in batches of 1..3 that cross the wrap boundary; the consumer
/// must see every value exactly once, in order. producer and consumer may be one object.
template <typename Q>
void expect_lossless_fifo(Q& producer, Q& consumer, uint64_t count) {
  std::thread writer([&] {
    for (uint64_t i = 0; i < count;) {
      const auto n = static_cast<uint32_t>(std::min<uint64_t>({1 + i % 3, count - i, producer.size()}));
      const auto index = producer.reserve(n);
      for (uint32_t j = 0; j < n; ++j) {
        *producer[index + j] = i + j;
      }
      producer.publish(index, n);
      i += n;
    }
  });
  // Count reads rather than trust the values, so a bad value cannot end the loop early and
  // leave the writer spinning on a full ring.
  uint64_t mismatches = 0;
  for (uint64_t n = 0; n < count;) {
    if (const auto* p = consumer.read()) {
      mismatches += (*p != n);
      ++n;
    }
  }
  writer.join();
  EXPECT_EQ(mismatches, 0u);
  EXPECT_EQ(consumer.read(), nullptr);
}

/// On a ring of 8, fill and drain 6, then publish a batch of 5 that wraps to slots
/// 6, 7, 0, 1, 2. producer and consumer may be one object.
void expect_batch_wraps(int_queue& producer, int_queue& consumer) {
  ASSERT_EQ(producer.size(), 8u);
  for (int i = 0; i < 6; ++i) {
    push(producer, i);
  }
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(value_of(consumer.read()), i);
  }
  const auto index = producer.reserve(5);
  EXPECT_EQ(index, 6u);
  for (uint32_t j = 0; j < 5; ++j) {
    *producer[index + j] = 100 + static_cast<int>(j);
  }
  EXPECT_EQ(producer[index + 2], producer[0]);
  producer.publish(index, 5);
  for (int j = 0; j < 5; ++j) {
    EXPECT_EQ(value_of(consumer.read()), 100 + j);
  }
  EXPECT_EQ(consumer.read(), nullptr);
}

}  // namespace

TEST(SpscQueueTests, InvalidSizeThrows) {
  // Variables, not literals: a literal 0 is also a null pointer constant, which would make
  // the call ambiguous with the attach constructor.
  const uint32_t zero = 0;
  const uint32_t three = 3;
  EXPECT_THROW((void)int_queue(zero), std::invalid_argument);
  EXPECT_THROW((void)int_queue(three), std::invalid_argument);
}

TEST(SpscQueueTests, EmptyReadsReturnNull) {
  int_queue q(4);
  EXPECT_FALSE(q.use_shm());
  EXPECT_TRUE(q.own_buffer());
  EXPECT_STREQ(q.shm_name(), "");
  EXPECT_EQ(q.read(), nullptr);
  EXPECT_EQ(q.read_last(), nullptr);
}

TEST(SpscQueueTests, FifoAcrossManyWraps) {
  int_queue q(4);
  int next = 0;
  for (int lap = 0; lap < 100; ++lap) {
    for (int i = 0; i < 3; ++i) {
      push(q, next + i);
    }
    for (int i = 0; i < 3; ++i) {
      EXPECT_EQ(value_of(q.read()), next + i);
    }
    next += 3;
  }
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, ReserveArgumentChecks) {
  int_queue q(4);
  EXPECT_THROW((void)q.reserve(0), std::invalid_argument);
  EXPECT_THROW((void)q.reserve(5), std::runtime_error);
  EXPECT_EQ(q.try_reserve(0), kInvalid);
  EXPECT_EQ(q.try_reserve(5), kInvalid);
  EXPECT_EQ(q.try_reserve(4), 0u);
}

TEST(SpscQueueTests, PublishOutOfOrderNeverMovesTailBackwards) {
  // Regression: publishing a later reservation first exposes both, and the earlier publish
  // that followed rewound tail, so read() walked into unpublished slots and read_last()
  // underflowed its dropped count.
  int_queue q(8);
  const auto first = q.reserve();
  const auto second = q.reserve();
  *q[first] = 1;
  *q[second] = 2;
  q.publish(second);
  EXPECT_EQ(value_of(q.read()), 1);
  EXPECT_EQ(value_of(q.read()), 2);

  q.publish(first);
  EXPECT_EQ(q.read(), nullptr);
  uint64_t dropped = 99;
  EXPECT_EQ(q.read_last(dropped), nullptr);
  EXPECT_EQ(dropped, 0u);

  push(q, 3);
  EXPECT_EQ(value_of(q.read()), 3);
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, FullRingReportsFullUntilSlotsAreReleased) {
  int_queue q(4);
  for (int i = 0; i < 4; ++i) {
    push(q, i);
  }
  EXPECT_EQ(q.try_reserve(), kInvalid);

  // The first read only hands the slot out; it is not free until the next read.
  EXPECT_EQ(value_of(q.read()), 0);
  EXPECT_EQ(q.try_reserve(), kInvalid);

  EXPECT_EQ(value_of(q.read()), 1);
  const auto index = q.try_reserve();
  ASSERT_NE(index, kInvalid);
  EXPECT_EQ(index, 4u);
  EXPECT_EQ(q.try_reserve(), kInvalid);
}

TEST(SpscQueueTests, ReleaseHandsBackTheHeldSlot) {
  // With size 1 the only slot is the held one, so the producer waits on release().
  int_queue q(1);
  q.release();  // nothing held yet: no-op
  push(q, 1);
  EXPECT_EQ(value_of(q.read()), 1);
  EXPECT_EQ(q.try_reserve(), kInvalid);

  q.release();
  q.release();  // second call is a no-op
  auto index = q.try_reserve();
  ASSERT_NE(index, kInvalid);
  EXPECT_EQ(q.try_reserve(), kInvalid);
  *q[index] = 2;
  q.publish(index);

  EXPECT_EQ(value_of(q.read_last()), 2);
  EXPECT_EQ(q.try_reserve(), kInvalid);
  q.release();
  index = q.try_reserve();
  ASSERT_NE(index, kInvalid);
  *q[index] = 3;
  q.publish(index);
  EXPECT_EQ(value_of(q.read()), 3);
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, BatchReserveWrapsAround) {
  int_queue q(8);
  expect_batch_wraps(q, q);
}

TEST(SpscQueueTests, ReadLastDropsBacklog) {
  int_queue q(8);
  for (int i = 1; i <= 5; ++i) {
    push(q, i);
  }
  EXPECT_EQ(value_of(q.read_last()), 5);
  EXPECT_EQ(q.read(), nullptr);
  EXPECT_EQ(q.read_last(), nullptr);
}

TEST(SpscQueueTests, ReadLastFreesBacklogImmediately) {
  int_queue q(4);
  for (int i = 1; i <= 4; ++i) {
    push(q, i);
  }
  EXPECT_EQ(q.try_reserve(), kInvalid);

  // Everything but the returned item goes back to the producer right away.
  EXPECT_EQ(value_of(q.read_last()), 4);
  const auto index = q.try_reserve(3);
  ASSERT_NE(index, kInvalid);
  EXPECT_EQ(q.try_reserve(), kInvalid);
  for (uint32_t j = 0; j < 3; ++j) {
    *q[index + j] = 5 + static_cast<int>(j);
  }
  q.publish(index, 3);

  EXPECT_EQ(value_of(q.read()), 5);
  EXPECT_EQ(value_of(q.read()), 6);
  EXPECT_EQ(value_of(q.read()), 7);
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, ReadLastWithNothingNewReleasesHeldSlot) {
  int_queue q(2);
  push(q, 1);
  push(q, 2);
  EXPECT_EQ(value_of(q.read_last()), 2);
  EXPECT_EQ(q.try_reserve(2), kInvalid);  // slot of 2 is still held
  EXPECT_EQ(q.read_last(), nullptr);
  EXPECT_NE(q.try_reserve(2), kInvalid);
}

TEST(SpscQueueTests, ReadContinuesAfterReadLast) {
  int_queue q(8);
  push(q, 1);
  push(q, 2);
  EXPECT_EQ(value_of(q.read_last()), 2);
  push(q, 3);
  push(q, 4);
  EXPECT_EQ(value_of(q.read()), 3);
  EXPECT_EQ(value_of(q.read()), 4);
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, ReadLastReportsDropped) {
  int_queue q(8);
  uint64_t dropped = 99;
  EXPECT_EQ(q.read_last(dropped), nullptr);
  EXPECT_EQ(dropped, 0u);

  for (int i = 1; i <= 5; ++i) {
    push(q, i);
  }
  EXPECT_EQ(value_of(q.read_last(dropped)), 5);
  EXPECT_EQ(dropped, 4u);  // 1..4

  dropped = 99;
  EXPECT_EQ(q.read_last(dropped), nullptr);
  EXPECT_EQ(dropped, 0u);

  push(q, 6);
  EXPECT_EQ(value_of(q.read_last(dropped)), 6);
  EXPECT_EQ(dropped, 0u);

  // An item already handed out by read() is not counted as dropped.
  push(q, 7);
  push(q, 8);
  push(q, 9);
  EXPECT_EQ(value_of(q.read()), 7);
  EXPECT_EQ(value_of(q.read_last(dropped)), 9);
  EXPECT_EQ(dropped, 1u);  // 8
}

TEST(SpscQueueTests, ReadAtSkipsToIndex) {
  int_queue q(8);
  for (int i = 1; i <= 5; ++i) {
    push(q, i);  // index i - 1
  }
  uint64_t dropped = 99;
  EXPECT_EQ(value_of(q.read_at(2, dropped)), 3);
  EXPECT_EQ(dropped, 2u);  // 1, 2
  EXPECT_EQ(value_of(q.read()), 4);
  EXPECT_EQ(value_of(q.read_at(4, dropped)), 5);
  EXPECT_EQ(dropped, 0u);
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, ReadAtFreesSkippedSlotsImmediately) {
  int_queue q(4);
  for (int i = 0; i < 4; ++i) {
    push(q, i);
  }
  EXPECT_EQ(q.try_reserve(), kInvalid);

  // Slots 0 and 1 go back to the producer right away; 2 is held, 3 is unread.
  EXPECT_EQ(value_of(q.read_at(2)), 2);
  EXPECT_EQ(q.try_reserve(2), 4u);
  EXPECT_EQ(q.try_reserve(), kInvalid);
}

TEST(SpscQueueTests, ReadAtUnpublishedReturnsNullAndKeepsCursor) {
  int_queue q(8);
  push(q, 0);
  push(q, 1);
  uint64_t dropped = 99;
  EXPECT_EQ(q.read_at(3, dropped), nullptr);
  EXPECT_EQ(dropped, 0u);
  EXPECT_EQ(q.read_at(kInvalid), nullptr);
  EXPECT_EQ(value_of(q.read()), 0);

  push(q, 2);
  push(q, 3);
  EXPECT_EQ(value_of(q.read_at(3, dropped)), 3);
  EXPECT_EQ(dropped, 2u);  // 1, 2
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, ReadAtBehindCursorReturnsNullAndReleasesHeldSlot) {
  int_queue q(4);
  for (int i = 0; i < 4; ++i) {
    push(q, i);
  }
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(value_of(q.read()), i);
  }
  EXPECT_EQ(q.try_reserve(3), kInvalid);  // slot of 2 is still held

  // A slot behind the cursor may already belong to the producer, so it is refused, and the
  // held one is handed back like any other read call would.
  uint64_t dropped = 99;
  EXPECT_EQ(q.read_at(1, dropped), nullptr);
  EXPECT_EQ(dropped, 0u);
  EXPECT_EQ(q.read_at(2), nullptr);
  EXPECT_EQ(q.try_reserve(3), 4u);
  EXPECT_EQ(value_of(q.read()), 3);
}

TEST(SpscQueueTests, ReadAtCursorActsAsRead) {
  int_queue q(4);
  push(q, 10);
  push(q, 11);
  EXPECT_EQ(value_of(q.read()), 10);
  uint64_t dropped = 99;
  const int* p = q.read_at(1, dropped);
  EXPECT_EQ(p, q[1]);
  EXPECT_EQ(value_of(p), 11);
  EXPECT_EQ(dropped, 0u);
  EXPECT_EQ(q.read(), nullptr);
}

TEST(SpscQueueTests, ResetEmptiesQueue) {
  int_queue q(4);
  push(q, 1);
  push(q, 2);
  EXPECT_EQ(value_of(q.read()), 1);
  q.reset();
  EXPECT_EQ(q.read(), nullptr);
  EXPECT_EQ(q.read_last(), nullptr);
  EXPECT_EQ(q.try_reserve(4), 0u);
}

namespace {
struct no_relax_traits : slick::spsc_queue_traits {
  static constexpr bool enable_cpu_relax = false;
};
}  // namespace

TEST(SpscQueueTests, TraitsWithoutCpuRelax) {
  slick::spsc_queue<uint64_t, no_relax_traits> q(4);
  expect_lossless_fifo(q, q, 1 << 16);
}

TEST(SpscQueueTests, ConcurrentLosslessFifoTinyRing) {
  slick::spsc_queue<uint64_t> q(4);
  expect_lossless_fifo(q, q, 1 << 20);
}

TEST(SpscQueueTests, ConcurrentLosslessFifo) {
  slick::spsc_queue<uint64_t> q(1024);
  expect_lossless_fifo(q, q, 1 << 20);
}

TEST(SpscQueueTests, ConcurrentReadLastNeverTornOrStale) {
  // The producer may not overwrite a slot the consumer still holds, so a held item must
  // stay intact while the producer runs. Every value is either returned or counted by
  // read_last's or read_at's dropped, exactly once. Each value is its own index, so
  // read_at must return exactly the item it was asked for.
  struct item {
    uint64_t a;
    uint64_t b;
  };
  constexpr uint64_t kCount = 1 << 18;
  slick::spsc_queue<item> q(8);
  std::thread writer([&] {
    for (uint64_t i = 0; i < kCount; ++i) {
      const auto index = q.reserve();
      *q[index] = item{i, ~i};
      q.publish(index);
    }
  });

  uint64_t torn = 0;
  uint64_t miscounted = 0;
  uint64_t next = 0;  // oldest value neither returned nor dropped yet
  for (uint64_t call = 0; next < kCount; ++call) {
    uint64_t dropped = 0;
    uint64_t at = kCount;  // index asked of read_at, kCount for the other calls
    const item* p = nullptr;
    if (call % 3 == 0) {
      dropped = kCount;  // must be overwritten
      p = q.read_last(dropped);
    } else if (call % 3 == 1) {
      at = next + (call / 3) % 4;  // the read cursor is always at next
      dropped = kCount;
      p = q.read_at(at, dropped);
    } else {
      p = q.read();
    }
    if (!p) {
      miscounted += dropped != 0;
      continue;
    }
    const item first = *p;
    for (int spin = 0; spin < 16; ++spin) {
      slick::detail::cpu_pause();
    }
    torn += (first.b != ~first.a) || (p->a != first.a) || (p->b != first.b);
    miscounted += first.a != next + dropped;
    miscounted += at != kCount && first.a != at;
    next = first.a + 1;
  }
  writer.join();
  EXPECT_EQ(torn, 0u);
  EXPECT_EQ(miscounted, 0u);
}

/// Same fixture, own suite name, so SPSC and slick::queue shm tests do not collide.
class SpscShmTests : public ShmTests {};

namespace {
struct alignas(128) wide_item {
  uint64_t value;
};
}  // namespace

TEST_F(SpscShmTests, CreatorAndAttacherShareData) {
  int_queue producer(8, shm("spsc_share"));
  EXPECT_TRUE(producer.use_shm());
  EXPECT_TRUE(producer.own_buffer());
  EXPECT_STREQ(producer.shm_name(), "spsc_share");
  EXPECT_EQ(raw_marker("spsc_share"), 0x534C5330u);  // 'SLS0'

  int_queue consumer(shm("spsc_share"));
  EXPECT_FALSE(consumer.own_buffer());
  EXPECT_EQ(consumer.size(), 8u);

  push(producer, 1);
  push(producer, 2);
  push(producer, 3);
  EXPECT_EQ(value_of(consumer.read()), 1);
  EXPECT_EQ(value_of(consumer.read_last()), 3);
  EXPECT_EQ(consumer.read(), nullptr);
}

TEST_F(SpscShmTests, CreatorOpeningExistingSegmentJoinsIt) {
  int_queue first(8, shm("spsc_join"));
  int_queue second(8, shm("spsc_join"));
  EXPECT_TRUE(first.own_buffer());
  EXPECT_FALSE(second.own_buffer());
  push(first, 7);
  EXPECT_EQ(value_of(second.read()), 7);
}

TEST_F(SpscShmTests, SizeMismatchThrows) {
  int_queue creator(8, shm("spsc_size_mismatch"));
  auto message = attach_failure_message([&] { (void)int_queue(16, shm("spsc_size_mismatch")); });
  EXPECT_NE(message.find("size mismatch"), std::string::npos) << "actual: " << message;
}

TEST_F(SpscShmTests, ElementSizeMismatchThrows) {
  int_queue creator(8, shm("spsc_element_mismatch"));
  auto message = attach_failure_message(
      [&] { (void)slick::spsc_queue<double>(8, shm("spsc_element_mismatch")); });
  EXPECT_NE(message.find("element size mismatch"), std::string::npos) << "actual: " << message;
  message = attach_failure_message(
      [&] { (void)slick::spsc_queue<double>(shm("spsc_element_mismatch")); });
  EXPECT_NE(message.find("element size mismatch"), std::string::npos) << "actual: " << message;
}

TEST_F(SpscShmTests, AttachingMissingSegmentThrows) {
  auto message = attach_failure_message([&] { (void)int_queue(shm("spsc_missing")); });
  EXPECT_NE(message.find("Failed to open shared memory"), std::string::npos) << "actual: " << message;
}

TEST_F(SpscShmTests, QueueTypesRejectEachOtherByMarker) {
  // Both types keep init_state and the marker at the same offsets, so a mismatch fails
  // on the marker right away instead of after the 2s readiness timeout.
  int_queue spsc(8, shm("spsc_vs_queue"));
  slick::queue<int> mpmc(8, shm("queue_vs_spsc"));

  const auto start = std::chrono::steady_clock::now();
  auto message = attach_failure_message([&] { (void)slick::queue<int>(shm("spsc_vs_queue")); });
  EXPECT_NE(message.find("holds a slick::spsc_queue"), std::string::npos) << "actual: " << message;
  message = attach_failure_message([&] { (void)slick::queue<int>(8, shm("spsc_vs_queue")); });
  EXPECT_NE(message.find("holds a slick::spsc_queue"), std::string::npos) << "actual: " << message;

  message = attach_failure_message([&] { (void)int_queue(shm("queue_vs_spsc")); });
  EXPECT_NE(message.find("holds a slick::queue"), std::string::npos) << "actual: " << message;
  message = attach_failure_message([&] { (void)int_queue(8, shm("queue_vs_spsc")); });
  EXPECT_NE(message.find("holds a slick::queue"), std::string::npos) << "actual: " << message;
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
}

TEST_F(SpscShmTests, UnknownFeatureBitRejected) {
  int_queue creator(8, shm("spsc_unknown_feature"));
  set_raw_marker("spsc_unknown_feature", 0x534C5330u | 0x1u);
  auto message = attach_failure_message([&] { (void)int_queue(shm("spsc_unknown_feature")); });
  EXPECT_NE(message.find("unknown spsc_queue layout features"), std::string::npos)
      << "actual: " << message;
}

TEST_F(SpscShmTests, ReattachedPeersResumeFromSharedCursors) {
  // The consumer creates the segment, so it stays alive on Windows while producers come
  // and go.
  auto consumer = std::make_unique<int_queue>(8, shm("spsc_resume"));
  {
    int_queue producer(shm("spsc_resume"));
    push(producer, 1);
    push(producer, 2);
  }
  int_queue producer(shm("spsc_resume"));
  push(producer, 3);
  push(producer, 4);

  EXPECT_EQ(value_of(consumer->read()), 1);
  EXPECT_EQ(value_of(consumer->read()), 2);  // releases 1, holds 2
  consumer = std::make_unique<int_queue>(shm("spsc_resume"));

  // The slot held when the old consumer went away is delivered again.
  EXPECT_EQ(value_of(consumer->read()), 2);
  EXPECT_EQ(value_of(consumer->read()), 3);
  EXPECT_EQ(value_of(consumer->read()), 4);
  EXPECT_EQ(consumer->read(), nullptr);
}

TEST_F(SpscShmTests, ConcurrentLosslessFifoAcrossMappings) {
  slick::spsc_queue<uint64_t> producer(64, shm("spsc_stress"));
  slick::spsc_queue<uint64_t> consumer(shm("spsc_stress"));
  expect_lossless_fifo(producer, consumer, 1 << 20);
}

TEST_F(SpscShmTests, BatchReserveWrapsAcrossMappings) {
  int_queue producer(8, shm("spsc_batch_wrap"));
  int_queue consumer(shm("spsc_batch_wrap"));
  expect_batch_wraps(producer, consumer);
}

TEST_F(SpscShmTests, ResetOnShmQueueNeedsPeerReattach) {
  int_queue producer(4, shm("spsc_reset"));
  auto consumer = std::make_unique<int_queue>(shm("spsc_reset"));
  push(producer, 1);
  push(producer, 2);
  EXPECT_EQ(value_of(consumer->read()), 1);

  // reset() rewinds the shared cursors, and a peer only picks them up by reattaching.
  producer.reset();
  consumer = std::make_unique<int_queue>(shm("spsc_reset"));
  EXPECT_EQ(consumer->read(), nullptr);
  EXPECT_EQ(consumer->read_last(), nullptr);

  for (int i = 0; i < 4; ++i) {
    push(producer, 10 + i);  // the whole ring is free again
  }
  EXPECT_EQ(producer.try_reserve(), kInvalid);
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(value_of(consumer->read()), 10 + i);
  }
  EXPECT_EQ(consumer->read(), nullptr);
}

TEST_F(SpscShmTests, DataArrayAlignedForOverAlignedT) {
  slick::spsc_queue<wide_item> creator(2, shm("spsc_wide"));
  slick::spsc_queue<wide_item> peer(shm("spsc_wide"));
  for (uint64_t i = 0; i < 2; ++i) {
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(creator[i]) % alignof(wide_item), 0u);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(peer[i]) % alignof(wide_item), 0u);
  }
}

TEST_F(SpscShmTests, RemoveShmUnlinksNameButKeepsMappings) {
  int_queue local(4);
  EXPECT_FALSE(local.remove_shm());

  int_queue coordinator(4, shm("spsc_remove"));
  int_queue peer(shm("spsc_remove"));
  EXPECT_TRUE(coordinator.remove_shm());
  push(coordinator, 5);
  EXPECT_EQ(value_of(peer.read()), 5);

#if !defined(_WIN32)
  EXPECT_FALSE(slick::shm::shared_memory::exists("spsc_remove"));
  int_queue fresh(4, shm("spsc_remove"));
  EXPECT_TRUE(fresh.own_buffer());
  EXPECT_EQ(fresh.read(), nullptr);
#endif
}
