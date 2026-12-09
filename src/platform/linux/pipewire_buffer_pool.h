/**
 * @file src/platform/linux/pipewire_buffer_pool.h
 * @brief Track dequeued producer buffers until their consumers finish reading.
 */
#pragma once

#include <cstddef>
#include <pipewire/stream.h>

namespace pipewire {
  // All accesses take place under the stream's thread-loop lock. PipeWire
  // may remove a buffer during renegotiation, even with an outstanding loan.
  class buffer_pool_t {
  public:
    struct loan_t {
      pw_buffer *buffer = nullptr;
    };

    void add(pw_buffer &buffer) {
      buffer.user_data = nullptr;
      ++count;
    }

    void remove(pw_buffer &buffer) {
      --count;
      if (auto *loan = static_cast<loan_t *>(buffer.user_data)) {
        release(*loan);
      }
    }

    // The last available buffer needs a completed copy before publishing.
    bool lend(pw_buffer &buffer, loan_t &loan) {
      loan.buffer = &buffer;
      buffer.user_data = &loan;
      return ++lent >= count;
    }

    pw_buffer *release(loan_t &loan) {
      pw_buffer *buffer = loan.buffer;
      if (buffer) {
        --lent;
        buffer->user_data = nullptr;
        loan.buffer = nullptr;
      }
      return buffer;
    }

  private:
    std::size_t count = 0;
    std::size_t lent = 0;
  };
}  // namespace pipewire
