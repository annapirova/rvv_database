#include "FastBPlusTree.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <numeric>
#include <random>
#include <vector>

namespace {

// Сверяем все пары (ключ, значение) в дереве с эталонным std::map.
template <typename Key>
void ExpectMatchesMap(FastBPlusTree<Key>& tree, const std::map<Key, uint64_t>& expected) {
  for (const auto& [key, value] : expected) {
    uint64_t* found = tree.search(key);
    ASSERT_NE(found, nullptr) << "missing key " << key;
    EXPECT_EQ(*found, value) << "wrong value for key " << key;
  }

  if (!expected.empty()) {
    std::vector<uint64_t> all = tree.range_search(expected.begin()->first, expected.rbegin()->first);
    std::vector<uint64_t> wanted;
    wanted.reserve(expected.size());
    for (const auto& [key, value] : expected) {
      wanted.push_back(value);
    }
    EXPECT_EQ(all, wanted);
  }
}

}  // namespace

TEST(FastBPlusTreeTest, EmptyTreeSearchAndRangeReturnNothing) {
  FastBPlusTree<int64_t> tree;
  EXPECT_EQ(tree.search(0), nullptr);
  EXPECT_EQ(tree.search(-42), nullptr);
  EXPECT_TRUE(tree.range_search(-100, 100).empty());
  EXPECT_FALSE(tree.erase(0));
}

TEST(FastBPlusTreeTest, InsertAndSearchSingleKey) {
  FastBPlusTree<int64_t> tree;
  tree.insert(7, 700);
  uint64_t* found = tree.search(7);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(*found, 700u);
  EXPECT_EQ(tree.search(8), nullptr);
  EXPECT_EQ(tree.search(6), nullptr);
}

TEST(FastBPlusTreeTest, UpdateExistingKeyDoesNotDuplicate) {
  FastBPlusTree<int64_t> tree;
  tree.insert(10, 100);
  tree.insert(10, 999);
  uint64_t* found = tree.search(10);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(*found, 999u);

  // Ключ 10 должен встретиться ровно один раз при обходе диапазона
  std::vector<uint64_t> vals = tree.range_search(0, 20);
  ASSERT_EQ(vals.size(), 1u);
  EXPECT_EQ(vals[0], 999u);
}

TEST(FastBPlusTreeTest, UpdateExistingKeyInFullLeaf) {
  FastBPlusTree<int64_t> tree;
  // Заполняем первый лист ровно до N = 16 ключей
  for (int64_t k = 0; k < 16; ++k) {
    tree.insert(k, static_cast<uint64_t>(k));
  }
  tree.insert(5, 5555);  // обновление в полном листе не должно вызывать split
  uint64_t* found = tree.search(5);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(*found, 5555u);
  EXPECT_EQ(tree.range_search(0, 15).size(), 16u);
}

TEST(FastBPlusTreeTest, SequentialInsertTriggersLeafAndInternalSplits) {
  constexpr int64_t kCount = 2000;
  FastBPlusTree<int64_t> tree;
  std::map<int64_t, uint64_t> expected;

  for (int64_t k = 0; k < kCount; ++k) {
    tree.insert(k, static_cast<uint64_t>(k * 3));
    expected[k] = static_cast<uint64_t>(k * 3);
  }

  ExpectMatchesMap(tree, expected);
}

TEST(FastBPlusTreeTest, ReverseInsert) {
  constexpr int64_t kCount = 1000;
  FastBPlusTree<int64_t> tree;
  std::map<int64_t, uint64_t> expected;

  for (int64_t k = kCount - 1; k >= 0; --k) {
    tree.insert(k, static_cast<uint64_t>(k * 2));
    expected[k] = static_cast<uint64_t>(k * 2);
  }

  ExpectMatchesMap(tree, expected);
}

TEST(FastBPlusTreeTest, RandomInsertMatchesStdMap) {
  constexpr int kCount = 3000;
  std::vector<int64_t> keys(kCount);
  std::iota(keys.begin(), keys.end(), 0);

  std::mt19937 rng(12345);
  std::shuffle(keys.begin(), keys.end(), rng);

  FastBPlusTree<int64_t> tree;
  std::map<int64_t, uint64_t> expected;
  for (int64_t k : keys) {
    uint64_t value = static_cast<uint64_t>(k) * 7 + 1;
    tree.insert(k, value);
    expected[k] = value;
  }

  ExpectMatchesMap(tree, expected);
}

TEST(FastBPlusTreeTest, NegativeAndMixedKeys) {
  FastBPlusTree<int32_t> tree;
  std::map<int32_t, uint64_t> expected;
  for (int32_t k = -100; k <= 100; ++k) {
    tree.insert(k, static_cast<uint64_t>(k + 1000));
    expected[k] = static_cast<uint64_t>(k + 1000);
  }
  ExpectMatchesMap(tree, expected);
}

TEST(FastBPlusTreeTest, RangeSearchAcrossMultipleLeavesAndBoundaries) {
  FastBPlusTree<int64_t> tree;
  for (int64_t k = 0; k < 200; ++k) {
    tree.insert(k, static_cast<uint64_t>(k));
  }

  // Диапазон пересекает несколько листьев (лист держит N = 16 ключей)
  std::vector<uint64_t> mid = tree.range_search(10, 45);
  ASSERT_EQ(mid.size(), 36u);
  for (size_t i = 0; i < mid.size(); ++i) {
    EXPECT_EQ(mid[i], 10u + i);
  }

  // Граничные точечные диапазоны
  EXPECT_EQ(tree.range_search(0, 0), (std::vector<uint64_t>{0}));
  EXPECT_EQ(tree.range_search(199, 199), (std::vector<uint64_t>{199}));
  EXPECT_EQ(tree.range_search(15, 16), (std::vector<uint64_t>{15, 16}));  // граница двух листьев

  // Диапазоны вне дерева
  EXPECT_TRUE(tree.range_search(-10, -1).empty());
  EXPECT_TRUE(tree.range_search(200, 300).empty());
  EXPECT_TRUE(tree.range_search(50, 10).empty());
}

TEST(FastBPlusTreeTest, EraseExistingAndMissingKeys) {
  FastBPlusTree<int64_t> tree;
  for (int64_t k = 0; k < 100; ++k) {
    tree.insert(k, static_cast<uint64_t>(k));
  }

  EXPECT_FALSE(tree.erase(999));
  EXPECT_FALSE(tree.erase(-1));

  // Удаляем время от времени (текущая реализация удаляет из листа без rebalance)
  std::map<int64_t, uint64_t> expected;
  for (int64_t k = 0; k < 100; ++k) {
    expected[k] = static_cast<uint64_t>(k);
  }
  for (int64_t k = 5; k < 95; k += 3) {
    EXPECT_TRUE(tree.erase(k));
    EXPECT_EQ(tree.search(k), nullptr);
    expected.erase(k);
  }

  ExpectMatchesMap(tree, expected);
}

TEST(FastBPlusTreeTest, EraseAllThenReinsert) {
  FastBPlusTree<int64_t> tree;
  for (int64_t k = 0; k < 50; ++k) {
    tree.insert(k, static_cast<uint64_t>(k));
  }
  for (int64_t k = 0; k < 50; ++k) {
    EXPECT_TRUE(tree.erase(k));
  }
  for (int64_t k = 0; k < 50; ++k) {
    EXPECT_EQ(tree.search(k), nullptr);
  }

  for (int64_t k = 0; k < 50; ++k) {
    tree.insert(k, static_cast<uint64_t>(k + 1000));
  }
  for (int64_t k = 0; k < 50; ++k) {
    uint64_t* found = tree.search(k);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(*found, static_cast<uint64_t>(k + 1000));
  }
}

// Чередование вставок и удалений на одном и том же ключевом пространстве:
// проверяем соответствие std::map после КАЖДОЙ операции и полный range_search
// периодически, чтобы поймать расхождения разделителей листьев после erase.
TEST(FastBPlusTreeTest, InterleavedInsertEraseStressMatchesStdMap) {
  constexpr int64_t kKeySpace = 2048;
  constexpr size_t kOperations = 20000;
  constexpr size_t kFullCheckPeriod = 500;

  FastBPlusTree<int64_t> tree;
  std::map<int64_t, uint64_t> expected;
  std::mt19937 rng(20261227);
  std::uniform_int_distribution<int64_t> key_dist(0, kKeySpace - 1);

  for (size_t op = 0; op < kOperations; ++op) {
    const int64_t key = key_dist(rng);
    const uint64_t value = static_cast<uint64_t>(op) * 13 + 7;
    const bool do_insert = (rng() % 100) < 55;

    if (do_insert) {
      tree.insert(key, value);
      expected[key] = value;
      const uint64_t* found = tree.search(key);
      ASSERT_NE(found, nullptr) << "insert op " << op << ", key " << key;
      EXPECT_EQ(*found, value) << "insert op " << op << ", key " << key;
    } else {
      EXPECT_EQ(tree.erase(key), expected.erase(key) != 0)
          << "erase op " << op << ", key " << key;
      EXPECT_EQ(tree.search(key), nullptr) << "erase op " << op << ", key " << key;
    }

    if (op % kFullCheckPeriod == 0) {
      ExpectMatchesMap(tree, expected);
    }
  }

  ExpectMatchesMap(tree, expected);

  // Полностью опустошаем дерево и проверяем повторную вставку после удалений.
  for (const auto& [key, value] : expected) {
    EXPECT_TRUE(tree.erase(key));
    EXPECT_EQ(tree.search(key), nullptr);
  }
  EXPECT_TRUE(tree.range_search(0, kKeySpace).empty());

  for (int64_t key = 0; key < 128; ++key) {
    tree.insert(key, static_cast<uint64_t>(key + 100000));
  }
  for (int64_t key = 0; key < 128; ++key) {
    const uint64_t* found = tree.search(key);
    ASSERT_NE(found, nullptr) << "reinsert key " << key;
    EXPECT_EQ(*found, static_cast<uint64_t>(key + 100000));
  }
  EXPECT_EQ(tree.range_search(0, 127).size(), 128u);
}
