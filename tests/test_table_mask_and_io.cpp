#include <gtest/gtest.h>
#include "Chunk.h"
#include "Column.h"
#include "FixedString.h"
#include "LogicalColumnView.h"
#include "Table.h"

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

TEST(ChunkAliveMaskTest, LogicalDeleteSlotReuseAndCompact) {
  Chunk chunk({DataType::INT32, DataType::FIXED_STRING32});
  chunk.allocate_all_columns();
  for (int i = 0; i < 5; ++i) {
    chunk.append_row({std::to_string(i), "name" + std::to_string(i)});
  }
  EXPECT_EQ(chunk.get_rows_count(), 5u);
  EXPECT_EQ(chunk.alive_count(), 5u);

  EXPECT_TRUE(chunk.erase_row(2));
  EXPECT_FALSE(chunk.erase_row(2));  // уже удалена
  EXPECT_FALSE(chunk.erase_row(99));
  EXPECT_EQ(chunk.alive_count(), 4u);
  EXPECT_EQ(chunk.dead_count(), 1u);
  EXPECT_EQ(chunk.alive_positions(), (std::vector<size_t>{0, 1, 3, 4}));
  EXPECT_EQ(chunk.dead_positions(), (std::vector<size_t>{2}));
  EXPECT_EQ(chunk.logical_to_physical(2), 3u);
  EXPECT_EQ(chunk.physical_to_logical(3), 2u);
  EXPECT_FALSE(chunk.physical_to_logical(2).has_value());

  // Новая строка занимает освободившийся слот, не увеличивая физический размер
  EXPECT_EQ(chunk.append_row({"99", "reused"}), 2u);
  EXPECT_EQ(chunk.get_rows_count(), 5u);
  EXPECT_EQ(chunk.alive_count(), 5u);
  EXPECT_EQ(chunk.get_cell_as_string(2, 0), "99");
  EXPECT_EQ(chunk.get_cell_as_string(2, 1), "reused");

  chunk.erase_row(0);
  chunk.compact();
  EXPECT_EQ(chunk.get_rows_count(), 4u);
  EXPECT_EQ(chunk.alive_count(), 4u);
  EXPECT_EQ(chunk.get_cell_as_string(0, 0), "1");
  EXPECT_EQ(chunk.get_cell_as_string(1, 0), "99");
  EXPECT_EQ(chunk.get_cell_as_string(3, 0), "4");
}

TEST(TableIndexTest, BuildIndexFromAliveMaskAcrossChunks) {
  Table table("indexed");
  table.add_column("group", DataType::INT32);
  table.add_column("payload", DataType::INT64);
  for (int i = 0; i < 150; ++i) {
    table.append_row({std::to_string(i % 10), std::to_string(i * 100)});
  }
  ASSERT_EQ(table.get_chunk_size(), 3u);
  ASSERT_EQ(table.alive_row_count(), 150u);

  EXPECT_TRUE(table.erase_row(5));
  EXPECT_TRUE(table.erase_row(70));
  EXPECT_FALSE(table.erase_row(500));
  EXPECT_EQ(table.alive_row_count(), 148u);

  auto index = table.build_column_index<int32_t>(0);
  EXPECT_EQ(index.size(), 148u);
  // После удаления логической строки 5 нумерация сдвинулась, поэтому
  // логическая строка 70 соответствует исходной i=71 (группа 1).
  EXPECT_EQ(index.find(5).size(), 14u);
  EXPECT_EQ(index.find(1).size(), 14u);
  EXPECT_EQ(index.find(0).size(), 15u);
  for (size_t row : index.find(5)) {
    EXPECT_EQ(table.get_cell(row, 0), "5");
  }
  EXPECT_EQ(index.range(2, 4).size(), 45u);
  EXPECT_TRUE(index.range(9, 2).empty());

  // Обновление ячейки + перестроение индекса
  table.set_cell(3, 0, "42");
  table.rebuild_column_index(index, 0);
  EXPECT_EQ(index.find(42), (std::vector<size_t>{3}));

  // Новая строка занимает «дыру» в маске живых строк
  const size_t reused_logical = table.append_row({"7", "999999"});
  EXPECT_EQ(reused_logical, 5u);
  EXPECT_EQ(table.total_rows(), 150u);
  EXPECT_EQ(table.alive_row_count(), 149u);
  table.rebuild_column_index(index, 0);
  EXPECT_EQ(index.find(7).size(), 16u);
}

TEST(LogicalColumnViewTest, IndexesAliveRowsOnly) {
  Table table("view");
  table.add_column("v", DataType::INT32);
  for (int i = 0; i < 5; ++i) table.append_row({std::to_string(i)});
  EXPECT_TRUE(table.erase_row(2));

  auto view = table.at<int32_t>(0);
  EXPECT_EQ(view.alive_rows(), 4u);
  EXPECT_EQ(view.total_rows(), 5u);
  EXPECT_EQ(view.get<int32_t>(2), 3);
  view.set<int32_t>(2, 333);
  EXPECT_EQ(table.get_cell(2, 0), "333");
  // Новая строка занимает освободившийся физический слот 2 → логический номер 2
  EXPECT_EQ(view.append<int32_t>(444), 2u);
  EXPECT_EQ(table.get_cell(2, 0), "444");
}

TEST(TableIOTest, SaveAndLoadRoundTripPreservesAliveRowsAndCsvEscaping) {
  const std::string path = "test_roundtrip.csv";
  {
    Table table("roundtrip");
    table.add_column("id", DataType::INT32);
    table.add_column("big", DataType::INT64);
    table.add_column("score", DataType::FLOAT32);
    table.add_column("note", DataType::FIXED_STRING64);
    for (int i = 0; i < 80; ++i) {
      std::string note = (i % 3 == 0) ? ("a;b\"c " + std::to_string(i)) : ("n" + std::to_string(i));
      table.append_row({std::to_string(i), std::to_string(i * 1000LL), "1.5", note});
    }
    EXPECT_TRUE(table.erase_row(0));
    EXPECT_TRUE(table.erase_row(40));
    table.save_to_file(path);

    Table loaded("different_name");
    loaded.load_from_file(path);
    EXPECT_EQ(loaded.get_name(), "roundtrip");
    EXPECT_EQ(loaded.get_column_names(), table.get_column_names());
    EXPECT_EQ(loaded.get_column_types(), table.get_column_types());
    EXPECT_EQ(loaded.alive_row_count(), 78u);
    EXPECT_EQ(loaded.total_rows(), 78u);
    for (size_t r = 0; r < table.alive_row_count(); ++r) {
      for (size_t c = 0; c < table.get_column_types().size(); ++c) {
        EXPECT_EQ(loaded.get_cell(r, c), table.get_cell(r, c)) << "row=" << r << " col=" << c;
      }
    }

    // Повторная загрузка в ту же таблицу не дублирует схему и данные
    loaded.load_from_file(path);
    EXPECT_EQ(loaded.get_column_names().size(), 4u);
    EXPECT_EQ(loaded.alive_row_count(), 78u);
  }
  std::remove(path.c_str());
}

TEST(TableIOTest, CompactThenSaveAndLoad) {
  const std::string path = "test_compact_roundtrip.csv";
  {
    Table table("compacted");
    table.add_column("id", DataType::INT32);
    for (int i = 0; i < 100; ++i) table.append_row({std::to_string(i)});
    for (int k = 0; k < 34; ++k) EXPECT_TRUE(table.erase_row(0));  // удаляем первые 34 живые строки

    const size_t expected_alive = table.alive_row_count();
    table.compact();
    EXPECT_EQ(table.alive_row_count(), expected_alive);
    EXPECT_EQ(table.total_rows(), expected_alive);
    table.save_to_file(path);

    Table loaded("reloaded");
    loaded.load_from_file(path);
    ASSERT_EQ(loaded.alive_row_count(), expected_alive);
    for (size_t r = 0; r < expected_alive; ++r) {
      EXPECT_EQ(loaded.get_cell(r, 0), table.get_cell(r, 0));
    }
  }
  std::remove(path.c_str());
}

TEST(TableIOTest, AddAndRemoveColumnKeepRowsSynchronized) {
  Table table("schema");
  table.add_column("a", DataType::INT32);
  for (int i = 0; i < 5; ++i) table.append_row({std::to_string(i)});

  table.add_column("b", DataType::FIXED_STRING32);
  ASSERT_EQ(table.get_column(0, 1).get_row_count(), 5u);
  EXPECT_EQ(table.get_cell(3, 1), "");
  table.set_cell(3, 1, "hello");
  EXPECT_EQ(table.get_cell(3, 1), "hello");
  EXPECT_THROW(table.add_column("a", DataType::INT32), std::invalid_argument);

  table.remove_column("a");
  EXPECT_EQ(table.get_column_names(), (std::vector<std::string>{"b"}));
  EXPECT_EQ(table.get_column(0, 0).get_row_count(), 5u);
  EXPECT_EQ(table.get_cell(3, 0), "hello");
}

TEST(TableIOTest, LegacyLoaderRejectsMissingValues) {
  const std::string path = "test_broken_legacy.csv";
  {
    std::ofstream out(path);
    out << "1\nid\nINT32\n3\n1;2\n";  // обещали 3 значения, дали 2
  }
  Table table("broken");
  EXPECT_THROW(table.load_from_file(path), std::runtime_error);
  std::remove(path.c_str());
}
