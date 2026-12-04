// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <memory>
#include "quixote/c_abi.h"

struct CCounts {
  std::atomic<int> schemas{0}, arrays{0}, streams{0}, pulls{0};
};
// Independent producer: root offset 1; child offsets 1 and 6.
void ProduceSchema(ArrowSchema*, std::shared_ptr<CCounts>);
void ProduceArray(ArrowArray*, std::shared_ptr<CCounts>);
void ProduceStream(ArrowArrayStream*, std::shared_ptr<CCounts>, bool malformed = false);
