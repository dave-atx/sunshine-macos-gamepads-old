/**
 * @file src/platform/macos/ojd_gamepad.h
 * @brief Declarations for virtual gamepads through OpenJoystickDriver's `ojd virtual feed` command.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include "src/platform/common.h"

/**
 * @brief Virtual gamepads published by OpenJoystickDriver (OJD).
 *
 * Creating a HID device on macOS needs an entitlement Apple grants per team. OJD is a separately
 * signed app that holds it, and its `ojd virtual feed` command publishes one virtual gamepad that
 * reads JSON frames on stdin and prints the game's rumble commands on stdout. Each Sunshine gamepad
 * runs one such process, so OJD owns the protocol, its versioning and access control.
 */
namespace platf::ojd {
  /**
   * @brief A rumble command from a game, as `ojd virtual feed` prints it.
   */
  struct rumble_t {
    std::uint16_t low_frequency {};  ///< Low-frequency (main) motor.
    std::uint16_t high_frequency {};  ///< High-frequency (main) motor.
    std::uint16_t left_trigger {};  ///< Left trigger motor.
    std::uint16_t right_trigger {};  ///< Right trigger motor.
    std::optional<std::chrono::milliseconds> duration;  ///< How long it lasts; empty until the next command.

    bool operator==(const rumble_t &) const = default;
  };

  /**
   * @brief Encode a Moonlight gamepad state as one `ojd virtual feed` frame line.
   *
   * @param state Gamepad state.
   * @return JSON frame followed by a newline. Every control is listed, since OJD treats an omitted one as neutral.
   */
  std::string frame_line(const gamepad_state_t &state);

  /**
   * @brief Decode a line that `ojd virtual feed` printed on stdout.
   *
   * @param line One line without its newline.
   * @return The rumble command, or empty for any other line.
   */
  std::optional<rumble_t> parse_rumble(std::string_view line);

  /**
   * @brief One `ojd virtual feed` process and the thread that feeds it.
   *
   * The thread writes the latest state, reads rumble and log lines, ends a rumble when its duration
   * runs out, and restarts the process if it exits while the feed is in use.
   */
  class feed_t {
  public:
    using rumble_fn = std::function<void(const rumble_t &)>;  ///< Receives each rumble change.

    /**
     * @brief Prepare a feed; nothing runs until start().
     *
     * @param command Program and arguments to run.
     * @param on_rumble Called on the feed's thread for each rumble command and when one expires.
     */
    feed_t(std::vector<std::string> command, rumble_fn on_rumble);
    feed_t(const feed_t &) = delete;
    feed_t &operator=(const feed_t &) = delete;

    /**
     * @brief Close the feed's input, wait briefly for the process to exit, then stop it.
     */
    ~feed_t();

    /**
     * @brief Start the process and wait until it reports that the gamepad is published.
     *
     * @param timeout Longest time to wait.
     * @return `true` once the gamepad is up; `false` when the process failed or timed out.
     */
    bool start(std::chrono::milliseconds timeout);

    /**
     * @brief Queue a state; only the latest unsent state is written.
     *
     * @param state Gamepad state.
     */
    void update(const gamepad_state_t &state);

  private:
    enum class state_e {
      starting,
      running,
      failed,
    };

    void run();
    bool run_process();

    std::vector<std::string> command;
    rumble_fn on_rumble;
    std::mutex mutex;
    std::condition_variable state_changed;
    state_e state = state_e::starting;
    std::optional<gamepad_state_t> pending;
    std::atomic<bool> stopping {false};
    int wake[2] {-1, -1};
    std::thread thread;
  };

  /**
   * @brief Check whether OJD gamepads are enabled and the `ojd` command is installed.
   *
   * @return `true` when gamepads should use OJD.
   */
  bool available();

  /**
   * @brief Publish an OJD gamepad for a Sunshine gamepad slot.
   *
   * @param id Gamepad identifiers.
   * @param feedback_queue Queue that receives rumble for the client.
   * @return 0 on success; -1 when OJD is unavailable or the gamepad did not start.
   */
  int alloc_gamepad(const gamepad_id_t &id, feedback_queue_t feedback_queue);

  /**
   * @brief Point an existing OJD gamepad at a resumed session.
   *
   * @param id Gamepad identifiers.
   * @param feedback_queue Queue that receives rumble for the client.
   * @return `true` when the slot holds an OJD gamepad.
   */
  bool rebind_gamepad(const gamepad_id_t &id, feedback_queue_t feedback_queue);

  /**
   * @brief Remove the OJD gamepad in a slot.
   *
   * @param nr Global gamepad index.
   * @return `true` when the slot held an OJD gamepad.
   */
  bool free_gamepad(int nr);

  /**
   * @brief Send a state to the OJD gamepad in a slot.
   *
   * @param nr Global gamepad index.
   * @param state Gamepad state.
   * @return `true` when the slot holds an OJD gamepad.
   */
  bool gamepad_update(int nr, const gamepad_state_t &state);
}  // namespace platf::ojd
