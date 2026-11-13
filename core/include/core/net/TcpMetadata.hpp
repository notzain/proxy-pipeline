#pragma once

#include "backend/message/MetadataTraits.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <cstdint>
#include <netinet/in.h>
#include <tuple>

namespace Core::Net {

/**
 * @brief Network transport metadata captured by TCP Ingress and restored at TCP Egress.
 *
 * All IP and port numbers are stored in network byte order (big-endian).
 */
struct alignas(4) TcpMetadata {
    std::uint32_t srcIp { 0 }; ///< Originating client IPv4 address (network byte order)
    std::uint16_t srcPort { 0 }; ///< Originating client TCP port (network byte order)
    std::uint16_t dstPort { 0 }; ///< Target / ingress TCP port (network byte order)
    std::uint32_t dstIp { 0 }; ///< Target / ingress IPv4 address (network byte order)
    std::uint8_t srcIpv6[16] { 0 }; ///< Originating client IPv6 address (when addressFamily == 6)
    std::uint8_t dstIpv6[16] { 0 }; ///< Target / ingress IPv6 address (when addressFamily == 6)
    std::uint8_t addressFamily { 4 }; ///< 4 for IPv4 (default), 6 for IPv6
    std::uint8_t framingMode { 0 }; ///< Framing mode (0=Auto, 1=LengthPrefixed, 2=Delimiter, 3=Raw, 4=Envelope)
    std::uint8_t reserved[2] { 0 }; ///< Alignment padding
};

static_assert(sizeof(TcpMetadata) == 48, "TcpMetadata must be exactly 48 bytes");

} // namespace Core::Net

namespace Core::Serialization {

template <>
struct TypeTraits<Core::Net::TcpMetadata> {
    static constexpr bool isReflected = true;
    static constexpr auto fields()
    {
        return std::make_tuple(
            Core::Serialization::field("src_ip", &Core::Net::TcpMetadata::srcIp),
            Core::Serialization::field("src_port", &Core::Net::TcpMetadata::srcPort),
            Core::Serialization::field("dst_port", &Core::Net::TcpMetadata::dstPort),
            Core::Serialization::field("dst_ip", &Core::Net::TcpMetadata::dstIp),
            Core::Serialization::field("address_family", &Core::Net::TcpMetadata::addressFamily),
            Core::Serialization::field("framing_mode", &Core::Net::TcpMetadata::framingMode));
    }
};

} // namespace Core::Serialization

namespace Backend {

template <>
struct MetadataTraits<Core::Net::TcpMetadata> {
    static constexpr bool isRegistered = true;
    static constexpr ProtocolId protocol { static_cast<std::uint8_t>(IPPROTO_TCP) };
};

} // namespace Backend
