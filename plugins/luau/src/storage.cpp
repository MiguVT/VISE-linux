#include "storage.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vise::luau {

namespace {

std::atomic<uint64_t> tmp_counter{0};

bool is_ascii_alpha(char ch) noexcept
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool is_ascii_digit(char ch) noexcept
{
    return ch >= '0' && ch <= '9';
}

char to_upper_ascii(char ch) noexcept
{
    if (ch >= 'a' && ch <= 'z')
        return static_cast<char>(ch - 'a' + 'A');
    return ch;
}

bool is_windows_reserved_name(std::string_view stem) noexcept
{
    // Strip anything after the first dot, because Windows treats "CON.txt" as reserved too.
    const std::size_t dot = stem.find('.');
    const std::string_view base = (dot == std::string_view::npos) ? stem : stem.substr(0, dot);
    if (base.empty() || base.size() > 4u)
        return false;

    std::string upper;
    upper.reserve(base.size());
    for (char ch : base)
        upper.push_back(to_upper_ascii(ch));

    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL")
        return true;
    if (upper.size() == 4u &&
        (upper.starts_with("COM") || upper.starts_with("LPT")) &&
        upper[3] >= '1' && upper[3] <= '9') {
        return true;
    }
    return false;
}

bool append_checked(std::string& out, std::string_view text, std::size_t max_bytes) noexcept
{
    if (text.size() > max_bytes || out.size() > max_bytes - text.size())
        return false;
    try {
        out.append(text.data(), text.size());
        return true;
    } catch (...) {
        return false;
    }
}

bool append_char_checked(std::string& out, char ch, std::size_t max_bytes) noexcept
{
    if (out.size() >= max_bytes)
        return false;
    try {
        out.push_back(ch);
        return true;
    } catch (...) {
        return false;
    }
}

bool serialize_string(std::string_view text, std::string& out, std::size_t max_bytes) noexcept
{
    static constexpr char hex[] = "0123456789abcdef";
    if (!append_char_checked(out, '"', max_bytes))
        return false;
    for (unsigned char ch : text) {
        switch (ch) {
        case '"':
            if (!append_checked(out, "\\\"", max_bytes))
                return false;
            break;
        case '\\':
            if (!append_checked(out, "\\\\", max_bytes))
                return false;
            break;
        case '\b':
            if (!append_checked(out, "\\b", max_bytes))
                return false;
            break;
        case '\f':
            if (!append_checked(out, "\\f", max_bytes))
                return false;
            break;
        case '\n':
            if (!append_checked(out, "\\n", max_bytes))
                return false;
            break;
        case '\r':
            if (!append_checked(out, "\\r", max_bytes))
                return false;
            break;
        case '\t':
            if (!append_checked(out, "\\t", max_bytes))
                return false;
            break;
        default:
            if (ch < 0x20u) {
                const char esc[6] = {
                    '\\', 'u', '0', '0',
                    hex[(ch >> 4u) & 0x0Fu],
                    hex[ch & 0x0Fu]
                };
                if (!append_checked(out, std::string_view(esc, sizeof(esc)), max_bytes))
                    return false;
            } else {
                if (!append_char_checked(out, static_cast<char>(ch), max_bytes))
                    return false;
            }
            break;
        }
    }
    return append_char_checked(out, '"', max_bytes);
}

bool serialize_number(double num, std::string& out, std::size_t max_bytes) noexcept
{
    if (!std::isfinite(num))
        return false;
    if (num == 0.0)
        num = 0.0; // Normalize -0.0 to 0

    // Emit exact integers cleanly without decimal suffix when in safe 53-bit range.
    constexpr double kMaxExactInt = 9007199254740992.0; // 2^53
    if (std::trunc(num) == num && num >= -kMaxExactInt && num <= kMaxExactInt) {
        const auto iv = static_cast<int64_t>(num);
        char buf[32]{};
        const auto res = std::to_chars(buf, buf + sizeof(buf), iv);
        if (res.ec != std::errc{})
            return false;
        return append_checked(out, std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)),
                              max_bytes);
    }

    char buf[64]{};
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    const auto res = std::to_chars(buf, buf + sizeof(buf), num);
    if (res.ec == std::errc{}) {
        return append_checked(out, std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)),
                              max_bytes);
    }
#endif
    const int written = std::snprintf(buf, sizeof(buf), "%.17g", num);
    if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(buf))
        return false;
    for (int i = 0; i < written; ++i) {
        if (buf[i] == ',')
            buf[i] = '.';
    }
    return append_checked(out, std::string_view(buf, static_cast<std::size_t>(written)), max_bytes);
}

bool serialize_value(const DataValue& val, std::string& out, std::size_t max_bytes,
                     std::size_t depth) noexcept
{
    if (depth > max_data_depth + 2u)
        return false;

    if (val.is_null())
        return append_checked(out, "null", max_bytes);
    if (val.is_bool())
        return append_checked(out, std::get<bool>(val.value) ? "true" : "false", max_bytes);
    if (val.is_number())
        return serialize_number(std::get<double>(val.value), out, max_bytes);
    if (val.is_string())
        return serialize_string(std::get<std::string>(val.value), out, max_bytes);

    if (val.is_array()) {
        const auto& arr = std::get<DataArray>(val.value);
        if (!append_char_checked(out, '[', max_bytes))
            return false;
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (i > 0u && !append_char_checked(out, ',', max_bytes))
                return false;
            if (!serialize_value(arr[i], out, max_bytes, depth + 1u))
                return false;
        }
        return append_char_checked(out, ']', max_bytes);
    }

    if (val.is_object()) {
        const auto& obj = std::get<DataObject>(val.value);
        if (!append_char_checked(out, '{', max_bytes))
            return false;
        bool first = true;
        for (const auto& [k, v] : obj) {
            if (!first && !append_char_checked(out, ',', max_bytes))
                return false;
            first = false;
            if (!serialize_string(k, out, max_bytes))
                return false;
            if (!append_char_checked(out, ':', max_bytes))
                return false;
            if (!serialize_value(v, out, max_bytes, depth + 1u))
                return false;
        }
        return append_char_checked(out, '}', max_bytes);
    }

    return false;
}

class JsonParser {
public:
    JsonParser(std::string_view input, std::size_t max_depth, std::size_t max_nodes) noexcept
        : input_(input), max_depth_(max_depth), max_nodes_(max_nodes)
    {
    }

    bool parse(DataValue& out) noexcept
    {
        try {
            skip_ws();
            if (!parse_value(out, 0u))
                return false;
            skip_ws();
            return pos_ == input_.size();
        } catch (...) {
            return false;
        }
    }

private:
    void skip_ws() noexcept
    {
        while (pos_ < input_.size()) {
            const char ch = input_[pos_];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
                ++pos_;
            else
                break;
        }
    }

    bool peek(char& ch) const noexcept
    {
        if (pos_ >= input_.size())
            return false;
        ch = input_[pos_];
        return true;
    }

    bool consume(std::string_view lit) noexcept
    {
        if (input_.size() - pos_ < lit.size())
            return false;
        if (input_.substr(pos_, lit.size()) != lit)
            return false;
        pos_ += lit.size();
        return true;
    }

    bool parse_hex4(uint32_t& out) noexcept
    {
        if (input_.size() - pos_ < 4u)
            return false;
        uint32_t val = 0;
        for (std::size_t i = 0; i < 4u; ++i) {
            const char ch = input_[pos_++];
            uint32_t d = 0;
            if (ch >= '0' && ch <= '9')
                d = static_cast<uint32_t>(ch - '0');
            else if (ch >= 'a' && ch <= 'f')
                d = 10u + static_cast<uint32_t>(ch - 'a');
            else if (ch >= 'A' && ch <= 'F')
                d = 10u + static_cast<uint32_t>(ch - 'A');
            else
                return false;
            val = (val << 4u) | d;
        }
        out = val;
        return true;
    }

    static void append_utf8(std::string& out, uint32_t cp)
    {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool parse_string(std::string& out)
    {
        if (pos_ >= input_.size() || input_[pos_] != '"')
            return false;
        ++pos_;
        out.clear();
        while (pos_ < input_.size()) {
            const char ch = input_[pos_++];
            if (ch == '"')
                return true;
            if (static_cast<unsigned char>(ch) < 0x20u)
                return false;
            if (ch == '\\') {
                if (pos_ >= input_.size())
                    return false;
                const char esc = input_[pos_++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t code = 0;
                    if (!parse_hex4(code))
                        return false;
                    if (code >= 0xD800u && code <= 0xDBFFu) {
                        if (!consume("\\u"))
                            return false;
                        uint32_t low = 0;
                        if (!parse_hex4(low) || low < 0xDC00u || low > 0xDFFFu)
                            return false;
                        code = 0x10000u + (((code - 0xD800u) << 10u) | (low - 0xDC00u));
                    } else if (code >= 0xDC00u && code <= 0xDFFFu) {
                        return false;
                    }
                    append_utf8(out, code);
                    break;
                }
                default:
                    return false;
                }
            } else {
                out.push_back(ch);
            }
            if (out.size() > max_data_string_bytes)
                return false;
        }
        return false;
    }

    bool parse_number(double& out) noexcept
    {
        const std::size_t start = pos_;
        if (pos_ < input_.size() && input_[pos_] == '-')
            ++pos_;
        if (pos_ >= input_.size())
            return false;
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && is_ascii_digit(input_[pos_]))
                ++pos_;
        } else {
            return false;
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            if (pos_ >= input_.size() || !is_ascii_digit(input_[pos_]))
                return false;
            while (pos_ < input_.size() && is_ascii_digit(input_[pos_]))
                ++pos_;
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-'))
                ++pos_;
            if (pos_ >= input_.size() || !is_ascii_digit(input_[pos_]))
                return false;
            while (pos_ < input_.size() && is_ascii_digit(input_[pos_]))
                ++pos_;
        }

        const std::string_view token = input_.substr(start, pos_ - start);
        if (token.empty() || token.size() > 128u)
            return false;

        double val = 0.0;
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
        const auto res = std::from_chars(token.data(), token.data() + token.size(), val);
        if (res.ec == std::errc{} && res.ptr == token.data() + token.size() && std::isfinite(val)) {
            out = val;
            return true;
        }
        return false;
#else
        char copy[129]{};
        std::copy_n(token.data(), token.size(), copy);
        char* end = nullptr;
        val = std::strtod(copy, &end);
        if (end != copy + token.size() || !std::isfinite(val))
            return false;
        out = val;
        return true;
#endif
    }

    bool parse_value(DataValue& out, std::size_t depth)
    {
        if (depth > max_depth_ || ++nodes_ > max_nodes_)
            return false;
        skip_ws();
        char ch = 0;
        if (!peek(ch))
            return false;

        if (ch == 'n') {
            if (!consume("null"))
                return false;
            out = DataValue(nullptr);
            return true;
        }
        if (ch == 't') {
            if (!consume("true"))
                return false;
            out = DataValue(true);
            return true;
        }
        if (ch == 'f') {
            if (!consume("false"))
                return false;
            out = DataValue(false);
            return true;
        }
        if (ch == '"') {
            std::string str;
            if (!parse_string(str))
                return false;
            out = DataValue(std::move(str));
            return true;
        }
        if (ch == '-' || is_ascii_digit(ch)) {
            double num = 0.0;
            if (!parse_number(num))
                return false;
            out = DataValue(num);
            return true;
        }
        if (ch == '[') {
            ++pos_;
            DataArray arr;
            skip_ws();
            if (peek(ch) && ch == ']') {
                ++pos_;
                out = DataValue(std::move(arr));
                return true;
            }
            while (true) {
                DataValue elem;
                if (!parse_value(elem, depth + 1u))
                    return false;
                arr.push_back(std::move(elem));
                skip_ws();
                if (!peek(ch))
                    return false;
                if (ch == ']') {
                    ++pos_;
                    out = DataValue(std::move(arr));
                    return true;
                }
                if (ch != ',')
                    return false;
                ++pos_;
            }
        }
        if (ch == '{') {
            ++pos_;
            DataObject obj;
            skip_ws();
            if (peek(ch) && ch == '}') {
                ++pos_;
                out = DataValue(std::move(obj));
                return true;
            }
            while (true) {
                skip_ws();
                std::string key;
                if (!parse_string(key))
                    return false;
                skip_ws();
                if (!peek(ch) || ch != ':')
                    return false;
                ++pos_;
                DataValue val;
                if (!parse_value(val, depth + 1u))
                    return false;
                obj.insert_or_assign(std::move(key), std::move(val));
                skip_ws();
                if (!peek(ch))
                    return false;
                if (ch == '}') {
                    ++pos_;
                    out = DataValue(std::move(obj));
                    return true;
                }
                if (ch != ',')
                    return false;
                ++pos_;
            }
        }
        return false;
    }

    std::string_view input_;
    std::size_t pos_ = 0;
    std::size_t max_depth_ = 0;
    std::size_t max_nodes_ = 0;
    std::size_t nodes_ = 0;
};

std::filesystem::path normalize_dir_path(const std::filesystem::path& dir)
{
    std::filesystem::path normalized = dir.lexically_normal();
    while (!normalized.has_filename() && normalized.has_relative_path()) {
        std::filesystem::path parent = normalized.parent_path();
        if (parent == normalized)
            break;
        normalized = std::move(parent);
    }
    return normalized;
}

bool atomic_replace_file(const std::filesystem::path& tmp_path,
                         const std::filesystem::path& target_path) noexcept
{
#ifdef _WIN32
    return ::MoveFileExW(tmp_path.c_str(), target_path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    std::filesystem::rename(tmp_path, target_path, ec);
    return !ec;
#endif
}

} // namespace

bool serialize_json(const DataValue& root, std::string& out, std::size_t max_bytes) noexcept
{
    out.clear();
    return serialize_value(root, out, max_bytes, 0u);
}

bool parse_json(std::string_view json, DataValue& out, std::size_t max_bytes,
                std::size_t max_depth, std::size_t max_nodes) noexcept
{
    if (json.empty() || json.size() > max_bytes)
        return false;
    JsonParser parser(json, max_depth, max_nodes);
    return parser.parse(out);
}

bool is_valid_storage_key(std::string_view key) noexcept
{
    if (key.empty() || key.size() > max_storage_key_bytes)
        return false;
    return key.find('\0') == std::string_view::npos;
}

std::optional<std::filesystem::path> resolve_storage_path(
    const std::filesystem::path& scripts_dir, std::string_view script_stem) noexcept
{
    try {
        if (scripts_dir.empty() || !scripts_dir.is_absolute())
            return std::nullopt;
        if (script_stem.empty() || script_stem.size() > max_storage_stem_bytes)
            return std::nullopt;
        if (script_stem.front() == '.' || script_stem.back() == '.')
            return std::nullopt;
        if (script_stem.find("..") != std::string_view::npos)
            return std::nullopt;

        for (char ch : script_stem) {
            if (!(is_ascii_alpha(ch) || is_ascii_digit(ch) || ch == '_' || ch == '-' || ch == '.'))
                return std::nullopt;
        }
        if (is_windows_reserved_name(script_stem))
            return std::nullopt;

        const std::filesystem::path normalized_dir = normalize_dir_path(scripts_dir);

        std::error_code ec;
        const auto root_status = std::filesystem::symlink_status(normalized_dir, ec);
        if (ec || std::filesystem::is_symlink(root_status) ||
            !std::filesystem::is_directory(root_status)) {
            return std::nullopt;
        }

        const std::filesystem::path data_dir = normalized_dir / ".data";
        const auto data_status = std::filesystem::symlink_status(data_dir, ec);
        if (!ec) {
            if (std::filesystem::is_symlink(data_status) ||
                !std::filesystem::is_directory(data_status)) {
                return std::nullopt;
            }
        }

        const std::string filename = std::string(script_stem) + ".json";
        const std::filesystem::path target = data_dir / filename;

        if (target.lexically_normal().parent_path() != data_dir.lexically_normal())
            return std::nullopt;

        const auto target_status = std::filesystem::symlink_status(target, ec);
        if (!ec) {
            if (std::filesystem::is_symlink(target_status) ||
                !std::filesystem::is_regular_file(target_status)) {
                return std::nullopt;
            }
        }

        return target;
    } catch (...) {
        return std::nullopt;
    }
}

ScriptStorage::ScriptStorage(std::filesystem::path file_path, std::size_t max_bytes)
    : file_path_(std::move(file_path)),
      max_bytes_(std::clamp(max_bytes, std::size_t{4u * 1024u}, std::size_t{1024u * 1024u}))
{
}

void ScriptStorage::set_max_bytes(std::size_t max_bytes) noexcept
{
    max_bytes_ = std::clamp(max_bytes, std::size_t{4u * 1024u}, std::size_t{1024u * 1024u});
}

bool ScriptStorage::load() noexcept
{
    entries_.clear();
    if (file_path_.empty())
        return true;

    try {
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(file_path_, ec);
        if (status.type() == std::filesystem::file_type::not_found)
            return true; // File does not exist yet.
        if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
            return false;

        const auto file_size = std::filesystem::file_size(file_path_, ec);
        if (ec || file_size > max_bytes_)
            return false;
        if (file_size == 0u)
            return true;

        std::ifstream stream(file_path_, std::ios::binary);
        if (!stream)
            return false;
        std::string contents(static_cast<std::size_t>(file_size), '\0');
        stream.read(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!stream || stream.gcount() != static_cast<std::streamsize>(contents.size()))
            return false;

        DataValue parsed;
        if (!parse_json(contents, parsed, max_bytes_))
            return false;
        if (!parsed.is_object())
            return false;

        auto& obj = std::get<DataObject>(parsed.value);
        if (obj.size() > max_storage_keys)
            return false;
        for (const auto& entry : obj) {
            if (!is_valid_storage_key(entry.first))
                return false;
        }

        entries_ = std::move(obj);
        return true;
    } catch (...) {
        entries_.clear();
        return false;
    }
}

const DataValue* ScriptStorage::get(std::string_view key) const noexcept
{
    if (!is_valid_storage_key(key))
        return nullptr;
    try {
        const auto it = entries_.find(std::string(key));
        if (it == entries_.end())
            return nullptr;
        return &it->second;
    } catch (...) {
        return nullptr;
    }
}

bool ScriptStorage::persist_locked(const DataObject& candidate) noexcept
{
    std::string serialized;
    if (!serialize_json(DataValue(candidate), serialized, max_bytes_))
        return false;

    if (file_path_.empty())
        return true;

    try {
        std::error_code ec;
        const std::filesystem::path data_dir = file_path_.parent_path();
        const auto dir_status = std::filesystem::symlink_status(data_dir, ec);
        if (ec) {
            if (!std::filesystem::create_directory(data_dir, ec) && ec)
                return false;
        } else if (std::filesystem::is_symlink(dir_status) ||
                   !std::filesystem::is_directory(dir_status)) {
            return false;
        }

        const auto target_status = std::filesystem::symlink_status(file_path_, ec);
        if (!ec && (std::filesystem::is_symlink(target_status) ||
                    !std::filesystem::is_regular_file(target_status))) {
            return false;
        }

        const uint64_t seq = tmp_counter.fetch_add(1u, std::memory_order_relaxed);
        const std::filesystem::path tmp_path =
            data_dir / (file_path_.filename().string() + ".tmp." + std::to_string(seq));

        {
            std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
            out.flush();
            if (!out) {
                out.close();
                std::filesystem::remove(tmp_path, ec);
                return false;
            }
        }

        if (!atomic_replace_file(tmp_path, file_path_)) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool ScriptStorage::set(std::string_view key, DataValue value) noexcept
{
    if (!is_valid_storage_key(key))
        return false;
    if (value.is_null())
        return remove(key);

    try {
        std::string key_str(key);
        const bool exists = entries_.contains(key_str);
        if (!exists && entries_.size() >= max_storage_keys)
            return false;

        DataObject candidate = entries_;
        candidate.insert_or_assign(std::move(key_str), std::move(value));
        if (!persist_locked(candidate))
            return false;
        entries_ = std::move(candidate);
        return true;
    } catch (...) {
        return false;
    }
}

bool ScriptStorage::remove(std::string_view key) noexcept
{
    if (!is_valid_storage_key(key))
        return false;
    try {
        const auto it = entries_.find(std::string(key));
        if (it == entries_.end())
            return false;

        DataObject candidate = entries_;
        candidate.erase(std::string(key));
        if (!persist_locked(candidate))
            return false;
        entries_ = std::move(candidate);
        return true;
    } catch (...) {
        return false;
    }
}

bool ScriptStorage::clear() noexcept
{
    try {
        DataObject empty;
        if (!file_path_.empty()) {
            std::error_code ec;
            if (std::filesystem::exists(file_path_, ec)) {
                if (!persist_locked(empty))
                    return false;
            }
        }
        entries_.clear();
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<std::string> ScriptStorage::keys() const
{
    std::vector<std::string> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_)
        out.push_back(entry.first);
    return out;
}

std::optional<std::filesystem::path> resolve_menu_bridge_dir() noexcept
{
    try {
#ifdef _WIN32
        const wchar_t* local_app_data = _wgetenv(L"LOCALAPPDATA");
        if (local_app_data != nullptr && local_app_data[0] != L'\0') {
            std::filesystem::path dir = std::filesystem::path(local_app_data) / L"VISE";
            if (dir.is_absolute())
                return dir;
        }
        std::error_code ec;
        const auto tmp = std::filesystem::temp_directory_path(ec);
        if (ec || tmp.empty())
            return std::nullopt;
        return tmp / L"VISE";
#else
        std::error_code ec;
        const auto tmp = std::filesystem::temp_directory_path(ec);
        if (ec || tmp.empty())
            return std::nullopt;
        return tmp / "VISE";
#endif
    } catch (...) {
        return std::nullopt;
    }
}

bool write_menu_bridge_json(std::string_view json_text,
                            const std::filesystem::path& bridge_dir_override) noexcept
{
    if (json_text.empty() || json_text.size() > max_menu_bridge_bytes)
        return false;
    if (json_text.find('\0') != std::string_view::npos)
        return false;

    DataValue parsed;
    if (!parse_json(json_text, parsed, max_menu_bridge_bytes) || !parsed.is_object())
        return false;

    try {
        std::filesystem::path dir;
        if (!bridge_dir_override.empty()) {
            if (!bridge_dir_override.is_absolute())
                return false;
            dir = normalize_dir_path(bridge_dir_override);
        } else {
            const auto resolved = resolve_menu_bridge_dir();
            if (!resolved)
                return false;
            dir = normalize_dir_path(*resolved);
        }

        std::error_code ec;
        const auto dir_status = std::filesystem::symlink_status(dir, ec);
        if (ec) {
            if (!std::filesystem::create_directories(dir, ec) && ec)
                return false;
        } else if (std::filesystem::is_symlink(dir_status) ||
                   !std::filesystem::is_directory(dir_status)) {
            return false;
        }

        const std::filesystem::path target = dir / "custom_menu.json";
        if (target.lexically_normal().parent_path() != dir.lexically_normal())
            return false;

        const auto target_status = std::filesystem::symlink_status(target, ec);
        if (!ec && (std::filesystem::is_symlink(target_status) ||
                    !std::filesystem::is_regular_file(target_status))) {
            return false;
        }

        const uint64_t seq = tmp_counter.fetch_add(1u, std::memory_order_relaxed);
        const std::filesystem::path tmp_path =
            dir / ("custom_menu.json.tmp." + std::to_string(seq));

        {
            std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(json_text.data(), static_cast<std::streamsize>(json_text.size()));
            out.flush();
            if (!out) {
                out.close();
                std::filesystem::remove(tmp_path, ec);
                return false;
            }
        }

        if (!atomic_replace_file(tmp_path, target)) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

std::optional<std::string> read_menu_bridge_cmd_json(
    const std::filesystem::path& bridge_dir_override) noexcept
{
    try {
        std::filesystem::path dir;
        if (!bridge_dir_override.empty()) {
            if (!bridge_dir_override.is_absolute())
                return std::nullopt;
            dir = normalize_dir_path(bridge_dir_override);
        } else {
            const auto resolved = resolve_menu_bridge_dir();
            if (!resolved)
                return std::nullopt;
            dir = normalize_dir_path(*resolved);
        }

        std::error_code ec;
        const auto dir_status = std::filesystem::symlink_status(dir, ec);
        if (ec || std::filesystem::is_symlink(dir_status) ||
            !std::filesystem::is_directory(dir_status)) {
            return std::nullopt;
        }

        const std::filesystem::path target = dir / "custom_menu_cmd.json";
        if (target.lexically_normal().parent_path() != dir.lexically_normal())
            return std::nullopt;

        const auto target_status = std::filesystem::symlink_status(target, ec);
        if (ec || std::filesystem::is_symlink(target_status) ||
            !std::filesystem::is_regular_file(target_status)) {
            return std::nullopt;
        }

        const auto file_size = std::filesystem::file_size(target, ec);
        if (ec || file_size == 0u || file_size > max_menu_bridge_bytes)
            return std::nullopt;

        std::ifstream stream(target, std::ios::binary);
        if (!stream)
            return std::nullopt;
        std::string contents(static_cast<std::size_t>(file_size), '\0');
        stream.read(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!stream || stream.gcount() != static_cast<std::streamsize>(contents.size()))
            return std::nullopt;

        return contents;
    } catch (...) {
        return std::nullopt;
    }
}

} // namespace vise::luau
