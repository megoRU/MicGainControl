#include "ConfigManager.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>

namespace {
// The settings format is a flat object with exactly two known keys.
void SkipSpace(std::string_view& text) {
    text.remove_prefix((std::min)(text.size(), text.find_first_not_of(" \r\n\t")));
}

bool Consume(std::string_view& text, std::string_view token) {
    SkipSpace(text);
    if (text.substr(0, token.size()) != token) return false;
    text.remove_prefix(token.size());
    return true;
}

bool ReadVolume(std::string_view& text, float& volume) {
    SkipSpace(text);
    const auto end = text.find_first_of(",} \t\r\n");
    if (end == std::string_view::npos || end == 0) return false;
    const auto token = text.substr(0, end);
    const auto digit = [](char ch) { return ch >= '0' && ch <= '9'; };
    if (!digit(token.front()) || !digit(token.back())) return false;
    if (token.size() > 1 && token.front() == '0' && digit(token[1])) return false;
    const auto dot = token.find('.');
    if (dot != std::string_view::npos && !digit(token[dot + 1])) return false;

    double value = 0;
    const auto last = token.data() + token.size();
    const auto parsed = std::from_chars(token.data(), last, value);
    if (parsed.ec != std::errc{} || parsed.ptr != last || !std::isfinite(value)) return false;

    // Legacy files distinguish 1 (one percent) from 1.0 (full scale).
    const bool scalar = token.find_first_of(".eE") != std::string_view::npos && value <= 1;
    if (!scalar && (value > 100 || std::floor(value) != value)) return false;
    volume = static_cast<float>(scalar ? value : value / 100.0);
    text.remove_prefix(end);
    return true;
}
}

bool ParseConfig(std::string_view json, Config& config) {
    Consume(json, "\xEF\xBB\xBF");
    if (!Consume(json, "{")) return false;
    Config candidate;
    bool haveVolume = false;
    bool haveEnabled = false;
    do {
        if (!haveVolume && Consume(json, "\"microphoneVolume\"")) {
            if (!Consume(json, ":") || !ReadVolume(json, candidate.microphoneVolume)) return false;
            haveVolume = true;
        } else if (!haveEnabled && Consume(json, "\"enabled\"")) {
            if (!Consume(json, ":")) return false;
            if (Consume(json, "true")) candidate.enabled = true;
            else if (Consume(json, "false")) candidate.enabled = false;
            else return false;
            haveEnabled = true;
        } else {
            return false;
        }
    } while (Consume(json, ","));
    if (!haveVolume || !haveEnabled || !Consume(json, "}")) return false;
    SkipSpace(json);
    if (!json.empty()) return false;
    config = candidate;
    return true;
}
