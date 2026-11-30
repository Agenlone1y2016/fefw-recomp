# fefw recomp launcher

Tauri 2 launcher for this repository's `fefw.exe`. It ships no game files and never writes to your dump. It works on a checkout of
the repository: it finds the checkout from its own location (or Settings, Repository folder), checks your dump, runs the repository's
own setup steps on your PC (see docs/BUILDING.md), writes `fefw.ini` in a run folder (`work/play` by default) and starts the game.

- Build: `npm install`, then `npm run tauri build -- --no-bundle`; the exe is `src-tauri/target/release/fefw-launcher.exe`.
- Development: `npm run tauri dev`; `cargo test` in `src-tauri` runs the unit tests.
- Setup state is read from what exists on disk (the copied ExeFS, the lifted libraries, `fefw.exe`, the shader cache and its
  `work/shaders/setup.json`), so a paused setup continues where it stopped. The full log is `work/setup.log`.
- The icon is drawn by `icon/make_icon.py` (no outside artwork); `npx tauri icon icon/icon.png -o src-tauri/icons` makes the sizes.
  `icon/make_steam_art.py` draws the Steam library art from it into `src-tauri/steam-art/`, which **Add to Steam** puts beside the
  shortcut, leaving any picture the account already has for it.
- README screenshots: `npm run screenshots` (once first: `npx playwright install chromium`) runs the frontend in headless
  Chromium with `screenshots/mock.js` in place of the Rust side, and writes `docs/screenshots/`. The shots are listed in
  `screenshots/capture.mjs`. A command a shot calls that has no reply in `mock.js` fails the run. The window frame is drawn by
  the script and the pictures use bundled fonts, so they differ a little from the window on Windows. `.github/workflows/screenshots.yml` retakes them when the frontend changes
  on master, and opens a pull request.

On a Linux handheld without the Decky plugin (a session with Steam's Game Mode in `/usr/share/wayland-sessions`, or Decky Loader
installed), the release package's **Play** page offers it: a link to the latest release's installer (`installer/`), until the plugin
is there or the player says no (`src-tauri/src/decky.rs`).

## Without the window

For a program that drives the launcher, such as a Steam Deck plugin (`src-tauri/src/headless.rs`). No display is needed. They act on
the install the launcher is in, with the settings the window saved (`launcher.json`: the dump, the run folder, the runner).

| Command | Does | Fields of its last line, besides `state` |
| --- | --- | --- |
| `--status` | Reports the install. Changes nothing. | `version`, `package`, `install_dir`, `game_dir`, `dump_dir`, `busy` (`"game"`, `"job"` or null), `exe_exists`, `setup_complete`, `problem` (why setup cannot run, else null), `rebuild` (null when it cannot tell), `rebuild_reason`, `steam_shortcuts` (Linux: the ids of the Steam shortcuts that start this `fefw.exe`, as saved on disk; empty when there is none), `send_reports` (whether opt-in anonymous issue reporting is enabled in `launcher.json`) |
| `--check-update` | Asks GitHub for the latest release. | `current`, `newer`, `package`, `latest` |
| `--update` | Downloads, checks and installs a newer release (release package only). | `updated`, `version`, `rebuild`, `rebuild_reason`, `message` |
| `--rebuild` | The Set up button: builds whatever is not done, such as the game after an update. | `message` |
| `--settings` | Lists the settings of `recomplauncher.json` that are a pick from a list, with what `fefw.ini` holds. | `settings` (`id`, `label`, `help`, `current`: a choice's label, null for something else; `choices`: `label`, `available`, `download`: an upscaler whose files have to be fetched first, else null), `consent` (the text to accept, by download) |
| `--set <id>=<choice>` | Writes that choice into `fefw.ini`. The game reads it at its next start. | `message` |
| `--set-send-reports <on or off>` | Saves the opt-in anonymous issue reporting preference in `launcher.json`. | `send_reports`, `message` |
| `--report-run [started_unix_s]` | Inspects fresh log/crash files from a finished external run (such as a Steam shortcut in Game Mode); if opted in, sends a daily/per-update anonymous version check-in (version, OS, GPU vendor) and scrubs/uploads an issue report if an issue was detected. | `sent`, optional `trigger`, `ping_sent` or `reason` |
| `--add-to-steam [--before-setup] [--close-steam]` | The Play page's **Add to Steam** (Linux), with the library art. Refused while Steam runs unless `--close-steam`, which shuts it down and starts it again. `--before-setup`: also when `fefw.exe` is not built yet. | `message`, `steam_shortcuts` |
| `--fetch-upscaler <fsr or xess> --accept-licence` | Downloads the vendor's files, as the Settings page's button does. Only for a player who was shown the `consent` text and accepted it. | `message` |
| `--mods-list` | Lists installed mods in `<run folder>/mods`, their content types, conflicts, `.sites` errors, thumbnails, and `[fs] dll_mods`. | `mods_dir`, `dll_mods`, `rebuild_needed`, `exe_exists`, `mods` |
| `--mods-toggle <folder> <on or off>` | Enables or disables an installed mod via the `_` / `-` folder prefix. | `renames` (old → new folder map) plus the snapshot fields of `--mods-list` |
| `--mods-reorder <json array>` | Reorders top-level mods by rewriting numeric folder prefixes. | `renames` (old → new folder map) plus the snapshot fields of `--mods-list` |
| `--mods-delete <folder>` | Removes an installed mod folder inside `<run folder>/mods`. | Same snapshot fields as `--mods-list` |
| `--mods-set-dll <on or off>` | Sets `[fs] dll_mods` in `fefw.ini`. | Same snapshot fields as `--mods-list` |
| `--mods-inspect <path>` | Extracts (if archive) and inspects a `.zip`, `.7z`, `.rar`, or folder, staging a disk-backed install session. | `session_id`, `source_name`, `has_any_dll`, `candidates` |
| `--mods-install <session_id> <selections_json>` | Installs the selected candidates from a staged session into `<run folder>/mods` and cleans up the session. | `installed` plus the snapshot fields of `--mods-list` |
| `--mods-cancel <session_id>` | Cancels a staged install session and removes its temporary files. | — |
| `--mods-browse <source> <sort> <page> [query]` | Queries the curated registry and/or GameBanana for mods. | `items`, `has_more`, `page`, `registry_error`, `gamebanana_error` |
| `--mods-detail <source> <id>` | Fetches full description, screenshots, and downloadable files for a mod. | `item`, `description`, `screenshots`, `files` |
| `--mods-download <json>` | Downloads a remote mod archive (emitting progress lines) + thumbnail and stages an install session. | `session_id`, `source_name`, `has_any_dll`, `candidates` |

- Every line on stdout is a JSON object with `event` and `api` (this interface's version, 1). `--update`, `--rebuild` and `--fetch-upscaler` print
  `"event": "progress"` lines (`phase`, `done`, `total`, `message`; `--rebuild` also `fraction`, 0 to 1). Every command ends with one
  `"event": "end"` line: `state` is `done`, `error` or `cancelled`, with a `message` for the last two. The exit code is 0 for `done`,
  else 1. Messages are in English. `fraction` goes back when a step starts its next part (checking, then translating, then
  compiling).
- Write `cancel` and a newline to stdin to stop `--update` (until it starts installing) or `--rebuild`. Ending the process instead
  can leave a rebuild's compilers running.
- `--update` and `--rebuild` refuse while this install's `fefw.exe` runs, and while another job, in the window or not, works on
  the install (`launcher.lock`: a setup, an update, a `.nup` being unpacked, the game being started). While a command works, the
  window does not start those, and does not save settings into the install.
- On Linux the last step of `--rebuild`, preparing the shaders, runs `fefw.exe`, which needs a display. With neither `DISPLAY` nor
  `WAYLAND_DISPLAY` set (and no runner of the player's own) it is skipped, and the game compiles shaders while it is played instead. Pass
  the session's display to have it done. A display that is set but does not work can still leave the step waiting.
- After `--update`, run the new launcher for `--rebuild`: on Linux `fefw-launcher.AppImage` in the install folder, also when the old
  one was started from an unpacked `AppRun`.
- A launcher from before these commands opens its window instead, so a caller has to know the installed version has them.

`--prepare --game <dump or .nup> [--dlc <folder>]` is RecompLauncher's setup (`recomplauncher.json`). It prints
`progress <0..1> <text>` lines, not JSON, and does not save the dump.

