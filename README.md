# FTP3 (bgftpd)

A background FTP server for the 3DS, running as a system module under Luma3DS.
It serves the SD card on port 5000 whenever you are on the Home Menu, and shows
`ftp://<address>:5000` in the top-left of the top screen.

> **Status:** builds into an installable CIA, but it has not been run on a
> console yet. Treat the first boot as a
> test and keep a PC with an SD reader nearby (see *Recovery*).

## Download

Grab `bgftpd.cia` from the [latest release](https://github.com/Zabhahs/FTP3/releases/latest),
or scan this with FBI (*Remote Install* → *Scan QR Code*):

![QR code for bgftpd.cia](qr.png)

Installing the CIA alone does nothing; follow *Install* below to have it start at boot.

## When it runs

The server is up only while **all** of these are true. Otherwise every socket is
closed, the network session and its 256 KB buffer are released, and the module
just checks the conditions once a second.

| Condition | Why |
|---|---|
| Lid open | Nothing should happen in sleep mode |
| Wi-Fi connected | Nothing to serve otherwise |
| No application loaded | Stays out of the way of games and homebrew (a *suspended* game counts as loaded) |
| Power-Saving Mode off | Your explicit "save battery" switch; disable with `power_saving_gate=0` |

Launching a game while a transfer is running cuts the transfer off.

Idle cost while it is up: one non-blocking `accept` every 250 ms, plus the
overlay check every 5 ms (a few register reads; pixels are only rewritten when
the Home Menu has drawn a new frame). Set `overlay=0` to drop the latter.

## Build

Needs devkitARM, libctru and `makerom` on the `PATH`:

    pacman -S 3ds-dev        # devkitPro pacman / MSYS2 (provides libctru)
    make

`makerom` is not part of `3ds-dev`; get it from the Project_CTR releases
(github.com/3DSGuy/Project_CTR) and put it on the `PATH`.

This produces `bgftpd.cia` (title ID `00040130000F7D02`).

## Install

There is no "run this module at boot" folder in Luma for extra modules, so
bgftpd is started the way stock modules are: the Home Menu lists it as a
dependency. Luma can substitute a title's extended header from the SD card,
which is where that list lives. Nothing on the internal storage is patched.

1. **Install `bgftpd.cia`** with FBI. Do this first.
2. **Dump the Home Menu's extended header** with GodMode9: `HOME` → *Title
   manager* → *[A:] SYSNAND* → *HOME Menu* → *Open title folder* → select the
   `.app` file → *NCCH image options* → *Mount image to drive* → copy the ~2 KB
   extended-header `.bin` file to the SD card (`0:/gm9/out`).
3. **Patch it** on the PC:

       .\tools\patch-exheader.ps1 -Exheader <the dumped file> -OutDir <SD card drive>

   This writes `luma\titles\<Home Menu title ID>\exheader.bin` to the card.
4. **Luma configuration** (hold `SELECT` while powering on): turn on
   **Enable game patching**.
5. Optionally copy `config.example.ini` to `/3ds/bgftpd/config.ini`.
6. Reboot. On the Home Menu with Wi-Fi connected the address appears at the
   top-left within a couple of seconds.

After a system update that changes the Home Menu, redo steps 2-3.

## Recovery / uninstall

Delete `luma/titles/<Home Menu title ID>/exheader.bin` from the SD card (on a PC
if the console won't reach the Home Menu). The console then boots exactly as
before. Afterwards remove the *bgftpd* title in FBI.

Do not remove the title while the patched `exheader.bin` is still in place: the
Home Menu would then depend on a module that doesn't exist.

## Notes

- Requires Luma3DS: process detection uses its `svcGetProcessInfo` extension and
  the overlay uses its physical-memory mapping.
- The overlay writes straight into the Home Menu's framebuffers. If it flickers
  or sits in the wrong spot, adjust `overlay_x` / `overlay_y` / `overlay_scale`,
  or turn it off.
- FTP is plain text. Set `user` / `pass` if you share the network, and note the
  password itself is still sent unencrypted.
- Up to 3 simultaneous connections; passive and active mode; resume supported.
  File dates are not reported.
- Old 3DS: when the Home Menu is unloaded for a large game, PM asks bgftpd to
  exit too; it is started again with the Home Menu.

## License

GPLv3 (build files and the service list are derived from Luma3DS).
