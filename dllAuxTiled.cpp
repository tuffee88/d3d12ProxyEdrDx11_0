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
            wchar_t descText[512] = {};
            FormatDesc(pDesc, descText, _countof(descText));
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommittedResource hr=0x%08lX resource=0x%p state=0x%X desc={%s}",
                NextSequence(),
                static_cast<unsigned long>(hr),
                ppvResource != nullptr ? *ppvResource : nullptr,
                static_cast<unsigned>(InitialResourceState),
                descText);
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
            wchar_t descText[512] = {};
            FormatDesc1(pDesc, descText, _countof(descText));
            ProxyLog(
                L"INFO",
                L"[tiled_trace] seq=%ld CreateCommittedResource2 hr=0x%08lX resource=0x%p state=0x%X desc={%s}",
                NextSequence(),
                static_cast<unsigned long>(hr),
                ppvResource != nullptr ? *ppvResource : nullptr,
                static_cast<unsigned>(InitialResourceState),
                descText);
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
        wchar_t descText[512] = {};
        FormatDesc(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreatePlacedResource hr=0x%08lX resource=0x%p heap=0x%p heap_offset=%llu state=0x%X desc={%s}",
            NextSequence(),
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            pHeap,
            static_cast<unsigned long long>(HeapOffset),
            static_cast<unsigned>(InitialState),
            descText);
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
        wchar_t descText[512] = {};
        FormatDesc1(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreatePlacedResource1 hr=0x%08lX resource=0x%p heap=0x%p heap_offset=%llu state=0x%X desc={%s}",
            NextSequence(),
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            pHeap,
            static_cast<unsigned long long>(HeapOffset),
            static_cast<unsigned>(InitialState),
            descText);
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
        wchar_t descText[512] = {};
        FormatDesc(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreateReservedResource hr=0x%08lX resource=0x%p state=0x%X initial_tiles=UNMAPPED desc={%s}",
            NextSequence(),
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            static_cast<unsigned>(InitialState),
            descText);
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
        wchar_t descText[512] = {};
        FormatDesc(pDesc, descText, _countof(descText));
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CreateReservedResource1 hr=0x%08lX resource=0x%p state=0x%X initial_tiles=UNMAPPED desc={%s}",
            NextSequence(),
            static_cast<unsigned long>(hr),
            ppvResource != nullptr ? *ppvResource : nullptr,
            static_cast<unsigned>(InitialState),
            descText);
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
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld GetResourceTiling resource=0x%p total_tiles=%u packed_mips=%u packed_tiles=%u standard_tile_shape=%ux%ux%u requested_tilings=%u returned_tilings=%u first_tiling=%u",
            NextSequence(),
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

        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld UpdateTileMappings queue=0x%p resource=0x%p heap=0x%p regions=%u ranges=%u mapping_flags=0x%X range_flags_ptr=%d offsets_ptr=%d counts_ptr=%d null_ranges=%u null_tiles=%llu skip_tiles=%llu reuse_tiles=%llu none_tiles=%llu desc={%s}",
            NextSequence(),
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
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CopyTileMappings queue=0x%p dst=0x%p dst_start=(x=%u y=%u z=%u sub=%u) src=0x%p src_start=(x=%u y=%u z=%u sub=%u) region={use_box=%d w=%u h=%u d=%u num_tiles=%u} mapping_flags=0x%X",
            NextSequence(),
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
        ProxyLog(
            L"INFO",
            L"[tiled_trace] seq=%ld CopyTiles list=0x%p tiled_resource=0x%p start=(x=%u y=%u z=%u sub=%u) region={use_box=%d w=%u h=%u d=%u num_tiles=%u} buffer=0x%p buffer_offset=%llu copy_flags=0x%X",
            NextSequence(),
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
    }

    bool PatchDeviceVtable(void** vtable)
    {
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
    AcquireSRWLockExclusive(&g_hookLock);
    for (const PatchedSlot& entry : g_patchedSlots)
    {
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
}
