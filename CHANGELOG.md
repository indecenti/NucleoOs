# Changelog

All notable user-facing changes to NucleoOS. Format loosely follows
[Keep a Changelog](https://keepachangelog.com/). Versions match
[`firmware/version/VERSION`](firmware/version/VERSION) and the pushed git tag (`vX.Y.Z`).

## [Unreleased]

## [0.8.14] — 2026-12-30

### Changed
- **Stopwatch, Pomodoro, Level, Protractor, Pedometer, PixelFix and SSH now ship from the Store** (Native C), like the games:
  the firmware gets room for what everybody uses. After the update they are missing until you install them from the
  Store on the device; pins, settings and history on the card stay. Asked to open the Stopwatch or Pomodoro when it is
  not installed, ANIMA offers to open the Store.
- **Nucleo Code uses both screens**: the conversation on the panel, the model, the plan and the cost on the Cardputer;
  larger text, accents shown.
- **The launcher's search has its own field**, and with a second screen the whole path in the top bar goes back.
- **Calculator remembers the last five sums** (arrow up recalls one); **Mail asks before it deletes an account**; the
  QR code is larger, with what it holds beside it.
- **IR remote, Music and Video follow the language and the theme**; Weather, Clock, Torch, Settings, Notes and Files no
  longer cut or overlap text.
- **SSH remembers the last server** (host, user and key, never the password), accepts `host:port`, and says why a
  connection failed.
- **Touch on the second screen is easier to hit**: a tap a few pixels off a button still means it, and a swipe in from
  the left edge goes back, as on a phone. Lists that turn like a wheel follow the finger.

### Fixed
- **Searching in Files on a full card no longer restarts the device.**
- **A game that looks for another Cardputer no longer crashes when it starts without Wi-Fi** (Tanks, installed new from
  the Store).
- **The clock screensaver no longer flickers on the second screen**: when memory was too fragmented for the shared
  canvas, every tick cleared and repainted the whole panel. The kit now composes in small strips and redraws only what
  changed.
- **With a second screen, the Cardputer's own screen no longer keeps an old image** when memory is fragmented or after
  a Store download, and no longer flickers while the recorder waits for the AI.
- **The launcher's grid on the second screen no longer flickers when memory is short**, and a Store download repaints
  only the bar and the file name, on both screens. A full-screen app no longer leaves a black bar on the second screen.
- **No more repeated failed allocations while memory is short**: the shared canvas asks the heap first, and the log
  gets one line per shortage.
- **The second screen composes without asking for memory**: every strip of every frame asked for a copy it threw away
  (up to 75 KB), which slowed the heap and logged `oom` when the Calculator opened.
- **Settings ▸ Updates tells the truth when the upload stops halfway**: it said the device had not come back online; now
  it asks the device, and says it was not changed and still runs its previous firmware. The same when the device refuses
  the file.
- **Updates: "Open Settings" works from the moment it is on screen**: on a slow device a click in the first moments did
  nothing.
- **The browser desktop keeps its app list on a slow or busy device**: each new try waits longer instead of piling up
  requests, which could end in a stand-in list of apps. The first-run wizard is no longer downloaded at every start.
- **Emulators: a save is replaced only by a whole one**, even with a full card or a power cut. Game Gear reads the card
  less, NES MMC1 and MMC3 cartridges show the right graphics, damaged NES and PC Engine files no longer crash, and Fn+S
  no longer presses Down in the game.
- **Games: records, credits and settings survive a full card and a power cut**; Garden keeps the game in progress and
  Constellations asks before it replaces a campaign. Online matches no longer freeze, drop or end differently on the
  two devices (Pong, Snake, Tanks, Tank Duel, Brawler), with rule and display fixes in the other games.
- **SSH refuses a server whose key it cannot check**: when the check itself failed (no memory, unreadable list) the
  connection went on as if the key were known. A new key that cannot be saved is now reported too.
- **SSH login with a private key works**: RSA keys were sent damaged and always refused, ECDSA keys were never accepted.
  RSA in PEM format, and ECDSA with its `.pub` beside it.
- **Video Studio converts again on a card filled by a release** ([#21](https://github.com/indecenti/NucleoOs/issues/21),
  reported by akenolt): the SD content left its engine out and nothing else provided it. Its scripts are now on the card;
  the 32 MB core is downloaded by the browser the first time (the computer needs internet once), checked and kept.
  After a failure the next video tries again.
- **Paint's image generation finds its runtime** again on a release card: same cause.

## [0.8.13] — 2026-12-22

### Fixed
- **The Store notices that the device was updated**: after the SD content update, the browser tab left open kept saying
  "It cannot be installed from here", even after a reload, until it was closed. Every load of the desktop now asks the
  device again, and when the SD content changes under an open page the desktop offers to reload.
- **Updates shows the SD card content**: the version on the card, the one the firmware wants and a button to
  Settings ▸ Updates. A firmware update alone leaves the old Store on the card: the Store says so too.
- **A Store app that loses a file while it opens recovers by itself**: its window reloads once, as the system's apps do.

## [0.8.12] — 2026-12-22

### Fixed
- **Scoreboard installed from the Store shows up on the desktop**: its files were also in the system content, never
  registered, and hid the copy installed from the Store. They are gone from the card content, and on cards that still
  have them the installed app wins.
- **The Store tells apart the apps the device already has**: Metronome says "Already on the device" and opens,
  instead of offering a second copy that would never be used.

## [0.8.11] — 2026-12-21

### Fixed
- **Store web apps install from the browser again**: the Store in the desktop said "This device does not install
  store apps yet: it needs an update" even with everything up to date. Now it verifies the app and writes it to
  `/data/store-apps` on the card, and the device serves it and shows it on the desktop. On older firmware the Store
  says what to do: update the firmware, or install the app from the Store on the device (Web app tab).

### Security
- **A web app installed from the device's own Store always opens sandboxed**: it used to open with the desktop's
  origin, like a system app. Apps the OS did not ship never get the shell's session or its `/api`.

## [0.8.10] — 2026-12-20

### Fixed
- **The Voice app's word list scrolls with the arrow keys again** (issue #20): it stayed on the first word, so
  only one word could be bound to an app. Arrows, touch and 1-9 move the selection; d, u and r stay commands.

## [0.8.9] — 2026-12-17

### Added
- **Writer, a word processor, in the Store** (web channel): it opens and saves Word documents (.docx), opens ODT,
  RTF, Markdown, text, HTML and CSV, with tables, pictures, spell checking, zoom and an ANIMA menu. Originally
  "Nwriter" by davslinker.
- **Store web apps can use the NucleoOS clipboard and File Commander**: a web app can paste text, a picture or
  files from the clipboard history, and take files dragged in from File Commander. The OS shows the history and
  hands over only what you pick or drop; the app never sees a path.
- **Longer ANIMA answers in web apps**: up to about four times longer than before.

### Fixed
- **A word bound in the Voice app opens its app properly** (issue #20): it used to start the app inside the voice
  boot, where Weather crashed back to the launcher; now the device restarts into the full OS and opens it there.
- **The external display report says why a settings file was not used** (invalid JSON at line N, missing, empty,
  no display section) and when the force file turned the panel on.

## [0.8.8] — 2026-11-23

### Added
- **XiaoZhi, a voice assistant, in the Store** (native channel, needs this firmware): hold GO, speak, release, and the
  answer is spoken back with its text on screen. It speaks the open XiaoZhi protocol: the public xiaozhi.me service
  (bind the device with the 6-digit code it shows) or a server of your own, such as xiaozhi-esp32-server on a PC
  (press `s` and type its `ws://` address). `r` replays the last answer, `;` `.` scroll the conversation; with the
  external panel the panel shows the conversation and the Cardputer the microphone. Your voice goes only to the
  server you chose.
- **Native app ABI level 10: the microphone and TLS for store apps.** `nucleo_mic_*` gives a store app live 16 kHz
  audio through the system's single microphone owner, only with the new "mic" permission, which the Store shows
  before installing; `nucleo_tcp_connect_tls` opens a connection whose certificate is always verified. A voice app
  gets its Solo boot with a 20 KB task.
- **One Voice app to teach, bind and test words**, in its own Solo boot where the recognizer has room. Each word is
  learned from three takes and their average, so it is recognised more reliably, and a word can open an app.
- **Hold GO in the launcher to talk**: the device restarts into the Voice app already listening (the full OS has
  no room for the recognizer, so GO used to do nothing).
- **Touch sliders**: brightness and volume in the Control Center, and the alarm's level, follow the finger on the
  external panel; a drag that starts on a slider is the slider's, never an arrow or Back.

### Changed
- **The screensaver clock no longer flickers** without the off-screen canvas: it paints the screen once, then only
  the parts that change.
- **The IR transmitter starts when it is first needed**, so the web IR remote works after a Web Client Solo boot
  too, and the native IR app follows favourites saved from the browser while it is open.
- **NucleoConnect is one 1.1 MB program** that runs on any Windows 10 (1903 or later) or 11, with nothing to install.

### Fixed
- **`;` `.` `,` `/` type in text fields**: an SSH host such as 192.168.1.5, a file name or a password can now
  contain them (they were read as arrows, and a comma closed the app). With Fn or Ctrl they are still arrows.
- **ANIMA works with more OpenAI-compatible services**: a custom teacher gets no temperature unless
  `teacher.json` pins one, since some services accept only their own.

## [0.8.7] — 2026-11-09

### Added
- **Your files from a computer: `nucleo`**, a command line for Windows, macOS and Linux (`npm install -g @nucleoos/cli`):
  pair once with the PIN, then list, copy both ways (folders, downloads that resume), sync a folder, move, delete to the
  Recycle Bin and restore, search, watch changes live, with `--json` for scripts. `nucleo mcp` lets an AI assistant work
  on the device's files inside limits you set. Help has a page about it, "From a computer".
- **A Cyberdeck theme** for the native UI: cyan and magenta on blue-black, exact on the 8-bit screens too. The
  launcher wears HUD accents on its top bar in every theme, and target corners on the focused tile of the panel.
- **The screensaver clock as a cyberdeck HUD**: 7-segment digits with their unlit segments, a seconds rail, the date,
  the ISO week, today's next calendar event with a countdown, battery, network, memory and uptime. With the panel
  attached the panel has the time and the day and the Cardputer the deck's status, never the same thing twice.
- **Drawn launcher icons** for Updates, Device Info and Presence (they showed a letter or a phone).
- **Favorites and Recent in the Games gallery**, shared with the web Arcade (`GameShots/library.txt`): two collections
  at the head of the systems when they hold something; `*` or a long press stars the selected cartridge; every start
  (gallery, Files, /api/play) becomes the newest Recent.
- **"Open with" knows the cartridges**: a ROM opened from Files or a notification starts in its emulator (the
  firmware's consoles, and those an installed store emulator declares), in its Solo boot. `POST /api/play?path=...`
  does the same for a paired client (the answer comes before the reboot).
- **A store emulator brings its consoles to the Games gallery** from the app's own files (`/sd/apps/<id>/console.txt`
  and `console-<key>.gfa`: name, extensions, colour, photo and mark): they are listed as systems, their cartridges
  are found anywhere on the card and open in that app; uninstalling it takes its console away.
- **ANIMA chooses the cloud model and its effort.** On the Cardputer, ANIMA's IA tab has Model (Sonnet 5.5,
  Opus 5.5, Haiku 5.5, Fable 5.1, and the other providers you have a key for) and Effort (low to max, medium by
  default); in the web OS, a model picker next to ANIMA's input (and `/model`) groups every model you can reach,
  and Settings > AI has the effort too. Both write the same file, so the two stay in step.
- **Nucleo Code runs on the Cardputer**: ask it in plain words and Claude writes, runs and checks JavaScript programs
  and text files in `work/main` on the SD card, from the Code app (status bar with model, effort, context and cost;
  approvals in Ask mode; two screens). The firmware sends each request with your key, the app never sees it.
- **Code writes apps with a screen**: games and tools with a 16-colour canvas, the keys and the touch, on the Cardputer
  and on the external panel. Code tests each app itself (it sees the screenshots) and you watch it; Enter runs it.
- **Ask ANIMA for a program**: "scrivimi un gioco del serpente" goes to Code, which writes and tests it, then comes back
  to ANIMA with what it did and "Enter = open snake.js".
- **Code looks like ANIMA**: the conversation by role, each step with its mark, what it is doing in the header.
- **Native app ABI level 9**: what a language engine needs (double-precision and 64-bit arithmetic helpers,
  setjmp/longjmp) and the JSON builders, for Nucleo Code, the coding agent coming to the Native C store.

### Changed
- **More RAM for every app**: the native loader no longer asks for its blocks as one, and the LLM service keeps no
  static buffer (8 KB back in every boot).
- **Two screens**: an app that draws straight on the panel now shows its compact view on the Cardputer too.
- **No more flicker on the second screen**: the screensaver clock repaints by rectangles composed off-screen (the
  whole panel once a minute, the seconds rail each second), and the launcher's clock on the panel repaints only when
  the minute turns, its bar composed and pushed at once.
- **The Store scrolls fast**: holding an arrow no longer reads the SD card at every step (icons and the card come
  from RAM until the keys stop); the panel's card no longer flashes; with two screens the Cardputer shows the store's
  state (section, position, counts, catalog age) instead of repeating the card.
- **Games gallery, quicker and lighter.** A picture is read from the card once, at the stop, straight into a RAM
  cache of the titles around the selection; the cache lives in one 8 KB block (nothing allocated while browsing) and
  holds one console photo for every cartridge that shows it. Favourites, the store's consoles and a missing photo no
  longer cost a card access per stop; the wheel settles sooner (120 ms turn, 40 ms stop). A browse measured on the
  PC: card opens 137 -> 71, KB read 1023 -> 819, stops drawn from RAM 10 -> 20.
- **The search line shows only while there is a search**, on the panel and on the Cardputer: typing a letter opens
  it, emptying it or Esc closes it, and the wheel gets the room. The gallery's left column and title line open the
  selection on touch.
- **Firmware image -31 KB**: the Games gallery's console photos are on the card (`data/GameFront/atlas.bin`, in the SD
  content); a card without it keeps the photos it already made, else shows the emulator's icon.

### Fixed
- **The Recycle Bin works on this device**: the firmware protects `/system`, where the web OS kept the bin, so
  deleting a file in File Commander or on the desktop was refused and left a hidden file behind. Deleted files now go
  to `/system/config/.trash`, and the ones already in the bin stay restorable.
- Games gallery: a store console's photo or mark made without transparency no longer shows as a dark square on the
  selected row or the background (its corner colour is taken as transparent).
- **ANIMA answers with the model you chose.** With a key and the network up, the model answers every question that
  is not the device's own (time, battery, files, timers, apps stay local and instant); what the offline brain found
  becomes its notes, what you told ANIMA about yourself its memory, and when the model does not answer the next one
  does (the other Claude model, then your other providers). Mode Off is still fully offline.
- **Claude answers on the device are streamed**, so thinking at any effort no longer trips the watchdog, and a
  request that reached Anthropic is never sent twice (each retry used to be billed).
- **Native apps use less RAM**: constants holding pointers (C++ vtables, function tables) now stay in flash.

## [0.8.6] — 2026-11-04

### Added
- **NES games on the Cardputer itself.** The NES emulator joins the Native C store: `.nes` cartridges in
  `/data/ROMs/nes` run with sound, battery saves and save states, and the Games gallery lists them. It needs this
  firmware (the Store shows it only from 0.8.6).
- **Big cartridges from internal flash.** Native app ABI level 8: `nucleo_rom_map` copies a cartridge too big for RAM
  once into the spare update slot and maps it, so an emulator reads it like memory instead of from the SD card.
  Never under M5Launcher (its slots belong to other apps): there the game reads from the card as before.

### Changed
- **Faster jumps inside big files on the SD card** (FatFs fast seek): a file opened for reading keeps its cluster
  map, so a seek no longer walks the card's allocation table from the start.

## [0.8.5] — 2026-11-04

### Added
- **Native apps can connect to your PC, when they say so.** Native app ABI level 7: `nucleo_tcp`, TCP client
  connections the system opens for an app whose signed store record grants the `net` permission (the Store shows
  "network, to the PCs you pick" before installing), and `nucleo_secret`, per-app secrets in internal flash. First
  user: the Remote desktop (VNC) app in the Native C store. No raw sockets for apps, ever.
- **Raw touch pointer for apps** (`nucleo_touch_raw`): press, move and lift with coordinates, for apps that run
  their own gestures (drag, long press, a wheel strip).
- **Store apps look like the built-in ones on the original Cardputer.** ABI 7 also gives native apps the system's
  compact list and title (`app_ui_title`, `app_ui_list`) and the screen readback without a second screen, so an
  app can save a screenshot of the Cardputer's own display.

### Changed
- **ANIMA answers with the model you chose**, and the model names in the web OS are readable (web OS ff8f257).

### Fixed
- **Fn, Ctrl, Opt and Alt now are the keys printed on them.** Fn and Ctrl were swapped, and so were Opt and Alt: an
  app's "Fn+…" shortcut answered to Ctrl. Every app that uses them (SSH, ANIMA, Keydeck, the emulators, Fn+P) now
  follows the labels.

## [0.8.4] — 2026-11-01

### Added
- **Choose your time zone.** Settings ▸ Time zone on the device (54 zones, from Honolulu to Auckland, with
  daylight saving) and a "Time and time zone" section in the web Settings. It applies at once and in every app.
  Until you choose one, the first paired browser's zone is used; before, every device showed Italian time.

### Fixed
- **The clock no longer goes back hours when you open an app.** Apps that start in their own boot (Music, Radio,
  games…) restarted the device and reset the clock to the last internet sync; without Wi-Fi it stayed wrong.
  The saved time is now used only when the clock is really unset, after the device was switched off.
- **Presence** always said "clear": it got no Wi-Fi measurements to work on. Measured and tuned on the ADV.
- **The Native C store works under M5Launcher.** It was greyed out there: native apps run from a flash region
  the Launcher's partition table did not have. The region is now a labelled partition, `nucleo_nap`, that
  M5Launcher creates when it installs NucleoOS (448 KB of flash). Already running NucleoOS from the Launcher?
  Install the new `.bin` from the Launcher once; until then the Store says so. Stand-alone installs are unchanged.

## [0.8.3] — 2026-10-30

### Changed
- **Start, closer to a desktop OS.** Below Pinned and Recommended, a "Categories" section shows one card per
  category (four icons, its name and how many apps); a card opens All apps on that category. Right-click an app to
  move it to another category, or back to the one the app names; the choice follows you on every browser.
- **One category list for built-in and store apps.** The store's words (office, network, learn, security…) now
  map to Start's categories, so a store app lands where the Store shows it instead of "Other"; the Store filters by
  category and shows it on every card. Two new categories: Learning and Security.
- **The power and account menus** in Start: Lock, Sign out where accounts exist, Restart only where the device can.

### Fixed
- **The language you pick sticks.** Choosing a language on a page that was already showing it (for example in
  Italian before anything was chosen) did not reach the OS: the system and ANIMA stayed in English.
- **ANIMA's context inspector** had no background and square corners (two undefined styles).

## [0.8.2] — 2026-10-29

### Changed
- **Web OS 1.0** (the shared NucleoOS web OS): a first desktop with only File Commander, Recycle Bin, ANIMA and
  Help; Start lists every app by category, with a Settings button and a power menu; a file deleted on the desktop
  goes to the Recycle Bin; the setup wizard shows where apps are and the Store; Help carries its manual and the
  Terminal's command pages in five languages, only for what this device can do; ANIMA's game forge works again.
- **Games gallery, HyperSpin style.** The Games tile opens a two-level gallery: first the systems (native games,
  then NES, Game Boy, Game Boy Color, Master System and Game Gear, each shown when its emulator is installed and its
  folder in `/data/ROMs` has cartridges), then their titles, sorted, on a title wheel with live search, the game's
  picture (cover, cartridge screenshot or console photo) and its whole title. With the second screen the gallery
  is on the panel (tap a title to bring it to the middle, tap the middle one or the picture to play, drag to turn
  the wheel) and the Cardputer shows the selection's details (system, maker, region, cartridge; players, source and
  blurb). Keyboard: up/down, left/right by 5, 1-7 (1-5) the wheel's slots, Enter, type to search, Esc = search,
  then back a level, then out.
- **Plug and play.** The gallery finds the cartridges on its own, anywhere on the card (`.gb`, `.gbc`, `.gg`, `.sms`, `.nes`,
  and zips holding a Game Gear / Master System cartridge), skipping the system's folders. The card is walked a few
  milliseconds at a time while the gallery is open (once per boot, and again after ten minutes), so it is usable at
  once and updates itself when the walk finds something new; the result is an index on the card.
- **Faster, lighter.** A console's titles come from that index (one block of RAM sized to them, ~1.2 KB for 30
  cartridges); a search filters it in RAM; each folder's screenshots are listed once; a picture is opened once per
  selection and read four rows at a time. `tools/fetch-rom-snaps.py` follows the index and writes ready-to-show
  `.pic` pictures next to the `.snp` ones (older cards get theirs from the `.snp`).
- **A wheel that turns forever, as fast as the emulators' one.** Past the last title comes the first (with few titles
  they repeat). While it turns only the wheel's rectangle is redrawn (new kit call `lg::frame_rect`: a third of the
  panel, no card read, no Cardputer), each step sliding the titles through the fixed pill with the emulators' 4 ms
  tick; when it stops (160 ms) the picture, caption, position and the Cardputer's details follow in one frame. Frames
  draw only what falls in the strip being composed; the details card is composed off screen.
- **Quicker to open and to answer.** The card walk runs once per boot and, once an index exists, only in 5 ms slices
  after 0.8 s without a key; the index also lists each folder's screenshots, so opening a console reads one file and
  no folder; screenshots are no longer converted ahead (a conversion could hold the next key ~0.2 s), console photos and
  native covers only 1.5 s after the last key; one wheel tick per frame.
- **Remembers.** The selection lands on the system and the game played last ("last played" mark on the wheel and on
  the details card).
- **Sounds.** Short, quiet interface sounds (Kenney "Interface Sounds", CC0) for turning the wheel, opening a system,
  going back and starting a game, at a fraction of the system volume (muted = silent). New `nucleo_audio_sample()`.
- **Cartridges launch from the gallery.** A Game Boy / Game Gear / Master System cartridge opens straight in its
  emulator; quitting the game comes back to the gallery on it, never to the emulator's shelf.
- Consoles are shown by their mark and their name (no makers). Their photos are cut out on the PC from the public-domain
  originals (soft edges, the studio white unmixed from them; `tools/gen-gallery-art.py`, 25 KB for five consoles) and
  stand straight on the theme's background, no tile; the left picture is a little smaller.
- The native games have pictures too: their entry is the Cardputer itself (M5Stack's product photo, the one the
  NucleoOS site shows) cut out like the consoles, and 13 native games ship a default cover on the SD pack (`data/GameShots/<id>.png`: each game's own screen
  rendered on the PC from its source; a cover captured on the device still wins).
- The selection's whole title has a line of its own across the panel, above the picture and the wheel; one too long
  for it scrolls (a pause, then round), redrawn alone; under the picture, its caption and what it is.
- One screensaver rule for the launcher and the Games gallery: after the time set in Settings > Display >
  Screensaver, its style ("off" = the screen sleeps and frees its 32 KB, the others open the screensaver). The launcher
  used to go dark after a fixed 30 s instead, before the chosen screensaver could start.
- The left picture is narrower and the wheel wider (narrower console marks, a flatter curve): whole titles read; the
  selected one drops to the smaller font rather than being cut; a list shorter than the wheel shows each title once.
- The screensaver speaks the five languages (its date too: it was always English), and so does the Cardputer's
  "on the second screen" line of every app.
- Fixed: the picture on the left sometimes kept the previous title's (the stop frame was taken by the turn path).
- Fixed: after the screensaver the gallery is redrawn whole; with two screens the Cardputer plays the screensaver
  chosen in Settings too (it showed a "running" note).
- When the wheel stops only the left column and the position are redrawn; the pictures of the titles around the
  selection (and the consoles' photos) are made ahead while the player is still; a slow frame logs where it went.
- Pictures and marks are unpacked with the inflater's state in the shared canvas (no 11 KB block to find on the
  launcher's heap); a picture that cannot be made is not retried while the gallery is open.
- Native ABI level 5 = level 4 + `nucleo_app_take_open_file` (the emulators' modules need it); the gallery's texts are in the firmware in five languages
  (the `gamefront` SD text pack is gone).

## [0.8.1] — 2026-10-28

### Added
- **Game Boy and Game Gear / Master System from the Store.** The two emulators now install from Store › Native C
  (they need this firmware: native app level 4). On the second screen their library is a gallery: a wheel of
  titles you turn with a finger, the game's own screenshot, live search as you type; the Cardputer shows the
  search, the position and the console's buttons. The Game Gear emulator is now called *Game Gear/Master System*.
- **Screenshots of the second screen.** Fn+P with the external panel attached also saves the panel, as
  `/data/Screenshots/<shot>_2.bmp`, next to the Cardputer's own screen.
- **Converter**, a new native app (units of measure), from the Store.

### Changed
- The emulators left the firmware (about 86 KB of flash back). After updating, install Game Boy and
  Game Gear/Master System from Store › Native C: your ROMs, saves and states stay where they were.
- Store games speak Spanish, French and German everywhere.

### Fixed
- Backspace edits the emulators' search again.

## [0.8.0] — 2026-10-28

### Added
- **Native apps from the Store.** The Store now has two channels, asked first: *Native C* apps that run on
  the Cardputer (signed `.nap` modules installed on the SD card) and *Web apps* served to your browser. Every
  catalog and package is signed offline (ECDSA P-256) and checked on the device before anything installs.
- **Second screen.** With the external 320x240 panel attached, apps and the launcher have their own layout
  for it with direct touch (tap, drag), and the Cardputer's screen becomes a companion. Touch calibration,
  its own brightness, finger-sized Back everywhere.
- **One web OS for every NucleoOS device.** The web desktop and its apps now come from the shared nucleo-webos
  build (also used by the Handheld and the P4), with the same Store in the browser.

### Changed
- **Games now ship from the Store**, not inside the firmware: Constellations, Tanks, Poker, Tank Duel, Brawler,
  Pinball, Cardler, Orde, Snake, Slots, Reactor and Garden. After updating, open Store › Native C to install
  the ones you play (saves, pins and recents carry over: same ids). This frees about 480 KB of flash.
- The Store is second on Home, after ANIMA.
- Video: NFV v4 everywhere; files in the older formats must be converted again with Video Studio.

### Fixed
- The Store no longer overflows its stack while installing; buttons on an app's page are focusable.
- ANIMA's personal memory works while the web desktop is open.

## [0.7.5] — 2026-10-24

### Added
- **Opt-in auto-update with a cancellable countdown.** When a new release is found the web desktop can
  install it on its own after a visible countdown you can stop; the update notice now names the version
  that is ready and links straight to Settings › Updates.

### Changed
- **The whole native interface now follows the OS language.** Alarm, Screensaver, Notifications, Pedometer,
  Mail, Weather, Video, QR and PixelFix painted fixed Italian text; they now switch with the language like
  the rest of the system. ANIMA's online answers also follow the OS language in Spanish, French and German
  instead of falling back to English.

### Fixed
- **Spirit Level: the bubble no longer runs the wrong way front-to-back.** One accelerometer axis was
  mirrored, so tilting the device forward sent the bubble backward. Both the bullseye and the tube views
  now read true, the big total zeroes when you press G, and the "in bubble" band shows its unit (±0.4°).
- **Protractor: the plumb needle tracks the real angle** instead of sweeping about twice the dial marks
  (same mirrored-axis cause). G zeroes / returns to absolute and F freezes — the same keys as the Level;
  relative mode keeps the sign so you can see which way you turned.
- **Mic Spectrum: the bars and the tuner gauge follow the colour theme** (TAB) like the waterfall and wave
  already did; the in-tune / flat / sharp verdict stays green/amber/red.
- **Torch** gains red and orange light and solid / blink / SOS modes, with a blink-speed slider — dim red
  for night and astronomy, an amber SOS beacon for a breakdown. It no longer dims itself after the idle
  timeout, and the quick-tap of the side button lights it in the colour and brightness you picked.
- **Readable footer hints across the apps.** Long control hints were cut off at the edge of the bar
  (losing "TAB menu", "esc" …); every over-long hint was shortened in all five languages, with a check
  that keeps them within the bar from now on.
- **Apps a release adds now show up after updating the SD card from the Cardputer.** The on-device SD
  installer downloaded a new app's files but never added it to the app list, so it stayed invisible (found
  with the Community app on a real Cardputer ADV). It now appends the release's new apps to the device's
  list and leaves everything already there exactly as it was: your enabled/disabled choices, permissions
  and the apps the Agent created.

## [0.7.4] — 2026-10-24

### Added
- **Community app**: a new icon on the web desktop that opens the NucleoOS Discord, copies the invite, shows it as a
  QR code to scan with your phone (handy when the computer has no Internet), and explains the helper bot's `/ask`
  and `/guide` commands. ANIMA opens it too ("open discord", "apri community").
- **Discord community with a help bot** (`tools/discord-bot/`): the bot answers `/ask` and `/guide` from the docs
  and says when it doesn't know; moderation runs on Discord's own AutoMod. Join: https://discord.gg/84tyTPtWus

### Security
- **The Wi-Fi network's name is shown only to paired browsers.** `/api/status` stays public so the desktop
  can find the Cardputer, but it no longer tells an unpaired visitor which network the device joined.
- **The web desktop can't be framed by other sites, and links out don't reveal the device's address.** Pages
  are sent with `X-Frame-Options: SAMEORIGIN` and `Referrer-Policy: same-origin`; apps keep opening in the
  desktop's windows as before.

## [0.7.3] — 2026-10-22

### Added
- **The first-boot "Later" step shows a QR to copy the SD content from a computer.** When you skip the SD
  download, the Cardputer offers two ways to add the files later: over Wi-Fi from Settings ▸ Device, or from a
  PC — scan the QR to open a page that links the exact zip for your firmware and walks the copy step by step,
  in five languages. Before, it only named the zip, with no link and no instructions.

### Changed
- **On a Cardputer installed with M5Launcher, the update dialog points to the way that works.** It now says to
  put the release's firmware file on the SD card and install it from the Launcher's SD menu, instead of a
  Launcher OTA entry that does not exist until NucleoOS is published there.

## [0.7.2] — 2026-10-12

### Added
- **Update the SD card from the browser.** Settings ▸ Updates now shows whether the card's web OS, apps and
  ANIMA knowledge match the firmware, and brings them up to date in one go — only the changed files, each one
  verified; your data, keys and settings are never touched. After a firmware update it tells you when the card
  is behind, and the Cardputer itself reminds you once per version (useful after an update from M5Launcher).

### Changed
- **A firmware update counts as done only once the new firmware has run.** The Cardputer confirms it after its
  first seconds of healthy running; if it crashes before that, it goes back to the previous version by itself.
  Before, a firmware that crashed a little later in its start-up could stay stuck until a USB reflash. The
  Updates tab now says "updated" only after that confirmation, and names a rollback when one happens.
- **The update dialog on the Cardputer says where to update** — the address to open in a browser and the
  menu to use, or M5Launcher's OTA list — instead of an "Update now" that could not work on this chip.
- **An ignored security update is offered again after a week** (other ignored updates stay ignored).
- **One AI decision for the whole OS.** The Game Center's AI opponent, Paint's prompt enhancer, the Recorder's
  and Dictation's summaries, IR Remote's and Nearby's spoken commands now use the AI you set up once: a model on
  your PC (Ollama, LM Studio…) with no key, otherwise your cloud key. They used to need a cloud key, and each
  picked a provider its own way.

### Fixed
- **Private mode keeps everything on this computer in every app** — games, Paint (no online image generation),
  the Recorder and Dictation (no audio sent for transcription), the Spreadsheet (ANIMA stays offline), IR Remote
  and Nearby. Before, these apps used the cloud whatever the mode.
- **Paint's image providers explain themselves in Spanish, French and German** (they showed Italian).
- **Settings shows a newly added xAI or Groq key at once** instead of offering to add it again for half a minute.
- **A Cardputer installed with M5Launcher keeps its paired browsers across restarts.** Its pairing sessions
  live in a small memory area shared with the Launcher; once it filled up, every new pairing was forgotten at
  the next restart — opening the web desktop for the first time asked for the PIN a second time. They are now
  stored in a third of the space, and if room still runs out the oldest sessions give way, never the one in use.
- **The firmware updater refuses a file that isn't NucleoOS** (for example the full install image picked by
  mistake), and updates itself only on its own standard memory layout — never over another installed app.
- **"Up to date" is no longer shown when a newer version is already known** to the Cardputer.
- **"Check now" with too little free memory says so** and points to the browser, instead of "offline?";
  accented letters on the Cardputer's update screen no longer come out garbled.
- **The SD download explains a missing version** ("retry later or update the firmware") instead of
  "HTTP 404", and four releases' content now stay online instead of three.
- **Settings no longer says the device never contacts the internet**: it contacts only the official release
  site, to check versions and to download the updates you start.
- **ANIMA answers about people's jobs again on cards updated from a Windows PC.** Its fact files could be
  copied with the wrong line endings, and the Cardputer then refused to use them.
- **The desktop no longer gets stuck in English after a hiccup.** When the Cardputer was busy at the moment the
  desktop loaded its language, the whole session fell back to English until a reload. The language is now
  retried, and the desktop switches to it by itself as soon as it arrives.

## [0.7.1] — 2026-10-11

The first published release since 0.6.0: it also carries everything listed under 0.7.0 in
[CHANGELOG.md](https://github.com/indecenti/NucleoOs/blob/main/CHANGELOG.md), whose release build never completed.

### Added
- **Costellazioni**, the flagship space game — 6DOF combat in procedural star systems, a galaxy to
  cross (map, jumps, docking, beacons to relight) and worlds to land on (seamless descent, eight
  biomes, discoveries), with 66 paintings and an original four-track score. The native Cardputer
  version was reworked too.
- **Giardino**, a new merge game. Every other native game (Pong, Snake Duel, Tank Duel, Flipper,
  Reattore, Scorribanda, Poker, Slot, Yahtzee, Dadi, Cardler, Orde) was fixed, retuned and redrawn
  with the console look, in the five OS languages, with sound packs that never stall play.
- **Settings ▸ AI / Models ▸ Models on your PC** — one panel for the AI servers on your computer
  (Ollama, LM Studio, llama.cpp, Jan): what is running, a model per task (chat, code, agent), PC or
  cloud first, add a server by address, and the exact fix when a server refuses NucleoOS. The AI
  profiles and the fallback chain now show the PC model as a step, and ANIMA's engines panel links here.
- **ANIMA** answers unit conversions and calendar questions exactly in five languages, and the agent
  shell runs workspace scripts with `node FILE.js`.

### Changed
- **The web OS loads about six times faster from the Cardputer** — every file the device served
  waited 1.2 s for memory it could never get in the web profile. Measured on the original unit over a
  weak Wi-Fi link: a fresh browser now shows the desktop in about 5 s instead of over 30 s, and the
  very first visit (which restarts the device into web mode) in 22 s instead of 48 s.
- **Agenti follows the OS-wide AI choices** — Private mode keeps it off the cloud, and "PC first"
  makes it use the computer's model first, as ANIMA does.

### Fixed
- **Choosing the "Auto" AI profile no longer switches ANIMA to Private** when only the browser brain
  was ready; "Local only" now really keeps everything on this computer.
- **Firmware updates over a slow Wi-Fi link no longer abort at 90 %.**
- **ANIMA's agent puts new files where you asked** — a model that wrote the workspace path without its
  leading slash created them in a nested copy of the workspace, then reported them missing.
- **The Recorder says "Loading…" while it reads the card**, instead of "No recordings yet" before it knows.
- **Voice transcription with a Groq key works in Dictation and in the agent** — both called a Groq address that
  does not exist; the Recorder now also finds the Groq key saved in Settings, not only the one typed in AI Chat.
- Costellazioni music reaches the Cardputer (large files ship in slices); the launcher draws its
  icons from a table (30 KB less flash) and the game front-end gives back 4.9 KB of RAM.
- The AI key manager in Settings speaks Spanish, French and German instead of falling back to English.

## [0.7.0] — 2026-10-09

### Added
- **The assistant's agent keeps its plan in view** — the open checklist rides on every tool result,
  files can be read from any line (exact offset and total shown), and when the step budget runs out
  the agent ends with its own summary instead of stopping mid-task.
- **Browser tests in CI** — every app in 5 languages, data safety, security and resilience run in a
  real headless Chrome against the device simulator on every push and pull request.

### Changed
- **Settings in your language** — the AI profile panel and the Security & sessions section are now
  fully translated into Spanish, French and German.
- **An app window that loses a file while loading reloads itself once** — the device's small web
  server can drop a connection under load; the window now recovers instead of staying broken.

### Fixed
- **Your data is never overwritten by a failed read** — Terminal, Notepad, Tasks, Spreadsheet, SSH,
  Settings (AI keys), Radio, IR Remote, Clock, Games and Arcade saves no longer replace the real file
  with an empty one when the card is busy or offline. Terminal `touch` no longer empties a file.
- **File Commander and Recycle Bin never delete a file they failed to copy** — move, trash, restore
  and paste delete the original last and roll back on failure.
- **Security** — apps start untrusted until the registry vouches for them; desktop links inherit
  their target's sandbox; AI error messages never show an API key; names, events and help text from
  files or other devices are shown as text, never run as markup. On the device, ESP-NOW games and
  Nearby accept frames only from the joined peer, cap and sanitise received files, and refuse
  commands longer than the confirmation dialog shows.
- **Updates** only reports "complete" when the device really restarted, and refuses files that can
  never be a firmware image before sending a byte.
- **Around 50 further app fixes** found by new behaviour tests (QR, Media/Video/Photo players, System
  Monitor, Voice Manager, Recorder, Dictation, Help, Mail, Authenticator, Passkeys, Wi-Fi…) and by
  testing all 46 apps on a real Cardputer: windows stay on screen, labels follow the OS language,
  controls follow the theme, the wallpaper gallery works again.

## [0.6.0] — 2026-10-04

### Added
- **The screen turns off while an app is open, too** — the idle screen-off now also applies inside
  open apps, not only on the launcher, so a forgotten app no longer drains the battery.
- **Smarter SD-content install** — the installer notices content you copied to the card by hand and
  offers only what is actually missing.

### Changed
- **More free memory** — apps and the MP3 decoder release their RAM when idle (~31.8 KB more heap),
  USB networking's 19 KB buffer is only allocated while USB-web is in use, and the assistant's search
  and learning scratch memory exists only while it is working.
- **A smaller firmware image** — the assistant's people table is read from the SD instead of flash
  (−38.5 KB), keeping the image inside the M5Launcher slot; a build gate now keeps it there.
- **Control Center** — scrolls in large type, keeps the focused card centred and eases smoothly.

### Fixed
- **SD-content download** — one keep-alive connection with windowed range requests, so large files
  finish reliably on a busy network.
- **Control Center** — no stale rows left on screen while scrolling.

## [0.5.0] — 2026-10-01

### Added
- **The device downloads its own SD content** — on a blank or out-of-date card, NucleoOS fetches the
  web desktop and the assistant's files for its firmware straight from the release (GitHub Pages),
  verifies every file by SHA-256 and writes it to the card by itself, without ever touching your data.
  Offered as a skippable step at the end of the first-run wizard, and it resumes if interrupted. The
  first install pulls the ~50 MB *core* (a complete web OS + assistant); emulator and PC/phone-app
  packs stay optional. See `docs/sd-content-install.md`.
- **Runs under M5Launcher** — the same firmware image can be installed by M5Launcher (its OTA list
  or SD installer). NucleoOS detects it and runs as a guest: updates come from the Launcher (its own
  updater is switched off so it can never overwrite another installed app), and Settings ▸ Device
  gains *Back to M5Launcher*. Stand-alone installs are unchanged. See `docs/m5launcher.md`.
- **Erase SD card / Wipe everything** — two new rows under Settings ▸ Reset. *Erase SD card* formats
  the whole card (Wi-Fi, PIN and sessions kept); *Wipe everything* does a factory reset and formats
  the card — a truly blank device, then the first-run wizard. The format runs at the next boot, before
  anything opens a file on the card, and resumes if a power cut interrupts it.

### Fixed
- **Wi-Fi joins reliably from the device** — picking a network in the first-run wizard (or the Settings
  Wi-Fi app) now connects in pure station mode, so the 4-way handshake can't fail on a channel clash
  with the setup hotspot (this chip has one radio) — the long-standing "connecting… then it asks for
  the password again". A wrong password re-opens the field with what you typed and says why; the join
  logic is now a single, centralized path. The regulatory region follows the UI language, so channels
  12–13 work in the EU after a reset.
- **A readable, on-rails first-run wizard** — five languages (not two), a password field at a legible
  size with a one-tap Shift (Aa), a reveal toggle and the last character shown briefly, the real
  signal list from Settings, and an end screen ("All set") with the address and pairing PIN. Every path
  reaches the end; the step can't be left half-finished.
- **The release SD zip is current again** — it is now built from the sources (it was a months-old
  snapshot: an old web shell and 15 web apps missing), carries no development state files, ships only
  the knowledge shards the assistant actually reads (~72 MB less), and extracts straight to the card
  root (it used to wrap everything in an `sd/` folder). Each release also publishes a per-file
  manifest of that content, the base for the device downloading it by itself.

## [0.4.0] — 2026-09-24

### Added
- **Native Game Gear emulation** — a from-scratch VDP/PSG/mapper machine around a vendored,
  permissively-licensed Z80 core (MAME's Z80, used by every small SMS/GG project, is
  "freeware, non-commercial" and revocable — unusable here). SMS/zip ROMs, EEPROM saves,
  shares the Game Boy emulator's front-end. Passes zexall/zexdoc in full.
- **Native Settings, rebuilt** — one root list with live value previews and a suggestion chip
  for things needing attention (clock never set, no network, battery low + bright screen),
  sectioned pages (Wi-Fi · Hotspot · Bluetooth · Display · Sound · ANIMA · Language ·
  Date/time · Device · Reset) that adjust in place like a watch crown, type-to-search across
  every setting, confirm cards before destructive actions, and a real date/time editor.
- **The browser IS the firmware AI engine** — ANIMA's offline (WASM) and on-device engines now
  share one implementation, so answers behave identically in the browser and on the Cardputer.
- **One learned memory, recalled everywhere** — a fact you teach ANIMA is recalled the same way
  on-device, from the host harness, and from the browser.
- **Streaming replies + a real Stop** in the ANIMA web app, one context per client, reader mode,
  opening apps straight from an answer, and honest "I don't know" instead of a guess.
- **Complete native Calendar** — month grid, add/edit/delete, large touch-friendly type.
- **Alarm v2** — silent mode with a bounded trigger and auto re-arm, an always-dark screen,
  an SD event log, and ambient WAV recording while armed.
- **Update system overhaul** — automatic rollback safety, a browser→SD bridge so the native
  boot dialog can show "update available" without the device ever calling GitHub over TLS,
  and the native install now runs in a fresh-heap boot so a big OTA can't wedge the device.
- **All-channel Wi-Fi scan** for reliable joins on networks the old scan missed.

### Changed
- Model choice across every AI surface (chat, ANIMA, Atelier) is resolved live instead of
  pinned — a retired model is swapped automatically, with plain-language errors when a
  provider can't be reached.
- ANIMA's reasoning got sharper: reminders parsed the way people actually phrase them, better
  weather/app-name/device-action recognition, fewer wrong follow-up answers, four specific
  wrong answers fixed after a 2026-09 accuracy audit.
- Every native app's chrome (icons, accent colors) now reads from one shared `THEME_*` role
  table, so a theme change recolors the whole native shell live, launcher included.
- `/api/fs/list` now streams instead of buffering, so very large SD folders no longer answer
  with a 503 out-of-memory.
- Faster, lighter ANIMA boot: ~5 KB less static RAM used per boot, one fewer large stack copy.
- Game Boy emulator: a more accurate core, Pokémon-size battery-backed save RAM, crash-safe
  save states, and a measured-speed counter.

### Fixed
- The ANIMA web app's "Context" inspector modal had a see-through background (an undefined
  CSS variable), so the chat underneath showed through it; the AI-key manager in Settings was
  mounted flush against its card with no padding. Both fixed.
- The local dev/CI device simulator (`tools/serve-shell.mjs`) could spin into an unbounded
  mkdir+list loop on boot, starving every other request behind "device busy" — the mkdir
  handler now only announces a change when it actually created something, matching real
  firmware behaviour.
- `Esc` in the Game Boy emulator rebooted the whole console instead of leaving the game.
- Several native-app papercuts: TAB not reaching all fields in Notes/SSH/Beacon, data loss in
  Notes, broken SSH output, Calendar back-key handling, Wi-Fi setup and ADV-keyboard edge
  cases, a remaining flicker on the Wi-Fi tools and OTA screens.
- Hardened the web API: auth, the online-proxy against SSRF, OTA, filesystem and WebSocket
  endpoints against a batch of real failure modes found in a security pass.
- ANIMA web app: confirmation before a destructive agent action, no silent model download,
  and it no longer claims a device action happened when it didn't.
- Reproducible icon bundle build (normalized embedded-SVG line endings).

### Also in this release
- The release pipeline itself: gated, provenance-signed (build attestations), and
  self-verifying — this is the first release built by it.

---

*Earlier history: `git log v0.3.0..v0.2.11` and further back for the full commit trail — this
file starts tracking from 0.4.0 onward.*
