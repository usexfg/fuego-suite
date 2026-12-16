#pragma once

#include <algorithm>
#include <cstddef>

namespace Common {

template <typename Container>
void growCapacityTowards(Container& container, size_t declaredCount, size_t chunkElements) {
  if (container.size() == container.capacity()) {
    container.reserve(std::min(declaredCount, std::max(2 * container.capacity(), chunkElements)));
  }
}

}
