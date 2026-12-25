# Native apps from the store

Apps written in C/C++ for the Cardputer, installed from the store onto the SD card and run on the device
itself, with the same API and the same look as the apps built into the firmware. They are how the firmware
gets smaller (the games alone are ~480 KB of it) and how new apps ship without a firmware release.

Store side: [indecenti/nucleoos-cardputer-store](https://github.com/indecenti/nucleoos-cardputer-store),
channel `native` (`apps/native/<id>/`). Store format and the web channel: its `docs/format.md`.

## What a native app is

A `.nap` file: an ELF32 Xtensa shared object (position independent, `-fPIC`) linked with
`sdk/native/nap.ld` into exactly three load segments, and nothing else:

| Segment | Flags | Holds | At run time |
|---|---|---|---|
| text | R+X | code, PLT stubs, literal pools, the dynamic tables | flash scratch region, instruction bus |
| rodata | R | constants, strings, jump tables | the same flash pages, through the data bus |
| data | RW | GOT, init/fini arrays, `.data`, `.bss` | a heap block, allocated at load |

It imports firmware functions **by name** from the ABI export table and exports two symbols:

- `nucleo_native_info` — a `nap_info_t` (plain data, read before anything runs): magic `NAP1`, ABI level,
  flags, layout fingerprint, extra RAM it needs, and its store id;
- `nucleo_native_main` — called once after relocation; it calls the app's usual registration function, whose
  `nucleo_app_register` the firmware captures.

So porting an existing app is no rewrite: the same source file, the same `nucleo_app_def_t`, the same
`d.fillRect(...)`, compiled a second way. `sdk/native/include/nucleo_native.h` has the details.

## The ABI

`sdk/native/abi/v<N>.txt` lists what a module may import: libc/libm/libgcc helpers, the app framework
(`nucleo_app_*`), drawing (the LovyanGFX methods and fonts, `gui::`, `lg::`), keyboard, touch, IMU, audio,
files, `pnet` multiplayer, cJSON, time. Level 1 is everything the built-in games use, minus what is unsafe for
a module (below). `tools/native/gen-exports.mjs` turns it into `firmware/components/nucleo_app/nap_exports.S`,
a sorted `{name, address}` table the loader binary-searches.

The rules that keep an installed app working across OS updates:

1. **A level only grows.** A name, once listed, keeps its signature and meaning in every later firmware. New
   names mean a new level: `v2.txt` = `v1.txt` + additions (the generator refuses a level that drops or
   reroutes a name). A firmware exports every level up to its own; a module built for a higher level than
   the firmware has is refused at install (`ST_E_ABI`) and at load.
2. **A name the firmware does not have fails the firmware build** (the table is assembly: an unknown symbol
   is a link error), never an app on a user's device. Every name in v1 was checked this way.
3. **`name = target`** exports a firmware guard under the usual name: `nucleo_app_register` is
   `nucleo_native_capture_register`, which accepts a registration only during `nucleo_native_main`.
4. **The layout fingerprint.** Inline code in a module (LovyanGFX methods, struct fields) bakes in the shape
   of firmware types. `nucleo_native_layout()` hashes the LovyanGFX version and the size and key offsets of the
   shared types (`LGFXBase`, `LGFX_Sprite`, `nucleo_app_def_t`, `gui::Menu`...) — not the ABI level, which only
   adds names, so a new level never invalidates the modules already installed. Module and firmware compute it
   from the same header; a different value is refused at load. When a firmware update changes it, the store
   rebuilds every native app from its recipe and publishes them with the firmware.
   Level 2 (2026-10-27) = level 1 + the second-screen helpers the games use (`lg::tap`, `lg::field`,
   `lg::frame` with the touch flag, `nucleo_touch_add_pad`, `nucleo_touch_add_scroll`).
   Level 3 = level 2 + the rest of the `lg::` two-screen kit (`list`, `text_list`, `row_text`, `row_tap`, `tabs`,
   `header`, `panel`, `message`), first needed by Tank Duel.
   Level 5 = level 4 + `nucleo_app_take_open_file` (the Games gallery opens an emulator on one cartridge, by its
   full path). The emulators' recipes move to level 5; the other modules keep the level of their recipe.
   Level 6 = level 5 + `nucleo_cowork_run` / `_wait` / `_stop`: a job on the core the app does not run on
   (`nucleo_app/nucleo_cowork.c`, a worker created on first use, removed by stop). The job must only compute: the
   external panel shares the SD card's SPI bus, and a first NES build that pushed the panel from the worker
   tripped the task watchdog on the ADV. The NES computes its pixels there (see `native-emulation.md` §8).
   Level 4 = level 3 + what the two emulators need (51 names): the sprite panel behind their scaler, the PCM sink,
   the second-screen surface and exclusive-mode calls, the heap probes, a few libc/libgcc helpers and the ROM
   inflater for zipped cartridges.
   Level 6 = level 5 + the second core (`nucleo_cowork_*`).
   Level 7 = level 6 + the network an app may have (`nucleo_tcp_*`, below), its secrets (`nucleo_secret_*`), the
   raw touch pointer (`nucleo_touch_raw`, `nucleo_touch_raw_read`, `nucleo_touch_last`), the Cardputer's screen
   readback (`nucleo_extdisp_screen_size` / `_row`), `lg::settings_list`, `cJSON_IsString` / `cJSON_IsTrue` and
   `__lshrdi3`. First needed by VNC (Remote desktop).
   Level 10 = level 9 + the microphone (`nucleo_mic_open` / `_read` / `_level` / `_close`, below) and TLS
   connections (`nucleo_tcp_connect_tls`). First needed by a voice-assistant client (the XiaoZhi protocol:
   WebSocket + Opus over `wss://`).
   Level 11 = level 10 + what the timers and the measuring tools use: `app_ui_tabs`, `app_ui_list_key`, `app_ui_step`,
   `app_ui_frame_due`, `lg::setting`, the big-digit font (`Font7`), the IMU level and step counter (`nucleo_imu_level` /
   `_steps` / `_steps_reset` / `_debug`), `nucleo_notify_emit` and the language (`nucleo_tr`, `nucleo_i18n_lang`); and
   what SSH uses: `nucleo_app_set_typing_handler` and `nucleo_cowork_stack` (4 to 20 KB for the helper task's stack,
   set before `nucleo_cowork_start`, back to the default when it stops).

Not in v1, on purpose: the web server (`httpd_*`: a module's handlers would outlive it, and the web OS's
catch-all route is registered last, so a late endpoint is never reached), task creation, raw radio, OTA,
NVS, the registry, partitions. A module cannot outlive its own foreground life except through what the
framework already bounds (handlers it sets are cleared when the app closes).

### Network (level 7)

Sockets, lwIP and Wi-Fi are never exported. A module that needs a connection the user asked for uses
`nucleo_tcp.h`: TCP client connections the firmware opens for it — `nucleo_tcp_connect(host, port, ms)`, then
`_send`, `_recv`, `_readable`, `_close`, every call bounded in time (the waits feed the task watchdog), at most
`NUCLEO_TCP_MAX` (2) at once. Refused: loopback, `0.x`, multicast, broadcast and the device's own address, so an app
cannot reach the Cardputer's own services. `nucleo_tcp_connect` asks `nucleo_app_net_allowed()`
(`store_apps.cpp`): built-in apps may; a store app only when its signed record grants `net`. The framework closes
whatever an app left open when it closes. A store app with `net` gets its Solo boot **with** Wi-Fi (`NX_SOLO`,
decided by the store record before the module loads; the `wifi` games keep opening inline). The Store shows the
permission before installing, and `tools/store.py` rejects a module that imports `nucleo_tcp_*` without `net`, any
raw socket/lwIP/Wi-Fi name, or `net` below level 7 (store `docs/rules.md`, "Network, declared").

**TLS (level 10).** `nucleo_tcp_connect_tls(host, port, ms)` opens the same kind of connection over TLS; `_send`,
`_recv`, `_readable` and `_close` work on it unchanged. The certificate is **always** verified against the
firmware's CA bundle and the host name: there is no switch to accept any certificate (a server with a self-signed
certificate on the user's own network is reached with plain `nucleo_tcp_connect`). At most `NUCLEO_TCP_TLS_MAX` (1)
session at once, because one costs ~30-40 KB of heap while it lives: room for it is what a Solo boot gives a `net`
app. The handshake runs in steps (esp_tls's async connect), so the wait stays sliced and feeds the watchdog. New
errors: `NUCLEO_TCP_TLS` (handshake or certificate refused) and `NUCLEO_TCP_NOMEM`.

### Microphone (level 10)

`nucleo_mic.h`: live 16-bit mono PCM at `NUCLEO_MIC_RATE` (16 kHz, the rate every board delivers: the ADV
decimates its 48 kHz ADC to it). `nucleo_mic_open(16000)`, then `nucleo_mic_read(pcm, max, ms)` (samples, bounded
in time, watchdog fed), `nucleo_mic_level()` (peak of the last read, 0..100), `nucleo_mic_close()`. There is one mic
and one owner: the Voice Recorder's takes, the web dictation stream and an app claim the same mic
(`nucleo_recorder_app_open`, owner `NUCLEO_MIC_APP`), so `open` answers `NUCLEO_MIC_BUSY` while another holds it,
or while a sound plays. While an app holds it the speaker is off (they share the I2S WS line):
`nucleo_audio_pcm_open`, `_pcm_write` and `_play` refuse. A voice app records, closes, then plays: push-to-talk
through `nucleo_app_set_ptt_handler`. `nucleo_mic_open` asks `nucleo_app_mic_allowed()` (`store_apps.cpp`):
built-in apps may; a store app only when its signed record grants `mic` (perm line `perm mic`; a record without
the token grants nothing). The framework closes the mic when the app closes. The Store's install screen shows `mic` as "microphone"
(`app_store.cpp`); the store's tooling must enforce it like `net` (a module importing `nucleo_mic_*` without `mic`,
or `mic` below level 10, is rejected: store `docs/rules.md`).

**A voice app's Solo boot.** A store app with `mic` gets its Solo boot like a `net` app, with a 20 KB task stack
instead of 8 KB (`nucleo_store_app_solo_stack_kb` in `store_apps.cpp`, carried across the warm reboot in RTC memory
and range-checked by `nucleo_app_solo_stack()`; `main.c` falls back to 12 KB when the block is not there): an audio
codec's frames (Opus's `silk_encode_frame_FIX` alone is 9.5 KB) and a TLS handshake do not fit in 8 KB.

### XiaoZhi (store only, level 10)

`app_xiaozhi.cpp` (UI) + `xz_core.c` (protocol) + libopus 1.5.2 (`firmware/components/opus`, BSD-3-Clause, fixed
point, unmodified; nothing in the firmware calls it, so none of it is linked into the image). A client of the open
XiaoZhi protocol (github.com/78/xiaozhi-esp32): the public service (activation code through `/xiaozhi/ota/`) or a
server of one's own by its `ws://` address. Push-to-talk, half duplex, one phase at a time so the heavy parts never
share the heap: record (PCM to the SD card) -> encode (encoder 24.6 KB + a 16 KB pseudostack) -> exchange (WebSocket;
TLS for the public service; the answer's Opus packets to the SD card) -> play (decoder 17.9 KB + 8 KB). The module:
text 185 KB + rodata 38 KB of the 256 KB scratch, 7 KB RAM (the last four turns included). Identity: a random UUID
and a random locally administered MAC, kept in secrets, never the radio's own MAC. Host tests: `npm run xiaozhi:test`
(a whole session against `tools/xiaozhi-host/fake_server.py`: activation, a 3 s question, the answer echoed back and
played at 48 kHz, replay, history) and the gallery (`npm run ui:apps -- --app xiaozhi`, a stand-in core).

Lessons from the ADV (2026-11-23, against a local xiaozhi-esp32-server):
- **Play at 48 kHz.** The ES8311 has no MCLK wire and clocks right only at 48 kHz: at 16 kHz a 10.3 s answer played
  in 7.9 s, broken up. The answer is decoded straight at 48 kHz (Opus's own rate, same decoder memory) into a
  240 ms-deep queue; the app logs "played N ms of audio in M ms" (9480 / 9479 on the ADV).
- **No canvas.** The 31 KB off-screen canvas held the heap's largest block, which the encoder needs (24.6 KB in one
  piece): the app releases it and draws straight to both screens, and so never calls `lg::frame` (which takes the
  canvas back). Without a canvas a full repaint flickers, so only what changed is repainted (the microphone's
  ring, the status line); a page is repainted whole only when its text changes.
- **Pace the question.** xiaozhi-esp32-server decodes incoming audio on a queue: frames sent in a burst followed at
  once by `listen stop` found nothing decoded. The client sends at twice real time and waits a second before stop.
- **Wait for Wi-Fi.** The Solo boot joins Wi-Fi in the background; the network steps wait for it.
- Measured turn on the ADV (a 6.8 s question, a 9.5 s answer): heap 73-82 KB free, the 31.7 KB block intact in every
  phase; 22 s from the release of GO to the first word (encode 3.2 s, connect + send 5.3 s, server 13.5 s with
  Vosk + Gemini + Edge TTS and the whole answer received first). Streaming would cut most of it (future work).

### Secrets (level 7)

`nucleo_secret.h`: a value of up to 64 bytes (a password) under a name of up to 15 characters, in NVS (internal
flash), in a namespace made from the foreground app's id — an app sees only its own, and nothing is on the SD card,
which anyone can take out. Not encrypted at rest unless flash encryption is on: it keeps a secret off the removable
card, not away from whoever holds the device.

## Building one

In the store repository:

```
python tools/native_build.py <id> --firmware ../NucleoOs           # writes apps/native/<id>/files/app.nap
python tools/native_build.py <id> --firmware ../NucleoOs --check   # rebuilds and compares, byte for byte
```

The recipe is the `build` object of the store manifest: repository, commit, sources, registration function.
The firmware checkout must be at that commit, with those sources and `sdk/native/` unmodified, and
configured (`idf.py reconfigure`): each source is compiled with **the firmware's own flags for that file**
(from `compile_commands.json`) plus `-fPIC -fvisibility=hidden -DNAP_MODULE`, then linked with `nap.ld`.
Every import is checked against the ABI level the manifest names, and the module declares that level (not the newest
one the SDK knows), so an update still installs on older firmware that has it. Prefix maps keep paths out of the
output, so the same commit and toolchain give the same bytes: anyone can check a published module against
its source. `--allow-dirty` builds from a modified checkout for testing; such a build records
`<commit>-dirty` and the store refuses to sign it.

## Running one

`firmware/components/nucleo_app/native_apps.cpp`, with the portable half in `nucleo_native/nap_loader.c`.
One native app is resident at a time.

1. **Signature again.** `/sd/apps/<id>/app.nap` is re-checked against the signed package it was installed
   from (`.package.sig`, kept beside it), with the keys compiled into the firmware: a card edited on a PC
   never runs code the store did not sign. The signed SHA-256 is kept for step 7.
2. **`nap_inspect()`**: ELF32 LE Xtensa `ET_DYN`; exactly the three segments, file offset = address; only
   the dynamic tags the SDK's link produces (no `DT_NEEDED`, `DT_INIT`, TLS...); every relocation of an
   allowed type (`RELATIVE`, `JMP_SLOT`, `GLOB_DAT`, `32`, `RTLD`), aligned, inside the module (no offset that
   can wrap around); every import in the export table; `nucleo_native_info` valid; ABI level, layout
   fingerprint and id as expected; sizes within the scratch region and the RAM budget. The relocation tables
   are then read once into RAM for the passes below.
3. **Map.** The scratch region is 256 KB of flash (see "Scratch region" below). It is mapped with `esp_mmu_map` on the instruction
   bus; on the ESP32-S3 the MMU table is shared by both buses, so the same pages are also visible through the
   data bus at a fixed offset, which serves the module's constants. `.data`/`.bss` get a heap block.
4. **Dry pass.** The whole image is relocated in RAM sector by sector and hashed: every relocation target is
   checked here, before the flash is touched.
5. **Write** — unless the last sector of the region already says it holds exactly this image: same module, same
   firmware (its ELF SHA-256), same instruction-bus, data-bus **and RAM** addresses (Xtensa literal pools in the
   code hold absolute `.data` addresses) and same image hash. Otherwise only the sectors whose content differs
   are erased and written. On the device the `.data` block lands elsewhere at almost every launch (Wi-Fi
   allocates concurrently in the Solo boot), and that changes just the sectors whose literal pools point into
   `.data`: measured on Constellations, **2 of 21 sectors** per launch, ~0.6 s. At 100k erase cycles per
   sector that is tens of years of daily use. The header is erased before and written after, so an
   interrupted write can never vouch for a half-written image; a log line says what changed and how many
   sectors were rewritten.
6. **Check what the CPU will see.** Flash writes flush only the instruction-bus side of the cache, so the data
   cache is invalidated over the data-bus alias (and on unload, for the next module at the same address);
   then the whole image is hashed through the data bus and must equal the dry pass.
7. **Data and start**: `.data` relocated; the file is hashed again and must still be the signed one (not swapped
   while loading); constructor, destructor and entry pointers must point into the module's code; constructors
   run; `nucleo_native_main` registers the app. A constructor may set the module's own data (Brawler's tables) but
   must not call the firmware: `static LovyanGFX *g = &d;` (`d` is `(*nucleo_app_gfx())`) made Code panic at load in
   its Solo boot, before the app existed. Set such pointers in `on_enter` or at each draw. The launcher slot of the store app (`store_apps.cpp`) gets the
   module's callbacks; the store keeps the identity (id, name, category, icon, description), so nothing the
   launcher keeps ever points into a module. Long passes feed the task watchdog.

A native **game** gets the same fresh-heap Solo boot as a built-in game (the store apps are registered in
that boot too), so it loads on an unfragmented heap. A crash inside an app resets the device into the full
OS, as for every app: the Solo latch only survives a clean software reboot.

Unloading (another native app needs the region, or the store updates or removes this one) puts the slot's
placeholder back first, then runs destructors and releases the mapping and the RAM. Switching from one app to
another drops every hook the outgoing app set (poll, Back, TAB, push-to-talk, a latched GO hold) before the
incoming module may be loaded, so no hook can jump into code that is no longer mapped. The store never swaps
the files of a loaded module (`nucleo_native_forget` first), and refuses to unload the app in the foreground.

**On the second screen: the system bar.** A native app with `on_draw_large` that is in front on the external
panel gets a 30 px system bar at the top — a Back button (the same pill every built-in app has) and the app's
name; a tap anywhere on it is Back. The app's surface is the rest of the panel: `d.width()` x `d.height()` is
320 x 210 and its touch targets are in that surface's own coordinates (the firmware shifts the taps), so an app
needs no code for it. A module that draws its own Back opts out with `NAP_FLAG_NO_HUD` in
`NUCLEO_NATIVE_APP_EX(..., flags, ...)`: then it gets the whole 320 x 240. Built-in apps never get the bar —
they draw their Back themselves (`lg::header` / `lg::back`). Leaving the large surface (the Control Center,
an overlay) takes the bar away with it.

### Scratch region

Native code runs from 256 KB of flash mapped on the instruction bus. Which flash is chosen by
`guest_native_scratch()` (`firmware/components/nucleo_guest/guest_policy.c`, gated by `npm run guest:test`):

1. On our own two-bank layout, a `coredump` partition: units flashed before 0.8.4 keep that row across OTA
   (the table is never rewritten over the air). Core dumps to flash are off; the build fails if they are
   turned on.
2. Otherwise the data partition labelled **`nucleo_nap`**. Our table ships it (the old `coredump` row renamed:
   same offset and size, a LittleFS row) and, because it is a labelled LittleFS row, **M5Launcher recreates it**
   when it installs our image: empty, 448 KB, at a 4 KB boundary. The loader uses the 256 KB that start at the
   first 64 KB boundary inside it (at least 384 KB are always aligned).

Under M5Launcher the `coredump` partition is the Launcher's own (64 KB) and is never used, whatever its size.
The partition is never formatted: its content is only trusted when the last sector's header matches.

**Where native apps are unavailable:** no partition qualifies — in practice a NucleoOS installed by M5Launcher
before 0.8.4: installing a newer image from the Launcher creates `nucleo_nap` (448 KB more flash; the Launcher
offers to free space when there is not enough). An owner can also create a LittleFS/SPIFFS partition labelled
`nucleo_nap`, 128 KB or more, in the Launcher's partitioner. The Store shows the native store as unavailable,
says how to get it, and shows the web store as usual.

## Security model

A native module is machine code in the same address space as the firmware: there is no MMU sandbox on this
chip, so a module can do anything the firmware can. Trust therefore comes from where the code comes from,
and every step is checked:

- only the maintainer signs (offline key); the device installs only what verifies with the compiled-in keys;
- the published module names the commit it was built from and rebuilds byte for byte from it, so the
  source that was reviewed is the code that runs;
- the file is re-verified on the device before every load, and validated structurally before it is mapped;
- the ABI is the whole interface: no symbol lookup beyond the table, no way to reach unlisted functions by
  name, and the dangerous families are not listed.

## Games that ship from the store

| Game (id) | Module | In the firmware | Kconfig |
|---|---|---|---|
| Constellations (`stelle`) | 104 KB (82 KB code + constants, 2.9 KB RAM) | ~68 KB | `CONFIG_NUCLEO_STORE_CONSTELLATIONS` |
| Tanks (`tanks`) | 96 KB (75 KB, 2.1 KB RAM) | ~70 KB | `CONFIG_NUCLEO_STORE_TANKS` |
| Poker (`poker`) | 37 KB (29 KB, 0.7 KB RAM) | ~20 KB | `CONFIG_NUCLEO_STORE_POKER` |
| Tank Duel (`tankd`) | 77 KB (58 KB, 0.8 KB RAM, ABI 3) | ~43 KB | `CONFIG_NUCLEO_STORE_TANKDUEL` |
| Brawler (`brawler`, 10 sources) | 72 KB (56 KB, 1.5 KB RAM, ABI 3) | ~41 KB | `CONFIG_NUCLEO_STORE_BRAWLER` |
| Pinball (`pinball`) | 51 KB (40 KB, 1.3 KB RAM, ABI 3) | ~27 KB | `CONFIG_NUCLEO_STORE_PINBALL` |
| Cardler (`cardler`) | 49 KB (40 KB, 0.5 KB RAM, ABI 3) | ~27 KB | `CONFIG_NUCLEO_STORE_CARDLER` |
| Orde (`orde`, C++ + C) | 49 KB (37 KB, 0.5 KB RAM, ABI 3) | ~26 KB | `CONFIG_NUCLEO_STORE_ORDE` |
| Snake (`snake`) | 42 KB (33 KB, 0.5 KB RAM, ABI 3) | ~23 KB | `CONFIG_NUCLEO_STORE_SNAKE` |
| Slots (`slots`) | 38 KB (30 KB, 0.7 KB RAM, ABI 3) | ~21 KB | `CONFIG_NUCLEO_STORE_SLOTS` |
| Reactor (`reactor`) | 40 KB (32 KB, 0.4 KB RAM, ABI 11: the typing handler) | ~21 KB | `CONFIG_NUCLEO_STORE_REACTOR` |
| Garden (`giardino`) | 39 KB (31 KB, 0.5 KB RAM, ABI 3) | ~21 KB | `CONFIG_NUCLEO_STORE_SANDGARDEN` |
| Game Boy (`gbemu`, front-end + Peanut-GB + Walnut-CGB for Color + APU) | 211 KB (149 KB, 1.3 KB RAM, ABI 8) | ~86 KB with the other (shared front-end) | `CONFIG_NUCLEO_STORE_GBEMU` |
| Game Gear / Master System (`ggemu`, front-end + Z80 machine) | 143 KB (109 KB, 1.3 KB RAM, ABI 8) | ~86 KB with the other (shared front-end) | `CONFIG_NUCLEO_STORE_GGEMU` |

## Tools that ship from the store

Same mechanism, same menu style (`Tools that ship from the store` in `nucleo_app/Kconfig`), ABI 11, `min_os` 0.8.14.
They work only in the foreground and no other module depends on them. Level, Protractor and Pedometer need the ADV's IMU
and say so on a base Cardputer. ANIMA's vocabulary names the Stopwatch and Pomodoro: when the module is not on the card
it offers the Store (`only_in_store` in `app_anima.cpp`).

| App (id) | Module | Kconfig |
|---|---|---|
| Stopwatch (`chrono`) | 19 KB (14 KB, 0.3 KB RAM) | `CONFIG_NUCLEO_STORE_CHRONO` |
| Pomodoro (`pomodoro`) | 28 KB (21 KB, 0.3 KB RAM) | `CONFIG_NUCLEO_STORE_POMODORO` |
| Level (`level`) | 18 KB (14 KB, 0.3 KB RAM) | `CONFIG_NUCLEO_STORE_LEVEL` |
| Protractor (`goniometer`) | 16 KB (12 KB, 0.3 KB RAM) | `CONFIG_NUCLEO_STORE_GONIOMETER` |
| Pedometer (`pedometer`) | 12 KB (9 KB, 0.2 KB RAM) | `CONFIG_NUCLEO_STORE_PEDOMETER` |
| PixelFix (`pixel-fix`) | 12 KB (8 KB, 0.2 KB RAM) | `CONFIG_NUCLEO_STORE_PIXELFIX` |
| SSH (`ssh-client`) | 257 KB (183 KB, 1.6 KB RAM) | `CONFIG_NUCLEO_STORE_SSH` |

The first six leave about 38 KB out of the image, SSH another 88 KB.

**SSH** (Solo, permission `net`) is the one that brings a library: `components/libssh2` is compiled into the module with
`NAP_MODULE`. A module has no sockets, no FreeRTOS and no mbedTLS, so there:
- `nap_shim.c` carries libssh2's `send`/`recv`/`select` over `nucleo_tcp`, and the session runs on `nucleo_cowork`;
- `nap_crypto_*.c` compile the few mbedTLS sources the protocol needs from the ESP-IDF tree, in software, with
  `nap_mbedtls_config.h`. Random numbers come from `esp_random()`, as everywhere in the firmware with Wi-Fi on;
- `upstream/src/mbedtls.c` has three fixes marked `NucleoOS`: without them no login with an RSA key could work.

`npm run ssh:test` builds exactly those sources on the PC (WSL, address and UB sanitizers) and logs in to a real OpenSSH
server with every key exchange, host key, cipher and private key format the app offers. Run it after touching any of them.
Its id is not `ssh`: a package lives in `/sd/apps/<id>`, and that folder is the web OS's SSH app. The store refuses to
install over a system app, and `native_build.py` refuses such an id.
Private keys go in `/data/ssh/keys`: RSA in PEM format, or ECDSA with its `.pub` beside it. Ed25519 is not supported.

## Apps that exist only in the store

Written as native modules from the start: the source is in the firmware tree (so it is compiled with the
firmware's own flags and its recipe names a NucleoOS commit) but guarded with `NAP_MODULE || !ESP_PLATFORM`,
so the firmware image gets an empty file and the host gallery (`tools/ui-host/apps/<key>.txt`) still renders it.

| App (id) | Module | Notes |
|---|---|---|
| Converter (`units`) | 23 KB (17 KB code + constants, 2.3 KB RAM, ABI 3) | 9 quantities; 5 languages in the source (the language comes from `settings.json`: `nucleo_tr5` is not in the ABI); numbers formatted with integers (no double helpers in the ABI) |
| NES (`nesemu`, the emulators' front-end + agnes + our APU) | 129 KB (83 KB code, 14 KB constants, 1.5 KB RAM, ABI 8) | `nucleo_register_nesemu`; ROMs in `/data/ROMs/nes`; see `native-emulation.md` §8 |

With all three from the store (the default) the image is **3,461,120 B instead of 3,603,792 B: 142,672 B (139 KB)
recovered**
(208 KB free in the OTA slot instead of 66 KB). Every game except the Game Boy emulator already fits ABI v1
(measured: all their imports are in `abi/v1.txt`); the two emulators needed level 4.

The emulators share one front-end (`app_gbemu.cpp`) and are two modules: each registers only its own console
(`nucleo_register_gbemu` / `nucleo_register_ggemu`), so the linker leaves the other core out. The front-end is
out of the image only when both options are on (the default: 87,840 B recovered, image 3,105,984 B). In a module the Game Boy core's
`IRAM_ATTR` callbacks run from the flash mapping like the rest of its code (a module has no IRAM).
On the second screen their shelf is a small HyperSpin-style gallery (a circular wheel of titles, the console's
picture, live search); the pictures are public-domain console photos deflated into the module (`gbemu_art/`), or the
game's own screenshot when the card has one (`<rom folder>/.snaps/<rom>.snp`, put there from the PC by
`tools/fetch-rom-snaps.py`: the device never downloads, and the screenshots never enter a repository).

Moving one more: add `CONFIG_NUCLEO_STORE_<GAME>` to the menu in `nucleo_app/Kconfig`, the same three-line guard
at the top of its source and around its registration in `nucleo_app.cpp`, then in the store a manifest with its
recipe and a launcher icon, `tools/native_build.py`, `store.py publish`.

## Leaving the firmware

Decision (2026-10-27): Constellations, Tanks and Poker leave the image in the same release that ships the
loader (`CONFIG_NUCLEO_STORE_*` default `y`), not one release later. Updating to it removes them from the
device until they are installed from the Store (Native C); their launcher id, Recents/pins and saves under
`/sd/data/` stay, so an install brings them back exactly where they were. The Store is the second entry on
Home, right after ANIMA, so the way back is one step away. Turning an option off builds that game in again.

## Verification

- `npm run native:test` — the export table is current; a real module (`tools/native-host/nap/fixture.c`,
  with constructors, destructors, data imports, a jump table) is built with the SDK and relocated by the real
  loader, and every relocated word is compared with an independent computation from `readelf`; 23 targeted
  corruptions are refused with the right reason; 4000 random ones never crash it (UB and bounds traps on);
  the same on every module in the store checkout beside this repository.
- `npm run store:test` — the store engine over a real two-channel store built and signed by the store's
  own tools: install, re-verification on the card, ABI and channel refusals, tampering.
- An independent review of the loader against the ESP-IDF 5.4 sources (MMU, cache, flash driver) found 13
  issues before the first hardware run; all fixed (RAM base in the cache key, data-cache invalidation, full
  read-back hash, offset overflow, hooks on app switch, re-hash of the file, call targets, watchdog).
- **Installed from the published store over HTTPS (2026-10-27)**, on the ADV: native catalog refreshed and
  verified, Constellations, Tanks and Poker updated 1.0.0 -> 1.1.0 ("update all"), every operation rc=0 with
  3.1-3.6 KB of the 7 KB store task stack left; the updated Constellations (ABI 2) then loaded and ran.
- **All three games verified on hardware (2026-10-27)**, on both boards, with a test firmware that has none of
  them built in: Tanks, Poker and Constellations opened one after another from the launcher, each replacing
  the previous module in the scratch region (`tanks loaded ... 75648 B`, `poker loaded ... 29116 B`,
  `stelle loaded ... 82644 B`), no panic on either board. Not exercised: playing them with keys (the Solo boot
  has no web server to inject keys; a person at the device), Tanks' two-player LAN mode.
- **First verified on hardware (2026-10-27)**, on both boards (original Cardputer and ADV), with a test firmware built
  with `CONFIG_NUCLEO_STORE_CONSTELLATIONS=y` (Constellations only from the store; image 67 KB smaller):
  `stelle` installed on the SD with its signed package, opened from the launcher search into its Solo boot,
  verified, mapped, written and executed (`stelle loaded: abi 1, 82644 B code+const, 2888 B RAM`, ~0.8 s),
  then relaunched after a reset: data block elsewhere, 2 sectors rewritten, loaded again; no panic in 30+ s
  of play on either board. Not yet exercised there: the install path over HTTPS (the published store is not
  pushed yet; the engine is host-tested), Poker (built in on this firmware), the store-side unload when
  switching between two native apps.

**ABI level 8 (2026-11-04): the cartridge from internal flash.** (Built on the emulators branch as level 7 on 2026-10-29; renumbered 8 because the released level 7, firmware 0.8.5, is the network and secrets.) `nucleo_rom_map(path, &size, progress, user)` /
`nucleo_rom_unmap()` (`firmware/components/nucleo_app/nucleo_romstore.c`). A file too big for RAM is copied once
into the OTA slot the device is not running and mapped through the MMU: the module reads it like RAM, through the
CPU's data cache, instead of a page cache filled from the SD card. Only on our own partition layout (never under
M5Launcher, whose slots are other apps) and only once the running firmware is confirmed (until then the other slot
is the way back). The slot's first 64 KB block holds a header (magic, path, size, date, FNV of the first 4 KB),
erased first and written last; the cartridge starts at the second block. The next OTA overwrites the copy; the next
game copies again. Modules built for level 8 need a firmware with level 8.

**A module's hot code (`sdk/native/nap.ld`, no ABI change).** `__attribute__((section(".text.nap_hot")))` puts a
function first in the module's text, its literal pool right before it, between `_nap_hot_start` and `_nap_hot_end`
(hidden symbols the module can read). The code a module runs every microsecond then sits in contiguous cache
lines instead of being scattered between cold functions. The PC Engine core puts its interpreter there; it can also
lock the range in the S3's instruction cache (ROM preload + lock, a bench lever: locking 10.7 KB of 16 KB measured
slower, the rest of the code thrashed in what was left).
