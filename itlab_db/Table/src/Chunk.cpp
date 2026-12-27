#include "../include/Chunk.h"

#include <utility>

void Chunk::allocate_column(size_t column_index, TypedColumnPools* block_pool) {
    if (column_index >= columns.size()) {
        throw std::out_of_range("Column index out of bounds");
    }
    Column& target_column = columns[column_index];
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        target_column.allocate_aligned<ValueType>(block_pool);
    });
    zone_maps_[column_index].reset(target_column.type());
}

void Chunk::allocate_all_columns(TypedColumnPools* block_pool) {
    bool any_allocated = false;
    for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
        Column& target_column = columns[column_index];
        if (target_column.is_allocated()) continue;
        visit_data_type(target_column.type(), [&](auto value_tag) {
            using ValueType = typename decltype(value_tag)::type;
            target_column.allocate_aligned<ValueType>(block_pool);
        });
        zone_maps_[column_index].reset(target_column.type());
        any_allocated = true;
    }
    if (any_allocated) rebuild_zone_maps();
}

void Chunk::fill_new_column_defaults(size_t column_index, size_t expected_rows) {
    check_column_index(column_index);
    Column& target_column = columns[column_index];
    if (target_column.get_row_count() != 0) {
        throw std::logic_error("Chunk::fill_new_column_defaults: column is not empty");
    }
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        for (size_t row_index = 0; row_index < expected_rows; ++row_index) {
            target_column.append<ValueType>(ValueType{});
        }
    });
    rebuild_zone_maps();
}

size_t Chunk::append_row(const std::vector<std::string>& cell_texts) {
    if (columns.empty()) throw std::logic_error("Chunk has no columns");
    if (cell_texts.size() != columns.size()) {
        throw std::invalid_argument("Chunk::append_row: cell count does not match column count");
    }
    const std::optional<size_t> free_slot = alive_rows_.find_first_unset();
    if (!free_slot.has_value()) throw std::out_of_range("Chunk is full");
    const size_t target_row = *free_slot;
    const size_t physical_row_count = get_rows_count();
    const bool reused_slot = target_row < physical_row_count;

    if (reused_slot) {
        // Переиспользуем слот удалённой строки. Zone map пересчитываем только после установки
        // alive-бита: rebuild_zone_map обходит живые строки, иначе новое значение не попадёт в min/max.
        for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
            set_cell_from_string(target_row, column_index, cell_texts[column_index], /*rebuild_zone=*/false);
        }
    } else if (target_row == physical_row_count) {
        for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
            Column& target_column = columns[column_index];
            if (target_column.get_row_count() != physical_row_count) {
                throw std::logic_error("Chunk columns are out of sync");
            }
            visit_data_type(target_column.type(), [&](auto value_tag) {
                using ValueType = typename decltype(value_tag)::type;
                if constexpr (std::is_same_v<ValueType, TextRef>) {
                    const TextRef ref = text_heaps_[column_index].put(cell_texts[column_index]);
                    target_column.append<TextRef>(ref);
                    zone_maps_[column_index].observe(ref);
                } else {
                    const ValueType parsed_value = parse_cell<ValueType>(cell_texts[column_index]);
                    target_column.append<ValueType>(parsed_value);
                    zone_maps_[column_index].observe(parsed_value);
                }
            });
        }
    } else {
        throw std::logic_error("Chunk alive mask is inconsistent with column sizes");
    }

    alive_rows_.set(target_row);
    if (reused_slot) rebuild_zone_maps();  // после установки alive-бита, чтобы новое значение попало в zone maps
    return target_row;
}

size_t Chunk::append_default_row() {
    if (columns.empty()) throw std::logic_error("Chunk has no columns");
    const std::optional<size_t> free_slot = alive_rows_.find_first_unset();
    if (!free_slot.has_value()) throw std::out_of_range("Chunk is full");
    const size_t target_row = *free_slot;
    const size_t physical_row_count = get_rows_count();

    for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
        Column& target_column = columns[column_index];
        if (target_row < physical_row_count) {
            // Сбрасываем слот удалённой строки к значениям по умолчанию; zone maps пересчитаем ниже.
            visit_data_type(target_column.type(), [&](auto value_tag) {
                using ValueType = typename decltype(value_tag)::type;
                target_column.set<ValueType>(target_row, ValueType{});
            });
        } else {
            if (target_column.get_row_count() != physical_row_count) {
                throw std::logic_error("Chunk columns are out of sync");
            }
            visit_data_type(target_column.type(), [&](auto value_tag) {
                using ValueType = typename decltype(value_tag)::type;
                target_column.append<ValueType>(ValueType{});
                zone_maps_[column_index].observe(ValueType{});
            });
        }
    }

    alive_rows_.set(target_row);
    if (target_row < physical_row_count) {
        // Слот удалённой строки сброшен к значениям по умолчанию — пересчитываем zone maps,
        // иначе в min/max останутся значения прежней (удалённой) строки.
        rebuild_zone_maps();
    }
    return target_row;
}

void Chunk::set_cell_from_string(size_t physical_row, size_t column_index, const std::string& cell_text, bool rebuild_zone) {
    check_column_index(column_index);
    Column& target_column = columns[column_index];
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        if constexpr (std::is_same_v<ValueType, TextRef>) {
            // Новый текст добавляется в кучу, старый остаётся «мусором» до compact()
            target_column.set<TextRef>(physical_row, text_heaps_[column_index].put(cell_text));
        } else {
            target_column.set<ValueType>(physical_row, parse_cell<ValueType>(cell_text));
        }
    });
    if (rebuild_zone) rebuild_zone_map(column_index);
}

std::string Chunk::get_cell_as_string(size_t physical_row, size_t column_index) const {
    check_column_index(column_index);
    const Column& target_column = columns[column_index];
    std::string formatted_text;
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        if constexpr (std::is_same_v<ValueType, TextRef>) {
            formatted_text.assign(text_heaps_[column_index].get(target_column.get<TextRef>(physical_row)));
        } else {
            formatted_text = format_cell(target_column.get<ValueType>(physical_row));
        }
    });
    return formatted_text;
}

std::string_view Chunk::get_text_view(size_t physical_row, size_t column_index) const {
    check_column_index(column_index);
    if (columns[column_index].type() != DataType::TEXT) {
        throw std::invalid_argument("get_text_view: column is not TEXT");
    }
    return text_heaps_[column_index].get(columns[column_index].get<TextRef>(physical_row));
}

bool Chunk::may_contain(size_t column_index, const std::string& lower_text,
                        const std::string& upper_text) const {
    check_column_index(column_index);
    const Column& target_column = columns[column_index];
    const ColumnZoneMap& zone = zone_maps_[column_index];
    bool may_overlap = false;
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        if constexpr (std::is_same_v<ValueType, TextRef>) {
            (void)zone;
            (void)lower_text;
            (void)upper_text;
            may_overlap = true;  // TEXT: отсечение по zone map не выполняется
        } else {
            if (!zone.has_values()) return;
            may_overlap = zone.may_overlap(parse_cell<ValueType>(lower_text), parse_cell<ValueType>(upper_text));
        }
    });
    return may_overlap;
}

void Chunk::rebuild_zone_map(size_t column_index) {
    check_column_index(column_index);
    const Column& target_column = columns[column_index];
    ColumnZoneMap& zone = zone_maps_[column_index];
    zone.reset(target_column.type());
    if (!target_column.is_allocated()) return;
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        for (const size_t physical_row : alive_rows_.set_positions()) {
            zone.observe(target_column.get<ValueType>(physical_row));
        }
    });
}

void Chunk::rebuild_zone_maps() {
    for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
        rebuild_zone_map(column_index);
    }
}

void Chunk::compact() {
    const std::vector<size_t> alive_row_indices = alive_positions();
    for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
        Column& column = columns[column_index];
        if (column.type() == DataType::TEXT) {
            // Копируем в новую кучу только тексты живых строк, затем пересчитываем
            // сдвиги в их TextRef до физического уплотнения колонки.
            std::vector<TextRef> alive_refs;
            alive_refs.reserve(alive_row_indices.size());
            for (const size_t physical_row : alive_row_indices) {
                alive_refs.push_back(column.get<TextRef>(physical_row));
            }
            const TextHeap::Compaction plan = text_heaps_[column_index].compact(alive_refs);
            for (size_t row_position = 0; row_position < alive_row_indices.size(); ++row_position) {
                // Ссылки по умолчанию {0,0} compact() намеренно не пересчитывает (см. TextHeap::compact),
                // поэтому в offset_map их нет — они уже корректны и остаются без изменений.
                if (alive_refs[row_position].offset == 0 && alive_refs[row_position].length == 0) {
                    continue;
                }
                const auto found = std::lower_bound(
                    plan.offset_map.begin(), plan.offset_map.end(), alive_refs[row_position].offset,
                    [](const std::pair<uint32_t, uint32_t>& entry, uint32_t offset) { return entry.first < offset; });
                if (found == plan.offset_map.end() || found->first != alive_refs[row_position].offset) {
                    throw std::logic_error("TextHeap compaction lost an offset");
                }
                TextRef updated = alive_refs[row_position];
                updated.offset = found->second;
                column.set<TextRef>(alive_row_indices[row_position], updated);
            }
            text_heaps_[column_index].assign_bytes(std::move(plan.bytes));
        }
        column.compact_keep(alive_row_indices);
    }
    alive_rows_.set_range(alive_row_indices.size());
    rebuild_zone_maps();
}

