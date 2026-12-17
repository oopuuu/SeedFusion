# seedswap-sig

SeedSwap's signature patch plugin for kaiHEN 20261201.1 and newer. kaiHEN starts it from
`SD:/kaihen/plugins/seedswap-sig.nso`; SeedSwap puts it there when Add to HOME needs it.

It patches FS with libkaihen's `kaihen/patch.h`. That needs FS's process handle. SeedSwap gets it from HEN
(`henGetFilesystemProcess`, kaiHEN 20261201.1 and newer) and gives the plugin a copy each time it starts. The
plugin also asks HEN for it once after each kaiHEN start, so SeedSwap needn't be opened first. Asking goes
through RO, and RO and HEN can end up waiting for each other while HEN is busy with RO, which hangs the console.
So it asks only once, after LayeredFS has written `SD:/kaihen/layeredfs/status.txt` for this start (HEN uses
RO while it installs LayeredFS), and not at all when it already has FS's process. Opening SeedSwap still works
if that didn't.

What it changes (found by bytes, `source/sig.c`):

- FS opens NCAs whose header fails its fixed-key signature check.
- A Switch 2 program's save mounts without a signed block in its extra data.
- When SeedSwap marked a program NCA's header (`SIGCMD_CV_*` in `source/sigcmd.h`), FS gives Loader the
  signature and header hash in the mark (a host game's, or the dump's original) instead of the header's own.
  Loader always checks them against the key in `main.npdm`.
- A Switch 2 game dumped in the Switch 1 format opens as Switch 2 content.

- Applet guard (`source/guard.c`, kaiHEN issue 41): while any RomFS mod is mounted, LayeredFS's hook runs for
  every RomFS open on the console, and the software keyboard, error and controller applets and the HOME menu
  can freeze in it. FS's three hooked RomFS opens now skip the hook when the RomFS belongs to a system program
  (program IDs below 0x0100000000010000, and the 0x04 equivalents); games keep their mods. System applets
  with a `romfs` folder or `romfs.bin` in `SD:/kaihen/contents/<program ID>/` when the plugin starts (themes)
  still go through the hook, up to 16 of them. It needs LayeredFS's hooks to be there and FS 23.0.1, and does
  nothing otherwise.

The last two signature patches and the applet guard run as small programs in unused gaps of FS's code.

When FS already has one of these patches byte for byte (from an earlier start of the plugin, say), the plugin
counts it as on and doesn't write it again. It can't take those out, and it checks they're still there each
time SeedSwap asks. Anything else in their place is left alone and the status file says so.

Files: `SD:/kaihen/config/seedswap-sig.txt` (`on`/`off`, set by SeedSwap),
`SD:/kaihen/config/seedswap-applet-guard.txt` (`off` turns the applet guard off; it's on otherwise),
`SD:/kaihen/config/seedswap-auto-start.txt` (`off` stops it asking HEN for FS's process at start),
`SD:/kaihen/seedswap-sig-status.txt` (what it did, and where FS's process came from).

Build: `bash plugin/build.sh` in `seedswap/`, with Docker and the ounce-devkit image (`../README.md`). It
downloads libkaihen from kaiHEN's 20261201.1 release and checks it. SeedSwap's build includes the
`seedswap-sig.nso` it makes.
