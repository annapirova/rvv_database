#include <gtest/gtest.h>

#include "Chunk.h"
#include "Column.h"
#include "ColumnBlockPool.h"
#include "ColumnIndex.h"
#include "DataTypeTraits.h"
#include "PoolAllocator.h"
#include "Table.h"

#include <cstdio>
#include <cstdint>
#include <fstream>
#include <string>
#include <type_traits>
#include <vector>

TEST(DataTypeTraitsTest, CompileTimeBidirectionalMapping) {
    static_assert(std::is_same_v<ValueTypeAt<DataTypeOf<int32_t>::value>, int32_t>);
    static_assert(std::is_same_v<ValueTypeAt<DataTypeOf<int64_t>::value>, int64_t>);
    static_assert(std::is_same_v<ValueTypeAt<DataTypeOf<float>::value>, float>);
    static_assert(std::is_same_v<ValueTypeAt<DataTypeOf<FixedString32>::value>, FixedString32>);
    static_assert(std::is_same_v<ValueTypeAt<DataTypeOf<FixedString64>::value>, FixedString64>);
    static_assert(std::is_same_v<ValueTypeAt<DataTypeOf<FixedString128>::value>, FixedString128>);

    EXPECT_EQ(DataTypeOf<int32_t>::value, DataType::INT32);
    EXPECT_EQ(DataTypeOf<FixedString128>::value, DataType::FIXED_STRING128);
    EXPECT_EQ(data_type_size(DataType::INT32), sizeof(int32_t));
    EXPECT_EQ(data_type_size(DataType::FIXED_STRING64), sizeof(FixedString64));
    EXPECT_EQ(data_type_size(DataType::UNKNOWN), 0u);
    EXPECT_STREQ(data_type_name(DataType::FLOAT32), "FLOAT32");
    EXPECT_STREQ(data_type_name(DataType::UNKNOWN), "UNKNOWN");
    EXPECT_EQ(parse_data_type("  INT64 \r\n"), DataType::INT64);
    EXPECT_THROW(parse_data_type("UNKNOWN"), std::runtime_error);

    size_t visited = 0;
    visit_data_type(DataType::INT64, [&](auto type_tag) {
        using ValueType = typename decltype(type_tag)::type;
        if constexpr (std::is_same_v<ValueType, int64_t>) {
            ++visited;
        }
    });
    EXPECT_EQ(visited, 1u);
    EXPECT_THROW(visit_data_type(DataType::UNKNOWN, [](auto) {}), std::invalid_argument);
}

namespace {
struct TrackedObject {
    static inline int live_count = 0;
    int payload;
    explicit TrackedObject(int value) : payload(value) { ++live_count; }
    ~TrackedObject() { --live_count; }
};
}  // namespace

TEST(PoolAllocatorTest, GenericPoolConstructsAndDestroysObjects) {
    using Tracked = TrackedObject;
    Tracked::live_count = 0;
    {
        PoolAllocator<Tracked, 2> pool;
        Tracked* first = pool.create(10);
        Tracked* second = pool.create(20);
        EXPECT_EQ(Tracked::live_count, 2);
        EXPECT_EQ(first->payload, 10);
        EXPECT_EQ(second->payload, 20);

        pool.destroy(first);
        EXPECT_EQ(Tracked::live_count, 1);
        Tracked* reused = pool.create(30);
        EXPECT_EQ(reused, first);
        EXPECT_EQ(reused->payload, 30);
        EXPECT_EQ(pool.allocated_blocks(), 2u);
        pool.destroy(reused);
        pool.destroy(second);
    }
    EXPECT_EQ(Tracked::live_count, 0);
}

TEST(PoolAllocatorTest, AlignedBlockPoolAndTypedColumnPools) {
    AlignedBlockPool<sizeof(int32_t) * Column::MAX_ROWS, 4, Column::ALIGNMENT> raw_pool;
    void* block = raw_pool.allocate();
    ASSERT_NE(block, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(block) % Column::ALIGNMENT, 0u);
    raw_pool.deallocate(block);
    EXPECT_EQ(raw_pool.allocated_blocks(), 0u);

    TypedColumnPools pools;
    void* int_block = pools.acquire(DataType::INT32);
    void* str_block = pools.acquire(DataType::FIXED_STRING128);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(int_block) % Column::ALIGNMENT, 0u);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(str_block) % Column::ALIGNMENT, 0u);
    EXPECT_EQ(pools.allocated_blocks(), 2u);
    pools.release(DataType::INT32, int_block);
    pools.release(DataType::FIXED_STRING128, str_block);
    EXPECT_EQ(pools.allocated_blocks(), 0u);
}

TEST(TablePoolTest, MovePreservesColumnDataAndPoolOwnership) {
    Table source("movable");
    source.add_column("id", DataType::INT32);
    source.add_column("name", DataType::FIXED_STRING64);
    for (int i = 0; i < 100; ++i) {
        source.append_row({std::to_string(i), "row_" + std::to_string(i)});
    }
    const size_t allocated_before = source.column_pools().allocated_blocks();
    EXPECT_GT(allocated_before, 0u);

    Table destination = std::move(source);
    EXPECT_EQ(destination.get_name(), "movable");
    EXPECT_EQ(destination.alive_row_count(), 100u);
    EXPECT_EQ(destination.get_cell(42, 0), "42");
    EXPECT_EQ(destination.get_cell(42, 1), "row_42");
    EXPECT_EQ(destination.column_pools().allocated_blocks(), allocated_before);

    // Дальнейшие вставки после перемещения должны работать с тем же пулом
    destination.append_row({"1000", "after_move"});
    EXPECT_EQ(destination.get_cell(100, 1), "after_move");
}

TEST(ChunkZoneMapTest, MinMaxTrackOnlyAliveRows) {
    Chunk chunk({DataType::INT32});
    chunk.allocate_all_columns();
    for (int value : {10, 3, 7, 42, 5}) {
        chunk.append_row({std::to_string(value)});
    }
    EXPECT_EQ(chunk.min<int32_t>(), 3);
    EXPECT_EQ(chunk.max<int32_t>(), 42);
    EXPECT_TRUE(chunk.may_contain(0, "3", "7"));
    EXPECT_FALSE(chunk.may_contain(0, "100", "200"));

    EXPECT_TRUE(chunk.erase_row(3));  // удаляем 42
    EXPECT_EQ(chunk.min<int32_t>(), 3);
    EXPECT_EQ(chunk.max<int32_t>(), 10);
    EXPECT_FALSE(chunk.may_contain(0, "20", "30"));

    chunk.set_cell_from_string(1, 0, "-5");
    EXPECT_EQ(chunk.min<int32_t>(), -5);
    EXPECT_EQ(chunk.min_as_string(0), "-5");
    EXPECT_EQ(chunk.max_as_string(0), "10");

    chunk.compact();
    EXPECT_EQ(chunk.min<int32_t>(), -5);
    EXPECT_EQ(chunk.max<int32_t>(), 10);
}

TEST(ChunkZoneMapTest, SameTypeColumnsHaveIndependentMinMax) {
    Chunk chunk({DataType::INT32, DataType::INT32});
    chunk.allocate_all_columns();
    chunk.append_row({"10", "100"});
    chunk.append_row({"20", "200"});
    chunk.append_row({"30", "300"});
    EXPECT_EQ(chunk.min<int32_t>(0), 10);
    EXPECT_EQ(chunk.max<int32_t>(0), 30);
    EXPECT_EQ(chunk.min<int32_t>(1), 100);
    EXPECT_EQ(chunk.max<int32_t>(1), 300);
}

TEST(TableMinMaxAndFilterTest, ZoneMapsAggregateAcrossChunksAndPrune) {
    Table table("analytics");
    table.add_column("key", DataType::INT32);
    table.add_column("label", DataType::FIXED_STRING32);
    for (int i = 0; i < 200; ++i) {
        table.append_row({std::to_string(i * 2), "label_" + std::to_string(i)});
    }
    EXPECT_EQ(table.min<int32_t>(0), 0);
    EXPECT_EQ(table.max<int32_t>(0), 398);
    EXPECT_FALSE(table.min<float>(0).has_value());  // тип не совпадает со схемой
    EXPECT_EQ(table.min_as_string(0), "0");
    EXPECT_EQ(table.max_as_string(0), "398");

    EXPECT_TRUE(table.erase_row(0));    // удаляем ключ 0
    EXPECT_TRUE(table.erase_row(198));  // последняя живая строка (ключ 398)
    EXPECT_EQ(table.min<int32_t>(0), 2);
    EXPECT_EQ(table.max<int32_t>(0), 396);

    const auto filtered = table.filter_range(0, "100", "110");
    std::vector<size_t> expected;
    for (size_t row = 0; row < table.alive_row_count(); ++row) {
        const int value = std::stoi(table.get_cell(row, 0));
        if (value >= 100 && value <= 110) expected.push_back(row);
    }
    EXPECT_EQ(filtered, expected);
    EXPECT_FALSE(filtered.empty());
    for (const size_t row : filtered) {
        EXPECT_EQ(std::stoi(table.get_cell(row, 0)) % 2, 0);
    }
    EXPECT_TRUE(table.filter_range(0, "500", "600").empty());
    EXPECT_TRUE(table.filter_range(0, "10", "5").empty());
}

TEST(AttachedIndexTest, MultipleIndexesUpdateIncrementallyAndMatchFullRebuild) {
    Table table("multi_index");
    table.add_column("group", DataType::INT32);
    table.add_column("tag", DataType::FIXED_STRING32);
    const size_t group_index = table.attach_column_index<int32_t>(0);
    const size_t tag_index = table.attach_column_index<FixedString32>(1);
    ASSERT_EQ(table.attached_index_count(), 2u);

    for (int i = 0; i < 150; ++i) {
        table.append_row({std::to_string(i % 7), (i % 3 == 0) ? "hot" : "cold"});
    }
    EXPECT_EQ(table.attached_index_size(group_index), 150u);
    EXPECT_EQ(table.attached_index_size(tag_index), 150u);

    // Удаление в середине таблицы сдвигает плотные логические номера
    EXPECT_TRUE(table.erase_row(10));
    EXPECT_EQ(table.attached_index_size(group_index), 149u);
    EXPECT_EQ(table.attached_index_size(tag_index), 149u);

    // Вставка в «дыру» + обновление значения
    const size_t reused = table.append_row({"5", "hot"});
    EXPECT_EQ(reused, 10u);
    table.set_cell(20, 0, "42");
    table.set_cell(20, 1, "warm");
    EXPECT_EQ(table.find_by_index(group_index, "42"), (std::vector<size_t>{20}));
    EXPECT_EQ(table.find_by_index(tag_index, "warm"), (std::vector<size_t>{20}));

    // Проверяем инкрементальный индекс против полной перестройки
    auto rebuilt_group = table.build_column_index<int32_t>(0);
    auto rebuilt_tag = table.build_column_index<FixedString32>(1);
    EXPECT_EQ(table.find_by_index(group_index, "5"), rebuilt_group.find(5));
    EXPECT_EQ(table.range_by_index(group_index, "3", "5"), rebuilt_group.range(3, 5));
    EXPECT_EQ(table.find_by_index(tag_index, "hot"), rebuilt_tag.find(FixedString32("hot")));
    EXPECT_EQ(table.range_by_index(tag_index, "cold", "hot"),
              rebuilt_tag.range(FixedString32("cold"), FixedString32("hot")));

    for (size_t row = 0; row < table.alive_row_count(); ++row) {
        EXPECT_EQ(table.get_cell(row, 0), std::to_string(rebuilt_group.value_at(row)));
    }

    // Уплотнение физических слотов не меняет логические номера → индекс валиден
    table.compact();
    EXPECT_EQ(table.find_by_index(group_index, "42"), (std::vector<size_t>{20}));
    EXPECT_EQ(table.attached_index_size(group_index), table.alive_row_count());

    // Удаление колонки отсоединяет её индекс и сдвигает номера остальных
    table.remove_column("tag");
    EXPECT_EQ(table.attached_index_count(), 1u);
    EXPECT_EQ(table.attached_index_column(0), 0u);
    EXPECT_EQ(table.find_by_index(0, "42"), (std::vector<size_t>{20}));
}

TEST(AttachedIndexTest, SaveAndLoadKeepAttachedIndexesConsistent) {
    const std::string path = "test_index_roundtrip.csv";
    {
        Table table("indexed_io");
        table.add_column("id", DataType::INT32);
        table.add_column("note", DataType::FIXED_STRING64);
        const size_t index_slot = table.attach_column_index<int32_t>(0);
        for (int i = 0; i < 80; ++i) {
            table.append_row({std::to_string(i), "v;" + std::to_string(i)});
        }
        EXPECT_TRUE(table.erase_row(40));
        table.save_to_file(path);

        Table loaded("other");
        loaded.add_column("id", DataType::INT32);
        const size_t loaded_slot = loaded.attach_column_index<int32_t>(0);
        loaded.load_from_file(path);
        EXPECT_EQ(loaded.alive_row_count(), 79u);
        EXPECT_EQ(loaded.find_by_index(loaded_slot, "40"), table.find_by_index(index_slot, "40"));
        EXPECT_EQ(loaded.find_by_index(loaded_slot, "41"), table.find_by_index(index_slot, "41"));
        EXPECT_EQ(loaded.get_cell(40, 1), "v;41");
    }
    std::remove(path.c_str());
}

TEST(CanonicalFormatTest, ExportIsColumnOrientedAndRoundTripsEmptyCells) {
    const std::string path = "test_columnar_format.csv";
    {
        Table table("columnar");
        table.add_column("a", DataType::INT32);
        table.add_column("b", DataType::FIXED_STRING32);
        for (int i = 0; i < 70; ++i) {
            table.append_row({std::to_string(i), (i % 7 == 0) ? "" : ("s;" + std::to_string(i))});
        }
        table.save_to_file(path);
    }

    std::ifstream input(path);
    std::string line;
    ASSERT_TRUE(std::getline(input, line));
    EXPECT_EQ(line, "#InMemoryDB.Table v1");
    ASSERT_TRUE(std::getline(input, line));
    EXPECT_EQ(line, "columnar");
    ASSERT_TRUE(std::getline(input, line));
    EXPECT_EQ(line, "2");
    ASSERT_TRUE(std::getline(input, line));
    EXPECT_EQ(line, "a;b");
    ASSERT_TRUE(std::getline(input, line));
    EXPECT_EQ(line, "INT32;FIXED_STRING32");
    ASSERT_TRUE(std::getline(input, line));
    EXPECT_EQ(line, "70");
    // Первая строка данных — значения ТОЛЬКО колонки a (70 значений, перевод строки на 64-м)
    ASSERT_TRUE(std::getline(input, line));
    EXPECT_EQ(line.substr(0, 10), "0;1;2;3;4;");
    EXPECT_EQ(line.find("s;"), std::string::npos);

    Table loaded("reloaded");
    loaded.load_from_file(path);
    ASSERT_EQ(loaded.alive_row_count(), 70u);
    for (int i = 0; i < 70; ++i) {
        EXPECT_EQ(loaded.get_cell(static_cast<size_t>(i), 0), std::to_string(i));
        const std::string expected = (i % 7 == 0) ? "" : ("s;" + std::to_string(i));
        EXPECT_EQ(loaded.get_cell(static_cast<size_t>(i), 1), expected);
    }
    std::remove(path.c_str());
}
