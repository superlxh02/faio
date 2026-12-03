module;

#include <faio/net/address.hpp>
#include <faio/net/local.hpp>
#include <faio/net/tcp.hpp>
#include <faio/net/udp.hpp>

export module faio.net;
export import faio.io;

export namespace faio::net {
using ::faio::net::datagram_message_t;
using ::faio::net::datagram_send_t;
using ::faio::net::HostPort;
using ::faio::net::Ipv4Addr;
using ::faio::net::Ipv6Addr;
using ::faio::net::owned_datagram_t;
using ::faio::net::Endpoint;
using ::faio::net::TcpListener;
using ::faio::net::TcpSocket;
using ::faio::net::TcpStream;
using ::faio::net::UdpDatagram;
using ::faio::net::UdpSocket;
using ::faio::net::accept_options_t;
using ::faio::net::AcceptPlacement;
using ::faio::net::lookup_host;
using ::faio::net::OwnedNativeSocket;
}  // namespace faio::net

#if !defined(_WIN32)
export namespace faio::net::unix {
using ::faio::net::unix::peer_credentials_t;
using ::faio::net::unix::Endpoint;
using ::faio::net::unix::UnixDatagram;
using ::faio::net::unix::UnixListener;
using ::faio::net::unix::UnixSocket;
using ::faio::net::unix::UnixStream;
}  // namespace faio::net::unix
#endif

#if !defined(_WIN32)
export namespace faio::net::unix::pipe {
using ::faio::net::unix::pipe::Receiver;
using ::faio::net::unix::pipe::Sender;
using ::faio::net::unix::pipe::OwnedNativeFd;
using ::faio::net::unix::pipe::pair;
}  // namespace faio::net::unix::pipe
#endif
