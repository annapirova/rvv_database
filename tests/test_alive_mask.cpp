#include <gtest/gtest.h>
#include "AliveMask.h"

#include <cstddef>
#include <vector>

TEST(AliveMaskTest, ByteStorageAndInitialState) {
  AliveMask<64> mask;
  EXPECT_EQ(AliveMask<64>::byte_count(), 8u);
  EXPECT_EQ(mask.bytes().size(), 8u);
  EXPECT_EQ(mask.data(), mask.bytes().data());
  EXPECT_TRUE(mask.none());
  EXPECT_FALSE(mask.any());
  EXPECT_FALSE(mask.all());
  EXPECT_EQ(mask.count(), 0u);
  mask.set_range(0);
  EXPECT_TRUE(mask.set_positions().empty());
}

TEST(AliveMaskTest, SetClearTestAcrossByteBoundaries) {
  AliveMask<64> mask;
  for (size_t row : {0u, 7u, 8u, 15u, 63u}) {
    EXPECT_FALSE(mask.test(row));
    mask.set(row);
    EXPECT_TRUE(mask.test(row));
  }
  EXPECT_EQ(mask.count(), 5u);
  EXPECT_EQ(mask.set_positions(), (std::vector<size_t>{0, 7, 8, 15, 63}));

  EXPECT_TRUE(mask.exchange(7, false));   // предыдущее состояние: живо
  EXPECT_FALSE(mask.exchange(7, false));  // предыдущее состояние: уже мертво
  EXPECT_FALSE(mask.test(7));
  EXPECT_EQ(mask.count(), 4u);

  EXPECT_EQ(mask.byte_index(9), 1u);
  EXPECT_EQ(mask.bit_mask(9), std::byte{0x02});
}

TEST(AliveMaskTest, SetRangeAndAll) {
  AliveMask<64> mask;
  mask.set_range(64);
  EXPECT_TRUE(mask.all());
  EXPECT_EQ(mask.count(), 64u);
  EXPECT_FALSE(mask.find_first_unset().has_value());

  mask.clear(31);
  EXPECT_FALSE(mask.all());
  EXPECT_EQ(mask.find_first_unset(), 31u);
  EXPECT_EQ(mask.find_first_set(32), 32u);

  mask.clear_all();
  EXPECT_TRUE(mask.none());
  EXPECT_EQ(mask.find_first_set(), std::nullopt);
  EXPECT_EQ(mask.find_first_unset(), 0u);
}

TEST(AliveMaskTest, FindFirstSetAndUnsetWithOffset) {
  AliveMask<64> mask;
  mask.set_range(10);
  for (size_t r = 20; r < 30; ++r) mask.set(r);

  EXPECT_EQ(mask.find_first_set(), 0u);
  EXPECT_EQ(mask.find_first_set(5), 5u);
  EXPECT_EQ(mask.find_first_set(10), 20u);
  EXPECT_EQ(mask.find_first_set(30), std::nullopt);
  EXPECT_EQ(mask.find_first_unset(), 10u);
  EXPECT_EQ(mask.find_first_unset(10), 10u);
  EXPECT_EQ(mask.find_first_unset(21), 30u);
  EXPECT_EQ(mask.find_first_unset(64), std::nullopt);
}

TEST(AliveMaskTest, NonByteAlignedCapacityIgnoresPaddingBits) {
  AliveMask<13> mask;
  EXPECT_EQ(AliveMask<13>::byte_count(), 2u);
  mask.set_range(13);
  EXPECT_TRUE(mask.all());
  EXPECT_EQ(mask.count(), 13u);
  EXPECT_FALSE(mask.find_first_unset().has_value());
  EXPECT_EQ(mask.find_first_set(12), 12u);
  EXPECT_EQ(mask.find_first_set(13), std::nullopt);
  EXPECT_THROW(mask.set(13), std::out_of_range);
}

TEST(AliveMaskTest, OutOfRangeThrows) {
  AliveMask<64> mask;
  EXPECT_THROW(mask.set(64), std::out_of_range);
  EXPECT_THROW(mask.clear(100), std::out_of_range);
  EXPECT_THROW(mask.test(64), std::out_of_range);
  EXPECT_THROW(mask.set_range(65), std::out_of_range);
}
