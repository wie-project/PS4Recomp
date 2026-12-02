# PS4Recomp

A macOS Apple Silicon ahead-of-time (AOT) static recompiler that translates PlayStation 4 (x86-64 ELF) binaries into native ARM64 executables and standalone `.app` bundles. No JIT, virtual machines, or MoltenVK required.

|                                                                   |                                                                          |
| :---------------------------------------------------------------: | :----------------------------------------------------------------------: |
|               ![Blood 1](images/blood_test_01.jpg)                |                   ![Blood 2](images/blood_test_02.jpg)                   |
|         ![Last Of Us Remastered](images/last_test_01.jpg)         |                  ![Yakuza 2](images/yakuza_test_02.jpg)                  |
| ![Drake’s Fortune — seaplane cabin](images/uncharted_test_01.jpg) | ![Drake’s Fortune — island shore and boat](images/uncharted_test_02.jpg) |

---

## Highlights

- **Native ARM64 Assembly AOT**: Direct AMD64 to ARM64 assembly translation with parallel Clang assembly and x86 Total Store Order (`-tso`) acquire/release memory semantics.
- **Metal 3 / 4 Graphics Backend**: GCN bytecode to MSL translation via `gcn-recompiler` and SPIRV-Cross, direct Metal render/compute pipelines, frame pacing, and zero-copy UMA physical direct memory aliasing.
- **Orbis Kernel & Subsystems**: Multi-module TLS, fiber-aware pthread synchronization primitives, event queues (`libkernel` equeues), asynchronous I/O, and virtual filesystem virtualization (`/app0`).
- **Media & Hardware Integration**: 48 kHz multi-channel host audio mixer (`libSceAudioOut`), ATRAC9 audio decoding (`libSceAjm`), VideoToolbox hardware H.264 and HEVC cutscene decoding (`libSceVideodec`, `libSceVideodec2`, `libSceVdecsw`), and native GameController support (`libScePad`).
- **macOS Bundle Packaging**: Automatic generation of self-contained macOS `.app` bundles with resource staging and ad-hoc code-signing.

---

## Compatibility Status

> PS4Recomp operates **exclusively on decrypted and extracted game folders** (`eboot.bin` and assets). For dumping/extracting PKG files on macOS using **[ps4-pkg-tools](https://github.com/xXJSONDeruloXx/ps4-pkg-tools)**

| Title                                      | Title ID    | Engine / Type       | Status       | Notes                                                                                                                                 |
| ------------------------------------------ | ----------- | ------------------- | ------------ | ------------------------------------------------------------------------------------------------------------------------------------- |
| **Yakuza 0**                               | `CUSA05070` | Kiwami Engine       | **Playable** | Starts, settings works, cutscenes and gameplay works in first mission                                                                 |
| **Driveclub**                              | `CUSA00093` | Evolution Engine    | **Playable** | Cutscenes and gameplay works                                                                                                          |
| **Gravity Rush Remastered**                | `CUSA01113` | SIE Japan Studio    | **Playable** | Boots, menus, cutscenes, gravity shift via DualSense gyro                                                                             |
| **Uncharted: The Nathan Drake Collection** | `CUSA02343` | Naughty Dog Engine  | **Playable** | Tested in _Drake’s Fortune_ only: intro, cutscenes, gunplay, HUD and 2D overlays at 1080p; the other collection entries are untested. |
| **The Last of Us Remastered**              | `CUSA00557` | Naughty Dog Engine  | **In-Game**  | Boots, renders 3D graphics and audio                                                                                                  |
| **The Last Guardian**                      | `CUSA03627` | Ico Japan Studio    | **In-Game**  | Boots, renders 3D graphics                                                                                                            |
| **Catherine: Full Body**                   | `CUSA14836` | Atlus Engine        | **In-Game**  | Starts. Has a graphic artifacts                                                                                                       |
| **Bloodborne: Game of the Year Edition**   | `CUSA03173` | FromSoftware Engine | **In-Game**  | Starts, settings, cutscenes and character editor works. The gameplay starts. Has a graphic artifacts                                  |     |
| **Hollow Knight: Silksong**                | `CUSA39420` | Unity 6             | **In-Game**  | 60 FPS on base M1                                                                                                                     |
| **Hogwarts Legacy**                        | `CUSA12824` | Unreal Engine 4     | **In-Game**  | Starts. Has a graphic artifacts                                                                                                       |
| **Wipeout Omega Collection**               | `CUSA07671` | Clever Beans / EPOS | **In-Game**  | Menus, sound and the first race. Other tracks untested                                                                                |
| **inFamous First Light**               | `CUSA00575` | in-house 3D engine | **In-Game**  | Menus, sound and the first level. Other levels untested                                                                                |
| **inFamous Second Son**               | `CUSA00004` | in-house 3D engine | **In-Game**  | Menus, sound and the first level. Other levels untested                                                                                |
| **The Order: 1886**               | `CUSA00785` | RAD Engine 4.0 | **In-Game**  | Menus, sound and the first level. Other levels untested                                                                                |

---

## Quick Start

### Prerequisites

- **macOS**: Apple Silicon (M1 / M2 / M3 / M4)
- **Go**: 1.27.1+
- **Xcode Command Line Tools**: `xcode-select --install`
- **Build Tools & Libraries**:
  ```bash
  brew install cmake ninja freetype ffmpeg
  ```

### Build from Source

```bash
# 1. Clone repository with submodules
git clone --recursive https://github.com/wie-project/PS4Recomp.git
cd PS4Recomp

# 2. Build standalone ps4-recomp binary
./scripts/build.sh
```

`scripts/build.sh` automatically checks submodules, builds required C/C++ static libraries (`gcn-recompiler`, `spirv-cross`, `libatrac9`), embeds runtime assets, and produces a single self-contained executable at `bin/ps4-recomp`.

Debug symbols: `./scripts/build.sh --debug` (or `PS4RECOMP_DEBUG=1`) keeps the symbols of `bin/ps4-recomp` and builds `gcn-recompiler` with debug info. A recompiled game gets debug symbols from `ps4-recomp -g`: the runtime and the generated code are compiled with `-g`, local symbols stay in the binary, and `<App>.app.dSYM` is written next to the bundle for lldb, Instruments and crash reports.

---

## Usage

### Analyze an Executable or Game Folder

Inspect CFG, control flow, instruction compatibility, and referenced PRX modules:

```bash
./bin/ps4-recomp analyze path/to/game
# or directly on eboot.bin:
./bin/ps4-recomp analyze path/to/game/eboot.bin
```

### Recompile & Build Game

PS4Recomp automatically finds `eboot.bin` and game assets in the provided game directory:

```bash
# Basic compilation to native ARM64 macOS .app bundle:
./bin/ps4-recomp build path/to/game -o path/to/build

# Fully standalone macOS .app bundle (bundles all game assets and dylibs for distribution):
./bin/ps4-recomp build path/to/game -o path/to/build --standalone

# Compile and immediately run the game:
./bin/ps4-recomp build path/to/game -o path/to/build -run
```

Once built, launch the game by double-clicking `<GameName>.app` in Finder, or run from terminal:

```bash
./build/ps4_app
```

### Settings

The first launch of a game asks for its language, PS4 Pro mode, MetalFX upscaling and the FPS counter. The window is in your macOS language and offers the languages the game's data names (its trophy packs; every PS4 language when they are missing). Open it again with **⌘,** in the game, or by holding **Option** at launch. Upscaling and the FPS counter change at once; language and PS4 Pro mode need a restart, which the window offers.

### Key CLI Options

| Flag                    | Description                                                                   | Default       |
| ----------------------- | ----------------------------------------------------------------------------- | ------------- |
| `-o`, `-out <dir>`      | Output directory for generated code, runtime, and `.app` bundle               | `"build"`     |
| `-e`, `-elf <file/dir>` | Path to input PS4 ELF binary or extracted game directory                      | Positional    |
| `-c`, `-compile`        | Compile emitted assembly to native ARM64 binary with Clang                    | `true`        |
| `-j`, `-jobs <num>`     | Number of parallel Clang assembler workers                                    | `NumCPU`      |
| `-O`, `-opt <level>`    | Clang optimization level (`0`, `1`, `2`, `3`, `s`, `z`)                       | `"2"`         |
| `-r`, `-run`            | Run the compiled binary after successful compilation                          | `false`       |
| `--standalone`          | Create a self-contained macOS `.app` bundle with bundled dylibs and resources | `false`       |
| `--tso`                 | x86 Total Store Order memory model (acquire/release semantics)                | `true`        |
| `--app-dir <dir>`       | Host directory mapping to `/app0` for game assets                             | Auto-detected |
| `--asan`                | Compile runtime with AddressSanitizer and LeakSanitizer                       | `false`       |
| `-g`, `--debug`         | Debug symbols: clang `-g`, local symbols kept, `<App>.app.dSYM` written       | `false`       |
| `--patches <xml>`       | shadPS4-format patch XML applied to the executable before analysis            | —             |
| `--patch <name>`        | Name (`Metadata Name`) of a patch set in `--patches` to apply; repeatable     | —             |

### Game Patches

`build` can apply game patches written in the shadPS4 patch XML format. The selected patch sets are written into the executable's ELF image before anything reads it, so patched code is discovered and lifted like any other code and patched data lands in `guest_image.bin`. Nothing is patched at run time.

```bash
./bin/ps4-recomp build path/to/CUSAxxxxx -o path/to/build \
    --patches path/to/CUSAxxxxx.xml \
    --patch "Skip Intro" --patch "60 FPS"
```

- Only the sets named with `--patch` are applied, in that order; the XML `isEnabled` attribute is ignored.
- The build fails unless the file's `<TitleID>` contains the game's `TITLE_ID`, each set exists exactly once for the game's `APP_VER` (both from `sce_sys/param.sfo`), and its `AppElf` names the binary being built.
- Addresses follow shadPS4: a line at `Address` writes guest address (`p_vaddr`) `Address - 0x400000`. Every line must fall inside the file-backed part of a loadable segment (not `.bss`, not unmapped space), must not overlap another line or a relocation target, and must use a supported type: `bytes` (hex string), `byte`, `bytes16`, `bytes32`, `bytes64` (integer, `0x` hex or decimal, little-endian), `float32`, `float64` (little-endian) or `utf8` (NUL-terminated). Pattern-scan types (`mask`, `mask_jump32`) and `utf16` are rejected.
- The applied writes (patch address, guest address, file offset, old and new bytes) are recorded in `patch_report.txt` in the output directory, and with `--json` the `done` event lists the applied set names.

---

## Controls & Input Mapping

PS4Recomp provides native game controller support via Apple's GameController framework (DualShock 4, DualSense, Xbox Wireless, and Nintendo Switch controllers are detected automatically over Bluetooth or USB). A DualShock 4 or DualSense touch pad reports its click and up to two finger positions, like the PS4 pad (1920x943, each new finger gets a new id).

When playing without a physical controller, built-in keyboard emulation is active whenever the game window is focused:

### Keyboard to DualShock 4 Mapping

The layout is made for a laptop keyboard: the left hand rests on `WASD`, the right hand on the arrow keys. Every input has exactly one key, and none needs `Fn`, a numeric keypad or a key combination. Controls on the left side of the pad sit under the left hand, controls on the right side under the right hand.

| PS4 Controller Input       | Key                        | Where / Why                                             |
| -------------------------- | -------------------------- | ------------------------------------------------------- |
| **Left Stick**             | `W` `A` `S` `D`            | Movement                                                |
| **Right Stick**            | `↑` `←` `↓` `→`            | Camera, right hand                                      |
| **Cross (✕)**              | `Space`                    | Left thumb; jump / confirm                              |
| **Square (◻)**             | `F`                        | Face buttons form a diamond like the pad's:             |
| **Triangle (△)**           | `T`                        | `T` on top, `F` left, `G` right,                        |
| **Circle (◯)**             | `G`                        | `Space` at the bottom                                   |
| **L1** / **R1**            | `Q` / `E`                  | The keys left and right of `W`                          |
| **L2** / **R2**            | `Left Shift` / `Right Shift` | The Shift key on the trigger's side (full pull)       |
| **L3** / **R3**            | `Left Option` / `Right Option` | Thumbs, as on the pad                               |
| **D-Pad ← ↑ ↓ →**          | `1` `2` `3` `4`            | Same order as a MacBook's arrow row                     |
| **Options**                | `Escape`                   | Pause menu                                              |
| **Touch Pad Click**        | `Tab`                      | Finger on the left half                                 |
| **Touch Pad Click (right)**| `` ` `` (Backtick)         | Finger on the right half                                |
| **Motion: Tilt Sideways**  | `H`                        | Hold the pad rolled 90° right                           |
| **Motion: Shake**          | `N`                        | SixAxis shake (1g at 6 Hz) while held                   |
| **Quit Application**       | `Cmd + Q`                  | Cleanly terminate runtime                               |

Keys held when the game window loses the focus (for example on `Cmd + Tab`) are released. A connected controller and the keyboard work at the same time.

### Mouse, Microphone and Network

- **Mouse (`libSceMouse`)**: off by default, as in shadPS4 (`use_mice_as_mice`). Run with `PS4_MOUSE=1` to use the host mouse as a PS4 mouse: once the game initializes the library, the cursor is hidden and captured in the game window, and motion, the five buttons and the wheel reach the game. Without it, games see a disconnected mouse.
- **Microphone (`libSceAudioIn`)**: input ports capture the default macOS input device (macOS asks for microphone permission on first use). Run with `PS4_AUDIO_IN=none` to disable capture; ports then deliver silence and report no device.
- **Camera (`libSceCamera`)**: no camera by default, as in shadPS4 (`camera_id` -1): `sceCameraIsAttached` reports none and hardware calls answer `NOT_CONNECTED`. Run with `PS4_CAMERA=<index>` to use a macOS video capture device (0 is the first, built-in cameras before external ones) as the PlayStation Camera; frames are captured with AVFoundation at 1280x800 and delivered as YUV422, RAW16 or RAW8 per the game's config (macOS asks for camera permission on first use).
- **Network state (`libSceNetCtl`)**: disconnected by default, as in shadPS4 (`isConnectedToNetwork`): games see no connection and `sceNetCtlGetInfo` answers `NOT_CONNECTED`. Run with `PS4_NETWORK=1` to report the host connected: the state is IP-obtained and the address, netmask, gateway and hardware address are those of the host interface that routes to the Internet. There is no signaling server, so the NAT information has no STUN result either way.
- **P2P sockets (`libSceNet`)**: `SOCK_DGRAM_P2P` and `SOCK_STREAM_P2P` sockets share one UDP socket, as in shadPS4: datagrams with virtual ports, TCP over UDP, and the keys, AES-CFB encryption and HMAC-SHA1 signatures NP installs. It starts with the first P2P socket on UDP port `PS4_P2P_PORT` (shadPS4's `p2p_port`: default 3658, the PS4's; 0 for any free port), or one of the next 16 ports when that one is taken.
- **HTTP (`libSceHttp`, `libSceHttp2`)**: as in shadPS4, requests go out only with `PS4_NETWORK=1` (through the system libcurl); disconnected, every request fails as a name resolution failure. `PS4_HTTPS_DISABLED=1` turns off server certificate verification (shadPS4's forced-HTTPS-disabled setting). Host overrides send chosen endpoints elsewhere, e.g. to a private server: a JSON object such as `{"api.example.com": "http://localhost:8080", "*": "http://localhost:8080"}` (keys `scheme://host:port`, `host:port`, `host` or `*`) in `host_overrides/<TITLE_ID>.json` for one game or `host_overrides.json` for all, under `~/Library/Application Support/PS4Recomp` (`$PS4RECOMP_DATA_DIR`), or at the path in `PS4_HTTP_HOST_OVERRIDES_JSON`. `PS4_HTTP_LOG=1` logs the library's calls.
- **USB storage (`libSceUsbStorage`)**: one virtual USB drive, as in shadPS4: the folder `~/Library/Application Support/PS4Recomp/mnt/usb0` (`$PS4RECOMP_DATA_DIR/mnt/usb0`) is created at startup and mounted at `/mnt/usb0`; games see the drive while that folder exists and list or map its files there.

### Licenses

`libSceNpEntitlementAccess` reads the SKU flag and add-on content entitlement keys from license files copied from a console, as shadPS4 does: place `<service id>.idx` with its `<service id>.rif` container (or a single `<service id>.rif`) in `~/Library/Application Support/PS4Recomp/licenses` (`$PS4RECOMP_DATA_DIR/licenses` when that variable is set). A game application (`CATEGORY` `gd`) needs no license for its SKU flag.

`libSceAppContent` also lists the license-only add-ons (content type `0x1C00`) of these license files, for the game's own service and for each service its `param.sfo` links through `SERVICE_ID_ADDCONT_ADD_1`..`7`.

### Add-on content

`libSceAppContent` finds add-ons (DLC) as shadPS4 does, per service: unpacked add-on folders, each with its `sce_sys/param.sfo` (`CATEGORY` `ac`), go in `addcont/<title id>` next to the game directory, for example `addcont/CUSA01234/<add-on>` beside `CUSA01234/`. The game's own add-ons may also be placed in `<game directory>/addcont`. A linked service's add-ons go under its own title id (the `CUSAXXXXX` part of `SERVICE_ID_ADDCONT_ADD_<n>`). The entitlement key of an add-on comes from its `sce_sys/license.info` (or `sce_sys/license.dat`). `.zar` add-on archives are not read.

### User

The runtime logs in one user, the initial user on player 1, as shadPS4 does with one controller. Its name is the macOS account name, and libSceUserService reports its login once when the game starts.

### shadNet (online)

As in shadPS4, the user can sign in to a shadNet server (shadPS4's replacement for PSN). Put the account in `~/Library/Application Support/PS4Recomp/shadnet.json` (`$PS4RECOMP_DATA_DIR/shadnet.json`, or the file `PS4_SHADNET_CONFIG` names):

```json
{
  "enabled": true,
  "server": "shadnet.example.org:31313",
  "npid": "MyOnlineId",
  "password": "...",
  "token": "",
  "appear_offline": false,
  "np_country": "us",
  "np_language": "en",
  "np_age": 13,
  "np_date_of_birth": "2000-01-01"
}
```

The NP handler probes the server, signs the user in when the game first uses `libSceNpManager` and keeps the session (reconnecting after a dropped connection). `libSceNpManager` then reports the user signed in, with the account's NP id and account id, PS Plus granted, and the profile values above (shadPS4's defaults when missing). Without the file, with `"enabled": false`, or when the server is unreachable or speaks another protocol version, everything behaves as shadPS4 without a shadNet sign-in: the player is signed out, and `sceNpCheckCallback` reports the signed-out state to the NP state callbacks once the game has read the login event. The signed-in user's server requests go to the shadNet session: `libSceNpAuth` authorization codes (the ID token is shadPS4's fixed placeholder), `libSceNpUtility` online id lookups, the `libSceNpScore` rankings, scores, board info and game data, and the `libSceNpTus` title user storage (variables and data blobs per slot, by NP id, account id or virtual user, for one user, several users or the friend list) and `libSceNpTss` title small storage. Score, TUS and TSS requests carry the title's NP communication id from `sce_sys/npbind.dat` (selected by the title context's service label, as shadPS4 guesses it); a title without one gets `SCE_NP_COMMUNITY_ERROR_INVALID_ARGUMENT`. A request still waiting for its reply when the session ends completes with `SCE_NP_ERROR_SIGNED_OUT`. The client and its protobuf tables follow shadPS4's `src/shadnet` (`go run ./cmd/shadnet-protogen` regenerates `pkg/runtime/modules/shadnet/shadnet_pb.{h,c}` from `tools/shadps4/src/shadnet/shadnet.proto`). shadPS4's on-screen shadNet notifications (friend requests, a full matchmaking service) are written to the log.

### Store dialog

`libSceNpCommerce` opens a native window in place of the PlayStation Store, as shadPS4 does: it shows what the game asked for (store category, product, code redemption, checkout, downloads or Plus) and offers the mode's action ("Simulate purchase", "Redeem code", "Join Plus") or Close. The action only reports a purchase to the game; nothing is bought or downloaded. The store icon a game requests is drawn over the bottom of the game window.

### Invitation and profile dialogs

`libSceInvitationDialog` and `libSceNpProfileDialog` open native windows like shadPS4's. They do not use the shadNet session yet, so these windows show what shadPS4 shows without a shadNet sign-in. The invitation dialog has no friends to pick and no pending invitations, and its Send delivers nothing. The profile dialog shows the target player with "This player's profile could not be loaded." and a Close button.

---

## Project Structure

```text
├── cmd/
│   ├── ps4-recomp/              # Main CLI entry point
│   └── lifter-difftest-asm/     # AMD64 vs ARM64 differential test harness
└── pkg/
    ├── analyzer/                # Reachable CFG & instruction coverage analyzer
    ├── disasm/                  # Instruction decoder & jump-table recovery
    ├── elfloader/               # ELF64/PRX parser & multi-module TLS linker
    ├── lifter/                  # AMD64 to ARM64 assembly lifter (TSO, SIMD, FPU)
    ├── emitter/                 # Assembly partitioner, bridge trampolines & NID shims
    └── runtime/                 # Host runtime & Orbis/POSIX kernel ABI
        ├── core/                # Guest context & Mach-O crash handlers
        ├── kernel/              # Direct memory, sync pools, threading, VFS
        └── modules/             # HLE modules (VideoOut, AudioOut, GnmDriver, Pad, etc.)
```

---

## Contributing Guidelines

- **English only**: All code comments, documentation, and commit messages must be written in English.
- **Strict verification**: All modifications must pass `go test -count=1 ./...` and `go vet ./...` cleanly with zero regressions. No artificial stubs returning 0 where honest implementation is required.
- **Clean code & low allocations**: Profile with Go analysis tools to ensure minimal allocations and memory safety.

---

## Credits & Acknowledgements

Special thanks to the open-source PlayStation emulation and research communities:

- **[shadPS4](https://github.com/shadps4-emu/shadPS4)** — HLE module architecture and system behavior documentation.
- **[OpenOrbis](https://github.com/OpenOrbis)** — Open-source PS4 toolchain and reverse engineering.
- **[ps4libdoc](https://github.com/idc/ps4libdoc)** — Symbol dictionaries and NID-to-name mappings.
- Forks of the project, which help to develop it further

---

## Legal Notice

PS4Recomp is an independent educational and research project into ahead-of-time binary translation. It does not distribute, bundle, or contain any copyrighted PlayStation 4 system libraries, firmware files, or proprietary encryption keys. "PlayStation", "PlayStation 4", "PS4", and "Orbis OS" are registered trademarks of Sony Interactive Entertainment Inc. All commercial game titles and assets belong to their respective owners.

---

## License

[GPL-2.0](LICENSE)
