#pragma once

#include <cstddef>
#include <string>

#include <snappy.h>
#include <steam/steamnetworkingtypes.h>

namespace TiltedPhoques
{
    // Account for the leading envelope byte in the outbound size limit.
    inline constexpr size_t kMaxClientPayloadSize = k_cbMaxSteamNetworkingSocketsMessageSizeSend - 1;
    // Server messages may serialize to one MiB before being compressed for transport.
    inline constexpr size_t kMaxServerPayloadSize = (1u << 20) - 1;

    inline bool DecodeCompressedPayload(const char* apData, size_t aSize, size_t aLimit, std::string& aPayload) noexcept
    {
        size_t decodedSize{};
        return snappy::GetUncompressedLength(apData, aSize, &decodedSize) &&
            decodedSize != 0 && decodedSize <= aLimit &&
            snappy::Uncompress(apData, aSize, &aPayload) && aPayload.size() == decodedSize;
    }
}
