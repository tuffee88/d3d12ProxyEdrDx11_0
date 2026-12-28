#include "dllAuxTiled.h"

#include "dllAuxCfg.h"

#include <stdio.h>
#include <wchar.h>
#include <vector>

namespace
{
    /*ID3D12Device vtable layout: IUnknown(3) + ID3D12Object(4) + GetNodeCount at
     *slot 7. Derived ID3D12DeviceN interfaces share this prefix on the object.*/
    const size_t kDeviceCreateCommandQueueSlot = 8;
    const size_t kDeviceCreateCommandListSlot = 12;
    const size_t kDeviceCreateCommittedResourceSlot = 27;
    const size_t kDeviceCreateHeapSlot = 28;
    const size_t kDeviceCreatePlacedResourceSlot = 29;
    const size_t kDeviceCreateReservedResourceSlot = 30;
    const size_t kDeviceGetResourceTilingSlot = 42;

    /*Versioned device slots include all inherited device methods before the
     *new interface methods. ID3D12Device3 ends at slot 59, ID3D12Device4
     *ends at slot 75, ID3D12Device8 ends at slot 120.*/
    const size_t kDevice4CreateCommandList1Slot = 60;
    const size_t kDevice4CreateReservedResource1Slot = 64;

    const size_t kDevice8CreateCommittedResource2Slot = 99;
    const size_t kDevice8CreatePlacedResource1Slot = 100;

    const size_t kDevice9CreateCommandQueue1Slot = 123;

    /*ID3D12CommandQueue : IUnknown(3)+ID3D12Object(4)+ID3D12DeviceChild(1)+
     *ID3D12Pageable(0), so UpdateTileMappings/CopyTileMappings are slots 8/9.*/
    const size_t kQueueUpdateTileMappingsSlot = 8;
    const size_t kQueueCopyTileMappingsSlot = 9;

    /*ID3D12GraphicsCommandList prefix: IUnknown(3) + ID3D12Object(4) +
     *ID3D12DeviceChild::GetDevice(1) + ID3D12CommandList::GetType(1) = 9
     *slots, then Close(9), Reset(10), ..., CopyResource(17), CopyTiles(18).*/
    const size_t kCommandListCopyTilesSlot = 18;

    struct PatchedSlot
    {
        void** vtable;
        size_t slot;
        void* original;
    };

    std::vector<PatchedSlot> g_patchedSlots;
    SRWLOCK g_hookLock = SRWLOCK_INIT;
    volatile LONG g_sequence = 0;

    long NextSequence()
    {
        return static_cast<long>(InterlockedIncrement(&g_sequence));
    }

    void* FindOriginal(void** vtable, size_t slot)
    {
        if (vtable == nullptr)
        {
            return nullptr;
        }
        void* original = nullptr;
        AcquireSRWLockShared(&g_hookLock);
        for (const PatchedSlot& entry : g_patchedSlots)
        {
            if (entry.vtable == vtable && entry.slot == slot)
            {
                original = entry.original;
                break;
            }
        }
        ReleaseSRWLockShared(&g_hookLock);
        return original;
    }

    bool PatchSlot(void** vtable, size_t slot, void* replacement)
    {
        if (vtable == nullptr || replacement == nullptr)
        {
            return false;
        }

        AcquireSRWLockExclusive(&g_hookLock);
        for (const PatchedSlot& entry : g_patchedSlots)
        {
            if (entry.vtable == vtable && entry.slot == slot)
            {
                ReleaseSRWLockExclusive(&g_hookLock);
                return true;
            }
        }

        void* original = vtable[slot];
        if (original == nullptr)
        {
            ReleaseSRWLockExclusive(&g_hookLock);
            return false;
        }

        DWORD oldProtect = 0;
        if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            ReleaseSRWLockExclusive(&g_hookLock);
            return false;
        }

        PatchedSlot entry = {};
        entry.vtable = vtable;
        entry.slot = slot;
        entry.original = original;
        g_patchedSlots.push_back(entry);
        vtable[slot] = replacement;

        DWORD restoreProtect = 0;
        VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &restoreProtect);
        ReleaseSRWLockExclusive(&g_hookLock);
        return true;
    }

    const wchar_t* RangeFlagText(D3D12_TILE_RANGE_FLAGS flag)
    {
        switch (flag)
        {
        case D3D12_TILE_RANGE_FLAG_NONE: return L"NONE";
        case D3D12_TILE_RANGE_FLAG_NULL: return L"NULL";
        case D3D12_TILE_RANGE_FLAG_SKIP: return L"SKIP";
        case D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE: return L"REUSE_SINGLE_TILE";
        default: return L"UNKNOWN";
        }
    }

    const wchar_t* RangeFlagList(D3D12_TILE_RANGE_FLAGS flag, wchar_t* buffer, size_t count)
    {
        if (flag == 0)
        {
            return L"NONE";
        }
        buffer[0] = L'\0';
        bool first = true;
        const D3D12_TILE_RANGE_FLAGS bits[] =
        {
            D3D12_TILE_RANGE_FLAG_NULL,
            D3D12_TILE_RANGE_FLAG_SKIP,
            D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE,
        };
        for (const D3D12_TILE_RANGE_FLAGS bit : bits)
        {
            if ((flag & bit) != 0)
            {
                const wchar_t* name = RangeFlagText(bit);
                if (!first)
                {
                    wcsncat_s(buffer, count, L"|", _TRUNCATE);
                }
                wcsncat_s(buffer, count, name, _TRUNCATE);
                first = false;
            }
        }
        if (first)
        {
            _snwprintf_s(buffer, count, _TRUNCATE, L"0x%X", static_cast<unsigned>(flag));
        }
        return buffer;
    }

    void FormatDesc(const D3D12_RESOURCE_DESC* d, wchar_t* buffer, size_t count)
    {
        if (d == nullptr)
        {
            _snwprintf_s(buffer, count, _TRUNCATE, L"null");
            return;
        }
        const wchar_t* formatName = ProxyDxgiFormatName(d->Format);
        _snwprintf_s(
            buffer,
            count,
            _TRUNCATE,
            L"dim=%u w=%llu h=%u depth_or_array=%u mips=%u fmt=%u(%s) sample=%u/%u layout=%u flags=0x%X alignment=%llu",
            static_cast<unsigned>(d->Dimension),
            static_cast<unsigned long long>(d->Width),
            static_cast<unsigned>(d->Height),
            static_cast<unsigned>(d->DepthOrArraySize),
            static_cast<unsigned>(d->MipLevels),
            static_cast<unsigned>(d->Format),
            formatName != nullptr ? formatName : L"unknown",
            static_cast<unsigned>(d->SampleDesc.Count),
            static_cast<unsigned>(d->SampleDesc.Quality),
            static_cast<unsigned>(d->Layout),
            static_cast<unsigned>(d->Flags),
            static_cast<unsigned long long>(d->Alignment));
    }

    void FormatDesc1(const D3D12_RESOURCE_DESC1* d, wchar_t* buffer, size_t count)
    {
        if (d == nullptr)
        {
            _snwprintf_s(buffer, count, _TRUNCATE, L"null");
            return;
        }
        /*D3D12_RESOURCE_DESC1 begins with the base D3D12_RESOURCE_DESC fields.*/
        const D3D12_RESOURCE_DESC* base = reinterpret_cast<const D3D12_RESOURCE_DESC*>(d);
        FormatDesc(base, buffer, count);
    }

    bool IsTiledLayout(D3D12_TEXTURE_LAYOUT layout)
    {
        return layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ||
            layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    }

    void DescribeQueueDesc(const D3D12_COMMAND_QUEUE_DESC* desc)
    {
        if (desc == nullptr)
        {
            ProxyLog(L"INFO", L"[tiled_trace] queue_desc=null");
            return;
        }
        ProxyLog(
            L"INFO",
            L"[tiled_trace] queue_desc type=%d priority=%d flags=0x%X nodeMask=0x%X",
            static_cast<int>(desc->Type),
            desc->Priority,
            static_cast<unsigned>(desc->Flags),
            desc->NodeMask);
    }

    void DescribeRange(
        UINT index,
        D3D12_TILE_RANGE_FLAGS flag,
        UINT heapRangeStartOffset,
        UINT rangeTileCount)
    {
        wchar_t flagText[64] = {};
        ProxyLog(
            L"INFO",
            L"[tiled_trace]   range[%u] flag=0x%X(%s) heap_offset=%u tile_count=%u",
            index,
            static_cast<unsigned>(flag),
            RangeFlagList(flag, flagText, _countof(flagText)),
            heapRangeStartOffset,
            rangeTileCount);
    }

    void DescribeRegion(UINT index, const D3D12_TILED_RESOURCE_COORDINATE& coord)
    {
        ProxyLog(
            L"INFO",
            L"[tiled_trace]   region[%u] start=(x=%u y=%u z=%u subresource=%u)",
            index,
            coord.X,
            coord.Y,
            coord.Z,
            coord.Subresource);
    }

    void DescribeRegionSize(UINT index, const D3D12_TILE_REGION_SIZE& size)
    {
        ProxyLog(
            L"INFO",
            L"[tiled_trace]   region_size[%u] use_box=%d width=%u height=%u depth=%u num_tiles=%u",
            index,
            size.UseBox ? 1 : 0,
            size.Width,
            size.Height,
            size.Depth,
            size.NumTiles);
    }

    void STDMETHODCALLTYPE Hook_UpdateTileMappings(
        void* self,
        ID3D12Resource* pResource,
        UINT NumResourceRegions,
        const D3D12_TILED_RESOURCE_COORDINATE* pResourceRegionStartCoordinates,
        const D3D12_TILE_REGION_SIZE* pResourceRegionSizes,
        ID3D12Heap* pHeap,
        UINT NumRanges,
        const D3D12_TILE_RANGE_FLAGS* pRangeFlags,
        const UINT* pHeapRangeStartOffsets,
        const UINT* pRangeTileCounts,
        D3D12_TILE_MAPPING_FLAGS Flags);
    void STDMETHODCALLTYPE Hook_CopyTileMappings(
        void* self,
        ID3D12Resource* pDstResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pDstRegionStartCoordinate,
        ID3D12Resource* pSrcResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pSrcRegionStartCoordinate,
        const D3D12_TILE_REGION_SIZE* pRegionSize,
        D3D12_TILE_MAPPING_FLAGS Flags);
    void STDMETHODCALLTYPE Hook_CopyTiles(
        void* self,
        ID3D12Resource* pTiledResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pTileRegionStartCoordinate,
        const D3D12_TILE_REGION_SIZE* pTileRegionSize,
        ID3D12Resource* pBuffer,
        UINT64 BufferStartOffsetInBytes,
        D3D12_TILE_COPY_FLAGS Flags);

    void PatchQueueVtable(void* object)
    {
        if (object == nullptr)
        {
            return;
        }
        void** vtable = *reinterpret_cast<void***>(object);
        if (vtable == nullptr)
        {
            return;
        }
        PatchSlot(vtable, kQueueUpdateTileMappingsSlot, reinterpret_cast<void*>(&Hook_UpdateTileMappings));
        PatchSlot(vtable, kQueueCopyTileMappingsSlot, reinterpret_cast<void*>(&Hook_CopyTileMappings));
    }

    void PatchCommandListVtable(void* object)
    {
        if (object == nullptr)
        {
            return;
        }
        void** vtable = *reinterpret_cast<void***>(object);
        if (vtable == nullptr)
        {
            return;
        }
        PatchSlot(vtable, kCommandListCopyTilesSlot, reinterpret_cast<void*>(&Hook_CopyTiles));
    }

    typedef HRESULT(STDMETHODCALLTYPE* CreateCommandQueueFn)(
        void* self,
        const D3D12_COMMAND_QUEUE_DESC* pDesc,
        REFIID riid,
        void** ppCommandQueue);
    typedef HRESULT(STDMETHODCALLTYPE* CreateCommandQueue1Fn)(
        void* self,
        const D3D12_COMMAND_QUEUE_DESC* pDesc,
        REFIID CreatorID,
        REFIID riid,
        void** ppCommandQueue);
    typedef HRESULT(STDMETHODCALLTYPE* CreateCommandListFn)(
        void* self,
        UINT nodeMask,
        D3D12_COMMAND_LIST_TYPE type,
        ID3D12CommandAllocator* pCommandAllocator,
        ID3D12PipelineState* pInitialState,
        REFIID riid,
        void** ppCommandList);
    typedef HRESULT(STDMETHODCALLTYPE* CreateCommandList1Fn)(
        void* self,
        UINT nodeMask,
        D3D12_COMMAND_LIST_TYPE type,
        D3D12_COMMAND_LIST_FLAGS flags,
        REFIID riid,
        void** ppCommandList);
    typedef HRESULT(STDMETHODCALLTYPE* CreateCommittedResourceFn)(
        void* self,
        const D3D12_HEAP_PROPERTIES* pHeapProperties,
        D3D12_HEAP_FLAGS HeapFlags,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialResourceState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riidResource,
        void** ppvResource);
    typedef HRESULT(STDMETHODCALLTYPE* CreateCommittedResource2Fn)(
        void* self,
        const D3D12_HEAP_PROPERTIES* pHeapProperties,
        D3D12_HEAP_FLAGS HeapFlags,
        const D3D12_RESOURCE_DESC1* pDesc,
        D3D12_RESOURCE_STATES InitialResourceState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        ID3D12ProtectedResourceSession* pProtectedSession,
        REFIID riidResource,
        void** ppvResource);
    typedef HRESULT(STDMETHODCALLTYPE* CreateHeapFn)(
        void* self,
        const D3D12_HEAP_DESC* pDesc,
        REFIID riid,
        void** ppvHeap);
    typedef HRESULT(STDMETHODCALLTYPE* CreatePlacedResourceFn)(
        void* self,
        ID3D12Heap* pHeap,
        UINT64 HeapOffset,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource);
    typedef HRESULT(STDMETHODCALLTYPE* CreatePlacedResource1Fn)(
        void* self,
        ID3D12Heap* pHeap,
        UINT64 HeapOffset,
        const D3D12_RESOURCE_DESC1* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource);
    typedef HRESULT(STDMETHODCALLTYPE* CreateReservedResourceFn)(
        void* self,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource);
    typedef HRESULT(STDMETHODCALLTYPE* CreateReservedResource1Fn)(
        void* self,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        ID3D12ProtectedResourceSession* pProtectedSession,
        REFIID riid,
        void** ppvResource);
    typedef void(STDMETHODCALLTYPE* GetResourceTilingFn)(
        void* self,
        ID3D12Resource* pTiledResource,
        UINT* pNumTilesForEntireResource,
        D3D12_PACKED_MIP_INFO* pPackedMipDesc,
        D3D12_TILE_SHAPE* pStandardTileShapeForNonPackedMips,
        UINT* pNumSubresourceTilings,
        UINT FirstSubresourceTilingToGet,
        D3D12_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips);
    typedef void(STDMETHODCALLTYPE* UpdateTileMappingsFn)(
        void* self,
        ID3D12Resource* pResource,
        UINT NumResourceRegions,
        const D3D12_TILED_RESOURCE_COORDINATE* pResourceRegionStartCoordinates,
        const D3D12_TILE_REGION_SIZE* pResourceRegionSizes,
        ID3D12Heap* pHeap,
        UINT NumRanges,
        const D3D12_TILE_RANGE_FLAGS* pRangeFlags,
        const UINT* pHeapRangeStartOffsets,
        const UINT* pRangeTileCounts,
        D3D12_TILE_MAPPING_FLAGS Flags);
    typedef void(STDMETHODCALLTYPE* CopyTileMappingsFn)(
        void* self,
        ID3D12Resource* pDstResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pDstRegionStartCoordinate,
        ID3D12Resource* pSrcResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pSrcRegionStartCoordinate,
        const D3D12_TILE_REGION_SIZE* pRegionSize,
        D3D12_TILE_MAPPING_FLAGS Flags);
    typedef void(STDMETHODCALLTYPE* CopyTilesFn)(
        void* self,
        ID3D12Resource* pTiledResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pTileRegionStartCoordinate,
        const D3D12_TILE_REGION_SIZE* pTileRegionSize,
        ID3D12Resource* pBuffer,
        UINT64 BufferStartOffsetInBytes,
        D3D12_TILE_COPY_FLAGS Flags);

    /*Stage 0 enrichment: per-resource tiling cache and mapping rollups. All
     *state lives behind g_trackLock and is only populated while TiledTrace=1
     *hooks are installed.*/
    GetResourceTilingFn g_getResourceTilingOriginal = nullptr;
    SRWLOCK g_trackLock = SRWLOCK_INIT;

    enum class TrackedKind
    {
        Reserved,
        PlacedTiled,
        CommittedTiled,
        TiledLayout,
    };

    const wchar_t* TrackedKindName(TrackedKind kind)
    {
        switch (kind)
        {
        case TrackedKind::Reserved: return L"RESERVED";
        case TrackedKind::PlacedTiled: return L"PLACED_TILED";
        case TrackedKind::CommittedTiled: return L"COMMITTED_TILED";
        case TrackedKind::TiledLayout: return L"TILED_LAYOUT";
        default: return L"UNKNOWN";
        }
    }

    struct TrackedTiling
    {
        bool have = false;
        bool complete = false;
        UINT numTiles = 0;
        D3D12_PACKED_MIP_INFO packed = {};
        D3D12_TILE_SHAPE shape = {};
        std::vector<D3D12_SUBRESOURCE_TILING> subresource;
    };

    struct TrackedResource
    {
        ID3D12Resource* ptr = nullptr;
        TrackedKind kind = TrackedKind::TiledLayout;
        bool haveDesc = false;
        D3D12_RESOURCE_DESC desc = {};
        long createSeq = 0;
        TrackedTiling tiling;
        UINT64 totalTiles = 0;
        /*0 = never mapped (or only seen by SKIP), 1 = mapped, 2 = NULL-mapped.*/
        std::vector<unsigned char> tileState;

        UINT getTilingCalls = 0;
        long firstGetTilingSeq = 0;
        long lastGetTilingSeq = 0;

        UINT mappingCalls = 0;
        UINT nullMappingCalls = 0;
        UINT noneRanges = 0;
        UINT nullRanges = 0;
        UINT skipRanges = 0;
        UINT reuseRanges = 0;
        UINT64 noneTiles = 0;
        UINT64 nullTiles = 0;
        UINT64 skipTiles = 0;
        UINT64 reuseTiles = 0;
        long firstMappingSeq = 0;
        long lastMappingSeq = 0;
        long firstNullMappingSeq = 0;
        long lastNullMappingSeq = 0;

        UINT copyTileMappingsCalls = 0;
        long firstCopyTileMappingsSeq = 0;
        long lastCopyTileMappingsSeq = 0;
        UINT copyTilesCalls = 0;
        long firstCopyTilesSeq = 0;
        long lastCopyTilesSeq = 0;
    };

    std::vector<TrackedResource> g_trackedResources;

    UINT64 TiledEntryTileCount(const D3D12_SUBRESOURCE_TILING& t)
    {
        return static_cast<UINT64>(t.WidthInTiles) *
            static_cast<UINT64>(t.HeightInTiles) *
            static_cast<UINT64>(t.DepthInTiles);
    }

    UINT64 DeriveTotalTiles(const TrackedTiling& t)
    {
        UINT64 total = t.numTiles;
        UINT64 maxEnd = 0;
        for (const D3D12_SUBRESOURCE_TILING& entry : t.subresource)
        {
            const UINT64 count = TiledEntryTileCount(entry);
            if (count == 0 || entry.StartTileIndexInOverallResource == UINT32_MAX)
            {
                continue;
            }
            const UINT64 end = static_cast<UINT64>(entry.StartTileIndexInOverallResource) + count;
            if (end > maxEnd)
            {
                maxEnd = end;
            }
        }
        if (t.packed.NumPackedMips > 0 && t.packed.NumTilesForPackedMips > 0 &&
            t.packed.StartTileIndexInOverallResource != UINT32_MAX)
        {
            const UINT64 end = static_cast<UINT64>(t.packed.StartTileIndexInOverallResource) +
                static_cast<UINT64>(t.packed.NumTilesForPackedMips);
            if (end > maxEnd)
            {
                maxEnd = end;
            }
        }
        if (maxEnd > total)
        {
            total = maxEnd;
        }
        return total;
    }

    void ResizeTileState(TrackedResource& r)
    {
        r.totalTiles = DeriveTotalTiles(r.tiling);
        if (r.totalTiles > 0x40000000ull)
        {
            /*Guard against implausible tiling values in a trace-only hook.*/
            r.totalTiles = 0;
            return;
        }
        if (r.tileState.size() < r.totalTiles)
        {
            r.tileState.resize(static_cast<size_t>(r.totalTiles), 0);
        }
    }

    void MergeTilingResult(
        TrackedResource& r,
        const UINT* pNumTilesForEntireResource,
        const D3D12_PACKED_MIP_INFO* pPackedMipDesc,
        const D3D12_TILE_SHAPE* pStandardTileShape,
        UINT firstTiling,
        UINT returnedTilings,
        const D3D12_SUBRESOURCE_TILING* pTilings)
    {
        bool changed = false;
        if (pNumTilesForEntireResource != nullptr && *pNumTilesForEntireResource > r.tiling.numTiles)
        {
            r.tiling.numTiles = *pNumTilesForEntireResource;
            changed = true;
        }
        if (pPackedMipDesc != nullptr)
        {
            r.tiling.packed = *pPackedMipDesc;
            changed = true;
        }
        if (pStandardTileShape != nullptr)
        {
            r.tiling.shape = *pStandardTileShape;
            changed = true;
        }
        if (pTilings != nullptr && returnedTilings > 0 && firstTiling < 65536u)
        {
            const UINT64 end = static_cast<UINT64>(firstTiling) + returnedTilings;
            if (end <= 65536u)
            {
                if (r.tiling.subresource.size() < end)
                {
                    r.tiling.subresource.resize(static_cast<size_t>(end));
                }
                for (UINT i = 0; i < returnedTilings; ++i)
                {
                    r.tiling.subresource[firstTiling + i] = pTilings[i];
                }
                changed = true;
            }
        }
        if (changed)
        {
            r.tiling.have = true;
            ResizeTileState(r);
        }
    }

    bool QueryFullTilingInternal(ID3D12Resource* resource, TrackedTiling& out)
    {
        if (resource == nullptr || g_getResourceTilingOriginal == nullptr)
        {
            return false;
        }
        ID3D12Device* device = nullptr;
        if (FAILED(resource->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) ||
            device == nullptr)
        {
            return false;
        }
        const D3D12_RESOURCE_DESC desc = resource->GetDesc();
        UINT subresourceCount = 1;
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
            desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        {
            UINT mips = desc.MipLevels == 0 ? 1u : static_cast<UINT>(desc.MipLevels);
            UINT slices = desc.DepthOrArraySize == 0 ? 1u : static_cast<UINT>(desc.DepthOrArraySize);
            UINT64 count = static_cast<UINT64>(mips) * slices;
            if (count > 65536ull)
            {
                count = 65536ull;
            }
            subresourceCount = static_cast<UINT>(count);
        }

        std::vector<D3D12_SUBRESOURCE_TILING> entries(subresourceCount);
        UINT numTiles = 0;
        D3D12_PACKED_MIP_INFO packed = {};
        D3D12_TILE_SHAPE shape = {};
        UINT returned = subresourceCount;
        g_getResourceTilingOriginal(
            device,
            resource,
            &numTiles,
            &packed,
            &shape,
            &returned,
            0,
            entries.data());
        device->Release();
        if (returned > entries.size())
        {
            returned = static_cast<UINT>(entries.size());
        }
        entries.resize(returned);

        TrackedTiling tiling;
        tiling.numTiles = numTiles;
        tiling.packed = packed;
        tiling.shape = shape;
        tiling.subresource = std::move(entries);
        tiling.have = tiling.numTiles > 0 || !tiling.subresource.empty() ||
            tiling.packed.NumPackedMips > 0 || tiling.shape.WidthInTexels > 0;
        tiling.complete = tiling.have;
        if (!tiling.have)
        {
            return false;
        }
        out = std::move(tiling);
        return true;
    }

    void EnsureCompleteTilingLocked(TrackedResource& r, ID3D12Resource* resource)
    {
        if (r.tiling.complete)
        {
            return;
        }
        TrackedTiling full;
        if (QueryFullTilingInternal(resource, full))
        {
            r.tiling = std::move(full);
            ResizeTileState(r);
        }
    }

    struct TileStateCounts
    {
        UINT64 mapped = 0;
        UINT64 explicitNull = 0;
        UINT64 neverMapped = 0;
    };

    TileStateCounts CountTileStates(const TrackedResource& r, UINT64 start, UINT64 count)
    {
        TileStateCounts result;
        for (UINT64 i = 0; i < count; ++i)
        {
            const UINT64 index = start + i;
            if (index >= r.totalTiles)
            {
                ++result.neverMapped;
                continue;
            }
            const unsigned char state =
                index < r.tileState.size() ? r.tileState[static_cast<size_t>(index)] : 0;
            if (state == 1)
            {
                ++result.mapped;
            }
            else if (state == 2)
            {
                ++result.explicitNull;
            }
            else
            {
                ++result.neverMapped;
            }
        }
        return result;
    }

    void EmitResourceRollupLines(const TrackedResource& r)
    {
        wchar_t descText[512] = {};
        if (r.haveDesc)
        {
            FormatDesc(&r.desc, descText, _countof(descText));
        }
        else
        {
            _snwprintf_s(descText, _countof(descText), _TRUNCATE, L"unknown");
        }
        const wchar_t* tilingStatus = !r.tiling.have ? L"unknown" :
            (r.tiling.complete ? L"known" : L"partial");
        const TileStateCounts total = CountTileStates(r, 0, r.totalTiles);

        ProxyLog(
            L"INFO",
            L"[tiled_trace] rollup resource=0x%p kind=%s created_seq=%ld desc={%s} tiling=%s total_tiles=%llu mapped_tiles=%llu explicit_null_tiles=%llu never_mapped_tiles=%llu num_standard_mips=%u num_packed_mips=%u packed_tiles=%u packed_start_tile=%u std_tile_shape=%ux%ux%u update_calls=%u null_mapping_calls=%u mapping_none_ranges=%u mapping_null_ranges=%u mapping_skip_ranges=%u mapping_reuse_ranges=%u mapping_none_tiles=%llu mapping_null_tiles=%llu mapping_skip_tiles=%llu mapping_reuse_tiles=%llu first_mapping_seq=%ld last_mapping_seq=%ld first_null_seq=%ld last_null_seq=%ld get_tiling_calls=%u first_get_tiling_seq=%ld last_get_tiling_seq=%ld copy_tile_mappings_calls=%u copy_tiles_calls=%u",
            r.ptr,
            TrackedKindName(r.kind),
            r.createSeq,
            descText,
            tilingStatus,
            static_cast<unsigned long long>(r.totalTiles),
            static_cast<unsigned long long>(total.mapped),
            static_cast<unsigned long long>(total.explicitNull),
            static_cast<unsigned long long>(total.neverMapped),
            r.tiling.packed.NumStandardMips,
            r.tiling.packed.NumPackedMips,
            r.tiling.packed.NumTilesForPackedMips,
            r.tiling.packed.StartTileIndexInOverallResource,
            r.tiling.shape.WidthInTexels,
            r.tiling.shape.HeightInTexels,
            r.tiling.shape.DepthInTexels,
            r.mappingCalls,
            r.nullMappingCalls,
            r.noneRanges,
            r.nullRanges,
            r.skipRanges,
            r.reuseRanges,
            static_cast<unsigned long long>(r.noneTiles),
            static_cast<unsigned long long>(r.nullTiles),
            static_cast<unsigned long long>(r.skipTiles),
            static_cast<unsigned long long>(r.reuseTiles),
            r.firstMappingSeq,
            r.lastMappingSeq,
            r.firstNullMappingSeq,
            r.lastNullMappingSeq,
            r.getTilingCalls,
            r.firstGetTilingSeq,
            r.lastGetTilingSeq,
            r.copyTileMappingsCalls,
            r.copyTilesCalls);

        for (UINT i = 0; i < r.tiling.subresource.size(); ++i)
        {
            const D3D12_SUBRESOURCE_TILING& entry = r.tiling.subresource[i];
            const UINT64 entryTiles = TiledEntryTileCount(entry);
            const TileStateCounts states = CountTileStates(
                r, entry.StartTileIndexInOverallResource, entryTiles);
            ProxyLog(
                L"INFO",
                L"[tiled_trace] rollup.subresource resource=0x%p tiling_index=%u start_tile=%u width_tiles=%u height_tiles=%u depth_tiles=%u tiles=%llu mapped_tiles=%llu explicit_null_tiles=%llu never_mapped_tiles=%llu",
                r.ptr,
                i,
                entry.StartTileIndexInOverallResource,
                entry.WidthInTiles,
                static_cast<unsigned>(entry.HeightInTiles),
                static_cast<unsigned>(entry.DepthInTiles),
                static_cast<unsigned long long>(entryTiles),
                static_cast<unsigned long long>(states.mapped),
                static_cast<unsigned long long>(states.explicitNull),
                static_cast<unsigned long long>(states.neverMapped));
        }

        if (r.tiling.packed.NumPackedMips > 0 || r.tiling.packed.NumTilesForPackedMips > 0)
        {
            const TileStateCounts packedStates = CountTileStates(
                r,
                r.tiling.packed.StartTileIndexInOverallResource,
                r.tiling.packed.NumTilesForPackedMips);
            ProxyLog(
                L"INFO",
                L"[tiled_trace] rollup.packed resource=0x%p start_tile=%u packed_tiles=%u num_packed_mips=%u mapped_tiles=%llu explicit_null_tiles=%llu never_mapped_tiles=%llu",
                r.ptr,
                r.tiling.packed.StartTileIndexInOverallResource,
                r.tiling.packed.NumTilesForPackedMips,
                static_cast<unsigned>(r.tiling.packed.NumPackedMips),
                static_cast<unsigned long long>(packedStates.mapped),
                static_cast<unsigned long long>(packedStates.explicitNull),
                static_cast<unsigned long long>(packedStates.neverMapped));
        }
    }

    size_t FindTrackedLocked(ID3D12Resource* resource)
    {
        for (size_t i = 0; i < g_trackedResources.size(); ++i)
        {
            if (g_trackedResources[i].ptr == resource)
            {
                return i;
            }
        }
        return static_cast<size_t>(-1);
    }

    void TrackCreatedResource(
        ID3D12Resource* resource,
        const D3D12_RESOURCE_DESC* desc,
        TrackedKind kind,
        long seq)
    {
        if (resource == nullptr)
        {
            return;
        }
        AcquireSRWLockExclusive(&g_trackLock);
        const size_t existing = FindTrackedLocked(resource);
        if (existing != static_cast<size_t>(-1))
        {
            EmitResourceRollupLines(g_trackedResources[existing]);
            g_trackedResources.erase(g_trackedResources.begin() +
                static_cast<std::ptrdiff_t>(existing));
        }
        TrackedResource entry;
        entry.ptr = resource;
        entry.kind = kind;
        entry.createSeq = seq;
        if (desc != nullptr)
        {
            entry.haveDesc = true;
            entry.desc = *desc;
        }
        else
        {
            entry.desc = resource->GetDesc();
            entry.haveDesc = true;
        }
        TrackedTiling full;
        if (QueryFullTilingInternal(resource, full))
        {
            entry.tiling = std::move(full);
            ResizeTileState(entry);
        }
        g_trackedResources.push_back(std::move(entry));
        ReleaseSRWLockExclusive(&g_trackLock);
    }

    size_t GetOrCreateTrackedLocked(ID3D12Resource* resource, long seq)
    {
        const size_t existing = FindTrackedLocked(resource);
        if (existing != static_cast<size_t>(-1))
        {
            return existing;
        }
        TrackedResource entry;
        entry.ptr = resource;
        entry.createSeq = seq;
        entry.haveDesc = true;
        entry.desc = resource->GetDesc();
        entry.kind = TrackedKind::TiledLayout;
        TrackedTiling full;
        if (QueryFullTilingInternal(resource, full))
        {
            entry.tiling = std::move(full);
            ResizeTileState(entry);
        }
        g_trackedResources.push_back(std::move(entry));
        return g_trackedResources.size() - 1;
    }

    UINT64 EffectiveRangeTileCount(
        UINT index,
        UINT numRanges,
        const UINT* pRangeTileCounts,
        UINT64 totalRegionTiles)
    {
        if (pRangeTileCounts != nullptr)
        {
            return pRangeTileCounts[index];
        }
        return numRanges == 1 ? totalRegionTiles : 1ull;
    }

    bool ComputeTileIndexForCoordinate(
        const TrackedResource& r,
        UINT x,
        UINT y,
        UINT z,
        UINT subresource,
        UINT64& outIndex)
    {
        if (!r.tiling.have || subresource >= r.tiling.subresource.size())
        {
            return false;
        }
        const D3D12_SUBRESOURCE_TILING& entry = r.tiling.subresource[subresource];
        const UINT64 tiles = TiledEntryTileCount(entry);
        if (tiles > 0)
        {
            if (x >= entry.WidthInTiles || y >= entry.HeightInTiles || z >= entry.DepthInTiles)
            {
                return false;
            }
            outIndex = static_cast<UINT64>(entry.StartTileIndexInOverallResource) +
                (static_cast<UINT64>(z) * entry.HeightInTiles + y) * entry.WidthInTiles + x;
            return true;
        }
        if (r.tiling.packed.NumPackedMips > 0 &&
            r.tiling.packed.StartTileIndexInOverallResource != UINT32_MAX)
        {
            outIndex = r.tiling.packed.StartTileIndexInOverallResource;
            return true;
        }
        return false;
    }

    UINT64 RegionTileCount(
        UINT numRegions,
        const D3D12_TILE_REGION_SIZE* pRegionSizes,
        UINT regionIndex,
        UINT64 wholeResourceTiles,
        bool wholeResourceRegion)
    {
        if (wholeResourceRegion)
        {
            return wholeResourceTiles;
        }
        if (pRegionSizes == nullptr)
        {
            return 1;
        }
        const D3D12_TILE_REGION_SIZE& size = pRegionSizes[regionIndex];
        if (size.UseBox)
        {
            const UINT64 boxTiles = static_cast<UINT64>(size.Width) *
                static_cast<UINT64>(size.Height) * static_cast<UINT64>(size.Depth);
            return boxTiles != 0 ? boxTiles : static_cast<UINT64>(size.NumTiles);
        }
        return static_cast<UINT64>(size.NumTiles);
    }

    void TrackUpdateTileMappings(
        ID3D12Resource* resource,
        UINT numRegions,
        const D3D12_TILED_RESOURCE_COORDINATE* pRegionStarts,
        const D3D12_TILE_REGION_SIZE* pRegionSizes,
        UINT numRanges,
        const D3D12_TILE_RANGE_FLAGS* pRangeFlags,
        const UINT* pRangeTileCounts,
        long seq)
    {
        if (resource == nullptr)
        {
            return;
        }
        AcquireSRWLockExclusive(&g_trackLock);
        const size_t index = GetOrCreateTrackedLocked(resource, seq);
        TrackedResource& r = g_trackedResources[index];
        EnsureCompleteTilingLocked(r, resource);

        const bool wholeResourceRegion =
            (numRegions == 1 && pRegionStarts == nullptr && pRegionSizes == nullptr) ||
            numRegions == 0;
        const UINT regionCount = wholeResourceRegion ? 1u : numRegions;

        std::vector<UINT64> regionTiles(regionCount, 0);
        UINT64 totalRegionTiles = 0;
        for (UINT i = 0; i < regionCount; ++i)
        {
            regionTiles[i] = RegionTileCount(
                numRegions, pRegionSizes, i, r.totalTiles, wholeResourceRegion);
            totalRegionTiles += regionTiles[i];
        }

        bool callHasNull = false;
        for (UINT i = 0; i < numRanges; ++i)
        {
            const D3D12_TILE_RANGE_FLAGS flag =
                pRangeFlags != nullptr ? pRangeFlags[i] : D3D12_TILE_RANGE_FLAG_NONE;
            const UINT64 count = EffectiveRangeTileCount(i, numRanges, pRangeTileCounts, totalRegionTiles);
            switch (flag)
            {
            case D3D12_TILE_RANGE_FLAG_NULL:
                ++r.nullRanges;
                r.nullTiles += count;
                callHasNull = true;
                break;
            case D3D12_TILE_RANGE_FLAG_SKIP:
                ++r.skipRanges;
                r.skipTiles += count;
                break;
            case D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE:
                ++r.reuseRanges;
                r.reuseTiles += count;
                break;
            default:
                ++r.noneRanges;
                r.noneTiles += count;
                break;
            }
        }
        ++r.mappingCalls;
        if (r.firstMappingSeq == 0)
        {
            r.firstMappingSeq = seq;
        }
        r.lastMappingSeq = seq;
        if (callHasNull)
        {
            ++r.nullMappingCalls;
            if (r.firstNullMappingSeq == 0)
            {
                r.firstNullMappingSeq = seq;
            }
            r.lastNullMappingSeq = seq;
        }

        UINT rangeIndex = 0;
        UINT64 rangeRemaining = numRanges > 0 ?
            EffectiveRangeTileCount(0, numRanges, pRangeTileCounts, totalRegionTiles) : 0;
        auto consumeTile = [&](UINT64 overallIndex)
        {
            while (rangeIndex < numRanges && rangeRemaining == 0)
            {
                ++rangeIndex;
                if (rangeIndex < numRanges)
                {
                    rangeRemaining = EffectiveRangeTileCount(
                        rangeIndex, numRanges, pRangeTileCounts, totalRegionTiles);
                }
            }
            if (rangeIndex >= numRanges)
            {
                return;
            }
            const D3D12_TILE_RANGE_FLAGS flag = pRangeFlags != nullptr ?
                pRangeFlags[rangeIndex] : D3D12_TILE_RANGE_FLAG_NONE;
            if (flag != D3D12_TILE_RANGE_FLAG_SKIP && overallIndex < r.tileState.size())
            {
                r.tileState[static_cast<size_t>(overallIndex)] =
                    flag == D3D12_TILE_RANGE_FLAG_NULL ? 2 : 1;
            }
            if (rangeRemaining > 0)
            {
                --rangeRemaining;
            }
        };

        for (UINT region = 0; region < regionCount; ++region)
        {
            if (wholeResourceRegion)
            {
                for (UINT64 t = 0; t < regionTiles[region]; ++t)
                {
                    consumeTile(t);
                }
                continue;
            }
            D3D12_TILED_RESOURCE_COORDINATE coord = {};
            if (pRegionStarts != nullptr)
            {
                coord = pRegionStarts[region];
            }
            const D3D12_TILE_REGION_SIZE* size = pRegionSizes != nullptr ? &pRegionSizes[region] : nullptr;
            if (size != nullptr && size->UseBox)
            {
                for (UINT64 local = 0; local < regionTiles[region]; ++local)
                {
                    const UINT w = size->Width;
                    const UINT h = size->Height;
                    const UINT dx = w != 0 ? static_cast<UINT>(local % w) : 0u;
                    const UINT dy = w != 0 ? static_cast<UINT>((local / w) % (h != 0 ? h : 1u)) : 0u;
                    const UINT dz = (w != 0 && h != 0) ? static_cast<UINT>(local / (w * h)) : 0u;
                    UINT64 overall = 0;
                    if (ComputeTileIndexForCoordinate(r,
                        coord.X + dx, coord.Y + dy, coord.Z + dz, coord.Subresource, overall))
                    {
                        consumeTile(overall);
                    }
                    else
                    {
                        consumeTile(local);
                    }
                }
                continue;
            }
            UINT64 startOverall = 0;
            const bool haveStart = ComputeTileIndexForCoordinate(
                r, coord.X, coord.Y, coord.Z, coord.Subresource, startOverall);
            for (UINT64 local = 0; local < regionTiles[region]; ++local)
            {
                consumeTile(haveStart ? startOverall + local : local);
            }
        }
        ReleaseSRWLockExclusive(&g_trackLock);
    }

    void TrackGetResourceTiling(
        ID3D12Resource* resource,
        const UINT* pNumTilesForEntireResource,
        const D3D12_PACKED_MIP_INFO* pPackedMipDesc,
        const D3D12_TILE_SHAPE* pStandardTileShape,
        UINT firstTiling,
        UINT returnedTilings,
        const D3D12_SUBRESOURCE_TILING* pTilings,
        long seq)
    {
        if (resource == nullptr)
        {
            return;
        }
        AcquireSRWLockExclusive(&g_trackLock);
        const size_t index = GetOrCreateTrackedLocked(resource, seq);
        TrackedResource& r = g_trackedResources[index];
        EnsureCompleteTilingLocked(r, resource);
        ++r.getTilingCalls;
        if (r.firstGetTilingSeq == 0)
        {
            r.firstGetTilingSeq = seq;
        }
        r.lastGetTilingSeq = seq;
        MergeTilingResult(r, pNumTilesForEntireResource, pPackedMipDesc,
            pStandardTileShape, firstTiling, returnedTilings, pTilings);
        ReleaseSRWLockExclusive(&g_trackLock);
    }

    void TrackCopyTileMappings(
        ID3D12Resource* dst,
        const D3D12_TILED_RESOURCE_COORDINATE* pDstStart,
        ID3D12Resource* src,
        const D3D12_TILED_RESOURCE_COORDINATE* pSrcStart,
        const D3D12_TILE_REGION_SIZE* pRegionSize,
        long seq)
    {
        if (dst == nullptr)
        {
            return;
        }
        AcquireSRWLockExclusive(&g_trackLock);
        const size_t dstIndex = GetOrCreateTrackedLocked(dst, seq);
        TrackedResource& dstEntry = g_trackedResources[dstIndex];
        EnsureCompleteTilingLocked(dstEntry, dst);
        ++dstEntry.copyTileMappingsCalls;
        if (dstEntry.firstCopyTileMappingsSeq == 0)
        {
            dstEntry.firstCopyTileMappingsSeq = seq;
        }
        dstEntry.lastCopyTileMappingsSeq = seq;

        size_t srcIndex = static_cast<size_t>(-1);
        if (src != nullptr)
        {
            srcIndex = GetOrCreateTrackedLocked(src, seq);
            EnsureCompleteTilingLocked(g_trackedResources[srcIndex], src);
        }
        if (srcIndex == static_cast<size_t>(-1))
        {
            ReleaseSRWLockExclusive(&g_trackLock);
            return;
        }

        D3D12_TILED_RESOURCE_COORDINATE dstStart = pDstStart != nullptr ? *pDstStart :
            D3D12_TILED_RESOURCE_COORDINATE();
        D3D12_TILED_RESOURCE_COORDINATE srcStart = pSrcStart != nullptr ? *pSrcStart :
            D3D12_TILED_RESOURCE_COORDINATE();
        UINT64 dstStartIndex = 0;
        UINT64 srcStartIndex = 0;
        const bool haveDst = ComputeTileIndexForCoordinate(dstEntry,
            dstStart.X, dstStart.Y, dstStart.Z, dstStart.Subresource, dstStartIndex);
        const bool haveSrc = ComputeTileIndexForCoordinate(g_trackedResources[srcIndex],
            srcStart.X, srcStart.Y, srcStart.Z, srcStart.Subresource, srcStartIndex);
        if (!haveDst || !haveSrc)
        {
            ReleaseSRWLockExclusive(&g_trackLock);
            return;
        }
        UINT64 copyTiles = 1;
        if (pRegionSize == nullptr)
        {
            copyTiles = dstEntry.totalTiles > 0 ? dstEntry.totalTiles : 1;
        }
        else if (pRegionSize->UseBox)
        {
            const UINT64 box = static_cast<UINT64>(pRegionSize->Width) *
                static_cast<UINT64>(pRegionSize->Height) * static_cast<UINT64>(pRegionSize->Depth);
            copyTiles = box != 0 ? box : pRegionSize->NumTiles;
        }
        else
        {
            copyTiles = pRegionSize->NumTiles;
        }
        const TrackedResource& srcEntry = g_trackedResources[srcIndex];
        for (UINT64 i = 0; i < copyTiles; ++i)
        {
            const UINT64 di = dstStartIndex + i;
            const UINT64 si = srcStartIndex + i;
            if (di >= dstEntry.tileState.size())
            {
                break;
            }
            const unsigned char state = si < srcEntry.tileState.size() ?
                srcEntry.tileState[static_cast<size_t>(si)] : 0;
            dstEntry.tileState[static_cast<size_t>(di)] = state;
        }
        ReleaseSRWLockExclusive(&g_trackLock);
    }

    void TrackCopyTiles(ID3D12Resource* tiledResource, long seq)
    {
        if (tiledResource == nullptr)
        {
            return;
        }
        AcquireSRWLockExclusive(&g_trackLock);
        const size_t index = GetOrCreateTrackedLocked(tiledResource, seq);
        TrackedResource& r = g_trackedResources[index];
        ++r.copyTilesCalls;
        if (r.firstCopyTilesSeq == 0)
        {
            r.firstCopyTilesSeq = seq;
        }
        r.lastCopyTilesSeq = seq;
        ReleaseSRWLockExclusive(&g_trackLock);
    }

    void EmitAllResourceRollups()
    {
        AcquireSRWLockExclusive(&g_trackLock);
        const size_t count = g_trackedResources.size();
        for (const TrackedResource& r : g_trackedResources)
        {
            EmitResourceRollupLines(r);
        }
        g_trackedResources.clear();
        ReleaseSRWLockExclusive(&g_trackLock);
        ProxyLog(
            L"INFO",
            L"[tiled_trace] rollup.complete resources=%zu",
            count);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateCommandQueue(
        void* self,
        const D3D12_COMMAND_QUEUE_DESC* pDesc,
        REFIID riid,
        void** ppCommandQueue)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateCommandQueueFn original =
            reinterpret_cast<CreateCommandQueueFn>(FindOriginal(vtable, kDeviceCreateCommandQueueSlot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(self, pDesc, riid, ppCommandQueue);
        if (SUCCEEDED(hr) && ppCommandQueue != nullptr && *ppCommandQueue != nullptr)
        {
            PatchQueueVtable(*ppCommandQueue);
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommandQueue hr=0x%08lX queue=0x%p node_mask=0x%X type=%d flags=0x%X",
                NextSequence(),
                static_cast<unsigned long>(hr),
                *ppCommandQueue,
                pDesc != nullptr ? pDesc->NodeMask : 0u,
                pDesc != nullptr ? static_cast<int>(pDesc->Type) : -1,
                pDesc != nullptr ? static_cast<unsigned>(pDesc->Flags) : 0u);
            DescribeQueueDesc(pDesc);
        }
        else
        {
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommandQueue hr=0x%08lX queue=null",
                NextSequence(),
                static_cast<unsigned long>(hr));
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateCommandQueue1(
        void* self,
        const D3D12_COMMAND_QUEUE_DESC* pDesc,
        REFIID CreatorID,
        REFIID riid,
        void** ppCommandQueue)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateCommandQueue1Fn original =
            reinterpret_cast<CreateCommandQueue1Fn>(FindOriginal(vtable, kDevice9CreateCommandQueue1Slot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(self, pDesc, CreatorID, riid, ppCommandQueue);
        if (SUCCEEDED(hr) && ppCommandQueue != nullptr && *ppCommandQueue != nullptr)
        {
            PatchQueueVtable(*ppCommandQueue);
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommandQueue1 hr=0x%08lX queue=0x%p node_mask=0x%X type=%d flags=0x%X",
                NextSequence(),
                static_cast<unsigned long>(hr),
                *ppCommandQueue,
                pDesc != nullptr ? pDesc->NodeMask : 0u,
                pDesc != nullptr ? static_cast<int>(pDesc->Type) : -1,
                pDesc != nullptr ? static_cast<unsigned>(pDesc->Flags) : 0u);
            DescribeQueueDesc(pDesc);
        }
        else
        {
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommandQueue1 hr=0x%08lX queue=null",
                NextSequence(),
                static_cast<unsigned long>(hr));
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateCommandList(
        void* self,
        UINT nodeMask,
        D3D12_COMMAND_LIST_TYPE type,
        ID3D12CommandAllocator* pCommandAllocator,
        ID3D12PipelineState* pInitialState,
        REFIID riid,
        void** ppCommandList)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateCommandListFn original =
            reinterpret_cast<CreateCommandListFn>(FindOriginal(vtable, kDeviceCreateCommandListSlot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(self, nodeMask, type, pCommandAllocator, pInitialState, riid, ppCommandList);
        if (SUCCEEDED(hr) && ppCommandList != nullptr && *ppCommandList != nullptr)
        {
            PatchCommandListVtable(*ppCommandList);
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommandList hr=0x%08lX list=0x%p type=%d node_mask=0x%X",
                NextSequence(),
                static_cast<unsigned long>(hr),
                *ppCommandList,
                static_cast<int>(type),
                nodeMask);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateCommandList1(
        void* self,
        UINT nodeMask,
        D3D12_COMMAND_LIST_TYPE type,
        D3D12_COMMAND_LIST_FLAGS flags,
        REFIID riid,
        void** ppCommandList)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateCommandList1Fn original =
            reinterpret_cast<CreateCommandList1Fn>(FindOriginal(vtable, kDevice4CreateCommandList1Slot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(self, nodeMask, type, flags, riid, ppCommandList);
        if (SUCCEEDED(hr) && ppCommandList != nullptr && *ppCommandList != nullptr)
        {
            PatchCommandListVtable(*ppCommandList);
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommandList1 hr=0x%08lX list=0x%p type=%d flags=0x%X node_mask=0x%X",
                NextSequence(),
                static_cast<unsigned long>(hr),
                *ppCommandList,
                static_cast<int>(type),
                static_cast<unsigned>(flags),
                nodeMask);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateCommittedResource(
        void* self,
        const D3D12_HEAP_PROPERTIES* pHeapProperties,
        D3D12_HEAP_FLAGS HeapFlags,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialResourceState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riidResource,
        void** ppvResource)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateCommittedResourceFn original =
            reinterpret_cast<CreateCommittedResourceFn>(FindOriginal(vtable, kDeviceCreateCommittedResourceSlot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(
            self, pHeapProperties, HeapFlags, pDesc, InitialResourceState,
            pOptimizedClearValue, riidResource, ppvResource);

        /*Committed row-major buffers/textures are not tiled; log only tiled
         *layouts to keep the trace focused while still capturing any tiled path.*/
        if (pDesc != nullptr && IsTiledLayout(pDesc->Layout))
        {
            const long seq = NextSequence();
            wchar_t descText[512] = {};
            FormatDesc(pDesc, descText, _countof(descText));
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommittedResource hr=0x%08lX resource=0x%p state=0x%X desc={%s}",
                seq,
                static_cast<unsigned long>(hr),
                ppvResource != nullptr ? *ppvResource : nullptr,
                static_cast<unsigned>(InitialResourceState),
                descText);
            if (SUCCEEDED(hr) && ppvResource != nullptr && *ppvResource != nullptr)
            {
                TrackCreatedResource(reinterpret_cast<ID3D12Resource*>(*ppvResource),
                    pDesc, TrackedKind::CommittedTiled, seq);
            }
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateCommittedResource2(
        void* self,
        const D3D12_HEAP_PROPERTIES* pHeapProperties,
        D3D12_HEAP_FLAGS HeapFlags,
        const D3D12_RESOURCE_DESC1* pDesc,
        D3D12_RESOURCE_STATES InitialResourceState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        ID3D12ProtectedResourceSession* pProtectedSession,
        REFIID riidResource,
        void** ppvResource)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateCommittedResource2Fn original =
            reinterpret_cast<CreateCommittedResource2Fn>(FindOriginal(vtable, kDevice8CreateCommittedResource2Slot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(
            self, pHeapProperties, HeapFlags, pDesc, InitialResourceState,
            pOptimizedClearValue, pProtectedSession, riidResource, ppvResource);
        if (pDesc != nullptr && IsTiledLayout(pDesc->Layout))
        {
            const long seq = NextSequence();
            wchar_t descText[512] = {};
            FormatDesc1(pDesc, descText, _countof(descText));
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommittedResource2 hr=0x%08lX resource=0x%p state=0x%X desc={%s}",
                seq,
                static_cast<unsigned long>(hr),
                ppvResource != nullptr ? *ppvResource : nullptr,
                static_cast<unsigned>(InitialResourceState),
                descText);
            if (SUCCEEDED(hr) && ppvResource != nullptr && *ppvResource != nullptr)
            {
                TrackCreatedResource(reinterpret_cast<ID3D12Resource*>(*ppvResource),
                    reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc),
                    TrackedKind::CommittedTiled, seq);
            }
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateHeap(
        void* self,
        const D3D12_HEAP_DESC* pDesc,
        REFIID riid,
        void** ppvHeap)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateHeapFn original =
            reinterpret_cast<CreateHeapFn>(FindOriginal(vtable, kDeviceCreateHeapSlot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(self, pDesc, riid, ppvHeap);
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreateHeap hr=0x%08lX heap=0x%p size=%llu alignment=%llu flags=0x%X heap_type=%d",
            NextSequence(),
            static_cast<unsigned long>(hr),
            ppvHeap != nullptr ? *ppvHeap : nullptr,
            pDesc != nullptr ? static_cast<unsigned long long>(pDesc->SizeInBytes) : 0ull,
            pDesc != nullptr ? static_cast<unsigned long long>(pDesc->Alignment) : 0ull,
            pDesc != nullptr ? static_cast<unsigned>(pDesc->Flags) : 0u,
            pDesc != nullptr ? static_cast<int>(pDesc->Properties.Type) : -1);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreatePlacedResource(
        void* self,
        ID3D12Heap* pHeap,
        UINT64 HeapOffset,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreatePlacedResourceFn original =
            reinterpret_cast<CreatePlacedResourceFn>(FindOriginal(vtable, kDeviceCreatePlacedResourceSlot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(
            self, pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
        const long seq = NextSequence();
        wchar_t descText[512] = {};
        FormatDesc(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreatePlacedResource hr=0x%08lX resource=0x%p heap=0x%p heap_offset=%llu state=0x%X desc={%s}",
            seq,
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            pHeap,
            static_cast<unsigned long long>(HeapOffset),
            static_cast<unsigned>(InitialState),
            descText);
        if (SUCCEEDED(hr) && pDesc != nullptr && IsTiledLayout(pDesc->Layout) &&
            ppvResource != nullptr && *ppvResource != nullptr)
        {
            TrackCreatedResource(reinterpret_cast<ID3D12Resource*>(*ppvResource),
                pDesc, TrackedKind::PlacedTiled, seq);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreatePlacedResource1(
        void* self,
        ID3D12Heap* pHeap,
        UINT64 HeapOffset,
        const D3D12_RESOURCE_DESC1* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreatePlacedResource1Fn original =
            reinterpret_cast<CreatePlacedResource1Fn>(FindOriginal(vtable, kDevice8CreatePlacedResource1Slot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(
            self, pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
        const long seq = NextSequence();
        wchar_t descText[512] = {};
        FormatDesc1(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreatePlacedResource1 hr=0x%08lX resource=0x%p heap=0x%p heap_offset=%llu state=0x%X desc={%s}",
            seq,
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            pHeap,
            static_cast<unsigned long long>(HeapOffset),
            static_cast<unsigned>(InitialState),
            descText);
        if (SUCCEEDED(hr) && pDesc != nullptr && IsTiledLayout(pDesc->Layout) &&
            ppvResource != nullptr && *ppvResource != nullptr)
        {
            TrackCreatedResource(reinterpret_cast<ID3D12Resource*>(*ppvResource),
                reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc),
                TrackedKind::PlacedTiled, seq);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateReservedResource(
        void* self,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateReservedResourceFn original =
            reinterpret_cast<CreateReservedResourceFn>(FindOriginal(vtable, kDeviceCreateReservedResourceSlot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(self, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
        const long seq = NextSequence();
        wchar_t descText[512] = {};
        FormatDesc(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreateReservedResource hr=0x%08lX resource=0x%p state=0x%X initial_tiles=UNMAPPED desc={%s}",
            seq,
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            static_cast<unsigned>(InitialState),
            descText);
        if (SUCCEEDED(hr) && ppvResource != nullptr && *ppvResource != nullptr)
        {
            TrackCreatedResource(reinterpret_cast<ID3D12Resource*>(*ppvResource),
                pDesc, TrackedKind::Reserved, seq);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateReservedResource1(
        void* self,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        ID3D12ProtectedResourceSession* pProtectedSession,
        REFIID riid,
        void** ppvResource)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateReservedResource1Fn original =
            reinterpret_cast<CreateReservedResource1Fn>(FindOriginal(vtable, kDevice4CreateReservedResource1Slot));
        if (original == nullptr)
        {
            return E_FAIL;
        }
        const HRESULT hr = original(
            self, pDesc, InitialState, pOptimizedClearValue, pProtectedSession, riid, ppvResource);
        const long seq = NextSequence();
        wchar_t descText[512] = {};
        FormatDesc(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreateReservedResource1 hr=0x%08lX resource=0x%p state=0x%X initial_tiles=UNMAPPED desc={%s}",
            seq,
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            static_cast<unsigned>(InitialState),
            descText);
        if (SUCCEEDED(hr) && ppvResource != nullptr && *ppvResource != nullptr)
        {
            TrackCreatedResource(reinterpret_cast<ID3D12Resource*>(*ppvResource),
                pDesc, TrackedKind::Reserved, seq);
        }
        return hr;
    }

    void STDMETHODCALLTYPE Hook_GetResourceTiling(
        void* self,
        ID3D12Resource* pTiledResource,
        UINT* pNumTilesForEntireResource,
        D3D12_PACKED_MIP_INFO* pPackedMipDesc,
        D3D12_TILE_SHAPE* pStandardTileShapeForNonPackedMips,
        UINT* pNumSubresourceTilings,
        UINT FirstSubresourceTilingToGet,
        D3D12_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        GetResourceTilingFn original =
            reinterpret_cast<GetResourceTilingFn>(FindOriginal(vtable, kDeviceGetResourceTilingSlot));
        if (original == nullptr)
        {
            return;
        }
        const UINT requestedTilings = pNumSubresourceTilings != nullptr ? *pNumSubresourceTilings : 0;
        original(
            self,
            pTiledResource,
            pNumTilesForEntireResource,
            pPackedMipDesc,
            pStandardTileShapeForNonPackedMips,
            pNumSubresourceTilings,
            FirstSubresourceTilingToGet,
            pSubresourceTilingsForNonPackedMips);
        const UINT returnedTilings = pNumSubresourceTilings != nullptr ? *pNumSubresourceTilings : 0;
        const long seq = NextSequence();
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld GetResourceTiling resource=0x%p total_tiles=%u packed_mips=%u packed_tiles=%u standard_tile_shape=%ux%ux%u requested_tilings=%u returned_tilings=%u first_tiling=%u",
            seq,
            pTiledResource,
            pNumTilesForEntireResource != nullptr ? *pNumTilesForEntireResource : 0u,
            pPackedMipDesc != nullptr ? static_cast<unsigned>(pPackedMipDesc->NumPackedMips) : 0u,
            pPackedMipDesc != nullptr ? pPackedMipDesc->NumTilesForPackedMips : 0u,
            pStandardTileShapeForNonPackedMips != nullptr ? pStandardTileShapeForNonPackedMips->WidthInTexels : 0u,
            pStandardTileShapeForNonPackedMips != nullptr ? pStandardTileShapeForNonPackedMips->HeightInTexels : 0u,
            pStandardTileShapeForNonPackedMips != nullptr ? pStandardTileShapeForNonPackedMips->DepthInTexels : 0u,
            requestedTilings,
            returnedTilings,
            FirstSubresourceTilingToGet);
        if (pSubresourceTilingsForNonPackedMips != nullptr && returnedTilings > 0)
        {
            for (UINT i = 0; i < returnedTilings; ++i)
            {
                const D3D12_SUBRESOURCE_TILING& entry = pSubresourceTilingsForNonPackedMips[i];
                const UINT64 tiles = static_cast<UINT64>(entry.WidthInTiles) *
                    static_cast<UINT64>(entry.HeightInTiles) *
                    static_cast<UINT64>(entry.DepthInTiles);
                ProxyLog(
                    L"INFO",
                    L"[tiled_trace] seq=%ld GetResourceTiling.tiling resource=0x%p tiling_index=%u start_tile=%u width_tiles=%u height_tiles=%u depth_tiles=%u tiles=%llu",
                    seq,
                    pTiledResource,
                    FirstSubresourceTilingToGet + i,
                    entry.StartTileIndexInOverallResource,
                    entry.WidthInTiles,
                    static_cast<unsigned>(entry.HeightInTiles),
                    static_cast<unsigned>(entry.DepthInTiles),
                    static_cast<unsigned long long>(tiles));
            }
        }
        TrackGetResourceTiling(
            pTiledResource,
            pNumTilesForEntireResource,
            pPackedMipDesc,
            pStandardTileShapeForNonPackedMips,
            FirstSubresourceTilingToGet,
            returnedTilings,
            pSubresourceTilingsForNonPackedMips,
            seq);
    }

    void STDMETHODCALLTYPE Hook_UpdateTileMappings(
        void* self,
        ID3D12Resource* pResource,
        UINT NumResourceRegions,
        const D3D12_TILED_RESOURCE_COORDINATE* pResourceRegionStartCoordinates,
        const D3D12_TILE_REGION_SIZE* pResourceRegionSizes,
        ID3D12Heap* pHeap,
        UINT NumRanges,
        const D3D12_TILE_RANGE_FLAGS* pRangeFlags,
        const UINT* pHeapRangeStartOffsets,
        const UINT* pRangeTileCounts,
        D3D12_TILE_MAPPING_FLAGS Flags)
    {
        UINT nullRanges = 0;
        UINT skipRanges = 0;
        UINT reuseRanges = 0;
        UINT noneRanges = 0;
        UINT64 nullTiles = 0;
        UINT64 skipTiles = 0;
        UINT64 reuseTiles = 0;
        UINT64 noneTiles = 0;
        for (UINT i = 0; i < NumRanges; ++i)
        {
            const D3D12_TILE_RANGE_FLAGS flag =
                pRangeFlags != nullptr ? pRangeFlags[i] : D3D12_TILE_RANGE_FLAG_NONE;
            const UINT count = pRangeTileCounts != nullptr ? pRangeTileCounts[i] : 0u;
            switch (flag)
            {
            case D3D12_TILE_RANGE_FLAG_NULL:
                ++nullRanges;
                nullTiles += count;
                break;
            case D3D12_TILE_RANGE_FLAG_SKIP:
                ++skipRanges;
                skipTiles += count;
                break;
            case D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE:
                ++reuseRanges;
                reuseTiles += count;
                break;
            default:
                ++noneRanges;
                noneTiles += count;
                break;
            }
        }

        wchar_t resourceDescText[512] = {};
        if (pResource != nullptr)
        {
            const D3D12_RESOURCE_DESC desc = pResource->GetDesc();
            FormatDesc(&desc, resourceDescText, _countof(resourceDescText));
        }
        else
        {
            _snwprintf_s(resourceDescText, _countof(resourceDescText), _TRUNCATE, L"null");
        }

        const long seq = NextSequence();
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld UpdateTileMappings queue=0x%p resource=0x%p heap=0x%p regions=%u ranges=%u mapping_flags=0x%X range_flags_ptr=%d offsets_ptr=%d counts_ptr=%d null_ranges=%u null_tiles=%llu skip_tiles=%llu reuse_tiles=%llu none_tiles=%llu desc={%s}",
            seq,
            self,
            pResource,
            pHeap,
            NumResourceRegions,
            NumRanges,
            static_cast<unsigned>(Flags),
            pRangeFlags != nullptr ? 1 : 0,
            pHeapRangeStartOffsets != nullptr ? 1 : 0,
            pRangeTileCounts != nullptr ? 1 : 0,
            nullRanges,
            static_cast<unsigned long long>(nullTiles),
            static_cast<unsigned long long>(skipTiles),
            static_cast<unsigned long long>(reuseTiles),
            static_cast<unsigned long long>(noneTiles),
            resourceDescText);

        const UINT regionLimit = NumResourceRegions < 8 ? NumResourceRegions : 8;
        for (UINT i = 0; i < regionLimit; ++i)
        {
            if (pResourceRegionStartCoordinates != nullptr)
            {
                DescribeRegion(i, pResourceRegionStartCoordinates[i]);
            }
            if (pResourceRegionSizes != nullptr)
            {
                DescribeRegionSize(i, pResourceRegionSizes[i]);
            }
        }
        if (NumResourceRegions > regionLimit)
        {
            ProxyLog(
                L"INFO",
                L"[tiled_trace]   regions truncated (logged %u of %u)",
                regionLimit,
                NumResourceRegions);
        }

        const UINT rangeLimit = NumRanges < 16 ? NumRanges : 16;
        for (UINT i = 0; i < rangeLimit; ++i)
        {
            const D3D12_TILE_RANGE_FLAGS flag =
                pRangeFlags != nullptr ? pRangeFlags[i] : D3D12_TILE_RANGE_FLAG_NONE;
            const UINT heapOffset = pHeapRangeStartOffsets != nullptr ? pHeapRangeStartOffsets[i] : 0u;
            const UINT tileCount = pRangeTileCounts != nullptr ? pRangeTileCounts[i] : 0u;
            DescribeRange(i, flag, heapOffset, tileCount);
        }
        if (NumRanges > rangeLimit)
        {
            ProxyLog(
                L"INFO",
                L"[tiled_trace]   ranges truncated (logged %u of %u)",
                rangeLimit,
                NumRanges);
        }

        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        UpdateTileMappingsFn original =
            reinterpret_cast<UpdateTileMappingsFn>(FindOriginal(vtable, kQueueUpdateTileMappingsSlot));
        if (original == nullptr)
        {
            ProxyLog(L"WARN", L"[tiled_trace] UpdateTileMappings original slot missing; dropping call");
            return;
        }
        original(
            self,
            pResource,
            NumResourceRegions,
            pResourceRegionStartCoordinates,
            pResourceRegionSizes,
            pHeap,
            NumRanges,
            pRangeFlags,
            pHeapRangeStartOffsets,
            pRangeTileCounts,
            Flags);
        TrackUpdateTileMappings(
            pResource,
            NumResourceRegions,
            pResourceRegionStartCoordinates,
            pResourceRegionSizes,
            NumRanges,
            pRangeFlags,
            pRangeTileCounts,
            seq);
    }

    void STDMETHODCALLTYPE Hook_CopyTileMappings(
        void* self,
        ID3D12Resource* pDstResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pDstRegionStartCoordinate,
        ID3D12Resource* pSrcResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pSrcRegionStartCoordinate,
        const D3D12_TILE_REGION_SIZE* pRegionSize,
        D3D12_TILE_MAPPING_FLAGS Flags)
    {
        const long seq = NextSequence();
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CopyTileMappings queue=0x%p dst=0x%p dst_start=(x=%u y=%u z=%u sub=%u) src=0x%p src_start=(x=%u y=%u z=%u sub=%u) region={use_box=%d w=%u h=%u d=%u num_tiles=%u} mapping_flags=0x%X",
            seq,
            self,
            pDstResource,
            pDstRegionStartCoordinate != nullptr ? pDstRegionStartCoordinate->X : 0u,
            pDstRegionStartCoordinate != nullptr ? pDstRegionStartCoordinate->Y : 0u,
            pDstRegionStartCoordinate != nullptr ? pDstRegionStartCoordinate->Z : 0u,
            pDstRegionStartCoordinate != nullptr ? pDstRegionStartCoordinate->Subresource : 0u,
            pSrcResource,
            pSrcRegionStartCoordinate != nullptr ? pSrcRegionStartCoordinate->X : 0u,
            pSrcRegionStartCoordinate != nullptr ? pSrcRegionStartCoordinate->Y : 0u,
            pSrcRegionStartCoordinate != nullptr ? pSrcRegionStartCoordinate->Z : 0u,
            pSrcRegionStartCoordinate != nullptr ? pSrcRegionStartCoordinate->Subresource : 0u,
            pRegionSize != nullptr ? (pRegionSize->UseBox ? 1 : 0) : 0,
            pRegionSize != nullptr ? pRegionSize->Width : 0u,
            pRegionSize != nullptr ? pRegionSize->Height : 0u,
            pRegionSize != nullptr ? pRegionSize->Depth : 0u,
            pRegionSize != nullptr ? pRegionSize->NumTiles : 0u,
            static_cast<unsigned>(Flags));

        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CopyTileMappingsFn original =
            reinterpret_cast<CopyTileMappingsFn>(FindOriginal(vtable, kQueueCopyTileMappingsSlot));
        if (original == nullptr)
        {
            ProxyLog(L"WARN", L"[tiled_trace] CopyTileMappings original slot missing; dropping call");
            return;
        }
        original(self, pDstResource, pDstRegionStartCoordinate, pSrcResource, pSrcRegionStartCoordinate, pRegionSize, Flags);
        TrackCopyTileMappings(pDstResource, pDstRegionStartCoordinate, pSrcResource,
            pSrcRegionStartCoordinate, pRegionSize, seq);
    }

    void STDMETHODCALLTYPE Hook_CopyTiles(
        void* self,
        ID3D12Resource* pTiledResource,
        const D3D12_TILED_RESOURCE_COORDINATE* pTileRegionStartCoordinate,
        const D3D12_TILE_REGION_SIZE* pTileRegionSize,
        ID3D12Resource* pBuffer,
        UINT64 BufferStartOffsetInBytes,
        D3D12_TILE_COPY_FLAGS Flags)
    {
        const long seq = NextSequence();
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CopyTiles list=0x%p tiled_resource=0x%p start=(x=%u y=%u z=%u sub=%u) region={use_box=%d w=%u h=%u d=%u num_tiles=%u} buffer=0x%p buffer_offset=%llu copy_flags=0x%X",
            seq,
            self,
            pTiledResource,
            pTileRegionStartCoordinate != nullptr ? pTileRegionStartCoordinate->X : 0u,
            pTileRegionStartCoordinate != nullptr ? pTileRegionStartCoordinate->Y : 0u,
            pTileRegionStartCoordinate != nullptr ? pTileRegionStartCoordinate->Z : 0u,
            pTileRegionStartCoordinate != nullptr ? pTileRegionStartCoordinate->Subresource : 0u,
            pTileRegionSize != nullptr ? (pTileRegionSize->UseBox ? 1 : 0) : 0,
            pTileRegionSize != nullptr ? pTileRegionSize->Width : 0u,
            pTileRegionSize != nullptr ? pTileRegionSize->Height : 0u,
            pTileRegionSize != nullptr ? pTileRegionSize->Depth : 0u,
            pTileRegionSize != nullptr ? pTileRegionSize->NumTiles : 0u,
            pBuffer,
            static_cast<unsigned long long>(BufferStartOffsetInBytes),
            static_cast<unsigned>(Flags));

        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CopyTilesFn original =
            reinterpret_cast<CopyTilesFn>(FindOriginal(vtable, kCommandListCopyTilesSlot));
        if (original == nullptr)
        {
            ProxyLog(L"WARN", L"[tiled_trace] CopyTiles original slot missing; dropping call");
            return;
        }
        original(self, pTiledResource, pTileRegionStartCoordinate, pTileRegionSize, pBuffer, BufferStartOffsetInBytes, Flags);
        TrackCopyTiles(pTiledResource, seq);
    }

    bool PatchDeviceVtable(void** vtable)
    {
        if (g_getResourceTilingOriginal == nullptr &&
            vtable[kDeviceGetResourceTilingSlot] != nullptr)
        {
            g_getResourceTilingOriginal =
                reinterpret_cast<GetResourceTilingFn>(vtable[kDeviceGetResourceTilingSlot]);
        }
        bool ok = true;
        ok = PatchSlot(vtable, kDeviceCreateCommandQueueSlot, reinterpret_cast<void*>(&Hook_CreateCommandQueue)) && ok;
        ok = PatchSlot(vtable, kDeviceCreateCommandListSlot, reinterpret_cast<void*>(&Hook_CreateCommandList)) && ok;
        ok = PatchSlot(vtable, kDeviceCreateCommittedResourceSlot, reinterpret_cast<void*>(&Hook_CreateCommittedResource)) && ok;
        ok = PatchSlot(vtable, kDeviceCreateHeapSlot, reinterpret_cast<void*>(&Hook_CreateHeap)) && ok;
        ok = PatchSlot(vtable, kDeviceCreatePlacedResourceSlot, reinterpret_cast<void*>(&Hook_CreatePlacedResource)) && ok;
        ok = PatchSlot(vtable, kDeviceCreateReservedResourceSlot, reinterpret_cast<void*>(&Hook_CreateReservedResource)) && ok;
        ok = PatchSlot(vtable, kDeviceGetResourceTilingSlot, reinterpret_cast<void*>(&Hook_GetResourceTiling)) && ok;
        return ok;
    }

    bool PatchVersionedDeviceSlots(void* device)
    {
        bool ok = true;
        void* queried = nullptr;

        if (SUCCEEDED(static_cast<IUnknown*>(device)->QueryInterface(
                __uuidof(ID3D12Device4), &queried)) && queried != nullptr)
        {
            void** versionedVtable = *reinterpret_cast<void***>(queried);
            ok = PatchSlot(versionedVtable, kDevice4CreateCommandList1Slot, reinterpret_cast<void*>(&Hook_CreateCommandList1)) && ok;
            ok = PatchSlot(versionedVtable, kDevice4CreateReservedResource1Slot, reinterpret_cast<void*>(&Hook_CreateReservedResource1)) && ok;
            static_cast<IUnknown*>(queried)->Release();
        }

        queried = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(device)->QueryInterface(
                __uuidof(ID3D12Device8), &queried)) && queried != nullptr)
        {
            void** versionedVtable = *reinterpret_cast<void***>(queried);
            ok = PatchSlot(versionedVtable, kDevice8CreateCommittedResource2Slot, reinterpret_cast<void*>(&Hook_CreateCommittedResource2)) && ok;
            ok = PatchSlot(versionedVtable, kDevice8CreatePlacedResource1Slot, reinterpret_cast<void*>(&Hook_CreatePlacedResource1)) && ok;
            static_cast<IUnknown*>(queried)->Release();
        }

        queried = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(device)->QueryInterface(
                __uuidof(ID3D12Device9), &queried)) && queried != nullptr)
        {
            void** versionedVtable = *reinterpret_cast<void***>(queried);
            ok = PatchSlot(versionedVtable, kDevice9CreateCommandQueue1Slot, reinterpret_cast<void*>(&Hook_CreateCommandQueue1)) && ok;
            static_cast<IUnknown*>(queried)->Release();
        }
        return ok;
    }
}

bool ProxyTiledTraceEnabled()
{
    return ProxyGetConfig().caps.tiledTrace;
}

bool ProxyTiledInstallDeviceHook(void* device)
{
    if (device == nullptr)
    {
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(device);
    if (vtable == nullptr)
    {
        return false;
    }

    AcquireSRWLockExclusive(&g_hookLock);
    bool alreadyPatched = false;
    for (const PatchedSlot& entry : g_patchedSlots)
    {
        if (entry.vtable == vtable && entry.slot == kDeviceCreateReservedResourceSlot)
        {
            alreadyPatched = true;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_hookLock);
    if (alreadyPatched)
    {
        return true;
    }

    bool ok = PatchDeviceVtable(vtable);
    const bool versionedOk = PatchVersionedDeviceSlots(device);
    return ok && versionedOk;
}

void ProxyTiledUninstallAll()
{
    bool hadTiledHooks = false;
    AcquireSRWLockExclusive(&g_hookLock);
    for (const PatchedSlot& entry : g_patchedSlots)
    {
        hadTiledHooks = true;
        DWORD oldProtect = 0;
        if (VirtualProtect(&entry.vtable[entry.slot], sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            entry.vtable[entry.slot] = entry.original;
            DWORD restoreProtect = 0;
            VirtualProtect(&entry.vtable[entry.slot], sizeof(void*), oldProtect, &restoreProtect);
        }
    }
    g_patchedSlots.clear();
    ReleaseSRWLockExclusive(&g_hookLock);
    if (hadTiledHooks)
    {
        EmitAllResourceRollups();
    }
}
