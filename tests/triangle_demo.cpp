/*
 * triangle_demo.exe - canonical VS/PS typed-UAV-load triangle.
 *
 * A small, standalone D3D12 example that makes the typed-UAV-load
 * investigation results visible on screen. It is deliberately a classic
 * graphics pipeline (POSITION vertex buffer -> vertex shader -> pixel shader
 * -> RTV) whose vertex shader fetches per-vertex colors through a typed UAV
 * load. Everything else is ordinary baseline D3D12 feature level 11_0.
 *
 * Three modes (keys 1 / 2 / 3 while the window is focused, Esc to quit):
 *
 *   1 = original
 *       Vertex shader `tri_orig_vs`: RWBuffer<float4> src : register(u0),
 *       viewed as R32G32B32A32_FLOAT[3] over a 48-byte color buffer holding
 *       (red, green, blue, 1) vertex colors. fxc stamps the SFI0 chunk with
 *       bit 0x800 (TYPED_UAV_LOAD_ADDITIONAL_FORMATS), because the multi-
 *       component vector typed load is non-baseline on FL 11_0.
 *       K6000 (FL 11_0, TypedUAVLoadAdditionalFormats=0): PSO creation fails
 *       with E_INVALIDARG; with the debug layer on, debug message 622 says
 *       the shader uses new typed UAV load formats the device does not
 *       support. The demo clears to a dark blue "rejected" color and reports
 *       the HRESULT / debug message in the title and console.
 *       Intel UHD 630 (FL 12_1): PSO accepted, draws the RGB triangle.
 *
 *   2 = strip_rehash (the authentic "wrong lowering" finding)
 *       The same original vector shader blob and the same R32G32B32A32_FLOAT
 *       view, but the blob's SFI0 0x800 bit is cleared and the DXBC container
 *       checksum is recomputed at runtime (dxbc_strip.h, matching the probe's
 *       "strip_rehash" mode). Without the checksum recompute the runtime
 *       rejects the blob as corrupt (debug 322); with it, K6000 accepts the
 *       PSO with zero debug errors.
 *       The K6000 UMD then executes the multi-component typed load on its
 *       degraded scalar raw-dword path: component 0 is the raw first dword,
 *       components 1..2 are 0 and component 3 is 1 (0/0/1). For float4
 *       vertex colors that leaves (R, 0, 0, 1) per vertex: red survives, the
 *       green/blue vertices turn black, and the triangle is a red-to-black
 *       gradient instead of the RGB gradient - graphical corruption without
 *       TDR/crash/rejection.
 *       Intel UHD 630 still executes the full vector load and keeps drawing
 *       the correct RGB triangle, showing the corruption is K6000-specific.
 *
 *   3 = hoisted_r32 (the corrected/patched POC lowering)
 *       Precompiled lowered shader `tri_hoist_vs`: RWBuffer<float> src with
 *       four scalar R32_FLOAT loads per vertex color at src[vid*4 + 0..3],
 *       paired with an R32_FLOAT[12] view over the same 48-byte color buffer
 *       (NumElements * 4, byte span unchanged). The lowered blob has no SFI0
 *       0x800 bit and a valid checksum. Accepted on both adapters with zero
 *       debug errors and reproduces the original per-vertex color bits, so
 *       the triangle renders correctly on FL 11_0 hardware.
 *
 * The patcher boundary is the same as the POC: the lowered shader is a
 * precompiled stand-in for a future DXBC lowering pass; the view remap is
 * exactly what a proxy would apply at CreateUnorderedAccessView (here both
 * views are created up front from the same color buffer).
 *
 * Usage:
 *   triangle_demo.exe [--mode 1|2|3] [--vendor 0x10DE] [--device 0x103A]
 *                     [--debug] [--frames N] [--timeout-ms N]
 *                     [--headless] [--dump <file.bmp>]
 *
 *   Default: interactive 512x512 window starting in mode 1; console logs the
 *   adapter, mode metadata and key bindings. Keys: 1/2/3 switch mode, Esc
 *   quits. --frames N exits after N presented frames (for scripted runs).
 *
 *   --headless (implied by --dump): no window/swapchain; renders one frame of
 *   the selected mode into an offscreen R8G8B8A8_UNORM render target, reads it
 *   back, prints a one-line machine-readable summary (pso_hr, debug errors
 *   and message IDs, SFI0/checksum metadata, pixel digest and channel sums)
 *   and optionally writes a BMP. Used for durable K6000 / Intel evidence; see
 *   tests/run_triangle_demo.bat.
 *
 *   --debug enables the D3D12 debug layer when available and drains debug
 *   messages after every PSO creation. --vendor/--device select an adapter by
 *   PCI IDs (default: first non-software D3D12 adapter). --timeout-ms bounds
 *   every GPU fence wait (default 5000) and GetDeviceRemovedReason is checked
 *   after each wait. Exit codes: 0 = run completed (including a documented
 *   PSO rejection in mode 1), 1 = setup/argument error, 2 = GPU timeout or
 *   device removed.
 *
 * Build note: this repo's build\bin\Release directory also contains the proxy
 * test's d3d12.dll / d3d12_original.dll. To stay a plain example that can be
 * launched directly from that directory, the demo does not import d3d12.lib:
 * the three flat D3D12 exports it needs (D3D12CreateDevice,
 * D3D12GetDebugInterface, D3D12SerializeRootSignature) are resolved from
 * System32\d3d12.dll via LoadLibraryEx(LOAD_LIBRARY_SEARCH_SYSTEM32). All other
 * D3D12 calls are COM interface methods, and DXGI comes from dxgi.lib. It does
 * not exercise the proxy.
 *
 * Design/findings: tests/triangle_demo_design.md, tests/triangle_demo_findings.md.
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcommon.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "generated/shaders_generated.h"
#include "dxbc_strip.h"

using Microsoft::WRL::ComPtr;

namespace
{
    const UINT kWidth = 512;
    const UINT kHeight = 512;
    const UINT kVertexCount = 3;
    const UINT kColorBytes = kVertexCount * 4u * sizeof(float); // 48 bytes
    const UINT kPositionStride = 3u * sizeof(float);            // 12 bytes

    // Per-vertex colors in R32G32B32A32_FLOAT layout: red, green, blue.
    const float kSourceColors[12] =
    {
        1.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 1.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 1.0f, 1.0f,
    };

    // Classic NDC triangle: top, bottom-left, bottom-right.
    const float kPositions[9] =
    {
        0.0f,  0.8f, 0.0f,
       -0.75f, -0.7f, 0.0f,
        0.75f, -0.7f, 0.0f,
    };

    // Clear color used when the selected mode's PSO was rejected (and behind
    // the triangle in every mode): dark blue with zero red and zero green.
    // Keeping green at 0 means the summary's sum_g is contributed only by the
    // triangle, so the degraded mode 2 (red-only, G=0) reports sum_g=0 while
    // the correct RGB triangle and the rejected clear both distinguish on
    // sum_r / sum_b respectively.
    const float kRejectedClear[4] = { 0.0f, 0.0f, 0.2f, 1.0f };

    // Last key pressed (1..3), consumed by the render loop on the main thread.
    volatile LONG g_requestedMode = 0;
    volatile LONG g_quit = 0;

    // Flat D3D12 exports, loaded from System32 so a local proxy/test d3d12.dll
    // in the executable directory is never picked up by the loader.
    typedef HRESULT (WINAPI* PFN_D3D12CreateDevice)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    typedef HRESULT (WINAPI* PFN_D3D12GetDebugInterface)(REFIID, void**);
    typedef HRESULT (WINAPI* PFN_D3D12SerializeRootSignature)(const D3D12_ROOT_SIGNATURE_DESC*,
        D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);

    struct D3D12Exports
    {
        HMODULE module = nullptr;
        PFN_D3D12CreateDevice createDevice = nullptr;
        PFN_D3D12GetDebugInterface getDebugInterface = nullptr;
        PFN_D3D12SerializeRootSignature serializeRootSignature = nullptr;
    };

    bool LoadD3D12Exports(D3D12Exports& e)
    {
        e.module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (e.module == nullptr)
        {
            return false;
        }
        e.createDevice = reinterpret_cast<PFN_D3D12CreateDevice>(
            reinterpret_cast<void*>(GetProcAddress(e.module, "D3D12CreateDevice")));
        e.getDebugInterface = reinterpret_cast<PFN_D3D12GetDebugInterface>(
            reinterpret_cast<void*>(GetProcAddress(e.module, "D3D12GetDebugInterface")));
        e.serializeRootSignature = reinterpret_cast<PFN_D3D12SerializeRootSignature>(
            reinterpret_cast<void*>(GetProcAddress(e.module, "D3D12SerializeRootSignature")));
        return e.createDevice != nullptr && e.getDebugInterface != nullptr &&
               e.serializeRootSignature != nullptr;
    }

    std::string Narrow(const wchar_t* text)
    {
        if (text == nullptr)
        {
            return std::string();
        }
        const int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (len <= 1)
        {
            return std::string();
        }
        std::string out(static_cast<size_t>(len - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text, -1, &out[0], len, nullptr, nullptr);
        return out;
    }

    std::string FormatString(const char* fmt, ...)
    {
        char buf[2048] = {};
        va_list args;
        va_start(args, fmt);
        _vsnprintf_s(buf, _countof(buf), _TRUNCATE, fmt, args);
        va_end(args);
        return std::string(buf);
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
    {
        switch (msg)
        {
        case WM_KEYDOWN:
            if (wparam >= '1' && wparam <= '3')
            {
                InterlockedExchange(&g_requestedMode, static_cast<LONG>(wparam - '0'));
                return 0;
            }
            if (wparam == VK_ESCAPE)
            {
                InterlockedExchange(&g_quit, 1);
                return 0;
            }
            break;
        case WM_CLOSE:
            InterlockedExchange(&g_quit, 1);
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    struct Options
    {
        int mode = 1;
        bool hasVendor = false;
        bool hasDevice = false;
        UINT vendor = 0;
        UINT device = 0;
        bool debug = false;
        bool headless = false;
        bool dump = false;
        std::wstring dumpPath;
        UINT frames = 0;
        UINT timeoutMs = 5000;
        bool help = false;
    };

    void PrintUsage()
    {
        printf(
            "Usage: triangle_demo.exe [--mode 1|2|3] [--vendor 0x10DE] [--device 0x103A]\n"
            "                         [--debug] [--frames N] [--timeout-ms N]\n"
            "                         [--headless] [--dump <file.bmp>]\n"
            "\n"
            "Modes (keys 1/2/3 in the window, Esc quits):\n"
            "  1  original vector typed load  (K6000: PSO rejected, debug 622)\n"
            "  2  SFI0 strip+rehash           (K6000: accepted, red-only corruption)\n"
            "  3  hoisted scalar R32          (patched: correct RGB triangle)\n"
            "\n"
            "Headless/--dump renders one frame offscreen, prints a result line and\n"
            "optionally writes a BMP; exit 0 on completion, 1 setup error, 2 GPU loss.\n");
    }

    bool ParseUnsigned(const wchar_t* text, UINT& out)
    {
        if (text == nullptr || *text == L'\0')
        {
            return false;
        }
        wchar_t* end = nullptr;
        errno = 0;
        const unsigned long value = wcstoul(text, &end, 0);
        if (errno != 0 || end == text || *end != L'\0' || value > 0xFFFFFFFFul)
        {
            return false;
        }
        out = static_cast<UINT>(value);
        return true;
    }

    bool ParseArgs(int argc, wchar_t** argv, Options& o)
    {
        for (int i = 1; i < argc; ++i)
        {
            const std::wstring arg = argv[i];
            if (arg == L"--help" || arg == L"-h")
            {
                o.help = true;
            }
            else if (arg == L"--debug")
            {
                o.debug = true;
            }
            else if (arg == L"--headless")
            {
                o.headless = true;
            }
            else if (arg == L"--mode" && i + 1 < argc)
            {
                UINT v = 0;
                if (!ParseUnsigned(argv[++i], v) || v < 1 || v > 3)
                {
                    printf("error: --mode must be 1, 2 or 3\n");
                    return false;
                }
                o.mode = static_cast<int>(v);
            }
            else if (arg == L"--vendor" && i + 1 < argc)
            {
                if (!ParseUnsigned(argv[++i], o.vendor))
                {
                    printf("error: bad --vendor value\n");
                    return false;
                }
                o.hasVendor = true;
            }
            else if (arg == L"--device" && i + 1 < argc)
            {
                if (!ParseUnsigned(argv[++i], o.device))
                {
                    printf("error: bad --device value\n");
                    return false;
                }
                o.hasDevice = true;
            }
            else if (arg == L"--frames" && i + 1 < argc)
            {
                if (!ParseUnsigned(argv[++i], o.frames))
                {
                    printf("error: bad --frames value\n");
                    return false;
                }
            }
            else if (arg == L"--timeout-ms" && i + 1 < argc)
            {
                if (!ParseUnsigned(argv[++i], o.timeoutMs) || o.timeoutMs == 0)
                {
                    printf("error: bad --timeout-ms value\n");
                    return false;
                }
            }
            else if (arg == L"--dump" && i + 1 < argc)
            {
                o.dumpPath = argv[++i];
                o.dump = true;
                o.headless = true;
            }
            else
            {
                printf("error: unknown or incomplete argument: %s\n", Narrow(arg.c_str()).c_str());
                return false;
            }
        }
        return true;
    }

    struct DebugDrain
    {
        UINT errorCount = 0;
        std::vector<UINT> ids;
        std::vector<std::string> descriptions;
    };

    std::string OneLine(std::string s)
    {
        for (char& c : s)
        {
            if (c == '\r' || c == '\n' || c == '\t')
            {
                c = ' ';
            }
        }
        return s;
    }

    // Collect and clear D3D12 debug-layer messages. Only ERROR severity counts
    // toward debug_errors; descriptions are kept for reporting (622 on K6000).
    DebugDrain DrainDebug(ID3D12InfoQueue* infoQueue)
    {
        DebugDrain drain;
        if (infoQueue == nullptr)
        {
            return drain;
        }
        const UINT64 count = infoQueue->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i)
        {
            SIZE_T len = 0;
            if (FAILED(infoQueue->GetMessage(i, nullptr, &len)) || len == 0)
            {
                continue;
            }
            std::vector<BYTE> storage(len);
            D3D12_MESSAGE* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (FAILED(infoQueue->GetMessage(i, msg, &len)))
            {
                continue;
            }
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR)
            {
                drain.errorCount++;
                drain.ids.push_back(msg->ID);
                drain.descriptions.push_back(
                    msg->pDescription != nullptr ? OneLine(msg->pDescription) : std::string());
            }
        }
        infoQueue->ClearStoredMessages();
        return drain;
    }

    struct ModeState
    {
        int mode = 0;
        const char* name = "";
        const wchar_t* label = L"";

        // Source descriptor selected for this mode (see descriptor heap setup).
        DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
        UINT viewNumElements = 0;
        UINT viewSlot = 0;

        const char* vsName = "";
        const BYTE* vsData = nullptr;
        size_t vsSize = 0;

        // Metadata for logging/validation.
        dxbc::Sfi0Info origInfo;   // original vector blob (modes 1/2) or lowered blob (mode 3)
        dxbc::Sfi0Info usedInfo;   // blob actually passed to CreateGraphicsPipelineState
        bool stripApplied = false;
        dxbc::StripResult strip;

        ComPtr<ID3D12PipelineState> pso;
        HRESULT psoHr = E_FAIL;
        bool psoAccepted = false;
        DebugDrain psoDebug;
    };

    HRESULT CreateTrianglePso(ID3D12Device* device, ID3D12RootSignature* rootSignature,
                              const BYTE* vsData, size_t vsSize,
                              ComPtr<ID3D12PipelineState>& outPso)
    {
        D3D12_INPUT_ELEMENT_DESC layout = {};
        layout.SemanticName = "POSITION";
        layout.SemanticIndex = 0;
        layout.Format = DXGI_FORMAT_R32G32B32_FLOAT;
        layout.InputSlot = 0;
        layout.AlignedByteOffset = 0;
        layout.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        layout.InstanceDataStepRate = 0;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        desc.pRootSignature = rootSignature;
        desc.VS = { vsData, vsSize };
        desc.PS = { g_sh_tri_ps, sizeof(g_sh_tri_ps) };
        desc.BlendState.AlphaToCoverageEnable = FALSE;
        desc.BlendState.IndependentBlendEnable = FALSE;
        desc.BlendState.RenderTarget[0].BlendEnable = FALSE;
        desc.BlendState.RenderTarget[0].LogicOpEnable = FALSE;
        desc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        desc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
        desc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
        desc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        desc.BlendState.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        // Geometry is positioned deliberately; disable culling so winding can
        // never hide the triangle on a different adapter/rasterizer.
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.FrontCounterClockwise = FALSE;
        desc.RasterizerState.DepthBias = 0;
        desc.RasterizerState.DepthBiasClamp = 0.0f;
        desc.RasterizerState.SlopeScaledDepthBias = 0.0f;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = FALSE;
        desc.RasterizerState.AntialiasedLineEnable = FALSE;
        desc.RasterizerState.ForcedSampleCount = 0;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        desc.DepthStencilState.StencilEnable = FALSE;
        desc.InputLayout = { &layout, 1 };
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.NodeMask = 0;
        desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

        return device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&outPso));
    }

    // bgraTopDown points at R8G8B8A8_UNORM readback rows, i.e. byte order
    // R,G,B,A. BMP stores 32-bit BI_RGB pixels as B,G,R,A, so each row is
    // swizzled while writing (negative BMP height = top-down rows).
    bool WriteBmp(const std::wstring& path, const BYTE* rgbaTopDown, UINT width, UINT height, UINT rowPitch)
    {
        BITMAPFILEHEADER fileHeader = {};
        fileHeader.bfType = 0x4D42; // 'BM'
        fileHeader.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        const DWORD imageSize = width * height * 4u;
        fileHeader.bfSize = fileHeader.bfOffBits + imageSize;

        BITMAPINFOHEADER infoHeader = {};
        infoHeader.biSize = sizeof(BITMAPINFOHEADER);
        infoHeader.biWidth = static_cast<LONG>(width);
        // Negative height = top-down rows, matching the D3D12 readback order.
        infoHeader.biHeight = -static_cast<LONG>(height);
        infoHeader.biPlanes = 1;
        infoHeader.biBitCount = 32;
        infoHeader.biCompression = BI_RGB;
        infoHeader.biSizeImage = imageSize;

        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || f == nullptr)
        {
            printf("error: could not open dump file: %s\n", Narrow(path.c_str()).c_str());
            return false;
        }
        fwrite(&fileHeader, sizeof(fileHeader), 1, f);
        fwrite(&infoHeader, sizeof(infoHeader), 1, f);
        std::vector<BYTE> line(static_cast<size_t>(width) * 4u);
        for (UINT y = 0; y < height; ++y)
        {
            const BYTE* src = rgbaTopDown + static_cast<size_t>(y) * rowPitch;
            for (UINT x = 0; x < width; ++x)
            {
                line[x * 4u + 0u] = src[x * 4u + 2u]; // B
                line[x * 4u + 1u] = src[x * 4u + 1u]; // G
                line[x * 4u + 2u] = src[x * 4u + 0u]; // R
                line[x * 4u + 3u] = src[x * 4u + 3u]; // A
            }
            fwrite(line.data(), 1, line.size(), f);
        }
        fclose(f);
        return true;
    }

    struct PixelSummary
    {
        UINT64 digest = 1469598103934665603ull;
        UINT64 sumR = 0;
        UINT64 sumG = 0;
        UINT64 sumB = 0;
        UINT64 nonBlackPixels = 0;
        UINT64 nonZeroGPixels = 0;
        UINT64 nonZeroBPixels = 0;
    };

    PixelSummary SummarizePixels(const BYTE* rgba, UINT width, UINT height, UINT rowPitch)
    {
        PixelSummary s;
        for (UINT y = 0; y < height; ++y)
        {
            const BYTE* row = rgba + static_cast<size_t>(y) * rowPitch;
            for (UINT x = 0; x < width; ++x)
            {
                // R8G8B8A8_UNORM readback byte order is R,G,B,A.
                const BYTE r = row[x * 4 + 0];
                const BYTE g = row[x * 4 + 1];
                const BYTE b = row[x * 4 + 2];
                const BYTE a = row[x * 4 + 3];
                const BYTE bytes[4] = { r, g, b, a };
                for (BYTE v : bytes)
                {
                    s.digest ^= v;
                    s.digest *= 1099511628211ull;
                }
                s.sumR += r;
                s.sumG += g;
                s.sumB += b;
                if (r | g | b)
                {
                    s.nonBlackPixels++;
                }
                if (g != 0)
                {
                    s.nonZeroGPixels++;
                }
                if (b != 0)
                {
                    s.nonZeroBPixels++;
                }
            }
        }
        return s;
    }

    std::string JoinIds(const std::vector<UINT>& ids)
    {
        if (ids.empty())
        {
            return "none";
        }
        std::string out;
        for (size_t i = 0; i < ids.size(); ++i)
        {
            if (i != 0)
            {
                out += ",";
            }
            out += FormatString("%u", ids[i]);
        }
        return out;
    }

    std::wstring MakeTitle(int mode, const ModeState& state)
    {
        std::wstring t = L"typed_load_triangle - mode ";
        t += std::to_wstring(mode);
        t += L"/3: ";
        t += state.label;
        t += L" - ";
        if (state.psoAccepted)
        {
            t += L"PSO ok";
        }
        else
        {
            wchar_t buf[96] = {};
            _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"PSO REJECTED hr=0x%08X", static_cast<unsigned>(state.psoHr));
            t += buf;
            if (!state.psoDebug.ids.empty())
            {
                t += L" [debug ";
                for (size_t i = 0; i < state.psoDebug.ids.size(); ++i)
                {
                    if (i != 0)
                    {
                        t += L",";
                    }
                    t += std::to_wstring(state.psoDebug.ids[i]);
                }
                t += L"]";
            }
        }
        return t;
    }

    void PrintStateSummary(const ModeState& s, bool debug)
    {
        const char* modeView = (s.mode == 3) ? "R32_FLOAT[12]" : "R32G32B32A32_FLOAT[3]";
        printf("  mode %d (%s): view=%s vs=%s pso_hr=0x%08X accepted=%d debug_errors=%u debug_ids=%s\n",
            s.mode, s.name, modeView, s.vsName, static_cast<unsigned>(s.psoHr),
            s.psoAccepted ? 1 : 0, s.psoDebug.errorCount, JoinIds(s.psoDebug.ids).c_str());
        printf("    orig_sfi0_present=%d orig_sfi0_flags=0x%X orig_checksum_valid=%d\n",
            s.origInfo.present ? 1 : 0, s.origInfo.flags, s.origInfo.checksumValid ? 1 : 0);
        if (s.stripApplied)
        {
            printf("    strip_rehash: byte_offset=%lld patched_sfi0_flags=0x%X patched_checksum_valid=%d\n",
                s.strip.patchByteOffset, s.strip.patchedFlags, s.strip.patchedChecksumValid ? 1 : 0);
        }
        if (debug)
        {
            for (size_t i = 0; i < s.psoDebug.ids.size(); ++i)
            {
                printf("    debug_msg: id=%u desc=%s\n", s.psoDebug.ids[i], s.psoDebug.descriptions[i].c_str());
            }
        }
    }

    void PrintAdapterBanner(const DXGI_ADAPTER_DESC1& desc)
    {
        printf("adapter: %s (vendor=0x%04X device=0x%04X)\n",
            Narrow(desc.Description).c_str(), desc.VendorId, desc.DeviceId);
    }
}

int wmain(int argc, wchar_t** argv)
{
    Options opts;
    if (!ParseArgs(argc, argv, opts) || opts.help)
    {
        PrintUsage();
        return opts.help ? 0 : 1;
    }

    D3D12Exports d3d12;
    if (!LoadD3D12Exports(d3d12))
    {
        printf("error: could not resolve D3D12 exports from System32 d3d12.dll\n");
        return 1;
    }

    ComPtr<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr))
    {
        printf("error: CreateDXGIFactory1 failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }

    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc = {};
    for (UINT i = 0;; ++i)
    {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(i, &candidate) == DXGI_ERROR_NOT_FOUND)
        {
            break;
        }
        DXGI_ADAPTER_DESC1 desc = {};
        if (FAILED(candidate->GetDesc1(&desc)))
        {
            continue;
        }
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
        {
            continue;
        }
        if (opts.hasVendor && desc.VendorId != opts.vendor)
        {
            continue;
        }
        if (opts.hasDevice && desc.DeviceId != opts.device)
        {
            continue;
        }
        ComPtr<ID3D12Device> deviceProbe;
        if (SUCCEEDED(d3d12.createDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0,
                IID_PPV_ARGS(&deviceProbe))))
        {
            adapter = candidate;
            adapterDesc = desc;
            break;
        }
    }
    if (adapter == nullptr)
    {
        printf("error: no matching D3D12 adapter (vendor=0x%04X device=0x%04X)\n",
            opts.hasVendor ? opts.vendor : 0u, opts.hasDevice ? opts.device : 0u);
        return 1;
    }
    PrintAdapterBanner(adapterDesc);

    // Debug layer is opt-in; --debug enables it and drains debug messages
    // around every PSO creation (622 on K6000 for the original PSO).
    ComPtr<ID3D12Debug> debugController;
    bool debugEnabled = false;
    if (opts.debug)
    {
        if (SUCCEEDED(d3d12.getDebugInterface(IID_PPV_ARGS(&debugController))))
        {
            debugController->EnableDebugLayer();
            debugEnabled = true;
        }
        else
        {
            printf("warning: debug layer unavailable; continuing without it\n");
        }
    }

    ComPtr<ID3D12Device> device;
    hr = d3d12.createDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    if (FAILED(hr))
    {
        printf("error: D3D12CreateDevice failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }
    ComPtr<ID3D12InfoQueue> infoQueue;
    if (debugEnabled)
    {
        device->QueryInterface(IID_PPV_ARGS(&infoQueue));
        // Drop any debug messages emitted during device creation.
        DrainDebug(infoQueue.Get());
    }

    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue));
    if (FAILED(hr))
    {
        printf("error: CreateCommandQueue failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    if (FAILED(hr))
    {
        printf("error: CreateCommandAllocator failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }
    ComPtr<ID3D12GraphicsCommandList> commandList;
    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
        IID_PPV_ARGS(&commandList));
    if (FAILED(hr))
    {
        printf("error: CreateCommandList failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }
    commandList->Close();

    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr))
    {
        printf("error: CreateFence failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }
    HANDLE fenceEvent = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (fenceEvent == nullptr)
    {
        printf("error: CreateEventEx failed\n");
        return 1;
    }
    UINT64 fenceValue = 0;

    // WebGPU-style minimal wait helper: signal, wait with timeout, then check
    // GetDeviceRemovedReason. Exit code 2 on timeout/device loss.
    auto waitForGpu = [&](const char* where) -> bool
    {
        fenceValue++;
        const HRESULT signalHr = queue->Signal(fence.Get(), fenceValue);
        if (FAILED(signalHr))
        {
            printf("error: fence Signal failed at %s: 0x%08X\n", where, static_cast<unsigned>(signalHr));
            return false;
        }
        if (fence->SetEventOnCompletion(fenceValue, fenceEvent) != S_OK)
        {
            printf("error: SetEventOnCompletion failed at %s\n", where);
            return false;
        }
        const DWORD wait = WaitForSingleObject(fenceEvent, opts.timeoutMs);
        if (wait != WAIT_OBJECT_0)
        {
            const HRESULT reason = device->GetDeviceRemovedReason();
            printf("error: GPU wait timed out/failed at %s (wait=%lu timeout_ms=%u device_removed=0x%08X)\n",
                where, static_cast<unsigned long>(wait), opts.timeoutMs, static_cast<unsigned>(reason));
            return false;
        }
        const HRESULT reason = device->GetDeviceRemovedReason();
        if (FAILED(reason))
        {
            printf("error: device removed at %s: 0x%08X\n", where, static_cast<unsigned>(reason));
            return false;
        }
        return true;
    };

    // ------------------------------------------------------------------
    // Root signature: one root UAV descriptor table at register u0,
    // visible to the vertex shader. No root constants/samplers needed.
    // ------------------------------------------------------------------
    D3D12_DESCRIPTOR_RANGE uavRange = {};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1;
    uavRange.BaseShaderRegister = 0;
    uavRange.RegisterSpace = 0;
    uavRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER rootParam = {};
    rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParam.DescriptorTable.NumDescriptorRanges = 1;
    rootParam.DescriptorTable.pDescriptorRanges = &uavRange;
    rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
    rootDesc.NumParameters = 1;
    rootDesc.pParameters = &rootParam;
    rootDesc.NumStaticSamplers = 0;
    rootDesc.pStaticSamplers = nullptr;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> sigBlob, sigError;
    hr = d3d12.serializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &sigError);
    if (FAILED(hr))
    {
        printf("error: D3D12SerializeRootSignature failed: 0x%08X %s\n", static_cast<unsigned>(hr),
            sigError ? static_cast<const char*>(sigError->GetBufferPointer()) : "");
        return 1;
    }
    ComPtr<ID3D12RootSignature> rootSignature;
    hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
        IID_PPV_ARGS(&rootSignature));
    if (FAILED(hr))
    {
        printf("error: CreateRootSignature failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }

    // ------------------------------------------------------------------
    // Buffers: 48-byte source color buffer (UAV typed reads), 48-byte
    // upload staging for its initial colors, and a 36-byte POSITION vertex
    // buffer that stays in an upload heap.
    // ------------------------------------------------------------------
    D3D12_HEAP_PROPERTIES uploadHeap = {};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    uploadHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    uploadHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    uploadHeap.CreationNodeMask = 1;
    uploadHeap.VisibleNodeMask = 1;

    D3D12_HEAP_PROPERTIES defaultHeap = {};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    defaultHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    defaultHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    defaultHeap.CreationNodeMask = 1;
    defaultHeap.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC colorDesc = {};
    colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    colorDesc.Width = kColorBytes;
    colorDesc.Height = 1;
    colorDesc.DepthOrArraySize = 1;
    colorDesc.MipLevels = 1;
    colorDesc.Format = DXGI_FORMAT_UNKNOWN;
    colorDesc.SampleDesc.Count = 1;
    colorDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> colorBuffer;
    hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &colorDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&colorBuffer));
    if (FAILED(hr))
    {
        printf("error: color buffer creation failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }

    colorDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> colorUpload;
    hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &colorDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&colorUpload));
    if (FAILED(hr))
    {
        printf("error: color upload buffer creation failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }
    {
        void* mapped = nullptr;
        D3D12_RANGE readRange = { 0, 0 };
        if (FAILED(colorUpload->Map(0, &readRange, &mapped)))
        {
            printf("error: color upload Map failed\n");
            return 1;
        }
        memcpy(mapped, kSourceColors, kColorBytes);
        colorUpload->Unmap(0, nullptr);
    }

    D3D12_RESOURCE_DESC vbDesc = {};
    vbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    vbDesc.Width = sizeof(kPositions);
    vbDesc.Height = 1;
    vbDesc.DepthOrArraySize = 1;
    vbDesc.MipLevels = 1;
    vbDesc.Format = DXGI_FORMAT_UNKNOWN;
    vbDesc.SampleDesc.Count = 1;
    vbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    vbDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> vertexBuffer;
    hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &vbDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vertexBuffer));
    if (FAILED(hr))
    {
        printf("error: vertex buffer creation failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }
    {
        void* mapped = nullptr;
        D3D12_RANGE readRange = { 0, 0 };
        if (FAILED(vertexBuffer->Map(0, &readRange, &mapped)))
        {
            printf("error: vertex buffer Map failed\n");
            return 1;
        }
        memcpy(mapped, kPositions, sizeof(kPositions));
        vertexBuffer->Unmap(0, nullptr);
    }

    // Shader-visible UAV heap with two descriptors over the same color buffer:
    //   slot 0: original vector view R32G32B32A32_FLOAT[3] (modes 1 and 2)
    //   slot 1: patched scalar view R32_FLOAT[12]          (mode 3)
    // Both cover 3*16 = 12*4 = 48 bytes; this is the POC's view remap.
    D3D12_DESCRIPTOR_HEAP_DESC uavHeapDesc = {};
    uavHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    uavHeapDesc.NumDescriptors = 2;
    uavHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> uavHeap;
    hr = device->CreateDescriptorHeap(&uavHeapDesc, IID_PPV_ARGS(&uavHeap));
    if (FAILED(hr))
    {
        printf("error: UAV descriptor heap creation failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }
    const UINT uavIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE uavBase = uavHeap->GetCPUDescriptorHandleForHeapStart();
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC vectorView = {};
        vectorView.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        vectorView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        vectorView.Buffer.FirstElement = 0;
        vectorView.Buffer.NumElements = kVertexCount;
        vectorView.Buffer.StructureByteStride = 0;
        device->CreateUnorderedAccessView(colorBuffer.Get(), nullptr, &vectorView, uavBase);

        D3D12_UNORDERED_ACCESS_VIEW_DESC scalarView = {};
        scalarView.Format = DXGI_FORMAT_R32_FLOAT;
        scalarView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        scalarView.Buffer.FirstElement = 0;
        scalarView.Buffer.NumElements = kVertexCount * 4u; // 12
        scalarView.Buffer.StructureByteStride = 0;
        D3D12_CPU_DESCRIPTOR_HANDLE scalarHandle = uavBase;
        scalarHandle.ptr += uavIncrement;
        device->CreateUnorderedAccessView(colorBuffer.Get(), nullptr, &scalarView, scalarHandle);
    }

    // ------------------------------------------------------------------
    // Build the three mode states (metadata + PSOs). PSO creation order is
    // 1, 2, 3; debug messages are drained around each creation so failures
    // are attributed to the right mode. A rejected PSO (mode 1 on K6000) is
    // an expected outcome, not a demo error.
    // ------------------------------------------------------------------
    ModeState states[3];

    // Mode 1: original vector typed-load VS + vector view.
    states[0].mode = 1;
    states[0].name = "original";
    states[0].label = L"original vector typed load";
    states[0].viewFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
    states[0].viewNumElements = kVertexCount;
    states[0].viewSlot = 0;
    states[0].vsName = "tri_orig_vs";
    states[0].vsData = g_sh_tri_orig_vs;
    states[0].vsSize = sizeof(g_sh_tri_orig_vs);
    states[0].origInfo = dxbc::ReadSfi0Info(g_sh_tri_orig_vs, sizeof(g_sh_tri_orig_vs));
    states[0].usedInfo = states[0].origInfo;
    if (!states[0].origInfo.err.empty() || !states[0].origInfo.checksumValid ||
        !states[0].origInfo.present || (states[0].origInfo.flags & 0x800u) == 0)
    {
        printf("error: original VS blob validation failed (err=%s present=%d flags=0x%X checksum=%d)\n",
            states[0].origInfo.err.c_str(), states[0].origInfo.present ? 1 : 0,
            states[0].origInfo.flags, states[0].origInfo.checksumValid ? 1 : 0);
        return 1;
    }

    // Mode 2: original VS blob with SFI0 0x800 cleared + checksum recomputed,
    // still using the original vector view. This is the authentic degraded
    // path; no lowered shader or scalar view is involved here.
    states[1].mode = 2;
    states[1].name = "strip_rehash";
    states[1].label = L"SFI0 strip+rehash (wrong lowering)";
    states[1].viewFormat = states[0].viewFormat;
    states[1].viewNumElements = states[0].viewNumElements;
    states[1].viewSlot = 0;
    states[1].vsName = "tri_orig_vs(strip_rehash)";
    states[1].origInfo = states[0].origInfo;
    states[1].strip = dxbc::StripSfi0Rehash(g_sh_tri_orig_vs, sizeof(g_sh_tri_orig_vs));
    if (!states[1].strip.ok)
    {
        printf("error: SFI0 strip+rehash failed: %s\n", states[1].strip.err.c_str());
        return 1;
    }
    states[1].stripApplied = true;
    states[1].vsData = states[1].strip.bytes.data();
    states[1].vsSize = states[1].strip.bytes.size();
    states[1].usedInfo = dxbc::ReadSfi0Info(states[1].vsData, states[1].vsSize);
    if (!states[1].usedInfo.checksumValid || (states[1].usedInfo.flags & 0x800u) != 0)
    {
        printf("error: stripped VS blob validation failed (checksum=%d flags=0x%X)\n",
            states[1].usedInfo.checksumValid ? 1 : 0, states[1].usedInfo.flags);
        return 1;
    }

    // Mode 3: precompiled lowered scalar-R32 VS + R32_FLOAT[12] view remap.
    states[2].mode = 3;
    states[2].name = "hoisted_r32";
    states[2].label = L"hoisted scalar R32 (patched)";
    states[2].viewFormat = DXGI_FORMAT_R32_FLOAT;
    states[2].viewNumElements = kVertexCount * 4u;
    states[2].viewSlot = 1;
    states[2].vsName = "tri_hoist_vs";
    states[2].vsData = g_sh_tri_hoist_vs;
    states[2].vsSize = sizeof(g_sh_tri_hoist_vs);
    states[2].origInfo = dxbc::ReadSfi0Info(g_sh_tri_hoist_vs, sizeof(g_sh_tri_hoist_vs));
    states[2].usedInfo = states[2].origInfo;
    if (!states[2].origInfo.err.empty() || !states[2].origInfo.checksumValid ||
        (states[2].origInfo.present && (states[2].origInfo.flags & 0x800u) != 0))
    {
        printf("error: lowered VS blob validation failed (err=%s present=%d flags=0x%X checksum=%d)\n",
            states[2].origInfo.err.c_str(), states[2].origInfo.present ? 1 : 0,
            states[2].origInfo.flags, states[2].origInfo.checksumValid ? 1 : 0);
        return 1;
    }

    for (ModeState& s : states)
    {
        DrainDebug(infoQueue.Get()); // discard unrelated init messages
        s.psoHr = CreateTrianglePso(device.Get(), rootSignature.Get(), s.vsData, s.vsSize, s.pso);
        s.psoDebug = DrainDebug(infoQueue.Get());
        s.psoAccepted = SUCCEEDED(s.psoHr);
    }
    if (opts.headless)
    {
        for (const ModeState& s : states)
        {
            PrintStateSummary(s, opts.debug);
        }
    }
    else
    {
        printf("keys: 1 = original, 2 = SFI0 strip+rehash (wrong), 3 = hoisted scalar R32, Esc = quit\n");
    }

    // Copy the source colors into the default-heap color buffer once and leave
    // it in UNORDERED_ACCESS for all subsequent draws.
    {
        allocator->Reset();
        commandList->Reset(allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER toCopy = {};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = colorBuffer.Get();
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        commandList->ResourceBarrier(1, &toCopy);
        commandList->CopyBufferRegion(colorBuffer.Get(), 0, colorUpload.Get(), 0, kColorBytes);
        D3D12_RESOURCE_BARRIER toUav = toCopy;
        toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        commandList->ResourceBarrier(1, &toUav);
        hr = commandList->Close();
        if (FAILED(hr))
        {
            printf("error: init command list Close failed: 0x%08X\n", static_cast<unsigned>(hr));
            return 1;
        }
        ID3D12CommandList* lists[] = { commandList.Get() };
        queue->ExecuteCommandLists(1, lists);
        if (!waitForGpu("initial color upload"))
        {
            return 2;
        }
    }

    // Common draw helper used by both the windowed and headless paths.
    // targetResource is the offscreen texture (offscreen=true, starts in
    // RENDER_TARGET and is copied to readback) or the current swapchain
    // backbuffer (offscreen=false, starts PRESENT and returns to PRESENT).
    // Returns false on command-list failure; GPU/fence errors are handled by
    // waitForGpu in the caller's path.
    auto recordDraw = [&](const ModeState& state, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                          ID3D12Resource* targetResource, bool offscreen,
                          ID3D12Resource* readback, UINT readbackRowPitch) -> bool
    {
        allocator->Reset();
        commandList->Reset(allocator.Get(), nullptr);

        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = targetResource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (!offscreen)
        {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            commandList->ResourceBarrier(1, &barrier);
        }

        commandList->SetGraphicsRootSignature(rootSignature.Get());
        ID3D12DescriptorHeap* heaps[] = { uavHeap.Get() };
        commandList->SetDescriptorHeaps(1, heaps);
        D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle = uavHeap->GetGPUDescriptorHandleForHeapStart();
        gpuHandle.ptr += static_cast<UINT64>(state.viewSlot) * uavIncrement;
        commandList->SetGraphicsRootDescriptorTable(0, gpuHandle);

        // Always clear first: when the PSO was rejected this leaves the
        // dark-blue "rejected" screen; otherwise the triangle covers the clear.
        commandList->ClearRenderTargetView(rtv, kRejectedClear, 0, nullptr);

        if (state.psoAccepted)
        {
            commandList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f };
            commandList->RSSetViewports(1, &viewport);
            D3D12_RECT scissor = { 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
            commandList->RSSetScissorRects(1, &scissor);
            commandList->SetPipelineState(state.pso.Get());
            D3D12_VERTEX_BUFFER_VIEW vbv = {};
            vbv.BufferLocation = vertexBuffer->GetGPUVirtualAddress();
            vbv.SizeInBytes = static_cast<UINT>(sizeof(kPositions));
            vbv.StrideInBytes = kPositionStride;
            commandList->IASetVertexBuffers(0, 1, &vbv);
            commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            commandList->DrawInstanced(kVertexCount, 1, 0, 0);
        }

        if (offscreen)
        {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            commandList->ResourceBarrier(1, &barrier);

            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = readback;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Offset = 0;
            dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            dst.PlacedFootprint.Footprint.Width = kWidth;
            dst.PlacedFootprint.Footprint.Height = kHeight;
            dst.PlacedFootprint.Footprint.Depth = 1;
            dst.PlacedFootprint.Footprint.RowPitch = readbackRowPitch;
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = targetResource;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = 0;
            commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            commandList->ResourceBarrier(1, &barrier);
        }
        else
        {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            commandList->ResourceBarrier(1, &barrier);
        }

        hr = commandList->Close();
        if (FAILED(hr))
        {
            printf("error: draw command list Close failed: 0x%08X\n", static_cast<unsigned>(hr));
            return false;
        }
        ID3D12CommandList* lists[] = { commandList.Get() };
        queue->ExecuteCommandLists(1, lists);
        return true;
    };

    const ModeState* active = &states[opts.mode - 1];

    if (opts.headless)
    {
        // Offscreen R8G8B8A8_UNORM render target + RTV + readback buffer.
        D3D12_RESOURCE_DESC targetDesc = {};
        targetDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        targetDesc.Width = kWidth;
        targetDesc.Height = kHeight;
        targetDesc.DepthOrArraySize = 1;
        targetDesc.MipLevels = 1;
        targetDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        targetDesc.SampleDesc.Count = 1;
        targetDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        targetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> offscreen;
        hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &targetDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&offscreen));
        if (FAILED(hr))
        {
            printf("error: offscreen target creation failed: 0x%08X\n", static_cast<unsigned>(hr));
            return 1;
        }

        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        ComPtr<ID3D12DescriptorHeap> rtvHeap;
        hr = device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap));
        if (FAILED(hr))
        {
            printf("error: RTV heap creation failed: 0x%08X\n", static_cast<unsigned>(hr));
            return 1;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(offscreen.Get(), nullptr, rtv);

        D3D12_HEAP_PROPERTIES readbackHeap = {};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        readbackHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        readbackHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        readbackHeap.CreationNodeMask = 1;
        readbackHeap.VisibleNodeMask = 1;

        const UINT rowPitch = (kWidth * 4u + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
                              ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
        const UINT readbackSize = rowPitch * kHeight;
        D3D12_RESOURCE_DESC readbackDesc = {};
        readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        readbackDesc.Width = readbackSize;
        readbackDesc.Height = 1;
        readbackDesc.DepthOrArraySize = 1;
        readbackDesc.MipLevels = 1;
        readbackDesc.Format = DXGI_FORMAT_UNKNOWN;
        readbackDesc.SampleDesc.Count = 1;
        readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;
        hr = device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
        if (FAILED(hr))
        {
            printf("error: readback buffer creation failed: 0x%08X\n", static_cast<unsigned>(hr));
            return 1;
        }

        if (!recordDraw(*active, rtv, offscreen.Get(), true, readback.Get(), rowPitch))
        {
            return 1;
        }
        if (!waitForGpu("headless draw"))
        {
            return 2;
        }

        PixelSummary summary;
        {
            void* mapped = nullptr;
            D3D12_RANGE readRange = { 0, readbackSize };
            hr = readback->Map(0, &readRange, &mapped);
            if (FAILED(hr))
            {
                printf("error: readback Map failed: 0x%08X\n", static_cast<unsigned>(hr));
                return 1;
            }
            summary = SummarizePixels(static_cast<const BYTE*>(mapped), kWidth, kHeight, rowPitch);
            if (opts.dump)
            {
                if (!WriteBmp(opts.dumpPath, static_cast<const BYTE*>(mapped), kWidth, kHeight, rowPitch))
                {
                    readback->Unmap(0, nullptr);
                    return 1;
                }
            }
            D3D12_RANGE written = { 0, 0 };
            readback->Unmap(0, &written);
        }

        const HRESULT removed = device->GetDeviceRemovedReason();
        printf("RESULT|mode=%d|name=%s|debug=%d|adapter=%04X:%04X|view=%s[%u]|view_bytes=%u|"
               "vs=%s|vs_bytes=%zu|orig_sfi0_present=%d|orig_sfi0_flags=0x%X|orig_checksum_valid=%d|"
               "used_sfi0_present=%d|used_sfi0_flags=0x%X|used_checksum_valid=%d|strip_applied=%d|"
               "strip_byte_offset=%lld|strip_patched_flags=0x%X|strip_checksum_valid=%d|"
               "pso_hr=0x%08X|pso_accepted=%d|debug_errors=%u|debug_ids=%s|draw_issued=%d|"
               "digest=%016llX|sum_r=%llu|sum_g=%llu|sum_b=%llu|nonblack_pixels=%llu|"
               "nonzero_g_pixels=%llu|nonzero_b_pixels=%llu|device_removed=0x%08X\n",
            active->mode, active->name, opts.debug ? 1 : 0,
            adapterDesc.VendorId, adapterDesc.DeviceId,
            active->viewFormat == DXGI_FORMAT_R32_FLOAT ? "R32_FLOAT" : "R32G32B32A32_FLOAT",
            active->viewNumElements, kColorBytes,
            active->vsName, active->vsSize,
            active->origInfo.present ? 1 : 0, active->origInfo.flags,
            active->origInfo.checksumValid ? 1 : 0,
            active->usedInfo.present ? 1 : 0, active->usedInfo.flags,
            active->usedInfo.checksumValid ? 1 : 0,
            active->stripApplied ? 1 : 0,
            active->stripApplied ? active->strip.patchByteOffset : -1,
            active->stripApplied ? active->strip.patchedFlags : 0u,
            active->stripApplied ? (active->strip.patchedChecksumValid ? 1 : 0) : 0,
            static_cast<unsigned>(active->psoHr), active->psoAccepted ? 1 : 0,
            active->psoDebug.errorCount, JoinIds(active->psoDebug.ids).c_str(),
            active->psoAccepted ? 1 : 0,
            static_cast<unsigned long long>(summary.digest),
            static_cast<unsigned long long>(summary.sumR),
            static_cast<unsigned long long>(summary.sumG),
            static_cast<unsigned long long>(summary.sumB),
            static_cast<unsigned long long>(summary.nonBlackPixels),
            static_cast<unsigned long long>(summary.nonZeroGPixels),
            static_cast<unsigned long long>(summary.nonZeroBPixels),
            static_cast<unsigned>(removed));

        if (opts.dump)
        {
            printf("dump: %s\n", Narrow(opts.dumpPath.c_str()).c_str());
        }
        CloseHandle(fenceEvent);
        return 0;
    }

    // ------------------------------------------------------------------
    // Windowed mode: classic Win32 window + flip-model swapchain, direct
    // rendering to backbuffer RTVs, keys 1/2/3 switch the active PSO/view.
    // ------------------------------------------------------------------
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"TypedLoadTriangleDemoClass";
    if (RegisterClassExW(&wc) == 0)
    {
        printf("error: RegisterClassEx failed\n");
        CloseHandle(fenceEvent);
        return 1;
    }

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rect = { 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    AdjustWindowRectEx(&rect, style, FALSE, 0);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"typed_load_triangle", style,
        CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr)
    {
        printf("error: CreateWindowEx failed\n");
        CloseHandle(fenceEvent);
        return 1;
    }

    DXGI_SWAP_CHAIN_DESC1 swapDesc = {};
    swapDesc.Width = kWidth;
    swapDesc.Height = kHeight;
    swapDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = 2;
    swapDesc.Scaling = DXGI_SCALING_STRETCH;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swapDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    ComPtr<IDXGISwapChain1> swapChain1;
    hr = factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &swapDesc, nullptr, nullptr, &swapChain1);
    if (FAILED(hr))
    {
        printf("error: CreateSwapChainForHwnd failed: 0x%08X\n", static_cast<unsigned>(hr));
        DestroyWindow(hwnd);
        CloseHandle(fenceEvent);
        return 1;
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    ComPtr<IDXGISwapChain3> swapChain;
    hr = swapChain1.As(&swapChain);
    if (FAILED(hr))
    {
        printf("error: IDXGISwapChain3 unavailable: 0x%08X\n", static_cast<unsigned>(hr));
        DestroyWindow(hwnd);
        CloseHandle(fenceEvent);
        return 1;
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDesc.NumDescriptors = 2;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    hr = device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap));
    if (FAILED(hr))
    {
        printf("error: RTV heap creation failed: 0x%08X\n", static_cast<unsigned>(hr));
        DestroyWindow(hwnd);
        CloseHandle(fenceEvent);
        return 1;
    }
    const UINT rtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ComPtr<ID3D12Resource> backBuffers[2];
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {};
    for (UINT i = 0; i < 2; ++i)
    {
        hr = swapChain->GetBuffer(i, IID_PPV_ARGS(&backBuffers[i]));
        if (FAILED(hr))
        {
            printf("error: swapchain GetBuffer(%u) failed: 0x%08X\n", i, static_cast<unsigned>(hr));
            DestroyWindow(hwnd);
            CloseHandle(fenceEvent);
            return 1;
        }
        rtvs[i] = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtvs[i].ptr += static_cast<UINT64>(i) * rtvIncrement;
        device->CreateRenderTargetView(backBuffers[i].Get(), nullptr, rtvs[i]);
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    int currentMode = opts.mode;
    SetWindowTextW(hwnd, MakeTitle(currentMode, states[currentMode - 1]).c_str());
    printf("starting in mode %d (%s)\n", states[currentMode - 1].mode, states[currentMode - 1].name);
    PrintStateSummary(states[currentMode - 1], opts.debug);
    fflush(stdout);

    int exitCode = 0;
    UINT frameIndex = 0;
    while (!InterlockedCompareExchange(&g_quit, 0, 0))
    {
        const LONG requested = InterlockedExchange(&g_requestedMode, 0);
        if (requested >= 1 && requested <= 3 && requested != currentMode)
        {
            currentMode = static_cast<int>(requested);
            SetWindowTextW(hwnd, MakeTitle(currentMode, states[currentMode - 1]).c_str());
            printf("mode %d (%s)\n", states[currentMode - 1].mode, states[currentMode - 1].name);
            PrintStateSummary(states[currentMode - 1], opts.debug);
            fflush(stdout);
        }

        MSG msg = {};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
            {
                InterlockedExchange(&g_quit, 1);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (InterlockedCompareExchange(&g_quit, 0, 0))
        {
            break;
        }

        const UINT backBufferIndex = swapChain->GetCurrentBackBufferIndex();
        const ModeState& state = states[currentMode - 1];
        if (!recordDraw(state, rtvs[backBufferIndex], backBuffers[backBufferIndex].Get(),
                false, nullptr, 0))
        {
            exitCode = 1;
            break;
        }
        if (!waitForGpu("frame draw"))
        {
            exitCode = 2;
            break;
        }
        hr = swapChain->Present(1, 0);
        if (FAILED(hr))
        {
            printf("error: Present failed: 0x%08X\n", static_cast<unsigned>(hr));
            exitCode = (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) ? 2 : 1;
            break;
        }
        frameIndex++;
        if (opts.frames != 0 && frameIndex >= opts.frames)
        {
            break;
        }
    }

    if (IsWindow(hwnd))
    {
        DestroyWindow(hwnd);
    }
    CloseHandle(fenceEvent);
    return exitCode;
}
