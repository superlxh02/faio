/**
 * @file faio/detail/net/udp.hpp
 * @brief UDP 入口。
 */
#pragma once
#include "faio/detail/net/address.hpp"
#include "faio/detail/net/resolver.hpp"
#include "faio/detail/net/udp/socket.hpp"

namespace faio::net {
using OwnedNativeSocket = detail::OwnedNativeSocket;
using UdpSocket = detail::UdpSocket;
using UdpDatagram = detail::UdpDatagram;
using datagram_message_t = detail::datagram_message_t<detail::Endpoint>;
using owned_datagram_t = detail::owned_datagram_t<detail::Endpoint>;
using datagram_send_t = detail::datagram_send_t<detail::Endpoint>;
}  // namespace faio::net
