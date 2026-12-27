#pragma once
#include <algorithm>
#include <cstring>
#include <ostream>
#include <sstream>
#include <string>

template <size_t N = 256>
struct FixedString {
    static_assert(N > 1, "FixedString requires N > 1 for null termination");
    char data[N];

    FixedString() {
        std::memset(data, 0, N);
    }
    FixedString(const FixedString& other) = default;
    FixedString& operator=(const FixedString& other) = default;

    FixedString(const char* str) {
        assign(str);
    }
    FixedString(const std::string& str) {
        assign(str.c_str());
    }

    FixedString& operator=(const char* str) {
        assign(str);
        return *this;
    }
    FixedString& operator=(const std::string& str) {
        assign(str.c_str());
        return *this;
    }

    operator char* () { return data; }
    operator const char* () const { return data; }

    const char* c_str() const noexcept { return data; }
    size_t size() const noexcept {
        return static_cast<size_t>(std::find(data, data + N, '\0') - data);
    }
    size_t length() const noexcept { return size(); }
    bool empty() const noexcept { return data[0] == '\0'; }
    static constexpr size_t capacity() noexcept { return N; }

    bool operator==(const FixedString& other) const {
        return std::memcmp(data, other.data, N) == 0;
    }
    bool operator!=(const FixedString& other) const {
        return !(*this == other);
    }
    bool operator<(const FixedString& other) const {
        return std::memcmp(data, other.data, N) < 0;  // нужен для std::map при индексации строковых колонок
    }

    friend std::istringstream& operator>>(std::istringstream& iss, FixedString& fs) {
        std::string line;
        std::getline(iss, line, ';');
        fs = line.c_str();
        return iss;
    }

    friend std::ostream& operator<<(std::ostream& os, const FixedString& fs) {
        return os << fs.data;
    }

private:
    void assign(const char* str) {
        if (str == nullptr) {
            std::memset(data, 0, N);
            return;
        }
        const size_t len = std::min(std::strlen(str), N - 1);
        std::memcpy(data, str, len);
        std::memset(data + len, 0, N - len);
    }
};

using FixedString128 = FixedString<128>;
using FixedString64 = FixedString<64>;
using FixedString32 = FixedString<32>;
