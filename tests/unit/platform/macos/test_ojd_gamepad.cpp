/**
 * @file tests/unit/platform/macos/test_ojd_gamepad.cpp
 * @brief Unit tests for src/platform/macos/ojd_gamepad.*.
 */
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <chrono>
  #include <filesystem>
  #include <fstream>
  #include <mutex>
  #include <sstream>
  #include <thread>
  #include <vector>

  // lib includes
  #include <nlohmann/json.hpp>

  // local includes
  #include <src/platform/macos/ojd_gamepad.h>

namespace {
  using namespace std::chrono_literals;
  using platf::ojd::rumble_t;

  nlohmann::json frame_json(const platf::gamepad_state_t &state) {
    const auto line = platf::ojd::frame_line(state);
    EXPECT_TRUE(line.ends_with('\n'));
    return nlohmann::json::parse(line);
  }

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

  /// A scratch file for a script to write to.
  struct temp_file_t {
    std::filesystem::path path {std::filesystem::temp_directory_path() / ("ojd-test-" + std::to_string(::getpid()) + "-" + std::to_string(counter++))};

    ~temp_file_t() {
      std::filesystem::remove(path);
    }

    std::vector<std::string> lines() const {
      std::ifstream in {path};
      std::vector<std::string> result;
      for (std::string line; std::getline(in, line);) {
        result.push_back(line);
      }
      return result;
    }

    static inline int counter = 0;
  };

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

  std::vector<std::string> shell(const std::string &script) {
    return {"/bin/sh", "-c", script};
  }
}  // namespace

TEST(OjdGamepad, NeutralStateListsEveryAxis) {
  const auto frame = frame_json({});

  EXPECT_EQ(frame["buttons"], nlohmann::json::array());
  EXPECT_EQ(frame["dpad"], nlohmann::json::array());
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
  EXPECT_EQ(frame["buttons"], (nlohmann::json {"South", "North", "Guide", "LeftStickClick"}));
  EXPECT_EQ(frame["dpad"], (nlohmann::json {"DpadUp", "DpadLeft"}));
  EXPECT_DOUBLE_EQ(frame["axes"]["LeftStickX"].get<double>(), -1.0);
  EXPECT_DOUBLE_EQ(frame["axes"]["LeftStickY"].get<double>(), -1.0);  // OJD: Y down, so up is negative.
  EXPECT_DOUBLE_EQ(frame["axes"]["RightStickY"].get<double>(), 1.0);
  EXPECT_DOUBLE_EQ(frame["axes"]["LeftTrigger"].get<double>(), 1.0);
  EXPECT_DOUBLE_EQ(frame["axes"]["RightTrigger"].get<double>(), 0.0);
}

TEST(OjdGamepad, ParsesRumbleLines) {
  EXPECT_EQ(
    platf::ojd::parse_rumble(R"({"type":"SetRumble","intensities":{"lowFrequency":1000,"highFrequency":65535,"leftTrigger":7,"rightTrigger":0,"leftHaptic":0,"rightHaptic":0},"durationMilliseconds":450})"),
    (rumble_t {1000, 65535, 7, 0, 450ms})
  );
  EXPECT_EQ(platf::ojd::parse_rumble(R"({"type":"SetRumble","intensities":{"lowFrequency":5}})"), (rumble_t {5, 0, 0, 0, std::nullopt}));
  EXPECT_EQ(platf::ojd::parse_rumble(R"({"apiVersion":"x","kind":"RumbleCommand","type":"StopRumble"})"), rumble_t {});

  EXPECT_FALSE(platf::ojd::parse_rumble(R"({"type":"SetLight"})"));
  EXPECT_FALSE(platf::ojd::parse_rumble(R"({"type":7})"));
  EXPECT_FALSE(platf::ojd::parse_rumble("Publishing a virtual gamepad"));
  EXPECT_EQ(platf::ojd::parse_rumble(R"({"type":"SetRumble","intensities":null})"), rumble_t {});
}

TEST(OjdGamepad, FeedWritesFramesAndReportsRumble) {
  temp_file_t received;
  rumble_log_t rumble;
  // Stand-in for `ojd virtual feed`: announce, record the first frame, rumble for 50 ms, then read until EOF.
  platf::ojd::feed_t feed {
    shell("echo 'Publishing a virtual gamepad' >&2; read line; printf '%s\\n' \"$line\" > '" + received.path.string() + "'; echo '{\"type\":\"SetRumble\",\"intensities\":{\"lowFrequency\":100,\"highFrequency\":200},\"durationMilliseconds\":50}'; cat > /dev/null"),
    rumble.sink()
  };
  ASSERT_TRUE(feed.start(3s));

  platf::gamepad_state_t state {};
  state.buttonFlags = platf::B;
  feed.update(state);

  ASSERT_TRUE(eventually([&]() {
    return received.lines().size() == 1;
  }));
  EXPECT_EQ(nlohmann::json::parse(received.lines().front())["buttons"], nlohmann::json {"East"});

  // The rumble, then a stop once its 50 ms run out.
  ASSERT_TRUE(eventually([&]() {
    return rumble.snapshot().size() == 2;
  }));
  const auto commands = rumble.snapshot();
  EXPECT_EQ(commands[0], (rumble_t {100, 200, 0, 0, 50ms}));
  EXPECT_EQ(commands[1], rumble_t {});
}

TEST(OjdGamepad, FeedReportsAFailedStart) {
  rumble_log_t rumble;
  platf::ojd::feed_t feed {shell("echo 'The service already runs 4 virtual feeds.' >&2; exit 1"), rumble.sink()};

  const auto started = std::chrono::steady_clock::now();
  EXPECT_FALSE(feed.start(3s));
  EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
}

TEST(OjdGamepad, FeedFailsWhenTheProgramIsMissing) {
  rumble_log_t rumble;
  platf::ojd::feed_t feed {{"/nonexistent/ojd", "virtual", "feed"}, rumble.sink()};

  EXPECT_FALSE(feed.start(3s));
}

TEST(OjdGamepad, FeedRestartsAnExitedProcessWithTheLastState) {
  temp_file_t received;
  temp_file_t runs;
  rumble_log_t rumble;
  // The first run exits after one frame, as if the OJD service restarted; later runs keep reading.
  const auto log = received.path.string();
  const auto count = runs.path.string();
  platf::ojd::feed_t feed {
    shell("echo started >&2; echo run >> '" + count + "'; read line; printf '%s\\n' \"$line\" >> '" + log + "'; " + "if [ \"$(wc -l < '" + count + "')\" -gt 1 ]; then cat > /dev/null; fi"),
    rumble.sink()
  };
  ASSERT_TRUE(feed.start(3s));

  platf::gamepad_state_t state {};
  state.buttonFlags = platf::X;
  feed.update(state);

  ASSERT_TRUE(eventually([&]() {
    return received.lines().size() == 2;
  },
                         5s));
  const auto lines = received.lines();
  EXPECT_EQ(lines[0], lines[1]);
  EXPECT_EQ(nlohmann::json::parse(lines[1])["buttons"], nlohmann::json {"West"});
}
#endif
