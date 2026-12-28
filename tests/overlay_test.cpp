/*
 * overlay_test.exe - E2 capability overlay tests for the d3d12 proxy.
 *
 * Loads a fixture-local proxy d3d12.dll (--proxy-dir) and tests either the mock
 * fake device (pure logic, MOCK_RETURN_DEVICE=1) or a real adapter (native
 * d3d12_original.dll in the fixture). Deliberately does not link d3d12.lib.
 *
 * Exit codes: 0 = all checks passed, 1 = a check failed, 2 = harness error.
 */

#include <Windows.h>
#include <dxgi.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3d12shader.h>
#include <d3dcommon.h>
#include <wrl/client.h>

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

#ifdef PSO_REPLAY_HOST
/*The replay host deliberately opts into the application-local D3D12Core.dll
 * (Agility SDK) layout used by the game. The shipped game executable exports
 * the same two symbols (D3D12SDKVersion=608, D3D12SDKPath=".\\D3D12\\"), so
 * the inbox d3d12.dll loader picks the game's D3D12Core.dll from the fixture.
 * overlay_test.exe itself does not export these symbols and keeps using the
 * inbox runtime, so existing real-device tests are unaffected.*/
extern "C"
{
    __declspec(dllexport) UINT D3D12SDKVersion = 608;
    __declspec(dllexport) const char* D3D12SDKPath = ".\\D3D12\\";
}
#endif

namespace
{
    const UINT kFormatSupport2TypedLoad = 0x40;
    const UINT kFormatSupport2TypedStore = 0x80;
    const size_t kCreateGraphicsPipelineStateSlot = 10;
    const size_t kCreateComputePipelineStateSlot = 11;
    const size_t kCheckFeatureSupportSlot = 13;
    const size_t kCreateRootSignatureSlot = 16;
    const size_t kGetDeviceRemovedReasonSlot = 37;

    struct TestContext
    {
        HMODULE proxyModule = nullptr;
        std::wstring proxyDir;
        bool debug = false;
        std::wstring testName;
        std::wstring manifestPath;
        int shapeId = 0;
        HRESULT expectedHr = E_INVALIDARG;
        bool haveAdapterLuid = false;
        LUID adapterLuid = {};
        bool haveAdapterVendor = false;
        UINT adapterVendor = 0;
        bool haveAdapterDevice = false;
        UINT adapterDevice = 0;
        int failures = 0;
    };

    void Print(const wchar_t* fmt, ...)
    {
        wchar_t buffer[2048] = {};
        va_list args;
        va_start(args, fmt);
        _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, fmt, args);
        va_end(args);
        fputws(buffer, stdout);
    }

    void PrintUtf8(const char* text)
    {
        printf("%s", text != nullptr ? text : "");
    }

    void Check(TestContext& ctx, bool condition, const wchar_t* description)
    {
        if (condition)
        {
            Print(L"  [ok]   %s\n", description);
        }
        else
        {
            Print(L"  [FAIL] %s\n", description);
            ++ctx.failures;
        }
    }

    void CheckHr(TestContext& ctx, HRESULT actual, HRESULT expected, const wchar_t* description)
    {
        if (actual == expected)
        {
            Print(L"  [ok]   %s (0x%08lX)\n", description, static_cast<unsigned long>(actual));
        }
        else
        {
            Print(L"  [FAIL] %s: expected 0x%08lX got 0x%08lX\n", description,
                static_cast<unsigned long>(expected), static_cast<unsigned long>(actual));
            ++ctx.failures;
        }
    }

    bool EqualsNoCase(const std::wstring& a, const wchar_t* b)
    {
        return _wcsicmp(a.c_str(), b) == 0;
    }

    std::wstring ExeDirectory()
    {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, _countof(path));
        std::wstring s(path);
        const size_t pos = s.find_last_of(L"\\/");
        return pos == std::wstring::npos ? std::wstring(L".") : s.substr(0, pos);
    }

    bool ReadAllBytes(const std::wstring& path, std::string& out)
    {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            return false;
        }
        LARGE_INTEGER size = {};
        GetFileSizeEx(file, &size);
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        const BOOL ok = size.QuadPart == 0 || ReadFile(file, &out[0], static_cast<DWORD>(out.size()), &read, nullptr);
        CloseHandle(file);
        return ok && read == out.size();
    }

    bool LogContains(const TestContext& ctx, const char* needle)
    {
        std::string log;
        if (!ReadAllBytes(ctx.proxyDir + L"\\d3d12_proxy.log", log))
        {
            return false;
        }
        return log.find(needle) != std::string::npos;
    }

    bool PathExists(const std::wstring& path)
    {
        return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    }

    bool DirectoryExists(const std::wstring& path)
    {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    void RemoveTree(const std::wstring& path)
    {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            return;
        }
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            DeleteFileW(path.c_str());
            return;
        }
        WIN32_FIND_DATAW data = {};
        HANDLE find = FindFirstFileW((path + L"\\*").c_str(), &data);
        if (find != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (wcscmp(data.cFileName, L".") != 0 && wcscmp(data.cFileName, L"..") != 0)
                {
                    RemoveTree(path + L"\\" + data.cFileName);
                }
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
        RemoveDirectoryW(path.c_str());
    }

    std::vector<std::wstring> ListFiles(const std::wstring& directory, const wchar_t* pattern)
    {
        std::vector<std::wstring> files;
        WIN32_FIND_DATAW data = {};
        const std::wstring search = directory + L"\\" + pattern;
        HANDLE find = FindFirstFileW(search.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE)
        {
            return files;
        }
        do
        {
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                files.push_back(data.cFileName);
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
        return files;
    }

    unsigned long long Fnv1a64(const std::vector<BYTE>& data)
    {
        unsigned long long hash = 1469598103934665603ULL;
        for (const BYTE byte : data)
        {
            hash ^= static_cast<unsigned long long>(byte);
            hash *= 1099511628211ULL;
        }
        return hash;
    }

    std::string FormatHashAscii(unsigned long long hash)
    {
        char buffer[32] = {};
        _snprintf_s(buffer, _countof(buffer), _TRUNCATE, "%016llX", hash);
        return buffer;
    }

    std::wstring FormatHashWide(unsigned long long hash)
    {
        wchar_t buffer[32] = {};
        _snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"%016llX", hash);
        return buffer;
    }

    std::wstring ParentDirectory(const std::wstring& path)
    {
        const size_t pos = path.find_last_of(L"\\/");
        return pos == std::wstring::npos ? std::wstring(L".") : path.substr(0, pos);
    }

    std::wstring JoinRelativePath(const std::wstring& root, const std::string& relative)
    {
        std::wstring result = root + L"\\";
        for (const char character : relative)
        {
            const unsigned char byte = static_cast<unsigned char>(character);
            if (character == '/')
            {
                result += L'\\';
            }
            else
            {
                result += byte < 0x80 ? static_cast<wchar_t>(byte) : L'?';
            }
        }
        return result;
    }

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

    bool ParseWideHex(const wchar_t* text, unsigned long long* out)
    {
        if (text == nullptr || out == nullptr)
        {
            return false;
        }
        if (text[0] == L'0' && (text[1] == L'x' || text[1] == L'X'))
        {
            text += 2;
        }
        if (*text == L'\0')
        {
            return false;
        }
        errno = 0;
        wchar_t* end = nullptr;
        const unsigned long long value = wcstoull(text, &end, 16);
        if (errno != 0 || end == text || *end != L'\0')
        {
            return false;
        }
        *out = value;
        return true;
    }

    void PrintDebugLayerMessages(ID3D12InfoQueue* queue, TestContext& ctx)
    {
        const UINT64 count = queue != nullptr ? queue->GetNumStoredMessages() : 0;
        Print(L"  [debug] stored messages after replay: %llu\n", static_cast<unsigned long long>(count));
        const UINT64 limit = count < 64 ? count : 64;
        for (UINT64 i = 0; i < limit; ++i)
        {
            SIZE_T messageLength = 0;
            if (FAILED(queue->GetMessage(i, nullptr, &messageLength)) || messageLength == 0)
            {
                continue;
            }
            std::vector<BYTE> storage(messageLength);
            D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(queue->GetMessage(i, message, &messageLength)))
            {
                Print(L"  [debug] severity=%d category=%d id=%d: %hs\n",
                    static_cast<int>(message->Severity), static_cast<int>(message->Category),
                    static_cast<int>(message->ID), message->pDescription);
            }
        }
        if (count > limit)
        {
            Print(L"  [debug] ... %llu additional message(s) not printed\n",
                static_cast<unsigned long long>(count - limit));
        }
    }

    struct Api
    {
        HMODULE module = nullptr;
        HRESULT(WINAPI* createDevice)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**) = nullptr;
        HRESULT(WINAPI* getDebugInterface)(REFIID, void**) = nullptr;
    };

    bool LoadProxy(TestContext& ctx, Api& api)
    {
        const std::wstring path = ctx.proxyDir + L"\\d3d12.dll";
        api.module = LoadLibraryW(path.c_str());
        if (api.module == nullptr)
        {
            Print(L"harness: could not load %s (GetLastError=%lu)\n", path.c_str(), GetLastError());
            return false;
        }
        ctx.proxyModule = api.module;
        api.createDevice = reinterpret_cast<HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**)>(
            GetProcAddress(api.module, "D3D12CreateDevice"));
        api.getDebugInterface = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(
            GetProcAddress(api.module, "D3D12GetDebugInterface"));
        if (api.createDevice == nullptr)
        {
            Print(L"harness: D3D12CreateDevice missing from proxy\n");
            return false;
        }
        return true;
    }

    HRESULT EnableDebugIfRequested(const TestContext& ctx, const Api& api)
    {
        if (!ctx.debug)
        {
            return S_OK;
        }
        if (api.getDebugInterface == nullptr)
        {
            return E_NOINTERFACE;
        }
        ComPtr<ID3D12Debug> debugController;
        HRESULT hr = api.getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(debugController.GetAddressOf()));
        if (FAILED(hr) || debugController == nullptr)
        {
            return hr;
        }
        debugController->EnableDebugLayer();
        return S_OK;
    }

    HRESULT CreateDevice(const TestContext& ctx, const Api& api, D3D_FEATURE_LEVEL level,
        ComPtr<ID3D12Device>& device, IUnknown* adapter = nullptr)
    {
        const HRESULT debugHr = EnableDebugIfRequested(ctx, api);
        if (FAILED(debugHr))
        {
            return debugHr;
        }
        return api.createDevice(adapter, level, __uuidof(ID3D12Device),
            reinterpret_cast<void**>(device.GetAddressOf()));
    }

    bool FindReplayAdapter(TestContext& ctx, ComPtr<IUnknown>& adapter)
    {
        HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
        if (dxgi == nullptr)
        {
            Print(L"harness: could not load dxgi.dll (GetLastError=%lu)\n", GetLastError());
            return false;
        }
        typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
        const auto createFactory1 = reinterpret_cast<PFN_CreateDXGIFactory1>(
            GetProcAddress(dxgi, "CreateDXGIFactory1"));
        if (createFactory1 == nullptr)
        {
            Print(L"harness: CreateDXGIFactory1 missing from dxgi.dll\n");
            return false;
        }
        ComPtr<IDXGIFactory1> factory;
        const HRESULT factoryHr = createFactory1(__uuidof(IDXGIFactory1),
            reinterpret_cast<void**>(factory.GetAddressOf()));
        if (FAILED(factoryHr) || factory == nullptr)
        {
            Print(L"harness: CreateDXGIFactory1 failed: 0x%08lX\n",
                static_cast<unsigned long>(factoryHr));
            return false;
        }
        for (UINT index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> candidate;
            const HRESULT enumHr = factory->EnumAdapters1(index, candidate.GetAddressOf());
            if (enumHr == DXGI_ERROR_NOT_FOUND)
            {
                break;
            }
            if (FAILED(enumHr) || candidate == nullptr)
            {
                break;
            }
            DXGI_ADAPTER_DESC1 desc = {};
            if (FAILED(candidate->GetDesc1(&desc)))
            {
                continue;
            }
            bool matches = true;
            if (ctx.haveAdapterLuid)
            {
                matches = matches && desc.AdapterLuid.LowPart == ctx.adapterLuid.LowPart &&
                    desc.AdapterLuid.HighPart == ctx.adapterLuid.HighPart;
            }
            if (ctx.haveAdapterVendor)
            {
                matches = matches && desc.VendorId == ctx.adapterVendor;
            }
            if (ctx.haveAdapterDevice)
            {
                matches = matches && desc.DeviceId == ctx.adapterDevice;
            }
            if (matches)
            {
                Print(L"  adapter: [%u] %ls vendor=0x%04X device=0x%04X luid=0x%08lX%08lX\n",
                    index, desc.Description, desc.VendorId, desc.DeviceId,
                    static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                    static_cast<unsigned long>(desc.AdapterLuid.LowPart));
                adapter = candidate;
                return true;
            }
        }
        Print(L"harness: no DXGI adapter matched the requested filter\n");
        return false;
    }

    bool IsSlotInProxySlot(const TestContext& ctx, ID3D12Device* device, size_t slot)
    {
        void** vtable = *reinterpret_cast<void***>(device);
        if (vtable == nullptr)
        {
            return false;
        }
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(vtable[slot]),
                &module))
        {
            return false;
        }
        return module == ctx.proxyModule;
    }

    bool IsSlotInProxyModule(const TestContext& ctx, ID3D12Device* device)
    {
        return IsSlotInProxySlot(ctx, device, kCheckFeatureSupportSlot);
    }

    LONG RefCount(IUnknown* object)
    {
        object->AddRef();
        return static_cast<LONG>(object->Release());
    }

    bool DebugLayerActive(ID3D12Device* device)
    {
        ComPtr<ID3D12InfoQueue> infoQueue;
        return SUCCEEDED(device->QueryInterface(__uuidof(ID3D12InfoQueue),
            reinterpret_cast<void**>(infoQueue.GetAddressOf()))) && infoQueue != nullptr;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS QueryOptions(ID3D12Device* device, HRESULT* outHr = nullptr)
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
        const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
        if (outHr != nullptr)
        {
            *outHr = hr;
        }
        return options;
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT QueryFormat(ID3D12Device* device, DXGI_FORMAT format, HRESULT* outHr = nullptr)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        fs.Format = format;
        const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));
        if (outHr != nullptr)
        {
            *outHr = hr;
        }
        return fs;
    }

    D3D_FEATURE_LEVEL QueryMaxLevel(ID3D12Device* device, const std::vector<D3D_FEATURE_LEVEL>& requested,
        HRESULT* outHr = nullptr)
    {
        D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {};
        levels.NumFeatureLevels = static_cast<UINT>(requested.size());
        levels.pFeatureLevelsRequested = requested.data();
        const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
        if (outHr != nullptr)
        {
            *outHr = hr;
        }
        return levels.MaxSupportedFeatureLevel;
    }

    const std::vector<D3D_FEATURE_LEVEL> kLevelLadder =
    {
        D3D_FEATURE_LEVEL_12_2,
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    bool CheckFakeBaselineOptions(TestContext& ctx, const D3D12_FEATURE_DATA_D3D12_OPTIONS& o, const wchar_t* label)
    {
        bool ok = true;
        auto expect = [&](bool cond, const wchar_t* field)
        {
            if (!cond)
            {
                Print(L"  [FAIL] %s: %s\n", label, field);
                ++ctx.failures;
                ok = false;
            }
        };
        expect(o.DoublePrecisionFloatShaderOps == TRUE, L"DoublePrecisionFloatShaderOps unchanged");
        expect(o.OutputMergerLogicOp == TRUE, L"OutputMergerLogicOp unchanged");
        expect(o.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_2, L"ResourceBindingTier unchanged");
        expect(o.PSSpecifiedStencilRefSupported == FALSE, L"PSSpecifiedStencilRefSupported unchanged");
        expect(o.ROVsSupported == FALSE, L"ROVsSupported unchanged");
        expect(o.ConservativeRasterizationTier == D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED,
            L"ConservativeRasterizationTier unchanged");
        expect(o.MaxGPUVirtualAddressBitsPerResource == 40, L"MaxGPUVirtualAddressBitsPerResource unchanged");
        expect(o.StandardSwizzle64KBSupported == FALSE, L"StandardSwizzle64KBSupported unchanged");
        expect(o.CrossNodeSharingTier == D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED, L"CrossNodeSharingTier unchanged");
        expect(o.CrossAdapterRowMajorTextureSupported == FALSE, L"CrossAdapterRowMajorTextureSupported unchanged");
        expect(o.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation == FALSE,
            L"VPAndRTArrayIndex unchanged");
        expect(o.ResourceHeapTier == D3D12_RESOURCE_HEAP_TIER_1, L"ResourceHeapTier unchanged");
        if (ok)
        {
            Print(L"  [ok]   %s: unrelated OPTIONS fields unchanged\n", label);
        }
        return ok;
    }

    /*--------------------------------------------------------------- pure logic*/

    int TestTransparent(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, !IsSlotInProxyModule(ctx, device.Get()), L"CheckFeatureSupport vtable slot is not hooked");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kCreateGraphicsPipelineStateSlot),
            L"CreateGraphicsPipelineState vtable slot is not hooked");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kCreateComputePipelineStateSlot),
            L"CreateComputePipelineState vtable slot is not hooked");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kGetDeviceRemovedReasonSlot),
            L"GetDeviceRemovedReason vtable slot is not hooked");
        Check(ctx, !LogContains(ctx, "Caps overlay: CheckFeatureSupport hook installed"),
            L"proxy log has no hook-installed line");
        Check(ctx, !LogContains(ctx, "Pso trace:"), L"proxy log has no PSO trace hook-installed line");

        HRESULT hr = S_OK;
        const D3D12_FEATURE_DATA_D3D12_OPTIONS options = QueryOptions(device.Get(), &hr);
        CheckHr(ctx, hr, S_OK, L"OPTIONS query succeeds");
        CheckFakeBaselineOptions(ctx, options, L"transparent");
        Check(ctx, options.MinPrecisionSupport == D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT,
            L"MinPrecisionSupport passthrough (16bit)");
        Check(ctx, options.TiledResourcesTier == D3D12_TILED_RESOURCES_TIER_1,
            L"TiledResourcesTier passthrough (1)");
        Check(ctx, options.TypedUAVLoadAdditionalFormats == FALSE,
            L"TypedUAVLoadAdditionalFormats passthrough (false)");

        Check(ctx, QueryMaxLevel(device.Get(), kLevelLadder, &hr) == D3D_FEATURE_LEVEL_11_0 && hr == S_OK,
            L"FEATURE_LEVELS passthrough (11_0)");

        const D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = QueryFormat(device.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, &hr);
        Check(ctx, hr == S_OK && fs.Support1 == D3D12_FORMAT_SUPPORT1_BUFFER,
            L"FORMAT_SUPPORT Support1 passthrough");
        Check(ctx, fs.Support2 == D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE,
            L"FORMAT_SUPPORT Support2 passthrough (store only)");

        unsigned char unknownBuffer[8];
        memset(unknownBuffer, 0xCC, sizeof(unknownBuffer));
        hr = device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(9999), unknownBuffer, sizeof(unknownBuffer));
        bool untouched = true;
        for (unsigned char b : unknownBuffer)
        {
            untouched = untouched && b == 0xCC;
        }
        CheckHr(ctx, hr, E_NOTIMPL, L"unknown feature passthrough HRESULT");
        Check(ctx, untouched, L"unknown feature leaves buffer untouched");

        unsigned char smallBuffer[sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS) + 8];
        memset(smallBuffer, 0x5A, sizeof(smallBuffer));
        hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, smallBuffer, 4);
        bool smallUntouched = true;
        for (unsigned char b : smallBuffer)
        {
            smallUntouched = smallUntouched && b == 0x5A;
        }
        CheckHr(ctx, hr, E_INVALIDARG, L"short DataSize passthrough HRESULT");
        Check(ctx, smallUntouched, L"short DataSize leaves bytes untouched");
        hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, nullptr, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS));
        CheckHr(ctx, hr, E_INVALIDARG, L"null data passthrough HRESULT");

        ComPtr<ID3D12Device> qiDevice;
        const LONG beforeQi = RefCount(device.Get());
        hr = device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(qiDevice.GetAddressOf()));
        Check(ctx, SUCCEEDED(hr) && qiDevice.Get() == device.Get(), L"QI ID3D12Device returns same pointer");
        if (qiDevice != nullptr)
        {
            qiDevice.Reset();
            Check(ctx, RefCount(device.Get()) == beforeQi, L"QI/release refcount balanced");
        }
        return 0;
    }

    int TestMergeOptions(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, IsSlotInProxyModule(ctx, device.Get()), L"CheckFeatureSupport vtable slot hooked");

        HRESULT hr = S_OK;
        const D3D12_FEATURE_DATA_D3D12_OPTIONS o = QueryOptions(device.Get(), &hr);
        CheckHr(ctx, hr, S_OK, L"OPTIONS query succeeds");
        CheckFakeBaselineOptions(ctx, o, L"merge");
        Check(ctx, o.TypedUAVLoadAdditionalFormats == TRUE, L"TypedUAVLoadAdditionalFormats overridden true");
        Check(ctx, o.TiledResourcesTier == D3D12_TILED_RESOURCES_TIER_2, L"TiledResourcesTier overridden 2");
        Check(ctx, o.MinPrecisionSupport == D3D12_SHADER_MIN_PRECISION_SUPPORT_10_BIT,
            L"MinPrecisionSupport overridden 10bit");

        Check(ctx, QueryMaxLevel(device.Get(), kLevelLadder, &hr) == D3D_FEATURE_LEVEL_12_0 && hr == S_OK,
            L"FEATURE_LEVELS reports 12_0");
        const std::vector<D3D_FEATURE_LEVEL> lower = { D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        Check(ctx, QueryMaxLevel(device.Get(), lower, &hr) == D3D_FEATURE_LEVEL_11_1 && hr == S_OK,
            L"FEATURE_LEVELS clamps to highest requested <= override");

        struct FormatExpect { DXGI_FORMAT format; bool expectLoad; };
        const FormatExpect formatExpects[] =
        {
            { DXGI_FORMAT_R32G32B32A32_FLOAT, true },
            { DXGI_FORMAT_R16G16B16A16_UINT, true },
            { DXGI_FORMAT_R8G8B8A8_UNORM, true },
            { DXGI_FORMAT_R16_FLOAT, true },
            { DXGI_FORMAT_R8_SINT, true },
            { DXGI_FORMAT_R32G32_FLOAT, false },
            { DXGI_FORMAT_R32_FLOAT, false },
        };
        for (const FormatExpect& fe : formatExpects)
        {
            const D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = QueryFormat(device.Get(), fe.format, &hr);
            const bool hasLoad = (fs.Support2 & kFormatSupport2TypedLoad) != 0;
            Check(ctx, hr == S_OK && (fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0 && hasLoad == fe.expectLoad,
                fe.expectLoad ? L"set format gains UAV_TYPED_LOAD" : L"format outside default set unchanged");
        }

        unsigned char smallOptions[sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS) + 8];
        memset(smallOptions, 0x6B, sizeof(smallOptions));
        hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, smallOptions, 4);
        bool smallOptionsUntouched = true;
        for (unsigned char b : smallOptions)
        {
            smallOptionsUntouched = smallOptionsUntouched && b == 0x6B;
        }
        CheckHr(ctx, hr, E_INVALIDARG, L"short OPTIONS DataSize not overridden");
        Check(ctx, smallOptionsUntouched, L"short OPTIONS buffer untouched");

        unsigned char smallFormat[sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT) + 8];
        memset(smallFormat, 0x7C, sizeof(smallFormat));
        reinterpret_cast<D3D12_FEATURE_DATA_FORMAT_SUPPORT*>(smallFormat)->Format = DXGI_FORMAT_R16_FLOAT;
        hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, smallFormat, 4);
        bool smallFormatUntouched =
            reinterpret_cast<D3D12_FEATURE_DATA_FORMAT_SUPPORT*>(smallFormat)->Format == DXGI_FORMAT_R16_FLOAT;
        for (size_t i = sizeof(DXGI_FORMAT); i < sizeof(smallFormat); ++i)
        {
            smallFormatUntouched = smallFormatUntouched && smallFormat[i] == 0x7C;
        }
        CheckHr(ctx, hr, E_INVALIDARG, L"short FORMAT_SUPPORT DataSize not overridden");
        Check(ctx, smallFormatUntouched, L"short FORMAT_SUPPORT buffer untouched");

        unsigned char unknown[8];
        memset(unknown, 0xA5, sizeof(unknown));
        hr = device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(9999), unknown, sizeof(unknown));
        bool unknownUntouched = true;
        for (unsigned char b : unknown)
        {
            unknownUntouched = unknownUntouched && b == 0xA5;
        }
        CheckHr(ctx, hr, E_NOTIMPL, L"unknown feature passthrough with override active");
        Check(ctx, unknownUntouched, L"unknown feature buffer untouched with override active");

        Check(ctx, LogContains(ctx, "[caps_trace] CheckFeatureSupport(FEATURE_LEVELS"), L"caps_trace logs FEATURE_LEVELS");
        Check(ctx, LogContains(ctx, "[caps_trace] CheckFeatureSupport(D3D12_OPTIONS"), L"caps_trace logs D3D12_OPTIONS");
        Check(ctx, LogContains(ctx, "double_precision=") &&
                LogContains(ctx, "output_merger_logic=") &&
                LogContains(ctx, "resource_binding_tier=") &&
                LogContains(ctx, "ps_stencil_ref=") &&
                LogContains(ctx, "rovs=") &&
                LogContains(ctx, "conservative_tier=") &&
                LogContains(ctx, "max_gpu_va_bits=") &&
                LogContains(ctx, "standard_swizzle_64k=") &&
                LogContains(ctx, "cross_node_sharing_tier=") &&
                LogContains(ctx, "cross_adapter_row_major=") &&
                LogContains(ctx, "vp_rt_array_index_no_gs=") &&
                LogContains(ctx, "resource_heap_tier="),
            L"caps_trace logs all remaining D3D12_OPTIONS fields");
        Check(ctx, LogContains(ctx, "[caps_trace] CheckFeatureSupport(FORMAT_SUPPORT"), L"caps_trace logs FORMAT_SUPPORT");
        Check(ctx, LogContains(ctx, "[caps_trace] CheckFeatureSupport(feature=9999(UNKNOWN))"),
            L"caps_trace logs unknown feature");
        Check(ctx, LogContains(ctx, "support2_before=0x80"), L"caps_trace logs before/after Support2");
        Check(ctx, LogContains(ctx, "applied=1"), L"caps_trace reports applied override");
        return 0;
    }

    int TestFormatsList(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        HRESULT hr = S_OK;
        const D3D12_FEATURE_DATA_D3D12_OPTIONS o = QueryOptions(device.Get(), &hr);
        Check(ctx, hr == S_OK && o.TypedUAVLoadAdditionalFormats == TRUE, L"master typed UAV flag true");
        CheckFakeBaselineOptions(ctx, o, L"formats");

        struct Case { DXGI_FORMAT format; bool expectBuffer; bool expectLoad; const wchar_t* label; };
        const Case cases[] =
        {
            { DXGI_FORMAT_R32G32_FLOAT, true, true, L"explicit R32G32_FLOAT listed" },
            { DXGI_FORMAT_R32G32B32A32_FLOAT, true, true, L"listed with DXGI_FORMAT_ prefix" },
            { DXGI_FORMAT_R16_FLOAT, true, true, L"explicit R16_FLOAT listed" },
            { DXGI_FORMAT_R32G32_UINT, true, true, L"numeric format token 17 listed" },
            { DXGI_FORMAT_R8G8B8A8_UNORM, true, false, L"unlisted set format not coupled (explicit list replaces set)" },
            { DXGI_FORMAT_R32G32B32A32_UINT, true, false, L"unlisted set format stays plain" },
            { DXGI_FORMAT_A8_UNORM, false, false, L"listed no-buffer format not spoofed" },
        };
        for (const Case& c : cases)
        {
            const D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = QueryFormat(device.Get(), c.format, &hr);
            const bool hasBuffer = (fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0;
            const bool hasLoad = (fs.Support2 & kFormatSupport2TypedLoad) != 0;
            Check(ctx, hr == S_OK && hasBuffer == c.expectBuffer && hasLoad == c.expectLoad, c.label);
        }
        return 0;
    }

    int TestFeatureLevel(TestContext& ctx, const Api& api)
    {
        HRESULT hr = api.createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr);
        CheckHr(ctx, hr, S_FALSE, L"capability probe at override max (12_0) succeeds (S_FALSE)");
        hr = api.createDevice(nullptr, D3D_FEATURE_LEVEL_12_1, __uuidof(ID3D12Device), nullptr);
        CheckHr(ctx, hr, DXGI_ERROR_UNSUPPORTED, L"capability probe above override (12_1) rejected");

        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_12_0, device), S_OK, L"create at override max accepted");
        if (device != nullptr)
        {
            hr = api.createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr);
            CheckHr(ctx, hr, S_FALSE, L"probe at max");
            Check(ctx, QueryMaxLevel(device.Get(), kLevelLadder) == D3D_FEATURE_LEVEL_12_0,
                L"CheckFeatureSupport(FEATURE_LEVELS) reports override max");
        }
        ComPtr<ID3D12Device> above;
        hr = CreateDevice(ctx, api, D3D_FEATURE_LEVEL_12_1, above);
        CheckHr(ctx, hr, DXGI_ERROR_UNSUPPORTED, L"create above override rejected");
        Check(ctx, above == nullptr, L"above-override create returns null device");
        return 0;
    }

    int TestConfigWarnings(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, LogContains(ctx, "Proxy caps config:"), L"config summary logged");
        Check(ctx, LogContains(ctx, "Invalid OverrideFeatureLevel"), L"warn invalid feature level");
        Check(ctx, LogContains(ctx, "Invalid OverrideTypedUavLoad"), L"warn invalid typed UAV flag");
        Check(ctx, LogContains(ctx, "Invalid OverrideTiledResourcesTier"), L"warn invalid tiled tier");
        Check(ctx, LogContains(ctx, "Invalid OverrideMinPrecision"), L"warn invalid min precision");
        Check(ctx, LogContains(ctx, "Invalid CapsTrace"), L"warn invalid CapsTrace");
        Check(ctx, LogContains(ctx, "Invalid PsoTrace"), L"warn invalid PsoTrace");
        Check(ctx, LogContains(ctx, "PsoTrace=0"), L"invalid PsoTrace falls back to off");
        Check(ctx, LogContains(ctx, "Invalid PsoDump"), L"warn invalid PsoDump");
        Check(ctx, LogContains(ctx, "PsoDump=0"), L"invalid PsoDump falls back to off");
        Check(ctx, LogContains(ctx, "OverrideTypedUavLoadFormats is set but OverrideTypedUavLoad is not 1"),
            L"warn inconsistent formats-without-master");

        HRESULT hr = S_OK;
        const D3D12_FEATURE_DATA_D3D12_OPTIONS o = QueryOptions(device.Get(), &hr);
        CheckFakeBaselineOptions(ctx, o, L"bad config");
        Check(ctx, o.TypedUAVLoadAdditionalFormats == FALSE, L"bad master value ignored (false passthrough)");
        Check(ctx, o.TiledResourcesTier == D3D12_TILED_RESOURCES_TIER_1, L"bad tiled value ignored");
        Check(ctx, o.MinPrecisionSupport == D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT, L"bad minprec ignored");
        Check(ctx, QueryMaxLevel(device.Get(), kLevelLadder, &hr) == D3D_FEATURE_LEVEL_11_0,
            L"bad feature level ignored");

        const D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = QueryFormat(device.Get(), DXGI_FORMAT_R16_FLOAT, &hr);
        Check(ctx, hr == S_OK && (fs.Support2 & kFormatSupport2TypedLoad) != 0,
            L"valid format list entry still applied despite warning");
        Check(ctx, !LogContains(ctx, "[caps_trace]"), L"invalid CapsTrace value leaves tracing disabled");
        Check(ctx, !LogContains(ctx, "[pso_trace]"), L"invalid PsoTrace value leaves tracing disabled");
        Check(ctx, !DirectoryExists(ctx.proxyDir + L"\\pso_dump"),
            L"invalid PsoDump value leaves dumping disabled");
        return 0;
    }

    std::vector<BYTE> BuildFakeDxbcBlob()
    {
        /*Minimal valid DXBC container: two chunks (DXIL, SFI0). The SFI0
         *payload carries 0x800 (typed UAV additional formats) at payload+0,
         *matching tests/dxbc_strip.h ReadSfi0Info.*/
        std::vector<BYTE> blob(72, 0);
        memcpy(&blob[0], "DXBC", 4);
        const UINT32 total = static_cast<UINT32>(blob.size());
        const UINT32 count = 2;
        const UINT32 offDxil = 40;
        const UINT32 offSfi0 = 56;
        const UINT32 chunkSize = 8;
        const UINT32 sfi0Flags = 0x800u;
        memcpy(&blob[24], &total, 4);
        memcpy(&blob[28], &count, 4);
        memcpy(&blob[32], &offDxil, 4);
        memcpy(&blob[36], &offSfi0, 4);
        memcpy(&blob[offDxil], "DXIL", 4);
        memcpy(&blob[offDxil + 4], &chunkSize, 4);
        memcpy(&blob[offSfi0], "SFI0", 4);
        memcpy(&blob[offSfi0 + 4], &chunkSize, 4);
        memcpy(&blob[offSfi0 + 8], &sfi0Flags, 4);
        return blob;
    }

    std::vector<BYTE> BuildSignaturePayload(size_t elementSize, const char* semantic,
                                            UINT32 semanticIndex)
    {
        const UINT32 count = 1;
        const UINT32 offset = 8;
        const UINT32 nameOffset = static_cast<UINT32>(8 + elementSize);
        std::vector<BYTE> payload(8 + elementSize + strlen(semantic) + 1, 0);
        memcpy(&payload[0], &count, 4);
        memcpy(&payload[4], &offset, 4);
        BYTE* record = &payload[8];
        const size_t fieldBase = elementSize == 24 ? 0 : 4;
        memcpy(record + fieldBase, &nameOffset, 4);
        memcpy(record + fieldBase + 4, &semanticIndex, 4);
        memcpy(&payload[nameOffset], semantic, strlen(semantic) + 1);
        return payload;
    }

    std::vector<BYTE> BuildFakeDxbcWithSignatures()
    {
        struct Chunk
        {
            char fourcc[4];
            std::vector<BYTE> payload;
        };
        std::vector<Chunk> chunks;
        Chunk dxil = { {'D', 'X', 'I', 'L'}, std::vector<BYTE>(8, 0) };
        chunks.push_back(dxil);
        std::vector<BYTE> sfi0(8, 0);
        const UINT32 sfi0Flags = 0x2000u;
        memcpy(&sfi0[0], &sfi0Flags, 4);
        Chunk sfi0Chunk = { {'S', 'F', 'I', '0'}, sfi0 };
        chunks.push_back(sfi0Chunk);
        Chunk isgn = { {'I', 'S', 'G', 'N'}, BuildSignaturePayload(24, "POSITION", 0) };
        chunks.push_back(isgn);
        Chunk osgn = { {'O', 'S', 'G', 'N'}, BuildSignaturePayload(24, "SV_Position", 0) };
        chunks.push_back(osgn);
        Chunk osg5 = { {'O', 'S', 'G', '5'}, BuildSignaturePayload(28, "TEXCOORD", 2) };
        chunks.push_back(osg5);
        Chunk psg1 = { {'P', 'S', 'G', '1'}, BuildSignaturePayload(32, "DEPTH", 0) };
        chunks.push_back(psg1);

        const UINT32 chunkCount = static_cast<UINT32>(chunks.size());
        UINT32 total = 32 + 4 * chunkCount;
        for (const Chunk& chunk : chunks)
        {
            total += 8 + static_cast<UINT32>(chunk.payload.size());
        }
        std::vector<BYTE> blob(total, 0);
        memcpy(&blob[0], "DXBC", 4);
        memcpy(&blob[24], &total, 4);
        memcpy(&blob[28], &chunkCount, 4);
        UINT32 cursor = 32 + 4 * chunkCount;
        for (size_t i = 0; i < chunks.size(); ++i)
        {
            memcpy(&blob[32 + 4 * i], &cursor, 4);
            memcpy(&blob[cursor], chunks[i].fourcc, 4);
            const UINT32 payloadSize = static_cast<UINT32>(chunks[i].payload.size());
            memcpy(&blob[cursor + 4], &payloadSize, 4);
            if (payloadSize != 0)
            {
                memcpy(&blob[cursor + 8], chunks[i].payload.data(), payloadSize);
            }
            cursor += 8 + payloadSize;
        }
        return blob;
    }

    int TestPsoTrace(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateGraphicsPipelineStateSlot),
            L"CreateGraphicsPipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateComputePipelineStateSlot),
            L"CreateComputePipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kGetDeviceRemovedReasonSlot),
            L"GetDeviceRemovedReason vtable slot hooked");
        Check(ctx, !IsSlotInProxyModule(ctx, device.Get()),
            L"CheckFeatureSupport vtable slot not hooked by PsoTrace only");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kCreateRootSignatureSlot),
            L"CreateRootSignature vtable slot not hooked by PsoTrace without PsoDump");
        Check(ctx, !DirectoryExists(ctx.proxyDir + L"\\pso_dump"),
            L"PsoTrace without PsoDump creates no pso_dump directory");
        Check(ctx, LogContains(ctx, "PsoDump=0"), L"config summary logs PsoDump=0");
        Check(ctx, LogContains(ctx, "PsoTrace=1"), L"config summary logs PsoTrace=1");
        Check(ctx, LogContains(ctx, "Pso trace: hooks installed (CreateGraphicsPipelineState, CreateComputePipelineState, GetDeviceRemovedReason)"),
            L"pso trace logs hook installation");

        const std::vector<BYTE> blob = BuildFakeDxbcBlob();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        desc.VS.pShaderBytecode = blob.data();
        desc.VS.BytecodeLength = blob.size();
        desc.PS = desc.VS;
        desc.NodeMask = 0x3;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.SampleMask = 0xFFFFFFFF;
        desc.BlendState.AlphaToCoverageEnable = TRUE;
        desc.BlendState.IndependentBlendEnable = TRUE;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        desc.RasterizerState.ForcedSampleCount = 8;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        desc.DepthStencilState.StencilEnable = TRUE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

        ComPtr<ID3D12PipelineState> pso;
        HRESULT hr = device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"graphics PSO call forwarded to fake original");
        Check(ctx, pso == nullptr, L"failed graphics PSO leaves output null");
        Check(ctx, LogContains(ctx, "[pso_trace] api=CreateGraphicsPipelineState"), L"graphics PSO line logged");
        Check(ctx, LogContains(ctx, "hr_name=E_NOTIMPL"), L"graphics PSO HRESULT logged");
        Check(ctx, LogContains(ctx, "node_mask=3"), L"graphics PSO node mask logged");
        Check(ctx, LogContains(ctx, "alpha_to_coverage=1 independent_blend=1"), L"graphics blend state logged");
        Check(ctx, LogContains(ctx, "conservative=0"), L"graphics conservative raster mode logged");
        Check(ctx, LogContains(ctx, "forced_sample_count=8"), L"graphics forced sample count logged");
        Check(ctx, LogContains(ctx, "depth_enable=1"), L"graphics depth state logged");
        Check(ctx, LogContains(ctx, "num_rtv=1 rtv0=28(R8G8B8A8_UNORM) dsv=45(unknown)"),
            L"graphics RTV/DSV formats logged");
        Check(ctx, LogContains(ctx, "stages=VS|PS"), L"graphics shader stage summary logged");
        Check(ctx, LogContains(ctx, "stage=VS bytes=72 hash=0x"), L"graphics VS blob info logged");
        Check(ctx, LogContains(ctx, "container=DXBC+DXIL dxil=1 sfi0=1 sfi0_flags=0x00000800 typed_uav_additional_sfi0=1 chunks=DXIL,SFI0"),
            L"graphics shader chunks/SFI0 logged");
        Check(ctx, LogContains(ctx, "fault=0 sfi0_bits=TypedUavLoadAdditionalFormats signatures=none"),
            L"graphics shader SFI0 bit labels and signature hints logged");
        Check(ctx, LogContains(ctx, "shader call=1 device="), L"shader line includes device identity");
        Check(ctx, LogContains(ctx, "[pso_trace] device="), L"hook install line includes device identity");
        Check(ctx, LogContains(ctx, "adapter_luid=0x"), L"hook install line includes adapter LUID");
        Check(ctx, LogContains(ctx, "root_sig_hook=0"), L"hook install line logs root signature hook off");

        D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc = {};
        computeDesc.CS.pShaderBytecode = blob.data();
        computeDesc.CS.BytecodeLength = blob.size();
        computeDesc.NodeMask = 0x2;
        ComPtr<ID3D12PipelineState> computePso;
        hr = device->CreateComputePipelineState(&computeDesc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(computePso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"compute PSO call forwarded to fake original");
        Check(ctx, LogContains(ctx, "[pso_trace] api=CreateComputePipelineState"), L"compute PSO line logged");
        Check(ctx, LogContains(ctx, "api=CreateComputePipelineState call=2"), L"compute PSO call sequence logged");
        Check(ctx, LogContains(ctx, "node_mask=2"), L"compute PSO node mask logged");
        Check(ctx, LogContains(ctx, "stages=CS"), L"compute shader stage summary logged");
        Check(ctx, LogContains(ctx, "api=CreateComputePipelineState"), L"compute shader stage api logged");

        const std::vector<BYTE> sigBlob = BuildFakeDxbcWithSignatures();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC sigDesc = desc;
        sigDesc.VS.pShaderBytecode = sigBlob.data();
        sigDesc.VS.BytecodeLength = sigBlob.size();
        sigDesc.PS = sigDesc.VS;
        ComPtr<ID3D12PipelineState> sigPso;
        hr = device->CreateGraphicsPipelineState(&sigDesc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(sigPso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"signature PSO call forwarded to fake original");
        Check(ctx, LogContains(ctx, "chunks=DXIL,SFI0,ISGN,OSGN,OSG5,PSG1"),
            L"signature DXBC chunks listed");
        Check(ctx, LogContains(ctx, "sfi0_bits=ViewportAndRtArrayIndexFromAnyShaderFeedingRasterizer"),
            L"SFI0 0x2000 bit label logged");
        Check(ctx, LogContains(ctx, "signatures=ISGN=POSITION;OSGN=SV_Position;OSG5=TEXCOORD2;PSG1=DEPTH"),
            L"input/output signature semantic hints logged");

        hr = device->CreateGraphicsPipelineState(nullptr, __uuidof(ID3D12PipelineState), nullptr);
        Check(ctx, FAILED(hr), L"null graphics desc forwarded and fails");
        Check(ctx, LogContains(ctx, "desc=null"), L"null graphics desc logged safely");

        hr = device->GetDeviceRemovedReason();
        CheckHr(ctx, hr, E_NOTIMPL, L"GetDeviceRemovedReason forwarded to fake original");
        Check(ctx, LogContains(ctx, "[pso_trace] api=GetDeviceRemovedReason"), L"device removed reason line logged");
        Check(ctx, LogContains(ctx, "api=GetDeviceRemovedReason call=1 hr=0x80004001 hr_name=E_NOTIMPL"),
            L"device removed reason HRESULT logged");

        const LONG refCountAfter = RefCount(device.Get());
        Check(ctx, refCountAfter > 0, L"device refcount remains valid with PSO hooks installed");
        return 0;
    }

    std::vector<BYTE> BuildFakeRootSignatureBlob()
    {
        std::vector<BYTE> blob(48, 0);
        const char payload[] = "FAKE-ROOT-SIGNATURE-BLOB";
        memcpy(blob.data(), payload, sizeof(payload) - 1);
        for (size_t i = 0; i < blob.size(); ++i)
        {
            blob[i] = static_cast<BYTE>(blob[i] ^ (i * 7));
        }
        return blob;
    }

    int TestPsoDump(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateGraphicsPipelineStateSlot),
            L"CreateGraphicsPipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateComputePipelineStateSlot),
            L"CreateComputePipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateRootSignatureSlot),
            L"CreateRootSignature vtable slot hooked when PsoDump=1");
        Check(ctx, LogContains(ctx, "PsoDump=1"), L"config summary logs PsoDump=1");
        Check(ctx, LogContains(ctx, "root_sig_hook=1"), L"hook install line logs root signature hook on");
        Check(ctx, LogContains(ctx, "Pso dump: enabled dir="), L"dump directory initialization logged");

        const std::wstring dumpDir = ctx.proxyDir + L"\\pso_dump";
        const std::wstring shadersDir = dumpDir + L"\\shaders";
        const std::wstring rootsigsDir = dumpDir + L"\\rootsigs";
        Check(ctx, DirectoryExists(dumpDir), L"default PsoDumpDir pso_dump created on demand");
        Check(ctx, DirectoryExists(shadersDir), L"shaders subdirectory created");
        Check(ctx, DirectoryExists(rootsigsDir), L"rootsigs subdirectory created");
        Check(ctx, ListFiles(shadersDir, L"*").empty(), L"no shader dumped before a failed PSO");
        Check(ctx, ListFiles(rootsigsDir, L"*").empty(), L"no root signature dumped before a failed PSO");

        const std::vector<BYTE> rootBlob = BuildFakeRootSignatureBlob();
        ComPtr<ID3D12RootSignature> rootSig;
        HRESULT hr = device->CreateRootSignature(7, rootBlob.data(), rootBlob.size(),
            __uuidof(ID3D12RootSignature),
            reinterpret_cast<void**>(rootSig.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateRootSignature forwarded to fake original");
        Check(ctx, rootSig != nullptr, L"root signature object returned unchanged");
        if (rootSig == nullptr)
        {
            return 2;
        }
        Check(ctx, LogContains(ctx, "rootsig captured ptr="), L"root signature capture logged");
        Check(ctx, LogContains(ctx, "node_mask=7 bytes=48"), L"root signature node mask/size logged");
        Check(ctx, ListFiles(rootsigsDir, L"*").empty(), L"captured root signature not dumped until a failed PSO references it");

        const std::vector<BYTE> blob = BuildFakeDxbcBlob();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        desc.pRootSignature = rootSig.Get();
        desc.VS.pShaderBytecode = blob.data();
        desc.VS.BytecodeLength = blob.size();
        desc.PS = desc.VS;
        desc.NodeMask = 0x3;
        desc.SampleDesc.Count = 1;
        desc.SampleMask = 0xFFFFFFFF;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;

        ComPtr<ID3D12PipelineState> pso;
        hr = device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"failed graphics PSO return unchanged with dumping on");
        Check(ctx, pso == nullptr, L"failed graphics PSO output still null");
        Check(ctx, LogContains(ctx, "dump_failed_pso api=CreateGraphicsPipelineState call=1 shape_id=1"),
            L"first failed graphics shape dumped");
        hr = device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"graphics PSO retry return unchanged");
        Check(ctx, LogContains(ctx, "dump shader call=1"), L"shader dump logged for first failed PSO");
        Check(ctx, !LogContains(ctx, "dump_failed_pso api=CreateGraphicsPipelineState call=2 shape_id=2"),
            L"retry does not create a new shape or dump shader");

        D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc = {};
        computeDesc.pRootSignature = rootSig.Get();
        computeDesc.CS.pShaderBytecode = blob.data();
        computeDesc.CS.BytecodeLength = blob.size();
        computeDesc.NodeMask = 0x2;
        ComPtr<ID3D12PipelineState> computePso;
        hr = device->CreateComputePipelineState(&computeDesc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(computePso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"failed compute PSO return unchanged with dumping on");
        Check(ctx, LogContains(ctx, "dump_failed_pso api=CreateComputePipelineState call=3 shape_id=2"),
            L"first failed compute shape dumped");
        hr = device->CreateComputePipelineState(&computeDesc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(computePso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"compute PSO retry return unchanged");

        D3D12_COMPUTE_PIPELINE_STATE_DESC thirdDesc = computeDesc;
        thirdDesc.Flags = D3D12_PIPELINE_STATE_FLAG_TOOL_DEBUG;
        hr = device->CreateComputePipelineState(&thirdDesc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(computePso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"third failed compute shape return unchanged");
        Check(ctx, LogContains(ctx, "dump_failed_pso api=CreateComputePipelineState call=5 shape_id=3"),
            L"distinct failed shape dumped");

        const std::vector<std::wstring> shaderFiles = ListFiles(shadersDir, L"*");
        Check(ctx, shaderFiles.size() == 1, L"identical shader blob stored once across stages and retries");
        std::string shaderBytes;
        if (!shaderFiles.empty())
        {
            shaderBytes.clear();
            Check(ctx, ReadAllBytes(shadersDir + L"\\" + shaderFiles[0], shaderBytes),
                L"dumped shader file readable");
            Check(ctx, shaderBytes.size() == blob.size() &&
                    memcmp(shaderBytes.data(), blob.data(), blob.size()) == 0,
                L"dumped shader bytes match original blob");
            Check(ctx, shaderFiles[0] == FormatHashWide(Fnv1a64(blob)) + L"_72.dxbc",
                L"dumped shader file name is content addressed");
        }
        const std::vector<std::wstring> rootFiles = ListFiles(rootsigsDir, L"*");
        Check(ctx, rootFiles.size() == 1, L"root signature stored once despite multiple failures");
        if (!rootFiles.empty())
        {
            std::string rootBytes;
            Check(ctx, ReadAllBytes(rootsigsDir + L"\\" + rootFiles[0], rootBytes),
                L"dumped root signature file readable");
            Check(ctx, rootBytes.size() == rootBlob.size() &&
                    memcmp(rootBytes.data(), rootBlob.data(), rootBlob.size()) == 0,
                L"dumped root signature bytes match original blob");
            Check(ctx, rootFiles[0] == FormatHashWide(Fnv1a64(rootBlob)) + L"_48.bin",
                L"dumped root signature file name is content addressed");
        }

        const std::vector<std::wstring> manifests = ListFiles(dumpDir, L"failed_pso_*.json");
        Check(ctx, manifests.size() == 1, L"one per-run failed PSO manifest created");
        if (!manifests.empty())
        {
            std::string manifest;
            Check(ctx, ReadAllBytes(dumpDir + L"\\" + manifests[0], manifest), L"manifest readable");
            Check(ctx, manifest.find("\"version\": 1") != std::string::npos, L"manifest version logged");
            Check(ctx, manifest.find("\"shape_id\": 1") != std::string::npos &&
                    manifest.find("\"shape_id\": 2") != std::string::npos &&
                    manifest.find("\"shape_id\": 3") != std::string::npos,
                L"manifest lists unique failed PSO shapes");
            Check(ctx, manifest.find("\"api\":\"CreateGraphicsPipelineState\"") != std::string::npos &&
                    manifest.find("\"api\":\"CreateComputePipelineState\"") != std::string::npos,
                L"manifest includes graphics and compute APIs");
            Check(ctx, manifest.find("\"first_hr\": \"0x80004001\"") != std::string::npos &&
                    manifest.find("\"first_hr_name\": \"E_NOTIMPL\"") != std::string::npos,
                L"manifest includes first HRESULT");
            Check(ctx, manifest.find("\"first_time\": \"") != std::string::npos &&
                    manifest.find("\"last_time\": \"") != std::string::npos,
                L"manifest includes first/last timestamps");
            Check(ctx, manifest.find("\"calls\": 2") != std::string::npos &&
                    manifest.find("\"retries\": 1") != std::string::npos,
                L"manifest tracks retry counts");
            Check(ctx, manifest.find("\"device\":\"0x") != std::string::npos,
                L"manifest includes device identity");
            Check(ctx, manifest.find("\"root_sig_node_mask\":7") != std::string::npos &&
                    manifest.find("\"root_sig_hash\":\"0x" + FormatHashAscii(Fnv1a64(rootBlob))) != std::string::npos &&
                    manifest.find("\"root_sig_file\":\"rootsigs/" + FormatHashAscii(Fnv1a64(rootBlob)) + "_48.bin\"") != std::string::npos,
                L"manifest includes root signature identity and blob file");
            Check(ctx, manifest.find("\"stage\":\"VS\"") != std::string::npos &&
                    manifest.find("\"stage\":\"PS\"") != std::string::npos &&
                    manifest.find("\"stage\":\"CS\"") != std::string::npos,
                L"manifest includes all shader stages");
            Check(ctx, manifest.find("\"hash\":\"0x" + FormatHashAscii(Fnv1a64(blob))) != std::string::npos &&
                    manifest.find("\"file\":\"shaders/" + FormatHashAscii(Fnv1a64(blob)) + "_72.dxbc\"") != std::string::npos,
                L"manifest includes shader hash and blob file");
            Check(ctx, manifest.find("\"sfi0_bits\":\"TypedUavLoadAdditionalFormats\"") != std::string::npos,
                L"manifest includes SFI0 bit labels");
            Check(ctx, manifest.find("\"signatures\":\"none\"") != std::string::npos,
                L"manifest includes signature hints");
            Check(ctx, manifest.find("\"blend_state\":{") != std::string::npos &&
                    manifest.find("\"rasterizer_state\":{") != std::string::npos &&
                    manifest.find("\"depth_stencil_state\":{") != std::string::npos &&
                    manifest.find("\"stream_output\":{") != std::string::npos &&
                    manifest.find("\"rtv_formats\":[") != std::string::npos &&
                    manifest.find("\"sample_desc\":{") != std::string::npos,
                L"manifest includes recreatable graphics descriptor fields");
            Check(ctx, manifest.find("\"flags\":\"0x1\"") != std::string::npos,
                L"manifest includes compute descriptor flags");
        }

        const LONG refCountAfter = RefCount(device.Get());
        Check(ctx, refCountAfter > 0, L"device refcount remains valid with PsoDump hooks installed");
        return 0;
    }

    int TestPsoDumpDirFail(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, LogContains(ctx, "Pso dump: could not create dump directory"),
            L"dump directory creation failure warns");
        Check(ctx, LogContains(ctx, "dumping disabled"), L"dump directory failure disables dumping");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateRootSignatureSlot),
            L"root signature hook still installed when dump directory fails");

        const std::vector<BYTE> blob = BuildFakeDxbcBlob();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        desc.VS.pShaderBytecode = blob.data();
        desc.VS.BytecodeLength = blob.size();
        desc.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pso;
        const HRESULT hr = device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pso.GetAddressOf()));
        CheckHr(ctx, hr, E_NOTIMPL, L"PSO return unchanged when dump directory creation failed");
        Check(ctx, pso == nullptr, L"failed PSO output still null when dumping disabled");
        Check(ctx, LogContains(ctx, "[pso_trace] api=CreateGraphicsPipelineState"),
            L"PSO trace still logged when dumping disabled");
        Check(ctx, !LogContains(ctx, "dump_failed_pso"), L"no failed PSO dump attempted when dumping disabled");
        Check(ctx, !LogContains(ctx, "dump shader"), L"no shader dump attempted when dumping disabled");
        return 0;
    }

    int TestPsoDumpDisabled(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"fake device created");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, LogContains(ctx, "PsoDump=1 requires PsoTrace=1"), L"PsoDump without PsoTrace warns");
        Check(ctx, LogContains(ctx, "PsoDump=0"), L"PsoDump disabled when PsoTrace is off");
        Check(ctx, !LogContains(ctx, "Pso trace: hooks installed"), L"PsoTrace remains off");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kCreateRootSignatureSlot),
            L"CreateRootSignature not hooked when PsoDump disabled");
        Check(ctx, !DirectoryExists(ctx.proxyDir + L"\\pso_dump"),
            L"no dump directory created when PsoDump disabled");
        Check(ctx, !LogContains(ctx, "[pso_trace]"), L"no PSO trace lines when PsoDump disabled");
        return 0;
    }

    /*------------------------------------------------------------------ real GPU*/

    int TestRealTransparent(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"real device created via proxy");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, !IsSlotInProxyModule(ctx, device.Get()), L"unconfigured proxy leaves vtable slot unhooked");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kCreateGraphicsPipelineStateSlot),
            L"unconfigured proxy leaves CreateGraphicsPipelineState unhooked");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kCreateComputePipelineStateSlot),
            L"unconfigured proxy leaves CreateComputePipelineState unhooked");
        Check(ctx, !IsSlotInProxySlot(ctx, device.Get(), kGetDeviceRemovedReasonSlot),
            L"unconfigured proxy leaves GetDeviceRemovedReason unhooked");
        Check(ctx, !LogContains(ctx, "Caps overlay: CheckFeatureSupport hook installed"),
            L"unconfigured proxy logs no hook installation");
        Check(ctx, !LogContains(ctx, "Pso trace:"), L"unconfigured proxy logs no PSO trace hooks");
        HRESULT hr = S_OK;
        const D3D12_FEATURE_DATA_D3D12_OPTIONS o = QueryOptions(device.Get(), &hr);
        CheckHr(ctx, hr, S_OK, L"OPTIONS query succeeds through proxy");
        Print(L"  [info] reported: typed_uav=%d tiled=%u minprec=%u\n",
            o.TypedUAVLoadAdditionalFormats ? 1 : 0,
            static_cast<unsigned>(o.TiledResourcesTier),
            static_cast<unsigned>(o.MinPrecisionSupport));
        Check(ctx, QueryMaxLevel(device.Get(), kLevelLadder, &hr) != static_cast<D3D_FEATURE_LEVEL>(0) && hr == S_OK,
            L"FEATURE_LEVELS query succeeds through proxy");

        ComPtr<ID3D12Device> qi;
        const LONG beforeQi = RefCount(device.Get());
        hr = device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(qi.GetAddressOf()));
        Check(ctx, SUCCEEDED(hr) && qi.Get() == device.Get(), L"QI returns same device pointer");
        if (qi != nullptr)
        {
            qi.Reset();
            Check(ctx, RefCount(device.Get()) == beforeQi, L"refcount balanced across QI/release");
        }
        Check(ctx, DebugLayerActive(device.Get()) == ctx.debug,
            ctx.debug ? L"debug layer active (as requested)" : L"debug layer off (as requested)");
        return 0;
    }

    bool CheckChildGetDevice(TestContext& ctx, IUnknown* child, ID3D12Device* device, const wchar_t* label)
    {
        const LONG before = RefCount(device);
        IUnknown* got = nullptr;
        /* All device children expose ID3D12DeviceChild::GetDevice. */
        ComPtr<ID3D12DeviceChild> deviceChild;
        if (FAILED(child->QueryInterface(__uuidof(ID3D12DeviceChild),
                reinterpret_cast<void**>(deviceChild.GetAddressOf()))) || deviceChild == nullptr)
        {
            Print(L"  [FAIL] %s: QI ID3D12DeviceChild failed\n", label);
            ++ctx.failures;
            return false;
        }
        deviceChild->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&got));
        const LONG after = RefCount(device);
        const LONG delta = after - before;
        bool ok = got == static_cast<IUnknown*>(device);
        if (!ok)
        {
            Print(L"  [FAIL] %s: GetDevice returned %p, expected %p\n", label, got, device);
            ++ctx.failures;
        }
        if (delta == 1 && got != nullptr)
        {
            static_cast<IUnknown*>(got)->Release();
        }
        else if (delta == 0)
        {
            /*Non-AddRef GetDevice would be unusual; do not release borrowed pointer.*/
        }
        else
        {
            Print(L"  [FAIL] %s: GetDevice refcount delta %ld (expected 1)\n", label, delta);
            ++ctx.failures;
            ok = false;
        }
        if (delta == 1)
        {
            const LONG finalCount = RefCount(device);
            if (finalCount != before)
            {
                Print(L"  [FAIL] %s: refcount after GetDevice release %ld, expected %ld\n", label, finalCount, before);
                ++ctx.failures;
                ok = false;
            }
        }
        if (ok && delta == 1)
        {
            Print(L"  [ok]   %s: GetDevice returns same device, +1 ref balanced\n", label);
        }
        return ok;
    }

    int TestRealCom(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"real device created via proxy");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, IsSlotInProxyModule(ctx, device.Get()), L"CheckFeatureSupport vtable slot hooked");
        Check(ctx, DebugLayerActive(device.Get()) == ctx.debug,
            ctx.debug ? L"debug layer active (as requested)" : L"debug layer off (as requested)");

        const LONG initialCount = RefCount(device.Get());
        ComPtr<ID3D12Device> qi;
        HRESULT hr = device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(qi.GetAddressOf()));
        Check(ctx, SUCCEEDED(hr) && qi.Get() == device.Get(), L"QI ID3D12Device identity preserved");
        qi.Reset();
        Check(ctx, RefCount(device.Get()) == initialCount, L"QI/release does not leak device");

        D3D12_COMMAND_QUEUE_DESC queueDesc = {};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        queueDesc.NodeMask = 0;
        ComPtr<ID3D12CommandQueue> queue;
        hr = device->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(queue.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateCommandQueue through proxy");
        if (queue == nullptr)
        {
            return 0;
        }

        ComPtr<ID3D12CommandAllocator> allocator;
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(allocator.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateCommandAllocator through proxy");

        ComPtr<ID3D12GraphicsCommandList> commandList;
        if (allocator != nullptr)
        {
            hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(commandList.GetAddressOf()));
            CheckHr(ctx, hr, S_OK, L"CreateCommandList through proxy");
            if (SUCCEEDED(hr) && commandList != nullptr)
            {
                commandList->Close();
            }
        }

        CheckChildGetDevice(ctx, queue.Get(), device.Get(), L"command queue GetDevice");
        if (allocator != nullptr)
        {
            CheckChildGetDevice(ctx, allocator.Get(), device.Get(), L"command allocator GetDevice");
        }
        if (commandList != nullptr)
        {
            CheckChildGetDevice(ctx, commandList.Get(), device.Get(), L"command list GetDevice");
        }

        commandList.Reset();
        allocator.Reset();
        queue.Reset();
        const LONG finalCount = RefCount(device.Get());
        Check(ctx, finalCount == initialCount,
            L"device refcount returns to initial after children released (no leak vector)");
        if (finalCount != initialCount)
        {
            Print(L"  [info] initial refcount=%ld final=%ld\n", initialCount, finalCount);
        }
        return 0;
    }

    int TestRealCommandList(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"real device created via proxy");
        if (device == nullptr)
        {
            return 2;
        }

        D3D12_COMMAND_QUEUE_DESC queueDesc = {};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        ComPtr<ID3D12CommandQueue> queue;
        HRESULT hr = device->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(queue.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateCommandQueue through proxy");
        if (queue == nullptr)
        {
            return 0;
        }

        ComPtr<ID3D12CommandAllocator> allocator;
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(allocator.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateCommandAllocator through proxy");
        if (allocator == nullptr)
        {
            return 0;
        }

        ComPtr<ID3D12GraphicsCommandList> commandList;
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(commandList.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateCommandList through proxy");
        if (commandList == nullptr)
        {
            return 0;
        }

        D3D12_HEAP_PROPERTIES heapProps = {};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bufferDesc = {};
        bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufferDesc.Width = 256;
        bufferDesc.Height = 1;
        bufferDesc.DepthOrArraySize = 1;
        bufferDesc.MipLevels = 1;
        bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
        bufferDesc.SampleDesc.Count = 1;
        bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ComPtr<ID3D12Resource> src;
        ComPtr<ID3D12Resource> dst;
        hr = device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
            reinterpret_cast<void**>(src.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateCommittedResource source through proxy");
        hr = device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
            reinterpret_cast<void**>(dst.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateCommittedResource destination through proxy");
        if (src == nullptr || dst == nullptr)
        {
            return 0;
        }

        /*CopyResource is graphics-command-list slot 17. This used to be
         *patched as CopyTiles (which is slot 18), crashing on first call.*/
        commandList->CopyResource(dst.Get(), src.Get());
        hr = commandList->Close();
        CheckHr(ctx, hr, S_OK, L"CopyResource + Close through proxy");

        ID3D12CommandList* lists[] = { commandList.Get() };
        queue->ExecuteCommandLists(1, lists);

        ComPtr<ID3D12Fence> fence;
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
            reinterpret_cast<void**>(fence.GetAddressOf()));
        CheckHr(ctx, hr, S_OK, L"CreateFence through proxy");
        if (fence != nullptr)
        {
            HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            const HRESULT signalHr = queue->Signal(fence.Get(), 1);
            CheckHr(ctx, signalHr, S_OK, L"queue Signal through proxy");
            if (SUCCEEDED(signalHr) && eventHandle != nullptr)
            {
                fence->SetEventOnCompletion(1, eventHandle);
                Check(ctx, WaitForSingleObject(eventHandle, 5000) == WAIT_OBJECT_0,
                    L"CopyResource executed and fence completed");
            }
            if (eventHandle != nullptr)
            {
                CloseHandle(eventHandle);
            }
        }

        if (LogContains(ctx, "Tiled trace:"))
        {
            Check(ctx, LogContains(ctx, "[tiled_trace]"), L"tiled trace log has entries");
            Check(ctx, !LogContains(ctx, "CopyTiles list="), L"CopyResource did not hit CopyTiles hook");
        }
        return 0;
    }

    int TestRealPsoTrace(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"real device created via proxy");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateGraphicsPipelineStateSlot),
            L"CreateGraphicsPipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateComputePipelineStateSlot),
            L"CreateComputePipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kGetDeviceRemovedReasonSlot),
            L"GetDeviceRemovedReason vtable slot hooked");
        Check(ctx, !IsSlotInProxyModule(ctx, device.Get()),
            L"CheckFeatureSupport vtable slot not hooked by PsoTrace only");
        Check(ctx, LogContains(ctx, "PsoTrace=1"), L"config summary logs PsoTrace=1");
        Check(ctx, LogContains(ctx, "Pso trace: hooks installed (CreateGraphicsPipelineState, CreateComputePipelineState, GetDeviceRemovedReason)"),
            L"pso trace logs hook installation");

        HRESULT hr = device->GetDeviceRemovedReason();
        CheckHr(ctx, hr, S_OK, L"GetDeviceRemovedReason returns S_OK on healthy real device");
        Check(ctx, LogContains(ctx, "[pso_trace] api=GetDeviceRemovedReason"), L"real device removed reason line logged");
        Check(ctx, LogContains(ctx, "api=GetDeviceRemovedReason call=1 hr=0x00000000 hr_name=S_OK"),
            L"real device removed reason HRESULT logged");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        ComPtr<ID3D12PipelineState> pso;
        hr = device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pso.GetAddressOf()));
        Check(ctx, FAILED(hr), L"invalid graphics PSO desc fails via proxy");
        Check(ctx, LogContains(ctx, "[pso_trace] api=CreateGraphicsPipelineState"),
            L"real graphics PSO failure logged");
        Check(ctx, LogContains(ctx, "stages=none"), L"real graphics PSO empty stages logged");

        D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc = {};
        ComPtr<ID3D12PipelineState> computePso;
        hr = device->CreateComputePipelineState(&computeDesc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(computePso.GetAddressOf()));
        Check(ctx, FAILED(hr), L"invalid compute PSO desc fails via proxy");
        Check(ctx, LogContains(ctx, "[pso_trace] api=CreateComputePipelineState"),
            L"real compute PSO failure logged");

        const LONG initialCount = RefCount(device.Get());
        ComPtr<ID3D12Device> qi;
        hr = device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(qi.GetAddressOf()));
        Check(ctx, SUCCEEDED(hr) && qi.Get() == device.Get(), L"QI identity preserved with PSO hooks");
        qi.Reset();
        Check(ctx, RefCount(device.Get()) == initialCount, L"QI/release refcount balanced with PSO hooks");
        return 0;
    }

    int TestRealPsoDump(TestContext& ctx, const Api& api)
    {
        const std::wstring dumpDir = ctx.proxyDir + L"\\abs_dump";
        RemoveTree(dumpDir);
        Check(ctx, !PathExists(dumpDir), L"real absolute dump directory absent before device creation");

        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"real device created via proxy");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateGraphicsPipelineStateSlot),
            L"CreateGraphicsPipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateComputePipelineStateSlot),
            L"CreateComputePipelineState vtable slot hooked");
        Check(ctx, IsSlotInProxySlot(ctx, device.Get(), kCreateRootSignatureSlot),
            L"CreateRootSignature vtable slot hooked when PsoDump=1");
        Check(ctx, LogContains(ctx, "PsoDump=1"), L"config summary logs PsoDump=1");
        Check(ctx, LogContains(ctx, "root_sig_hook=1"), L"hook install line logs root signature hook on");

        Check(ctx, DirectoryExists(dumpDir), L"absolute PsoDumpDir resolved and created");
        Check(ctx, DirectoryExists(dumpDir + L"\\shaders") &&
                DirectoryExists(dumpDir + L"\\rootsigs"),
            L"absolute dump subdirectories created");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        ComPtr<ID3D12PipelineState> pso;
        HRESULT hr = device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pso.GetAddressOf()));
        Check(ctx, FAILED(hr), L"invalid graphics PSO desc fails via proxy with dumping on");
        Check(ctx, pso == nullptr, L"failed graphics PSO output remains null");
        Check(ctx, LogContains(ctx, "dump_failed_pso api=CreateGraphicsPipelineState call=1 shape_id=1"),
            L"real failed graphics shape dumped");

        D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc = {};
        ComPtr<ID3D12PipelineState> computePso;
        hr = device->CreateComputePipelineState(&computeDesc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(computePso.GetAddressOf()));
        Check(ctx, FAILED(hr), L"invalid compute PSO desc fails via proxy with dumping on");
        Check(ctx, LogContains(ctx, "dump_failed_pso api=CreateComputePipelineState call=2 shape_id=2"),
            L"real failed compute shape dumped");

        const std::vector<std::wstring> manifests = ListFiles(dumpDir, L"failed_pso_*.json");
        Check(ctx, manifests.size() == 1, L"real run writes one failed PSO manifest");
        if (!manifests.empty())
        {
            std::string manifest;
            Check(ctx, ReadAllBytes(dumpDir + L"\\" + manifests[0], manifest), L"real manifest readable");
            Check(ctx, manifest.find("\"api\":\"CreateGraphicsPipelineState\"") != std::string::npos &&
                    manifest.find("\"api\":\"CreateComputePipelineState\"") != std::string::npos,
                L"real manifest includes graphics and compute failures");
            Check(ctx, manifest.find("\"stages\":\"none\"") != std::string::npos &&
                    manifest.find("\"shader_stages\":[]") != std::string::npos,
                L"real manifest records descriptors without shader blobs");
            Check(ctx, manifest.find("\"root_sig_file\":null") != std::string::npos,
                L"real manifest records uncaptured root signature as null");
            Check(ctx, manifest.find("\"first_hr\": \"0x80070057\"") != std::string::npos &&
                    manifest.find("\"first_hr_name\": \"E_INVALIDARG\"") != std::string::npos,
                L"real manifest records E_INVALIDARG");
        }
        Check(ctx, ListFiles(dumpDir + L"\\shaders", L"*").empty(),
            L"no unreferenced shader blobs dumped on real device");
        Check(ctx, ListFiles(dumpDir + L"\\rootsigs", L"*").empty(),
            L"no unreferenced root signatures dumped on real device");

        const LONG initialCount = RefCount(device.Get());
        ComPtr<ID3D12Device> qi;
        hr = device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(qi.GetAddressOf()));
        Check(ctx, SUCCEEDED(hr) && qi.Get() == device.Get(), L"QI identity preserved with PsoDump hooks");
        qi.Reset();
        Check(ctx, RefCount(device.Get()) == initialCount, L"QI/release refcount balanced with PsoDump hooks");
        return 0;
    }

    int TestRealPsoDumpReplay(TestContext& ctx, const Api& api)
    {
        if (ctx.manifestPath.empty())
        {
            Print(L"harness: --manifest is required for real_pso_dump_replay\n");
            return 2;
        }
        std::string manifestText;
        if (!ReadAllBytes(ctx.manifestPath, manifestText))
        {
            Print(L"harness: could not read manifest %s (GetLastError=%lu)\n",
                ctx.manifestPath.c_str(), GetLastError());
            return 2;
        }

        JsonValue root;
        std::string parseError;
        JsonParser parser(manifestText);
        if (!parser.Parse(root, parseError))
        {
            Print(L"harness: manifest JSON parse failed: %hs\n", parseError.c_str());
            return 2;
        }
        const JsonValue* failedList = root.Find("failed_pso");
        if (failedList == nullptr || failedList->kind != JsonValue::Kind::Array)
        {
            Print(L"harness: manifest has no failed_pso array\n");
            return 2;
        }

        const JsonValue* selected = nullptr;
        long long bestCalls = -1;
        long long bestRetries = -1;
        for (const JsonValue& candidate : failedList->arrayValue)
        {
            long long shapeId = 0;
            if (!JsonNumber(candidate.Find("shape_id"), &shapeId))
            {
                continue;
            }
            std::string apiName;
            JsonString(candidate.Find("api"), &apiName);
            if (ctx.shapeId > 0)
            {
                if (shapeId == ctx.shapeId)
                {
                    selected = &candidate;
                    break;
                }
            }
            else if (apiName == "CreateComputePipelineState")
            {
                long long calls = 0;
                long long retries = 0;
                JsonNumber(candidate.Find("calls"), &calls);
                JsonNumber(candidate.Find("retries"), &retries);
                if (selected == nullptr || calls > bestCalls ||
                    (calls == bestCalls && retries > bestRetries))
                {
                    selected = &candidate;
                    bestCalls = calls;
                    bestRetries = retries;
                }
            }
        }
        if (selected == nullptr)
        {
            if (ctx.shapeId > 0)
            {
                Print(L"harness: shape_id %d not found in manifest\n", ctx.shapeId);
            }
            else
            {
                Print(L"harness: manifest contains no failed compute PSO shapes\n");
            }
            return 2;
        }

        std::string apiName;
        if (!JsonString(selected->Find("api"), &apiName) || apiName != "CreateComputePipelineState")
        {
            Print(L"harness: selected shape is not a failed compute PSO (%hs)\n",
                apiName.empty() ? "missing api" : apiName.c_str());
            return 2;
        }
        long long shapeId = 0;
        long long calls = 0;
        long long retries = 0;
        long long nodeMask = 0;
        long long rootSigNodeMask = 0;
        long long cachedBytes = 0;
        long long rootSigBytes = 0;
        if (!JsonNumber(selected->Find("shape_id"), &shapeId) ||
            !JsonNumber(selected->Find("calls"), &calls) ||
            !JsonNumber(selected->Find("retries"), &retries) ||
            !JsonNumber(selected->Find("node_mask"), &nodeMask) ||
            !JsonNumber(selected->Find("root_sig_node_mask"), &rootSigNodeMask) ||
            !JsonNumber(selected->Find("cached_pso_bytes"), &cachedBytes) ||
            !JsonNumber(selected->Find("root_sig_bytes"), &rootSigBytes))
        {
            Print(L"harness: selected shape is missing numeric descriptor fields\n");
            return 2;
        }
        unsigned long long flags = 0;
        if (!JsonHex(selected->Find("flags"), &flags))
        {
            Print(L"harness: selected shape has invalid flags\n");
            return 2;
        }
        if (cachedBytes != 0)
        {
            Print(L"harness: selected shape has a cached PSO blob (%lld bytes); replay supports uncached shapes only\n",
                cachedBytes);
            return 2;
        }
        if (nodeMask < 0 || nodeMask > 0xFFFFFFFFLL ||
            rootSigNodeMask < 0 || rootSigNodeMask > 0xFFFFFFFFLL ||
            rootSigBytes <= 0 || flags > 0xFFFFFFFFULL)
        {
            Print(L"harness: selected shape descriptor values are out of range\n");
            return 2;
        }

        std::string rootSigFile;
        if (!JsonString(selected->Find("root_sig_file"), &rootSigFile) || rootSigFile.empty())
        {
            Print(L"harness: selected shape has no captured root signature file\n");
            return 2;
        }
        const std::wstring manifestDir = ParentDirectory(ctx.manifestPath);
        const std::wstring rootSigPath = JoinRelativePath(manifestDir, rootSigFile);
        std::string rootSigBlob;
        if (!ReadAllBytes(rootSigPath, rootSigBlob))
        {
            Print(L"harness: could not read root signature blob %s (GetLastError=%lu)\n",
                rootSigPath.c_str(), GetLastError());
            return 2;
        }
        Check(ctx, rootSigBlob.size() == static_cast<size_t>(rootSigBytes),
            L"root signature blob size matches manifest");
        const std::vector<BYTE> rootSigBytesForHash(rootSigBlob.begin(), rootSigBlob.end());
        unsigned long long rootSigHash = 0;
        if (JsonHex(selected->Find("root_sig_hash"), &rootSigHash))
        {
            Check(ctx, rootSigHash == Fnv1a64(rootSigBytesForHash),
                L"root signature blob hash matches manifest");
        }

        const JsonValue* stages = selected->Find("shader_stages");
        if (stages == nullptr || stages->kind != JsonValue::Kind::Array)
        {
            Print(L"harness: selected shape has no shader_stages array\n");
            return 2;
        }
        const JsonValue* csStage = nullptr;
        for (const JsonValue& stage : stages->arrayValue)
        {
            std::string stageName;
            if (JsonString(stage.Find("stage"), &stageName) && stageName == "CS")
            {
                csStage = &stage;
                break;
            }
        }
        if (csStage == nullptr)
        {
            Print(L"harness: selected compute shape has no CS shader stage\n");
            return 2;
        }
        long long shaderBytes = 0;
        long long shaderFault = 0;
        if (!JsonNumber(csStage->Find("bytes"), &shaderBytes) ||
            !JsonNumber(csStage->Find("fault"), &shaderFault) || shaderBytes <= 0)
        {
            Print(L"harness: CS shader stage has invalid bytes/fault fields\n");
            return 2;
        }
        if (shaderFault != 0)
        {
            Print(L"harness: CS shader blob was faulted during dump; cannot replay\n");
            return 2;
        }
        std::string shaderFile;
        if (!JsonString(csStage->Find("file"), &shaderFile) || shaderFile.empty())
        {
            Print(L"harness: CS shader stage has no captured shader file\n");
            return 2;
        }
        const std::wstring shaderPath = JoinRelativePath(manifestDir, shaderFile);
        std::string shaderBlob;
        if (!ReadAllBytes(shaderPath, shaderBlob))
        {
            Print(L"harness: could not read CS shader blob %s (GetLastError=%lu)\n",
                shaderPath.c_str(), GetLastError());
            return 2;
        }
        Check(ctx, shaderBlob.size() == static_cast<size_t>(shaderBytes),
            L"CS shader blob size matches manifest");
        const std::vector<BYTE> shaderBytesForHash(shaderBlob.begin(), shaderBlob.end());
        unsigned long long shaderHash = 0;
        if (JsonHex(csStage->Find("hash"), &shaderHash))
        {
            Check(ctx, shaderHash == Fnv1a64(shaderBytesForHash),
                L"CS shader blob hash matches manifest");
        }

        ComPtr<IUnknown> adapter;
        if (ctx.haveAdapterLuid || ctx.haveAdapterVendor || ctx.haveAdapterDevice)
        {
            if (!FindReplayAdapter(ctx, adapter))
            {
                return 2;
            }
        }
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device, adapter.Get()), S_OK,
            L"real device created via proxy for replay");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, DebugLayerActive(device.Get()) == ctx.debug,
            ctx.debug ? L"debug layer active (as requested)" : L"debug layer off (as requested)");
        {
            wchar_t corePath[MAX_PATH] = {};
            const HMODULE core = GetModuleHandleW(L"D3D12Core.dll");
            if (core != nullptr)
            {
                GetModuleFileNameW(core, corePath, _countof(corePath));
            }
            Print(L"  runtime: D3D12Core=%s\n", core != nullptr ? corePath : L"<not loaded>");
        }

        ComPtr<ID3D12RootSignature> rootSignature;
        const HRESULT rootSigHr = device->CreateRootSignature(static_cast<UINT>(rootSigNodeMask),
            rootSigBlob.data(), rootSigBlob.size(), __uuidof(ID3D12RootSignature),
            reinterpret_cast<void**>(rootSignature.GetAddressOf()));
        CheckHr(ctx, rootSigHr, S_OK, L"dumped root signature recreated on device");
        if (rootSignature == nullptr)
        {
            Print(L"  replay: root signature creation failed; cannot replay compute PSO\n");
            return 1;
        }

        ComPtr<ID3D12InfoQueue> infoQueue;
        if (ctx.debug)
        {
            const HRESULT iqHr = device->QueryInterface(__uuidof(ID3D12InfoQueue),
                reinterpret_cast<void**>(infoQueue.GetAddressOf()));
            Check(ctx, SUCCEEDED(iqHr) && infoQueue != nullptr,
                L"ID3D12InfoQueue available for replay");
            if (infoQueue != nullptr)
            {
                infoQueue->ClearStoredMessages();
            }
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
        desc.pRootSignature = rootSignature.Get();
        desc.CS.pShaderBytecode = shaderBlob.data();
        desc.CS.BytecodeLength = shaderBlob.size();
        desc.NodeMask = static_cast<UINT>(nodeMask);
        desc.Flags = static_cast<D3D12_PIPELINE_STATE_FLAGS>(flags);
        desc.CachedPSO.pCachedBlob = nullptr;
        desc.CachedPSO.CachedBlobSizeInBytes = 0;

        ComPtr<ID3D12PipelineState> pso;
        const HRESULT psoHr = device->CreateComputePipelineState(&desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pso.GetAddressOf()));
        Print(L"  replay: shape_id=%lld calls=%lld retries=%lld flags=0x%llX node_mask=%lld root_sig_node_mask=%lld\n",
            shapeId, calls, retries, flags, nodeMask, rootSigNodeMask);
        Print(L"  replay: root_sig_hr=0x%08lX pso_hr=0x%08lX expected_hr=0x%08lX\n",
            static_cast<unsigned long>(rootSigHr), static_cast<unsigned long>(psoHr),
            static_cast<unsigned long>(ctx.expectedHr));
        CheckHr(ctx, psoHr, ctx.expectedHr, L"replayed compute PSO HRESULT matches expected");
        if (ctx.debug && infoQueue != nullptr)
        {
            PrintDebugLayerMessages(infoQueue.Get(), ctx);
        }
        CheckHr(ctx, device->GetDeviceRemovedReason(), S_OK, L"device not removed after replay");
        return 0;
    }

    int TestRealOverrides(TestContext& ctx, const Api& api)
    {
        ComPtr<ID3D12Device> device;
        CheckHr(ctx, CreateDevice(ctx, api, D3D_FEATURE_LEVEL_11_0, device), S_OK, L"real device created via proxy");
        if (device == nullptr)
        {
            return 2;
        }
        Check(ctx, IsSlotInProxyModule(ctx, device.Get()), L"CheckFeatureSupport vtable slot hooked");
        Check(ctx, DebugLayerActive(device.Get()) == ctx.debug,
            ctx.debug ? L"debug layer active (as requested)" : L"debug layer off (as requested)");

        HRESULT hr = S_OK;
        Check(ctx, QueryMaxLevel(device.Get(), kLevelLadder, &hr) == D3D_FEATURE_LEVEL_12_0 && hr == S_OK,
            L"FEATURE_LEVELS reports override 12_0");

        const D3D12_FEATURE_DATA_D3D12_OPTIONS o = QueryOptions(device.Get(), &hr);
        CheckHr(ctx, hr, S_OK, L"OPTIONS query succeeds");
        Check(ctx, o.TypedUAVLoadAdditionalFormats == TRUE, L"TypedUAVLoadAdditionalFormats overridden true");
        Check(ctx, o.TiledResourcesTier == D3D12_TILED_RESOURCES_TIER_2, L"TiledResourcesTier overridden 2");
        Check(ctx, o.MinPrecisionSupport == D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT,
            L"MinPrecisionSupport overridden 16bit");

        const DXGI_FORMAT setFormats[] =
        {
            DXGI_FORMAT_R32G32B32A32_FLOAT,
            DXGI_FORMAT_R16G16B16A16_UINT,
            DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_R16_FLOAT,
            DXGI_FORMAT_R8_SINT,
        };
        for (const DXGI_FORMAT format : setFormats)
        {
            const D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = QueryFormat(device.Get(), format, &hr);
            Check(ctx, hr == S_OK &&
                    (fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0 &&
                    (fs.Support2 & kFormatSupport2TypedLoad) != 0,
                L"set format reports UAV_TYPED_LOAD under override");
        }

        hr = api.createDevice(nullptr, D3D_FEATURE_LEVEL_12_1, __uuidof(ID3D12Device), nullptr);
        CheckHr(ctx, hr, DXGI_ERROR_UNSUPPORTED, L"capability probe above override rejected");
        hr = api.createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr);
        CheckHr(ctx, hr, S_FALSE, L"capability probe at override max accepted");
        return 0;
    }
}

int wmain(int argc, wchar_t** argv)
{
    TestContext ctx;
    ctx.proxyDir = ExeDirectory();
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (_wcsicmp(arg.c_str(), L"--proxy-dir") == 0 && i + 1 < argc)
        {
            ctx.proxyDir = argv[++i];
        }
        else if (_wcsicmp(arg.c_str(), L"--test") == 0 && i + 1 < argc)
        {
            ctx.testName = argv[++i];
        }
        else if (_wcsicmp(arg.c_str(), L"--debug") == 0 && i + 1 < argc)
        {
            const std::wstring v = argv[++i];
            ctx.debug = EqualsNoCase(v, L"on");
        }
        else if (_wcsicmp(arg.c_str(), L"--manifest") == 0 && i + 1 < argc)
        {
            ctx.manifestPath = argv[++i];
        }
        else if (_wcsicmp(arg.c_str(), L"--shape-id") == 0 && i + 1 < argc)
        {
            const wchar_t* text = argv[++i];
            wchar_t* end = nullptr;
            errno = 0;
            const long value = wcstol(text, &end, 10);
            if (errno != 0 || end == text || *end != L'\0' || value <= 0)
            {
                fwprintf(stderr, L"--shape-id requires a positive integer\n");
                return 2;
            }
            ctx.shapeId = static_cast<int>(value);
        }
        else if (_wcsicmp(arg.c_str(), L"--expect-hr") == 0 && i + 1 < argc)
        {
            const wchar_t* text = argv[++i];
            if (text[0] == L'0' && (text[1] == L'x' || text[1] == L'X'))
            {
                text += 2;
            }
            wchar_t* end = nullptr;
            errno = 0;
            const unsigned long value = wcstoul(text, &end, 16);
            if (errno != 0 || end == text || *end != L'\0' || value > 0xFFFFFFFFUL)
            {
                fwprintf(stderr, L"--expect-hr requires a 32-bit hex HRESULT\n");
                return 2;
            }
            ctx.expectedHr = static_cast<HRESULT>(value);
        }
        else if (_wcsicmp(arg.c_str(), L"--luid") == 0 && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseWideHex(argv[++i], &value))
            {
                fwprintf(stderr, L"--luid requires a 64-bit hex adapter LUID\n");
                return 2;
            }
            ctx.adapterLuid.LowPart = static_cast<DWORD>(value & 0xFFFFFFFFULL);
            ctx.adapterLuid.HighPart = static_cast<LONG>(value >> 32);
            ctx.haveAdapterLuid = true;
        }
        else if (_wcsicmp(arg.c_str(), L"--vendor") == 0 && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseWideHex(argv[++i], &value) || value > 0xFFFFULL)
            {
                fwprintf(stderr, L"--vendor requires a 16-bit hex adapter vendor id\n");
                return 2;
            }
            ctx.adapterVendor = static_cast<UINT>(value);
            ctx.haveAdapterVendor = true;
        }
        else if (_wcsicmp(arg.c_str(), L"--device") == 0 && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseWideHex(argv[++i], &value) || value > 0xFFFFULL)
            {
                fwprintf(stderr, L"--device requires a 16-bit hex adapter device id\n");
                return 2;
            }
            ctx.adapterDevice = static_cast<UINT>(value);
            ctx.haveAdapterDevice = true;
        }
        else
        {
            fwprintf(stderr, L"usage: overlay_test --proxy-dir <dir> --test <name> [--debug off|on]\n"
                L"                    [--manifest <path>] [--shape-id <n>] [--expect-hr <hex>]\n"
                L"                    [--luid <hex>] [--vendor <hex>] [--device <hex>]\n");
            return 2;
        }
    }
    if (ctx.testName.empty())
    {
        fwprintf(stderr, L"--test is required\n");
        return 2;
    }

#ifdef PSO_REPLAY_HOST
    {
        wchar_t envVersion[32] = {};
        const DWORD envLength = GetEnvironmentVariableW(
            L"PSO_REPLAY_SDK_VERSION", envVersion, _countof(envVersion));
        if (envLength > 0)
        {
            wchar_t* end = nullptr;
            errno = 0;
            const unsigned long value = wcstoul(envVersion, &end, 10);
            if (errno != 0 || end == envVersion || *end != L'\0' || value == 0 || value > 0xFFFFUL)
            {
                fwprintf(stderr, L"invalid PSO_REPLAY_SDK_VERSION value\n");
                return 2;
            }
            D3D12SDKVersion = static_cast<UINT>(value);
        }
    }
#endif

    Api api;
    if (!LoadProxy(ctx, api))
    {
        return 2;
    }

#ifdef PSO_REPLAY_HOST
    Print(L"pso_replay_host: test=%s debug=%s proxy=%s\n", ctx.testName.c_str(),
        ctx.debug ? L"on" : L"off", ctx.proxyDir.c_str());
#else
    Print(L"overlay_test: test=%s debug=%s proxy=%s\n", ctx.testName.c_str(),
        ctx.debug ? L"on" : L"off", ctx.proxyDir.c_str());
#endif

    int result = 0;
    if (ctx.testName == L"transparent" || ctx.testName == L"data_size_unknown") result = TestTransparent(ctx, api);
    else if (ctx.testName == L"merge_options" || ctx.testName == L"caps_trace") result = TestMergeOptions(ctx, api);
    else if (ctx.testName == L"formats_list") result = TestFormatsList(ctx, api);
    else if (ctx.testName == L"feature_level") result = TestFeatureLevel(ctx, api);
    else if (ctx.testName == L"config_warnings") result = TestConfigWarnings(ctx, api);
    else if (ctx.testName == L"pso_trace") result = TestPsoTrace(ctx, api);
    else if (ctx.testName == L"pso_dump") result = TestPsoDump(ctx, api);
    else if (ctx.testName == L"pso_dump_dir_fail") result = TestPsoDumpDirFail(ctx, api);
    else if (ctx.testName == L"pso_dump_disabled") result = TestPsoDumpDisabled(ctx, api);
    else if (ctx.testName == L"real_transparent") result = TestRealTransparent(ctx, api);
    else if (ctx.testName == L"real_com" || ctx.testName == L"real_getdevice") result = TestRealCom(ctx, api);
    else if (ctx.testName == L"real_command_list") result = TestRealCommandList(ctx, api);
    else if (ctx.testName == L"real_pso_trace") result = TestRealPsoTrace(ctx, api);
    else if (ctx.testName == L"real_pso_dump") result = TestRealPsoDump(ctx, api);
    else if (ctx.testName == L"real_pso_dump_replay") result = TestRealPsoDumpReplay(ctx, api);
    else if (ctx.testName == L"real_overrides") result = TestRealOverrides(ctx, api);
    else
    {
        fwprintf(stderr, L"unknown test: %s\n", ctx.testName.c_str());
        return 2;
    }

    if (result == 2)
    {
        Print(L"HARNESS_ERROR\n");
        return 2;
    }
    if (ctx.failures != 0)
    {
        Print(L"FAILED: %d check(s) failed\n", ctx.failures);
        return 1;
    }
    Print(L"PASSED\n");
    return 0;
}
