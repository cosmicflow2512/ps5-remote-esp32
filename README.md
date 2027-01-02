# PS5 Remote

Firmware for one original **ESP32** that

1. **wakes a PlayStation 5 from fully off** (not only rest mode) over Bluetooth, and
2. acts as a **Bluetooth Classic keyboard** to drive the system menu with recorded **macros**,

controlled from a web UI, an HTTP API and **Home Assistant** (MQTT discovery). Typical use: start the console from the couch or another room, log in and launch an app, then stream it, without touching a controller.

## Why

The console does not have to be in the room you are in. Put it anywhere in the house, and from the couch (or from anywhere through your VPN) one button in Home Assistant, HomeKit or the web UI:

1. turns the console on, even from fully off,
2. logs in and runs your jailbreak (or skips that if it is still active after rest mode),
3. leaves it ready for streaming with Prospero Sunshine + Moonlight (e.g. on an Apple TV) or Remote Play, for installing games, or for sending other payloads over the network.

No button pusher, no servo, no modified controller, no changes to the console hardware.

## How it works

- **Wake:** the console powers on when one of its paired controllers pages it. For a wake, the ESP32 restarts, briefly takes the paired controller's Bluetooth address and sends an HCI *Create Connection* to the console (no pairing, no link key needed). Then it restarts its Bluetooth with its own address.
- **Keyboard:** the PS5 rejects BLE keyboards (`CE-109524-1`) but accepts a Bluetooth Classic (BR/EDR) HID keyboard. Arrow keys, Enter and Esc navigate the system menu.
- **Turn-on macros:** a macro can start with *Turn on the console first*. Running it turns the console on (if it is off), waits until it is online (ping) or a fixed boot delay, then presses its keys.
- **Console state:** with the console IP set, the ESP asks the console for its state with the PlayStation discovery protocol (UDP 9302): *on*, *standby* (rest mode) or *off*. Ping is the fallback if UDP is blocked.
- **Jailbreak check:** optional TCP port that is only open while the console is jailbroken (default 9021, the ELF loader port). When the port is open a macro can skip itself or run another macro instead, e.g. after rest mode, where the jailbreak usually survives.
- When idle the keyboard is neither discoverable nor connectable. It connects to the console only for a command and disconnects again after an idle time, so it does not get in the way of controllers or streaming.

## Example: jailbreak after power on

A macro presses keys blindly, so the console menu has to look the same every time. The easiest way there is a fixed tile on the home screen that opens the [WebKit autoloader](https://github.com/itsPLK/ps5-webkit-autoloader). [Home Screen Manager](https://github.com/lazyboy6791/PS5HomeScreenManager) can turn the **PlayStation Plus** tile at the far left into one. Your games stay as they are, and the tile is always in the same place, no matter what was used last.

Set the tile up once, on the jailbroken console:

1. In the Payload Manager open *Settings › Multiple Payload Sources › Manage Sources* and add `https://raw.githubusercontent.com/lazyboy6791/PS5HomeScreenManager/main/payloads.json`. Then install and start Home Screen Manager.
2. Open its menu, on the console or in a browser at `http://<console-ip>:9797`.
3. Under *PS Store, PS+ and Welcome Hub Tiles* choose the PlayStation Plus tile, then *Open any App or Game Installed on Your Console*, pick the autoloader and press *Apply*. *Also use its picture* gives the tile the autoloader's image. If the console has never been signed in to PSN, tick *Show this tile on the home screen* as well.

The tile stays after a restart and also works while the console is not jailbroken. A system update or *Rebuild Database* undoes it; Home Screen Manager puts it back the next time it runs.

> [!WARNING]
> Home Screen Manager is a separate project and changes the console's own database. Read its README first and back up what you do not want to lose. To go back, choose *Use the original* for the tile, or *Advanced Settings › Undo everything I changed*.

Then the macro:

- Record it once from the "Press the PS button" screen: select the user, go to the tile, press **Enter** and wait until the autoloader is done.
- In the macro editor tick **Turn on the console first** and record the jailbreak steps under **2. Steps**.
- Under **3. If the console is already jailbroken** choose **Run these steps instead** and record what gets you to the home screen after rest mode (it shows "Press the PS button"; the keyboard connection gets past it, then e.g. Enter selects the user).
- Set *Jailbreak check port* to a port that a payload you load keeps open (for example the port of a payload manager or ELF loader). Check it with `Test-NetConnection <console-ip> -Port <port>` (Windows) or `nc -zv <console-ip> <port>`: open after the jailbreak, closed after a plain restart.

A complete macro that is in use with this tile. You can paste it into *Edit as text* in the editor:

```
wake, enter, wait:2000, enter, wait:2000, left, wait:1000, left, wait:1000, enter, wait:1000, waitjb:15000, wait:15000, esc, jailbroken:, enter, wait:3000, enter, wait:3000
```

It turns the console on, gets past the start screen and the user selection, goes two tiles to the left and opens the autoloader. Then it waits up to 15 seconds for the jailbreak, gives the payloads another 15 seconds and leaves with Esc. After `jailbroken:` come the short steps for a console that is already jailbroken. How often **Left** is needed and how long the waits are depends on your console.

Result: off → turned on, logged in, jailbroken. Rest mode → woken up, jailbreak still active, so only the short steps run. Already on and jailbroken → the short steps run too (choose *Do nothing* if you prefer that).

## Hardware

- Any original **ESP32** board (ESP32-WROOM-32 / WROVER, e.g. ESP32 DevKit, 4 MB flash).
  **Not** ESP32-S2/S3/C3/C6: they lack Bluetooth Classic.
- Tested on a PS5 Pro.

## Quick start

1. **Flash** `ps5-remote-factory.bin` from the [releases](../../releases) at offset `0x0`, e.g. with [web.esphome.io](https://web.esphome.io) (“Install” › choose file) or:
   ```
   esptool --chip esp32 write-flash 0x0 ps5-remote-factory.bin
   ```
2. **Wi-Fi:** join the access point `PS5-Remote-XXXX` and open `http://192.168.4.1/` › *Device* › *Wi-Fi*. If your network has no DHCP server, set a [fixed IP address](#fixed-ip-address) there as well.
3. **Pair the keyboard:** web UI › *Device* › *Pairing mode*, then on the console *Settings › Accessories › General › Bluetooth Accessories* › **PS5 Remote Keyboard**.
4. **Controller address:** the wake needs the Bluetooth address of a controller paired with the console. Read it with a USB-connected controller, e.g. with `tools/ps_addresses.py` from [wake-on-pad](https://github.com/indieisaconcept/wake-on-pad) or [pywakepsx-on-bt](https://github.com/FreeTHX/pywakepsx-on-bt), and enter it in *Settings › Wake*. The console address can stay empty: the paired keyboard host is used.
5. **Console IP:** *Settings › Turn on*. Recommended: the ESP then knows whether the console is off, in rest mode or on, when it has booted, and whether it is jailbroken. If the ESP is in a separate VLAN, allow it to reach the console (ICMP, UDP 9302, TCP jailbreak port).
6. **Macro:** with the console on the home screen, *Macros* › *New macro* › *Record*, use the keys on the *Control* tab (they go to the console), *Stop recording*. In the editor tick **Turn on the console first** (and **Skip if the console is already jailbroken** for a jailbreak macro), name it and save.
7. Turn the console off and press the macro's button on the *Control* tab.

The controller you spoofed should be off during a wake (it is when the console is off).

## Web UI

- **Control:** Turn on console, one button per macro, keys, free sequence
- **Macros:** list, run and copy macros; manage [payloads](#payloads). The editor has three parts:
  1. *Start* - turn the console on first
  2. *Steps* - key + wait after each key, record with an on-screen D-pad, test, scale all waits ±10 %. The bin at the end of a step removes it, and *Undo* brings it back. Tap a step to change its key, move it, duplicate it or insert one below; the grip at the left moves it by dragging
  3. *If the console is already jailbroken* - run the steps anyway, do nothing, or run other steps instead (own list, also recordable)
  - Turn on **Advanced** next to **Steps** to show hold times, wait presets and the buttons to move, insert and duplicate under every step. The key picker also accepts custom combinations in this mode. The switch applies to both step lists for this page session. Turning it off preserves existing durations. Use **Short** for a normal press, a preset for 0.5, 1, 1.5 or 2 seconds, or enter a custom duration (1–10000 ms). **Wait after** adds a separate delay after release. Scaling waits leaves the hold unchanged.
  - Choose **PS · Home** for the home screen or **PS · Control Center** for Control Center. Both work with one click in Control, the step picker and the recorder. They send `hold:pause:1500` and `pause` respectively. Both are available with Advanced off. **Wait after** controls only the extra delay. Existing `home` steps remain keyboard Home (Pos1).
- **Settings:** wake, turn on (console IP, delays), keyboard timing, MQTT, device
- **Device:** keyboard pairing and *Reset Bluetooth pairing*, Wi-Fi, firmware update, restart, **backup & restore**, **factory reset**
- **Log:** live device log (follow, pause, clear, download). It survives the restart that turning the console on needs.

The header shows the firmware version, device status, keyboard, console, jailbreak state (when known) and MQTT across all five tabs. A progress line under the header shows what is happening right now (turning the console on, waiting, connecting the keyboard, running, done or failed); the same text is the *Activity* sensor in Home Assistant.

**Login:** set *Settings › Device & access › Web UI password* to require a password for the web UI and the HTTP API (HTTP Basic auth, any user name, e.g. `curl -u admin:<password> ...`). Without it, anyone in the network - or connected to the setup access point - can control the device and upload firmware. MQTT is not affected.

Holding the **BOOT** button for 5 s forgets Wi-Fi and the fixed IP address and opens the setup access point. The LED (GPIO2) is on while the keyboard is connected.

### Fixed IP address

By default the router assigns the device's address (DHCP). For a network without DHCP choose *Device › Wi-Fi › IP address of this device* › **Fixed**, also during the first setup, and enter the address and the subnet mask. The gateway is optional and only needed to reach other networks. If the DNS server is empty, the gateway is used. Leave the SSID empty to change only the address.

- Choose an address that no other device uses and that the router does not hand out itself. The device does not check for duplicates.
- After saving, the device restarts and is only reachable at the new address.
- If it cannot be reached any more, hold **BOOT** for 5 s and set it up again. Macros and all other settings are kept.
- The address is stored with the Wi-Fi settings: it is not part of a backup, and restoring one does not change it.

### Firmware updates

The device asks GitHub once a day (first about a minute after the start) for the latest release of this project. If there is a newer one, the web UI shows a notice with *Update now*. *Device › Firmware* checks and installs at any time and has three modes: **Do not check**, **Check daily and show a notice** (default) and **Check daily and install automatically**.

- For the download the device restarts with Bluetooth and MQTT off, because the encrypted connection needs their memory. The web UI shows the progress. Then it restarts again with the new version. Settings, macros and the pairing are kept.
- If the download fails, the installed version stays and the reason is shown. A version that failed is not installed automatically again until the device loses power; *Update now* still works.
- Automatic updates wait until the device is idle, the keyboard is disconnected and the console is not on. Without a console IP address the device cannot tell whether the console is on.
- `firmware.bin` can still be uploaded by hand, also an older version. This is also how you get from 1.2.0 or older to the first version with this function.

## Backup, sharing and restore

- **Backup:** *Device › Backup & restore* downloads a JSON file with all macros, the quick starts and the payload list, and/or the settings. Passwords (MQTT, web UI) and Wi-Fi credentials are never part of it.
- **Restore:** upload the file; either add/overwrite macros and quick starts with the same name, or replace all of them. Payloads in the file are added to the payload list in both cases. Files from older versions still work.
- **Share one macro:** *Macros › Share* downloads a single macro (and copies it to the clipboard); *Import macro* loads such a file, also from another device.
- **Previous version:** every save and delete keeps the version before it. *Previous version* in the editor loads it; deleted macros are listed under the macro list and can be restored with one click.
- **Factory reset:** deletes settings, macros, previous versions and Bluetooth pairings (optionally keeps Wi-Fi) and restarts.
- **Reset Bluetooth pairing:** removes only the pairings; macros and settings stay.

## Macro syntax

Steps separated by `,` `;` or new lines:

```
enter, wait:3500, enter, wait:3000, up, right*2, enter
hold:pause:1500
text:hello
macro:other
```

| Step | Meaning |
|---|---|
| `up down left right enter esc pause home end backspace tab space pageup pagedown insert delete f1-f12 a-z 0-9` | key |
| `ctrl+alt+delete`, `gui` | key with modifiers (`ctrl shift alt gui`) |
| `right*3` | press 3 times (1-50) |
| `hold:pause:1500` | hold a key (max 10000 ms) |
| `wait:500` or `500ms` | pause (max 120000 ms), scaled by **Macro timing** |
| `text:hello` | type text (a-z A-Z 0-9 space `-` `.`, US key codes) |
| `macro:name` | run another macro (nesting depth 3) |
| `waitjb:15000` | wait until the jailbreak check port is open (the step picker defaults to 15 s, independent of the boot timeout), then continue at once; the macro fails with "jailbreak not detected" otherwise |
| `payload:shadowmountplus` | start a payload through the Payload Manager on the console, see [Payloads](#payloads) |
| `wake` | leading option: turn the console on first and wait until it has booted (editor: *Turn on the console first*) |
| `jailbroken:` | the steps after it run **instead** when the jailbreak check port is open; nothing after it = do nothing (editor: section 3) |

**Delay after the keyboard connects** (default 2000 ms) is waited once before the first key whenever the keyboard has to connect first, e.g. to let the console leave the "Press the PS button" screen. **Macro timing** (percent) scales every `wait:` in all macros, e.g. 120 % when the console is slower than during recording. **Key press time** and **Gap between keys** apply to every key.

## Payloads

The device can start payloads that are installed in the [Payload Manager](https://github.com/itsPLK/ps5-payload-manager) on the console (0.6.5 or newer), directly or as a step of a macro. It only sends the request; the payload itself stays on the console and the Payload Manager keeps it up to date. TCP port 9021 does not have to be reachable from the network, only the Payload Manager's port 8084.

1. Set the **Console IP address** (*Settings › Turn on*). Turn the console on, jailbreak it and start the Payload Manager.
2. *Macros › Payloads › Load from PS5*. The list is stored on the device, so payloads can be chosen while the console is off. After that the device refreshes the list on its own while the Payload Manager is running: about 2 minutes after it has appeared, then every 15 minutes. Newly installed payloads are added, uninstalled ones disappear, also from Home Assistant; your settings per payload are kept. *Load from PS5* refreshes at once and also shows payloads again that you removed from the list.
3. Per payload: **Show button** adds a button to the *Control* page and to Home Assistant, **Update before start** lets the Payload Manager install a newer version before every start. If the update fails, the installed version is started.
4. **Quick starts** (*Control* page): give it a name, choose a macro and tick the payloads that are to be started after it, up to 8 different ones. One tap, also on its button in Home Assistant, then runs the macro and starts the payloads one after the other. With *Turn on console first* in the macro this works while the console is off. If the Payload Manager is already running, a macro without its own setting for a jailbroken console is skipped and only the payloads are started.
5. For further combinations, use *Copy* on the macro and *+ Payload* in the editor.

**When is it started?** After the last step of the macro the device asks once per second whether the Payload Manager is running, for up to 90 s, and then waits until its autoload has finished (up to 3 minutes). Without an autoload it starts the payload about 10 s after the Payload Manager has appeared. A payload is stored by its catalog id, which stays the same across versions: after an update, also one made on the console, the new version is started.

- **Do not add what the Payload Manager's autoload starts already.** The Payload Manager does not stop running payloads, so a second start runs a second copy.
- Uploaded payloads and payloads from USB can be started, but not updated from here. If both versions are kept when uploading a new one, the old one is still started: load the list again and choose the new one.
- If port 9021 is closed on your console, set the **Jailbreak check port** to `8084`: the console then counts as jailbroken while the Payload Manager is running.
- Starting and updating use the documented [Payload API](https://github.com/itsPLK/ps5-payload-manager/blob/main/PAYLOAD_API.md). The list and the autoload state come from the pages behind the Payload Manager's own web UI and may change; payloads can then be added with *Add by id*.
- The icons are loaded by your browser from the Payload Manager's official catalog on GitHub Pages. Without internet a letter is shown. Home Assistant shows a generic icon.

## Home Assistant

Settings › *Home Assistant (MQTT)*: broker URI (`mqtt://host:1883`), user, password. The device appears via MQTT discovery as **PS5 Remote**:

| Entity | Purpose |
|---|---|
| Button *Run &lt;macro&gt;* | one per macro, added/removed automatically; turn-on macros turn the console on first |
| One button per quick start | with the name you gave it; entity ids `button.ps5_remote_quick_start`, `…_quick_start_2` and so on, they stay the same when it is renamed |
| Select *Payload* and button *Start selected payload* | all payloads in the list, also those without *Show button* |
| Button *Start &lt;payload&gt;* | one per payload with *Show button*, see [Payloads](#payloads) |
| Button *Turn on console*, *Disconnect keyboard*, *Key up/down/left/right/enter/back/backspace*, *Key PS Home*, *Key PS Control Center* | control |
| Select *Macro to edit* + Text *Macro steps* | edit a macro's steps (up to 255 characters; longer ones in the web UI) |
| Number *Macro timing*, *Key press time*, *Key gap*, *Boot delay*, *Delay after console online*, *Boot timeout*, … | tuning |
| Text *Controller address*, *Console address*, *Console IP* | wake settings |
| Sensor *Console* | `on`, `standby`, `off`, `unknown` |
| Binary sensor *Jailbroken*, *Console online*, *Keyboard connected* | state |
| Number *Jailbreak check port* | TCP port checked for the jailbreak (0 = off) |
| Sensor *Activity* | what the device is doing right now, e.g. `Running: jailbreak`, `Done: jailbreak (6.7 s)` |
| Sensor *Status*, *Last error*, *Last info*, *Last wake result*, *Wi-Fi signal* | diagnostics |

**HomeKit / Siri:** expose a *Run &lt;macro&gt;* button (or a script that presses it) with Home Assistant's HomeKit Bridge integration.

MQTT topics: `ps5remote/<id>/state`, `…/settings`, `…/macro_steps`, commands on `…/cmd/<wake|run|quick_start|payload|start_payload|disconnect|pair|reboot|key>` (`run` payload = macro name, `quick_start` payload = its number, `payload` payload = payload id), settings on `…/set/<name>`.

## HTTP API

| Method | Path | |
|---|---|---|
| GET | `/api/status` | status JSON |
| GET / POST | `/api/settings` | read / write settings (form encoded `key=value&…`) |
| POST | `/api/wake?force=1` | turn the console on (`force` skips the "already on" check) |
| POST | `/api/start?macro=<name>&force=1` | turn on, then run the macro, even without a `wake` step |
| POST | `/api/key/<key>?times=3` / `?hold=1500` | one key |
| POST | `/api/sequence` | body = sequence |
| GET | `/api/macros` | all macros |
| GET / POST / DELETE | `/api/macros/<name>` | get / run (turn-on macros turn the console on first) / delete; `?save=1` with body = save, `&rename_from=<old>` also changes everything that uses the old macro and deletes it |
| GET | `/api/payloads` | stored payload list |
| POST | `/api/payloads/load` | read the list from the Payload Manager on the console |
| POST | `/api/payloads?ref=<id>` | change an entry, or add it: `&show=0/1`, `&update=0/1`, `&name=…`; `&delete=1` removes it |
| POST | `/api/payloads/launch?ref=<id>` | start a payload |
| GET | `/api/quick` | quick starts |
| POST | `/api/quick` | add a quick start, form body `name=…&macro=…&payloads=<id>,<id>`; `?id=<n>` changes one, `?id=<n>&delete=1` removes it |
| POST | `/api/quick/start?id=<n>` | run a quick start |
| POST | `/api/record/start`, `/api/record/stop?name=<name>` | recording |
| POST | `/api/pair`, `/api/unpair`, `/api/connect`, `/api/disconnect` | keyboard |
| POST | `/api/wifi` | `ssid=…&password=…` and/or `ip_mode=static&ip=…&mask=…&gateway=…&dns=…` or `ip_mode=dhcp`, restarts. `mask`, `gateway` and `dns` are optional. `/api/settings` shows the address as `sta_ip`, `sta_mask`, `sta_gw` and `sta_dns` (read only) |
| POST | `/api/ota` | body = firmware.bin |
| POST | `/api/update/check` | look for a new release in the background; the result is `update` in `/api/status` |
| POST | `/api/update/install` | restart and install the latest release from GitHub. Setting `update_mode`: 0 = do not check, 1 = notice, 2 = automatic |
| POST | `/api/reboot` | restart |
| GET | `/api/backup?macros=1&settings=1` | backup JSON (no passwords, no Wi-Fi) |
| POST | `/api/restore?mode=merge\|replace` | restore a backup or a single shared macro (`&name=` renames it). `replace` changes nothing (409) unless all macros and quick starts can be stored; 500 means that the old ones could not be put back completely. `ok` is `false` if something was left out or needs attention (`warnings`), e.g. a quick start whose macro does not exist |
| GET | `/api/macros/<name>?export=1` | one macro as a shareable file |
| GET | `/api/macros/<name>?previous=1`, `/api/macros?previous=1` | previous versions |
| POST | `/api/forget-pairings` | remove all Bluetooth pairings |
| POST | `/api/factory-reset` | body `confirm=RESET` (`&keep_wifi=1`) |
| GET | `/api/log?since=<pos>` | log text after `pos`; header `X-Log-Next` = next position |
| POST | `/api/log/clear` | clear the log view |

Optional on key/sequence/macro calls: `press`, `gap` (ms), `idle` (ms, 0 = stay connected), `attempts` (connection attempts).

Windows PowerShell 5.1 drops an empty `-d ""`; send a placeholder: `curl.exe -d x http://<ip>/api/macros/<name>`.

## Build from source

PlatformIO:

```
pio run                     # build
pio run -t upload           # flash over USB
curl --data-binary @.pio/build/esp32dev/firmware.bin http://<ip>/api/ota   # update over Wi-Fi
```

ESP-IDF 5.5: `idf.py -DEXTRA_COMPONENT_DIRS=src build`.

Releases are built by GitHub Actions ([`.github/workflows/firmware.yml`](.github/workflows/firmware.yml)): every push builds the firmware, a tag `vX.Y.Z` matching `FW_VERSION` publishes `ps5-remote-factory.bin` and `firmware.bin`.

## License

MIT, see [LICENSE](LICENSE). Contains code adapted from wake-on-pad, wakepsx-on-bt and the ESP-IDF HID example, see [THIRD_PARTY_LICENSES](THIRD_PARTY_LICENSES).
