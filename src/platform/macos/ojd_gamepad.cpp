/**
 * @file src/platform/macos/ojd_gamepad.cpp
 * @brief Definitions for virtual gamepads through OpenJoystickDriver's local endpoint.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <format>
#include <memory>
#include <tuple>
#include <utility>

// platform includes
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "ojd_gamepad.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf::ojd {
  namespace {
    using clock = std::chrono::steady_clock;
    using json = nlohmann::json;

    /// Moonlight button bits and the OJD controls they press. Face buttons are positional.
    constexpr std::array<std::pair<std::uint32_t, std::string_view>, 13> button_names {{
      {A, "South"},
      {B, "East"},
      {X, "West"},
      {Y, "North"},
      {LEFT_BUTTON, "LeftShoulder"},
      {RIGHT_BUTTON, "RightShoulder"},
      {BACK, "Back"},
      {START, "Start"},
      {HOME, "Guide"},
      {LEFT_STICK, "LeftStickClick"},
      {RIGHT_STICK, "RightStickClick"},
      {TOUCHPAD_BUTTON, "TouchpadClick"},
      {MISC_BUTTON, "Capture"},
    }};

    /// D-pad bits; OJD takes these in their own `dpad` list.
    constexpr std::array<std::pair<std::uint32_t, std::string_view>, 4> dpad_names {{
      {DPAD_UP, "DpadUp"},
      {DPAD_DOWN, "DpadDown"},
      {DPAD_LEFT, "DpadLeft"},
      {DPAD_RIGHT, "DpadRight"},
    }};

    /// The endpoint closes a feed after 2 s without a line once its frames have played.
    constexpr auto keepalive_interval = 500ms;
    /// How long the handshake may take.
    constexpr auto handshake_timeout = 3s;
    /// Wait before reconnecting after the endpoint dropped the connection.
    constexpr auto reconnect_delay = 1s;

    double stick(std::int16_t value) {
      return value < 0 ? value / 32768.0 : value / 32767.0;
    }

    json envelope(std::string_view kind, std::string_view version) {
      return {{"apiVersion", version}, {"kind", kind}};
    }

    bool write_all(int fd, std::string_view data) {
      while (!data.empty()) {
        const auto written = ::write(fd, data.data(), data.size());
        if (written < 0 && errno == EINTR) {
          continue;
        }
        if (written <= 0) {
          return false;
        }
        data.remove_prefix(static_cast<std::size_t>(written));
      }
      return true;
    }

    bool write_line(int fd, const json &message) {
      return write_all(fd, message.dump() + '\n');
    }

    /// Read what is available from `fd` into `buffer`; returns `false` at end of file or on error.
    bool read_some(int fd, std::string &buffer) {
      std::array<char, 4096> chunk {};
      const auto count = ::read(fd, chunk.data(), chunk.size());
      if (count < 0) {
        return errno == EINTR || errno == EAGAIN;
      }
      buffer.append(chunk.data(), static_cast<std::size_t>(count));
      return count > 0;
    }

    /// Remove and return the first complete line in `buffer`.
    std::optional<std::string> take_line(std::string &buffer) {
      const auto end = buffer.find('\n');
      if (end == std::string::npos) {
        return std::nullopt;
      }
      std::string line {buffer, 0, end};
      buffer.erase(0, end + 1);
      return line;
    }

    /// Wait for the next line until `deadline`; empty on timeout or a closed connection.
    std::optional<std::string> next_line(int fd, std::string &buffer, clock::time_point deadline) {
      while (true) {
        if (auto line = take_line(buffer)) {
          return line;
        }
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - clock::now()).count();
        pollfd poll_fd {fd, POLLIN, 0};
        if (left <= 0 || ::poll(&poll_fd, 1, static_cast<int>(left)) <= 0 || !read_some(fd, buffer)) {
          return std::nullopt;
        }
      }
    }

    int connect_to(const std::string &path) {
      sockaddr_un address {};
      address.sun_family = AF_UNIX;
      if (path.empty() || path.size() >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
      }
      std::ranges::copy(path, address.sun_path);
      const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
      if (fd < 0) {
        return -1;
      }
      // A write after the endpoint hung up must not raise SIGPIPE in Sunshine.
      const int on = 1;
      ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
      if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        const auto error = errno;
        ::close(fd);
        errno = error;
        return -1;
      }
      return fd;
    }

    /// A Sunshine gamepad slot that OJD serves.
    struct pad_t {
      std::mutex mutex;  ///< Guards the client fields, which a resumed session changes.
      std::uint8_t client_index {};
      feedback_queue_t feedback;
      bool trigger_rumble = false;  ///< The last command moved the trigger motors.
      std::unique_ptr<feed_t> feed;  ///< Last, so it stops before the fields its thread uses.

      void forward(const rumble_t &rumble) {
        if (!config::input.ojd_rumble) {
          return;
        }
        std::scoped_lock lock {mutex};
        if (!feedback) {
          return;
        }
        feedback->raise(gamepad_feedback_msg_t::make_rumble(client_index, rumble.low_frequency, rumble.high_frequency));
        const bool triggers = rumble.left_trigger != 0 || rumble.right_trigger != 0;
        if (triggers || trigger_rumble) {
          feedback->raise(gamepad_feedback_msg_t::make_rumble_triggers(client_index, rumble.left_trigger, rumble.right_trigger));
        }
        trigger_rumble = triggers;
      }
    };

    std::mutex pads_mutex;
    std::array<std::shared_ptr<pad_t>, MAX_GAMEPADS> pads;

    std::shared_ptr<pad_t> pad_at(int nr) {
      if (nr < 0 || nr >= MAX_GAMEPADS) {
        return nullptr;
      }
      std::scoped_lock lock {pads_mutex};
      return pads[nr];
    }
  }  // namespace

  std::string frame_line(const gamepad_state_t &state, std::string_view version) {
    const auto pressed = [&state](const auto &names) {
      auto list = json::array();
      for (const auto &[bit, name] : names) {
        if ((state.buttonFlags & bit) != 0) {
          list.emplace_back(name);
        }
      }
      return list;
    };

    auto frame = envelope("Frame", version);
    frame["buttons"] = pressed(button_names);
    frame["dpad"] = pressed(dpad_names);
    // Moonlight sticks point Y up; OJD's run from -1 to 1 with Y down.
    frame["axes"] = {
      {"LeftStickX", stick(state.lsX)},
      {"LeftStickY", -stick(state.lsY)},
      {"RightStickX", stick(state.rsX)},
      {"RightStickY", -stick(state.rsY)},
      {"LeftTrigger", state.lt / 255.0},
      {"RightTrigger", state.rt / 255.0},
    };
    return frame.dump() + '\n';
  }

  std::optional<rumble_t> parse_rumble(std::string_view line) {
    const auto message = json::parse(line.begin(), line.end(), nullptr, false);
    if (!message.is_object() || !message.contains("type") || !message["type"].is_string()) {
      return std::nullopt;
    }
    const auto &type = message["type"].get_ref<const std::string &>();
    if (type == "StopRumble") {
      return rumble_t {};
    }
    if (type != "SetRumble") {
      return std::nullopt;
    }

    const auto intensities = message.contains("intensities") && message["intensities"].is_object() ? message["intensities"] : json::object();
    const auto motor = [&intensities](const char *key) -> std::uint16_t {
      const auto value = intensities.value(key, json {});
      return value.is_number() ? static_cast<std::uint16_t>(std::clamp(value.get<double>(), 0.0, 65535.0)) : 0;
    };
    rumble_t rumble {motor("lowFrequency"), motor("highFrequency"), motor("leftTrigger"), motor("rightTrigger"), std::nullopt};
    if (const auto duration = message.value("durationMilliseconds", json {}); duration.is_number_integer()) {
      rumble.duration = std::chrono::milliseconds {std::max<std::int64_t>(duration.get<std::int64_t>(), 0)};
    }
    return rumble;
  }

  std::string hello_proof(std::string_view token, std::string_view nonce) {
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> key {};
    CC_SHA256(token.data(), static_cast<CC_LONG>(token.size()), key.data());
    // The hello lines: a version marker, the nonce, then the page origin and WebSocket port, both empty on the socket.
    const auto message = std::format("OpenJoystickDriver endpoint hello 1\n{}\n\n\n", nonce);
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> mac {};
    CCHmac(kCCHmacAlgSHA256, key.data(), key.size(), message.data(), message.size(), mac.data());

    std::string hex;
    for (const auto byte : mac) {
      hex += std::format("{:02x}", byte);
    }
    return hex;
  }

  std::string default_socket_path() {
    std::array<char, PATH_MAX> folder {};
    if (::confstr(_CS_DARWIN_USER_TEMP_DIR, folder.data(), folder.size()) == 0) {
      return {};
    }
    return std::string {folder.data()} + "com.openjoystickdriver.endpoint.sock";
  }

  feed_t::feed_t(std::string socket_path, std::string token, rumble_fn on_rumble):
      socket_path {std::move(socket_path)},
      token {std::move(token)},
      on_rumble {std::move(on_rumble)} {
  }

  feed_t::~feed_t() {
    stopping = true;
    if (wake[1] >= 0) {
      std::ignore = ::write(wake[1], "x", 1);
    }
    if (thread.joinable()) {
      thread.join();
    }
    for (auto fd : wake) {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  }

  bool feed_t::start(std::chrono::milliseconds timeout) {
    if (::pipe(wake) != 0) {
      return false;
    }
    ::fcntl(wake[0], F_SETFL, O_NONBLOCK);
    ::fcntl(wake[1], F_SETFL, O_NONBLOCK);
    thread = std::thread {&feed_t::run, this};

    std::unique_lock lock {mutex};
    state_changed.wait_for(lock, timeout, [this]() {
      return state != state_e::starting;
    });
    return state == state_e::running;
  }

  void feed_t::update(const gamepad_state_t &state) {
    {
      std::scoped_lock lock {mutex};
      pending = state;
    }
    // A full wake pipe already holds a wakeup, so a failed write loses nothing.
    std::ignore = ::write(wake[1], "x", 1);
  }

  void feed_t::set_state(state_e new_state) {
    std::scoped_lock lock {mutex};
    state = new_state;
    state_changed.notify_all();
  }

  void feed_t::run() {
    while (run_connection() && !stopping) {
      BOOST_LOG(warning) << "OpenJoystickDriver dropped a gamepad connection; reconnecting"sv;
      pollfd fd {wake[0], POLLIN, 0};
      if (::poll(&fd, 1, std::chrono::duration_cast<std::chrono::milliseconds>(reconnect_delay).count()) > 0 && stopping) {
        break;
      }
    }
  }

  bool feed_t::run_connection() {
    const bool first = [this]() {
      std::scoped_lock lock {mutex};
      return state == state_e::starting;
    }();
    // A refused first connection fails start(); later ones are retried, since the endpoint restarts with OJD.
    const auto refused = [&](std::string_view reason) {
      BOOST_LOG(error) << "OpenJoystickDriver gamepad didn't start: "sv << reason;
      if (first) {
        set_state(state_e::failed);
      }
      return !first;
    };

    const int fd = connect_to(socket_path);
    if (fd < 0) {
      return refused(std::format("can't connect to {} ({}); is `ojd access enable` on?", socket_path, std::strerror(errno)));
    }
    auto close_fd = util::fail_guard([fd]() {
      ::close(fd);
    });

    std::string buffer;
    const auto deadline = clock::now() + handshake_timeout;
    // The next line, if it has the expected kind; anything else, such as a Status line, is logged.
    const auto expect = [&](std::string_view kind) -> std::optional<json> {
      const auto line = next_line(fd, buffer, deadline);
      if (!line) {
        return std::nullopt;
      }
      auto message = json::parse(*line, nullptr, false);
      if (!message.is_object() || message.value("kind", ""s) != kind) {
        BOOST_LOG(error) << "OpenJoystickDriver: "sv << *line;
        return std::nullopt;
      }
      return message;
    };

    const auto challenge = expect("Challenge");
    if (!challenge || !challenge->contains("nonce") || !(*challenge)["nonce"].is_string()) {
      return refused("no Challenge from the endpoint");
    }
    // Speak the endpoint's version: it refuses any other (E1009), and its bumps rarely touch these messages. If one
    // does, the endpoint answers with a Status line, which is logged.
    std::string version {api_version};
    if (const auto offered = challenge->value("apiVersion", ""s); offered.starts_with("openjoystickdriver/")) {
      if (offered != api_version && first) {
        BOOST_LOG(info) << "OpenJoystickDriver speaks "sv << offered << "; this client was written for "sv << api_version;
      }
      version = offered;
    }
    auto hello = envelope("Hello", version);
    hello["scopes"] = {"Control"};
    if (!token.empty()) {
      hello["tokenName"] = token_name;
      hello["proof"] = hello_proof(token, (*challenge)["nonce"].get<std::string>());
    }
    if (!write_line(fd, hello) || !expect("Welcome")) {
      return refused("the endpoint refused Sunshine; grant it with `ojd access grant`");
    }
    auto feed_request = envelope("FeedRequest", version);
    feed_request["as"] = "SDLCompatible";
    if (!write_line(fd, feed_request) || !expect("FeedSession")) {
      return refused("the endpoint didn't publish the gamepad");
    }
    if (first) {
      set_state(state_e::running);
    }

    std::optional<gamepad_state_t> last_state;
    std::optional<clock::time_point> rumble_ends;
    auto last_write = clock::now();
    bool open = true;
    {
      // A reconnection resumes from the state the last connection ended with.
      std::scoped_lock lock {mutex};
      last_state.swap(pending);
    }
    if (last_state) {
      open = write_all(fd, frame_line(*last_state, version));
    }
    while (open && !stopping) {
      const auto now = clock::now();
      if (rumble_ends && now >= *rumble_ends) {
        rumble_ends.reset();
        on_rumble(rumble_t {});
      }
      if (now - last_write >= keepalive_interval) {
        open = write_line(fd, envelope("KeepAlive", version));
        last_write = now;
      }

      const auto next = std::min(last_write + keepalive_interval, rumble_ends.value_or(clock::time_point::max()));
      std::array<pollfd, 2> fds {{
        {fd, POLLIN, 0},
        {wake[0], POLLIN, 0},
      }};
      const auto timeout = std::chrono::ceil<std::chrono::milliseconds>(std::max(next - now, clock::duration::zero())).count();
      if (::poll(fds.data(), fds.size(), static_cast<int>(timeout)) < 0 && errno != EINTR) {
        break;
      }

      if (fds[1].revents & POLLIN) {
        std::array<char, 64> drain {};
        while (::read(wake[0], drain.data(), drain.size()) > 0) {}
        std::optional<gamepad_state_t> state;
        {
          std::scoped_lock lock {mutex};
          state.swap(pending);
        }
        if (state && open) {
          open = write_all(fd, frame_line(*state, version));
          last_write = clock::now();
          last_state = state;
        }
      }

      if (fds[0].revents & (POLLIN | POLLHUP)) {
        open = read_some(fd, buffer) && open;
        while (const auto line = take_line(buffer)) {
          if (const auto rumble = parse_rumble(*line)) {
            rumble_ends = rumble->duration ? std::optional {clock::now() + *rumble->duration} : std::nullopt;
            on_rumble(*rumble);
          } else if (line->find("\"Status\"") != std::string::npos) {
            BOOST_LOG(error) << "OpenJoystickDriver: "sv << *line;
          }
        }
      }
    }

    if (rumble_ends) {
      on_rumble(rumble_t {});
    }
    // The next connection picks up where this one stopped.
    std::scoped_lock lock {mutex};
    if (last_state && !pending) {
      pending = last_state;
    }
    return true;
  }

  bool available() {
    return config::input.ojd_gamepads;
  }

  int alloc_gamepad(const gamepad_id_t &id, feedback_queue_t feedback_queue) {
    if (id.globalIndex < 0 || id.globalIndex >= MAX_GAMEPADS || !available()) {
      return -1;
    }

    auto pad = std::make_shared<pad_t>();
    pad->client_index = id.clientRelativeIndex;
    pad->feedback = std::move(feedback_queue);
    pad->feed = std::make_unique<feed_t>(default_socket_path(), config::input.ojd_token, [raw = pad.get()](const rumble_t &rumble) {
      raw->forward(rumble);
    });
    // OJD gives a virtual controller 2 s to come up.
    if (!pad->feed->start(3s)) {
      return -1;
    }

    BOOST_LOG(info) << "Gamepad "sv << id.globalIndex << " uses OpenJoystickDriver"sv << (config::input.ojd_rumble ? " with rumble"sv : ""sv);
    std::shared_ptr<pad_t> previous;
    {
      std::scoped_lock lock {pads_mutex};
      previous = std::exchange(pads[id.globalIndex], std::move(pad));
    }
    return 0;
  }

  bool rebind_gamepad(const gamepad_id_t &id, feedback_queue_t feedback_queue) {
    const auto pad = pad_at(id.globalIndex);
    if (!pad) {
      return false;
    }
    std::scoped_lock lock {pad->mutex};
    pad->client_index = id.clientRelativeIndex;
    pad->feedback = std::move(feedback_queue);
    pad->trigger_rumble = false;
    return true;
  }

  bool free_gamepad(int nr) {
    if (nr < 0 || nr >= MAX_GAMEPADS) {
      return false;
    }
    std::shared_ptr<pad_t> pad;
    {
      std::scoped_lock lock {pads_mutex};
      pad = std::exchange(pads[nr], nullptr);
    }
    return pad != nullptr;
  }

  bool gamepad_update(int nr, const gamepad_state_t &state) {
    const auto pad = pad_at(nr);
    if (!pad) {
      return false;
    }
    pad->feed->update(state);
    return true;
  }
}  // namespace platf::ojd
