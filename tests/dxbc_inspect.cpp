/*
 * Offline DXBC audit tool for PsoDump captures (step 2 of the post-replay
 * diagnostic plan). Probe-only: never links d3d12.lib and never modifies the
 * manifest or shader blobs it reads.
 *
 * For every unique shader blob referenced by a failed-PSO manifest (or passed
 * on the command line) it reports:
 *   - DXBC container chunks and checksum validity (tests/dxbc_strip.h)
 *   - SFI0 feature flags decoded into the known validation bits
 *   - D3DDisassemble output (D3DCompiler_47.dll loaded dynamically from
 *     System32): shader model, required-feature notes, resource bindings,
 *     typed UAV loads, cbuffers and signatures
 *   - whether the SFI0 bits match the D3DDisassemble required-feature notes
 *     (the disassembler emits those notes from the SFI0 chunk) and, more
 *     importantly, independently from the instruction stream, whether the
 *     0x800 typed-UAV bit is genuinely required by non-baseline typed UAV load
 *     instructions (genuine / over-marked / missing-flag)
 *   - for graphics stages: SV_RenderTargetArrayIndex / SV_ViewportArrayIndex
 *     outputs (SFI0 0x2000) and adjacent-stage signature linkage
 *     (VS->HS, HS->DS, DS->PS, or VS->PS)
 *
 * Usage:
 *   dxbc_inspect [--manifest <failed_pso.json>] [--dump-dir <dir>]
 *                [--out <file>] [<blob.dxbc> ...]
 *
 * Exit codes: 0 audit PASS, 1 audit findings, 2 usage/IO/setup error.
 */

#include <Windows.h>
#include <d3dcommon.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "dxbc_strip.h"
#include "mini_json.h"

namespace
{
    using namespace mini_json;

    const UINT32 kSfi0Uav64 = 0x0008u;
    const UINT32 kSfi0MinimumPrecision = 0x0010u;
    const UINT32 kSfi0TypedUavAdditionalFormats = dxbc::kSfi0TypedUavAdditionalFormats;
    const UINT32 kSfi0ViewportAndRtArrayIndex = 0x2000u;
    const UINT32 kSfi0KnownMask = kSfi0Uav64 | kSfi0MinimumPrecision |
        kSfi0TypedUavAdditionalFormats | kSfi0ViewportAndRtArrayIndex;

    struct FeatureNote
    {
        const char* note;
        const char* label;
        UINT32 bit;
    };

    // SFI0 bits observed across the R&C A/B blobs. Each mapping is
    // cross-checked against the D3DDisassemble "shader requires additional
    // functionality" notes (see CrossCheckSfi0Notes).
    const FeatureNote kFeatureNotes[] =
    {
        { "64 UAV slots", "64UavSlots", kSfi0Uav64 },
        { "Minimum-precision data types", "MinimumPrecisionDataTypes", kSfi0MinimumPrecision },
        { "Typed UAV Load Additional Formats", "TypedUavLoadAdditionalFormats", kSfi0TypedUavAdditionalFormats },
        { "SV_RenderTargetArrayIndex or SV_ViewportArrayIndex from any shader feeding rasterizer",
          "ViewportAndRtArrayIndexFromAnyShaderFeedingRasterizer", kSfi0ViewportAndRtArrayIndex },
    };

    std::string FormatString(const char* format, ...)
    {
        char buffer[1024] = {};
        va_list args;
        va_start(args, format);
        vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        return std::string(buffer);
    }

    std::string Trim(const std::string& text)
    {
        size_t begin = 0;
        while (begin < text.size() &&
               (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' || text[begin] == '\n'))
        {
            ++begin;
        }
        size_t end = text.size();
        while (end > begin &&
               (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' || text[end - 1] == '\n'))
        {
            --end;
        }
        return text.substr(begin, end - begin);
    }

    std::vector<std::string> SplitWhitespace(const std::string& text)
    {
        std::vector<std::string> tokens;
        size_t position = 0;
        while (position < text.size())
        {
            while (position < text.size() && (text[position] == ' ' || text[position] == '\t'))
            {
                ++position;
            }
            const size_t start = position;
            while (position < text.size() && text[position] != ' ' && text[position] != '\t')
            {
                ++position;
            }
            if (position > start)
            {
                tokens.push_back(text.substr(start, position - start));
            }
        }
        return tokens;
    }

    std::string JoinStrings(const std::vector<std::string>& items, const char* separator)
    {
        std::string result;
        for (size_t i = 0; i < items.size(); ++i)
        {
            if (i > 0)
            {
                result += separator;
            }
            result += items[i];
        }
        return result;
    }

    bool Contains(const std::string& text, const char* needle)
    {
        return text.find(needle) != std::string::npos;
    }

    bool StartsWith(const std::string& text, const char* prefix)
    {
        return text.compare(0, strlen(prefix), prefix) == 0;
    }

    std::string WideToUtf8(const wchar_t* text)
    {
        if (text == nullptr)
        {
            return std::string();
        }
        const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (length <= 1)
        {
            return std::string();
        }
        std::vector<char> buffer(static_cast<size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text, -1, buffer.data(), length, nullptr, nullptr);
        return std::string(buffer.data());
    }

    FILE* OpenUtf8(const std::string& utf8Path, const wchar_t* mode)
    {
        const int length = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
        if (length <= 0)
        {
            return nullptr;
        }
        std::vector<wchar_t> wide(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, wide.data(), length);
        FILE* file = nullptr;
        if (_wfopen_s(&file, wide.data(), mode) != 0)
        {
            return nullptr;
        }
        return file;
    }

    bool ReadAllBytes(const std::string& utf8Path, std::vector<BYTE>& bytes, std::string& error)
    {
        bytes.clear();
        FILE* file = OpenUtf8(utf8Path, L"rb");
        if (file == nullptr)
        {
            error = "cannot open " + utf8Path;
            return false;
        }
        if (_fseeki64(file, 0, SEEK_END) != 0)
        {
            fclose(file);
            error = "cannot seek " + utf8Path;
            return false;
        }
        const __int64 size = _ftelli64(file);
        if (size < 0 || size > (64LL << 20))
        {
            fclose(file);
            error = "unexpected file size for " + utf8Path;
            return false;
        }
        if (_fseeki64(file, 0, SEEK_SET) != 0)
        {
            fclose(file);
            error = "cannot rewind " + utf8Path;
            return false;
        }
        bytes.resize(static_cast<size_t>(size));
        if (size > 0 && fread(bytes.data(), 1, bytes.size(), file) != bytes.size())
        {
            fclose(file);
            bytes.clear();
            error = "cannot read " + utf8Path;
            return false;
        }
        fclose(file);
        return true;
    }

    std::string DirNameOf(const std::string& path)
    {
        const size_t position = path.find_last_of("\\/");
        if (position == std::string::npos)
        {
            return std::string();
        }
        return path.substr(0, position);
    }

    std::string JoinPath(const std::string& directory, const std::string& relative)
    {
        if (directory.empty())
        {
            return relative;
        }
        std::string result = directory;
        if (result.back() != '\\' && result.back() != '/')
        {
            result.push_back('\\');
        }
        for (const char c : relative)
        {
            result.push_back(c == '/' ? '\\' : c);
        }
        return result;
    }

    bool ParseIntStrict(const std::string& text, int* out)
    {
        if (text.empty() || out == nullptr)
        {
            return false;
        }
        errno = 0;
        char* end = nullptr;
        const long value = strtol(text.c_str(), &end, 10);
        if (errno != 0 || end == text.c_str() || *end != '\0')
        {
            return false;
        }
        *out = static_cast<int>(value);
        return true;
    }

    typedef HRESULT (WINAPI* D3DDisassembleFn)(LPCVOID pSrcData, SIZE_T SrcDataSize, UINT Flags,
        LPCSTR szComments, ID3DBlob** ppDisassembly);

    struct Disassembler
    {
        HMODULE module = nullptr;
        D3DDisassembleFn disassemble = nullptr;

        bool Load(std::string& error)
        {
            wchar_t directory[MAX_PATH] = {};
            const UINT length = GetSystemDirectoryW(directory, MAX_PATH);
            if (length == 0 || length >= MAX_PATH)
            {
                error = "GetSystemDirectoryW failed";
                return false;
            }
            std::wstring path(directory, length);
            path += L"\\D3DCompiler_47.dll";
            module = LoadLibraryW(path.c_str());
            if (module == nullptr)
            {
                error = "could not load System32\\D3DCompiler_47.dll";
                return false;
            }
            disassemble = reinterpret_cast<D3DDisassembleFn>(
                reinterpret_cast<void*>(GetProcAddress(module, "D3DDisassemble")));
            if (disassemble == nullptr)
            {
                error = "System32\\D3DCompiler_47.dll does not export D3DDisassemble";
                return false;
            }
            return true;
        }

        ~Disassembler()
        {
            if (module != nullptr)
            {
                FreeLibrary(module);
            }
        }
    };

    struct RdefResource
    {
        std::string name;
        unsigned inputType = 0;
        unsigned returnType = 0;
        unsigned dimension = 0;
        unsigned numSamples = 0; // sample count or structured element stride
        unsigned bindPoint = 0;
        unsigned bindCount = 0;
        unsigned flags = 0;
        unsigned components = 0;
        std::string formatToken; // disassembler-style token derived from RDEF
        std::string dxgiFormat;  // exact or width-ambiguous DXGI format family
    };

    struct RdefInfo
    {
        bool present = false;
        bool parsed = false;
        std::string error;
        std::vector<RdefResource> resources;
    };

    struct Binding
    {
        std::string name;
        std::string type;
        std::string format;
        std::string dim;
        std::string bind;
        unsigned slot = 0;
        bool hasSlot = false;
        bool rdefMatched = false;
        std::string rdefFormat;
        std::string dxgiFormat;
        unsigned components = 0;
        unsigned loadCount = 0;
        unsigned storeCount = 0;
        unsigned atomicCount = 0;
    };

    struct TypedLoad
    {
        std::string opcode;
        std::string dest;
        int destComponents = 0;
        std::string uav;
        unsigned uavSlot = 0;
        bool hasUav = false;
        std::string bindingName;
        std::string bindingFormat;
        std::string formatClass; // baseline / additional / unknown
        std::string rdefFormat;
        std::string dxgiFormat;
    };

    struct UavAccess
    {
        std::string opcode;
        std::string uav;
        unsigned uavSlot = 0;
        bool hasUav = false;
        std::string bindingName;
        std::string bindingFormat;
        std::string bindingClass;
    };

    struct SigRow
    {
        std::string name;
        int index = 0;
        std::string mask;
        int reg = 0;
        std::string sysvalue;
        std::string format;
        std::string used;
    };

    struct BlobReport
    {
        size_t size = 0;

        bool parseOk = false;
        std::string parseError;
        std::vector<std::string> chunks;
        bool sfi0Present = false;
        UINT32 sfi0Flags = 0;
        bool checksumValid = false;
        RdefInfo rdef;
        std::vector<std::string> rdefProblems;

        bool disasmOk = false;
        std::string disasmError;
        std::string stage; // e.g. cs_5_0
        std::vector<std::string> requiredFeatures;
        std::vector<Binding> bindings;
        std::vector<std::string> cbuffers;
        std::vector<TypedLoad> loads;
        std::vector<UavAccess> stores;
        std::vector<UavAccess> atomics;
        std::vector<std::string> rtaOutputs;
        std::vector<SigRow> inputSig;
        std::vector<SigRow> outputSig;
        std::vector<SigRow> patchSig;

        std::string verdict;
        std::string reason;
        std::string family;
    };

    std::string FormatClassOfBindingFormat(const std::string& format)
    {
        // Baseline typed UAV load formats are the single-component 32-bit
        // R32_FLOAT / R32_UINT / R32_SINT (disassembled as float/uint/sint).
        if (format == "float" || format == "uint" || format == "sint")
        {
            return "baseline";
        }
        if (format.empty() || format == "NA" || format == "struct" || format == "mixed")
        {
            return "unknown";
        }
        return "additional";
    }

    unsigned RdefComponentCount(const RdefResource& resource)
    {
        // D3D_SIF_TEXTURE_COMPONENTS: bits 2..3 store component count - 1.
        return ((resource.flags >> 2) & 3u) + 1u;
    }

    std::string RdefFormatToken(const RdefResource& resource)
    {
        if (resource.inputType == 0 || resource.inputType == 1 || resource.inputType == 3)
        {
            return "NA";
        }
        if (resource.inputType == 5 || resource.inputType == 6 ||
            (resource.inputType >= 9 && resource.inputType <= 11))
        {
            return "struct";
        }
        if (resource.inputType == 7 || resource.inputType == 8)
        {
            return "byte";
        }
        const char* base = nullptr;
        switch (resource.returnType)
        {
        case 1: base = "unorm"; break;
        case 2: base = "snorm"; break;
        case 3: base = "sint"; break;
        case 4: base = "uint"; break;
        case 5: base = "float"; break;
        case 6: base = "mixed"; break;
        case 7: base = "double"; break;
        case 8: base = "continued"; break;
        default: return "NA";
        }
        if (resource.components > 1)
        {
            return FormatString("%s%u", base, resource.components);
        }
        return base;
    }

    std::string RdefDxgiFormat(const RdefResource& resource)
    {
        if (resource.inputType != 2 && resource.inputType != 4)
        {
            if (resource.inputType == 5 || resource.inputType == 6 ||
                (resource.inputType >= 9 && resource.inputType <= 11) ||
                resource.inputType == 7 || resource.inputType == 8)
            {
                return "n/a(structured/raw)";
            }
            return "n/a";
        }
        const unsigned comps = resource.components;
        if (resource.returnType == 3)
        {
            static const char* const kFormats[] = { "R32_SINT", "R32G32_SINT", "R32G32B32_SINT", "R32G32B32A32_SINT" };
            return comps >= 1 && comps <= 4 ? kFormats[comps - 1] : "unknown";
        }
        if (resource.returnType == 4)
        {
            static const char* const kFormats[] = { "R32_UINT", "R32G32_UINT", "R32G32B32_UINT", "R32G32B32A32_UINT" };
            return comps >= 1 && comps <= 4 ? kFormats[comps - 1] : "unknown";
        }
        if (resource.returnType == 5)
        {
            static const char* const kFormats[] = { "R32_FLOAT", "R32G32_FLOAT", "R32G32B32_FLOAT", "R32G32B32A32_FLOAT" };
            return comps >= 1 && comps <= 4 ? kFormats[comps - 1] : "unknown";
        }
        // RDEF stores only return type and component count for UNORM/SNORM;
        // component bit width is not encoded and must come from the UAV view.
        if (resource.returnType == 1 || resource.returnType == 2)
        {
            const char* prefix = resource.returnType == 1 ? "UNORM" : "SNORM";
            if (comps == 1) return FormatString("%s1(R8_%s|R16_%s)", prefix, prefix, prefix);
            if (comps == 2) return FormatString("%s2(R8G8_%s|R16G16_%s)", prefix, prefix, prefix);
            if (comps == 3) return FormatString("%s3(no direct DXGI format)", prefix);
            if (comps == 4) return FormatString("%s4(R8G8B8A8_%s|R16G16B16A16_%s)", prefix, prefix, prefix);
            return "unknown";
        }
        if (resource.returnType == 7)
        {
            return FormatString("DOUBLE%u(bit width not encoded)", comps);
        }
        return FormatString("returnType%u", resource.returnType);
    }

    bool ParseRdef(const BYTE* data, size_t size, RdefInfo& info)
    {
        info = RdefInfo();
        std::vector<dxbc::Chunk> chunks;
        std::string chunkError;
        if (!dxbc::ParseChunks(data, size, chunks, chunkError))
        {
            info.error = chunkError;
            return false;
        }
        const dxbc::Chunk* rdef = nullptr;
        for (const dxbc::Chunk& chunk : chunks)
        {
            if (strcmp(chunk.fourcc, "RDEF") == 0)
            {
                rdef = &chunk;
                break;
            }
        }
        if (rdef == nullptr)
        {
            return true;
        }
        info.present = true;
        if (rdef->size < 28)
        {
            info.error = "RDEF payload smaller than 28-byte header";
            return false;
        }
        const BYTE* payload = data + rdef->offset + 8;
        const size_t payloadSize = static_cast<size_t>(rdef->size);
        auto readU32 = [payload, payloadSize](size_t offset, unsigned* value) -> bool
        {
            if (offset > payloadSize || payloadSize - offset < 4)
            {
                return false;
            }
            UINT32 raw = 0;
            memcpy(&raw, payload + offset, 4);
            *value = static_cast<unsigned>(raw);
            return true;
        };
        unsigned cbCount = 0;
        unsigned cbOffset = 0;
        unsigned resCount = 0;
        unsigned resOffset = 0;
        (void)cbCount;
        (void)cbOffset;
        if (!readU32(8, &resCount) || !readU32(12, &resOffset))
        {
            info.error = "RDEF resource table header truncated";
            return false;
        }
        if (resCount > 4096)
        {
            info.error = FormatString("RDEF resource count %u exceeds limit", resCount);
            return false;
        }
        if (resOffset > payloadSize || resCount > (payloadSize - resOffset) / 32)
        {
            info.error = "RDEF resource table out of bounds";
            return false;
        }
        for (unsigned i = 0; i < resCount; ++i)
        {
            const size_t base = static_cast<size_t>(resOffset) + static_cast<size_t>(i) * 32;
            RdefResource resource;
            unsigned nameOffset = 0;
            if (!readU32(base + 0, &nameOffset) ||
                !readU32(base + 4, &resource.inputType) ||
                !readU32(base + 8, &resource.returnType) ||
                !readU32(base + 12, &resource.dimension) ||
                !readU32(base + 16, &resource.numSamples) ||
                !readU32(base + 20, &resource.bindPoint) ||
                !readU32(base + 24, &resource.bindCount) ||
                !readU32(base + 28, &resource.flags))
            {
                info.error = "RDEF resource record truncated";
                return false;
            }
            if (nameOffset >= payloadSize)
            {
                info.error = "RDEF resource name offset out of bounds";
                return false;
            }
            const void* terminator = memchr(payload + nameOffset, '\0', payloadSize - nameOffset);
            if (terminator == nullptr)
            {
                info.error = "RDEF resource name is not null-terminated";
                return false;
            }
            resource.name = reinterpret_cast<const char*>(payload + nameOffset);
            resource.components = RdefComponentCount(resource);
            resource.formatToken = RdefFormatToken(resource);
            resource.dxgiFormat = RdefDxgiFormat(resource);
            info.resources.push_back(resource);
        }
        info.parsed = true;
        return true;
    }

    bool ParseRegSlot(const std::string& text, unsigned* slot)
    {
        if (text.size() < 2 || (text[0] != 'u' && text[0] != 'U'))
        {
            return false;
        }
        unsigned value = 0;
        size_t i = 1;
        for (; i < text.size(); ++i)
        {
            if (!isdigit(static_cast<unsigned char>(text[i])))
            {
                break;
            }
            value = value * 10u + static_cast<unsigned>(text[i] - '0');
        }
        if (i == 1)
        {
            return false;
        }
        if (i < text.size() && text[i] != '.' && text[i] != '[' && text[i] != ' ')
        {
            return false;
        }
        *slot = value;
        return true;
    }

    bool ParseBindSlot(const std::string& bind, unsigned* slot)
    {
        size_t i = 0;
        while (i < bind.size() && isalpha(static_cast<unsigned char>(bind[i])))
        {
            ++i;
        }
        if (i == bind.size())
        {
            return false;
        }
        unsigned value = 0;
        for (; i < bind.size(); ++i)
        {
            if (!isdigit(static_cast<unsigned char>(bind[i])))
            {
                return false;
            }
            value = value * 10u + static_cast<unsigned>(bind[i] - '0');
        }
        *slot = value;
        return true;
    }

    bool SplitOperands(const std::string& text, size_t opcodeEnd, std::vector<std::string>& operands)
    {
        operands.clear();
        std::string current;
        int depth = 0;
        for (size_t i = opcodeEnd; i < text.size(); ++i)
        {
            const char c = text[i];
            if (c == '(')
            {
                ++depth;
            }
            else if (c == ')')
            {
                --depth;
            }
            if (c == ',' && depth == 0)
            {
                const std::string operand = Trim(current);
                if (!operand.empty())
                {
                    operands.push_back(operand);
                }
                current.clear();
            }
            else if (c != ' ' && c != '\t' && c != '\r')
            {
                current.push_back(c);
            }
        }
        const std::string last = Trim(current);
        if (!last.empty())
        {
            operands.push_back(last);
        }
        return !operands.empty();
    }

    bool ParseUavAccess(const std::string& text, bool firstOperand, UavAccess* access)
    {
        size_t opcodeEnd = 0;
        while (opcodeEnd < text.size() && text[opcodeEnd] != ' ' && text[opcodeEnd] != '\t')
        {
            ++opcodeEnd;
        }
        UavAccess parsed;
        parsed.opcode = text.substr(0, opcodeEnd);
        std::vector<std::string> operands;
        if (!SplitOperands(text, opcodeEnd, operands))
        {
            return false;
        }
        if (firstOperand)
        {
            if (!ParseRegSlot(operands[0], &parsed.uavSlot))
            {
                return false;
            }
            parsed.hasUav = true;
        }
        else
        {
            for (const std::string& operand : operands)
            {
                if (ParseRegSlot(operand, &parsed.uavSlot))
                {
                    parsed.hasUav = true;
                    break;
                }
            }
            if (!parsed.hasUav)
            {
                return false;
            }
        }
        parsed.uav = FormatString("u%u", parsed.uavSlot);
        *access = parsed;
        return true;
    }

    void MatchRdef(BlobReport& report)
    {
        if (!report.rdef.present || !report.rdef.parsed)
        {
            return;
        }
        for (Binding& binding : report.bindings)
        {
            const RdefResource* found = nullptr;
            for (const RdefResource& resource : report.rdef.resources)
            {
                if (resource.name == binding.name &&
                    (!binding.hasSlot || resource.bindPoint == binding.slot))
                {
                    found = &resource;
                    break;
                }
            }
            if (found == nullptr)
            {
                report.rdefProblems.push_back(FormatString(
                    "binding %s (%s %s) not found in RDEF", binding.name.c_str(),
                    binding.type.c_str(), binding.bind.c_str()));
                continue;
            }
            binding.rdefMatched = true;
            binding.rdefFormat = found->formatToken;
            binding.dxgiFormat = found->dxgiFormat;
            binding.components = found->components;
            if (binding.format != found->formatToken)
            {
                report.rdefProblems.push_back(FormatString(
                    "binding %s (%s %s): disassembler format=%s but RDEF format=%s",
                    binding.name.c_str(), binding.type.c_str(), binding.bind.c_str(),
                    binding.format.c_str(), found->formatToken.c_str()));
            }
        }
    }

    size_t ParseBindingsTable(const std::vector<std::string>& lines, size_t start,
        std::vector<Binding>& bindings, std::vector<std::string>& cbuffers)
    {
        bool seenHeader = false;
        size_t line = start + 1;
        for (; line < lines.size(); ++line)
        {
            const std::string trimmed = Trim(lines[line]);
            if (!StartsWith(trimmed, "//"))
            {
                break;
            }
            const std::string content = Trim(trimmed.substr(2));
            if (content.empty())
            {
                if (seenHeader)
                {
                    break;
                }
                continue;
            }
            if (content[0] == '-')
            {
                seenHeader = true;
                continue;
            }
            if (StartsWith(content, "Name"))
            {
                seenHeader = true;
                continue;
            }
            if (!seenHeader)
            {
                continue;
            }
            const std::vector<std::string> tokens = SplitWhitespace(content);
            if (tokens.size() < 6)
            {
                continue;
            }
            Binding binding;
            binding.name = tokens[0];
            binding.type = tokens[1];
            binding.format = tokens[2];
            binding.dim = tokens[3];
            binding.bind = tokens[4];
            unsigned slot = 0;
            if (ParseBindSlot(binding.bind, &slot))
            {
                binding.hasSlot = true;
                binding.slot = slot;
            }
            bindings.push_back(binding);
            if (binding.type == "cbuffer")
            {
                cbuffers.push_back(binding.name);
            }
        }
        return line > start ? line - 1 : start;
    }

    bool ParseSigRow(const std::string& content, SigRow* row)
    {
        const std::vector<std::string> tokens = SplitWhitespace(content);
        if (tokens.size() < 6)
        {
            return false;
        }
        SigRow parsed;
        parsed.name = tokens[0];
        if (parsed.name == "Name" || parsed.name[0] == '-')
        {
            return false;
        }
        if (!ParseIntStrict(tokens[1], &parsed.index) || !ParseIntStrict(tokens[3], &parsed.reg))
        {
            return false;
        }
        parsed.mask = tokens[2];
        parsed.sysvalue = tokens[4];
        parsed.format = tokens[5];
        parsed.used = tokens.size() > 6 ? tokens[6] : std::string();
        *row = parsed;
        return true;
    }

    size_t ParseSignatureTable(const std::vector<std::string>& lines, size_t start,
        std::vector<SigRow>& rows)
    {
        bool seenHeader = false;
        size_t line = start + 1;
        for (; line < lines.size(); ++line)
        {
            const std::string trimmed = Trim(lines[line]);
            if (!StartsWith(trimmed, "//"))
            {
                break;
            }
            const std::string content = Trim(trimmed.substr(2));
            if (content.empty())
            {
                if (seenHeader)
                {
                    break;
                }
                continue;
            }
            if (StartsWith(content, "Name"))
            {
                seenHeader = true;
                continue;
            }
            if (content[0] == '-')
            {
                continue;
            }
            if (!seenHeader)
            {
                continue;
            }
            SigRow row;
            if (ParseSigRow(content, &row))
            {
                rows.push_back(row);
            }
        }
        return line > start ? line - 1 : start;
    }

    bool IsStageLine(const std::string& text)
    {
        if (text.size() < 6 || text[2] != '_')
        {
            return false;
        }
        const std::string prefix = text.substr(0, 2);
        if (prefix != "vs" && prefix != "ps" && prefix != "gs" &&
            prefix != "hs" && prefix != "ds" && prefix != "cs")
        {
            return false;
        }
        for (size_t i = 3; i < text.size(); ++i)
        {
            if (!isdigit(static_cast<unsigned char>(text[i])) && text[i] != '_')
            {
                return false;
            }
        }
        return true;
    }

    bool ParseTypedLoad(const std::string& text, TypedLoad* load)
    {
        if (!StartsWith(text, "ld_uav_typed"))
        {
            return false;
        }
        size_t opcodeEnd = 0;
        while (opcodeEnd < text.size() && text[opcodeEnd] != ' ' && text[opcodeEnd] != '\t')
        {
            ++opcodeEnd;
        }
        TypedLoad parsed;
        parsed.opcode = text.substr(0, opcodeEnd);
        std::vector<std::string> operands;
        std::string current;
        int depth = 0;
        for (size_t i = opcodeEnd; i < text.size(); ++i)
        {
            const char c = text[i];
            if (c == '(')
            {
                ++depth;
            }
            else if (c == ')')
            {
                --depth;
            }
            if (c == ',' && depth == 0)
            {
                const std::string operand = Trim(current);
                if (!operand.empty())
                {
                    operands.push_back(operand);
                }
                current.clear();
            }
            else if (c != ' ' && c != '\t' && c != '\r')
            {
                current.push_back(c);
            }
        }
        const std::string last = Trim(current);
        if (!last.empty())
        {
            operands.push_back(last);
        }
        if (operands.size() < 2)
        {
            return false;
        }
        parsed.dest = operands[0];
        const size_t destDot = parsed.dest.find('.');
        if (destDot != std::string::npos)
        {
            const std::string swizzle = parsed.dest.substr(destDot + 1);
            for (const char c : std::string("xyzw"))
            {
                if (swizzle.find(c) != std::string::npos)
                {
                    ++parsed.destComponents;
                }
            }
        }
        const std::string resource = operands.back();
        const size_t resourceDot = resource.find('.');
        const std::string resourceRegister = resourceDot == std::string::npos
            ? resource : resource.substr(0, resourceDot);
        if (resourceRegister.size() > 1 && (resourceRegister[0] == 'u' || resourceRegister[0] == 'U'))
        {
            unsigned slot = 0;
            bool digits = true;
            for (size_t i = 1; i < resourceRegister.size(); ++i)
            {
                if (!isdigit(static_cast<unsigned char>(resourceRegister[i])))
                {
                    digits = false;
                    break;
                }
                slot = slot * 10u + static_cast<unsigned>(resourceRegister[i] - '0');
            }
            if (digits)
            {
                parsed.hasUav = true;
                parsed.uavSlot = slot;
                parsed.uav = resourceRegister;
            }
        }
        *load = parsed;
        return true;
    }

    void ParseDisassembly(const std::string& text, BlobReport& report)
    {
        std::vector<std::string> lines;
        size_t start = 0;
        for (size_t i = 0; i <= text.size(); ++i)
        {
            if (i == text.size() || text[i] == '\n')
            {
                std::string line = text.substr(start, i - start);
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                lines.push_back(line);
                start = i + 1;
            }
        }

        for (size_t i = 0; i < lines.size(); ++i)
        {
            const std::string trimmed = Trim(lines[i]);
            if (trimmed.empty())
            {
                continue;
            }
            if (StartsWith(trimmed, "//"))
            {
                if (trimmed == "// Note: shader requires additional functionality:")
                {
                    for (size_t j = i + 1; j < lines.size(); ++j)
                    {
                        const std::string noteLine = Trim(lines[j]);
                        if (!StartsWith(noteLine, "//"))
                        {
                            break;
                        }
                        const std::string content = Trim(noteLine.substr(2));
                        if (content.empty() || content.back() == ':')
                        {
                            break;
                        }
                        report.requiredFeatures.push_back(content);
                    }
                }
                else if (trimmed == "// Resource Bindings:")
                {
                    i = ParseBindingsTable(lines, i, report.bindings, report.cbuffers);
                }
                else if (trimmed == "// Input signature:")
                {
                    i = ParseSignatureTable(lines, i, report.inputSig);
                }
                else if (trimmed == "// Output signature:")
                {
                    i = ParseSignatureTable(lines, i, report.outputSig);
                }
                else if (trimmed == "// Patch Constant signature:")
                {
                    i = ParseSignatureTable(lines, i, report.patchSig);
                }
                continue;
            }

            if (report.stage.empty() && IsStageLine(trimmed))
            {
                report.stage = trimmed;
                continue;
            }
            if (StartsWith(trimmed, "ld_uav_typed"))
            {
                TypedLoad load;
                if (ParseTypedLoad(trimmed, &load))
                {
                    report.loads.push_back(load);
                }
                continue;
            }
            if (StartsWith(trimmed, "store_uav_typed"))
            {
                UavAccess store;
                if (ParseUavAccess(trimmed, true, &store))
                {
                    report.stores.push_back(store);
                }
                continue;
            }
            if (StartsWith(trimmed, "atomic_") || StartsWith(trimmed, "imm_atomic_"))
            {
                UavAccess atomic;
                if (ParseUavAccess(trimmed, false, &atomic))
                {
                    report.atomics.push_back(atomic);
                }
                continue;
            }
            if (StartsWith(trimmed, "dcl_output_siv") &&
                (Contains(trimmed, "rendertarget_array_index") || Contains(trimmed, "viewport_array_index")))
            {
                const char* kind = Contains(trimmed, "rendertarget_array_index")
                    ? "rendertarget_array_index" : "viewport_array_index";
                if (std::find(report.rtaOutputs.begin(), report.rtaOutputs.end(), kind) == report.rtaOutputs.end())
                {
                    report.rtaOutputs.push_back(kind);
                }
            }
        }

        MatchRdef(report);

        for (TypedLoad& load : report.loads)
        {
            Binding* found = nullptr;
            if (load.hasUav)
            {
                for (Binding& binding : report.bindings)
                {
                    if (binding.hasSlot && binding.slot == load.uavSlot && binding.type == "UAV")
                    {
                        found = &binding;
                        break;
                    }
                }
            }
            if (found != nullptr)
            {
                load.bindingName = found->name;
                load.bindingFormat = found->format;
                load.formatClass = FormatClassOfBindingFormat(found->format);
                load.rdefFormat = found->rdefFormat;
                load.dxgiFormat = found->dxgiFormat;
                ++found->loadCount;
            }
            else
            {
                load.bindingName = "(unbound)";
                load.bindingFormat = "unknown";
                load.formatClass = "unknown";
            }
        }
        for (UavAccess& store : report.stores)
        {
            Binding* found = nullptr;
            for (Binding& binding : report.bindings)
            {
                if (binding.hasSlot && binding.slot == store.uavSlot && binding.type == "UAV")
                {
                    found = &binding;
                    break;
                }
            }
            if (found != nullptr)
            {
                store.bindingName = found->name;
                store.bindingFormat = found->format;
                store.bindingClass = FormatClassOfBindingFormat(found->format);
                ++found->storeCount;
            }
            else
            {
                store.bindingName = "(unbound)";
                store.bindingFormat = "unknown";
                store.bindingClass = "unknown";
            }
        }
        for (UavAccess& atomic : report.atomics)
        {
            Binding* found = nullptr;
            for (Binding& binding : report.bindings)
            {
                if (binding.hasSlot && binding.slot == atomic.uavSlot && binding.type == "UAV")
                {
                    found = &binding;
                    break;
                }
            }
            if (found != nullptr)
            {
                atomic.bindingName = found->name;
                atomic.bindingFormat = found->format;
                atomic.bindingClass = FormatClassOfBindingFormat(found->format);
                ++found->atomicCount;
            }
            else
            {
                atomic.bindingName = "(unbound)";
                atomic.bindingFormat = "unknown";
                atomic.bindingClass = "unknown";
            }
        }
    }

    bool AnalyzeBlob(const std::vector<BYTE>& bytes, BlobReport& report, Disassembler& disassembler)
    {
        report.size = bytes.size();
        std::vector<dxbc::Chunk> chunks;
        std::string chunkError;
        report.parseOk = dxbc::ParseChunks(bytes.data(), bytes.size(), chunks, chunkError);
        if (!report.parseOk)
        {
            report.parseError = chunkError;
            return true;
        }
        for (const dxbc::Chunk& chunk : chunks)
        {
            report.chunks.push_back(chunk.fourcc);
        }
        const dxbc::Sfi0Info sfi0 = dxbc::ReadSfi0Info(bytes.data(), bytes.size());
        report.sfi0Present = sfi0.present;
        report.sfi0Flags = sfi0.present ? sfi0.flags : 0u;
        report.checksumValid = sfi0.checksumValid;
        ParseRdef(bytes.data(), bytes.size(), report.rdef);

        ID3DBlob* blob = nullptr;
        const HRESULT hr = disassembler.disassemble(bytes.data(), bytes.size(), 0, nullptr, &blob);
        if (FAILED(hr) || blob == nullptr)
        {
            report.disasmOk = false;
            report.disasmError = FormatString("D3DDisassemble failed hr=0x%08X", static_cast<unsigned>(hr));
            if (blob != nullptr)
            {
                blob->Release();
            }
            return true;
        }
        const char* data = static_cast<const char*>(blob->GetBufferPointer());
        const SIZE_T length = blob->GetBufferSize();
        const std::string text = (data != nullptr && length > 0)
            ? std::string(data, static_cast<size_t>(length)) : std::string();
        blob->Release();
        report.disasmOk = true;
        ParseDisassembly(text, report);
        return true;
    }

    bool HasFeatureNote(const BlobReport& report, const char* note)
    {
        return std::find(report.requiredFeatures.begin(), report.requiredFeatures.end(), note) !=
            report.requiredFeatures.end();
    }

    std::vector<std::string> CrossCheckSfi0Notes(const BlobReport& report)
    {
        std::vector<std::string> problems;
        for (const FeatureNote& feature : kFeatureNotes)
        {
            const bool note = HasFeatureNote(report, feature.note);
            const bool bit = (report.sfi0Flags & feature.bit) != 0;
            if (note && !bit)
            {
                problems.push_back(FormatString(
                    "disassembly note \"%s\" but SFI0 bit 0x%X is clear", feature.note, feature.bit));
            }
            else if (!note && bit)
            {
                problems.push_back(FormatString(
                    "SFI0 bit 0x%X set but disassembly note \"%s\" is absent", feature.bit, feature.note));
            }
        }
        const UINT32 unknownBits = report.sfi0Flags & ~kSfi0KnownMask;
        if (unknownBits != 0)
        {
            problems.push_back(FormatString("unknown SFI0 bits 0x%X", unknownBits));
        }
        return problems;
    }

    std::string Sfi0BitLabels(UINT32 flags)
    {
        std::vector<std::string> labels;
        for (const FeatureNote& feature : kFeatureNotes)
        {
            if ((flags & feature.bit) != 0)
            {
                labels.push_back(FormatString("%s(0x%X)", feature.label, feature.bit));
            }
        }
        return labels.empty() ? "none" : JoinStrings(labels, ",");
    }

    std::string ClassifyFamily(const BlobReport& report)
    {
        std::string haystack;
        for (const std::string& cbuffer : report.cbuffers)
        {
            haystack += cbuffer;
            haystack += ';';
        }
        for (const Binding& binding : report.bindings)
        {
            haystack += binding.name;
            haystack += ';';
        }
        for (const SigRow& row : report.inputSig)
        {
            haystack += row.name;
            haystack += ';';
        }
        if (Contains(haystack, "TriSortBitonic") || Contains(haystack, "g_PreSortOutput"))
        {
            return "vfx-bitonic-sort";
        }
        if (Contains(haystack, "g_VFXInstanceArgsOutput") || Contains(haystack, "g_VFXIndexPairsOutput"))
        {
            return "vfx-index-pair-sort";
        }
        if (Contains(haystack, "g_SkinFuzz"))
        {
            return "skin-fuzz";
        }
        if (Contains(haystack, "g_TerrainClip") || Contains(haystack, "TerrainClipMapCB"))
        {
            return "terrain-clipmap-splat";
        }
        if (Contains(haystack, "g_TerrainPaint") || Contains(haystack, "TerrainPaintCB"))
        {
            return "terrain-paint";
        }
        if (Contains(haystack, "g_TerrainProcedural") || Contains(haystack, "TerrainHeightCBuffer") ||
            Contains(haystack, "TerrainScatterCBuffer") || Contains(haystack, "TerrainSelectionCB"))
        {
            return "terrain-procedural";
        }
        if (Contains(haystack, "g_ConeTrace") || Contains(haystack, "VoxelConeTrace"))
        {
            return "voxel-cone-trace";
        }
        if (Contains(haystack, "VolumetricClouds") || Contains(haystack, "g_DstTexture2D"))
        {
            return "volumetric-clouds";
        }
        if (Contains(haystack, "g_CompressBC"))
        {
            return "bc-compress";
        }
        if (Contains(haystack, "CopyTex2D"))
        {
            return "texture-copy";
        }
        if (Contains(haystack, "spdGlobalAtomic") || Contains(haystack, "spdConstants"))
        {
            return "spd-downsample";
        }
        if (Contains(haystack, "WaterRing") || Contains(haystack, "MultiWaterRing") ||
            Contains(haystack, "SV_RenderTargetArrayIndex"))
        {
            return "water-tessellation";
        }
        return "other";
    }

    void EvaluateVerdict(BlobReport& report)
    {
        std::vector<std::string> additionalFormats;
        bool anyAdditional = false;
        bool anyUnknown = false;
        for (const TypedLoad& load : report.loads)
        {
            if (load.formatClass == "additional")
            {
                anyAdditional = true;
                if (std::find(additionalFormats.begin(), additionalFormats.end(), load.bindingFormat) ==
                    additionalFormats.end())
                {
                    additionalFormats.push_back(load.bindingFormat);
                }
            }
            else if (load.formatClass == "unknown")
            {
                anyUnknown = true;
            }
        }
        const bool needsTyped = anyAdditional;
        const bool needsRta = !report.rtaOutputs.empty();
        const bool hasTyped = (report.sfi0Flags & kSfi0TypedUavAdditionalFormats) != 0;
        const bool hasRta = (report.sfi0Flags & kSfi0ViewportAndRtArrayIndex) != 0;

        std::vector<std::string> required;
        std::vector<std::string> missing;
        std::vector<std::string> over;
        if (needsTyped)
        {
            required.push_back(FormatString(
                "sfi0 0x800 required by non-baseline typed UAV load (formats: %s)",
                JoinStrings(additionalFormats, ",").c_str()));
            if (!hasTyped)
            {
                missing.push_back("sfi0 0x800 (non-baseline typed UAV load)");
            }
        }
        if (needsRta)
        {
            required.push_back("sfi0 0x2000 required by SV_RenderTargetArrayIndex/SV_ViewportArrayIndex output");
            if (!hasRta)
            {
                missing.push_back("sfi0 0x2000 (RTA/viewport output)");
            }
        }
        if (!needsTyped && hasTyped)
        {
            over.push_back("sfi0 0x800 set without a non-baseline typed UAV load");
        }
        if (!needsRta && hasRta)
        {
            over.push_back("sfi0 0x2000 set without an RTA/viewport output");
        }

        if (!missing.empty())
        {
            report.verdict = "missing-flag";
            report.reason = "requires " + JoinStrings(missing, "; ") + " but flag is absent";
        }
        else if (!over.empty())
        {
            report.verdict = "over-marked";
            report.reason = JoinStrings(over, "; ");
        }
        else if (!required.empty())
        {
            report.verdict = "genuine";
            report.reason = JoinStrings(required, "; ");
        }
        else if (anyUnknown)
        {
            report.verdict = "unknown";
            report.reason = "typed UAV load targets an unresolved binding/format";
        }
        else
        {
            report.verdict = "not-applicable";
            report.reason = "no non-baseline typed UAV load and no RTA/viewport output";
        }
    }

    std::string StageFromModel(const std::string& model)
    {
        if (model.size() < 2)
        {
            return std::string();
        }
        std::string stage = model.substr(0, 2);
        for (char& c : stage)
        {
            c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
        }
        return stage;
    }

    struct ManifestStageRef
    {
        int shapeId = 0;
        std::string stage;
        std::string api;
        unsigned long long calls = 0;
        unsigned long long retries = 0;
        bool hasSfi0 = false;
        unsigned long long sfi0 = 0;
        bool hasBytes = false;
        unsigned long long bytes = 0;
    };

    struct BlobEntry
    {
        std::string displayPath;
        std::string resolvePath;
        std::vector<ManifestStageRef> refs;
        BlobReport report;
    };

    struct ShapeStageRef
    {
        std::string stage;
        int blobIndex = -1;
    };

    struct ShapeInfo
    {
        int shapeId = 0;
        std::string api;
        unsigned long long calls = 0;
        unsigned long long retries = 0;
        std::string stages;
        std::vector<ShapeStageRef> stageRefs;
    };

    bool LoadManifest(const std::string& manifestPath, const std::string& dumpDirOverride,
        std::vector<BlobEntry>& entries, std::vector<ShapeInfo>& shapes,
        std::map<std::string, int>& blobIndexByFile, std::string& error)
    {
        std::vector<BYTE> bytes;
        if (!ReadAllBytes(manifestPath, bytes, error))
        {
            return false;
        }
        const std::string text(bytes.begin(), bytes.end());
        JsonParser parser(text);
        JsonValue root;
        std::string jsonError;
        if (!parser.Parse(root, jsonError))
        {
            error = "manifest JSON parse failed: " + jsonError;
            return false;
        }
        const JsonValue* failed = root.Find("failed_pso");
        if (failed == nullptr || failed->kind != JsonValue::Kind::Array)
        {
            error = "manifest has no failed_pso array";
            return false;
        }
        const std::string dumpDirectory = dumpDirOverride.empty()
            ? DirNameOf(manifestPath) : dumpDirOverride;
        for (const JsonValue& shapeValue : failed->arrayValue)
        {
            if (shapeValue.kind != JsonValue::Kind::Object)
            {
                error = "failed_pso entry is not an object";
                return false;
            }
            ShapeInfo shape;
            unsigned long long number = 0;
            if (!JsonUIntField(&shapeValue, "shape_id", 0x7FFFFFFFULL, &number))
            {
                error = "failed_pso entry missing shape_id";
                return false;
            }
            shape.shapeId = static_cast<int>(number);
            JsonStringField(&shapeValue, "api", &shape.api);
            JsonUIntField(&shapeValue, "calls", 0xFFFFFFFFULL, &shape.calls);
            JsonUIntField(&shapeValue, "retries", 0xFFFFFFFFULL, &shape.retries);
            const JsonValue* stagesField = shapeValue.Find("shader_stages");
            if (stagesField == nullptr || stagesField->kind != JsonValue::Kind::Array)
            {
                error = "shape missing shader_stages array";
                return false;
            }
            for (const JsonValue& stageValue : stagesField->arrayValue)
            {
                std::string stage;
                std::string file;
                if (stageValue.kind != JsonValue::Kind::Object ||
                    !JsonStringField(&stageValue, "stage", &stage) ||
                    !JsonStringField(&stageValue, "file", &file) || file.empty())
                {
                    error = "shader_stages entry missing stage/file";
                    return false;
                }
                int blobIndex = -1;
                const auto existing = blobIndexByFile.find(file);
                if (existing == blobIndexByFile.end())
                {
                    blobIndex = static_cast<int>(entries.size());
                    blobIndexByFile[file] = blobIndex;
                    BlobEntry entry;
                    entry.displayPath = file;
                    entry.resolvePath = JoinPath(dumpDirectory, file);
                    entries.push_back(entry);
                }
                else
                {
                    blobIndex = existing->second;
                }
                ManifestStageRef ref;
                ref.shapeId = shape.shapeId;
                ref.stage = stage;
                ref.api = shape.api;
                ref.calls = shape.calls;
                ref.retries = shape.retries;
                const JsonValue* sfi0Value = stageValue.Find("sfi0_flags");
                if (sfi0Value != nullptr && sfi0Value->kind != JsonValue::Kind::Null)
                {
                    unsigned long long parsed = 0;
                    if (JsonHex(sfi0Value, &parsed))
                    {
                        ref.hasSfi0 = true;
                        ref.sfi0 = parsed;
                    }
                }
                unsigned long long stageBytes = 0;
                if (JsonUIntField(&stageValue, "bytes", 0xFFFFFFFFULL, &stageBytes))
                {
                    ref.hasBytes = true;
                    ref.bytes = stageBytes;
                }
                entries[blobIndex].refs.push_back(ref);
                ShapeStageRef stageRef;
                stageRef.stage = stage;
                stageRef.blobIndex = blobIndex;
                shape.stageRefs.push_back(stageRef);
            }
            JsonStringField(&shapeValue, "stages", &shape.stages);
            if (shape.stages.empty())
            {
                std::vector<std::string> names;
                for (const ShapeStageRef& stageRef : shape.stageRefs)
                {
                    names.push_back(stageRef.stage);
                }
                shape.stages = JoinStrings(names, "|");
            }
            shapes.push_back(shape);
        }
        return true;
    }

    void AppendSigRows(std::string& output, const char* label, const std::vector<SigRow>& rows)
    {
        if (rows.empty())
        {
            output += FormatString("  %s: none\n", label);
            return;
        }
        for (const SigRow& row : rows)
        {
            output += FormatString("  %s: %s[%d] mask=%s reg=%d sys=%s format=%s used=%s\n",
                label, row.name.c_str(), row.index, row.mask.c_str(), row.reg,
                row.sysvalue.c_str(), row.format.c_str(),
                row.used.empty() ? "-" : row.used.c_str());
        }
    }

    std::string PrintBlob(const BlobEntry& entry, int index)
    {
        std::string output;
        const BlobReport& report = entry.report;
        output += FormatString("blob[%d]: %s\n", index, entry.displayPath.c_str());
        output += FormatString("  size: %llu chunks: %s\n",
            static_cast<unsigned long long>(report.size),
            report.chunks.empty() ? "none" : JoinStrings(report.chunks, ",").c_str());
        if (!report.parseOk)
        {
            output += FormatString("  checksum: invalid (%s)\n", report.parseError.c_str());
            return output;
        }
        output += FormatString("  checksum: %s\n", report.checksumValid ? "valid" : "INVALID");
        output += FormatString("  stage: %s\n",
            report.disasmOk && !report.stage.empty() ? report.stage.c_str() : "unknown");
        if (!report.disasmOk)
        {
            output += FormatString("  disassembly_error: %s\n", report.disasmError.c_str());
        }
        else
        {
            if (report.sfi0Present)
            {
                const UINT32 unknownBits = report.sfi0Flags & ~kSfi0KnownMask;
                output += FormatString("  sfi0: flags=0x%08X bits=%s",
                    static_cast<unsigned>(report.sfi0Flags), Sfi0BitLabels(report.sfi0Flags).c_str());
                if (unknownBits != 0)
                {
                    output += FormatString(" unknown_bits=0x%X", static_cast<unsigned>(unknownBits));
                }
                output += "\n";
            }
            else
            {
                output += "  sfi0: absent flags=0x00000000\n";
            }
            output += FormatString("  notes: %s\n",
                report.requiredFeatures.empty() ? "none" : JoinStrings(report.requiredFeatures, "; ").c_str());
            if (report.rdef.present)
            {
                output += FormatString("  rdef: resources=%d parsed=%s\n",
                    static_cast<int>(report.rdef.resources.size()),
                    report.rdef.parsed ? "yes" : "NO");
            }
            else
            {
                output += "  rdef: absent\n";
            }

            std::vector<std::string> shapeTexts;
            for (const ManifestStageRef& ref : entry.refs)
            {
                shapeTexts.push_back(FormatString("%d(%s,calls=%llu,retries=%llu)", ref.shapeId,
                    ref.stage.c_str(), ref.calls, ref.retries));
            }
            if (!shapeTexts.empty())
            {
                output += FormatString("  shapes: %s\n", JoinStrings(shapeTexts, ", ").c_str());
            }
            output += FormatString("  family: %s\n", report.family.c_str());
            output += FormatString("  cbuffers: %s\n",
                report.cbuffers.empty() ? "none" : JoinStrings(report.cbuffers, ", ").c_str());

            std::vector<std::string> uavTexts;
            for (const Binding& binding : report.bindings)
            {
                if (binding.type == "UAV")
                {
                    const std::string bindingClass = (binding.format == "struct" || binding.format == "mixed")
                        ? std::string("structured") : FormatClassOfBindingFormat(binding.format);
                    uavTexts.push_back(FormatString(
                        "%s=%s(format=%s,dim=%s,class=%s,rdef=%s,dxgi=%s,loads=%u,stores=%u,atomics=%u)",
                        binding.bind.c_str(), binding.name.c_str(), binding.format.c_str(),
                        binding.dim.c_str(), bindingClass.c_str(),
                        binding.rdefMatched ? binding.rdefFormat.c_str() : "?",
                        binding.rdefMatched ? binding.dxgiFormat.c_str() : "?",
                        binding.loadCount, binding.storeCount, binding.atomicCount));
                }
            }
            output += FormatString("  uavs: %s\n",
                uavTexts.empty() ? "none" : JoinStrings(uavTexts, ", ").c_str());

            output += FormatString("  typed_loads: %d\n", static_cast<int>(report.loads.size()));
            for (const TypedLoad& load : report.loads)
            {
                output += FormatString(
                    "    %s dest=%s comps=%d uav=%s(%s format=%s) class=%s rdef=%s dxgi=%s\n",
                    load.opcode.c_str(), load.dest.c_str(), load.destComponents,
                    load.uav.empty() ? "?" : load.uav.c_str(),
                    load.bindingName.c_str(), load.bindingFormat.c_str(),
                    load.formatClass.c_str(),
                    load.rdefFormat.empty() ? "?" : load.rdefFormat.c_str(),
                    load.dxgiFormat.empty() ? "?" : load.dxgiFormat.c_str());
            }
            output += FormatString("  typed_stores: %d\n", static_cast<int>(report.stores.size()));
            output += FormatString("  uav_atomics: %d\n", static_cast<int>(report.atomics.size()));
            for (const UavAccess& atomic : report.atomics)
            {
                output += FormatString("    %s uav=%s(%s format=%s class=%s)\n",
                    atomic.opcode.c_str(), atomic.uav.c_str(), atomic.bindingName.c_str(),
                    atomic.bindingFormat.c_str(), atomic.bindingClass.c_str());
            }
            if (!report.rtaOutputs.empty())
            {
                output += FormatString("  rta_outputs: %s\n", JoinStrings(report.rtaOutputs, ", ").c_str());
            }
            output += FormatString("  verdict: %s (%s)\n", report.verdict.c_str(), report.reason.c_str());

            if (report.stage.compare(0, 2, "cs") != 0)
            {
                AppendSigRows(output, "input_sig", report.inputSig);
                AppendSigRows(output, "output_sig", report.outputSig);
                if (!report.patchSig.empty())
                {
                    AppendSigRows(output, "patch_sig", report.patchSig);
                }
            }
        }
        return output;
    }

    const BlobReport* FindStageReport(const ShapeInfo& shape, const char* stage,
        const std::vector<BlobEntry>& entries)
    {
        for (const ShapeStageRef& ref : shape.stageRefs)
        {
            if (ref.stage == stage && ref.blobIndex >= 0 &&
                ref.blobIndex < static_cast<int>(entries.size()))
            {
                return &entries[static_cast<size_t>(ref.blobIndex)].report;
            }
        }
        return nullptr;
    }

    struct LinkageSummary
    {
        bool available = false;
        int rows = 0;
        int mismatched = 0;
        std::vector<std::string> details;
    };

    LinkageSummary CompareLinkage(const BlobReport& upstream, const BlobReport& downstream)
    {
        LinkageSummary summary;
        if (!upstream.disasmOk || !downstream.disasmOk)
        {
            return summary;
        }
        summary.available = true;
        for (const SigRow& in : downstream.inputSig)
        {
            ++summary.rows;
            const SigRow* matched = nullptr;
            for (const SigRow& candidate : upstream.outputSig)
            {
                if (candidate.name == in.name && candidate.index == in.index)
                {
                    matched = &candidate;
                    break;
                }
            }
            std::string problem;
            if (matched == nullptr)
            {
                problem = "missing-in-upstream-output";
            }
            else
            {
                if (matched->reg != in.reg)
                {
                    problem = FormatString("register downstream=%d upstream=%d", in.reg, matched->reg);
                }
                std::string unwritten;
                for (const char component : std::string("xyzw"))
                {
                    if (in.used.find(component) != std::string::npos &&
                        matched->used.find(component) == std::string::npos)
                    {
                        unwritten.push_back(component);
                    }
                }
                if (!unwritten.empty())
                {
                    const std::string detail = FormatString("components %s not written upstream",
                        unwritten.c_str());
                    problem = problem.empty() ? detail : problem + "; " + detail;
                }
            }
            if (!problem.empty())
            {
                ++summary.mismatched;
                if (summary.details.size() < 12)
                {
                    if (matched == nullptr)
                    {
                        summary.details.push_back(FormatString("%s%d(downstream reg=%d)=%s",
                            in.name.c_str(), in.index, in.reg, problem.c_str()));
                    }
                    else
                    {
                        summary.details.push_back(FormatString(
                            "%s%d(downstream reg=%d upstream reg=%d)=%s",
                            in.name.c_str(), in.index, in.reg, matched->reg, problem.c_str()));
                    }
                }
            }
        }
        return summary;
    }

    bool IsComputeShape(const ShapeInfo& shape)
    {
        if (shape.api == "CreateComputePipelineState")
        {
            return true;
        }
        return shape.stageRefs.size() == 1 && shape.stageRefs[0].stage == "CS";
    }

    void PrintUsage()
    {
        fwprintf(stderr,
            L"usage: dxbc_inspect [--manifest <failed_pso.json>] [--dump-dir <dir>]\n"
            L"                    [--out <file>] [<blob.dxbc> ...]\n");
    }
}

int wmain(int argc, wchar_t** argv)
{
    std::string manifestPath;
    std::string dumpDirOverride;
    std::string outPath;
    std::vector<std::string> extraBlobs;

    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg(argv[i]);
        if (arg == L"--help" || arg == L"-h" || arg == L"/?")
        {
            PrintUsage();
            return 0;
        }
        if (arg == L"--manifest" && i + 1 < argc)
        {
            manifestPath = WideToUtf8(argv[++i]);
        }
        else if (arg == L"--dump-dir" && i + 1 < argc)
        {
            dumpDirOverride = WideToUtf8(argv[++i]);
        }
        else if (arg == L"--out" && i + 1 < argc)
        {
            outPath = WideToUtf8(argv[++i]);
        }
        else if (arg.size() > 2 && arg[0] == L'-' && arg[1] == L'-')
        {
            fwprintf(stderr, L"dxbc_inspect: unknown or incomplete option %s\n", arg.c_str());
            PrintUsage();
            return 2;
        }
        else
        {
            extraBlobs.push_back(WideToUtf8(argv[i]));
        }
    }

    if (manifestPath.empty() && extraBlobs.empty())
    {
        PrintUsage();
        return 2;
    }

    std::string error;
    Disassembler disassembler;
    if (!disassembler.Load(error))
    {
        fprintf(stderr, "dxbc_inspect: %s\n", error.c_str());
        return 2;
    }

    std::vector<BlobEntry> entries;
    std::vector<ShapeInfo> shapes;
    std::map<std::string, int> blobIndexByFile;
    if (!manifestPath.empty())
    {
        if (!LoadManifest(manifestPath, dumpDirOverride, entries, shapes, blobIndexByFile, error))
        {
            fprintf(stderr, "dxbc_inspect: %s\n", error.c_str());
            return 2;
        }
    }
    for (const std::string& blobPath : extraBlobs)
    {
        BlobEntry entry;
        entry.displayPath = blobPath;
        entry.resolvePath = blobPath;
        entries.push_back(entry);
    }

    for (BlobEntry& entry : entries)
    {
        std::vector<BYTE> bytes;
        if (!ReadAllBytes(entry.resolvePath, bytes, error))
        {
            fprintf(stderr, "dxbc_inspect: %s\n", error.c_str());
            return 2;
        }
        AnalyzeBlob(bytes, entry.report, disassembler);
        if (entry.report.disasmOk)
        {
            EvaluateVerdict(entry.report);
            entry.report.family = ClassifyFamily(entry.report);
        }
    }

    std::vector<std::string> findings;
    int checksumValid = 0;
    int checksumInvalid = 0;
    int disasmFailed = 0;
    int sfi0CrossOk = 0;
    int sfi0CrossBad = 0;
    int rdefBindingsMatched = 0;
    int rdefBindingsUnmatched = 0;
    int rdefFormatMismatch = 0;
    int manifestRefsChecked = 0;
    int manifestSfi0Mismatch = 0;
    int manifestBytesMismatch = 0;
    int manifestStageMismatch = 0;

    int computeBlobs = 0;
    int graphicsBlobs = 0;
    int otherBlobs = 0;
    int computeGenuine = 0;
    int computeOverMarked = 0;
    int computeMissingFlag = 0;
    int computeUnknown = 0;
    int computeNotApplicable = 0;
    unsigned long long computeTypedLoadInstructions = 0;
    unsigned long long computeTypedStoreInstructions = 0;
    unsigned long long computeUavAtomicInstructions = 0;
    std::map<std::string, int> computeFamilyBlobs;
    int dsBlobs = 0;
    int dsRtaFlagged = 0;

    for (size_t index = 0; index < entries.size(); ++index)
    {
        const BlobEntry& entry = entries[index];
        const BlobReport& report = entry.report;
        const std::string prefix = "blob[" + FormatString("%d", static_cast<int>(index)) + "] " +
            entry.displayPath + ": ";

        if (!report.parseOk)
        {
            ++checksumInvalid;
            findings.push_back(prefix + "DXBC parse failed: " + report.parseError);
        }
        else if (!report.checksumValid)
        {
            ++checksumInvalid;
            findings.push_back(prefix + "DXBC container checksum is invalid");
        }
        else
        {
            ++checksumValid;
        }

        if (!report.disasmOk)
        {
            ++disasmFailed;
            findings.push_back(prefix + report.disasmError);
        }
        else
        {
            const std::vector<std::string> problems = CrossCheckSfi0Notes(report);
            if (problems.empty())
            {
                ++sfi0CrossOk;
            }
            else
            {
                ++sfi0CrossBad;
                for (const std::string& problem : problems)
                {
                    findings.push_back(prefix + problem);
                }
            }
            if (report.rdef.present && !report.rdef.parsed)
            {
                findings.push_back(prefix + "RDEF parse failed: " + report.rdef.error);
            }
            if (report.rdef.parsed)
            {
                for (const Binding& binding : report.bindings)
                {
                    if (binding.rdefMatched)
                    {
                        ++rdefBindingsMatched;
                        if (binding.format != binding.rdefFormat)
                        {
                            ++rdefFormatMismatch;
                        }
                    }
                    else
                    {
                        ++rdefBindingsUnmatched;
                    }
                }
                for (const std::string& problem : report.rdefProblems)
                {
                    findings.push_back(prefix + problem);
                }
            }
        }

        for (const ManifestStageRef& ref : entry.refs)
        {
            if (ref.hasSfi0)
            {
                ++manifestRefsChecked;
                if (ref.sfi0 != static_cast<unsigned long long>(report.sfi0Flags))
                {
                    ++manifestSfi0Mismatch;
                    findings.push_back(FormatString(
                        "%sshape %d %s manifest sfi0_flags=0x%llX but blob SFI0 flags=0x%08X",
                        prefix.c_str(), ref.shapeId, ref.stage.c_str(), ref.sfi0,
                        static_cast<unsigned>(report.sfi0Flags)));
                }
            }
            if (ref.hasBytes && ref.bytes != static_cast<unsigned long long>(report.size))
            {
                ++manifestBytesMismatch;
                findings.push_back(FormatString(
                    "%sshape %d %s manifest bytes=%llu but file size=%llu",
                    prefix.c_str(), ref.shapeId, ref.stage.c_str(), ref.bytes,
                    static_cast<unsigned long long>(report.size)));
            }
            if (report.disasmOk && !report.stage.empty())
            {
                const std::string stage = StageFromModel(report.stage);
                if (stage != ref.stage)
                {
                    ++manifestStageMismatch;
                    findings.push_back(FormatString(
                        "%sshape %d manifest stage=%s but blob stage=%s",
                        prefix.c_str(), ref.shapeId, ref.stage.c_str(), report.stage.c_str()));
                }
            }
        }

        if (!report.disasmOk)
        {
            continue;
        }

        bool compute = false;
        bool graphics = false;
        if (report.stage.compare(0, 2, "cs") == 0)
        {
            compute = true;
        }
        else if (report.stage.compare(0, 2, "vs") == 0 || report.stage.compare(0, 2, "ps") == 0 ||
                 report.stage.compare(0, 2, "ds") == 0 || report.stage.compare(0, 2, "hs") == 0 ||
                 report.stage.compare(0, 2, "gs") == 0)
        {
            graphics = true;
        }
        else
        {
            for (const ManifestStageRef& ref : entry.refs)
            {
                if (ref.stage == "CS")
                {
                    compute = true;
                }
                else
                {
                    graphics = true;
                }
            }
        }

        if (compute)
        {
            ++computeBlobs;
            computeTypedLoadInstructions += static_cast<unsigned long long>(report.loads.size());
            computeTypedStoreInstructions += static_cast<unsigned long long>(report.stores.size());
            computeUavAtomicInstructions += static_cast<unsigned long long>(report.atomics.size());
            ++computeFamilyBlobs[report.family];
            if (report.verdict == "genuine")
            {
                ++computeGenuine;
            }
            else if (report.verdict == "over-marked")
            {
                ++computeOverMarked;
                findings.push_back(prefix + report.verdict + ": " + report.reason);
            }
            else if (report.verdict == "missing-flag")
            {
                ++computeMissingFlag;
                findings.push_back(prefix + report.verdict + ": " + report.reason);
            }
            else if (report.verdict == "unknown")
            {
                ++computeUnknown;
                findings.push_back(prefix + report.verdict + ": " + report.reason);
            }
            else
            {
                ++computeNotApplicable;
            }
        }
        else if (graphics)
        {
            ++graphicsBlobs;
            if (report.stage.compare(0, 2, "ds") == 0)
            {
                ++dsBlobs;
                if ((report.sfi0Flags & kSfi0ViewportAndRtArrayIndex) != 0 && !report.rtaOutputs.empty())
                {
                    ++dsRtaFlagged;
                }
            }
            if (report.verdict == "over-marked" || report.verdict == "missing-flag" ||
                report.verdict == "unknown")
            {
                findings.push_back(prefix + report.verdict + ": " + report.reason);
            }
        }
        else
        {
            ++otherBlobs;
        }
    }

    std::string output;
    if (!manifestPath.empty())
    {
        output += FormatString("dxbc_inspect: manifest=%s shapes=%d blobs=%d\n",
            manifestPath.c_str(), static_cast<int>(shapes.size()), static_cast<int>(entries.size()));
    }
    else
    {
        output += FormatString("dxbc_inspect: manifest=none shapes=0 blobs=%d\n",
            static_cast<int>(entries.size()));
    }
    output += "\n";
    for (size_t index = 0; index < entries.size(); ++index)
    {
        output += PrintBlob(entries[index], static_cast<int>(index));
        output += "\n";
    }

    struct MatrixRow
    {
        int shapeId = 0;
        std::string api;
        unsigned long long calls = 0;
        unsigned long long retries = 0;
        int blobIndex = -1;
        std::string file;
        std::string stage;
        std::string verdict;
        UINT32 sfi0 = 0;
        std::string family;
        std::string uav;
        std::string bindingName;
        std::string format;
        std::string rdef;
        std::string dxgi;
        std::string formatClass;
        unsigned loads = 0;
        unsigned stores = 0;
        unsigned atomics = 0;
    };
    struct FormatSummary
    {
        int rows = 0;
        std::vector<int> blobs;
        std::map<int, unsigned long long> shapeCalls;
        unsigned long long loads = 0;
        unsigned long long stores = 0;
        unsigned long long atomics = 0;
        std::vector<std::string> families;
    };
    std::vector<MatrixRow> matrixRows;
    std::map<std::string, FormatSummary> formatSummaries;

    int graphicsShapes = 0;
    int graphicsShapesWithLinkageMismatch = 0;
    std::map<std::string, std::pair<int, unsigned long long>> computeShapesByFamily;

    if (!shapes.empty())
    {
        output += FormatString("shapes: %d\n", static_cast<int>(shapes.size()));
        for (const ShapeInfo& shape : shapes)
        {
            if (shape.stageRefs.size() == 1)
            {
                const ShapeStageRef& ref = shape.stageRefs[0];
                const BlobEntry& entry = entries[static_cast<size_t>(ref.blobIndex)];
                const BlobReport& report = entry.report;
                output += FormatString(
                    "shape %d: api=%s stages=%s calls=%llu retries=%llu blob=blob[%d](%s) stage=%s verdict=%s sfi0=0x%08X family=%s\n",
                    shape.shapeId, shape.api.c_str(), shape.stages.c_str(), shape.calls, shape.retries,
                    ref.blobIndex, entry.displayPath.c_str(),
                    report.stage.empty() ? "unknown" : report.stage.c_str(),
                    report.verdict.empty() ? "error" : report.verdict.c_str(),
                    static_cast<unsigned>(report.sfi0Flags), report.family.c_str());
                if (IsComputeShape(shape))
                {
                    auto& totals = computeShapesByFamily[report.family];
                    totals.first += 1;
                    totals.second += shape.calls;
                    for (const Binding& binding : report.bindings)
                    {
                        if (binding.type != "UAV" ||
                            (binding.loadCount == 0 && binding.storeCount == 0 && binding.atomicCount == 0))
                        {
                            continue;
                        }
                        MatrixRow row;
                        row.shapeId = shape.shapeId;
                        row.api = shape.api;
                        row.calls = shape.calls;
                        row.retries = shape.retries;
                        row.blobIndex = ref.blobIndex;
                        row.file = entry.displayPath;
                        row.stage = report.stage;
                        row.verdict = report.verdict;
                        row.sfi0 = report.sfi0Flags;
                        row.family = report.family;
                        row.uav = binding.bind;
                        row.bindingName = binding.name;
                        row.format = binding.format;
                        row.rdef = binding.rdefMatched ? binding.rdefFormat : "?";
                        row.dxgi = binding.rdefMatched ? binding.dxgiFormat : "?";
                        row.formatClass = (binding.format == "struct" || binding.format == "mixed")
                            ? std::string("structured") : FormatClassOfBindingFormat(binding.format);
                        row.loads = binding.loadCount;
                        row.stores = binding.storeCount;
                        row.atomics = binding.atomicCount;
                        matrixRows.push_back(row);

                        const std::string key = row.format + "\t" + row.rdef + "\t" + row.dxgi + "\t" + row.formatClass;
                        FormatSummary& summary = formatSummaries[key];
                        ++summary.rows;
                        if (std::find(summary.blobs.begin(), summary.blobs.end(), row.blobIndex) == summary.blobs.end())
                        {
                            summary.blobs.push_back(row.blobIndex);
                        }
                        summary.shapeCalls[shape.shapeId] = shape.calls;
                        summary.loads += row.loads;
                        summary.stores += row.stores;
                        summary.atomics += row.atomics;
                        if (std::find(summary.families.begin(), summary.families.end(), row.family) == summary.families.end())
                        {
                            summary.families.push_back(row.family);
                        }
                    }
                }
                continue;
            }

            ++graphicsShapes;
            output += FormatString("shape %d: api=%s stages=%s calls=%llu retries=%llu\n",
                shape.shapeId, shape.api.c_str(), shape.stages.c_str(), shape.calls, shape.retries);
            for (const ShapeStageRef& ref : shape.stageRefs)
            {
                const BlobEntry& entry = entries[static_cast<size_t>(ref.blobIndex)];
                const BlobReport& report = entry.report;
                output += FormatString(
                    "  stage: %s blob[%d] %s stage=%s verdict=%s sfi0=0x%08X family=%s\n",
                    ref.stage.c_str(), ref.blobIndex, entry.displayPath.c_str(),
                    report.stage.empty() ? "unknown" : report.stage.c_str(),
                    report.verdict.empty() ? "error" : report.verdict.c_str(),
                    static_cast<unsigned>(report.sfi0Flags), report.family.c_str());
            }

            struct StagePair
            {
                const char* upstream;
                const char* downstream;
            };
            std::vector<StagePair> pairs;
            const bool hasVs = FindStageReport(shape, "VS", entries) != nullptr;
            const bool hasHs = FindStageReport(shape, "HS", entries) != nullptr;
            const bool hasDs = FindStageReport(shape, "DS", entries) != nullptr;
            const bool hasPs = FindStageReport(shape, "PS", entries) != nullptr;
            if (hasVs && hasHs)
            {
                pairs.push_back({ "VS", "HS" });
            }
            if (hasHs && hasDs)
            {
                pairs.push_back({ "HS", "DS" });
            }
            if (hasDs && hasPs)
            {
                pairs.push_back({ "DS", "PS" });
            }
            if (hasVs && hasPs && !hasHs && !hasDs)
            {
                pairs.push_back({ "VS", "PS" });
            }
            bool shapeMismatched = false;
            for (const StagePair& pair : pairs)
            {
                const BlobReport& upstream = *FindStageReport(shape, pair.upstream, entries);
                const BlobReport& downstream = *FindStageReport(shape, pair.downstream, entries);
                const LinkageSummary linkage = CompareLinkage(upstream, downstream);
                if (!linkage.available)
                {
                    output += FormatString("  linkage: %s->%s unavailable\n", pair.upstream, pair.downstream);
                    continue;
                }
                if (linkage.mismatched == 0)
                {
                    output += FormatString("  linkage: %s->%s OK rows=%d/%d\n",
                        pair.upstream, pair.downstream, linkage.rows, linkage.rows);
                }
                else
                {
                    shapeMismatched = true;
                    output += FormatString(
                        "  linkage: %s->%s MISMATCH rows=%d/%d mismatched=%d detail=%s\n",
                        pair.upstream, pair.downstream, linkage.rows - linkage.mismatched, linkage.rows,
                        linkage.mismatched, JoinStrings(linkage.details, "; ").c_str());
                }
            }
            if (shapeMismatched)
            {
                ++graphicsShapesWithLinkageMismatch;
            }
        }
        output += "\n";
    }

    if (!matrixRows.empty())
    {
        output += FormatString("typed-load-matrix: rows=%d\n", static_cast<int>(matrixRows.size()));
        for (const MatrixRow& row : matrixRows)
        {
            output += FormatString(
                "  row: shape=%d api=%s calls=%llu retries=%llu family=%s blob=blob[%d](%s) stage=%s verdict=%s sfi0=0x%08X uav=%s binding=%s format=%s rdef=%s dxgi=%s class=%s loads=%u stores=%u atomics=%u\n",
                row.shapeId, row.api.c_str(), row.calls, row.retries, row.family.c_str(),
                row.blobIndex, row.file.c_str(), row.stage.c_str(), row.verdict.c_str(),
                static_cast<unsigned>(row.sfi0), row.uav.c_str(), row.bindingName.c_str(),
                row.format.c_str(), row.rdef.c_str(), row.dxgi.c_str(), row.formatClass.c_str(),
                row.loads, row.stores, row.atomics);
        }
        output += "  format-summary:\n";
        for (const auto& item : formatSummaries)
        {
            const FormatSummary& summary = item.second;
            unsigned long long calls = 0;
            for (const auto& shapeCalls : summary.shapeCalls)
            {
                calls += shapeCalls.second;
            }
            const size_t p1 = item.first.find('\t');
            const size_t p2 = item.first.find('\t', p1 == std::string::npos ? p1 : p1 + 1);
            const size_t p3 = item.first.find('\t', p2 == std::string::npos ? p2 : p2 + 1);
            const std::string format = item.first.substr(0, p1);
            const std::string rdef = p1 == std::string::npos ? "?" : item.first.substr(p1 + 1, p2 - p1 - 1);
            const std::string dxgi = (p2 == std::string::npos || p3 == std::string::npos)
                ? "?" : item.first.substr(p2 + 1, p3 - p2 - 1);
            const std::string formatClass = p3 == std::string::npos ? "?" : item.first.substr(p3 + 1);
            output += FormatString(
                "    format=%s rdef=%s dxgi=%s class=%s rows=%d blobs=%d shapes=%d calls=%llu loads=%llu stores=%llu atomics=%llu families=%s\n",
                format.c_str(), rdef.c_str(), dxgi.c_str(), formatClass.c_str(),
                summary.rows, static_cast<int>(summary.blobs.size()),
                static_cast<int>(summary.shapeCalls.size()), calls,
                summary.loads, summary.stores, summary.atomics,
                summary.families.empty() ? "none" : JoinStrings(summary.families, ",").c_str());
        }
        output += "\n";
    }

    output += "summary:\n";
    output += FormatString("  blobs: total=%d compute=%d graphics=%d other=%d\n",
        static_cast<int>(entries.size()), computeBlobs, graphicsBlobs, otherBlobs);
    output += FormatString("  checksum: valid=%d invalid=%d disassembly_failed=%d\n",
        checksumValid, checksumInvalid, disasmFailed);
    output += FormatString("  sfi0-note-crosscheck: ok=%d mismatched=%d\n", sfi0CrossOk, sfi0CrossBad);
    output += FormatString(
        "  rdef-crosscheck: bindings_matched=%d format_mismatched=%d unmatched=%d\n",
        rdefBindingsMatched, rdefFormatMismatch, rdefBindingsUnmatched);
    output += FormatString(
        "  manifest-crosscheck: stage_refs=%d sfi0_mismatched=%d bytes_mismatched=%d stage_mismatched=%d\n",
        manifestRefsChecked, manifestSfi0Mismatch, manifestBytesMismatch, manifestStageMismatch);

    std::vector<std::string> familyTexts;
    for (const auto& entry : computeFamilyBlobs)
    {
        familyTexts.push_back(FormatString("%s=%d", entry.first.c_str(), entry.second));
    }
    output += FormatString("  compute: blobs=%d typed_load_instructions=%llu typed_store_instructions=%llu uav_atomic_instructions=%llu genuine=%d over_marked=%d missing_flag=%d unknown=%d not_applicable=%d\n",
        computeBlobs, computeTypedLoadInstructions, computeTypedStoreInstructions, computeUavAtomicInstructions,
        computeGenuine, computeOverMarked, computeMissingFlag, computeUnknown, computeNotApplicable);
    output += FormatString("  compute-families: %s\n",
        familyTexts.empty() ? "none" : JoinStrings(familyTexts, ", ").c_str());

    std::vector<std::string> shapeFamilyTexts;
    for (const auto& entry : computeShapesByFamily)
    {
        shapeFamilyTexts.push_back(FormatString("%s=%d/%llucalls", entry.first.c_str(),
            entry.second.first, entry.second.second));
    }
    output += FormatString("  compute-shapes-by-family: %s\n",
        shapeFamilyTexts.empty() ? "none" : JoinStrings(shapeFamilyTexts, ", ").c_str());

    output += FormatString("  graphics: blobs=%d ds_blobs=%d ds_rta_0x2000=%d/%d shapes=%d linkage_mismatched=%d\n",
        graphicsBlobs, dsBlobs, dsRtaFlagged, dsBlobs, graphicsShapes, graphicsShapesWithLinkageMismatch);

    for (size_t i = 0; i < findings.size(); ++i)
    {
        output += FormatString("finding[%d]: %s\n", static_cast<int>(i), findings[i].c_str());
    }
    if (findings.empty())
    {
        output += "audit: PASS\n";
    }
    else
    {
        output += FormatString("audit: FINDINGS (%d)\n", static_cast<int>(findings.size()));
    }

    fwrite(output.data(), 1, output.size(), stdout);
    if (!outPath.empty())
    {
        FILE* file = OpenUtf8(outPath, L"wb");
        if (file == nullptr)
        {
            fprintf(stderr, "dxbc_inspect: cannot write %s\n", outPath.c_str());
            return 2;
        }
        const bool ok = fwrite(output.data(), 1, output.size(), file) == output.size();
        fclose(file);
        if (!ok)
        {
            fprintf(stderr, "dxbc_inspect: failed writing %s\n", outPath.c_str());
            return 2;
        }
    }
    return findings.empty() ? 0 : 1;
}
