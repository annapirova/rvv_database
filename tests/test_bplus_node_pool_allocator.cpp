#include "BPlusNodePoolAllocator.h"
#include <gtest/gtest.h>

#include <cstdint>
#include <set>

namespace {

struct SmallNode {
  int key;
  char payload[8];
};

struct alignas(64) AlignedNode {
  int key;
  char payload[128];
};

}  // namespace

TEST(BPlusNodePoolAllocatorTest, AllocateReturnsAlignedNonNullNode) {
  BPlusNodePoolAllocator<AlignedNode, 4> pool;
  auto* node = pool.allocate();
  ASSERT_NE(node, nullptr);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(node) % alignof(AlignedNode), 0u);
  node->key = 42;
  EXPECT_EQ(node->key, 42);
  pool.deallocate(node);
}

TEST(BPlusNodePoolAllocatorTest, AllocateManyNodesAcrossPools) {
  constexpr size_t kNodesPerPool = 4;
  constexpr size_t kCount = 37;  // > 9 пулов, проверяет рост списка пулов

  BPlusNodePoolAllocator<SmallNode, kNodesPerPool> pool;
  std::set<SmallNode*> allocated;
  for (size_t i = 0; i < kCount; ++i) {
    auto* node = pool.allocate();
    ASSERT_NE(node, nullptr);
    EXPECT_TRUE(allocated.insert(node).second) << "duplicate address at i=" << i;
    EXPECT_EQ(reinterpret_cast<uintptr_t>(node) % alignof(SmallNode), 0u);
    node->key = static_cast<int>(i);
  }

  EXPECT_EQ(allocated.size(), kCount);
  for (auto* node : allocated) {
    EXPECT_GE(node->key, 0);
    EXPECT_LT(node->key, static_cast<int>(kCount));
    pool.deallocate(node);
  }
}

TEST(BPlusNodePoolAllocatorTest, DeallocateReturnsNodeToFreeList) {
  BPlusNodePoolAllocator<SmallNode, 2> pool;
  auto* first = pool.allocate();
  auto* second = pool.allocate();

  pool.deallocate(first);
  auto* reused = pool.allocate();
  EXPECT_EQ(reused, first);  // LIFO: свободный слот переиспользуется без нового пула
  EXPECT_NE(reused, second);
}

TEST(BPlusNodePoolAllocatorTest, FreeListReusesAllFreedNodesBeforeNewPool) {
  BPlusNodePoolAllocator<SmallNode, 3> pool;
  SmallNode* nodes[9];
  for (auto& node : nodes) {
    node = pool.allocate();
  }
  for (auto* node : nodes) {
    pool.deallocate(node);
  }

  // Повторно выделяем 9 узлов: все должны прийти из free list (без новых пулов)
  for (int i = 0; i < 9; ++i) {
    auto* reused = pool.allocate();
    EXPECT_NE(reused, nullptr);
    bool was_allocated = false;
    for (auto* old : nodes) {
      if (old == reused) was_allocated = true;
    }
    EXPECT_TRUE(was_allocated) << "unexpected new allocation at i=" << i;
  }
}

TEST(BPlusNodePoolAllocatorTest, NullDeallocateIsSafe) {
  BPlusNodePoolAllocator<SmallNode> pool;
  EXPECT_NO_THROW(pool.deallocate(nullptr));
}
