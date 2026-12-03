/**
 * @file tests/unit/platform/linux/test_pipewire_buffer_pool.cpp
 * @brief Exercise PipeWire buffer replacement and concurrent retained frames.
 */
#include "../../../tests_common.h"

#include <src/platform/linux/pipewire_buffer_pool.h>

TEST(PipeWireBufferPool, InvalidatedLoanCannotReturnNewBufferAtSameAddress) {
  pipewire::buffer_pool_t pool;
  pw_buffer storage {};
  pipewire::buffer_pool_t::loan_t old_loan, new_loan;
  pool.add(storage);
  EXPECT_TRUE(pool.lend(storage, old_loan));
  pool.remove(storage);
  pool.add(storage);
  EXPECT_TRUE(pool.lend(storage, new_loan));
  EXPECT_EQ(pool.release(old_loan), nullptr);
  EXPECT_EQ(pool.release(new_loan), &storage);
  EXPECT_EQ(pool.release(new_loan), nullptr);
}

TEST(PipeWireBufferPool, CopyFinalProducerBufferWhileOtherClientsRetainFrames) {
  pipewire::buffer_pool_t pool;
  pw_buffer buffers[3] {};
  for (auto &buffer : buffers) pool.add(buffer);
  pipewire::buffer_pool_t::loan_t first, second, last;
  EXPECT_FALSE(pool.lend(buffers[0], first));
  EXPECT_FALSE(pool.lend(buffers[1], second));
  EXPECT_TRUE(pool.lend(buffers[2], last));
  EXPECT_EQ(pool.release(last), &buffers[2]);
  EXPECT_TRUE(pool.lend(buffers[2], last));
  EXPECT_EQ(pool.release(last), &buffers[2]);
  EXPECT_EQ(pool.release(first), &buffers[0]);
  EXPECT_FALSE(pool.lend(buffers[2], last));
  EXPECT_EQ(pool.release(second), &buffers[1]);
  EXPECT_EQ(pool.release(last), &buffers[2]);
}
