# Sunshine with virtual gamepads on macOS

A fork of [Sunshine](https://github.com/SunshineStream/Sunshine), the self-hosted game stream host for Moonlight,
that makes controllers work when the host is a Mac. A controller connected to a Moonlight client (an Apple TV, iPad,
iPhone, another computer, etc) shows up to the game as a real HID gamepad, rumble included. SIP stays on and no
paid license is involved.

This builds on [srikanthamsa/sunshine-macos-gamepads](https://github.com/srikanthamsa/sunshine-macos-gamepads),
where srikanthamsa did the original work: working out that OpenJoystickDriver's endpoint could stand in for an
entitlement Sunshine can't hold, writing the first bridge to it, giving the app its own bundle identifier and stable
signing, and checking that disabling SIP isn't a way around any of it. Thanks to them for all of it. This fork
replaces their bridge with OJD's own `ojd virtual feed` command, adds rumble, and carries a few ScreenCaptureKit
changes described below.

> [!NOTE]
> Pre-release, and there are no binary releases yet; build it from source. It's in daily use on one Mac (macOS 27.2,
> Apple silicon) with OpenJoystickDriver 0.6.1, streaming to an Apple TV and an iPad with a Bluetooth Xbox
> controller. Use OJD 0.6.1 or later: 0.6.0 doesn't launch
> ([OpenJoystickDriver#94](https://github.com/OpenJoystickDriver/OpenJoystickDriver/issues/94)), and the 0.6.0
> pre-releases open a new service connection for every frame `ojd virtual feed` sends, which adds about 11 ms of input
> latency ([OpenJoystickDriver#81](https://github.com/OpenJoystickDriver/OpenJoystickDriver/issues/81)).

## Why a fork is needed

To create a virtual HID device, a macOS app needs the `com.apple.developer.hid.virtual.device` entitlement, which
Apple grants to a team only after it applies and is approved. Upstream Sunshine has two ways to emulate a gamepad on
macOS: the paid [Virtual HID Broker](https://github.com/LizardByte/libvirtualhid), which holds that entitlement, or
nothing. If you'd rather pay for the broker, use stock Sunshine; it's the simpler route.

[OpenJoystickDriver](https://github.com/OpenJoystickDriver/OpenJoystickDriver) (OJD) is a separately signed, notarized
app that also holds the entitlement. Its `ojd virtual feed` command publishes a virtual gamepad and drives it from
JSON lines on stdin. This fork runs that command, so Sunshine never creates a HID device itself.

```
Moonlight client + controller
        │  controller packets
        ▼
Sunshine ── one `ojd virtual feed` per pad ──▶ OpenJoystickDriver ──▶ virtual HID gamepad ──▶ the game
        ◀──────────────── rumble ────────────────┘
```

Each Sunshine gamepad runs its own `ojd virtual feed --as sdl-compatible` and writes a frame line to its stdin for
each state change. The game's rumble comes back on its stdout and goes only to the client that owns the pad. OJD
handles its own protocol, versioning and access control, so there's no token to set up, and a version bump in OJD
doesn't need a Sunshine update. If the process exits mid-stream (OJD restarted, for example), Sunshine starts it
again with the last state. If a pad doesn't start, Sunshine falls back to its usual libvirtualhid path. The code is in
[`src/platform/macos/ojd_gamepad.cpp`](src/platform/macos/ojd_gamepad.cpp); from the write to the pad's HID value it
adds about 1.5 ms (median, OJD 0.6.1).

## Setup

Requires macOS 14.2 or later and a Moonlight client.

### 1. Install OpenJoystickDriver

Download the DMG from OJD's [releases](https://github.com/OpenJoystickDriver/OpenJoystickDriver/releases), drag
**OpenJoystickDriver.app** into Applications and open it. It asks for Input Monitoring and Accessibility (Device
Control and Data Access on macOS 27), and for its driver extension to be allowed in System Settings > General > Login
Items & Extensions > Driver Extensions.

OJD can install an `ojd` command at `/usr/local/bin/ojd`. If it isn't there:

```sh
ln -sf /Applications/OpenJoystickDriver.app/Contents/MacOS/OpenJoystickDriver /usr/local/bin/ojd
```

Then check that everything passes:

```sh
ojd diagnose
```

### 2. Configure Sunshine

In the web UI (`https://localhost:47990`), go to **Configuration > Input > OpenJoystickDriver gamepads**, or add the
settings to `~/.config/sunshine/sunshine.conf`:

```ini
controller = enabled
ojd_gamepads = enabled
ojd_rumble = enabled
```

`ojd_gamepads` turns the OJD backend on; Sunshine runs `/usr/local/bin/ojd`, or the binary inside
`/Applications/OpenJoystickDriver.app` if the command isn't installed.
`ojd_rumble` sends the game's rumble back to the Moonlight client. With `ojd_gamepads` off, gamepads behave as they do
upstream. Restart Sunshine after changing these.

### 3. Grant Sunshine's permissions

macOS keys each grant to the app's bundle identifier (`org.marquard.sunshine-gamepads`) and its signature, so a build
with a different identifier or signing certificate needs every grant again. In System Settings > Privacy & Security:

| Permission | What it's for | When macOS asks |
|---|---|---|
| Screen & System Audio Recording | Video, and system audio when no `audio_sink` is set | When Sunshine starts; restart Sunshine after granting |
| Device Control and Data Access (Accessibility before macOS 27) | Moonlight's mouse and keyboard | When Sunshine starts; if Sunshine isn't listed, add it with + |
| Local Network | Finding clients and connecting to them (macOS 15 and later) | First stream |
| Microphone | Capturing audio from an `audio_sink` device | First stream, and only with `audio_sink` set |
| Automation (per app) | App commands that script other apps with `osascript`, e.g. System Events | The first time each command runs |

Gamepads need no grant for Sunshine itself; OJD's own permissions cover them. Do the first stream sitting at the Mac,
because the prompts appear on its screen.

### 4. Pair and play

Pair the Moonlight client, start an app, and pick up the controller. Sunshine's log should show:

```
Info: Gamepad 0 uses OpenJoystickDriver with rumble
```

and `ojd status` lists the published pad while the stream runs.

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| Log shows `OpenJoystickDriver gamepad didn't start`, then the gamepad falls back to libvirtualhid | Check the `OpenJoystickDriver:` lines just above it. If `ojd diagnose` warns about `transport-extension-registration`, OJD's driver extension isn't registered (`ojd diagnose` warns about `transport-extension-registration`). This happened after OJD was replaced with another build. Run `ojd transport-extension activate`, allow it under Login Items & Extensions > Driver Extensions, then restart the stream. |
| Controller does nothing, log shows `create libvirtualhid gamepad: macOS broker directory is missing` | That line is the fallback. The cause is the `OpenJoystickDriver` error just above it. |
| Screen Recording shows as allowed, but the log says `No screen capture permission!` | The build is ad-hoc signed, so its signature changes with every rebuild and the grant no longer matches. Sign it (see [Signing](#signing)), or run `tccutil reset ScreenCapture` after each rebuild and grant it again. |
| Mouse and keyboard from Moonlight do nothing | Device Control and Data Access (Accessibility) isn't granted to this build. |
| Stream audio crackles; the log shows `Lost N ms of audio: ...` | Sunshine's capture stalled for longer than its buffers hold. Heavy swapping is the usual cause (check `sysctl vm.swapusage`): quit memory-heavy apps or restart the Mac. Notification banners can stall the system audio tap too, so turn on Do Not Disturb while streaming. |
| Controller works but feels laggy | OJD is older than 0.6.1 (`ojd --version`). The 0.6.0 pre-releases add about 11 ms to each frame. Update OJD. |

## Limits

- **No motion, touchpad or battery.** OJD picks the virtual pad's profile (SDL-compatible), and Sunshine doesn't pass
  the client controller's extra capabilities on to it.
- **Tested with one pad and one client at a time.** Sunshine runs one `ojd virtual feed` per pad. srikanthamsa's earlier
  bridge was tested with four pads; this client hasn't been, and neither have several Moonlight clients at once.
- **OJD is still before 1.0.** The frame format of `ojd virtual feed` may still change.

## Other changes in this fork

- **`capture_apps`** (macOS): stream only the windows of the listed apps instead of the whole display, so the
  desktop, Dock, notifications and the lock screen stay out of the stream. See
  [docs/configuration.md](docs/configuration.md#capture_apps).
- The purple screen-recording indicator is left out of the captured frames. The upstream version of this is
  [SunshineStream/Sunshine#6160](https://github.com/SunshineStream/Sunshine/pull/6160).
- **System audio keeps up when the Mac is busy.** The system audio tap's ring buffer holds 200 ms instead of about
  40 ms, the tap gets 20 ms IO buffers instead of one 5 ms packet, and the queues from capture to encoder to sender
  hold 250 ms each. Before, a capture stall of more than about 40 ms dropped audio, heard as crackling. Audio that's
  still lost is logged as a warning. All but the IO buffer size was merged upstream in
  [SunshineStream/Sunshine#6213](https://github.com/SunshineStream/Sunshine/pull/6213).
- The app's bundle identifier is `org.marquard.sunshine-gamepads`, so its privacy grants are separate from an
  installed upstream Sunshine.
- The version is `2026.11.0` instead of upstream's local `0.0.0`.

Everything else follows upstream Sunshine, merged regularly.

## Building from source

Needs Xcode's command line tools, [Homebrew](https://brew.sh) and [uv](https://docs.astral.sh/uv/). The steps below
match what CI runs ([`.github/workflows/fork-macos.yml`](.github/workflows/fork-macos.yml)).

```sh
brew install boost cmake node pkgconf icu4c@78 miniupnpc ninja openssl@4 opus

git clone --recursive https://github.com/dave-atx/sunshine-macos-gamepads.git
cd sunshine-macos-gamepads
uv sync --locked --no-install-project

icu="$(brew --prefix icu4c@78)"
export CPPFLAGS="-I$icu/include" LDFLAGS="-L$icu/lib" LIBRARY_PATH="$icu/lib"
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_DOCS=OFF \
  -DBUILD_TESTS=OFF \
  -DSUNSHINE_ENABLE_TRAY=OFF \
  -DICU_ROOT="$icu" \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@4)" \
  -DOpus_ROOT_DIR="$(brew --prefix opus)" \
  -DSUNSHINE_MACOS_SIGN_IDENTITY="Apple Development: Your Name (TEAMID)"
cmake --build build
open build/Sunshine.app
```

The tray needs Qt, which this build doesn't use, so it's off. Set `-DBUILD_TESTS=ON` to build the test suite, then
run `build/tests/test_sunshine --gtest_filter='-*AudioTest*'` (the audio tests wait on a microphone prompt). The
OJD bridge's tests are in
[`tests/unit/platform/macos/test_ojd_gamepad.cpp`](tests/unit/platform/macos/test_ojd_gamepad.cpp) and run against
a shell stand-in for `ojd virtual feed`, so they don't need OJD installed.

CI also builds against [a libdisplaydevice branch](https://github.com/dave-atx/libdisplaydevice) that keeps display
ids stable on Apple silicon (LizardByte/libdisplaydevice#332), via
`-DCPM_libdisplaydevice_SOURCE=/path/to/libdisplaydevice`. Without it, Sunshine uses upstream's libdisplaydevice.

### Signing

CMake leaves the app ad-hoc signed, and an ad-hoc signature is a hash of the exact binary. It changes on every
rebuild, so macOS stops matching the privacy grants to the app: System Settings shows Screen Recording as allowed,
and Sunshine still can't capture. `SUNSHINE_MACOS_SIGN_IDENTITY` re-signs the bundle with a real certificate after
each build, which gives it a requirement based on the identifier and certificate, so grants survive rebuilds. A free
Apple Development certificate is enough. Find yours with:

```sh
security find-identity -v -p codesigning
```

and check the result with:

```sh
codesign -d -r- build/Sunshine.app | tail -1
# identifier "org.marquard.sunshine-gamepads" and ...  -> grants survive rebuilds
# cdhash H"..."                                         -> grants break on the next build
```

The signed app isn't notarized, so copying it to another Mac isn't enough to run it there.

## Why not disable SIP?

From srikanthamsa's testing: signing your own binary with the restricted entitlement gets it killed by AMFI
(`Killed: 9`) even with SIP disabled, because SIP and AMFI are separate. Getting past AMFI as well takes
`amfi_get_out_of_my_way=1`, which on Apple silicon means dropping the boot policy to Permissive with `bputil`, a
system-wide security downgrade. Re-signing OJD with your own certificate fails the same way, since the entitlement is
tied to OJD's team. Going through OJD leaves `csrutil status` at `enabled`.

## Credits

- [srikanthamsa/sunshine-macos-gamepads](https://github.com/srikanthamsa/sunshine-macos-gamepads): the original
  fork this one builds on.
- [SunshineStream/Sunshine](https://github.com/SunshineStream/Sunshine): the host itself.
- [OpenJoystickDriver/OpenJoystickDriver](https://github.com/OpenJoystickDriver/OpenJoystickDriver): the virtual
  gamepad driver and its `ojd` command.
- [moonlight-stream](https://github.com/moonlight-stream): the client and its protocol.

Upstream's README is kept as [README.upstream.md](README.upstream.md), and the fork's changes are in
[CHANGELOG.fork.md](CHANGELOG.fork.md).

## License

GPL-3.0-or-later, the same as Sunshine.

OpenJoystickDriver has its own license,
[PolyForm Noncommercial 1.0.0](https://github.com/OpenJoystickDriver/OpenJoystickDriver/blob/main/LICENSE). This fork
runs its `ojd` command and doesn't include any of its code. Noncommercial use is covered; commercial use
needs a license from OJD's author.

This fork isn't affiliated with or endorsed by the Sunshine project.
