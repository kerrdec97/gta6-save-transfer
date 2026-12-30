# GTA VI Save Transfer (PS5)

A one-shot PS5 payload that copies your GTA VI save data from **PPSA38500** into your **PPSA01547** save, on the same console.

Send `gta6-save-transfer.elf` to your ELF loader. It runs once, shows its progress as PS5 notifications and exits. There is no menu and nothing to set up.

There is a second payload for the other direction, from **PPSA01547** back into **PPSA38500**. See [The other direction](#the-other-direction) before you use it.

## Firmware

- Version 1.0.0 was confirmed working by a tester on a base PS5 on firmware **9.60**. The transfer itself is unchanged in 1.1.0.
- Version 1.1.0 is built to start on firmware **14.23, 14.40 and 14.42** as well, where version 1.0.0 stopped without a message. Version 1.1.0 has only been checked on a PC so far, not on a console.
- Version 1.2.0 adds the payload for the other direction and handles saves with the transaction layout (see below) in both payloads. For saves without it, the transfer works as in 1.1.0. It has not been run on a console yet.
- If a save cannot be opened on your firmware, the transfer stops before it writes to that save. Please open an issue with `/data/gta6-save-transfer/log.txt`, or say so if nothing appears at all.

## Before you start

- Your console must be jailbroken and running an ELF loader (elfldr or similar).
- **Both versions must already have save data on the console** for the same user:
  - old version: `PPSA38500`, holding the progress you want to keep
  - new version: `PPSA01547`: start it once and save, so a save exists
- **Close GTA VI** (both versions) before you send the payload.
- **Run it only once.** Every run replaces your current `PPSA01547` saves with the `PPSA38500` ones, so if you have played on since the last transfer, that newer progress is only left in the backup folder.
- At least 500 MB should be free on the console's internal storage (`/data`). The backups stay there until you delete them.
- For every save slot used in `PPSA38500`, save once into the same slot in `PPSA01547`. Saving the same early progress into each slot is fine: the transfer replaces it. Slots that only exist in `PPSA38500` are skipped.

## What it does

For every user on the console that has both saves, and for each save pair:

1. Mounts a copy of the `PPSA38500` save and copies out every file outside `sce_sys/`, keeping each file's owner and mode.
2. Backs up the installed `PPSA01547` save to `/data/gta6-save-transfer/backup/<user>/PPSA01547/`.
3. Mounts a copy of the `PPSA01547` save, replaces its files outside `sce_sys/` with those files, and checks every file's size.
4. Only when all of that succeeded, writes the finished save back over the installed `PPSA01547` save.

After all saves of a user are done, it backs up the console's save list (`/system_data/savedata_prospero/<user>/db/user/savedata.db`) and gives each `PPSA01547` entry the mission name, list value and date of its `PPSA38500` save. GTA VI builds its Load menu from that list, so without this the manual saves would keep their old names. If the menu still shows the old names, restart the console once.

`sce_sys/` of the `PPSA01547` save (its region keystone, title ID and account) is kept, so the save stays a valid save for the new version and your account. Only the save's description in `param.sfo` (main title, subtitle, detail and list value) is copied from the `PPSA38500` save, so the game's load menu shows the transferred mission names. The `PPSA38500` save is only read and stays as it was.

Saves are paired by name. If one save on each side is left over after that, those two are paired.

The log is written to `/data/gta6-save-transfer/log.txt`.

## The other direction

`gta6-save-transfer-PPSA01547-to-PPSA38500.elf` copies your **PPSA01547** progress into your **PPSA38500** saves. It works like the first payload with the two title IDs swapped: PPSA38500 must already have a save, and a used slot in it for every slot you want to bring over, and every run replaces the PPSA38500 saves.

- **It has not been run on a console yet.** It has only been checked on a PC.
- Some PPSA38500 saves (the player and settings saves) use a layout in which a change only counts once the console has committed it. The payload writes those the way the console's own save code does, then opens the finished copy again and compares every file. These saves are done first: if one of them cannot be prepared, nothing at all is changed for that user. The first payload does the same if a PPSA01547 save has this layout. Their description in `param.sfo` stays as it was.
- A save made in a newer version of the game may not load in an older one. If your PPSA38500 is an older game version than your PPSA01547, the game may refuse the save.
- If the game does not accept the saves, put all the backups of that run back (see below). They are in `/data/gta6-save-transfer/backup/<user>/PPSA38500/`.

## Restoring a backup

Each backup is the untouched encrypted save image as it was before the transfer. To undo the transfer, copy the backup over FTP back to `/user/home/<user>/savedata_prospero/PPSA01547/` (or `PPSA38500/` for the other direction) under its original name (the part after the timestamp and `_`), with GTA VI closed. The Load menu can keep showing the transferred name until you save in that slot again.

## Building

Requires LLVM/Clang 18 and the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk), built from its source at commit `ca939c8d983adfce23df9d58d803695452424e3b`, which release builds use (`make DESTDIR=/path/to/ps5-payload-sdk install` in the SDK source). Do not use the SDK's v0.50 release or older: payloads built with it stop without a message on firmware 14.23 and later.

```sh
make transfer check-elf PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
```

This produces `gta6-save-transfer.elf` and `gta6-save-transfer-PPSA01547-to-PPSA38500.elf`; `check-elf` makes sure that the SDK used knows firmware 14.23, 14.40 and 14.42. Every release ELF is built by GitHub Actions from the tagged source in this repository; the release notes name the commit, and a `.sha256` file is attached for each.

The transfer code is in [`src/transfer/`](src/transfer/). Everything else under `src/` is the unchanged garlic-worker save engine.

## Credits

- **[earthonion](https://github.com/earthonion)** for [garlic-worker](https://github.com/earthonion/garlic-worker), the PS5 save engine this payload is built on (mounting, key handling and PFS code), and for [GarlicTransfer](https://github.com/earthonion/GarlicTransfer) and [Garlic SaveMgr](https://github.com/earthonion/garlic-savemgr), whose work on PS5 save handling made a tool like this possible.
- Credited by garlic-worker, and so credited here too:
  - [@c0w-ar](https://github.com/c0w-ar) for reverse engineering the PS5 save process
  - [@hzhreal](https://github.com/hzhreal) for making HTOS
  - [@Team-Alua](https://github.com/Team-Alua) for cecie.nim
- [ps5-payload-dev](https://github.com/ps5-payload-dev/sdk) for the PS5 payload SDK.
- [SQLite](https://sqlite.org) (public domain), bundled in `third_party/sqlite/`.

The original garlic-worker README is kept as [README.upstream.md](README.upstream.md).

## Licence

GPL-3.0, the same as garlic-worker. See [LICENSE](LICENSE) for the full text and [NOTICE.md](NOTICE.md) for what was changed from garlic-worker.

This project has no connection with Rockstar Games, Take-Two Interactive or Sony Interactive Entertainment. It contains no game files, keys or save data. Use it at your own risk and keep your backups.
