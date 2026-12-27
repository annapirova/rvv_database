#include <gtest/gtest.h>
#include "ColumnIndex.h"
#include "FixedString.h"

#include <cstdint>
#include <vector>

TEST(ColumnIndexTest, InsertFindAndRange) {
  MapColumnIndex<int32_t> index;
  index.insert(10, 5);
  index.insert(10, 1);
  index.insert(20, 2);
  index.insert(30, 0);

  EXPECT_EQ(index.size(), 4u);
  EXPECT_EQ(index.distinct_values(), 3u);
  EXPECT_EQ(index.find(10), (std::vector<size_t>{1, 5}));
  EXPECT_TRUE(index.find(999).empty());
  EXPECT_EQ(index.range(10, 20), (std::vector<size_t>{1, 5, 2}));
  EXPECT_EQ(index.range(15, 25), (std::vector<size_t>{2}));
  EXPECT_TRUE(index.range(20, 10).empty());
}

TEST(ColumnIndexTest, UpdateEraseAndClear) {
  MapColumnIndex<int64_t> index;
  index.insert(7, 0);
  index.insert(7, 3);
  EXPECT_TRUE(index.update(7, 8, 3));
  EXPECT_EQ(index.find(7), (std::vector<size_t>{0}));
  EXPECT_EQ(index.find(8), (std::vector<size_t>{3}));
  EXPECT_FALSE(index.update(99, 1, 0));

  EXPECT_TRUE(index.erase(7, 0));
  EXPECT_FALSE(index.erase(7, 0));
  EXPECT_FALSE(index.contains(7));
  EXPECT_EQ(index.size(), 1u);

  index.clear();
  EXPECT_TRUE(index.empty());
  EXPECT_EQ(index.distinct_values(), 0u);
}

TEST(ColumnIndexTest, FixedStringKeysAreOrdered) {
  MapColumnIndex<FixedString32> index;
  index.insert(FixedString32("beta"), 2);
  index.insert(FixedString32("alpha"), 1);
  index.insert(FixedString32("gamma"), 3);

  EXPECT_EQ(index.find(FixedString32("alpha")), (std::vector<size_t>{1}));
  EXPECT_EQ(index.range(FixedString32("alpha"), FixedString32("beta")), (std::vector<size_t>{1, 2}));
}
