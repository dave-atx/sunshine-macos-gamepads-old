/**
 * @file src/platform/macos/ojd_gamepad.h
 * @brief Declarations for virtual gamepads through OpenJoystickDriver's local endpoint.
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

// local includes
#include "src/platform/common.h"

/**
 * @brief Virtual gamepads published by OpenJoystickDriver (OJD).
 *
 * Creating a HID device on macOS needs an entitlement Apple grants per team. OJD is a separately
 * signed app that holds it and offers a local endpoint (docs/sdk/endpoint.md in its repository):
 * JSON lines over a Unix socket, where a `FeedRequest` publishes a virtual gamepad that `Frame`
 * lines drive and that reports the game's rumble. Each Sunshine gamepad holds one connection.
 */
namespace platf::ojd {
  /**
   * @brief The endpoint schema version this client was written against.
   *
   * OJD accepts only its own version and bumps it even when the messages used here stay the same
   * (v1alpha3 to v1alpha4 changed nothing but the string). A connection speaks the version the
   * endpoint's `Challenge` names, so such a bump keeps working; this one is the fallback.
   */
  inline constexpr std::string_view api_version = "openjoystickdriver/v1alpha3";

  /// The name of the endpoint token Sunshine presents (`ojd access grant --token sunshine`).
  inline constexpr std::string_view token_name = "sunshine";

  /**
   * @brief A rumble command from a game, as the endpoint reports it.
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
   * @brief Encode a Moonlight gamepad state as one endpoint `Frame` line.
   *
   * @param state Gamepad state.
   * @param version The `apiVersion` the connection speaks.
   * @return JSON frame followed by a newline. Every control is listed, since OJD treats an omitted one as neutral.
   */
  std::string frame_line(const gamepad_state_t &state, std::string_view version = api_version);

  /**
   * @brief Decode a `RumbleCommand` line from the endpoint.
   *
   * @param line One line without its newline.
   * @return The rumble command, or empty for any other line.
   */
  std::optional<rumble_t> parse_rumble(std::string_view line);

  /**
   * @brief Compute the token proof for a `Hello`.
   *
   * @param token The endpoint token.
   * @param nonce The `Challenge` nonce.
   * @return Lowercase hex HMAC-SHA256 of the hello lines, keyed with the token's SHA-256.
   */
  std::string hello_proof(std::string_view token, std::string_view nonce);

  /**
   * @brief The endpoint socket of the current user.
   *
   * @return `com.openjoystickdriver.endpoint.sock` in the per-user temporary folder.
   */
  std::string default_socket_path();

  /**
   * @brief One endpoint connection that publishes a virtual gamepad, and the thread that feeds it.
   *
   * The thread writes the latest state, keeps the feed alive while the pad is idle, reports rumble
   * and ends it when its duration runs out, and reconnects if the endpoint drops the connection.
   */
  class feed_t {
  public:
    using rumble_fn = std::function<void(const rumble_t &)>;  ///< Receives each rumble change.

    /**
     * @brief Prepare a feed; nothing connects until start().
     *
     * @param socket_path Endpoint socket.
     * @param token Endpoint token, or empty when OJD grants Sunshine by its code signature.
     * @param on_rumble Called on the feed's thread for each rumble command and when one expires.
     */
    feed_t(std::string socket_path, std::string token, rumble_fn on_rumble);
    feed_t(const feed_t &) = delete;
    feed_t &operator=(const feed_t &) = delete;

    /**
     * @brief Close the connection, which removes the gamepad.
     */
    ~feed_t();

    /**
     * @brief Connect, publish the gamepad and wait until the endpoint confirms it.
     *
     * @param timeout Longest time to wait.
     * @return `true` once the gamepad is up; `false` when the endpoint refused or timed out.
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
    bool run_connection();
    void set_state(state_e new_state);

    std::string socket_path;
    std::string token;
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
   * @brief Check whether gamepads should use OJD.
   *
   * @return `true` when `ojd_gamepads` is enabled.
   */
  bool available();

  /**
   * @brief Publish an OJD gamepad for a Sunshine gamepad slot.
   *
   * @param id Gamepad identifiers.
   * @param feedback_queue Queue that receives rumble for the client.
   * @return 0 on success; -1 when OJD is disabled or the gamepad did not start.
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
