// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// The worker pool, one case for each promise that was once broken.

#include "contract_support.hpp"

#include "pathobs/worker.hpp"

#include <thread>

using namespace contract;

PATHOBS_TEST(worker, two_callers_can_shut_a_pool_down_at_once) {
  for (int round = 0; round < 300; ++round) {
    WorkerPool pool(4, 16);
    REQUIRE(pool.start().has_value());
    std::atomic<int> ready{0};
    const auto shut_down = [&pool, &ready]() {
      ready.fetch_add(1, std::memory_order_acq_rel);
      while (ready.load(std::memory_order_acquire) < 2) {
        std::this_thread::yield();
      }
      pool.shutdown(false);
    };
    std::thread other(shut_down);
    shut_down();
    // Whoever returns finds the workers gone.
    CHECK_EQ(pool.active(), 0u);
    other.join();
  }
}
