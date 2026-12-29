# Windows programs

A 64-bit Windows program starts like any other: `./program.exe`. It runs on
Ranix's own DLLs, in user space: `winstart` maps the program and `ntdll.dll`,
and the DLLs call Linux system calls. There is no emulator and no code from
another Windows implementation. The kernel only has to know which program runs
files that start with `MZ`: that is `binfmt_misc` (`CONFIG_BINFMT_MISC`), as on
Linux, so the same files work on a Linux kernel too.

## Installing

    make -C userspace/win -j8          # needs gcc-mingw-w64-x86-64; the result is build/win
    sudo userspace/win/install.sh

This puts, and `install.sh --remove` takes away:

| | |
|---|---|
| `/usr/lib/ranix/win/` | `winstart`, the DLLs, and `unix/`, the modules that talk to X11, sound and OpenGL |
| `/etc/binfmt.d/ranix-win.conf` | the rule below, for systemd to set at each boot |
| `/etc/systemd/system/systemd-binfmt.service.d/ranix-win.conf` | has `binfmt_misc` mounted first |

The rule, which `install.sh` also sets at once:

    :ranix-win:M::MZ::/usr/lib/ranix/win/winstart:

Without systemd, set it at boot with

    mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
    cat /etc/binfmt.d/ranix-win.conf > /proc/sys/fs/binfmt_misc/register

The rule takes every file that starts with `MZ`, DOS and EFI programs too. Where
another rule for such files exists, as DOSBox or another Windows runner may set
one, the rule set last wins; turn the other one off if it is in the way.

`echo 0 > /proc/sys/fs/binfmt_misc/ranix-win` turns it off and `echo 1` on.
`DESTDIR=DIR userspace/win/install.sh` installs into an image's tree.
Without the rule `/usr/lib/ranix/win/winstart program.exe` does the same.

`scripts/windemo.sh` shows it in a guest: a Linux and a Windows program in one
session pass data by a pipe and by files, and `ps` lists both. `BITS=32` takes
the Windows program as 32-bit code.

## Using

- A double click in a file manager starts `/usr/lib/ranix/win/winopen`: the execute
  permission is not needed there, a console program gets a terminal, and a program that
  ends at once with an error says so in a window.
- In a terminal the file needs the execute permission, like any program: `chmod +x program.exe`.
- A program that needs an administrator is asked about once when it is started by a double
  click, or by another program as an administrator. If you agree, it takes itself for one: it may change all of your `C:`, and it gets no
  right that you do not have. In a terminal: `RXWIN_ADMIN=1 ./setup.exe`.
- Many programs expect the runtime of Visual C++ on the system. `sudo ranix-vcredist`
  fetches it from Microsoft after you have accepted its licence, and `sudo ranix-vcredist
  --remove` takes it away. Ranix does not include it.
- Ranix has no `D3DCompile` yet: a program that compiles shaders for Direct3D 11 while it
  runs works only if it brings its own `d3dcompiler_47.dll`.
- `Z:` is `/`, and `C:` is `~/.local/share/ranix-win/c`, made at the first start.
- `winhttp.dll` speaks HTTP and HTTPS through the system's libcurl, with the system's
  certificates; a server whose certificate is not good is refused. No WebSockets, no client
  certificates. `wininet.dll` stands on it, without FTP, a cache and cookies that are kept.
- DirectWrite has the fonts, their measures, outlines and pictures, for 64-bit programs; it
  lays no text out. Direct3D 9 and Direct3D 12 say that they are not there, and programs
  that can then take Direct3D 11.
- A program that ends silently with 126 has not found a library; the last one it asked for is
  named on standard error.
- Where the screen has no OpenGL of its own but the processor's, programs draw on
  another card if there is one that can, and the picture is copied to the window.
  `RXWIN_CARD=screen` turns that off; `RXWIN_CARD=other` asks for it on any screen.
- A program gets the environment without the variables that hold Unix paths or
  mean something else on Windows (`HOME`, `PATH`, `TMPDIR`, ...); it finds
  `USERPROFILE`, `TEMP` and the like of Windows instead.
- Sound goes to the desktop's sound server and is mixed with what else plays
  ([SOUND.md](SOUND.md)).
- The exit code is the program's, its lowest 8 bits as for every process.
- A redirected file has one position for the shell and every program that writes
  to it, as in `{ ./a.exe; echo end; } > file`.
- Ctrl+C, Ctrl+\ (as Ctrl+Break), a closed terminal and `kill` (both as "close")
  reach the handlers of `SetConsoleCtrlHandler`.
- Without a display `MessageBox` writes its text to standard error and fails: no
  button counts as pressed. The clipboard cannot be opened then.

## What does not run

`winstart` says so and ends with 127:

- .NET Framework programs (an .exe that is itself an assembly): ".NET programs are not supported yet". With the .NET 8 runtime
  for Windows, fetched by the user, `dotnet.exe program.dll` runs console programs; windows (WinForms, WPF), TLS and certificates do not work there yet
- programs for ARM or for DOS, and DLLs started as if they were programs

32-bit programs open their windows too. `make -C userspace/win x86` (it needs
gcc-mingw-w64-i686) builds the same sources once more as 32-bit DLLs, into `build/win/x86`; `make check-x86` runs
a program that prints, reads its arguments, writes and reads a file, uses a
thread and an exception handler and ends with its exit code, and tests of
threads, wrong pointers, and C++ exceptions and `__try` as clang makes them for
Visual C++. A wrong pointer given to a system call is answered with error 998
(`ERROR_NOACCESS`). Used on Ranix: the 32-bit `7zr.exe` 26.04 makes, lists, tests
and unpacks an archive of a small tree, the files the same after it, and the
32-bit `jq.exe` filters a file. On Linux, by the stand-in: PuTTY 0.8x and Notepad++ 8.7.5
open, and the installers of Notepad++, 7-Zip and Inno Setup 6.3.3 (NSIS, 7-Zip's own, Inno's own)
install them; the editor that Inno Setup installs does not start. On Ranix, on a laptop: PuTTY
opens. Windows
and fonts go through `ntdll/unixside32.c`. Not there yet: sound, 3D and names looked up in
the net, and `_except_handler4`, which programs built with `/GS` against a newer runtime use.
Programs of either width start each other. They share one `C:`; for a 32-bit program
`C:\windows\system32` is the directory `syswow64` and the real one is `sysnative`, as on Windows, but
`Wow64DisableWow64FsRedirection` changes nothing.

A program that needs a DLL which is not there does not start either. Drivers and
Windows services are not supported.

Parts of the desktop DLLs that are not there: printing (a program is told that
there is no printer), the Find and Replace dialogs of
`comdlg32.dll` (programs that bring their own are not affected), dialog hooks
and templates in the file, font and colour dialogs, customizing toolbars, groups
and tiles in list views, and visual themes. No signature of a file is trusted
(`WinVerifyTrust`), and `wininet.dll` only takes addresses apart.

## What was tested

Each on Ranix 0.9.5, x86_64, in a Debian 12 guest under KVM with 4 processors
and with 1, by `./program.exe`; five times on tmpfs and five times on ext4, in a
directory whose name has a space and Turkish letters.

| Program | What it did |
|---|---|
| Lua 5.4.2 (`lua54.exe`, LuaBinaries) | a loop, a script that writes and reads a file, arguments, an environment variable, exit code |
| SQLite 3.47.2 (`sqlite3.exe`, sqlite.org) | 20,000 rows with an index, read back by it and by Linux's SQLite; a write-ahead log; writing while Linux's SQLite writes to the same file |
| ripgrep 14.1.1 (`rg.exe`, the MSVC build) | five searches in this source's `userspace/win` and `docs`, the lines the same as `grep`'s |

`userspace/win/tests/check_args.py` checks names and arguments with spaces,
quotes, Turkish and Japanese letters and emoji, and the refusals above; the
other tests are run by `make -C userspace/win check`.

Programs with windows, on the same kernel version in a Debian 13 guest with 4
processors, under X with a window manager, driven by mouse and keyboard and
looked at in pictures. Both are the unmodified 64-bit files of their makers:

| Program | What it did |
|---|---|
| Notepad++ 8.9.9.1 (portable x64) | text typed and saved with Save As, the bytes the same as typed; a C file opened with its colours, changed and saved, the bytes compared; Find, Preferences, Shortcut Mapper, Document List, Function List, About; ended by Alt+F4 |
| PuTTY 0.85 (`putty.exe` x64) | the pages of the settings, a session saved and found again after a restart, the font dialog; an SSH login with a password to an OpenSSH server in the same guest, commands with colours, ended with the session |

Printing, the updater and the plugin manager of Notepad++, and serial lines and
other protocols of PuTTY were not tried.

Lua was also started by a user other than root, and after a boot by systemd with
the rule set by `systemd-binfmt`. Servers have a page of their own,
`userspace/win/SERVERS.md`. No other program is claimed here.
