#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// @brief Дескриптор текста переменной длины: сдвиг и длина в байтах в TextHeap чанка.
/// @details Колонка типа DataType::TEXT хранит плотный массив этих 8-байтовых ссылок
/// (а не сами символы), поэтому Column/TypedColumnPools/AliveMask работают без изменений.
/// Смещения, а не сырые указатели, остаются валидными при росте буфера кучи.
struct TextRef {
    uint32_t offset = 0;  // сдвиг от начала TextHeap к 4-байтному префиксу длины
    uint32_t length = 0;  // длина текста в байтах (без префикса и без '\0')

    bool operator==(const TextRef& other) const noexcept {
        return offset == other.offset && length == other.length;
    }
    bool operator!=(const TextRef& other) const noexcept { return !(*this == other); }
    // Сравнение дескрипторов (не текста!) нужно только для компиляции zone map.
    bool operator<(const TextRef& other) const noexcept {
        return offset < other.offset || (offset == other.offset && length < other.length);
    }
};

inline std::ostream& operator<<(std::ostream& output, const TextRef& ref) {
    return output << "TextRef(" << ref.offset << ',' << ref.length << ')';
}

/// @brief Куча текстов переменной длины для TEXT-колонок одного чанка.
/// @details Хранится в Chunk отдельно от плотного массива колонки: в колонке только TextRef.
/// Каждая запись в куче: [uint32_t длина][байты текста] — допускаются любые байты, включая '\0'.
/// Ограничение: до 4 ГиБ на один чанк (uint32_t offset).
class TextHeap {
public:
    static constexpr uint32_t kLengthPrefixBytes = sizeof(uint32_t);

    struct Compaction {
        std::string bytes;
        std::vector<std::pair<uint32_t, uint32_t>> offset_map;  // старый сдвиг -> новый, отсортирован
    };

    TextHeap() = default;

    /// @brief Добавляет текст в конец кучи и возвращает его дескриптор.
    TextRef put(std::string_view text) {
        if (text.size() > std::numeric_limits<uint32_t>::max() ||
            bytes_.size() > std::numeric_limits<uint32_t>::max() - kLengthPrefixBytes - text.size()) {
            throw std::length_error("TextHeap exceeds 4 GiB offset limit");
        }
        const uint32_t offset = static_cast<uint32_t>(bytes_.size());
        const uint32_t length = static_cast<uint32_t>(text.size());
        const char length_bytes[kLengthPrefixBytes] = {
            static_cast<char>(length & 0xFF),
            static_cast<char>((length >> 8) & 0xFF),
            static_cast<char>((length >> 16) & 0xFF),
            static_cast<char>((length >> 24) & 0xFF)};
        bytes_.append(length_bytes, kLengthPrefixBytes);
        bytes_.append(text.data(), text.size());
        return TextRef{offset, length};
    }

    /// @brief Возвращает текст по дескриптору (string_view без копирования).
    std::string_view get(const TextRef& ref) const {
        // {0,0} — дескриптор значения по умолчанию («пустая строка»): всегда трактуем его как
        // пустой без обращения к куче. Настоящее значение со сдвигом 0 имеет длину > 0,
        // а куча может быть непустой (строки-значения по умолчанию переживают compact()).
        if (ref.offset == 0 && ref.length == 0) return {};
        if (static_cast<size_t>(ref.offset) + kLengthPrefixBytes > bytes_.size()) {
            throw std::out_of_range("TextRef is out of TextHeap bounds");
        }
        const uint32_t stored_length = read_length(ref.offset);
        const size_t text_begin = static_cast<size_t>(ref.offset) + kLengthPrefixBytes;
        if (text_begin + stored_length > bytes_.size() || stored_length != ref.length) {
            throw std::out_of_range("TextRef is out of TextHeap bounds");
        }
        return std::string_view(bytes_.data() + text_begin, stored_length);
    }

    /// @brief Строит план уплотнения: копирует только тексты из alive_refs в новый буфер.
    /// @details Повторные ссылки на один и тот же текст сохраняются один раз (dedup по сдвигу).
    Compaction compact(const std::vector<TextRef>& alive_refs) const {
        std::vector<uint32_t> old_offsets;
        old_offsets.reserve(alive_refs.size());
        for (const TextRef& ref : alive_refs) {
            if (ref.offset != 0 || ref.length != 0) old_offsets.push_back(ref.offset);
        }
        std::sort(old_offsets.begin(), old_offsets.end());
        old_offsets.erase(std::unique(old_offsets.begin(), old_offsets.end()), old_offsets.end());

        Compaction plan;
        plan.offset_map.reserve(old_offsets.size());
        for (uint32_t old_offset : old_offsets) {
            const uint32_t length = read_length(old_offset);
            const size_t begin = static_cast<size_t>(old_offset);
            const size_t entry_bytes = static_cast<size_t>(kLengthPrefixBytes) + length;
            if (begin + entry_bytes > bytes_.size()) {
                throw std::out_of_range("TextRef is out of TextHeap bounds");
            }
            plan.offset_map.emplace_back(old_offset, static_cast<uint32_t>(plan.bytes.size()));
            plan.bytes.append(bytes_, begin, entry_bytes);
        }
        return plan;
    }

    /// @brief Заменяет содержимое кучи результатом уплотнения.
    void assign_bytes(std::string compacted) noexcept { bytes_ = std::move(compacted); }

    void clear() noexcept { bytes_.clear(); }
    size_t byte_size() const noexcept { return bytes_.size(); }
    const std::string& raw_bytes() const noexcept { return bytes_; }

private:
    uint32_t read_length(uint32_t offset) const {
        if (static_cast<size_t>(offset) + kLengthPrefixBytes > bytes_.size()) {
            throw std::out_of_range("TextRef is out of TextHeap bounds");
        }
        const auto* p = reinterpret_cast<const unsigned char*>(bytes_.data() + offset);
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    std::string bytes_;
};
