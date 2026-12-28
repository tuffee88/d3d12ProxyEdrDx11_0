#pragma once
/*
 * Minimal dependency-free JSON reader shared by the probe-only PSO replay
 * testcase (overlay_test.cpp) and the offline DXBC audit tool (dxbc_inspect.cpp).
 * No WinRT/JSON library is pulled into the probe binaries.
 */

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

namespace mini_json
{
    /*Minimal recursive-descent JSON reader used only by the offline dump replay
     *testcase. Keeping it dependency-free avoids pulling JSON/WinRT headers
     *into the probe-only test binary.*/
    struct JsonValue
    {
        enum class Kind
        {
            Null,
            Bool,
            Number,
            String,
            Array,
            Object
        };

        Kind kind = Kind::Null;
        bool boolValue = false;
        double numberValue = 0.0;
        std::string stringValue;
        std::vector<JsonValue> arrayValue;
        std::vector<std::pair<std::string, JsonValue>> objectValue;

        const JsonValue* Find(const char* key) const
        {
            if (kind != Kind::Object)
            {
                return nullptr;
            }
            for (const auto& entry : objectValue)
            {
                if (entry.first == key)
                {
                    return &entry.second;
                }
            }
            return nullptr;
        }
    };

    class JsonParser
    {
    public:
        explicit JsonParser(const std::string& text) : text_(text) {}

        bool Parse(JsonValue& out, std::string& error)
        {
            SkipWhitespace();
            if (!ParseValue(out, error, 0))
            {
                return false;
            }
            SkipWhitespace();
            if (position_ != text_.size())
            {
                error = "trailing data after JSON document";
                return false;
            }
            return true;
        }

    private:
        void SkipWhitespace()
        {
            while (position_ < text_.size())
            {
                const char c = text_[position_];
                if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                {
                    break;
                }
                ++position_;
            }
        }

        bool ParseValue(JsonValue& out, std::string& error, int depth)
        {
            if (depth > 64)
            {
                error = "JSON nesting too deep";
                return false;
            }
            SkipWhitespace();
            if (position_ >= text_.size())
            {
                error = "unexpected end of JSON";
                return false;
            }
            const char c = text_[position_];
            if (c == '{')
            {
                return ParseObject(out, error, depth);
            }
            if (c == '[')
            {
                return ParseArray(out, error, depth);
            }
            if (c == '"')
            {
                out.kind = JsonValue::Kind::String;
                return ParseString(out.stringValue, error);
            }
            if (c == 't')
            {
                return ParseLiteral("true", JsonValue::Kind::Bool, true, out, error);
            }
            if (c == 'f')
            {
                return ParseLiteral("false", JsonValue::Kind::Bool, false, out, error);
            }
            if (c == 'n')
            {
                return ParseLiteral("null", JsonValue::Kind::Null, false, out, error);
            }
            if (c == '-' || (c >= '0' && c <= '9'))
            {
                return ParseNumber(out, error);
            }
            error = "unexpected character in JSON";
            return false;
        }

        bool ParseLiteral(const char* literal, JsonValue::Kind kind, bool boolValue,
                          JsonValue& out, std::string& error)
        {
            const size_t length = strlen(literal);
            if (text_.compare(position_, length, literal) != 0)
            {
                error = std::string("invalid literal, expected ") + literal;
                return false;
            }
            position_ += length;
            out.kind = kind;
            out.boolValue = boolValue;
            return true;
        }

        bool ParseNumber(JsonValue& out, std::string& error)
        {
            const size_t start = position_;
            if (position_ < text_.size() && text_[position_] == '-')
            {
                ++position_;
            }
            size_t digits = 0;
            while (position_ < text_.size() && text_[position_] >= '0' && text_[position_] <= '9')
            {
                ++position_;
                ++digits;
            }
            if (digits == 0)
            {
                error = "invalid JSON number";
                return false;
            }
            if (position_ < text_.size() && text_[position_] == '.')
            {
                ++position_;
                size_t fractionDigits = 0;
                while (position_ < text_.size() && text_[position_] >= '0' && text_[position_] <= '9')
                {
                    ++position_;
                    ++fractionDigits;
                }
                if (fractionDigits == 0)
                {
                    error = "invalid JSON fraction";
                    return false;
                }
            }
            if (position_ < text_.size() && (text_[position_] == 'e' || text_[position_] == 'E'))
            {
                ++position_;
                if (position_ < text_.size() && (text_[position_] == '+' || text_[position_] == '-'))
                {
                    ++position_;
                }
                size_t exponentDigits = 0;
                while (position_ < text_.size() && text_[position_] >= '0' && text_[position_] <= '9')
                {
                    ++position_;
                    ++exponentDigits;
                }
                if (exponentDigits == 0)
                {
                    error = "invalid JSON exponent";
                    return false;
                }
            }
            const std::string numberText = text_.substr(start, position_ - start);
            char* end = nullptr;
            out.kind = JsonValue::Kind::Number;
            out.numberValue = strtod(numberText.c_str(), &end);
            if (end == nullptr || *end != '\0')
            {
                error = "failed to parse JSON number";
                return false;
            }
            return true;
        }

        static void AppendUtf8(std::string& out, unsigned int codePoint)
        {
            if (codePoint <= 0x7Fu)
            {
                out += static_cast<char>(codePoint);
            }
            else if (codePoint <= 0x7FFu)
            {
                out += static_cast<char>(0xC0u | (codePoint >> 6));
                out += static_cast<char>(0x80u | (codePoint & 0x3Fu));
            }
            else if (codePoint <= 0xFFFFu)
            {
                out += static_cast<char>(0xE0u | (codePoint >> 12));
                out += static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu));
                out += static_cast<char>(0x80u | (codePoint & 0x3Fu));
            }
            else
            {
                out += static_cast<char>(0xF0u | (codePoint >> 18));
                out += static_cast<char>(0x80u | ((codePoint >> 12) & 0x3Fu));
                out += static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu));
                out += static_cast<char>(0x80u | (codePoint & 0x3Fu));
            }
        }

        bool ParseHex4(unsigned int& out)
        {
            if (position_ + 4 > text_.size())
            {
                return false;
            }
            out = 0;
            for (int i = 0; i < 4; ++i)
            {
                const char c = text_[position_++];
                out <<= 4;
                if (c >= '0' && c <= '9')
                {
                    out |= static_cast<unsigned int>(c - '0');
                }
                else if (c >= 'a' && c <= 'f')
                {
                    out |= static_cast<unsigned int>(c - 'a' + 10);
                }
                else if (c >= 'A' && c <= 'F')
                {
                    out |= static_cast<unsigned int>(c - 'A' + 10);
                }
                else
                {
                    return false;
                }
            }
            return true;
        }

        bool ParseString(std::string& out, std::string& error)
        {
            out.clear();
            if (position_ >= text_.size() || text_[position_] != '"')
            {
                error = "expected JSON string";
                return false;
            }
            ++position_;
            while (position_ < text_.size())
            {
                const unsigned char c = static_cast<unsigned char>(text_[position_++]);
                if (c == '"')
                {
                    return true;
                }
                if (c < 0x20)
                {
                    error = "control character in JSON string";
                    return false;
                }
                if (c != '\\')
                {
                    out += static_cast<char>(c);
                    continue;
                }
                if (position_ >= text_.size())
                {
                    error = "unterminated JSON escape";
                    return false;
                }
                const char escape = text_[position_++];
                switch (escape)
                {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u':
                {
                    unsigned int codePoint = 0;
                    if (!ParseHex4(codePoint))
                    {
                        error = "invalid JSON \\u escape";
                        return false;
                    }
                    if (codePoint >= 0xD800u && codePoint <= 0xDBFFu &&
                        position_ + 2 <= text_.size() && text_[position_] == '\\' &&
                        text_[position_ + 1] == 'u')
                    {
                        const size_t saved = position_;
                        position_ += 2;
                        unsigned int low = 0;
                        if (ParseHex4(low) && low >= 0xDC00u && low <= 0xDFFFu)
                        {
                            codePoint = 0x10000u + ((codePoint - 0xD800u) << 10) + (low - 0xDC00u);
                        }
                        else
                        {
                            position_ = saved;
                        }
                    }
                    AppendUtf8(out, codePoint);
                    break;
                }
                default:
                    error = "invalid JSON escape";
                    return false;
                }
            }
            error = "unterminated JSON string";
            return false;
        }

        bool ParseObject(JsonValue& out, std::string& error, int depth)
        {
            out.kind = JsonValue::Kind::Object;
            out.objectValue.clear();
            ++position_;
            SkipWhitespace();
            if (position_ < text_.size() && text_[position_] == '}')
            {
                ++position_;
                return true;
            }
            for (;;)
            {
                SkipWhitespace();
                std::string key;
                if (!ParseString(key, error))
                {
                    return false;
                }
                SkipWhitespace();
                if (position_ >= text_.size() || text_[position_] != ':')
                {
                    error = "expected ':' in JSON object";
                    return false;
                }
                ++position_;
                JsonValue value;
                if (!ParseValue(value, error, depth + 1))
                {
                    return false;
                }
                out.objectValue.emplace_back(std::move(key), std::move(value));
                SkipWhitespace();
                if (position_ < text_.size() && text_[position_] == ',')
                {
                    ++position_;
                    continue;
                }
                if (position_ < text_.size() && text_[position_] == '}')
                {
                    ++position_;
                    return true;
                }
                error = "expected ',' or '}' in JSON object";
                return false;
            }
        }

        bool ParseArray(JsonValue& out, std::string& error, int depth)
        {
            out.kind = JsonValue::Kind::Array;
            out.arrayValue.clear();
            ++position_;
            SkipWhitespace();
            if (position_ < text_.size() && text_[position_] == ']')
            {
                ++position_;
                return true;
            }
            for (;;)
            {
                JsonValue value;
                if (!ParseValue(value, error, depth + 1))
                {
                    return false;
                }
                out.arrayValue.push_back(std::move(value));
                SkipWhitespace();
                if (position_ < text_.size() && text_[position_] == ',')
                {
                    ++position_;
                    continue;
                }
                if (position_ < text_.size() && text_[position_] == ']')
                {
                    ++position_;
                    return true;
                }
                error = "expected ',' or ']' in JSON array";
                return false;
            }
        }

        const std::string& text_;
        size_t position_ = 0;
    };

    bool JsonNumber(const JsonValue* value, long long* out)
    {
        if (value == nullptr || value->kind != JsonValue::Kind::Number || out == nullptr)
        {
            return false;
        }
        double integral = 0.0;
        if (modf(value->numberValue, &integral) != 0.0)
        {
            return false;
        }
        *out = static_cast<long long>(integral);
        return true;
    }

    bool JsonString(const JsonValue* value, std::string* out)
    {
        if (value == nullptr || value->kind != JsonValue::Kind::String || out == nullptr)
        {
            return false;
        }
        *out = value->stringValue;
        return true;
    }

    bool JsonStringField(const JsonValue* object, const char* key, std::string* out)
    {
        return object != nullptr && JsonString(object->Find(key), out);
    }

    bool ParseHexString(const std::string& text, unsigned long long* out)
    {
        if (out == nullptr)
        {
            return false;
        }
        const char* cursor = text.c_str();
        if (cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X'))
        {
            cursor += 2;
        }
        if (*cursor == '\0')
        {
            return false;
        }
        errno = 0;
        char* end = nullptr;
        const unsigned long long value = strtoull(cursor, &end, 16);
        if (errno != 0 || end == cursor || *end != '\0')
        {
            return false;
        }
        *out = value;
        return true;
    }

    bool JsonHex(const JsonValue* value, unsigned long long* out)
    {
        std::string text;
        return JsonString(value, &text) && ParseHexString(text, out);
    }

    bool JsonUInt(const JsonValue* value, unsigned long long maxValue, unsigned long long* out)
    {
        long long number = 0;
        if (!JsonNumber(value, &number) || number < 0 ||
            static_cast<unsigned long long>(number) > maxValue)
        {
            return false;
        }
        *out = static_cast<unsigned long long>(number);
        return true;
    }

    bool JsonUIntField(const JsonValue* object, const char* key, unsigned long long maxValue,
        unsigned long long* out)
    {
        return object != nullptr && JsonUInt(object->Find(key), maxValue, out);
    }

    bool JsonDouble(const JsonValue* value, double* out)
    {
        if (value == nullptr || value->kind != JsonValue::Kind::Number || out == nullptr)
        {
            return false;
        }
        *out = value->numberValue;
        return true;
    }

    bool JsonDoubleField(const JsonValue* object, const char* key, double* out)
    {
        return object != nullptr && JsonDouble(object->Find(key), out);
    }
}
