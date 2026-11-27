#pragma once

#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string>

namespace chat {

constexpr std::size_t kMaxLineLength = 1024;
constexpr std::size_t kMaxBufferSize = 16384;
constexpr std::size_t kMaxHistorySize = 200;
constexpr uint16_t kDefaultPort = 8080;

inline std::string errno_string(int err) {
    return std::string(std::strerror(err));
}

inline bool set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

inline bool parse_port(const char* str, uint16_t& out_port) {
    if (!str || *str == '\0') {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    long val = std::strtol(str, &end, 10);
    if (errno != 0 || end == str || *end != '\0' || val < 1 || val > 65535) {
        return false;
    }
    out_port = static_cast<uint16_t>(val);
    return true;
}

inline bool parse_positive_size(const std::string& str, std::size_t& out_val) {
    if (str.empty()) {
        return false;
    }
    for (char c : str) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    char* end = nullptr;
    errno = 0;
    unsigned long long val = std::strtoull(str.c_str(), &end, 10);
    if (errno != 0 || end == str.c_str() || *end != '\0' || val == 0) {
        return false;
    }
    out_val = static_cast<std::size_t>(val);
    return true;
}

inline bool is_valid_nick(const std::string& nick) {
    if (nick.empty() || nick.size() > 24) {
        return false;
    }
    for (char c : nick) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

inline std::string sanitize_text(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc >= 0x20 && uc != 0x7F) {
            out.push_back(c);
        }
    }
    return out;
}

inline std::string trim(const std::string& s) {
    std::size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r')) {
        ++start;
    }
    std::size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r')) {
        --end;
    }
    return s.substr(start, end - start);
}

inline std::string current_timestamp() {
    std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
    ::localtime_r(&now, &tm_buf);
    char buf[16];
    std::strftime(buf, sizeof(buf), "[%H:%M:%S]", &tm_buf);
    return std::string(buf);
}

} // namespace chat
