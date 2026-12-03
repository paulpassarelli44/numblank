# numblank

**Use the Num Lock key as an on/off switch for your monitors.**

| Num Lock | Screens |
|---|---|
| **off** | go black, and the monitors drop into power-save |
| **on**  | come straight back |

That's all it does. No window, no tray icon, no settings. It's a 23 KB program that uses no CPU while your screens are on: it sleeps until the X server says Num Lock changed.

## Install

You need a C compiler and the X11 headers. On Debian, Ubuntu, Linux Mint, LMDE:

```bash
sudo apt install build-essential git libx11-dev libxext-dev
```

(Fedora: `sudo dnf install gcc make git libX11-devel libXext-devel`. Arch: `sudo pacman -S base-devel git libx11 libxext`.)

Then:

```bash
git clone https://github.com/paulpassarelli44/numblank.git
cd numblank
make install
```

This installs for your user only, with no `sudo`. It copies the program to `~/.local/bin/numblank` and adds it to your login startup list. It starts by itself at your next login. To start it right away:

```bash
setsid -f ~/.local/bin/numblank
```

## Turning it off

- **For now:** `pkill numblank`. If the screens were off, they come back on.
- **For good:** untick *numblank* in your desktop's *Startup Applications*, or run `make uninstall` in the `numblank` folder.

## Built to fail safe

- **Only your finger blanks the screens.** They go dark only when Num Lock is switched off *with a key*. A program changing Num Lock never blanks them. That covers your desktop restoring Num Lock at login, `numlockx`, and a virtual machine syncing its keyboard lights. Starting numblank never blanks them either.
- **Num Lock on always wins.** However Num Lock gets switched on, the screens come back.
- **It turns the screens back on when it stops,** whether by logout, `Ctrl+C`, or `kill`.
- **If it crashes,** the X server removes the black window automatically, and any key or mouse movement wakes the monitors as usual.
- **It never grabs your keyboard or mouse.** Only one copy can run at a time, and starting a second one does nothing.
- **It explains itself.** Something may wake the monitors while Num Lock is off, like a bumped mouse or a keypress. You then see a grey message where your mouse pointer is: *"Num Lock is off, so the screens are dark. Press Num Lock to turn them back on."* Once there have been 10 seconds without a key press or mouse movement, the monitors power down again.

## Good to know

- **It is not a screen lock.** Anyone can press Num Lock. Keys typed while the screens are dark still go to whatever window had focus. Mouse clicks are caught by the black window and go nowhere.
- **The Num Lock key is the Num Lock key everywhere.** Pressing it inside a virtual machine or remote-desktop window also blanks your screens.
- **X11 only.** It does not work on Wayland, and says so if you try. Wayland gives no standard way for a program to switch monitors off.
- **Messages** (start, stop, each on/off) go to standard error. For programs started at login, that is usually `~/.xsession-errors`. Run `numblank -v` to also log each time the monitors are woken while dark.

## How it works

- **Watching Num Lock:** it listens for XKB indicator events on the "Num Lock" keyboard light, with no polling. XKB state events tell it whether the change came from a key (a keycode) or from a program (keycode 0).
- **Num Lock off by a key:** it waits until the light has stayed off for 250 ms and no keys are held down, because releasing a key would wake the monitors again. Then it covers every monitor with one black, cursorless override-redirect window and calls `DPMSForceLevel(Off)`.
- **While dark:** once a second it checks that the monitors are still off. If something woke them, it powers them down again once the X server's `IDLETIME` counter shows 10 seconds without input.
- **Num Lock on:** it unmaps the window and calls `DPMSForceLevel(On)`. If you had DPMS disabled, it is re-disabled.

Everything is in one file, [`numblank.c`](numblank.c), about 600 lines with comments. It depends only on libX11 and libXext.

## License

MIT. See [LICENSE](LICENSE).
