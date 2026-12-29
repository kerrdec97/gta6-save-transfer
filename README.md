# GTA VI Save Transfer (PS5)

A one-shot PS5 payload that copies your GTA VI save data from **PPSA38500** into your **PPSA01547** save, on the same console.

Send `gta6-save-transfer.elf` to your ELF loader. It runs once, shows its progress as PS5 notifications and exits. There is no menu and nothing to set up.

## Firmware

- Version 1.0.0 was confirmed working by a tester on a base PS5 on firmware **9.60**. The transfer itself is unchanged in 1.1.0.
- Version 1.1.0 is built to start on firmware **14.23, 14.40 and 14.42** as well, where version 1.0.0 stopped without a message. Version 1.1.0 has only been checked on a PC so far, not on a console.
- If a save cannot be opened on your firmware, the transfer stops before it writes to that save. Please open an issue with `/data/gta6-save-transfer/log.txt`, or say so if nothing appears at all.

## Before you start

- Your console must be jailbroken and running an ELF loader (elfldr or similar).
- **Both versions must already have save data on the console** for the same user:
  - old version: `PPSA38500`, holding the progress you want to keep
  - new version: `PPSA01547`: start it once and save, so a save exists
- **Close GTA VI** (both versions) before you send the payload.
- **Run it only once.** Every run replaces your current `PPSA01547` saves with the `PPSA38500` ones, so if you have played on since the last transfer, that newer progress is only left in the backup folder.
- About 3 × the size of one save must be free on the console's internal storage (`/data`).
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

## Restoring a backup

Each backup is the untouched encrypted save image as it was before the transfer. To undo the transfer, copy the backup over FTP back to `/user/home/<user>/savedata_prospero/PPSA01547/` under its original name (the part after the timestamp and `_`), with GTA VI closed.

## The other direction

`gta6-save-transfer-to-PPSA38500.elf` does the same the other way round: it copies your **PPSA01547** saves into your existing **PPSA38500** saves. Everything above applies with the two title IDs swapped, so save once into every slot of `PPSA38500` first. Its backups are in `/data/gta6-save-transfer/backup/<user>/PPSA38500/`.

- Send only the file for the direction you want. Running one after the other copies the same progress back.
- Saves made with a newer game version are not converted. Whether an older `PPSA38500` version loads them is up to the game, so check one save before you play on.

## Building

Requires LLVM/Clang 18 and the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk), built from its source at commit `ca939c8d983adfce23df9d58d803695452424e3b`, which release builds use (`make DESTDIR=/path/to/ps5-payload-sdk install` in the SDK source). Do not use the SDK's v0.50 release or older: payloads built with it stop without a message on firmware 14.23 and later.

```sh
make transfer check-elf PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
```

This produces `gta6-save-transfer.elf` and `gta6-save-transfer-to-PPSA38500.elf`; `check-elf` makes sure that the SDK used knows firmware 14.23, 14.40 and 14.42. Every release ELF is built by GitHub Actions from the tagged source in this repository; the release notes name the commit, and a `.sha256` file is attached.

The transfer code is in [`src/transfer/transfer_main.c`](src/transfer/transfer_main.c). Everything else under `src/` is the unchanged garlic-worker save engine.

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
