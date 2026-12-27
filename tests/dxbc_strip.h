#pragma once
/*
 * Minimal DXBC container inspection + SFI0-strip/rehash helpers for the
 * standalone typed-load triangle demo (triangle_demo.cpp).
 *
 * These are the same algorithms as the probe-only SFI0-strip experiment in
 * tests/caps_probe.cpp (tests/caps_probe_sfi0_design.md /
 * tests/caps_probe_sfi0_findings.md):
 *   - ParseDxbcChunks: walk the DXBC chunk table (FourCC list at header+32).
 *   - DxbcChecksum: the DXBC container hash. It is an MD5 over bytes [20,size)
 *     with the quirky vkd3d_compute_dxbc_checksum padding:
 *       numBits  = payloadLength * 8
 *       numBits2 = (numBits >> 2) | 1
 *     and a serialized chaining state instead of a normal final MD5 padding.
 *     The 16-byte checksum lives at offset 4 of the DXBC header.
 *   - ReadSfi0Info: locate the SFI0 chunk and read its 32-bit flags word at
 *     payload offset 8. Bit 0x800 is TYPED_UAV_LOAD_ADDITIONAL_FORMATS; the
 *     runtime checks it after validating the container checksum.
 *   - StripSfi0Rehash: clear bit 0x800 in SFI0 and recompute the container
 *     checksum. This produces the "wrong lowering" blob used by demo mode 2:
 *     accepted by the K6000 UMD, which then executes the degraded raw-dword
 *     load path (first component raw, rest 0/0/1).
 *
 * These are demo helpers only; no proxy code is involved.
 */

#include <Windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

namespace dxbc
{
    // kSfi0TypedUavAdditionalFormats: required for non-baseline typed UAV loads
    // (multi-component 32-bit vectors, sub-32-bit formats).
    const UINT32 kSfi0TypedUavAdditionalFormats = 0x800u;

    struct Chunk
    {
        char fourcc[5];
        UINT offset; // offset of the 8-byte chunk header (FourCC + size)
        UINT size;   // payload size, excluding the 8-byte header
    };

    inline bool ParseChunks(const BYTE* data, size_t size, std::vector<Chunk>& chunks, std::string& err)
    {
        chunks.clear();
        if (size < 32)
        {
            err = "blob smaller than DXBC header";
            return false;
        }
        if (memcmp(data, "DXBC", 4) != 0)
        {
            err = "missing DXBC magic";
            return false;
        }
        UINT total = 0;
        UINT count = 0;
        memcpy(&total, data + 24, 4);
        memcpy(&count, data + 28, 4);
        if (total < 32 || total > size)
        {
            err = "DXBC total size inconsistent with blob size";
            return false;
        }
        if (count > 64 || 32u + 4u * count > total)
        {
            err = "DXBC chunk count invalid for total size";
            return false;
        }
        for (UINT i = 0; i < count; ++i)
        {
            UINT off = 0;
            memcpy(&off, data + 32 + 4 * i, 4);
            if (off < 32 + 4 * count || off + 8 > total)
            {
                err = "DXBC chunk offset out of range";
                return false;
            }
            UINT sz = 0;
            memcpy(&sz, data + off + 4, 4);
            if (static_cast<UINT64>(off) + 8 + sz > total)
            {
                err = "DXBC chunk size out of range";
                return false;
            }
            Chunk c = {};
            memcpy(c.fourcc, data + off, 4);
            c.fourcc[4] = '\0';
            c.offset = off;
            c.size = sz;
            chunks.push_back(c);
        }
        return true;
    }

    // Minimal streaming MD5 (RFC 1321) used for the DXBC container checksum.
    struct Md5
    {
        UINT32 state[4];
        UINT64 byteCount;
        BYTE buffer[64];
        UINT buffered;

        static UINT32 RotateLeft(UINT32 x, UINT32 n)
        {
            return (x << n) | (x >> (32 - n));
        }

        void Init()
        {
            state[0] = 0x67452301u;
            state[1] = 0xEFCDAB89u;
            state[2] = 0x98BADCFEu;
            state[3] = 0x10325476u;
            byteCount = 0;
            buffered = 0;
        }

        void Transform(const BYTE block[64])
        {
            static const UINT32 k[64] =
            {
                0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
                0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
                0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
                0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
                0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
                0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
                0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
                0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
                0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
                0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
                0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
                0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
                0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
                0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
                0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
                0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
            };
            static const UINT32 s[64] =
            {
                7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
            };
            UINT32 m[16];
            for (int i = 0; i < 16; ++i)
            {
                memcpy(&m[i], block + 4 * i, 4);
            }
            UINT32 a = state[0], b = state[1], c = state[2], d = state[3];
            for (UINT i = 0; i < 64; ++i)
            {
                UINT32 f = 0;
                UINT g = 0;
                if (i < 16)
                {
                    f = (b & c) | (~b & d);
                    g = i;
                }
                else if (i < 32)
                {
                    f = (d & b) | (~d & c);
                    g = (5 * i + 1) & 15;
                }
                else if (i < 48)
                {
                    f = b ^ c ^ d;
                    g = (3 * i + 5) & 15;
                }
                else
                {
                    f = c ^ (b | ~d);
                    g = (7 * i) & 15;
                }
                const UINT32 tmp = d;
                d = c;
                c = b;
                b = b + RotateLeft(a + f + k[i] + m[g], s[i]);
                a = tmp;
            }
            state[0] += a;
            state[1] += b;
            state[2] += c;
            state[3] += d;
        }

        void Update(const void* data, size_t len)
        {
            const BYTE* p = static_cast<const BYTE*>(data);
            byteCount += len;
            if (buffered > 0)
            {
                const size_t take = (64 - buffered) < len ? (64 - buffered) : len;
                memcpy(buffer + buffered, p, take);
                buffered += static_cast<UINT>(take);
                p += take;
                len -= take;
                if (buffered == 64)
                {
                    Transform(buffer);
                    buffered = 0;
                }
            }
            while (len >= 64)
            {
                Transform(p);
                p += 64;
                len -= 64;
            }
            if (len > 0)
            {
                memcpy(buffer, p, len);
                buffered = static_cast<UINT>(len);
            }
        }

        // The DXBC checksum supplies its own quirky padding to a block boundary,
        // so this serializes the chaining state without adding MD5's padding.
        void DigestState(BYTE out[16]) const
        {
            for (int i = 0; i < 4; ++i)
            {
                out[4 * i + 0] = static_cast<BYTE>(state[i] & 0xFF);
                out[4 * i + 1] = static_cast<BYTE>((state[i] >> 8) & 0xFF);
                out[4 * i + 2] = static_cast<BYTE>((state[i] >> 16) & 0xFF);
                out[4 * i + 3] = static_cast<BYTE>((state[i] >> 24) & 0xFF);
            }
        }
    };

    // DXBC container checksum (same quirky MD5 padding as vkd3d_compute_dxbc_checksum):
    // hash bytes [20, size) with num_bits = length*8 and num_bits2 = (num_bits >> 2) | 1.
    inline void Checksum(const BYTE* dxbc, size_t size, BYTE out[16])
    {
        const size_t payloadOffset = 20;
        if (size <= payloadOffset)
        {
            memset(out, 0, 16);
            return;
        }
        const size_t length = size - payloadOffset;
        const UINT32 numBits = static_cast<UINT32>(length * 8);
        const UINT32 numBits2 = (numBits >> 2) | 1u;
        const size_t leftover = length % 64;

        Md5 md5;
        md5.Init();
        md5.Update(dxbc + payloadOffset, length - leftover);
        const BYTE* rest = dxbc + payloadOffset + length - leftover;
        if (leftover >= 56)
        {
            md5.Update(rest, leftover);
            BYTE block[64] = {};
            block[0] = 0x80;
            md5.Update(block, 64 - leftover);
            memset(block, 0, sizeof(block));
            memcpy(block, &numBits, 4);
            memcpy(block + 60, &numBits2, 4);
            md5.Update(block, 64);
        }
        else
        {
            md5.Update(&numBits, 4);
            if (leftover > 0)
            {
                md5.Update(rest, leftover);
            }
            const size_t paddingBytes = 64 - leftover - 4;
            BYTE block[64] = {};
            block[0] = 0x80;
            memcpy(block + paddingBytes - 4, &numBits2, 4);
            md5.Update(block, paddingBytes);
        }
        md5.DigestState(out);
    }

    struct Sfi0Info
    {
        bool present = false;
        UINT32 flags = 0;
        bool checksumValid = false;
        std::string err;
    };

    inline Sfi0Info ReadSfi0Info(const BYTE* data, size_t size)
    {
        Sfi0Info info;
        std::vector<Chunk> chunks;
        if (!ParseChunks(data, size, chunks, info.err))
        {
            return info;
        }
        for (const Chunk& c : chunks)
        {
            if (strcmp(c.fourcc, "SFI0") == 0)
            {
                info.present = true;
                if (c.size >= 8)
                {
                    memcpy(&info.flags, data + c.offset + 8, 4);
                }
                break;
            }
        }
        BYTE calc[16] = {};
        Checksum(data, size, calc);
        info.checksumValid = memcmp(calc, data + 4, 16) == 0;
        return info;
    }

    struct StripResult
    {
        bool ok = false;
        std::string err;
        std::vector<BYTE> bytes;
        bool origChecksumValid = false;
        bool origSfi0Present = false;
        UINT32 origFlags = 0;
        UINT32 patchedFlags = 0;
        bool patchedChecksumValid = false;
        long long patchByteOffset = -1; // offset of the flags DWORD that changed
    };

    // Clears SFI0 bit 0x800 and recomputes the DXBC checksum. This mirrors the
    // probe's "strip_rehash" mode: without the checksum recompute the runtime
    // rejects the blob as corrupt (debug 322); with it, K6000 accepts the PSO
    // and executes the degraded raw-dword load path.
    inline StripResult StripSfi0Rehash(const BYTE* data, size_t size)
    {
        StripResult r;
        r.bytes.assign(data, data + size);
        const Sfi0Info orig = ReadSfi0Info(data, size);
        if (!orig.err.empty())
        {
            r.err = orig.err;
            return r;
        }
        r.origChecksumValid = orig.checksumValid;
        r.origSfi0Present = orig.present;
        r.origFlags = orig.flags;
        if (!orig.present)
        {
            r.err = "original blob has no SFI0 chunk";
            return r;
        }
        if ((orig.flags & kSfi0TypedUavAdditionalFormats) == 0)
        {
            r.err = "original SFI0 flags do not carry 0x800";
            return r;
        }

        std::vector<Chunk> chunks;
        std::string err;
        if (!ParseChunks(data, size, chunks, err))
        {
            r.err = err;
            return r;
        }
        for (const Chunk& c : chunks)
        {
            if (strcmp(c.fourcc, "SFI0") == 0)
            {
                if (c.size < 8)
                {
                    r.err = "SFI0 payload too small";
                    return r;
                }
                r.patchByteOffset = static_cast<long long>(c.offset) + 8;
                break;
            }
        }
        r.patchedFlags = orig.flags & ~kSfi0TypedUavAdditionalFormats;
        memcpy(r.bytes.data() + r.patchByteOffset, &r.patchedFlags, 4);

        BYTE checksum[16] = {};
        Checksum(r.bytes.data(), r.bytes.size(), checksum);
        memcpy(r.bytes.data() + 4, checksum, 16);

        BYTE verify[16] = {};
        Checksum(r.bytes.data(), r.bytes.size(), verify);
        r.patchedChecksumValid = memcmp(verify, r.bytes.data() + 4, 16) == 0;
        if (!r.patchedChecksumValid)
        {
            r.err = "recomputed checksum did not verify";
            return r;
        }
        r.ok = true;
        return r;
    }
}
