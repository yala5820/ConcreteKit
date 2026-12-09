#include <concrete/modules/resource/device_profile_loader.hpp>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <locale>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>

namespace concrete::modules::resource {
namespace {

class JsonReader {
public:
    explicit JsonReader(std::string_view input) : input_(input) {}

    core::Result<core::Value> read() {
        core::Value root;
        if (value(root, 0)) {
            whitespace();
            if (pos_ == input_.size()) return core::Result<core::Value>::success(std::move(root));
        }
        return core::Result<core::Value>::failure(
            {core::ErrorCode::InvalidArgument, "Invalid profile JSON at byte " + std::to_string(pos_)});
    }

private:
    char peek() const { return pos_ < input_.size() ? input_[pos_] : '\0'; }
    bool take(char c) {
        if (peek() != c) return false;
        ++pos_;
        return true;
    }
    void whitespace() {
        while (peek() == ' ' || peek() == '\n' || peek() == '\r' || peek() == '\t') ++pos_;
    }
    static bool digit(char c) { return c >= '0' && c <= '9'; }

    bool number(core::Value& out) {
        const auto start = pos_;
        take('-');
        if (!take('0')) {
            if (!digit(peek())) return false;
            while (digit(peek())) ++pos_;
        }
        bool integer = true;
        if (take('.')) {
            integer = false;
            if (!digit(peek())) return false;
            while (digit(peek())) ++pos_;
        }
        if (take('e') || take('E')) {
            integer = false;
            if (!take('+')) take('-');
            if (!digit(peek())) return false;
            while (digit(peek())) ++pos_;
        }
        const auto token = input_.substr(start, pos_ - start);
        if (integer) {
            std::int64_t n;
            if (std::from_chars(token.data(), token.data() + token.size(), n).ec != std::errc{}) return false;
            out = n;
        } else {
            std::istringstream stream{std::string(token)};
            stream.imbue(std::locale::classic());
            double n;
            if (!(stream >> n) || !std::isfinite(n)) return false;
            out = n;
        }
        return true;
    }

    bool hex_quad(std::uint32_t& cp) {
        cp = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const auto c = peek();
            unsigned nibble;
            if (digit(c)) nibble = c - '0';
            else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') nibble = c - 'A' + 10;
            else return false;
            cp = (cp << 4) | nibble;
            ++pos_;
        }
        return true;
    }
    bool unicode_escape(std::string& out) {
        std::uint32_t cp;
        if (!hex_quad(cp)) return false;
        if (cp >= 0xd800 && cp <= 0xdbff) {
            std::uint32_t low;
            if (!take('\\') || !take('u') || !hex_quad(low) || low < 0xdc00 || low > 0xdfff) return false;
            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
        } else if (cp >= 0xdc00 && cp <= 0xdfff) {
            return false;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else {
            const unsigned tails = cp < 0x800 ? 1 : (cp < 0x10000 ? 2 : 3);
            const unsigned prefix = tails == 1 ? 0xc0 : (tails == 2 ? 0xe0 : 0xf0);
            out.push_back(static_cast<char>(prefix | (cp >> (6 * tails))));
            for (unsigned i = tails; i > 0; --i) {
                out.push_back(static_cast<char>(0x80 | ((cp >> (6 * (i - 1))) & 0x3f)));
            }
        }
        return true;
    }
    bool raw_utf8(std::string& out) {
        const auto start = pos_;
        const auto lead = static_cast<unsigned char>(input_[pos_++]);
        if (lead < 0xc2 || lead > 0xf4) return false;
        const unsigned tails = lead < 0xe0 ? 1 : (lead < 0xf0 ? 2 : 3);
        std::uint32_t cp = lead & (0x7f >> (tails + 1));
        for (unsigned i = 0; i < tails; ++i) {
            const auto c = static_cast<unsigned char>(peek());
            if ((c & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (c & 0x3f);
            ++pos_;
        }
        if ((tails == 2 && cp < 0x800) || (tails == 3 && cp < 0x10000) ||
            (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) return false;
        out.append(input_.substr(start, pos_ - start));
        return true;
    }
    bool string(std::string& out) {
        if (!take('"')) return false;
        while (!take('"')) {
            const auto c = static_cast<unsigned char>(peek());
            if (c < 0x20) return false;
            if (c >= 0x80) {
                if (!raw_utf8(out)) return false;
            } else if (take('\\')) {
                const char escape = peek();
                if (pos_ == input_.size()) return false;
                ++pos_;
                switch (escape) {
                case '"': case '\\': case '/': out.push_back(escape); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': if (!unicode_escape(out)) return false; break;
                default: return false;
                }
            } else {
                out.push_back(input_[pos_++]);
            }
        }
        return true;
    }

    bool object(core::Value& out, unsigned depth) {
        core::Value::Object members;
        whitespace();
        if (!take('}')) {
            do {
                whitespace();
                std::string key;
                core::Value item;
                if (!string(key)) return false;
                whitespace();
                if (!take(':') || !value(item, depth)) return false;
                if (!members.emplace(std::move(key), std::move(item)).second) return false;
                whitespace();
            } while (take(','));
            if (!take('}')) return false;
        }
        out = std::move(members);
        return true;
    }
    bool array(core::Value& out, unsigned depth) {
        core::Value::Array items;
        whitespace();
        if (!take(']')) {
            do {
                if (!value(items.emplace_back(), depth)) return false;
                whitespace();
            } while (take(','));
            if (!take(']')) return false;
        }
        out = std::move(items);
        return true;
    }
    bool literal(std::string_view word, core::Value item, core::Value& out) {
        if (input_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        out = std::move(item);
        return true;
    }
    bool value(core::Value& out, unsigned depth) {
        whitespace();
        if (take('{')) return depth < 32 && object(out, depth + 1);
        if (take('[')) return depth < 32 && array(out, depth + 1);
        if (peek() == '"') {
            std::string s;
            if (!string(s)) return false;
            out = std::move(s);
            return true;
        }
        if (peek() == 'n') return literal("null", nullptr, out);
        if (peek() == 't') return literal("true", true, out);
        if (peek() == 'f') return literal("false", false, out);
        return number(out);
    }

    std::string_view input_;
    std::size_t pos_ = 0;
};

}  // namespace

core::Result<concrete::resource::DeviceProfile> DeviceProfileLoader::from_json(std::string_view json_text) {
    auto parsed = JsonReader(json_text).read();
    if (!parsed.ok()) return core::Result<concrete::resource::DeviceProfile>::failure(std::move(parsed).error());
    return from_value(parsed.value());
}

}  // namespace concrete::modules::resource
