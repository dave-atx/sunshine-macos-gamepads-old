/**
 * @file tests/unit/platform/macos/test_ojd_gamepad.cpp
 * @brief Unit tests for src/platform/macos/ojd_gamepad.*.
 */
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <atomic>
  #include <chrono>
  #include <filesystem>
  #include <mutex>
  #include <string>
  #include <thread>
  #include <vector>

  // platform includes
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/un.h>
  #include <unistd.h>

  // lib includes
  #include <nlohmann/json.hpp>

  // local includes
  #include <src/platform/macos/ojd_gamepad.h>

namespace {
  using namespace std::chrono_literals;
  using json = nlohmann::json;
  using platf::ojd::rumble_t;

  /// The nonce from OJD's endpoint docs.
  constexpr std::string_view nonce = "ICEiIyQlJicoKSorLC0uLzAxMjM0NTY3ODk6Ozw9Pj8";

  json frame_json(const platf::gamepad_state_t &state) {
    const auto line = platf::ojd::frame_line(state);
    EXPECT_TRUE(line.ends_with('\n'));
    return json::parse(line);
  }

  template<typename Predicate>
  bool eventually(Predicate predicate, std::chrono::milliseconds timeout = 3s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (predicate()) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return predicate();
  }

  /// A stand-in for OJD's endpoint that runs the handshake and records every line it receives.
  class fake_endpoint_t {
  public:
    bool refuse_hello = false;  ///< Answer Hello with an E1002 Status and hang up.
    bool rumble_on_first_frame = false;  ///< Send a 50 ms rumble after the first Frame.
    int drop_first_connection_after = 0;  ///< Hang up the first connection after this many frames.
    std::string api {platf::ojd::api_version};  ///< The only apiVersion it accepts, as OJD does.

    fake_endpoint_t() {
      std::filesystem::remove(path);
      listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
      sockaddr_un address {};
      address.sun_family = AF_UNIX;
      std::ranges::copy(path, address.sun_path);
      EXPECT_EQ(::bind(listener, reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);
      EXPECT_EQ(::listen(listener, 4), 0);
    }

    ~fake_endpoint_t() {
      stop = true;
      if (thread.joinable()) {
        thread.join();
      }
      ::close(listener);
      std::filesystem::remove(path);
    }

    void serve() {
      thread = std::thread {[this]() {
        run();
      }};
    }

    std::vector<json> lines() {
      std::scoped_lock lock {mutex};
      return received;
    }

    std::vector<json> of_kind(std::string_view kind) {
      std::vector<json> result;
      for (const auto &line : lines()) {
        if (line.value("kind", "") == kind) {
          result.push_back(line);
        }
      }
      return result;
    }

    int connection_count() const {
      return connections;
    }

    const std::string path {(std::filesystem::temp_directory_path() / ("ojd-test-" + std::to_string(::getpid()) + ".sock")).string()};

  private:
    void run() {
      while (!stop) {
        pollfd fd {listener, POLLIN, 0};
        if (::poll(&fd, 1, 50) <= 0) {
          continue;
        }
        const int client = ::accept(listener, nullptr, nullptr);
        ++connections;
        converse(client);
        ::close(client);
      }
    }

    void send(int client, const json &message) {
      const auto text = message.dump() + '\n';
      std::ignore = ::write(client, text.data(), text.size());
    }

    /// The next line from `client`; empty once it hangs up or the test ends.
    std::optional<json> receive(int client) {
      while (!stop) {
        if (const auto end = buffer.find('\n'); end != std::string::npos) {
          auto line = json::parse(buffer.substr(0, end));
          buffer.erase(0, end + 1);
          std::scoped_lock lock {mutex};
          received.push_back(line);
          return line;
        }
        pollfd fd {client, POLLIN, 0};
        if (::poll(&fd, 1, 50) <= 0) {
          continue;
        }
        char chunk[4096];
        const auto count = ::read(client, chunk, sizeof(chunk));
        if (count <= 0) {
          return std::nullopt;
        }
        buffer.append(chunk, static_cast<std::size_t>(count));
      }
      return std::nullopt;
    }

    void converse(int client) {
      buffer.clear();
      send(client, {{"apiVersion", api}, {"kind", "Challenge"}, {"nonce", nonce}});
      const auto hello = receive(client);
      if (!hello) {
        return;
      }
      if (hello->value("apiVersion", "") != api) {
        send(client, {{"apiVersion", api}, {"kind", "Status"}, {"status", "Failure"}, {"code", "E1009"}, {"message", "The apiVersion is not supported."}, {"details", {{"supportedAPIVersions", {api}}}}});
        return;
      }
      if (refuse_hello) {
        send(client, {{"apiVersion", api}, {"kind", "Status"}, {"status", "Failure"}, {"code", "E1002"}, {"message", "Not granted."}});
        return;
      }
      send(client, {{"apiVersion", api}, {"kind", "Welcome"}, {"version", "test"}, {"scopes", {"Control"}}});
      if (!receive(client)) {
        return;
      }
      send(client, {{"apiVersion", api}, {"kind", "FeedSession"}, {"as", "SDLCompatible"}});

      int frames = 0;
      while (const auto line = receive(client)) {
        if (line->value("kind", "") != "Frame") {
          continue;
        }
        ++frames;
        if (rumble_on_first_frame && frames == 1) {
          send(client, {{"apiVersion", api}, {"kind", "RumbleCommand"}, {"type", "SetRumble"}, {"intensities", {{"lowFrequency", 100}, {"highFrequency", 200}}}, {"durationMilliseconds", 50}});
        }
        if (connections == 1 && drop_first_connection_after > 0 && frames >= drop_first_connection_after) {
          return;
        }
      }
    }

    int listener = -1;
    std::thread thread;
    std::atomic<bool> stop {false};
    std::atomic<int> connections {0};
    std::mutex mutex;
    std::vector<json> received;
    std::string buffer;
  };

  /// Rumble commands a feed reported, safe to read while the feed's thread adds to them.
  struct rumble_log_t {
    std::mutex mutex;
    std::vector<rumble_t> commands;

    platf::ojd::feed_t::rumble_fn sink() {
      return [this](const rumble_t &rumble) {
        std::scoped_lock lock {mutex};
        commands.push_back(rumble);
      };
    }

    std::vector<rumble_t> snapshot() {
      std::scoped_lock lock {mutex};
      return commands;
    }
  };
}  // namespace

TEST(OjdGamepad, NeutralStateListsEveryAxis) {
  const auto frame = frame_json({});

  EXPECT_EQ(frame["apiVersion"], platf::ojd::api_version);
  EXPECT_EQ(frame["kind"], "Frame");
  EXPECT_EQ(frame["buttons"], json::array());
  EXPECT_EQ(frame["dpad"], json::array());
  for (const auto *axis : {"LeftStickX", "LeftStickY", "RightStickX", "RightStickY", "LeftTrigger", "RightTrigger"}) {
    ASSERT_TRUE(frame["axes"].contains(axis)) << axis;
    EXPECT_EQ(frame["axes"][axis].get<double>(), 0.0) << axis;
  }
}

TEST(OjdGamepad, MapsButtonsDpadAndAxes) {
  platf::gamepad_state_t state {};
  state.buttonFlags = platf::A | platf::Y | platf::HOME | platf::LEFT_STICK | platf::DPAD_UP | platf::DPAD_LEFT | platf::PADDLE1;
  state.lsX = -32768;
  state.lsY = 32767;  // Moonlight: stick up.
  state.rsY = -32768;  // Moonlight: stick down.
  state.lt = 255;

  const auto frame = frame_json(state);

  // Paddles have no virtual output in OJD, so they aren't sent.
  EXPECT_EQ(frame["buttons"], (json {"South", "North", "Guide", "LeftStickClick"}));
  EXPECT_EQ(frame["dpad"], (json {"DpadUp", "DpadLeft"}));
  EXPECT_DOUBLE_EQ(frame["axes"]["LeftStickX"].get<double>(), -1.0);
  EXPECT_DOUBLE_EQ(frame["axes"]["LeftStickY"].get<double>(), -1.0);  // OJD: Y down, so up is negative.
  EXPECT_DOUBLE_EQ(frame["axes"]["RightStickY"].get<double>(), 1.0);
  EXPECT_DOUBLE_EQ(frame["axes"]["LeftTrigger"].get<double>(), 1.0);
  EXPECT_DOUBLE_EQ(frame["axes"]["RightTrigger"].get<double>(), 0.0);
}

TEST(OjdGamepad, ParsesRumbleLines) {
  EXPECT_EQ(
    platf::ojd::parse_rumble(R"({"apiVersion":"x","kind":"RumbleCommand","type":"SetRumble","intensities":{"lowFrequency":1000,"highFrequency":65535,"leftTrigger":7,"rightTrigger":0,"leftHaptic":0,"rightHaptic":0},"durationMilliseconds":450})"),
    (rumble_t {1000, 65535, 7, 0, 450ms})
  );
  EXPECT_EQ(platf::ojd::parse_rumble(R"({"type":"SetRumble","intensities":{"lowFrequency":5}})"), (rumble_t {5, 0, 0, 0, std::nullopt}));
  EXPECT_EQ(platf::ojd::parse_rumble(R"({"apiVersion":"x","kind":"RumbleCommand","type":"StopRumble"})"), rumble_t {});

  EXPECT_FALSE(platf::ojd::parse_rumble(R"({"type":"SetLight"})"));
  EXPECT_FALSE(platf::ojd::parse_rumble(R"({"type":7})"));
  EXPECT_FALSE(platf::ojd::parse_rumble(R"({"kind":"Status","code":"E1008"})"));
  EXPECT_FALSE(platf::ojd::parse_rumble("not json"));
  EXPECT_EQ(platf::ojd::parse_rumble(R"({"type":"SetRumble","intensities":null})"), rumble_t {});
}

TEST(OjdGamepad, HelloProofMatchesTheEndpointRecipe) {
  // HMAC-SHA256 of the hello lines keyed with SHA-256("test-token"), computed independently with Python's hmac.
  EXPECT_EQ(platf::ojd::hello_proof("test-token", nonce), "6ff177c7a9fd3ee736d2b284c609d792fe266fcc6fab542cd1d69ba592e0c016");
}

TEST(OjdGamepad, DefaultSocketIsInThePerUserTemporaryFolder) {
  const auto path = platf::ojd::default_socket_path();
  EXPECT_TRUE(path.starts_with("/")) << path;
  EXPECT_TRUE(path.ends_with("/com.openjoystickdriver.endpoint.sock")) << path;
}

TEST(OjdGamepad, FeedHandshakesWritesFramesAndReportsRumble) {
  fake_endpoint_t endpoint;
  endpoint.rumble_on_first_frame = true;
  endpoint.serve();
  rumble_log_t rumble;
  platf::ojd::feed_t feed {endpoint.path, "test-token", rumble.sink()};
  ASSERT_TRUE(feed.start(3s));

  const auto hello = endpoint.of_kind("Hello");
  ASSERT_EQ(hello.size(), 1);
  EXPECT_EQ(hello[0]["apiVersion"], platf::ojd::api_version);
  EXPECT_EQ(hello[0]["scopes"], json {"Control"});
  EXPECT_EQ(hello[0]["tokenName"], "sunshine");
  EXPECT_EQ(hello[0]["proof"], "6ff177c7a9fd3ee736d2b284c609d792fe266fcc6fab542cd1d69ba592e0c016");
  const auto request = endpoint.of_kind("FeedRequest");
  ASSERT_EQ(request.size(), 1);
  EXPECT_EQ(request[0]["as"], "SDLCompatible");

  platf::gamepad_state_t state {};
  state.buttonFlags = platf::B;
  feed.update(state);
  ASSERT_TRUE(eventually([&]() {
    return endpoint.of_kind("Frame").size() == 1;
  }));
  EXPECT_EQ(endpoint.of_kind("Frame")[0]["buttons"], json {"East"});

  // The rumble, then a stop once its 50 ms run out.
  ASSERT_TRUE(eventually([&]() {
    return rumble.snapshot().size() == 2;
  }));
  const auto commands = rumble.snapshot();
  EXPECT_EQ(commands[0], (rumble_t {100, 200, 0, 0, 50ms}));
  EXPECT_EQ(commands[1], rumble_t {});
}

TEST(OjdGamepad, FeedWithoutATokenReliesOnASignatureGrant) {
  fake_endpoint_t endpoint;
  endpoint.serve();
  rumble_log_t rumble;
  platf::ojd::feed_t feed {endpoint.path, "", rumble.sink()};
  ASSERT_TRUE(feed.start(3s));

  const auto hello = endpoint.of_kind("Hello");
  ASSERT_EQ(hello.size(), 1);
  EXPECT_FALSE(hello[0].contains("tokenName"));
  EXPECT_FALSE(hello[0].contains("proof"));
}

TEST(OjdGamepad, FeedSendsKeepAliveWhileIdle) {
  fake_endpoint_t endpoint;
  endpoint.serve();
  rumble_log_t rumble;
  platf::ojd::feed_t feed {endpoint.path, "", rumble.sink()};
  ASSERT_TRUE(feed.start(3s));

  // The endpoint closes a feed after 2 s without a line.
  EXPECT_TRUE(eventually([&]() {
    return endpoint.of_kind("KeepAlive").size() >= 2;
  },
                         2s));
}

TEST(OjdGamepad, FeedSpeaksTheEndpointsApiVersion) {
  fake_endpoint_t endpoint;
  endpoint.api = "openjoystickdriver/v1alpha4";  // OJD 1.35.79: refuses v1alpha3, same messages otherwise.
  endpoint.serve();
  rumble_log_t rumble;
  platf::ojd::feed_t feed {endpoint.path, "test-token", rumble.sink()};
  ASSERT_TRUE(feed.start(3s));

  platf::gamepad_state_t state {};
  state.buttonFlags = platf::A;
  feed.update(state);
  ASSERT_TRUE(eventually([&]() {
    return !endpoint.of_kind("Frame").empty() && !endpoint.of_kind("KeepAlive").empty();
  }));
  for (const auto &line : endpoint.lines()) {
    EXPECT_EQ(line["apiVersion"], "openjoystickdriver/v1alpha4") << line.dump();
  }
}

TEST(OjdGamepad, FeedKeepsItsOwnVersionForAForeignChallenge) {
  fake_endpoint_t endpoint;
  endpoint.api = "something-else/v1";  // Not OJD's schema family, so the client doesn't adopt it.
  endpoint.serve();
  rumble_log_t rumble;
  platf::ojd::feed_t feed {endpoint.path, "", rumble.sink()};

  EXPECT_FALSE(feed.start(3s));
  const auto hello = endpoint.of_kind("Hello");
  ASSERT_EQ(hello.size(), 1);
  EXPECT_EQ(hello[0]["apiVersion"], platf::ojd::api_version);
}

TEST(OjdGamepad, FeedReportsARefusedHello) {
  fake_endpoint_t endpoint;
  endpoint.refuse_hello = true;
  endpoint.serve();
  rumble_log_t rumble;
  platf::ojd::feed_t feed {endpoint.path, "wrong-token", rumble.sink()};

  const auto started = std::chrono::steady_clock::now();
  EXPECT_FALSE(feed.start(3s));
  EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
}

TEST(OjdGamepad, FeedFailsWithoutAnEndpoint) {
  rumble_log_t rumble;
  platf::ojd::feed_t feed {(std::filesystem::temp_directory_path() / "ojd-test-missing.sock").string(), "", rumble.sink()};

  EXPECT_FALSE(feed.start(3s));
}

TEST(OjdGamepad, FeedReconnectsWithTheLastState) {
  fake_endpoint_t endpoint;
  endpoint.drop_first_connection_after = 1;  // As if the OJD service restarted.
  endpoint.serve();
  rumble_log_t rumble;
  platf::ojd::feed_t feed {endpoint.path, "", rumble.sink()};
  ASSERT_TRUE(feed.start(3s));

  platf::gamepad_state_t state {};
  state.buttonFlags = platf::X;
  feed.update(state);

  ASSERT_TRUE(eventually([&]() {
    return endpoint.of_kind("Frame").size() == 2;
  },
                         5s));
  EXPECT_EQ(endpoint.connection_count(), 2);
  const auto frames = endpoint.of_kind("Frame");
  EXPECT_EQ(frames[0], frames[1]);
  EXPECT_EQ(frames[1]["buttons"], json {"West"});
}
#endif
