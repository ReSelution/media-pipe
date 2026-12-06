# media-pipe

Media keys, the KDE media widget and other MPRIS clients for the Windows version
of **Amazon Music** running in [Bottles](https://usebottles.com) (flatpak).

> media-pipe is an independent project. It is not affiliated with, endorsed or
> sponsored by Amazon. "Amazon Music" is a trademark of Amazon.com, Inc. or its
> affiliates and is used here only to say which application this works with.
> This repository contains no Amazon code or files: `install.sh` downloads the
> official installer from Amazon onto your machine.

Amazon Music reports playback through the Windows *System Media Transport
Controls* (SMTC), which Wine only stubs. media-pipe replaces that DLL inside the
bottle and bridges it to MPRIS on the Linux session bus:

```
Amazon Music.exe (32-bit, in Wine)
  └─ windows.media.mediacontrol.dll   ← our replacement (src/smtc)
        │  TCP 127.0.0.1:47821, tab-separated lines
        ▼
media-pipe daemon (src/daemon) ──► org.mpris.MediaPlayer2.amazonmusic (D-Bus)
        │
        └─ Chrome DevTools Protocol on 127.0.0.1:<random port>
           reads title, artist, album, cover, length, position and seeks
           from the app's player store
```

- **SMTC** is reliable for play/pause state, buttons and *that* something
  changed, but its title/artist are often empty or swapped. Each SMTC change
  therefore triggers one CDP read of the app's own player store. There is no
  polling; seeking inside the app (which makes no SMTC call) is reported by a
  CDP evaluation that stays pending until the user seeks.
- The menu entry starts the **daemon**, which starts the app with a random
  `--remote-debugging-port` and exits together with it. No service runs while
  the app is closed.
- When the app exits, the DLL also ends `Amazon Music Helper.exe`, so nothing
  stays in the tray and the bottle shuts down.

## Requirements

Runtime:

- Bottles as flatpak (`com.usebottles.bottles`) with the runner `soda-11.0-10`
  (Bottles → Preferences → Runners); another runner can be chosen with
  `MEDIA_PIPE_RUNNER`.
- `curl`. Optional: `icoutils` (`wrestool`, `icotool`) for the menu icon.

Build:

- `meson` (≥ 1.1), `ninja`
- Windows DLL: `clang-cl`, `lld`, `llvm-lib`, `llvm-rc` and the Windows SDK +
  CRT fetched with [xwin](https://github.com/Jake-Shadle/xwin) into
  `/opt/win-sdk/10.0.22621` (path set in `cross/win32-clang-cl.ini`):

  ```sh
  sudo "$(which xwin)" --accept-license --variant desktop --arch x86,x86_64 \
      --include-atl --cache-dir /opt/win-sdk/.xwin-cache \
      splat --preserve-ms-arch-notation --output /opt/win-sdk/10.0.22621
  ```

- Daemon: `clang`, `mold`, `ccache` (see `cross/linux-clang.ini`),
  `sdbus-c++` ≥ 2.0 including `sdbus-c++-xml2cpp`, `nlohmann_json`.
  On Fedora: `sdbus-cpp-devel`, `sdbus-cpp-tools`, `json-devel`.

## Build

One source tree, two build directories (meson builds for one host per directory):

```sh
meson setup build-win32 --cross-file cross/win32-clang-cl.ini   # SMTC DLL (i686)
meson setup build-linux --native-file cross/linux-clang.ini     # MPRIS daemon
meson compile -C build-win32
meson compile -C build-linux
```

## Install

```sh
./install.sh                 # bottle name defaults to Amazon-Music-mp
./install.sh My-Bottle       # or choose one
```

The script

1. asks Amazon for the current installer (the download endpoint only returns
   the Windows build for a Windows user agent) and downloads it,
2. creates the bottle (win64, *Application* environment) and runs the installer
   unattended,
3. writes an empty `update.ini`, which keeps the auto updater from replacing the
   app under Wine,
4. copies the DLL to `syswow64` and sets the DLL override
   `windows.media.mediacontrol=native`,
5. installs the daemon as `~/.local/bin/media-pipe` and the menu entry
   *Amazon Music* (`~/.local/share/applications/media-pipe-amazon-music.desktop`).

Running it again on a bottle that already has Amazon Music skips the download and
installation and only updates DLL, daemon and menu entry — use that after a
rebuild.

Start Amazon Music from the menu entry. Starting it from the Bottles window works
too, but then there is no MPRIS bridge.

## Uninstall

Delete the bottle in Bottles (bottle → ⋮ → *Delete*), then

```sh
rm ~/.local/bin/media-pipe \
   ~/.local/share/applications/media-pipe-amazon-music.desktop \
   ~/.local/share/icons/hicolor/256x256/apps/media-pipe-amazon-music.png
```

## Troubleshooting

- **Daemon log:** started from the menu it goes to the user journal:
  `journalctl --user -e | grep -E '^[0-9:.]+ '` or look for `media-pipe`.
- **DLL log:** `%TEMP%\media-pipe-smtc.log` inside the bottle, i.e.
  `~/.var/app/com.usebottles.bottles/data/bottles/bottles/<bottle>/drive_c/users/$USER/AppData/Local/Temp/media-pipe-smtc.log`.
- **Menu entry still runs an old command:** KDE caches menu entries; run
  `kbuildsycoca6` (install.sh does this).
- **Running the daemon by hand** (development): `media-pipe` without arguments
  only listens; start the app yourself with `--remote-debugging-port=N`, the DLL
  reports the port to the daemon. `MEDIA_PIPE_PORT` changes the IPC port.

## Known limits

- MPRIS `Seek`/`SetPosition` from KDE are not supported (`CanSeek` is false);
  seeking inside the app is reported.
- If the app crashes or is killed, the DLL cannot end the helper process; it then
  stays in the tray as before.
- The CDP reader depends on the app's internal Vuex store layout (measured on
  Amazon Music 9.5.2.2478). A future app version may change it; the daemon then
  falls back to the SMTC data.

## Acknowledgements

The CDP approach is based on the findings of
[Amazon-Music-SMTC-Bridge](https://github.com/Fuku856/Amazon-Music-SMTC-Bridge)
by Fuku856: that Amazon Music's player state can be read from its Vuex store
over the Chrome DevTools Protocol, that only `Runtime.evaluate` may be used
(enabling CDP domains leaves the app stuck on its splash screen), and that the
page must have finished routing before attaching.

## License

[MIT](LICENSE)
