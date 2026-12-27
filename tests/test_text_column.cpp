#include <gtest/gtest.h>
#include "DataTypeTraits.h"
#include "Table.h"
#include "TextHeap.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

const std::string kTempTextTable = "text_column_roundtrip.tbl";

}  // namespace

TEST(TextColumnTest, TypeRegistrationAndPoolDispatch) {
  EXPECT_EQ(Table::parse_type("TEXT"), DataType::TEXT);
  EXPECT_EQ(Table::type_to_string(DataType::TEXT), "TEXT");
  EXPECT_EQ(data_type_size(DataType::TEXT), sizeof(TextRef));
  EXPECT_EQ(sizeof(TextRef), 8u);

  Table table("texts");
  table.add_column("id", DataType::INT32);
  table.add_column("body", DataType::TEXT);
  table.append_row({"1", "hello"});
  EXPECT_EQ(table.get_column(0, 1).type(), DataType::TEXT);
  EXPECT_TRUE(table.get_column(0, 1).is_allocated());
  EXPECT_EQ(table.get_cell(0, 1), "hello");
}

TEST(TextColumnTest, LargeTextWithSpecialCharsSurvivesUpdateEraseAndCompact) {
  Table table("articles");
  table.add_column("id", DataType::INT32);
  table.add_column("body", DataType::TEXT);

  const std::string long_text = std::string(4096, 'A') + "; \"quoted\"\nsecond line " + std::string(2048, 'B');
  table.append_row({"1", long_text});
  table.append_row({"2", "short text"});
  table.append_row({"3", "third"});

  EXPECT_EQ(table.get_cell(0, 1), long_text);
  EXPECT_EQ(table.get_cell(1, 1), "short text");
  EXPECT_EQ(table.get_text_view(0, 1), long_text);

  // Замена ячейки: новый текст уходит в конец кучи, старый убирается при compact
  table.set_cell(1, 1, std::string(3000, 'C'));
  EXPECT_EQ(table.get_cell(0, 1), long_text);
  EXPECT_EQ(table.get_cell(1, 1), std::string(3000, 'C'));

  EXPECT_TRUE(table.erase_row(0));
  EXPECT_EQ(table.alive_row_count(), 2u);
  EXPECT_EQ(table.get_cell(0, 1), std::string(3000, 'C'));

  table.compact();
  EXPECT_EQ(table.alive_row_count(), 2u);
  EXPECT_EQ(table.get_cell(0, 1), std::string(3000, 'C'));
  EXPECT_EQ(table.get_cell(1, 1), "third");
  EXPECT_LT(table.get_chunks()[0].text_heap(1).byte_size(), long_text.size() + 3000u);
}

TEST(TextColumnTest, FilterRangeAndAttachedIndexWorkOnText) {
  Table table("docs");
  table.add_column("body", DataType::TEXT);
  table.append_row({"alpha"});
  table.append_row({"beta; with semicolon"});
  table.append_row({"gamma\nwith newline"});
  table.append_row({"beta; with semicolon"});

  EXPECT_EQ(table.filter_range(0, "", "z"), (std::vector<size_t>{0, 1, 2, 3}));
  EXPECT_EQ(table.filter_range(0, "beta", "gamma~"), (std::vector<size_t>{1, 2, 3}));
  EXPECT_TRUE(table.filter_range(0, "z", "a").empty());
  EXPECT_FALSE(table.min_as_string(0).has_value());
  EXPECT_FALSE(table.max_as_string(0).has_value());

  const size_t index_slot = table.attach_column_index<std::string>(0);
  EXPECT_EQ(table.find_by_index(index_slot, "beta; with semicolon"), (std::vector<size_t>{1, 3}));
  EXPECT_EQ(table.range_by_index(index_slot, "beta", "gamma~").size(), 3u);

  table.set_cell(1, 0, "delta");
  EXPECT_EQ(table.find_by_index(index_slot, "beta; with semicolon"), (std::vector<size_t>{3}));
  EXPECT_EQ(table.find_by_index(index_slot, "delta"), (std::vector<size_t>{1}));
}

// Регрессия баги #1: дескриптор {0,0} («значение по умолчанию») всегда читается как пустая
// строка, даже если TextHeap непустой и содержит другие тексты (в т.ч. со сдвигом 0).
TEST(TextColumnTest, DefaultRefReadsEmptyWhenHeapHoldsOtherText) {
    Table table("defaults");
    table.add_column("body", DataType::TEXT);
    table.append_row({"alpha"});
    table.append_row({"beta"});

    // Удаляем первую строку: байты "alpha" остаются в куче до compact().
    ASSERT_TRUE(table.erase_row(0));
    const std::size_t heap_size_before = table.get_chunks()[0].text_heap(0).byte_size();

    // Переиспользуем освободившийся слот строкой по умолчанию: TextRef{0, 0}.
    table.get_chunks()[0].append_default_row();

    ASSERT_EQ(table.alive_row_count(), 2u);
    EXPECT_EQ(heap_size_before, table.get_chunks()[0].text_heap(0).byte_size());
    EXPECT_EQ(table.get_cell(0, 0), "");  // до фикса вернул бы "alpha" (данные по смещению 0)
    EXPECT_EQ(table.get_cell(1, 0), "beta");
}

// Регрессия баги #2: compact() не теряет живые ссылки {0,0} и читается как пустая строка.
TEST(TextColumnTest, CompactKeepsDefaultRefAliveAndDropsDeadText) {
    Table table("compact_default");
    table.add_column("body", DataType::TEXT);
    table.append_row({"alpha"});
    table.append_row({"beta"});
    ASSERT_TRUE(table.erase_row(0));
    table.get_chunks()[0].append_default_row();  // живая строка со ссылкой {0, 0}

    const std::size_t heap_size_before = table.get_chunks()[0].text_heap(0).byte_size();
    table.compact();  // до фикса бросал "TextHeap compaction lost an offset" для {0,0}

    ASSERT_EQ(table.alive_row_count(), 2u);
    EXPECT_EQ(table.get_cell(0, 0), "");
    EXPECT_EQ(table.get_cell(1, 0), "beta");
    // Мёртвый текст удалён: в куче остался только префикс+текст живой строки.
    EXPECT_LT(table.get_chunks()[0].text_heap(0).byte_size(), heap_size_before);

    // Прямая проверка семантики TextHeap (юнит-уровень).
    TextHeap heap;
    const TextRef first = heap.put("hello");
    EXPECT_EQ(heap.get(first), "hello");
    EXPECT_EQ(heap.get(TextRef{0, 0}), "");  // не выходит за границы и не читает мусор
    const TextRef second = heap.put("world");
    const auto plan = heap.compact(std::vector<TextRef>{TextRef{0, 0}, first, second});
    EXPECT_EQ(plan.offset_map.size(), 2u);  // {0,0} намеренно отсутствует в offset_map
    heap.assign_bytes(std::move(plan.bytes));
    EXPECT_EQ(heap.get(first), "hello");
    EXPECT_EQ(heap.get(second), "world");
    EXPECT_EQ(heap.get(TextRef{0, 0}), "");
}

// Регрессия багов #2/#3: zone maps пересчитываются после переиспользования слота удалённой
// строки (set_cell в append_row + установка alive-бита), иначе filter_range по INT32 отсёк
// чанк по устаревшему min/max и вернёт пустой результат.
TEST(TextColumnTest, ZoneMapsFreshAfterErasedSlotReuse) {
    Table table("zones");
    table.add_column("n", DataType::INT32);
    table.append_row({"1"});
    table.append_row({"2"});
    table.append_row({"3"});
    ASSERT_TRUE(table.erase_row(0));  // убираем минимум

    table.append_row({"9"});  // переиспользует слот удалённой строки
    ASSERT_EQ(table.alive_row_count(), 3u);
    EXPECT_EQ(table.get_cell(0, 0), "9");
    EXPECT_EQ(table.filter_range(0, "5", "9"), (std::vector<size_t>{0}));

    table.compact();
    ASSERT_EQ(table.alive_row_count(), 3u);
    EXPECT_EQ(table.filter_range(0, "5", "9"), (std::vector<size_t>{0}));
    // Значения живых строк: {2, 3, 9}. Полное покрытие после compact подтверждает
    // пересчёт zone maps и работу predicate pushdown на свежих границах.
    EXPECT_EQ(table.filter_range(0, "1", "9"), (std::vector<size_t>{0, 1, 2}));
}

TEST(TextColumnTest, CanonicalSaveAndLoadPreservesBigText) {
  {
    Table table("persisted");
    table.add_column("id", DataType::INT32);
    table.add_column("body", DataType::TEXT);
    const std::string long_text = std::string(8192, 'X') + "; \"quoted\"\nline two";
    table.append_row({"1", long_text});
    table.append_row({"2", "short"});
    table.append_row({"3", "to be erased"});
    table.erase_row(2);
    table.save_to_file(kTempTextTable);
  }
  {
    Table loaded("empty");
    loaded.load_from_file(kTempTextTable);
    ASSERT_EQ(loaded.get_column_types(), (std::vector<DataType>{DataType::INT32, DataType::TEXT}));
    ASSERT_EQ(loaded.alive_row_count(), 2u);
    EXPECT_EQ(loaded.get_cell(0, 1), std::string(8192, 'X') + "; \"quoted\"\nline two");
    EXPECT_EQ(loaded.get_cell(1, 1), "short");
  }
  std::remove(kTempTextTable.c_str());
}
