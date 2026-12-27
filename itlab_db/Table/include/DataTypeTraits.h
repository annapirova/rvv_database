#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "FixedString.h"
#include "TextHeap.h"

/// @brief Перечисление физических типов значений колонок (единственный реестр типов).
enum class DataType : uint8_t {
    UNKNOWN,
    INT32,
    INT64,
    FLOAT32,
    FIXED_STRING32,
    FIXED_STRING64,
    FIXED_STRING128,
    TEXT  // переменная длина: в колонке только TextRef (сдвиг + длина), текст — в TextHeap чанка
};

// T -> DataType: компиляторная привязка C++-типа к типу колонки.
template <typename T>
struct DataTypeOf;
template <> struct DataTypeOf<int32_t>        { static constexpr DataType value = DataType::INT32; };
template <> struct DataTypeOf<int64_t>        { static constexpr DataType value = DataType::INT64; };
template <> struct DataTypeOf<float>          { static constexpr DataType value = DataType::FLOAT32; };
template <> struct DataTypeOf<FixedString32>  { static constexpr DataType value = DataType::FIXED_STRING32; };
template <> struct DataTypeOf<FixedString64>  { static constexpr DataType value = DataType::FIXED_STRING64; };
template <> struct DataTypeOf<FixedString128> { static constexpr DataType value = DataType::FIXED_STRING128; };
template <> struct DataTypeOf<TextRef>        { static constexpr DataType value = DataType::TEXT; };

// DataType -> T: обратное отображение на этапе компиляции.
// Для UNKNOWN специализации нет, поэтому попытка получить тип для UNKNOWN не скомпилируется.
template <DataType ColumnType>
struct TypeAt;
template <> struct TypeAt<DataType::INT32>           { using type = int32_t; };
template <> struct TypeAt<DataType::INT64>           { using type = int64_t; };
template <> struct TypeAt<DataType::FLOAT32>         { using type = float; };
template <> struct TypeAt<DataType::FIXED_STRING32>  { using type = FixedString32; };
template <> struct TypeAt<DataType::FIXED_STRING64>  { using type = FixedString64; };
template <> struct TypeAt<DataType::FIXED_STRING128> { using type = FixedString128; };
template <> struct TypeAt<DataType::TEXT>            { using type = TextRef; };

template <DataType ColumnType>
using ValueTypeAt = typename TypeAt<ColumnType>::type;

// Единственный источник истины о поддерживаемых типах значения колонки
using SupportedValueTypes = std::tuple<ValueTypeAt<DataType::INT32>,
                                       ValueTypeAt<DataType::INT64>,
                                       ValueTypeAt<DataType::FLOAT32>,
                                       ValueTypeAt<DataType::FIXED_STRING32>,
                                       ValueTypeAt<DataType::FIXED_STRING64>,
                                       ValueTypeAt<DataType::FIXED_STRING128>,
                                       ValueTypeAt<DataType::TEXT>>;

inline constexpr size_t kSupportedValueTypeCount = std::tuple_size_v<SupportedValueTypes>;
inline constexpr size_t kColumnCapacity = 64;   // число физических строк в одной колонке/чанке
inline constexpr size_t kColumnAlignment = 64;  // выравнивание под линию кэша / AVX-512

template <typename CandidateType>
struct IsFixedString : std::false_type {};
template <size_t StringCapacity>
struct IsFixedString<FixedString<StringCapacity>> : std::true_type {};
template <typename CandidateType>
inline constexpr bool is_fixed_string_v = IsFixedString<std::decay_t<CandidateType>>::value;

// Таблица размеров и имён типов, порождённая из TypeAt — без switch и без дублирования
template <DataType ColumnType>
inline constexpr size_t kValueSize = 0;
template <> inline constexpr size_t kValueSize<DataType::INT32>           = sizeof(ValueTypeAt<DataType::INT32>);
template <> inline constexpr size_t kValueSize<DataType::INT64>           = sizeof(ValueTypeAt<DataType::INT64>);
template <> inline constexpr size_t kValueSize<DataType::FLOAT32>         = sizeof(ValueTypeAt<DataType::FLOAT32>);
template <> inline constexpr size_t kValueSize<DataType::FIXED_STRING32>  = sizeof(ValueTypeAt<DataType::FIXED_STRING32>);
template <> inline constexpr size_t kValueSize<DataType::FIXED_STRING64>  = sizeof(ValueTypeAt<DataType::FIXED_STRING64>);
template <> inline constexpr size_t kValueSize<DataType::FIXED_STRING128> = sizeof(ValueTypeAt<DataType::FIXED_STRING128>);
template <> inline constexpr size_t kValueSize<DataType::TEXT>            = sizeof(ValueTypeAt<DataType::TEXT>);

template <DataType... ColumnTypes>
constexpr std::array<size_t, sizeof...(ColumnTypes)> make_type_size_table(std::integral_constant<DataType, ColumnTypes>...) {
    return {kValueSize<ColumnTypes>...};
}

inline constexpr std::array<size_t, 8> kDataTypeSizes = make_type_size_table(
    std::integral_constant<DataType, DataType::UNKNOWN>{},
    std::integral_constant<DataType, DataType::INT32>{},
    std::integral_constant<DataType, DataType::INT64>{},
    std::integral_constant<DataType, DataType::FLOAT32>{},
    std::integral_constant<DataType, DataType::FIXED_STRING32>{},
    std::integral_constant<DataType, DataType::FIXED_STRING64>{},
    std::integral_constant<DataType, DataType::FIXED_STRING128>{},
    std::integral_constant<DataType, DataType::TEXT>{});

inline constexpr const char* kDataTypeNames[] = {
    "UNKNOWN", "INT32", "INT64", "FLOAT32", "FIXED_STRING32", "FIXED_STRING64", "FIXED_STRING128", "TEXT"
};

inline size_t data_type_size(DataType column_type) noexcept {
    const auto type_index = static_cast<size_t>(column_type);
    return type_index < kDataTypeSizes.size() ? kDataTypeSizes[type_index] : 0;
}

inline const char* data_type_name(DataType column_type) noexcept {
    const auto type_index = static_cast<size_t>(column_type);
    return type_index < std::size(kDataTypeNames) ? kDataTypeNames[type_index] : "UNKNOWN";
}

inline DataType parse_data_type(const std::string& type_name) {
    const auto first_non_space = type_name.find_first_not_of(" \t\r\n");
    if (first_non_space == std::string::npos) {
        throw std::runtime_error("Unknown type: " + type_name);
    }
    const auto last_non_space = type_name.find_last_not_of(" \t\r\n");
    const std::string trimmed_name = type_name.substr(first_non_space, last_non_space - first_non_space + 1);
    for (size_t type_index = 1; type_index < std::size(kDataTypeNames); ++type_index) {
        if (trimmed_name == kDataTypeNames[type_index]) {
            return static_cast<DataType>(type_index);
        }
    }
    throw std::runtime_error("Unknown type: " + type_name);
}

// Тег compile-time типа, передаваемый в посетитель при runtime-диспетчеризации
template <typename ValueType>
struct TypeTag {
    using type = ValueType;
};

template <typename ValueType, typename Visitor>
inline void invoke_typed_visitor(Visitor& visitor) {
    if constexpr (std::is_invocable_v<Visitor&>) {
        visitor.template operator()<ValueType>();
    } else {
        visitor(TypeTag<ValueType>{});
    }
}

// Единственная точка диспетчеризации runtime DataType -> compile-time T.
// Таблица указателей на функции индексируется значением enum (O(1)), без switch
// и без линейного сканирования. Набор обработчиков порождается из SupportedValueTypes.
template <typename Visitor, size_t... TypeIndices>
constexpr auto make_visit_handlers(std::index_sequence<TypeIndices...>) {
    using Handler = void (*)(Visitor&);
    return std::array<Handler, 1 + sizeof...(TypeIndices)>{
        nullptr,  // DataType::UNKNOWN
        &invoke_typed_visitor<std::tuple_element_t<TypeIndices, SupportedValueTypes>, Visitor>...
    };
}

/// @brief O(1) диспетчеризация runtime DataType в compile-time тип через таблицу обработчиков.
/// @param column_type Тип колонки; для UNKNOWN бросает std::invalid_argument.
/// @param visitor Объект с `operator()<ValueType>()` или `operator()(TypeTag<ValueType>{})`.
template <typename Visitor>
inline void visit_data_type(DataType column_type, Visitor&& visitor) {
    using VisitorType = std::remove_reference_t<Visitor>;
    static constexpr auto kHandlers =
        make_visit_handlers<VisitorType>(std::make_index_sequence<kSupportedValueTypeCount>{});
    const size_t type_index = static_cast<size_t>(column_type);
    if (type_index >= kHandlers.size() || kHandlers[type_index] == nullptr) {
        throw std::invalid_argument(std::string("Unsupported DataType: ") + data_type_name(column_type));
    }
    kHandlers[type_index](visitor);
}

// Единый парсер и форматтер ячейки для всех типов
template <typename ValueType>
inline ValueType parse_cell(const std::string& cell_text) {
    if constexpr (is_fixed_string_v<ValueType>) {
        return ValueType(cell_text.c_str());
    } else {
        std::istringstream cell_stream(cell_text);
        ValueType parsed_value{};
        cell_stream >> parsed_value;
        if (cell_stream.fail()) {
            throw std::invalid_argument("Cannot parse cell value: '" + cell_text + "'");
        }
        std::string trailing_text;
        std::getline(cell_stream, trailing_text);
        if (trailing_text.find_first_not_of(" \t\r\n") != std::string::npos) {
            throw std::invalid_argument("Trailing characters in cell: '" + cell_text + "'");
        }
        return parsed_value;
    }
}

// Для строкового ключа (например, привязанного индекса по TEXT-колонке) ячейка —
// это целиком текст, а не токен до первого пробела.
template <>
inline std::string parse_cell<std::string>(const std::string& cell_text) {
    return cell_text;
}

// TextRef — только дескриптор в куче чанка, вне Chunk/TextHeap он не имеет смысла.
template <>
inline TextRef parse_cell<TextRef>(const std::string&) {
    throw std::logic_error("parse_cell<TextRef>: TEXT values require TextHeap::put");
}

template <typename ValueType>
inline std::string format_cell(const ValueType& value) {
    std::ostringstream output;
    output << value;
    return output.str();
}

template <>
inline std::string format_cell<TextRef>(const TextRef&) {
    throw std::logic_error("format_cell<TextRef>: use TextHeap::get / Chunk::get_cell_as_string");
}
