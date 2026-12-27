#include <gtest/gtest.h>
#include "FastBPlusTreeIndexAdapter.h"
#include "Table.h"

#include <cstdio>
#include <random>
#include <string>
#include <vector>

namespace {

const std::string kTempBPlusIndexTable = "bplus_index_roundtrip.tbl";

std::vector<std::string> numeric_probes() {
    std::vector<std::string> probes;
    for (int value = -1; value <= 13; ++value) probes.push_back(std::to_string(value));
    return probes;
}

void ExpectIndicesMatch(const Table& table, size_t reference_slot, size_t tested_slot,
                        size_t column_index, const std::vector<std::string>& probes) {
    ASSERT_EQ(table.attached_index_size(reference_slot), table.attached_index_size(tested_slot));
    for (const std::string& text : probes) {
        const auto expected = table.find_by_index(reference_slot, text);
        const auto actual = table.find_by_index(tested_slot, text);
        EXPECT_EQ(actual, expected) << "find_rows(" << text << ")";
        for (size_t row : actual) {
            EXPECT_EQ(table.get_cell(row, column_index), text);
        }
    }
    for (size_t lower = 0; lower < probes.size(); ++lower) {
        for (size_t upper = lower; upper < probes.size(); ++upper) {
            EXPECT_EQ(table.range_by_index(tested_slot, probes[lower], probes[upper]),
                      table.range_by_index(reference_slot, probes[lower], probes[upper]))
                << "range_rows(" << probes[lower] << ", " << probes[upper] << ")";
        }
    }
}

}  // namespace

TEST(FastBPlusTreeTableIndexTest, MatchesMapIndexUnderMixedMutations) {
    Table table("indexed_by_tree");
    table.add_column("group", DataType::INT32);
    table.add_column("payload", DataType::FIXED_STRING64);

    const size_t reference = table.attach_column_index<int32_t>(0);
    const size_t tree_index = table.attach_fast_bplustree_index(0);
    const auto probes = numeric_probes();

    std::mt19937 rng(20261227);
    for (int step = 0; step < 600; ++step) {
        const int action = static_cast<int>(rng() % 10);
        const size_t alive = table.alive_row_count();
        if (action < 5 || alive == 0) {
            const int value = static_cast<int>(rng() % 12);
            table.append_row({std::to_string(value), "row" + std::to_string(step)});
        } else if (action < 7) {
            table.erase_row(rng() % alive);
        } else {
            const int value = static_cast<int>(rng() % 12);
            table.set_cell(rng() % alive, 0, std::to_string(value));
        }
        if (step % 150 == 149) {
            table.compact();  // физическое сжатие не должно ломать логические row-id
        }
        ExpectIndicesMatch(table, reference, tree_index, 0, probes);
        if (::testing::Test::HasFailure()) break;
    }
    EXPECT_EQ(table.attached_index_size(tree_index), table.alive_row_count());
}

TEST(FastBPlusTreeTableIndexTest, SurvivesCompactAndSaveLoad) {
    {
        Table table("persisted_tree");
        table.add_column("key", DataType::INT64);
        table.add_column("body", DataType::TEXT);
        const size_t tree_index = table.attach_fast_bplustree_index(0);
        const size_t text_tree_index = table.attach_fast_bplustree_index(1);
        const size_t text_map_index = table.attach_column_index<std::string>(1);

        for (int i = 0; i < 150; ++i) {
            table.append_row({std::to_string(i % 25),
                              "text-" + std::to_string(i % 7) + (i % 3 == 0 ? "; \"q\"\nline" : "")});
        }
        // Удаляем в порядке убывания логических номеров: erase_row сдвигает
        // последующие номера, поэтому восходящий порядок удалил бы не те строки.
        std::vector<size_t> rows_to_erase;
        for (size_t row = 0; row < 150; row += 7) rows_to_erase.push_back(row);
        for (auto it = rows_to_erase.rbegin(); it != rows_to_erase.rend(); ++it) {
            EXPECT_TRUE(table.erase_row(*it));
        }
        table.set_cell(3, 0, "1000");
        table.set_cell(3, 1, "updated long text; with separator");
        table.compact();

        std::vector<std::string> text_probes;
        for (int i = 0; i < 7; ++i) {
            text_probes.push_back("text-" + std::to_string(i));
            text_probes.push_back("text-" + std::to_string(i) + "; \"q\"\nline");
        }
        text_probes.push_back("updated long text; with separator");
        ExpectIndicesMatch(table, text_map_index, text_tree_index, 1, text_probes);

        const auto found = table.find_by_index(tree_index, "1000");
        ASSERT_EQ(found, (std::vector<size_t>{3}));
        EXPECT_EQ(table.get_cell(found[0], 1), "updated long text; with separator");
        EXPECT_EQ(table.range_by_index(tree_index, "0", "1000").size(), table.alive_row_count());

        table.save_to_file(kTempBPlusIndexTable);
    }
    {
        Table loaded("empty");
        // Индексные привязки не сериализуются в файл: их регистрируют на целевом
        // Table до load_from_file, а фабрики перестраивают индексы по загруженным строкам.
        loaded.add_column("key", DataType::INT64);
        loaded.add_column("body", DataType::TEXT);
        loaded.attach_fast_bplustree_index(0);
        loaded.attach_fast_bplustree_index(1);
        loaded.attach_column_index<std::string>(1);
        loaded.load_from_file(kTempBPlusIndexTable);
        ASSERT_EQ(loaded.attached_index_count(), 3u);
        EXPECT_EQ(loaded.attached_index_column(0), 0u);
        EXPECT_EQ(loaded.attached_index_column(1), 1u);
        EXPECT_EQ(loaded.attached_index_column(2), 1u);
        EXPECT_EQ(loaded.attached_index_size(0), loaded.alive_row_count());
        EXPECT_EQ(loaded.find_by_index(0, "1000"), (std::vector<size_t>{3}));
        ExpectIndicesMatch(loaded, 2, 1, 1,
                           {"text-0", "text-0; \"q\"\nline", "updated long text; with separator"});
    }
    std::remove(kTempBPlusIndexTable.c_str());
}

TEST(FastBPlusTreeTableIndexTest, TextIndexMatchesMapIndexUnderMixedMutations) {
    Table table("text_tree");
    table.add_column("body", DataType::TEXT);
    const size_t reference = table.attach_column_index<std::string>(0);
    const size_t tree_index = table.attach_fast_bplustree_index(0);

    const std::vector<std::string> values = {
        "alpha", "beta; with semicolon", "gamma\nwith newline",
        std::string(2048, 'Z') + " long", "", "beta; with semicolon"};
    const std::vector<std::string> probes = {
        "", "alpha", "beta; with semicolon", "gamma\nwith newline",
        std::string(2048, 'Z') + " long", "zzzz"};

    std::mt19937 rng(42);
    for (int step = 0; step < 200; ++step) {
        const size_t alive = table.alive_row_count();
        if (rng() % 10 < 5 || alive == 0) {
            table.append_row({values[rng() % values.size()]});
        } else if (rng() % 10 < 7) {
            table.erase_row(rng() % alive);
        } else {
            table.set_cell(rng() % alive, 0, values[rng() % values.size()]);
        }
        if (step % 60 == 59) table.compact();
        ExpectIndicesMatch(table, reference, tree_index, 0, probes);
        if (::testing::Test::HasFailure()) break;
    }
}

TEST(FastBPlusTreeTableIndexTest, SupportsEveryColumnType) {
    const std::vector<DataType> types = {
        DataType::INT32, DataType::INT64, DataType::FLOAT32,
        DataType::FIXED_STRING32, DataType::FIXED_STRING64, DataType::FIXED_STRING128,
        DataType::TEXT};
    for (DataType type : types) {
        Table table("typed");
        table.add_column("col", type);
        const size_t slot = table.attach_fast_bplustree_index(0);
        const bool numeric = (type == DataType::INT32 || type == DataType::INT64 ||
                              type == DataType::FLOAT32);
        const std::string first = numeric ? ((type == DataType::FLOAT32) ? "1.5" : "1") : "value_one";
        const std::string second = numeric ? ((type == DataType::FLOAT32) ? "2.5" : "2") : "value_two";
        table.append_row({first});
        table.append_row({second});
        table.append_row({first});
        EXPECT_EQ(table.attached_index_size(slot), 3u) << data_type_name(type);
        EXPECT_EQ(table.find_by_index(slot, first).size(), 2u) << data_type_name(type);
        EXPECT_EQ(table.find_by_index(slot, second), (std::vector<size_t>{1})) << data_type_name(type);
    }
}

TEST(FastBPlusTreeTableIndexTest, GenericAttachIndexAcceptsArbitraryImplementation) {
    Table table("generic");
    table.add_column("key", DataType::INT32);
    const size_t slot = table.attach_index<TypedColumnIndexAdapter<int32_t>>(0);
    table.append_row({"7"});
    table.append_row({"9"});
    EXPECT_EQ(table.find_by_index(slot, "7"), (std::vector<size_t>{0}));

    // Явная форма с фабрикой (используется для восстановления после load_from_file)
    const size_t explicit_slot = table.attach_index(
        0,
        std::make_unique<FastBPlusTreeIndexAdapter<int32_t>>(0),
        [](size_t column_index) -> std::unique_ptr<TableIndexBase> {
            return std::make_unique<FastBPlusTreeIndexAdapter<int32_t>>(column_index);
        });
    EXPECT_EQ(table.find_by_index(explicit_slot, "9"), (std::vector<size_t>{1}));
}
