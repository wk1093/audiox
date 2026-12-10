#pragma once

#include <charconv>
#include <cstdint>
#include <regex.h>
#include <string>
#include <string_view>
#include <vector>

namespace desktop {

inline constexpr size_t maxRules = 16;
inline constexpr size_t maxRuleName = 128;
inline constexpr const char *rulesHeader = "# audiox desktop routes v1\n";
inline constexpr const char *virtualChannelsOff = "# virtual-channels off\n";

inline bool virtualChannelsEnabled(std::string_view input) {
    const std::string_view header(rulesHeader);
    return input.substr(header.size(), std::string_view(virtualChannelsOff).size()) != virtualChannelsOff;
}

// Playback ("p") and capture ("c") rules move application streams. Forward ("f") rules
// keep a loopback from stereo pair `pair` of the source device `app` to the sink `target`.
struct Rule {
    bool capture{};
    bool forward{};
    bool appRegex{};
    bool targetRegex{};
    unsigned pair{};
    std::string app, target;
};

inline std::string hexEncode(std::string_view input) {
    constexpr char digits[] = "0123456789abcdef";
    std::string output;
    output.reserve(input.size() * 2);
    for (unsigned char c : input) {
        output += digits[c >> 4];
        output += digits[c & 15];
    }
    return output;
}

inline bool hexDecode(std::string_view input, std::string &output) {
    if (input.empty() || input.size() > maxRuleName * 2 || input.size() % 2) return false;
    std::string result;
    for (size_t i = 0; i < input.size(); i += 2) {
        auto digit = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        int hi = digit(input[i]), lo = digit(input[i + 1]);
        if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) return false;
        result += static_cast<char>((hi << 4) | lo);
    }
    output.swap(result);
    return true;
}

inline bool validRegex(const std::string &pattern) {
    regex_t compiled{};
    if (regcomp(&compiled, pattern.c_str(), REG_EXTENDED | REG_NOSUB) != 0) return false;
    regfree(&compiled);
    return true;
}

inline bool validRule(const Rule &rule) {
    return !rule.app.empty() && rule.app.size() <= maxRuleName &&
        rule.app.find('\0') == std::string::npos && !rule.target.empty() &&
        rule.target.size() <= maxRuleName && rule.target.find('\0') == std::string::npos &&
        rule.pair < 16 && (!rule.appRegex || validRegex(rule.app)) &&
        (!rule.targetRegex || validRegex(rule.target));
}

inline std::string ruleLine(const Rule &rule) {
    return std::string(rule.forward ? "f\t" : rule.capture ? "c\t" : "p\t") +
        (rule.appRegex ? "r\t" : "e\t") + (rule.targetRegex ? "r\t" : "e\t") +
        std::to_string(rule.pair) + "\t" + hexEncode(rule.app) + "\t" + hexEncode(rule.target) + "\n";
}

inline std::string rulesText(const std::vector<Rule> &rules) {
    std::string output = rulesHeader;
    for (const auto &rule : rules) output += ruleLine(rule);
    return output;
}

inline bool parseRules(std::string_view input, std::vector<Rule> &rules) {
    const std::string_view header(rulesHeader);
    if (input.substr(0, header.size()) != header) return false;
    input.remove_prefix(header.size());
    if (input.substr(0, std::string_view(virtualChannelsOff).size()) == virtualChannelsOff)
        input.remove_prefix(std::string_view(virtualChannelsOff).size());
    std::vector<Rule> parsed;
    while (!input.empty()) {
        const size_t end = input.find('\n');
        if (end == std::string_view::npos || parsed.size() == maxRules) return false;
        std::string_view line = input.substr(0, end);
        input.remove_prefix(end + 1);
        std::string_view fields[6];
        for (size_t i = 0; i < 5; ++i) {
            const size_t tab = line.find('\t');
            if (tab == std::string_view::npos) return false;
            fields[i] = line.substr(0, tab);
            line.remove_prefix(tab + 1);
        }
        fields[5] = line;
        Rule rule;
        if (fields[0] == "c") rule.capture = true;
        else if (fields[0] == "f") rule.forward = true;
        else if (fields[0] != "p") return false;
        if (fields[1] == "r") rule.appRegex = true;
        else if (fields[1] != "e") return false;
        if (fields[2] == "r") rule.targetRegex = true;
        else if (fields[2] != "e") return false;
        const auto number = std::from_chars(fields[3].data(), fields[3].data() + fields[3].size(), rule.pair);
        if (number.ec != std::errc{} || number.ptr != fields[3].data() + fields[3].size() ||
            !hexDecode(fields[4], rule.app) || !hexDecode(fields[5], rule.target) ||
            !validRule(rule)) return false;
        parsed.push_back(std::move(rule));
    }
    rules.swap(parsed);
    return true;
}

inline bool hasForwardRules(const std::vector<Rule> &rules) {
    for (const auto &rule : rules) if (rule.forward) return true;
    return false;
}

// Companions without the "forward" capability reject unknown rule kinds, so they receive
// the stored rules without forward lines.
inline std::string rulesForDesktop(const std::string &text, bool forward) {
    if (forward) return text;
    std::string output;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        end = end == std::string::npos ? text.size() : end + 1;
        if (text.compare(start, 2, "f\t") != 0) output.append(text, start, end - start);
        start = end;
    }
    return output;
}

inline bool ruleMatches(const std::string &pattern, bool regex, const std::string &value) {
    if (!regex) return pattern == value;
    regex_t compiled{};
    if (regcomp(&compiled, pattern.c_str(), REG_EXTENDED | REG_NOSUB) != 0) return false;
    const bool match = regexec(&compiled, value.c_str(), 0, nullptr, 0) == 0;
    regfree(&compiled);
    return match;
}

// Normalizes volatile PipeWire/WirePlumber instance suffixes so device rules
// survive host reboots, USB bus re-enumeration, and Bluetooth reconnects.
inline std::string canonicalDeviceName(std::string_view name) {
    bool monitor = false;
    constexpr std::string_view monitorSuffix = ".monitor";
    if (name.size() > monitorSuffix.size() &&
        name.compare(name.size() - monitorSuffix.size(), monitorSuffix.size(), monitorSuffix) == 0) {
        monitor = true;
        name.remove_suffix(monitorSuffix.size());
    }

    auto bluezBase = [&](std::string_view prefix) -> std::string_view {
        if (name.compare(0, prefix.size(), prefix) != 0) return {};
        const size_t dot = name.find('.', prefix.size());
        if (dot == std::string_view::npos || dot == prefix.size()) return {};
        return name.substr(0, dot);
    };

    std::string base;
    if (const auto bluez = bluezBase("bluez_output."); !bluez.empty()) {
        base.assign(bluez);
    } else if (const auto bluez = bluezBase("bluez_input."); !bluez.empty()) {
        base.assign(bluez);
    } else {
        const size_t dot = name.rfind('.');
        if (dot != std::string_view::npos && dot + 1 < name.size()) {
            bool allDigits = true;
            for (size_t i = dot + 1; i < name.size(); ++i) {
                if (name[i] < '0' || name[i] > '9') { allDigits = false; break; }
            }
            if (allDigits) name = name.substr(0, dot);
        }
        if (name.compare(0, 16, "alsa_output.usb-") == 0 ||
            name.compare(0, 15, "alsa_input.usb-") == 0) {
            const size_t profileDot = name.find('.', 12);
            if (profileDot != std::string_view::npos && profileDot >= 19 &&
                name[profileDot - 3] == '-' &&
                name[profileDot - 2] >= '0' && name[profileDot - 2] <= '9' &&
                name[profileDot - 1] >= '0' && name[profileDot - 1] <= '9') {
                base.assign(name.substr(0, profileDot - 3));
                base.append(name.substr(profileDot));
            }
        }
        if (base.empty()) base.assign(name);
    }

    if (monitor) base += monitorSuffix;
    return base;
}

inline bool autoVirtualPair(std::string_view name, bool &capture, std::string_view &pairSuffix) {
    if (name.compare(0, 14, "audiox_auto_p_") == 0) capture = false;
    else if (name.compare(0, 14, "audiox_auto_c_") == 0) capture = true;
    else return false;
    const size_t sep = name.rfind('_');
    if (sep == std::string_view::npos || sep <= 14 || sep + 1 >= name.size()) return false;
    for (size_t i = 14; i < sep; ++i)
        if (name[i] < '0' || name[i] > '9') return false;
    for (size_t i = sep + 1; i < name.size(); ++i)
        if (name[i] < '0' || name[i] > '9') return false;
    pairSuffix = name.substr(sep + 1);
    return true;
}

} // namespace desktop
