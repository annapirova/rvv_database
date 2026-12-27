#include "../include/Chunk.h"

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

    if (target_row < physical_row_count) {
        for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
            set_cell_from_string(target_row, column_index, cell_texts[column_index]);
        }
    } else if (target_row == physical_row_count) {
        for (size_t column_index = 0; column_index < columns.size(); ++column_index) {
            Column& target_column = columns[column_index];
            if (target_column.get_row_count() != physical_row_count) {
                throw std::logic_error("Chunk columns are out of sync");
            }
            visit_data_type(target_column.type(), [&](auto value_tag) {
                using ValueType = typename decltype(value_tag)::type;
                const ValueType parsed_value = parse_cell<ValueType>(cell_texts[column_index]);
                target_column.append<ValueType>(parsed_value);
                zone_maps_[column_index].observe(parsed_value);
            });
        }
    } else {
        throw std::logic_error("Chunk alive mask is inconsistent with column sizes");
    }

    alive_rows_.set(target_row);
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
    return target_row;
}

void Chunk::set_cell_from_string(size_t physical_row, size_t column_index, const std::string& cell_text) {
    check_column_index(column_index);
    Column& target_column = columns[column_index];
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        target_column.set<ValueType>(physical_row, parse_cell<ValueType>(cell_text));
    });
    rebuild_zone_map(column_index);
}

std::string Chunk::get_cell_as_string(size_t physical_row, size_t column_index) const {
    check_column_index(column_index);
    const Column& target_column = columns[column_index];
    std::string formatted_text;
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        formatted_text = format_cell(target_column.get<ValueType>(physical_row));
    });
    return formatted_text;
}

bool Chunk::may_contain(size_t column_index, const std::string& lower_text,
                        const std::string& upper_text) const {
    check_column_index(column_index);
    const Column& target_column = columns[column_index];
    const ColumnZoneMap& zone = zone_maps_[column_index];
    if (!zone.has_values()) return false;
    bool may_overlap = false;
    visit_data_type(target_column.type(), [&](auto value_tag) {
        using ValueType = typename decltype(value_tag)::type;
        may_overlap = zone.may_overlap(parse_cell<ValueType>(lower_text), parse_cell<ValueType>(upper_text));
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
    for (Column& column : columns) {
        column.compact_keep(alive_row_indices);
    }
    alive_rows_.set_range(alive_row_indices.size());
    rebuild_zone_maps();
}

