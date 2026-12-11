# mGBA 3DS + Archipelago BizHawk Client

This is a build of mGBA for the 3DS that can run Lua scripts. It comes with a connector script that lets Archipelago's
BizHawk Client talk to the emulator over Wi-Fi. The Archipelago client runs on a PC on the same network as the 3DS,
and the game runs on the 3DS.

It works with any BizHawk Client game that runs on GB, GBC or GBA, such as Pokemon Emerald, Pokemon Red/Blue and
Pokemon Crystal.

## Requirements

- A 3DS with custom firmware and the Homebrew Launcher
- A PC on the same Wi-Fi network, with Archipelago installed
- An Archipelago-patched ROM for your game

## 1. Build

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

CMake should print `Scripting support: ON` and `Lua: 5.1.5`. The build output is `build-3ds/3ds/mgba-ap.3dsx`.

`make mgba.3dsx` does not work without `bannertool`, which devkitPro does not ship. That is why the commands above
make the icon file with `smdhtool` and package the app by hand.

## 2. Set up the SD card

```
sdmc:/3ds/mgba-ap.3dsx            build-3ds/3ds/mgba-ap.3dsx
sdmc:/mgba/scripts/autoload.lua   ap/autoload.lua from this repository
sdmc:/mgba/scripts/json.lua       data/lua/json.lua from your Archipelago install
sdmc:/mgba/scripts/base64.lua     data/lua/base64.lua from your Archipelago install
sdmc:/<anywhere>/<game>.gba/.gbc  your patched ROM
```

- The FAT file system ignores case, so an existing `mGBA` folder works for `mgba`.
- This build can sit alongside a normal `mgba.3dsx`. Only this build loads scripts, and the two share their
  settings.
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
3. Check that `autoload.lua`, `json.lua` and `base64.lua` are all in `sdmc:/mgba/scripts/`.

To see what the script is doing, turn on mGBA's log file. Add this to `sdmc:/mgba/config.ini`:

```ini
[ports.3ds]
logLevel=14
```

After a session, `sdmc:/mgba/log` should show the script's messages, such as `Waiting for client on port 43055...`,
`Connected` and the reason for any disconnect. 14 logs errors, warnings and info. Set it back to 0 when you are done.

### The client keeps disconnecting

The connection drops whenever the 3DS stops running the game:

- **Pause menu:** while it is open, the script cannot answer the client. Close it and the client reconnects.
- **Closing the lid:** this turns off Wi-Fi. Open the lid and the client reconnects.

## Limitations

- **One game per 3DS.** Only one game at a time can be connected through this connector.
- **Messages:** messages sent to the game's display, such as item notifications, go to the log file rather than the
  screen.
- **Lua 5.1:** the 3DS build uses Lua 5.1, because that is the version devkitPro ships. The connector, `json.lua` and
  `base64.lua` work with it, but other mGBA scripts written for newer Lua may not.
- **Hash:** the `HASH` request returns the ROM's CRC32, not the SHA1 that BizHawk returns. None of the current
  BizHawk Client games use it.

## Changes from upstream mGBA

| File | Change |
|---|---|
| `CMakeLists.txt` | Includes the script engine in 3DS builds. The 3DS counts as a minimal-core platform, which otherwise drops it silently. |
| `src/script/socket.c` | Skips `EAI_AGAIN` and `EAI_FAIL` when they are not defined, as in libctru. |
| `src/script/console.c` | `console:createBuffer` returns nothing instead of crashing when the frontend has no text buffers. |
| `src/platform/3ds/main.c` | Starts networking. Loads `/mgba/scripts/autoload.lua` when a game starts and unloads it when the game stops. Separates pausing from loading and unloading a game, so opening the menu does not restart the script. |

## Changes from Zunawe's connector

`autoload.lua` is based on [Zunawe's mGBA connector](https://github.com/Zunawe/bhc-substitutes). The original is kept
as `connector_bizhawkclient_mgba.orig.lua` for comparison.

- **Address:** listens on all network interfaces instead of only `127.0.0.1`.
- **Receiving:** keeps partial lines until the rest arrives, because Wi-Fi can split a request across packets.
- **Sending:** sends a response over several calls when needed, because the 3DS's socket buffer cannot always take a
  large response at once.
- **`error()`:** no longer replaces Lua's built-in `error()`. That replacement made JSON errors silently disconnect the
  client.
- **Locks:** stops waiting after 5 seconds if the client disconnects while it has the game locked, instead of
  freezing the game.
- **Messages:** sends display messages to the log instead of a console text buffer.
- **Smaller fixes:**
  - corrects an off-by-one in the port range;
  - builds the `HASH` value from individual bytes, because Lua 5.1 cannot format numbers above 2³¹;
  - checks the length of the data in `GUARD`.
