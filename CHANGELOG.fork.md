# Changelog

Changes in this fork, relative to upstream [Sunshine](https://github.com/SunshineStream/Sunshine). Upstream's own
history is in [docs/changelog.md](docs/changelog.md).

## [2026.11.0] — unreleased

First release. Virtual gamepads on a macOS host through
[OpenJoystickDriver](https://github.com/OpenJoystickDriver/OpenJoystickDriver) (OJD), building on
[srikanthamsa/sunshine-macos-gamepads](https://github.com/srikanthamsa/sunshine-macos-gamepads), where
srikanthamsa did the original work. Based on upstream Sunshine `master` as of 2026-11-28 (`738edb64`). Source only:
there's no signed or notarized download yet, so build it as the README describes.

Tested on macOS 27.2 (Apple silicon) with OJD 0.6.0-alpha.4 (build 1.33.61), streaming Mass Effect Legendary
Edition to an Apple TV and an iPad with a Bluetooth Xbox controller.

### Added

- **OpenJoystickDriver gamepads on macOS.** With `ojd_gamepads = enabled`, each Moonlight gamepad gets its own
  connection to OJD's local endpoint, which publishes an SDL-compatible virtual HID gamepad that games see as a real
  controller. Every frame lists every control, since OJD treats a missing one as released. Measured from Sunshine's
  write to the pad's HID value, it adds about 0.7 ms (median).
- **Rumble** with `ojd_rumble = enabled`. A game's rumble goes back only to the client that owns the pad, and a timed
  rumble is stopped when its duration runs out, as a physical controller would.
- **`ojd_token`** for the endpoint token (`ojd access grant --token sunshine --scope control`). It's never logged.
  Leave it empty when OJD grants Sunshine by its code signature instead.
- **Settings in the web UI** under Configuration > Input, with documentation in `docs/configuration.md`. The home
  page no longer warns about a missing Virtual HID Broker license when OJD is on.
- **`capture_apps`** (macOS): stream only the windows of the listed apps (by name or bundle id) instead of the
  whole display, so the desktop, Dock, notifications and the lock screen stay out. Apps that start mid-stream are
  picked up within about 2 seconds.
- **`SUNSHINE_MACOS_SIGN_IDENTITY`** (CMake): re-sign the app with a real certificate after each build, so macOS
  privacy grants survive rebuilds.
- **macOS CI** (`.github/workflows/fork-macos.yml`): builds and runs the test suite on every push and pull request
  to `main`.
- Unit tests for the OJD client, run against a fake endpoint, so they don't need OJD installed.
- Issue templates for bug reports and feature requests.

### Changed

- **Bundle identifier** is `org.marquard.sunshine-gamepads` instead of upstream's `dev.lizardbyte.app.Sunshine`, so
  this build's privacy grants are separate from an installed upstream Sunshine. If you used an earlier build of
  this fork, grant Screen & System Audio Recording, Device Control and Data Access (Accessibility) and Local
  Network again.
- **Version** is `2026.11.0` instead of upstream's local `0.0.0`.
- The macOS privacy indicator (the purple recording dot) is left out of the captured frames.

### Fixed

- The d-pad did nothing and the sticks' Y axes were inverted (fixed in srikanthamsa's fork, carried over).
- A pad that OJD drops is reconnected after 1 s and resumes from its last state; a resumed Moonlight session keeps its
  pads instead of losing them.
- OJD's endpoint changes its `apiVersion` between alpha releases even when the messages stay the same
  (`v1alpha3` to `v1alpha4`). Sunshine now speaks whichever version OJD's `Challenge` names, so a version-only change
  no longer breaks the pads.

### Removed

- The `nexus-ojd` bridge from srikanthamsa's fork and its `ojd_socket_path` setting. The endpoint client is now
  `src/platform/macos/ojd_gamepad.{h,cpp}`, about 700 lines that replace about 2,700, and Sunshine finds the socket
  in the per-user temporary folder by itself.
- Resizing the running ScreenCaptureKit stream when a later session asked for another resolution. All sessions
  share one stream, so resizing it only moved the size mismatch to the earlier session.

### Known issues

- If a pad doesn't start, Sunshine falls back to libvirtualhid, which needs the paid broker, so the controller does
  nothing. The log names the cause on the `OpenJoystickDriver` line. After updating or reinstalling OJD, its driver
  extension may need allowing again (`ojd diagnose`, then `ojd transport-extension activate`).
- No motion, touchpad or battery: OJD chooses the virtual pad's profile, and Sunshine doesn't pass the client
  controller's extra capabilities on.
- Tested with one pad and one client at a time.
- OJD is alpha software, and its endpoint protocol may still change.
- The tray is off in the documented build, because it needs Qt.

### Upstream compatibility

With `ojd_gamepads` off and `capture_apps` empty, Sunshine behaves as upstream does. The libvirtualhid and ViGEmBus
paths and the `gamepad_driver` setting are unchanged.
