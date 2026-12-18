# SeedFusion v1.0.2

**作者 / Author: Yunwo**

**中文: [README.md](README.md)**

A homebrew NRO for the Nintendo Switch 2: **drop a package from your PC or pick one already on the card → it is converted into your game library → switch games from the library with one tap.** Games can also live on a USB drive and run straight from it through kaiHEN. The UI switches between **Chinese and English instantly**.

None of these features is fusion for its own sake — they exist for one purpose: **solving the pain of a small SD card.**
At first the internal SD card was getting fuller and fuller, but installing a game needed twice the space — so **MTP instant conversion** was born: it only needs room for one copy of the game on your SD card to convert it into the library.
That still wasn't enough capacity, so **USB mounting** was born; its biggest win is that most large games can be played as long as your external HDD / USB drive isn't terrible.
The other small features and the file manager were made along the way once we had an external drive attached, just to make things convenient.

> SeedFusion 1.0.0 is the successor of SeedSwap-MTP: a rewritten touch-first UI, file manager, Mods page, Home page tools and built-in Chinese/English switching. A few internal paths and logs still say `seedswap` to stay compatible with existing data directories.
>
> **The conversion backend is aligned with upstream SeedSwap 1.11.0** (package parsing, NUP/NSP/XCI conversion and the library format share the same code base as SeedSwap 1.11.0).

---

## ⚠️ Warning and Disclaimer (read first)

1. **This project is for personal study, research and technical exchange only. Commercial use and piracy are prohibited.**
2. **This project is not affiliated with, endorsed by, sponsored by or authorized by Nintendo.** "Nintendo" and "Nintendo Switch" are trademarks of their respective owners and are mentioned only to describe compatibility.
3. **This repository contains and distributes no game content, no game image samples, no keys (title keys / prod.keys), no proprietary Nintendo code and no pirated material, and provides no way to obtain games.** Only packages **you own and have legally dumped yourself** should be converted.
4. **This tool performs no decryption and circumvents no encryption, signature check or access control.** It only converts and manages **already decrypted** packages and never touches keys. The third-party homebrew environment it runs in (kaiHEN, nx2-flow, etc.) is the responsibility of those projects and their users.
5. **Use at your own risk.** Modifying the console or running homebrew may cause console failure, data loss, corrupted saves or account/platform restrictions (bans). The author is not liable for any direct or indirect damage. Back up your console and saves first and check the laws of your region.
6. If you believe any content here infringes your rights, please open a GitHub Issue and we will address it promptly.
7. By downloading or using this project you confirm that you have read and agreed to all of the above. If not, stop using it and delete all related files immediately.

---

## 1. Features

| Feature | Notes |
|---|---|
| **MTP drop drive** | Open the **MTP** page and a drive appears on your PC. Drag in `.nsp / .nsz / .xci / .xcz / .nup` — it is **converted while copying**, in the library the moment the copy ends |
| **Convert packages on the card / drive** | The **Convert** page lists them; choose **Convert to SD card** or **Convert to USB drive** |
| **Game library** | One directory per game, multiple host slots, each game's save kept in its own slot and backed up/restored on every switch |
| **USB scan / convert / run from drive** | Superfloppy, MBR and GPT layouts. With an nx2-enabled kaiHEN, a game can stay on the drive while only its code is copied into a host slot |
| **Fragmented exFAT speed-up** | Patches kaiHEN `usbms` so fragmented exFAT drives no longer fall back to slow cluster-by-cluster reads — USB game reads go from ~3 MiB/s to ~59 MiB/s |
| **Mods** | The **Mods** page lists, installs and removes RomFS/LayeredFS mods; the built-in applet guard keeps controller changes, the software keyboard and pop-ups from freezing |
| **Cheats** | Switch the **Mods** page to **Cheats** for `.pchtxt` (multi-section, toggle each) and `.ips/.ips32` under `SD:/switch/seedswap/cheats/<Title ID>/`; press A to toggle, X to write into the game, restart to apply |
| **Saves** | The **Saves** page backs up and restores each game's save, with an automatic extra backup before overwriting |
| **Home page tools** | Manage Home menu entries, hide/restore update prompts, repair broken entries |
| **File manager** | Touch-driven copy, move, paste, create folder and delete across SD card and USB drives |
| **Per-game language** | Press `ZL` in the library to tell a game which language it "thinks" it is running in — rescues Asian-region titles that otherwise show no text |
| **Region unlock** | Installs a built-in IPS32 region patch under `SD:/kaihen/exefs_patches` for games whose region is compiled into code (currently 零 红蝶 / Fatal Frame II); the game file itself is never modified |
| **New touch UI** | Card layout, swipe scrolling and dragging, touch action buttons, dialogs and scrollbars all respond to touch |
| **Chinese / English switch** | The `中 / EN` pill at the top right toggles all UI text (including dialogs, toasts and logs). Fully offline and saved to `config.ini` |
| **Keep screen awake** | While SeedFusion is open the system auto-sleep and dimming are disabled (restored on exit), so long MTP transfers, conversions and USB copies are not interrupted by the screen turning off |
| **Safe eject** | Use `X` on the **USB Device** page to flush and unmount before unplugging |

---

## 🔧 Focus: how we fixed slow USB game loading

**Root cause**: When kaiHEN's USB driver `usbms/usbms.c` opens a file, it builds an extent table only for **contiguous** exFAT files (which then read in large chunks). If `romfs.bin` is **fragmented** (split into several non-contiguous cluster runs), no extent table is built and reads fall back to FatFs walking the FAT cluster chain **512 bytes at a time**. Every read becomes a flood of small USB commands — measured at only ~**3 MiB/s and 173k USB commands**, so games stutter and load slowly.

**Fix**: Patch `usbms/usbms.c` so that on open it issues the exFAT `CREATE_LINKMAP` command, walks the whole FAT cluster chain once and builds a complete extent table even for fragmented files. All later reads go straight through the extent table in large chunks instead of falling back to 512-byte FatFs reads. Only this one file is changed; no game file is touched.

**Measured results (Mario Kart World, same USB drive / reader)**:

| Metric | Before | After |
|---|---|---|
| Read speed | ~3 MiB/s | **~59 MiB/s** |
| USB commands | ~173,000 | **~17,500** |
| Real-device feel | clearly stuttering | Mario Kart World and Fallout 4 both run very smoothly |

**Distribution**: Releases ship only this one modified file, packaged as `kaiHEN-20261208.1-hen-main-exfat-fix.zip` with the path `kaihen/bin/hen/main` inside — the patched hen `main` (319,201 bytes, SHA-256 `AF6B4900FF3E24DAD53A6808BA8F9BEFE88A3EEC05D0FFE2BA4825C83BCA1E36`), based on kaiHEN 20261208.1 + nx2-flow fork with only this fragmented-exFAT read fix — plus a `使用说明.txt`.

**⚠️ This project ships no all-in-one bundle — these three pieces must be used together**:
1. **kaiHEN 20261208.1 (base)** — download `kaiHEN-20261208.1.zip`: <https://github.com/SeanHeuc/kaihen/releases/tag/20261208.1>
2. **nx2-flow fork (nx2-patched build on kaiHEN 20261208.1)** — download `kaihen-nx2-fork-20261208.1.zip`: <https://github.com/Olmectron/nx2-flow/releases/download/v0.8.2/kaihen-nx2-fork-20261208.1.zip> (extract to the SD card root to overwrite; nx2-flow project: <https://github.com/Olmectron/nx2-flow>)
3. **The hen `main` modified by this project** — `kaiHEN-20261208.1-hen-main-exfat-fix.zip` on this page (based on **kaiHEN 20261208.1 + nx2-flow fork**, with only the fragmented-exFAT read fix; extract to the SD card root to overwrite `SD:/kaihen/bin/hen/main`).

The first two provide nx2's RomFS redirection (running games straight from the drive); this file fixes slow reads on fragmented exFAT. **All three are required together** — installing only nx2-flow/kaiHEN without this file leaves USB games at ~3 MiB/s; using only this file without the first two gives you no nx2 redirection, so drive games cannot run.

**How to install**:
1. Install item 1 (kaiHEN 20261208.1 base) first, then overwrite it with item 2 (`kaihen-nx2-fork-20261208.1.zip`, the nx2-flow fork).
2. Back up `SD:/kaihen/bin/hen/main` on your SD card (rename it to `main.bak` or copy it to your PC).
3. Extract `kaiHEN-20261208.1-hen-main-exfat-fix.zip` to the **root of your SD card**, which lands at `SD:/kaihen/bin/hen/main`, overwriting the original.
4. **Fully power off and boot again** (not "Reload kaiHEN" and not just restarting the app) so the new hen takes effect.
5. Launch a game from the USB drive; in `SD:/kaihen/layeredfs/usb-status.txt` you should see `usbms: a file of N runs ... read straight from the drive`.

---

## 2. Requirements

- **Nintendo Switch 2** (the USB subsystem uses Switch 2's `usb:hs` service only; Switch 1 is not supported).
- **kaiHEN 20261208.1 or newer** with a homebrew loader (hbmenu / ounceshell).
- **Running from a USB drive** requires three pieces together: **kaiHEN 20261208.1 base + nx2-flow fork build + the hen `main` modified by this project**.
  - kaiHEN 20261208.1: <https://github.com/SeanHeuc/kaihen/releases/tag/20261208.1>
  - nx2-flow fork: <https://github.com/Olmectron/nx2-flow/releases/download/v0.8.2/kaihen-nx2-fork-20261208.1.zip> (nx2-flow project: <https://github.com/Olmectron/nx2-flow>)
  Install the kaiHEN 20261208.1 base and overwrite it with the nx2-flow fork first, then extract this project's `kaiHEN-20261208.1-hen-main-exfat-fix.zip` to the SD card root to overwrite `kaihen/bin/hen/main` (back up the original first) and **fully power off and boot again** — see "Focus: how we fixed slow USB game loading" above. **All three are required.**
- USB drive layout: whole-drive volume, MBR or GPT, formatted FAT32 or exFAT; games live under `/games/<title id>/`.
- Speed reference: bottom USB-C (USB 3.2) ≈ 86 MB/s; top USB-C (USB 2.0) / dock USB-A ≈ 15 MB/s. Use the bottom port for large games.

---

## 3. Installation

1. Download `SeedFusion-v1.0.2.zip` (software + English disclaimer DISCLAIMER.md + licenses + README in Chinese/English bundle) from [Releases](https://github.com/yunwo-newbee/SeedFusion/releases/latest).
2. Unzip it and copy `SeedFusion.nro` to `SD:/switch/SeedFusion.nro` (any subfolder under `switch/` is fine).
3. Home menu → Album / hbmenu → run **SeedFusion**.
4. For running from a USB drive / fixing slow USB reads: extract `kaiHEN-20261208.1-hen-main-exfat-fix.zip` from the release to the SD card root (it contains `kaihen/bin/hen/main`; back up the original first), then fully power off and reboot.

**What is in the Releases page**:

| Asset | Purpose |
|---|---|
| `SeedFusion-v1.0.2.zip` | **Software + English disclaimer DISCLAIMER.md + licenses + README in Chinese/English bundle**: unzip and put `SeedFusion.nro` into `SD:/switch/` |
| `SeedFusion-PC-Converter-v1.2.zip` | **PC-side converter** (Windows, `.pyw` + instructions): converts `.nup` to `games/<id>/` on your PC; supports the SeedFusion library format only; copy to `SD:/switch/seedswap/games/` or `<drive>/games/` |
| `kaiHEN-20261208.1-hen-main-exfat-fix.zip` | **The only modified kaiHEN file** (contains `kaihen/bin/hen/main`) that fixes slow USB game reads; extract to the SD card root to overwrite, then fully power off and boot. The full kaiHEN bundle is no longer shipped |

> The data directory stays `SD:/switch/seedswap/`; existing `games/`, `saves/` and `backups/` are reused as-is.

---

## 4. How to use it

### 4.1 Send packages from a PC (the usual way)
1. Open SeedFusion and press `A` on the **MTP** page.
2. A portable device appears in Windows Explorer.
3. Drag packages in. **They are converted and added to the library the moment the copy finishes.**
4. Eject the device on the PC and press `B` on the console.

### 4.2 Convert packages on the card / drive
1. Open the **Convert** page and press `Y` to refresh.
2. Select a package, press `A`, then choose **Convert to SD card** or **Convert to USB drive**.
3. The game appears on the **Library** page when done.

### 4.3 Switch games in the library
1. Open the **Library** page and press `A` on a game to switch to it.
2. Saves are stored per game ID and restored automatically on the next switch.
3. Press `ZL` on a game to open the language list and pick its language.

### 4.4 Run straight from a USB drive
1. Make sure the right pane of the **USB Device** page shows the nx2 fork is active.
2. Press `L / R` in the library to reach drive items (at the end of the list, with name, publisher, version and icon).
3. Press `A`: the game currently in the host slot is moved back to the card, this game's `exefs.nsp` is copied into the host slot, and `nx2.ini` is written pointing to `usb:/games/<id>/romfs.bin`.
4. **Keep the drive plugged in while playing** and do not let SeedFusion access it at the same time.
5. Press `X` on the **USB Device** page to unmount safely before unplugging.

### 4.5 Saves / Mods / Home / File manager
- **Saves**: view, back up and restore saves; an extra backup is made automatically before overwriting.
- **Mods**: install or remove mods from their folders; exit any running game before changing mods.
- **Home**: manage Home menu entries, hide/restore update prompts and repair entries.
- **File manager**: touch-based copy, move, new folder and delete between the SD card and USB drives.

### 4.6 Change the language
- Tap the **`中 / EN`** pill at the top right to toggle the UI language. The choice is saved as `lang` (`zh` / `en`) in `SD:/switch/seedswap/config.ini`.

### 4.7 Exit
- Press `+` to exit, even while a dialog is open. Make sure no conversion or write job is running.

---

## 5. Controls

| Page | Buttons |
|---|---|
| Library | `A` switch / run from drive, `ZL` language list, `R3` move between SD and drive, `X` patches, `Y` delete, `-` hosts, `+` exit |
| Convert | `A` convert selected, `Y` refresh, `L/R` page |
| Home / Saves / Mods | Full button hints at the bottom of each page; touch supported |
| MTP | `A` start, `B` disconnect |
| USB Device | `Y` scan, `A` convert selected, `X` safe unmount |
| Top-right `中 / EN` | Toggle UI language (available on every page) |

---

## 6. Where files live

```
SD:/switch/seedswap/
├── games/<title id>/        # exefs.nsp, romfs.bin, control.nacp, icon.jpg, game.ini
├── saves/                   # one save slot per game
├── backups/                 # backups
├── log.txt                  # run log, rewritten each boot
└── config.ini               # settings (including lang)

USB:/games/<title id>/       # same layout as on the card
SD:/kaihen/contents/<host>/  # temporary exefs.nsp, nx2.ini, usbplay.txt while running from drive
SD:/kaihen/exefs_patches/    # region patch IPS32 written by SeedFusion
SD:/kaihen/layeredfs/usb-status.txt  # drive-run status / diagnostics
```

---

## 7. Troubleshooting

| Symptom | Where to look |
|---|---|
| Drive game fails to start | `SD:/kaihen/layeredfs/usb-status.txt`, `SD:/kaihen/layeredfs/status.txt` |
| Convert / move / mount fails | `SD:/switch/seedswap/log.txt` |
| It says kaiHEN is too old | kaiHEN is not the nx2 fork; install kaiHEN 20261208.1 and overwrite it with the nx2-flow fork (`kaihen-nx2-fork-20261208.1.zip`) |
| USB games load slowly / stutter | Extract `kaiHEN-20261208.1-hen-main-exfat-fix.zip` from Releases to the SD card root to overwrite `kaihen/bin/hen/main` and fully reboot |
| Drive not detected | Try the bottom USB-C port; check MBR/GPT/superfloppy and FAT32/exFAT |
| Console freezes when changing controllers with mods | Check `applet guard` in `SD:/kaihen/seedswap-sig-status.txt` |
| Characters show as `?` | The pre-rendered font covers GB2312 level-1 Hanzi and common characters only |

---

## 8. Known limitations

- The font atlas covers GB2312 level-1 (3755 Hanzi) plus common characters; rare or some traditional characters show as `?`.
- Conversion runs single-threaded; large packages spend most time decompressing and writing.
- The drive must stay connected while a drive game runs; `romfs.bin` is read-only.
- English strings are an offline human translation; a few very long sentences may be ellipsized in tiny controls.

---

## 9. Building

Requires devkitPro (devkitA64, libnx, libounce, portlibs zstd / zlib / json-c):

```bash
export DEVKITPRO=/opt/devkitpro
make -j8            # produces SeedFusion.nro
```

After changing Chinese UI strings, regenerate the font atlas (needs Python + Pillow + font files):

```bash
python assets/make_fonts.py
```

`VERSION` in the Makefile is the SeedSwap version the conversion backend is aligned with (written as the source marker in `game.ini`); the NACP version is on the `nacptool` line. Run `rm -rf build` after changing either.

---

## 10. Libraries, upstream projects and methods used

SeedFusion is built in the GPL-2.0 ecosystem; the full source is in this repository (`source/`, `libhaze/`, `standin/`, `plugin/`, `third_party/`).

| Library / project | License | What SeedFusion uses |
|---|---|---|
| **SeedSwap** (Hinoaaaaaf212/SeedSwap, originally from the community, **conversion backend aligned with SeedSwap 1.11.0**) | GPL-2.0 | Conversion backend and library format: NSP/XCI/NUP parsing and unpacking, `nup_romfs()` and related conversion paths, `exefs.nsp` + `romfs.bin` + `control.nacp` layout, and some original file headers. SeedFusion rewrites the UI (`ui.c`, `gfx.c`, `home.c`, ...) and extends USB, mods and saves |
| **libhaze** (neofaucheur) | GPL-2.0 | MTP responder: `haze::PtpResponder`, `haze::AsyncUsbServer`, `haze::FileSystemProxyImpl`, file callbacks (create/write/read/close session) for the PC drop drive |
| **libnx** (devkitPro) | ISC/Zlib | Console service wrappers: `fs`, the `usb:hs` domain (OpenClientSession / QueryAvailableInterface / AcquireInterface / BindBuffer), `hid` touch, `pad` / `applet`, threads and mutexes |
| **libounce** | provided with kaiHEN | Switch 2 runtime, graphics/input init and NRO loader specs |
| **kaiHEN** (base: SeanHeuc/kaihen 20261208.1; upstream: ouncebrew/kaihen) | GPL-2.0 | Runtime. This project modifies `usbms/usbms.c` to build an extent table with `CREATE_LINKMAP` for fragmented exFAT files, fixing slow USB game reads; it is distributed as a single file |
| **nx2-flow** (Olmectron) | GPL-2.0 / MIT | RomFS redirection (reads `nx2.ini`, maps a host's RomFS to `usb:/games/<id>/romfs.bin`); the nx2-flow fork package provides the nx2 changes on top of kaiHEN 20261208.1 |
| **FatFs** (ChaN) | FatFs License | FAT32/exFAT access: `f_mount`, `f_open`, `f_read`, `f_write`, `f_stat`, `f_mkdir`, `f_unlink`, `f_rename`, over `diskio` wired to the in-house USB mass-storage driver (Bulk-Only/SCSI) |
| **zstd** (with zstd-zbic) | BSD-3-Clause / MIT | Decompressing zstd blocks in NSP/NUP: `ZSTD_createDStream`, `ZSTD_initDStream`, `ZSTD_decompressStream`, `ZSTD_decompressDCtx`, ... |
| **zlib** | Zlib | Compression helpers: `deflateInit2` / `deflate` / `deflateEnd` and stb's internal zlib decoding |
| **json-c** | MIT | Metadata parsing: `json_tokener_parse_ex`, `json_object_object_get`, `json_pointer_get`, ... |
| **stb_image / stb_image_write** (Sean Barrett) | MIT / Public Domain | Icon decoding (`stbi_load_from_memory`) and encoding (`stbi_write_jpg_to_func`) |
| **Ubuntu font / Microsoft YaHei** | their font licenses | Build-time only: `assets/make_fonts.py` pre-renders an 8-bit alpha atlas (`source/font_data.c`); no font files are shipped |
| **devkitPro / devkitA64 / portlibs** | their licenses | Toolchain and `switch2` runtime libraries |

### Upstreams
- Conversion backend upstream: <https://github.com/Hinoaaaaaf212/SeedSwap> (GPL-2.0). Conversion logic tracks it, **aligned with SeedSwap 1.11.0**; if a conversion problem also happens there, it likely comes from upstream. This repository focuses on the UI, touch, USB I/O, mods/saves and the Chinese/English switch.
- kaiHEN 20261208.1 base: <https://github.com/SeanHeuc/kaihen/releases/tag/20261208.1> (base repo; its upstream is <https://github.com/ouncebrew/kaihen>, GPL-2.0)
- nx2-flow / nx2-flow fork: <https://github.com/Olmectron/nx2-flow> (fork zip <https://github.com/Olmectron/nx2-flow/releases/download/v0.8.2/kaihen-nx2-fork-20261208.1.zip>)
- libhaze: <https://github.com/neofaucheur/libhaze>

---

## 11. License

- This project: **GPL-2.0-only**, see [LICENSE](LICENSE).
- `kaiHEN-20261208.1-hen-main-exfat-fix.zip` in Releases (containing `kaihen/bin/hen/main`) is a single modified binary of kaiHEN (GPL-2.0, 20261208.1 base from <https://github.com/SeanHeuc/kaihen>, upstream <https://github.com/ouncebrew/kaihen>), distributed under GPL-2.0; for source see the upstream repository and the `usbms/usbms.c` change described above.
- If you redistribute builds of this project, keep this license, the upstream licenses and source links, and comply with GPL-2.0.

## Credits

- SeedSwap upstream author and community (Hinoaaaaaf212/SeedSwap)
- SeanHeuc (kaiHEN 20261208.1 base)
- ouncebrew (kaiHEN upstream)
- Olmectron (nx2-flow)
- neofaucheur (libhaze)
- ChaN (FatFs)
- devkitPro / libnx community