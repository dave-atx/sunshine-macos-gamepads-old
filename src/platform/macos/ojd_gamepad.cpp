/**
 * @file src/platform/macos/ojd_gamepad.cpp
 * @brief Definitions for virtual gamepads through OpenJoystickDriver's `ojd virtual feed` command.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <tuple>
#include <utility>

// platform includes
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "ojd_gamepad.h"
#include "src/config.h"
#include "src/logging.h"

extern char **environ;

using namespace std::literals;

namespace platf::ojd {
  namespace {
    using clock = std::chrono::steady_clock;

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

    /// How long a process that printed something may still exit and count as a failed start.
    constexpr auto start_grace = 200ms;
    /// How long a feed's process gets to exit after its input closes, before it is signalled.
    constexpr auto exit_grace = 1s;
    /// Wait before restarting a process that exited on its own.
    constexpr auto restart_delay = 1s;

    double stick(std::int16_t value) {
      return value < 0 ? value / 32768.0 : value / 32767.0;
    }

    void write_all(int fd, std::string_view data) {
      while (!data.empty()) {
        const auto written = ::write(fd, data.data(), data.size());
        if (written < 0 && errno == EINTR) {
          continue;
        }
        if (written <= 0) {
          return;  // The process is gone; the read side notices.
        }
        data.remove_prefix(static_cast<std::size_t>(written));
      }
    }

    /// Read what is available from `fd` into `buffer`; returns `false` at end of file.
    bool read_some(int fd, std::string &buffer) {
      std::array<char, 4096> chunk {};
      const auto count = ::read(fd, chunk.data(), chunk.size());
      if (count < 0) {
        return errno == EINTR || errno == EAGAIN;
      }
      buffer.append(chunk.data(), static_cast<std::size_t>(count));
      return count > 0;
    }

    /// Remove and return each complete line in `buffer`.
    std::vector<std::string> take_lines(std::string &buffer) {
      std::vector<std::string> lines;
      std::size_t start = 0;
      for (auto end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n', start)) {
        lines.emplace_back(buffer, start, end - start);
        start = end + 1;
      }
      buffer.erase(0, start);
      return lines;
    }

    struct child_t {
      pid_t pid = -1;
      int in = -1;  ///< Its stdin, written by us.
      int out = -1;  ///< Its stdout: rumble lines.
      int err = -1;  ///< Its stderr: the start message and errors.
    };

    std::optional<child_t> spawn(const std::vector<std::string> &command) {
      std::array<int, 2> in {-1, -1};
      std::array<int, 2> out {-1, -1};
      std::array<int, 2> err {-1, -1};
      const auto close_all = [&]() {
        for (auto fd : {in[0], in[1], out[0], out[1], err[0], err[1]}) {
          if (fd >= 0) {
            ::close(fd);
          }
        }
      };
      if (::pipe(in.data()) != 0 || ::pipe(out.data()) != 0 || ::pipe(err.data()) != 0) {
        close_all();
        return std::nullopt;
      }

      posix_spawn_file_actions_t actions;
      posix_spawn_file_actions_init(&actions);
      posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
      posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
      posix_spawn_file_actions_adddup2(&actions, err[1], STDERR_FILENO);
      posix_spawnattr_t attributes;
      posix_spawnattr_init(&attributes);
      // Only the three pipes reach the child, not Sunshine's sockets and files.
      posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);

      std::vector<char *> argv;
      for (const auto &argument : command) {
        argv.push_back(const_cast<char *>(argument.c_str()));
      }
      argv.push_back(nullptr);

      pid_t pid = -1;
      const auto result = posix_spawn(&pid, argv[0], &actions, &attributes, argv.data(), environ);
      posix_spawn_file_actions_destroy(&actions);
      posix_spawnattr_destroy(&attributes);
      ::close(in[0]);
      ::close(out[1]);
      ::close(err[1]);
      if (result != 0) {
        ::close(in[1]);
        ::close(out[0]);
        ::close(err[0]);
        BOOST_LOG(error) << "Couldn't run "sv << command.front() << ": "sv << std::strerror(result);
        return std::nullopt;
      }

      // A write to a process that already exited must not raise SIGPIPE in Sunshine.
      ::fcntl(in[1], F_SETNOSIGPIPE, 1);
      return child_t {pid, in[1], out[0], err[0]};
    }

    std::optional<std::string> find_ojd() {
      for (const auto *path : {"/usr/local/bin/ojd", "/Applications/OpenJoystickDriver.app/Contents/MacOS/OpenJoystickDriver"}) {
        if (::access(path, X_OK) == 0) {
          return path;
        }
      }
      return std::nullopt;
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

  std::string frame_line(const gamepad_state_t &state) {
    const auto pressed = [&state](const auto &names) {
      auto list = nlohmann::json::array();
      for (const auto &[bit, name] : names) {
        if ((state.buttonFlags & bit) != 0) {
          list.emplace_back(name);
        }
      }
      return list;
    };

    // Moonlight sticks point Y up; OJD's run from -1 to 1 with Y down.
    const nlohmann::json frame {
      {"buttons", pressed(button_names)},
      {"dpad", pressed(dpad_names)},
      {"axes",
       {
         {"LeftStickX", stick(state.lsX)},
         {"LeftStickY", -stick(state.lsY)},
         {"RightStickX", stick(state.rsX)},
         {"RightStickY", -stick(state.rsY)},
         {"LeftTrigger", state.lt / 255.0},
         {"RightTrigger", state.rt / 255.0},
       }},
    };
    return frame.dump() + '\n';
  }

  std::optional<rumble_t> parse_rumble(std::string_view line) {
    const auto json = nlohmann::json::parse(line.begin(), line.end(), nullptr, false);
    if (!json.is_object() || !json.contains("type") || !json["type"].is_string()) {
      return std::nullopt;
    }
    const auto &type = json["type"].get_ref<const std::string &>();
    if (type == "StopRumble") {
      return rumble_t {};
    }
    if (type != "SetRumble") {
      return std::nullopt;
    }

    const auto intensities = json.contains("intensities") && json["intensities"].is_object() ? json["intensities"] : nlohmann::json::object();
    const auto motor = [&intensities](const char *key) -> std::uint16_t {
      const auto value = intensities.value(key, nlohmann::json {});
      return value.is_number() ? static_cast<std::uint16_t>(std::clamp(value.get<double>(), 0.0, 65535.0)) : 0;
    };
    rumble_t rumble {motor("lowFrequency"), motor("highFrequency"), motor("leftTrigger"), motor("rightTrigger"), std::nullopt};
    if (const auto duration = json.value("durationMilliseconds", nlohmann::json {}); duration.is_number_integer()) {
      rumble.duration = std::chrono::milliseconds {std::max<std::int64_t>(duration.get<std::int64_t>(), 0)};
    }
    return rumble;
  }

  feed_t::feed_t(std::vector<std::string> command, rumble_fn on_rumble):
      command {std::move(command)},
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

  void feed_t::run() {
    while (run_process() && !stopping) {
      BOOST_LOG(warning) << "OpenJoystickDriver gamepad feed exited; restarting it"sv;
      pollfd fd {wake[0], POLLIN, 0};
      if (::poll(&fd, 1, std::chrono::duration_cast<std::chrono::milliseconds>(restart_delay).count()) > 0 && stopping) {
        break;
      }
    }
  }

  bool feed_t::run_process() {
    auto child = spawn(command);
    if (!child) {
      std::scoped_lock lock {mutex};
      state = state_e::failed;
      state_changed.notify_all();
      return false;
    }

    std::string out_buffer;
    std::string err_buffer;
    std::string last_error;
    std::optional<gamepad_state_t> last_state;
    std::optional<clock::time_point> started_at;  ///< When the start message counts as success.
    std::optional<clock::time_point> rumble_ends;
    std::optional<clock::time_point> signal_at;
    int signals_sent = 0;
    bool out_open = true;
    bool err_open = true;

    std::optional<gamepad_state_t> carried;
    {
      std::scoped_lock lock {mutex};
      carried.swap(pending);
    }
    if (carried) {
      write_all(child->in, frame_line(*carried));
      last_state = carried;
    }

    while (out_open || err_open) {
      const auto now = clock::now();
      if (stopping && child->in >= 0) {
        // OJD removes the gamepad once its input ends and the queued frames have played.
        ::close(child->in);
        child->in = -1;
        signal_at = now + exit_grace;
      }
      if (signal_at && now >= *signal_at) {
        ::kill(child->pid, signals_sent++ == 0 ? SIGTERM : SIGKILL);
        signal_at = now + exit_grace;
      }
      if (rumble_ends && now >= *rumble_ends) {
        rumble_ends.reset();
        on_rumble(rumble_t {});
      }
      if (started_at && now >= *started_at) {
        started_at.reset();
        std::scoped_lock lock {mutex};
        state = state_e::running;
        state_changed.notify_all();
      }

      auto next = clock::time_point::max();
      for (const auto &deadline : {signal_at, rumble_ends, started_at}) {
        if (deadline) {
          next = std::min(next, *deadline);
        }
      }
      const int timeout = next == clock::time_point::max() ?
                            -1 :
                            static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(std::max(next - now, clock::duration::zero())).count());

      std::array<pollfd, 3> fds {{
        {out_open ? child->out : -1, POLLIN, 0},
        {err_open ? child->err : -1, POLLIN, 0},
        {wake[0], POLLIN, 0},
      }};
      if (::poll(fds.data(), fds.size(), timeout) < 0 && errno != EINTR) {
        break;
      }

      if (fds[2].revents & POLLIN) {
        std::array<char, 64> drain {};
        while (::read(wake[0], drain.data(), drain.size()) > 0) {}
        std::optional<gamepad_state_t> state;
        {
          std::scoped_lock lock {mutex};
          state.swap(pending);
        }
        if (state && child->in >= 0) {
          write_all(child->in, frame_line(*state));
          last_state = state;
        }
      }

      if (fds[0].revents & (POLLIN | POLLHUP)) {
        out_open = read_some(child->out, out_buffer);
        for (const auto &line : take_lines(out_buffer)) {
          if (const auto rumble = parse_rumble(line)) {
            rumble_ends = rumble->duration ? std::optional {clock::now() + *rumble->duration} : std::nullopt;
            on_rumble(*rumble);
          }
        }
      }

      if (fds[1].revents & (POLLIN | POLLHUP)) {
        err_open = read_some(child->err, err_buffer);
        for (auto &line : take_lines(err_buffer)) {
          BOOST_LOG(info) << "OpenJoystickDriver: "sv << line;
          last_error = std::move(line);
          // The first message is the start notice, or an error just before the process exits.
          std::scoped_lock lock {mutex};
          if (state == state_e::starting && !started_at) {
            started_at = clock::now() + start_grace;
          }
        }
      }
    }

    if (child->in >= 0) {
      ::close(child->in);
    }
    ::close(child->out);
    ::close(child->err);
    int status = 0;
    while (::waitpid(child->pid, &status, 0) < 0 && errno == EINTR) {}
    if (rumble_ends) {
      on_rumble(rumble_t {});
    }

    std::scoped_lock lock {mutex};
    if (state == state_e::starting) {
      BOOST_LOG(error) << "OpenJoystickDriver gamepad didn't start"sv << (last_error.empty() ? ""s : ": "s + last_error);
      state = state_e::failed;
      state_changed.notify_all();
      return false;
    }
    // The restarted process picks up where this one stopped.
    if (last_state && !pending) {
      pending = last_state;
    }
    return true;
  }

  bool available() {
    return config::input.ojd_gamepads && find_ojd().has_value();
  }

  int alloc_gamepad(const gamepad_id_t &id, feedback_queue_t feedback_queue) {
    if (id.globalIndex < 0 || id.globalIndex >= MAX_GAMEPADS || !config::input.ojd_gamepads) {
      return -1;
    }
    const auto ojd = find_ojd();
    if (!ojd) {
      BOOST_LOG(warning) << "ojd_gamepads is enabled, but OpenJoystickDriver isn't installed"sv;
      return -1;
    }

    auto pad = std::make_shared<pad_t>();
    pad->client_index = id.clientRelativeIndex;
    pad->feedback = std::move(feedback_queue);
    pad->feed = std::make_unique<feed_t>(
      std::vector<std::string> {*ojd, "virtual", "feed", "--as", "sdl-compatible"},
      [raw = pad.get()](const rumble_t &rumble) {
        raw->forward(rumble);
      }
    );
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
