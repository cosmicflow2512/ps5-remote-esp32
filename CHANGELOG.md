# Changelog

All notable changes to this project. Versions follow [Semantic Versioning](https://semver.org).

## 1.3.1 - 2027-01-02

### Fixed

- **Backup:** with many macros, some were missing in the backup, in the macro list and in Home Assistant, without an error. A backup that cannot be read completely now fails instead.
- **Restore with *Replace all*** checks the whole file first and deletes nothing until all macros and quick starts are stored. If that fails, everything stays as it was; should even that go wrong, the message says so.
- **Restore** tells you if a quick start uses a macro that does not exist, or if an old macro could not be deleted.
- **Renaming a macro** also changes the macros that use it and the start macro.
- **Macros that run themselves**, directly or through another macro, can no longer be saved.
- **Nested macros:** a chain of four macros could be saved but failed with "macros nested too deep"; it runs now.
- **Settings** refuse numbers followed by something else, such as `100ms`, `20.5` or `20.`, also in a backup.
- Small memory leak when a ping to the console did not end in time.

### Changed

- **MQTT:** retained messages on `…/set/…` are ignored, as already on `…/cmd/…`. They overwrote newer settings after every reconnect.
- **HTTP API:** `/api/restore` answers `"ok": false` if something was left out or needs attention (`warnings`), and 409 if *replace* changed nothing. `/api/macros/<name>?save=1` accepts `rename_from`.

## 1.3.0 - 2026-12-30

### Added

- **Firmware updates from GitHub:** the device checks once a day for a new release. The web UI then shows a notice with *Update now*, and *Device › Firmware* can check and install at any time. It can also install new versions automatically, or not check at all.
- **GitHub link** at the top right of the web UI.
- **HTTP API:** `/api/update/check`, `/api/update/install`, `update` in `/api/status` and the setting `update_mode`.

## 1.2.0 - 2026-12-30

### Added

- **Fixed IP address:** *Device › Wi-Fi* can use a fixed IPv4 address (address, subnet mask, optional gateway and DNS server) instead of DHCP, also during the first setup ([#2](https://github.com/cosmicflow2512/ps5-remote-esp32/issues/2)). DHCP stays the default. Holding BOOT for 5 s also removes the fixed address.
- **HTTP API:** `/api/wifi` accepts `ip_mode`, `ip`, `mask`, `gateway` and `dns`.

### Changed

- *Device › Wi-Fi*: the SSID can stay empty to keep the network and change only the address.

## 1.1.0 - 2026-12-25

### Added

- **Start payloads:** the device can start payloads that are installed in the [Payload Manager](https://github.com/itsPLK/ps5-payload-manager) (0.6.5 or newer) on the console. No payload is stored on the device, and TCP port 9021 does not have to be open.
  - *Macros › Payloads › Load from PS5* reads the list of installed payloads once. After that they can be chosen while the console is off, and the list is refreshed automatically while the Payload Manager is running.
  - *Show button* adds a button to the *Control* page and to Home Assistant.
  - **Quick starts** on the *Control* page and as buttons in Home Assistant: one tap runs a macro and then starts the payloads you have ticked, also while the console is off. Up to 8, each with its own name.
  - Home Assistant: select *Payload* with every payload in the list and a button *Start selected payload*.
  - *Update before start* lets the Payload Manager install a newer version first. Uploaded payloads and payloads from USB cannot be updated this way.
  - New macro step `payload:<id>` (*+ Payload* in the editor), for example at the end of a jailbreak macro. It waits until the Payload Manager is running and has finished its own autoload.
- **Copy a macro:** *Copy* opens a new macro with the same steps.
- **HTTP API:** `/api/payloads`, `/api/payloads/load`, `/api/payloads/launch`, `/api/quick` and `/api/quick/start`. **MQTT:** `cmd/payload`, `cmd/start_payload` and `cmd/quick_start`.

### Changed

- **Macro editor:** every step has a button to remove it, with *Undo*. Until now it was only visible with *Advanced* on. Moving, inserting and duplicating are available in the opened step without *Advanced*.
- **Backup & restore** includes the quick starts and the payload list.
- **README:** the jailbreak example uses a fixed tile made with Home Screen Manager instead of sorting the Media tab with TabShifter.
- A sequence that only waits or starts payloads no longer connects the keyboard.

### Fixed

- **Macro editor:** a step with an unfinished entry, such as an invalid wait, could not be removed.
- **Settings:** after restoring a backup the form still showed the old values, and saving it would have undone the restored settings.

## 1.0.1 - 2026-12-22

### Fixed

- **Restore lost macros:** a macro that runs another one (`macro:<name>`) was skipped when the other macro came later in the backup file. The order no longer matters.
- **Import could overwrite a macro:** when the name entered for an imported macro was too long, the name in the file was used instead and an existing macro with that name was replaced without asking. Invalid names are now rejected.
- **HTTP API:** `/api/start` ran the default start macro when the given macro name was too long. It now returns an error. `/api/record/stop` with an invalid name also returns an error and keeps recording.
- **Network connections:** with several browsers open, the web server could use up all sockets, leaving none for MQTT, console detection, ping and the jailbreak port check. The limit is now 16 instead of 10.
- **Macro editor:** *Save* and *Close* line up with the name field when creating or renaming a macro, and the empty strip at the bottom of a new macro is gone.
- **Restart message:** after a factory reset the progress line said that the console was being turned on. It now gives the right reason, also after a restart, Wi-Fi change or firmware update.

### Changed

- Release notes are taken from this changelog.

## 1.0.0 - 2026-12-21

First release.

- Turns a PlayStation 5 on from fully off over Bluetooth
- Bluetooth Classic keyboard with recordable macros, including separate steps for a console that is already jailbroken
- Web UI, HTTP API and Home Assistant integration (MQTT discovery)
- Backup and restore, firmware update over Wi-Fi, device log
