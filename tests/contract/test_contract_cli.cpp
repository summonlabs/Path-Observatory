// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// The programs, one case for each promise that was once broken.

#include "contract_support.hpp"
#include "test_paths.hpp"

#include "pathobs/codec.hpp"
#include "pathobs/json.hpp"
#include "pathobs/transport.hpp"

#include <cstdio>
#include <cstdlib>
#include <span>
#include <string_view>

using namespace contract;

namespace {

std::FILE* open_pipe(const std::string& command) {
#if defined(_WIN32)
  return ::_popen(command.c_str(), "r");
#else
  return ::popen(command.c_str(), "r");
#endif
}

int close_pipe(std::FILE* pipe) {
#if defined(_WIN32)
  return ::_pclose(pipe);
#else
  return ::pclose(pipe);
#endif
}

std::string command_line(const std::string& arguments) {
  const std::string command = std::string("\"") + PATHOBS_CLI_EXECUTABLE + "\" " + arguments;
#if defined(_WIN32)
  // The command interpreter takes one pair of quotes away.
  return "\"" + command + "\"";
#else
  return command;
#endif
}

struct Run {
  bool succeeded{false};
  std::string output;
};

Run run(const std::string& arguments) {
  Run out;
  std::FILE* pipe = open_pipe(command_line(arguments));
  if (pipe == nullptr) {
    FAIL_WITH("the program could not be started");
    return out;
  }
  char buffer[4096]{};
  for (std::size_t read = 0; (read = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0;) {
    out.output.append(buffer, read);
  }
  out.succeeded = close_pipe(pipe) == 0;
  return out;
}

std::string store_option(const Directory& directory) {
  return "--store \"" + directory.file("cli.pob").string() + "\"";
}

} // namespace

PATHOBS_TEST(cli, an_export_is_a_document) {
  const Directory directory;
  REQUIRE(run("ingest " + store_option(directory)).succeeded);
  const Run exported = run("export " + store_option(directory));
  REQUIRE(exported.succeeded);
  const auto document = JsonValue::parse(exported.output, default_limits());
  REQUIRE(document.has_value());
  CHECK(document.value().find("recovery") != nullptr);
  const JsonValue* records = document.value().find("records");
  REQUIRE(records != nullptr);
  CHECK(records->size() > 0);
}

PATHOBS_TEST(cli, an_export_does_not_invent_a_device) {
  const Directory directory;
  REQUIRE(run("ingest --diverge " + store_option(directory)).succeeded);
  const Run exported = run("export " + store_option(directory));
  REQUIRE(exported.succeeded);
  CHECK(exported.output.find("device_mismatch") != std::string::npos);
  CHECK(exported.output.find("\"expected_device\":0") == std::string::npos);
}

PATHOBS_TEST(cli, a_number_that_is_none_is_refused) {
  CHECK(run("compare --hops 4").succeeded);
  CHECK(!run("compare --hops 4x").succeeded);
  CHECK(!run("compare --hops 4294967300").succeeded);
  CHECK(!run("compare --seed").succeeded);
}

PATHOBS_TEST(cli, a_broken_evidence_frame_is_answered) {
  std::FILE* pipe = open_pipe(command_line("serve --port 0 --count 1"));
  REQUIRE(pipe != nullptr);
  char line[256]{};
  REQUIRE(std::fgets(line, static_cast<int>(sizeof(line)), pipe) != nullptr);
  const std::string greeting = line;
  const std::size_t colon = greeting.rfind(':');
  REQUIRE(colon != std::string::npos);
  const auto port = static_cast<std::uint16_t>(std::strtoul(greeting.c_str() + colon + 1, nullptr, 10));
  auto connected = transport::connect(port, default_limits());
  REQUIRE(connected.has_value());
  transport::FramedChannel channel = std::move(connected).value();
  const std::string_view text = "no evidence";
  REQUIRE(channel
              .send(transport::FrameType::Evidence,
                    std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()),
                                               text.size()))
              .has_value());
  const auto answer = channel.receive();
  REQUIRE(answer.has_value());
  CHECK_EQ(answer.value().type, transport::FrameType::Ack);
  CHECK_EQ(std::string(reinterpret_cast<const char*>(answer.value().payload.data()),
                       answer.value().payload.size()),
           std::string("rejected"));
  CHECK(channel.send(transport::FrameType::Bye, {}).has_value());
  channel.close();
  while (std::fgets(line, static_cast<int>(sizeof(line)), pipe) != nullptr) {
  }
  CHECK_EQ(close_pipe(pipe), 0);
}
