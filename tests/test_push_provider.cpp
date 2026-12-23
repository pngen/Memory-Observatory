// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0

#include <memory>

#include "framework.hpp"
#include "memory_observatory/observatory.h"
#include "memory_observatory/provider.h"
#include "memory_observatory/sampler.h"

using namespace memory_observatory;

TEST(regression_a_pushed_sample_is_observed_once) {
  Observatory obs;
  Sampler sampler(obs);
  std::shared_ptr<Provider> push = make_push_provider("push");
  REQUIRE(sampler.add_provider(push).ok());
  Provider::Sample sample;
  sample.kind = MemoryKind::kLive;
  sample.gauge_value = 42.0;
  CHECK(push_sample(*push, sample));
  CHECK(!push_sample(*make_synthetic_provider("s", 0, DomainKind::kHostRam), sample));
  (void)sampler.collect_once();
  (void)sampler.collect_once();
  CHECK_EQ(obs.retained_count(), 1u);
}
