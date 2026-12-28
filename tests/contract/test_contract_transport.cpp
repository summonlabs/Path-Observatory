// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// The transport, one case for each promise that was once broken.

#include "contract_support.hpp"

#include "pathobs/transport.hpp"

#include <span>
#include <string_view>

using namespace contract;

PATHOBS_TEST(transport, a_stream_with_an_unknown_frame_is_closed) {
  auto server = transport::TransportServer::start({});
  REQUIRE(server.has_value());
  auto peer = net::Socket::connect_loopback(server.value().port());
  REQUIRE(peer.has_value());
  auto channel = server.value().accept();
  REQUIRE(channel.has_value());
  // The payload of the unknown frame is itself a frame. A reader that goes on
  // behind the unknown header takes it for one.
  const std::string_view text = "smuggled";
  const std::vector<std::byte> inner = transport::encode_frame(
      transport::FrameType::Evidence, 0,
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size()));
  std::vector<std::byte> outer = transport::encode_frame(transport::FrameType::Evidence, 0, inner);
  outer[6] = std::byte{77};
  REQUIRE(peer.value().send_all(outer).has_value());
  const auto unknown = channel.value().receive();
  REQUIRE(!unknown.has_value());
  CHECK(unknown.error().code == ErrorCode::ProtocolViolation);
  CHECK(!channel.value().receive().has_value());
}

PATHOBS_TEST(transport, a_refused_connection_is_not_called_a_timeout) {
  std::uint16_t port = 0;
  {
    auto server = transport::TransportServer::start({});
    REQUIRE(server.has_value());
    port = server.value().port();
  }
  const auto channel = transport::connect(port, default_limits());
  REQUIRE(!channel.has_value());
  CHECK_NE(channel.error().message, std::string("connect() timed out"));
}
