# mGBA 3DS + Archipelago BizHawk Client

This is a build of mGBA for the 3DS with a built-in server for Archipelago's BizHawk Client. The Archipelago client
runs on a PC on the same network as the 3DS, and the game runs on the 3DS.

It works with any BizHawk Client game that runs on GB, GBC or GBA, such as Pokemon Emerald, Pokemon Red/Blue and
Pokemon Crystal.

The server is written in C. Networking and JSON run on a separate thread, and only the memory reads and writes run on
the emulation thread, between frames. That keeps the client's work from slowing the game down.

## Requirements

- A 3DS with custom firmware and the Homebrew Launcher
- A PC on the same Wi-Fi network, with Archipelago installed
- An Archipelago-patched ROM for your game

## 1. Get the app

Download `mgba-ap.3dsx` from the [latest release](https://github.com/gerbiljames/mgba/releases/latest), or build it
yourself as below.

Releases are numbered `<mGBA version>-ap.<n>`, such as `0.11.0-ap.1`: the mGBA version the build is based on, then a
count of releases on that version.

### Building

The build uses devkitPro's Docker image, so nothing else needs installing. Run this from the root of this repository:

```sh
mkdir -p build-3ds
docker run --rm -u $(id -u):$(id -g) -v "$PWD":/src -w /src/build-3ds devkitpro/devkitarm:latest sh -c '
  export PATH=$PATH:/opt/devkitpro/tools/bin
  cmake -DCMAKE_TOOLCHAIN_FILE=/src/src/platform/3ds/CMakeToolchain.txt -DCMAKE_BUILD_TYPE=Release ..
  make -j$(nproc) mgba.elf
  cd 3ds
  smdhtool --create "mGBA AP" "mGBA with Archipelago connector" "endrift" /src/res/mgba-48.png mgba-ap.smdh
  3dsxtool mgba.elf mgba-ap.3dsx --smdh=mgba-ap.smdh'
```

CMake should print `BizHawk Client server: ON`. The server needs json-c, which the devkitPro image includes. The build
output is `build-3ds/3ds/mgba-ap.3dsx`.

`make mgba.3dsx` does not work without `bannertool`, which devkitPro does not ship. That is why the commands above
make the icon file with `smdhtool` and package the app by hand.

## 2. Set up the SD card

```
sdmc:/3ds/mgba-ap.3dsx            the downloaded or built mgba-ap.3dsx
sdmc:/<anywhere>/<game>.gba/.gbc  your patched ROM
```

- This build can sit alongside a normal `mgba.3dsx`, and the two share their settings.
- To make a patched ROM, open your `.apemerald`, `.apcrystal` or other patch file with the Archipelago Launcher as you
  normally would. The patched ROM is written next to the patch file.

## 3. Find the 3DS's IP address

Look the 3DS up in your router's list of connected devices. Give it a reserved (static) address there if you can,
because the forward in the next step points at this address.

## 4. Forward the connector port on the PC

The BizHawk Client only connects to `127.0.0.1`, so the PC has to forward port 43055 to the 3DS.

**Linux and macOS** use `socat`. Install it from your package manager or Homebrew. It runs until you stop it.

```sh
socat TCP-LISTEN:43055,fork,reuseaddr TCP:<3ds-ip>:43055
```

**Windows** has a built-in proxy. Add the rule from an administrator terminal:

```
netsh interface portproxy add v4tov4 listenaddress=127.0.0.1 listenport=43055 connectaddress=<3ds-ip> connectport=43055
```

The rule stays in place across reboots. If the 3DS's address changes, remove the rule and add it again:

```
netsh interface portproxy delete v4tov4 listenaddress=127.0.0.1 listenport=43055
```

This needs the "IP Helper" Windows service, which runs by default. The rule only listens on `127.0.0.1` and connects
out to the 3DS, so Windows Firewall does not need to be changed.

## 5. Play

1. On the 3DS, launch **mGBA AP** from the Homebrew Launcher and load your patched ROM.
2. On the PC, open the Archipelago Launcher, start **BizHawk Client** and connect it to your room.
   - Don't open the patch file to launch the game. That starts an emulator on the PC.

The client finds the game within a few seconds. Once it says it's connected, play as normal.

## Troubleshooting

### The client never finds the game

1. Check that the forward is running (Linux/macOS) or that the rule exists (`netsh interface portproxy show all` on
   Windows).
2. Check that the IP address is still correct.

To see what the server is doing, turn on mGBA's log file. Add this to `sdmc:/mgba/config.ini`:

```ini
[ports.3ds]
logLevel=14
```

After a session, `sdmc:/mgba/log` should show lines starting with `BizHawk Client:`, such as
`Waiting for client on port 43055`, `Client connected` and the reason for any disconnect. 14 logs errors, warnings and
info. Set it back to 0 when you are done.

### The client keeps disconnecting

The connection drops whenever the 3DS stops running the game:

- **Pause menu:** while it is open, the server cannot run the client's requests. Close it and the client reconnects.
- **Closing the lid:** this turns off Wi-Fi. Open the lid and the client reconnects.

The server also drops the client after 5 seconds without a request, and stops waiting for a locked client after 5
seconds. The client sends requests far more often than that, so this only happens when the connection is lost.

## Limitations

- **One game per 3DS.** Only one game at a time can be connected.
- **Messages:** messages sent to the game's display, such as item notifications, go to the log file rather than the
  screen.
- **Hash:** the `HASH` request returns the ROM's CRC32, not the SHA1 that BizHawk returns. The client asks for it
  every cycle and only compares it with its own earlier answer, so any value that stays the same for a ROM works.
  mGBA keeps the CRC32 ready, while a SHA1 would mean reading the whole ROM again each time.

## Changes from upstream mGBA

| File | Change |
|---|---|
| `src/feature/bhc-server.c`, `include/mgba/feature/bhc-server.h` | The BizHawk Client server. |
| `CMakeLists.txt` | Builds the server whenever json-c is available, and turns scripting off for the 3DS. |
| `.github/workflows/3ds.yml` | Builds `mgba-ap.3dsx` on every push to this branch, and publishes a release for each `<mGBA version>-ap.<n>` tag. |
| `src/platform/3ds/main.c` | Starts networking and runs the server while a game is loaded. Separates pausing from loading and unloading a game, so opening the menu does not restart the server. |
